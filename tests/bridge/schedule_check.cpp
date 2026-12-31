// The bridge's day (bridge::schedule::due) walked through whole days every 30 seconds, each step it starts finishing at
// once (a step that marks itself done does; a failing one does not): what starts when, how often, in which order;
// the market's own time (London in winter, New York); a Saturday's bars, a Sunday's nothing; IB Gateway down all day;
// the close's catch-up when the close failed; the daily bars in a market not automatic; a holiday; an early close (New
// York's, London's); and the exchanges' calendars it reads (bridge/calendar.hpp): each desk's holidays and early closes,
// a share listed on another exchange than its market's traded only while its own exchange is open through the close.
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
namespace cal = bridge::calendar;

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
  std::string last(const std::string& s, const std::string& m) const {
    const auto it = starts.find(s);
    if (it == starts.end() || it->second.empty()) return "-";
    return std::format("{:%H:%M}", floor<minutes>(zoned_time(sch::zoneOf(m), it->second.back()).get_local_time()));
  }
  std::set<std::string> steps() const {
    std::set<std::string> out;
    for (const auto& [s, v] : starts) out.insert(s);
    return out;
  }
  std::size_t count(const std::string& s) const { return starts.count(s) ? starts.at(s).size() : 0; }
};

// A day of the market: from 00:00 to 23:59 of `day` (its own time), the steps run at once; `fails`: steps that fail;
// `w0`: the world's fixed flags (gateway, hold book, automatic).
static Day walk(const std::string& m, const std::string& day, sch::World w0, const std::set<std::string>& fails = {}) {
  Day d;
  sch::World w = w0;
  const auto* z = sch::zoneOf(m);
  const auto start = z->to_sys(local_days{bridge::parseDay(day).time_since_epoch()}, choose::earliest);
  const std::set<std::string> markOnOk{"bars", "intraday", "leftovers", "close", "hold-place", "hold-close", "hold-near", "report", "fund"};
  for (auto t = floor<seconds>(start); t < start + hours(24); t += seconds(30)) {
    w.now = t;
    for (const auto& s : sch::due(m, w)) {
      d.starts[s].push_back(t);
      auto& a = w.attempts[s];
      a.count++, a.last = t;
      if (fails.count(s)) continue;
      if (markOnOk.count(s)) w.done.insert(s);
      if (s == "place" && w.holdBook) w.done.insert("place");  // a multi-day book: placed by hold-place
      if (s == "hold-record") w.done.insert("hold-close");
      if (s == "flat") w.done.insert("flat");
    }
  }
  return d;
}

int main() {
  {  // the checks' count: the first of the day (no record yet), then on; a new day from 0
    bridge::ojson c;
    sch::countCheck(c, "2026-12-07", "2026-12-07T17:00:00Z", true, "", {});
    sch::countCheck(c, "2026-12-07", "2026-12-07T17:05:00Z", false, "x", {});
    const bool same = c["count"] == 2 && c["last"] == "2026-12-07T17:05:00Z" && c["ok"] == false;
    sch::countCheck(c, "2026-12-08", "2026-12-08T09:00:00Z", true, "", {});
    expect(same && c["count"] == 1 && c["day"] == "2026-12-08", "the checks counted: the first of the day with no record yet, then on; a new day from 0");
    // the search for new buys: a fault once 12 checks searched nothing, with money and shares left to search
    const auto fault = [](int n, const bridge::ojson& search) { return sch::searchFault(n, search); };
    expect(fault(12, {{"funded", true}}) == "no new share searched in 12 checks today" && fault(11, {{"funded", true}}).empty(), "12 checks that searched nothing: said, not the 11 before IBKR's late prices are due");
    expect(fault(15, {{"funded", true}, {"tried", 80}, {"searched", 0}}) == "IBKR gave no 5-minute prices for any of the 80 shares searched today", "shares asked, none priced: said");
    expect(fault(15, {{"funded", true}, {"tried", 80}, {"searched", 3}}).empty() && fault(15, {{"funded", false}}).empty() &&
               fault(15, {{"funded", true}, {"whole", true}}).empty(),
           "none: shares searched, no money, the whole market judged already, or no search in a market that buys near the close alone");
    expect(fault(2, {{"funded", false}, {"unanswered", 2}}) == "the engine did not answer the last 2 checks" && fault(1, {{"unanswered", 1}}).empty(), "the engine silent twice in a row: said");
    for (int k = 0; k < 12; ++k) sch::countCheck(c, "2026-12-09", "2026-12-09T15:00:00Z", true, "", {{"funded", true}});
    expect(c["count"] == 12 && c["searched"] == 0 && c["fault"] == "no new share searched in 12 checks today", "the fault kept with the market's checks");
  }
  sch::World auto0;
  auto0.holdBook = true;
  // a Wednesday in London (winter)
  const Day uk = walk("UK", "2026-12-02", auto0);
  expect(uk.first("leftovers", "UK") == "07:35" && uk.count("leftovers") == 1, "UK: the leftovers 30 minutes before the placing (" + uk.first("leftovers", "UK") + ")");
  expect(uk.first("place", "UK") == "08:05" && uk.first("hold-place", "UK") == "08:05" && uk.count("hold-place") == 1,
         "UK: the day's orders checked at 08:05, the multi-day book placed once right after (" + uk.first("hold-place", "UK") + ")");
  expect(uk.count("hold-protect") >= 100 && uk.count("hold-protect") <= 104, "UK: the book protected every 5 minutes from before the open to the close (" + std::to_string(uk.count("hold-protect")) + " times)");
  expect(uk.first("close", "UK") == "16:20" && uk.first("hold-close", "UK") == "16:20" && uk.count("close") == 1 && uk.count("hold-record") == 0,
         "UK: the close and the book's close at 16:20, once; no catch-up");
  expect(uk.first("flat", "UK") == "16:50" && uk.first("report", "UK") == "16:45" && uk.first("bars", "UK") == "17:00" && uk.first("intraday", "UK") == "17:15",
         "UK: the report 16:45, the daily bars 17:00, the 5-minute bars 17:15, the flat check 16:50");
  // New York (the same day: its own clock)
  const Day us = walk("US", "2026-12-02", auto0);
  expect(us.first("place", "US") == "09:35" && us.first("close", "US") == "15:40" && us.first("hold-near", "US") == "15:45" && us.count("hold-near") == 1,
         "US: New York's own times (place 09:35, close 15:40, the near-close buy 15:45)");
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
  expect(miss.count("hold-near") == 0, "the book's close failing: no near-close buy");
  expect(miss.count("hold-close") == 3 && miss.first("hold-record", "UK") == "16:30" && miss.count("hold-record") == 1,
         "the book's close failing: tried 3 times, caught up at 16:30 by hold-record");
  // the leftovers failing: the placing still follows once they were tried (not done, not running)
  const Day lf = walk("UK", "2026-12-02", auto0, {"leftovers"});
  expect(lf.count("leftovers") == 3 && lf.first("place", "UK") == "08:05", "the leftovers failing: tried 3 times, 5 minutes apart; the placing not held back");
  // buying off: no placing, the book still protected and closed
  sch::World off = auto0;
  off.buysOn = false;
  const Day bo = walk("UK", "2026-12-02", off);
  expect(bo.count("place") == 0 && bo.count("hold-place") == 0 && bo.count("close") == 1, "buying off (config/buys.json): nothing placed, the close still run");
  // a market not automatic: its daily bars alone (its scan's input), once
  sch::World plain;
  plain.automatic = false;
  const Day pl = walk("INDEX", "2026-12-02", plain);
  std::set<std::string> plSteps;
  for (const auto& [s, v] : pl.starts) plSteps.insert(s);
  expect(plSteps == std::set<std::string>{"bars"} && pl.count("bars") == 1 && pl.first("bars", "INDEX") == "18:10",
         "a market not automatic: its daily bars, once, 15 minutes after its report (" + pl.first("bars", "INDEX") + ")");
  // a holiday (25 Dec: the exchange holds no session, bridge/calendar.hpp): no trading step, the data's alone
  sch::World hol = auto0;
  hol.session = false;
  const Day hd = walk("US", "2026-12-25", hol);
  std::string hdSteps;
  for (const auto& s : hd.steps()) hdSteps += " " + s;
  expect(hd.steps() == std::set<std::string>{"bars", "intraday"}, "a holiday: no trading step, only the data's (" + hdSteps + " )");
  // an early close (24 Dec: New York at 13:00): the close's steps 3 hours earlier, the checks ending with them, the
  // report and the data after them earlier too
  sch::World early = auto0;
  early.closesAt = "13:00";
  const Day ed = walk("US", "2026-12-24", early);
  expect(ed.first("close", "US") == "12:40" && ed.first("hold-close", "US") == "12:40" && ed.count("hold-close") == 1 && ed.first("flat", "US") == "13:10" &&
             ed.first("report", "US") == "13:10" && ed.first("bars", "US") == "13:25" && ed.first("intraday", "US") == "13:40",
         "an early close: the close and the book's close at 12:40, the flat check and the report 13:10, the daily bars 13:25, the 5-minute bars 13:40 (" +
             ed.first("close", "US") + ", " + ed.first("flat", "US") + ", " + ed.first("bars", "US") + ")");
  expect(ed.first("hold-protect", "US") == "09:15" && ed.last("hold-protect", "US") == "12:36" && ed.first("place", "US") == "09:35",
         "an early close: the book placed at 09:35, protected from 09:15 every 5 minutes until the close's step, none after it (the last " + ed.last("hold-protect", "US") + ")");
  // London's half day (31 Dec: the closing process from 12:30): the close at 12:20, the report at 12:45
  sch::World half = auto0;
  half.closesAt = cal::earlyClose("UK", "2026-12-31");
  const Day hf = walk("UK", "2026-12-31", half);
  expect(half.closesAt == "12:30" && hf.first("close", "UK") == "12:20" && hf.last("hold-protect", "UK") == "12:16" && hf.first("report", "UK") == "12:45",
         "London's half day: the close at 12:20, the book protected until 12:16, the report at 12:45 (" + hf.first("close", "UK") + ", " +
             hf.last("hold-protect", "UK") + ", " + hf.first("report", "UK") + ")");
  // the world fund's look: once on London's day, 6 times at most when it fails, by the market's own switch alone
  sch::World world = auto0;
  world.fund = true;
  const Day fd = walk("UK", "2026-12-02", world), ff = walk("UK", "2026-12-02", world, {"fund"});
  world.closesAt = "12:30";
  const Day fh = walk("UK", "2026-12-31", world);
  world.session = false;
  expect(uk.count("fund") == 0 && fd.count("fund") == 1 && fd.first("fund", "UK") == "10:00" && ff.count("fund") == 6 && ff.last("fund", "UK") == "10:50" &&
             fh.first("fund", "UK") == "10:00" && walk("UK", "2026-12-28", world).count("fund") == 0,
         "the world fund: looked at once, at 10:00; failing, every 10 minutes to " + ff.last("fund", "UK") + "; on a half day too, never on a holiday");
  {  // the exchanges' calendars, as each published them
    const auto days = [](const std::string& m, std::initializer_list<const char*> ds) {
      std::string s;
      for (const char* d : ds) s += cal::session(m, d) ? (cal::earlyClose(m, d).empty() ? "o" : cal::earlyClose(m, d)) : "-";
      return s;
    };
    // 24, 25, 28, 29, 30, 31 Dec 2026 and 1 Jan 2027 in each market
    const auto week = [&](const std::string& m) { return days(m, {"2026-12-24", "2026-12-25", "2026-12-28", "2026-12-29", "2026-12-30", "2026-12-31", "2027-01-01"}); };
    expect(week("US") == "13:00-oooo-" && week("UK") == "12:30--oo12:30-" && week("EU") == "13:55-ooo13:55-" && week("INDEX") == "--oo14:00--" &&
               week("APAC") == "14:10--oo14:10-",
           "Christmas to New Year: the US " + week("US") + ", the UK " + week("UK") + ", the EU " + week("EU") + ", INDEX " + week("INDEX") + ", APAC " + week("APAC"));
    expect(!cal::session("UK", "2027-05-03") && !cal::session("APAC", "2027-01-26") && !cal::session("APAC", "2027-06-14") && cal::session("APAC", "2027-04-26") &&
               cal::session("EU", "2027-05-03") && !cal::session("INDEX", "2027-03-26") && !cal::session("EU", "2027-03-29") && cal::session("INDEX", "2027-05-17"),
           "2027: London's May bank holiday, Australia Day, the King's Birthday (ANZAC Day's substitute open), Easter, Whit Monday open in Frankfurt");
    expect(cal::covered("UK", "2028-12-29") && !cal::covered("UK", "2026-12-23") && cal::covered("EU", "2027-12-31") && !cal::covered("EU", "2028-01-03") &&
               cal::covered("APAC", "2027-12-31") && !cal::covered("APAC", "2028-01-04") && cal::covered("INDEX", "2028-12-29") && cal::session("EU", "2028-01-03"),
           "each list covers what its exchange published (a day beyond it: a weekday session)");
    // a share on another exchange than its market's: Frankfurt's shut on 31 Dec and closing at 14:00 on the 30th, while
    // Euronext trades; Singapore without a list trades with Sydney
    expect(!cal::shareOpen("EU", "FRA:SAP", "2026-12-31") && cal::shareOpen("EU", "AMS:ASML", "2026-12-31") && !cal::shareOpen("EU", "FRA:SAP", "2026-12-30") &&
               cal::shareOpen("EU", "AMS:ASML", "2026-12-30") && cal::shareOpen("EU", "FRA:SAP", "2026-12-29") && !cal::shareOpen("EU", "FRA:SAP", "2026-12-24") &&
               cal::shareOpen("APAC", "SGX:D05", "2026-12-24") && cal::shareOpen("UK", "LLOY", "2026-12-25") && cal::shareOpen("US", "BRK.B", "2026-12-25"),
           "a share on another exchange than its market's: Frankfurt's shut on 24 and 31 Dec and closing early on the 30th, Singapore's open past "
           "Sydney's early close; one on the market's own exchange left to the schedule");
    // the page's clock: each market's next sessions, their open and close in UTC, an early close's
    const auto when = [](const std::string& m, const std::string& from) {
      std::string s;
      for (const auto& x : cal::upcoming(m, from, 3)) s += std::format("{} {:%H:%M}-{:%H:%M} ", x.day, x.opens, x.closes);
      return s;
    };
    expect(when("US", "2026-12-24") == "2026-12-24 14:30-18:00 2026-12-28 14:30-21:00 2026-12-29 14:30-21:00 " &&
               when("UK", "2026-12-25") == "2026-12-29 08:00-16:30 2026-12-30 08:00-16:30 2026-12-31 08:00-12:30 " &&
               when("INDEX", "2026-12-29") == "2026-12-29 08:00-16:30 2026-12-30 08:00-13:00 2027-01-04 08:00-16:30 " &&
               when("APAC", "2026-12-24") == "2026-12-24 23:00-03:10 2026-12-29 23:00-05:00 2026-12-30 23:00-05:00 " &&
               bridge::sessionMinutes("UK") == 510 && bridge::sessionMinutes("US") == 390 && bridge::sessionMinutes("APAC") == 360,
           "the next sessions (the page's clock): New York's 13:00 close on Christmas Eve, London's 28 Dec holiday and New Year's "
           "Eve half day, Xetra's early 30 Dec and its New Year closures, Sydney's Christmas; each market's session minutes "
           "from its exchange's usual close: " + when("APAC", "2026-12-24"));
  }
  return bad ? 1 : 0;
}
