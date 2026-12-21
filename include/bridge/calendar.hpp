// The US exchanges' calendar: which days hold a session, when each closes, and each week's first and last session.
// NYSE's holidays and its 1:00 p.m. early closes for 2026 to 2028, as NYSE Group announced them on 23 Dec 2025
// (ir.theice.com, "NYSE Group Announces 2026, 2027 and 2028 Holiday and Early Closings Calendar"); the years after
// need adding when NYSE announces them (`covered` says which days the list knows). Other markets: every weekday a
// full session (no list yet). Weekly momentum (bridge/momentum.hpp) buys on a week's first session and sells at its
// last session's close; the last half-hour (bridge/late.hpp) trades only on full sessions.
#pragma once

#include <chrono>
#include <format>
#include <set>
#include <string>
#include <utility>

#include "bridge/holds.hpp"

namespace bridge::calendar {

inline const std::set<std::string>& usHolidays() {
  static const std::set<std::string> v{
      "2026-01-01", "2026-01-19", "2026-02-16", "2026-04-03", "2026-05-25", "2026-06-19", "2026-07-03", "2026-09-07", "2026-11-26", "2026-12-25",
      "2027-01-01", "2027-01-18", "2027-02-15", "2027-03-26", "2027-05-31", "2027-06-18", "2027-07-05", "2027-09-06", "2027-11-25", "2027-12-24",
      "2028-01-17", "2028-02-21", "2028-04-14", "2028-05-29", "2028-06-19", "2028-07-04", "2028-09-04", "2028-11-23", "2028-12-25"};
  return v;
}
// the days NYSE closes at 13:00 (New York)
inline const std::set<std::string>& usEarlyCloses() {
  static const std::set<std::string> v{"2026-11-27", "2026-12-24", "2027-11-26", "2028-07-03", "2028-11-24"};
  return v;
}

// Whether the list knows the day (the US from 2026 to 2028; any other market: never, its weekdays taken as sessions).
inline bool covered(const std::string& market, const std::string& day) { return market == "US" && day >= "2026-01-01" && day <= "2028-12-31"; }

inline bool weekday(const std::string& day) { return std::chrono::weekday{parseDay(day)}.iso_encoding() < 6; }

// The market holds a session on the day.
inline bool session(const std::string& market, const std::string& day) {
  return weekday(day) && !(market == "US" && usHolidays().count(day));
}
// The day's close when it is early (hh:mm, the market's own time); "" a full session.
inline std::string earlyClose(const std::string& market, const std::string& day) {
  return market == "US" && usEarlyCloses().count(day) ? "13:00" : "";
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

}  // namespace bridge::calendar
