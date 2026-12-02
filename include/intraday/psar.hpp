// The PSAR engine's fused kernels (apps/ofm_intraday: the backtest, the nightly plan and the live 5-minute step all
// run these, so the live step is the backtest's own arithmetic).
//
//   advance  one 5-minute bar into a share's running state, fused: the gap and range volatility (short and long
//            averages), the state cell (the moves over 1, 6, 24 and 96 points in that volatility, and the volatility
//            against its longer average), the volatility state, and the Parabolic SAR at every period at once, with
//            its turns up
//   sweep    a share's whole series through advance, keeping each point's volatility, cell, state and turns
//   walk     a trade from a turn, every stop offset in the same walk (the SAR does not depend on the offset: one SAR,
//            one pass over the bars, each offset leaving at its own stop)
// Each runs per share; the back end (include/strategy/backend.hpp) runs the shares in parallel. A kernel writes only
// its own share's outputs, so every back end gives the same numbers.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string_view>
#include <vector>

namespace psar {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
inline const std::vector<double> E1{-1, 0, 1}, E6{-1, 0, 1}, E24{-1, 0, 1}, E96{-0.7, 0.7}, EV{0.8, 1.25};
constexpr std::size_t NCELL = 4 * 4 * 4 * 3 * 3;
// the stop's offsets from the SAR (in the share's 5-minute volatility); OFF[0]: the SAR itself
constexpr std::size_t NO = 5;
constexpr std::array<double, NO> OFF{0, -1, -0.5, 0.5, 1};
constexpr double SLIP_STOP = 0.1;  // a stop sells at its level less this much of the volatility
// the SAR's periods of risk: its acceleration's step (up to ten times it); the first is Wilder's
constexpr std::size_t NP = 6;
constexpr std::array<double, NP> STEPS{0.02, 0.01, 0.005, 0.002, 0.001, 0.0005};
// the volatility states the period is learnt for: the 5-minute volatility's level (4) and against its average (3)
inline const std::vector<double> EVL{0.001, 0.002, 0.004};
constexpr std::size_t NVS = 12;
constexpr std::size_t MIN_POINTS = 100;  // a point's state once this many came before it
constexpr std::size_t WIN = 97;          // the closes a state reads (the point and the 96 before)

struct Bar {
  double o = 0, h = 0, l = 0, c = 0, v = 0;
};

// An up trend's SAR: its level, the extreme (highest high), the acceleration and its step.
struct Sar {
  double sar = 0, ep = 0, af = 0, step = 0.02;
};

inline std::size_t bucket(double x, const std::vector<double>& edges) {
  std::size_t b = 0;
  for (double e : edges) b += x > e;
  return b;
}

// A share's running state after its last bar: what advance needs to take the next one, and what the last one gave.
struct State {
  std::size_t n = 0;                 // bars taken
  double vs = 0, vl = 0;             // the volatility's short and long averages (squared)
  double sigma = kNaN;               // the 5-minute volatility after the last bar
  std::array<double, WIN> closes{};  // the last closes, a ring (closes[(n - 1) % WIN]: the last bar's)
  Bar last, before;                  // the last two bars
  long cell = -1, vstate = -1;       // the last bar's state (-1: too few bars)
  struct Series {
    bool up = true;
    double sar = 0, ep = 0, af = 0;
  };
  std::array<Series, NP> series{};
  std::array<bool, NP> turn{};  // the SAR turned up at the last bar (bought at the next bar's open)

  double close(std::size_t back) const { return closes[(n - 1 - back) % WIN]; }
  // the up trend's SAR the turn at the last bar starts a trade with
  Sar upAt(std::size_t p) const { return Sar{series[p].sar, series[p].ep, series[p].af, STEPS[p]}; }
};

// The fused per-bar kernel: the bar into the state.
inline void advance(State& s, const Bar& b) {
  static const double k4 = 1 / (4 * std::log(2.0)), aS = 1 - std::pow(0.5, 1.0 / 24), aL = 1 - std::pow(0.5, 1.0 / 500);
  const std::size_t j = s.n;  // this bar's index in the series
  const double g = j > 0 ? std::log(b.o / s.last.c) : 0, r = std::log(b.h / b.l);
  const double v = g * g + k4 * r * r;
  s.vs = j == 0 ? v : s.vs + aS * (v - s.vs), s.vl = j == 0 ? v : s.vl + aL * (v - s.vl);
  s.sigma = std::max(std::sqrt(std::max(s.vs, 0.0)), 1e-4);
  s.turn.fill(false);
  if (j == 1) {  // the SAR starts from the first two bars
    const bool up = b.c >= s.last.c;
    for (std::size_t p = 0; p < NP; ++p) s.series[p] = {up, up ? s.last.l : s.last.h, up ? b.h : b.l, STEPS[p]};
  } else if (j >= 2) {
    for (std::size_t p = 0; p < NP; ++p) {
      auto& e = s.series[p];
      const double st = STEPS[p];
      double nx = e.sar + e.af * (e.ep - e.sar);
      if (e.up) {
        nx = std::min({nx, s.last.l, s.before.l});
        if (b.l < nx) e.up = false, e.sar = e.ep, e.ep = b.l, e.af = st;
        else { e.sar = nx; if (b.h > e.ep) e.ep = b.h, e.af = std::min(10 * st, e.af + st); }
      } else {
        nx = std::max({nx, s.last.h, s.before.h});
        if (b.h > nx) e.up = true, e.sar = e.ep, e.ep = b.h, e.af = st, s.turn[p] = true;
        else { e.sar = nx; if (b.l < e.ep) e.ep = b.l, e.af = std::min(10 * st, e.af + st); }
      }
    }
  }
  s.before = s.last, s.last = b, s.closes[j % WIN] = b.c, s.n = j + 1;
  s.cell = -1, s.vstate = -1;
  if (j < MIN_POINTS) return;
  const auto mv = [&](std::size_t k) { return std::log(b.c / s.close(k)) / (s.sigma * std::sqrt(double(k))); };
  const double reg = std::sqrt(std::max(s.vs, 1e-12) / std::max(s.vl, 1e-12));
  s.cell = long((((bucket(mv(1), E1) * 4 + bucket(mv(6), E6)) * 4 + bucket(mv(24), E24)) * 3 + bucket(mv(96), E96)) * 3 + bucket(reg, EV));
  s.vstate = long(bucket(s.sigma, EVL) * 3 + bucket(reg, EV));
}

// The SAR for the next bar of an open trade, from the state after the last one (never above the last two lows).
inline double nextSar(const Sar& z, const State& s) {
  return std::min({z.sar + z.af * (z.ep - z.sar), s.last.l, s.n >= 2 ? s.before.l : s.last.l});
}

// The stop for the next bar: its SAR plus the offset, in the volatility at the last close.
inline double stopLevel(double sar, double off, const State& s) { return sar + off * s.sigma * s.last.c; }

// The bar did not reach the stop: the SAR moves to its level for this bar, the extreme and acceleration follow.
inline void carry(Sar& z, double sar, const Bar& x) {
  z.sar = sar;
  if (x.h > z.ep) z.ep = x.h, z.af = std::min(10 * z.step, z.af + z.step);
}

// Where the bar reaches the stop, walked along its likely path (an up bar open, low, high, close; a down bar open,
// high, low, close; its open reached from `from`): the exit price (the stop less the slip; a gap through it fills at
// the open), or NaN when it does not.
inline double hit(const Bar& x, double from, double stop, double slip) {
  const double pts[4] = {x.o, x.c >= x.o ? x.l : x.h, x.c >= x.o ? x.h : x.l, x.c};
  for (int p = 0; p < 4; ++p)
    if (pts[p] <= stop) return std::min(p == 0 ? from : pts[p - 1], stop) - slip;
  return kNaN;
}

// A share's series, swept: each point's volatility, cell, volatility state, and per period its turns up (with the
// up trend's SAR after the turning bar); the state at the end (for the plan).
struct Swept {
  std::vector<double> sigma;
  std::vector<long> cell, vstate;
  std::array<std::vector<char>, NP> turn;
  std::array<std::vector<Sar>, NP> upAt;
  State end;
};

inline void sweep(const std::vector<Bar>& bars, Swept& w) {
  const std::size_t n = bars.size();
  w.sigma.assign(n, kNaN), w.cell.assign(n, -1), w.vstate.assign(n, -1);
  for (std::size_t p = 0; p < NP; ++p) w.turn[p] = std::vector<char>(n, 0), w.upAt[p] = std::vector<Sar>(n);
  State s;
  for (std::size_t j = 0; j < n; ++j) {
    advance(s, bars[j]);
    w.sigma[j] = s.sigma, w.cell[j] = s.cell, w.vstate[j] = s.vstate;
    for (std::size_t p = 0; p < NP; ++p)
      if (s.turn[p]) w.turn[p][j] = 1, w.upAt[p][j] = s.upAt(p);
  }
  w.end = s;
}

// A trade from the turn at bar j (bought at bar j + 1's open), every offset in one walk: each offset's return and
// the bar it sold at; false when the series ends before the last of them sold.
inline bool walk(const std::vector<Bar>& bars, const Swept& w, std::size_t p, std::size_t j, std::array<double, NO>& ret,
                 std::array<std::size_t, NO>& at) {
  Sar z = w.upAt[p][j];
  const double E = bars[j + 1].o;
  std::array<bool, NO> open;
  open.fill(true);
  std::size_t left = NO;
  double from = E;
  for (std::size_t k = j + 1; k < bars.size() && left; ++k) {
    const double sar = std::min({z.sar + z.af * (z.ep - z.sar), bars[k - 1].l, k >= 2 ? bars[k - 2].l : bars[k - 1].l});
    const double sg = w.sigma[k - 1], ref = bars[k - 1].c;
    for (std::size_t o = 0; o < NO; ++o) {
      if (!open[o]) continue;
      const double x = hit(bars[k], from, sar + OFF[o] * sg * ref, SLIP_STOP * sg * ref);
      if (std::isfinite(x)) open[o] = false, --left, ret[o] = x / E - 1, at[o] = k;
    }
    carry(z, sar, bars[k]);
    from = bars[k].c;
  }
  return left == 0;
}

// The round trip as a share of the amount, a side's spread included (IBKR's fixed pricing; none: an order that buys
// nothing). UK: GBP 0.5% stamp duty unless stamp-free (AIM).
inline double roundTrip(const char* m, double amount, double price, bool stampFree, double slipBp) {
  if (!(amount > 0)) return std::numeric_limits<double>::infinity();
  const std::string_view mk(m);
  const double sh = price > 0 ? std::max(1.0, std::floor(amount / price)) : 1.0;
  double side = 0, extra = 0;
  if (mk == "UK") side = std::max(1.0, 0.0005 * amount) + std::max(0.10, 0.000045 * amount) + 0.06, extra = stampFree ? 0 : 0.005 * amount;
  else if (mk == "US") side = std::max(0.35, 0.0035 * sh) + 0.0005 * sh, extra = 0.0000278 * amount + std::min(8.30, 0.000166 * sh);
  else side = std::max(1.25, 0.0005 * amount) + 0.0001 * amount;
  return (2 * side + extra) / amount + 2 * slipBp / 1e4;
}

}  // namespace psar
