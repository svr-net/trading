// The recordings' pure parts (bridge/recordings.hpp): numbers and dates as the Java bridge wrote them (the store's
// files unchanged by the port); the daily bars' merge (a fetch's share-days replace the kept ones, sorted); a month of
// 5-minute bars merged with the store's (a day answered again replaces the kept one); IBKR's bars by day; the workers:
// every item once, nothing new while paused, the pause acknowledged once none is busy, a failure stopping the rest.
#include <atomic>
#include <cstdio>
#include <iostream>
#include <set>

#include "bridge/recordings.hpp"

using namespace bridge;

static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}

int main() {
  expect(rec::py(1.0) == "1.0" && rec::py(182.52) == "182.52" && rec::py(34918.0) == "34918.0" && rec::py(0.1 + 0.2) == "0.30000000000000004" && rec::py(NAN) == "" &&
             rec::py(12345678.25) == "12345678.25" && rec::py(0.00005) == "0.00005",
         "numbers as the Java bridge wrote them (whole: .0; else the shortest that reads back)");
  expect(rec::isoDay("20261201") == "2026-12-01" && rec::isoDay(" 20261201  ") == "2026-12-01" && rec::isoDay("2026-12-01") == "2026-12-01" &&
             rec::csvField("B,B") == "\"B,B\"" && rec::csvField("A\"x") == "\"A\"\"x\"" && rec::csvField("AAA") == "AAA",
         "IBKR's dates as yyyy-mm-dd; a ticker with a comma or a quote quoted");
  const std::vector<Row> kept{{"date", "ticker", "close"}, {"2026-11-30", "AAA", "1"}, {"2026-11-30", "BBB", "2"}, {"2026-12-01", "AAA", "3"}};
  const std::vector<Row> fresh{{"date", "ticker", "close"}, {"2026-12-01", "AAA", "3.5"}, {"2026-12-02", "AAA", "4"}, {"2026-11-30", "CCC", "9"}};
  const auto mg = rec::mergeDaily(kept, fresh);
  expect(mg.size() == 6 && mg[0][0] == "date" && mg[1] == Row{"2026-11-30", "AAA", "1"} && mg[2] == Row{"2026-11-30", "BBB", "2"} && mg[3] == Row{"2026-11-30", "CCC", "9"} &&
             mg[4] == Row{"2026-12-01", "AAA", "3.5"} && mg[5] == Row{"2026-12-02", "AAA", "4"},
         "the daily bars: the fetch's share-days replace the kept ones, by date then ticker");
  expect(rec::mergeDaily({}, fresh).size() == 4 && rec::mergeDaily(kept, {{"date", "ticker", "close"}}).size() == 4, "the daily bars: nothing kept, or nothing new");
  rec::DayRows days;
  days["2026-12-01"] = ojson::array({ojson::array({"09:30", 2, 1, 1.5, 1.2, 100.0})});
  days["2026-12-02"] = ojson::array({ojson::array({"09:30", 3, 2, 2.5, 2.2, 50.0})});
  const std::string old = R"({"complete":true,"days":{"2026-11-30":[["09:30",1,1,1,1,1]],"2026-12-01":[["09:30",9,9,9,9,9]]},"source":"x"})";
  const ojson merged = ojson::parse(rec::mergeMonth(old, days));
  expect(merged["days"].size() == 3 && merged["days"]["2026-12-01"][0][1] == 2 && merged["days"]["2026-11-30"][0][1] == 1 && merged["complete"] == true &&
             merged["source"].get<std::string>().rfind("IBKR 5-minute", 0) == 0,
         "a month of 5-minute bars: a day answered again replaces the kept one, the others kept");
  expect(ojson::parse(rec::mergeMonth(std::nullopt, days))["days"].size() == 2, "a month the store does not have yet: made");
  std::vector<Bar> ib{{"20261201  09:30:00", 1, 2, 0.5, 1.5, 10}, {"20261201 09:35:00 US/Eastern", 1.5, 2, 1, 1.8, NAN}, {"20261202 09:30:00", 2, 3, 2, 3, 5}, {"bad", 1, 1, 1, 1, 1}};
  const auto bd = rec::byDay(ib);
  expect(bd.size() == 2 && bd.at("2026-12-01").size() == 2 && bd.at("2026-12-01")[1][0] == "09:35" && bd.at("2026-12-01")[1][5] == 0.0 && bd.at("2026-12-01")[0][4] == 1.0,
         "IBKR's 5-minute bars by day: [time, high, low, close, open, volume], a zone or a double space read, no volume as 0");
  // the workers
  {
    std::atomic<int> sum{0};
    std::set<std::size_t> seen;
    std::mutex m;
    rec::Pause p;
    setenv("BARS_PARALLEL", "4", 1);
    rec::parallel(100, p, [&](std::size_t i) {
      sum += int(i);
      std::lock_guard<std::mutex> l(m);
      seen.insert(i);
    });
    expect(sum == 4950 && seen.size() == 100, "the workers: every item once");
  }
  {
    rec::Pause p;
    std::atomic<int> after{0}, started{0};
    std::atomic<bool> paused{false};
    std::thread holder([&] {
      while (started < 3) rec::sleepFor(0.01);
      p.hold();
      paused = true;
      for (int k = 0; k < 40 && !p.acked(); ++k) rec::sleepFor(0.1);
      const bool acked = p.acked();
      const int at = started;
      rec::sleepFor(1.2);
      expect(acked && started == at, "paused: acknowledged once none is busy, nothing new started meanwhile");
      p.release();
    });
    rec::parallel(20, p, [&](std::size_t) {
      started++;
      if (paused) after++;
      rec::sleepFor(0.05);
    });
    holder.join();
    expect(started == 20, "released: the rest done");
  }
  {
    rec::Pause p;
    std::atomic<int> ran{0};
    bool threw = false;
    try {
      rec::parallel(1000, p, [&](std::size_t i) {
        ran++;
        if (i == 5) throw std::runtime_error("IB Gateway closed the connection");
        rec::sleepFor(0.01);
      });
    } catch (const std::exception& e) {
      threw = std::string(e.what()).find("closed") != std::string::npos;
    }
    expect(threw && ran < 1000, "a failure: thrown, the rest not started");
  }
  return bad ? 1 : 0;
}
