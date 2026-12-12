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
// opening gap, the time of day, the bar's volume against the share's usual at that time, the day before's move and
// the market's own move since the open (all its shares).
constexpr std::size_t kFeatures = 12;
using X = std::array<double, kFeatures>;

struct Context {  // what a share's day knows besides its bars
  double sigma = 0;      // its daily volatility, from the sessions before
  double prevClose = 0;  // the session before's close
  double prevMove = 0;   // the session before's move, in sigma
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
          clip(marketMove)};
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

// A share's own baseline: the mean of what the pooled learner missed on its samples, trusted at n / (n + k).
struct Baseline {
  double sum = 0, n = 0;
  double value(double k) const { return n > 0 ? sum / (n + k) : 0.0; }
  void add(double resid) { sum += resid, n += 1; }
};

}  // namespace events
