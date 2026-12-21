// The last half-hour's bridge part (bridge/late.hpp) against the stand-in IBKR: the day's picks at 15:30 from the
// quotes and the evening's signal, bought and sold short at market; a closing-auction order for each once it fills
// (never two for one position); a refused one placed again, and at market before the close when none is working; the
// day's result from the fills; a position left after the close closed at the next open; the other steps' references
// never touching its orders; the signal file's freshness; its schedule.
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#include "bridge/late.hpp"
#include "bridge/schedule.hpp"
#include "bridge/steps.hpp"
#include "bridge/fake_broker.hpp"

using namespace bridge;
using namespace std::chrono;
namespace sch = bridge::schedule;

static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}

static ojson signalFile(const std::string& asOf) {
  ojson b = {{"asOf", asOf}, {"kind", "late"}, {"market", "US"}, {"names", 2}, {"side", 10000}, {"minPrice", 50}, {"shares", ojson::array()}};
  for (const auto& [t, h] : std::vector<std::pair<std::string, double>>{{"NYSE:AAA", 0.002}, {"NYSE:BBB", -0.002}, {"NYSE:CCC", 0.0}, {"NASDAQ:DDD", 0.001},
                                                                         {"NYSE:EEE", -0.001}, {"NYSE:XXX", 0.01}, {"NYSE:SPY", 0.0}})
    b["shares"].push_back({{"ticker", t}, {"hks", h}, {"days", 40}});
  return b;
}

int main() {
  const auto dir = std::filesystem::temp_directory_path() / ("late_check_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto statePath = dir / "late-US.json";
  test::FakeBroker ib;
  ib.shorts = true;
  // today: AAA and DDD fell from their open (to be bought back up by the close), BBB and EEE rose; XXX under $50;
  // SPY held already (never traded here); CCC flat
  ib.quoteOf = {{"AAA", {{"open", 100}, {"last", 95}}}, {"BBB", {{"open", 100}, {"last", 105}}}, {"CCC", {{"open", 100}, {"last", 100}}},
                {"DDD", {{"open", 100}, {"last", 90}}},  {"EEE", {{"open", 100}, {"last", 110}}}, {"XXX", {{"open", 40}, {"last", 30}}},
                {"SPY", {{"open", 600}, {"last", 500}}}};
  {  // SPY held by another step
    const int id = ib.place({11, "SPY", "SMART", "", "USD"}, NewOrder::of("BUY", "MKT", 10, 0, 0, "ofm-USH-2026-12-21", "DAY"));
    ib.fill(ib.trades.back().get(), 10, 600);
    (void)id;
  }
  const std::string day = "2026-12-21";
  {  // its shares for the desk: today's, closed in today's closing auction (a buy sold, a short sale bought back); an earlier day's left
    const ojson d = Late::desk({{"day", day}, {"picks", {{"AAA", {{"side", 1}}}, {"BBB", {{"side", -1}}}}}, {"left", {{"CCC", {{"qty", 7}, {"day", "2026-12-18"}}}}}}, day);
    expect(d.size() == 3 && d["AAA"]["exit"] == "last half-hour: sold in today's closing auction" && d["AAA"]["since"] == day &&
               d["BBB"]["exit"] == "last half-hour, short: bought back in today's closing auction" &&
               d["CCC"]["since"] == "2026-12-18" && d["CCC"]["qty"] == 7 && d["CCC"]["exit"] == "last half-hour, left from 2026-12-18: sold at market",
           "its shares for the desk: " + d.dump());
    expect(Late::desk({{"day", "2026-12-18"}, {"picks", {{"AAA", {{"side", 1}}}}}}, day).empty(), "an earlier day's picks: none held for the desk");
  }
  expect(Late::fresh(signalFile("2026-12-18"), day) && Late::fresh(signalFile("2026-12-16"), day) && !Late::fresh(signalFile("2026-12-15"), day) &&
             !Late::fresh(signalFile(day), day) && !Late::fresh(ojson(), day),
         "the signal file fresh up to 3 sessions back (a Monday: Friday, Thursday, Wednesday), never today's or none");
  {
    Late l(ib, "US", day, statePath);
    const std::string s = l.run("enter", signalFile("2026-12-18"), {}, true);
    const auto entries = ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USL-" + day; });
    std::map<std::string, std::string> act;
    for (const auto* t : entries) act[t->share.symbol] = t->order.action + " " + std::to_string(int(t->order.qty)) + " " + t->order.type;
    expect(entries.size() == 4 && act["AAA"] == "BUY 52 MKT" && act["DDD"] == "BUY 55 MKT" && act["BBB"] == "SELL 47 MKT" && act["EEE"] == "SELL 45 MKT",
           "15:30: the two highest bought (AAA, DDD), the two lowest sold short (EEE, BBB), $5,000 each at the price now; not XXX (under $50), not SPY (held)");
    expect(s.find("4 of 4 placed") != std::string::npos && s.find("0 closing-auction orders") != std::string::npos, "nothing closed before it fills (" + s + ")");
    expect(Late(ib, "US", day, statePath).run("enter", signalFile("2026-12-18"), {}, true).find("placed already today") != std::string::npos, "placed once a day");
    // the entries fill (DDD only half so far)
    for (auto* t : entries) ib.fill(t, t->share.symbol == "DDD" ? 25 : t->order.qty, ib.quoteOf[t->share.symbol]["last"]);
  }
  const auto exits = [&] { return ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USL-" + day + "-x"; }); };
  {
    Late l(ib, "US", day, statePath);
    l.run("cover");
    std::map<std::string, std::string> act;
    for (const auto* t : exits()) act[t->share.symbol] += t->order.action + " " + std::to_string(int(t->order.qty)) + " " + t->order.type + ";";
    expect(exits().size() == 4 && act["AAA"] == "SELL 52 MOC;" && act["DDD"] == "SELL 25 MOC;" && act["BBB"] == "BUY 47 MOC;" && act["EEE"] == "BUY 45 MOC;",
           "the cover: a closing-auction order for what each holds (a short bought back), on the primary exchange");
    expect(exits()[0]->share.exchange == "LSE", "the closing-auction order routed to the share's primary exchange");
  }
  {  // DDD's rest fills; EEE's closing-auction order refused
    for (auto* t : ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USL-" + day && t.share.symbol == "DDD"; })) ib.fill(t, 30, 90);
    for (auto* t : exits())
      if (t->share.symbol == "EEE") t->status = "Cancelled";
    Late l(ib, "US", day, statePath);
    l.run("cover");
    std::map<std::string, std::string> act;
    for (const auto* t : exits())
      if (t->status != "Cancelled") act[t->share.symbol] += t->order.action + " " + std::to_string(int(t->order.qty)) + ";";
    expect(exits().size() == 6 && act["DDD"] == "SELL 25;SELL 30;" && act["EEE"] == "BUY 45;" && act["AAA"] == "SELL 52;",
           "covered again: the late fill's rest (DDD 30), the refused one placed again (EEE); none twice");
    l.run("cover");
    expect(exits().size() == 6, "nothing more while every position has its closing-auction order");
  }
  {  // the multi-day book's and the day's close never touch these orders
    steps::close(ib, "US", day);
    int cancelled = 0;
    for (const auto* t : exits()) cancelled += t->status == "Cancelled";
    expect(cancelled == 1, "the day orders' close (ofm-US-<day>) leaves the last half-hour's orders working");
  }
  {  // 15:52: AAA's closing-auction order refused by now: closed at market
    for (auto* t : exits())
      if (t->share.symbol == "AAA") t->status = "Cancelled";
    Late l(ib, "US", day, statePath);
    l.run("close");
    std::string mkt;
    for (const auto* t : exits())
      if (t->order.type == "MKT") mkt += t->share.symbol + " " + t->order.action + " " + std::to_string(int(t->order.qty)) + ";";
    expect(mkt == "AAA SELL 52;", "before the close: what no closing-auction order closes, closed at market (" + mkt + ")");
  }
  {  // the close: everything fills but BBB's closing-auction order
    for (auto* t : exits()) {
      if (t->status == "Cancelled" || t->share.symbol == "BBB") continue;
      const double px = t->share.symbol == "AAA" ? 96 : t->share.symbol == "DDD" ? 91 : 108;
      ib.fill(t, t->order.qty - t->filled, px);
    }
    Late l(ib, "US", day, statePath);
    const std::string s = l.run("after");
    // AAA 52 x (96 - 95) + DDD 25 x 1 + 30 x 1 + EEE 45 x (110 - 108)
    const double want = 52 * 1.0 + 55 * 1.0 + 45 * 2.0;
    expect(l.state().contains("result") && std::fabs(l.state()["result"]["made"].get<double>() - want) < 1e-9 && l.state()["result"]["closed"] == 3,
           "the day's result from the fills: " + s);
    expect(l.hasLeft() && l.state()["left"].contains("BBB") && l.state()["left"]["BBB"]["qty"].get<double>() == -47 && s.find("NOT FLAT") != std::string::npos,
           "BBB still short after the close: noted for the next open");
  }
  {  // the next session: BBB bought back at market
    const std::string next = "2026-12-22";
    Late l(ib, "US", next, statePath);
    expect(l.state()["picks"].empty() && l.hasLeft(), "a new day: the picks gone, the leftover kept");
    l.run("left");
    const auto left = ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USLL-" + next; });
    expect(left.size() == 1 && left[0]->share.symbol == "BBB" && left[0]->order.action == "BUY" && left[0]->order.qty == 47 && left[0]->order.type == "MKT",
           "the next open: the leftover short bought back at market");
    l.run("left");
    expect(ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USLL-" + next; }).size() == 1, "its order waiting: not placed twice");
    ib.fill(left[0], 47, 104);
    Late l2(ib, "US", next, statePath);
    l2.run("left");
    expect(!l2.hasLeft(), "bought back: nothing left");
  }
  {  // no fresh file, no buys, too few quotes: nothing placed
    test::FakeBroker ib2;
    ib2.quoteOf = ib.quoteOf;
    const auto p2 = dir / "late2.json";
    expect(Late(ib2, "US", day, p2).run("enter", signalFile("2026-12-10"), {}, true).find("no fresh signal") != std::string::npos && ib2.trades.empty(),
           "an old signal file: nothing placed");
    expect(Late(ib2, "US", day, p2).run("enter", signalFile("2026-12-18"), {}, false).find("no new buys") != std::string::npos && ib2.trades.empty(),
           "buys off: nothing placed");
    ib2.quoteOf.clear();
    expect(Late(ib2, "US", day, p2).run("enter", signalFile("2026-12-18"), {}, true).find("too few") != std::string::npos && ib2.trades.empty(),
           "no quotes: nothing placed");
    expect(Late(ib2, "US", day, p2).run("enter", signalFile("2026-12-18"), {"AAA", "DDD", "BBB", "EEE"}, true).find("too few") != std::string::npos,
           "the multi-day book's shares never traded here");
  }
  {  // the schedule: a Monday in New York (winter)
    sch::World w;
    w.late = true;
    const auto* z = sch::zoneOf("US");
    const auto start = z->to_sys(local_days{parseDay("2026-12-21").time_since_epoch()}, choose::earliest);
    std::map<std::string, std::vector<std::string>> starts;
    for (auto t = floor<seconds>(start); t < start + hours(24); t += seconds(30)) {
      w.now = t;
      for (const auto& s : sch::due("US", w)) {
        if (s.rfind("late-", 0) != 0) continue;
        starts[s].push_back(std::format("{:%H:%M}", floor<minutes>(zoned_time(z, t).get_local_time())));
        auto& a = w.attempts[s];
        a.count++, a.last = t;
        if (s != "late-cover") w.done.insert(s);
      }
    }
    const auto first = [&](const std::string& s) { return starts[s].empty() ? std::string("-") : starts[s].front(); };
    expect(first("late-enter") == "15:30" && starts["late-enter"].size() == 1, "15:30: the picks placed, once (" + first("late-enter") + ")");
    expect(first("late-cover") == "15:31" && starts["late-cover"].size() >= 8 && starts["late-cover"].back() <= "15:48",
           "15:31 to 15:48: the closing-auction orders every 2 minutes (" + std::to_string(starts["late-cover"].size()) + ", the last " + starts["late-cover"].back() + ")");
    expect(first("late-close") == "15:52" && first("late-after") == "16:05" && starts["late-left"].empty(), "15:52 at market what is left open; 16:05 the result; no leftover: no next-open step");
    sch::World w2 = w;
    w2.done.clear(), w2.attempts.clear(), w2.lateLeft = true;
    w2.now = z->to_sys(local_days{parseDay("2026-12-22").time_since_epoch()} + hours(9) + minutes(31), choose::earliest);
    const auto d2 = sch::due("US", w2);
    expect(std::find(d2.begin(), d2.end(), "late-left") != d2.end(), "a leftover: closed from the next open (09:31)");
    sch::World w3;
    w3.now = w.now;
    int lateSteps = 0;
    for (auto t = floor<seconds>(start); t < start + hours(24); t += seconds(30)) {
      w3.now = t;
      for (const auto& s : sch::due("US", w3)) lateSteps += s.rfind("late-", 0) == 0;
    }
    expect(lateSteps == 0, "a market without the last half-hour: no late step");
  }
  std::filesystem::remove_all(dir);
  std::cout << (bad ? "late: FAILED " + std::to_string(bad) : std::string("late: the last half-hour's picks, closing-auction exits, result and leftovers; OK")) << "\n";
  return bad ? 1 : 0;
}
