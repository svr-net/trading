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
// from its own 5-minute bars, and its spread (the unit of its limits); the stop and take-profit distances learnt by
// replaying the market's last sessions as the bridge trades them (learnLimits). The bridge's part (bridge/late.hpp):
// today's move from the open at 15:30, the ranks, the orders, the limits until 15:49 and the closing auction.
#pragma once

#include <algorithm>
#include <array>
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
  double sd = NAN;   // its spread (the root mean square): the unit of the share's stop and take-profit
  int days = 0;      // the window's sessions it is from
};
// The share's last half-hours by day (its whole sessions only).
using Halves = std::map<std::string, double>;
inline Halves halves(const opening::Days& days) {
  Halves h;
  for (const auto& [d, v] : days)
    if (const auto r = lastHalfHour(v)) h[d] = *r;
  return h;
}

// The window: the market's last `lookback` sessions up to `asOf` (every share's sessions together).
inline std::vector<std::string> window(const std::set<std::string>& sessions, const std::string& asOf, std::size_t lookback) {
  std::vector<std::string> w;
  for (auto it = sessions.rbegin(); it != sessions.rend() && w.size() < lookback; ++it)
    if (*it <= asOf) w.push_back(*it);
  std::reverse(w.begin(), w.end());
  return w;
}

// The share's signal over the window; no signal (days 0) with fewer than half the window's sessions whole.
inline Signal signal(const Halves& h, const std::vector<std::string>& w) {
  Signal s;
  double sum = 0, sq = 0;
  for (const auto& d : w)
    if (const auto it = h.find(d); it != h.end()) sum += it->second, sq += it->second * it->second, ++s.days;
  if (s.days * 2 < int(w.size()) || s.days == 0) return {};
  s.hks = sum / s.days, s.sd = std::sqrt(sq / s.days);
  return s;
}
inline Signal signal(const opening::Days& days, const std::vector<std::string>& w) {
  Halves h;
  for (const auto& d : w)
    if (const auto it = days.find(d); it != days.end())
      if (const auto r = lastHalfHour(it->second)) h[d] = *r;
  return signal(h, w);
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

// --- the limits: a stop and a take-profit, learnt ------------------------------------------------------------------
//
// Every pick works under a stop and a take-profit from its entry at 15:30 to 15:49 (the closing auction takes no cancel
// after 15:50: the limits cancelled then, the auction sells what is left). Each is a distance from the entry in the
// share's own spread (Signal::sd): the distances learnt by replaying the market's last sessions as the bridge trades
// them (the signal from the sessions before each, its picks, their paths over the 5-minute bars, their costs), the pair
// that made the most after costs chosen. The stop always a finite distance (every position under one); the take-profit
// none when no distance paid more.

constexpr int kLimitsEnd = 15 * 60 + 45;  // the last bar the limits work in (it closes at 15:50)
inline const std::array<double, 9> kStops{0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0};
inline const std::array<double, 8> kTakes{NAN, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0, 4.0};  // NAN: no take-profit

// A session as the last half-hour trades it: its open, the price at 15:30, the bars the limits work in, the close.
struct Session {
  double open = NAN, at = NAN, close = NAN;
  std::vector<std::array<double, 3>> path;  // each bar's open, high and low, 15:30 to kLimitsEnd
};
inline std::optional<Session> sessionOf(const std::vector<opening::Bar>& bars) {
  Session s;
  for (const auto& b : bars) {
    if (b.minute == kOpen) s.open = b.o;
    if (b.minute == kAt) s.at = b.c;
    if (b.minute > kAt && b.minute <= kLimitsEnd) s.path.push_back({b.o, b.h, b.l});
    if (b.minute == kLast) s.close = b.c;
  }
  if (!(s.open > 0 && s.at > 0 && s.close > 0) || int(s.path.size()) != (kLimitsEnd - kAt) / 5) return std::nullopt;
  return s;
}

// The costs of a pick, fractions of its value: in at market (half the spread and the commission), out at its stop (at
// market: the same), at its take-profit (a limit: the commission) or in the closing auction (the commission).
struct Costs {
  double in = 0, stop = 0, limit = 0, auction = 0;
};
inline Costs costsOf(double spread, double price, double value) {
  const double qty = std::max(1.0, std::floor(value / price));
  const double commission = std::min(std::max(0.35, 0.0035 * qty), 0.01 * qty * price) / (qty * price);  // IBKR's tiered: $0.0035 a share, $0.35 an order at least, 1% at most
  return {spread / 2 + commission, spread / 2 + commission, commission, commission};
}

// A pick's net return (side +1 bought, -1 sold short) with its limits at `kStop` and `kTake` (NAN: none) of the share's
// spread: out at the first one a bar reaches before 15:50 (at the bar's open when it opens past it; the stop first when
// a bar reaches both), else in the closing auction.
inline double tradeNet(const Session& s, int side, double sd, double kStop, double kTake, const Costs& c) {
  const double stop = s.at * (1 - side * kStop * sd), take = std::isfinite(kTake) ? s.at * (1 + side * kTake * sd) : NAN;
  const auto past = [side](double px, double level) { return side > 0 ? px <= level : px >= level; };       // the stop's side
  const auto beyond = [side](double px, double level) { return side > 0 ? px >= level : px <= level; };     // the take-profit's
  for (const auto& [o, h, l] : s.path) {
    const double worst = side > 0 ? l : h, best = side > 0 ? h : l;
    if (past(o, stop)) return side * (o / s.at - 1) - c.in - c.stop;
    if (past(worst, stop)) return side * (stop / s.at - 1) - c.in - c.stop;
    if (std::isfinite(take) && beyond(o, take)) return side * (o / s.at - 1) - c.in - c.limit;
    if (std::isfinite(take) && beyond(best, take)) return side * (take / s.at - 1) - c.in - c.limit;
  }
  return side * (s.close / s.at - 1) - c.in - c.auction;
}

struct Limits {
  double stop = NAN, take = NAN;  // the distances in the share's spread (take NAN: none)
  int sessions = 0, trades = 0;   // the sessions replayed, their picks
  double net = 0;                 // the mean net return a pick made with them
  double none = 0;                // and with no limits at all (out in the closing auction)
};

// The limits learnt over the market's last `replay` sessions (each with `lookback` before it for its signal): every
// share's last half-hours (`h`) and sessions (`days`), its whole spread (`spread`, by ticker), the bridge's names a side,
// money a side and lowest price.
inline Limits learnLimits(const std::map<std::string, Halves>& h, const std::map<std::string, opening::Days>& days, const std::set<std::string>& sessions,
                          std::size_t lookback, std::size_t replay, int names, double side, double minPrice, const std::map<std::string, double>& spread) {
  const std::vector<std::string> all(sessions.begin(), sessions.end());
  Limits best;
  if (all.size() <= lookback || names <= 0) return best;
  struct Trade {
    const Session* s;
    int side;
    double sd;
    Costs c;
  };
  std::vector<Session> kept;
  kept.reserve(all.size() * std::size_t(2 * names));
  std::vector<Trade> ts;
  for (std::size_t k = std::max(lookback, all.size() > replay ? all.size() - replay : 0); k < all.size(); ++k) {
    const std::vector<std::string> w(all.begin() + long(k - lookback), all.begin() + long(k));
    std::vector<Candidate> cands;
    std::vector<std::pair<Session, double>> on;  // each candidate's session and spread of its last half-hour
    for (const auto& [ticker, hv] : h) {
      const auto dd = days.find(ticker);
      if (dd == days.end()) continue;
      const auto today = dd->second.find(all[k]);
      if (today == dd->second.end()) continue;
      const auto s = sessionOf(today->second);
      const auto sg = signal(hv, w);
      if (!s || sg.days == 0 || !(sg.sd > 0)) continue;
      cands.push_back({ticker, sg.hks, s->open, s->at});
      on.push_back({*s, sg.sd});
    }
    const auto picks = choose(cands, names, minPrice);
    if (picks.empty()) continue;
    ++best.sessions;
    for (const auto& p : picks)
      for (std::size_t i = 0; i < cands.size(); ++i)
        if (cands[i].ticker == p.ticker) {
          kept.push_back(on[i].first);
          const auto sp = spread.find(p.ticker);
          ts.push_back({nullptr, p.side, on[i].second, costsOf(sp != spread.end() ? sp->second : 0.0, on[i].first.at, side / names)});
        }
  }
  for (std::size_t i = 0; i < ts.size(); ++i) ts[i].s = &kept[i];
  best.trades = int(ts.size());
  if (ts.empty()) return best;
  double bestSum = -INFINITY;
  for (const double ks : kStops)
    for (const double kt : kTakes) {
      double sum = 0;
      for (const auto& t : ts) sum += tradeNet(*t.s, t.side, t.sd, ks, kt, t.c);
      if (sum > bestSum + 1e-12) bestSum = sum, best.stop = ks, best.take = kt;
    }
  best.net = bestSum / double(ts.size());
  double none = 0;
  for (const auto& t : ts) none += t.side * (t.s->close / t.s->at - 1) - t.c.in - t.c.auction;
  best.none = none / double(ts.size());
  return best;
}

}  // namespace late
