// The US last half-hour (15:30 to the close), long and short: each share's own last half-hour over its last 40
// sessions (the same half-hour's return carries on: Heston, Korajczyk and Sadka, J. Finance 2010) ranked with how far
// it has moved today from its open to 15:30 (the move turns back by the close: end-of-day reversal), the two ranks
// averaged; the N highest bought and the N lowest sold short at 15:30, all of it out in the closing auction.
//
// Tested on the store's US 5-minute bars (562 shares, Aug 2023 to Dec 2026; 19 Dec), the variant chosen on the bars to
// June 2025 and scored once on the 18 months after: before costs +16% a year (Sharpe 2.7); after IBKR's commission
// (at least $0.35 an order), the exchange's fees, half the spread in and the closing auction out, 5 shares a side and
// $25,000 a side: +9.8% a year (Sharpe 1.1). Over the months it was chosen on it lost money after costs, and with a
// sale at market in place of the closing auction it made about nothing: an edge that depends on its costs.
//
// The evening's part (ofm_scan late): each share's last half-hour, the mean over the market's last `lookback` sessions,
// from its own 5-minute bars. The bridge's part (bridge/late.hpp): today's move from the open at 15:30, the ranks, the
// orders and the closing auction.
#pragma once

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "scan/opening.hpp"

namespace late {

constexpr int kOpen = 9 * 60 + 30;   // the first bar's start (09:30)
constexpr int kAt = 15 * 60 + 25;    // the bar that closes at 15:30
constexpr int kLast = 15 * 60 + 55;  // the bar that closes at the close (16:00)
constexpr int kBars = (kLast - kOpen) / 5 + 1;  // a whole session: 78 bars

// The session's last half-hour (16:00's close over 15:30's), only from a whole session (every 5-minute bar there).
inline std::optional<double> lastHalfHour(const std::vector<opening::Bar>& bars) {
  std::set<int> have;
  double at = NAN, last = NAN;
  for (const auto& b : bars) {
    if (b.minute < kOpen || b.minute > kLast || (b.minute - kOpen) % 5 != 0) continue;
    have.insert(b.minute);
    if (b.minute == kAt) at = b.c;
    if (b.minute == kLast) last = b.c;
  }
  if (int(have.size()) != kBars || !(at > 0) || !(last > 0)) return std::nullopt;
  return last / at - 1;
}

struct Signal {
  double hks = NAN;  // the mean last half-hour over the window
  int days = 0;      // the window's sessions it is from
};

// The window: the market's last `lookback` sessions up to `asOf` (every share's sessions together).
inline std::vector<std::string> window(const std::set<std::string>& sessions, const std::string& asOf, std::size_t lookback) {
  std::vector<std::string> w;
  for (auto it = sessions.rbegin(); it != sessions.rend() && w.size() < lookback; ++it)
    if (*it <= asOf) w.push_back(*it);
  std::reverse(w.begin(), w.end());
  return w;
}

// The share's signal over the window; no signal (days 0) with fewer than half the window's sessions whole.
inline Signal signal(const opening::Days& days, const std::vector<std::string>& w) {
  Signal s;
  double sum = 0;
  for (const auto& d : w) {
    const auto it = days.find(d);
    if (it == days.end()) continue;
    const auto r = lastHalfHour(it->second);
    if (!r) continue;
    sum += *r, ++s.days;
  }
  if (s.days * 2 < int(w.size()) || s.days == 0) return {NAN, 0};
  s.hks = sum / s.days;
  return s;
}

// --- the bridge's choice at 15:30 ---------------------------------------------------------------------------------

struct Candidate {
  std::string ticker;
  double hks = NAN;
  double open = NAN, last = NAN;  // today's open and the price at 15:30
};
struct Pick {
  std::string ticker;
  int side = 0;       // +1 bought, -1 sold short
  double score = 0;   // the averaged rank (0 .. 1)
  double move = 0;    // today's move from the open
};

// Each value's rank among the values, 0 (lowest) .. 1 (highest); ties share their mean rank.
inline std::vector<double> ranks(const std::vector<double>& v) {
  std::vector<std::size_t> idx(v.size());
  for (std::size_t i = 0; i < idx.size(); ++i) idx[i] = i;
  std::sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return v[a] < v[b]; });
  std::vector<double> r(v.size(), 0.5);
  if (v.size() < 2) return r;
  for (std::size_t i = 0; i < idx.size();) {
    std::size_t j = i;
    while (j + 1 < idx.size() && v[idx[j + 1]] == v[idx[i]]) ++j;
    const double mean = (double(i) + double(j)) / 2 / double(v.size() - 1);
    for (std::size_t k = i; k <= j; ++k) r[idx[k]] = mean;
    i = j + 1;
  }
  return r;
}

// The day's picks: the shares priced at `minPrice` or more at 15:30 with both signals, ranked on each (today's move
// from the open reversed, the window's last half-hour), the ranks averaged; the `names` highest bought, the `names`
// lowest sold short (none when fewer than 2 * names shares qualify, so the two sides never share a share).
inline std::vector<Pick> choose(const std::vector<Candidate>& cands, int names, double minPrice) {
  std::vector<const Candidate*> ok;
  for (const auto& c : cands)
    if (std::isfinite(c.hks) && c.open > 0 && c.last >= minPrice) ok.push_back(&c);
  if (names <= 0 || int(ok.size()) < 2 * names) return {};
  std::vector<double> rev, hks;
  for (const auto* c : ok) rev.push_back(-(c->last / c->open - 1)), hks.push_back(c->hks);
  const auto r1 = ranks(rev), r2 = ranks(hks);
  std::vector<std::size_t> idx(ok.size());
  for (std::size_t i = 0; i < idx.size(); ++i) idx[i] = i;
  std::vector<double> score(ok.size());
  for (std::size_t i = 0; i < ok.size(); ++i) score[i] = (r1[i] + r2[i]) / 2;
  // highest score first; ties by ticker, so the same day's quotes give the same picks
  std::sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return score[a] != score[b] ? score[a] > score[b] : ok[a]->ticker < ok[b]->ticker; });
  std::vector<Pick> out;
  for (int k = 0; k < names; ++k) {
    const auto i = idx[std::size_t(k)];
    out.push_back({ok[i]->ticker, +1, score[i], ok[i]->last / ok[i]->open - 1});
  }
  for (int k = 0; k < names; ++k) {
    const auto i = idx[idx.size() - 1 - std::size_t(k)];
    out.push_back({ok[i]->ticker, -1, score[i], ok[i]->last / ok[i]->open - 1});
  }
  return out;
}

}  // namespace late
