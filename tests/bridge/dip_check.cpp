// The index trade (bridge/dip.hpp) against the stand-in IBKR: the rule's trades on past sessions and its learning, which
// never sees the years it is tested on; one CFD bought on a weak close with its stop at once; the stop only ever up; sold
// after the recovery, by the stop, or on the week's last session; a refused sale, a lost state, an unknown CFD and a
// missing bar; and its steps on New York's times (holidays, early closes, Xetra closed).
#include <filesystem>
#include <format>
#include <iostream>
#include <string>

#include "bridge/dip.hpp"
#include "bridge/fake_broker.hpp"
#include "bridge/schedule.hpp"

using namespace bridge;
using namespace std::chrono;
namespace sch = bridge::schedule;
namespace cal = bridge::calendar;

static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}

struct Market : test::FakeBroker {  // an order at market fills at the price now
  std::map<std::string, std::string> account;
  std::map<std::string, std::string> accountValues() const override { return account; }
  int place(const Share& s, const NewOrder& o) override {
    const int id = FakeBroker::place(s, o);
    if (T* t = trades.back().get(); o.type == "MKT" && t->status == "Submitted") fill(t, o.qty, priceOf.at(s.symbol));
    return id;
  }
  std::vector<Ord> live(const std::string& type) {
    std::vector<Ord> r;
    for (const auto& o : openOrders())
      if (o.type == type) r.push_back(o);
    return r;
  }
};

// Weekdays up to `last`: quiet ones that close mid-range, every eighth a fall that closes at its low, recovered the next.
static std::vector<Bar> history(const std::string& last, int n, int fallsAgo) {
  std::vector<std::string> dates;
  for (auto d = parseDay(last); int(dates.size()) < n; d -= days(1))
    if (weekday{d}.iso_encoding() < 6) dates.insert(dates.begin(), std::format("{:%Y%m%d}", d));
  std::vector<Bar> bars;
  double c = 100;
  for (int i = 0; i < n; ++i) {
    const int k = ((n - 1 - i - fallsAgo) % 8 + 8) % 8;
    Bar b{dates[std::size_t(i)], c, c * 1.005, c * 0.995, c};
    if (k == 0) b = {b.time, c, c * 1.002, c * 0.985, c * 0.9855};
    if (k == 7) b = {b.time, c * 1.0065, c * 1.0215, c * 1.0055, c * 1.0195};
    bars.push_back(b), c = b.close;
  }
  return bars;
}

static std::vector<std::string> walk(const std::string& day, bool held, std::string& times) {
  sch::World w;
  w.dip = cal::session("US", day), w.dipHeld = held, w.dipLast = cal::weekLast("US", day) == day, w.dipCloses = cal::earlyClose("US", day);
  w.session = cal::session("INDEX", day);
  const auto* z = sch::zoneOf("US");
  const auto start = z->to_sys(local_days{parseDay(day).time_since_epoch()}, choose::earliest);
  std::vector<std::string> steps;
  times.clear();
  for (auto t = floor<seconds>(start); t < start + hours(24); t += seconds(30)) {
    w.now = t;
    for (const auto& s : sch::due("INDEX", w)) {
      if (!s.starts_with("dip-")) continue;
      steps.push_back(s);
      if (s != "dip-guard" || w.attempts[s].count == 0) times += s.substr(4) + std::format(" {:%H:%M} ", zoned_time(z, floor<minutes>(t)).get_local_time());
      auto& a = w.attempts[s];
      a.count++, a.last = t;
      if (s == "dip-close") w.done.insert(s);
    }
  }
  return steps;
}

int main() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("ofm-dip-" + std::to_string(::getpid()));
  fs::create_directories(dir);
  const auto trade = [&](Market& b, const std::string& day, const std::string& action, bool buys = true, const char* file = "dip.json") {
    dip::Dip d(b, day, dir / file);
    return d.run(action, buys);
  };
  const auto kept = [&](const char* file = "dip.json") { return ojson::parse(std::ifstream(dir / file)); };

  // the rule
  {
    std::vector<dip::Day> d;
    for (const Bar& b : history("2026-12-01", 900, 3)) d.push_back({b.time.substr(0, 4) + "-" + b.time.substr(4, 2) + "-" + b.time.substr(6), b.open, b.high, b.low, b.close});
    const auto t = dip::trades(d, {0.1, 5});
    bool fridays = false, won = true;
    for (const auto& x : t) fridays = fridays || weekday{dip::dayOf(x.bought)} == Friday, won = won && x.made > 0.018 && x.made < 0.02;
    expect(t.size() > 70 && t.size() < 113 && !fridays && won, "a weak close bought and sold the next day's recovery, never over a weekend (" + std::to_string(t.size()) + " trades)");
    auto crash = d;
    const std::size_t i = crash.size() - 3;  // the day after the last fall: down 20% inside the day
    crash[i].high = crash[i - 1].close, crash[i].open = crash[i - 1].close * 0.99, crash[i].low = crash[i].close = crash[i - 1].close * 0.8;
    const auto c = dip::trades(crash, {0.1, 3});
    expect(c.back().sold == crash[i].date && c.back().made < -0.02 && c.back().made > -0.05, "a crash after the buy ends at the stop, not at the day's low (" + g(100 * c.back().made) + "%)");
    const dip::Learnt a = dip::learn(d);
    auto future = d;
    for (auto& x : future)
      if (x.date > "2026-01-01") x.open = x.high = x.low = x.close = 50;
    const dip::Learnt b = dip::learn(future);
    std::size_t same = 0, before = 0;
    for (std::size_t q = 0; q < a.test.size() && a.test[q].bought < "2025-12-25"; ++q) ++before, same += q < b.test.size() && a.test[q].made == b.test[q].made;
    expect(a.rule.weak == 0.1 && before > 20 && same == before && a.test.front().bought >= "2024", "learnt on the years before only: the test of a year never changes with a later one");
  }

  // the trade: Tuesday 1 December 2026, a weak close
  const double entry = 25000;
  Market b;
  b.priceOf["IBUST100"] = entry;
  b.daily = history("2026-12-01", 900, 0);
  b.daily.pop_back();
  auto r = trade(b, "2026-12-01", "close");
  expect(!r.first && b.trades.empty(), "today's bar not in: tried again, nothing bought: " + r.second);
  b.daily = history("2026-12-01", 900, 0);
  r = trade(b, "2026-12-01", "plan");
  expect(r.first && r.second.find("to 2026-11-30 and today's so far") != std::string::npos && kept()["day"]["date"] == "2026-11-30" && kept()["test"]["won"] == kept()["test"]["bought"],
         "the plan before the close, today's bar left out: " + r.second);
  const ojson last = kept()["test"]["last"];
  expect(!last.empty() && last.size() <= 20 && last.size() <= kept()["test"]["bought"] && last.back()["ticker"] == "QQQ" && last.front()["bought"] <= last.back()["bought"] && last.back()["bought"] < last.back()["sold"],
         "its test's latest trades kept for the page");
  expect(b.trades.empty() && b.askedOf.size() == 2 && b.askedOf[0].type == "MKT" && b.askedOf[1].type == "STP" && b.askedOf[1].aux == std::floor(b.askedOf[1].aux) && b.askedOf[1].aux > entry * 0.9 &&
             r.second.find("IBKR would take its buy and its stop") != std::string::npos,
         "and whether the buy and its stop would be taken, nothing placed: a stop at " + g(b.askedOf[1].aux));
  for (const auto& [value, lots] : {std::pair{"50000", 1}, {"30000", 1}, {"100000", 2}, {"200000", 4}}) {
    b.account = {{"NetLiquidation:EUR", value}, {"$LEDGER-ExchangeRate:GBP", "0.8"}}, b.askedOf.clear(), b.quoteOf["IBUST100"] = {{"last", 26500}};
    trade(b, "2026-12-01", "plan");
    expect(b.askedOf.size() == 2 && b.askedOf[0].qty == lots && b.askedOf[1].qty == lots, std::string("an account of EUR ") + value + ": " + std::to_string(lots) + " at 21,200 each, the stop for as many");
  }
  b.account.clear(), b.askedOf.clear(), b.quoteOf.clear();
  // what IBKR would charge, beside what the rule counts: the rule learnt with it when it is more
  expect(r.second.find("IBKR did not say what it would charge") != std::string::npos && !kept().contains("costs"), "no fee from IBKR: said, the rule's own costs kept");
  const double counted = kept()["test"]["after"].get<double>();
  b.wouldSay["MKT"] = {"taken", {}, 12.5, "USD"};
  r = trade(b, "2026-12-01", "plan");
  expect(r.first && r.second.find("a round trip costs 0.12%, 0.12% counted") != std::string::npos && std::abs(kept()["costs"].get<double>() - 0.0012) < 1e-9, "IBKR's fee twice over the price, and the spread: " + r.second);
  r = trade(b, "2026-12-01", "plan");
  expect(std::abs(counted - kept()["test"]["after"].get<double>() - 0.0008) < 1e-4, "and the rule learnt again at what IBKR charges, not at the 0.04% it counts");
  b.wouldSay["MKT"] = {"taken", {}, 1, "USD"};
  trade(b, "2026-12-01", "plan");
  r = trade(b, "2026-12-01", "plan");
  expect(std::abs(kept()["test"]["after"].get<double>() - counted) < 1e-12, "a cheaper fee: the 0.04% counted all the same");
  b.wouldSay["MKT"] = {"taken", {}, 9, "GBP"};
  expect(trade(b, "2026-12-01", "plan").second.find("IBKR would charge 9 GBP an order") != std::string::npos, "a fee in another currency: said, not counted");
  b.wouldSay["MKT"] = {"dead", {"the account's risk limits: what it costs in GBP is not known (no price or no exchange rate from IBKR): not bought"}};
  r = trade(b, "2026-12-01", "plan");
  expect(!r.first && b.trades.empty() && r.second.find("would not be taken now") != std::string::npos && kept()["weak"] == 0.1, "a buy that would be refused: said hours before the close, tried again: " + r.second);
  b.wouldSay["MKT"] = {"dead", {"the account's risk limits: no new buys: the account lost 1% since the day's start"}};
  expect(trade(b, "2026-12-01", "plan").first, "the account's own stop of new buys: said, no fault");
  b.wouldSay = {{"STP", {"dead", {"110: The price does not conform"}}}};
  r = trade(b, "2026-12-01", "plan");
  expect(!r.first && r.second.find("its stop would not be taken") != std::string::npos, "a stop that would be refused: said: " + r.second);
  b.wouldSay = {{"MKT", {"unknown", {}}}};
  r = trade(b, "2026-12-01", "plan");
  expect(r.first && r.second.find("IBKR did not say") != std::string::npos && b.trades.empty(), "no answer: said, no fault: " + r.second);
  b.wouldSay.clear();
  r = trade(b, "2026-12-01", "close", false);
  expect(r.first && b.trades.empty() && r.second.find("buys are off") != std::string::npos, "the market's buys off: nothing bought");
  b.refused = {"IBUST100"};
  r = trade(b, "2026-12-01", "close");
  expect(!r.first && b.trades.empty() && r.second.find("NOT BOUGHT") != std::string::npos, "a CFD IBKR does not give the account: said, tried again");
  b.refused.clear();
  r = trade(b, "2026-12-01", "close");
  const auto stop = b.live("STP");
  expect(r.first && b.positions().size() == 1 && b.positions()[0].qty == 1 && b.positions()[0].share.secType == "CFD" && stop.size() == 1 && stop[0].aux < entry && stop[0].aux > entry * 0.9 && stop[0].aux == std::floor(stop[0].aux) &&
             stop[0].tif == "GTC" && b.trades[0]->order.outside && b.trades[1]->order.outside,
         "one CFD bought on the weak close, its stop at IBKR at once, day and night: " + r.second);
  trade(b, "2026-12-01", "close");
  expect(b.positions()[0].qty == 1 && b.live("STP").size() == 1, "asked again: no second CFD, no second stop");

  b.priceOf["IBUST100"] = entry * 1.01;
  r = trade(b, "2026-12-02", "guard");
  const double raised = b.live("STP")[0].aux;
  b.priceOf["IBUST100"] = entry * 0.995;
  trade(b, "2026-12-02", "guard");
  expect(std::fabs(raised / stop[0].aux - 1.01) < 1e-4 && b.live("STP")[0].aux == raised && b.live("STP").size() == 1, "the stop up with the price, never down: " + r.second);
  const ojson row = dip::Dip::desk(kept());
  expect(row["IBUST100"]["entry"] == entry && row["IBUST100"]["bracketStop"] == raised && row["IBUST100"]["exit"].get<std::string>().find("2026-12-04") != std::string::npos,
         "the desk's row: its buy, its stop now, and how it leaves: " + row.dump());

  fs::remove(dir / "dip.json");
  trade(b, "2026-12-02", "guard");
  expect(kept()["held"]["entry"] == entry && b.live("STP").size() == 1, "the state lost: the position known again from IBKR, its stop kept");

  b.daily = history("2026-12-02", 900, 0);  // a day later that closed weak again: held on
  r = trade(b, "2026-12-02", "close");
  expect(r.first && b.positions().size() == 1, "no recovery: held on: " + r.second);
  b.noSales = {"IBUST100"};
  b.daily = history("2026-12-03", 900, 1);
  r = trade(b, "2026-12-03", "close");
  expect(!r.first && b.positions().size() == 1 && b.live("STP").size() == 1 && r.second.find("NOT SOLD") != std::string::npos, "a sale IBKR refuses: said, its stop back at once: " + r.second);
  b.noSales.clear();
  r = trade(b, "2026-12-03", "close");
  expect(r.first && b.positions().empty() && b.live("STP").empty() && !kept().contains("held") && kept()["trades"].back()["out"] == entry * 0.995, "the recovery: sold, its stop cancelled: " + r.second);

  // the week's last session, and a stop that sells
  Market f;
  f.priceOf["IBUST100"] = entry;
  f.daily = history("2026-12-04", 900, 0);
  r = trade(f, "2026-12-04", "close", true, "f.json");
  expect(r.first && f.trades.empty(), "a weak close on the week's last session: nothing bought: " + r.second);
  f.daily = history("2026-12-03", 900, 0);
  trade(f, "2026-12-03", "close", true, "f.json");
  f.daily.clear();
  r = trade(f, "2026-12-04", "close", true, "f.json");
  expect(r.first && f.positions().empty() && f.live("STP").empty(), "sold on the week's last session whatever the day did, IBKR's bars or none: " + r.second);
  f.daily = history("2026-12-08", 900, 0);
  trade(f, "2026-12-08", "close", true, "f.json");
  for (const auto& t : f.trades)
    if (t->order.type == "STP" && t->status == "Submitted") f.fill(t.get(), 1, t->order.aux);
  r = trade(f, "2026-12-09", "guard", true, "f.json");
  expect(r.first && kept("f.json")["trades"].back()["why"] == "stop" && !kept("f.json").contains("held") && f.positions().empty(), "its stop sold it: kept with its price: " + r.second);

  // a buy that fills as it is being cancelled is held, with its stop; a sale IBKR takes and does not fill gets no stop beside it
  struct Slow : Market {
    std::string lazy;  // orders at market on this side wait
    int place(const Share& s, const NewOrder& o) override { return o.type == "MKT" && o.action == lazy ? FakeBroker::place(s, o) : Market::place(s, o); }
    void cancel(int id) override {
      for (auto& t : trades)
        if (t->id == id && t->order.action == "BUY" && t->status == "Submitted") return fill(t.get(), 1, 25000);
      FakeBroker::cancel(id);
    }
  } w;
  w.priceOf["IBUST100"] = entry, w.lazy = "BUY";
  w.daily = history("2026-12-01", 900, 0);
  r = trade(w, "2026-12-01", "close", true, "w.json");
  expect(w.positions().size() == 1 && w.live("STP").size() == 1, "a buy filled as it was being cancelled: held, with its stop: " + r.second);
  w.lazy = "SELL", w.daily.clear();
  r = trade(w, "2026-12-04", "close", true, "w.json");
  const auto g4 = trade(w, "2026-12-04", "guard", true, "w.json");
  expect(!g4.first && g4.second.find("NOT SOLD yet") != std::string::npos && w.live("STP").empty() && w.live("MKT").size() == 1, "its sale waiting: said, no stop beside it: " + g4.second);

  // its steps, New York's times
  std::string times;
  auto s = walk("2026-12-08", true, times);
  expect(times == "guard 04:00 plan 04:00 plan 07:00 plan 10:00 plan 13:00 close 16:18 " || times == "guard 04:00 plan 04:00 plan 07:00 plan 10:00 plan 13:00 close 16:18", "a Tuesday, a position held: " + times);
  expect(std::count(s.begin(), s.end(), "dip-guard") > 140, "its stop checked every 5 minutes (" + std::to_string(std::count(s.begin(), s.end(), "dip-guard")) + " times)");
  walk("2026-12-31", false, times);
  expect(times.find("close 15:55") != std::string::npos && !cal::session("INDEX", "2026-12-31"), "Thursday 31 December, the week's last session, Xetra closed: " + times);
  walk("2026-11-27", true, times);
  expect(times.find("close 12:55") != std::string::npos, "the Friday after Thanksgiving, the last session, closing at 13:00: " + times);
  s = walk("2026-12-25", true, times);
  expect(s.empty(), "Christmas: nothing");

  fs::remove_all(dir);
  std::cout << (bad ? "FAILED" : "the index trade: every check OK") << "\n";
  return bad != 0;
}
