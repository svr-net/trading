// End to end: the live PSAR session (include/intraday/session.hpp, the loop apps/ofm_bridge runs on IBKR) through a
// whole simulated day. The venue streams the fixture's 5-minute bars of 1 Dec 2026 (tests/psar) on a simulated clock,
// fills a market buy at the bar's open, sells a stop when a bar reaches it (at its level, or the open below it), and
// sends each order's status as IBKR does. Checked against a reference walk written apart from the session (the
// kernels' own functions over the same bars):
//   each buy at the open after a bar whose SAR (the volatility state's period) turned up, never more than the slots,
//   never a share its stop sold that day;
//   each stop where the reference puts it, bar by bar (the SAR's level for the bar, on the price ticks), and each sale
//   at the bar and price the reference finds;
//   the state file at the end: what is held, what was sold;
//   the same day stopped at 11:00 and started again from the state file (a restart), with the connection lost at
//   12:00, and with one share's bars refused: the same trades (the refused share never bought).
//   session_check [fixture dir]
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "intraday/session.hpp"

using namespace psar;

namespace {

int bad = 0;
void expect(bool ok, const std::string& what) {
  std::printf("%s: %s\n", what.c_str(), ok ? "OK" : "FAILED");
  bad += !ok;
}

long long epochNY(const std::string& hhmm) {  // 1 Dec 2026, New York (UTC-5)
  std::tm t{};
  t.tm_year = 126, t.tm_mon = 11, t.tm_mday = 1, t.tm_hour = std::stoi(hhmm.substr(0, 2)), t.tm_min = std::stoi(hhmm.substr(3, 2));
  return (long long)timegm(&t) + 5 * 3600;
}
double tick(double x) { return std::floor(x * 100 + 1e-9) / 100; }

struct Trade {
  std::string ticker, side;
  long long at;  // the bar's start
  double price, qty;
  bool operator==(const Trade& o) const { return ticker == o.ticker && side == o.side && at == o.at && std::fabs(price - o.price) < 1e-9 && qty == o.qty; }
};

// The simulated market and broker. Its clock moves only in wait().
class Sim : public Venue, public Orders {
 public:
  std::map<std::string, std::vector<std::pair<long long, Bar>>> bars;
  long long ms = 0;
  long long dropAt = 0;            // the connection lost once at this time (0: never)
  std::string refuse;              // this ticker's bars refused
  std::vector<Trade> trades;
  std::map<std::string, std::vector<std::pair<long long, double>>> stops;  // ticker -> (bar start, the stop working in it)
  std::vector<std::string> said;
  bool up = false;

  struct O {
    int id, parent;
    std::string ticker, type;
    double qty, level;
    std::string status = "Submitted";
  };
  std::map<int, O> ords;
  std::map<std::string, double> pos;

  long long now() override { return ms / 1000; }
  void wait(int w) override {
    const long long before = now();
    ms += w;
    for (long long s = before + 1; s <= now(); ++s) second(s);
  }
  bool connected() override { return up; }
  bool connect() override {
    up = true;
    streams_.clear();
    return true;
  }
  std::vector<bool> qualify(const std::vector<std::string>& ts) override { return std::vector<bool>(ts.size(), true); }
  int stream(const std::string& t, std::function<void(long long, const Bar&)> sink) override {
    const int id = ++next_;
    streams_[id] = {t, std::move(sink), 0};
    if (t == refuse) errors_[id] = "162: no market data permissions";
    else deliver(streams_[id]);
    return id;
  }
  void unstream(int id) override { streams_.erase(id); }
  std::string streamError(int id) override { return errors_.count(id) ? errors_[id] : ""; }
  void onOrder(std::function<void(int, const std::string&, double)> s) override { sink_ = std::move(s); }
  std::map<std::string, double> held() override {
    std::map<std::string, double> h;
    for (const auto& [t, q] : pos)
      if (q > 0) h[t] = q;
    return h;
  }
  std::set<int> working() override {
    std::set<int> w;
    for (const auto& [id, o] : ords)
      if (o.status == "Submitted" || o.status == "PreSubmitted") w.insert(id);
    return w;
  }
  Orders& orders() override { return *this; }
  void say(const std::string& l) override { said.push_back(l); }

  double round(const std::string&, double level) override { return tick(level); }
  std::pair<int, int> bracket(const std::string& t, double qty, double stop) override {
    const int b = ++next_, s = ++next_;
    ords[b] = {b, 0, t, "MKT", qty, 0};
    ords[s] = {s, b, t, "STP", qty, stop, "PreSubmitted"};  // a child: working once its parent fills
    return {b, s};
  }
  int stop(const std::string& t, double qty, double stop) override {
    const int s = ++next_;
    ords[s] = {s, 0, t, "STP", qty, stop};
    return s;
  }
  bool moveStop(const std::string&, int id, double stop) override {
    if (!ords.count(id)) return false;
    ords[id].level = stop;
    return true;
  }
  void cancel(int id) override {
    if (ords.count(id) && ords[id].status != "Filled") status(ords[id], "Cancelled", 0);
  }

 private:
  struct S {
    std::string ticker;
    std::function<void(long long, const Bar&)> sink;
    std::size_t sent;
  };
  std::map<int, S> streams_;
  std::map<int, std::string> errors_;
  std::function<void(int, const std::string&, double)> sink_;
  int next_ = 500;

  void status(O& o, const std::string& st, double filled) {
    o.status = st;
    if (sink_) sink_(o.id, st, filled);
  }
  void deliver(S& s) {  // the bars begun by now, the forming one included (as IBKR streams them)
    const auto& v = bars[s.ticker];
    while (s.sent < v.size() && v[s.sent].first <= now()) s.sink(v[s.sent].first, v[s.sent].second), ++s.sent;
  }
  // a second of the market: the connection lost once; a market buy filled at the forming bar's open; at each bar's
  // end, the stops working in it reached or not
  void second(long long t) {
    if (dropAt && t == dropAt) up = false, streams_.clear();
    for (auto& [id, o] : ords) {
      if (o.type != "MKT" || o.status != "Submitted") continue;
      const auto& v = bars[o.ticker];
      for (const auto& [s, b] : v)
        if (s <= t && t < s + 300) {
          trades.push_back({o.ticker, "buy", s, b.o, o.qty});
          pos[o.ticker] += o.qty;
          status(o, "Filled", o.qty);
          for (auto& [cid, c] : ords)
            if (c.parent == id && c.status == "PreSubmitted") c.status = "Submitted";
        }
    }
    if (t % 300 == 0) {
      const long long s = t - 300;  // the bar that just ended
      for (auto& [id, o] : ords) {
        if (o.type != "STP" || o.status != "Submitted") continue;
        for (const auto& [st, b] : bars[o.ticker]) {
          if (st != s) continue;
          stops[o.ticker].push_back({s, o.level});
          // a buy filled in this bar: the stop works from its open on (the bar walked as the backtest walks it)
          const double from = b.o;
          if (std::isfinite(hit(b, from, o.level, 0))) {
            const double px = std::min(b.o, o.level);
            trades.push_back({o.ticker, "sell", s, px, o.qty});
            pos[o.ticker] -= o.qty;
            status(o, "Filled", o.qty);
          }
        }
      }
    }
    if (up)
      for (auto& [id, s] : streams_) deliver(s);
  }
};

// The reference: the plan's state carried over the day's bars with the kernels' own functions, apart from the session.
// The turns up at each bar (the volatility state's period), and for a buy at a bar's open after a turn, its stop
// for each bar on (on the ticks) and the bar and price it sells at.
struct Ref {
  std::vector<State> after;  // the state after each bar
  std::vector<char> turned;
  std::vector<std::pair<long long, Bar>> bars;
  Ref(const Plan& p, const Plan::Share& s, const std::vector<std::pair<long long, Bar>>& b) : bars(b) {
    State st = s.state;
    for (const auto& [t, x] : b) {
      advance(st, x);
      after.push_back(st);
      turned.push_back(st.vstate >= 0 && st.turn[p.periods[std::size_t(st.vstate)]]);
    }
  }
  // bought at bar k's open after the turn at bar k - 1 with the offset: the stops bar by bar; the sale (bar, price)
  std::pair<std::vector<double>, std::pair<long long, double>> walk(const Plan& p, std::size_t k, double off) const {
    const State& at = after[k - 1];
    Sar z = at.upAt(p.periods[std::size_t(at.vstate)]);
    std::vector<double> lv;
    for (std::size_t j = k; j < bars.size(); ++j) {
      const State& s = after[j - 1];
      const double sar = nextSar(z, s), stop = tick(stopLevel(sar, off, s));
      lv.push_back(stop);
      const Bar& b = bars[j].second;
      if (std::isfinite(hit(b, b.o, stop, 0))) return {lv, {bars[j].first, std::min(b.o, stop)}};
      carry(z, sar, b);
    }
    return {lv, {0, 0}};
  }
};

struct Run {
  std::vector<Trade> trades;
  std::map<std::string, std::vector<std::pair<long long, double>>> stops;
  json state;
  std::vector<std::string> said;
};

Run day(const Plan& plan, const std::map<std::string, std::vector<std::pair<long long, Bar>>>& bars, const std::string& dir, long long restartAt,
        long long dropAt, const std::string& refuse) {
  const auto be = strat::backends().at("threads")();
  Sim v;
  v.bars = bars, v.dropAt = dropAt, v.refuse = refuse;
  const long long open = epochNY("09:30"), close = epochNY("16:00");
  v.ms = (open - 300) * 1000;
  const std::string state = dir + "/state.json";
  std::filesystem::remove(state);
  SessionOptions o;
  o.open = open, o.statePath = state;
  for (long long until : {restartAt ? restartAt : close + 600, close + 600}) {
    if (v.now() >= close + 600) break;
    Book book(plan, "2026-12-01");
    if (std::filesystem::exists(state)) book.restore(json::parse(std::ifstream(state)));
    o.until = until;
    v.up = false;
    runSession(v, book, o, *be);
  }
  return {v.trades, v.stops, json::parse(std::ifstream(state)), v.said};
}

}  // namespace

int main(int argc, char** argv) {
  const std::string dir = argc > 1 ? argv[1] : "tests/psar";
  json pj, bj;
  {
    std::ifstream f(dir + "/plan-US.json");
    if (!f) { std::cerr << "no " << dir << "/plan-US.json\n"; return 2; }
    f >> pj;
    std::ifstream(dir + "/bars-US.json") >> bj;
  }
  const Plan plan = planOf(pj);
  std::map<std::string, std::vector<std::pair<long long, Bar>>> bars;
  for (const auto& [t, rows] : bj.items())
    for (const auto& r : rows)
      bars[t].push_back({epochNY(r[0].get<std::string>()), Bar{r[1].get<double>(), r[2].get<double>(), r[3].get<double>(), r[4].get<double>(), r[5].get<double>()}});
  const std::string work = (std::filesystem::temp_directory_path() / "psar-session-check").string();
  std::filesystem::create_directories(work);

  const Run a = day(plan, bars, work, 0, 0, "");
  int buys = 0, sells = 0;
  for (const auto& t : a.trades) (t.side == "buy" ? buys : sells)++;
  std::printf("the day: %d buys, %d sales\n", buys, sells);
  expect(buys >= 2, "bought at the turns");

  // every buy: at the open after a reference turn, within the slots, never a share its stop sold that day; every
  // stop and sale where the reference puts them
  std::map<std::string, Ref> refs;
  std::map<std::string, std::size_t> ix;
  for (std::size_t i = 0; i < plan.shares.size(); ++i) refs.emplace(plan.shares[i].ticker, Ref(plan, plan.shares[i], bars[plan.shares[i].ticker])), ix[plan.shares[i].ticker] = i;
  bool atTurns = true, inSlots = true, noRebuy = true, stopsSame = true, salesSame = true;
  std::map<std::string, double> held;
  std::set<std::string> sold;
  for (std::size_t n = 0; n < a.trades.size(); ++n) {
    const Trade& t = a.trades[n];
    const Ref& r = refs.at(t.ticker);
    if (t.side == "sell") { held.erase(t.ticker), sold.insert(t.ticker); continue; }
    std::size_t k = 0;
    while (k < r.bars.size() && r.bars[k].first != t.at) ++k;
    if (k == 0 || k >= r.bars.size() || !r.turned[k - 1]) atTurns = false;
    if (sold.count(t.ticker)) noRebuy = false;
    held[t.ticker] = t.qty;
    if (held.size() > plan.slots) inSlots = false;
    // the offset the plan gives that cell
    const State& s = r.after[k - 1];
    const double off = OFF[plan.buy[plan.periods[std::size_t(s.vstate)]][std::size_t(s.cell)].second];
    const auto [lv, sale] = r.walk(plan, k, off);
    const auto& got = a.stops.count(t.ticker) ? a.stops.at(t.ticker) : std::vector<std::pair<long long, double>>{};
    std::size_t m = 0;
    for (const auto& [at, level] : got) {
      if (at < t.at || (sale.first && at > sale.first)) continue;
      if (m >= lv.size() || std::fabs(level - lv[m]) > 1e-9) stopsSame = false;
      ++m;
    }
    bool found = !sale.first;
    for (std::size_t q = n + 1; q < a.trades.size(); ++q)
      if (a.trades[q].ticker == t.ticker && a.trades[q].side == "sell") { found = a.trades[q].at == sale.first && std::fabs(a.trades[q].price - sale.second) < 1e-9; break; }
    if (!found) salesSame = false;
  }
  expect(atTurns, "every buy at the open after a bar whose SAR turned up");
  expect(inSlots, "never more held than the slots");
  expect(noRebuy, "no share bought again the day its stop sold it");
  expect(stopsSame, "every stop working where the reference puts it, bar by bar");
  expect(salesSame, "every sale at the bar and price the reference finds");
  bool stateOk = true;
  for (const auto& t : sold) stateOk = stateOk && a.state["sold"].contains(t);
  for (const auto& [t, q] : held) stateOk = stateOk && a.state["positions"].contains(t) && a.state["positions"][t]["qty"].get<double>() == q;
  expect(stateOk && a.state["positions"].size() == held.size(), "the state file at the end: what is held and what was sold");

  const Run b = day(plan, bars, work, epochNY("11:00"), 0, "");
  expect(b.trades == a.trades, "stopped at 11:00 and started again from the state file: the same trades");
  const Run c = day(plan, bars, work, 0, epochNY("12:00"), "");
  bool reconnected = false;
  for (const auto& l : c.said) reconnected = reconnected || l.find("connecting again") != std::string::npos;
  expect(reconnected && c.trades == a.trades, "the connection lost at 12:00, connected again: the same trades");
  const Run d = day(plan, bars, work, 0, 0, "AAA");
  bool aaa = false;
  for (const auto& t : d.trades) aaa = aaa || t.ticker == "AAA";
  bool said = false;
  for (const auto& l : d.said) said = said || l.find("AAA: its bars refused") != std::string::npos;
  expect(!aaa && said && !d.trades.empty(), "one share's bars refused: it is never bought, the others are");
  // a restart after changes at IBKR while not running: a held share's stop sold it (no status seen), another held
  // share's stop cancelled, a buy that never filled; the session's reconciliation at its start
  {
    const auto be = strat::backends().at("threads")();
    Sim v;
    v.bars = bars;
    const long long open = epochNY("09:30");
    v.ms = (open - 300) * 1000;
    SessionOptions o;
    o.open = open, o.statePath = work + "/state2.json";
    std::filesystem::remove(o.statePath);
    Book b1(plan, "2026-12-01");
    o.until = epochNY("09:50");
    runSession(v, b1, o, *be);
    json st = json::parse(std::ifstream(o.statePath));
    std::vector<std::string> kept;
    for (const auto& [t, x] : st["positions"].items()) kept.push_back(t);
    bool ok = kept.size() == 2;
    if (ok) {
      // the first held share: its stop filled while not running (the venue's books only)
      const std::string sa = kept[0], sc = kept[1];
      for (auto& [id, ord] : v.ords) {
        if (ord.ticker == sa && ord.type == "STP") ord.status = "Filled", v.pos[sa] = 0;
        if (ord.ticker == sc && ord.type == "STP") ord.status = "Cancelled";
      }
      // a buy written as working that the venue never had
      st["pending"]["CCC"] = {{"sar", 1.0}, {"ep", 2.0}, {"af", 0.02}, {"step", 0.02}, {"off", 0.0}, {"qty", 5}, {"buyId", 99999}, {"stopId", 99998}};
      writeState(o.statePath, st);
      Book b2(plan, "2026-12-01");
      b2.restore(json::parse(std::ifstream(o.statePath)));
      v.up = false;
      v.said.clear();
      o.until = epochNY("10:00");
      runSession(v, b2, o, *be);
      const json end = json::parse(std::ifstream(o.statePath));
      bool soldSaid = false, stopAgain = false;
      for (const auto& l : v.said) {
        soldSaid = soldSaid || l.find(sa + ": sold by its stop (while not running)") != std::string::npos;
        stopAgain = stopAgain || l.find(sc + ": stop placed") != std::string::npos;
      }
      ok = soldSaid && end["sold"].contains(sa) && !end["positions"].contains(sa) && stopAgain && end["positions"].contains(sc) && !end["pending"].contains("CCC");
    }
    expect(ok, "a restart: a stop's sale while not running found, a cancelled stop placed again, a buy the venue never had dropped");
  }
  std::filesystem::remove_all(work);
  return bad ? 1 : 0;
}
