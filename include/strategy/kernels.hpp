// The fused kernels of apps/ofm_strategy (run by the chosen back end; include/strategy/backend.hpp).
#pragma once

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

#include "strategy/backend.hpp"
#include "strategy/strategy.hpp"

namespace strat {

struct PrepareSpec {
  std::size_t roll = 5;        // a close carried over at most this many missing bars
  std::size_t volWindow = 60;  // the volatility's sessions
  std::size_t volMin = 40;     // the fewest returns a volatility needs
  std::size_t valWindow = 20;  // the median traded value's bars
  double unit = 1.0;           // prices per unit of the currency (the UK's pence: 100)
};

// The standard normal's quantile (Acklam's rational approximation, relative error under 1.2e-9).
inline double normalQuantile(double p) {
  static const double a[] = {-3.969683028665376e+01, 2.209460984245205e+02, -2.759285104469687e+02, 1.383577518672690e+02, -3.066479806614716e+01, 2.506628277459239e+00};
  static const double b[] = {-5.447609879822406e+01, 1.615858368580409e+02, -1.556989798598866e+02, 6.680131188771972e+01, -1.328068155288572e+01};
  static const double c[] = {-7.784894002430293e-03, -3.223964580411365e-01, -2.400758277161838e+00, -2.549732539343734e+00, 4.374664141464968e+00, 2.938163982698783e+00};
  static const double e[] = {7.784695709041462e-03, 3.224671290700398e-01, 2.445134137142996e+00, 3.754408661907416e+00};
  if (p < 0.02425) {
    const double q = std::sqrt(-2 * std::log(p));
    return (((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) / ((((e[0] * q + e[1]) * q + e[2]) * q + e[3]) * q + 1);
  }
  if (p > 1 - 0.02425) return -normalQuantile(1 - p);
  const double q = p - 0.5, r = q * q;
  return (((((a[0] * r + a[1]) * r + a[2]) * r + a[3]) * r + a[4]) * r + a[5]) * q / (((((b[0] * r + b[1]) * r + b[2]) * r + b[3]) * r + b[4]) * r + 1);
}

// A window's volatility with its outliers rolled to their bound: a return is an outlier when it lies further from the
// window's median than the window's own size makes likely (Chauvenet's criterion on the median absolute deviation:
// a deviation fewer than half an observation of n would reach), and it counts at that bound, not its full size. One
// extreme day (a +21% session) no longer widens every level learnt from the volatility for the whole window; a share
// whose moves are wide day after day keeps its width. scratch: reused.
inline double robustVol(const std::vector<double>& win, std::vector<double>& scratch) {
  const std::size_t n = win.size();
  scratch = win;
  std::nth_element(scratch.begin(), scratch.begin() + long(n / 2), scratch.end());
  const double med = scratch[n / 2];
  for (auto& x : scratch) x = std::fabs(x - med);
  std::nth_element(scratch.begin(), scratch.begin() + long(n / 2), scratch.end());
  const double scale = 1.4826 * scratch[n / 2];  // the deviation's normal-equivalent standard deviation
  const double bound = scale * normalQuantile(1 - 1 / (4 * double(n)));
  double s1 = 0, s2 = 0;
  for (double x : win) {
    const double y = std::clamp(x, med - bound, med + bound);
    s1 += y, s2 += y * y;
  }
  return std::sqrt(std::max(0.0, s2 / double(n) - (s1 / double(n)) * (s1 / double(n))));
}

// One share's sweep over its days, fused: the carried-forward close, its log return, the rolling volatility (its
// outliers rolled to their bound, robustVol), the median traded value of the last bars, and the first bar. Each
// output at day t uses days <= t only.
inline void fusedShare(Data& d, std::size_t i, const PrepareSpec& s) {
  const std::size_t T = d.T, N = d.N;
  double last = kNaN;
  std::size_t gap = 0;
  d.first[i] = T;
  std::vector<double> win, scratch;  // the volatility's returns, a ring
  win.reserve(s.volWindow);
  std::size_t head = 0;
  std::vector<double> vals, tmp;  // the traded values of the last bars
  vals.reserve(s.valWindow);
  for (std::size_t t = 0; t < T; ++t) {
    const std::size_t k = t * N + i;
    const double c = d.C[k];
    double cf = kNaN;
    if (std::isfinite(c) && c > 0) {
      cf = c, gap = 0;
      if (d.first[i] == T) d.first[i] = t;
      const double v = d.V[k];
      if (std::isfinite(v) && v >= 0) {
        if (vals.size() == s.valWindow) vals.erase(vals.begin());
        vals.push_back(c * v / s.unit);
      }
    } else if (std::isfinite(last) && ++gap <= s.roll) {
      cf = last;
    }
    d.Cf[k] = cf;
    double r = kNaN;
    if (std::isfinite(cf) && std::isfinite(last)) r = std::log(cf / last);
    d.ret[k] = r;
    if (std::isfinite(r)) {
      if (win.size() < s.volWindow) win.push_back(r);
      else win[head] = r, head = (head + 1) % s.volWindow;
    }
    d.sigma[k] = win.size() >= s.volMin ? robustVol(win, scratch) : kNaN;
    if (vals.size() == s.valWindow && std::isfinite(c)) {
      tmp = vals;
      std::nth_element(tmp.begin(), tmp.begin() + long(tmp.size() / 2), tmp.end());
      d.value[k] = tmp[tmp.size() / 2];
    } else {
      d.value[k] = kNaN;
    }
    if (std::isfinite(cf)) last = cf;
  }
}

struct UniverseSpec {
  double minValue = 0;       // the median traded value of the 20 bars before (the market's currency)
  std::size_t warmup = 260;  // sessions since a share's first bar before it is tradable
  std::size_t seen = 22;     // ... before it is seen: learnt from, and in the market's return
};

// One day's universe and market return, fused: each share live after the close of t (a real bar, a median traded
// value of at least minValue and a volatility), seen with `seen` sessions of history (the model learns from it, and
// the day's mean return is over these: the market's, whatever a strategy's warm-up) and tradable with `warmup`.
inline void fusedDay(Data& d, std::size_t t, const UniverseSpec& u, std::vector<char>& in, std::vector<char>& seen) {
  const std::size_t N = d.N;
  double s = 0, n = 0;
  for (std::size_t i = 0; i < N; ++i) {
    const std::size_t k = t * N + i;
    const bool live = std::isfinite(d.C[k]) && d.first[i] < d.T && std::isfinite(d.sigma[k]) && d.sigma[k] > 0 && std::isfinite(d.value[k]) &&
                      d.value[k] >= u.minValue;
    seen[k] = live && t >= d.first[i] + u.seen, in[k] = live && t >= d.first[i] + u.warmup;
    if (seen[k] && std::isfinite(d.ret[k])) s += d.ret[k], n += 1;
  }
  d.mkt[t] = n > 0 ? s / n : 0.0;
}

// The kernels over the whole panel on a back end: shares in parallel, then days in parallel.
inline void prepare(Data& d, const PrepareSpec& p, const UniverseSpec& u, std::vector<char>& in, std::vector<char>& seen, const Backend& b) {
  const std::size_t T = d.T, N = d.N;
  d.Cf.assign(T * N, kNaN), d.ret.assign(T * N, kNaN), d.sigma.assign(T * N, kNaN), d.value.assign(T * N, kNaN);
  d.first.assign(N, T), d.mkt.assign(T, 0.0), in.assign(T * N, 0), seen.assign(T * N, 0);
  b.parallelFor(N, [&](std::size_t a, std::size_t e) {
    for (std::size_t i = a; i < e; ++i) fusedShare(d, i, p);
  });
  b.parallelFor(T, [&](std::size_t a, std::size_t e) {
    for (std::size_t t = a; t < e; ++t) fusedDay(d, t, u, in, seen);
  });
}

}  // namespace strat
