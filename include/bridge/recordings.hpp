// IBKR's bars into the store: each market's daily bars (the orders file's pool,
// kept a file a month at ibkr/<MARKET>/daily/), and the 5-minute bars (their own store svr-net/eod-intraday, <EXCHANGE>/<SYMBOL>/<yyyy-MM>.json: a
// share's months in one commit), with IBKR's pacing shared by every fetch: BARS_PARALLEL requests at once, BARS_GAP
// seconds between two requests' starts (a pacing error doubles it, at most 12; clean answers bring it back), the 5-minute
// bars INTRADAY_SPAN sessions a request (walkBack). A fetch waits while a step holds the gateway (Pause). Also the IBKR
// check (diag: the API, the account, the data) and the watchdog's ping.
// The merges, the pacing and the walk are pure and checked on their own (tests/bridge/recordings_check.cpp).
#pragma once

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <signal.h>
#include <unistd.h>

#include "bridge/book.hpp"
#include "bridge/csv.hpp"
#include "bridge/holds.hpp"
#include "bridge/ib.hpp"
#include "bridge/store.hpp"

namespace bridge::rec {

namespace fs = std::filesystem;

struct Result {
  int code = 0;
  std::string last;
};

// A market's IBKR client ids: its own ten from 17 (UK 17-26, EU 27-36, ...), one per kind of connection, so no two
// connections at once ever share one (IBKR refuses the second): +0 the steps, +1 the spreads, +2 the daily bars, +3 the
// check, +5 the leftovers, +6 the trades read, +7 the hold book, +8 the portfolio, +9 the 5-minute bars (9: the ping).
inline int clientId(const std::string& market) {
  const auto& ms = book::MARKETS;
  return 17 + 10 * int(std::find(ms.begin(), ms.end(), market) - ms.begin());
}

// A number as the store's files have it (Python's csv module's floats): a whole number with ".0", else the shortest
// form that reads back the same ("" for none).
inline std::string py(double x) {
  if (!std::isfinite(x)) return "";
  if (x == std::rint(x) && std::fabs(x) < 1e16) return std::format("{:.1f}", x);
  char buf[64];
  const auto r = std::to_chars(buf, buf + sizeof buf, x);
  std::string s(buf, r.ptr);
  if (s.find('e') != std::string::npos) s = std::format("{:f}", x), s.erase(s.find_last_not_of('0') + 1);
  return s;
}
inline std::string csvField(const std::string& s) {
  if (s.find(',') == std::string::npos && s.find('"') == std::string::npos) return s;
  std::string q = "\"";
  for (char c : s) q += c == '"' ? std::string("\"\"") : std::string(1, c);
  return q + "\"";
}
// A daily bar's date (IBKR's yyyyMMdd) as yyyy-MM-dd.
inline std::string isoDay(std::string t) {
  while (!t.empty() && std::isspace((unsigned char)t.front())) t.erase(t.begin());
  if (t.size() >= 8 && std::all_of(t.begin(), t.begin() + 8, ::isdigit)) return t.substr(0, 4) + "-" + t.substr(4, 2) + "-" + t.substr(6, 2);
  return t;
}

// --- the pause: while a step needs the gateway, a fetch starts nothing new and says so once none of its work is busy
// Shared with the container's other bridge process (BRIDGE_SHARED: a folder both see; the trading bridge and the data
// bridge): a step's hold seen by the other's fetches, their pause acknowledged back, and whether a fetch is running.
// Each a file holding its writer's process id: a process gone (crashed, restarted) leaves no hold behind.
class Pause {
 public:
  void hold() {
    if (n_++ == 0) mark("hold", true);
  }
  void release() {
    if (--n_ <= 0) n_ = 0, acked_ = false, mark("hold", false), mark("acked", false);
  }
  bool on() const { return n_ > 0 || seen("hold"); }
  void clearIfFree() {
    if (!on()) acked_ = false, mark("acked", false);
  }
  void ack(bool v) {
    acked_ = v;
    mark("acked", v);
  }
  bool acked() const { return acked_ || seen("acked"); }
  // a fetch running in this process (claimed or released), and in the other one
  void fetching(bool v) { mark("fetching", v); }
  bool fetchingElsewhere() const { return seen("fetching"); }

 private:
  std::atomic<int> n_{0};
  std::atomic<bool> acked_{false};
  static std::string dir() {
    static const std::string d = env("BRIDGE_SHARED", "");
    return d;
  }
  static void mark(const std::string& name, bool on) {
    if (dir().empty()) return;
    const std::string f = dir() + "/pause-" + name + "-" + std::to_string(::getpid());
    std::error_code ec;
    if (on) std::ofstream(f).flush();
    else std::filesystem::remove(f, ec);
  }
  // another live process's mark (a file of a process no longer running is removed)
  static bool seen(const std::string& name) {
    if (dir().empty()) return false;
    std::error_code ec;
    const std::string prefix = "pause-" + name + "-";
    for (const auto& e : std::filesystem::directory_iterator(dir(), ec)) {
      const std::string n = e.path().filename().string();
      if (n.rfind(prefix, 0) != 0) continue;
      const int pid = std::atoi(n.c_str() + prefix.size());
      if (pid <= 0 || pid == ::getpid()) continue;
      if (::kill(pid, 0) == 0 || errno == EPERM) return true;
      std::filesystem::remove(e.path(), ec);
    }
    return false;
  }
};
inline Pause& pause() {
  static Pause p;
  return p;
}

// --- the pacing: one start every BARS_GAP seconds across every fetch; an IBKR pacing violation doubles the gap (at
// most 12 s), and 10 answers in a row without one take a quarter off it again, down to BARS_GAP (a violation does not
// slow the rest of a long backfill for good)
inline double barsGapBase() {
  static const double g = std::stod(env("BARS_GAP", "2.5"));
  return g;
}
inline std::atomic<double>& barsGap() {
  static std::atomic<double> g{barsGapBase()};
  return g;
}
inline void noteAnswer(bool violation) {
  static std::mutex m;
  static int clean = 0;
  std::lock_guard<std::mutex> l(m);
  if (violation) {
    barsGap() = std::min(12.0, barsGap() * 2);
    clean = 0;
  } else if (barsGap() > barsGapBase() && ++clean >= 10) {
    barsGap() = std::max(barsGapBase(), barsGap() * 0.75);
    clean = 0;
  }
}
inline void sleepFor(double s) { std::this_thread::sleep_for(std::chrono::milliseconds(long(s * 1000))); }
inline void pace() {
  static std::mutex m;
  static std::chrono::steady_clock::time_point next{};
  std::chrono::steady_clock::time_point at;
  {
    std::lock_guard<std::mutex> l(m);
    const auto now = std::chrono::steady_clock::now();
    at = std::max(now, next);
    next = at + std::chrono::milliseconds(long(barsGap() * 1000));
  }
  std::this_thread::sleep_until(at);
}
inline bool pacingHit(const std::string& err) { return err.find("162") != std::string::npos && (err.find("acing") != std::string::npos); }
// A bars request at its turn; a pacing violation: the gap doubled, 30 seconds' rest and once more.
inline std::vector<Bar> pacedBars(const std::function<std::vector<Bar>()>& ask) {
  pace();
  auto b = ask();
  if (b.empty() && pacingHit(Ib::barsError())) {
    noteAnswer(true);
    std::cerr << "bridge: IBKR pacing violation: the bars requests now " << barsGap() << " seconds apart" << std::endl;
    sleepFor(30);
    pace();
    b = ask();
  }
  noteAnswer(b.empty() && pacingHit(Ib::barsError()));
  return b;
}

// Items 0..n-1 by `work` on BARS_PARALLEL workers sharing one connection; while paused, nothing new starts and the
// pause is acknowledged once none is busy. A worker's failure stops the others and is thrown. The seconds paused.
inline double parallel(std::size_t n, Pause& p, const std::function<void(std::size_t)>& work) {
  const std::size_t workers = std::max<std::size_t>(1, std::min<std::size_t>(std::stoul(env("BARS_PARALLEL", "4")), std::max<std::size_t>(1, n)));
  std::atomic<std::size_t> next{0};
  std::atomic<int> busy{0}, alive{int(workers)};
  std::mutex failM;
  std::string fail;
  std::vector<std::thread> ts;
  for (std::size_t k = 0; k < workers; ++k)
    ts.emplace_back([&] {
      while (true) {
        {
          std::lock_guard<std::mutex> l(failM);
          if (!fail.empty()) break;
        }
        if (p.on()) { sleepFor(1); continue; }
        busy++;
        const std::size_t i = next++;
        if (i >= n) { busy--; break; }
        try {
          work(i);
        } catch (const std::exception& e) {
          std::lock_guard<std::mutex> l(failM);
          if (fail.empty()) fail = e.what();
        }
        busy--;
      }
      alive--;
    });
  double paused = 0;
  while (alive > 0) {
    if (p.on()) {
      if (busy == 0) p.ack(true);
      paused += 0.5;
    } else {
      p.ack(false);
    }
    sleepFor(0.5);
  }
  for (auto& t : ts) t.join();
  p.ack(false);
  if (!fail.empty()) throw std::runtime_error(fail);
  return paused;
}

// --- the daily bars
// A share's daily bars go back 10 years (IBKR's whole history when it is shorter), fetched once: its first day at IBKR
// kept in the store (ibkr/<MARKET>/first.csv), and every day after that a month back merged into the kept file. A share
// whose month back disagrees with its kept days (a split, or IBKR's adjustment since: every close off by one ratio) is
// fetched whole again, its kept days dropped, so the kept history never mixes prices from before and after.
inline constexpr const char* kWhole = "10 Y";

// The kept file's rows and a fetch's (the header first in each): the fetch's share-days replace the kept ones, and the
// shares fetched whole (`whole`) lose every kept day; sorted by date and ticker; the header the fetch's.
inline std::vector<Row> mergeDaily(std::vector<Row> kept, const std::vector<Row>& fresh, const std::set<std::string>& whole = {}) {
  const auto day = [](const std::string& d) { return std::string_view(d).substr(0, 10); };
  const auto key = [&](const Row& r) { return std::string(day(r[0])) + '\0' + r[1]; };
  std::set<std::string> keys;
  for (std::size_t i = 1; i < fresh.size(); ++i)
    if (fresh[i].size() >= 2 && !whole.count(fresh[i][1])) keys.insert(key(fresh[i]));
  std::vector<Row> rows;
  rows.reserve(kept.size() + fresh.size());
  for (std::size_t i = 1; i < kept.size(); ++i)
    if (kept[i].size() >= 2 && !whole.count(kept[i][1]) && !keys.count(key(kept[i]))) rows.push_back(std::move(kept[i]));
  for (std::size_t i = 1; i < fresh.size(); ++i) rows.push_back(fresh[i]);
  std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
    const auto x = day(a[0]), y = day(b[0]);
    return x != y ? x < y : a[1] < b[1];
  });
  std::vector<Row> out{fresh.empty() ? Row{"date", "ticker", "open", "high", "low", "close", "volume"} : fresh[0]};
  out.insert(out.end(), std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
  return out;
}

// The store's record of each share's first day at IBKR (ticker,first) as a map, and back.
inline std::map<std::string, std::string> firsts(const std::vector<Row>& rows) {
  std::map<std::string, std::string> out;
  for (std::size_t i = 1; i < rows.size(); ++i)
    if (rows[i].size() >= 2 && !rows[i][0].empty() && rows[i][1].size() >= 10) out[rows[i][0]] = rows[i][1].substr(0, 10);
  return out;
}
inline std::vector<Row> firstRows(const std::map<std::string, std::string>& f) {
  std::vector<Row> out{{"ticker", "first"}};
  for (const auto& [t, d] : f) out.push_back({t, d});
  return out;
}

// The pool's shares to fetch whole: all of them when `all`; else those with no first day kept, and those whose kept days
// end before `since` (a month back would leave a gap).
inline std::set<std::string> wholeOf(const std::vector<std::string>& pool, const std::map<std::string, std::string>& first,
                                     const std::map<std::string, std::string>& lastKept, const std::string& since, bool all) {
  std::set<std::string> out;
  for (const auto& t : pool) {
    const auto l = lastKept.find(t);
    if (all || !first.count(t) || l == lastKept.end() || l->second < since) out.insert(t);
  }
  return out;
}

// The shares of a fetch (a month back) whose closes disagree with the kept ones on the days both have: the median of the
// fetch's close over the kept one more than 2% from 1 (a 2:1 split's is 50% off; one close IBKR corrected among a
// month's moves no median).
inline std::set<std::string> disagree(const std::vector<Row>& kept, const std::vector<Row>& fresh) {
  std::set<std::string> out;
  if (kept.size() < 2 || fresh.size() < 2) return out;
  const auto col = [](const Row& h) { return std::size_t(std::find(h.begin(), h.end(), "close") - h.begin()); };
  const std::size_t kc = col(kept[0]), fc = col(fresh[0]);
  const auto num = [](const Row& r, std::size_t c) { return c < r.size() ? std::strtod(r[c].c_str(), nullptr) : 0.0; };
  std::map<std::string, double> got;
  std::string from = "9999";
  for (std::size_t i = 1; i < fresh.size(); ++i)
    if (fresh[i].size() >= 2 && fresh[i][0].size() >= 10 && num(fresh[i], fc) > 0) {
      got[fresh[i][0].substr(0, 10) + '\0' + fresh[i][1]] = num(fresh[i], fc);
      from = std::min(from, fresh[i][0].substr(0, 10));
    }
  std::map<std::string, std::vector<double>> ratios;
  for (std::size_t i = 1; i < kept.size(); ++i) {
    const Row& r = kept[i];
    if (r.size() < 2 || r[0].size() < 10 || std::string_view(r[0]).substr(0, 10) < from) continue;
    const auto g = got.find(r[0].substr(0, 10) + '\0' + r[1]);
    if (const double c = num(r, kc); g != got.end() && c > 0) ratios[r[1]].push_back(g->second / c);
  }
  for (auto& [t, v] : ratios) {
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    if (std::fabs(v[v.size() / 2] - 1) > 0.02) out.insert(t);
  }
  return out;
}

// The pool's daily bars from IBKR as rows (the header first): a share its exchange gives none for is asked again
// through SMART (the exchange as its primary) until 3 of an exchange get none that way either.
inline Result bars(const std::string& market, const ojson& book, const std::string& duration, std::vector<Row>& out) {
  std::vector<std::string> pool;
  if (book.contains("pool") && book["pool"].is_array() && !book["pool"].empty()) {
    for (const auto& x : book["pool"]) pool.push_back(x.is_string() ? x.get<std::string>() : x.dump());
  } else {
    const ojson& src = book.contains("candidates") && book["candidates"].is_array() ? book["candidates"] : book.value("orders", ojson::array());
    for (const auto& x : src)
      if (x.is_object() && x.contains("ticker")) pool.push_back(x["ticker"].get<std::string>());
  }
  Pause& p = pause();
  while (p.on()) p.ack(true), sleepFor(2);
  p.ack(false);
  try {
    auto ib = Ib::connect(clientId(market) + 2);
    std::mutex m;
    std::map<std::string, int> why, smartTries;
    std::set<std::string> smartWorks;
    std::atomic<int> got{0}, missing{0}, viaSmart{0};
    out.assign(1, Row{"date", "ticker", "open", "high", "low", "close", "volume"});
    const double paused = parallel(pool.size(), p, [&](std::size_t k) {
      const std::string& t = pool[k];
      const Share q = ib->qualify(shareOf(t, market));
      std::vector<Bar> b;
      if (q.valid()) {
        b = pacedBars([&] { return ib->bars(q, duration, 60); });
        std::string err = Ib::barsError();
        bool tryAlt;
        {
          std::lock_guard<std::mutex> l(m);
          tryAlt = b.empty() && q.exchange != "SMART" && (smartWorks.count(q.exchange) || smartTries[q.exchange] < 3);
        }
        if (tryAlt) {
          const Share alt = ib->qualify({0, q.symbol, "SMART", q.exchange, q.currency});
          if (alt.valid()) b = pacedBars([&] { return ib->bars(alt, duration, 60); }), err = Ib::barsError();
          std::lock_guard<std::mutex> l(m);
          if (!b.empty()) smartWorks.insert(q.exchange), viaSmart++;
          else smartTries[q.exchange]++;
        }
        if (b.empty()) {
          std::lock_guard<std::mutex> l(m);
          why[q.exchange + " " + (err.empty() ? "no error: no bars" : err.substr(0, 90))]++;
        }
      } else {
        std::lock_guard<std::mutex> l(m);
        why["not found at IBKR"]++;
      }
      std::vector<Row> rows;
      for (const auto& x : b) rows.push_back({isoDay(x.time), t, py(x.open), py(x.high), py(x.low), py(x.close), py(std::isfinite(x.volume) ? x.volume : 0)});
      {
        std::lock_guard<std::mutex> l(m);
        out.insert(out.end(), rows.begin(), rows.end());
      }
      (b.empty() ? missing : got)++;
      if (!ib->connected()) throw std::runtime_error("IB Gateway closed the connection after " + std::to_string(got + missing) + " of " + std::to_string(pool.size()));
    });
    std::vector<std::pair<std::string, int>> top(why.begin(), why.end());
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string sb;
    for (std::size_t i = 0; i < std::min<std::size_t>(4, top.size()); ++i) sb += (i ? "; " : "") + std::to_string(top[i].second) + " " + top[i].first;
    return {0, market + " bars: " + std::to_string(got) + " shares from IBKR (" + std::to_string(viaSmart) + " through SMART), " + std::to_string(missing) +
                   " without bars" + (paused >= 30 ? "; paused " + std::to_string(long(paused / 60)) + " minutes for the bridge's other steps" : "") +
                   (sb.empty() ? "" : ": " + sb)};
  } catch (const std::exception& e) {
    return {1, "bars: " + std::string(e.what())};
  }
}

// --- the 5-minute bars
using DayRows = std::map<std::string, ojson>;  // day (yyyy-mm-dd) -> its rows [time, high, low, close, open, volume]

// A month file (the store's, or none) with the fetch's days merged in: a day IBKR answered again replaces the kept one.
inline std::string mergeMonth(const std::optional<std::string>& old, const DayRows& days, const std::string& what = "TRADES bars, regular hours") {
  ojson doc = old && !old->empty() ? ojson::parse(*old) : ojson::object();
  std::map<std::string, ojson> d;
  if (doc.contains("days") && doc["days"].is_object())
    for (const auto& [k, v] : doc["days"].items()) d[k] = v;
  for (const auto& [k, v] : days) d[k] = v;
  ojson out = ojson::object();
  for (const auto& [k, v] : d) out[k] = v;
  doc["complete"] = doc.value("complete", false);
  doc["days"] = out;
  doc["source"] = "IBKR 5-minute " + what + ": [time, high, low, close, open, volume]";
  return doc.dump();
}

// An index CFD's day begins the evening before, so the oldest day of an answer is cut short: left to the next request,
// which ends at the day after it. The time zone its times are in is said beside them (a share's are its exchange's).
inline std::string wholeDays(std::vector<Bar>& b) {
  if (b.empty()) return "";
  std::istringstream in(b.front().time);
  std::string oldest, t, zone;
  in >> oldest >> t >> zone;
  if (!b.back().time.starts_with(oldest)) std::erase_if(b, [&](const Bar& x) { return x.time.starts_with(oldest); });
  return zone;
}

// IBKR's 5-minute bars (a bar's time "yyyyMMdd hh:mm:ss [zone]") by day, as the store keeps them.
inline DayRows byDay(const std::vector<Bar>& bars) {
  DayRows out;
  for (const auto& b : bars) {
    std::istringstream in(b.time);
    std::string d, t;
    in >> d >> t;
    if (d.size() != 8 || t.size() < 5) continue;
    const std::string day = d.substr(0, 4) + "-" + d.substr(4, 2) + "-" + d.substr(6, 2);
    out[day].push_back(ojson::array({t.substr(0, 5), b.high, b.low, b.close, b.open, std::isfinite(b.volume) ? b.volume : 0.0}));
  }
  return out;
}

// Whether the store holds `month` (yyyy-mm) with 15 sessions or more under `dir`.
// A month the store holds whole: 15 sessions at least and its last ones (a day from the 24th on); `current`: the month
// running now, held when the store has any of its days (a backfill leaves its newest days to the day's fetch).
// The newest session the store holds of a share (its running month's, else the month before's; "" none).
inline std::string newestDay(const std::string& dir, std::chrono::sys_seconds now) {
  const auto ymd = std::chrono::year_month_day{std::chrono::floor<std::chrono::days>(now)};
  const auto before = ymd.year() / ymd.month() / 1 - std::chrono::months(1);
  for (const std::string& mo : {std::format("{:%Y-%m}", now), std::format("{:%Y-%m}", std::chrono::sys_days{before})}) {
    try {
      const auto b = store::getBars(dir + mo + ".json");
      if (!b || b->empty()) continue;
      const ojson j = ojson::parse(*b);
      std::string last;
      if (j.contains("days") && j["days"].is_object())
        for (const auto& [d, v] : j["days"].items()) last = std::max(last, d);
      if (!last.empty()) return last;
    } catch (...) {
    }
  }
  return "";
}
// The weekdays after `day` ("yyyy-mm-dd") up to `now`'s, now's included: the sessions a share's store lacks at most.
inline int weekdaysSince(const std::string& day, std::chrono::sys_seconds now) {
  using namespace std::chrono;
  const sys_days to = floor<days>(now);
  sys_days d = sys_days{year{std::stoi(day.substr(0, 4))} / std::stoi(day.substr(5, 2)) / std::stoi(day.substr(8, 2))};
  int n = 0;
  for (d += days(1); d <= to; d += days(1)) n += weekday(d).c_encoding() % 6 != 0;
  return n;
}

inline bool haveMonth(const std::string& dir, const std::string& month, bool current = false) {
  try {
    const auto b = store::getBars(dir + month + ".json");
    if (!b || b->empty()) return false;
    const ojson j = ojson::parse(*b);
    if (!j.contains("days") || !j["days"].is_object() || j["days"].empty()) return false;
    if (current) return true;
    std::string last;
    for (const auto& [d, v] : j["days"].items()) last = std::max(last, d);
    return j["days"].size() >= 15 && last.size() >= 10 && last.substr(8, 2) >= "24";
  } catch (...) {
    return false;
  }
}

// The span of a 5-minute bars request in sessions (INTRADAY_SPAN, default 60: 38 requests for three years at IBKR's 20
// became 13), shared by every share of the bridge: a span IBKR refuses (too long, or no answer in time) is halved for
// all, down to 20, and the chunk asked again.
inline std::atomic<int>& intradaySpan() {
  static std::atomic<int> s{std::max(20, std::stoi(env("INTRADAY_SPAN", "60")))};
  return s;
}
inline bool spanRefused(const std::string& err) {
  if (pacingHit(err)) return false;
  for (const char* k : {"exceed", "xceed", "321", "nvalid", "no answer"})
    if (err.find(k) != std::string::npos) return true;
  return false;
}
// IBKR refusing a share's bars outright (162: the data is not given to this account, as Frankfurt's 5-minute bars on
// its free data), unlike an empty answer, a pacing wait, a span too long or no answer: asking again changes nothing.
inline bool barsRefused(const std::string& err) {
  if (err.find("162") == std::string::npos || pacingHit(err)) return false;
  for (const char* k : {"requir", "ermission", "ubscri"})
    if (err.find(k) != std::string::npos) return true;
  return false;
}
// A refusal's words, as IBKR gave them (its common prefix left out).
inline std::string refusalText(const std::string& err) {
  std::string e = err;
  const std::string head = "Historical Market Data Service error message:";
  if (const auto k = e.find(head); k != std::string::npos) e.erase(k, head.size());
  return e.substr(0, 120);
}
struct Walk {
  DayRows days;
  std::map<std::string, int> why;
  int requests = 0;
  bool refused = false;  // IBKR refused the share's bars (barsRefused): not asked again
};
// A share's last `sessions` sessions, newest first: each request ends at the oldest day the one before it answered (a
// day already had is kept: the newer answer's whole day), so a short answer leaves no hole; a chunk whose months the
// store holds (`held`) is not asked, the newest one included; two empty answers in a row end it (no older bars). With
// the newest session the store holds (`newest`), the first request asks only the sessions since it: the running
// month's missing days, not its span again.
//   ask(end, span): IBKR's 5-minute bars of `span` sessions ending at `end` (UTC "yyyymmdd-hh:mm:ss"; "" now)
//   error(): the last request's error
inline Walk walkBack(int sessions, std::chrono::sys_seconds now, const std::function<bool(const std::string&)>& held, std::atomic<int>& span,
                     const std::function<std::vector<Bar>(const std::string&, int)>& ask, const std::function<std::string()>& error,
                     const std::string& newest = "") {
  using namespace std::chrono;
  Walk w;
  sys_seconds endAt = now;
  int had = 0, empties = 0;
  bool first = true, caught = false;  // caught: the sessions since `newest` answered (its month and newer held from then)
  while (had < sessions && empties < 2) {
    const int want = std::min({span.load(), sessions - had, first && newest.size() >= 10 ? std::max(1, weekdaysSince(newest, now)) : sessions});
    const sys_days endDay = floor<days>(endAt);
    const days cover{want * 7 / 5 + 3};  // the calendar days of `want` sessions
    {
      std::set<std::string> months;
      for (sys_days d = endDay - cover; d <= endDay; d += days(1)) months.insert(std::format("{:%Y-%m}", d));
      bool all = true;
      for (const auto& mo : months) all = all && (held(mo) || (caught && mo >= newest.substr(0, 7)));
      if (all) {
        endAt = endDay - cover;
        had += want;
        first = false;
        continue;
      }
    }
    const std::string end = first ? "" : std::format("{:%Y%m%d-%H:%M:%S}", endAt);
    const auto b = ask(end, want);
    ++w.requests;
    if (b.empty()) {
      const std::string e = error();
      if (want > 20 && spanRefused(e)) {
        int cur = want;
        span.compare_exchange_strong(cur, std::max(20, want / 2));
        w.why["span " + std::to_string(want) + " refused"]++;
        continue;
      }
      if (barsRefused(e)) {
        w.why[refusalText(e)]++;
        w.refused = true;
        break;
      }
      if (!e.empty()) w.why[e.substr(0, 60)]++;
      ++empties;
      endAt = endDay - cover;
      first = false;
      continue;
    }
    empties = 0;
    const DayRows got = byDay(b);
    caught = caught || (first && newest.size() >= 10);
    int added = 0;
    for (const auto& [d, rows] : got)
      if (w.days.emplace(d, rows).second) ++added;
    if (added == 0) break;
    had += added;
    const std::string& oldest = got.begin()->first;
    endAt = sys_days{year{std::stoi(oldest.substr(0, 4))} / std::stoi(oldest.substr(5, 2)) / std::stoi(oldest.substr(8, 2))};
    first = false;
  }
  return w;
}

// The shares' last `days` sessions of 5-minute bars into the store (a month the store holds already skipped; the day's
// fetch always asks the running month, a backfill when the store lacks a session of it before today's: a backfill that
// skipped the running month once it held any day left the shares not among the day's candidates without the month's
// later sessions, 7-21 Dec 2026); only the sessions since the newest held one asked; each share's months merged with
// the store's and written in one commit.
inline Result intraday(const std::string& market, const std::vector<std::string>& tickers, int days, bool backfill,
                       const std::function<void(const std::string&)>& progress = {}) {
  Pause& p = pause();
  while (p.on()) p.ack(true), sleepFor(2);
  p.ack(false);
  std::atomic<int> got{0}, none{0}, refused{0}, files{0}, requests{0}, whole{0};
  std::mutex m;
  std::map<std::string, int> why;
  try {
    auto ib = Ib::connect(clientId(market) + 9);
    parallel(tickers.size(), p, [&](std::size_t k) {
      const std::string& t = tickers[k];
      const Share q = ib->qualify(shareOf(t, market));
      if (!q.valid()) {
        none++;
        std::lock_guard<std::mutex> l(m);
        why["not found at IBKR"]++;
        return;
      }
      const auto colon = t.find(':');
      const std::string ex = colon != std::string::npos ? t.substr(0, colon) : market == "UK" ? "LSE" : (q.primaryExchange.empty() ? q.exchange : q.primaryExchange);
      std::string sym = colon != std::string::npos ? t.substr(colon + 1) : t;
      std::replace(sym.begin(), sym.end(), ' ', '.');
      const std::string dir = ex + "/" + sym + "/";
      const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
      const std::string thisMonth = std::format("{:%Y-%m}", now);
      const std::string newest = newestDay(dir, now);
      // the running month held by a backfill once it has the last weekday before today (today's bars the day's fetch's)
      const auto held = [&](const std::string& mo) { return mo < thisMonth ? haveMonth(dir, mo) : backfill && newest.size() >= 10 && weekdaysSince(newest, now) <= 1; };
      std::string what = "TRADES bars, regular hours";
      Walk wk = walkBack(days, now, held, intradaySpan(),
                         [&](const std::string& end, int span) {
                           // a longer span, a longer wait (90 s for 20 sessions)
                           auto b = pacedBars([&] { return ib->intradayBars(q, end, std::to_string(span) + " D", 90 * span / 20); });
                           if (q.secType == "CFD")
                             if (const std::string zone = wholeDays(b); !zone.empty()) what = "MIDPOINT bars, the whole day, " + zone + " time";
                           return b;
                         },
                         [] { return Ib::barsError(); }, newest);
      requests += wk.requests;
      {
        std::lock_guard<std::mutex> l(m);
        for (const auto& [reason, n] : wk.why) why[reason] += n;
      }
      DayRows& all = wk.days;
      if (all.empty()) {
        if (wk.requests == 0) whole++;  // every month already in the store: nothing asked
        else if (wk.refused) refused++;  // IBKR gives this account none of them: no failure of the bridge's
        else none++;
        return;
      }
      const int g = ++got;
      std::map<std::string, DayRows> months;
      for (const auto& [d, rows] : all) months[d.substr(0, 7)][d] = rows;
      std::vector<std::pair<std::string, std::optional<std::string>>> out;
      for (const auto& [mo, ds] : months) {
        const std::string path = dir + mo + ".json";
        out.emplace_back(path, mergeMonth(store::getBars(path), ds, what));
      }
      try {
        store::putBars(out, market + " 5-minute bars " + sym + " (" + std::to_string(out.size()) + " months)");
        files += int(out.size());
      } catch (const std::exception& e) {
        std::lock_guard<std::mutex> l(m);
        why["store: " + std::string(e.what()).substr(0, 60)]++;
      }
      if (progress && g % 10 == 0) progress(market + " 5-minute bars: " + std::to_string(g) + " of " + std::to_string(tickers.size()) + " shares");
    });
  } catch (const std::exception& e) {
    return {1, market + " 5-minute bars: " + e.what()};
  }
  std::string w;
  for (const auto& [k, v] : why) w += (w.empty() ? "" : ", ") + k + "=" + std::to_string(v);
  // a failure: no share got its bars for a reason other than IBKR refusing them
  return {got > 0 || whole > 0 || tickers.empty() || none == 0 ? 0 : 1,
          market + " 5-minute bars: " + std::to_string(got) + " of " + std::to_string(tickers.size()) + " shares (" + std::to_string(days) + " sessions), " +
              std::to_string(whole) + " already whole in the store, " + std::to_string(files) + " month files kept, " + std::to_string(requests.load()) +
              " requests of up to " + std::to_string(intradaySpan().load()) + " sessions" + (none > 0 ? "; none for " + std::to_string(none) : "") +
              (refused > 0 ? "; refused by IBKR for " + std::to_string(refused) : "") + (none + refused > 0 && !w.empty() ? " {" + w + "}" : "")};
}

// --- a share's daily bars from its first day at IBKR, to test a rule on years no learning has seen
struct LongDaily {
  std::map<std::string, Bar> days;  // yyyy-mm-dd
  int requests = 0;
  std::string broken;  // why the walk could not go on: what it has is not the whole
};
// Ten years a request, walked back from now: `ask(end)` the bars that end there ("" now), `error()` what IBKR said of an
// empty answer. None before the oldest day: that was its first. Anything else is asked twice more. Days before `until` alone.
template <class Ask, class Error>
LongDaily walkDaily(const Ask& ask, const Error& error, const std::string& until = "9999") {
  LongDaily w;
  std::string end;
  for (int page = 0; page < 10; ++page) {
    std::vector<Bar> b;
    std::string why;
    for (int k = 0; k < 3 && b.empty(); ++k) {
      ++w.requests;
      b = ask(end);
      why = b.empty() ? error() : "";
      if (barsRefused(why) || (!end.empty() && (why.find("no data") != std::string::npos || why.starts_with("no error")))) break;
    }
    if (b.empty()) {
      if (end.empty() || (why.find("no data") == std::string::npos && !why.starts_with("no error"))) w.broken = why.empty() ? "no bars" : why;
      return w;
    }
    const std::string was = w.days.empty() ? until : w.days.begin()->first;
    for (const Bar& x : b)
      if (const std::string d = isoDay(x.time); d < was && x.close > 0) w.days[d] = x;
    if (w.days.empty() || w.days.begin()->first >= was) return w;  // nothing older came
    std::string d = w.days.begin()->first;
    std::erase(d, '-');
    end = d + "-00:00:00";  // UTC: before that day's session anywhere
  }
  w.broken = "more than 10 requests";
  return w;
}
inline std::string longCsv(const std::map<std::string, Bar>& days) {
  std::vector<Row> rows{{"date", "open", "high", "low", "close", "volume"}};
  for (const auto& [d, x] : days) rows.push_back({d, py(x.open), py(x.high), py(x.low), py(x.close), py(std::isfinite(x.volume) ? x.volume : 0)});
  return csv::text(rows);
}
// The market's day whose bar is not whole at `now`: its session not over (15 minutes for the closing auction's print), or
// "9999". `day` is the market's own date then.
inline std::string unfinished(const std::string& market, const std::string& day, std::chrono::sys_seconds now) {
  return calendar::session(market, day) && now < calendar::closesAt(calendar::exchangeOf(market), day) + std::chrono::minutes(15) ? day : "9999";
}
// The shares named, each whole into the store's long/<MARKET>/<share>.csv, or not at all.
inline Result longDaily(const std::string& market, const std::vector<std::string>& tickers, const std::string& until) {
  Pause& p = pause();
  while (p.on()) p.ack(true), sleepFor(2);
  p.ack(false);
  std::mutex m;
  std::vector<std::pair<std::string, std::optional<std::string>>> files;
  std::string said;
  std::atomic<int> requests{0};
  try {
    auto ib = Ib::connect(clientId(market) + 2);
    parallel(tickers.size(), p, [&](std::size_t k) {
      const Share q = ib->qualify(shareOf(tickers[k], market));
      LongDaily w;
      if (!q.valid()) w.broken = "not found at IBKR";
      else w = walkDaily([&](const std::string& end) { return pacedBars([&] { return ib->dailyBars(q, end, kWhole, 60); }); }, [] { return Ib::barsError(); }, until);
      requests += w.requests;
      std::string name = tickers[k].substr(tickers[k].find(':') + 1);
      std::replace(name.begin(), name.end(), ' ', '.');
      std::lock_guard<std::mutex> l(m);
      said += (said.empty() ? "" : "; ") + name + " " + (w.broken.empty() ? std::to_string(w.days.size()) + " days from " + w.days.begin()->first : "NOT KEPT: " + w.broken.substr(0, 90));
      if (w.broken.empty()) files.emplace_back("long/" + market + "/" + name + ".csv", longCsv(w.days));
    });
    if (!files.empty()) store::putAll(files, market + " daily bars from the first day, from IBKR (" + std::to_string(files.size()) + " shares)");
  } catch (const std::exception& e) {
    return {1, market + " long daily bars: " + e.what()};
  }
  return {files.size() == tickers.size() ? 0 : 1, market + " long daily bars: " + said + " (" + std::to_string(requests.load()) + " requests)"};
}

// --- the quoted spreads: what a sale that crosses the spread pays (an opening reset, a stop, the checks' exits), from
// IBKR's BID_ASK 5-minute bars (each bar's time-averaged bid as its open, its time-averaged ask as its close)
struct DaySpread {
  double open = NAN, day = NAN;  // the first 15 minutes' mean (an opening reset sells then), the session's median
  int bars = 0;
};
// Each day's spread, as a fraction of the mid, from its quote bars.
inline std::map<std::string, DaySpread> spreadsByDay(const std::vector<Bar>& bars) {
  std::map<std::string, std::vector<std::pair<std::string, double>>> by;
  for (const auto& b : bars) {
    std::istringstream in(b.time);
    std::string d, t;
    in >> d >> t;
    const double bid = b.open, ask = b.close;
    if (d.size() != 8 || t.size() < 5 || !(bid > 0 && ask >= bid)) continue;
    by[d.substr(0, 4) + "-" + d.substr(4, 2) + "-" + d.substr(6, 2)].emplace_back(t.substr(0, 5), (ask - bid) / ((ask + bid) / 2));
  }
  std::map<std::string, DaySpread> out;
  for (auto& [day, v] : by) {
    std::sort(v.begin(), v.end());
    DaySpread s;
    s.bars = int(v.size());
    const std::size_t n0 = std::min<std::size_t>(3, v.size());
    double o = 0;
    for (std::size_t k = 0; k < n0; ++k) o += v[k].second;
    s.open = o / double(n0);
    std::vector<double> x;
    for (const auto& p : v) x.push_back(p.second);
    std::nth_element(x.begin(), x.begin() + long(x.size() / 2), x.end());
    s.day = x[x.size() / 2];
    out[day] = s;
  }
  return out;
}
// A month's spreads (spreads/<MARKET>/<yyyy-mm>.csv: date,ticker,open,day,bars; the store's, or none) with new ones
// merged in: a share's day measured again replaces the kept one.
inline std::string mergeSpreads(const std::optional<std::string>& old, const std::map<std::pair<std::string, std::string>, DaySpread>& rows) {
  std::map<std::pair<std::string, std::string>, std::string> all;
  if (old) {
    std::istringstream in(*old);
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      if (!l.empty() && l.back() == '\r') l.pop_back();
      const auto a = l.find(','), b = a == std::string::npos ? a : l.find(',', a + 1);
      if (b != std::string::npos) all[{l.substr(0, a), l.substr(a + 1, b - a - 1)}] = l;
    }
  }
  for (const auto& [k, sp] : rows) all[k] = std::format("{},{},{:.6g},{:.6g},{}", k.first, k.second, sp.open, sp.day, sp.bars);
  std::string out = "date,ticker,open,day,bars\n";
  for (const auto& [k, l] : all) out += l + "\n";
  return out;
}
// The shares' quoted spreads over their last `sessions` sessions into the store (one request a share; the months
// merged with the store's and written in one commit).
inline Result spreads(const std::string& market, const std::vector<std::string>& tickers, int sessions, const std::function<void(const std::string&)>& progress = {}) {
  Pause& p = pause();
  while (p.on()) p.ack(true), sleepFor(2);
  p.ack(false);
  std::atomic<int> got{0}, none{0}, refused{0}, done{0};
  std::mutex m;
  std::map<std::string, int> why;
  std::map<std::pair<std::string, std::string>, DaySpread> rows;
  const int span = std::max(1, std::min(60, sessions));
  try {
    auto ib = Ib::connect(clientId(market) + 1);  // a market's connections stay within its ten (+10 is the next market's own)
    parallel(tickers.size(), p, [&](std::size_t k) {
      const std::string& t = tickers[k];
      const Share q = ib->qualify(shareOf(t, market));
      std::string reason;
      bool refuses = false;
      std::map<std::string, DaySpread> days;
      if (!q.valid()) reason = "not found at IBKR";
      else {
        days = spreadsByDay(pacedBars([&] { return ib->quoteBars(q, std::to_string(span) + " D", std::max(30, 90 * span / 20)); }));
        const std::string e = Ib::barsError();
        if (days.empty()) refuses = barsRefused(e), reason = refuses ? refusalText(e) : e.empty() ? "no quotes" : e.substr(0, 60);
      }
      std::lock_guard<std::mutex> l(m);
      if (days.empty()) ++(refuses ? refused : none), ++why[reason];
      else ++got;
      for (const auto& [d, sp] : days) rows[{d, t}] = sp;
      if (progress && ++done % 25 == 0) progress(market + " spreads: " + std::to_string(done.load()) + " of " + std::to_string(tickers.size()) + " shares");
    });
  } catch (const std::exception& e) {
    return {1, market + " spreads: " + e.what()};
  }
  std::map<std::string, std::map<std::pair<std::string, std::string>, DaySpread>> byMonth;
  for (const auto& [k, sp] : rows) byMonth[k.first.substr(0, 7)][k] = sp;
  std::vector<std::pair<std::string, std::optional<std::string>>> out;
  for (const auto& [mo, rs] : byMonth) {
    const std::string path = "spreads/" + market + "/" + mo + ".csv";
    out.emplace_back(path, mergeSpreads(store::get(path), rs));
  }
  try {
    if (!out.empty()) store::putAll(out, market + " quoted spreads from IBKR (" + std::to_string(got.load()) + " shares)");
  } catch (const std::exception& e) {
    return {1, market + " spreads: the store: " + std::string(e.what())};
  }
  std::string w;
  for (const auto& [k, v] : why) w += (w.empty() ? "" : ", ") + k + "=" + std::to_string(v);
  return {got > 0 || tickers.empty() || none == 0 ? 0 : 1,
          market + " spreads: " + std::to_string(got) + " of " + std::to_string(tickers.size()) + " shares (" + std::to_string(span) + " sessions), " +
              std::to_string(rows.size()) + " share-days, " + std::to_string(out.size()) + " month files" + (none > 0 ? "; none for " + std::to_string(none) : "") +
              (refused > 0 ? "; refused by IBKR for " + std::to_string(refused) : "") + (none + refused > 0 && !w.empty() ? " {" + w + "}" : "")};
}

// --- IBKR's news: the shares' headlines
// A share's headlines after `since`, walked back from now: each request asks for those before the oldest so far (a second
// more, so that the oldest comes again: a page without it left a gap), until IBKR has no more, one brings nothing new, or
// `pages` were asked. A page IBKR does not answer is asked again, twice at most; then the walk is broken off. By time, then
// id; its requests; the gaps; whether older ones are left; whether it was broken off.
//   ask(before): the newest headlines before `before` ("" now), whether IBKR has more, whether it failed to answer
struct NewsPage {
  std::vector<Headline> got;
  bool more = false, failed = false;
};
struct NewsWalk {
  std::map<std::pair<std::string, std::string>, Headline> all;
  int requests = 0, gaps = 0;
  bool more = false, broken = false;
  // it stopped short of the headline it was to reach
  bool shortOf() const { return broken || more; }
};
inline constexpr int kNewsPages = 60;  // 18,000 headlines: a busy share has 800 in a week
inline std::string secondAfter(const std::string& at) {  // yyyy-mm-dd hh:mm:ss[.f]
  std::tm t{};
  if (std::sscanf(at.c_str(), "%d-%d-%d %d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return at;
  t.tm_year -= 1900, t.tm_mon -= 1;
  return std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::sys_seconds(std::chrono::seconds(timegm(&t) + 1)));
}
inline NewsWalk walkNews(const std::string& since, int pages, const std::function<NewsPage(const std::string&)>& ask) {
  NewsWalk w;
  std::string oldest;
  int failed = 0;
  while (w.requests < pages) {
    const auto [got, more, no] = ask(oldest.empty() ? "" : secondAfter(oldest));
    ++w.requests;
    if (no) {
      if (++failed < 3) continue;
      w.broken = true;
      break;
    }
    failed = 0;
    const std::string last = oldest;
    const std::size_t before = w.all.size();
    bool joined = last.empty();
    for (const auto& h : got) {
      joined = joined || h.time == last;
      if (oldest.empty() || h.time < oldest) oldest = h.time;
      if (h.time > since) w.all.insert({{h.time, h.id}, h});
    }
    if (!got.empty() && !joined) ++w.gaps;
    w.more = more && oldest > since;
    if (!w.more || w.all.size() == before) break;
  }
  return w;
}
// What of a walk is kept. The next fetch goes on from a share's newest headline, so a walk that stopped short of the
// store's newest would leave a hole nobody comes back to: nothing of it is kept, and the next fetch begins where this one
// did. A share the store holds none of, or one asked whole (`last` empty), keeps what came.
inline void withoutHole(NewsWalk& w, const std::string& last) {
  if (w.shortOf() && !last.empty()) w.all.clear();
}
// The record of a fetch of a market's whole list (news/<MARKET>.json), read by the weekly request's check: when it ended,
// the shares asked, those IBKR answered for (with headlines or without), the new headlines, and the shares left short.
inline std::string newsRecord(const std::string& at, std::size_t shares, std::size_t answered, int headlines, const std::vector<std::string>& left) {
  return ojson{{"at", at}, {"shares", shares}, {"answered", answered}, {"headlines", headlines}, {"short", left}}.dump() + "\n";
}
// A share's headlines (news/<MARKET>/<share>.csv: time,provider,id,headline; the store's, or none) with new ones merged in.
inline std::string mergeNews(const std::optional<std::string>& old, const std::map<std::pair<std::string, std::string>, Headline>& fresh) {
  std::map<std::pair<std::string, std::string>, Headline> all = fresh;
  if (old)
    for (const auto& r : csv::parse(*old))
      if (r.size() == 4 && r[0] != "time") all.insert({{r[0], r[2]}, {r[0], r[1], r[2], r[3]}});
  std::string out = "time,provider,id,headline\n";
  for (const auto& [k, h] : all) {
    std::string text = h.text;
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
    out += csv::line({h.time, h.provider, h.id, text}) + "\n";
  }
  return out;
}
// The newest time the store's headlines of a share from these providers ("+" between them) have ("" none).
inline std::string newestNews(const std::optional<std::string>& old, const std::string& providers) {
  std::string t;
  if (old)
    for (const auto& r : csv::parse(*old))
      if (r.size() == 4 && r[0] != "time" && ("+" + providers + "+").find("+" + r[1] + "+") != std::string::npos) t = std::max(t, r[0]);
  return t;
}
// The shares' headlines of the last `days` days into the store, from every provider this account may read (the free ones:
// Briefing.com's analyst actions and market columns, Dow Jones' newsletters; the news wires); a share the store holds: those
// since, or with `whole` (shares asked by name) all of the days again beside the store's, which fills a hole. The wires are
// asked on their own, so that their many headlines do not hide how far back the others go.
inline Result news(const std::string& market, const std::vector<std::string>& tickers, int days, bool whole, const std::function<void(const std::string&)>& progress = {}) {
  Pause& p = pause();
  while (p.on()) p.ack(true), sleepFor(2);
  p.ack(false);
  std::atomic<int> got{0}, none{0}, lines{0}, requests{0}, done{0};
  std::mutex m;
  std::map<std::string, int> why;
  std::vector<std::pair<std::string, std::optional<std::string>>> waiting;
  std::string from, first, newest, slow, wires;
  std::map<std::string, int> by;
  std::vector<std::string> left;     // the shares whose walk stopped short
  std::size_t answered = 0;          // the shares IBKR answered for, headlines or none
  std::atomic<int> gaps{0};
  const auto keep = [&](bool all) {  // 20 shares a commit; the caller holds m
    if (waiting.empty() || (!all && waiting.size() < 20)) return;
    try {
      store::putAll(waiting, market + " news from IBKR (" + std::to_string(waiting.size()) + " shares)");
    } catch (const std::exception& e) {
      why["store: " + std::string(e.what()).substr(0, 60)]++;
    }
    waiting.clear();
  };
  try {
    auto ib = Ib::connect(clientId(market) + 8);
    for (const auto& c : ib->newsProviders()) {
      std::string& to = c == "BRFG" || c == "BRFUPDN" || c == "DJNL" ? slow : wires;
      to += (to.empty() ? "" : "+") + c;
      from += (from.empty() ? "" : "+") + c;
    }
    if (from.empty()) return {1, market + " news: " + Ib::barsError()};
    const auto start = std::format("{:%Y-%m-%d %H:%M:%S}.0", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()) - std::chrono::days(days));
    parallel(tickers.size(), p, [&](std::size_t k) {
      const Share q = ib->qualify(shareOf(tickers[k], market));
      std::string name = tickers[k], reason;
      std::replace(name.begin(), name.end(), ' ', '.');
      const std::string path = "news/" + market + "/" + name + ".csv";
      NewsWalk w;
      const auto old = store::get(path);
      if (!q.valid()) reason = "not found at IBKR";
      else {
        std::string error;
        for (const std::string& codes : {slow, wires}) {
          if (codes.empty()) continue;
          const std::string last = whole ? "" : newestNews(old, codes);
          auto some = walkNews(std::max(start, last), kNewsPages, [&](const std::string& before) {
            pace();
            auto [page, more] = ib->news(q, codes, before);
            // no answer in time, or an error and nothing with it
            const bool failed = !Ib::barsError().empty() && (page.empty() || Ib::barsError().starts_with("exception"));
            if (failed) error = Ib::barsError().substr(0, 80);
            return NewsPage{std::move(page), more, failed};
          });
          withoutHole(some, last);
          w.all.merge(some.all);
          w.requests += some.requests, w.gaps += some.gaps, w.more = w.more || some.more, w.broken = w.broken || some.broken;
        }
        if (w.all.empty()) reason = w.broken ? error : w.more ? "too many at once" : "no news";
      }
      requests += w.requests, gaps += w.gaps;
      std::lock_guard<std::mutex> l(m);
      if (w.shortOf()) left.push_back(tickers[k]);
      else if (q.valid()) ++answered;
      if (w.all.empty()) ++none, ++why[reason];
      else {
        ++got, lines += int(w.all.size());
        if (first.empty() || w.all.begin()->first.first < first) first = w.all.begin()->first.first;
        newest = std::max(newest, w.all.rbegin()->first.first);
        for (const auto& one : w.all) ++by[one.second.provider];
        waiting.emplace_back(path, mergeNews(old, w.all));
        keep(false);
      }
      if (progress && ++done % 25 == 0) progress(market + " news: " + std::to_string(done.load()) + " of " + std::to_string(tickers.size()) + " shares");
    });
  } catch (const std::exception& e) {
    std::lock_guard<std::mutex> l(m);
    keep(true);
    return {1, market + " news: " + e.what()};
  }
  keep(true);
  std::sort(left.begin(), left.end());
  if (!whole) {
    try {
      store::put("news/" + market + ".json", newsRecord(std::format("{:%Y-%m-%dT%H:%M:%S}Z", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())), tickers.size(), answered, lines.load(), left),
                 market + " news: the whole list asked");
    } catch (const std::exception& e) {
      why["store: " + std::string(e.what()).substr(0, 60)]++;
    }
  }
  std::string w, sources;
  for (const auto& [k, v] : why) w += (w.empty() ? "" : ", ") + k + "=" + std::to_string(v);
  for (const auto& [k, v] : by) sources += (sources.empty() ? "" : ", ") + k + " " + std::to_string(v);
  return {got > 0 || tickers.empty() ? 0 : 1,
          market + " news from " + from + ": " + std::to_string(got) + " of " + std::to_string(tickers.size()) + " shares, " + std::to_string(lines.load()) + " headlines" +
              (first.empty() ? "" : " from " + first + " to " + newest + " (" + sources + ")") + ", " + std::to_string(requests.load()) + " requests" +
              (gaps > 0 ? "; " + std::to_string(gaps.load()) + " gaps" : "") + (left.empty() ? "" : "; stopped short for " + std::to_string(left.size()) + " (" + left.front() + (left.size() > 1 ? ", ..." : "") + ")") + (none > 0 ? "; none for " + std::to_string(none) : "") + (w.empty() ? "" : " {" + w + "}")};
}

// --- the IBKR check and the watchdog's ping
inline const std::map<std::string, std::string>& probes() {
  static const std::map<std::string, std::string> p{{"UK", "VOD"}, {"US", "AAPL"}, {"APAC", "BHP"}, {"EU", "AIR"}, {"INDEX", "EXS1"}};
  return p;
}

// The API, the account (paper or live), whether the market's real-time and historical data come through (one liquid
// share), the positions, the open orders and today's refused ones.
inline ojson diag(const std::string& market) {
  ojson out{{"market", market}};
  std::unique_ptr<Ib> ib;
  try {
    ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), clientId(market) + 3, 1);
  } catch (const std::exception& e) {
    out["api"] = false, out["error"] = e.what();
    return out;
  }
  ib->sleep(0.5);
  const auto accounts = ib->accounts();
  out["api"] = true, out["accounts"] = accounts.size();
  out["paper"] = accounts.empty() ? ojson() : ojson(std::all_of(accounts.begin(), accounts.end(), [](const std::string& a) { return !a.empty() && a[0] == 'D'; }));
  const long long t = ib->serverTime(20);
  out["serverTime"] = t == 0 ? ojson() : ojson(std::format("{:%FT%TZ}", std::chrono::sys_seconds{std::chrono::seconds{t}}));
  const Share q = ib->qualify(shareOf(probes().at(market), market));
  if (q.valid()) {
    const int id = ib->stream(q, "", 3);  // real time where the account has it, else delayed: IBKR says which (1 or 3)
    ib->sleep(4);
    const auto f = ib->fields(id);
    out["probe"] = q.symbol, out["dataType"] = ib->dataType(id);
    for (const char* k : {"bid", "ask", "last", "close"}) out[k] = f.count(k) ? ojson(f.at(k)) : ojson();
    ib->unstream(id);
    const auto b = ib->bars(q, "5 D", 20);
    out["historyBars"] = b.size();
    if (b.empty() && !Ib::barsError().empty()) out["historyError"] = Ib::barsError();
    const auto qb = ib->quoteBars(q, "1 D", 30);  // the quoted spreads' source (BID_ASK)
    out["quoteBars"] = qb.size();
    if (qb.empty() && !Ib::barsError().empty()) out["quoteError"] = Ib::barsError();
  }
  try {
    ojson held = ojson::array();
    for (const auto& p : ib->positions())
      if (p.qty != 0) held.push_back({{"symbol", p.share.symbol}, {"conId", p.share.conId}, {"currency", p.share.currency}});
    out["positions"] = held;
  } catch (const std::exception& e) {
    out["positionsError"] = e.what();
  }
  try {
    ojson oo = ojson::array(), refused = ojson::array();
    for (const auto& o : ib->openOrders())
      if (!o.dead()) oo.push_back({{"symbol", o.share.symbol}, {"ref", o.ref}, {"action", o.action}, {"type", o.type}});
    const std::string day = std::format("{:%F}", std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()));
    for (const auto& o : ib->completedOrders())
      if (o.status == "Inactive" && o.ref.find(day) != std::string::npos) refused.push_back({{"symbol", o.share.symbol}, {"ref", o.ref}, {"action", o.action}, {"type", o.type}});
    out["openOrders"] = oo, out["refused"] = refused;
  } catch (const std::exception& e) {
    out["ordersError"] = e.what();
  }
  ojson errs = ojson::array();
  for (const auto& n : ib->notes())
    if (n.rfind("reader", 0) != 0) errs.push_back(n);
  while (errs.size() > 5) errs.erase(errs.begin());
  out["errors"] = errs;
  ib->close();
  return out;
}

// The watchdog's check: does IB Gateway answer, and does it still reach IBKR's servers (one share's contract within
// 20 seconds; its clock alone is not enough: a session taken over elsewhere still answers it, 6 Nov). "" when it does.
inline std::string ping() {
  try {
    auto ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), 9, 1);
    if (ib->serverTime(20) == 0) return "no answer: the clock";
    const Share q = ib->qualify({0, "VOD", "SMART", "LSE", "GBP"});
    ib->close();
    return q.valid() ? "" : "no answer from IBKR's servers: the contract lookup returned nothing";
  } catch (const std::exception& e) {
    return std::string("no answer: ") + e.what();
  }
}

}  // namespace bridge::rec
