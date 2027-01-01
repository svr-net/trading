// The night trades (ofm_scan night): what a share does between a session's close and the next opening auction. Every
// evening each share is a short sentence of twenty words, each the third of that day's shares it falls in (its quarter,
// its group's week, its nights ...). A template is one word, or two together. What the nights after it made, in the share's
// own swing and less that day's average of all shares, is learnt twice: of the market's shares together, and how far each
// share departs from them, each believed as far as its own nights go and then as far as what it said came true. All of it
// on the quarters before the one it judges. The trade: bought minutes before the close of the session after the evening,
// sold in the next opening auction (half a spread to pay, not a whole one), never over a weekend. The bridge
// (bridge/night.hpp) buys what the evening's file lists.
#pragma once

#include <cstdint>
#include <set>

#include "scan/neartest.hpp"

namespace night {

inline constexpr std::size_t kWords = 20, kPairs = kWords * (kWords - 1) / 2, kTemplates = 1 + kWords + kPairs, kCells = 1 + 3 * kWords + 9 * kPairs;
inline constexpr std::size_t kBack = 125, kCrowd = 25;  // the sessions a sentence looks back; the least shares of a session
inline constexpr std::size_t kPicks = 5, kEnough = 200;  // the most bought a night; the least trades a choice rests on
inline constexpr int kQuarter = 13;                     // weeks until the templates are learnt again
inline constexpr std::array<double, 5> kLeast{0, 0.0005, 0.001, 0.002, 0.004};  // the least an order must promise after costs

using Word = std::array<const char*, 3>;
inline constexpr std::array<Word, kWords> kSaid{{{"fell for a quarter", "flat for a quarter", "rose for a quarter"}, {"fell for a month", "flat for a month", "rose for a month"}, {"its group fell", "its group flat", "its group rose"},
    {"fell this week", "flat this week", "rose this week"}, {"at the week's low", "in the week's middle", "at the week's high"}, {"fell this week's nights", "quiet nights this week", "rose this week's nights"},
    {"a quiet week", "a usual week's volume", "a busy week"}, {"a quiet day", "a usual day's volume", "a busy day"}, {"fell today", "flat today", "rose today"}, {"swings little", "swings as most", "swings a lot"},
    {"calmer than usual", "as calm as usual", "wilder than usual"}, {"little traded", "traded as most", "much traded"}, {"the market fell", "the market flat", "the market rose"}, {"closed low", "closed mid-range", "closed high"},
    {"opened down", "opened flat", "opened up"}, {"behind its group today", "with its group today", "ahead of its group today"}, {"its nights fell for a month", "its nights flat for a month", "its nights rose for a month"},
    {"its nights fell for a quarter", "its nights flat for a quarter", "its nights rose for a quarter"}, {"its days fell for a month", "its days flat for a month", "its days rose for a month"},
    {"seldom up at night", "up at night as often as down", "often up at night"}}};

// --- the market, session by session ----------------------------------------------------------------------------------
struct Line {  // a share, a value a session: its log prices chained over its splits (open 0: not traded)
  std::string ticker;
  std::vector<float> open, high, low, close, moved, value, price;
};
struct Board {
  std::vector<int> days;
  std::vector<Line> lines;
  std::vector<float> market;  // the shares' average move
};
inline Board boardOf(const std::map<std::string, std::vector<near::Bar>>& bars, double unit) {
  std::map<int, std::size_t> traded;
  for (const auto& [t, v] : bars)
    for (const auto& b : v) ++traded[b.day];
  Board out;
  std::map<int, std::size_t> at;
  for (const auto& [day, n] : traded)
    if (n >= kCrowd) at[day] = out.days.size(), out.days.push_back(day);
  const std::size_t D = out.days.size();
  for (const auto& [ticker, v] : bars) {
    Line l{ticker, {}, {}, {}, {}, {}, {}, {}};
    for (auto* x : {&l.open, &l.high, &l.low, &l.close, &l.moved, &l.value, &l.price}) x->assign(D, 0);
    double last = 0, level = 0;
    std::size_t d = 0;
    for (const auto& b : v) {
      const auto it = at.find(b.day);
      if (it == at.end()) continue;
      const double c = std::log(b.close), move = last != 0 && std::fabs(c - last) <= 0.6 ? c - last : 0;
      if (last != 0)
        for (; d < it->second; ++d) l.close[d] = float(level);
      else level = 1;
      d = it->second, level += move, last = c;
      const auto chained = [&](double p) { return float(level + std::log(p) - c); };
      l.open[d] = chained(b.open), l.high[d] = chained(b.high), l.low[d] = chained(b.low), l.close[d] = float(level);
      l.moved[d] = float(move), l.value[d] = float(b.close * b.volume / unit), l.price[d] = float(b.close / unit);
      ++d;
    }
    for (; d < D; ++d) l.close[d] = float(level);
    out.lines.push_back(std::move(l));
  }
  out.market.assign(D, 0);
  for (std::size_t d = 0; d < D; ++d) {
    double sum = 0, n = 0;
    for (const auto& l : out.lines)
      if (l.value[d] > 0) sum += l.moved[d], ++n;
    out.market[d] = n > 0 ? float(sum / n) : 0;
  }
  return out;
}

// --- the sentences ---------------------------------------------------------------------------------------------------
struct Sentence {
  std::array<std::uint8_t, kWords> word;
  float swing, night, made;  // its usual move a session; the night after the next session (NAN: none, or a weekend); in swings, less the day's average
  std::size_t share, at;     // whose, and its evening's session
  int week;                  // the week it is bought in: everything of a week is over by its end
};
// Each share's nearest by how they moved together over the 120 sessions to `end`.
inline std::vector<std::vector<std::size_t>> peersAt(const Board& m, std::size_t end) {
  const std::size_t N = m.lines.size(), from = end > 119 ? end - 119 : 1;
  std::vector<std::vector<std::size_t>> out(N);
  std::vector<float> size(N, 1e-9f);
  for (std::size_t k = 0; k < N; ++k)
    for (std::size_t d = from; d <= end; ++d) size[k] += m.lines[k].moved[d] * m.lines[k].moved[d];
  for (std::size_t k = 0; k < N; ++k) {
    if (m.lines[k].close[end - 60] == 0) continue;
    std::vector<std::pair<float, std::size_t>> by;
    for (std::size_t j = 0; j < N; ++j) {
      if (j == k || m.lines[j].close[end - 60] == 0) continue;
      float x = 0;
      for (std::size_t d = from; d <= end; ++d) x += m.lines[k].moved[d] * m.lines[j].moved[d];
      by.push_back({x / std::sqrt(size[j]), j});
    }
    const auto n = std::min<std::size_t>(8, by.size());
    std::partial_sort(by.begin(), by.begin() + std::ptrdiff_t(n), by.end(), std::greater<>());
    for (std::size_t i = 0; i < n; ++i) out[k].push_back(by[i].second);
  }
  return out;
}
// One session's sentences; `least`: what a share trades a session to count.
inline std::vector<Sentence> sentencesAt(const Board& m, std::size_t d, const std::vector<std::vector<std::size_t>>& peers, double least) {
  const std::size_t w = d - 5;  // the last session before its last week
  std::vector<std::size_t> in;
  for (std::size_t k = 0; k < m.lines.size(); ++k) {
    const Line& l = m.lines[k];
    if (l.close[d - 65] == 0 || l.open[d] == 0) continue;
    int n = 0;
    double value = 0;
    for (std::size_t i = w - 19; i <= w; ++i) n += l.value[i] > 0, value += l.value[i] / 20;
    if (n >= 17 && value >= least) in.push_back(k);
  }
  std::vector<Sentence> out(in.size());
  if (in.size() < kCrowd) return {};
  const auto week = [&](std::size_t e) { return std::accumulate(m.market.begin() + std::ptrdiff_t(e) - 4, m.market.begin() + std::ptrdiff_t(e) + 1, 0.0); };
  std::size_t lower = 0, past = 0;  // the market's week among its last 250
  for (std::size_t e = d > 250 + kBack ? d - 250 : kBack; e < d; ++e) lower += week(e) < week(d), ++past;
  const double tone = past > 60 ? double(lower) / double(past) : 0.5;
  std::vector<std::array<float, kWords>> x(in.size());
  for (std::size_t i = 0; i < in.size(); ++i) {
    const Line& l = m.lines[in[i]];
    const auto &O = l.open, &C = l.close;
    const auto nightTo = [&](std::size_t z) { return O[z] != 0 ? std::clamp(O[z] - C[z - 1], -0.3f, 0.3f) : 0.0f; };
    double s20 = 0, s60 = 0, usual = 1, busy = 0, nights5 = 0, nights20 = 0, nights60 = 0, up = 0, group = 0, groupToday = 0;
    for (std::size_t z = w - 59; z <= w; ++z) s60 += l.moved[z] * l.moved[z], s20 += z + 20 > w ? l.moved[z] * l.moved[z] : 0, usual += z + 20 > w ? l.value[z] / 20 : 0;
    float high = -99, low = 99;
    for (std::size_t z = d - 59; z <= d; ++z) {
      const float g = nightTo(z);
      const double sign = g > 0 ? 1 : g < 0 ? -1 : 0;
      nights60 += g, up += sign;
      if (z + 20 > d) nights20 += g, up += sign * 0.01;
      if (z + 5 > d && O[z] != 0) nights5 += g, busy += l.value[z] / 5, high = std::max(high, l.high[z]), low = std::min(low, l.low[z]);
    }
    const auto& near = peers[in[i]];
    for (const auto j : near) group += (m.lines[j].close[d] - m.lines[j].close[w]) / double(near.size()), groupToday += m.lines[j].moved[d] / double(near.size());
    const double s = std::max(0.003, std::sqrt(s20 / 20));
    out[i].swing = float(s);
    const auto part = [](float v, float lo, float hi) { return hi > lo ? (v - lo) / (hi - lo) : 0.5f; };
    const std::array<double, kWords> all{(C[w] - C[d - 65]) / s, (C[w] - C[d - 25]) / s, group / s, (C[d] - C[w]) / s, part(C[d], low, high), nights5 / s, busy / usual, l.value[d] / usual, l.moved[d] / s, s,
        s / (std::sqrt(s60 / 60) + 1e-6), usual, tone, part(C[d], l.low[d], l.high[d]), (O[d] - C[d - 1]) / s, (l.moved[d] - groupToday) / s, nights20 / s, nights60 / s, (C[d] - C[d - 20] - nights20) / s, up};
    for (std::size_t j = 0; j < kWords; ++j) x[i][j] = float(all[j]);
  }
  std::vector<std::size_t> order(in.size());
  std::iota(order.begin(), order.end(), 0);
  for (std::size_t j = 0; j < kWords; ++j) {
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return x[a][j] < x[b][j]; });
    for (std::size_t q = 0; q < order.size(); ++q) out[order[q]].word[j] = std::uint8_t(std::min(2.0, 3 * (j == 12 ? tone : (double(q) + 0.5) / double(order.size()))));
  }
  const std::size_t b = d + 1;  // bought near its close, sold at the next open
  const int next = m.days[d] + ((m.days[d] + 3) % 7 == 4 ? 3 : 1);
  double sum = 0, n = 0;
  for (std::size_t i = 0; i < in.size(); ++i) {
    Sentence& s = out[i];
    const Line& l = m.lines[in[i]];
    s.share = in[i], s.at = d, s.night = s.made = NAN, s.week = near::weekOf(b < m.days.size() ? m.days[b] : next);
    if (b + 1 >= m.days.size() || near::weekOf(m.days[b + 1]) != s.week || l.open[b] == 0 || l.open[b + 1] == 0 || std::fabs(l.open[b + 1] - l.close[b]) >= 0.5f) continue;
    s.night = std::exp(l.open[b + 1] - l.close[b]) - 1, s.made = std::clamp(s.night / s.swing, -5.f, 5.f);
    sum += s.made, ++n;
  }
  for (auto& s : out) s.made -= float(sum / std::max(1.0, n));
  return out;
}
inline std::vector<Sentence> sentencesOf(const Board& m, double least) {
  const std::size_t D = m.days.size();
  std::vector<std::vector<std::vector<std::size_t>>> peers(D / 60 + 1);
  near::inParallel(peers.size(), [&](std::size_t q) {
    if (q * 60 + 60 > kBack) peers[q] = peersAt(m, q * 60);
  });
  std::vector<std::vector<Sentence>> each(D);
  near::inParallel(D, [&](std::size_t d) {
    if (d >= kBack) each[d] = sentencesAt(m, d, peers[d / 60], least);
  });
  std::vector<Sentence> all;
  for (const auto& x : each) all.insert(all.end(), x.begin(), x.end());
  return all;
}

// --- the templates ---------------------------------------------------------------------------------------------------
// The templates a sentence fits: none, each word, each two words, each a cell.
inline std::array<std::uint32_t, kTemplates> cellsOf(const Sentence& s) {
  std::array<std::uint32_t, kTemplates> out{};
  std::uint32_t at = 1;
  std::size_t n = 1;
  for (std::size_t j = 0; j < kWords; ++j, at += 3) out[n++] = at + s.word[j];
  for (std::size_t j = 0; j < kWords; ++j)
    for (std::size_t i = j + 1; i < kWords; ++i, at += 9) out[n++] = at + 3u * s.word[j] + s.word[i];
  return out;
}
inline std::string said(const Sentence& s, std::size_t which) {  // the words of one of its templates
  if (which == 0) return "any night";
  if (which <= kWords) return kSaid[which - 1][s.word[which - 1]];
  std::size_t k = which - 1 - kWords, j = 0;
  while (k >= kWords - 1 - j) k -= kWords - 1 - j, ++j;
  return std::string(kSaid[j][s.word[j]]) + ", " + kSaid[j + 1 + k][s.word[j + 1 + k]];
}
struct Voices {
  double market = 0, own = 0;  // what its templates say: of all shares, and of itself beyond them
};
class Learner {
 public:
  explicit Learner(std::size_t shares) : shares_(shares), n_(shares * kCells), sum_(shares * kCells), market_(kCells), apart_(kCells) {}

  // Nights over: counted in every template their sentence fits, `of` a share's in time order.
  void hear(const std::vector<std::vector<const Sentence*>>& of) {
    near::inParallel(shares_, [&](std::size_t k) {
      for (const auto* s : of[k])
        for (const auto c : cellsOf(*s)) n_[k * kCells + c] += 1, sum_[k * kCells + c] += s->made;
    });
    for (const auto& v : of)
      for (const auto* s : v) squares_ += double(s->made) * s->made, ++heard_, nights_ += s->night;
    near::inParallel(kCells, [&](std::size_t c) { weigh(c); });
  }
  Voices voices(const Sentence& s) const {
    Voices v;
    const double noise = squares_ / heard_;
    for (const auto c : cellsOf(s)) {
      const auto [market, own] = effect(s.share, c, noise);
      v.market += market / double(kTemplates), v.own += own / double(kTemplates);
    }
    return v;
  }
  // What they said held against what came: how much each counts from now (a regression on the two; a voice that only
  // misled is not heard).
  void judge(const Voices& v, double made) {
    mm_ += v.market * v.market, oo_ += v.own * v.own, mo_ += v.market * v.own, mr_ += v.market * made, or_ += v.own * made;
  }
  void settle() {
    const double det = mm_ * oo_ - mo_ * mo_, m = (mr_ * oo_ - or_ * mo_) / det, o = (or_ * mm_ - mr_ * mo_) / det;
    if (det > 1e-12 * mm_ * oo_ && m > 0 && o > 0) heed_ = {m, o};
    else if (det > 1e-12 * mm_ * oo_ && o > 0) heed_ = {0, std::max(0.0, or_ / oo_)};
    else heed_ = {mm_ > 0 ? std::max(0.0, mr_ / mm_) : 0, 0};
  }
  // The night a sentence promises before costs: the average night, and what its templates add.
  double expects(const Sentence& s, const Voices& v) const { return nights_ / heard_ + (heed_.market * v.market + heed_.own * v.own) * s.swing; }
  // Its templates that say the most for it.
  std::string why(const Sentence& s) const {
    const auto cells = cellsOf(s);
    std::size_t best = 0;
    double most = -INFINITY;
    for (std::size_t t = 1; t < kTemplates; ++t) {
      const auto [market, own] = effect(s.share, cells[t], squares_ / heard_);
      if (const double x = heed_.market * market + heed_.own * own; x > most) most = x, best = t;
    }
    return said(s, best);
  }

 private:
  std::size_t shares_;
  std::vector<float> n_, sum_;          // each share's nights in each cell, and what they made together
  std::vector<double> market_, apart_;  // a cell's effect on all shares, and how far shares depart from it (a variance)
  double squares_ = 0, heard_ = 0, nights_ = 0;
  double mm_ = 0, oo_ = 0, mo_ = 0, mr_ = 0, or_ = 0;
  Voices heed_;

  Voices effect(std::size_t share, std::uint32_t c, double noise) const {
    const double n = n_[share * kCells + c];
    if (!(apart_[c] > 0 && n > 0)) return {market_[c], 0};
    return {market_[c], apart_[c] / (apart_[c] + noise / n) * (sum_[share * kCells + c] / n - market_[c])};
  }
  void weigh(std::size_t c) {
    const double noise = squares_ / heard_;
    double sum = 0, n = 0;
    for (std::size_t k = 0; k < shares_; ++k) sum += sum_[k * kCells + c], n += n_[k * kCells + c];
    market_[c] = apart_[c] = 0;
    if (n < 300) return;
    const double mean = sum / n;
    double squares = 0, luck = 0;
    int shares = 0;
    for (std::size_t k = 0; k < shares_; ++k)
      if (const double own = n_[k * kCells + c]; own >= 15) squares += std::pow(sum_[k * kCells + c] / own - mean, 2), luck += noise / own, ++shares;
    if (shares > 10) apart_[c] = std::max(0.0, (squares - luck) / shares);
    // the market's effect believed as far as it stands out of luck (a night's shares move together: three times one's own)
    market_[c] = mean * std::max(0.0, 1 - (3 * noise / n + apart_[c] / std::max(1, shares)) / (mean * mean + 1e-12));
  }
};

// --- what is offered --------------------------------------------------------------------------------------------------
struct Offer {  // a night that promises something before its costs
  std::size_t share, at;
  double promise;
  float night;
  std::string why;  // the last evening's alone
};
// Every evening's offers, each judged by what was learnt on the quarters before its own.
inline std::vector<Offer> offersOf(const Board& m, const std::vector<Sentence>& all) {
  std::vector<Offer> out;
  if (all.empty()) return out;
  Learner learner(m.lines.size());
  const int first = all.front().week;
  std::size_t b = 0;
  for (int q = 0; b < all.size(); ++q) {
    std::size_t e = b;
    while (e < all.size() && all[e].week < first + (q + 1) * kQuarter) ++e;
    if (q >= 4) {
      std::vector<Voices> voices(e - b);
      near::inParallel((e - b + 511) / 512, [&](std::size_t h) {
        for (std::size_t i = h * 512; i < std::min(e - b, h * 512 + 512); ++i) voices[i] = learner.voices(all[b + i]);
      });
      learner.settle();
      for (std::size_t i = b; i < e && q >= 8; ++i) {
        const bool tonight = all[i].at + 1 == m.days.size();
        if (const double promise = learner.expects(all[i], voices[i - b]); promise > 0 && (tonight || std::isfinite(all[i].night)))
          out.push_back({all[i].share, all[i].at, promise, all[i].night, tonight ? learner.why(all[i]) : ""});
      }
      for (std::size_t i = b; i < e; ++i)
        if (std::isfinite(all[i].made)) learner.judge(voices[i - b], all[i].made);
    }
    std::vector<std::vector<const Sentence*>> of(m.lines.size());
    for (std::size_t i = b; i < e; ++i)
      if (std::isfinite(all[i].made)) of[all[i].share].push_back(&all[i]);
    learner.hear(of);
    b = e;
  }
  return out;
}

// --- its costs, and whether an order fits ------------------------------------------------------------------------------
// The ASX's smallest price step: no spread is narrower.
inline double tick(const std::string& ticker, double price) { return ticker.rfind("ASX:", 0) != 0 ? 0.0 : price < 0.1 ? 0.001 : price < 2 ? 0.005 : 0.01; }
// Each share's quoted spread: measured at IBKR, or the median of the 15 measured ones that trade the most like it.
inline std::vector<double> spreadsOf(const Board& m, const Costs& costs) {
  const auto usual = [&](const Line& l) {
    std::vector<double> v;
    for (std::size_t d = l.value.size() > 120 ? l.value.size() - 120 : 0; d < l.value.size(); ++d)
      if (l.value[d] > 0) v.push_back(l.value[d]);
    return std::log(v.empty() ? 1.0 : 1 + near::median(std::move(v)));
  };
  std::vector<std::pair<double, double>> known;  // how much it trades, its spread
  for (const auto& l : m.lines)
    if (const auto s = costs.spread.find(l.ticker); s != costs.spread.end()) known.push_back({usual(l), s->second});
  std::vector<double> out;
  for (const auto& l : m.lines) {
    if (const auto s = costs.spread.find(l.ticker); s != costs.spread.end() || known.size() < 15) {
      out.push_back(s != costs.spread.end() ? s->second : costs.spreadOther);
      continue;
    }
    const double size = usual(l);
    std::partial_sort(known.begin(), known.begin() + 15, known.end(), [&](const auto& a, const auto& b) { return std::fabs(a.first - size) < std::fabs(b.first - size); });
    std::vector<double> like;
    for (std::size_t i = 0; i < 15; ++i) like.push_back(known[i].second);
    out.push_back(near::median(std::move(like)));
  }
  return out;
}
// A share's sessions on its 5-minute bars, where an order goes in (empty: it has none, so it is never traded; NAN: none that day).
struct Seen {
  std::vector<float> traded;  // around the opening auction or in the minutes before the close, the less of the two
  std::vector<float> paid;    // the last price before the buy, as a part of the session's close
};
inline std::vector<Seen> seenAt(const Board& m, const std::string& market, const std::string& intraday, double unit, const std::set<std::size_t>& shares) {
  std::vector<Seen> out(m.lines.size());
  const std::vector<std::size_t> in(shares.begin(), shares.end());
  const auto& close = near::times().at(market);
  near::inParallel(in.size(), [&](std::size_t i) {
    const std::string dir = opening::folderOf(intraday, market, m.lines[in[i]].ticker);
    if (dir.empty()) return;
    const auto days = opening::loadBars(dir);
    Seen& seen = out[in[i]];
    seen.traded.assign(m.days.size(), NAN), seen.paid = seen.traded;
    for (std::size_t d = 0; d < m.days.size(); ++d) {
      const auto bars = days.find(near::dateOf(m.days[d]));
      if (bars == days.end() || bars->second.empty()) continue;
      double first = 0, late = 0, last = NAN;
      for (const auto& b : bars->second) {
        if (b.minute < bars->second.front().minute + 5) first += b.c * b.v / unit;
        if (b.minute >= close.buy - 10 && b.minute < close.buy + 5) late += b.c * b.v / unit;
        if (b.minute < close.buy) last = b.c;
      }
      seen.traded[d] = float(std::min(first, late));
      if (const double part = last / unit / m.lines[in[i]].price[d]; std::fabs(part - 1) < 0.1) seen.paid[d] = float(part);
    }
  });
  return out;
}
// The most an order may be: a fifth of what the share usually trades there (its last 20 sessions); none: not known.
inline std::optional<double> roomOf(const std::vector<float>& traded, std::size_t at) {
  std::vector<double> v;
  for (std::size_t d = std::min(at + 1, traded.size()); d-- > 0 && d + 20 > at;)
    if (std::isfinite(traded[d])) v.push_back(traded[d]);
  return v.size() < 10 ? std::nullopt : std::optional(near::median(std::move(v)) / 5);
}

// --- the test ---------------------------------------------------------------------------------------------------------
struct Trade {
  std::size_t bought, sold;  // the session near whose close it was bought, and the one it was sold at the open of
  std::size_t share;
  double before, after;
  bool real;  // on its 5-minute bars: an order fitted, at the price then
};
struct Test {
  double order = 0;
  std::size_t slots = 1;
  double least = 0;  // the least promise after costs bought now: the surest of kLeast on the trades before
  std::vector<Trade> trades;
  std::map<int, double> record(const Board& m) const {  // each session's result, a part of the market's money, from the first buy on
    std::map<int, double> r;
    for (std::size_t d = trades.empty() ? m.days.size() : trades.front().bought; d < m.days.size(); ++d) r[m.days[d]] = 0;
    for (const auto& t : trades) r[m.days[t.sold]] += t.after / double(slots);
    return r;
  }
};
struct Priced {  // an offer after its costs at the order's value
  const Offer* offer;
  double cost, after;
};
struct Shop {
  const Board& m;
  const Costs& costs;
  std::vector<double> spread;
  std::vector<Seen> seen;
  // What an offer's night made: from the price ten minutes before the close, where the 5-minute bars have it, else the close.
  double night(const Offer& o) const {
    const auto& paid = seen[o.share].paid;
    return std::isfinite(paid[o.at + 1]) ? (1 + o.night) / paid[o.at + 1] - 1 : o.night;
  }
  bool real(const Offer& o) const { return std::isfinite(seen[o.share].paid[o.at + 1]) && roomOf(seen[o.share].traded, o.at); }
  // A share's night after session `at`, for an order: bought across half the spread, sold in an auction without one.
  double costOf(std::size_t share, std::size_t at, double order) const {
    const Line& l = m.lines[share];
    return costs.roundTrip(order, l.ticker, l.price[at]) - costs.spreadOf(l.ticker) + std::max(spread[share], tick(l.ticker, l.price[at]) / l.price[at]) / 2;
  }
  // `known`: only where its 5-minute bars show that the order fits; else a session older than the bars counts too.
  bool fits(std::size_t share, std::size_t at, double order, bool known) const {
    if (m.lines[share].price[at] > order) return false;
    const auto room = roomOf(seen[share].traded, at);
    return room ? *room >= order : !known;
  }
  // An evening's offers, the best after their costs first.
  std::vector<Priced> priced(const std::vector<Offer>& offers, std::size_t from, std::size_t to, double order, bool known) const {
    std::vector<Priced> out;
    for (std::size_t i = from; i < to; ++i) {
      const Offer& o = offers[i];
      if (seen[o.share].traded.empty()) continue;
      const double cost = costOf(o.share, o.at, order);
      if (o.promise > cost && fits(o.share, o.at, order, known)) out.push_back({&o, cost, o.promise - cost});
    }
    std::stable_sort(out.begin(), out.end(), [](const Priced& a, const Priced& b) { return a.after > b.after; });
    return out;
  }
};
inline Test tested(const Shop& shop, const std::vector<Offer>& offers, double order, std::size_t slots) {
  Test t{order, slots, 0, {}};
  std::array<std::array<double, 3>, kLeast.size()> made{};  // at each least promise: trades, their sum, their squares
  int learnt = 0;
  for (std::size_t b = 0, e = 0; b < offers.size(); b = e) {
    while (e < offers.size() && offers[e].at == offers[b].at) ++e;
    if (const int quarter = near::weekOf(shop.m.days[offers[b].at]) / kQuarter; quarter != learnt) {
      learnt = quarter;
      double sure = 0;
      for (std::size_t k = 0; k < kLeast.size(); ++k)
        if (const auto& [n, sum, squares] = made[k]; n >= double(kEnough) && sum / std::sqrt(squares) > sure) sure = sum / std::sqrt(squares), t.least = kLeast[k];
    }
    const std::size_t at = offers[b].at;
    if (at + 2 >= shop.m.days.size()) break;
    const auto list = shop.priced(offers, b, e, order, false);
    for (std::size_t i = 0; i < std::min(list.size(), kPicks); ++i) {
      const auto& [o, cost, after] = list[i];
      const double gross = shop.night(*o), net = gross - cost;
      for (std::size_t k = 0; k < kLeast.size() && after > kLeast[k]; ++k) made[k][0] += 1, made[k][1] += net, made[k][2] += net * net;
      if (i < slots && after > t.least) t.trades.push_back({at + 1, at + 2, o->share, gross, net, shop.real(*o)});
    }
  }
  return t;
}

// --- the evening's book (orders/<MARKET>-night.json) --------------------------------------------------------------------
struct Pick {
  std::string ticker;
  double promise, cost;  // after its costs; the costs
  std::string why;       // its template that says the most for it
};
// Another reader's share, and what its next night should make before its costs.
struct Alike {
  std::size_t share;
  double promise;
};
// The shares to buy after the last session, the best first: every one that should gain after its costs, of this learner's
// offers and of the `alike`.
inline std::vector<Pick> picksOf(const Shop& shop, const std::vector<Offer>& offers, const std::vector<Alike>& alike, double order) {
  const std::size_t last = shop.m.days.size() - 1;
  std::size_t from = offers.size();
  while (from > 0 && offers[from - 1].at == last) --from;
  std::vector<Pick> out;
  for (const auto& p : shop.priced(offers, from, offers.size(), order, true)) out.push_back({shop.m.lines[p.offer->share].ticker, p.after, p.cost, p.offer->why});
  for (const auto& x : alike) {
    const std::string& ticker = shop.m.lines[x.share].ticker;
    const double cost = shop.costOf(x.share, last, order);
    if (x.promise > cost && shop.fits(x.share, last, order, true) && std::none_of(out.begin(), out.end(), [&](const Pick& p) { return p.ticker == ticker; }))
      out.push_back({ticker, x.promise - cost, cost, "moves like shares that rose at night"});
  }
  std::stable_sort(out.begin(), out.end(), [](const Pick& x, const Pick& y) { return x.promise > y.promise; });
  if (out.size() > 2 * kPicks) out.resize(2 * kPicks);
  return out;
}
struct Book {
  std::string asOf;  // the session it was made after
  double order = 0;
  std::size_t slots = kPicks;
  bool cfd = false;         // bought as IBKR's CFDs on the shares
  std::string probe;        // the share that trades the most: what IBKR takes is asked on it while nothing is picked
  std::vector<Pick> picks;  // the best first, some more than the slots: one may not trade
  nlohmann::ordered_json test;
  nlohmann::ordered_json json() const {
    auto list = nlohmann::ordered_json::array();
    for (const auto& p : picks) list.push_back({{"ticker", p.ticker}, {"promise", p.promise}, {"cost", p.cost}, {"why", p.why}});
    return {{"asOf", asOf}, {"order", order}, {"slots", slots}, {"cfd", cfd}, {"probe", probe}, {"test", test}, {"picks", std::move(list)}};
  }
};
// The market's book after its last session. `most`: the most one order may be; `moneyFor`: the market's money on its
// test's record (the account's split). A share counts when it trades 60 such orders a session. Picked: every share that
// should gain after its costs, this learner's and the `patterns`' (the behaviour templates' file: bars/templates.synaptic),
// the best first. The test buys as the learnt least and the market's money have it.
inline Book evening(const std::string& market, const std::vector<std::string>& exchanges, const std::filesystem::path& store, const std::string& intraday, const Costs& costs, double most,
                    const std::function<double(const std::map<int, double>&)>& moneyFor, const nlohmann::ordered_json& patterns) {
  const double unit = market == "UK" ? 100 : 1;
  const Board m = boardOf(near::barsOf(store, market, exchanges, "2016"), unit);
  if (m.days.size() <= kBack) throw std::runtime_error("no bars of " + market);
  const auto offers = offersOf(m, sentencesOf(m, 60 * most));
  std::set<std::size_t> offered;
  for (const auto& o : offers) offered.insert(o.share);
  std::vector<Alike> alike;
  if (patterns.is_object() && patterns.value("asOf", std::string()) == near::dateOf(m.days.back()))
    for (const auto& p : patterns.at("next"))
      for (std::size_t i = 0; i < m.lines.size(); ++i)
        if (m.lines[i].ticker == p.at("ticker") && m.lines[i].open.back() != 0) alike.push_back({i, p.at("promise").get<double>() + p.at("cost").get<double>()}), offered.insert(i);
  const Shop shop{m, costs, spreadsOf(m, costs), seenAt(m, market, intraday, unit, offered)};
  Test t;
  double money = moneyFor({});
  for (int round = 0; round < 3; ++round) {  // tested again on the money its record earns it, while that moves by a tenth
    const double order = std::min(money, most);
    t = tested(shop, offers, order, std::clamp<std::size_t>(std::size_t(money / order + 0.01), 1, kPicks));
    const double earned = moneyFor(t.record(m));
    if (std::fabs(earned / money - 1) < 0.1) break;
    money = earned;
  }
  const auto busiest = std::max_element(m.lines.begin(), m.lines.end(), [](const Line& x, const Line& y) { return x.value.back() < y.value.back(); });
  Book b{near::dateOf(m.days.back()), t.order, kPicks, costs.cfd, busiest->ticker, {}, {}};
  b.picks = picksOf(shop, offers, alike, t.order);

  // results only: no prices
  struct Sum {
    int n = 0, won = 0;
    double before = 0, after = 0;
    void add(const Trade& x) { ++n, won += x.after > 0, before += x.before, after += x.after; }
    nlohmann::ordered_json json(const char* what, const std::string& name) const { return {{what, name}, {"bought", n}, {"won", won}, {"before", before / std::max(1, n)}, {"after", after / std::max(1, n)}}; }
  };
  Sum all, real;  // the whole test, and its trades on 5-minute bars: it pays when both made money
  std::map<std::string, Sum> years, shares;
  for (const auto& x : t.trades) {
    if (x.real) real.add(x);
    all.add(x), years[near::dateOf(m.days[x.bought]).substr(0, 4)].add(x), shares[m.lines[x.share].ticker].add(x);
  }
  b.test = all.json("market", market);
  b.test.update({{"asOf", b.asOf}, {"real", real.json("to", b.asOf)}, {"pays", all.after > 0 && real.after > 0}, {"order", t.order}, {"least", t.least}, {"sessions", t.record(m).size()}});
  for (const auto& [d, x] : t.record(m)) b.test["record"][near::dateOf(d)] = std::round(x * 1e6) / 1e6;
  for (const auto& [y, v] : years) b.test["years"].push_back(v.json("year", y));
  std::vector<std::pair<std::string, Sum>> by(shares.begin(), shares.end());
  std::stable_sort(by.begin(), by.end(), [](const auto& x, const auto& y) { return x.second.n > y.second.n; });
  for (std::size_t i = 0; i < std::min<std::size_t>(20, by.size()); ++i) b.test["shares"].push_back(by[i].second.json("ticker", by[i].first));
  for (std::size_t k = t.trades.size() - std::min(near::kLast, t.trades.size()); k < t.trades.size(); ++k)
    b.test["last"].push_back({{"bought", near::dateOf(m.days[t.trades[k].bought])}, {"sold", near::dateOf(m.days[t.trades[k].sold])}, {"ticker", m.lines[t.trades[k].share].ticker}, {"after", t.trades[k].after}});
  return b;
}

}  // namespace night
