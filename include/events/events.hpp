// The pooled event model: every share's behaviour learnt from its 5-minute bars, across all its markets at once.
//
// At each decision point of a session (every `step` bars), for every share and every bracket (take-profit and stop
// in the share's own daily volatility, held to the session's close at most), the model gives the probability that
// the take-profit comes first and the expected log result after the share's round trip. One learner for all shares
// and markets (what moves alike is learnt once), each market's own adjustment, and each share's own baseline, its
// weight growing with its record (n / (n + k)): a thin share borrows from the rest instead of standing on its own
// noise. Learnt walk-forward: a session's outcomes are learnt only once it has closed.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace events {

struct Bar {
  int minute;  // the bar's start, minutes after midnight (the exchange's time)
  double o, h, l, c, v;
};
using Session = std::vector<Bar>;

// A share's 5-minute bars by day, from its folder of month files ({"days": {date: [[hh:mm, high, low, close, open, volume]]}}).
inline std::map<std::string, Session> loadBars(const std::filesystem::path& dir) {
  std::map<std::string, Session> out;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    if (e.path().extension() != ".json") continue;
    nlohmann::json j;
    try {
      j = nlohmann::json::parse(std::ifstream(e.path()));
    } catch (...) {
      continue;
    }
    if (!j.contains("days") || !j["days"].is_object()) continue;
    for (const auto& [day, bars] : j["days"].items()) {
      auto& v = out[day];
      for (const auto& b : bars)
        if (b.is_array() && b.size() >= 5 && b[0].is_string() && b[1].is_number() && b[2].is_number() && b[3].is_number() && b[4].is_number()) {
          const std::string t = b[0].get<std::string>();
          v.push_back({std::stoi(t.substr(0, 2)) * 60 + std::stoi(t.substr(3, 2)), b[4].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>(),
                       b.size() > 5 && b[5].is_number() ? b[5].get<double>() : 0.0});
        }
      std::sort(v.begin(), v.end(), [](const Bar& a, const Bar& b) { return a.minute < b.minute; });
    }
  }
  return out;
}

// The brackets: take-profit and stop in the share's daily volatility, from the price bought at, and the sessions it
// may be held after the one it is bought in (0: sold at that session's close at the latest).
constexpr std::array<double, 3> kLevels{0.25, 0.5, 1.0};
constexpr std::array<std::size_t, 4> kHolds{0, 1, 2, 4};
constexpr std::size_t kBrackets = kLevels.size() * kLevels.size(), kActions = kBrackets * kHolds.size();
inline double takeOf(std::size_t a) { return kLevels[a % kBrackets / kLevels.size()]; }
inline double stopOf(std::size_t a) { return kLevels[a % kLevels.size()]; }
inline std::size_t holdOf(std::size_t a) { return kHolds[a / kBrackets]; }

// A bracket bought at the open of bar j0 of the first session and held through the sessions after it (ss: the
// share's sessions from the one bought in): its log result before costs, whether the take-profit came first (a bar
// reaching both: the stop, the cautious reading; a session opening through either: at that open), and where it was
// sold (the session's place in ss, its bar).
struct Outcome {
  double r = 0;
  bool take = false;
  std::size_t session = 0, exit = 0;
};
inline Outcome outcomeOf(const std::vector<const Session*>& ss, std::size_t j0, double sigma, std::size_t a) {
  const double e = (*ss[0])[j0].o, tk = e * std::exp(takeOf(a) * sigma), sl = e * std::exp(-stopOf(a) * sigma);
  const std::size_t last = std::min(ss.size() - 1, holdOf(a));
  for (std::size_t k = 0; k <= last; ++k) {
    const Session& s = *ss[k];
    for (std::size_t j = k == 0 ? j0 : 0; j < s.size(); ++j) {
      const Bar& b = s[j];
      if (b.o <= sl) return {std::log(b.o / e), false, k, j};  // through the stop at the bar's open
      if (b.l <= sl) return {std::log(sl / e), false, k, j};
      if (b.o >= tk) return {std::log(b.o / e), true, k, j};
      if (b.h >= tk) return {std::log(tk / e), true, k, j};
    }
  }
  return {std::log(ss[last]->back().c / e), false, last, ss[last]->size() - 1};
}

// The features at the close of bar j, each in the share's own daily volatility (so every share and market reads
// alike): the move since the open, over the last 1, 3, 6 and 12 bars, the place in the day's range so far, the
// opening gap, the time of day, the bar's volume against the share's usual at that time, the day before's move, the
// market's own move since the open (all its shares) and the share's last 5 and 20 sessions.
constexpr std::size_t kFeatures = 14;
using X = std::array<double, kFeatures>;

struct Context {  // what a share's day knows besides its bars
  double sigma = 0;      // its daily volatility, from the sessions before
  double prevClose = 0;  // the session before's close
  double prevMove = 0;   // the session before's move, in sigma
  double move5 = 0, move20 = 0;  // the last 5 and 20 sessions' moves, in sigma
  const std::vector<double>* volAt = nullptr;  // its usual volume at each bar of the day (by index), the sessions before
};

inline X features(const Session& s, std::size_t j, const Context& c, double marketMove) {
  const double sg = c.sigma, o0 = s[0].o, cl = s[j].c;
  double hi = s[0].h, lo = s[0].l;
  for (std::size_t k = 1; k <= j; ++k) hi = std::max(hi, s[k].h), lo = std::min(lo, s[k].l);
  const auto back = [&](std::size_t n) { return j >= n ? std::log(cl / s[j - n].c) / sg : std::log(cl / o0) / sg; };
  const double vu = c.volAt && j < c.volAt->size() && (*c.volAt)[j] > 0 ? (*c.volAt)[j] : 0.0;
  const auto clip = [](double x) { return std::clamp(x, -5.0, 5.0); };
  return {1.0,
          clip(std::log(cl / o0) / sg),
          clip(back(1)),
          clip(back(3)),
          clip(back(6)),
          clip(back(12)),
          hi > lo ? (cl - lo) / (hi - lo) - 0.5 : 0.0,
          c.prevClose > 0 ? clip(std::log(o0 / c.prevClose) / sg) : 0.0,
          double(j) / double(std::max<std::size_t>(1, s.size() - 1)) - 0.5,
          vu > 0 && s[j].v > 0 ? clip(std::log(s[j].v / vu)) : 0.0,
          clip(c.prevMove),
          clip(marketMove),
          clip(c.move5),
          clip(c.move20)};
}

// One learner (recursive least squares, its prior a ridge): the weights and their inverse covariance, updated a
// sample at a time; `forget` < 1 lets the oldest days fade (the recent behaviour counts most).
struct Rls {
  std::array<double, kFeatures> w{};
  std::array<double, kFeatures * kFeatures> P{};
  double forget = 1.0;
  explicit Rls(double prior = 10.0, double f = 1.0) : forget(f) {
    for (std::size_t i = 0; i < kFeatures; ++i) P[i * kFeatures + i] = prior;
  }
  double predict(const X& x) const {
    double y = 0;
    for (std::size_t i = 0; i < kFeatures; ++i) y += w[i] * x[i];
    return y;
  }
  void update(const X& x, double y) {
    std::array<double, kFeatures> Px{};
    for (std::size_t i = 0; i < kFeatures; ++i)
      for (std::size_t k = 0; k < kFeatures; ++k) Px[i] += P[i * kFeatures + k] * x[k];
    double den = forget;
    for (std::size_t i = 0; i < kFeatures; ++i) den += x[i] * Px[i];
    const double err = y - predict(x);
    for (std::size_t i = 0; i < kFeatures; ++i) w[i] += Px[i] / den * err;
    for (std::size_t i = 0; i < kFeatures; ++i)
      for (std::size_t k = 0; k < kFeatures; ++k) P[i * kFeatures + k] = (P[i * kFeatures + k] - Px[i] * Px[k] / den) / forget;
  }
};

// One network for every share and market (a multilayer perceptron, two hidden layers of tanh): the features and the
// market (one input each) in, every bracket's expected result (in sigma) and its take-profit's chance (a logit) out.
// It learns what the linear learner cannot: how the features act together (a fall that matters only after a gap, or
// late in the day).
//
// Its work is two fused kernels over a batch of rows, each row's whole pass in one go (no layer written out for the
// next kernel to read back): `forward` (the three layers) and `train` (the three layers, the loss's gradient at the
// outputs and the way back, each chunk of rows summing its own gradient, the chunks then added). A back end runs the
// chunks (strat::Backend::parallelFor: every CPU thread natively); the same two kernels are what a GPU back end
// (WebGPU) implements, a workgroup per chunk. Weights in float; Adam on each mini-batch's mean gradient.
struct Mlp {
  std::size_t nIn = 0, nH = 0, nOut = 0;
  std::vector<float> w, m, v;  // the weights (W1 b1 W2 b2 W3 b3), Adam's moments
  float lr = 1e-3f, decay = 0.0f;  // the step, and each weight's pull toward 0 (L2: the smaller weights generalise)
  std::size_t t = 0;
  Mlp(std::size_t in, std::size_t h, std::size_t out, unsigned seed = 1) : nIn(in), nH(h), nOut(out) {
    w.resize(nH * nIn + nH + nH * nH + nH + nOut * nH + nOut), m.assign(w.size(), 0.0f), v.assign(w.size(), 0.0f);
    std::uint64_t z = seed * 0x9E3779B97F4A7C15ull + 1;
    const auto rnd = [&] {  // a uniform in [-1, 1) (splitmix64)
      z += 0x9E3779B97F4A7C15ull;
      std::uint64_t x = z;
      x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull, x = (x ^ (x >> 27)) * 0x94D049BB133111EBull, x ^= x >> 31;
      return float(double(x >> 11) / double(1ull << 52) - 1.0);
    };
    std::size_t o = 0;
    for (std::size_t k = 0; k < nH * nIn; ++k) w[o++] = rnd() * std::sqrt(3.0f / float(nIn));
    o += nH;
    for (std::size_t k = 0; k < nH * nH; ++k) w[o++] = rnd() * std::sqrt(3.0f / float(nH));
    o += nH;
    for (std::size_t k = 0; k < nOut * nH; ++k) w[o++] = rnd() * std::sqrt(3.0f / float(nH)) * 0.1f;
  }
  // one row through the layers (h1, h2: its hidden activations; y: its outputs)
  void row(const float* x, float* h1, float* h2, float* y) const {
    const float *W1 = w.data(), *b1 = W1 + nH * nIn, *W2 = b1 + nH, *b2 = W2 + nH * nH, *W3 = b2 + nH, *b3 = W3 + nOut * nH;
    for (std::size_t i = 0; i < nH; ++i) {
      float s = b1[i];
      for (std::size_t k = 0; k < nIn; ++k) s += W1[i * nIn + k] * x[k];
      h1[i] = std::tanh(s);
    }
    for (std::size_t i = 0; i < nH; ++i) {
      float s = b2[i];
      for (std::size_t k = 0; k < nH; ++k) s += W2[i * nH + k] * h1[k];
      h2[i] = std::tanh(s);
    }
    for (std::size_t i = 0; i < nOut; ++i) {
      float s = b3[i];
      for (std::size_t k = 0; k < nH; ++k) s += W3[i * nH + k] * h2[k];
      y[i] = s;
    }
  }
  // the forward kernel: n rows of in (n x nIn) into Y (n x nOut)
  template <class Par>
  void forward(const float* in, std::size_t n, float* Y, const Par& par) const {
    par(n, [&](std::size_t a, std::size_t b) {
      std::vector<float> h1(nH), h2(nH);
      for (std::size_t r = a; r < b; ++r) row(in + r * nIn, h1.data(), h2.data(), Y + r * nOut);
    });
  }
  // the training kernel and step: n rows, lossGrad(r, y, dy) the loss's gradient at row r's outputs (0: masked);
  // the rows' mean gradient, one Adam step
  template <class Par, class LossGrad>
  void train(const float* in, std::size_t n, const LossGrad& lossGrad, const Par& par, std::size_t chunks) {
    if (!n) return;
    std::vector<std::vector<float>> parts(chunks);
    const std::size_t per = (n + chunks - 1) / chunks;
    par(chunks, [&](std::size_t c0, std::size_t c1) {
      std::vector<float> h1(nH), h2(nH), y(nOut), dy(nOut), d1(nH), d2(nH);
      for (std::size_t c = c0; c < c1; ++c) {
        auto& g = parts[c];
        g.assign(w.size(), 0.0f);
        float *G1 = g.data(), *gb1 = G1 + nH * nIn, *G2 = gb1 + nH, *gb2 = G2 + nH * nH, *G3 = gb2 + nH, *gb3 = G3 + nOut * nH;
        const float *W2 = w.data() + nH * nIn + nH, *W3 = W2 + nH * nH + nH;
        for (std::size_t r = c * per; r < std::min(n, (c + 1) * per); ++r) {
          const float* x = in + r * nIn;
          row(x, h1.data(), h2.data(), y.data());
          lossGrad(r, y.data(), dy.data());
          std::fill(d2.begin(), d2.end(), 0.0f), std::fill(d1.begin(), d1.end(), 0.0f);
          for (std::size_t i = 0; i < nOut; ++i) {
            if (dy[i] == 0) continue;
            gb3[i] += dy[i];
            for (std::size_t k = 0; k < nH; ++k) G3[i * nH + k] += dy[i] * h2[k], d2[k] += dy[i] * W3[i * nH + k];
          }
          for (std::size_t i = 0; i < nH; ++i) {
            const float di = d2[i] * (1 - h2[i] * h2[i]);
            gb2[i] += di;
            for (std::size_t k = 0; k < nH; ++k) G2[i * nH + k] += di * h1[k], d1[k] += di * W2[i * nH + k];
          }
          for (std::size_t i = 0; i < nH; ++i) {
            const float di = d1[i] * (1 - h1[i] * h1[i]);
            gb1[i] += di;
            for (std::size_t k = 0; k < nIn; ++k) G1[i * nIn + k] += di * x[k];
          }
        }
      }
    });
    ++t;
    const float b1c = 1 - std::pow(0.9f, float(t)), b2c = 1 - std::pow(0.999f, float(t)), inv = 1.0f / float(n);
    for (std::size_t k = 0; k < w.size(); ++k) {
      float g = 0;
      for (const auto& p : parts)
        if (!p.empty()) g += p[k];
      g = g * inv + decay * w[k];
      m[k] = 0.9f * m[k] + 0.1f * g, v[k] = 0.999f * v[k] + 0.001f * g * g;
      w[k] -= lr * (m[k] / b1c) / (std::sqrt(v[k] / b2c) + 1e-8f);
    }
  }
};

// A share's own baseline: the mean of what the pooled learner missed on its samples, trusted at n / (n + k).
struct Baseline {
  double sum = 0, n = 0;
  double value(double k) const { return n > 0 ? sum / (n + k) : 0.0; }
  void add(double resid) { sum += resid, n += 1; }
};

}  // namespace events
