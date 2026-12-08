// The intraday entry (stage 2 of the 5-minute checks' buying): each share's own rule for buying during the session,
// learnt on its 5-minute bars (the store svr-net/eod-intraday: <EXCHANGE>/<SYMBOL>/<yyyy-mm>.json) with the recent
// sessions weighing most. A rule: buy once the price comes down `depth` daily volatilities (sigma) under the day's
// open, from the second bar to `kCutoffBars` before the close; then the take-profit `take` sigma over the buy (0: none),
// the stop `stop` sigma under it (always), else sold at the close. After the round trip's costs.
//
// The learning, walk-forward: every rule's result on every day is worked out once, by a fused kernel (one pass over the
// day's bars for each depth scores every (take, stop) at once, branch-free so it vectorises); a rule's record is an
// exponentially decayed sum (S = lambda * S + the day's result: O(1) a day and rule, lambda = 2^(-1/halflife)), and
// each day trades the rule with the best record learnt on the days before it (its mean less its standard error, the
// days it did not buy counting nothing; at least `minFills` buys). The shares run in parallel, each its own actor.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace dip {

namespace fs = std::filesystem;

// The grid: depths under the open, take-profits and stops over and under the buy, in sigmas.
constexpr std::array<double, 6> kDepth{0.25, 0.5, 0.75, 1.0, 1.5, 2.0};
constexpr std::array<double, 6> kTake{0.0, 0.5, 1.0, 1.5, 2.0, 3.0};
constexpr std::array<double, 5> kStop{0.5, 1.0, 1.5, 2.0, 3.0};
constexpr std::size_t nD = kDepth.size(), nX = kTake.size() * kStop.size(), nR = nD * nX;
constexpr std::size_t kCutoffBars = 6;  // no buy in the session's last 30 minutes (its bracket needs a session)

struct Day {
  std::string date;
  std::vector<double> o, h, l, c, v;  // the 5-minute bars (v: volume)
  double sigma = NAN;              // the share's daily volatility known the evening before
  double value = 0;                // the day's traded value (the liquidity filter)
};

// A rule's index into the grid, and back.
inline std::size_t ruleOf(std::size_t d, std::size_t t, std::size_t s) { return d * nX + t * kStop.size() + s; }
struct Rule {
  double depth = 0, take = 0, stop = 0;
};
inline Rule rule(std::size_t r) { return {kDepth[r / nX], kTake[r % nX / kStop.size()], kStop[r % kStop.size()]}; }

// The fused kernel: every rule's log return on the day (0: not bought) and, where bought, the bar it bought in.
// cost: the round trip as a fraction; slip: a stop sells that many sigma under its level.
inline void dayResults(const Day& d, double cost, double slip, std::array<double, nR>& out, std::array<int, nD>& fillBar) {
  out.fill(0.0), fillBar.fill(-1);
  const std::size_t n = d.c.size();
  const double s = d.sigma, open = n ? d.o[0] : 0;
  if (n < kCutoffBars + 3 || !(s > 0) || !(open > 0)) return;
  for (std::size_t di = 0; di < nD; ++di) {
    const double P = open * (1 - kDepth[di] * s);
    std::size_t k = 1;
    for (; k + kCutoffBars < n; ++k)
      if (d.l[k] <= P) break;
    if (k + kCutoffBars >= n) continue;  // never down to it in time
    fillBar[di] = int(k);
    const double E = std::min(d.o[k], P);
    // the levels of every (take, stop) for this buy, and their results once hit
    alignas(32) double T[nX], S[nX], rT[nX], rS[nX], res[nX];
    alignas(32) double done[nX];
    for (std::size_t t = 0; t < kTake.size(); ++t)
      for (std::size_t q = 0; q < kStop.size(); ++q) {
        const std::size_t x = t * kStop.size() + q;
        T[x] = kTake[t] > 0 ? E * (1 + kTake[t] * s) : 1e300;
        S[x] = E * (1 - kStop[q] * s);
        rT[x] = std::log(T[x] / E - cost), rS[x] = std::log(std::max(1e-6, S[x] * (1 - slip * s) / E - cost));
        res[x] = 0, done[x] = 0;
      }
    // the buy's own bar: its stop by the bar's low; its take-profit only where the bar rose after its low (an up bar)
    {
      const double lo = d.l[k], hiAfter = d.c[k] >= d.o[k] ? d.h[k] : d.c[k];
      for (std::size_t x = 0; x < nX; ++x) {
        const double hs = lo <= S[x] ? 1.0 : 0.0, ht = (1 - hs) * (hiAfter >= T[x] ? 1.0 : 0.0);
        res[x] = hs * rS[x] + ht * rT[x];
        done[x] = hs + ht;
      }
    }
    // the bars after it: the stop first where a bar reaches both (a daily bar does not say which came first)
    for (std::size_t j = k + 1; j < n; ++j) {
      const double lo = d.l[j], hi = d.h[j], op = d.o[j];
      const double rGap = std::log(std::max(1e-6, op * (1 - slip * s) / E - cost));  // a stop the bar opened through: at its open
      for (std::size_t x = 0; x < nX; ++x) {
        const double open_ = 1 - done[x];
        const double gapS = op <= S[x] ? 1.0 : 0.0;
        const double hs = lo <= S[x] ? 1.0 : 0.0, ht = (1 - hs) * (hi >= T[x] ? 1.0 : 0.0);
        const double rs = gapS * rGap + (1 - gapS) * rS[x];
        res[x] += open_ * (hs * rs + ht * rT[x]);
        done[x] += open_ * (hs + ht);
      }
    }
    const double rc = std::log(std::max(1e-6, d.c[n - 1] / E - cost));
    for (std::size_t x = 0; x < nX; ++x) out[di * nX + x] = res[x] + (1 - done[x]) * rc;
  }
}

// A share's walk-forward: each day's trade under the rule learnt on the days before it.
struct Trade {
  std::string date;
  int bar = -1;      // the bar it bought in
  double ret = 0;    // its log return after costs
  Rule rule;
};
struct Learnt {
  std::vector<Trade> trades;  // the backtest's
  bool ok = false;            // a rule for the next session
  Rule next;
  double expected = 0;        // its decayed mean a day (log, after costs)
  double fills = 0;           // its decayed buys
};

inline Learnt walk(const std::vector<Day>& days, double cost, double slip, double halflife, double minFills = 20) {
  Learnt L;
  const double lambda = halflife > 0 ? std::exp2(-1.0 / halflife) : 1.0;
  std::vector<double> S(nR, 0.0), S2(nR, 0.0), F(nR, 0.0), raw(nR, 0.0);
  double D = 0, D2 = 0, nDays = 0;
  std::array<double, nR> r{};
  std::array<int, nD> fb{};
  const auto choose = [&](std::size_t& best, double& bm) {
    double bs = -1e300;
    bool any = false;
    const double nEff = D2 > 0 ? D * D / D2 : 0;
    for (std::size_t q = 0; q < nR; ++q) {
      if (raw[q] < minFills || !(D > 0)) continue;
      const double m = S[q] / D, v = std::max(0.0, S2[q] / D - m * m), sc = m - std::sqrt(v / std::max(1.0, nEff));
      if (sc > bs) bs = sc, best = q, bm = m, any = true;
    }
    return any && bs > 0;  // only a rule expected to gain after its costs, its error taken off
  };
  for (const auto& d : days) {
    dayResults(d, cost, slip, r, fb);
    std::size_t q = 0;
    double m = 0;
    if (nDays >= 60 && choose(q, m)) {
      const std::size_t di = q / nX;
      if (fb[di] >= 0) L.trades.push_back({d.date, fb[di], r[q], rule(q)});
    }
    for (std::size_t x = 0; x < nR; ++x) {
      const bool bought = fb[x / nX] >= 0;
      S[x] = lambda * S[x] + r[x], S2[x] = lambda * S2[x] + r[x] * r[x], F[x] = lambda * F[x] + (bought ? 1 : 0), raw[x] += bought ? 1 : 0;
    }
    D = lambda * D + 1, D2 = lambda * lambda * D2 + 1, nDays += 1;
  }
  std::size_t q = 0;
  double m = 0;
  if (nDays >= 60 && choose(q, m)) L.ok = true, L.next = rule(q), L.expected = m, L.fills = F[q];
  return L;
}

// A share's days from the store: its months' 5-minute bars, each day's sigma (the standard deviation of the last 20
// sessions' close-to-close log returns, known the evening before) and traded value.
inline std::vector<Day> load(const fs::path& dir) {
  std::vector<fs::path> months;
  for (const auto& e : fs::directory_iterator(dir))
    if (e.path().extension() == ".json") months.push_back(e.path());
  std::sort(months.begin(), months.end());
  std::vector<Day> out;
  for (const auto& m : months) {
    nlohmann::json j;
    try {
      std::ifstream in(m);
      in >> j;
    } catch (...) {
      continue;
    }
    if (!j.contains("days") || !j["days"].is_object()) continue;
    std::map<std::string, nlohmann::json> byDay;
    for (auto& [k, v] : j["days"].items()) byDay[k] = std::move(v);
    for (auto& [date, bars] : byDay) {
      Day d;
      d.date = date;
      double prev = NAN;
      std::vector<std::pair<std::string, std::array<double, 5>>> rows;
      for (const auto& x : bars)
        if (x.is_array() && x.size() >= 4 && x[1].is_number() && x[2].is_number() && x[3].is_number())
          rows.push_back({x[0].get<std::string>(), {x[1].get<double>(), x[2].get<double>(), x[3].get<double>(), x.size() > 4 && x[4].is_number() ? x[4].get<double>() : NAN,
                                                    x.size() > 5 && x[5].is_number() ? x[5].get<double>() : 0.0}});
      std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
      for (const auto& [tm, v] : rows) {
        const double o = std::isfinite(v[3]) && v[3] > 0 ? v[3] : std::isfinite(prev) ? prev : v[2];
        d.o.push_back(o), d.h.push_back(v[0]), d.l.push_back(v[1]), d.c.push_back(v[2]), d.v.push_back(v[4]);
        d.value += v[4] * v[2];
        prev = v[2];
      }
      if (!d.c.empty()) out.push_back(std::move(d));
    }
  }
  for (std::size_t t = 0; t < out.size(); ++t) {
    if (t < 21) continue;
    double s = 0, s2 = 0;
    for (std::size_t q = t - 20; q < t; ++q) {
      const double r = std::log(out[q].c.back() / out[q - 1].c.back());
      s += r, s2 += r * r;
    }
    const double m = s / 20;
    out[t].sigma = std::sqrt(std::max(0.0, s2 / 20 - m * m));
  }
  return out;
}

// Every share of `dirs` (one folder a share), each an actor on its own thread from a shared queue.
struct ShareResult {
  std::string symbol;
  Learnt learnt;
  double medianValue = 0;
};
inline std::vector<ShareResult> run(const std::vector<fs::path>& dirs, double cost, double slip, double halflife, unsigned threads) {
  std::vector<ShareResult> out(dirs.size());
  std::atomic<std::size_t> next{0};
  const auto actor = [&] {
    for (std::size_t i; (i = next++) < dirs.size();) {
      const auto days = load(dirs[i]);
      std::vector<double> v;
      for (const auto& d : days) v.push_back(d.value);
      std::sort(v.begin(), v.end());
      out[i].symbol = dirs[i].filename().string();
      out[i].medianValue = v.empty() ? 0 : v[v.size() / 2];
      out[i].learnt = walk(days, cost, slip, halflife);
    }
  };
  std::vector<std::thread> pool;
  for (unsigned k = 0; k < std::max(1u, threads); ++k) pool.emplace_back(actor);
  for (auto& t : pool) t.join();
  return out;
}

// ---- The incremental model: what each 5-minute bar says about buying at the next bar's open, learnt online.
// A share's recursive least squares with exponential forgetting (each day's bars learnt once the day is over: the
// next day predicts with the model as it stood the evening before; a bar `halflife` sessions back weighs half). Its
// inputs at a bar's close, in sigmas (the first `nFeat` of them: added one at a time, each kept only when it helps):
//   1 (the constant), the move since the open, the bar's own move (a turn), the opening gap from the close before,
//   the close against the day's volume-weighted average, the time of day (0 to 1), the last three bars' move.
// Its target: the log return after costs of a buy at the next bar's open under a fixed bracket (take `kTakeS`, stop
// `kStopS` sigmas, else the close). A share buys at most once a day: at the first bar whose prediction is over `z` of
// its standard errors (only a gain the model is sure of: the first prediction merely over 0 is mostly its noise).
constexpr std::size_t kMaxFeat = 7;
constexpr double kTakeS = 1.5, kStopS = 1.0;

struct Online {
  std::size_t p;
  double lambda;
  std::array<double, kMaxFeat> w{};
  std::array<double, kMaxFeat * kMaxFeat> P{};
  double r2 = 0, rn = 0;  // the residuals' squares and count, forgotten as the weights are (the prediction's error)
  Online(std::size_t nFeat, double lam) : p(nFeat), lambda(lam) {
    for (std::size_t i = 0; i < p; ++i) P[i * kMaxFeat + i] = 100.0;
  }
  double predict(const double* x) const {
    double s = 0;
    for (std::size_t i = 0; i < p; ++i) s += w[i] * x[i];
    return s;
  }
  // the prediction's standard error: the residuals' variance times x'Px
  double error(const double* x) const {
    double q = 0;
    for (std::size_t i = 0; i < p; ++i)
      for (std::size_t j = 0; j < p; ++j) q += x[i] * P[i * kMaxFeat + j] * x[j];
    return rn > 0 ? std::sqrt(std::max(0.0, q * r2 / rn)) : 1e300;
  }
  // one sample in: the recursive least squares' gain, the weights and the inverse covariance (forgetting lambda)
  void learn(const double* x, double y) {
    double Px[kMaxFeat] = {}, den = lambda;
    for (std::size_t i = 0; i < p; ++i) {
      double s = 0;
      for (std::size_t j = 0; j < p; ++j) s += P[i * kMaxFeat + j] * x[j];
      Px[i] = s, den += x[i] * s;
    }
    const double e = y - predict(x);
    r2 = lambda * r2 + e * e, rn = lambda * rn + 1;
    for (std::size_t i = 0; i < p; ++i) w[i] += Px[i] / den * e;
    for (std::size_t i = 0; i < p; ++i)
      for (std::size_t j = 0; j < p; ++j) P[i * kMaxFeat + j] = (P[i * kMaxFeat + j] - Px[i] * Px[j] / den) / lambda;
  }
};

// A day's inputs at each bar's close (row k, kMaxFeat wide) and the target of a buy at the next bar's open.
inline void dayRows(const Day& d, double prevClose, double cost, double slip, std::vector<double>& X, std::vector<double>& Y, std::vector<double>& valid) {
  const std::size_t n = d.c.size();
  X.assign(n * kMaxFeat, 0.0), Y.assign(n, 0.0), valid.assign(n, 0.0);
  const double s = d.sigma, open = n ? d.o[0] : 0;
  if (n < kCutoffBars + 3 || !(s > 0) || !(open > 0)) return;
  double pv = 0, vv = 0;
  for (std::size_t k = 0; k + 1 + kCutoffBars < n; ++k) {
    const double typ = (d.h[k] + d.l[k] + d.c[k]) / 3, vol = d.v.size() > k ? d.v[k] : 0;
    pv += typ * vol, vv += vol;
    const double vwap = vv > 0 ? pv / vv : d.c[k];
    double* x = &X[k * kMaxFeat];
    x[0] = 1, x[1] = (d.c[k] / open - 1) / s, x[2] = (d.c[k] / d.o[k] - 1) / s, x[3] = prevClose > 0 ? (open / prevClose - 1) / s : 0;
    x[4] = (d.c[k] / vwap - 1) / s, x[5] = double(k) / double(n), x[6] = k >= 3 ? (d.c[k] / d.c[k - 3] - 1) / s : 0;
    // the target: bought at the next bar's open, the bracket walked over the rest of the day
    const double E = d.o[k + 1], T = E * (1 + kTakeS * s), S = E * (1 - kStopS * s);
    double r = std::log(std::max(1e-6, d.c[n - 1] / E - cost));
    for (std::size_t j = k + 1; j < n; ++j) {
      if (d.o[j] <= S && j > k + 1) { r = std::log(std::max(1e-6, d.o[j] * (1 - slip * s) / E - cost)); break; }
      if (d.l[j] <= S) { r = std::log(std::max(1e-6, S * (1 - slip * s) / E - cost)); break; }
      if (d.h[j] >= T) { r = std::log(T / E - cost); break; }
    }
    Y[k] = r, valid[k] = 1;
  }
}

// A share's walk-forward under the incremental model with its first nFeat inputs.
inline Learnt walkOnline(const std::vector<Day>& days, double cost, double slip, double halflife, std::size_t nFeat, double z) {
  Learnt L;
  // the forgetting a bar: half after `halflife` sessions of about 90 bars
  Online m(nFeat, halflife > 0 ? std::exp2(-1.0 / (halflife * 90.0)) : 1.0);
  std::vector<double> X, Y, V;
  std::size_t seen = 0;
  for (std::size_t t = 1; t < days.size(); ++t) {
    const Day& d = days[t];
    dayRows(d, days[t - 1].c.back(), cost, slip, X, Y, V);
    if (seen >= 60)
      for (std::size_t k = 0; k < Y.size(); ++k)
        if (V[k] > 0 && m.predict(&X[k * kMaxFeat]) > z * m.error(&X[k * kMaxFeat])) {
          L.trades.push_back({d.date, int(k), Y[k], Rule{}});
          break;
        }
    for (std::size_t k = 0; k < Y.size(); ++k)
      if (V[k] > 0) m.learn(&X[k * kMaxFeat], Y[k]);
    ++seen;
  }
  return L;
}

inline std::vector<ShareResult> runOnline(const std::vector<fs::path>& dirs, double cost, double slip, double halflife, std::size_t nFeat, double z, unsigned threads) {
  std::vector<ShareResult> out(dirs.size());
  std::atomic<std::size_t> next{0};
  const auto actor = [&] {
    for (std::size_t i; (i = next++) < dirs.size();) {
      const auto days = load(dirs[i]);
      std::vector<double> v;
      for (const auto& d : days) v.push_back(d.value);
      std::sort(v.begin(), v.end());
      out[i].symbol = dirs[i].filename().string();
      out[i].medianValue = v.empty() ? 0 : v[v.size() / 2];
      out[i].learnt = walkOnline(days, cost, slip, halflife, nFeat, z);
    }
  };
  std::vector<std::thread> pool;
  for (unsigned k = 0; k < std::max(1u, threads); ++k) pool.emplace_back(actor);
  for (auto& t : pool) t.join();
  return out;
}

}  // namespace dip
