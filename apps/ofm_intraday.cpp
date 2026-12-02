// ofm_intraday: the 5-minute PSAR engine, on fused kernels (include/intraday/psar.hpp) run by a back end
// (backends/*.cpp, --backend; every back end the same numbers). A share's 5-minute bars are one continuous series of
// points (the close and the night are just a longer step: the next point opens with the gap).
//
// The indication is the Parabolic SAR (the acceleration's step, up to ten times it; its period, learnt): when it turns up at a
// point, a buy at the next point's open; the trade's stop is the SAR, moved at every point (every 5-minute check)
// as it trails the price and speeds up with the trend, plus a learnt offset. Nothing else sells it: no take-profit,
// no time limit, no close.
//
// What is learnt (walk-forward: a past trade counts once its stop has sold it, after that day's close), per state
// at the turn (a cell):
//   whether to buy: the past trades' mean after the trade's round trip, shrunk toward 0 (as if --shrink more trades
//   made 0): bought when positive (IBKR's commissions, taxes and fees at the order's amount and --slip basis points a
//   side, for the part of the slot the order fills: at most a fifth of the share's mean 5-minute traded value);
//   the stop's offset from the SAR, in the share's current 5-minute volatility (-1, -0.5, +0.5 or +1; 0: the SAR):
//   another offset only when it beat the SAR's own stop on the same past trades (a paired t of at least --t), the
//   one that beat it most; else the SAR. No choice among many noisy estimates: the SAR holds unless shown worse.
// --learn 0: every turn bought (slots allowing), the SAR as the stop.
// The SAR's period of risk (its acceleration's step: 0.02 Wilder's, 0.01, 0.005, 0.002, 0.001, 0.0005; slower gives a
// trade more room and time), learnt from volatility: for each volatility state at the turn (the share's 5-minute
// volatility, 4 levels, and that against its longer average, 3), the one in use (Wilder's at first) until another's
// past trades from that state made more after costs for each 5-minute point a slot was held, by a t of at least --t
// against it (--period i: fixed). Volatility-state periods, US, last 351 days: +4.9% a year (Sharpe 0.45, max drawdown
// 15.1%, 359 trades, +0.29% a trade before costs, +0.07% after); without the per-state buy rule (--learn 0) -32.7%.
//
// The backtests (2 Dec 2026, US 537 shares, after costs; most shares have 5-minute bars only for the last year, so the
// last 351 days): every turn bought, Wilder's period -96% a year (+0.01% a trade before costs, 0.22% costs); fixed
// periods 0.002 -2%, 0.001 +29.9% (Sharpe 1.24, 975 trades, +0.43% before costs), 0.0005 -1%: the slow periods earn
// their costs or near them, but only one of them clearly, so 0.001's figure is partly luck. UK (89 thin shares): no
// slow period beats Wilder's, nothing bought with the learnt rule.
//
//   ofm_intraday --market UK --bars DIR[,DIR] [--slots 5] [--capital 6000] [--warmup 60] [--shrink 300] [--t 2]
//                [--period -1] [--window 250] [--learn 1] [--slip 10] [--stamp-free aim.txt] [--backend threads]
//                [--json out.json] [--trades out.csv] [--plan plan.json]
//   ofm_intraday --live plan.json --in today.json --out step.json
//   ofm_intraday --check
//
// --plan: what the live step goes on from: the learnt choices (each volatility state's period; per period and cell
// the buy's value before costs and the stop's offset) and each share's running state after its last bar.
// --live: the bridge's 5-minute check (tools/ibkr: Psar.java). In: {"day", "bars": {ticker: [[o,h,l,c,v], ...]} (the
// day's finished bars), "positions": {ticker: {"sar","ep","af","step","off","applied"}} (applied: the day's bars its
// SAR has taken), "held": n (slots taken), "buyable": [the tickers that may be bought: their last bar the latest], "states": true
// (each share's state, for the checks)}. Out: each position's stop for the next bar
// and its SAR carried over the new bars (sold: its stop reached on a finished bar), and the buys: the shares whose
// SAR turned up at their last bar (the plan's last bar before the day's first), valued after the round trip, best
// first, as many as free slots, each with its shares, its stop and its SAR; and how near each share's SAR is to
// turning up ("near", in volatilities). The same kernels as the backtest.
//
// State at a point (after a bar's close): the moves over the last 1, 6, 24 and 96 points, each in the share's current
// 5-minute volatility (times the square root of the points), and that volatility against its longer average. The
// volatility: an average of each bar's squared log range (Parkinson) and squared gap from the last close, the short one
// with a half-life of 24 points, the long one of 500. A bar is walked along its likely path (an up bar open, low, high,
// close; a down bar open, high, low, close; its open reached from the last close, so a gap fills at the open); a stop
// sells at its level less 0.1 of the volatility.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "intraday/psar.hpp"
#include "strategy/backend.hpp"

namespace fs = std::filesystem;
using namespace psar;
using json = nlohmann::json;

namespace {

[[noreturn]] void die(const std::string& w) {
  std::cerr << "ofm_intraday: " << w << "\n";
  std::exit(2);
}

std::vector<std::string> split(const std::string& s, char c) {
  std::vector<std::string> v;
  std::string x;
  std::istringstream in(s);
  while (std::getline(in, x, c)) v.push_back(x);
  return v;
}

// A bar as stored (or as the bridge sends it) made whole: a missing open is the last close; high and low hold the
// open and close. False: not a bar.
bool clean(Bar& b, double prev) {
  if (!std::isfinite(b.o) || b.o <= 0) b.o = std::isfinite(prev) ? prev : b.c;
  if (!(b.h > 0 && b.l > 0 && b.c > 0 && b.o > 0)) return false;
  b.h = std::max({b.h, b.o, b.c}), b.l = std::min({b.l, b.o, b.c});
  return true;
}

// A share: its bars as one series, each bar's day, the days' spans and usual traded value, and its sweep.
struct Share {
  std::string ticker;
  bool stampFree = true;
  std::map<std::string, std::vector<Bar>> raw;  // date -> bars (loading)
  std::vector<Bar> bars;
  std::vector<std::size_t> day;
  std::map<std::size_t, std::pair<std::size_t, std::size_t>> span;  // day -> its bars [from, to)
  std::map<std::size_t, double> usual;                                // day -> mean 5-minute traded value before it
  double usualNext = 0;                                               // the same after the last day
  Swept w;
};

// Every turn's trade (each offset), joining the library after the day the last offset sold.
struct Done {
  std::size_t period, cell, vs, last;
  std::array<double, NO> r;
  double net, points;  // net: the SAR's own stop after the round trip (NaN: no size), held `points`
};

// What is learnt per cell: for each offset the trades, the sum of their returns, and against the SAR's own stop on
// the same trades the sum and sum of squares of the differences.
struct Lib {
  std::vector<double> n, s, d, d2;
  Lib() : n(NCELL * NO, 0), s(NCELL * NO, 0), d(NCELL * NO, 0), d2(NCELL * NO, 0) {}
  void add(std::size_t c, const std::array<double, NO>& r) {
    for (std::size_t o = 0; o < NO; ++o) {
      const std::size_t q = c * NO + o;
      n[q] += 1, s[q] += r[o], d[q] += r[o] - r[0], d2[q] += (r[o] - r[0]) * (r[o] - r[0]);
    }
  }
  // the offset for the cell: the SAR's own unless another beat it by a paired t of at least minT (the most)
  std::size_t offset(std::size_t c, double minT) const {
    std::size_t pick = 0;
    double top = 0;
    for (std::size_t o = 1; o < NO; ++o) {
      const std::size_t q = c * NO + o;
      if (n[q] < 30) continue;
      const double m = d[q] / n[q], sd = std::sqrt(std::max(0.0, (d2[q] - n[q] * m * m) / (n[q] - 1))), t = sd > 0 ? m / (sd / std::sqrt(n[q])) : 0;
      if (t >= minT && m > top) top = m, pick = o;
    }
    return pick;
  }
};

struct Pos {
  std::size_t share = SIZE_MAX;  // SIZE_MAX: none
  double entry = 0, frac = 1, cost = 0, mark = 0, off = 0;
  Sar z;
  bool buying = false;  // at the next bar's open
  std::string bought;
  std::size_t points = 0;
};

json num(double x) { return std::isfinite(x) ? json(x) : json(nullptr); }

json stateJson(const State& s) {
  json closes = json::array(), series = json::array();
  for (std::size_t k = std::min(s.n, WIN); k-- > 0;) closes.push_back(s.close(k));  // oldest first
  for (std::size_t p = 0; p < NP; ++p) {
    const auto& e = s.series[p];
    series.push_back({{"up", e.up}, {"sar", e.sar}, {"ep", e.ep}, {"af", e.af}, {"turn", s.turn[p]}});
  }
  const auto bar = [](const Bar& b) { return json{b.o, b.h, b.l, b.c}; };
  return {{"n", s.n}, {"vs", s.vs}, {"vl", s.vl}, {"sigma", s.sigma}, {"closes", closes}, {"last", bar(s.last)}, {"before", bar(s.before)},
          {"cell", s.cell}, {"vstate", s.vstate}, {"sar", series}};
}

State stateOf(const json& j) {
  State s;
  s.n = j.at("n").get<std::size_t>(), s.vs = j.at("vs").get<double>(), s.vl = j.at("vl").get<double>(), s.sigma = j.at("sigma").get<double>();
  const auto& c = j.at("closes");
  for (std::size_t k = 0; k < c.size(); ++k) s.closes[(s.n - c.size() + k) % WIN] = c[k].get<double>();
  const auto bar = [](const json& b) { return Bar{b[0].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>(), 0}; };
  s.last = bar(j.at("last")), s.before = bar(j.at("before"));
  s.cell = j.at("cell").get<long>(), s.vstate = j.at("vstate").get<long>();
  for (std::size_t p = 0; p < NP; ++p) {
    const auto& e = j.at("sar")[p];
    s.series[p] = {e.at("up").get<bool>(), e.at("sar").get<double>(), e.at("ep").get<double>(), e.at("af").get<double>()};
    s.turn[p] = e.at("turn").get<bool>();
  }
  return s;
}

// The live 5-minute step (see the head).
int live(const std::string& planPath, const std::string& inPath, const std::string& outPath) {
  json plan, in;
  {
    std::ifstream f(planPath);
    if (!f) die("no plan " + planPath);
    f >> plan;
  }
  {
    std::ifstream f(inPath);
    if (!f) die("no input " + inPath);
    f >> in;
  }
  const std::string market = plan.at("market").get<std::string>();
  const double capital = plan.at("capital").get<double>(), slipBp = plan.at("slip").get<double>(), money = plan.at("money").get<double>();
  const std::size_t slots = plan.at("slots").get<std::size_t>();
  const auto& periods = plan.at("periods");
  const auto& buy = plan.at("buy");
  const json bars = in.value("bars", json::object()), positions = in.value("positions", json::object());
  std::set<std::string> buyable;
  for (const auto& t : in.value("buyable", json::array())) buyable.insert(t.get<std::string>());
  std::size_t held = in.value("held", std::size_t(0));
  json out{{"market", market}, {"day", in.value("day", "")}, {"plan", plan.at("day")}, {"positions", json::object()}, {"buys", json::array()}, {"near", json::object()},
           {"shares", 0}};
  const std::string planDay = plan.at("day").get<std::string>();
  std::vector<std::pair<double, json>> want;
  for (const auto& [t, sj] : plan.at("shares").items()) {
    State s = stateOf(sj.at("state"));
    const json* pj = positions.contains(t) ? &positions.at(t) : nullptr;
    Sar z;
    double off = 0;
    std::size_t applied = 0;
    if (pj) z = {pj->at("sar").get<double>(), pj->at("ep").get<double>(), pj->at("af").get<double>(), pj->at("step").get<double>()},
       off = pj->at("off").get<double>(), applied = pj->value("applied", std::size_t(0));
    bool sold = false, broken = false;
    std::size_t k = 0;
    double prev = s.last.c;
    if (bars.contains(t))
      for (const auto& x : bars.at(t)) {
        Bar b{x[0].is_number() ? x[0].get<double>() : kNaN, x[1].get<double>(), x[2].get<double>(), x[3].get<double>(), x.size() > 4 && x[4].is_number() ? x[4].get<double>() : 0};
        if (!clean(b, prev)) continue;
        if (std::fabs(std::log(b.o / s.last.c)) > 0.5) { broken = true; break; }  // a split or a data error: no trading
        if (pj && k >= applied && !sold) {  // the position's SAR over the bar (its stop at IBKR sold it, if reached)
          const double sar = nextSar(z, s);
          if (std::isfinite(hit(b, prev, stopLevel(sar, off, s), 0))) sold = true;
          else carry(z, sar, b);
        }
        advance(s, b), prev = b.c, ++k;
      }
    if (broken) continue;
    out["shares"] = out["shares"].get<int>() + 1;
    if (in.value("states", false)) out["states"][t] = stateJson(s);  // the checks: the state the plan would have
    if (pj) {
      const double sar = nextSar(z, s);
      out["positions"][t] = {{"stop", stopLevel(sar, off, s)}, {"sold", sold}, {"sar", z.sar}, {"ep", z.ep}, {"af", z.af}, {"step", z.step}, {"off", off}, {"applied", k}};
      continue;
    }
    if (s.cell < 0 || s.vstate < 0) continue;
    const std::size_t P = periods[std::size_t(s.vstate)].get<std::size_t>();
    // how near the SAR is to turning up, in volatilities (down: the reversal level over the close; up: it must turn
    // down first), for the bridge to fetch the nearest shares first
    const auto& e = s.series[P];
    out["near"][t] = (e.up ? 10 + (s.last.c - e.sar) : (e.sar - s.last.c)) / (s.sigma * s.last.c);
    if (!s.turn[P] || !buyable.count(t) || sj.value("day", "") != planDay) continue;  // a share behind the plan: its state has a gap
    const auto& v = buy[P][std::size_t(s.cell)];
    if (v[0].is_null()) continue;
    const double usual = sj.value("usual", 0.0), frac = std::min(1.0, 0.2 * usual / capital), amount = capital * frac;
    const double cost = roundTrip(market.c_str(), amount, s.last.c, sj.value("stampFree", true), slipBp), value = v[0].get<double>() - cost;
    if (!(value > 0)) continue;
    const double qty = std::floor(amount / (s.last.c * money));
    if (qty < 1) continue;
    const Sar u = s.upAt(P);
    const double o = OFF[v[1].get<std::size_t>()];
    want.push_back({value, {{"ticker", t}, {"value", value}, {"cost", cost}, {"period", STEPS[P]}, {"cell", s.cell}, {"vstate", s.vstate}, {"qty", qty},
                            {"price", s.last.c}, {"amount", amount}, {"stop", stopLevel(nextSar(u, s), o, s)}, {"sar", u.sar}, {"ep", u.ep}, {"af", u.af},
                            {"step", u.step}, {"off", o}, {"applied", k}}});
  }
  std::stable_sort(want.begin(), want.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  for (auto& [v, b] : want) {
    if (held >= slots) break;
    out["buys"].push_back(b), ++held;
  }
  std::ofstream(outPath) << out.dump(1);
  return 0;
}

// The checks (--check, no data needed): on generated series, the plan's state carried through the live step equals
// the sweep's (a series cut anywhere, its state written to JSON and read back, the rest advanced: the same state, bit
// for bit); the fused walk equals one walk per offset; every back end the same sweep.
int check() {
  int bad = 0;
  const auto expect = [&](bool ok, const std::string& what) {
    std::printf("%s: %s\n", what.c_str(), ok ? "OK" : "FAILED");
    bad += !ok;
  };
  std::uint64_t seed = 12345;
  const auto uni = [&]() { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return double(seed >> 11) / 9007199254740992.0; };
  const auto series = [&](std::size_t n) {
    std::vector<Bar> v;
    double c = 100;
    for (std::size_t j = 0; j < n; ++j) {
      const double o = c * std::exp((uni() - 0.5) * (j % 78 == 0 ? 0.02 : 0.001)), m = o * std::exp((uni() - 0.48) * 0.006);
      v.push_back({o, std::max(o, m) * (1 + uni() * 0.002), std::min(o, m) * (1 - uni() * 0.002), m, 1000 * uni()});
      c = m;
    }
    return v;
  };
  const std::vector<Bar> bars = series(3000);
  Swept full;
  sweep(bars, full);
  bool same = true;
  for (std::size_t cut : {150, 1000, 2999}) {
    Swept head;
    sweep(std::vector<Bar>(bars.begin(), bars.begin() + long(cut)), head);
    State s = stateOf(json::parse(stateJson(head.end).dump()));
    for (std::size_t j = cut; j < bars.size(); ++j) advance(s, bars[j]);
    same = same && stateJson(s).dump() == stateJson(full.end).dump();
  }
  expect(same, "the plan's state, cut and carried on by the live step, equals the sweep's");
  std::size_t turns = 0, diff = 0;
  for (std::size_t p = 0; p < NP; ++p)
    for (std::size_t j = 0; j + 1 < bars.size(); ++j) {
      if (!full.turn[p][j]) continue;
      std::array<double, NO> r{};
      std::array<std::size_t, NO> at{};
      if (!walk(bars, full, p, j, r, at)) continue;
      ++turns;
      for (std::size_t o = 0; o < NO; ++o) {  // the offset alone, through the live step's own functions
        Sar z = full.upAt[p][j];
        State s;
        for (std::size_t k = 0; k <= j; ++k) advance(s, bars[k]);
        double from = bars[j + 1].o, x = kNaN;
        std::size_t k = j + 1;
        for (; k < bars.size(); ++k) {
          const double sar = nextSar(z, s);
          x = hit(bars[k], from, stopLevel(sar, OFF[o], s), SLIP_STOP * s.sigma * s.last.c);
          if (std::isfinite(x)) break;
          carry(z, sar, bars[k]), from = bars[k].c, advance(s, bars[k]);
        }
        diff += !(k == at[o] && x / bars[j + 1].o - 1 == r[o]);
      }
    }
  expect(turns > 20 && diff == 0, "every offset's trade in the fused walk equals the live step's, alone (" + std::to_string(turns) + " turns)");
  std::vector<std::vector<Bar>> many;
  for (int i = 0; i < 16; ++i) many.push_back(series(400 + 37 * std::size_t(i)));
  std::string first;
  bool backends = true;
  for (const auto& [name, f] : strat::backends()) {
    std::vector<Swept> w(many.size());
    f()->parallelFor(many.size(), [&](std::size_t a, std::size_t e) { for (std::size_t i = a; i < e; ++i) sweep(many[i], w[i]); });
    std::string all;
    for (const auto& x : w) all += stateJson(x.end).dump();
    if (first.empty()) first = all;
    backends = backends && all == first;
  }
  expect(backends, "every back end the same sweep");
  return bad ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string market = "UK", barsDirs, stampPath, jsonOut, tradesOut, planOut, backendName = "threads", livePlan, liveIn, liveOut;
  std::size_t slots = 5, warmup = 60;
  double capital = 6000, slipBp = 10, shrink = 300, minT = 2;
  long force = -1;
  std::size_t window = 250;
  bool learnOn = true;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto next = [&]() -> std::string { if (i + 1 >= argc) die("missing value for " + a); return argv[++i]; };
    if (a == "--market") market = next();
    else if (a == "--bars") barsDirs = next();
    else if (a == "--slots") slots = std::size_t(std::atoi(next().c_str()));
    else if (a == "--capital") capital = std::atof(next().c_str());
    else if (a == "--warmup") warmup = std::size_t(std::atoi(next().c_str()));
    else if (a == "--slip") slipBp = std::atof(next().c_str());
    else if (a == "--shrink") shrink = std::atof(next().c_str());
    else if (a == "--t") minT = std::atof(next().c_str());
    else if (a == "--period") force = std::atol(next().c_str());  // the SAR's period (an index into STEPS), not learnt
    else if (a == "--window") window = std::size_t(std::atoi(next().c_str()));
    else if (a == "--learn") learnOn = next() != "0";
    else if (a == "--stamp-free") stampPath = next();
    else if (a == "--backend") backendName = next();
    else if (a == "--json") jsonOut = next();
    else if (a == "--trades") tradesOut = next();
    else if (a == "--plan") planOut = next();
    else if (a == "--live") livePlan = next();
    else if (a == "--in") liveIn = next();
    else if (a == "--out") liveOut = next();
    else if (a == "--check") return check();
    else die("unknown argument " + a);
  }
  if (!livePlan.empty()) {
    if (liveIn.empty() || liveOut.empty()) die("usage: ofm_intraday --live plan.json --in today.json --out step.json");
    return live(livePlan, liveIn, liveOut);
  }
  if (barsDirs.empty()) die("usage: ofm_intraday --market UK --bars DIR[,DIR] (see the source's head)");
  const auto bf = strat::backends().find(backendName);
  if (bf == strat::backends().end()) die("no back end '" + backendName + "'");
  const auto backend = bf->second();
  std::set<std::string> stampFree;
  if (!stampPath.empty()) {
    std::ifstream in(stampPath);
    for (std::string l; std::getline(in, l);) if (!l.empty()) stampFree.insert(split(l, ',')[0]);
  }
  const double money = market == "UK" ? 0.01 : 1.0;  // LSE prices are in pence

  // the shares (the first folder that has a symbol), then each one's files read in parallel
  std::vector<Share> shares;
  {
    std::set<std::string> seen;
    std::vector<std::pair<std::string, fs::path>> dirs;
    for (const auto& dir : split(barsDirs, ','))
      if (fs::exists(dir))
        for (const auto& sd : fs::directory_iterator(dir))
          if (sd.is_directory() && seen.insert(sd.path().filename().string()).second) dirs.push_back({sd.path().filename().string(), sd.path()});
    std::sort(dirs.begin(), dirs.end());
    shares.resize(dirs.size());
    backend->parallelFor(dirs.size(), [&](std::size_t a, std::size_t e) {
      for (std::size_t i = a; i < e; ++i) {
        Share& s = shares[i];
        s.ticker = dirs[i].first, s.stampFree = market != "UK" || stampFree.count(s.ticker);
        for (const auto& f : fs::directory_iterator(dirs[i].second)) {
          std::ifstream in(f.path());
          json j;
          try { in >> j; } catch (...) { continue; }
          if (!j.contains("days")) continue;
          for (auto it = j["days"].begin(); it != j["days"].end(); ++it) {
            std::vector<std::pair<std::string, Bar>> rows;
            for (const auto& x : it.value()) {
              if (!x.is_array() || x.size() < 4) continue;
              Bar b;
              b.h = x[1].get<double>(), b.l = x[2].get<double>(), b.c = x[3].get<double>();
              b.o = x.size() > 4 && x[4].is_number() && x[4].get<double>() > 0 ? x[4].get<double>() : kNaN;
              b.v = x.size() > 5 && x[5].is_number() ? x[5].get<double>() : 0;
              rows.push_back({x[0].get<std::string>(), b});
            }
            std::sort(rows.begin(), rows.end(), [](const auto& p, const auto& q) { return p.first < q.first; });
            std::vector<Bar> bars;
            double prev = kNaN;
            for (auto& [t, b] : rows) {
              const double c = b.c;
              if (clean(b, prev)) bars.push_back(b);
              prev = c;
            }
            if (bars.size() >= 2) s.raw[it.key()] = std::move(bars);
          }
        }
      }
    });
  }
  std::set<std::string> allDays;
  for (const auto& s : shares) for (const auto& [d, b] : s.raw) allDays.insert(d);
  if (allDays.empty()) die("no 5-minute bars");
  const std::vector<std::string> days(allDays.begin(), allDays.end());
  std::map<std::string, std::size_t> dayIx;
  for (std::size_t q = 0; q < days.size(); ++q) dayIx[days[q]] = q;

  // each share: its series, the sweep (the fused per-bar kernel), every turn's trade (all offsets in one walk)
  std::vector<std::vector<Done>> done(shares.size());
  backend->parallelFor(shares.size(), [&](std::size_t a, std::size_t e) {
    for (std::size_t i = a; i < e; ++i) {
      Share& s = shares[i];
      std::vector<double> vals;
      for (auto& [d, bars] : s.raw) {
        const std::size_t di = dayIx.at(d);
        if (!vals.empty()) {
          double t = 0;
          for (double v : vals) t += v;
          s.usual[di] = t / double(vals.size());
        }
        // a gap of more than half (a split, a data error): the series starts again
        if (!s.bars.empty() && std::fabs(std::log(bars.front().o / s.bars.back().c)) > 0.5) s.bars.clear(), s.day.clear(), s.span.clear();
        s.span[di] = {s.bars.size(), s.bars.size() + bars.size()};
        for (const auto& b : bars) s.bars.push_back(b), s.day.push_back(di), vals.push_back(b.v * b.c * money);
        if (vals.size() > 4000) vals.erase(vals.begin(), vals.begin() + long(vals.size() - 4000));
      }
      s.raw.clear();
      for (double v : vals) s.usualNext += v / double(vals.size());
      if (s.bars.size() <= 200) continue;
      sweep(s.bars, s.w);
      for (std::size_t p = 0; p < NP; ++p)
        for (std::size_t j = 0; j + 1 < s.bars.size(); ++j) {
          if (!s.w.turn[p][j] || s.w.cell[j] < 0) continue;
          Done x;
          std::array<std::size_t, NO> at{};
          if (!walk(s.bars, s.w, p, j, x.r, at)) continue;
          x.period = p, x.cell = std::size_t(s.w.cell[j]), x.vs = std::size_t(s.w.vstate[j]), x.net = kNaN;
          x.points = double(at[0] - j), x.last = s.day[*std::max_element(at.begin(), at.end())];
          const auto u = s.usual.find(s.day[j]);
          if (u != s.usual.end()) {
            const double cost = roundTrip(market.c_str(), capital * std::min(1.0, 0.2 * u->second / capital), s.bars[j].c, s.stampFree, slipBp);
            if (std::isfinite(cost)) x.net = x.r[0] - cost;
          }
          done[i].push_back(x);
        }
    }
  });
  {  // the shares with a series long enough
    std::vector<Share> kept;
    std::vector<std::vector<Done>> keptDone;
    for (std::size_t i = 0; i < shares.size(); ++i)
      if (shares[i].bars.size() > 200) kept.push_back(std::move(shares[i])), keptDone.push_back(std::move(done[i]));
    shares = std::move(kept), done = std::move(keptDone);
  }
  std::fprintf(stdout, "intraday: %s, %zu shares, %zu days (%s .. %s), back end %s\n", market.c_str(), shares.size(), days.size(), days.front().c_str(),
               days.back().c_str(), backend->about().c_str());
  std::vector<std::vector<Done>> release(days.size());
  for (const auto& d : done) for (const auto& x : d) release[x.last].push_back(x);

  // the period (of risk), for each volatility state: the one in use (Wilder's at first) until another's trades from
  // turns in that state over the last --window days made more after costs for each point a slot was held (the sum of
  // their results over the sum of their points), by a t of at least --t against it; of those, the clearest (the
  // highest t), which is then the one in use
  struct Seen { std::size_t day; double net, points; };
  std::vector<std::vector<Seen>> recent(NVS * NP);
  std::vector<std::size_t> inUse(NVS, 0);
  const auto choose = [&](std::size_t di) {
    for (std::size_t vs = 0; vs < NVS; ++vs) {
      if (force >= 0) { inUse[vs] = std::size_t(force); continue; }
      double m[NP], v[NP], k[NP];
      for (std::size_t p = 0; p < NP; ++p) {
        auto& r = recent[vs * NP + p];
        r.erase(r.begin(), std::find_if(r.begin(), r.end(), [&](const Seen& x) { return x.day + window > di; }));
        double sn = 0, sp = 0;
        for (const auto& x : r) sn += x.net, sp += x.points;
        k[p] = double(r.size()), m[p] = sp > 0 ? sn / sp : 0;
        double e = 0;  // the ratio's variance (delta method)
        for (const auto& x : r) e += (x.net - m[p] * x.points) * (x.net - m[p] * x.points);
        v[p] = sp > 0 ? e / (sp * sp) : 0;
      }
      const std::size_t u = inUse[vs];
      double top = minT;
      for (std::size_t p = 0; p < NP; ++p) {
        if (p == u || k[p] < 100 || k[u] < 100) continue;
        const double t = (m[p] - m[u]) / std::sqrt(v[p] + v[u] + 1e-30);
        if (t >= top) top = t, inUse[vs] = p;
      }
    }
  };

  std::vector<Lib> libs(NP);
  std::vector<Pos> open;
  std::vector<std::size_t> used(NVS * NP, 0);  // trades bought, by volatility state and period
  std::vector<double> daily;
  std::ofstream tl;
  if (!tradesOut.empty()) tl.open(tradesOut), tl << "ticker,bought,sold,entry,exit,frac,ret,cost,offset,points\n";
  std::size_t nTrades = 0, nWin = 0, nOff = 0;
  double sumRet = 0, sumGross = 0, sumCost = 0, sumPoints = 0;
  for (std::size_t di = 0; di < days.size(); ++di) {
    const bool trading = di >= warmup;
    choose(di);
    double dayRet = 0;
    std::set<std::size_t> soldToday;
    std::map<std::size_t, std::size_t> heldOf;
    for (std::size_t p = 0; p < open.size(); ++p) if (open[p].share != SIZE_MAX) heldOf[open[p].share] = p;
    const auto sell = [&](std::size_t p, double px) {
      Pos& q = open[p];
      const double r = px / q.entry - 1;
      dayRet += ((px / q.mark - 1) - q.cost) * q.frac / double(slots);
      ++nTrades, nWin += r - q.cost > 0, sumRet += r - q.cost, sumGross += r, sumCost += q.cost, sumPoints += double(q.points);
      if (tl) tl << shares[q.share].ticker << ',' << q.bought << ',' << days[di] << ',' << q.entry << ',' << px << ',' << q.frac << ',' << r << ',' << q.cost << ',' << q.off << ',' << q.points << '\n';
      soldToday.insert(q.share), heldOf.erase(q.share);
      q.share = SIZE_MAX;
    };
    std::size_t most = 0;
    for (const auto& s : shares) {
      const auto it = s.span.find(di);
      if (it != s.span.end()) most = std::max(most, it->second.second - it->second.first);
    }
    for (std::size_t k = 0; k < most && trading; ++k) {  // the day's points: each share's k-th bar together
      std::vector<std::pair<double, std::size_t>> want;  // value, share
      for (std::size_t si = 0; si < shares.size(); ++si) {
        const Share& s = shares[si];
        const auto sp = s.span.find(di);
        if (sp == s.span.end() || sp->second.first + k >= sp->second.second) continue;
        const std::size_t j = sp->second.first + k;
        const auto h = heldOf.find(si);
        if (h != heldOf.end() && j > 0) {  // the 5-minute check: the stop moved with the SAR, the bar walked
          Pos& q = open[h->second];
          ++q.points;
          double from = s.bars[j - 1].c;
          if (q.buying) q.buying = false, q.entry = q.mark = from = s.bars[j].o, q.bought = days[di];
          const double sar = std::min({q.z.sar + q.z.af * (q.z.ep - q.z.sar), s.bars[j - 1].l, j >= 2 ? s.bars[j - 2].l : s.bars[j - 1].l});
          const double sg = s.w.sigma[j - 1], ref = s.bars[j - 1].c;
          const double x = hit(s.bars[j], from, sar + q.off * sg * ref, SLIP_STOP * sg * ref);
          if (std::isfinite(x)) sell(h->second, x);
          else carry(q.z, sar, s.bars[j]);
          continue;
        }
        if (h != heldOf.end() || s.w.cell[j] < 0 || s.w.vstate[j] < 0) continue;
        const std::size_t P = inUse[std::size_t(s.w.vstate[j])];
        const Lib& lib = libs[P];
        if (!s.w.turn[P][j] || j + 1 >= s.bars.size() || soldToday.count(si) || !s.usual.count(di)) continue;
        const double frac = std::min(1.0, 0.2 * s.usual.at(di) / capital);
        const double cost = roundTrip(market.c_str(), capital * frac, s.bars[j].c, s.stampFree, slipBp);
        if (!std::isfinite(cost)) continue;
        if (!learnOn) { want.emplace_back(0, si); continue; }
        const std::size_t c = std::size_t(s.w.cell[j]), o = lib.offset(c, minT), q = c * NO + o;
        const double value = lib.s[q] / (lib.n[q] + shrink) - cost;
        if (value > 0) want.emplace_back(value, si);
      }
      std::sort(want.rbegin(), want.rend());
      for (const auto& [v, si] : want) {
        if (heldOf.size() >= slots) break;
        const Share& s = shares[si];
        const std::size_t j = s.span.at(di).first + k;
        Pos q;
        q.share = si, q.buying = true, q.frac = std::min(1.0, 0.2 * s.usual.at(di) / capital);
        q.cost = roundTrip(market.c_str(), capital * q.frac, s.bars[j].c, s.stampFree, slipBp);
        const std::size_t P = inUse[std::size_t(s.w.vstate[j])];
        q.z = s.w.upAt[P][j];
        ++used[std::size_t(s.w.vstate[j]) * NP + P];
        q.off = learnOn ? OFF[libs[P].offset(std::size_t(s.w.cell[j]), minT)] : 0;
        nOff += q.off != 0;
        std::size_t p = 0;
        while (p < open.size() && open[p].share != SIZE_MAX) ++p;
        if (p == open.size()) open.push_back(q); else open[p] = q;
        heldOf[si] = p;
      }
    }
    for (auto& q : open) {  // the day's end: open trades marked at their last close
      if (q.share == SIZE_MAX || q.buying) continue;
      const auto sp = shares[q.share].span.find(di);
      if (sp == shares[q.share].span.end()) continue;
      const double c = shares[q.share].bars[sp->second.second - 1].c;
      dayRet += (c / q.mark - 1) * q.frac / double(slots), q.mark = c;
    }
    if (trading) daily.push_back(dayRet);
    for (const auto& x : release[di]) {  // the trades sold by today's close
      libs[x.period].add(x.cell, x.r);
      if (std::isfinite(x.net)) recent[x.vs * NP + x.period].push_back({di, x.net, std::max(1.0, x.points)});
    }
  }
  double w = 0, s1 = 0, s2 = 0, peak = 0, dd = 0;
  for (double x : daily) w += std::log1p(std::max(-0.99, x)), s1 += x, s2 += x * x, peak = std::max(peak, w), dd = std::max(dd, 1 - std::exp(w - peak));
  const double n = double(daily.size()), mean = n ? s1 / n : 0, sd = n ? std::sqrt(std::max(0.0, s2 / n - mean * mean)) : 0;
  const double annual = n ? std::expm1(w * 252.0 / n) : 0, sharpe = sd > 0 ? mean / sd * std::sqrt(252.0) : 0;
  const double nt = double(std::max<std::size_t>(1, nTrades));
  std::printf("intraday: %zu trading days after a %zu-day warm-up, %zu slots of %.0f: %+.1f%% a year, Sharpe %.2f, max drawdown %.1f%%, after costs\n", daily.size(), warmup,
              slots, capital, 100 * annual, sharpe, 100 * dd);
  std::printf("intraday: %zu trades (%.1f a day, held %.0f points), %.0f%% gained after costs; a trade %+.3f%% before costs, %.3f%% costs, %+.3f%% after; %zu with a learnt offset\n",
              nTrades, n ? double(nTrades) / n : 0.0, sumPoints / nt, 100.0 * double(nWin) / nt, 100 * sumGross / nt, 100 * sumCost / nt, 100 * sumRet / nt, nOff);
  std::printf("intraday: trades by volatility state (5-minute volatility level 0-3 / against its average 0-2) and the SAR's period:\n");
  for (std::size_t vs = 0; vs < NVS; ++vs) {
    std::printf("  %zu/%zu:", vs / 3, vs % 3);
    for (std::size_t p = 0; p < NP; ++p) if (used[vs * NP + p]) std::printf(" %g: %zu", STEPS[p], used[vs * NP + p]);
    std::printf("\n");
  }
  // the plan: what the live 5-minute step goes on from (--live)
  if (!planOut.empty()) {
    choose(days.size());
    nlohmann::ordered_json pl;
    pl["market"] = market, pl["day"] = days.back(), pl["slots"] = slots, pl["capital"] = capital, pl["slip"] = slipBp, pl["money"] = money;
    pl["steps"] = STEPS, pl["offsets"] = OFF, pl["periods"] = inUse;
    json buy = json::array();  // per period, per cell: [value before costs, offset index]
    for (std::size_t p = 0; p < NP; ++p) {
      json cells = json::array();
      for (std::size_t c = 0; c < NCELL; ++c) {
        const std::size_t o = libs[p].offset(c, minT), q = c * NO + o;
        cells.push_back({num(libs[p].s[q] / (libs[p].n[q] + shrink)), o});
      }
      buy.push_back(cells);
    }
    pl["buy"] = buy;
    nlohmann::ordered_json sh = json::object();
    for (const auto& s : shares) {
      if (s.span.empty() || s.span.rbegin()->first + 5 < days.size()) continue;  // not traded lately
      sh[s.ticker] = {{"stampFree", s.stampFree}, {"usual", s.usualNext}, {"day", days[s.span.rbegin()->first]}, {"state", stateJson(s.w.end)}};
    }
    pl["shares"] = sh;
    std::ofstream(planOut) << pl.dump();
  }
  if (!jsonOut.empty()) {
    nlohmann::ordered_json j{{"market", market}, {"days", daily.size()}, {"annual", annual}, {"sharpe", sharpe}, {"maxDrawdown", dd}, {"trades", nTrades}};
    std::ofstream(jsonOut) << j.dump(1);
  }
  return 0;
}
