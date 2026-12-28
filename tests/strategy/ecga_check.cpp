// The ECGA conditional variance encoder's checks (include/strategy/ecga.hpp), without a market:
//   log       the portable log against the library's
//   gradient  the fused backward pass (each sample's, its transforms' parts taken to the parameters once) against
//             the 1-jets (forward mode, the same forward code) in random directions of the parameters, at random points
//             with the gates open: the same derivative to rounding
//   futures   every run of real days in the window once, none after the reset or the data's end
//   spread    the futures' spread, sorted, against the sum over all pairs
//   rotor     the transport against Cl(4,0)'s geometric product: the six planes' rotors multiplied out and applied as
//             R X R~ give the encoder's point, with no grade-0, 2, 3 or 4 part (no grade leakage)
//   sphere    |Y| = 1; the 1-jet along an input direction is tangent to the sphere (Y . dY = 0); kappa in its bounds
//   frame     the retraction leaves the frame's rows orthonormal
//   gauge     its gradient against a central difference
//   learning  the trainer on samples whose futures' mean and spread depend on the share and its condition: its CRPS
//             on held-out samples below the plain Monte Carlo's, its drift and scale following the truth
//   error     the behaviour's forecast's standard error against how far the forecast really strays, a day's trades
//             moving together, over many records
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "strategy/neural.hpp"

using namespace strat;

static int failures = 0;
static void expect(bool ok, const char* what, double a = 0, double b = 0) {
  if (!ok) ++failures;
  std::printf("%s %s (%.3g %.3g)\n", ok ? "ok  " : "FAIL", what, a, b);
}

static std::uint64_t h = 12345;
static double uni() { h = mcMix(h); return double(h >> 11) / 9007199254740992.0; }
static double gauss() { return std::sqrt(-2 * std::log(uni() + 1e-300)) * std::cos(6.283185307179586 * uni()); }

// A point of the parameters with everything switched on: gates open, a real rotor, curvature off its reference.
static ecga::Params<double> randomPoint() {
  ecga::Params<double> p = ecga::start(mcMix(h += 77), mcMix);
  double* w = ecga::flat(p);
  for (std::size_t k = 0; k < ecga::kNP; ++k) w[k] += 0.5 * gauss();
  ecga::retract(p);
  return p;
}
static void features(double* f) {
  for (std::size_t k = 0; k < ecga::kNX; ++k) f[k] = uni() - 0.5;
  f[12] = 0.2 * gauss(), f[13] = 0.01 + 0.02 * uni(), f[14] = 1;
}

// Cl(4,0): a multivector is 16 doubles indexed by its blade's bit mask; e_i e_i = +1.
using MV = std::array<double, 16>;
static int reorder(unsigned a, unsigned b) {  // the sign of e_A e_B as a blade
  int swaps = 0;
  for (a >>= 1; a; a >>= 1) swaps += __builtin_popcount(a & b);
  return swaps & 1 ? -1 : 1;
}
static MV gp(const MV& a, const MV& b) {
  MV r{};
  for (unsigned i = 0; i < 16; ++i)
    for (unsigned j = 0; j < 16; ++j)
      if (a[i] != 0 && b[j] != 0) r[i ^ j] += reorder(i, j) * a[i] * b[j];
  return r;
}
static MV reverse(MV a) {  // grade g's sign (-1)^(g(g-1)/2)
  for (unsigned i = 0; i < 16; ++i) {
    const int g = __builtin_popcount(i);
    if ((g * (g - 1) / 2) & 1) a[i] = -a[i];
  }
  return a;
}

int main() {
  {  // log
    double worst = 0;
    const auto err = [](double x) { return std::fabs(nnLog(x) - std::log(x)) / std::max(1.0, std::fabs(std::log(x))); };
    for (double x : {1e-300, 1e-12, 0.001, 0.37, 0.5, 0.9999999, 1.0, 1.0000001, 2.0, 3.14159, 1e6, 1e300}) worst = std::max(worst, err(x));
    for (int n = 0; n < 10000; ++n) worst = std::max(worst, err(std::exp(60 * (uni() - 0.5))));
    expect(worst < 1e-14, "log: the portable log against the library's (worst relative error)", worst, 1e-14);
    expect(std::isinf(nnLog(0)) && std::isnan(nnLog(-1)), "log: 0 and negative");
  }
  {  // gradient: back . delta against the jet's derivative along delta, for a linear loss of m, ls and Y
    double worst = 0;
    for (int n = 0; n < 200; ++n) {
      const ecga::Params<double> p = randomPoint();
      double f[kNF];
      features(f);
      const double wm = gauss(), wl = gauss(), wy[4] = {gauss(), gauss(), gauss(), gauss()};
      ecga::Pre<double> q;
      ecga::prepare(p, q);
      ecga::Trace<double> z;
      ecga::eval(p, q, f, z);
      ecga::Grad G{};
      ecga::back(q, f, z, wm, wl, wy, G);
      ecga::finish(q, G);
      const ecga::Params<double>& g = G.p;
      ecga::Params<Jet> pj;
      double dot = 0;
      for (std::size_t k = 0; k < ecga::kNP; ++k) {
        const double dk = gauss();
        ecga::flat(pj)[k] = Jet(ecga::flat(p)[k], dk);
        dot += ecga::flat(g)[k] * dk;
      }
      Jet fj[kNF];
      for (std::size_t k = 0; k < kNF; ++k) fj[k] = Jet(f[k]);
      ecga::Trace<Jet> zj;
      ecga::eval(pj, fj, zj);
      double jet = wm * zj.m.d + wl * zj.ls.d;
      for (int m = 0; m < 4; ++m) jet += wy[m] * zj.Y()[m].d;
      worst = std::max(worst, std::fabs(dot - jet) / (1e-12 + std::fabs(jet)));
    }
    expect(worst < 1e-9, "gradient: the backward pass against the 1-jets, 200 random points and directions (worst relative)", worst, 1e-9);
  }
  {  // the futures: every run of real days in the window once, none after the reset
    Data d;
    d.T = 1000, d.entryFrom = 1;
    const McSpec s{3, 100};
    std::vector<std::size_t> days;
    bool ok = mcPaths(d, 500, s) == 99 && mcPaths(d, 1, s) == 1;
    for (std::size_t p = 0; p < 99; ++p) {
      mcDays(mcFirst(d, 500, s) + p, 500, s, days);
      ok &= days == std::vector<std::size_t>{400 + p, 401 + p, 402 + p};
    }
    d.entryFrom = 450;  // no day before the entries are known
    ok &= mcFirst(d, 500, s) == 450 && mcPaths(d, 500, s) == 49;
    mcDays(999, d.T - 1, s, days);  // the real future, at the data's end
    expect(ok && days == std::vector<std::size_t>{999}, "futures: they are every run of days up to the reset, each once");
  }
  {  // spread
    double worst = 0;
    for (int n = 0; n < 1000; ++n) {
      float S[kNP];
      for (float& x : S) x = float(0.05 * gauss());
      if (n % 7 == 0) S[3] = S[9] = S[20];  // ties
      std::sort(S, S + kNP);
      double D = 0;
      for (std::size_t p = 0; p < kNP; ++p)
        for (std::size_t q = 0; q < kNP; ++q) D += std::fabs(double(S[p]) - S[q]);
      D /= 2.0 * kNP * kNP;
      worst = std::max(worst, std::fabs(nnSpread(S) - D) / D);
    }
    expect(worst < 1e-12, "spread: sorted, against the sum over all pairs (worst relative)", worst, 1e-12);
  }
  {  // rotor: the six planes' rotors multiplied out, applied as R X R~
    double worstY = 0, leak = 0;
    for (int n = 0; n < 100; ++n) {
      const ecga::Params<double> p = randomPoint();
      double f[kNF];
      features(f);
      ecga::Trace<double> z;
      ecga::eval(p, f, z);
      MV R{};
      R[0] = 1;
      for (int j = 0; j < 6; ++j) {  // plane j's rotor (1 - t e_ab) / sqrt(1 + t^2): e_a turned toward e_b by 2 atan(t)
        MV Rj{};
        const double t = z.t[j], q = 1 / std::sqrt(1 + t * t);
        Rj[0] = q, Rj[(1u << ecga::kPlane[j][0]) | (1u << ecga::kPlane[j][1])] = -t * q;
        R = gp(Rj, R);
      }
      MV X{};
      for (int m = 0; m < 4; ++m) X[1u << m] = z.V[0][m];
      const MV Y = gp(gp(R, X), reverse(R));
      for (unsigned i = 0; i < 16; ++i) {
        if (__builtin_popcount(i) == 1) {
          int m = 0;
          while (!(i >> m & 1)) ++m;
          worstY = std::max(worstY, std::fabs(Y[i] - z.Y()[m]));
        } else {
          leak = std::max(leak, std::fabs(Y[i]));
        }
      }
    }
    expect(worstY < 1e-12, "rotor: R X R~ in Cl(4,0) is the encoder's point (worst difference)", worstY, 1e-12);
    expect(leak < 1e-12, "rotor: no grade-0, 2, 3 or 4 part (worst leakage)", leak, 1e-12);
  }
  {  // sphere, tangent, curvature bounds
    double norm = 0, tangent = 0;
    for (int n = 0; n < 200; ++n) {
      const ecga::Params<double> p = randomPoint();
      double f[kNF], v[kNF];
      features(f);
      for (double& x : v) x = gauss();
      ecga::Params<Jet> pj;
      for (std::size_t k = 0; k < ecga::kNP; ++k) ecga::flat(pj)[k] = Jet(ecga::flat(p)[k]);
      Jet fj[kNF];
      for (std::size_t k = 0; k < kNF; ++k) fj[k] = Jet(f[k], v[k]);
      ecga::Trace<Jet> z;
      ecga::eval(pj, fj, z);
      double r = 0, d = 0;
      for (int m = 0; m < 4; ++m) r += z.Y()[m].v * z.Y()[m].v, d += z.Y()[m].v * z.Y()[m].d;
      norm = std::max(norm, std::fabs(r - 1)), tangent = std::max(tangent, std::fabs(d));
    }
    expect(norm < 1e-13, "sphere: |Y| = 1 (worst |Y|^2 - 1)", norm, 1e-13);
    expect(tangent < 1e-12, "sphere: the 1-jet along an input direction is tangent (worst Y . dY)", tangent, 1e-12);
    ecga::Params<double> p = randomPoint();
    bool in = true;
    for (double u : {-1e3, -40.0, 0.0, 40.0, 1e3}) {
      p.u = u;
      const double k = ecga::kLo + (ecga::kHi - ecga::kLo) * ecSig(p.u);
      in = in && k >= ecga::kLo && k <= ecga::kHi;
    }
    expect(in, "curvature: kappa in its bounds however far u goes");
  }
  {  // frame
    ecga::Params<double> p = randomPoint();
    for (auto& r : p.Q) for (double& w : r) w += gauss();
    ecga::retract(p);
    expect(ecga::orthoResidual(p) < 1e-28, "frame: the retraction's rows orthonormal (|QQ' - I|^2 / 9)", ecga::orthoResidual(p), 1e-28);
  }
  {  // gauge: its loss is its square
    ecga::Params<double> p = randomPoint();
    ecga::Params<double> g{};
    ecga::gaugeGrad(p, 1.0, g);
    double worst = 0;
    for (double* w : {&p.s1, &p.s2, &p.u}) {
      const double e = 1e-6, keep = *w;
      *w = keep + e;
      const double up = ecga::gauge(p) * ecga::gauge(p);
      *w = keep - e;
      const double dn = ecga::gauge(p) * ecga::gauge(p);
      *w = keep;
      const double fd = (up - dn) / (2 * e), an = w == &p.s1 ? g.s1 : w == &p.s2 ? g.s2 : g.u;
      worst = std::max(worst, std::fabs(fd - an) / (1e-9 + std::fabs(fd)));
    }
    expect(worst < 1e-6, "gauge: its gradient against a central difference (worst relative)", worst, 1e-6);
  }
  {  // learning: futures S_p ~ N(0, 1) scaled by the spread the truth sets, y drawn from the truth's own futures
    std::vector<NnSample> all;
    const std::size_t days = 400, per = 40;
    double f[kNF];
    for (std::size_t t = 0; t < days; ++t)
      for (std::size_t i = 0; i < per; ++i) {
        NnSample s{};
        features(f);
        for (std::size_t k = 0; k < kNF; ++k) s.f[k] = float(f[k]);
        const double vol = 0.05, mu = 0.06 * f[0] / 0.5, spread = std::exp(1.2 * f[3] + 8 * (f[13] - 0.02));
        for (std::size_t p = 0; p < kNP; ++p) s.S[p] = float(vol * gauss());
        std::sort(s.S, s.S + kNP);
        s.D = float(nnSpread(s.S));
        s.y = float(mu + spread * vol * gauss());
        s.ready = t;
        all.push_back(s);
      }
    DiffNet net;
    for (std::size_t t = 200; t < 300; t += 10) net.train(all, t, 40000, 2);
    const auto [a, b] = net.score(all, 301, days);
    expect(a < 0.97 * b, "learning: held-out CRPS against the plain Monte Carlo's", a, b);
    // its drift follows the truth's (feature 0), its scale the truth's spread (feature 3)
    double sxy = 0, sxx = 0, syy = 0, cxy = 0, cxx = 0, cyy = 0;
    for (std::size_t q = 301 * per; q < all.size(); ++q) {
      for (std::size_t k = 0; k < kNF; ++k) f[k] = all[q].f[k];
      const McShape sh = net.shapeOf(f, all[q].D);
      const double tm = 0.06 * f[0] / 0.5, ts = 1.2 * f[3] + 8 * (f[13] - 0.02), ls = std::log(sh.scale);
      sxy += sh.drift * tm, sxx += sh.drift * sh.drift, syy += tm * tm, cxy += ls * ts, cxx += ls * ls, cyy += ts * ts;
    }
    const double rm = sxy / std::sqrt(sxx * syy + 1e-300), rs = cxy / std::sqrt(cxx * cyy + 1e-300);
    expect(rm > 0.5, "learning: its drift against the true drift (correlation, uncentred)", rm, 0.5);
    expect(rs > 0.5, "learning: its log scale against the true one (correlation, uncentred)", rs, 0.5);
    const auto st = net.state();
    std::printf("     the encoder: kappa %.3g, alpha %.3g and %.3g, gauge %+.3f, weights %.3g and %.3g, dispersion %.3f "
                "(band loss %.2g), ortho %.1e\n",
                st.kappa, st.alpha1, st.alpha2, st.gauge, st.lambdaDisp, st.lambdaGauge, st.disp, st.band, st.ortho);
    expect(st.ortho < 1e-28 && st.kappa >= ecga::kLo && st.kappa <= ecga::kHi, "learning: the frame orthonormal and kappa in bounds after training",
           st.ortho, st.kappa);
  }
  {  // the forecast's error: records of 120 days of 40 trades, each day's sharing a shock; the truth 0.1 + 0.5 x the
     // forecast; at two forecasts, the calibrated one's spread over the records against the error it gives itself
    const double at[2] = {0.0, 1.0};
    double s[2] = {}, q[2] = {}, e[2] = {};
    const int records = 400;
    for (int r = 0; r < records; ++r) {
      std::vector<NnSample> all;
      for (std::size_t t = 0; t < 120; ++t) {
        const double shock = 0.6 * gauss(), lean = 0.3 * gauss();
        for (int i = 0; i < 40; ++i) {
          NnSample x{};
          x.trade = true, x.ready = t, x.gate = float(lean + 0.4 * gauss());
          x.nv = float(0.1 + 0.5 * x.gate + shock + gauss());
          all.push_back(x);
        }
      }
      NnProfile p;
      p.calibrate(all, 120);
      const float f[kNF] = {}, tf[kNT] = {};
      for (int j = 0; j < 2; ++j) {
        p.w[NnProfile::kE] = at[j];
        const double v = p.expected(f, tf);
        s[j] += v, q[j] += v * v, e[j] += p.error(f, tf) / records;
      }
    }
    for (int j = 0; j < 2; ++j) {
      const double m = s[j] / records, sd = std::sqrt(q[j] / records - m * m);
      expect(std::fabs(m - (0.1 + 0.5 * at[j])) < 0.02, "error: the calibrated forecast against the truth", m, 0.1 + 0.5 * at[j]);
      expect(e[j] > 0.85 * sd && e[j] < 1.15 * sd, "error: its own error against its real spread", e[j], sd);
    }
  }
  {  // the number of orders: two shares alike in gain but not together, split only while the smaller orders' dearer
     // round trips cost less than the spreading is worth
    McReset r;
    r.share = {0.05, -0.03, 0.05, -0.03, -0.03, 0.05, -0.03, 0.05};
    const auto at = [&](double extra) { return mcChooseCount(r, 2, 4, 0.1, {}, [&](std::size_t, std::size_t m) { return McSize{1.0, m > 1 ? extra : 0.0}; }).count; };
    expect(at(0) == 2, "count: free to split, two orders", double(at(0)), 2);
    expect(at(0.02) == 1, "count: a dearer round trip for each, one order", double(at(0.02)), 1);
  }
  {  // the buy: at a price something traded at; where nothing did, no order fills (its value not known: taken as traded)
    Data d;
    d.T = 2, d.N = 1, d.entryFrom = 1;
    d.O = d.H = d.L = d.C = d.Cf = {100, 100}, d.V = {1e6, 1e6}, d.entry.resize(2);
    McOrder ord;
    ord.lim = 1.01, ord.hold = 1;
    const auto fills = [&](double first) {
      d.entry[1] = {99, 101, 98, 1e6, first};
      bool bought = false;
      mcSlot(d, 0, 0, {1}, ord, 1.0, 1.0, nullptr, &bought);
      return bought;
    };
    expect(!fills(0) && fills(5000) && fills(std::numeric_limits<double>::quiet_NaN()), "buy: none where nothing traded as it went in");
  }
  std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
