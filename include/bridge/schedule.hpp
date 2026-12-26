// The bridge's day (apps/ofm_bridge): which steps start now in a market, as a pure function of the time, the day's
// done marks, the attempts so far, what is running and whether IB Gateway answers. The bridge's scheduler asks it every 30 seconds and starts what it names; the checks walk whole
// days through it (tests/bridge/schedule_check.cpp). Times are the market's own (summer and winter), overridable as
// AUTO_<MARKET>_PLACE / _CLOSE / _REPORT.
//
// A market's day (automatic markets; only on a day its exchange holds a session, bridge/calendar.hpp, an early close
// bringing the close and every step after it forward by as much):
//   leftovers   the model's shares from earlier days sold, from 30 minutes before the placing to 15 before the close
//   place       the day's orders checked (a multi-day book: placed by hold-place), once the leftovers are settled
//   hold-place  the multi-day book placed (once `place` is done)
//   hold-protect  from 15 minutes before the open to the close: every 5 minutes (each 5-minute bar), the brackets kept
//               working and the engine's rescan on the session so far; none while the day's orders are being placed
//   close       at the close step's time (9 minutes' window): today's day orders sold at market before the close
//   hold-close  the multi-day book's close, in the same window; hold-record its catch-up within 6 hours after
//   flat        30 minutes to 4 hours after the close: is any of the model's shares still held?
//   report      the day's fills into the history, from the report's time (3 hours' window)
//   bars        IBKR's daily bars, 15 minutes to 6 hours after the report, in every market (Saturdays from AUTO_BARS as well,
//               automatic markets)
//   intraday    the day's 5-minute bars, 30 minutes to 6 hours after the report
// The last half-hour (bridge/late.hpp; a market with "late" on, US at 15:30, AUTO_US_LATE):
//   late-enter  its time to 10 minutes after (up to 3 tries, 2 minutes apart): the day's picks placed at market
//   late-cover  1 to 18 minutes after it, every 2 minutes: the stops and take-profits, the closing-auction orders (NYSE
//               takes them until 15:50)
//   late-final  19 minutes after it (15:49): the stops and take-profits cancelled, the closing-auction orders matched
//               to what is left, before the auction takes no cancel
//   late-close  22 to 28 minutes after it: anything no closing-auction order closes, closed at market
//   late-after  35 minutes to 4.5 hours after it: the day's result; anything still held noted for the next open
//   late-left   from the next session's open to 5 minutes before its time: the last session's leftovers closed
//   (only on a full session: none on a holiday or an early-closing day, bridge/calendar.hpp)
// Weekly momentum (bridge/momentum.hpp; a market with "momentum" on, US at 10:00, AUTO_US_MOMENTUM; C: the day's close,
// 13:00 on an early-closing day):
//   mom-enter   the week's first session, its time to 30 minutes after (up to 3 tries, 5 minutes apart): the top names
//               bought at market
//   mom-fills   the same day, 35 minutes after its time to C+240, every 15 minutes: the buys' fills kept, those of a buy
//               still working at the close too (21 Dec: MANH's), and the week's picks rebuilt from IBKR if the state lost them;
//               on every other session the week's picks are held, C+5 to C+240 too: the day's sales kept (a stop or take-profit
//               that fills after the session's last check: 22 Dec, BRZE's at the close and CRL's after it)
//   mom-guard   every session the week's picks are held, from 7 minutes after the open (the session's first rescan) to
//               C-1 (C-30 on the week's last session), every 5 minutes: each held pick's learnt take-profit and stop
//               kept working at IBKR
//   mom-cover   the week's last session, C-29 to C-12, every 2 minutes: the take-profits and stops cancelled, the
//               closing-auction sales
//   mom-close   C-8 to C-2: what no closing-auction order sells, sold at market
//   mom-after   C+5 to C+270: the week's result; anything still held noted for the next open
//   mom-left    from a session's open to 30 minutes before its close: what an earlier week left, sold at market
#pragma once

#include <chrono>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bridge/calendar.hpp"
#include "bridge/csv.hpp"
#include "bridge/holds.hpp"

namespace bridge::schedule {

using namespace std::chrono;

struct Times {
  std::string place, close, report;  // hh:mm, the market's time
};
inline const std::map<std::string, Times>& times() {
  static const std::map<std::string, Times> t = [] {
    std::map<std::string, Times> d{{"UK", {"", "16:20", "16:45"}}, {"US", {"", "15:40", "16:10"}}, {"EU", {"", "17:20", "17:50"}},
                                   {"APAC", {"", "15:50", "16:30"}}, {"INDEX", {"", "17:21", "17:55"}}};
    for (auto& [m, x] : d) {
      // the minute the model buys at (scan/opening.hpp): 5 minutes after the open
      x.place = bridge::env(("AUTO_" + m + "_PLACE").c_str(), opening::hhmm(opening::entryOf(m))), x.close = bridge::env(("AUTO_" + m + "_CLOSE").c_str(), x.close);
      x.report = bridge::env(("AUTO_" + m + "_REPORT").c_str(), x.report);
    }
    return d;
  }();
  return t;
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
  bool buysOn = true;                         // automatic buying on (config/buys.json)
  bool holdBook = false;                      // the market's orders are a multi-day book
  bool automatic = true;                      // the market is automatic (AUTO_MARKETS)
  bool weekends = false;                      // AUTO_WEEKENDS
  bool barsDaily = true, intradayOn = true;   // BARS_DAILY, INTRADAY
  std::string barsSaturday = "06:00";         // AUTO_BARS ("": none)
  bool late = false;                          // the market trades the last half-hour (LATE_MARKETS)
  bool lateLeft = false;                      // the last half-hour left a position from an earlier session
  bool session = true;                        // the market holds a session today (bridge/calendar.hpp)
  std::string closesAt;                       // today's close when early (hh:mm, the market's time); "" the usual
  bool momentum = false;                      // the market trades weekly momentum (MOMENTUM_MARKETS)
  bool weekFirst = false, weekLast = false;   // today is the week's first / last session
  bool momLeft = false;                       // weekly momentum left a position from an earlier week
  bool momHeld = false;                       // weekly momentum holds this week's picks
};
// The market's usual close (hh:mm): its open and its regular session (the US 16:00, the UK 16:30).
inline std::string usualClose(const std::string& m) {
  const auto& o = marketOpen().at(m);
  const int c = o.hour * 60 + o.minute + sessionMinutes(m);
  return std::format("{:02}:{:02}", c / 60, c % 60);
}
// How many minutes earlier than usual the market closes today (0: the usual close).
inline int earlyBy(const std::string& m, const World& w) {
  if (w.closesAt.empty()) return 0;
  const std::string u = usualClose(m);
  return (std::stoi(u.substr(0, 2)) * 60 + std::stoi(u.substr(3, 2))) - (std::stoi(w.closesAt.substr(0, 2)) * 60 + std::stoi(w.closesAt.substr(3, 2)));
}
// Weekly momentum's buying time in the market (hh:mm; "" none): US 10:00 (AUTO_US_MOMENTUM).
inline std::string momentumAt(const std::string& m) { return m == "US" ? bridge::env("AUTO_US_MOMENTUM", "10:00") : bridge::env(("AUTO_" + m + "_MOMENTUM").c_str(), ""); }
// The last half-hour's time in the market (hh:mm; "" none): US 15:30 (AUTO_US_LATE).
inline std::string lateAt(const std::string& m) { return m == "US" ? bridge::env("AUTO_US_LATE", "15:30") : bridge::env(("AUTO_" + m + "_LATE").c_str(), ""); }

// May the step be tried now: at most `most` times a day (0: no limit), `everyMin` minutes apart.
inline bool mayTry(const World& w, const std::string& step, double everyMin, int most) {
  const auto it = w.attempts.find(step);
  if (it == w.attempts.end()) return true;
  if (most > 0 && it->second.count >= most) return false;
  return it->second.last == sys_seconds{} || w.now - it->second.last >= seconds(static_cast<long long>(everyMin * 60));
}

// A market's checks of the day (the desk's: their count, the last one's time and outcome, the interval) after one more:
// a new day (or none yet) starts again from 0.
inline void countCheck(ojson& c, const std::string& day, const std::string& at, bool ok, const std::string& acted) {
  if (!c.is_object() || c.value("day", std::string()) != day) c = {{"day", day}, {"count", 0}};
  c["count"] = c.value("count", 0) + 1;
  c["last"] = at, c["ok"] = ok, c["acted"] = acted;
}

// The steps to start now in the market, in order.
inline std::vector<std::string> due(const std::string& m, const World& w) {
  std::vector<std::string> out;
  const auto isDone = [&](const std::string& s) { return w.done.count(s) > 0; };
  const auto running = [&](const std::string& s) { return w.running.count(s) > 0; };
  const auto between = [&](sys_seconds a, sys_seconds b) { return w.now >= a && w.now < b; };
  const unsigned wd = weekday(m, w.now);
  // the day's steps go by the exchange's calendar (bridge/calendar.hpp): no trading step on a day it holds no session;
  // an early close brings the close's steps forward with it (the close, the checks, the flat, the report, the data after)
  const auto& t = times().at(m);
  const bool up = w.gatewayUp;
  const int early = earlyBy(m, w);
  const auto close = [&](int add) { return at(m, t.close, w.now, add - early); };
  const auto report = [&](int add) { return at(m, t.report, w.now, add - early); };
  // IBKR's daily bars, in every market the scans read (automatic or not: a market not traded still needs its bars for
  // its scan and its record), 15 minutes to 6 hours after its report
  if ((wd < 6 || w.weekends) && w.barsDaily && up && between(report(15), report(360)) && !isDone("bars") &&
      !w.barsRunning && !w.stepsPending && mayTry(w, "bars", 20, 4))
    out.push_back("bars");
  if (!w.automatic) return out;
  if (wd == 6 && !w.barsSaturday.empty() && between(at(m, w.barsSaturday, w.now), at(m, w.barsSaturday, w.now, 240)) && !isDone("bars") && !w.barsRunning &&
      mayTry(w, "bars", 10, 0))
    out.push_back("bars");
  if (wd >= 6 && !w.weekends) return out;
  if (w.intradayOn && up && between(report(30), report(360)) && !isDone("intraday") && !w.barsRunning && !w.stepsPending &&
      mayTry(w, "intraday", 30, 3))
    out.push_back("intraday");
  if (!w.session) return out;
  const bool session = between(at(m, t.place, w.now, -30), close(-15));
  if (up && session && !isDone("leftovers") && mayTry(w, "leftovers", 5, 3)) out.push_back("leftovers");
  const auto lt = w.attempts.find("leftovers");
  const bool settled = isDone("leftovers") || (lt != w.attempts.end() && lt->second.count > 0 && !running("leftovers"));
  const bool placing = between(at(m, t.place, w.now), close(-15));
  if (up && settled && placing && !isDone("place") && w.buysOn && mayTry(w, "place", 5, 4)) out.push_back("place");
  if (between(close(0), close(9)) && !isDone("close") && mayTry(w, "close", 1, 0)) out.push_back("close");
  const bool hold = w.holdBook, protect = running("hold-protect");
  if (hold && up && isDone("place") && placing && !isDone("hold-place") && !running("place") && !protect && w.buysOn && mayTry(w, "hold-place", 5, 3))
    out.push_back("hold-place");
  if (hold && up && between(close(0), close(9)) && !isDone("hold-close") && !protect && mayTry(w, "hold-close", 2, 3))
    out.push_back("hold-close");
  // its window missed (IB Gateway down or hung at the close, 24 Nov): caught up within 6 hours of the close
  if (hold && up && between(close(10), close(360)) && isDone("hold-place") && !isDone("hold-close") && !running("hold-close") &&
      !protect && mayTry(w, "hold-record", 10, 3))
    out.push_back("hold-record");
  // the day's orders before the check's own buys: no check from the placing until they are placed (or 15 minutes on)
  const bool placed = isDone("hold-place") || !w.buysOn || !between(at(m, t.place, w.now), at(m, t.place, w.now, 15));
  const auto& o = marketOpen().at(m);
  if (hold && up && placed && between(at(m, std::format("{:02}:{:02}", o.hour, o.minute), w.now, -15), close(0)) && !running("hold-place") && !running("hold-close") && !protect &&
      mayTry(w, "hold-protect", 5, 0))
    out.push_back("hold-protect");
  if (up && between(close(30), close(240)) && !isDone("flat") && mayTry(w, "flat", 10, 0)) out.push_back("flat");
  const std::string L = w.late ? lateAt(m) : "";
  if (!L.empty() && up) {
    const std::string opens = std::format("{:02}:{:02}", o.hour, o.minute);
    const auto lateRunning = [&] { return running("late-enter") || running("late-cover") || running("late-final") || running("late-close") || running("late-left"); };
    // tried at all (done, or a try that failed after placing some): its positions always covered and closed
    const auto le = w.attempts.find("late-enter");
    const bool entered = isDone("late-enter") || (le != w.attempts.end() && le->second.count > 0);
    const bool full = w.closesAt.empty();  // an early-closing day: no last half-hour (its time is after the close)
    const auto leftEnd = full ? at(m, L, w.now, -5) : at(m, w.closesAt, w.now, -30);
    if (w.lateLeft && between(at(m, opens, w.now, 1), leftEnd) && !isDone("late-left") && !lateRunning() && mayTry(w, "late-left", 10, 0)) out.push_back("late-left");
    if (full && between(at(m, L, w.now), at(m, L, w.now, 10)) && !isDone("late-enter") && !lateRunning() && w.buysOn && mayTry(w, "late-enter", 2, 3)) out.push_back("late-enter");
    if (full && entered && between(at(m, L, w.now, 1), at(m, L, w.now, 18)) && !lateRunning() && mayTry(w, "late-cover", 2, 0)) out.push_back("late-cover");
    if (full && entered && between(at(m, L, w.now, 19), at(m, L, w.now, 20)) && !isDone("late-final") && !lateRunning() && mayTry(w, "late-final", 1, 3))
      out.push_back("late-final");
    if (full && entered && between(at(m, L, w.now, 22), at(m, L, w.now, 28)) && !isDone("late-close") && !lateRunning() && mayTry(w, "late-close", 1, 3))
      out.push_back("late-close");
    if (full && between(at(m, L, w.now, 35), at(m, L, w.now, 270)) && !isDone("late-after") && !lateRunning() && mayTry(w, "late-after", 10, 0))
      out.push_back("late-after");
  }
  const std::string M = w.momentum ? momentumAt(m) : "";
  if (!M.empty() && up) {
    const std::string opens = std::format("{:02}:{:02}", o.hour, o.minute), C = w.closesAt.empty() ? usualClose(m) : w.closesAt;
    const auto momRunning = [&] {
      for (const char* s : {"mom-enter", "mom-fills", "mom-guard", "mom-cover", "mom-close", "mom-after", "mom-left"})
        if (running(s)) return true;
      return false;
    };
    const auto me = w.attempts.find("mom-enter");
    const bool entered = isDone("mom-enter") || (me != w.attempts.end() && me->second.count > 0);
    if (w.momLeft && between(at(m, opens, w.now, 1), at(m, C, w.now, -30)) && !isDone("mom-left") && !momRunning() && mayTry(w, "mom-left", 10, 0))
      out.push_back("mom-left");
    if (w.weekFirst && between(at(m, M, w.now), at(m, M, w.now, 30)) && !isDone("mom-enter") && !momRunning() && w.buysOn && mayTry(w, "mom-enter", 5, 3))
      out.push_back("mom-enter");
    const bool fillsTime = (w.weekFirst && entered && between(at(m, M, w.now, 35), at(m, C, w.now, 240))) || (w.momHeld && !w.weekLast && between(at(m, C, w.now, 5), at(m, C, w.now, 240)));
    if (fillsTime && !momRunning() && mayTry(w, "mom-fills", 15, 0)) out.push_back("mom-fills");
    if (w.momHeld && between(at(m, opens, w.now, 7), at(m, C, w.now, w.weekLast ? -30 : -1)) && !momRunning() && mayTry(w, "mom-guard", 5, 0))
      out.push_back("mom-guard");
    if (w.weekLast && between(at(m, C, w.now, -29), at(m, C, w.now, -12)) && !momRunning() && mayTry(w, "mom-cover", 2, 0)) out.push_back("mom-cover");
    if (w.weekLast && between(at(m, C, w.now, -8), at(m, C, w.now, -2)) && !isDone("mom-close") && !momRunning() && mayTry(w, "mom-close", 1, 3))
      out.push_back("mom-close");
    if (w.weekLast && between(at(m, C, w.now, 5), at(m, C, w.now, 270)) && !isDone("mom-after") && !momRunning() && mayTry(w, "mom-after", 10, 0))
      out.push_back("mom-after");
  }
  if (between(report(0), report(180)) && !isDone("report") && mayTry(w, "report", 10, 0)) out.push_back("report");
  return out;
}

}  // namespace bridge::schedule
