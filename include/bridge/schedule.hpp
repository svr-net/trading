// The bridge's day (apps/ofm_bridge): which steps start now in a market, as a pure function of the time, the day's
// done marks, the attempts so far, what is running and whether IB Gateway answers. The bridge's scheduler asks it every 30 seconds and starts what it names; the checks walk whole
// days through it (tests/bridge/schedule_check.cpp). Times are the market's own (summer and winter), overridable as
// AUTO_<MARKET>_PLACE / _CLOSE / _REPORT.
//
// A market's day (automatic markets):
//   leftovers   the model's shares from earlier days sold, from 30 minutes before the placing to 15 before the close
//   place       the day's orders checked (a multi-day book: placed by hold-place), once the leftovers are settled
//   hold-place  the multi-day book placed (once `place` is done)
//   hold-protect  every 5 minutes from the placing to the close (buy-backs, the 5-minute rule)
//   close       at the close step's time (9 minutes' window): today's day orders sold in the closing auction
//   hold-close  the multi-day book's close, in the same window; hold-record its catch-up within 6 hours after
//   flat        30 minutes to 4 hours after the close: is any of the model's shares still held?
//   report      the day's fills into the history, from the report's time (3 hours' window)
//   bars        IBKR's daily bars, 15 minutes to 6 hours after the report, in every market (Saturdays from AUTO_BARS as well,
//               automatic markets)
//   intraday    the day's 5-minute bars, 30 minutes to 6 hours after the report
// The PSAR book (PSAR markets, automatic or not): `psar` from 5 minutes before its session to 5 minutes after its
// close while its session is not running; a PSAR market that is not automatic still fetches its 5-minute bars after.
#pragma once

#include <chrono>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bridge/csv.hpp"
#include "bridge/holds.hpp"

namespace bridge::schedule {

using namespace std::chrono;

struct Times {
  std::string place, close, report;  // hh:mm, the market's time
};
inline const std::map<std::string, Times>& times() {
  static const std::map<std::string, Times> t = [] {
    std::map<std::string, Times> d{{"UK", {"07:45", "16:20", "16:45"}}, {"US", {"09:20", "15:40", "16:10"}}, {"EU", {"08:45", "17:20", "17:50"}},
                                   {"APAC", {"09:45", "15:50", "16:30"}}, {"INDEX", {"08:46", "17:21", "17:55"}}};
    for (auto& [m, x] : d) {
      x.place = bridge::env(("AUTO_" + m + "_PLACE").c_str(), x.place), x.close = bridge::env(("AUTO_" + m + "_CLOSE").c_str(), x.close);
      x.report = bridge::env(("AUTO_" + m + "_REPORT").c_str(), x.report);
    }
    return d;
  }();
  return t;
}
// The PSAR book's sessions (the regular sessions, the 5-minute bars' day).
inline const std::map<std::string, std::pair<std::string, std::string>>& psarSessions() {
  static const std::map<std::string, std::pair<std::string, std::string>> s{{"UK", {"08:00", "16:30"}}, {"US", {"09:30", "16:00"}}};
  return s;
}

inline const time_zone* zoneOf(const std::string& market) { return locate_zone(marketOpen().at(market).zone); }

// The market's local hh:mm today, as a moment (`minutes` added).
inline sys_seconds at(const std::string& market, const std::string& hhmm, sys_seconds now, int add = 0) {
  const auto* z = zoneOf(market);
  const auto local = zoned_time(z, now).get_local_time();
  const auto day = floor<days>(local);
  const int h = std::stoi(hhmm.substr(0, 2)), m = std::stoi(hhmm.substr(3, 2));
  return floor<seconds>(z->to_sys(local_seconds(day) + hours(h) + minutes(m + add), choose::earliest));
}
// The market's day (yyyy-mm-dd) and weekday (Monday 1 .. Sunday 7).
inline std::string day(const std::string& market, sys_seconds now) {
  return std::format("{:%F}", floor<days>(zoned_time(zoneOf(market), now).get_local_time()));
}
inline unsigned weekday(const std::string& market, sys_seconds now) {
  return std::chrono::weekday{floor<days>(zoned_time(zoneOf(market), now).get_local_time())}.iso_encoding();
}

struct Attempt {
  int count = 0;
  sys_seconds last{};
};

// What the scheduler knows of a market now.
struct World {
  sys_seconds now;
  std::set<std::string> done;                // today's done marks
  std::map<std::string, Attempt> attempts;   // today's attempts by step
  std::set<std::string> running;             // the market's steps running
  bool gatewayUp = true;                      // IB Gateway's API answers (the watchdog; unknown: up)
  bool barsRunning = false;                   // a bars fetch (any market) running
  bool stepsPending = false;                  // a step of the day (any market) running or its report due
  bool buysOn = true;                         // automatic buying on (config/nas-buys.json)
  bool holdBook = false;                      // the market's orders are a multi-day book
  bool automatic = true;                      // the market is automatic (AUTO_MARKETS)
  bool psar = false;                          // the market trades the PSAR book
  bool psarRunning = false;                   // its PSAR session is running
  bool weekends = false;                      // AUTO_WEEKENDS
  bool barsDaily = true, intradayOn = true;   // BARS_DAILY, INTRADAY
  std::string barsSaturday = "06:00";         // AUTO_BARS ("": none)
};

// May the step be tried now: at most `most` times a day (0: no limit), `everyMin` minutes apart.
inline bool mayTry(const World& w, const std::string& step, int everyMin, int most) {
  const auto it = w.attempts.find(step);
  if (it == w.attempts.end()) return true;
  if (most > 0 && it->second.count >= most) return false;
  return it->second.last == sys_seconds{} || w.now - it->second.last >= minutes(everyMin);
}

// The steps to start now in the market, in order.
inline std::vector<std::string> due(const std::string& m, const World& w) {
  std::vector<std::string> out;
  const auto isDone = [&](const std::string& s) { return w.done.count(s) > 0; };
  const auto running = [&](const std::string& s) { return w.running.count(s) > 0; };
  const auto between = [&](sys_seconds a, sys_seconds b) { return w.now >= a && w.now < b; };
  const unsigned wd = weekday(m, w.now);
  // the PSAR book: its session's program, and a market that is not automatic still fetches its 5-minute bars
  if (w.psar && psarSessions().count(m) && wd < 6) {
    const auto& [o, c] = psarSessions().at(m);
    if (w.gatewayUp && !w.psarRunning && between(at(m, o, w.now, -5), at(m, c, w.now, 5)) && mayTry(w, "psar", 1, 0)) out.push_back("psar");
    if (!w.automatic && w.intradayOn && between(at(m, c, w.now, 40), at(m, c, w.now, 360)) && !isDone("intraday") && !w.barsRunning && !w.stepsPending &&
        mayTry(w, "intraday", 30, 3))
      out.push_back("intraday");
  }
  // IBKR's daily bars, in every market the scans read (automatic or not: a market not traded still needs its bars for
  // its scan and its record), 15 minutes to 6 hours after its report
  const auto& t = times().at(m);
  const bool up = w.gatewayUp;
  if ((wd < 6 || w.weekends) && w.barsDaily && up && between(at(m, t.report, w.now, 15), at(m, t.report, w.now, 360)) && !isDone("bars") &&
      !w.barsRunning && !w.stepsPending && mayTry(w, "bars", 20, 4))
    out.push_back("bars");
  if (!w.automatic) return out;
  if (wd == 6 && !w.barsSaturday.empty() && between(at(m, w.barsSaturday, w.now), at(m, w.barsSaturday, w.now, 240)) && !isDone("bars") && !w.barsRunning &&
      mayTry(w, "bars", 10, 0))
    out.push_back("bars");
  if (wd >= 6 && !w.weekends) return out;
  if (w.intradayOn && up && between(at(m, t.report, w.now, 30), at(m, t.report, w.now, 360)) && !isDone("intraday") && !w.barsRunning && !w.stepsPending &&
      mayTry(w, "intraday", 30, 3) && std::find(out.begin(), out.end(), "intraday") == out.end())
    out.push_back("intraday");
  const bool session = between(at(m, t.place, w.now, -30), at(m, t.close, w.now, -15));
  if (up && session && !isDone("leftovers") && mayTry(w, "leftovers", 5, 3)) out.push_back("leftovers");
  const auto lt = w.attempts.find("leftovers");
  const bool settled = isDone("leftovers") || (lt != w.attempts.end() && lt->second.count > 0 && !running("leftovers"));
  const bool placing = between(at(m, t.place, w.now), at(m, t.close, w.now, -15));
  if (up && settled && placing && !isDone("place") && w.buysOn && mayTry(w, "place", 5, 4)) out.push_back("place");
  if (between(at(m, t.close, w.now), at(m, t.close, w.now, 9)) && !isDone("close") && mayTry(w, "close", 1, 0)) out.push_back("close");
  const bool hold = w.holdBook, protect = running("hold-protect");
  if (hold && up && isDone("place") && placing && !isDone("hold-place") && !running("place") && !protect && w.buysOn && mayTry(w, "hold-place", 5, 3))
    out.push_back("hold-place");
  if (hold && up && between(at(m, t.close, w.now), at(m, t.close, w.now, 9)) && !isDone("hold-close") && !protect && mayTry(w, "hold-close", 2, 3))
    out.push_back("hold-close");
  // its window missed (IB Gateway down or hung at the close, 24 Nov): caught up within 6 hours of the close
  if (hold && up && between(at(m, t.close, w.now, 10), at(m, t.close, w.now, 360)) && isDone("hold-place") && !isDone("hold-close") && !running("hold-close") &&
      !protect && mayTry(w, "hold-record", 10, 3))
    out.push_back("hold-record");
  if (hold && up && between(at(m, t.place, w.now), at(m, t.close, w.now)) && !running("hold-place") && !running("hold-close") && !protect &&
      mayTry(w, "hold-protect", 5, 0))
    out.push_back("hold-protect");
  if (up && between(at(m, t.close, w.now, 30), at(m, t.close, w.now, 240)) && !isDone("flat") && mayTry(w, "flat", 10, 0)) out.push_back("flat");
  if (between(at(m, t.report, w.now), at(m, t.report, w.now, 180)) && !isDone("report") && mayTry(w, "report", 10, 0)) out.push_back("report");
  return out;
}

}  // namespace bridge::schedule
