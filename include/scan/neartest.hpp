// The evening's part of the near-close buys (ofm_scan near): every market's daily bars teach the models, a market's own
// 5-minute bars test them. Each day is judged by models taught only on the weeks before it, on the price IBKR's delayed
// data shows, bought at the prices traded in the market's last minutes.
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <random>
#include <thread>
#include <utility>

#include "eod/common.hpp"
#include "scan/near.hpp"
#include "scan/opening.hpp"
#include "strategy/costs.hpp"

namespace near {

inline void inParallel(std::size_t n, const std::function<void(std::size_t)>& f) {
  std::atomic<std::size_t> next{0};
  std::vector<std::thread> workers;
  for (unsigned w = std::max(1u, std::thread::hardware_concurrency()); w > 0; --w)
    workers.emplace_back([&] {
      for (std::size_t k; (k = next++) < n;) f(k);
    });
  for (auto& w : workers) w.join();
}
inline int dayOf(const std::string& date) { return int(eod::parseDay(date) / 86400); }
inline std::string dateOf(int day) { return eod::ymd(std::time_t(day) * 86400); }

// The markets that teach: the exchanges traded in each ("" all) and the least a share trades a session to count.
struct Teacher {
  std::string market;
  std::vector<std::string> exchanges;
  double least;
};
inline const std::vector<Teacher>& teachers() {
  static const std::vector<Teacher> t{{"US", {}, 2e6}, {"UK", {}, 1e5}, {"EU", {"AMS", "FRA"}, 2e5}, {"APAC", {"ASX", "SGX"}, 1.5e5}};  // the UK's in pence, as its bars
  return t;
}
inline constexpr double kOrder = 5000;  // an order's value in the tests, as every scan's

struct Share {
  std::string ticker;
  std::vector<Bar> bars;
  double cost = 0;  // its round trip, a part of an order of kOrder
};
struct Market {
  double least = 0;
  std::vector<Share> shares;
  std::map<int, std::pair<double, double>> moved;  // the session's median move; the 5 sessions' before it
};
inline Market load(const std::filesystem::path& store, const Teacher& t, const Costs& costs) {
  std::map<std::string, std::vector<Bar>> bars;
  std::vector<std::filesystem::path> months;
  for (const auto& e : std::filesystem::directory_iterator(store / "ibkr" / t.market / "daily"))
    if (e.path().extension() == ".csv" && e.path().filename().string() >= "2018") months.push_back(e.path());
  std::sort(months.begin(), months.end());
  for (const auto& path : months) {
    std::ifstream in(path);
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      const auto c = eod::split(l, ',');
      if (c.size() < 7 || c[0].size() < 10) continue;
      const auto traded = [&](const std::string& ex) { return c[1].rfind(ex + ":", 0) == 0; };
      if (!t.exchanges.empty() && std::none_of(t.exchanges.begin(), t.exchanges.end(), traded)) continue;
      const Bar b{dayOf(c[0].substr(0, 10)), std::atof(c[2].c_str()), std::atof(c[3].c_str()), std::atof(c[4].c_str()), std::atof(c[5].c_str()), std::atof(c[6].c_str())};
      if (b.open > 0 && b.close > 0) bars[c[1]].push_back(b);
    }
  }
  Market m;
  m.least = t.least;
  std::map<int, std::vector<double>> moves;
  for (auto& [ticker, v] : bars) {
    std::stable_sort(v.begin(), v.end(), [](const Bar& a, const Bar& b) { return a.day < b.day; });
    v.erase(std::unique(v.begin(), v.end(), [](const Bar& a, const Bar& b) { return a.day == b.day; }), v.end());
    for (std::size_t i = 1; i < v.size(); ++i)
      if (const double r = std::log(v[i].close / v[i - 1].close); std::fabs(r) < 0.3) moves[v[i].day].push_back(r);
    if (v.size() <= std::size_t(kPast)) continue;
    const double cost = costs.roundTrip(kOrder, ticker, v.back().close / (t.market == "UK" ? 100 : 1));
    m.shares.push_back({ticker, std::move(v), cost});
  }
  std::vector<double> last;
  for (auto& [day, x] : moves) {
    double before = 0;
    for (std::size_t k = last.size() > 5 ? last.size() - 5 : 0; k < last.size(); ++k) before += last[k];
    last.push_back(median(std::move(x)));
    m.moved[day] = {last.back(), before};
  }
  return m;
}

// The sessions left in bar i's week after it, as the bars tell (0: its week's last, or the week not over: no trade).
inline int sessionsAfter(const std::vector<Bar>& v, std::size_t i) {
  std::size_t k = i + 1;
  while (k < v.size() && weekOf(v[k].day) == weekOf(v[i].day)) ++k;
  return k < v.size() ? int(k - i - 1) : 0;
}
// A share's past before bar i when it is one to trade: whole weeks' prices without a jump, enough traded, its costs under
// 0.6 of a session's volatility.
inline std::optional<Past> tradable(const Market& m, const Share& s, std::size_t i) {
  if (i < std::size_t(kPast) || !(s.bars[i].volume > 0)) return std::nullopt;
  for (int k = sessionsAfter(s.bars, i); k > 0; --k)
    if (std::fabs(std::log(s.bars[i + std::size_t(k)].open / s.bars[i + std::size_t(k) - 1].close)) >= 0.5) return std::nullopt;
  const auto past = pastOf(&s.bars[i]);
  return past && past->value >= m.least && s.cost <= 0.6 * std::sqrt(past->squares / 19) ? past : std::nullopt;
}

// --- the lessons -----------------------------------------------------------------------------------------------------
struct Lesson {
  int week;
  Traits f;
  float gain;  // by the week's last close, in its volatility
};
inline std::vector<Lesson> lessonsOf(const Market& m) {
  std::vector<std::vector<Lesson>> each(m.shares.size());
  inParallel(each.size(), [&](std::size_t k) {
    const Share& s = m.shares[k];
    for (std::size_t i = std::size_t(kPast); i < s.bars.size(); ++i) {
      const int n = sessionsAfter(s.bars, i);
      if (!n) continue;
      const auto past = tradable(m, s, i);
      const auto& [market, before] = m.moved.at(s.bars[i].day);
      const auto seen = past ? see(*past, s.bars[i], market, before) : std::nullopt;
      if (seen) each[k].push_back({weekOf(s.bars[i].day), seen->f, float(std::clamp((s.bars[i + std::size_t(n)].close / s.bars[i].close - 1) / seen->vol, -4.0, 4.0))});
    }
  });
  std::vector<Lesson> all;
  for (const auto& x : each) all.insert(all.end(), x.begin(), x.end());
  return all;
}
// The models taught on the weeks before `week`, each on six tenths of them drawn by its own seed.
inline constexpr std::size_t kModels = 8;
inline Model taught(const std::vector<Lesson>& lessons, int week, std::size_t seed) {
  std::vector<const Traits*> x;
  std::vector<float> y;
  std::vector<char> drawn(static_cast<std::size_t>(week));
  std::mt19937_64 rng(seed + 1);
  for (char& w : drawn) w = rng() % 10 < 6;
  for (const auto& l : lessons)
    if (l.week < week && drawn[std::size_t(l.week)]) x.push_back(&l.f), y.push_back(l.gain);
  Model m;
  if (x.size() >= 5000) m.fit(x, std::move(y));
  return m;
}

// --- the test --------------------------------------------------------------------------------------------------------
struct Trade {
  int day, sold;  // bought near this day's close; the day it was sold
  std::string ticker;
  double before, after;  // what it made, before and after its costs
};
struct Test {
  std::vector<Trade> trades;
  Limits limits = kLimits[1];  // those that made most of the picks before (200 at least)
  int days = 0;                // the sessions judged
};
// A share-day as the bridge would have seen it: the price kDelay minutes before the buy, and the average price traded in
// the buy's minutes.
struct Quoted {
  std::size_t share, bar;
  Past past;
  Bar now;
  double paid;
};
inline std::map<int, std::vector<Quoted>> quotedDays(const Market& m, const std::string& market, const std::string& intraday) {
  const Times at = times().at(market);
  std::vector<std::vector<Quoted>> each(m.shares.size());
  inParallel(each.size(), [&](std::size_t k) {
    const Share& s = m.shares[k];
    const std::string dir = opening::folderOf(intraday, market, s.ticker);
    if (dir.empty()) return;
    const auto days = opening::loadBars(dir);
    for (std::size_t i = std::size_t(kPast); i < s.bars.size(); ++i) {
      const auto d = sessionsAfter(s.bars, i) ? days.find(dateOf(s.bars[i].day)) : days.end();
      if (d == days.end()) continue;
      Bar now{s.bars[i].day, s.bars[i].open, 0, INFINITY, 0, 0};
      double value = 0, volume = 0;
      for (const auto& b : d->second) {
        if (!(b.v > 0)) continue;
        if (b.minute + 5 <= at.buy - kDelay) now.close = b.c, now.high = std::max(now.high, b.h), now.low = std::min(now.low, b.l);
        if (b.minute >= at.buy && b.minute < at.buy + at.last) value += (b.o + b.h + b.l + b.c) / 4 * b.v, volume += b.v;
      }
      if (!(now.close > 0 && volume > 0) || std::fabs(std::log(now.close / s.bars[i].close)) > 0.2) continue;
      if (const auto past = tradable(m, s, i)) each[k].push_back({k, i, *past, now, value / volume});
    }
  });
  std::map<int, std::vector<Quoted>> out;
  for (auto& x : each)
    for (auto& q : x) out[q.now.day].push_back(std::move(q));
  return out;
}

inline Test tested(const Market& m, const std::map<int, std::vector<Quoted>>& days, const std::vector<Lesson>& lessons, std::size_t perDay = 1) {
  constexpr std::size_t kSessions = 42;  // the models taught again
  std::vector<int> dates;
  for (const auto& [d, q] : days) dates.push_back(d);
  const std::size_t spans = (dates.size() + kSessions - 1) / kSessions;
  std::vector<Models> models(spans);
  for (auto& x : models) x.each.resize(kModels);
  inParallel(spans * kModels, [&](std::size_t k) { models[k / kModels].each[k % kModels] = taught(lessons, weekOf(dates[k / kModels * kSessions]), k % kModels); });

  Test out;
  out.days = int(dates.size());
  std::array<std::pair<double, int>, kLimits.size()> made{};         // each limits' results over the picks of the weeks before
  std::vector<std::array<double, kLimits.size()>> week;              // this week's
  std::vector<std::string> bought;                                   // this week's shares: a share once a week
  for (std::size_t t = 0; t < dates.size(); ++t) {
    if (t && weekOf(dates[t]) != weekOf(dates[t - 1])) {
      for (const auto& r : week)
        for (std::size_t l = 0; l < kLimits.size(); ++l) made[l].first += r[l], made[l].second++;
      week.clear(), bought.clear();
      if (made[0].second >= 200)
        out.limits = kLimits[std::size_t(std::max_element(made.begin(), made.end(), [](const auto& a, const auto& b) { return a.first < b.first; }) - made.begin())];
    }
    const auto& quoted = days.at(dates[t]);
    std::vector<Offer> offers;
    for (const auto& q : quoted) offers.push_back({&q.past, q.now, m.shares[q.share].cost});
    const auto picks = rank(models[t / kSessions], offers, m.moved.at(dates[t]).second);
    std::size_t buys = 0;
    for (std::size_t p = 0; p < picks.size() && (p < 10 || buys < perDay); ++p) {
      const Quoted& q = quoted[picks[p].offer];
      const Share& s = m.shares[q.share];
      const Bar* after = &s.bars[q.bar + 1];
      const int n = sessionsAfter(s.bars, q.bar);
      if (p < 10) {
        auto& r = week.emplace_back();
        for (std::size_t l = 0; l < kLimits.size(); ++l) r[l] = heldTo(after, n, q.paid, picks[p].vol, kLimits[l]).made;
      }
      if (buys == perDay || std::find(bought.begin(), bought.end(), s.ticker) != bought.end()) continue;
      const Held h = heldTo(after, n, q.paid, picks[p].vol, out.limits);
      out.trades.push_back({dates[t], after[h.sessions - 1].day, s.ticker, h.made, h.made - s.cost});
      bought.push_back(s.ticker), ++buys;
    }
  }
  return out;
}

}  // namespace near
