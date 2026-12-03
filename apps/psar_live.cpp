// psar_live: the live PSAR book on IBKR, one market's session (the Java bridge starts it before the open; it ends at
// --until). The session (include/intraday/session.hpp) runs the book (include/intraday/live.hpp, on the engine's own
// fused kernels) against IBKR through IBKR's C++ client (bridge/ib.hpp):
//   one connection all session (connected again if it drops, its streams asked again);
//   the plan's shares qualified at once (every request in flight together), once;
//   the 5-minute bars streamed (IBKR keeping them up to date: no request each check);
//   a buy as a bracket (a market buy with its GTC stop as its child: the stop works the moment it fills), the stops
//   moved in place (their ids kept);
//   the orders' statuses as IBKR sends them.
// Its state (--state, holds-<M>P.json) is written at each change; the Java bridge mirrors it to the store (the desk).
//
//   psar_live --market UK --plan psar-UK.json --state holds-UKP.json --day 2026-12-03 --open EPOCH --until EPOCH
//             [--client 300] [--streams 45] [--backend threads]
#include <chrono>
#include <cmath>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "bridge/holds.hpp"
#include "bridge/ib.hpp"
#include "intraday/session.hpp"
#include "strategy/backend.hpp"

namespace {

bool stopNow = false;

// IBKR as the session's venue.
class IbVenue : public psar::Venue, public psar::Orders {
 public:
  IbVenue(std::string market, std::string day, int client) : market_(std::move(market)), day_(std::move(day)), client_(client) {}

  long long now() override { return (long long)std::time(nullptr); }
  void wait(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
  bool connected() override { return ib_ && ib_->connected(); }
  bool connect() override {
    try {
      ib_ = bridge::Ib::connect(client_);
      return true;
    } catch (const std::exception& e) {
      say(std::string("not connected: ") + e.what());
      ib_.reset();
      return false;
    }
  }
  std::vector<bool> qualify(const std::vector<std::string>& tickers) override {
    std::vector<bridge::Share> ask;
    for (const auto& t : tickers) ask.push_back(bridge::shareOf(t, market_));
    const auto got = ib_->qualifyAll(ask, 90);
    std::vector<bool> ok;
    for (std::size_t k = 0; k < tickers.size(); ++k) {
      ok.push_back(got[k].valid());
      if (got[k].valid()) shares_[tickers[k]] = got[k];
    }
    return ok;
  }
  int stream(const std::string& t, std::function<void(long long, const psar::Bar&)> sink) override {
    return ib_->streamBars5(shares_.at(t), [sink](const bridge::Bar& b) {
      sink(std::atoll(b.time.c_str()), psar::Bar{b.open, b.high, b.low, b.close, std::isfinite(b.volume) ? b.volume : 0});
    });
  }
  void unstream(int id) override {
    if (ib_) ib_->unstreamBars(id);
  }
  std::string streamError(int id) override { return ib_->streamError(id); }
  void onOrder(std::function<void(int, const std::string&, double)> sink) override {
    ib_->onOrder([sink](int id, const std::string& st, double filled, double) { sink(id, st, filled); });
  }
  std::map<std::string, double> held() override {
    std::map<std::string, std::string> tickerOf;
    for (const auto& [t, s] : shares_) tickerOf[s.symbol] = t;
    std::map<std::string, double> h;
    for (const auto& p : ib_->positions())
      if (p.qty > 0 && tickerOf.count(p.share.symbol)) h[tickerOf[p.share.symbol]] += p.qty;
    return h;
  }
  std::set<int> working() override {
    std::set<int> w;
    for (const auto& o : ib_->openOrders()) w.insert(o.orderId);
    return w;
  }
  psar::Orders& orders() override { return *this; }
  void say(const std::string& line) override { std::cout << market_ << " PSAR: " << line << std::endl; }

  // the orders: levels on each share's price ticks
  double round(const std::string& t, double level) override {
    auto it = ticks_.find(t);
    if (it == ticks_.end()) it = ticks_.emplace(t, ib_->ticks(shares_.at(t))).first;
    return bridge::roundTo(level, it->second.at(level), "down");
  }
  std::pair<int, int> bracket(const std::string& t, double qty, double stop) override {
    const auto& s = shares_.at(t);
    const int buy = ib_->place(s, bridge::NewOrder::of("BUY", "MKT", qty, 0, 0, "ofm-" + market_ + "P-" + day_, "DAY").held());
    const int st = ib_->place(s, bridge::NewOrder::of("SELL", "STP", qty, 0, stop, ref(t), "GTC").child(buy, true));
    return {buy, st};
  }
  int stop(const std::string& t, double qty, double stop) override {
    return ib_->place(shares_.at(t), bridge::NewOrder::of("SELL", "STP", qty, 0, stop, ref(t), "GTC"));
  }
  bool moveStop(const std::string&, int id, double stop) override { return ib_->modify(id, 0, stop); }
  void cancel(int id) override { ib_->cancel(id); }

  void close() {
    if (ib_) ib_->close();
  }

 private:
  std::string market_, day_;
  int client_;
  std::unique_ptr<bridge::Ib> ib_;
  std::map<std::string, bridge::Share> shares_;
  std::map<std::string, bridge::Ticks> ticks_;
  std::string ref(const std::string& t) const { return "ofm-" + market_ + "PS-" + t; }
};

}  // namespace

int main(int argc, char** argv) {
  std::string market, planPath, statePath, day, backendName = "threads";
  psar::SessionOptions opt;
  int client = 300;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto next = [&]() -> std::string { if (i + 1 >= argc) { std::cerr << "missing value for " << a << "\n"; std::exit(2); } return argv[++i]; };
    if (a == "--market") market = next();
    else if (a == "--plan") planPath = next();
    else if (a == "--state") statePath = next();
    else if (a == "--day") day = next();
    else if (a == "--open") opt.open = std::stoll(next());
    else if (a == "--until") opt.until = std::stoll(next());
    else if (a == "--client") client = std::stoi(next());
    else if (a == "--streams") opt.most = std::size_t(std::stoul(next()));
    else if (a == "--backend") backendName = next();
    else { std::cerr << "unknown argument " << a << "\n"; return 2; }
  }
  if (market.empty() || planPath.empty() || statePath.empty() || day.empty() || !opt.until) {
    std::cerr << "usage: psar_live --market M --plan F --state F --day D --open EPOCH --until EPOCH (see the source's head)\n";
    return 2;
  }
  opt.statePath = statePath;
  std::signal(SIGTERM, [](int) { stopNow = true; });
  std::signal(SIGINT, [](int) { stopNow = true; });
  const auto bf = strat::backends().find(backendName);
  if (bf == strat::backends().end()) { std::cerr << "no back end " << backendName << "\n"; return 2; }
  const auto backend = bf->second();
  IbVenue venue(market, day, client);
  psar::json pj;
  {
    std::ifstream f(planPath);
    if (!f) { venue.say("no plan " + planPath); return 1; }
    f >> pj;
  }
  psar::Book book(psar::planOf(pj), day);
  if (std::filesystem::exists(statePath)) {
    std::ifstream f(statePath);
    psar::json st;
    f >> st;
    book.restore(st);
  }
  const int code = psar::runSession(venue, book, opt, *backend, &stopNow);
  venue.close();
  return code;
}
