// The near-close buys: what the shares that rose by the week's last close had in common when they were bought just before
// a close. Every share-day of every market is a trade (bought at the close, sold at the week's last close, at most 4
// sessions on); boosted trees learn its gain, in the share's own volatility, from the traits known at that minute. Near
// the close the bridge adds the day's prices to what the evening's scan wrote of each share (Past), forecasts each with
// the scan's model and buys the best that pays its costs. The scan (scan/neartest.hpp) and the bridge (bridge/near.hpp)
// share every step from here: the traits, the forecast, the pick and the limits.
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace near {

struct Bar {
  int day;  // days since 1970-01-01
  double open, high, low, close, volume;
};
inline int weekOf(int day) { return (day + 3) / 7; }  // Monday to Sunday

// When a market's near-close buys go in (its own time, minutes after midnight): at `buy`, for `last` minutes. IBKR's
// delayed prices are kDelay minutes old, so the forecast reads the price of kDelay minutes before.
struct Times {
  int buy, last;
};
inline constexpr int kDelay = 20;
inline const std::map<std::string, Times>& times() {
  static const std::map<std::string, Times> t{{"US", {15 * 60 + 50, 10}}, {"EU", {17 * 60 + 20, 10}}, {"UK", {16 * 60 + 20, 10}}, {"APAC", {15 * 60 + 50, 10}}};
  return t;
}
inline constexpr int kSlots = 4;  // the most held at once: one buy a day, Monday to Thursday

// --- the traits ------------------------------------------------------------------------------------------------------
inline constexpr int kTraits = 16;
inline constexpr int kPast = 200;  // the sessions before today they read
using Traits = std::array<float, kTraits>;

// A share's sessions before today, summed up as its traits read them.
struct Past {
  double close1, close5, close20, close60;  // its closes 1, 5, 20 and 60 sessions ago
  double high, sum;                         // its highest close of the last 59 sessions, the sum of the last 199
  double squares, nights;                   // its last 19 sessions' squared moves, and their moves from close to open
  double crowd, value;                      // yesterday's volume over the last 20 sessions' average; what it trades a session
  nlohmann::ordered_json json() const { return {close1, close5, close20, close60, high, sum, squares, nights, crowd, value}; }
  static Past from(const nlohmann::ordered_json& j) {
    const auto x = j.get<std::array<double, 10>>();
    return {x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], x[8], x[9]};
  }
};
// `next`: the bar after the share's last session, kPast sessions before it at least. None: a jump over 40% in the last 20.
inline std::optional<Past> pastOf(const Bar* next) {
  Past p{next[-1].close, next[-5].close, next[-20].close, next[-60].close, 0, 0, 0, 0, 0, 0};
  double volume = 0;
  for (int k = 1; k <= 20; ++k) volume += next[-k].volume / 20, p.value += next[-k].volume * next[-k].close / 20;
  for (int k = 1; k < 20; ++k) {
    const double r = std::log(next[-k].close / next[-k - 1].close);
    if (std::fabs(r) > 0.4) return std::nullopt;
    p.squares += r * r, p.nights += std::log(next[-k].open / next[-k - 1].close);
  }
  for (int k = 1; k < 60; ++k) p.high = std::max(p.high, next[-k].close);
  for (int k = 1; k < kPast; ++k) p.sum += next[-k].close;
  p.crowd = next[-1].volume / (volume + 1);
  return p;
}

struct Seen {
  Traits f;
  double vol;  // a session's volatility: the last 20, today's move so far included
};
// A share's traits now: its past and the session so far (now.close the price now). `market`, `market5`: the market's
// median move today and over the 5 sessions before. None: a jump over 40%, hardly any volatility or too much.
inline std::optional<Seen> see(const Past& p, const Bar& now, double market, double market5) {
  const double c = now.close, today = std::log(c / p.close1), s = std::sqrt((p.squares + today * today) / 20);
  if (!(std::fabs(today) <= 0.4 && s > 0.003 && s < 0.08)) return std::nullopt;
  const auto move = [&](double from, double sessions) { return float(std::log(c / from) / s / std::sqrt(sessions)); };
  return Seen{{move(p.close1, 1), move(p.close5, 5), move(p.close20, 20), move(p.close60, 60),  // its moves
               float(std::log(c / std::max(c, p.high)) / s),                                    // how far below its 60-day high
               float(s), float((today - market) / s), float(market), float(p.crowd),
               float(std::log(c * kPast / (c + p.sum)) / s),  // from its 200-day average
               float(std::log(now.open / p.close1) / s),      // the opening gap
               float(now.high > now.low ? (c - now.low) / (now.high - now.low) : 0.5), float(std::log(c / now.open) / s), float(market5),
               float((now.day + 3) % 7), float((p.nights + std::log(now.open / p.close1)) / s)},
              s};
}
inline double median(std::vector<double> x) {
  if (x.empty()) return 0;
  std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end());
  return x[x.size() / 2];
}

// --- the learner -----------------------------------------------------------------------------------------------------
// Gradient-boosted trees on binned traits: one fused pass a level fills every node's histograms of every trait.
class Model {
 public:
  float operator()(const Traits& f) const {
    const auto b = binned(f);
    float v = base_;
    for (const auto& t : trees_) {
      std::size_t k = 0;
      while (t[k].trait >= 0) k = std::size_t(t[k].left + (b[std::size_t(t[k].trait)] > t[k].bin));
      v += t[k].value;
    }
    return v;
  }

  void fit(const std::vector<const Traits*>& x, std::vector<float> y) {
    constexpr double kRate = 0.06, kPrior = 200;
    const std::size_t n = x.size();
    trees_.clear();
    std::vector<float> s;
    for (std::size_t k = 0; k < kTraits; ++k) {
      s.clear();
      for (std::size_t i = 0; i < n; i += 1 + n / 60000) s.push_back((*x[i])[k]);
      std::sort(s.begin(), s.end());
      for (std::size_t j = 1; j < kBins; ++j) cuts_[k][j - 1] = s[j * s.size() / kBins];
    }
    std::vector<Binned> bins(n);
    double sum = 0;
    for (std::size_t i = 0; i < n; ++i) bins[i] = binned(*x[i]), sum += y[i];
    base_ = float(sum / double(n));
    for (float& v : y) v -= base_;
    const double least = std::max(300.0, double(n) / 200);  // the trades a leaf rests on
    using Histogram = std::array<std::array<std::array<double, 2>, kBins>, kTraits>;
    std::vector<std::size_t> node(n);
    std::vector<Histogram> h;
    for (std::size_t t = 0; t < kTrees; ++t) {
      std::vector<Node> tree(1);
      std::fill(node.begin(), node.end(), 0);
      std::size_t first = 0, end = 1;
      for (int depth = 0; depth <= kDepth && first < end; ++depth) {
        h.assign(end - first, Histogram{});
        for (std::size_t i = t % 2; i < n; i += 2)  // every other trade, in turn
          if (node[i] >= first)
            for (std::size_t k = 0; k < kTraits; ++k) h[node[i] - first][k][bins[i][k]][0] += y[i], h[node[i] - first][k][bins[i][k]][1] += 1;
        for (std::size_t q = first; q < end; ++q) split(h[q - first], depth == kDepth, least, kRate, kPrior, tree, q);
        for (std::size_t i = 0; i < n; ++i)
          if (const Node& at = tree[node[i]]; node[i] >= first && at.trait >= 0) node[i] = std::size_t(at.left + (bins[i][std::size_t(at.trait)] > at.bin));
        first = end, end = tree.size();
      }
      for (std::size_t i = 0; i < n; ++i) y[i] -= tree[node[i]].value;
      trees_.push_back(std::move(tree));
    }
  }

  nlohmann::ordered_json json() const {
    auto trees = nlohmann::ordered_json::array();
    for (const auto& t : trees_) {
      auto nodes = nlohmann::ordered_json::array();
      for (const auto& k : t) nodes.push_back({k.trait, k.bin, k.left, k.value});
      trees.push_back(std::move(nodes));
    }
    return {{"base", base_}, {"cuts", cuts_}, {"trees", std::move(trees)}};
  }
  // Throws when it is not a model this code learnt (its traits, its bins, a child outside its tree).
  static Model from(const nlohmann::ordered_json& j) {
    Model m;
    m.base_ = j.at("base").get<float>();
    const auto cuts = j.at("cuts").get<std::vector<std::vector<float>>>();
    if (cuts.size() != kTraits) throw std::runtime_error("near-close model: other traits");
    for (std::size_t k = 0; k < kTraits; ++k) {
      if (cuts[k].size() != kBins - 1) throw std::runtime_error("near-close model: other bins");
      std::copy(cuts[k].begin(), cuts[k].end(), m.cuts_[k].begin());
    }
    for (const auto& t : j.at("trees")) {
      std::vector<Node> tree;
      for (const auto& k : t) tree.push_back({k.at(0).get<int>(), k.at(1).get<int>(), k.at(2).get<int>(), k.at(3).get<float>()});
      for (std::size_t k = 0; k < tree.size(); ++k)
        if (tree[k].trait >= kTraits || (tree[k].trait >= 0 && (tree[k].left <= int(k) || std::size_t(tree[k].left) + 1 >= tree.size()))) throw std::runtime_error("near-close model: a broken tree");
      if (tree.empty()) throw std::runtime_error("near-close model: an empty tree");
      m.trees_.push_back(std::move(tree));
    }
    return m;
  }

 private:
  static constexpr std::size_t kBins = 32, kTrees = 120;
  static constexpr int kDepth = 3;
  using Binned = std::array<std::uint8_t, kTraits>;
  struct Node {
    int trait = -1, bin = 0, left = 0;  // trait -1: a leaf; else its children left, left + 1 (over the bin: the second)
    float value = 0;
  };
  std::array<std::array<float, kBins - 1>, kTraits> cuts_{};
  std::vector<std::vector<Node>> trees_;
  float base_ = 0;

  Binned binned(const Traits& f) const {
    Binned b;
    for (std::size_t k = 0; k < kTraits; ++k) b[k] = std::uint8_t(std::upper_bound(cuts_[k].begin(), cuts_[k].end(), f[k]) - cuts_[k].begin());
    return b;
  }
  // A node's value from its histograms and, unless it is a leaf, the split that explains the most (its two children added).
  template <class Histogram>
  static void split(const Histogram& of, bool leaf, double least, double rate, double prior, std::vector<Node>& tree, std::size_t q) {
    double total = 0, count = 0, best = 1e-9;
    for (const auto& b : of[0]) total += b[0], count += b[1];
    tree[q].value = float(rate * total / (count + prior));
    if (leaf) return;
    for (std::size_t k = 0; k < kTraits; ++k) {
      double a = 0, c = 0;
      for (std::size_t b = 0; b + 1 < kBins; ++b) {
        a += of[k][b][0], c += of[k][b][1];
        if (c < least || count - c < least) continue;
        const double gain = a * a / (c + prior) + (total - a) * (total - a) / (count - c + prior) - total * total / (count + prior);
        if (gain > best) best = gain, tree[q].trait = int(k), tree[q].bin = int(b);
      }
    }
    if (tree[q].trait >= 0) tree[q].left = int(tree.size()), tree.resize(tree.size() + 2);
  }
};

// Several models, each taught on other weeks, their forecasts averaged: one alone picks by the chance of its weeks.
struct Models {
  std::vector<Model> each;
  double operator()(const Traits& f) const {
    double v = 0;
    for (const auto& m : each) v += m(f);
    return each.empty() ? 0 : v / double(each.size());
  }
  nlohmann::ordered_json json() const {
    auto j = nlohmann::ordered_json::array();
    for (const auto& m : each) j.push_back(m.json());
    return j;
  }
  static Models from(const nlohmann::ordered_json& j) {
    Models m;
    for (const auto& x : j) m.each.push_back(Model::from(x));
    return m;
  }
};

// --- the pick --------------------------------------------------------------------------------------------------------
struct Offer {
  const Past* past;
  Bar now;      // the session so far, its close the price now (0: no price)
  double cost;  // its round trip, a part of the order's value
};
struct Pick {
  std::size_t offer;
  double gain, vol;  // its gain by the week's last close forecast after its costs; its volatility
};
// The market's shares on their prices now, best forecast first; only those forecast to pay their costs.
inline std::vector<Pick> rank(const Models& models, const std::vector<Offer>& offers, double market5) {
  const auto priced = [](const Offer& o) { return o.now.close > 0 && o.now.open > 0; };
  std::vector<double> moved;
  for (const auto& o : offers)
    if (priced(o)) moved.push_back(std::log(o.now.close / o.past->close1));
  const double market = median(std::move(moved));
  std::vector<Pick> out;
  for (std::size_t k = 0; k < offers.size(); ++k) {
    if (!priced(offers[k])) continue;
    if (const auto seen = see(*offers[k].past, offers[k].now, market, market5))
      if (const double gain = models(seen->f) * seen->vol - offers[k].cost; gain > 0) out.push_back({k, gain, seen->vol});
  }
  std::sort(out.begin(), out.end(), [](const Pick& a, const Pick& b) { return a.gain > b.gain; });
  return out;
}

// The part of a position's money that buys a share: all of it up to this volatility a session, less for a wilder one, so
// that a bad trade costs about the same in any share.
inline constexpr double kFullVol = 0.04;
inline double partOf(double vol) { return std::min(1.0, kFullVol / vol); }

// --- the limits ------------------------------------------------------------------------------------------------------
// A trade's limits, in its share's volatility at the buy: a stop under the price paid that follows the highest price of
// the sessions finished since (trail) or stays, and a take-profit (0: none).
struct Limits {
  double stop, take;
  bool trail;
  double stopAt(double paid, double top, double vol) const { return (trail ? std::max(paid, top) : paid) * std::exp(-stop * vol); }
  double takeAt(double paid, double vol) const { return take > 0 ? paid * std::exp(take * vol) : 0; }
};
inline constexpr std::array<Limits, 12> kLimits{{{1, 0, false}, {1.5, 0, false}, {2, 0, false}, {3, 0, false}, {1, 0, true}, {1.5, 0, true}, {2, 0, true}, {3, 0, true}, {1.5, 3, false}, {2, 3, false}, {3, 3, false}, {3, 5, false}}};

struct Held {
  double made;   // the sale over the price paid, less 1
  int sessions;  // after the buy's, the sale's included
};
// A trade bought at `paid`, its sessions after the buy bars[0 .. n-1], sold at the last one's close: a limit crossed in a
// session sells at it, or at the open past it; both in one session: the stop.
inline Held heldTo(const Bar* bars, int n, double paid, double vol, const Limits& l) {
  double top = paid;
  const double take = l.take > 0 ? l.takeAt(paid, vol) : std::numeric_limits<double>::infinity();
  for (int k = 0; k < n; ++k) {
    const Bar& b = bars[k];
    const double stop = l.stopAt(paid, top, vol);
    if (b.open <= stop || b.open >= take) return {b.open / paid - 1, k + 1};
    if (b.low <= stop) return {stop / paid - 1, k + 1};
    if (b.high >= take) return {take / paid - 1, k + 1};
    top = std::max(top, b.high);
  }
  return {bars[n - 1].close / paid - 1, n};
}

// --- the evening's book (orders/<MARKET>-near.json) -------------------------------------------------------------------
struct Listed {
  std::string ticker;
  Past past;
  double cost;
};
struct Book {
  std::string asOf;      // the session it was made after
  double market5 = 0;    // the market's median move over its last 5 sessions
  Limits limits = kLimits[1];
  int slots = kSlots;    // the positions the market's money is spread over, as its test paid the most
  Models models;
  std::vector<Listed> shares;
  // its test's trades, summed up (neartest.hpp); `after`: what one made after its costs; `under`: the index fund whose
  // average it buys under alone, and whether it is `now` (none: it buys any day)
  nlohmann::ordered_json test;
  bool open() const { return !test.contains("under") || test.at("under").at("now").get<bool>(); }

  nlohmann::ordered_json json() const {
    auto list = nlohmann::ordered_json::array();
    for (const auto& s : shares) list.push_back({{"ticker", s.ticker}, {"past", s.past.json()}, {"cost", s.cost}});
    return {{"asOf", asOf}, {"market5", market5}, {"stop", limits.stop}, {"take", limits.take}, {"trail", limits.trail}, {"slots", slots}, {"test", test}, {"shares", std::move(list)}, {"models", models.json()}};
  }
  static Book from(const nlohmann::ordered_json& j) {
    Book b{j.at("asOf"), j.at("market5"), {j.at("stop"), j.at("take"), j.at("trail")}, j.value("slots", kSlots), Models::from(j.at("models")), {}, j.at("test")};
    for (const auto& s : j.at("shares")) b.shares.push_back({s.at("ticker"), Past::from(s.at("past")), s.at("cost")});
    return b;
  }
};

}  // namespace near
