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
      if (s != "mom-cover" && s != "mom-fills" && s != "late-cover") w.done.insert(s);
    }
  }
  return starts;
}
static sch::World worldOf(const std::string& day, bool momLeft = false) {
  sch::World w;
  w.momentum = true, w.late = true, w.momLeft = momLeft;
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
    expect(cal::covered("US", "2028-12-29") && !cal::covered("US", "2029-01-02") && !cal::covered("UK", "2026-12-24") && cal::session("UK", "2026-12-25"),
           "the list covers the US to 2028; other markets: every weekday");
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
  {  // midweek: the day orders' close and the multi-day book's references never touch its positions
    (void)steps::close(ib, "US", "2026-12-22");
    expect(ib.where([&](const test::FakeBroker::T& t) { return t.order.action == "SELL"; }).empty(), "midweek: nothing sold (no stop, no other step's sale)");
    expect(Momentum(ib, "US", "2026-12-23", statePath).entered(), "the week's picks kept through the week");
  }
  {  // Thursday 24 Dec, the week's last session (13:00 close): the closing-auction sales
    Momentum mo(ib, "US", thu, statePath);
    const std::string s = mo.run("cover");
    std::map<std::string, std::string> act;
    for (const auto* t : exits()) act[t->share.symbol] += t->order.action + " " + std::to_string(int(t->order.qty)) + " " + t->order.type + ";";
    expect(exits().size() == 3 && act["AAA"] == "SELL 100 MOC;" && act["BBB"] == "SELL 200 MOC;" && act["DDD"] == "SELL 50 MOC;" && exits()[0]->share.exchange == "LSE",
           "the week's last session: a closing-auction sale for what each holds, on its primary exchange (" + s + ")");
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
    Momentum later(ib2, "US", "2027-01-11", p2);
    expect(later.hasLeft() && later.state()["left"].size() == 3 && !later.entered(), "the next week: an unsettled week's shares noted as left, to be sold");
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
    expect(s["mom-enter"].empty() && s["mom-cover"].empty() && s["mom-after"].empty(), "Wednesday: nothing");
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
