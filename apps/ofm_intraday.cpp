// ofm_intraday: the 5-minute engine. A share's 5-minute bars are one continuous series of points (the close and the
// night are just a longer step: the next point opens with the gap).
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
// their costs or near them, but only one of them clearly, so 0.001's figure is partly luck. Learnt period: -12.9% (it
// moved 0.02 -> 0.005 -> 0.002 -> 0.0005); with the most-per-point choice instead of the clearest +2.3%. UK (89 thin
// shares): no slow period beats Wilder's, nothing bought with the learnt rule.
//
//   ofm_intraday --market UK --bars DIR[,DIR] [--slots 5] [--capital 6000] [--warmup 60] [--shrink 300] [--t 2]
//                [--period -1] [--window 250] [--learn 1] [--slip 10] [--stamp-free aim.txt] [--json out.json]
//                [--trades out.csv]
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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
const std::vector<double> E1{-1, 0, 1}, E6{-1, 0, 1}, E24{-1, 0, 1}, E96{-0.7, 0.7}, EV{0.8, 1.25};
constexpr std::size_t NCELL = 4 * 4 * 4 * 3 * 3;
const std::vector<double> OFF{0, -1, -0.5, 0.5, 1};  // the stop's offsets from the SAR (volatility); OFF[0]: the SAR
constexpr std::size_t NO = 5;
constexpr double SLIP_STOP = 0.1;
// the SAR's periods: its acceleration's step (up to ten times it); the first is Wilder's, where learning starts
const std::vector<double> STEPS{0.02, 0.01, 0.005, 0.002, 0.001, 0.0005};
constexpr std::size_t NP = 6;
// the volatility states the period is learnt for: the share's 5-minute volatility (4 levels) and that against its
// longer average (3)
const std::vector<double> EVL{0.001, 0.002, 0.004};
constexpr std::size_t NVS = 12;

[[noreturn]] void die(const std::string& w) {
  std::cerr << "ofm_intraday: " << w << "\n";
  std::exit(2);
}

struct Bar {
  double o = 0, h = 0, l = 0, c = 0, v = 0;
};

std::vector<std::string> split(const std::string& s, char c) {
  std::vector<std::string> v;
  std::string x;
  std::istringstream in(s);
  while (std::getline(in, x, c)) v.push_back(x);
  return v;
}

// The round trip as a share of the amount, a side's spread included (none: an order that buys nothing).
double roundTrip(const std::string& m, double amount, double price, bool stampFree, double slipBp) {
  if (!(amount > 0)) return std::numeric_limits<double>::infinity();
  const double sh = price > 0 ? std::max(1.0, std::floor(amount / price)) : 1.0;
  double side = 0, extra = 0;
  if (m == "UK") side = std::max(1.0, 0.0005 * amount) + std::max(0.10, 0.000045 * amount) + 0.06, extra = stampFree ? 0 : 0.005 * amount;
  else if (m == "US") side = std::max(0.35, 0.0035 * sh) + 0.0005 * sh, extra = 0.0000278 * amount + std::min(8.30, 0.000166 * sh);
  else side = std::max(1.25, 0.0005 * amount) + 0.0001 * amount;
  return (2 * side + extra) / amount + 2 * slipBp / 1e4;
}

std::size_t bucket(double x, const std::vector<double>& edges) {
  std::size_t b = 0;
  for (double e : edges) b += x > e;
  return b;
}

// The SAR of an up trend: its level, the extreme (highest high) and the acceleration.
struct Sar {
  double sar = 0, ep = 0, af = 0, step = 0.02;
};

// A share: its bars as one series, each bar's day, state, volatility, and the SAR's turns up (with the up trend's
// SAR after the turning bar).
struct Share {
  std::string ticker;
  bool stampFree = true;
  std::vector<Bar> bars;
  std::vector<std::size_t> day;
  std::vector<long> cell, vstate;
  std::vector<double> sigma;
  std::vector<std::vector<char>> turn;  // per period: 1 when the SAR turned up at this bar
  std::vector<std::vector<Sar>> upAt;   // per period, at a turn: the up trend's SAR, extreme and acceleration after it
  std::map<std::size_t, std::pair<std::size_t, std::size_t>> span;  // day -> its bars [from, to)
  std::map<std::size_t, double> usual;                                // day -> mean 5-minute traded value before it
};

// Bar k of an open trade (an up trend's SAR carried from bar k - 1): the SAR for bar k, the stop at it plus the
// offset, the bar walked from `from`; true with the exit price when the stop is reached, else the SAR moved on.
bool step(const Share& s, std::size_t k, Sar& z, double off, double from, double& exit) {
  double sar = z.sar + z.af * (z.ep - z.sar);
  sar = std::min({sar, s.bars[k - 1].l, k >= 2 ? s.bars[k - 2].l : s.bars[k - 1].l});
  const double sg = s.sigma[k - 1], ref = s.bars[k - 1].c, stop = sar + off * sg * ref;
  const Bar& x = s.bars[k];
  const double pts[4] = {x.o, x.c >= x.o ? x.l : x.h, x.c >= x.o ? x.h : x.l, x.c};
  for (int p = 0; p < 4; ++p) {
    const double a = p == 0 ? from : pts[p - 1];
    if (pts[p] <= stop) {
      exit = std::min(a, stop) - SLIP_STOP * sg * ref;
      return true;
    }
  }
  z.sar = sar;
  if (x.h > z.ep) z.ep = x.h, z.af = std::min(10 * z.step, z.af + z.step);
  return false;
}

// A trade from the turn at bar j (bought at bar j + 1's open) with the offset: its return and the bar it sold at;
// false when the series ends first.
bool trade(const Share& s, std::size_t p, std::size_t j, double off, double& ret, std::size_t& at) {
  Sar z = s.upAt[p][j];
  const double E = s.bars[j + 1].o;
  double from = E, exit = 0;
  for (std::size_t k = j + 1; k < s.bars.size(); ++k) {
    if (step(s, k, z, off, from, exit)) {
      ret = exit / E - 1, at = k;
      return true;
    }
    from = s.bars[k].c;
  }
  return false;
}

// What is learnt per cell: for each offset the trades, the sum of their returns, and against the SAR's own stop on
// the same trades the sum and sum of squares of the differences.
struct Lib {
  std::vector<double> n, s, d, d2;
  Lib() : n(NCELL * NO, 0), s(NCELL * NO, 0), d(NCELL * NO, 0), d2(NCELL * NO, 0) {}
  void add(std::size_t c, const double* r) {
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
  std::size_t period = 0;
  bool buying = false;  // at the next bar's open
  std::string bought;
  std::size_t points = 0;
};

}  // namespace

int main(int argc, char** argv) {
  std::string market = "UK", barsDirs, stampPath, jsonOut, tradesOut;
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
    else if (a == "--json") jsonOut = next();
    else if (a == "--trades") tradesOut = next();
    else die("unknown argument " + a);
  }
  if (barsDirs.empty()) die("usage: ofm_intraday --market UK --bars DIR[,DIR] (see the source's head)");
  std::set<std::string> stampFree;
  if (!stampPath.empty()) {
    std::ifstream in(stampPath);
    for (std::string l; std::getline(in, l);) if (!l.empty()) stampFree.insert(split(l, ',')[0]);
  }
  const double money = market == "UK" ? 0.01 : 1.0;  // LSE prices are in pence

  // the bars: every share's days, then one series per share
  std::map<std::string, std::map<std::string, std::vector<Bar>>> raw;  // symbol -> date -> bars
  std::set<std::string> allDays;
  for (const auto& dir : split(barsDirs, ',')) {
    if (!fs::exists(dir)) continue;
    for (const auto& sd : fs::directory_iterator(dir)) {
      if (!sd.is_directory()) continue;
      const std::string sym = sd.path().filename().string();
      if (raw.count(sym)) continue;
      for (const auto& f : fs::directory_iterator(sd.path())) {
        std::ifstream in(f.path());
        nlohmann::json j;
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
          std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
          std::vector<Bar> bars;
          double prev = kNaN;
          for (auto& [t, b] : rows) {
            if (!std::isfinite(b.o)) b.o = std::isfinite(prev) ? prev : b.c;
            prev = b.c;
            if (!(b.h > 0 && b.l > 0 && b.c > 0 && b.o > 0)) continue;
            b.h = std::max({b.h, b.o, b.c}), b.l = std::min({b.l, b.o, b.c});
            bars.push_back(b);
          }
          if (bars.size() >= 2) raw[sym][it.key()] = std::move(bars), allDays.insert(it.key());
        }
      }
    }
  }
  if (raw.empty()) die("no 5-minute bars");
  const std::vector<std::string> days(allDays.begin(), allDays.end());
  std::map<std::string, std::size_t> dayIx;
  for (std::size_t q = 0; q < days.size(); ++q) dayIx[days[q]] = q;
  std::vector<Share> shares;
  for (auto& [sym, ds] : raw) {
    Share s;
    s.ticker = sym, s.stampFree = market != "UK" || stampFree.count(sym);
    std::vector<double> vals;
    for (auto& [d, bars] : ds) {
      const std::size_t di = dayIx[d];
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
    const std::size_t n = s.bars.size();
    if (n <= 200) continue;
    // the volatility and the state at each point (only what is known at its close)
    s.sigma.assign(n, kNaN), s.cell.assign(n, -1), s.vstate.assign(n, -1);
    const double aS = 1 - std::pow(0.5, 1.0 / 24), aL = 1 - std::pow(0.5, 1.0 / 500), k4 = 1 / (4 * std::log(2.0));
    double vs = 0, vl = 0;
    for (std::size_t j = 0; j < n; ++j) {
      const Bar& b = s.bars[j];
      const double g = j > 0 ? std::log(b.o / s.bars[j - 1].c) : 0, r = std::log(b.h / b.l);
      const double v = g * g + k4 * r * r;
      vs = j == 0 ? v : vs + aS * (v - vs), vl = j == 0 ? v : vl + aL * (v - vl);
      s.sigma[j] = std::max(std::sqrt(std::max(vs, 0.0)), 1e-4);
      if (j < 100) continue;
      const auto mv = [&](std::size_t k) { return std::log(b.c / s.bars[j - k].c) / (s.sigma[j] * std::sqrt(double(k))); };
      const double reg = std::sqrt(std::max(vs, 1e-12) / std::max(vl, 1e-12));
      s.cell[j] = long((((bucket(mv(1), E1) * 4 + bucket(mv(6), E6)) * 4 + bucket(mv(24), E24)) * 3 + bucket(mv(96), E96)) * 3 + bucket(reg, EV));
      s.vstate[j] = long(bucket(s.sigma[j], EVL) * 3 + bucket(reg, EV));
    }
    // the series' SAR (Wilder), both ways, at each period, to find its turns up
    s.turn.assign(NP, std::vector<char>(n, 0)), s.upAt.assign(NP, std::vector<Sar>(n));
    for (std::size_t p = 0; p < NP; ++p) {
      const double st = STEPS[p];
      bool up = s.bars[1].c >= s.bars[0].c;
      double sar = up ? s.bars[0].l : s.bars[0].h, ep = up ? s.bars[1].h : s.bars[1].l, af = st;
      for (std::size_t j = 2; j < n; ++j) {
        const Bar& b = s.bars[j];
        double nx = sar + af * (ep - sar);
        if (up) {
          nx = std::min({nx, s.bars[j - 1].l, s.bars[j - 2].l});
          if (b.l < nx) up = false, sar = ep, ep = b.l, af = st;
          else { sar = nx; if (b.h > ep) ep = b.h, af = std::min(10 * st, af + st); }
        } else {
          nx = std::max({nx, s.bars[j - 1].h, s.bars[j - 2].h});
          if (b.h > nx) {
            up = true, sar = ep, ep = b.h, af = st;
            s.turn[p][j] = 1, s.upAt[p][j] = Sar{sar, ep, af, st};
          } else { sar = nx; if (b.l < ep) ep = b.l, af = std::min(10 * st, af + st); }
        }
      }
    }
    shares.push_back(std::move(s));
  }
  std::fprintf(stdout, "intraday: %s, %zu shares, %zu days (%s .. %s)\n", market.c_str(), shares.size(), days.size(), days.front().c_str(), days.back().c_str());

  // every turn's trades (each offset), to join the library after the day the last of them sold
  struct Done { std::size_t period, cell, vs; double r[NO], net, points; };  // net: the SAR's own stop after the round trip (NaN: no size), held `points`
  std::vector<std::vector<Done>> release(days.size());
  for (const auto& s : shares)
    for (std::size_t p = 0; p < NP; ++p)
      for (std::size_t j = 0; j + 1 < s.bars.size(); ++j) {
        if (!s.turn[p][j] || s.cell[j] < 0) continue;
        Done x;
        x.period = p, x.cell = std::size_t(s.cell[j]), x.vs = std::size_t(s.vstate[j]), x.net = kNaN;
        std::size_t last = 0, at = 0;
        bool all = true;
        for (std::size_t o = 0; o < NO && all; ++o) {
          all = trade(s, p, j, OFF[o], x.r[o], at), last = std::max(last, at);
          if (o == 0) x.points = double(at - j);
        }
        if (!all) continue;
        const auto u = s.usual.find(s.day[j]);
        if (u != s.usual.end()) {
          const double cost = roundTrip(market, capital * std::min(1.0, 0.2 * u->second / capital), s.bars[j].c, s.stampFree, slipBp);
          if (std::isfinite(cost)) x.net = x.r[0] - cost;
        }
        release[s.day[last]].push_back(x);
      }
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
          double from = s.bars[j - 1].c, exit = 0;
          if (q.buying) q.buying = false, q.entry = q.mark = from = s.bars[j].o, q.bought = days[di];
          if (step(s, j, q.z, q.off, from, exit)) sell(h->second, exit);
          continue;
        }
        if (h != heldOf.end() || s.cell[j] < 0 || s.vstate[j] < 0) continue;
        const std::size_t P = inUse[std::size_t(s.vstate[j])];
        const Lib& lib = libs[P];
        if (!s.turn[P][j] || j + 1 >= s.bars.size() || soldToday.count(si) || !s.usual.count(di)) continue;
        const double frac = std::min(1.0, 0.2 * s.usual.at(di) / capital);
        const double cost = roundTrip(market, capital * frac, s.bars[j].c, s.stampFree, slipBp);
        if (!std::isfinite(cost)) continue;
        if (!learnOn) { want.emplace_back(0, si); continue; }
        const std::size_t c = std::size_t(s.cell[j]), o = lib.offset(c, minT), q = c * NO + o;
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
        q.cost = roundTrip(market, capital * q.frac, s.bars[j].c, s.stampFree, slipBp);
        const std::size_t P = inUse[std::size_t(s.vstate[j])];
        q.z = s.upAt[P][j], q.period = P;
        ++used[std::size_t(s.vstate[j]) * NP + P];
        q.off = learnOn ? OFF[libs[P].offset(std::size_t(s.cell[j]), minT)] : 0;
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
  if (!jsonOut.empty()) {
    nlohmann::ordered_json j{{"market", market}, {"days", daily.size()}, {"annual", annual}, {"sharpe", sharpe}, {"maxDrawdown", dd}, {"trades", nTrades}};
    std::ofstream(jsonOut) << j.dump(1);
  }
  return 0;
}
