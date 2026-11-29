// The bridge's day on GitHub Actions (bridge::schedule::due): which steps a tick runs in a market at a given time,
// from its done-marks; the windows in the market's own time (summer and winter), weekends off.
#include <cstdlib>
#include <iostream>

#include "bridge/schedule.hpp"

using namespace std::chrono;
using bridge::schedule::due;
using ojson = nlohmann::ordered_json;

static void check(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAILED: " << why << "\n";
    std::exit(1);
  }
}
static sys_seconds utc(const std::string& s) { return bridge::parseStamp(s); }  // yyyymmdd-hh:mm:ss
static std::string list(const std::vector<std::string>& v) {
  std::string s;
  for (const auto& x : v) s += (s.empty() ? "" : ",") + x;
  return s;
}
static ojson mark(std::initializer_list<const char*> steps) {
  ojson m = ojson::object();
  for (const char* s : steps) m[s] = {{"ok", true}, {"tries", 1}};
  return m;
}

int main() {
  const bridge::schedule::Book hold{true, true, true};
  // Monday 30 Nov 2026, London = UTC (winter)
  check(list(due("UK", utc("20261130-07:05:00"), ojson::object(), hold)).empty(), "before the session: nothing");
  check(list(due("UK", utc("20261130-07:20:00"), ojson::object(), hold)) == "leftovers,state", list(due("UK", utc("20261130-07:20:00"), ojson::object(), hold)));
  check(list(due("UK", utc("20261130-07:50:00"), ojson::object(), hold)) == "leftovers,hold-place,hold-protect,state", "the placing, the leftovers first");
  check(list(due("UK", utc("20261130-09:00:00"), mark({"leftovers", "hold-place"}), hold)) == "hold-protect,shadow,state", "the session: protect and the shadow checks");
  check(list(due("UK", utc("20261130-16:12:00"), mark({"leftovers", "hold-place"}), hold)) == "hold-protect,shadow,close,hold-close,state", "the close, from 10 minutes before");
  check(list(due("UK", utc("20261130-16:31:00"), mark({"leftovers", "hold-place"}), hold)) == "hold-record,state", "the close missed: recorded");
  check(list(due("UK", utc("20261130-16:50:00"), mark({"leftovers", "hold-place", "close", "hold-close"}), hold)) == "report,state", "the report");
  check(bridge::schedule::barsDue("UK", utc("20261130-17:05:00"), ojson::object()) && !bridge::schedule::barsDue("UK", utc("20261130-16:55:00"), ojson::object()) &&
            !bridge::schedule::barsDue("UK", utc("20261130-17:05:00"), mark({"bars"})),
        "the daily bars after the report");
  check(list(due("UK", utc("20261128-10:00:00"), ojson::object(), hold)).empty(), "Saturday: nothing");
  // buys off: no placing, the book still protected once placed
  check(list(due("UK", utc("20261130-07:50:00"), mark({"leftovers"}), {true, false, false})) == "state", "buys off: no placing");
  // tried too often: not again
  ojson tried{{"hold-place", {{"ok", false}, {"tries", 3}}}, {"leftovers", {{"ok", true}, {"tries", 1}}}};
  check(list(due("UK", utc("20261130-08:30:00"), tried, hold)) == "shadow,state", "three failed tries: no more placing");
  // US in New York's time (summer: UTC-4), APAC in Sydney's (summer: UTC+11)
  check(list(due("US", utc("20260713-13:25:00"), ojson::object(), {false, false, true})) == "leftovers,state", "New York 09:25 EDT");
  check(list(due("APAC", utc("20261130-04:44:00"), mark({"leftovers"}), {false, false, true})) == "close,state", "Sydney 15:44 AEDT: the close");
  std::cout << "schedule: each market's steps in their windows (its own time, summer and winter), from the done-marks, weekends off; OK\n";
}
