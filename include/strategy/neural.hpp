// The shape of the nested Monte Carlo's futures (apps/ofm_strategy), and the behaviour of the trades that paid.
//
// At every reset t0 the nested Monte Carlo builds each share's futures from blocks of its own real days (the
// resets overlaid on real OHLCV), the share's own trend taken out and the market's put in. This model learns, for
// every share at every reset, how those futures should be shaped: their conditional mean and spread (a drift over the
// horizon spread over its days, and a volatility scale s applied to the real days drawn: each day's log move x becomes
// s * x), and which candidates' trades to take, from what is known at t0 only:
//   features   slow: the share's 12-1, 6-1 and 1-month returns, its 63- and 252-session volatility and its distance
//              from the 52-week high; fast, from its last bars: its last day's and last 5 days' returns, its last
//              open's gap, its last day's move from the open, where it closed in the day's range and its last day's
//              traded value against its usual (each as its rank among the day's tradable shares, -0.5..0.5); the
//              market's 12-month return and 63-session volatility
//   behaviour  for a candidate only (a share whose learnt trade gains before costs): what the trades that made money
//              after their costs had in common. Each candidate's learnt order is played on its real days and its round
//              trip taken off; the results (in daily volatilities) are regressed (ridge, solved exactly) on the fifths
//              that each of the 12 ranks and the trade's own features (its learnt edge, its limit's depth, its
//              bracket's width and its round trip, in daily volatilities) fell in, over every trade known by t0 (all the
//              history), a fifth's effect kept only where most quarters (3 in 4), each fitted on its own, agree on its
//              sign: refitted at every reset; first on every market's trades (the other markets', from their learn
//              caches' behaviour.bin, each from the first day after its outcome's), then on this market's own, shrunk
//              toward every market's; a candidate is traded only when its forecast is over 0
//   shape      the drift m D and the scale s: the adaptive conditional variance encoder in elliptic conformal
//              geometric algebra (include/strategy/ecga.hpp: the share's ranks on a frame, mapped onto the elliptic
//              model's sphere, carried by the market's condition's rotor, read by grade-isolated control points),
//              trained on the CRPS of the share's simulated futures against its real return y: the mean of |X_p - y|
//              less half the mean of |X_p - X_q|, X_p = m D + s S_p (S_p: the path's sum of the drawn real days'
//              moves, D their spread); its exact gradient through the paths (dL/dmu = mean sign(X_p - y), dL/ds =
//              mean sign(X_p - y) S_p - D), back through the encoder (Adam, the dispersion band and the gauge with it)
//   training   walk-forward only: at each reset on the samples whose horizon had ended by then (never a later day)
// Deterministic: a fixed start, the samples in a fixed order, the sums in a fixed order; every back end gives the same.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <vector>

#include <atomic>
#include <thread>

#include "strategy/ecga.hpp"
#include "strategy/montecarlo.hpp"
#include "strategy/strategy.hpp"

namespace strat {

constexpr std::size_t kNF = 15, kNR = 12, kNP = 32;  // features (the first kNR ranks, 2 of the market's, 1), the paths a sample keeps
// A candidate's trade, as the learner set it (each in its share's daily volatilities): its learnt edge before costs, how
// far under the close its buy limit is, its bracket's width, and its round trip at the broker: the behaviour's
// traits, with the ranks.
constexpr std::size_t kNT = 4;

// A candidate's trade at a reset: its learnt order (its round trip in it), its features (above) and its share's daily
// volatility.
struct NnTrade {
  McOrder ord;
  double tf[kNT] = {}, vol = 0;
};

struct NnSample {
  float f[kNF];
  float S[kNP];
  float y, D;  // the real log return over the horizon; half the mean |S_p - S_q|
  // A candidate's (trade): its trade's features; its real return after its round trip (its learnt order on the real
  // days, 0 unfilled; net, and nv in its share's daily volatilities); the behaviour's forecast of nv when the sample
  // was taken (NaN before it was fitted).
  float tf[kNT], net = 0, nv = 0, gate = std::numeric_limits<float>::quiet_NaN();
  bool trade = false, own = true;  // own: this market's (else another market's trade, its traits and result only)
  std::size_t ready;  // the day its horizon ends (usable only by a reset after it)
};

// The behaviour's own record in a market: the candidates' trades whose forecast was made before their outcome and
// whose outcome was known by t0, the ones it kept (forecast over 0) against the ones it dropped, after their costs.
struct NnGateRecord {
  double n[2] = {}, s[2] = {}, q[2] = {}, b[2] = {}, w[2] = {};  // each side's trades, results, squares, bought, gained
  NnGateRecord(const std::vector<NnSample>& all, std::size_t t0) {
    for (const NnSample& x : all)
      if (x.trade && x.own && x.ready <= t0 && std::isfinite(x.gate)) {
        const int g = x.gate > 0 ? 1 : 0;
        n[g] += 1, s[g] += x.net, q[g] += double(x.net) * x.net, b[g] += x.net != 0, w[g] += x.net > 0;
      }
  }
  double mean(int g) const { return n[g] ? s[g] / n[g] : 0.0; }
  double t() const {  // the kept ones' mean against the dropped ones', in its standard errors
    const auto v = [&](int g) { return n[g] > 1 ? std::max(0.0, (q[g] - n[g] * mean(g) * mean(g)) / (n[g] - 1)) / n[g] : 0.0; };
    const double se = std::sqrt(v(0) + v(1));
    return se > 0 ? (mean(1) - mean(0)) / se : 0.0;
  }
};

// The behaviour: what the candidates' trades that made money after their costs had in common. Each of a trade's traits
// (its share's ranks, its order's features) is cut into fifths at the known trades' own; the ridge regression of
// the trades' results after their costs (nv, in their shares' daily volatilities) on the fifths they fell in, every
// trait at once (traits that move together count once; each fifth's effect shrunk as if kPrior more trades had shown
// none), over every trade whose outcome is known (all the history): refitted at every reset. A fifth's effect is kept
// only where at least kAgree of the quarters, each quarter's trades fitted on their own, gave it the same sign (a
// pattern used only once it has held most of the time; one quarter's luck is not a pattern). Learnt in two steps, from
// the other markets' trades too where they are known (their learn caches' behaviour.bin): every market's behaviour, then
// this market's own, each effect shrunk toward every market's (a market with few trades leans on all of them; one with
// many on its own), and every market's kept where this market's quarters disagree. Its forecast for a candidate: what
// the trades that behaved like it made after their costs (a candidate is traded only over 0). It filters a market's
// candidates only while its own forecasts there, each made before its outcome, have kept the better trades (the kept
// ones over the dropped ones by at least kProve standard errors): learnt from every market, proven in each.
struct NnProfile {
  // the fifths' effects (kE), the base of every market's trades, this market's own base against it
  static constexpr std::size_t kT = kNR + kNT, kQ = 5, kE = kT * (kQ - 1), kP = kE + 2;
  float cut[kT][kQ - 1] = {};
  double w[kP] = {};
  std::size_t nOwn = 0, nOther = 0;  // the trades of the last fit: this market's, the other markets'
  bool fitted = false, proven = false;  // proven: its record in this market at the last fit (it filters only then)
  double proof = 0;                     // that record's t
  // Its forecast calibrated on its own record (this market's trades whose forecast was made before their outcome and
  // whose outcome is known): what they made against what it forecast, nv = ca + cb x its forecast (cb in 0 to 1: a
  // forecast that ran the wrong way counts for nothing, the record's mean alone). The trades a fit forecast best were
  // its luck as much as their behaviour: in APAC's 14 years its orders were forecast +0.16% after their costs and made
  // -0.05%; the record says by how much to believe it.
  double ca = 0, cb = 1;
  bool calibrated = false;
  // The variance of that forecast at x: v[0] + 2 v[1] (x - mx) + v[2] (x - mx)^2, the calibration line's own error with
  // the trades of one day counted together (they move together: a day's hundred trades are not a hundred findings).
  double mx = 0, var[3] = {};
  template <class F, class G>
  void row(const F* f, const G* tf, double* x, bool own = true) const {  // the fifth each trait fell in (the first: none), the bases
    for (std::size_t k = 0; k < kT; ++k) {
      const float v = float(k < kNR ? f[k] : tf[k - kNR]);
      std::size_t q = 0;
      while (q + 1 < kQ && v > cut[k][q]) ++q;
      for (std::size_t b = 1; b < kQ; ++b) x[k * (kQ - 1) + b - 1] = q == b ? 1.0 : 0.0;
    }
    x[kE] = 1.0, x[kE + 1] = own ? 1.0 : 0.0;
  }
  template <class F, class G>
  double nv(const F* f, const G* tf) const {
    double x[kP], v = 0;
    row(f, tf, x);
    for (std::size_t k = 0; k < kP; ++k) v += w[k] * x[k];
    return v;
  }
  // The most it could forecast for any trade in the share, before the trade is learnt: its ranks and its round trip (in
  // its daily volatility) as they are, the order's other traits each at their best fifth.
  template <class F>
  double best(const F* f, double trip) const {
    double v = w[kE] + w[kE + 1];
    for (std::size_t k = 0; k < kT; ++k) {
      const double* e = &w[k * (kQ - 1)];
      if (k < kNR || k + 1 == kT) {
        const float x = float(k < kNR ? double(f[k]) : trip);
        std::size_t q = 0;
        while (q + 1 < kQ && x > cut[k][q]) ++q;
        v += q ? e[q - 1] : 0.0;
      } else {
        v += std::max(0.0, *std::max_element(e, e + kQ - 1));
      }
    }
    return v;
  }
  // its calibrated forecast for a candidate: what the trades it forecast alike made after their costs (in volatilities)
  template <class F, class G>
  double expected(const F* f, const G* tf) const { return ca + cb * nv(f, tf); }
  // its standard error
  template <class F, class G>
  double error(const F* f, const G* tf) const {
    const double u = nv(f, tf) - mx;
    return std::sqrt(std::max(0.0, var[0] + 2 * var[1] * u + var[2] * u * u));
  }
  void fit(const std::vector<NnSample>& all, const std::vector<NnSample>& others, std::size_t t0) {
    const NnGateRecord r(all, t0);
    proof = r.t(), proven = r.n[0] + r.n[1] >= kMin && proof >= kProve;
    calibrate(all, t0);
    std::vector<const NnSample*> s, own;
    for (const auto* v : {&all, &others})
      for (const NnSample& x : *v)
        if (x.trade && x.ready <= t0) s.push_back(&x);
    for (const NnSample* p : s)
      if (p->own) own.push_back(p);
    if (s.size() < kMin) return;
    nOwn = own.size(), nOther = s.size() - nOwn;
    std::vector<float> v(s.size());
    for (std::size_t k = 0; k < kT; ++k) {
      for (std::size_t j = 0; j < s.size(); ++j) v[j] = k < kNR ? s[j]->f[k] : s[j]->tf[k - kNR];
      std::sort(v.begin(), v.end());
      for (std::size_t q = 1; q < kQ; ++q) cut[k][q - 1] = v[q * v.size() / kQ];
    }
    double pool[kP] = {}, mine[kP];  // every market's behaviour (none without the other markets' trades), this market's
    if (nOther > 0 && !agreed(s, pool, pool)) return;
    if (own.size() >= kMin && agreed(own, pool, mine)) std::copy(mine, mine + kP, w);
    else if (nOther > 0) std::copy(pool, pool + kP, w);
    else return;
    fitted = true;
  }
  // The calibration line on the record known at t0, and its error by the days the outcomes were known.
  void calibrate(const std::vector<NnSample>& all, std::size_t t0) {
    double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    const auto known = [&](const NnSample& x) { return x.trade && x.own && x.ready <= t0 && std::isfinite(x.gate); };
    for (const NnSample& x : all)
      if (known(x)) n += 1, sx += x.gate, sy += x.nv, sxx += double(x.gate) * x.gate, sxy += double(x.gate) * x.nv;
    if (n < kMin) return;
    const double vx = sxx / n - (sx / n) * (sx / n), cv = sxy / n - (sx / n) * (sy / n);
    mx = sx / n, cb = vx > 0 ? std::clamp(cv / vx, 0.0, 1.0) : 0.0, ca = sy / n - cb * mx, calibrated = true;
    std::map<std::size_t, std::array<double, 2>> days;  // each day's misses summed: of the mean, of the slope
    for (const NnSample& x : all)
      if (known(x)) {
        const double e = x.nv - ca - cb * x.gate;
        auto& q = days[x.ready];
        q[0] += e / n, q[1] += vx > 0 ? e * (x.gate - mx) / (n * vx) : 0.0;
      }
    var[0] = var[1] = var[2] = 0;
    for (const auto& [day, q] : days) var[0] += q[0] * q[0], var[1] += q[0] * q[1], var[2] += q[1] * q[1];
  }
  // The fit of these trades shrunk toward prior, a fifth's effect kept only where most quarters on their own agree on it
  // (else the prior's); false: too few quarters to tell.
  bool agreed(const std::vector<const NnSample*>& s, const double* prior, double* out) const {
    double m[kP];
    std::copy(prior, prior + kP, m);
    solve(s, m, out);
    std::map<std::size_t, std::vector<const NnSample*>> byQ;  // each quarter's trades, by when their outcome was known
    for (const NnSample* p : s) byQ[p->ready / kQuarter].push_back(p);
    std::vector<std::array<double, kP>> per;
    for (const auto& [q, ps] : byQ)
      if (ps.size() >= kMinQuarter) per.emplace_back(), solve(ps, m, per.back().data());
    if (per.size() < 2) return false;
    for (std::size_t k = 0; k < kE; ++k) {
      std::size_t same = 0;
      for (const auto& p : per) same += p[k] != 0 && (p[k] > 0) == (out[k] > 0);
      if (double(same) < kAgree * double(per.size())) out[k] = m[k];
    }
    return true;
  }
  // The behaviour against what happened: each trait's fifths (the last fit's), the known trades' realised result after
  // their costs against its lowest fifth's (observed, each trait alone) beside the learnt effect (every trait at once,
  // shrunk, kept only where most quarters agreed; -: not kept), in daily volatilities; a rank's top fifth: its highest values.
  std::string compare(const std::vector<NnSample>& all, std::size_t t0) const {
    static const char* const name[kT] = {"12-1 month return", "6-1 month return", "1-month return", "63-session volatility", "252-session volatility",
                                         "distance from the 52-week high", "last day's return", "last 5 days' return", "last open's gap",
                                         "last day's move from the open", "close in the day's range", "traded value against its usual",
                                         "learnt edge", "limit's depth", "bracket's width", "round trip"};
    static const char* const fifth[kQ - 1] = {"2nd", "3rd", "4th", "top"};
    double s[kT][kQ] = {}, n[kT][kQ] = {}, x[kP];
    for (const NnSample& p : all)
      if (p.trade && p.ready <= t0) {
        row(p.f, p.tf, x);
        for (std::size_t k = 0; k < kT; ++k) {
          std::size_t q = 0;
          for (std::size_t b = 1; b < kQ; ++b)
            if (x[k * (kQ - 1) + b - 1] != 0) q = b;
          s[k][q] += p.nv, n[k][q] += 1;
        }
      }
    std::string out;
    char b[160];
    std::size_t kept = 0, same = 0;
    for (std::size_t k = 0; k < kT; ++k) {
      if (!(n[k][0] > 0)) continue;
      const double m0 = s[k][0] / n[k][0];
      std::string one;
      for (std::size_t q = 1; q < kQ; ++q) {
        const double seen = n[k][q] > 0 ? s[k][q] / n[k][q] - m0 : 0.0, e = w[k * (kQ - 1) + q - 1];
        if (e != 0) ++kept, same += (e > 0) == (seen > 0), std::snprintf(b, sizeof b, "%s%s %+.2f/%+.2f", q > 1 ? ", " : "", fifth[q - 1], seen, e);
        else std::snprintf(b, sizeof b, "%s%s %+.2f/-", q > 1 ? ", " : "", fifth[q - 1], seen);
        one += b;
      }
      out += (out.empty() ? "" : "; ") + std::string(name[k]) + " (" + one + ")";
    }
    std::snprintf(b, sizeof b, " | %zu of %zu fifths kept, %zu of them on the observed side; the lowest fifths' base %+.2f (every market's %+.2f)", kept, kE, same,
                  w[kE] + w[kE + 1], w[kE]);
    return out + b;
  }
  // The ridge regression of the trades' nv on the fifths they fell in (each fifth's effect shrunk toward prior's by kPrior).
  void solve(const std::vector<const NnSample*>& s, const double* prior, double* out) const {
    double A[kP][kP + 1] = {}, x[kP];
    for (const NnSample* p : s) {
      row(p->f, p->tf, x, p->own);
      for (std::size_t a = 0; a < kP; ++a)
        if (x[a] != 0) {
          for (std::size_t b = 0; b < kP; ++b) A[a][b] += x[a] * x[b];
          A[a][kP] += x[a] * p->nv;
        }
    }
    for (std::size_t a = 0; a < kP; ++a)
      if (a != kE) A[a][a] += kPrior, A[a][kP] += kPrior * prior[a];  // every effect and the own base shrunk; the common base not
    for (std::size_t c = 0; c < kP; ++c)  // positive definite: no pivoting needed
      for (std::size_t r = c + 1; r < kP; ++r) {
        const double q = A[r][c] / A[c][c];
        if (q != 0)
          for (std::size_t k = c; k <= kP; ++k) A[r][k] -= q * A[c][k];
      }
    for (std::size_t c = kP; c-- > 0;) {
      double u = A[c][kP];
      for (std::size_t k = c + 1; k < kP; ++k) u -= A[c][k] * out[k];
      out[c] = u / A[c][c];
    }
  }
  static constexpr double kPrior = 50, kAgree = 0.75, kProve = 1;
  static constexpr std::size_t kQuarter = 63, kMinQuarter = 100, kMin = 200;
};

class DiffNet {
 public:
  explicit DiffNet(std::uint64_t seed = 7) : p_(ecga::start(seed, mcMix)) {
    ecga::prepare(p_, q_);
    for (std::size_t k = 0; k < ecga::kNP; ++k) ecga::flat(m_)[k] = ecga::flat(v_)[k] = ecga::flat(decay_)[k] = 0;
    // the weight decay's parameters: the rotor's and the gates' (not their biases: shut at the start)
    for (auto& r : decay_.U) for (double& w : r) w = 1;
    for (std::size_t q = 0; q + 1 < ecga::kNC; ++q) decay_.G1[q] = decay_.G2[q] = 1;
  }
  static_assert(ecga::kNX + ecga::kNC == kNF, "the encoder reads the features: the ranks, then the condition");

  // The share's futures at a reset: their drift over the horizon (in their spread D) and their volatility scale.
  McShape shapeOf(const double* f, double D) const {
    ecga::Trace<double> z;
    ecga::eval(p_, q_, f, z);
    return {nnExp(z.ls), z.m * D};
  }
  // The 1-jet along v (the features' direction): the drift (in D) and the log scale with their derivatives along v, and
  // the point's tangent residual Y . dY (0: dY tangent to the sphere).
  struct Jet1 {
    double m, dm, ls, dls, tangent;
  };
  Jet1 jetOf(const double* f, const double* v) const {
    ecga::Params<Jet> pj;
    for (std::size_t k = 0; k < ecga::kNP; ++k) ecga::flat(pj)[k] = Jet(ecga::flat(p_)[k]);
    Jet fj[kNF];
    for (std::size_t k = 0; k < kNF; ++k) fj[k] = Jet(f[k], v[k]);
    ecga::Trace<Jet> z;
    ecga::eval(pj, fj, z);
    double tg = 0;
    for (int m = 0; m < 4; ++m) tg += z.Y()[m].v * z.Y()[m].d;
    return {z.m.v, z.m.d, z.ls.v, z.ls.d, tg};
  }
  // The behaviour's forecast for a candidate's trade: its result after its costs, in its share's daily volatilities
  // (NaN before it is fitted).
  template <class F, class G>
  double gateOf(const F* f, const G* tf) const {
    return gate_.fitted ? gate_.nv(f, tf) : std::numeric_limits<double>::quiet_NaN();
  }
  // its calibrated forecast (NaN until both its fit and its record are there)
  template <class F, class G>
  double expectedOf(const F* f, const G* tf) const {
    return gate_.fitted && gate_.calibrated ? gate_.expected(f, tf) : std::numeric_limits<double>::quiet_NaN();
  }
  template <class F, class G>
  double errorOf(const F* f, const G* tf) const { return gate_.error(f, tf); }
  bool gated() const { return gate_.fitted; }
  bool judges() const { return gate_.fitted && gate_.calibrated; }  // it forecasts what an order makes after its costs
  // The most any trade in a share could be forecast to make after its costs, known before one is learnt: at 0 or under,
  // none in it is ever bought.
  template <class F>
  double promiseOf(const F* f, double trip) const {
    const double v = gate_.best(f, trip), e = gate_.ca + gate_.cb * v;
    return filters() ? std::min(v, e) : e;
  }
  bool filters() const { return gate_.fitted && gate_.proven; }  // its record in this market shows it keeps the better trades
  const NnProfile& behaviour() const { return gate_; }
  // The other markets' trades the behaviour learns from too (each usable from the first day after its outcome's).
  void pool(std::vector<NnSample> others) { others_ = std::move(others); }

  // The encoder's state for the report: its curvature, conformal factors, gauge, weights, the last epoch's dispersion
  // (each reset's mean V) and band loss, and the frame's orthonormality residual.
  struct State {
    double kappa, alpha1, alpha2, gauge, lambdaDisp, lambdaGauge, disp, band, ortho;
  };
  State state() const {
    return {q_.kap, q_.a1, q_.a2, ecga::gauge(p_), lambdaD_, lambdaG_, disp_, band_, ecga::orthoResidual(p_)};
  }

  // Training at day t0 on the samples usable then (ready <= t0), the newest `limit` of them, `epochs` passes in
  // minibatches. Each epoch first takes the slow states (each reset's mean point and dispersion, then the weights), then
  // the fast steps. b: the back end the samples' gradients are computed on (each its own, then summed in their order:
  // the same numbers on every back end); null: one thread.
  void train(const std::vector<NnSample>& all, std::size_t t0, std::size_t limit, int epochs, const Backend* b = nullptr) {
    gate_.fit(all, others_, t0);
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
      slow(all, idx, b);
      // The fused epoch: one gang of threads for the whole epoch instead of a dispatch a minibatch (hundreds an epoch,
      // each only kBatch / kBlock blocks of work, so the dispatches cost more than the work).
      const std::size_t W = b ? std::min<std::size_t>(b->gangSize(), kBatch / kBlock) : 1;
      if (W >= 2 && gangEpoch(all, idx, *b, W)) continue;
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
              for (std::size_t r = q * kBlock; r < std::min(nS, (q + 1) * kBlock); ++r) accumulate(all[idx[a + r]], per_[q]);
            }
          });
          for (std::size_t q = 0; q < nB; ++q) add(g, per_[q]);
        } else {
          for (std::size_t q = a; q < end; ++q) accumulate(all[idx[q]], g);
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
  bool gangEpoch(const std::vector<NnSample>& all, const std::vector<std::size_t>& idx, const Backend& b, std::size_t W) {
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
          for (std::size_t r = q * kBlock; r < std::min(nS, (q + 1) * kBlock); ++r) accumulate(all[idx[a + r]], per_[q]);
        }
        std::size_t cur = arrived.load(std::memory_order_relaxed);
        while (!arrived.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        }
        if (cur + 1 == W * (bi + 1)) {  // the last of this minibatch: the blocks summed in order, the step, the release
          Grad g;
          zero(g);
          for (std::size_t q = 0; q < nB; ++q) add(g, per_[q]);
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

  // The mean CRPS of the samples usable at t0 that are newer than `from` (a held-out check of the encoder: the last
  // ones it has not trained on yet, against the plain Monte Carlo's: no drift, scale 1).
  std::pair<double, double> score(const std::vector<NnSample>& all, std::size_t from, std::size_t t0) const {
    double a = 0, b = 0, n = 0;
    for (const auto& s : all) {
      if (s.ready > t0 || s.ready < from) continue;
      double f[kNF];
      for (std::size_t k = 0; k < kNF; ++k) f[k] = s.f[k];
      const McShape sh = shapeOf(f, s.D);
      a += crps(s, sh.drift, sh.scale), b += crps(s, 0, 1), n += 1;
    }
    return {n ? a / n : 0, n ? b / n : 0};
  }

  std::size_t trained = 0;

  // The encoder to a file and back (the evening's: the 5-minute rescans shape with it, not retrained).
  bool save(const std::string& path) const {
    std::ofstream f(path, std::ios::binary);
    const std::uint32_t layout[4] = {kNF, std::uint32_t(ecga::kNP), NnProfile::kP, kFormat};  // another layout is never read as this one
    f.write(reinterpret_cast<const char*>(layout), sizeof layout);
    f.write(reinterpret_cast<const char*>(&trained), sizeof trained);
    f.write(reinterpret_cast<const char*>(&gate_), sizeof gate_);
    f.write(reinterpret_cast<const char*>(&p_), sizeof p_);
    f.write(reinterpret_cast<const char*>(&lambdaD_), sizeof lambdaD_), f.write(reinterpret_cast<const char*>(&lambdaG_), sizeof lambdaG_);
    return bool(f);
  }
  bool load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::uint32_t layout[4] = {};
    f.read(reinterpret_cast<char*>(layout), sizeof layout);
    if (!f || layout[0] != kNF || layout[1] != ecga::kNP || layout[2] != NnProfile::kP || layout[3] != kFormat) return trained = 0, false;
    f.read(reinterpret_cast<char*>(&trained), sizeof trained);
    f.read(reinterpret_cast<char*>(&gate_), sizeof gate_);
    f.read(reinterpret_cast<char*>(&p_), sizeof p_);
    f.read(reinterpret_cast<char*>(&lambdaD_), sizeof lambdaD_), f.read(reinterpret_cast<char*>(&lambdaG_), sizeof lambdaG_);
    ecga::prepare(p_, q_);
    if (!f) trained = 0;
    return bool(f);
  }

 private:
  static constexpr double kLr = 0.003, kB1 = 0.9, kB2 = 0.999, kDecay = 1e-4;
  // the primal-dual weights: each tolerance, its step (on its excess relative to the tolerance), its bounds
  static constexpr double kEpsDisp = 1e-4, kEpsGauge = 1e-2, kEta = 0.5, kLamLo = 1e-3, kLamHi = 1e2;
  static constexpr std::uint32_t kFormat = 5;  // 5: only trades that could be made; 4: the calibration's error; 3: the behaviour calibrated (2: the ECGA encoder; 1: the 15-16-1 network)
  static constexpr std::size_t kBatch = 128, kBlock = 16;  // a minibatch; the fused kernel's block of samples
  using Grad = ecga::Grad;
  struct Cond {  // a reset's points (the samples of one horizon's end): their mean point, dispersion, band slope
    double Y[4] = {}, V = 0, slope = 0;
    std::size_t n = 0;
  };
  NnProfile gate_;
  std::vector<NnSample> others_;
  ecga::Params<double> p_;
  ecga::Pre<double> q_;  // p_'s transforms (once a step: the fused kernels read them)
  ecga::Params<double> m_, v_, decay_;
  std::vector<Grad> per_;  // a batch's per-block gradients (train on a back end)
  std::vector<Cond> cond_;  // by the samples' ready day
  double lambdaD_ = 1, lambdaG_ = 0.1, disp_ = 0, band_ = 0;
  std::size_t t = 0;
  double b1t_ = 1, b2t_ = 1;  // kB1^t, kB2^t

  static void zero(Grad& g) {
    for (std::size_t k = 0; k < ecga::kNG; ++k) ecga::flat(g)[k] = 0;
  }
  static void add(Grad& g, const Grad& x) {
    for (std::size_t k = 0; k < ecga::kNG; ++k) ecga::flat(g)[k] += ecga::flat(x)[k];
  }

  static double crps(const NnSample& s, double mu, double sc) {
    double a = 0;
    for (std::size_t p = 0; p < kNP; ++p) a += std::fabs(mu + sc * s.S[p] - s.y);
    return a / kNP - sc * s.D;
  }

  // The slow states, once an epoch: each reset's mean point (the normalized mean of its points on the sphere) and its
  // dispersion (their mean squared chordal distance from it), fixed through the epoch; then each weight raised or
  // lowered by its loss's excess over its tolerance (primal-dual: lambda exp(eta (L / eps - 1)), the exponent at most 1
  // either way, clipped to its bounds). The points in parallel on the back end (each its own: the same bits however
  // many threads), the sums after them in the samples' order.
  void slow(const std::vector<NnSample>& all, const std::vector<std::size_t>& idx, const Backend* b) {
    std::size_t top = 0;
    for (std::size_t j : idx) top = std::max(top, all[j].ready);
    cond_.assign(top + 1, Cond{});
    std::vector<double> Ys(idx.size() * 4);
    const auto points = [&](std::size_t x, std::size_t y) {
      for (std::size_t q = x; q < y; ++q) {
        double f[kNF];
        for (std::size_t k = 0; k < kNF; ++k) f[k] = all[idx[q]].f[k];
        ecga::Trace<double> z;
        ecga::eval(p_, q_, f, z);
        for (int m = 0; m < 4; ++m) Ys[4 * q + m] = z.Y()[m];
      }
    };
    if (b) b->parallelFor(idx.size(), points);
    else points(0, idx.size());
    for (std::size_t q = 0; q < idx.size(); ++q) {
      Cond& c = cond_[all[idx[q]].ready];
      for (int m = 0; m < 4; ++m) c.Y[m] += Ys[4 * q + m];
      ++c.n;
    }
    for (Cond& c : cond_) {
      const double r = std::sqrt(c.Y[0] * c.Y[0] + c.Y[1] * c.Y[1] + c.Y[2] * c.Y[2] + c.Y[3] * c.Y[3]);
      for (double& y : c.Y) y = r > 0 ? y / r : 0.0;
    }
    for (std::size_t q = 0; q < idx.size(); ++q) {
      Cond& c = cond_[all[idx[q]].ready];
      for (int m = 0; m < 4; ++m) c.V += (Ys[4 * q + m] - c.Y[m]) * (Ys[4 * q + m] - c.Y[m]);
    }
    double bandSum = 0, dispSum = 0, nc = 0;
    for (Cond& c : cond_) {
      if (!c.n) continue;
      c.V /= double(c.n), c.slope = c.n > 1 ? ecga::bandSlope(c.V) : 0.0;
      bandSum += double(c.n) * ecga::band(c.V), dispSum += c.V, nc += 1;
    }
    band_ = bandSum / double(idx.size()), disp_ = nc ? dispSum / nc : 0.0;
    const double g = ecga::gauge(p_);
    const auto dual = [](double& lam, double L, double eps) {
      lam = std::clamp(lam * nnExp(std::clamp(kEta * (L / eps - 1), -1.0, 1.0)), kLamLo, kLamHi);
    };
    dual(lambdaD_, band_, kEpsDisp), dual(lambdaG_, g * g, kEpsGauge);
  }

  // A sample's gradient: the CRPS of its futures m D + s S_p against its real return y (exact through the paths: dL/dmu
  // the mean sign(X_p - y), dL/ds the mean sign(X_p - y) S_p less D), and its share of its reset's dispersion band
  // (lambda 2 band'(V) (Y - mean point)), back through the encoder.
  void accumulate(const NnSample& s, Grad& g) const {
    double f[kNF];
    for (std::size_t k = 0; k < kNF; ++k) f[k] = s.f[k];
    ecga::Trace<double> z;
    ecga::eval(p_, q_, f, z);
    const double D = s.D, sc = nnExp(z.ls), mu = z.m * D;
    double gm = 0, gs = 0;
    for (std::size_t p = 0; p < kNP; ++p) {
      const double x = mu + sc * s.S[p] - s.y, sg = x > 0 ? 1.0 : x < 0 ? -1.0 : 0.0;
      gm += sg, gs += sg * s.S[p];
    }
    gm /= double(kNP), gs = gs / double(kNP) - D;
    double dY[4] = {};
    if (s.ready < cond_.size() && cond_[s.ready].slope != 0) {
      const Cond& c = cond_[s.ready];
      for (int m = 0; m < 4; ++m) dY[m] = lambdaD_ * 2 * c.slope * (z.Y()[m] - c.Y[m]);
    }
    ecga::back(q_, f, z, gm * D, gs * sc, dY, g);
  }

  // Adam's step on the minibatch's mean gradient (its transforms' parts taken to the parameters once), the gauge's
  // added (once a step), weight decay on the rotor and the gates; then the frame retracted onto its orthonormal rows and
  // the transforms made again.
  void step(Grad g, double n) {
    ++t;
    b1t_ *= kB1, b2t_ *= kB2;  // kB1^t and kB2^t as running products (portable, unlike pow)
    const double c1 = 1 - b1t_, c2 = 1 - b2t_;
    ecga::finish(q_, g);
    ecga::Params<double> gg{};
    ecga::gaugeGrad(p_, lambdaG_, gg);
    double* w = ecga::flat(p_);
    double* mm = ecga::flat(m_);
    double* vv = ecga::flat(v_);
    const double* gr = ecga::flat(g.p);
    const double* ga = ecga::flat(gg);
    const double* dk = ecga::flat(decay_);
    for (std::size_t k = 0; k < ecga::kNP; ++k) {
      const double x = gr[k] / n + ga[k] + kDecay * dk[k] * w[k];
      mm[k] = kB1 * mm[k] + (1 - kB1) * x, vv[k] = kB2 * vv[k] + (1 - kB2) * x * x;
      w[k] -= kLr * (mm[k] / c1) / (std::sqrt(vv[k] / c2) + 1e-8);
    }
    ecga::retract(p_);
    ecga::prepare(p_, q_);
  }
};

// The features of every tradable share at day t (known after its close), ranked across the day's shares; false
// for a share without its last two closes. A feature a share lacks (too young for it, or no bar) takes the middle
// rank, so the features need no full year: the model learns from the second month of the data. A share whose
// exchange was closed at t has those of its last session. out[i * kNF + k].
constexpr std::size_t kNnFirst = 22;  // the first day with features (a month of bars)
inline void nnFeatures(const Data& d, std::size_t day, const char* in, std::vector<double>& out, std::vector<char>& ok, const Backend* be = nullptr) {
  const std::size_t N = d.N;
  out.assign(N * kNF, 0.0), ok.assign(N, 0);
  if (day < kNnFirst) return;
  const auto lr = [&](std::size_t a, std::size_t b, std::size_t i) {
    const double x = d.Cf[a * N + i], y = d.Cf[b * N + i];
    return x > 0 && y > 0 ? std::log(y / x) : kNaN;
  };
  const auto yearFrom = [](std::size_t t) { return t > 251 ? t - 251 : std::size_t(1); };  // the year's first day (or the data's)
  std::vector<std::vector<double>> raw(kNR, std::vector<double>(N, kNaN));
  // One fused pass over each share's last year (in parallel on the back end): the year's high close and the 63- and
  // 252-session volatilities together, then its last bars.
  const auto share = [&](std::size_t a, std::size_t e) {
    for (std::size_t i = a; i < e; ++i) {
      const std::size_t t = d.sessionAt(day, i), x = t * N + i;
      if (t < kNnFirst || !in[i] || !std::isfinite(d.ret[x]) || !(d.Cf[x] > 0)) continue;
      ok[i] = 1;
      double hi = 0, s63 = 0, q63 = 0, c63 = 0, s252 = 0, q252 = 0, c252 = 0;
      for (std::size_t q = yearFrom(t); q <= t; ++q) {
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
  const std::size_t q63 = day > 62 ? day - 62 : 1;
  double m12 = 0, s = 0, s2 = 0;
  for (std::size_t q = yearFrom(day); q <= day; ++q) m12 += d.mkt[q];
  for (std::size_t q = q63; q <= day; ++q) s += d.mkt[q], s2 += d.mkt[q] * d.mkt[q];
  const double n63 = double(day - q63 + 1), mv = std::sqrt(std::max(0.0, s2 / n63 - (s / n63) * (s / n63)));
  for (std::size_t i = 0; i < N; ++i)
    if (ok[i]) out[i * kNF + 12] = std::clamp(2 * m12, -1.5, 1.5), out[i * kNF + 13] = std::clamp(50 * mv - 0.5, -1.5, 1.5), out[i * kNF + 14] = 1.0;
}

// Share i's futures at reset t as kNP values, lowest first: the Monte Carlo's own (every run of real days before t, the
// share's trend out and the market's in), each a kNP-th of them by its middle one; false for a share with under 60 days in the window.
inline bool nnPaths(const Data& d, std::size_t t, std::size_t i, const McSpec& s, float* S) {
  const std::size_t N = d.N;
  const std::size_t hi = t > 1 ? t : 1, lo = mcFirst(d, t, s);
  double si = 0, ni = 0, sm = 0;
  for (std::size_t q = lo; q <= hi; ++q) {
    const double r = d.ret[q * N + i];
    if (std::isfinite(r)) si += r, ni += 1;
    sm += d.mkt[q];
  }
  if (ni < 60) return false;
  const double shift = sm / double(hi - lo + 1) - si / ni;
  std::vector<double> x(mcPaths(d, t, s), 0.0);
  for (std::size_t p = 0; p < x.size(); ++p)
    for (std::size_t q = lo + p; q <= hi && q < lo + p + s.horizon; ++q) {
      const double r = d.ret[q * N + i];
      x[p] += (std::isfinite(r) ? r : 0.0) + shift;
    }
  std::sort(x.begin(), x.end());
  for (std::size_t p = 0; p < kNP; ++p) S[p] = float(x[(2 * p + 1) * x.size() / (2 * kNP)]);
  return true;
}
// The futures' spread D: half the mean |S_p - S_q| (the CRPS's own; the encoder's drift is in it), the futures
// sorted: the sum over pairs is sum_k (2k - P + 1) S_k.
inline double nnSpread(const float* S) {
  double D = 0;
  for (std::size_t k = 0; k < kNP; ++k) D += (2.0 * double(k) - double(kNP) + 1) * S[k];
  return D / double(kNP * kNP);
}

// A training sample for share i at reset t: its features, its futures (nnPaths) and their spread, and its real log
// return over the horizon (known only at t + h: the sample is ready then). A candidate's (tr: its trade) also plays its
// order on the real days: its real return after its round trip (net, nv).
inline bool nnSample(const Data& d, std::size_t t, std::size_t i, const double* f, const McSpec& s, NnSample& out, const NnTrade* tr = nullptr) {
  const std::size_t N = d.N, h = s.horizon;
  if (t + h >= d.T) return false;
  const double a = d.Cf[t * N + i], b = d.Cf[(t + h) * N + i];
  if (!(a > 0 && b > 0) || !nnPaths(d, t, i, s, out.S)) return false;
  std::vector<std::size_t> days;
  const auto in = d.entryAt(t + 1, i);
  out.trade = tr && tr->vol > 0 && in.O > 0 && in.traded();  // a session without its entry, or with nothing traded at it, says nothing of the trade
  if (out.trade) {
    mcDays(t + 1, d.T - 1, s, days);
    bool bought = false;
    const double r = mcSlot(d, t, i, days, tr->ord, 1.0, 1.0, nullptr, &bought), net = bought ? r : 0.0;
    out.net = float(net), out.nv = float(net / tr->vol);
    for (std::size_t k = 0; k < kNT; ++k) out.tf[k] = float(tr->tf[k]);
  }
  out.D = float(nnSpread(out.S));
  for (std::size_t k = 0; k < kNF; ++k) out.f[k] = float(f[k]);
  out.y = float(std::log(b / a)), out.ready = t + h;
  return true;
}

// The behaviour's trades in a file (the learn cache's behaviour.bin), for the other markets to learn from: each known
// trade's outcome day (yyyymmdd), its traits (the ranks, then the trade's own) and its result after its costs (nv).
constexpr std::uint32_t kTradesMark = 0x32424D46U;  // "FMB2" (the first, "OFMB", held buys where nothing traded: not read)
inline bool nnSaveTrades(const std::string& path, const std::vector<NnSample>& all, const std::vector<std::string>& days) {
  std::ofstream f(path, std::ios::binary);
  const std::uint32_t head[2] = {kTradesMark, std::uint32_t(NnProfile::kT)};  // the traits a trade has
  f.write(reinterpret_cast<const char*>(head), sizeof head);
  for (const NnSample& s : all)
    if (s.trade && s.own && s.ready < days.size()) {
      const std::int32_t day = dayNum(days[s.ready]);
      float r[NnProfile::kT + 1];
      for (std::size_t k = 0; k < NnProfile::kT; ++k) r[k] = k < kNR ? s.f[k] : s.tf[k - kNR];
      r[NnProfile::kT] = s.nv;
      f.write(reinterpret_cast<const char*>(&day), sizeof day), f.write(reinterpret_cast<const char*>(r), sizeof r);
    }
  return bool(f);
}
// Another market's trades, each usable from this market's first day after its outcome's (a market that closes later the
// same day is not known yet at this one's close); those after this market's last day are left out.
inline std::vector<NnSample> nnLoadTrades(const std::string& path, const std::vector<std::string>& days) {
  std::vector<NnSample> out;
  std::ifstream f(path, std::ios::binary);
  std::uint32_t head[2] = {};
  if (!f.read(reinterpret_cast<char*>(head), sizeof head) || head[0] != kTradesMark || head[1] != NnProfile::kT) return out;
  std::vector<int> own(days.size());
  for (std::size_t t = 0; t < days.size(); ++t) own[t] = dayNum(days[t]);
  std::int32_t day = 0;
  float r[NnProfile::kT + 1];
  while (f.read(reinterpret_cast<char*>(&day), sizeof day) && f.read(reinterpret_cast<char*>(r), sizeof r)) {
    const std::size_t t = std::size_t(std::upper_bound(own.begin(), own.end(), int(day)) - own.begin());
    if (t >= days.size()) continue;
    NnSample s{};
    for (std::size_t k = 0; k < NnProfile::kT; ++k) (k < kNR ? s.f[k] : s.tf[k - kNR]) = r[k];
    s.nv = r[NnProfile::kT], s.trade = true, s.own = false, s.ready = t, s.gate = std::numeric_limits<float>::quiet_NaN();
    out.push_back(s);
  }
  return out;
}
}  // namespace strat
