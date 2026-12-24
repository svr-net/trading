// The exchanges' calendars: which days each holds a session, when it closes on an early day, and each week's first and
// last session. Each list as its exchange published it (read 24 Dec 2026); the years after need adding when each
// announces them (`covered` says which days a list knows; a day it does not: every weekday a full session):
//   NYSE   holidays and 1:00 p.m. closes 2026-2028: NYSE Group, 23 Dec 2025 (ir.theice.com, "NYSE Group Announces 2026,
//          2027 and 2028 Holiday and Early Closings Calendar")
//   LSE    non-trading days and half days (the closing process from 12:30) from 24 Dec 2026 to 2028:
//          londonstockexchange.com, "What are our business days?"
//   ENX    Euronext's cash markets (Amsterdam, Brussels, Lisbon, Paris) 2026-2027: live.euronext.com "Trading hours and
//          holidays" and its 2027 Info-Flash (8 Dec 2026); the 2026 half days' continuous trading to 13:55 (its closing
//          auction at 14:00): the 2026 end-of-year appendix. Its 2027 half days' times are not announced yet: taken as 2026's
//   XETR   Xetra and Börse Frankfurt 2026-2028: Deutsche Börse's trading calendars 2026 and 2027 and its list for 2028;
//          30 Dec 2026's closing auction from 14:00: "Final trading session on 30 December 2026" (its 2027 one not yet out)
//   ASX    ASX Trade 2026-2027: asx.com.au "ASX Trade calendar" (on a close-early day normal trading ceases at 14:10)
//   SGX    no list: sgx.com does not serve its calendar to the bridge's tools (every weekday a full session)
// A market's desk keeps its exchange's days (US NYSE, UK LSE, EU Euronext, APAC ASX, INDEX Xetra); a share listed on
// another exchange than its market's (EU's Frankfurt shares, APAC's Singapore ones) trades on a day only when its own
// exchange is open through the market's close (shareOpen). Weekly momentum (bridge/momentum.hpp) buys on a week's
// first session and sells at its last session's close; the last half-hour (bridge/late.hpp) trades only on full sessions.
#pragma once

#include <chrono>
#include <cstdio>
#include <format>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace bridge {

// A yyyy-mm-dd day (std::chrono::parse is not in every compiler yet).
inline std::chrono::sys_days parseDay(const std::string& day) {
  int y = 1970, m = 1, d = 1;
  std::sscanf(day.c_str(), "%d-%d-%d", &y, &m, &d);
  return std::chrono::sys_days{std::chrono::year{y} / m / d};
}

// Each market's open (its own time), the start of its day's clock.
struct OpenAt {
  std::string zone;
  int hour, minute;
};
inline const std::map<std::string, OpenAt>& marketOpen() {
  static const std::map<std::string, OpenAt> v{{"UK", {"Europe/London", 8, 0}}, {"EU", {"Europe/Paris", 9, 0}}, {"US", {"America/New_York", 9, 30}},
                                               {"APAC", {"Australia/Sydney", 10, 0}}, {"INDEX", {"Europe/Berlin", 9, 0}}};
  return v;
}

namespace calendar {

// An exchange: its time zone, its usual close (continuous trading's end, hh:mm in its own time), the weekdays it holds no
// session, the days it closes early (its close those days) and the days its list covers (none: no list).
struct Exchange {
  std::string zone, close;
  std::set<std::string> closed;
  std::map<std::string, std::string> early;
  std::string first, last;
};
inline const std::map<std::string, Exchange>& exchanges() {
  static const std::map<std::string, Exchange> v{
      {"NYSE",
       {"America/New_York", "16:00",
        {"2026-01-01", "2026-01-19", "2026-02-16", "2026-04-03", "2026-05-25", "2026-06-19", "2026-07-03", "2026-09-07", "2026-11-26", "2026-12-25",
         "2027-01-01", "2027-01-18", "2027-02-15", "2027-03-26", "2027-05-31", "2027-06-18", "2027-07-05", "2027-09-06", "2027-11-25", "2027-12-24",
         "2028-01-17", "2028-02-21", "2028-04-14", "2028-05-29", "2028-06-19", "2028-07-04", "2028-09-04", "2028-11-23", "2028-12-25"},
        {{"2026-11-27", "13:00"}, {"2026-12-24", "13:00"}, {"2027-11-26", "13:00"}, {"2028-07-03", "13:00"}, {"2028-11-24", "13:00"}},
        "2026-01-01", "2028-12-31"}},
      {"LSE",
       {"Europe/London", "16:30",
        {"2026-12-25", "2026-12-28", "2027-01-01", "2027-03-26", "2027-03-29", "2027-05-03", "2027-05-31", "2027-08-30", "2027-12-27",
         "2027-12-28", "2028-01-03", "2028-04-14", "2028-04-17", "2028-05-01", "2028-05-29", "2028-08-28", "2028-12-25", "2028-12-26"},
        {{"2026-12-24", "12:30"}, {"2026-12-31", "12:30"}, {"2027-12-24", "12:30"}, {"2027-12-31", "12:30"}, {"2028-12-22", "12:30"}, {"2028-12-29", "12:30"}},
        "2026-12-24", "2028-12-31"}},
      {"ENX",
       {"Europe/Paris", "17:30",
        {"2026-01-01", "2026-04-03", "2026-04-06", "2026-05-01", "2026-12-25", "2027-01-01", "2027-03-26", "2027-03-29"},
        {{"2026-12-24", "13:55"}, {"2026-12-31", "13:55"}, {"2027-12-24", "13:55"}, {"2027-12-31", "13:55"}},
        "2026-01-01", "2027-12-31"}},
      {"XETR",
       {"Europe/Berlin", "17:30",
        {"2026-01-01", "2026-04-03", "2026-04-06", "2026-05-01", "2026-12-24", "2026-12-25", "2026-12-31", "2027-01-01", "2027-03-26",
         "2027-03-29", "2027-12-24", "2027-12-31", "2028-04-14", "2028-04-17", "2028-05-01", "2028-12-25", "2028-12-26"},
        {{"2026-12-30", "14:00"}},
        "2026-01-01", "2028-12-31"}},
      {"ASX",
       {"Australia/Sydney", "16:00",
        {"2026-01-01", "2026-01-26", "2026-04-03", "2026-04-06", "2026-06-08", "2026-12-25", "2026-12-28", "2027-01-01", "2027-01-26",
         "2027-03-26", "2027-03-29", "2027-06-14", "2027-12-27", "2027-12-28"},
        {{"2026-12-24", "14:10"}, {"2026-12-31", "14:10"}, {"2027-12-24", "14:10"}, {"2027-12-31", "14:10"}},
        "2026-01-01", "2027-12-31"}},
      {"SGX", {"Asia/Singapore", "17:00", {}, {}, "", ""}}};
  return v;
}
// A market's exchange (its desk's days), and a share's: by its ticker's prefix (EXCHANGE:SYMBOL), else its market's.
inline const std::string& exchangeOf(const std::string& market) {
  static const std::map<std::string, std::string> v{{"US", "NYSE"}, {"UK", "LSE"}, {"EU", "ENX"}, {"APAC", "ASX"}, {"INDEX", "XETR"}};
  static const std::string none;
  const auto it = v.find(market);
  return it == v.end() ? none : it->second;
}
inline std::string exchangeOf(const std::string& market, const std::string& ticker) {
  static const std::map<std::string, std::string> v{{"AMS", "ENX"},  {"PAR", "ENX"},  {"BRU", "ENX"},    {"LIS", "ENX"},  {"FRA", "XETR"},
                                                    {"ASX", "ASX"},  {"SGX", "SGX"},  {"NYSE", "NYSE"},  {"NASDAQ", "NYSE"}, {"AMEX", "NYSE"},
                                                    {"ARCA", "NYSE"}, {"BATS", "NYSE"}};
  const auto k = ticker.find(':');
  const auto it = k == std::string::npos ? v.end() : v.find(ticker.substr(0, k));
  return it == v.end() ? exchangeOf(market) : it->second;
}
inline const Exchange* listOf(const std::string& exchange) {
  const auto it = exchanges().find(exchange);
  return it == exchanges().end() ? nullptr : &it->second;
}

inline bool weekday(const std::string& day) { return std::chrono::weekday{parseDay(day)}.iso_encoding() < 6; }
inline bool exchangeSession(const std::string& exchange, const std::string& day) {
  const Exchange* e = listOf(exchange);
  return weekday(day) && !(e && e->closed.count(day));
}
inline std::string exchangeEarly(const std::string& exchange, const std::string& day) {
  const Exchange* e = listOf(exchange);
  if (!e) return "";
  const auto it = e->early.find(day);
  return it == e->early.end() ? "" : it->second;
}
// When the exchange's continuous trading ends on the day (UTC; an exchange not listed: 16:00 UTC).
inline std::chrono::sys_seconds closesAt(const std::string& exchange, const std::string& day) {
  using namespace std::chrono;
  const Exchange* e = listOf(exchange);
  const std::string early = exchangeEarly(exchange, day), hm = !early.empty() ? early : e ? e->close : "16:00";
  const local_seconds t{local_days{parseDay(day).time_since_epoch()} + hours(std::stoi(hm.substr(0, 2))) + minutes(std::stoi(hm.substr(3, 2)))};
  return floor<seconds>(zoned_time{e ? e->zone : "UTC", t}.get_sys_time());
}

// Whether the market's list knows the day.
inline bool covered(const std::string& market, const std::string& day) {
  const Exchange* e = listOf(exchangeOf(market));
  return e && !e->first.empty() && day >= e->first && day <= e->last;
}
// The market holds a session on the day.
inline bool session(const std::string& market, const std::string& day) { return exchangeSession(exchangeOf(market), day); }
// The day's close when it is early (hh:mm, the market's own time); "" a full session.
inline std::string earlyClose(const std::string& market, const std::string& day) { return exchangeEarly(exchangeOf(market), day); }
// A share listed on another exchange than its market's trades on the day only when its exchange holds a session and
// trades until the market's close at least (the desk's closing steps); one on the market's own exchange always (its
// days are the desk's: the schedule starts no step on a day without a session).
inline bool shareOpen(const std::string& market, const std::string& ticker, const std::string& day) {
  const std::string ex = exchangeOf(market, ticker), own = exchangeOf(market);
  return ex == own || (exchangeSession(ex, day) && closesAt(ex, day) >= closesAt(own, day));
}
// A full session: held and not closing early.
inline bool fullSession(const std::string& market, const std::string& day) { return session(market, day) && earlyClose(market, day).empty(); }

// The first and the last session of the day's week (Monday to Friday); "" none (a week without a session).
inline std::string weekFirst(const std::string& market, const std::string& day) {
  const auto d = parseDay(day);
  const auto monday = d - std::chrono::days(std::chrono::weekday{d}.iso_encoding() - 1);
  for (int i = 0; i < 5; ++i)
    if (const std::string s = std::format("{:%F}", monday + std::chrono::days(i)); session(market, s)) return s;
  return "";
}
inline std::string weekLast(const std::string& market, const std::string& day) {
  const auto d = parseDay(day);
  const auto monday = d - std::chrono::days(std::chrono::weekday{d}.iso_encoding() - 1);
  for (int i = 4; i >= 0; --i)
    if (const std::string s = std::format("{:%F}", monday + std::chrono::days(i)); session(market, s)) return s;
  return "";
}
// The day's session in its week (1 the first) and the week's sessions, Monday to Friday: {4, 4} for Thursday 24 Dec 2026
// in the US (Christmas on the Friday).
inline std::pair<int, int> weekSession(const std::string& market, const std::string& day) {
  const auto d = parseDay(day);
  const auto monday = d - std::chrono::days(std::chrono::weekday{d}.iso_encoding() - 1);
  int k = 0, all = 0;
  for (int i = 0; i < 5; ++i)
    if (const std::string s = std::format("{:%F}", monday + std::chrono::days(i)); session(market, s)) ++all, k += s <= day;
  return {k, all};
}
// The last session before the day.
inline std::string previousSession(const std::string& market, const std::string& day) {
  auto d = parseDay(day);
  for (int i = 0; i < 15; ++i) {
    d -= std::chrono::days(1);
    if (const std::string s = std::format("{:%F}", d); session(market, s)) return s;
  }
  return std::format("{:%F}", d);
}

// The market's sessions from the day on (the day itself when it holds one), at most n: each its day, its open and its
// close (UTC; an early close's).
struct Session {
  std::string day;
  std::chrono::sys_seconds opens, closes;
};
inline std::vector<Session> upcoming(const std::string& market, const std::string& day, int n) {
  using namespace std::chrono;
  std::vector<Session> out;
  const auto it = marketOpen().find(market);
  if (it == marketOpen().end()) return out;
  const OpenAt& o = it->second;
  for (auto d = parseDay(day); int(out.size()) < n && d < parseDay(day) + days(30); d += days(1)) {
    const std::string s = std::format("{:%F}", d);
    if (!session(market, s)) continue;
    const local_seconds open{local_days{d.time_since_epoch()} + hours(o.hour) + minutes(o.minute)};
    out.push_back({s, floor<seconds>(zoned_time{o.zone, open}.get_sys_time()), closesAt(exchangeOf(market), s)});
  }
  return out;
}

}  // namespace calendar

// Each market's regular session in minutes: its open to its exchange's usual close (its daily volatility spread over them:
// a bar's normal volatility); 390 a market not known.
inline int sessionMinutes(const std::string& market) {
  const auto o = marketOpen().find(market);
  const calendar::Exchange* e = calendar::listOf(calendar::exchangeOf(market));
  if (o == marketOpen().end() || !e) return 390;
  return std::stoi(e->close.substr(0, 2)) * 60 + std::stoi(e->close.substr(3, 2)) - o->second.hour * 60 - o->second.minute;
}

}  // namespace bridge
