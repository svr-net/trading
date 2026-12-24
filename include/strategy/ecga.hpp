// Adaptive conditional variance encoding in elliptic conformal geometric algebra (ECGA): the conditional mean and
// spread of a share's futures at a reset (include/strategy/neural.hpp trains it, the nested Monte Carlo draws with it).
//
// From the share's features x (its 12 ranks) and its condition c (the market's 12-month return and 63-session
// volatility, and 1), known at the reset:
//   frame      grade 1: e = Q x in R^3, Q's rows orthonormal (a retraction after every step: Gram-Schmidt)
//   elliptic   the point on the unit 3-sphere of the elliptic model with curvature kappa, by the stereographic map
//              (conformal, its factor 2 sqrt(kappa) / (1 + kappa |e|^2)):
//                X = (2 sqrt(kappa) e, 1 - kappa |e|^2) / (1 + kappa |e|^2),  kappa = kLo + (kHi - kLo) sigmoid(u)
//              strictly elliptic and bounded (compact): kappa learns how far the frame's directions saturate
//   transport  grade 2: the condition's rotor in Cl(4,0), a versor of six plane rotations (one per bivector e_pq),
//              each by its Cayley half-angle t_pq = U_pq . c: Y = R(c) X R(c)~ (exact: grade-preserving, |Y| = 1)
//   readouts   grade-isolated control points, each a unit blade, each grade with its conformal factor
//              alpha_k = exp(s_k) and a smooth gate g_k(c) = sigmoid(gamma_k . c) (no hard grade switch):
//                m  = kM tanh(g1 alpha1 (Y . P1^) + b_m)            the drift over the horizon, in the futures'
//                                                                    spread D (the mean |X_p - X_q| / 2)
//                ls = kS tanh(g2 alpha2 <Y ^ P2^, W^> + b_s)         the log of their volatility scale s
//              the drift from grade 1 (the point against its anchor), the spread from grade 2 (the plane the point
//              and its anchor span, against a unit bivector)
//   loss       the task: the CRPS of the futures m D + s S_p against the real return (the conditional mean and
//              variance together, on the share's own drawn days S_p); the condition's dispersion in a band (each
//              reset's points neither collapsed onto one nor scattered: their mean squared chordal distance from
//              their mean point V in [kTauLo^2, kTauHi^2], a two-sided hinge); the tangent-space dilation gauge
//              ((s1 + s2) / 2 against log(kappa / kKappa0) / 2); each of the two weights raised or lowered once an
//              epoch by its excess over its tolerance (primal-dual, clipped)
//   timescales fast: Adam on every minibatch; slow, once an epoch: each reset's mean point and dispersion (held
//              fixed through the epoch: each sample's share of its reset's term), the weights
//   kernels    fused: a sample's forward and backward pass in one (its trace kept on the stack), reading the
//              parameters' own transforms (the unit blades, kappa and its root, the conformal factors: prepare) made
//              once a step, not once a sample; a minibatch's gradient summed at their level and taken to the
//              parameters once (finish); the epoch's slow pass in parallel on the back end
//   exact      the blueprint's other residuals hold by construction, reported only: the frame's orthonormality
//              (retracted), |Y| = 1, no grade-3 or grade-4 part (exact rotors: grade leakage 0), the map's
//              conformality (an isometry on the frame's rows, then the stereographic map)
//   1-jet      (J v): each output with its directional derivative along an input direction v, forward mode (dual
//              numbers through the same code): dm(v), dls(v) and the point's dY(v), tangent to the sphere (Y . dY = 0)
// Portable: exp, tanh and log from IEEE operations only (nnExp), so the same bits natively and in WebAssembly.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace strat {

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

// log from IEEE operations alone: the exponent split off exactly (frexp), the rest by Halley's iteration on nnExp.
inline double nnLog(double x) {
  if (!(x > 0)) return x == 0 ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN();
  if (x == std::numeric_limits<double>::infinity()) return x;
  int k = 0;
  const double m = std::frexp(x, &k);  // x = m 2^k, m in [0.5, 1)
  double y = (m - 1) - 0.5 * (m - 1) * (m - 1);
  for (int n = 0; n < 5; ++n) {
    const double e = nnExp(y);
    y += 2 * (m - e) / (m + e);
  }
  constexpr double kLn2Hi = 6.93147180369123816490e-01, kLn2Lo = 1.90821492927058770002e-10;
  return y + k * kLn2Hi + k * kLn2Lo;
}

// A 1-jet's scalar: a value and its derivative along one direction (forward mode).
struct Jet {
  double v = 0, d = 0;
  Jet() = default;
  Jet(double a, double b = 0) : v(a), d(b) {}
};
inline Jet operator+(Jet a, Jet b) { return {a.v + b.v, a.d + b.d}; }
inline Jet operator-(Jet a, Jet b) { return {a.v - b.v, a.d - b.d}; }
inline Jet operator-(Jet a) { return {-a.v, -a.d}; }
inline Jet operator*(Jet a, Jet b) { return {a.v * b.v, a.d * b.v + a.v * b.d}; }
inline Jet operator/(Jet a, Jet b) { return {a.v / b.v, (a.d * b.v - a.v * b.d) / (b.v * b.v)}; }
inline Jet& operator+=(Jet& a, Jet b) { return a = a + b; }
inline Jet& operator-=(Jet& a, Jet b) { return a = a - b; }

inline double ecExp(double x) { return nnExp(x); }
inline double ecTanh(double x) { return nnTanh(x); }
inline double ecSqrt(double x) { return std::sqrt(x); }
inline double ecSig(double x) { return 1 / (1 + nnExp(-x)); }
inline double ecAbs(double x) { return std::fabs(x); }
inline Jet ecExp(Jet a) { const double e = nnExp(a.v); return {e, e * a.d}; }
inline Jet ecTanh(Jet a) { const double t = nnTanh(a.v); return {t, (1 - t * t) * a.d}; }
inline Jet ecSqrt(Jet a) { const double r = std::sqrt(a.v); return {r, a.d / (2 * r)}; }
inline Jet ecSig(Jet a) { const double s = 1 / (1 + nnExp(-a.v)); return {s, s * (1 - s) * a.d}; }
inline Jet ecAbs(Jet a) { return {std::fabs(a.v), a.v > 0 ? a.d : a.v < 0 ? -a.d : 0.0}; }

namespace ecga {

constexpr std::size_t kNX = 12, kNC = 3;  // the share's ranks; the condition (the market's two, and 1)
constexpr int kPlane[6][2] = {{0, 1}, {0, 2}, {0, 3}, {1, 2}, {1, 3}, {2, 3}};  // Cl(4,0)'s bivectors e_pq
constexpr double kLo = 0.25, kHi = 16, kKappa0 = 1;  // the curvature's bounds; the gauge's reference
constexpr double kM = 0.25, kS = 0.7;                // the drift's bound (in D); the log scale's
constexpr double kTauLo = 0.1, kTauHi = 1.0;         // the dispersion band (chordal)

// The parameters (a flat block of T: Adam and the 1-jets see them as one array).
template <class T>
struct Params {
  T Q[3][kNX];       // the frame (grade 1)
  T U[6][kNC];       // the condition's rotor: each plane's Cayley half-angle from c (grade 2)
  T P1[4], P2[4];    // the control points (unit once normalized)
  T W[6];            // the spread's bivector (unit once normalized)
  T s1, s2;          // log conformal factors (grades 1, 2)
  T bm, bs;          // grade 0
  T G1[kNC], G2[kNC];  // the gates
  T u;               // the curvature
};
constexpr std::size_t kNP = sizeof(Params<double>) / sizeof(double);
static_assert(sizeof(Params<double>) == kNP * sizeof(double), "the parameters are their doubles, nothing else");
static_assert(sizeof(Params<Jet>) == kNP * sizeof(Jet), "the parameters are their jets, nothing else");

template <class T>
T* flat(Params<T>& p) { return reinterpret_cast<T*>(&p); }
template <class T>
const T* flat(const Params<T>& p) { return reinterpret_cast<const T*>(&p); }

// The parameters' own transforms, once a step and not once a sample (the fused kernels below read them): the unit
// blades, the curvature and its root, the conformal factors.
template <class T>
struct Pre {
  T n1, n2, nw, P1h[4], P2h[4], Wh[6], sg, kap, k, a1, a2;
};
template <class T>
void prepare(const Params<T>& p, Pre<T>& q) {
  T s1 = T(0), s2 = T(0), sw = T(0);
  for (int m = 0; m < 4; ++m) s1 += p.P1[m] * p.P1[m], s2 += p.P2[m] * p.P2[m];
  for (int j = 0; j < 6; ++j) sw += p.W[j] * p.W[j];
  q.n1 = ecSqrt(s1), q.n2 = ecSqrt(s2), q.nw = ecSqrt(sw);
  for (int m = 0; m < 4; ++m) q.P1h[m] = p.P1[m] / q.n1, q.P2h[m] = p.P2[m] / q.n2;
  for (int j = 0; j < 6; ++j) q.Wh[j] = p.W[j] / q.nw;
  q.sg = ecSig(p.u), q.kap = T(kLo) + T(kHi - kLo) * q.sg, q.k = ecSqrt(q.kap), q.a1 = ecExp(p.s1), q.a2 = ecExp(p.s2);
}

// Everything a sample's forward pass computes (its backward pass and the reports read it).
template <class T>
struct Trace {
  T e[3], r2, den;       // the frame's point, |e|^2, 1 + kappa |e|^2
  T V[7][4];             // the point before each plane's rotation; V[6] = Y
  T cs[6], sn[6], t[6];  // each plane's cosine, sine and Cayley half-angle
  T B[6];                // Y ^ P2^
  T a, b, g1, g2, zm, zs, tm, ts, m, ls;
  const T* Y() const { return V[6]; }
};

// A sample's forward pass, fused (one pass, the parameters' transforms already made): f = the share's 12 ranks, then
// the condition's 3.
template <class T>
void eval(const Params<T>& p, const Pre<T>& q, const T* f, Trace<T>& z) {
  const T* x = f;
  const T* c = f + kNX;
  z.r2 = T(0);
  for (int m = 0; m < 3; ++m) {
    T s = T(0);
    for (std::size_t n = 0; n < kNX; ++n) s += p.Q[m][n] * x[n];
    z.e[m] = s, z.r2 += s * s;
  }
  z.den = T(1) + q.kap * z.r2;
  const T A = T(2) * q.k / z.den;
  for (int m = 0; m < 3; ++m) z.V[0][m] = A * z.e[m];
  z.V[0][3] = (T(1) - q.kap * z.r2) / z.den;
  for (int j = 0; j < 6; ++j) {
    T t = T(0);
    for (std::size_t r = 0; r < kNC; ++r) t += p.U[j][r] * c[r];
    const T t2 = t * t, q1 = T(1) + t2;
    z.t[j] = t, z.cs[j] = (T(1) - t2) / q1, z.sn[j] = T(2) * t / q1;
    for (int m = 0; m < 4; ++m) z.V[j + 1][m] = z.V[j][m];
    const int a = kPlane[j][0], b = kPlane[j][1];
    z.V[j + 1][a] = z.cs[j] * z.V[j][a] - z.sn[j] * z.V[j][b];
    z.V[j + 1][b] = z.sn[j] * z.V[j][a] + z.cs[j] * z.V[j][b];
  }
  const T* Y = z.V[6];
  z.a = T(0), z.b = T(0);
  for (int m = 0; m < 4; ++m) z.a += Y[m] * q.P1h[m];
  for (int j = 0; j < 6; ++j) {
    const int a = kPlane[j][0], b = kPlane[j][1];
    z.B[j] = Y[a] * q.P2h[b] - Y[b] * q.P2h[a], z.b += q.Wh[j] * z.B[j];
  }
  T h1 = T(0), h2 = T(0);
  for (std::size_t r = 0; r < kNC; ++r) h1 += p.G1[r] * c[r], h2 += p.G2[r] * c[r];
  z.g1 = ecSig(h1), z.g2 = ecSig(h2);
  z.zm = z.g1 * q.a1 * z.a + p.bm, z.zs = z.g2 * q.a2 * z.b + p.bs;
  z.tm = ecTanh(z.zm), z.ts = ecTanh(z.zs), z.m = T(kM) * z.tm, z.ls = T(kS) * z.ts;
}
// The same, its transforms made for this one call (the 1-jets and the checks).
template <class T>
void eval(const Params<T>& p, const T* f, Trace<T>& z) {
  Pre<T> q;
  prepare(p, q);
  eval(p, q, f, z);
}

// A minibatch's gradient: the parameters' own, and the transforms' (the unit blades, kappa, the conformal factors),
// summed over its samples and taken to the parameters once (finish), not once a sample. A flat block of doubles (the
// fused kernels sum blocks of them in a fixed order).
struct Grad {
  Params<double> p;
  double P1h[4], P2h[4], Wh[6], kap, a1, a2;
};
constexpr std::size_t kNG = sizeof(Grad) / sizeof(double);
static_assert(sizeof(Grad) == kNG * sizeof(double), "a gradient is its doubles, nothing else");
inline double* flat(Grad& g) { return reinterpret_cast<double*>(&g); }
inline const double* flat(const Grad& g) { return reinterpret_cast<const double*>(&g); }

// A sample's backward pass (exact, reverse mode), fused with its forward pass's trace: the gradient of a loss with
// dL/dm, dL/dls and dL/dY (the dispersion's) at z, added to g (the transforms' parts left to finish).
inline void back(const Pre<double>& q, const double* f, const Trace<double>& z, double dm, double dls, const double* dYx, Grad& g) {
  const double* x = f;
  const double* c = f + kNX;
  const double* Y = z.Y();
  const double dzm = dm * kM * (1 - z.tm * z.tm), dzs = dls * kS * (1 - z.ts * z.ts);
  g.p.bm += dzm, g.p.bs += dzs;
  g.a1 += dzm * z.g1 * z.a, g.a2 += dzs * z.g2 * z.b;
  const double dh1 = dzm * q.a1 * z.a * z.g1 * (1 - z.g1), dh2 = dzs * q.a2 * z.b * z.g2 * (1 - z.g2);
  for (std::size_t r = 0; r < kNC; ++r) g.p.G1[r] += dh1 * c[r], g.p.G2[r] += dh2 * c[r];
  const double da = dzm * z.g1 * q.a1, db = dzs * z.g2 * q.a2;
  double dY[4];
  for (int m = 0; m < 4; ++m) dY[m] = (dYx ? dYx[m] : 0.0) + da * q.P1h[m], g.P1h[m] += da * Y[m];
  for (int j = 0; j < 6; ++j) {
    const int a = kPlane[j][0], b = kPlane[j][1];
    const double dB = db * q.Wh[j];
    g.Wh[j] += db * z.B[j];
    dY[a] += dB * q.P2h[b], dY[b] -= dB * q.P2h[a], g.P2h[b] += dB * Y[a], g.P2h[a] -= dB * Y[b];
  }
  for (int j = 5; j >= 0; --j) {  // the rotor, plane by plane back
    const int a = kPlane[j][0], b = kPlane[j][1];
    const double va = z.V[j][a], vb = z.V[j][b], pa = dY[a], pb = dY[b];
    const double dc = pa * va + pb * vb, ds = -pa * vb + pb * va;
    dY[a] = z.cs[j] * pa + z.sn[j] * pb, dY[b] = -z.sn[j] * pa + z.cs[j] * pb;
    const double t = z.t[j], q1 = 1 + t * t, dt = dc * (-4 * t / (q1 * q1)) + ds * (2 * (1 - t * t) / (q1 * q1));
    for (std::size_t r = 0; r < kNC; ++r) g.p.U[j][r] += dt * c[r];
  }
  // the stereographic map back (dY is now dX)
  const double A = 2 * q.k / z.den, d2r = z.den * z.den, dAr = -2 * q.k * q.kap / d2r, dAk = 1 / (q.k * z.den) - 2 * q.k * z.r2 / d2r;
  double sx = 0;
  for (int m = 0; m < 3; ++m) sx += dY[m] * z.e[m];
  g.kap += sx * dAk - dY[3] * 2 * z.r2 / d2r;
  for (int m = 0; m < 3; ++m) {
    const double de = A * dY[m] + 2 * z.e[m] * (sx * dAr - 2 * q.kap * dY[3] / d2r);
    for (std::size_t n = 0; n < kNX; ++n) g.p.Q[m][n] += de * x[n];
  }
}

// A minibatch's gradient taken to the parameters, once: the unit blades' (projected off each blade, over its norm),
// kappa's (to u), the conformal factors' (to their logs).
inline void finish(const Pre<double>& q, Grad& g) {
  const auto unit = [](const double* dh, const double* h, double n, int len, double* dp) {
    double s = 0;
    for (int m = 0; m < len; ++m) s += dh[m] * h[m];
    for (int m = 0; m < len; ++m) dp[m] += (dh[m] - s * h[m]) / n;
  };
  unit(g.P1h, q.P1h, q.n1, 4, g.p.P1), unit(g.P2h, q.P2h, q.n2, 4, g.p.P2), unit(g.Wh, q.Wh, q.nw, 6, g.p.W);
  g.p.u += g.kap * (kHi - kLo) * q.sg * (1 - q.sg);
  g.p.s1 += g.a1 * q.a1, g.p.s2 += g.a2 * q.a2;
}

// The frame's rows made orthonormal again (modified Gram-Schmidt, in a fixed order): the retraction after a step.
inline void retract(Params<double>& p) {
  for (int m = 0; m < 3; ++m) {
    for (int r = 0; r < m; ++r) {
      double d = 0;
      for (std::size_t n = 0; n < kNX; ++n) d += p.Q[m][n] * p.Q[r][n];
      for (std::size_t n = 0; n < kNX; ++n) p.Q[m][n] -= d * p.Q[r][n];
    }
    double s = 0;
    for (std::size_t n = 0; n < kNX; ++n) s += p.Q[m][n] * p.Q[m][n];
    const double inv = s > 0 ? 1 / std::sqrt(s) : 0.0;
    for (std::size_t n = 0; n < kNX; ++n) p.Q[m][n] *= inv;
  }
}

// The frame's orthonormality residual |Q Q' - I|^2 / 9 (0 after the retraction, to rounding).
inline double orthoResidual(const Params<double>& p) {
  double r = 0;
  for (int a = 0; a < 3; ++a)
    for (int b = 0; b < 3; ++b) {
      double d = 0;
      for (std::size_t n = 0; n < kNX; ++n) d += p.Q[a][n] * p.Q[b][n];
      r += (d - (a == b)) * (d - (a == b));
    }
  return r / 9;
}

// The start: a random orthonormal frame, a rotor near the identity, random unit blades, both gates nearly shut (the
// plain Monte Carlo: no drift, scale 1, until learning opens them), alpha 1 and kappa at the gauge's reference.
inline Params<double> start(std::uint64_t seed, std::uint64_t (*mix)(std::uint64_t)) {
  Params<double> p{};
  std::uint64_t h = seed;
  const auto u = [&] { h = mix(h); return double(h >> 11) / 9007199254740992.0 - 0.5; };
  for (auto& r : p.Q) for (double& w : r) w = u();
  retract(p);
  for (auto& r : p.U) for (double& w : r) w = 0.02 * u();
  for (double& w : p.P1) w = u();
  for (double& w : p.P2) w = u();
  for (double& w : p.W) w = u();
  p.G1[kNC - 1] = p.G2[kNC - 1] = -4;  // the condition's last is 1: each gate's bias
  p.u = -nnLog((kHi - kLo) / (kKappa0 - kLo) - 1);  // kappa = kKappa0
  return p;
}

// The dispersion band's loss of a reset with dispersion V, and its derivative.
inline double band(double V) {
  const double lo = std::max(0.0, kTauLo * kTauLo - V), hi = std::max(0.0, V - kTauHi * kTauHi);
  return lo * lo + hi * hi;
}
inline double bandSlope(double V) { return -2 * std::max(0.0, kTauLo * kTauLo - V) + 2 * std::max(0.0, V - kTauHi * kTauHi); }

// The gauge (s1 + s2) / 2 - log(kappa / kKappa0) / 2: its loss is its square.
inline double gauge(const Params<double>& p) {
  const double kap = kLo + (kHi - kLo) * ecSig(p.u);
  return (p.s1 + p.s2) / 2 - nnLog(kap / kKappa0) / 2;
}
// lambda times its loss's gradient, added to g.
inline void gaugeGrad(const Params<double>& p, double lambda, Params<double>& g) {
  const double sg = ecSig(p.u), kap = kLo + (kHi - kLo) * sg, r = gauge(p);
  g.s1 += lambda * r, g.s2 += lambda * r;
  g.u += lambda * (-r / kap) * (kHi - kLo) * sg * (1 - sg);
}

}  // namespace ecga
}  // namespace strat
