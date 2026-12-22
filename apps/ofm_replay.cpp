// ofm_replay: the live system replayed on the real 5-minute history. Each session is traded by the bridge's own hold
// book (include/bridge/holds.hpp: the placing, the 5-minute checks, the close, the record) against a simulated IBKR fed
// by that session's 5-minute bars, from the book the engine would have published the evening before (ofm_strategy
// --books). The account's result after costs, day by day, by halves.
//
//   ofm_replay --market UK --books DIR --intraday ROOT --csv stocks.csv [--from yyyy-mm-dd] [--to yyyy-mm-dd] [--capital 1000] [--slots 10]
//              [--out days.csv] [--fills fills.csv] [--rescan ARGS.json --learn-cache DIR [--every MINUTES]] [--participation P]
//
// --out: date,ret,bars: each session's result on the book's money (--slots of --capital) and how many of its orders
// had 5-minute bars that session (0: the replay could not trade it; the scan takes the engine's own day instead).
// --fills: every fill, with its bar's minute (the session's minutes from midnight; the close 1440), its order's type,
// the minute it was placed (before the open: the evening's book; after: the 5-minute checks'), whether it was a
// bracket's leg (child) and its costs: the trades' check (which buys and which exits gain).
//
// --rescan: the 5-minute checks run the engine's rescan as the bridge does (include/bridge/rescan.hpp, the same code):
// each check learnt from its minute on the 5-minute bars of --intraday before the session (the engine's --split);
// each session's folder holds the evening's data (the CSV to the session before), the engine's arguments (ARGS.json,
// the evening run's, without --csv), that evening's network (the books' <date>.net) and the learn cache; every
// MINUTES (5) the session so far is added and the engine decides again.
//
// The simulated IBKR fills as the exchange does, on the bars it has, never more than a bar traded: an auction buy at
// the session's opening price when its limit is at or over it, at most the opening bar's volume (a thin share's opening
// print is often a few shares at the day's extreme: an order of thousands does not fill there); a limit order through
// the session at a bar's open when the bar opens through it (at most the bar's volume), else at its limit on the shares
// the bar traded beyond it (the bar's volume spread evenly over its range: a bar that only touches the limit fills
// nothing, the order resting behind the queue); a stop on the first bar that trades at or under it (at its level, or at the bar's open when the open is under
// it); a market order at the next bar's open; at the close, at the session's last price. A bracket's legs work once
// their buy has filled, one filling cancels the other. A share with no bars that session trades nothing.
// --participation: an order takes at most that part of a bar's volume (its auction's, or what traded beyond its limit):
// an order as large as the whole opening print would set the price itself, not trade at it (the UK's auction buys
// took half of their opening bar at the median, the larger orders all of it). Costs: each
// order's own round trip from its book (IBKR's commission, the spread, stamp duty), half on each side.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/holds.hpp"
#include "bridge/rescan.hpp"
#include "scan/opening.hpp"

namespace fs = std::filesystem;
using bridge::ojson;
using namespace std::chrono;

namespace {

[[noreturn]] void die(const std::string& why) {
  std::cerr << "ofm_replay: " << why << "\n";
  std::exit(2);
}

using opening::Bar;

// The simulated IBKR.
class Sim : public bridge::Broker {
 public:
  struct T {
    bridge::Share share;
    bridge::NewOrder order;
    int id;
    std::string status = "Submitted";
    double filled = 0;
    long long placedAt = 0;  // the clock (seconds) it was placed at
    int placedMin = -1;      // the minute of its session it was placed at (the trades' check)
  };
  struct Detail {  // a fill's order: the trades' check (--fills)
    int minute, placed, parent;
    std::string type;
    double cost;
  };
  std::vector<Detail> details;  // one for each fill, in fillList's order
  // symbol -> day -> bars: each share's loaded when first asked for (any share of the market: the checks discover
  // beyond the books), the one copy the checks' learning from their minute reads too (rescan::daysOf)
  mutable std::map<std::string, std::shared_ptr<const opening::Days>> bars;
  std::map<std::string, std::string> tickerOf;  // symbol -> the engine's ticker (the daily bars' shares)
  std::string root, market;                     // the 5-minute bars' store, the market
  std::map<std::string, double> closeOf, costOf;                       // symbol -> the book's close, its round trip
  std::string day;                                                    // the session replayed
  const time_zone* zone = nullptr;
  std::vector<std::unique_ptr<T>> trades;
  std::vector<bridge::Fill> fillList, today;
  double cash = 0, costs = 0;
  double part = 1.0;  // --participation: the most of a bar's volume an order takes (1: all of it)

  int conIdOf(const std::string& sym) {
    const auto it = ids_.find(sym);
    if (it != ids_.end()) return it->second;
    const int id = int(ids_.size()) + 1;
    syms_[id] = sym;
    return ids_[sym] = id;
  }
  bridge::Share qualify(const bridge::Share& s) override {
    const std::string sym = !s.symbol.empty() ? s.symbol : syms_.count(s.conId) ? syms_.at(s.conId) : "";
    if (sym.empty()) return {};
    return {conIdOf(sym), sym, s.exchange.empty() ? "SMART" : s.exchange, s.exchange, s.currency};
  }
  bridge::Share exitShare(const bridge::Share& s) override { return qualify(s); }
  bridge::Ticks ticks(const bridge::Share&) override { return {{}, 1e-6, 1.0}; }
  double referenceClose(const bridge::Share& s) override { return closeOf.count(s.symbol) ? closeOf.at(s.symbol) : NAN; }
  double floorPrice(const bridge::Share&) override { return NAN; }
  std::vector<bridge::Position> positions() override {
    advance();  // what IBKR holds now: every fill up to the clock first (else a stop filled since reads as still held)
    std::map<std::string, std::pair<double, double>> q;  // qty, cost
    for (const auto& f : fillList) {
      auto& x = q[f.share.symbol];
      if (f.side == "BOT") x.second += f.shares * f.price, x.first += f.shares;
      else if (x.first > 0) x.second -= x.second / x.first * f.shares, x.first -= f.shares;
    }
    std::vector<bridge::Position> r;
    for (const auto& [sym, x] : q)
      if (x.first > 1e-9) r.push_back({qualify({0, sym, "", "", ""}), x.first, x.second / x.first});
    return r;
  }
  std::vector<bridge::Holding> portfolio() override {
    std::vector<bridge::Holding> r;
    for (const auto& p : positions()) r.push_back({p.share, p.qty, last(p.share.symbol), 0, p.avgCost});
    return r;
  }
  static bridge::Ord ord(const T& t) {
    bridge::Ord r;
    const auto& o = t.order;
    r.orderId = t.id, r.permId = t.id, r.parentId = o.parentId, r.share = t.share, r.action = o.action, r.type = o.type, r.qty = o.qty;
    r.limit = o.limit, r.aux = o.aux, r.ref = o.ref, r.tif = o.tif, r.goodTill = o.goodTill, r.ocaGroup = o.ocaGroup, r.status = t.status, r.filled = t.filled, r.remaining = o.qty - t.filled;
    return r;
  }
  std::vector<bridge::Ord> openOrders() override {
    advance();
    std::vector<bridge::Ord> r;
    for (const auto& t : trades)
      if (live(*t)) r.push_back(ord(*t));
    return r;
  }
  std::vector<bridge::Ord> completedOrders() override {
    advance();
    std::vector<bridge::Ord> r;
    for (const auto& t : trades)
      if (!live(*t)) r.push_back(ord(*t));
    return r;
  }
  std::vector<bridge::Fill> fills() override {
    advance();
    return today;
  }
  int place(const bridge::Share& s, const bridge::NewOrder& o) override {
    advance();
    daysOf(qualify(s).symbol);  // its bars (the orders are matched against them)
    auto t = std::make_unique<T>();
    t->share = qualify(s), t->order = o, t->id = int(trades.size()) + 1, t->placedAt = now(), t->placedMin = int((now() - at(0)) / 60);
    trades.push_back(std::move(t));
    return trades.back()->id;
  }
  void cancel(int id) override {
    for (auto& t : trades)
      if (t->id == id && live(*t)) t->status = "Cancelled";
  }
  bool modify(const bridge::Ord& w, double limit, double aux) override {
    for (auto& t : trades)
      if (t->id == w.orderId && live(*t)) {
        if (limit != 0) t->order.limit = limit;
        if (aux != 0) t->order.aux = aux;
        return true;
      }
    return false;
  }
  bridge::Fate fate(int id, int) override {
    advance();
    for (const auto& t : trades)
      if (t->id == id) return {t->status == "Filled" ? "filled" : live(*t) ? "live" : "dead", {}};
    return {"dead", {}};
  }
  void sleep(double) override {}
  // The session before's last close (its last 5-minute bar's), as IBKR's 5-minute bars give it.
  double lastClose(const bridge::Share& s) override {
    const auto* d = daysOf(s.symbol);
    if (!d) return NAN;
    auto it = d->lower_bound(day);
    if (it == d->begin()) return NAN;
    --it;
    return it->second.empty() ? NAN : it->second.back().c;
  }
  std::vector<std::array<double, 4>> todayBars(const bridge::Share& s, int) override {
    std::vector<std::array<double, 4>> r;
    for (const auto& b : session(s.symbol))
      if (endOf(b) <= now()) r.push_back({b.o, b.h, b.l, b.c});
    return r;
  }
  double openToday(const bridge::Share& s) override {
    const auto& v = session(s.symbol);
    return !v.empty() && endOf(v.front()) <= now() ? v.front().o : NAN;
  }

  // The session's last price (the close's sales), the end of day: day orders cancelled, the day's fills kept.
  double last(const std::string& sym) {
    const auto& v = session(sym);
    for (auto it = v.rbegin(); it != v.rend(); ++it)
      if (endOf(*it) <= now()) return it->c;
    if (closeOf.count(sym) && std::isfinite(closeOf.at(sym))) return closeOf.at(sym);
    // a share with no bars today and outside the day's book (one a check discovered, held on): its last close before
    // (none before: the US replay's value undefined from 26 Feb on)
    if (const auto* s = daysOf(sym))
      for (auto it = s->lower_bound(day); it != s->begin();)
        if (!(--it)->second.empty()) return it->second.back().c;
    return NAN;
  }
  void closeSession() {
    advance();
    barMinute_ = 24 * 60;
    // no closing-auction fill: the paper account never filled one (LSE, 17-18 Dec), and the bridge sends none
    for (auto& t : trades)
      if (live(*t) && t->order.tif != "GTC") t->status = "Cancelled";
    today.clear();
  }
  void startSession(const std::string& d) {
    day = d, done_.clear();
    for (auto& t : trades)  // a good-till-cancelled order works on; its clock from the session's start
      if (live(*t)) t->placedAt = 0;
  }

  // a share's 5-minute sessions, read from the store when first asked (the replay's discovered shares among them)
  const opening::Days* daysOf(const std::string& sym) const {
    auto s = bars.find(sym);
    if (s == bars.end()) {
      const auto t = tickerOf.find(sym);
      if (t == tickerOf.end()) return nullptr;
      s = bars.emplace(sym, bridge::rescan::daysOf(root, market, t->second)).first;
    }
    return s->second.get();
  }

 private:
  std::map<std::string, int> ids_;
  std::map<int, std::string> syms_;
  std::map<std::string, std::size_t> done_;  // symbol -> the bars matched so far this session
  int barMinute_ = -1;                        // the bar being matched (the trades' check)
  const std::vector<Bar> none_;

  static bool live(const T& t) { return t.status == "Submitted" || t.status == "PreSubmitted"; }
  static long long now() { return bridge::clock()().time_since_epoch().count(); }
  long long at(int minute) const {
    const auto local = local_days{std::chrono::year_month_day{std::chrono::year{std::stoi(day.substr(0, 4))}, std::chrono::month{unsigned(std::stoi(day.substr(5, 2)))},
                                                                std::chrono::day{unsigned(std::stoi(day.substr(8, 2)))}}} +
                       minutes(minute);
    return floor<seconds>(zone->to_sys(local, choose::earliest)).time_since_epoch().count();
  }
  long long endOf(const Bar& b) const { return at(b.minute + 5); }
  const std::vector<Bar>& session(const std::string& sym) const {
    const auto* d = daysOf(sym);
    const auto it = d ? d->find(day) : opening::Days::const_iterator{};
    return !d || it == d->end() ? none_ : it->second;
  }
  void fill(T& t, double qty, double px) {
    if (!(qty > 0)) return;
    t.filled += qty;
    if (t.filled >= t.order.qty - 1e-9) t.status = "Filled";
    bridge::Fill f;
    f.share = t.share, f.side = t.order.action == "BUY" ? "BOT" : "SLD", f.shares = qty, f.price = px, f.ref = t.order.ref, f.permId = t.id;
    f.execId = std::to_string(fillList.size() + 1), f.time = day;
    fillList.push_back(f), today.push_back(f);
    const double value = qty * px, c = value * (costOf.count(t.share.symbol) ? costOf.at(t.share.symbol) : 0.0) / 2;
    details.push_back({barMinute_, t.placedMin, t.order.parentId, t.order.type, c});
    cash += (t.order.action == "BUY" ? -value : value) - c, costs += c;
    // as IBKR: a bracket's leg that fills, even in part, cuts its other legs by as much (filled, it cancels them; they
    // never sell more than was bought: the replay sold MOON twice, 10 Feb, its take-profit 1228 of 1927 and then its
    // stop all 1927); an OCA group's order (ocaType 1, cancel with block) cancels the others at its first fill
    for (auto& u : trades) {
      if (u.get() == &t || !live(*u)) continue;
      if (t.order.parentId != 0 && u->order.parentId == t.order.parentId) {
        u->order.qty = std::max(u->filled, u->order.qty - qty);
        if (t.status == "Filled" || u->order.qty - u->filled < 1e-9) u->status = "Cancelled";
      }
      if (!t.order.ocaGroup.empty() && u->order.ocaGroup == t.order.ocaGroup) u->status = "Cancelled";
    }
  }
  bool active(const T& t) const {  // a bracket's leg works once its buy has filled
    if (t.order.parentId == 0) return true;
    for (const auto& p : trades)
      if (p->id == t.order.parentId) return p->status == "Filled";
    return true;
  }
  // Every bar finished by now matched against the orders working through it.
  void advance() {
    for (auto& [sym, days] : bars) {
      const auto& v = session(sym);
      std::size_t& k = done_[sym];
      for (; k < v.size() && endOf(v[k]) <= now(); ++k) {
        const Bar& b = v[k];
        const long long start = at(b.minute);
        barMinute_ = b.minute;
        for (auto& tp : trades) {
          T& t = *tp;
          if (t.share.symbol != sym || !live(t) || !active(t) || t.placedAt > start) continue;
          if (t.order.tif == "GTD" && !t.order.goodTill.empty() && k > 0) {  // an auction order: the opening auction only
            t.status = "Cancelled";
            continue;
          }
          // never more than the bar traded: an opening print of 2 shares fills 2 of an order's shares, not all of them
          const double left = t.order.qty - t.filled, cap = std::min(left, std::floor(part * b.v));
          const auto& o = t.order;
          // a limit the bar opens through fills at the open (at most the bar's volume); else only on the shares the bar
          // traded beyond it (its volume spread evenly over its range): a low or a high that only touches the limit
          // trades nothing there (the order rests behind the queue), as the engine learns and backtests it
          const auto beyond = [&](double x, bool under) {
            if (!(b.h > b.l)) return 0.0;
            return std::min(left, std::floor(part * b.v * (under ? std::min(b.h, x) - b.l : b.h - std::max(b.l, x)) / (b.h - b.l)));
          };
          if (o.action == "BUY" && o.type == "LMT" && b.o <= o.limit) fill(t, cap, b.o);
          else if (o.action == "BUY" && o.type == "LMT" && b.l < o.limit) fill(t, beyond(o.limit, true), o.limit);
          else if (o.action == "BUY" && o.type == "MKT") fill(t, cap, b.o);
          else if (o.action == "SELL" && o.type == "STP" && b.l <= o.aux) fill(t, left, std::min(o.aux, b.o));
          else if (o.action == "SELL" && o.type == "LMT" && b.o >= o.limit) fill(t, cap, b.o);
          else if (o.action == "SELL" && o.type == "LMT" && b.h > o.limit) fill(t, beyond(o.limit, false), o.limit);
          else if (o.action == "SELL" && o.type == "MKT") fill(t, left, b.o);
        }
      }
    }
  }
};

std::string arg(const std::vector<std::string>& a, const std::string& k, const std::string& d = "") {
  for (std::size_t i = 0; i + 1 < a.size(); ++i)
    if (a[i] == "--" + k) return a[i + 1];
  return d;
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string> a(argv + 1, argv + argc);
  const std::string market = arg(a, "market"), booksDir = arg(a, "books"), ix = arg(a, "intraday"), csv = arg(a, "csv"), from = arg(a, "from"), to = arg(a, "to"),
                    out = arg(a, "out");
  const double capital = std::atof(arg(a, "capital", "1000").c_str());
  const int slots = std::max(1, std::atoi(arg(a, "slots", "10").c_str()));
  if (market.empty() || booksDir.empty() || ix.empty() || csv.empty()) die("usage: ofm_replay --market UK --books DIR --intraday ROOT --csv stocks.csv [--from day] [--capital N] [--slots K] [--out days.csv]");
  if (!bridge::marketOpen().count(market)) die("no market " + market);
  // the sessions (the daily bars' dates), each traded from the book of the session before; the market's shares
  std::vector<std::string> days;
  std::set<std::string> tickers;
  {
    std::ifstream in(csv);
    std::string l;
    std::getline(in, l);
    std::set<std::string> ds;
    while (std::getline(in, l))
      if (l.size() >= 10) {
        ds.insert(l.substr(0, 10));
        const auto z = l.find(',', 11);
        if (z != std::string::npos) tickers.insert(l.substr(11, z - 11));
      }
    days.assign(ds.begin(), ds.end());
  }
  std::map<std::string, ojson> books;
  for (const auto& e : fs::directory_iterator(booksDir))
    if (e.path().extension() == ".json") books[e.path().stem().string()] = ojson::parse(std::ifstream(e.path()));
  Sim sim;
  sim.zone = locate_zone(bridge::marketOpen().at(market).zone);
  sim.part = std::clamp(std::atof(arg(a, "participation", "1").c_str()), 1e-6, 1.0);
  sim.root = ix, sim.market = market;
  const auto symOf = [&](const std::string& tk) { return bridge::ibSymbol(tk.substr(tk.find(':') == std::string::npos ? 0 : tk.find(':') + 1), market); };
  for (const auto& tk : tickers) sim.tickerOf[symOf(tk)] = tk;  // every share of the market: its bars loaded when first asked for
  const auto& mo = bridge::marketOpen().at(market);
  const int open = mo.hour * 60 + mo.minute, len = bridge::sessionMinutes(market);
  const fs::path state = fs::temp_directory_path() / ("ofm-replay-" + market + "-" + std::to_string(::getpid()) + ".json");
  fs::remove(state);
  const double total = capital * slots;  // the book's money: its slots' amounts
  double value = total;
  std::vector<std::pair<std::string, double>> daily;
  std::vector<std::size_t> withBars;  // each session's orders with bars
  std::size_t buys = 0, sells = 0, sessions = 0, noBars = 0;
  // the rescan's sessions: the CSV's rows by date (each session's folder gets those before it)
  const std::string rescanArgs = arg(a, "rescan"), lc = arg(a, "learn-cache");
  // the sessions a share's opening is learnt from: the engine's half-life (its --param halflife=N in the rescan's
  // arguments), as the scan learns it
  std::size_t openingSessions = 60;
  if (!rescanArgs.empty())
    for (const auto& x : ojson::parse(std::ifstream(rescanArgs)).get<std::vector<std::string>>())
      if (x.rfind("halflife=", 0) == 0) openingSessions = std::size_t(std::max(2, std::atoi(x.c_str() + 9)));
  const int every = std::max(5, std::atoi(arg(a, "every", "5").c_str()));
  std::string header;
  std::vector<std::pair<std::string, std::string>> rows;  // date, line
  if (!rescanArgs.empty()) {
    if (lc.empty()) die("--rescan needs --learn-cache");
    std::ifstream in(csv);
    std::getline(in, header);
    for (std::string l; std::getline(in, l);)
      if (l.size() >= 10) rows.push_back({l.substr(0, 10), l});
    std::stable_sort(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    setenv("RESCAN_DIR", (fs::temp_directory_path() / ("ofm-replay-rescan-" + std::to_string(::getpid()))).c_str(), 1);
    setenv("OFM_INTRADAY", ix.c_str(), 1);  // the checks learn from their minute on this clone's 5-minute bars (before each session)
  }
  const auto prepare = [&](const std::string& d, const std::string& evening) {  // the session's folder, as the bridge's
    const fs::path dir = fs::path(std::getenv("RESCAN_DIR")) / market / d;
    fs::create_directories(dir);
    {
      std::ofstream f(dir / "stocks.csv");
      f << header << "\n";
      for (const auto& [rd, l] : rows)
        if (rd <= evening) f << l << "\n";
    }
    std::vector<std::string> args = ojson::parse(std::ifstream(rescanArgs)).get<std::vector<std::string>>();
    args.push_back("--csv"), args.push_back("stocks.csv");
    std::ofstream(dir / "args.json") << ojson(args).dump();
    fs::copy_file(fs::path(booksDir) / (evening + ".net"), dir / "net.bin", fs::copy_options::overwrite_existing);
    fs::remove(dir / "lc");
    fs::create_directory_symlink(fs::absolute(lc), dir / "lc");
    std::ofstream(dir / "ready") << d;
  };
  const auto setClock = [&](int minute) {  // the session's day at minute (the market's local time)
    bridge::clock() = [t = sim.zone->to_sys(local_days{year_month_day{year{std::stoi(sim.day.substr(0, 4))}, month{unsigned(std::stoi(sim.day.substr(5, 2)))},
                                                                     day{unsigned(std::stoi(sim.day.substr(8, 2)))}}} + minutes(minute), choose::earliest)] {
      return floor<seconds>(t);
    };
  };
  const auto run = [&](const std::string& action, const ojson& bk, int minute) {
    setClock(minute);
    bridge::Holds h(sim, market, action, state, capital, sim.day);
    if (!rescanArgs.empty() && action == "protect" && (minute - open) % every == 0) {
      h.setRescan([&](const bridge::rescan::Bars& b, const std::map<std::string, long long>& held) {
        auto r = bridge::rescan::run(market, sim.day, b, held);
        // a share a check discovers trades at the round trip its check gave it (the day's book has only its own
        // shares': the replays' discovered shares traded free before, 22 Dec)
        if (r.is_object() && r.contains("orders") && r["orders"].is_array())
          for (const auto& o : r["orders"])
            if (o.contains("cost") && o["cost"].is_number()) sim.costOf.emplace(symOf(o.value("ticker", "")), o["cost"].get<double>());
        return r;
      });
      h.setUniverse([&] { return bridge::rescan::universe(market, sim.day); });
    }
    const std::string last = h.run(bk);
    if (std::getenv("OFM_REPLAY_LOG") && !h.lines().empty()) std::cerr << sim.day << " " << minute / 60 << ":" << minute % 60 << " " << last << "\n";
  };
  for (std::size_t x = 1; x < days.size(); ++x) {
    const std::string& d = days[x];
    if (!from.empty() && d < from) continue;
    if (!to.empty() && d > to) break;
    const auto bk = books.find(days[x - 1]);
    if (bk == books.end()) continue;
    sim.startSession(d);
    std::size_t covered = 0;
    for (const auto& o : bk->second.value("orders", ojson::array())) {
      const std::string sym = symOf(o.value("ticker", ""));
      sim.closeOf[sym] = o.value("close", NAN), sim.costOf[sym] = o.value("cost", 0.0);
      bool has = false;
      if (const auto* s = sim.daysOf(sym)) has = s->count(d) > 0;
      noBars += !has, covered += has;
    }
    if (!rescanArgs.empty()) prepare(d, days[x - 1]);
    std::size_t before = sim.fillList.size();
    {  // the book's money, as the scan gives it the bridge (its budget): no buy beyond it
      ojson b = bk->second;
      b["budget"] = {{"total", total}};
      for (const char* k : {"orders", "watch"})  // each share's opening, learnt from its bars before the session (as the scan adds it)
        if (b.contains(k) && b[k].is_array())
          for (auto& o : b[k]) {
            const std::string tk = o.value("ticker", "");
            const auto* s = sim.daysOf(symOf(tk));
            if (!s) continue;
            const auto w = opening::of(*s, d, openingSessions);
            if (w.until >= 0) o["openUntil"] = opening::hhmm(w.until), o["openDrop"] = w.drop;
          }
      run("place", b, open - 15);
    }
    for (int m = open + 5; m < open + len - 10; m += 5) run("protect", ojson(), m);
    run("close", ojson(), open + len - 10);
    setClock(open + len);  // the session's last bars: the close step's sales at market (and day limits) fill on them
    sim.closeSession();
    run("record", ojson(), open + len + 30);
    if (!rescanArgs.empty() && !std::getenv("OFM_REPLAY_KEEP")) fs::remove_all(fs::path(std::getenv("RESCAN_DIR")) / market / d);
    for (std::size_t k = before; k < sim.fillList.size(); ++k) (sim.fillList[k].side == "BOT" ? buys : sells) += 1;
    double held = 0;
    for (const auto& p : sim.positions()) {
      double px = sim.last(p.share.symbol);
      if (!std::isfinite(px)) {  // no price in the store at all: at what it cost (said: one undefined made the whole year so)
        std::cerr << "replay " << market << " " << d << ": " << p.share.symbol << " held (" << p.qty << ") without a price: valued at its cost\n";
        px = p.avgCost;
      }
      held += p.qty * px / (market == "UK" ? 100.0 : 1.0);
    }
    const double now = total + sim.cash / (market == "UK" ? 100.0 : 1.0) + held;
    daily.push_back({d, now / value - 1}), withBars.push_back(covered), value = now, ++sessions;
  }
  if (std::getenv("OFM_REPLAY_LOG"))
    for (const auto& t : sim.trades)
      std::cerr << "order " << t->id << " " << t->share.symbol << " " << t->order.action << " " << t->order.type << " " << t->order.qty << " lim " << t->order.limit << " aux "
                << t->order.aux << " " << t->order.tif << " parent " << t->order.parentId << " oca " << t->order.ocaGroup << " " << t->order.ref << " " << t->status << " filled " << t->filled << "\n";
  fs::remove(state);
  const auto stats = [&](std::size_t a0, std::size_t a1) {
    double s = 0, s2 = 0, lg = 0;
    for (std::size_t k = a0; k < a1; ++k) s += daily[k].second, s2 += daily[k].second * daily[k].second, lg += std::log1p(daily[k].second);
    const double n = double(a1 - a0), m = n ? s / n : 0, sd = n ? std::sqrt(std::max(0.0, s2 / n - m * m)) : 0;
    char b[96];
    std::snprintf(b, sizeof b, "%+.1f%% a year, Sharpe %.2f", n ? 100 * std::expm1(lg * 252 / n) : 0.0, sd > 0 ? m / sd * std::sqrt(252.0) : 0.0);
    return std::string(b);
  };
  const std::size_t h = daily.size() / 2;
  std::printf("replay %s: %zu sessions, %zu buys and %zu sales filled, costs %.0f; orders without bars that session: %zu\n", market.c_str(), sessions, buys, sells,
              sim.costs / (market == "UK" ? 100.0 : 1.0), noBars);
  if (daily.size() >= 2)
    std::printf("replay %s: %s .. %s | %s .. %s: %s | %s | whole %s\n", market.c_str(), daily.front().first.c_str(), daily[h - 1].first.c_str(), daily[h].first.c_str(),
                daily.back().first.c_str(), stats(0, h).c_str(), stats(h, daily.size()).c_str(), stats(0, daily.size()).c_str());
  if (const std::string fl = arg(a, "fills"); !fl.empty()) {  // every fill: the trades' check
    std::ofstream f(fl);
    f << "day,symbol,side,qty,price,ref,minute,type,placed,leg,cost\n";
    for (std::size_t k = 0; k < sim.fillList.size(); ++k) {
      const auto& x = sim.fillList[k];
      const auto& e = sim.details[k];
      f << x.time << "," << x.share.symbol << "," << x.side << "," << x.shares << "," << x.price << "," << x.ref << "," << e.minute << "," << e.type << "," << e.placed << ","
        << (e.parent ? "child" : "parent") << "," << e.cost << "\n";
    }
  }
  if (!out.empty()) {
    std::ofstream f(out);
    f << "date,ret,bars\n";
    for (std::size_t k = 0; k < daily.size(); ++k) f << daily[k].first << "," << daily[k].second << "," << withBars[k] << "\n";
  }
  return 0;
}
