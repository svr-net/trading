// A share's buy limit through the session, learnt from its own 5-minute bars: at a time of day, for each dip under
// the price then, how often the rest of the session came down to it and what the trade made once bought there (held
// to the close of its last session, after its round trip's costs), the recent sessions weighing most. The bridge's
// 5-minute checks place the buy at the dip that pays most now (none when none pays): the limit follows the time left
// and the share's own behaviour, from a deep dip early in the day to the price itself when buying now pays most.
#pragma once

#include "scan/opening.hpp"

#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace dips {

// The dips tried, in the share's own typical move over the rest of the session (its 5-minute moves' squares summed
// from then to the close): 0 is buying at the price then.
inline const std::vector<double>& grid() {
  static const std::vector<double> g{0, 0.25, 0.5, 0.75, 1.0, 1.5, 2.0};
  return g;
}

// Learnt from the last `sessions` full sessions before `before` (with the `hold` - 1 sessions after each, for the
// close the trade is held to), a session `halfLife` sessions old weighing half the last's; every `every`th bar a row.
// Each row: its minute, the typical move left, and each dip's score (its mean after costs less its error: a buy that
// did not fill makes nothing). Empty when the bars are too few.
inline nlohmann::ordered_json table(const opening::Days& days, const std::string& before, std::size_t sessions, int hold, double cost, double halfLife, int every = 3) {
  using J = nlohmann::ordered_json;
  hold = std::max(1, hold);
  std::vector<const std::vector<opening::Bar>*> list;  // oldest first
  std::size_t most = 0;
  for (auto it = days.lower_bound(before); it != days.begin() && list.size() < sessions + std::size_t(hold) - 1;) {
    --it;
    if (it->second.empty()) continue;
    most = std::max(most, it->second.size());
    list.insert(list.begin(), &it->second);
  }
  J out = J::object();
  if (list.size() < std::size_t(hold) + 10 || most == 0) return out;
  const std::size_t starts = list.size() - std::size_t(hold) + 1;  // the sessions a trade can start in
  // the typical move left at each minute: the mean of the squares of the 5-minute moves from then to the close
  std::map<int, std::pair<double, double>> left;  // minute -> sum of the moves left squared, sessions
  for (std::size_t s = 0; s < starts; ++s) {
    const auto& b = *list[s];
    if (b.size() < 0.9 * double(most)) continue;
    double acc = 0;
    for (std::size_t k = b.size(); k-- > 1;) {  // the moves after bar k - 1: bar k's and all after it
      if (b[k].c > 0 && b[k - 1].c > 0) acc += std::pow(std::log(b[k].c / b[k - 1].c), 2);
      left[b[k - 1].minute].first += acc, left[b[k - 1].minute].second += 1;
    }
  }
  const auto& g = grid();
  struct Acc { double w = 0, w2 = 0, m = 0, m2 = 0; };
  std::map<int, std::vector<Acc>> acc;
  for (std::size_t s = 0; s < starts; ++s) {
    const auto& b = *list[s];
    if (b.size() < 0.9 * double(most)) continue;
    const double end = list[s + std::size_t(hold) - 1]->back().c;
    if (!(end > 0)) continue;
    const double w = std::pow(0.5, double(starts - 1 - s) / halfLife);
    std::vector<double> lowAfter(b.size() + 1, INFINITY);  // the lowest low after each bar
    for (std::size_t k = b.size(); k-- > 0;) lowAfter[k] = std::min(lowAfter[k + 1], b[k].l);
    for (std::size_t k = 0; k + 1 < b.size(); k += std::size_t(std::max(1, every))) {
      const auto l = left.find(b[k].minute);
      if (l == left.end() || l->second.second < 10 || !(b[k].c > 0)) continue;
      const double rest = std::sqrt(l->second.first / l->second.second);
      auto& a = acc[b[k].minute];
      a.resize(g.size());
      for (std::size_t j = 0; j < g.size(); ++j) {
        const double at = b[k].c * (1 - g[j] * rest);
        const bool filled = j == 0 || lowAfter[k + 1] <= at;
        const double r = filled ? std::log(end / at) - cost : 0.0;
        a[j].w += w, a[j].w2 += w * w, a[j].m += w * r, a[j].m2 += w * r * r;
      }
    }
  }
  J minute = J::array(), rest = J::array(), score = J::array();
  for (const auto& [mi, a] : acc) {
    if (a.empty() || a[0].w <= 0) continue;
    const auto l = left.at(mi);
    J row = J::array();
    for (const auto& x : a) {
      const double m = x.m / x.w, v = std::max(0.0, x.m2 / x.w - m * m), nEff = x.w2 > 0 ? x.w * x.w / x.w2 : 0.0;
      row.push_back(nEff > 1 ? m - std::sqrt(v / nEff) : -1.0);
    }
    minute.push_back(mi), rest.push_back(std::sqrt(l.first / l.second)), score.push_back(row);
  }
  if (minute.empty()) return out;
  out["minute"] = minute, out["rest"] = rest, out["score"] = score;
  return out;
}

// The buy now for a share whose price is `price` at `minute` (the market's time): the dip under it (a fraction) and
// its score; a score of 0 or under: no dip pays now. No table, or no row by then: {0, NaN} (the caller keeps its own).
inline std::pair<double, double> choose(const nlohmann::ordered_json& t, int minute) {
  if (!t.is_object() || !t.contains("minute") || !t["minute"].is_array() || t["minute"].empty()) return {0.0, NAN};
  std::size_t r = 0;
  bool found = false;
  for (std::size_t i = 0; i < t["minute"].size(); ++i)
    if (t["minute"][i].get<int>() <= minute) r = i, found = true;
  if (!found) return {0.0, NAN};
  const auto& row = t["score"][r];
  std::size_t best = 0;
  for (std::size_t j = 1; j < row.size(); ++j)
    if (row[j].get<double>() > row[best].get<double>()) best = j;
  return {grid()[best] * t["rest"][r].get<double>(), row[best].get<double>()};
}

}  // namespace dips
