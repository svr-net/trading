// psar_live: the live PSAR book on IBKR, one market's session (the Java bridge starts it at the open and it ends at
// --until). The book is include/intraday/live.hpp, on the engine's own fused kernels; this is its IBKR plumbing, on
// IBKR's C++ client (bridge/ib.hpp):
//   one connection all session (connected again if it drops, its streams asked again);
//   the plan's shares qualified at once (every request in flight together), once;
//   the 5-minute bars streamed (IBKR keeping them up to date, no request each check): the positions and the shares
//   nearest a SAR turn up, at most --streams (IBKR's open historical requests), changed at each bar as they move;
//   at each bar's end (3 seconds after), every streamed share's new bars through the kernels at once, on the back end's
//   threads (each share's kernel writes only its own), then the orders: each stop moved in place to the SAR's level
//   for the next bar, the buys as brackets (a market buy with its GTC stop as its child, so the stop works the moment
//   it fills);
//   the orders' statuses as IBKR sends them (a fill, a stop's sale), handled within a second.
// Its state (--state, holds-<M>P.json) is written at each change; the Java bridge mirrors it to the store (the desk).
//
//   psar_live --market UK --plan psar-UK.json --state holds-UKP.json --day 2026-12-03 --open EPOCH --until EPOCH
//             [--client 300] [--streams 45] [--backend threads]
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "bridge/holds.hpp"
#include "bridge/ib.hpp"
#include "intraday/live.hpp"
#include "strategy/backend.hpp"

namespace {

std::atomic<bool> stopNow{false};

void say(const std::string& m, const std::string& line) { std::cout << m << " PSAR: " << line << std::endl; }

// The book's orders at IBKR: a bracket (market buy, its GTC stop the child, sent together), a stop on its own, a stop
// moved in place; levels on each share's price ticks.
class IbOrders : public psar::Orders {
 public:
  IbOrders(bridge::Ib& ib, std::string market, std::string day) : ib_(ib), market_(std::move(market)), day_(std::move(day)) {}
  std::map<std::string, bridge::Share> shares;

  double round(const std::string& t, double level) override {
    auto it = ticks_.find(t);
    if (it == ticks_.end()) it = ticks_.emplace(t, ib_.ticks(shares.at(t))).first;
    return bridge::roundTo(level, it->second.at(level), "down");
  }
  std::pair<int, int> bracket(const std::string& t, double qty, double stop) override {
    const auto& s = shares.at(t);
    const int buy = ib_.place(s, bridge::NewOrder::of("BUY", "MKT", qty, 0, 0, "ofm-" + market_ + "P-" + day_, "DAY").held());
    const int st = ib_.place(s, bridge::NewOrder::of("SELL", "STP", qty, 0, stop, ref(t), "GTC").child(buy, true));
    return {buy, st};
  }
  int stop(const std::string& t, double qty, double stop) override {
    return ib_.place(shares.at(t), bridge::NewOrder::of("SELL", "STP", qty, 0, stop, ref(t), "GTC"));
  }
  bool moveStop(const std::string&, int id, double stop) override { return ib_.modify(id, 0, stop); }
  void cancel(int id) override { ib_.cancel(id); }

 private:
  bridge::Ib& ib_;
  std::string market_, day_;
  std::map<std::string, bridge::Ticks> ticks_;
  std::string ref(const std::string& t) const { return "ofm-" + market_ + "PS-" + t; }
};

// A share's streamed bars: by their start (seconds since 1970), the forming one included.
struct Stream {
  int id = 0;
  std::mutex m;
  std::map<long long, psar::Bar> bars;
};

void writeState(const std::string& path, const psar::json& j) {
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp);
    f << j.dump(1);
  }
  std::filesystem::rename(tmp, path);
}

}  // namespace

int main(int argc, char** argv) {
  std::string market, planPath, statePath, day, backendName = "threads";
  long long open = 0, until = 0;
  int client = 300;
  std::size_t most = 45;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto next = [&]() -> std::string { if (i + 1 >= argc) { std::cerr << "missing value for " << a << "\n"; std::exit(2); } return argv[++i]; };
    if (a == "--market") market = next();
    else if (a == "--plan") planPath = next();
    else if (a == "--state") statePath = next();
    else if (a == "--day") day = next();
    else if (a == "--open") open = std::stoll(next());
    else if (a == "--until") until = std::stoll(next());
    else if (a == "--client") client = std::stoi(next());
    else if (a == "--streams") most = std::size_t(std::stoul(next()));
    else if (a == "--backend") backendName = next();
    else { std::cerr << "unknown argument " << a << "\n"; return 2; }
  }
  if (market.empty() || planPath.empty() || statePath.empty() || day.empty() || !until) {
    std::cerr << "usage: psar_live --market M --plan F --state F --day D --open EPOCH --until EPOCH (see the source's head)\n";
    return 2;
  }
  std::signal(SIGTERM, [](int) { stopNow = true; });
  std::signal(SIGINT, [](int) { stopNow = true; });
  const auto bf = strat::backends().find(backendName);
  if (bf == strat::backends().end()) { std::cerr << "no back end " << backendName << "\n"; return 2; }
  const auto backend = bf->second();

  psar::json pj;
  {
    std::ifstream f(planPath);
    if (!f) { say(market, "no plan " + planPath); return 1; }
    f >> pj;
  }
  psar::Book book(psar::planOf(pj), day);
  if (std::filesystem::exists(statePath)) {
    std::ifstream f(statePath);
    psar::json st;
    f >> st;
    book.restore(st);
  }
  const std::size_t n = book.live.size();
  if (!n) { say(market, "the plan follows no share"); return 0; }
  const auto nowSec = [] { return (long long)std::time(nullptr); };

  std::unique_ptr<bridge::Ib> ib;
  std::unique_ptr<IbOrders> orders;
  std::vector<std::unique_ptr<Stream>> streams(n), retired;  // retired: kept alive for answers still on their way
  std::vector<bridge::Share> shares(n);
  std::mutex evM;
  std::vector<std::tuple<int, std::string, double>> events;
  bool dirty = true;

  const auto save = [&] {
    writeState(statePath, book.stateFile());
    dirty = false;
  };
  const auto stream = [&](std::size_t i) {
    if (!shares[i].valid() || streams[i]) return;
    auto s = std::make_unique<Stream>();
    Stream* p = s.get();
    s->id = ib->streamBars5(shares[i], [p](const bridge::Bar& b) {
      psar::Bar x{b.open, b.high, b.low, b.close, std::isfinite(b.volume) ? b.volume : 0};
      std::lock_guard<std::mutex> l(p->m);
      p->bars[std::atoll(b.time.c_str())] = x;
    });
    streams[i] = std::move(s);
  };
  const auto unstream = [&](std::size_t i) {
    if (!streams[i]) return;
    ib->unstreamBars(streams[i]->id);
    retired.push_back(std::move(streams[i]));
  };
  // connected (again): the orders' statuses, the shares qualified once, the streams asked for
  const auto connect = [&] {
    for (int k = 0; !stopNow; ++k) {
      try {
        ib = bridge::Ib::connect(client);
        break;
      } catch (const std::exception& e) {
        say(market, std::string("not connected: ") + e.what());
        if (nowSec() >= until) return false;
        std::this_thread::sleep_for(std::chrono::seconds(30));
      }
    }
    if (!ib) return false;
    ib->onOrder([&](int id, const std::string& st, double filled, double) {
      std::lock_guard<std::mutex> l(evM);
      events.emplace_back(id, st, filled);
    });
    orders = std::make_unique<IbOrders>(*ib, market, day);
    if (!shares[0].valid()) {
      std::vector<bridge::Share> ask;
      for (const auto& s : book.plan.shares) ask.push_back(bridge::shareOf(s.ticker, market));
      const auto t0 = std::chrono::steady_clock::now();
      shares = ib->qualifyAll(ask, 90);
      std::size_t ok = 0;
      for (const auto& s : shares) ok += s.valid();
      say(market, std::to_string(ok) + " of " + std::to_string(n) + " shares qualified at once in " +
                      std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()) + " ms");
    }
    for (std::size_t i = 0; i < n; ++i)
      if (shares[i].valid()) orders->shares[book.plan.shares[i].ticker] = shares[i];
    for (auto& s : streams)
      if (s) retired.push_back(std::move(s));
    for (std::size_t i : book.watch(most)) stream(i);
    return true;
  };
  if (!connect()) return 1;

  // what IBKR holds against the book kept: a position no longer held was sold by its stop while this was not running;
  // a working buy no longer open and not held did not fill
  {
    std::map<std::string, double> held;
    for (const auto& p : ib->positions())
      if (p.qty > 0) held[p.share.symbol] += p.qty;
    std::set<int> working;
    for (const auto& o : ib->openOrders()) working.insert(o.orderId);
    for (std::size_t i = 0; i < n; ++i) {
      auto& L = book.live[i];
      if (!L.pos) continue;
      const std::string sym = bridge::ibSymbol(book.plan.shares[i].ticker, market);
      const bool has = held.count(sym) > 0;
      if (L.pos->held && !has) L.pos.reset(), L.sold = true, say(market, book.plan.shares[i].ticker + ": sold by its stop (while not running)");
      else if (!L.pos->held && has) L.pos->held = true, L.pos->qty = held[sym];
      else if (!L.pos->held && !working.count(L.pos->buyId)) L.pos.reset();
      if (L.pos && L.pos->held && L.pos->stopId && !working.count(L.pos->stopId)) L.pos->stopId = 0, L.pos->placedStop = psar::kNaN;
    }
  }
  save();
  say(market, "following " + std::to_string(book.watch(most).size()) + " of " + std::to_string(n) + " shares; " + std::to_string(book.holding()) + " held");

  long long lastSlot = 0;
  while (!stopNow && nowSec() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    if (!ib->connected()) {
      say(market, "the connection dropped; connecting again");
      ib.reset();
      if (!connect()) break;
    }
    // the orders' statuses
    std::vector<std::tuple<int, std::string, double>> ev;
    {
      std::lock_guard<std::mutex> l(evM);
      ev.swap(events);
    }
    for (const auto& [id, st, filled] : ev) {
      const std::string line = book.event(*orders, id, st, filled);
      if (!line.empty()) say(market, line), dirty = true;
    }
    // each bar's end: the kernels, then the orders
    const long long now = nowSec(), slot = now / 300;
    if (slot != lastSlot && now % 300 >= 3) {
      lastSlot = slot;
      const long long latest = slot * 300 - 300;  // the latest finished bar's start
      const auto t0 = std::chrono::steady_clock::now();
      std::vector<std::pair<std::size_t, std::vector<psar::Bar>>> batch;
      std::vector<char> fresh(n, 0);
      for (std::size_t i = 0; i < n; ++i) {
        if (!streams[i]) continue;
        std::vector<psar::Bar> done;
        long long last = -1;
        {
          std::lock_guard<std::mutex> l(streams[i]->m);
          for (const auto& [t, b] : streams[i]->bars)
            if (t + 300 <= now) done.push_back(b), last = t;
        }
        fresh[i] = done.empty() ? (now >= open && now < open + 300) : last == latest;
        batch.emplace_back(i, std::move(done));
      }
      book.takeAll(batch, *backend);
      const auto lines = book.act(*orders, fresh);
      for (const auto& l : lines) say(market, l);
      // the streams follow the positions and the shares nearest a turn (at most 10 changed a bar)
      const auto want = book.watch(most);
      std::set<std::size_t> keep(want.begin(), want.end());
      for (std::size_t i = 0; i < n; ++i)
        if (streams[i] && !keep.count(i) && !book.live[i].pos) unstream(i);
      int added = 0;
      for (std::size_t i : want)
        if (!streams[i] && added < 10) stream(i), ++added;
      for (std::size_t i = 0; i < n; ++i)
        if (streams[i]) {
          const std::string e = ib->streamError(streams[i]->id);
          if (!e.empty()) say(market, book.plan.shares[i].ticker + ": its bars refused (" + e + ")"), unstream(i), book.live[i].broken = true;
        }
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      if (!lines.empty() || slot % 6 == 0)
        say(market, std::to_string(batch.size()) + " shares through the kernels and the orders in " + std::to_string(ms) + " ms; " +
                        std::to_string(book.holding()) + " held");
      dirty = true;
    }
    if (dirty) save();
  }
  for (std::size_t i = 0; i < n; ++i) if (streams[i]) ib->unstreamBars(streams[i]->id);
  save();
  say(market, "session over: " + std::to_string(book.holding()) + " held, their GTC stops working");
  ib->close();
  return 0;
}
