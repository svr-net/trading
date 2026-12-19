// The shape of the nested Monte Carlo's futures (apps/ofm_strategy).
//
// At every reset t0 the nested Monte Carlo builds each share's futures from blocks of its own real days (the
// resets overlaid on real OHLCV), the share's own trend taken out and the market's put in. This model learns, for
// every share at every reset, how those futures should be shaped: a daily drift mu and a volatility scale s applied
// to the real days drawn (each day's log move x becomes mu + s * x), from what is known at t0 only:
//   features   slow: the share's 12-1, 6-1 and 1-month returns, its 63- and 252-session volatility and its distance
//              from the 52-week high; fast, from its last bars: its last day's and last 5 days' returns, its last
//              open's gap, its last day's move from the open, where it closed in the day's range and its last day's
//              traded value against its usual (each as its rank among the day's tradable shares, -0.5..0.5); the
//              market's 12-month return and 63-session volatility
//   direction  mu, for a candidate only (a share whose learnt trade gains before costs): what made the trades win.
//              Each candidate's learnt order is played on its real days and on the plain Monte Carlo's; the real
//              return less the simulated mean (what the simulation missed), against the day's other candidates', is
//              regressed (ridge, solved exactly) on the 12 ranks, the trade's own features (its learnt edge, its
//              limit's depth and its bracket's width, in daily volatilities) and a constant, over the trades known
//              by t0 and at most a year old: refitted at every reset; mu = its forecast / h, at most 1% a day
//   spread     s: the differential network 15 -> 16 tanh -> 1, s = exp(0.7 tanh(o)), trained on the CRPS of the
//              share's simulated futures against its real return y: the mean of |X_p - y| less half the mean of
//              |X_p - X_q|, X_p = mu h + s S_p (S_p: the path's sum of the drawn real days' moves); its exact
//              gradient through the paths dL/ds = mean sign(X_p - y) S_p - mean|S_p - S_q| / 2, back through the
//              network (Adam)
//   training   walk-forward only: at each reset on the samples whose horizon had ended by then (never a later day)
// Deterministic: a fixed start, the samples in a fixed order, one thread; every back end gives the same.
#pragma once

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <string>
#include <cstdint>
#include <vector>

#include <atomic>
#include <thread>

#include "strategy/montecarlo.hpp"
#include "strategy/strategy.hpp"

namespace strat {

constexpr std::size_t kNF = 15, kNR = 12, kNH = 16, kNP = 32;  // features (the first kNR ranks, 2 of the market's, 1), hidden units, the paths a sample keeps
// A candidate's trade, as the learner set it (each in its share's daily volatilities): its learnt edge before costs, how
// far under the close its buy limit is, and its bracket's width. The direction's inputs: the ranks, these, a constant.
constexpr std::size_t kNT = 3, kND = kNR + kNT + 1;

// The network's math is portable: exp from IEEE operations alone (+, -, *, / and an exact power of two), tanh from it.
// The C libraries' exp, log, pow and tanh differ in the last bit between platforms (glibc natively, the WebAssembly
// Lab's), and a network trained at every daily reset makes millions of calls, so one differing bit grew and the native
// engine and the Lab drifted apart (26 Nov). These give the same bits everywhere (no fused multiply-add: the build
// turns contraction off, and WebAssembly has none).
inline double nnExp(double x) {
  if (!(x > -745)) return x != x ? x : 0.0;
  if (x > 700) x = 700;
  constexpr double kLn2Hi = 6.93147180369123816490e-01, kLn2Lo = 1.90821492927058770002e-10, kInvLn2 = 1.44269504088896338700e+00;
  const double k = std::floor(x * kInvLn2 + 0.5);
  const double r = (x - k * kLn2Hi) - k * kLn2Lo;  // |r| <= ln2 / 2
  // exp(r) by Horner on 1/n! to r^13 (the rest under 1e-17 of it): multiplies and adds only, no division (fast); the
  // coefficients are literals, read the same everywhere.
  constexpr double c[14] = {1.0, 1.0, 0.5, 0.16666666666666666, 0.041666666666666664, 0.008333333333333333, 0.001388888888888889,
                            0.0001984126984126984, 2.48015873015873e-05, 2.7557319223985893e-06, 2.755731922398589e-07,
                            2.505210838544172e-08, 2.08767569878681e-09, 1.6059043836821613e-10};
  double p = c[13];
  for (int n = 12; n >= 0; --n) p = p * r + c[n];
  return std::ldexp(p, int(k));
}
inline double nnTanh(double x) {
  const double a = std::fabs(x);
  if (a > 20) return x > 0 ? 1.0 : -1.0;
  const double e = nnExp(-2 * a), t = (1 - e) / (1 + e);
  return x < 0 ? -t : t;
}

struct NnShape {
  double mu = 0, scale = 1;
};

struct NnSample {
  float f[kNF];
  float S[kNP];
  float y, D;  // the real log return over the horizon; half the mean |S_p - S_q|
  // A candidate's (trade): its trade's features; its real return (its learnt order on the real days, before costs, 0
  // unfilled) less the plain Monte Carlo's mean for it (w: what the simulation missed), less the day's candidates' mean
  // (wr: nnRelative); the direction's forecast of wr when the sample was taken (NaN before it was fitted).
  float tf[kNT], w = 0, wr = 0, pred = std::numeric_limits<float>::quiet_NaN();
  bool trade = false;
  std::size_t ready;  // the day its horizon ends (usable only by a reset after it)
};

// The direction: what made the candidates' trades win. The ridge regression of wr (each trade's real return beyond the
// simulation's, against the day's other candidates) on the ranks, the trade's features and a constant (unpenalised),
// over the trades whose outcome is known and at most a year old: refitted at every reset, so it follows the trades
// that won lately. Solved exactly (Gaussian elimination on the normal equations, the samples summed in their order:
// the same numbers on every platform and back end). Its forecast is the share's drift in the simulation over the
// horizon (clamped).
struct NnDirection {
  double w[kND] = {};
  bool fitted = false;
  template <class F, class G>
  static void row(const F* f, const G* tf, double* x) {
    for (std::size_t k = 0; k < kNR; ++k) x[k] = f[k];
    for (std::size_t k = 0; k < kNT; ++k) x[kNR + k] = tf[k];
    x[kND - 1] = 1.0;
  }
  template <class F, class G>
  double mu(const F* f, const G* tf, std::size_t h) const {
    double x[kND], v = 0;
    row(f, tf, x);
    for (std::size_t k = 0; k < kND; ++k) v += w[k] * x[k];
    return std::clamp(v / double(h), -kMuMax, kMuMax);
  }
  void fit(const std::vector<NnSample>& all, std::size_t t0) {
    double A[kND][kND + 1] = {}, x[kND];
    std::size_t n = 0;
    for (const NnSample& s : all) {
      if (!s.trade || s.ready > t0 || s.ready + kYear <= t0) continue;
      row(s.f, s.tf, x), ++n;
      for (std::size_t a = 0; a < kND; ++a) {
        for (std::size_t b = 0; b < kND; ++b) A[a][b] += x[a] * x[b];
        A[a][kND] += x[a] * s.wr;
      }
    }
    if (n < kMin) return;
    for (std::size_t a = 0; a + 1 < kND; ++a) A[a][a] += kRidge * double(n) / 12.0;  // a rank's variance is 1/12
    for (std::size_t c = 0; c < kND; ++c)  // positive definite: no pivoting needed
      for (std::size_t r = c + 1; r < kND; ++r) {
        const double q = A[r][c] / A[c][c];
        for (std::size_t k = c; k <= kND; ++k) A[r][k] -= q * A[c][k];
      }
    for (std::size_t c = kND; c-- > 0;) {
      double v = A[c][kND];
      for (std::size_t k = c + 1; k < kND; ++k) v -= A[c][k] * w[k];
      w[c] = v / A[c][c];
    }
    fitted = true;
  }
  static constexpr double kMuMax = 0.01, kRidge = 0.01;
  static constexpr std::size_t kYear = 252, kMin = 200;
};

class DiffNet {
 public:
  explicit DiffNet(std::uint64_t seed = 7) {
    std::uint64_t h = seed;
    const auto u = [&] { h = mcMix(h); return (double(h >> 11) / 9007199254740992.0 - 0.5); };
    for (auto& r : W1) for (double& w : r) w = u() * 2 * std::sqrt(1.0 / kNF);
    for (double& w : W2) w = u() * 0.02;  // the output starts near 0: s 1 (the plain Monte Carlo)
    zero(m), zero(v);
  }

  // The share's shape at a reset: the direction's drift (a candidate's: tf its trade's features; 0 otherwise or before
  // it is fitted) and the network's scale.
  template <class G = float>
  NnShape shape(const double* f, std::size_t h, const G* tf = nullptr) const {
    double hid[kNH];
    return {driftOf(f, tf, h), nnExp(kS * nnTanh(forward(f, hid)))};
  }
  template <class F, class G>
  double driftOf(const F* f, const G* tf, std::size_t h) const {
    return tf && dir_.fitted ? dir_.mu(f, tf, h) : 0.0;
  }
  bool directed() const { return dir_.fitted; }

  // One pass over the samples usable at day t0 (ready <= t0), the newest `limit` of them, in minibatches.
  // b: the back end the samples' gradients are computed on (each its own, then summed in their order: the same
  // numbers on every back end); null: one thread.
  void train(const std::vector<NnSample>& all, std::size_t t0, std::size_t horizon, std::size_t limit, int epochs, const Backend* b = nullptr) {
    dir_.fit(all, t0);
    std::vector<std::size_t> idx;
    for (std::size_t j = 0; j < all.size(); ++j)
      if (all[j].ready <= t0) idx.push_back(j);  // its horizon ended by t0's close: known then
    if (idx.size() < 500) return;
    if (idx.size() > limit) idx.erase(idx.begin(), idx.end() - long(limit));
    for (int e = 0; e < epochs; ++e) {
      std::uint64_t h = mcMix(0x51ED ^ (t0 * 131 + std::uint64_t(e)));
      for (std::size_t j = idx.size(); j > 1; --j) {  // a fixed shuffle (Fisher-Yates on the hash)
        h = mcMix(h);
        std::swap(idx[j - 1], idx[h % j]);
      }
      // The fused epoch: one gang of threads for the whole epoch instead of a dispatch a minibatch (hundreds an epoch,
      // each only kBatch / kBlock blocks of work, so the dispatches cost more than the work).
      const std::size_t W = b ? std::min<std::size_t>(b->gangSize(), kBatch / kBlock) : 1;
      if (W >= 2 && gangEpoch(all, idx, horizon, *b, W)) continue;
      for (std::size_t a = 0; a < idx.size(); a += kBatch) {
        Grad g;
        zero(g);
        const std::size_t end = std::min(idx.size(), a + kBatch);
        if (b) {  // the fused kernel: one pass, each block of kBlock samples' gradient summed in the samples' order
          // (in parallel over the blocks), then the blocks summed in their order: a fixed order whatever the back end
          // or the number of threads, so the same numbers everywhere, with one dispatch a batch and no per-sample copies.
          const std::size_t nS = end - a, nB = (nS + kBlock - 1) / kBlock;
          per_.resize(nB);
          b->parallelFor(nB, [&](std::size_t x, std::size_t y) {
            for (std::size_t q = x; q < y; ++q) {
              zero(per_[q]);
              for (std::size_t r = q * kBlock; r < std::min(nS, (q + 1) * kBlock); ++r) accumulate(all[idx[a + r]], horizon, per_[q]);
            }
          });
          constexpr std::size_t nP = sizeof(Grad) / sizeof(double);
          static_assert(sizeof(Grad) == nP * sizeof(double), "a gradient is its parameters' doubles, nothing else");
          double* gp = reinterpret_cast<double*>(&g);
          for (std::size_t q = 0; q < nB; ++q) {
            const double* pq = reinterpret_cast<const double*>(&per_[q]);
            for (std::size_t k = 0; k < nP; ++k) gp[k] += pq[k];
          }
        } else {
          for (std::size_t q = a; q < end; ++q) accumulate(all[idx[q]], horizon, g);
        }
        step(g, double(end - a));
      }
    }
    ++trained;
  }

  // One epoch as a single fused kernel on a gang of W threads, without locks. Each minibatch: member w computes blocks
  // w, w + W, ... (each block's gradient summed in its samples' order, as the plain path), then arrives at the barrier
  // (an atomic counter raised by compare-and-exchange). The last to arrive sums the blocks in their order and takes
  // Adam's step, then publishes the next minibatch (the generation, by compare-and-exchange); the others spin-wait
  // on it (a pause, then yielding). The same sums in the same order as the plain path, so the same numbers, bit for
  // bit, on every back end. False when the back end could not run the gang (nothing done: the caller's plain path).
  bool gangEpoch(const std::vector<NnSample>& all, const std::vector<std::size_t>& idx, std::size_t horizon, const Backend& b, std::size_t W) {
    const std::size_t nb = (idx.size() + kBatch - 1) / kBatch;
    per_.resize(kBatch / kBlock);
    std::atomic<std::size_t> arrived{0}, gen{0};
    const auto pause = [] {
#if defined(__x86_64__) || defined(__i386__)
      __builtin_ia32_pause();
#endif
    };
    return b.gang(W, [&](std::size_t w, std::size_t) {
      for (std::size_t bi = 0; bi < nb; ++bi) {
        const std::size_t a = bi * kBatch, nS = std::min(idx.size(), a + kBatch) - a, nB = (nS + kBlock - 1) / kBlock;
        for (std::size_t q = w; q < nB; q += W) {
          zero(per_[q]);
          for (std::size_t r = q * kBlock; r < std::min(nS, (q + 1) * kBlock); ++r) accumulate(all[idx[a + r]], horizon, per_[q]);
        }
        std::size_t cur = arrived.load(std::memory_order_relaxed);
        while (!arrived.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        }
        if (cur + 1 == W * (bi + 1)) {  // the last of this minibatch: the blocks summed in order, the step, the release
          Grad g;
          zero(g);
          constexpr std::size_t nP = sizeof(Grad) / sizeof(double);
          double* gp = reinterpret_cast<double*>(&g);
          for (std::size_t q = 0; q < nB; ++q) {
            const double* pq = reinterpret_cast<const double*>(&per_[q]);
            for (std::size_t k = 0; k < nP; ++k) gp[k] += pq[k];
          }
          step(g, double(nS));
          std::size_t expect = bi;
          gen.compare_exchange_strong(expect, bi + 1, std::memory_order_release, std::memory_order_relaxed);
        } else {
          for (std::uint32_t s = 0; gen.load(std::memory_order_acquire) < bi + 1; ++s) {
            if (s < 4096) pause();
            else std::this_thread::yield();
          }
        }
      }
    });
  }

  // The mean CRPS of the samples usable at t0 that are newer than `from` (a held-out check of the network: the last
  // ones it has not trained on yet, against the plain Monte Carlo's).
  std::pair<double, double> score(const std::vector<NnSample>& all, std::size_t from, std::size_t t0, std::size_t horizon) const {
    double a = 0, b = 0, n = 0;
    for (const auto& s : all) {
      if (s.ready > t0 || s.ready < from) continue;
      double f[kNF];
      for (std::size_t k = 0; k < kNF; ++k) f[k] = s.f[k];
      const NnShape sh = shape(f, horizon, s.trade ? s.tf : nullptr);
      a += crps(s, sh.mu, sh.scale, horizon), b += crps(s, 0, 1, horizon), n += 1;
    }
    return {n ? a / n : 0, n ? b / n : 0};
  }

  std::size_t trained = 0;

  // The weights to a file and back (the evening's network: the 5-minute rescans shape with it, not retrained).
  bool save(const std::string& path) const {
    std::ofstream f(path, std::ios::binary);
    const std::uint32_t layout[3] = {kNF, kND, kNH};  // a file of another layout is never read as this one
    f.write(reinterpret_cast<const char*>(layout), sizeof layout);
    f.write(reinterpret_cast<const char*>(&trained), sizeof trained);
    f.write(reinterpret_cast<const char*>(&dir_), sizeof dir_);
    f.write(reinterpret_cast<const char*>(W1), sizeof W1), f.write(reinterpret_cast<const char*>(b1), sizeof b1);
    f.write(reinterpret_cast<const char*>(W2), sizeof W2), f.write(reinterpret_cast<const char*>(&b2), sizeof b2);
    return bool(f);
  }
  bool load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::uint32_t layout[3] = {};
    f.read(reinterpret_cast<char*>(layout), sizeof layout);
    if (!f || layout[0] != kNF || layout[1] != kND || layout[2] != kNH) return trained = 0, false;
    f.read(reinterpret_cast<char*>(&trained), sizeof trained);
    f.read(reinterpret_cast<char*>(&dir_), sizeof dir_);
    f.read(reinterpret_cast<char*>(W1), sizeof W1), f.read(reinterpret_cast<char*>(b1), sizeof b1);
    f.read(reinterpret_cast<char*>(W2), sizeof W2), f.read(reinterpret_cast<char*>(&b2), sizeof b2);
    if (!f) trained = 0;
    return bool(f);
  }

 private:
  static constexpr double kS = 0.7, kLr = 0.003, kB1 = 0.9, kB2 = 0.999, kDecay = 1e-4;
  static constexpr std::size_t kBatch = 128, kBlock = 16;  // a minibatch; the fused kernel's block of samples
  NnDirection dir_;
  double W1[kNH][kNF], b1[kNH] = {}, W2[kNH], b2 = 0;
  struct Grad {
    double W1[kNH][kNF], b1[kNH], W2[kNH], b2;
  };
  Grad m, v;
  std::vector<Grad> per_;  // a batch's per-block gradients (train on a back end)
  std::size_t t = 0;
  double b1t_ = 1, b2t_ = 1;  // kB1^t, kB2^t



  template <class G>
  static void zero(G& g) {
    for (auto& r : g.W1) for (double& w : r) w = 0;
    for (double& w : g.b1) w = 0;
    for (double& w : g.W2) w = 0;
    g.b2 = 0;
  }

  double forward(const double* f, double* hid) const {
    double o = b2;
    for (std::size_t j = 0; j < kNH; ++j) {
      double z = b1[j];
      for (std::size_t k = 0; k < kNF; ++k) z += W1[j][k] * f[k];
      hid[j] = nnTanh(z), o += W2[j] * hid[j];
    }
    return o;
  }

  static double crps(const NnSample& s, double mu, double sc, std::size_t h) {
    double a = 0;
    for (std::size_t p = 0; p < kNP; ++p) a += std::fabs(mu * double(h) + sc * s.S[p] - s.y);
    return a / kNP - sc * s.D;
  }

  // The sample's gradient through the paths (the differential), back through the network.
  void accumulate(const NnSample& s, std::size_t h, Grad& g) const {
    double f[kNF], hid[kNH];
    for (std::size_t k = 0; k < kNF; ++k) f[k] = s.f[k];
    const double t1 = nnTanh(forward(f, hid)), sc = nnExp(kS * t1), H = double(h), mu = driftOf(f, s.trade ? s.tf : nullptr, h);
    double ds = 0;
    for (std::size_t p = 0; p < kNP; ++p) {
      const double x = mu * H + sc * s.S[p] - s.y;
      ds += (x > 0 ? 1.0 : x < 0 ? -1.0 : 0.0) * s.S[p];
    }
    const double dout = (ds / kNP - s.D) * sc * kS * (1 - t1 * t1);
    g.b2 += dout;
    for (std::size_t j = 0; j < kNH; ++j) {
      g.W2[j] += dout * hid[j];
      const double dh = dout * W2[j] * (1 - hid[j] * hid[j]);
      g.b1[j] += dh;
      for (std::size_t k = 0; k < kNF; ++k) g.W1[j][k] += dh * f[k];
    }
  }

  void step(const Grad& g, double n) {
    ++t;
    b1t_ *= kB1, b2t_ *= kB2;  // kB1^t and kB2^t as running products (portable, unlike pow)
    const double c1 = 1 - b1t_, c2 = 1 - b2t_;
    const auto upd = [&](double& w, double gr, double& mm, double& vv, bool decay) {
      gr = gr / n + (decay ? kDecay * w : 0.0);
      mm = kB1 * mm + (1 - kB1) * gr, vv = kB2 * vv + (1 - kB2) * gr * gr;
      w -= kLr * (mm / c1) / (std::sqrt(vv / c2) + 1e-8);
    };
    for (std::size_t j = 0; j < kNH; ++j) {
      for (std::size_t k = 0; k < kNF; ++k) upd(W1[j][k], g.W1[j][k], m.W1[j][k], v.W1[j][k], true);
      upd(b1[j], g.b1[j], m.b1[j], v.b1[j], false);
    }
    for (std::size_t j = 0; j < kNH; ++j) upd(W2[j], g.W2[j], m.W2[j], v.W2[j], true);
    upd(b2, g.b2, m.b2, v.b2, false);
  }
};

// The features of every tradable share at day t (known after its close), ranked across the day's shares; false
// for a share without its last two closes. A feature a share lacks (too young for it, or no bar) takes the middle
// rank, so the features need no full year: the model learns from the second month of the data. out[i * kNF + k].
constexpr std::size_t kNnFirst = 22;  // the first day with features (a month of bars)
inline void nnFeatures(const Data& d, std::size_t t, const char* in, std::vector<double>& out, std::vector<char>& ok, const Backend* be = nullptr) {
  const std::size_t N = d.N;
  out.assign(N * kNF, 0.0), ok.assign(N, 0);
  if (t < kNnFirst) return;
  const auto lr = [&](std::size_t a, std::size_t b, std::size_t i) {
    const double x = d.Cf[a * N + i], y = d.Cf[b * N + i];
    return x > 0 && y > 0 ? std::log(y / x) : kNaN;
  };
  const std::size_t y0 = t > 251 ? t - 251 : 1;  // the year's first day (or the data's)
  std::vector<std::vector<double>> raw(kNR, std::vector<double>(N, kNaN));
  // One fused pass over each share's last year (in parallel on the back end): the year's high close and the 63- and
  // 252-session volatilities together, then its last bars.
  const auto share = [&](std::size_t a, std::size_t e) {
    for (std::size_t i = a; i < e; ++i) {
      const std::size_t x = t * N + i;
      if (!in[i] || !std::isfinite(d.ret[x]) || !(d.Cf[x] > 0)) continue;
      ok[i] = 1;
      double hi = 0, s63 = 0, q63 = 0, c63 = 0, s252 = 0, q252 = 0, c252 = 0;
      for (std::size_t q = y0; q <= t; ++q) {
        const double c = d.Cf[q * N + i], r = d.ret[q * N + i];
        hi = std::max(hi, c > 0 ? c : 0.0);
        if (std::isfinite(r)) {
          s252 += r, q252 += r * r, c252 += 1;
          if (q + 63 > t) s63 += r, q63 += r * r, c63 += 1;
        }
      }
      const auto sd = [](double s1, double s2, double c, double n) { return c > std::floor(n / 2) ? std::sqrt(std::max(0.0, s2 / c - (s1 / c) * (s1 / c))) : kNaN; };
      if (t >= 252) raw[0][i] = lr(t - 252, t - 21, i), raw[5][i] = hi > 0 ? std::log(d.Cf[x] / hi) : kNaN;
      if (t >= 126) raw[1][i] = lr(t - 126, t - 21, i);
      raw[2][i] = lr(t - 21, t, i), raw[3][i] = sd(s63, q63, c63, 63), raw[4][i] = sd(s252, q252, c252, 252);
      const double o = d.O[x], h = d.H[x], l = d.L[x], c = d.C[x], pc = d.Cf[x - N];
      raw[6][i] = d.ret[x], raw[7][i] = lr(t - 5, t, i);
      if (o > 0 && pc > 0) raw[8][i] = std::log(o / pc);
      if (o > 0 && c > 0) raw[9][i] = std::log(c / o);
      if (h > l && c > 0) raw[10][i] = (c - l) / (h - l);
      if (c > 0 && d.V[x] > 0 && d.value[x] > 0) raw[11][i] = std::log(c * d.V[x] / d.value[x]);
    }
  };
  if (be) be->parallelFor(N, share);
  else share(0, N);
  for (std::size_t k = 0; k < kNR; ++k) {  // ranks -0.5..0.5 among the shares that have the feature
    std::vector<std::pair<double, std::size_t>> v;
    for (std::size_t i = 0; i < N; ++i)
      if (ok[i] && std::isfinite(raw[k][i])) v.emplace_back(raw[k][i], i);
    std::sort(v.begin(), v.end());
    for (std::size_t r = 0; r < v.size(); ++r) out[v[r].second * kNF + k] = v.size() > 1 ? double(r) / double(v.size() - 1) - 0.5 : 0.0;
  }
  const std::size_t q63 = t > 62 ? t - 62 : 1;
  double m12 = 0, s = 0, s2 = 0;
  for (std::size_t q = y0; q <= t; ++q) m12 += d.mkt[q];
  for (std::size_t q = q63; q <= t; ++q) s += d.mkt[q], s2 += d.mkt[q] * d.mkt[q];
  const double n63 = double(t - q63 + 1), mv = std::sqrt(std::max(0.0, s2 / n63 - (s / n63) * (s / n63)));
  for (std::size_t i = 0; i < N; ++i)
    if (ok[i]) out[i * kNF + 12] = std::clamp(2 * m12, -1.5, 1.5), out[i * kNF + 13] = std::clamp(50 * mv - 0.5, -1.5, 1.5), out[i * kNF + 14] = 1.0;
}

// A day's candidates' trades against each other: each one's miss less their mean (wr: the direction learns that, the
// day's common surprise taken out).
inline void nnRelative(NnSample* s, std::size_t n) {
  double m = 0, k = 0;
  for (std::size_t j = 0; j < n; ++j)
    if (s[j].trade) m += s[j].w, k += 1;
  m = k > 0 ? m / k : 0.0;
  for (std::size_t j = 0; j < n; ++j) s[j].wr = s[j].trade ? float(s[j].w - m) : 0.0f;
}

// The rank correlation of two lists (Spearman; ties by their order): how well a day's forecasts ordered the outcomes
// that followed.
inline double nnRankCorr(const std::vector<double>& a, const std::vector<double>& b) {
  const std::size_t n = a.size();
  if (n < 3 || b.size() != n) return 0.0;
  const auto rank = [n](const std::vector<double>& v) {
    std::vector<std::size_t> o(n);
    for (std::size_t j = 0; j < n; ++j) o[j] = j;
    std::stable_sort(o.begin(), o.end(), [&](std::size_t x, std::size_t y) { return v[x] < v[y]; });
    std::vector<double> r(n);
    for (std::size_t j = 0; j < n; ++j) r[o[j]] = double(j);
    return r;
  };
  const auto ra = rank(a), rb = rank(b);
  double sxy = 0;
  for (std::size_t j = 0; j < n; ++j) sxy += (ra[j] - (n - 1) / 2.0) * (rb[j] - (n - 1) / 2.0);
  return sxy / (double(n) * (double(n) * n - 1) / 12.0);
}

// A training sample for share i at reset t: its features, kNP futures' sums of drawn real days (the share's own
// trend out, the market's in: as the Monte Carlo draws them), and its real log return over the horizon (known only
// at t + h: the sample is ready then). A candidate's (ord: its learnt order, tf: its trade's features) also plays that
// order on the real days and on the same futures: its real return less their mean (w).
inline bool nnSample(const Data& d, std::size_t t, std::size_t i, const double* f, const McSpec& s, NnSample& out, const McOrder* ord = nullptr,
                     const double* tf = nullptr) {
  const std::size_t N = d.N, h = s.horizon;
  if (t + h >= d.T) return false;
  const double a = d.Cf[t * N + i], b = d.Cf[(t + h) * N + i];
  if (!(a > 0 && b > 0)) return false;
  const std::size_t hi = t > 1 ? t : 1, lo = hi > s.window ? hi - s.window : 1;
  double si = 0, ni = 0, sm = 0;
  for (std::size_t q = lo; q <= hi; ++q) {
    const double r = d.ret[q * N + i];
    if (std::isfinite(r)) si += r, ni += 1;
    sm += d.mkt[q];
  }
  if (ni < 60) return false;
  const double shift = sm / double(hi - lo + 1) - si / ni;
  std::vector<std::size_t> days;
  double sim = 0;
  for (std::size_t p = 0; p < kNP; ++p) {
    mcDays(t, d.T, s, mcMix(0xD1FF ^ mcMix(t * 1000003ULL + i * 7919ULL + p)), false, days);
    double S = 0;
    for (std::size_t q : days) {
      const double r = d.ret[q * N + i];
      S += (std::isfinite(r) ? r : 0.0) + shift;
    }
    out.S[p] = float(S);
    if (ord) sim += mcSlot(d, t, i, days, *ord, std::exp(shift));
  }
  out.trade = ord && tf;
  if (out.trade) {
    mcDays(t, d.T, s, 0, true, days);
    out.w = float(mcSlot(d, t, i, days, *ord) - sim / kNP);
    for (std::size_t k = 0; k < kNT; ++k) out.tf[k] = float(tf[k]);
  }
  double D = 0;
  for (std::size_t p = 0; p < kNP; ++p)
    for (std::size_t q = 0; q < kNP; ++q) D += std::fabs(double(out.S[p]) - out.S[q]);
  out.D = float(D / (2.0 * kNP * kNP));
  for (std::size_t k = 0; k < kNF; ++k) out.f[k] = float(f[k]);
  out.y = float(std::log(b / a)), out.ready = t + h;
  return true;
}

}  // namespace strat
