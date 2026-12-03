// The bridge's day (bridge::schedule::due) walked through whole days every 30 seconds, each step it starts finishing at
// once (a step that marks itself done does; a failing one does not): what starts when, how often, in which order;
// the market's own time (London in winter, New York); a Saturday's bars, a Sunday's nothing; IB Gateway down all day;
// the close's catch-up when the close failed; the PSAR book's session in an automatic market and in one that is not;
// the daily bars in a market neither automatic nor PSAR.
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bridge/schedule.hpp"

using namespace std::chrono;
namespace sch = bridge::schedule;

static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}

struct Day {
  std::map<std::string, std::vector<sys_seconds>> starts;  // step -> when it started
  std::string first(const std::string& s, const std::string& m) const {
    const auto it = starts.find(s);
    if (it == starts.end() || it->second.empty()) return "-";
    return std::format("{:%H:%M}", floor<minutes>(zoned_time(sch::zoneOf(m), it->second.front()).get_local_time()));
  }
  std::size_t count(const std::string& s) const { return starts.count(s) ? starts.at(s).size() : 0; }
};

// A day of the market: from 00:00 to 23:59 of `day` (its own time), the steps run at once; `fails`: steps that fail;
// `w0`: the world's fixed flags (gateway, hold book, PSAR, automatic).
static Day walk(const std::string& m, const std::string& day, sch::World w0, const std::set<std::string>& fails = {}) {
  Day d;
  sch::World w = w0;
  const auto* z = sch::zoneOf(m);
  const auto start = z->to_sys(local_days{bridge::parseDay(day).time_since_epoch()}, choose::earliest);
  const std::set<std::string> markOnOk{"bars", "intraday", "leftovers", "close", "hold-place", "hold-close", "report"};
  bool psarOn = false;
  sys_seconds psarEnds{};
  for (auto t = floor<seconds>(start); t < start + hours(24); t += seconds(30)) {
    w.now = t;
    if (psarOn && t >= psarEnds) psarOn = false;
    w.psarRunning = psarOn;
    for (const auto& s : sch::due(m, w)) {
      d.starts[s].push_back(t);
      auto& a = w.attempts[s];
      a.count++, a.last = t;
      if (fails.count(s)) continue;
      if (markOnOk.count(s)) w.done.insert(s);
      if (s == "place" && w.holdBook) w.done.insert("place");  // a multi-day book: placed by hold-place
      if (s == "hold-record") w.done.insert("hold-close");
      if (s == "flat") w.done.insert("flat");
      if (s == "psar") psarOn = true, psarEnds = sch::at(m, sch::psarSessions().at(m).second, t, 10);  // the program ends 10 minutes after the close
    }
  }
  return d;
}

int main() {
  sch::World auto0;
  auto0.holdBook = true, auto0.psar = true;
  // a Wednesday in London (winter)
  const Day uk = walk("UK", "2026-12-02", auto0);
  expect(uk.first("leftovers", "UK") == "07:15" && uk.count("leftovers") == 1, "UK: the leftovers 30 minutes before the placing (" + uk.first("leftovers", "UK") + ")");
  expect(uk.first("place", "UK") == "07:45" && uk.first("hold-place", "UK") == "07:45" && uk.count("hold-place") == 1,
         "UK: the day's orders checked at 07:45, the multi-day book placed once right after (" + uk.first("hold-place", "UK") + ")");
  expect(uk.count("hold-protect") >= 100 && uk.count("hold-protect") <= 104, "UK: the book protected every 5 minutes from the placing to the close (" + std::to_string(uk.count("hold-protect")) + " times)");
  expect(uk.first("close", "UK") == "16:20" && uk.first("hold-close", "UK") == "16:20" && uk.count("close") == 1 && uk.count("hold-record") == 0,
         "UK: the close and the book's close at 16:20, once; no catch-up");
  expect(uk.first("flat", "UK") == "16:50" && uk.first("report", "UK") == "16:45" && uk.first("bars", "UK") == "17:00" && uk.first("intraday", "UK") == "17:15",
         "UK: the report 16:45, the daily bars 17:00, the 5-minute bars 17:15, the flat check 16:50");
  expect(uk.first("psar", "UK") == "07:55" && uk.count("psar") == 1, "UK: the PSAR session started 5 minutes before the open, once (" + uk.first("psar", "UK") + ")");
  // New York (the same day: its own clock)
  const Day us = walk("US", "2026-12-02", auto0);
  expect(us.first("place", "US") == "09:20" && us.first("close", "US") == "15:40" && us.first("psar", "US") == "09:25", "US: New York's own times (place 09:20, close 15:40, PSAR 09:25)");
  // a Saturday: only the weekly bars; a Sunday: nothing
  const Day sat = walk("UK", "2026-12-05", auto0), sun = walk("UK", "2026-12-06", auto0);
  expect(sat.first("bars", "UK") == "06:00" && sat.starts.size() == 1 && sun.starts.empty(), "Saturday: the weekly bars at 06:00 only; Sunday: nothing");
  // IB Gateway down all day: only what needs no gateway (the close's own retries, the report)
  sch::World down = auto0;
  down.gatewayUp = false;
  const Day dn = walk("UK", "2026-12-02", down);
  std::set<std::string> started;
  for (const auto& [s, v] : dn.starts) started.insert(s);
  expect(started == std::set<std::string>{"close", "report"}, "IB Gateway down: only the close and the report tried");
  // the book's close failing: caught up 10 minutes after the close, at most 3 times
  const Day miss = walk("UK", "2026-12-02", auto0, {"hold-close"});
  expect(miss.count("hold-close") == 3 && miss.first("hold-record", "UK") == "16:30" && miss.count("hold-record") == 1,
         "the book's close failing: tried 3 times, caught up at 16:30 by hold-record");
  // the leftovers failing: the placing still follows once they were tried (not done, not running)
  const Day lf = walk("UK", "2026-12-02", auto0, {"leftovers"});
  expect(lf.count("leftovers") == 3 && lf.first("place", "UK") == "07:45", "the leftovers failing: tried 3 times, 5 minutes apart; the placing not held back");
  // buying off: no placing, the book still protected and closed
  sch::World off = auto0;
  off.buysOn = false;
  const Day bo = walk("UK", "2026-12-02", off);
  expect(bo.count("place") == 0 && bo.count("hold-place") == 0 && bo.count("close") == 1, "buying off (config/nas-buys.json): nothing placed, the close still run");
  // a PSAR market that is not automatic: its session, and its 5-minute bars after the close
  sch::World notAuto;
  notAuto.automatic = false, notAuto.psar = true;
  const Day na = walk("US", "2026-12-02", notAuto);
  std::set<std::string> naSteps;
  for (const auto& [s, v] : na.starts) naSteps.insert(s);
  expect(naSteps == std::set<std::string>{"psar", "bars", "intraday"} && na.first("bars", "US") == "16:25" && na.first("intraday", "US") == "16:40",
         "a PSAR market not automatic: its session, its daily bars at 16:25, its 5-minute bars at 16:40");
  // a market neither automatic nor PSAR: its daily bars alone (its scan's input), once
  sch::World plain;
  plain.automatic = false, plain.psar = false;
  const Day pl = walk("INDEX", "2026-12-02", plain);
  std::set<std::string> plSteps;
  for (const auto& [s, v] : pl.starts) plSteps.insert(s);
  expect(plSteps == std::set<std::string>{"bars"} && pl.count("bars") == 1 && pl.first("bars", "INDEX") == "18:10",
         "a market neither automatic nor PSAR: its daily bars, once, 15 minutes after its report (" + pl.first("bars", "INDEX") + ")");
  // the PSAR session ended early (the program failed): started again a minute later
  sch::World w = auto0;
  w.now = sch::at("UK", "10:00", sch::at("UK", "00:00", bridge::parseStamp("20261202-12:00:00")));
  w.attempts["psar"] = {1, w.now - seconds(30)};
  const auto first = sch::due("UK", w);
  const bool soon = std::find(first.begin(), first.end(), "psar") == first.end();
  w.now += seconds(40);
  const auto later = sch::due("UK", w);
  expect(soon && std::find(later.begin(), later.end(), "psar") != later.end(), "the PSAR session ended early: started again after a minute");
  return bad ? 1 : 0;
}
