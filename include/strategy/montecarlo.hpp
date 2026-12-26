// The nested Monte Carlo of apps/ofm_strategy.
//
//   outer  resets on the real market: after each close t0 the simulation is reset to the real daily OHLCV up to t0's
//          close: the real prices, the real tradable shares and the candidates of the day.
//   inner  `paths` futures of H sessions from t0, each built from blocks of `block` whole real days drawn from the
//          `window` sessions up to t0 (never later): every share takes its own bar of the drawn day (open, high, low
//          and close relative to its close before), so the cross-section (a market fall on the same day for all) and the
//          short runs of volatility are kept. On each path each candidate's slot is the trade that would be placed: its
//          buy limit (as the buys go in, Data::Entry, or all day), its take-profit and stop fixed at the buy, held up to the
//          horizon's last close, its round trip at the broker paid (McOrder).
//   real   the one real future after t0 through the same simulator: where it falls among the simulated ones
//          (its percentile, and whether inside the 5-95% band) says whether the simulation is honest.
//
// The fused kernel: one path's draw and every share's slot on it in one pass, run in parallel over the paths by the
// chosen back end. The random numbers are counter-based (a hash of the seed, the reset's date and the path), so every back
// end draws the same paths and gives the same results.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "strategy/backend.hpp"
#include "strategy/strategy.hpp"

namespace strat {

struct McSpec {
  std::size_t paths = 500, horizon = 21, block = 5, window = 750;
  std::uint64_t seed = 1;
};

// A candidate's trade as it would be placed after t0's close, its levels as fractions of that close: the buy limit
// (allDay: working the rest of the session too, else as it goes in only), the take-profit and the stop (0: none),
// the fraction of the stop's level a stop sells at (its slip), its round trip at the broker (a fraction of the
// order, paid when it fills), and its holding period (sessions: sold at the close of its last).
struct McOrder {
  double lim = 0, take = 0, stop = 0, slip = 1;
  bool allDay = false;
  std::size_t hold = 1;
  // the order's size (the market's currency; 0: any) and the prices' unit (100: pence): a limit during the day, the buy's
  // or the take-profit's, fills only on the value the day traded beyond it, as in the learner and the backtest
  double amount = 0, unit = 1;
  double cost = 0;  // its round trip at the broker, a fraction of the order: charged once it is bought
};

// The first real day a reset at t0 may draw: `window` back, and none before the entries are known (a path's first day is
// bought on its entry).
inline std::size_t mcFirst(const Data& d, std::size_t t0, const McSpec& s) {
  const std::size_t hi = t0 > 1 ? t0 : 1;
  return std::min(hi, std::max(hi > s.window ? hi - s.window : 1, d.entryFrom));
}

// A share's drift adjustment for a reset (a factor on each simulated day's bar): exp(market's mean daily log move
// over the window - the share's own), both from the window before t0 only: the futures carry the share's risk, not
// its past trend.
inline double mcAdjust(const Data& d, std::size_t t0, std::size_t i, const McSpec& s) {
  const std::size_t hi = t0 > 1 ? t0 : 1, lo = mcFirst(d, t0, s);
  double si = 0, ni = 0, sm = 0, nm = 0;
  for (std::size_t q = lo; q <= hi; ++q) {
    const double r = d.ret[q * d.N + i];
    if (std::isfinite(r)) si += r, ni += 1;
    sm += d.mkt[q], nm += 1;
  }
  return ni > 20 && nm > 0 ? std::exp(sm / nm - si / ni) : 1.0;
}

inline std::uint64_t mcMix(std::uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

// The days of a simulated path: blocks of whole real days from [mcFirst, t0], each block's start drawn by the
// counter-based hash; or, for the real path (key 0 with real = true), the days after t0.
inline void mcDays(const Data& d, std::size_t t0, const McSpec& s, std::uint64_t key, bool real, std::vector<std::size_t>& out) {
  out.clear();
  if (real) {
    for (std::size_t j = 1; j <= s.horizon && t0 + j < d.T; ++j) out.push_back(t0 + j);
    return;
  }
  const std::size_t hi = t0 > 1 ? t0 : 1;  // the last day that may be drawn (never after t0)
  const std::size_t lo = mcFirst(d, t0, s), B = std::max<std::size_t>(1, s.block);
  std::uint64_t h = key;
  const std::size_t span = hi + 1 > lo + B ? hi + 1 - lo - B + 1 : 1;
  while (out.size() < s.horizon) {
    h = mcMix(h);
    const std::size_t b = lo + std::size_t(h % span);
    for (std::size_t j = 0; j < B && out.size() < s.horizon; ++j) out.push_back(std::min(hi, b + j));
  }
}

// A share's slot on a path: from the real close of t0, the drawn days' bars on the path's price (adj: the drift
// adjustment; scale: the network's volatility scale, each drawn day's relative bar raised to it; pre: those bars as
// ratios to their day's previous close raised to `scale`, 4 a day: open, high, low, close; null: computed here),
// traded as the order says. The first day, from its entry on (Data::Entry): bought at its price under the limit, else (allDay) at the limit once the
// value the day traded under it covers the order; the stop then sells at its level (or the open through a gap) with
// its slip, the take-profit at its level once the value traded over it covers the order (bought during the day: only
// when the day closed over it); a day that reached both: the stop. The next days: an open through either level sells
// there, else the stop, then the take-profit; the close of its holding period's last session (or the horizon's)
// otherwise.
// Its return after its round trip (not bought: 0; bought: whether it was): the simulation chooses on what the trades
// keep, so a volatile share that costs more to trade is not taken for its wider futures alone.
inline double mcSlot(const Data& d, std::size_t t0, std::size_t i, const std::vector<std::size_t>& days, const McOrder& ord, double adj = 1.0,
                     double scale = 1.0, const double* pre = nullptr, bool* bought = nullptr) {
  const std::size_t N = d.N;
  if (bought) *bought = false;
  const double c0 = d.refAt(t0 * N + i);  // the orders' reference (with a lead: the open its move implies)
  if (!(c0 > 0)) return 0.0;
  const double lim = ord.lim * c0, tk = ord.take * c0, sl = ord.stop * c0;
  double last = c0, E = 0, X = 0, mark = 0;
  bool in = false, open = false;
  std::size_t kq = 0;
  for (std::size_t q : days) {
    const double* r4 = pre && scale != 1.0 ? pre + 4 * kq : nullptr;
    ++kq;
    const double pc = q > 0 ? d.Cf[(q - 1) * N + i] : 0.0, C = d.C[q * N + i];
    const Data::Entry b = kq == 1 ? d.entryAt(q, i) : Data::Entry{d.O[q * N + i], d.H[q * N + i], d.L[q * N + i], d.V[q * N + i], kNaN, d.highFirst(q, i)};
    if (!(pc > 0 && C > 0 && b.O > 0 && b.H > 0 && b.L > 0)) continue;  // no bar that day: flat
    // the day's bar on the path's price; its first from the drawn day's own reference (a lead's move known then, the
    // later days' not)
    const double base = last * adj * (kq == 1 && !d.ref.empty() ? std::pow(pc / d.ref[(q - 1) * N + i], scale) : 1.0);
    const auto bar = [&](double x) { return scale == 1.0 ? base * x / pc : base * std::pow(x / pc, scale); };
    const double o = r4 ? base * r4[0] : bar(b.O), h = r4 ? base * r4[1] : bar(b.H), l = r4 ? base * r4[2] : bar(b.L), c = r4 ? base * r4[3] : bar(C);
    last = c;
    // the value the drawn day traded beyond level x on the path (its volume spread evenly over its range, under x for a
    // buy, over it for a sale) covers the order: a low or a high that only touches a limit fills nothing there
    const double V = b.V;
    const auto covers = [&](double x, bool under) {
      if (!(ord.amount > 0) || !(V > 0) || !(h > l)) return true;
      const double part = under ? (std::min(h, x) - l) / (h - l) : (h - std::max(l, x)) / (h - l);
      return V * part * x / ord.unit >= ord.amount;
    };
    if (!in) {  // the buy: its first session only
      if (kq > 1) return 0.0;
      bool late = false;
      if (o <= lim) E = o;
      else if (ord.allDay && l < lim && covers(lim, true)) E = lim, late = true;
      else return 0.0;
      in = true;
      if (bought) *bought = true;
      const bool tH = tk > 0 && (late ? tk > E && c >= tk : o >= tk || (h >= tk && covers(tk, false)));
      const bool stopped = sl > 0 && l <= sl && !(tH && !late && (o >= tk || b.highFirst));
      X = stopped ? std::min(sl, E) * ord.slip : tH ? std::max(tk, E) : c, mark = c;
      open = !stopped && !tH;
      if (!open || kq >= ord.hold) break;
      continue;
    }
    if (sl > 0 && o <= sl) X = o * ord.slip, open = false;
    else if (tk > 0 && o >= tk) X = o, open = false;
    else if (sl > 0 && l <= sl && !(tk > 0 && h >= tk && covers(tk, false) && b.highFirst)) X = sl * ord.slip, open = false;
    else if (tk > 0 && h >= tk && covers(tk, false)) X = tk, open = false;
    else mark = c;
    if (!open || kq >= ord.hold) break;
  }
  return in ? (open ? mark : X) / E - 1 - ord.cost : 0.0;
}

// Real day q's bar of share i as ratios to its previous close raised to scale (4: open, high, low, close); zeros
// without a previous close. entry: the session from its entry (a path's first day), not the whole of it.
inline void mcBar4(const Data& d, std::size_t i, std::size_t q, double scale, bool entry, double* o4) {
  const std::size_t N = d.N;
  const double pc = q > 0 ? d.Cf[(q - 1) * N + i] : 0.0;
  if (!(pc > 0)) {
    o4[0] = o4[1] = o4[2] = o4[3] = 0.0;
    return;
  }
  const Data::Entry b = entry ? d.entryAt(q, i) : Data::Entry{d.O[q * N + i], d.H[q * N + i], d.L[q * N + i]};
  o4[0] = std::pow(b.O / pc, scale), o4[1] = std::pow(b.H / pc, scale), o4[2] = std::pow(b.L / pc, scale);
  o4[3] = std::pow(d.C[q * N + i] / pc, scale);
}

// The fused kernel's table: a share's bars (mcBar4) over every real day a reset's paths draw from, computed once a
// reset and read by every path, instead of raising each drawn day's bar to the network's scale again on each path
// (the days repeat: a few hundred real days serve thousands of path days). The same numbers.
struct McTable {
  std::size_t lo = 1, hi = 0;  // the days held (none: lo > hi)
  std::vector<double> r, e;    // 4 a day, from lo: the whole sessions, and from their entries
};
inline void mcTable(const Data& d, std::size_t t0, std::size_t i, double scale, const McSpec& s, McTable& out) {
  out.lo = 1, out.hi = 0, out.r.clear(), out.e.clear();
  if (scale == 1.0) return;  // mcSlot needs no ratios then
  const std::size_t hi = t0 > 1 ? t0 : 1, lo = mcFirst(d, t0, s);  // as mcDays
  out.lo = lo, out.hi = hi, out.r.resize(4 * (hi - lo + 1)), out.e.resize(out.r.size());
  for (std::size_t q = lo; q <= hi; ++q) mcBar4(d, i, q, scale, false, &out.r[4 * (q - lo)]), mcBar4(d, i, q, scale, true, &out.e[4 * (q - lo)]);
}

// A path's bars for share i as mcSlot's `pre`, read from the reset's table where it holds the day (any other day
// computed here).
inline void mcRatios(const Data& d, std::size_t i, const std::vector<std::size_t>& days, double scale, std::vector<double>& out, const McTable* tab = nullptr) {
  out.assign(4 * days.size(), 0.0);
  if (scale == 1.0) return;  // mcSlot computes these itself then
  for (std::size_t k = 0; k < days.size(); ++k) {
    const std::size_t q = days[k];
    if (tab && q >= tab->lo && q <= tab->hi) std::copy_n(&(k ? tab->r : tab->e)[4 * (q - tab->lo)], 4, &out[4 * k]);
    else mcBar4(d, i, q, scale, k == 0, &out[4 * k]);
  }
}

// One reset's simulated book returns (a slot each for the listed shares, 1/k each; cash 0), path by path on the
// back end, and each share's slot returns (for the orders): book[path], share[s * paths + path].
struct McReset {
  std::vector<double> book, share;
};

// A share's futures as the encoder shapes them (include/strategy/ecga.hpp): each drawn day's move times scale, and
// drift (a log return over the horizon) spread evenly over its days.
struct McShape {
  double scale = 1, drift = 0;
};

// shape: each listed share's from the encoder (empty: the plain Monte Carlo).
inline void mcRun(const Data& d, std::size_t t0, const std::vector<std::size_t>& list, const std::vector<McOrder>& orders, std::size_t k, const McSpec& s,
                  const Backend& b, McReset& r, const std::vector<McShape>& shape = {}) {
  const std::size_t P = s.paths, S = list.size();
  r.book.assign(P, 0.0), r.share.assign(S * P, 0.0);
  std::vector<double> adj(S), sc(S, 1.0);
  for (std::size_t j = 0; j < S; ++j) {
    const McShape sh = j < shape.size() ? shape[j] : McShape{};
    adj[j] = mcAdjust(d, t0, list[j], s) * (sh.drift != 0 ? std::exp(sh.drift / double(s.horizon)) : 1.0), sc[j] = sh.scale;
  }
  std::vector<McTable> tab(S);  // the fused kernel: each share's scaled bars once for the reset
  b.parallelFor(S, [&](std::size_t a, std::size_t e) {
    for (std::size_t j = a; j < e; ++j) mcTable(d, t0, list[j], sc[j], s, tab[j]);
  });
  b.parallelFor(P, [&](std::size_t a, std::size_t e) {
    std::vector<std::size_t> days;
    std::vector<double> pre;
    for (std::size_t p = a; p < e; ++p) {
      mcDays(d, t0, s, mcMix(s.seed ^ mcMix(std::uint64_t(dayNum(d.days[t0])) * 1000003ULL + p)), false, days);
      double sum = 0;
      for (std::size_t j = 0; j < S; ++j) {
        mcRatios(d, list[j], days, sc[j], pre, &tab[j]);
        const double x = mcSlot(d, t0, list[j], days, orders[j], adj[j], sc[j], pre.data());
        r.share[j * P + p] = x, sum += x;
      }
      r.book[p] = sum / double(std::max<std::size_t>(1, k));
    }
  });
}

// The real future after t0 through the same simulator: the book's return.
inline double mcReal(const Data& d, std::size_t t0, const std::vector<std::size_t>& list, const std::vector<McOrder>& orders, std::size_t k, const McSpec& s) {
  std::vector<std::size_t> days;
  mcDays(d, t0, s, 0, true, days);
  double sum = 0;
  for (std::size_t j = 0; j < list.size(); ++j) sum += mcSlot(d, t0, list[j], days, orders[j]);
  return sum / double(std::max<std::size_t>(1, k));
}

// The book the simulation chooses: of the candidates (their slot returns on the same paths, share[j * paths + p]),
// the k that together give the most value: the mean over the paths of log(1 + book), the book's slots 1/k each (an
// unbought slot cash), after each trade's round trip, less esl times its expected shortfall (the mean loss of its worst 2.5% of futures, a fraction
// of the book): the tail priced, not only the mean. Greedy: each step adds the candidate that raises it most; ties to
// the earlier candidate (the higher score). The paths keep the days the market moved together, so shares that fall
// together add less than their means. Returns candidate positions.
inline double mcBookValue(const std::vector<double>& sum, const double* add, std::size_t paths, double kk, double esl, std::vector<double>& tmp) {
  double v = 0;
  if (esl > 0) tmp.resize(paths);
  for (std::size_t p = 0; p < paths; ++p) {
    const double x = (sum[p] + (add ? add[p] : 0.0)) / kk;
    v += std::log(std::max(1e-9, 1.0 + x));
    if (esl > 0) tmp[p] = x;
  }
  v /= double(paths);
  if (esl > 0) {
    const std::size_t n = std::max<std::size_t>(1, paths / 40);
    std::nth_element(tmp.begin(), tmp.begin() + std::ptrdiff_t(n - 1), tmp.end());
    double es = 0;
    for (std::size_t q = 0; q < n; ++q) es += tmp[q];
    v += esl * es / double(n);  // es is a (negative) return: its mean over the tail lowers the value
  }
  return v;
}

// group (optional): each candidate's group; the book takes at most one candidate of a group (its representative).
// grow: the number of orders learnt too: candidates are added, each its slot of 1/k, for as long as the next raises the
// book's value (its expected log growth, its tail priced) and no longer; most orders do not fill (an unfilled slot is
// cash on its paths), so the book may hold more orders than slots, and too many filling at once is the paths' risk.
inline std::vector<std::size_t> mcChoose(const McReset& r, std::size_t candidates, std::size_t paths, std::size_t k, double esl,
                                         const std::vector<int>& group = {}, bool grow = false) {
  std::vector<std::size_t> chosen;
  std::vector<char> used(candidates, 0), groupUsed(group.empty() ? 0 : std::size_t(*std::max_element(group.begin(), group.end()) + 1), 0);
  std::vector<double> sum(paths, 0.0), tmp;
  const double kk = double(std::max<std::size_t>(1, k));
  for (std::size_t step = 0; step < (grow ? candidates : std::min(k, candidates)); ++step) {
    std::size_t best = candidates;
    double bestV = grow ? mcBookValue(sum, nullptr, paths, kk, esl, tmp) : -1e300;  // grow: only a candidate that raises it
    for (std::size_t j = 0; j < candidates; ++j) {
      if (used[j] || (!group.empty() && groupUsed[std::size_t(group[j])])) continue;
      const double v = mcBookValue(sum, &r.share[j * paths], paths, kk, esl, tmp);
      if (v > bestV + 1e-12) bestV = v, best = j;
    }
    if (best == candidates) break;
    used[best] = 1, chosen.push_back(best);
    if (!group.empty()) groupUsed[std::size_t(group[best])] = 1;
    for (std::size_t p = 0; p < paths; ++p) sum[p] += r.share[best * paths + p];
  }
  return chosen;
}

// The book and its number of orders learnt together (no count given): the market's money split evenly over m orders,
// each candidate's slot on a path its simulated return after its round trip times the part of the slot its amount
// fills (sizeOf: the order's amount at m orders, at most what the share trades, and that part). Greedy: at each m the
// candidate that raises the value most (one per group), the book's value at m its log growth with the tail priced
// (mcBookValue, m slots); the count the m of the highest value (the fewest on a tie). An unfilled order's slot is cash
// (exactly 0 on its paths). Returns the candidates in the order taken, the first count of them the book.
struct McCount {
  std::vector<std::size_t> order;  // the candidates in the order the greedy took them
  std::size_t count = 0;           // the book: the first count of them
  std::vector<double> value;       // the book's value at each m (value[m - 1])
};
template <class SizeOf>
inline McCount mcChooseCount(const McReset& r, std::size_t candidates, std::size_t paths, double esl, const std::vector<int>& group, SizeOf sizeOf) {
  const std::size_t n = candidates;
  McCount out;
  std::vector<char> used(n, 0), groupUsed(group.empty() ? 0 : std::size_t(*std::max_element(group.begin(), group.end()) + 1), 0);
  std::vector<double> sum(paths), add(paths), tmp;
  // candidate j's slot on each path at m orders: its return times the part of the slot its amount is; 0 where it does
  // not fill, or where its amount does not buy a share
  const auto slotAt = [&](std::size_t j, std::size_t m, double* outp) {
    const double part = sizeOf(j, m);
    for (std::size_t p = 0; p < paths; ++p) outp[p] = part > 0 ? r.share[j * paths + p] * part : 0.0;
  };
  double best = -1e300;
  for (std::size_t m = 1; m <= n; ++m) {
    std::fill(sum.begin(), sum.end(), 0.0);
    for (std::size_t j : out.order) {  // the book so far, each order at the size m orders give it
      slotAt(j, m, add.data());
      for (std::size_t p = 0; p < paths; ++p) sum[p] += add[p];
    }
    std::size_t pick = n;
    double v = -1e300;
    for (std::size_t j = 0; j < n; ++j) {
      if (used[j] || (!group.empty() && groupUsed[std::size_t(group[j])])) continue;
      slotAt(j, m, add.data());
      const double vj = mcBookValue(sum, add.data(), paths, double(m), esl, tmp);
      if (vj > v + 1e-12) v = vj, pick = j;
    }
    if (pick == n) break;
    used[pick] = 1, out.order.push_back(pick), out.value.push_back(v);
    if (!group.empty()) groupUsed[std::size_t(group[pick])] = 1;
    if (v > best + 1e-12) best = v, out.count = m;
  }
  return out;
}

// The q-quantile of values sorted already (linear between the nearest two).
inline double mcQuantileSorted(const std::vector<double>& x, double q) {
  if (x.empty()) return kNaN;
  const double at = q * double(x.size() - 1);
  const std::size_t lo = std::size_t(at);
  return lo + 1 < x.size() ? x[lo] + (at - double(lo)) * (x[lo + 1] - x[lo]) : x[lo];
}
inline double mcQuantile(std::vector<double> x, double q) {
  std::sort(x.begin(), x.end());
  return mcQuantileSorted(x, q);
}

}  // namespace strat
