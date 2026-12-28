// Weekly momentum's bridge part (bridge/momentum.hpp) against the stand-in IBKR: the week's buys at 10:00 from the
// evening's ranking (the shares already held or ordered left out), their fills kept; a closing-auction sale for each
// on the week's last session (never two for one position; a refused one placed again; at market before the close when
// none is working); the week's result from the kept buys and the day's sales; a position left after the close sold at
// the next open; a week whose result step was missed sold then too; the other steps' references never touching its
// orders; the ranking's freshness; the calendar (holidays, the 13:00 closes, the week's first and last session) and
// the schedule (the last half-hour off on an early-closing day and on a holiday).
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#include "bridge/calendar.hpp"
#include "bridge/fake_broker.hpp"
#include "bridge/momentum.hpp"
#include "bridge/schedule.hpp"
#include "bridge/steps.hpp"

using namespace bridge;
using namespace std::chrono;
namespace sch = bridge::schedule;
namespace cal = bridge::calendar;

static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}

static ojson ranking(const std::string& asOf) {
  ojson b = {{"asOf", asOf}, {"kind", "momentum"}, {"market", "US"}, {"names", 3}, {"money", 30000}, {"ranked", ojson::array()}};
  for (const auto& [t, m] : std::vector<std::pair<std::string, double>>{{"AAA", 1.2}, {"SPY", 1.1}, {"BBB", 0.9}, {"CCC", 0.8}, {"DDD", 0.7}, {"EEE", 0.6}, {"FFF", 0.5}})
    b["ranked"].push_back({{"ticker", t}, {"mom", m}, {"close", 100}, {"value", 1e8}});
  return b;
}

// the day's steps from 00:00 to 24:00 New York, each marked done (or tried) as the bridge does
static std::map<std::string, std::vector<std::string>> walk(const std::string& day, sch::World w) {
  const auto* z = sch::zoneOf("US");
  const auto start = z->to_sys(local_days{parseDay(day).time_since_epoch()}, choose::earliest);
  std::map<std::string, std::vector<std::string>> starts;
  for (auto t = floor<seconds>(start); t < start + hours(24); t += seconds(30)) {
    w.now = t;
    for (const auto& s : sch::due("US", w)) {
      if (s.rfind("mom-", 0) != 0 && s.rfind("late-", 0) != 0) continue;
      starts[s].push_back(std::format("{:%H:%M}", floor<minutes>(zoned_time(z, t).get_local_time())));
      auto& a = w.attempts[s];
      a.count++, a.last = t;
      if (s != "mom-cover" && s != "mom-fills" && s != "mom-guard" && s != "late-cover") w.done.insert(s);
    }
  }
  return starts;
}
static sch::World worldOf(const std::string& day, bool momLeft = false, bool momHeld = false) {
  sch::World w;
  w.momentum = true, w.late = true, w.momLeft = momLeft, w.momHeld = momHeld;
  w.session = cal::session("US", day), w.closesAt = cal::earlyClose("US", day);
  w.weekFirst = cal::weekFirst("US", day) == day, w.weekLast = cal::weekLast("US", day) == day;
  return w;
}

int main() {
  const auto dir = std::filesystem::temp_directory_path() / ("momentum_check_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const auto statePath = dir / "momentum-US.json";
  {  // the calendar
    expect(!cal::session("US", "2026-12-25") && cal::session("US", "2026-12-24") && cal::earlyClose("US", "2026-12-24") == "13:00" &&
               cal::earlyClose("US", "2026-12-23").empty() && !cal::session("US", "2026-12-26"),
           "the calendar: Christmas Day closed, Christmas Eve closing at 13:00, a Saturday no session");
    expect(cal::weekFirst("US", "2026-12-23") == "2026-12-21" && cal::weekLast("US", "2026-12-23") == "2026-12-24" &&
               cal::weekFirst("US", "2027-01-20") == "2027-01-19" && cal::weekLast("US", "2027-03-24") == "2027-03-25" &&
               cal::previousSession("US", "2026-12-28") == "2026-12-24",
           "the week's first and last session: Christmas week ends Thursday the 24th, MLK week starts Tuesday, Good Friday week ends Thursday");
    expect(cal::covered("US", "2028-12-29") && !cal::covered("US", "2029-01-02") && !cal::session("UK", "2026-12-25") && cal::session("UK", "2026-12-24"),
           "the US list covers 2026 to 2028; London has its own (Christmas Day shut, Christmas Eve a half day)");
  }
  const std::string mon = "2026-12-21", thu = "2026-12-24";
  expect(Momentum::fresh(ranking("2026-12-18"), "US", mon) && Momentum::fresh(ranking("2026-12-16"), "US", mon) && !Momentum::fresh(ranking("2026-12-15"), "US", mon) &&
             !Momentum::fresh(ranking(mon), "US", mon) && !Momentum::fresh(ojson(), "US", mon) && Momentum::fresh(ranking("2026-12-22"), "US", "2026-12-28"),
         "the ranking fresh from one of the 3 sessions before (a Monday: Friday to Wednesday; after Christmas: back over the holiday)");
  test::FakeBroker ib;
  ib.quoteOf = {{"AAA", {{"last", 100}}}, {"SPY", {{"last", 600}}}, {"BBB", {{"last", 50}}}, {"CCC", {{"last", 4}}}, {"DDD", {{"last", 200}}}, {"EEE", {{"last", 25}}}};
  {  // SPY held by another step
    ib.place({11, "SPY", "SMART", "", "USD"}, NewOrder::of("BUY", "MKT", 10, 0, 0, "ofm-USH-2026-12-18", "DAY"));
    ib.fill(ib.trades.back().get(), 10, 600);
  }
  const std::string ref = "ofm-USM-" + mon;
  const auto entries = [&] { return ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == ref; }); };
  const auto exits = [&] { return ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == ref + "-x"; }); };
  {
    expect(Momentum(ib, "US", "2026-12-22", statePath).run("enter", ranking("2026-12-18"), {}, true).find("not the week's first session") != std::string::npos && entries().empty(),
           "a Tuesday of a week starting Monday: nothing bought");
    Momentum mo(ib, "US", mon, statePath);
    const std::string s = mo.run("enter", ranking("2026-12-18"), {}, true);
    std::map<std::string, std::string> act;
    for (const auto* t : entries()) act[t->share.symbol] = t->order.action + " " + std::to_string(int(t->order.qty)) + " " + t->order.type;
    expect(entries().size() == 3 && act["AAA"] == "BUY 100 MKT" && act["BBB"] == "BUY 200 MKT" && act["DDD"] == "BUY 50 MKT",
           "10:00 Monday: the top 3 free shares bought at market, $10,000 each at the price now (AAA, BBB, DDD; not SPY: held; not CCC: under $5) (" + s + ")");
    expect(Momentum(ib, "US", mon, statePath).run("enter", ranking("2026-12-18"), {}, true).find("placed already this week") != std::string::npos && entries().size() == 3,
           "placed once a week");
    for (auto* t : entries()) ib.fill(t, t->share.symbol == "DDD" ? 20 : t->order.qty, ib.quoteOf[t->share.symbol]["last"]);
    Momentum m2(ib, "US", mon, statePath);
    const std::string f = m2.run("fills");
    expect(m2.state()["picks"]["AAA"]["filled"].get<double>() == 100 && std::fabs(m2.state()["picks"]["BBB"]["value"].get<double>() - 10000) < 1e-9 &&
               m2.state()["picks"]["DDD"]["filled"].get<double>() == 20 && f.find("2 filled, 1 in part") != std::string::npos,
           "the buys' fills kept for the week (" + f + ")");
    for (auto* t : entries())
      if (t->share.symbol == "DDD") ib.fill(t, 30, 200);
    Momentum m3(ib, "US", mon, statePath);
    m3.run("fills");
    expect(m3.state()["picks"]["DDD"]["filled"].get<double>() == 50 && std::fabs(m3.state()["picks"]["DDD"]["value"].get<double>() - 10000) < 1e-9, "a later fill kept too");
    expect(m3.symbols() == std::set<std::string>{"AAA", "BBB", "DDD"}, "its shares, for the other steps to leave alone");
    const ojson dk = Momentum::desk(m3.state(), "US", mon);
    expect(dk.size() == 3 && dk["AAA"]["since"] == mon && dk["AAA"]["days"] == 4 && dk["AAA"]["closes"] == 0 && dk["BBB"]["qty"] == 200 &&
               std::fabs(dk["BBB"]["entry"].get<double>() - 50) < 1e-9 && dk["DDD"]["exit"] == "weekly momentum: sold at the close of 2026-12-24",
           "its shares for the desk: since the week's first session, 1 of its 4 (Christmas on the Friday), at the price paid, sold at "
           "Thursday's close: " + dk.dump());
    // the state lost the same day (21 Dec: not kept between the bridge's runs): the picks rebuilt from IBKR, a buy still
    // working included, and never bought again
    const auto lost = dir / "momentum-US-lost.json";
    ib.place({41, "EEE", "SMART", "", "USD"}, NewOrder::of("BUY", "MKT", 400, 0, 0, ref, "DAY"));
    Momentum m4(ib, "US", mon, lost);
    const std::string again = m4.run("enter", ranking("2026-12-18"), {}, true);
    const ojson& pk = m4.state()["picks"];
    expect(pk.size() == 4 && pk["AAA"]["filled"].get<double>() == 100 && pk["DDD"]["qty"].get<double>() == 50 && std::fabs(pk["BBB"]["value"].get<double>() - 10000) < 1e-9 &&
               pk["EEE"]["qty"].get<double>() == 400 && pk["EEE"]["filled"].get<double>() == 0 && again.find("placed already this week") != std::string::npos &&
               !m4.lines().empty() && m4.lines().front().find("rebuilt from IBKR") != std::string::npos && entries().size() == 4,
           "the state lost on the week's first session: its picks rebuilt from IBKR, nothing bought again (" + again + ")");
    ib.cancel(entries().back()->id);
  }
  const auto bracket = [&] {
    return ib.where([&](const test::FakeBroker::T& t) { return (t.order.ref == ref + "-xL" || t.order.ref == ref + "-xT") && t.status != "Cancelled"; });
  };
  {  // midweek: each held pick's learnt take-profit and stop kept working at IBKR (the 5-minute rescan's levels)
    const std::string tue = "2026-12-22", wed = "2026-12-23";
    const auto gd = Momentum::guarded(Momentum(ib, "US", tue, statePath).state(), "US", tue);
    expect(gd == std::map<std::string, long long>{{"AAA", 3}, {"BBB", 3}, {"DDD", 3}}, "Tuesday: its 3 picks held, each with 3 sessions to the week's close (Tue, Wed, Thu)");
    Momentum mo(ib, "US", tue, statePath);
    const std::string s = mo.run("guard", {{"AAA", {{"take", 115.2}, {"stop", 95.3}}}, {"BBB", {{"take", nullptr}, {"stop", 46.2}}}});
    std::map<std::string, std::string> got;
    std::set<std::string> groups;
    for (const auto* t : bracket()) {
      got[t->share.symbol] += t->order.type + " " + std::to_string(int(t->order.qty)) + " " + g(t->order.type == "STP" ? t->order.aux : t->order.limit) + " " + t->order.tif + ";";
      if (t->share.symbol == "AAA") groups.insert(t->order.ocaGroup);
    }
    expect(got["AAA"] == "STP 100 95 GTC;LMT 100 115.5 GTC;" && got["BBB"] == "STP 200 46 GTC;" && !got.count("DDD") && groups.size() == 1 && !groups.begin()->empty() &&
               s.find("2 take-profit and stop placed") != std::string::npos && s.find("1 with NO STOP") != std::string::npos,
           "the learnt levels placed for what each holds (the stop rounded down, the take-profit up; one OCA group, good till cancelled); DDD, not learnt yet, "
           "says NO STOP (" + s + ")");
    const ojson dk = Momentum::desk(mo.state(), "US", tue);
    expect(dk["AAA"]["bracketStop"] == 95 && dk["AAA"]["bracketTake"] == 115.5 && dk["BBB"]["bracketTake"].is_null() && dk["AAA"]["guarded"] == true,
           "its levels on the desk's rows: " + dk["AAA"].dump());
    Momentum m2(ib, "US", wed, statePath);
    const std::string s2 = m2.run("guard", {{"AAA", {{"take", 118}, {"stop", 93}}}, {"BBB", {{"take", 55}, {"stop", 47}}}, {"DDD", {{"take", 230}, {"stop", 190}}}});
    got.clear();
    for (const auto* t : bracket()) got[t->share.symbol] += t->order.type + " " + g(t->order.type == "STP" ? t->order.aux : t->order.limit) + ";";
    expect(got["AAA"] == "STP 95;LMT 118;" && got["BBB"] == "STP 47;LMT 55;" && got["DDD"] == "STP 190;LMT 230;" && bracket().size() == 6,
           "Wednesday: the take-profit at each newly learnt level, the stop only ever up (AAA's kept at 95, not lowered to 93; BBB's raised to 47), DDD's "
           "placed once learnt (" + s2 + ")");
    (void)steps::close(ib, "US", wed);
    expect(ib.where([&](const test::FakeBroker::T& t) { return t.order.action == "SELL" && t.order.ref.rfind(ref + "-x", 0) != 0; }).empty() && bracket().size() == 6,
           "midweek: the day orders' close and the other books' references never touch its positions or its limits");
    expect(Momentum(ib, "US", wed, statePath).entered(), "the week's picks kept through the week");
  }
  {  // Thursday 24 Dec, the week's last session (13:00 close): the closing-auction sales
    Momentum mo(ib, "US", thu, statePath);
    const std::string s = mo.run("cover");
    std::map<std::string, std::string> act;
    for (const auto* t : exits()) act[t->share.symbol] += t->order.action + " " + std::to_string(int(t->order.qty)) + " " + t->order.type + ";";
    expect(exits().size() == 3 && act["AAA"] == "SELL 100 MOC;" && act["BBB"] == "SELL 200 MOC;" && act["DDD"] == "SELL 50 MOC;" && exits()[0]->share.exchange == "LSE",
           "the week's last session: a closing-auction sale for what each holds, on its primary exchange (" + s + ")");
    expect(bracket().empty() && s.find("6 take-profit and stop orders cancelled") == std::string::npos && !mo.lines().empty() &&
               mo.lines().front() == "6 take-profit and stop orders cancelled for the closing sale",
           "its take-profits and stops cancelled first: nothing sold twice (" + (mo.lines().empty() ? std::string("-") : mo.lines().front()) + ")");
    for (auto* t : exits())
      if (t->share.symbol == "BBB") t->status = "Cancelled";
    mo.run("cover");
    std::string again;
    for (const auto* t : exits())
      if (t->status != "Cancelled") again += t->share.symbol + " " + std::to_string(int(t->order.qty)) + ";";
    expect(exits().size() == 4 && again == "AAA 100;DDD 50;BBB 200;", "a refused one placed again, none twice (" + again + ")");
    mo.run("cover");
    expect(exits().size() == 4, "nothing more while every position has its sale");
    for (auto* t : exits())
      if (t->share.symbol == "AAA") t->status = "Cancelled";
    mo.run("close");
    std::string mkt;
    for (const auto* t : exits())
      if (t->order.type == "MKT") mkt += t->share.symbol + " " + std::to_string(int(t->order.qty)) + ";";
    expect(mkt == "AAA 100;", "before the close: what no closing-auction order sells, sold at market (" + mkt + ")");
  }
  {  // the close: all filled but DDD's sale
    for (auto* t : exits()) {
      if (t->status == "Cancelled" || t->share.symbol == "DDD") continue;
      ib.fill(t, t->order.qty - t->filled, t->share.symbol == "AAA" ? 110 : 48);
    }
    Momentum mo(ib, "US", thu, statePath);
    const std::string s = mo.run("after");
    // AAA 100 x (110 - 100) + BBB 200 x (48 - 50)
    const double want = 100 * 10.0 - 200 * 2.0;
    expect(std::fabs(mo.state()["result"]["made"].get<double>() - want) < 1e-9 && mo.state()["result"]["closed"] == 2 && mo.state()["weeks"].size() == 1,
           "the week's result from the kept buys and the day's sales: " + s);
    expect(mo.hasLeft() && mo.state()["left"]["DDD"]["qty"].get<double>() == 50 && s.find("NOT SOLD") != std::string::npos, "DDD still held after the close: noted for the next open");
  }
  {  // Monday 28 Dec: the new week; DDD sold at the open, never bought again while left
    const std::string next = "2026-12-28";
    Momentum mo(ib, "US", next, statePath);
    expect(!mo.entered() && mo.hasLeft() && mo.state()["weeks"].size() == 1, "a new week: the picks gone, the leftover and the record kept");
    mo.run("left");
    const auto left = ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USMM-" + next; });
    expect(left.size() == 1 && left[0]->share.symbol == "DDD" && left[0]->order.action == "SELL" && left[0]->order.qty == 50 && left[0]->order.type == "MKT",
           "the next open: the leftover sold at market");
    mo.run("left");
    expect(ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USMM-" + next; }).size() == 1, "its sale waiting: not placed twice");
    mo.run("enter", ranking("2026-12-24"), {}, true);
    bool ddd = false;
    for (const auto* t : ib.where([&](const test::FakeBroker::T& t) { return t.order.ref == "ofm-USM-" + next; })) ddd = ddd || t->share.symbol == "DDD";
    expect(!ddd, "a share still left from last week: not bought again");
    ib.fill(left[0], 50, 190);
    Momentum m2(ib, "US", next, statePath);
    m2.run("left");
    expect(!m2.hasLeft(), "sold: nothing left");
  }
  {  // a week whose result step never ran: what it bought sold at the next chance
    test::FakeBroker ib2;
    ib2.quoteOf = ib.quoteOf;
    const auto p2 = dir / "m2.json";
    Momentum mo(ib2, "US", "2027-01-04", p2);
    mo.run("enter", ranking("2026-12-31"), {}, true);
    for (auto& t : ib2.trades) ib2.fill(t.get(), t->order.qty, ib2.quoteOf[t->share.symbol]["last"]);
    mo.run("fills");
    Momentum(ib2, "US", "2027-01-05", p2).run("guard", {{"AAA", {{"take", 120}, {"stop", 90}}}, {"SPY", {{"take", 640}, {"stop", 580}}}, {"BBB", {{"take", 60}, {"stop", 45}}}});
    Momentum later(ib2, "US", "2027-01-11", p2);
    expect(later.hasLeft() && later.state()["left"].size() == 3 && !later.entered(), "the next week: an unsettled week's shares noted as left, to be sold");
    later.run("left");
    const auto live = ib2.where([](const test::FakeBroker::T& t) { return t.order.action == "SELL" && t.status != "Cancelled" && t.status != "Filled"; });
    std::string sells;
    for (const auto* t : live) sells += t->share.symbol + " " + t->order.type + " " + t->order.ref + ";";
    expect(live.size() == 3 && sells.find("STP") == std::string::npos && sells.find("LMT") == std::string::npos,
           "its leftovers sold at market, their week's take-profits and stops (good till cancelled) cancelled first: " + sells);
  }
  {  // a stop that fills midweek: its sale kept that day (IBKR gives a day's fills that day only) and counted in the week's result
    test::FakeBroker ibS;
    ibS.quoteOf = ib.quoteOf;
    const auto pS = dir / "mS.json";
    const std::string w1 = "2027-01-04", refS = "ofm-USM-2027-01-04";
    const ojson lv = {{"AAA", {{"take", 120}, {"stop", 90}}}, {"SPY", {{"take", 640}, {"stop", 580}}}, {"BBB", {{"take", 60}, {"stop", 45}}}};
    Momentum(ibS, "US", w1, pS).run("enter", ranking("2026-12-31"), {}, true);
    for (auto& t : ibS.trades) ibS.fill(t.get(), t->order.qty, ibS.quoteOf[t->share.symbol]["last"]);
    Momentum(ibS, "US", w1, pS).run("fills");
    ibS.fillsFrom = ibS.fillList.size();  // Tuesday
    Momentum(ibS, "US", "2027-01-05", pS).run("guard", lv);
    for (auto& t : ibS.trades)
      if (t->share.symbol == "AAA" && t->order.ref == refS + "-xL") ibS.fill(t.get(), t->order.qty, 90);
      else if (t->share.symbol == "AAA" && t->order.ref == refS + "-xT") t->status = "Cancelled";  // its OCA partner
    Momentum m2(ibS, "US", "2027-01-05", pS);
    m2.run("guard", lv);
    expect(m2.state()["sales"]["2027-01-05"]["AAA"]["qty"] == 100, "Tuesday: AAA's stop filled at 90: its sale kept for the week");
    ibS.fillsFrom = ibS.fillList.size();  // Friday 8 Jan, the week's last session
    Momentum mo(ibS, "US", "2027-01-08", pS);
    mo.run("cover");
    for (auto& t : ibS.trades)
      if (t->order.ref == refS + "-x" && t->status != "Cancelled") ibS.fill(t.get(), t->order.qty, t->share.symbol == "SPY" ? 610 : 55);
    const std::string s = mo.run("after");
    // AAA 100 x (90 - 100) + SPY 16 x (610 - 600) + BBB 200 x (55 - 50)
    expect(std::fabs(mo.state()["result"]["made"].get<double>() - (-1000.0 + 160 + 1000)) < 1e-9 && mo.state()["result"]["closed"] == 3,
           "the week's result counts the midweek stop-out with the closing sales: " + s);
  }
  {  // a stop that fills after the session's last check: IBKR lists it on the next day too (22 Dec: BRZE at the close, CRL
     // after it); kept once, by its execution id, on the day it is first listed
    for (const bool afterClose : {true, false}) {
      test::FakeBroker ibA;
      ibA.quoteOf = ib.quoteOf;
      const auto pA = dir / (afterClose ? "mA1.json" : "mA2.json");
      const std::string refA = "ofm-USM-2027-01-04";
      const ojson lv = {{"AAA", {{"take", 120}, {"stop", 90}}}, {"SPY", {{"take", 640}, {"stop", 580}}}, {"BBB", {{"take", 60}, {"stop", 45}}}};
      Momentum(ibA, "US", "2027-01-04", pA).run("enter", ranking("2026-12-31"), {}, true);
      for (auto& t : ibA.trades) ibA.fill(t.get(), t->order.qty, ibA.quoteOf[t->share.symbol]["last"]);
      Momentum(ibA, "US", "2027-01-04", pA).run("fills");
      ibA.fillsFrom = ibA.fillList.size();  // Tuesday
      Momentum(ibA, "US", "2027-01-05", pA).run("guard", lv);
      for (auto& t : ibA.trades)  // AAA's stop at the check, BBB's after the day's last check
        if (t->order.ref == refA + "-xL" && (t->share.symbol == "AAA" || t->share.symbol == "BBB")) ibA.fill(t.get(), t->order.qty, t->share.symbol == "AAA" ? 90 : 45);
        else if (t->order.ref == refA + "-xT" && (t->share.symbol == "AAA" || t->share.symbol == "BBB")) t->status = "Cancelled";
      if (afterClose) Momentum(ibA, "US", "2027-01-05", pA).run("fills");  // after the close
      Momentum(ibA, "US", "2027-01-06", pA).run("fills");                  // Wednesday: IBKR lists both again
      Momentum mW(ibA, "US", "2027-01-06", pA);
      mW.run("fills");
      const ojson& sales = mW.state()["sales"];
      double aaa = 0, bbb = 0;
      for (const auto& [day, x] : sales.items()) aaa += x.contains("AAA") ? x["AAA"]["qty"].get<double>() : 0, bbb += x.contains("BBB") ? x["BBB"]["qty"].get<double>() : 0;
      const std::string bDay = afterClose ? "2027-01-05" : "2027-01-06";
      expect(aaa == 100 && bbb == 200 && sales.contains(bDay) && sales[bDay].contains("BBB"),
             std::string(afterClose ? "kept after the close" : "the after-close step missed") + ": AAA's stop and BBB's each kept once, BBB's on " + bDay +
                 " (" + sales.dump() + ")");
    }
    {  // a state from before the ids: what the day's sales hold kept as it is, a sale since then added once
      test::FakeBroker ibT;
      ibT.quoteOf = ib.quoteOf;
      const auto pT = dir / "mT.json";
      const std::string refT = "ofm-USM-2027-01-04";
      const ojson lv = {{"AAA", {{"take", 120}, {"stop", 90}}}, {"SPY", {{"take", 640}, {"stop", 580}}}, {"BBB", {{"take", 60}, {"stop", 45}}}};
      Momentum(ibT, "US", "2027-01-04", pT).run("enter", ranking("2026-12-31"), {}, true);
      for (auto& t : ibT.trades) ibT.fill(t.get(), t->order.qty, ibT.quoteOf[t->share.symbol]["last"]);
      Momentum(ibT, "US", "2027-01-04", pT).run("fills");
      ibT.fillsFrom = ibT.fillList.size();
      Momentum(ibT, "US", "2027-01-05", pT).run("guard", lv);
      for (auto& t : ibT.trades)
        if (t->order.ref == refT + "-xL" && t->share.symbol == "AAA") ibT.fill(t.get(), t->order.qty, 90);
      ojson old = ojson::parse(std::ifstream(pT));  // as the bridge before the ids kept it: AAA's sale, no ids
      old["sales"] = {{"2027-01-05", {{"AAA", {{"conId", 1}, {"qty", 100}, {"value", 9000}, {"commission", 0}}}}}};
      old.erase("seen");
      std::ofstream(pT) << old.dump();
      for (auto& t : ibT.trades)
        if (t->order.ref == refT + "-xL" && t->share.symbol == "BBB") ibT.fill(t.get(), t->order.qty, 45);
      Momentum mT(ibT, "US", "2027-01-05", pT);
      mT.run("fills");
      const ojson& d = mT.state()["sales"]["2027-01-05"];
      expect(d["AAA"]["qty"] == 100 && d["BBB"]["qty"] == 200, "a state from before the ids: AAA's sale kept once, BBB's since then added (" + d.dump() + ")");
    }
    {  // a sale IBKR no longer lists (no step saw it): said in the week's result, never dropped from it unseen
      test::FakeBroker ibU;
      ibU.quoteOf = ib.quoteOf;
      const auto pU = dir / "mU.json";
      const std::string refU = "ofm-USM-2027-01-04";
      const ojson lv = {{"AAA", {{"take", 120}, {"stop", 90}}}, {"SPY", {{"take", 640}, {"stop", 580}}}, {"BBB", {{"take", 60}, {"stop", 45}}}};
      Momentum(ibU, "US", "2027-01-04", pU).run("enter", ranking("2026-12-31"), {}, true);
      for (auto& t : ibU.trades) ibU.fill(t.get(), t->order.qty, ibU.quoteOf[t->share.symbol]["last"]);
      Momentum(ibU, "US", "2027-01-04", pU).run("fills");
      ibU.fillsFrom = ibU.fillList.size();
      Momentum(ibU, "US", "2027-01-05", pU).run("guard", lv);
      for (auto& t : ibU.trades)
        if (t->order.ref == refU + "-xL" && t->share.symbol == "BBB") ibU.fill(t.get(), t->order.qty, 45);
        else if (t->order.ref == refU + "-xT" && t->share.symbol == "BBB") t->status = "Cancelled";
      ibU.fillsFrom = ibU.fillList.size();  // Friday: IBKR lists none of it
      Momentum mo(ibU, "US", "2027-01-08", pU);
      mo.run("cover");
      for (auto& t : ibU.trades)
        if (t->order.ref == refU + "-x" && t->status != "Cancelled") ibU.fill(t.get(), t->order.qty, t->share.symbol == "SPY" ? 610 : 110);
      const std::string s = mo.run("after");
      bool said = false, timed = false;
      for (const auto& l : mo.lines())
        said = said || l == "BBB: 200 sold without a fill the bridge kept (IBKR lists a day's fills that day only): NOT IN THE RESULT",
        timed = timed || (l.rfind("SPY: sold 16 at 610", 0) == 0 && l.find("(its sale)") != std::string::npos);
      expect(said && timed && s.find("2 of 3 sold") != std::string::npos && s.find("1 NOT IN THE RESULT") != std::string::npos,
             "a sale no step saw said in the week's result, each kept sale said with its order: " + s);
    }
  }
  {  // the learnt stop measured from the price paid too (it is learnt from the price now): a pick already further under the
     // price paid than its learnt stop distance sold at market; one less far has its stop raised to that distance
    test::FakeBroker ibP;
    ibP.quoteOf = ib.quoteOf;
    const auto pP = dir / "mP.json";
    const std::string refP = "ofm-USM-2027-01-04";
    Momentum(ibP, "US", "2027-01-04", pP).run("enter", ranking("2026-12-31"), {}, true);
    for (auto& t : ibP.trades) ibP.fill(t.get(), t->order.qty, ibP.quoteOf[t->share.symbol]["last"]);
    for (auto& f : ibP.fillList) f.commission = 1;
    Momentum(ibP, "US", "2027-01-04", pP).run("fills");
    // paid: AAA 100, BBB 50, SPY 600; AAA now 90 with a stop learnt 2.2% under it (97.78 from 100: past it), BBB now 49
    // with a stop 6.1% under it (46.94 from 50), SPY's stop under the price now nearer than from the price paid
    const ojson lv = {{"AAA", {{"take", 120}, {"stop", 88}, {"close", 90}}}, {"BBB", {{"take", 60}, {"stop", 46}, {"close", 49}}}, {"SPY", {{"take", 640}, {"stop", 590}, {"close", 610}}}};
    Momentum mo(ibP, "US", "2027-01-05", pP);
    const std::string s = mo.run("guard", lv);
    std::map<std::string, std::string> got;
    for (const auto* t : ibP.where([](const test::FakeBroker::T& t) { return t.order.action == "SELL" && t.status != "Cancelled"; }))
      got[t->share.symbol] += t->order.type + " " + g(t->order.type == "STP" ? t->order.aux : t->order.limit) + " " + t->order.ref.substr(refP.size()) + ";";
    expect(got["AAA"] == "MKT 0 -x;" && got["BBB"] == "STP 46.5 -xL;LMT 60 -xT;" && got["SPY"] == "STP 590 -xL;LMT 640 -xT;" &&
               s.find("1 sold past its stop from the price paid") != std::string::npos,
           "AAA, 10% under the price paid with its stop learnt 2.2% under the price now, sold at market; BBB's stop at 6.1% under the price paid (46.94), not "
           "8% (rounded down to its tick: 46.5); SPY's learnt stop kept, above that distance from the price paid (" + s + ")");
    Momentum(ibP, "US", "2027-01-05", pP).run("guard", lv);
    expect(ibP.where([](const test::FakeBroker::T& t) { return t.share.symbol == "AAA" && t.order.action == "SELL" && t.status != "Cancelled"; }).size() == 1,
           "the next check: AAA's sale at market still working, nothing more placed for it");
    // a take-profit learnt under the price paid (28 Dec: MANH, 20 minutes after its buy) kept over that price and its costs
    Momentum(ibP, "US", "2027-01-05", pP).run("guard", {{"BBB", {{"take", 49.5}, {"stop", 46}, {"close", 49}}}});
    const auto take = ibP.where([](const test::FakeBroker::T& t) { return t.share.symbol == "BBB" && t.order.type == "LMT" && t.status != "Cancelled"; });
    expect(take.size() == 1 && take[0]->order.limit == 50.5,
           "BBB's take-profit learnt at 49.5, under the 50 paid: at the first tick over 50 and its commissions, 50.5 (" + g(take.empty() ? 0 : take[0]->order.limit) + ")");
    // an order IBKR will not let this connection change (22 Dec: every run connects anew, and the connection could change
    // only what it had placed itself; no stop moved all day): said, never counted as moved
    ibP.modifyRefused = true;
    Momentum mr(ibP, "US", "2027-01-05", pP);
    const std::string r = mr.run("guard", {{"BBB", {{"take", 61}, {"stop", 48}, {"close", 49}}}, {"SPY", {{"take", 640}, {"stop", 590}, {"close", 610}}}});
    bool said = false;
    for (const auto& l : mr.lines()) said = said || l == "BBB: its stop 46.5 -> 48.5 NOT moved: IBKR's order not changeable from this connection";
    expect(said && r.find("0 levels moved, 2 NOT moved") != std::string::npos && mr.state()["picks"]["BBB"]["stop"] == 46.5,
           "a refused change said and counted as NOT moved, the stop kept as IBKR holds it (" + r + ")");
    ibP.modifyRefused = false;
  }
  {  // no fresh ranking, buys off, the multi-day book's shares
    test::FakeBroker ib3;
    ib3.quoteOf = ib.quoteOf;
    const auto p3 = dir / "m3.json";
    expect(Momentum(ib3, "US", mon, p3).run("enter", ranking("2026-12-10"), {}, true).find("no fresh ranking") != std::string::npos && ib3.trades.empty(), "an old ranking: nothing bought");
    expect(Momentum(ib3, "US", mon, p3).run("enter", ranking("2026-12-18"), {}, false).find("no new buys") != std::string::npos && ib3.trades.empty(), "buys off: nothing bought");
    Momentum(ib3, "US", mon, p3).run("enter", ranking("2026-12-18"), {"AAA", "BBB"}, true);
    std::set<std::string> got;
    for (const auto& t : ib3.trades) got.insert(t->share.symbol);
    expect(got == std::set<std::string>{"DDD", "EEE", "SPY"}, "the multi-day book's shares never bought here");
  }
  {  // the schedule
    auto s = walk(mon, worldOf(mon));
    const auto first = [&](const std::string& k) { return s[k].empty() ? std::string("-") : s[k].front(); };
    expect(first("mom-enter") == "10:00" && s["mom-enter"].size() == 1 && first("mom-fills") == "10:35" && s["mom-fills"].back() >= "19:45" && s["mom-fills"].back() <= "20:00",
           "Monday: bought at 10:00, once; the fills kept from 10:35 every 15 minutes, past the close to 20:00 (" + std::to_string(s["mom-fills"].size()) + ")");
    expect(s["mom-cover"].empty() && s["mom-close"].empty() && s["mom-after"].empty() && first("late-enter") == "15:30", "Monday: no sale; the last half-hour as usual");
    s = walk("2026-12-23", worldOf("2026-12-23"));
    expect(s["mom-enter"].empty() && s["mom-cover"].empty() && s["mom-after"].empty() && s["mom-guard"].empty() && s["mom-fills"].empty(), "Wednesday, nothing held: nothing");
    s = walk("2026-12-23", worldOf("2026-12-23", false, true));
    expect(first("mom-guard") == "09:37" && s["mom-guard"].back() >= "15:54" && s["mom-guard"].back() <= "15:59" && s["mom-guard"].size() >= 70,
           "Wednesday, the picks held: their take-profits and stops kept every 5 minutes from 09:37 to the minute before the close (" +
               std::to_string(s["mom-guard"].size()) + ")");
    expect(first("mom-fills") == "16:05" && s["mom-fills"].back() >= "19:50" && s["mom-fills"].back() <= "20:00",
           "Wednesday, the picks held: the day's sales kept after the close, from 16:05 every 15 minutes to 20:00 (a stop that fills after the last check)");
    s = walk(thu, worldOf(thu, false, true));
    expect(s["mom-fills"].empty(), "Thursday, the week's last session: its sales kept by the result step, not after it");
    expect(!s["mom-guard"].empty() && s["mom-guard"].back() <= "12:30" && first("mom-cover") == "12:31",
           "Thursday, the week's last session: kept to 12:30, then cancelled for the closing sale from 12:31");
    s = walk(thu, worldOf(thu));
    expect(first("mom-cover") == "12:31" && s["mom-cover"].back() <= "12:48" && first("mom-close") == "12:52" && first("mom-after") == "13:05",
           "Thursday 24 Dec (13:00 close, the week's last session): the closing-auction sales 12:31 to 12:48, at market 12:52, the result 13:05");
    expect(s["late-enter"].empty() && s["late-cover"].empty() && s["late-after"].empty(), "an early-closing day: no last half-hour");
    s = walk("2026-12-25", worldOf("2026-12-25", true));
    int any = 0;
    for (const auto& [k, v] : s) any += int(v.size());
    expect(any == 0, "Christmas Day (closed): no step at all, a leftover kept for the next session");
    s = walk("2026-12-28", worldOf("2026-12-28", true));
    expect(first("mom-left") == "09:31" && first("mom-enter") == "10:00", "Monday 28 Dec: the leftover sold from 09:31, the week bought at 10:00");
    s = walk("2027-01-22", worldOf("2027-01-22"));
    expect(first("mom-cover") == "15:31" && s["mom-cover"].back() <= "15:48" && first("mom-close") == "15:52" && first("mom-after") == "16:05",
           "a Friday: the closing-auction sales 15:31 to 15:48, at market 15:52, the result 16:05");
    sch::World off = worldOf(mon);
    off.momentum = false;
    s = walk(mon, off);
    expect(s["mom-enter"].empty() && s["mom-fills"].empty(), "a market without weekly momentum: no mom step");
  }
  std::filesystem::remove_all(dir);
  std::cout << (bad ? "momentum: FAILED " + std::to_string(bad) : std::string("momentum: the week's buys, closing-auction sales, result, leftovers and calendar; OK")) << "\n";
  return bad ? 1 : 0;
}
