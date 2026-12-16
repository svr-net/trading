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
// did not fill makes nothing), its chance of a net profit (bought, and gaining after costs), its chance of filling (the
// chance of a net profit once bought: the first over the second) and its edge: once bought,
// its chance of a net profit less its chance of a net loss, less their error (over 0: bought, it ends in a net profit
// more often than not, beyond the chance of the sessions it was learnt on). Empty when the bars are too few.
inline nlohmann::ordered_json table(const opening::Days& days, const std::string& before, std::size_t sessions, int hold, double cost, double halfLife, int every = 6) {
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
  struct Acc { double w = 0, w2 = 0, m = 0, m2 = 0, win = 0, f = 0, f2 = 0; };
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
        a[j].w += w, a[j].w2 += w * w, a[j].m += w * r, a[j].m2 += w * r * r, a[j].win += filled && r > 0 ? w : 0.0;
        if (filled) a[j].f += w, a[j].f2 += w * w;
      }
    }
  }
  J minute = J::array(), rest = J::array(), score = J::array(), win = J::array(), fill = J::array(), edge = J::array();
  for (const auto& [mi, a] : acc) {
    if (a.empty() || a[0].w <= 0) continue;
    const auto l = left.at(mi);
    J row = J::array(), wrow = J::array(), frow = J::array(), erow = J::array();
    for (const auto& x : a) {
      const double m = x.m / x.w, v = std::max(0.0, x.m2 / x.w - m * m), nEff = x.w2 > 0 ? x.w * x.w / x.w2 : 0.0;
      row.push_back(nEff > 1 ? std::round(1e6 * (m - std::sqrt(v / nEff))) / 1e6 : -1.0);
      wrow.push_back(std::round(1e4 * x.win / x.w) / 1e4);  // its chance of a net profit (bought, and gaining after costs)
      frow.push_back(std::round(1e4 * x.f / x.w) / 1e4);    // its chance of filling
      // bought: its chance of a net profit less that of a net loss, less their error (the sessions it filled in)
      const double nF = x.f2 > 0 ? x.f * x.f / x.f2 : 0.0, pc = x.f > 0 ? x.win / x.f : 0.0;
      erow.push_back(nF > 1 ? std::round(1e4 * (2 * (pc - std::sqrt(pc * (1 - pc) / nF)) - 1)) / 1e4 : -1.0);
    }
    minute.push_back(mi), rest.push_back(std::round(1e6 * std::sqrt(l.first / l.second)) / 1e6), score.push_back(row), win.push_back(wrow),
        fill.push_back(frow), edge.push_back(erow);
  }
  if (minute.empty()) return out;
  out["minute"] = minute, out["rest"] = rest, out["score"] = score, out["win"] = win, out["fill"] = fill, out["edge"] = edge;
  return out;
}

// The buy now at `minute` (the market's time): among the dips that pay (their mean after costs less its error over
// 0, and, bought, a net profit more often than a net loss beyond their error: its edge over 0), the one most likely
// to end in a net profit (bought, and gaining after its round trip); its dip under the price now (a fraction), its
// score, that chance and its chance once bought (of a net profit, given it fills). None pays: the best one's score, 0
// at most (no buy). No table, or no row by then: score NaN (the caller keeps its own).
struct Dip { double dip = 0, score = NAN, p = NAN, bought = NAN; };
inline Dip choose(const nlohmann::ordered_json& t, int minute) {
  Dip out;
  if (!t.is_object() || !t.contains("minute") || !t["minute"].is_array() || t["minute"].empty()) return out;
  std::size_t r = 0;
  bool found = false;
  for (std::size_t i = 0; i < t["minute"].size(); ++i)
    if (t["minute"][i].get<int>() <= minute) r = i, found = true;
  if (!found) return out;
  const auto& row = t["score"][r];
  // its chance of a net profit (a table without them, an older scan's: the score alone decides)
  const auto pOf = [&](std::size_t j) { return t.contains("win") ? t["win"][r][j].get<double>() : row[j].get<double>(); };
  const bool edged = t.contains("edge");
  std::size_t best = 0;
  bool pays = false;
  for (std::size_t j = 0; j < row.size(); ++j) {
    const bool pj = row[j].get<double>() > 0 && (!edged || t["edge"][r][j].get<double>() > 0);
    if (pj && (!pays || pOf(j) > pOf(best) || (pOf(j) == pOf(best) && row[j].get<double>() > row[best].get<double>()))) best = j, pays = true;
    if (!pays && row[j].get<double>() > row[best].get<double>()) best = j;
  }
  out.dip = grid()[best] * t["rest"][r].get<double>(), out.score = pays ? row[best].get<double>() : std::min(0.0, row[best].get<double>()),
  out.p = t.contains("win") ? pOf(best) : NAN;
  if (t.contains("win") && t.contains("fill") && t["fill"][r][best].get<double>() > 0) out.bought = std::min(1.0, pOf(best) / t["fill"][r][best].get<double>());
  return out;
}

// A held share's bracket through the session, learnt from its own 5-minute bars: at a time of day, with `left`
// sessions still to hold it (1 to hold), for each take-profit over the price then and each stop under it (in the
// share's own typical move over the rest of the hold), what holding it from there made, sold at whichever it reached
// first (the bar's open deciding a bar that reached both, a stop first when it does not), at the last session's
// close otherwise, the recent sessions weighing most (its mean less its error). Its buying cost is paid and its sale's
// is the same at any exit: neither counted.
inline const std::vector<double>& bracketGrid() {
  static const std::vector<double> g{0.5, 1.0, 1.5, 2.5};
  return g;
}
inline nlohmann::ordered_json brackets(const opening::Days& days, const std::string& before, std::size_t sessions, int hold, double halfLife, int every = 6) {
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
  const auto& g = bracketGrid();
  const std::size_t nG = g.size();
  struct Acc { double w = 0, w2 = 0, m = 0, m2 = 0, wt = 0, ws = 0, e1 = 0, e2 = 0; };
  // (minute, left) -> the typical move left (its squares' sum, sessions), each (take, stop)'s sums
  std::map<std::pair<int, int>, std::pair<double, double>> var;
  std::map<std::pair<int, int>, std::vector<Acc>> acc;
  const auto path = [&](std::size_t s, std::size_t k, int left, std::vector<const opening::Bar*>& out_) {
    out_.clear();
    for (std::size_t q = k + 1; q < list[s]->size(); ++q) out_.push_back(&(*list[s])[q]);
    for (int d = 1; d < left; ++d)
      for (const auto& x : *list[s + std::size_t(d)]) out_.push_back(&x);
  };
  std::vector<const opening::Bar*> pb;
  for (int pass = 0; pass < 2; ++pass)  // the typical moves first, then the brackets in them
    for (int left = 1; left <= hold; ++left) {
      const std::size_t starts = list.size() - std::size_t(left) + 1;
      for (std::size_t s = 0; s < starts; ++s) {
        const auto& b = *list[s];
        if (b.size() < 0.9 * double(most)) continue;
        const double w = std::pow(0.5, double(starts - 1 - s) / halfLife);
        for (std::size_t k = 0; k + 1 < b.size(); k += std::size_t(std::max(1, every))) {
          const double p = b[k].c;
          if (!(p > 0)) continue;
          path(s, k, left, pb);
          if (pb.empty()) continue;
          const std::pair<int, int> key{b[k].minute, left};
          if (pass == 0) {
            double sq = 0, prev = p;
            for (const auto* x : pb) {
              if (x->c > 0 && prev > 0) sq += std::pow(std::log(x->c / prev), 2);
              prev = x->c;
            }
            var[key].first += sq, var[key].second += 1;
            continue;
          }
          const auto v = var.find(key);
          if (v == var.end() || v->second.second < 10) continue;
          const double rest = std::sqrt(v->second.first / v->second.second);
          auto& a = acc[key];
          a.resize(nG * nG);
          for (std::size_t ia = 0; ia < nG; ++ia)
            for (std::size_t ib = 0; ib < nG; ++ib) {
              const double tk = p * (1 + g[ia] * rest), sl = p * (1 - g[ib] * rest);
              double exit = pb.back()->c;
              int how = 0;  // 1 the take-profit, -1 the stop, 0 the last session's close
              for (const auto* x : pb) {
                const bool hitS = x->l <= sl, hitT = x->h >= tk;
                if (!hitS && !hitT) continue;
                if (hitS && hitT) exit = x->o >= tk ? x->o : (x->o <= sl ? x->o : sl), how = x->o >= tk ? 1 : -1;
                else exit = hitS ? std::min(sl, x->o) : std::max(tk, x->o), how = hitS ? -1 : 1;
                break;
              }
              const double r = std::log(exit / p);
              auto& c = a[ia * nG + ib];
              c.w += w, c.w2 += w * w, c.m += w * r, c.m2 += w * r * r;
              if (how > 0) c.wt += w;
              else if (how < 0) c.ws += w;
              else c.e1 += w * r, c.e2 += w * r * r;
            }
        }
      }
    }
  J rows = J::array();
  for (const auto& [key, a] : acc) {
    if (a.empty() || a[0].w <= 0) continue;
    const auto v = var.at(key);
    J sc = J::array(), mean = J::array(), pt = J::array(), ps = J::array(), em = J::array(), es = J::array();
    const auto r4 = [](double x) { return std::round(1e4 * x) / 1e4; };
    for (const auto& x : a) {
      const double m = x.m / x.w, vv = std::max(0.0, x.m2 / x.w - m * m), nEff = x.w2 > 0 ? x.w * x.w / x.w2 : 0.0;
      sc.push_back(nEff > 1 ? std::round(1e6 * (m - std::sqrt(vv / nEff))) / 1e6 : -1.0);
      mean.push_back(std::round(1e6 * m) / 1e6);  // its mean (the score its mean less its error): its recovery time
      // its exits: at the take-profit, at the stop, or at the close (their mean and spread there)
      const double we = x.w - x.wt - x.ws, mE = we > 0 ? x.e1 / we : 0.0;
      pt.push_back(r4(x.wt / x.w)), ps.push_back(r4(x.ws / x.w)), em.push_back(std::round(1e6 * mE) / 1e6),
          es.push_back(std::round(1e6 * (we > 0 ? std::sqrt(std::max(0.0, x.e2 / we - mE * mE)) : 0.0)) / 1e6);
    }
    rows.push_back({{"minute", key.first}, {"left", key.second}, {"rest", std::round(1e6 * std::sqrt(v.first / v.second)) / 1e6}, {"score", sc},
                    {"mean", mean}, {"pt", pt}, {"ps", ps}, {"em", em}, {"es", es}});
  }
  if (!rows.empty()) out["rows"] = rows;
  return out;
}

// A bracket's chance that the trade ends in a net profit: its move from the price now over `need` (the log of the
// price paid with its round trip's costs over the price now) at whichever exit it reaches: the take-profit's and the
// stop's as they are, the close's as its spread there says (normal).
inline double winOf(const nlohmann::ordered_json& row, std::size_t q, double need) {
  const auto& g = bracketGrid();
  const double rest = row["rest"].get<double>(), take = std::log(1 + g[q / g.size()] * rest), stop = std::log(std::max(1e-9, 1 - g[q % g.size()] * rest));
  if (!row.contains("pt")) return NAN;
  const double pt = row["pt"][q].get<double>(), ps = row["ps"][q].get<double>(), pe = std::max(0.0, 1 - pt - ps);
  const double em = row["em"][q].get<double>(), es = row["es"][q].get<double>();
  const double atClose = es > 0 ? 0.5 * std::erfc((need - em) / (es * std::sqrt(2.0))) : (em > need ? 1.0 : 0.0);
  return (take > need ? pt : 0.0) + (stop > need ? ps : 0.0) + pe * atClose;
}
// The bracket now for a held share at `minute` with `left` sessions to hold, bought at `need` over the price now (as
// winOf). Among the brackets that gain from now (their mean less its error over 0) and whose stop-outs their own wins
// win back (its chance of the take-profit times its gain covers its chance of the stop times the gain that recovers
// that loss: a 10% loss needs +11.1%), those that win back a stop-out fastest: its loss over its mean gain, the trades
// it takes to recover (at its mean less its error, the slowest it may be; at its mean plus its error, the fastest),
// every one that may be as fast as the fastest's slowest. Among those, the one most likely to end the trade in a net
// profit; {take over the price, stop under it} (fractions), its score and that chance. None: its score 0 or under
// (the caller keeps its bracket). No table or no row by then: score NaN.
struct Bracket { double take = 0, stop = 0, score = NAN, p = NAN; };
inline const nlohmann::ordered_json* bracketRow(const nlohmann::ordered_json& t, int minute, int left) {
  if (!t.is_object() || !t.contains("rows") || !t["rows"].is_array()) return nullptr;
  const nlohmann::ordered_json* row = nullptr;
  for (const auto& r : t["rows"])
    if (r.value("left", 0) == left && r.value("minute", 1 << 30) <= minute) row = &r;
  return row;
}
inline Bracket chooseBracket(const nlohmann::ordered_json& t, int minute, int left, double need = 0) {
  Bracket out;
  const auto* row = bracketRow(t, minute, left);
  if (!row) return out;
  const auto& g = bracketGrid();
  const auto& sc = (*row)["score"];
  const double rest = (*row)["rest"].get<double>();
  std::size_t best = 0;
  double bestP = -1;
  const auto recoverable = [&](std::size_t q) {
    if (!row->contains("pt")) return true;
    const double tk = g[q / g.size()] * rest, sl = std::min(0.999, g[q % g.size()] * rest);
    return (*row)["pt"][q].get<double>() * tk >= (*row)["ps"][q].get<double>() * sl / (1 - sl);
  };
  // the trades a stop-out takes to win back: at its mean less its error (the slowest) and plus it (the fastest)
  const bool timed = row->contains("mean");
  const auto lossOf = [&](std::size_t q) { return -std::log(std::max(1e-9, 1 - std::min(0.999, g[q % g.size()] * rest))); };
  const auto slowest = [&](std::size_t q) { return lossOf(q) / sc[q].get<double>(); };
  const auto fastest = [&](std::size_t q) {
    const double hi = 2 * (*row)["mean"][q].get<double>() - sc[q].get<double>();
    return hi > 0 ? lossOf(q) / hi : INFINITY;
  };
  double bound = INFINITY;  // the fastest's slowest
  if (timed)
    for (std::size_t q = 0; q < sc.size(); ++q)
      if (sc[q].get<double>() > 0 && recoverable(q)) bound = std::min(bound, slowest(q));
  for (std::size_t q = 0; q < sc.size(); ++q) {
    if (!(sc[q].get<double>() > 0 && recoverable(q)) || (timed && fastest(q) > bound)) continue;
    const double p = winOf(*row, q, need);
    if (p > bestP || (p == bestP && sc[q].get<double>() > sc[best].get<double>())) bestP = p, best = q;
  }
  if (bestP < 0)
    for (std::size_t q = 1; q < sc.size(); ++q)
      if (sc[q].get<double>() > sc[best].get<double>()) best = q;
  out.take = g[best / g.size()] * rest, out.stop = g[best % g.size()] * rest, out.score = sc[best].get<double>(), out.p = winOf(*row, best, need);
  return out;
}
// The chance of a net profit of the bracket working now (its take and stop over and under the price now, fractions;
// the nearest of the grid's), for the log of the moves.
inline double winNow(const nlohmann::ordered_json& t, int minute, int left, double take, double stop, double need) {
  const auto* row = bracketRow(t, minute, left);
  if (!row) return NAN;
  const auto& g = bracketGrid();
  const double rest = (*row)["rest"].get<double>();
  const auto nearest = [&](double x) {
    std::size_t k = 0;
    for (std::size_t i = 1; i < g.size(); ++i)
      if (std::fabs(g[i] * rest - x) < std::fabs(g[k] * rest - x)) k = i;
    return k;
  };
  return winOf(*row, nearest(take) * g.size() + nearest(stop), need);
}

}  // namespace dips
