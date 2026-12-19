// US momentum, long only: the shares that gained most from 6 months ago to 1 month ago (126 to 21 sessions back: the
// last month left out, where short-term reversal works against it), the 10 highest held at equal weights, chosen again
// once a month and traded at 10:00 New York (never at the open).
//
// Tested on the store's US 5-minute bars (533 shares with $5M or more traded a day and a price of $5 or more), the
// variant (6 or 12 months, 10 or 20 shares, weekly or monthly) chosen on Oct 2024 to Dec 2025 and scored once on the
// year after (Dec 2025 to Dec 2026; 19 Dec): +48.3% a year after costs (Sharpe 0.92) against +15.6% (Sharpe 1.08) for
// every eligible share held; above all 100 random 10-share portfolios on return, above 67 of them on Sharpe. The same
// rules on UK and EU shares did not beat their markets in that year. One year, today's shares (no delisted ones): a
// lead, run on the paper account to see whether it holds.
//
// The evening's part (ofm_scan momentum): each share's score from its daily bars (the store's, refreshed for every US
// share each evening), the shares ranked. The bridge's part (bridge/momentum.hpp): the monthly change of holdings at
// 10:00.
#pragma once

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace momentum {

struct Day {
  double close = NAN;  // the session's close
  double value = NAN;  // its value traded (the close times the day's volume)
};

// A share's session from its daily bar; none without a price.
inline std::optional<Day> dayOf(double close, double volume) {
  if (!(close > 0)) return std::nullopt;
  return Day{close, close * (volume > 0 ? volume : 0.0)};
}

// The market's sessions: the days on which at least 60% of the median day's shares have a session (a holiday's or a
// partial day's few shares left out), in order.
inline std::vector<std::string> sessions(const std::map<std::string, int>& counts) {
  std::vector<int> c;
  for (const auto& [d, k] : counts) c.push_back(k);
  if (c.empty()) return {};
  std::nth_element(c.begin(), c.begin() + long(c.size() / 2), c.end());
  const double med = c[c.size() / 2];
  std::vector<std::string> out;
  for (const auto& [d, k] : counts)
    if (k >= 0.6 * med) out.push_back(d);
  return out;
}

struct Score {
  double mom = NAN;       // the close `skip` sessions back over the close `lookback` sessions back, less 1
  double close = NAN;     // the last session's close
  double medValue = NAN;  // the median value traded over the 20 sessions before the last
  bool eligible = false;  // a score, a price of `minPrice` or more and `minValue` or more traded
};

inline double median(std::vector<double> v) {
  if (v.empty()) return NAN;
  std::sort(v.begin(), v.end());
  const std::size_t n = v.size();
  return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

// The share's score at the market's last session.
inline Score score(const std::map<std::string, Day>& days, const std::vector<std::string>& sess, int lookback, int skip, double minPrice, double minValue) {
  Score s;
  const int last = int(sess.size()) - 1;
  if (last < lookback) return s;
  const auto at = [&](int i) {
    const auto it = days.find(sess[std::size_t(i)]);
    return it == days.end() ? Day{} : it->second;
  };
  s.close = at(last).close;
  const double a = at(last - lookback).close, b = at(last - skip).close;
  if (a > 0 && b > 0) s.mom = b / a - 1;
  std::vector<double> vals;
  for (int i = std::max(0, last - 20); i < last; ++i)
    if (std::isfinite(at(i).value)) vals.push_back(at(i).value);
  s.medValue = median(vals);
  s.eligible = std::isfinite(s.mom) && s.close >= minPrice && s.medValue >= minValue;
  return s;
}

// The eligible shares, highest score first (ties by ticker).
inline std::vector<std::pair<std::string, Score>> ranked(const std::map<std::string, Score>& scores) {
  std::vector<std::pair<std::string, Score>> v;
  for (const auto& [t, s] : scores)
    if (s.eligible) v.push_back({t, s});
  std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second.mom != y.second.mom ? x.second.mom > y.second.mom : x.first < y.first; });
  return v;
}

}  // namespace momentum
