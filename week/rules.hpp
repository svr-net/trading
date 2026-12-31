// The week's rules, once: whatever asks them (week/replay.cpp now) asks the same functions, so what was tested is what would
// trade. Shares only; a check every five minutes; bought in the week's first session, held five sessions at most, everything
// sold at the close of the week's last session. Nothing here reads a file, a clock or a price of its own.
#pragma once

#include <algorithm>
#include <cmath>
#include <numeric>
#include <string>
#include <vector>

namespace week {

// ---- a market and what an order costs there
struct Market {
  std::string name;
  int opens, closes;  // minutes of the day
  double turnover;    // what a share must trade a day
  double fee, least, tax, spread;
};

// Both sides of a trade, as a part of its value.
inline double roundTrip(const Market& m) { return 2 * std::max(m.fee, m.least) + m.tax + m.spread; }

// ---- which shares: last year's winners that fell this week
struct Look {
  double year = 0, week = 0, vol = 0, turnover = 0;
  bool operator==(const Look&) const = default;
};

inline bool tradeable(const Look& k, const Market& m) { return k.turnover > m.turnover && k.vol > 0.004; }

// The places of `n` things in the order `before` puts them, those it does not tell apart as they came.
template <class F>
std::vector<int> ordered(std::size_t n, F before) {
  std::vector<int> r(n);
  std::iota(r.begin(), r.end(), 0);
  std::stable_sort(r.begin(), r.end(), before);
  return r;
}

// Each value's place among all of them, from 0 for the least to 1 for the most.
inline std::vector<double> placed(const std::vector<double>& xs) {
  const auto order = ordered(xs.size(), [&](int a, int b) { return xs[a] < xs[b]; });
  std::vector<double> r(xs.size());
  for (std::size_t i = 0; i < order.size(); ++i) r[order[i]] = static_cast<double>(i) / std::max(1.0, static_cast<double>(xs.size()) - 1);
  return r;
}

inline std::vector<double> scores(const std::vector<Look>& looks) {
  std::vector<double> year, last;
  for (const Look& k : looks) year.push_back(k.year), last.push_back(k.week);
  year = placed(year), last = placed(last);
  for (std::size_t i = 0; i < year.size(); ++i) year[i] -= last[i];
  return year;
}

// The best of them, at most `places`.
inline std::vector<int> best(const std::vector<double>& score, std::size_t places) {
  auto order = ordered(score.size(), [&](int a, int b) { return score[a] > score[b]; });
  if (order.size() > places) order.resize(places);
  return order;
}

// ---- a check of a share, every five minutes
struct Check {
  bool firstSession, lastSession;
  int sinceOpen, toClose, sessions;
  double move, vol;
};

enum class Act { Wait, Buy, Hold, LastClose, FiveSessions, Stop };

inline std::string why(Act a) {
  switch (a) {
    case Act::LastClose: return "the week's last close";
    case Act::FiveSessions: return "held five sessions";
    case Act::Stop: return "the stop";
    case Act::Wait: case Act::Buy: case Act::Hold: break;
  }
  return "";
}

// Not held: bought in the week's first session once its opening has settled, and not in its last half hour.
inline Act enter(const Check& c) { return c.firstSession && !c.lastSession && c.sinceOpen >= 5 && c.toClose >= 30 ? Act::Buy : Act::Wait; }

// Held: the week's end comes before everything else. `stop` in usual days' moves (0: none).
inline Act leave(const Check& c, double stop) {
  if (c.lastSession && c.toClose <= 5) return Act::LastClose;
  if (c.sessions > 5 || (c.sessions == 5 && c.toClose <= 5)) return Act::FiveSessions;
  if (stop > 0 && c.move < -stop * c.vol) return Act::Stop;
  return Act::Hold;
}

// ---- may the rule have money in a market
// Its weeks there: what a trade made after its costs, and what it made after them over shares that swing as much, bought
// and sold at the same moments. The first can come from a rising market; only the second is the rule's own.
struct Record {
  int weeks = 0;
  double made = 0, madeT = 0, own = 0, ownT = 0;
};

inline double mean(const std::vector<double>& xs) { return std::accumulate(xs.begin(), xs.end(), 0.0) / std::max(1.0, static_cast<double>(xs.size())); }

// How far the mean stands from nothing, in its own errors.
inline double tOf(const std::vector<double>& xs) {
  const double m = mean(xs);
  double v = 0;
  for (double x : xs) v += (x - m) * (x - m);
  v /= std::max(1.0, static_cast<double>(xs.size()));
  return v <= 0 ? 0 : m / std::sqrt(v) * std::sqrt(static_cast<double>(xs.size()));
}

inline Record record(const std::vector<double>& made, const std::vector<double>& own) {
  return {static_cast<int>(made.size()), mean(made), tOf(made), mean(own), tOf(own)};
}

// "" when it may, else why not. `seen`: the weeks the rule was made on; `unseen`: those kept aside, looked at once.
inline std::string refused(const Record& seen, const Record& unseen) {
  if (seen.weeks < 104) return "under two years of weeks to judge it on";
  if (seen.own <= 0) return "its picks do not earn their costs";
  if (seen.ownT < 2) return "what its picks add is small enough to be luck";
  if (unseen.weeks < 20) return "no weeks kept aside to judge it on";
  if (unseen.made <= 0 || unseen.own <= 0) return "it lost in the weeks kept aside";
  return "";
}

}  // namespace week
