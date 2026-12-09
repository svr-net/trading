// The intraday rule: the backtest's trades replayed on their day's 5-minute bars (their own store svr-net/eod-intraday: <EXCHANGE>/
// <SYMBOL>/<yyyy-mm>.json), and the 5-minute rule that does best on them after costs, learnt walk-forward. The bridge's
// 5-minute checks apply the same rule (the orders file's "intraday"), so the backtest and the live trades agree.
//
// A rule, every multiple of the share's daily volatility (sigma) from the buy price, 0 off; checked at each finished
// 5-minute bar, acting from the next one:
//   cut       sell at the bar's close once the trade is `cut` under the buy
//   takeCap   the take-profit lowered to `takeCap` over the buy (never raised)
//   be        the stop raised to the buy once the trade is `be` over it
//   trailAt   the stop trailed `trail` under the bar's close once the trade is `trailAt` over the buy (only raised)
// Each bar is walked along its likely path (an up bar: open, low, high, close; a down bar: open, high, low, close),
// from the buy's point in its bar on; a stop sells `slip` sigma under its level (at the bar's open when it gaps
// through); what is left sells at the day's close (the closing auction). Results after the trade's own round trip.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace intraday {

namespace fs = std::filesystem;

struct Bar {
  double o = 0, h = 0, l = 0, c = 0;
};

struct Rule {
  double cut = 0, takeCap = 0, be = 0, trailAt = 0, trail = 1;
  bool off() const { return cut == 0 && takeCap == 0 && be == 0 && trailAt == 0; }
  std::string name() const {
    if (off()) return "the fixed bracket";
    std::string s;
    const auto add = [&](const std::string& x) { s += (s.empty() ? "" : ", ") + x; };
    const auto f = [](double v) { std::ostringstream o; o << v; return o.str(); };
    if (cut > 0) add("sell once " + f(cut) + " sigma down");
    if (takeCap > 0) add("take-profit at most +" + f(takeCap) + " sigma");
    if (be > 0) add("stop to the buy from +" + f(be) + " sigma");
    if (trailAt > 0) add("stop trailed " + f(trail) + " sigma from +" + f(trailAt) + " sigma");
    return s;
  }
  nlohmann::ordered_json json() const { return {{"cut", cut}, {"takeCap", takeCap}, {"be", be}, {"trailAt", trailAt}, {"trail", trail}}; }
};

// The rules tried: each part off or at a few levels.
inline std::vector<Rule> grid() {
  std::vector<Rule> out;
  for (double cut : {0.0, 1.0, 1.5, 2.0, 2.5})
    for (double cap : {0.0, 1.0, 1.5, 2.0, 3.0})
      for (double be : {0.0, 1.0})
        for (double ta : {0.0, 1.5, 2.0}) out.push_back({cut, cap, be, ta, 1.0});
  return out;
}

// A trade of the backtest, as its log (X_TRADELOG) has it, with its day's bars once found.
struct Trade {
  std::string date, day, ticker;  // traded on `day` (the trade log's date)
  double entry = 0, limit = 0, take = 0, stop = 0, sigma = 0, cost = 0, close = 0;
  double prev = 0;           // the close before its buy (its decision's)
  bool dayEntry = false;
  std::vector<Bar> bars;     // its sessions' 5-minute bars, one after the other
  std::size_t later = 0;     // held over the night: the first bar of its next session (0: sold the same day)
  std::vector<std::size_t> opens;  // the first bar of each later session
};

// A bar's likely path.
inline std::vector<double> path(const Bar& b) { return b.c >= b.o ? std::vector<double>{b.o, b.l, b.h, b.c} : std::vector<double>{b.o, b.h, b.l, b.c}; }

// The trade's return before costs under the rule (NaN: no fill found in the bars).
inline double replay(const Trade& t, const Rule& r, double slip) {
  const double E = t.entry, s = t.sigma;
  double take = t.take, stop = t.stop;
  std::size_t from = 0;
  std::vector<double> first;
  if (t.dayEntry && t.limit > 0 && std::fabs(E - t.limit) < 1e-9 * std::max(1.0, E)) {  // bought at its limit during the day
    bool found = false;
    for (; from < t.bars.size() && !found; ++from) {
      const auto p = path(t.bars[from]);
      for (std::size_t k = 0; k + 1 < p.size(); ++k)
        if (p[k + 1] <= t.limit) {
          first = {t.limit};
          first.insert(first.end(), p.begin() + long(k) + 1, p.end());
          found = true;
          break;
        }
    }
    if (!found) return NAN;
  } else {  // at the open
    if (t.bars.empty()) return NAN;
    first = path(t.bars[0]);
    first[0] = E;
    from = 1;
  }
  const auto walk = [&](const std::vector<double>& p, double& out) {
    for (std::size_t k = 0; k + 1 < p.size(); ++k) {
      if (stop > 0 && p[k + 1] <= stop) return out = std::min(p[k], stop) * (1 - slip * s), true;
      if (take > 0 && p[k + 1] >= take) return out = std::max(p[k], take), true;
    }
    return false;
  };
  for (std::size_t b = from - 1; b < t.bars.size() + 1; ++b) {
    const std::vector<double> p = b + 1 == from ? first : b < t.bars.size() ? path(t.bars[b]) : std::vector<double>{};
    if (p.empty()) break;
    // a later session's open (held over the night): through the stop, sold at the open (its slip); over the take-profit,
    // at the open
    if (b + 1 != from && std::find(t.opens.begin(), t.opens.end(), b) != t.opens.end()) {
      if (stop > 0 && p[0] <= stop) return p[0] * (1 - slip * s) / E - 1;
      if (take > 0 && p[0] >= take) return p[0] / E - 1;
    }
    double px = 0;
    if (walk(p, px)) return px / E - 1;
    if (t.later > 0 && b + 1 >= t.later) continue;  // the 5-minute rule acts on the day of the buy only (as the bridge)
    const double c = p.back(), z = (c / E - 1) / s;  // the bar finished: the rule, for the bars after it
    if (r.cut > 0 && z <= -r.cut) return c / E - 1;
    if (r.takeCap > 0) take = take > 0 ? std::min(take, E * (1 + r.takeCap * s)) : E * (1 + r.takeCap * s);
    if (r.trailAt > 0 && z >= r.trailAt) stop = std::max(stop, c * (1 - r.trail * s));
    else if (r.be > 0 && z >= r.be) stop = std::max(stop, E);
  }
  return t.close / E - 1;
}

// The 30-minute check (`nb` bars after the open): a trade bought in the opening auction and not yet sold by its bracket
// is sold at that bar's close when what it is expected to make from there is a loss. Its inputs, in its daily
// volatilities: {1, its return since the buy, the bars' range over the buy, the opening gap from the close before}.
constexpr std::size_t kCheckBars = 6;
struct CheckIn {
  bool ok = false;
  std::array<double, 4> x{};
  double c = 0;  // the check bar's close: the sale's price
};
inline CheckIn checkIn(const Trade& t, std::size_t nb = kCheckBars) {
  CheckIn r;
  const double E = t.entry, s = t.sigma;
  if (t.dayEntry && t.limit > 0 && std::fabs(E - t.limit) < 1e-9 * std::max(1.0, E)) return r;  // bought during the day
  if (t.bars.size() <= nb || !(t.prev > 0 && E > 0 && s > 0) || (t.later > 0 && t.later <= nb)) return r;
  double hi = E, lo = E;
  for (std::size_t b = 0; b < nb; ++b) {
    auto p = path(t.bars[b]);
    if (b == 0) p[0] = E;
    for (double v : p) {
      if ((t.stop > 0 && v <= t.stop) || (t.take > 0 && v >= t.take)) return r;  // sold by its bracket first
      hi = std::max(hi, v), lo = std::min(lo, v);
    }
  }
  r.c = t.bars[nb - 1].c;
  if (!(r.c > 0)) return r;
  r.x = {1.0, (r.c / E - 1) / s, (hi - lo) / E / s, (E / t.prev - 1) / s};
  r.ok = true;
  return r;
}
// Ridge regression of y on x (4 inputs, the first the constant, not penalised).
inline std::array<double, 4> ridge4(const std::vector<std::array<double, 4>>& X, const std::vector<double>& y, double lam = 1.0) {
  double A[4][5] = {};
  for (std::size_t k = 0; k < X.size(); ++k)
    for (int a = 0; a < 4; ++a) {
      for (int b = 0; b < 4; ++b) A[a][b] += X[k][a] * X[k][b];
      A[a][4] += X[k][a] * y[k];
    }
  for (int a = 1; a < 4; ++a) A[a][a] += lam;
  for (int c = 0; c < 4; ++c) {  // Gauss-Jordan
    int piv = c;
    for (int r = c + 1; r < 4; ++r) if (std::fabs(A[r][c]) > std::fabs(A[piv][c])) piv = r;
    for (int k = 0; k < 5; ++k) std::swap(A[c][k], A[piv][k]);
    if (std::fabs(A[c][c]) < 1e-12) return {};
    for (int r = 0; r < 4; ++r) {
      if (r == c) continue;
      const double f = A[r][c] / A[c][c];
      for (int k = c; k < 5; ++k) A[r][k] -= f * A[c][k];
    }
  }
  return {A[0][4] / A[0][0], A[1][4] / A[1][1], A[2][4] / A[2][2], A[3][4] / A[3][3]};
}

struct Score {
  double mean = 0, sd = 0, score = 0;
  std::size_t n = 0;
};
inline Score scoreOf(const std::vector<double>& x) {
  Score s;
  s.n = x.size();
  if (x.empty()) return s;
  for (double v : x) s.mean += v;
  s.mean /= double(x.size());
  for (double v : x) s.sd += (v - s.mean) * (v - s.mean);
  s.sd = std::sqrt(s.sd / double(std::max<std::size_t>(1, x.size() - 1)));
  s.score = s.sd > 0 ? s.mean / s.sd : 0;
  return s;
}

// The rule with the best risk-adjusted return after costs on `trades` (the fixed bracket among them; it keeps its
// place unless another beats it); the fixed bracket with fewer than `minTrades`.
inline Rule best(const std::vector<const Trade*>& trades, const std::vector<Rule>& rules, double slip, std::size_t minTrades = 30) {
  if (trades.size() < minTrades) return {};
  Rule pick{};
  double top = -1e300;
  for (const auto& r : rules) {
    std::vector<double> x;
    for (const Trade* t : trades) {
      const double v = replay(*t, r, slip);
      if (std::isfinite(v)) x.push_back(v - t->cost);
    }
    const double s = scoreOf(x).score;
    if (s > top + 1e-12 || (r.off() && s >= top - 1e-12)) top = s, pick = r;
  }
  return pick;
}

struct Learnt {
  Rule rule;                         // on every trade: the next session's
  std::vector<double> fixed, chosen;  // out of sample, each trade's result after costs: the fixed bracket, the rule learnt before its day
  std::vector<double> checked;        // the same with the 30-minute check learnt before its day (on the fixed bracket)
  std::array<double, 4> check{};      // the check's weights for the next session (all 0: none)
  std::size_t trades = 0, days = 0, checks = 0, checkSold = 0;
};

// Walk-forward: each day's trades under the rule learnt on the trades of the `window` days before it. Every trade's
// result under every rule is worked out once (a rule's result does not depend on when it is chosen).
// recovery: the rule chosen by its recovery period (the mean loss of its losing trades over its mean result a trade,
// after costs: the trades it takes to win back a loss), the shortest best, among the rules that gain; else by mean over sd
inline Learnt learn(std::vector<Trade>& all, double slip, std::size_t window = 250, std::size_t minTrades = 30, double minT = 2.0, bool recovery = false) {
  all.erase(std::remove_if(all.begin(), all.end(), [&](const Trade& t) { return !std::isfinite(replay(t, Rule{}, slip)); }), all.end());
  std::sort(all.begin(), all.end(), [](const Trade& a, const Trade& b) { return a.day < b.day; });
  const auto rules = grid();
  std::size_t off = 0;
  for (std::size_t q = 0; q < rules.size(); ++q) if (rules[q].off()) off = q;
  std::vector<std::vector<double>> res(all.size(), std::vector<double>(rules.size()));  // after costs
  for (std::size_t k = 0; k < all.size(); ++k)
    for (std::size_t q = 0; q < rules.size(); ++q) {
      const double v = replay(all[k], rules[q], slip);
      res[k][q] = (std::isfinite(v) ? v : replay(all[k], Rule{}, slip)) - all[k].cost;
    }
  // the 30-minute check: each trade's inputs, and what it makes from the check bar on under the fixed bracket (before
  // costs: they are paid either way); fitted on the trades [lo, hi) that have them (50 at least, else none)
  std::vector<CheckIn> chk(all.size());
  for (std::size_t k = 0; k < all.size(); ++k) chk[k] = checkIn(all[k]);
  const auto restOf = [&](std::size_t k) { return (1 + res[k][off] + all[k].cost) / (chk[k].c / all[k].entry) - 1; };
  const auto checkOn = [&](std::size_t lo, std::size_t hi) {
    std::vector<std::array<double, 4>> X;
    std::vector<double> y;
    for (std::size_t k = lo; k < hi; ++k)
      if (chk[k].ok) X.push_back(chk[k].x), y.push_back(restOf(k));
    return X.size() >= 50 ? ridge4(X, y) : std::array<double, 4>{};
  };
  const auto sells = [&](const std::array<double, 4>& w, std::size_t k) {
    if (!chk[k].ok || (w[0] == 0 && w[1] == 0 && w[2] == 0 && w[3] == 0)) return false;
    double v = 0;
    for (int a = 0; a < 4; ++a) v += w[a] * chk[k].x[a];
    return v < 0;
  };
  // the best rule on the trades [lo, hi): the highest mean over sd among the rules that beat the fixed bracket on the
  // same trades by a paired t of at least minT (one rule out of many always looks better on a few trades); else fixed
  const auto bestOn = [&](std::size_t lo, std::size_t hi) {
    if (hi - lo < minTrades && !recovery) return off;
    std::size_t pick = off, bestMean = off;
    double top = -1e300, topMean = -1e300;
    for (std::size_t q = 0; q < rules.size(); ++q) {
      double s1 = 0, s2 = 0, d1 = 0, d2 = 0, lossSum = 0, losses = 0;
      for (std::size_t k = lo; k < hi; ++k) {
        const double v = res[k][q], dv = v - res[k][off];
        s1 += v, s2 += v * v, d1 += dv, d2 += dv * dv;
        if (v < 0) lossSum -= v, losses += 1;
      }
      const double n = double(hi - lo), m = s1 / n, sd = std::sqrt(std::max(0.0, (s2 - n * m * m) / std::max(1.0, n - 1)));
      const double dm = d1 / n, dsd = std::sqrt(std::max(0.0, (d2 - n * dm * dm) / std::max(1.0, n - 1))), t = dsd > 0 ? dm / (dsd / std::sqrt(n)) : 0;
      if (recovery) {  // the adjusting rules on their own recovery period: never the fixed bracket (only the comparison's)
        if (q == off) continue;
        if (m > topMean + 1e-12) topMean = m, bestMean = q;  // none gaining: the adjusting rule with the best mean
        const double s = m > 0 ? -(losses > 0 ? lossSum / losses : 0.0) / m : -1e300;
        if (s > top + 1e-12) top = s, pick = q;
        continue;
      }
      if (q != off && t < minT) continue;
      const double s = sd > 0 ? m / sd : 0;
      if (s > top + 1e-12 || (q == off && s >= top - 1e-12)) top = s, pick = q;
    }
    return recovery && pick == off ? bestMean : pick;
  };
  Learnt L;
  std::vector<std::string> days;
  for (const auto& t : all) if (days.empty() || days.back() != t.day) days.push_back(t.day);
  L.trades = all.size(), L.days = days.size();
  std::size_t lo = 0, hi = 0;  // the trades before the day: [lo, hi)
  for (std::size_t d = 0; d < days.size(); ++d) {
    while (hi < all.size() && all[hi].day < days[d]) ++hi;
    const std::string first = d >= window ? days[d - window] : "";
    while (lo < hi && all[lo].day < first) ++lo;
    const std::size_t q = bestOn(lo, hi);
    const auto w = checkOn(lo, hi);
    for (std::size_t k = hi; k < all.size() && all[k].day == days[d]; ++k) {
      L.fixed.push_back(res[k][off]), L.chosen.push_back(res[k][q]);
      const bool sold = sells(w, k);
      L.checked.push_back(sold ? chk[k].c / all[k].entry - 1 - all[k].cost : res[k][off]);
      L.checks += chk[k].ok && (w[0] != 0 || w[1] != 0), L.checkSold += sold;
    }
  }
  std::size_t from = 0;
  const std::string first = days.size() > window ? days[days.size() - window] : "";
  while (from < all.size() && all[from].day < first) ++from;
  L.rule = rules[bestOn(from, all.size())];
  L.check = checkOn(from, all.size());
  return L;
}

// The day's 5-minute bars of a share from the store ([time, high, low, close, open?, volume?] by date), none when not kept.
inline std::vector<Bar> barsOf(const fs::path& dir, const std::string& day) {
  const fs::path f = dir / (day.substr(0, 7) + ".json");
  std::ifstream in(f);
  if (!in) return {};
  nlohmann::json j;
  try {
    in >> j;
  } catch (...) {
    return {};
  }
  if (!j.contains("days") || !j["days"].contains(day)) return {};
  std::vector<std::pair<std::string, Bar>> rows;
  double prev = NAN;
  for (const auto& x : j["days"][day]) {
    if (!x.is_array() || x.size() < 4) continue;
    Bar b;
    b.h = x[1].get<double>(), b.l = x[2].get<double>(), b.c = x[3].get<double>();
    b.o = x.size() > 4 && x[4].is_number() && x[4].get<double>() > 0 ? x[4].get<double>() : NAN;
    rows.push_back({x[0].get<std::string>(), b});
  }
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<Bar> out;
  for (auto& [tm, b] : rows) {
    if (!std::isfinite(b.o)) b.o = std::isfinite(prev) ? prev : b.c;
    prev = b.c;
    out.push_back(b);
  }
  return out;
}

}  // namespace intraday
