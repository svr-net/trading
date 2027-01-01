// The evening's part of the near-close buys (ofm_scan near): every market's daily bars teach the models, a market's own
// 5-minute bars test them. Each day is judged by models taught only on the weeks before it, on the price IBKR's delayed
// data shows, bought at the prices traded in the market's last minutes.
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <numeric>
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
inline constexpr std::size_t kLast = 20;  // a test's latest trades, listed on the page (the night trades' too)
inline constexpr double kOrder = 5000;  // an order's value where the market's money is not known, as every scan's

struct Share {
  std::string ticker;
  std::vector<Bar> bars;
  double cost = 0;  // its round trip, a part of an order of kOrder
};
struct Market {
  double least = 0, unit = 1;  // the least a share trades a session; its prices' unit (the UK's in pence)
  std::vector<Share> shares;
  std::map<int, std::pair<double, double>> moved;  // the session's median move; the 5 sessions' before it
  std::map<int, bool> under;  // only bought under a fund's average (underAverage): its sessions; none: bought any day
  bool open(int day) const {  // to a buy that day, as known the evening before
    const auto d = under.lower_bound(day);
    return under.empty() || (d != under.begin() && std::prev(d)->second);
  }
};
// A market's daily bars since a year, by share: those of the exchanges asked (none: all).
inline std::map<std::string, std::vector<Bar>> barsOf(const std::filesystem::path& store, const std::string& market, const std::vector<std::string>& exchanges, const std::string& since = "2018") {
  std::map<std::string, std::vector<Bar>> bars;
  std::vector<std::filesystem::path> months;
  for (const auto& e : std::filesystem::directory_iterator(store / "ibkr" / market / "daily"))
    if (e.path().extension() == ".csv" && e.path().filename().string() >= since) months.push_back(e.path());
  std::sort(months.begin(), months.end());
  for (const auto& path : months) {
    std::ifstream in(path);
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      const auto c = eod::split(l, ',');
      if (c.size() < 7 || c[0].size() < 10) continue;
      const auto traded = [&](const std::string& ex) { return c[1].rfind(ex + ":", 0) == 0; };
      if (!exchanges.empty() && std::none_of(exchanges.begin(), exchanges.end(), traded)) continue;
      const Bar b{dayOf(c[0].substr(0, 10)), std::atof(c[2].c_str()), std::atof(c[3].c_str()), std::atof(c[4].c_str()), std::atof(c[5].c_str()), std::atof(c[6].c_str())};
      if (b.open > 0 && b.close > 0) bars[c[1]].push_back(b);
    }
  }
  for (auto& [ticker, v] : bars) {
    std::stable_sort(v.begin(), v.end(), [](const Bar& a, const Bar& b) { return a.day < b.day; });
    v.erase(std::unique(v.begin(), v.end(), [](const Bar& a, const Bar& b) { return a.day == b.day; }), v.end());
  }
  return bars;
}
// The sessions of an index fund (the INDEX market's) that ended under the average close of its last kPast.
inline std::map<int, bool> underAverage(const std::filesystem::path& store, const std::string& fund) {
  std::map<int, bool> under;
  const auto bars = barsOf(store, "INDEX", {fund.substr(0, fund.find(':'))});
  if (const auto f = bars.find(fund); f != bars.end())
    for (std::size_t k = std::size_t(kPast); k <= f->second.size(); ++k) {
      const Bar* end = f->second.data() + k;
      under[end[-1].day] = end[-1].close < std::accumulate(end - kPast, end, 0.0, [](double sum, const Bar& b) { return sum + b.close; }) / kPast;
    }
  return under;
}
inline Market load(const std::filesystem::path& store, const Teacher& t, const Costs& costs) {
  auto bars = barsOf(store, t.market, t.exchanges);
  Market m;
  m.least = t.least, m.unit = t.market == "UK" ? 100 : 1;
  std::map<int, std::vector<double>> moves;
  for (auto& [ticker, v] : bars) {
    for (std::size_t i = 1; i < v.size(); ++i)
      if (const double r = std::log(v[i].close / v[i - 1].close); std::fabs(r) < 0.3) moves[v[i].day].push_back(r);
    if (v.size() <= std::size_t(kPast)) continue;
    const double cost = costs.roundTrip(kOrder, ticker, v.back().close / m.unit);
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
// A share's past before bar i when it is one to trade: enough traded, its costs under 0.6 of a session's volatility.
inline bool pays(const Past& past, double cost) { return cost <= 0.6 * std::sqrt(past.squares / 19); }
inline std::optional<Past> pastTo(const Market& m, const Share& s, std::size_t i) {
  const auto past = i >= std::size_t(kPast) ? pastOf(s.bars.data() + i) : std::nullopt;
  return past && past->value >= m.least && pays(*past, s.cost) ? past : std::nullopt;
}
// The same for a trade at bar i: traded that day, its week's prices without a jump.
inline std::optional<Past> tradable(const Market& m, const Share& s, std::size_t i) {
  if (!(s.bars[i].volume > 0)) return std::nullopt;
  for (int k = sessionsAfter(s.bars, i); k > 0; --k)
    if (std::fabs(std::log(s.bars[i + std::size_t(k)].open / s.bars[i + std::size_t(k) - 1].close)) >= 0.5) return std::nullopt;
  return pastTo(m, s, i);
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
  double part;           // of a position's money (partOf)
};
// The market's money spread over its positions: an order's value and each share's round trip at it.
struct Spread {
  int slots = kSlots;
  double order = kOrder;
  std::vector<double> cost;
  const Costs* costs = nullptr;
};
inline Spread spreadOver(const Market& m, const Costs& costs, double money, int slots) {
  Spread s{slots, money / slots, {}, &costs};
  for (const auto& x : m.shares) s.cost.push_back(costs.roundTrip(s.order, x.ticker, x.bars.back().close / m.unit));
  return s;
}
inline constexpr std::size_t kEnough = 200;  // the least past trades a choice of the test rests on
struct Test {
  std::vector<Trade> trades;
  Limits limits = kLimits[1];  // those that made most of the picks before
  int days = 0;                // the sessions judged
  Spread spread;
  std::map<int, double> record(const Market& m) const {  // each session's result after costs, a part of the market's money, from the first buy on
    std::map<int, double> r;
    if (!trades.empty())
      for (auto d = m.moved.find(trades.front().day); d != m.moved.end(); ++d) r[d->first] = 0;
    for (const auto& t : trades) r[t.sold] += t.part * t.after / spread.slots;
    return r;
  }
  double sure(const Market& m) const {  // what it made over how much it swung on the way; too few trades: least of all
    if (trades.size() < kEnough) return -INFINITY;
    double sum = 0, squares = 1e-12;
    for (const auto& [d, x] : record(m)) sum += x, squares += x * x;
    return sum / std::sqrt(squares);
  }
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

inline constexpr std::size_t kSessions = 42;  // the models taught again
inline std::vector<Models> taughtFor(const std::map<int, std::vector<Quoted>>& days, const std::vector<Lesson>& lessons) {
  std::vector<int> dates;
  for (const auto& [d, q] : days) dates.push_back(d);
  const std::size_t spans = (dates.size() + kSessions - 1) / kSessions;
  std::vector<Models> models(spans);
  for (auto& x : models) x.each.resize(kModels);
  inParallel(spans * kModels, [&](std::size_t k) { models[k / kModels].each[k % kModels] = taught(lessons, weekOf(dates[k / kModels * kSessions]), k % kModels); });
  return models;
}
inline Test tested(const Market& m, const std::map<int, std::vector<Quoted>>& days, const std::vector<Models>& models, Spread spread) {
  std::vector<int> dates;
  for (const auto& [d, q] : days) dates.push_back(d);
  Test out;
  out.days = int(dates.size()), out.spread = std::move(spread);
  const auto& [slots, order, cost, costs] = out.spread;
  std::array<std::pair<double, std::size_t>, kLimits.size()> made{};         // each limits' results over the picks of the weeks before
  std::vector<std::array<double, kLimits.size()>> week;              // this week's
  std::vector<std::string> bought;                                   // this week's shares: a share once a week
  for (std::size_t t = 0; t < dates.size(); ++t) {
    if (t && weekOf(dates[t]) != weekOf(dates[t - 1])) {
      for (const auto& r : week)
        for (std::size_t l = 0; l < kLimits.size(); ++l) made[l].first += r[l], made[l].second++;
      week.clear(), bought.clear();
      if (made[0].second >= kEnough)
        out.limits = kLimits[std::size_t(std::max_element(made.begin(), made.end(), [](const auto& a, const auto& b) { return a.first < b.first; }) - made.begin())];
    }
    const auto& quoted = days.at(dates[t]);
    std::vector<Offer> offers;
    std::vector<const Quoted*> of;
    for (const auto& q : quoted)
      if (pays(q.past, cost[q.share])) offers.push_back({&q.past, q.now, cost[q.share]}), of.push_back(&q);
    const auto picks = rank(models[t / kSessions], offers, m.moved.at(dates[t]).second);
    bool buys = m.open(dates[t]) && std::count_if(out.trades.begin(), out.trades.end(), [&](const Trade& x) { return x.sold > dates[t]; }) < slots;  // one a day, into a free slot
    for (std::size_t p = 0; p < picks.size() && (p < 10 || buys); ++p) {
      const Quoted& q = *of[picks[p].offer];
      const Share& s = m.shares[q.share];
      const Bar* after = &s.bars[q.bar + 1];
      const int n = sessionsAfter(s.bars, q.bar);
      if (p < 10) {
        auto& r = week.emplace_back();
        for (std::size_t l = 0; l < kLimits.size(); ++l) r[l] = heldTo(after, n, q.paid, picks[p].vol, kLimits[l]).made;
      }
      const double value = order * partOf(picks[p].vol);
      if (!buys || q.paid > value * m.unit || std::find(bought.begin(), bought.end(), s.ticker) != bought.end()) continue;
      const Held h = heldTo(after, n, q.paid, picks[p].vol, out.limits);
      out.trades.push_back({dates[t], after[h.sessions - 1].day, s.ticker, h.made, h.made - costs->roundTrip(value, s.ticker, q.paid / m.unit), value / order});
      bought.push_back(s.ticker), buys = false;
    }
  }
  return out;
}

// --- the evening ------------------------------------------------------------------------------------------------------
// The market's book for its next near-close buy: its money (`moneyFor` its test's record, the account's split) spread over
// as many positions as its test made the surest money with (the most while it has few trades), the limits that test ends on, the models taught on every week so far and the
// shares to rank. `fund`: it buys only while this index fund is under its average ("": any day).
inline Book evening(const std::string& market, const std::string& fund, const std::filesystem::path& store, const std::string& intraday, const std::function<Costs(const std::string&)>& costs,
                    const std::function<double(const std::map<int, double>&)>& moneyFor) {
  Market own;
  std::vector<Lesson> lessons;
  for (const auto& t : teachers()) {
    Market m = load(store, t, costs(t.market));
    const auto l = lessonsOf(m);
    lessons.insert(lessons.end(), l.begin(), l.end());
    if (t.market == market) own = std::move(m);
  }
  if (own.moved.empty()) throw std::runtime_error("no bars of " + market);
  const int last = own.moved.rbegin()->first;
  if (!fund.empty() && ((own.under = underAverage(store, fund)).empty() || own.under.rbegin()->first < last - 5)) throw std::runtime_error("no recent bars of " + fund);
  const auto days = quotedDays(own, market, intraday);
  const auto models = taughtFor(days, lessons);
  const Costs own1 = costs(market);
  Test t;
  double money = moneyFor({});
  for (int round = 0; round < 3; ++round) {  // tested again on the money its record earns it, while that moves by a tenth
    std::array<Test, 3> tests;
    inParallel(tests.size(), [&](std::size_t k) { tests[k] = tested(own, days, models, spreadOver(own, own1, money, kSlots >> k)); });
    t = *std::max_element(tests.begin(), tests.end(), [&](const Test& a, const Test& b) { return a.sure(own) < b.sure(own); });
    const double earned = moneyFor(t.record(own));
    if (std::fabs(earned / money - 1) < 0.1) break;
    money = earned;
  }
  Book b;
  b.asOf = dateOf(last), b.limits = t.limits, b.slots = t.spread.slots;
  auto day = own.moved.rbegin();
  for (int k = 0; k < 5 && day != own.moved.rend(); ++k, ++day) b.market5 += day->second.first;
  b.models.each.resize(kModels);
  inParallel(kModels, [&](std::size_t k) { b.models.each[k] = taught(lessons, weekOf(last) + 1, k); });
  for (std::size_t k = 0; k < own.shares.size(); ++k)
    if (const Share& s = own.shares[k]; s.bars.back().day == last && s.bars.back().close <= t.spread.order * own.unit)
      if (const auto past = pastTo(own, s, s.bars.size()); past && pays(*past, t.spread.cost[k])) b.shares.push_back({s.ticker, *past, t.spread.cost[k]});

  double fee = 0;  // the commission an order was counted at, the shares' average
  for (const auto& x : b.shares) fee += own1.commission(t.spread.order, x.ticker, x.past.close1 / own.unit) / double(b.shares.size());

  // results only: no prices
  double before = 0, after = 0;
  int won = 0;
  std::map<std::string, std::pair<double, int>> years;
  for (const auto& x : t.trades) {
    before += x.before, after += x.after, won += x.after > 0;
    auto& y = years[dateOf(x.day).substr(0, 4)];
    y.first += x.after, ++y.second;
  }
  const double n = std::max<double>(1, double(t.trades.size()));
  b.test = {{"market", market}, {"asOf", b.asOf}, {"slots", b.slots}, {"order", t.spread.order}, {"commission", fee}, {"sessions", t.days}, {"bought", t.trades.size()}, {"won", won}, {"before", before / n}, {"after", after / n}};
  if (!fund.empty()) b.test["under"] = {{"fund", fund}, {"now", own.open(last + 1)}};
  for (const auto& [d, x] : t.record(own)) b.test["record"][dateOf(d)] = std::round(x * 1e6) / 1e6;
  for (const auto& [y, v] : years) b.test["years"].push_back({{"year", y}, {"bought", v.second}, {"after", v.first / v.second}});
  for (std::size_t k = t.trades.size() - std::min(kLast, t.trades.size()); k < t.trades.size(); ++k)
    b.test["last"].push_back({{"bought", dateOf(t.trades[k].day)}, {"sold", dateOf(t.trades[k].sold)}, {"ticker", t.trades[k].ticker}, {"after", t.trades[k].after}});
  return b;
}

}  // namespace near
