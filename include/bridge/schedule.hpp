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
// The index trade (bridge/dip.hpp; INDEX's, on New York's sessions and times, C: its close, 13:00 on an early-closing day):
//   dip-plan    04:00 to C-10, every 3 hours: the rule learnt again
//   dip-guard   04:00 to C+55, every 5 minutes while it holds: its stop kept working and raised
//   dip-close   C+18 to C+50, every 2 minutes until done: sold when the fund recovered, else bought on a weak close (not on
//               an early-closing day: the CFD stops with the market); the week's last session: from C-5, what it holds sold
// The night trades (bridge/night.hpp; the market's own sessions, O and C its open and close):
//   night-open  O+2 to C, every 5 minutes until done, holding from an earlier day: the auction's sales noted, a missed one made
//   night-plan  O+30 to C-30, hourly until done: whether IBKR would take the buy and the auction's sale
//   night-buy   ten minutes before the close, every 2 minutes until done, 3 times at most; not on an early-closing day, nor
//               while the near-close buy runs (what it bought is no longer the market's money)
//   night-sell  C+25 to C+300, every 10 minutes until done, while it holds; night-check: the same from O-180 to O-3
// The world fund (bridge/fund.hpp; the UK's, on London's sessions):
//   fund        10:00 to 20 minutes before the close step, every 10 minutes until done, 6 times at most: kept at its part
#pragma once

#include <algorithm>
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
  bool session = true;                        // the market holds a session today (bridge/calendar.hpp)
  std::string closesAt;                       // today's close when early (hh:mm, the market's time); "" the usual
  bool dip = false;                           // the index trade is the market's, and New York holds a session today
  bool dipHeld = false, dipLast = false;      // it holds a position; the week's last session in New York
  std::string dipCloses;                      // New York's close when early (hh:mm); "" the usual
  bool fund = false;                          // the world fund is the market's
  bool night = false;                         // the market has night trades (every one but INDEX)
  std::string nightSince;                     // what they hold was bought on this day (the earliest; "" nothing held)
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

// May the step be tried now: at most `most` times a day (0: no limit), `everyMin` minutes apart.
inline bool mayTry(const World& w, const std::string& step, double everyMin, int most) {
  const auto it = w.attempts.find(step);
  if (it == w.attempts.end()) return true;
  if (most > 0 && it->second.count >= most) return false;
  return it->second.last == sys_seconds{} || w.now - it->second.last >= seconds(static_cast<long long>(everyMin * 60));
}

// What is wrong with a market's search for new buys after its day's checks ("" nothing): with money, after an hour of
// checks (12: they start 30 minutes before the open, and IBKR's prices come 20 minutes after it), no share beyond its
// plans was judged though some are left (29 Dec: every market's checks ran and none searched, a setting had switched it
// off; nothing said so); or, in any market, the engine has not answered the last two checks (the same day: it refused
// the arguments of the scans made before it). `search`: the book's `discover` with `funded`.
inline std::string searchFault(int count, const ojson& search) {
  if (search.is_object() && search.value("unanswered", 0) > 1) return std::format("the engine did not answer the last {} checks", search.value("unanswered", 0));
  if (count < 12 || !search.is_object() || !search.value("funded", false) || search.value("searched", 0) > 0 || search.value("whole", false)) return "";
  const int tried = search.value("tried", 0);
  return tried > 0 ? std::format("IBKR gave no 5-minute prices for any of the {} shares searched today", tried) : std::format("no new share searched in {} checks today", count);
}
// A market's checks of the day (the desk's: their count, the last one's time and outcome, the shares searched and what is
// wrong with the search) after one more: a new day (or none yet) starts again from 0.
inline void countCheck(ojson& c, const std::string& day, const std::string& at, bool ok, const std::string& acted, const ojson& search) {
  if (!c.is_object() || c.value("day", std::string()) != day) c = {{"day", day}, {"count", 0}};
  c["count"] = c.value("count", 0) + 1;
  c["last"] = at, c["ok"] = ok, c["acted"] = acted;
  c["searched"] = search.is_object() ? search.value("searched", 0) : 0, c["fault"] = searchFault(c["count"], search);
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
  if (w.dip && up && !running("dip-plan") && !running("dip-guard") && !running("dip-close")) {
    const bool soon = !w.dipCloses.empty();
    const auto shut = [&](int add) { return at("US", soon ? w.dipCloses : usualClose("US"), w.now, add); };
    const auto from = at("US", "04:00", w.now);
    if (!isDone("dip-close") && (w.dipLast ? between(shut(-5), shut(soon ? 10 : 45)) : !soon && between(shut(18), shut(50))) && mayTry(w, "dip-close", 2, 0))
      out.push_back("dip-close");
    else if (w.dipHeld && between(from, shut(soon ? 10 : 55)) && mayTry(w, "dip-guard", 5, 0)) out.push_back("dip-guard");
    else if (between(from, shut(-10)) && mayTry(w, "dip-plan", 180, 0)) out.push_back("dip-plan");
  }
  if (!w.session) return out;
  if (w.fund && up && between(at(m, "10:00", w.now), close(-20)) && !isDone("fund") && !running("fund") && mayTry(w, "fund", 10, 6)) out.push_back("fund");
  if (w.night && up && std::none_of(w.running.begin(), w.running.end(), [](const auto& s) { return s.starts_with("night-"); })) {
    const auto& o = marketOpen().at(m);
    const auto opens = [&](int add) { return at(m, std::format("{:02}:{:02}", o.hour, o.minute), w.now, add); };
    const auto shut = [&](int add) { return at(m, usualClose(m), w.now, add - early); };
    const bool held = !w.nightSince.empty(), before = held && w.nightSince < day(m, w.now);
    const auto step = [&](const char* s, sys_seconds from, sys_seconds to, double every, int most) {
      if (between(from, to) && !isDone(s) && mayTry(w, s, every, most)) out.push_back(s);
    };
    if (before) step("night-check", opens(-180), opens(-3), 10, 0), step("night-open", opens(2), shut(0), 5, 0);
    step("night-plan", opens(30), shut(-30), 60, 0);
    if (w.buysOn && early == 0 && !w.running.contains("hold-near")) step("night-buy", at(m, opening::hhmm(near::times().at(m).buy), w.now), at(m, opening::hhmm(near::times().at(m).buy), w.now, 6), 2, 3);
    if (held) step("night-sell", shut(25), shut(300), 10, 0);
  }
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
  // the near-close buy (scan/near.hpp), after the close's sales, from 5 minutes before its time to 5 after
  if (const auto n = near::times().find(m); hold && up && w.buysOn && n != near::times().end() && isDone("hold-close") && !protect &&
      between(at(m, opening::hhmm(n->second.buy), w.now, -5 - early), at(m, opening::hhmm(n->second.buy), w.now, 5 - early)) && !isDone("hold-near") && mayTry(w, "hold-near", 3, 2))
    out.push_back("hold-near");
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
  if (between(report(0), report(180)) && !isDone("report") && mayTry(w, "report", 10, 0)) out.push_back("report");
  return out;
}

}  // namespace bridge::schedule
