// The bridge's day on GitHub Actions: which steps are due in a market at a given time, from its done-marks (the Java
// bridge's Auto.tick, for a scheduler that runs every 5 minutes and may start late, instead of every 30 seconds). The
// times are the market's own (as the NAS bridge's AUTO_<MARKET>_* defaults); a step is due inside its window until it
// has been done, or tried as often as it may be. The marks live in the store (bridge/cloud/marks/MARKET-DATE.json).
#pragma once

#include <chrono>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/holds.hpp"

namespace bridge::schedule {

using ojson = nlohmann::ordered_json;

struct Times {
  std::string place, close, report;  // hh:mm, the market's time
};
inline const std::map<std::string, Times>& times() {
  static const std::map<std::string, Times> t{{"UK", {"07:45", "16:20", "16:45"}}, {"US", {"09:20", "15:40", "16:10"}}, {"EU", {"08:45", "17:20", "17:50"}},
                                              {"APAC", {"09:45", "15:50", "16:30"}}, {"INDEX", {"08:46", "17:21", "17:55"}}};
  return t;
}

// The market's local time of day hh:mm, today, as a moment.
inline std::chrono::sys_seconds at(const std::string& market, const std::string& hhmm, std::chrono::sys_seconds now) {
  using namespace std::chrono;
  const auto* z = locate_zone(marketOpen().at(market).zone);
  const auto local = zoned_time(z, now).get_local_time();
  const auto day = floor<days>(local);
  const int h = std::stoi(hhmm.substr(0, 2)), m = std::stoi(hhmm.substr(3, 2));
  return floor<seconds>(z->to_sys(local_seconds(day) + hours(h) + minutes(m), choose::earliest));
}
inline bool weekday(const std::string& market, std::chrono::sys_seconds now) {
  using namespace std::chrono;
  const auto local = zoned_time(locate_zone(marketOpen().at(market).zone), now).get_local_time();
  const std::chrono::weekday wd{floor<days>(local)};
  return wd != Saturday && wd != Sunday;
}

inline bool done(const ojson& marks, const std::string& step) { return marks.contains(step) && marks[step].value("ok", false); }
inline int tries(const ojson& marks, const std::string& step) { return marks.contains(step) ? marks[step].value("tries", 0) : 0; }
inline bool may(const ojson& marks, const std::string& step, int most) { return !done(marks, step) && tries(marks, step) < most; }

// What the market's book is and may do today.
struct Book {
  bool hold = false;     // its orders are a multi-day book ("book": "hold")
  bool sameDay = false;  // its orders are held one day ("days": 1): the shadow checks follow them
  bool buys = true;      // new buys allowed (config/nas-buys.json)
};

// The steps due now, in the order they run.
inline std::vector<std::string> due(const std::string& market, std::chrono::sys_seconds now, const ojson& marks, const Book& b) {
  using namespace std::chrono;
  std::vector<std::string> out;
  if (!weekday(market, now)) return out;
  const auto& t = times().at(market);
  const auto place = at(market, t.place, now), close = at(market, t.close, now), report = at(market, t.report, now);
  const auto& o = marketOpen().at(market);
  const auto open = at(market, std::format("{:02}:{:02}", o.hour, o.minute), now);
  const auto in = [&](sys_seconds a, sys_seconds z) { return now >= a && now < z; };
  // the model's shares from earlier days, sold at the next price (before the day's placing)
  if (in(place - minutes(30), close - minutes(15)) && may(marks, "leftovers", 3)) out.push_back("leftovers");
  const bool settled = done(marks, "leftovers") || tries(marks, "leftovers") > 0 || (!out.empty() && out.back() == "leftovers");
  if (b.hold && b.buys && settled && in(place, close - minutes(15)) && may(marks, "hold-place", 3)) out.push_back("hold-place");
  if (b.hold && in(place, close) && (done(marks, "hold-place") || (!out.empty() && out.back() == "hold-place"))) out.push_back("hold-protect");
  if (b.sameDay && in(open + minutes(6), close)) out.push_back("shadow");
  // the closing auction: from 10 minutes before the close step's time (a late start is the usual case), once
  // (today's day orders: cancelled and what they bought sold in the auction; the multi-day book's own close too)
  if (in(close - minutes(10), close + minutes(9)) && may(marks, "close", 2)) out.push_back("close");
  if (b.hold && in(close - minutes(10), close + minutes(9)) && may(marks, "hold-close", 2)) out.push_back("hold-close");
  // its window missed: the day's buys recorded and their stops placed, within 6 hours of the close
  if (b.hold && in(close + minutes(10), close + minutes(360)) && done(marks, "hold-place") && !done(marks, "hold-close") && may(marks, "hold-record", 3))
    out.push_back("hold-record");
  if (in(report, report + minutes(180)) && may(marks, "report", 3)) out.push_back("report");
  if (in(place - minutes(30), report + minutes(180))) out.push_back("state");
  return out;
}

// The daily bars are due after the report (from 15 minutes to 6 hours after it), once.
inline bool barsDue(const std::string& market, std::chrono::sys_seconds now, const ojson& marks) {
  using namespace std::chrono;
  if (!weekday(market, now)) return false;
  const auto report = at(market, times().at(market).report, now);
  return now >= report + minutes(15) && now < report + minutes(360) && may(marks, "bars", 3);
}

}  // namespace bridge::schedule
