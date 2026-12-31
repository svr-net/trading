// The recordings' pure parts (bridge/recordings.hpp): numbers and dates as the store's files have them; the daily bars' merge (a fetch's share-days replace the kept ones, sorted;
// a share fetched whole loses its kept days), each share's first day at IBKR, which shares are fetched whole, a month back that disagrees with the kept days; a month of
// 5-minute bars merged with the store's (a day answered again replaces the kept one); IBKR's bars by day; the workers:
// every item once, nothing new while paused, the pause acknowledged once none is busy, a failure stopping the rest.
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <atomic>
#include <cstdio>
#include <format>
#include <iostream>
#include <map>
#include <set>

#include "bridge/recordings.hpp"

using namespace bridge;

static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}

namespace fs = std::filesystem;

int main() {
  {  // the pause shared by the trading and the data bridge (BRIDGE_SHARED): another live process's hold and fetch seen,
     // a dead one's mark ignored and cleared, this process's own never taken for the other's
    const fs::path d = fs::temp_directory_path() / ("pause-check-" + std::to_string(::getpid()));
    fs::create_directories(d);
    ::setenv("BRIDGE_SHARED", d.c_str(), 1);
    auto& p = rec::pause();
    p.fetching(true);
    const bool own = !p.fetchingElsewhere();
    p.fetching(false);
    std::ofstream(d / "pause-hold-1").flush();          // a live process (pid 1)
    std::ofstream(d / "pause-fetching-999999").flush(); // a process long gone
    const bool live = p.on() && !p.fetchingElsewhere() && !fs::exists(d / "pause-fetching-999999");
    fs::remove(d / "pause-hold-1");
    p.hold();
    const bool mine = fs::exists(d / ("pause-hold-" + std::to_string(::getpid())));
    p.release();
    expect(own && live && mine && !p.on() && fs::is_empty(d),
           "the shared pause: another process's hold seen, a dead process's mark cleared, its own not taken for another's");
    fs::remove_all(d);
  }
  expect(rec::py(1.0) == "1.0" && rec::py(182.52) == "182.52" && rec::py(34918.0) == "34918.0" && rec::py(0.1 + 0.2) == "0.30000000000000004" && rec::py(NAN) == "" &&
             rec::py(12345678.25) == "12345678.25" && rec::py(0.00005) == "0.00005",
         "numbers as the store's files have them (whole: .0; else the shortest that reads back)");
  expect(rec::isoDay("20261201") == "2026-12-01" && rec::isoDay(" 20261201  ") == "2026-12-01" && rec::isoDay("2026-12-01") == "2026-12-01" &&
             rec::csvField("B,B") == "\"B,B\"" && rec::csvField("A\"x") == "\"A\"\"x\"" && rec::csvField("AAA") == "AAA",
         "IBKR's dates as yyyy-mm-dd; a ticker with a comma or a quote quoted");
  {  // the news: walked back a page at a time, the same headline once, older ones than asked left out, the store's kept
    const auto h = [](int k) { return Headline{std::format("2026-12-{:02} 10:00:00.0", k), "P", "id" + std::to_string(k), "a, \"b\" " + std::to_string(k)}; };
    std::vector<std::string> asked;
    const auto ask = [&](const std::string& before) {  // as IBKR answers: three a page, newest first, `before` itself left out
      asked.push_back(before);
      std::vector<Headline> v;
      int k = 20;
      while (k > 0 && !before.empty() && h(k).time.substr(0, 19) >= before) --k;
      for (; k > 0 && v.size() < 3; --k) v.push_back(h(k));
      return rec::NewsPage{v, k > 0};
    };
    const auto w = rec::walkNews("2026-12-10 10:00:00.0", 60, ask);
    expect(w.all.size() == 10 && w.all.begin()->second.id == "id11" && !w.more && w.requests == 5 && w.gaps == 0 && asked[0].empty() && asked[1] == "2026-12-18 10:00:01",
           "the news: walked back from now to the day asked, never from it, each headline once");
    const auto holed = rec::walkNews("", 2, [&](const std::string& before) { return before.empty() ? rec::NewsPage{{h(9)}, true} : rec::NewsPage{{h(5)}, false}; });
    expect(holed.gaps == 1 && holed.all.size() == 2 && rec::secondAfter("2026-12-31 23:59:59.0") == "2027-01-01 00:00:00", "the news: a page that does not join the one before it is said to leave a gap");
    const auto two = rec::walkNews("", 2, ask);
    expect(two.requests == 2 && two.more && two.all.size() == 5, "the news: stopped at the pages allowed, older ones said to be left");
    int same = 0;
    const auto stuck = rec::walkNews("", 60, [&](const std::string&) { return ++same, rec::NewsPage{{h(5)}, true}; });
    expect(same == 2 && stuck.all.size() == 1, "the news: an answer with nothing new ends it");
    // a page IBKR does not answer: asked again; twice more in vain, the walk is broken off
    int no = 0;
    const auto again = rec::walkNews("2026-12-10 10:00:00.0", 60, [&](const std::string& before) { return !before.empty() && ++no <= 2 ? rec::NewsPage{{}, false, true} : ask(before); });
    expect(again.all.size() == 10 && !again.shortOf() && again.requests == 7, "the news: a page not answered is asked again, and nothing is missing");
    auto broken = rec::walkNews("2026-12-10 10:00:00.0", 60, [&](const std::string& before) { return before.empty() ? ask(before) : rec::NewsPage{{}, false, true}; });
    expect(broken.broken && broken.shortOf() && broken.all.size() == 3 && broken.requests == 4, "the news: not answered three times, the walk is broken off");
    // the store's newest is 10 December: kept, 18 to 20 would hide 11 to 17 for good
    auto fresh = broken;
    rec::withoutHole(broken, "2026-12-10 10:00:00.0"), rec::withoutHole(fresh, "");
    auto reached = w;
    rec::withoutHole(reached, "2026-12-10 10:00:00.0");
    expect(broken.all.empty() && fresh.all.size() == 3 && reached.all.size() == 10, "the news: a walk short of the store's newest leaves no hole behind it; a share the store has none of keeps what came");
    expect(rec::newsRecord("2027-01-02T12:00:00Z", 618, 616, 7000, {"NVDA"}) == "{\"at\":\"2027-01-02T12:00:00Z\",\"shares\":618,\"answered\":616,\"headlines\":7000,\"short\":[\"NVDA\"]}\n", "the news: the record of a whole list's fetch");
    const std::string a = rec::mergeNews(std::nullopt, two.all), b = rec::mergeNews(a, w.all);
    expect(csv::parse(b).size() == 11 && csv::parse(b)[1] == Row{h(11).time, "P", "id11", "a, \"b\" 11"} && rec::newestNews(b, "X+P") == h(20).time && rec::newestNews(b, "X").empty() && rec::newestNews(std::nullopt, "P").empty() && rec::mergeNews(b, {}) == b,
           "the news: merged with the store's by time and id, read back as written");
  }
  const std::vector<Row> kept{{"date", "ticker", "close"}, {"2026-11-30", "AAA", "1"}, {"2026-11-30", "BBB", "2"}, {"2026-12-01", "AAA", "3"}};
  const std::vector<Row> fresh{{"date", "ticker", "close"}, {"2026-12-01", "AAA", "3.5"}, {"2026-12-02", "AAA", "4"}, {"2026-11-30", "CCC", "9"}};
  const auto mg = rec::mergeDaily(kept, fresh);
  expect(mg.size() == 6 && mg[0][0] == "date" && mg[1] == Row{"2026-11-30", "AAA", "1"} && mg[2] == Row{"2026-11-30", "BBB", "2"} && mg[3] == Row{"2026-11-30", "CCC", "9"} &&
             mg[4] == Row{"2026-12-01", "AAA", "3.5"} && mg[5] == Row{"2026-12-02", "AAA", "4"},
         "the daily bars: the fetch's share-days replace the kept ones, by date then ticker");
  expect(rec::mergeDaily({}, fresh).size() == 4 && rec::mergeDaily(kept, {{"date", "ticker", "close"}}).size() == 4, "the daily bars: nothing kept, or nothing new");
  {  // a share's whole history: its kept days all replaced by the answer, the others' merged by day
    const auto wh = rec::mergeDaily(kept, fresh, {"AAA"});
    expect(wh.size() == 5 && wh[1] == Row{"2026-11-30", "BBB", "2"} && wh[2] == Row{"2026-11-30", "CCC", "9"} && wh[3] == Row{"2026-12-01", "AAA", "3.5"} &&
               wh[4] == Row{"2026-12-02", "AAA", "4"},
           "the daily bars: a share fetched whole loses every kept day (no prices from before a split left)");
    const auto f = rec::firsts({{"ticker", "first"}, {"AAA", "2016-12-27"}, {"BBB", "2021-03-04"}, {"", "x"}});
    expect(f.size() == 2 && rec::firsts(rec::firstRows(f)) == f, "each share's first day at IBKR, as the store keeps it and back");
    const std::map<std::string, std::string> last{{"AAA", "2026-12-24"}, {"BBB", "2026-11-02"}, {"CCC", "2026-12-24"}};
    const auto w = rec::wholeOf({"AAA", "BBB", "CCC", "DDD"}, f, last, "2026-11-29", false);
    expect(w == std::set<std::string>{"BBB", "CCC", "DDD"} && rec::wholeOf({"AAA"}, f, last, "2026-11-29", true).size() == 1,
           "fetched whole: a share without its first day kept (CCC, new DDD) or whose kept days end before the month back (BBB); all when asked");
    std::vector<Row> k{{"date", "ticker", "open", "high", "low", "close", "volume"}}, m{{"date", "ticker", "open", "high", "low", "close", "volume"}};
    for (int dd = 1; dd <= 20; ++dd) {
      const std::string day = std::format("2026-12-{:02d}", dd);
      for (const auto& [t, c] : std::vector<std::pair<std::string, double>>{{"AAA", 100 + dd}, {"SPL", 200 + dd}, {"FIX", 50 + dd}}) k.push_back({day, t, "", "", "", rec::py(c), "1.0"});
      if (dd > 5) {
        m.push_back({day, "AAA", "", "", "", rec::py(100 + dd), "2.0"});                       // the same closes (another volume)
        m.push_back({day, "SPL", "", "", "", rec::py((200 + dd) / 2.0), "1.0"});               // a 2:1 split since
        m.push_back({day, "FIX", "", "", "", rec::py(dd == 9 ? 99.0 : 50 + dd), "1.0"});        // one close IBKR corrected
      }
    }
    m.push_back({"2026-12-21", "NEW", "", "", "", "7.0", "1.0"});
    expect(rec::disagree(k, m) == std::set<std::string>{"SPL"}, "a month back that disagrees with the kept days: a split's halved closes, not one corrected close or a new share");
  }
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
  {  // an index CFD's answer: its oldest day, begun the evening before, left to the next request; its times' zone kept
    std::vector<Bar> c{{"20261201 23:55:00 US/Central", 1, 2, 1, 1, 0}, {"20261202 00:00:00 US/Central", 1, 2, 1, 1, 0}, {"20261202 15:10:00 US/Central", 1, 2, 1, 1, 0}};
    expect(rec::wholeDays(c) == "US/Central" && c.size() == 2 && rec::byDay(c).begin()->first == "2026-12-02", "an index CFD's 5-minute bars: whole days only, their time zone read");
    std::vector<Bar> one{{"20261202 00:00:00 US/Central", 1, 2, 1, 1, 0}}, no;
    expect(rec::wholeDays(one) == "US/Central" && one.size() == 1 && rec::wholeDays(no).empty(), "a single day, or none: as it came");
    const Share s = shareOf("CFD:IBUST100", "INDEX");
    expect(s.secType == "CFD" && s.symbol == "IBUST100" && s.exchange == "SMART", "CFD:IBUST100: IBKR's index CFD, found by its symbol");
    expect(ojson::parse(rec::mergeMonth(std::nullopt, days, "MIDPOINT bars, the whole day, US/Central time"))["source"].get<std::string>().find("US/Central") != std::string::npos, "and what its months hold is said in them");
  }
  {  // the commission plan, from the account's own fills
    const fs::path dir = fs::temp_directory_path() / "ofm-pricing-check";
    fs::create_directories(dir);
    const auto plan = [&](const std::vector<std::string>& lines) {
      std::ofstream f(dir / "history.jsonl", std::ios::trunc);
      for (const auto& l : lines) f << l << "\n";
      f.close();
      return pricing(dir);
    };
    const auto day = [](const std::string& market, const std::string& side, double n, double price, double fee) {
      return ojson{{"kind", "result"}, {"market", market}, {"fills", {{{"ref", "r"}, {"side", side}, {"ticker", "T"}, {"shares", n}, {"price", price}, {"commission", fee}}}}}.dump();
    };
    expect(plan({}).empty() && plan({day("APAC", "BOT", 100, 10, 6)}).empty() && plan({day("UK", "BOT", 100, 1000, 9)}).empty(), "no fill that tells the plans apart (none, Asia's, a London buy with its stamp duty): not known");
    expect(plan({day("US", "SLD", 2, 229, 1.01)}) == "fixed" && plan({day("US", "BOT", 2, 229, 0.35)}) == "tiered", "New York: a dollar an order is the fixed plan, 35 cents the tiered");
    expect(plan({day("EU", "BOT", 1, 600, 4)}) == "fixed" && plan({day("EU", "BOT", 1, 600, 1.3)}) == "tiered", "Amsterdam: EUR 4 the fixed plan, 1.25 the tiered");
    expect(plan({day("UK", "SLD", 1000, 300, 4)}) == "fixed" && plan({day("UK", "SLD", 1000, 300, 1.7)}) == "tiered", "London's sales, their prices in pence");
    expect(plan({day("US", "BOT", 2, 229, 1), day("EU", "BOT", 1, 600, 1.3)}) == "tiered" && plan({day("EU", "BOT", 1, 600, 1.3), day("US", "BOT", 2, 229, 1), day("APAC", "BOT", 9, 9, 6)}) == "fixed", "the newest order that tells: a change of plan is seen with its first fill");
    fs::remove_all(dir);
  }
  {  // the quoted spreads: each bar's open the time-averaged bid, its close the time-averaged ask
    const std::vector<Bar> q{{"20261204 08:00:00", 99, 102, 98, 101, 0},  {"20261204 08:05:00", 99.5, 101, 99, 100.5, 0}, {"20261204 08:10:00", 99.9, 100.5, 99.5, 100.1, 0},
                             {"20261204 08:15:00", 99.95, 100.2, 99.9, 100.05, 0}, {"20261204 12:00:00", 99.95, 100.1, 99.9, 100.05, 0}, {"20261203 12:00:00", 0, 1, 0, 1, 0}};
    const auto sp = rec::spreadsByDay(q);
    const auto& d = sp.at("2026-12-04");
    const double s0 = 2.0 / 100, s1 = 1.0 / 100, s2 = 0.2 / 100;
    expect(sp.size() == 1 && d.bars == 5 && std::fabs(d.open - (s0 + s1 + s2) / 3) < 1e-12 && std::fabs(d.day - s2) < 1e-12,
           "the quoted spreads: the first 15 minutes' mean and the session's median, a day without a bid left out");
    const std::string held = "date,ticker,open,day,bars\n2026-12-03,AAA,0.01,0.005,100\n2026-12-04,AAA,0.9,0.9,1\n";
    const auto mgd = rec::mergeSpreads(held, {{{"2026-12-04", "AAA"}, d}, {{"2026-12-04", "BBB"}, d}});
    expect(mgd.rfind("date,ticker,open,day,bars\n2026-12-03,AAA,0.01,0.005,100\n2026-12-04,AAA,0.0106667,0.002,5\n2026-12-04,BBB,", 0) == 0,
           "the spreads' month: a share's day measured again replaces the kept one, the others kept, by date then ticker");
  }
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
  // the pacing: a violation doubles the gap, 10 clean answers take a quarter off, never below BARS_GAP
  {
    const double base = rec::barsGapBase();
    rec::noteAnswer(true);
    const bool doubled = rec::barsGap() == base * 2;
    for (int k = 0; k < 9; ++k) rec::noteAnswer(false);
    const bool held = rec::barsGap() == base * 2;
    rec::noteAnswer(false);
    const bool eased = rec::barsGap() == base * 1.5;
    for (int k = 0; k < 100; ++k) rec::noteAnswer(false);
    expect(doubled && held && eased && rec::barsGap() == base, "the pacing: a violation doubles the gap; 10 clean answers take a quarter off, down to BARS_GAP");
    for (int k = 0; k < 6; ++k) rec::noteAnswer(true);
    expect(rec::barsGap() == 12.0, "the pacing: at most 12 seconds apart");
    for (int k = 0; k < 200; ++k) rec::noteAnswer(false);
  }
  // the backfill's walk, against a stand-in IBKR: three years of weekday sessions; spans over `most` refused as IBKR
  // does; at most `cap` sessions an answer (a short answer); nothing before `listed`
  {
    using namespace std::chrono;
    const sys_seconds now = sys_days{2026y / 12 / 3} + hours(15);
    struct Ibkr {
      std::vector<sys_days> sessions;  // newest first
      int most = 30, cap = 1000, asked = 0;
      std::vector<int> spans;
      std::string err;
      std::vector<Bar> ask(sys_seconds now, const std::string& end, int span) {
        ++asked;
        spans.push_back(span);
        err.clear();
        if (span > most) {
          err = "162 Historical Market Data Service error message:Time length exceed max.";
          return {};
        }
        sys_seconds before = now + hours(24);
        if (!end.empty()) {
          before = sys_days{year{std::stoi(end.substr(0, 4))} / std::stoi(end.substr(4, 2)) / std::stoi(end.substr(6, 2))} + hours(std::stoi(end.substr(9, 2))) +
                   minutes(std::stoi(end.substr(12, 2)));
        }
        std::vector<Bar> out;
        int n = 0;
        for (const auto d : sessions) {
          if (sys_seconds(d) >= before) continue;
          if (n >= std::min(span, cap)) break;
          ++n;
          out.push_back({std::format("{:%Y%m%d} 09:30:00", d), 1, 2, 0.5, 1.5, 10});
        }
        if (out.empty()) err = "162 Historical Market Data Service error message:HMDS query returned no data";
        std::reverse(out.begin(), out.end());  // IBKR: oldest first
        return out;
      }
    };
    const auto weekdays = [&](sys_days from) {
      std::vector<sys_days> v;
      for (sys_days d = floor<std::chrono::days>(now); d >= from; d -= std::chrono::days(1))
        if (weekday(d).c_encoding() % 6 != 0) v.push_back(d);
      return v;
    };
    const auto none = [](const std::string&) { return false; };
    {
      Ibkr fake;
      fake.sessions = weekdays(sys_days{2023y / 1 / 1});
      std::atomic<int> span{60};
      const auto w = rec::walkBack(756, now, none, span, [&](const std::string& e, int s) { return fake.ask(now, e, s); }, [&] { return fake.err; });
      bool same = int(w.days.size()) == 756;
      for (int k = 0; k < 756 && same; ++k) same = w.days.count(std::format("{:%Y-%m-%d}", fake.sessions[k])) == 1;
      expect(same && span == 30 && fake.spans[0] == 60 && fake.spans[1] == 30 && w.why.count("span 60 refused") && w.requests == 1 + 26,
             "the walk: a refused span halved and asked again; three years in 27 requests of 30, every session, no hole (" + std::to_string(w.requests) + ")");
    }
    {
      Ibkr fake;
      fake.sessions = weekdays(sys_days{2023y / 1 / 1});
      fake.most = 1000;
      fake.cap = 17;
      std::atomic<int> span{60};
      const auto w = rec::walkBack(200, now, none, span, [&](const std::string& e, int s) { return fake.ask(now, e, s); }, [&] { return fake.err; });
      bool same = int(w.days.size()) >= 200;
      for (int k = 0; k < 200 && same; ++k) same = w.days.count(std::format("{:%Y-%m-%d}", fake.sessions[k])) == 1;
      expect(same && span == 60, "the walk: short answers (17 of 60) followed from their oldest day: no hole");
    }
    {
      Ibkr fake;
      fake.sessions = weekdays(sys_days{2026y / 6 / 1});  // listed in June 2026
      fake.most = 1000;
      std::atomic<int> span{60};
      const auto w = rec::walkBack(756, now, none, span, [&](const std::string& e, int s) { return fake.ask(now, e, s); }, [&] { return fake.err; });
      expect(w.days.size() == fake.sessions.size() && fake.asked <= int(fake.sessions.size()) / 60 + 4,
             "the walk: a share listed later: all its sessions, then two empty answers end it (" + std::to_string(fake.asked) + " requests)");
    }
    {
      Ibkr fake;
      fake.sessions = weekdays(sys_days{2023y / 1 / 1});
      fake.most = 1000;
      std::atomic<int> span{60};
      // the store holds every month before 2026-06
      const auto held = [](const std::string& mo) { return mo < "2026-06"; };
      const auto w = rec::walkBack(756, now, held, span, [&](const std::string& e, int s) { return fake.ask(now, e, s); }, [&] { return fake.err; });
      bool recent = true;
      for (const auto d : fake.sessions)
        if (std::format("{:%Y-%m}", d) >= "2026-06") recent = recent && w.days.count(std::format("{:%Y-%m-%d}", d));
      bool older = true;
      for (const auto& [d, r] : w.days) older = older && d >= "2026-03";
      expect(recent && older && w.requests <= 4, "the walk: months the store holds not asked; the newer ones all fetched (" + std::to_string(w.requests) + " requests)");
    }
    {
      Ibkr fake;
      fake.sessions = weekdays(sys_days{2023y / 1 / 1});
      fake.most = 1000;
      std::atomic<int> span{60};
      // a backfill of a share the store holds up to 1 Dec (the running month's later sessions missing, the months before
      // whole): only the two sessions since asked, once; nothing older asked again
      const auto before = [](const std::string& mo) { return mo < "2026-12"; };
      const auto w = rec::walkBack(756, now, before, span, [&](const std::string& e, int s) { return fake.ask(now, e, s); }, [&] { return fake.err; }, "2026-12-01");
      expect(w.requests == 1 && fake.spans.size() == 1 && fake.spans[0] == 2 && w.days.size() == 2 && w.days.count("2026-12-02") && w.days.count("2026-12-03"),
             "the walk: the running month's missing sessions only, in one request of 2 (" + std::to_string(w.requests) + " requests)");
      expect(rec::weekdaysSince("2026-12-01", now) == 2 && rec::weekdaysSince("2026-11-27", now) == 4 && rec::weekdaysSince("2026-12-03", now) == 0,
             "the sessions since a day: the weekdays after it, today's included");
    }
    {
      Ibkr fake;
      fake.sessions = weekdays(sys_days{2023y / 1 / 1});
      fake.most = 1000;
      std::atomic<int> span{60};
      // a backfill of a share the store holds whole (the running month too): nothing asked
      const auto all = [](const std::string&) { return true; };
      const auto w = rec::walkBack(756, now, all, span, [&](const std::string& e, int s) { return fake.ask(now, e, s); }, [&] { return fake.err; });
      expect(w.requests == 0 && w.days.empty(), "the walk: a share held whole asks IBKR nothing (" + std::to_string(w.requests) + " requests)");
    }
    {
      // IBKR refusing the share's bars outright (no data for this account, as Frankfurt's 5-minute bars): asked once, not
      // again, the refusal in IBKR's words; an empty answer, pacing or a span too long is no refusal
      int asked = 0;
      std::atomic<int> span{60};
      const std::string no = "162: Historical Market Data Service error message:No market data permissions for FWB STK";
      const auto w = rec::walkBack(5, now, none, span, [&](const std::string&, int) { ++asked; return std::vector<Bar>{}; }, [&] { return no; });
      expect(asked == 1 && w.refused && w.days.empty() && w.why.count("162: No market data permissions for FWB STK") == 1,
             "the walk: a share IBKR refuses is asked once, the refusal in its words (" + std::to_string(asked) + " requests)");
      expect(rec::barsRefused(no) && rec::barsRefused("162: Historical Market Data Service error message:The requested market data requires additional subscription") &&
                 !rec::barsRefused("162: Historical Market Data Service error message:HMDS query returned no data") &&
                 !rec::barsRefused("162: Historical Market Data Service error message:Historical data request pacing violation") &&
                 !rec::barsRefused("162 Historical Market Data Service error message:Time length exceed max.") && !rec::barsRefused("exception: 5-minute bars: no answer from IBKR in 27 s"),
             "a refusal told from an empty answer, a pacing wait, a span too long and no answer");
    }
  }
  {
    // the whole daily history: ten years a request, back to the first day (here 9 March 1999), as IBKR answers
    using namespace std::chrono;
    std::string said;
    std::vector<std::string> asked;
    int fail = 0;
    const auto ask = [&](const std::string& end) {
      asked.push_back(end), said = "";
      std::vector<Bar> v;
      if (asked.size() == 2 && fail > 0) return --fail, asked.pop_back(), said = "exception: daily bars: no answer from IBKR in 60 s", v;
      const sys_days last = end.empty() ? sys_days{2026y / 12 / 31} : sys_days{year(std::stoi(end.substr(0, 4))) / std::stoi(end.substr(4, 2)) / std::stoi(end.substr(6, 2))} - std::chrono::days(1);
      for (sys_days d = std::max(sys_days{1999y / 3 / 9}, last - std::chrono::days(3650)); d <= last; d += std::chrono::days(1))
        if (weekday(d) != Saturday && weekday(d) != Sunday) v.push_back({std::format("{:%Y%m%d}", d), 1, 2, 0.5, 1.5, 100});
      if (v.empty()) said = "162: Historical Market Data Service error message:HMDS query returned no data: QQQ@SMART Trades";
      return v;
    };
    const auto error = [&] { return said; };
    const auto w = rec::walkDaily(ask, error);
    expect(w.broken.empty() && w.days.begin()->first == "1999-03-09" && w.days.rbegin()->first == "2026-12-31" && w.requests == 4 && w.days.size() == 7258 && asked[0].empty() && asked[1].ends_with("-00:00:00"),
           "the whole daily history: walked back to the first day, no day missing (" + std::to_string(w.days.size()) + " days, " + std::to_string(w.requests) + " requests)");
    asked.clear();
    const auto early = rec::walkDaily(ask, error, "2026-12-31");
    expect(early.broken.empty() && early.days.rbegin()->first == "2026-12-30" && early.days.size() == w.days.size() - 1, "the whole daily history: a day whose session is not over is left out");
    const auto at = [](int h, int m) { return sys_seconds{sys_days{2026y / 12 / 31}} + hours(h) + minutes(m); };
    expect(rec::unfinished("US", "2026-12-31", at(18, 10)) == "2026-12-31" && rec::unfinished("US", "2026-12-31", at(21, 5)) == "2026-12-31" && rec::unfinished("US", "2026-12-31", at(21, 20)) == "9999" &&
               rec::unfinished("UK", "2026-12-31", at(13, 0)) == "9999" && rec::unfinished("US", "2027-01-01", at(38, 0)) == "9999",
           "the whole daily history: the day is unfinished until 15 minutes past its close, an early one's too, a holiday never");
    asked.clear(), fail = 2;
    const auto again = rec::walkDaily(ask, error);
    expect(again.broken.empty() && again.days.size() == w.days.size() && again.requests == 6, "the whole daily history: a request not answered is asked again");
    asked.clear(), fail = 3;
    expect(!rec::walkDaily(ask, error).broken.empty(), "the whole daily history: not answered three times, it is not taken for the whole");
    int no = 0;
    const auto refused = rec::walkDaily([&](const std::string&) { return ++no, std::vector<Bar>{}; }, [] { return std::string("162: Historical Market Data Service error message:No market data permissions for FWB STK"); });
    expect(no == 1 && !refused.broken.empty(), "the whole daily history: a share IBKR refuses is asked once");
    const auto rows = csv::parse(rec::longCsv({{"1999-03-09", {"19990309", 1, 2, 0.5, 1.5, 100}}}));
    expect(rows.size() == 2 && rows[1][0] == "1999-03-09" && rows[1][4] == "1.5", "the whole daily history: written a day a line");
  }
  return bad ? 1 : 0;
}
