// The 5-minute checks (bridge::shadow::rows): each bar's state (waiting: the gap above the limit; bought: the move
// since the buy, both in daily volatilities) and the learnt policy's action there; the fills counted up to each bar's
// end only (a check that catches up on bars records each as it was); the dayEntry match; no policy: recorded only.
#include <cmath>
#include <cstdlib>
#include <iostream>

#include "bridge/shadow.hpp"

using bridge::shadow::Bar5;
using ojson = nlohmann::ordered_json;
static void check(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAILED: " << why << "\n";
    std::exit(1);
  }
}

int main() {
  const ojson order{{"ticker", "AAA"}, {"sigma", 0.02}, {"limit", 100.0}, {"entryDay", true}};
  const ojson pol{{"learnt", "2026-11-28"}, {"every", 1}, {"zBuckets", {-1.5, -0.75, -0.25, 0.25, 0.75, 1.5}}, {"gapBuckets", {0.25, 0.5, 1.0, 2.0}},
                  {"states", {{{"kind", "wait"}, {"check", 0}, {"bucket", 4}, {"dayEntry", true}, {"action", "cancel"}},
                              {{"kind", "wait"}, {"check", 0}, {"bucket", 4}, {"dayEntry", false}, {"action", "buy"}},
                              {{"kind", "pos"}, {"check", 2}, {"bucket", 6}, {"action", "notake"}}}}};
  const std::vector<Bar5> bars{{"08:05", "08:05", 105.0}, {"08:10", "08:10", 100.5}, {"08:15", "08:15", 104.0}};
  bridge::Fill buy;
  buy.share.symbol = "AAA", buy.side = "BOT", buy.shares = 10, buy.price = 100.0, buy.ref = "ofm-UK-2026-11-30", buy.time = "08:08";
  bridge::Fill other = buy;
  other.ref = "manual";  // not the model's: not counted
  const auto r = bridge::shadow::rows(order, &pol, "AAA", bars, 0, {buy, other});
  check(r.size() == 3, "three bars, three rows");
  check(r[0]["status"] == "not filled" && std::fabs(r[0]["gapSigma"].get<double>() - 2.5) < 1e-9 && r[0]["state"] == "wait 4" && r[0]["action"] == "cancel",
        r[0].dump());
  check(r[1]["status"] == "bought" && r[1]["bar"] == 1 && r[1]["state"] == "pos 3" && r[1]["action"] == "hold", r[1].dump());  // the 08:08 fill counts at 08:10
  check(r[2]["state"] == "pos 6" && r[2]["action"] == "notake" && r[2]["policy"] == "learnt 2026-11-28", r[2].dump());
  const auto from2 = bridge::shadow::rows(order, &pol, "AAA", bars, 2, {buy});
  check(from2.size() == 1 && from2[0]["bar"] == 2, "only the bars since the last check");
  const auto none = bridge::shadow::rows(order, nullptr, "AAA", bars, 0, {});
  check(none[0]["action"] == "keep" && none[0]["policy"] == "none yet (recorded only)", none[0].dump());
  bridge::Fill sold = buy;
  sold.side = "SLD", sold.time = "08:12";
  const auto s = bridge::shadow::rows(order, &pol, "AAA", bars, 0, {buy, sold});
  check(s[2]["status"] == "sold today (take-profit, stop or close)" && !s[2].contains("action"), s[2].dump());
  check(bridge::shadow::byEnd("23:30", "00:30") && !bridge::shadow::byEnd("00:35", "00:30") && bridge::shadow::byEnd("08:10", "08:10") && !bridge::shadow::byEnd("08:11", "08:10"),
        "fills before a bar's end across midnight UTC (Sydney)");
  std::cout << "shadow: each bar's state and the policy's action, the fills up to the bar's end, only new bars; OK\n";
}
