// The night trades (bridge/night.hpp) against the stand-in IBKR: bought before the close as far as the market's money goes,
// sold in the next opening auction, at market when the auction missed them; nothing bought on the week's last session, twice,
// without money, when its own test loses or IBKR would not take the auction's sale or has missed the last two; as CFDs on
// London's shares; and their steps on each market's own times.
#include <unistd.h>

#include <filesystem>
#include <format>
#include <iostream>
#include <string>

#include "bridge/fake_broker.hpp"
#include "bridge/night.hpp"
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

struct Market : test::FakeBroker {  // an order at market fills at the price now, one for the auction waits for it
  int place(const Share& s, const NewOrder& o) override {
    const int id = FakeBroker::place(s, o);
    if (T* t = trades.back().get(); o.type == "MKT" && o.tif != "OPG" && t->status == "Submitted") fill(t, o.qty, priceOf.at(s.symbol));
    return id;
  }
  void auction(double price) {  // the opening auction: every order waiting for it filled
    for (auto& t : trades)
      if (t->order.tif == "OPG" && t->status == "Submitted") fill(t.get(), t->order.qty, price);
  }
  std::vector<Ord> waiting() {
    std::vector<Ord> r;
    for (const auto& o : openOrders())
      if (o.tif == "OPG") r.push_back(o);
    return r;
  }
};

static std::string walk(const std::string& day, const std::string& since, const std::string& market = "APAC") {
  sch::World w;
  w.night = true, w.nightSince = since, w.session = cal::session(market, day), w.closesAt = cal::earlyClose(market, day);
  const auto* z = sch::zoneOf(market);
  const auto start = z->to_sys(local_days{parseDay(day).time_since_epoch()}, choose::earliest);
  std::string times;
  for (auto t = floor<seconds>(start); t < start + hours(24); t += seconds(30)) {
    w.now = t;
    for (const auto& s : sch::due(market, w)) {
      if (!s.starts_with("night-")) continue;
      times += s.substr(6) + std::format(" {:%H:%M} ", zoned_time(z, floor<minutes>(t)).get_local_time());
      w.done.insert(s);
      if (s == "night-open") w.nightSince = "";
      if (s == "night-buy") w.nightSince = day;
    }
  }
  return times;
}

int main() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("ofm-night-" + std::to_string(::getpid()));
  fs::create_directories(dir);
  const fs::path file = dir / "night-APAC.json";
  const auto step = [&](Market& b, const std::string& day, const std::string& action, const ojson& book = ojson::object(), double money = 0, const std::set<std::string>& others = {}) {
    nights::Nights n(b, "APAC", day, file);
    return n.run(action, book, money, others);
  };
  const auto kept = [&] { return ojson::parse(std::ifstream(file)); };
  const auto sydney = [&](const std::string& day, int h, int m) { bridge::clock() = [=] { return floor<seconds>(sch::zoneOf("APAC")->to_sys(local_days{parseDay(day).time_since_epoch()} + hours(h) + minutes(m))); }; };
  const auto pick = [](const char* t) { return ojson{{"ticker", t}, {"promise", 0.004}, {"cost", 0.003}, {"why", "often up at night"}}; };
  const ojson book = {{"asOf", "2026-11-30"}, {"order", 4500.0}, {"slots", 2}, {"probe", "ASX:BHP"}, {"test", {{"pays", true}}}, {"picks", {pick("ASX:BBB"), pick("ASX:CCC"), pick("ASX:DDD")}}};
  ojson empty = book;
  empty["picks"] = ojson::array();

  // Tuesday 1 December 2026: asked first, then bought
  Market b;
  b.priceOf = {{"BBB", 120}, {"CCC", 80}, {"DDD", 100}, {"BHP", 45}};
  sydney("2026-12-01", 15, 50);
  auto r = step(b, "2026-12-01", "plan", empty);
  expect(r.first && b.trades.empty() && b.askedOf.size() == 1 && b.askedOf[0].tif == "OPG" && kept()["auction"]["taken"] == true, "nothing picked: asked on the exchange's busiest share, nothing placed: " + r.second);
  r = step(b, "2026-12-01", "buy", empty, 20000);
  expect(r.first && b.trades.empty(), "nothing picked, nothing bought: " + r.second);
  ojson losing = book;
  losing["test"]["pays"] = false;
  r = step(b, "2026-12-01", "buy", losing, 20000);
  expect(r.first && b.trades.empty(), "its own test loses: nothing bought: " + r.second);
  r = step(b, "2026-12-01", "buy", book, 0);
  expect(r.first && b.trades.empty(), "no money, nothing bought: " + r.second);
  b.wouldSay["MKT"] = {"dead", {"387: Unsupported order type for this exchange"}};
  r = step(b, "2026-12-01", "buy", book, 20000);
  expect(!r.first && b.trades.empty(), "the auction's sale not taken by IBKR: nothing bought: " + r.second);
  b.wouldSay["MKT"] = {"taken", {}, 10, "GBP"};
  r = step(b, "2026-12-01", "buy", book, 20000);
  expect(!r.first && b.trades.empty(), "IBKR's fee over what the test counts: nothing bought: " + r.second);
  b.wouldSay["MKT"] = {"taken", {}, 5, "GBP"};
  r = step(b, "2026-12-01", "buy", book, 20000);
  expect(r.first && b.trades.size() == 2 && b.trades[0]->share.symbol == "BBB" && b.trades[0]->order.qty == 37 && b.trades[1]->order.qty == 56 && kept()["held"]["BBB"]["entry"] == 120.0,
         "the two best bought, an order's worth each: " + r.second);
  r = step(b, "2026-12-01", "buy", book, 20000);
  expect(b.trades.size() == 2, "asked again the same day: nothing bought twice: " + r.second);
  r = step(b, "2026-12-01", "open");
  expect(r.first && b.trades.size() == 2, "the day they are bought nothing is sold");
  r = step(b, "2026-12-01", "sell");
  expect(r.first && b.waiting().size() == 2 && b.waiting()[0].qty == 37 && b.waiting()[0].ref == "ofm-APACN-2026-12-01-o", "after the close, each one's sale in the opening auction: " + r.second);
  const ojson shown = nights::Nights::desk(kept(), "APAC");
  expect(shown.size() == 2 && shown["BBB"]["exit"] == "sold in the opening auction of 2026-12-02", "the desk shows them with their sale");

  // the morning after
  sydney("2026-12-02", 9, 0);
  r = step(b, "2026-12-02", "sell");
  expect(r.first && b.waiting().size() == 2, "before the open: both sales still waiting, none placed twice: " + r.second);
  sydney("2026-12-02", 10, 5);
  r = step(b, "2026-12-02", "open");
  expect(!r.first && r.second.starts_with("waiting") && b.trades.size() == 4, "five minutes after the open, not filled: waited for: " + r.second);
  b.fillsFrom = b.fillList.size();
  b.auction(121);
  r = step(b, "2026-12-02", "open");
  expect(r.first && kept()["held"].empty() && kept()["trades"].size() == 2 && kept()["trades"][0]["out"] == 121.0 && kept()["trades"][0]["by"] == "auction" && kept()["missed"] == 0, "sold in the auction: " + r.second);

  // the auction misses a sale, twice: sold at market, and then nothing more is bought
  for (const auto& [day, next] : {std::pair{"2026-12-02", "2026-12-03"}, {"2026-12-07", "2026-12-08"}}) {
    sydney(day, 15, 50);
    step(b, day, "buy", book, 4500);
    step(b, day, "sell");
    sydney(next, 10, 35);
    b.fillsFrom = b.fillList.size();
    r = step(b, next, "open");
    expect(r.first && b.waiting().empty() && b.positions().empty() && kept()["held"].empty() && kept()["trades"].back()["by"] == "missed", std::string("missed by the auction: its order cancelled, sold at market once: ") + r.second);
  }
  // a buy still working when the step is tried again: not sent twice
  {
    test::FakeBroker w;  // fills nothing by itself
    const fs::path own = dir / "working.json";
    sydney("2026-12-08", 15, 50);
    nights::Nights(w, "APAC", "2026-12-08", own).run("buy", book, 20000);
    const std::size_t sent = w.trades.size();
    r = nights::Nights(w, "APAC", "2026-12-08", own).run("buy", book, 20000);
    expect(sent == 2 && w.trades.size() == 2, "a buy still working is not sent again: " + r.second);
  }
  const std::size_t before = b.trades.size();
  sydney("2026-12-08", 15, 50);
  r = step(b, "2026-12-08", "buy", book, 20000);
  expect(r.first && b.trades.size() == before && kept()["missed"] == 2, "two missed in a row: nothing more bought: " + r.second);

  // the week's last session, money for one, a share already held, and a sale asked for now
  fs::remove(file);
  Market c;
  c.priceOf = b.priceOf;
  sydney("2026-12-04", 15, 50);
  r = step(c, "2026-12-04", "buy", book, 20000);
  expect(r.first && c.trades.empty(), "the week's last session: " + r.second);
  sydney("2026-12-07", 15, 50);
  c.place(c.qualify({0, "BBB", "ASX", "", "AUD"}), NewOrder::of("BUY", "MKT", 10, 0, 0, "ofm-APACH-2026-12-07", "DAY"));
  r = step(c, "2026-12-07", "buy", book, 6000, {"CCC"});
  expect(c.trades.size() == 2 && c.trades[1]->share.symbol == "DDD" && kept()["held"].size() == 1, "a share another book holds and one it plans left alone, and only what the money is enough for: " + r.second);
  step(c, "2026-12-07", "sell");
  r = step(c, "2026-12-07", "now");
  expect(r.first && c.waiting().empty() && c.positions().size() == 1 && c.positions()[0].share.symbol == "BBB" && kept()["held"].empty(), "sold now, its auction's sale gone first, the other book's share kept: " + r.second);

  {  // London's, as CFDs: sized on the share's price in pence, what another book holds there taken off the money
    Market u;
    u.magnifier = 100, u.priceOf = {{"AAA", 250}, {"XXX", 100}}, u.quoteOf["AAA"] = {{"last", 250}};
    bridge::clock() = [] { return floor<seconds>(sch::zoneOf("UK")->to_sys(local_days{parseDay("2026-12-01").time_since_epoch()} + 16h + 20min)); };
    const Share other = u.qualify({0, "XXX", "LSE", "", "GBP"});
    u.place(other, NewOrder::of("BUY", "MKT", 1000, 0, 0, "ofm-UKH-2026-12-01", "DAY"));
    ojson uk = book;
    uk["cfd"] = true, uk["order"] = 2000.0, uk["slots"] = 1, uk["probe"] = "AAA", uk["picks"] = {pick("AAA")};
    const fs::path own = dir / "night-UK.json";
    const auto london = [&](const std::string& action) { return nights::Nights(u, "UK", "2026-12-01", own).run(action, uk, 2500); };
    r = london("buy");
    const auto& t = *u.trades.back();
    expect(r.first && u.trades.size() == 2 && t.share.secType == "CFD" && t.order.qty == 600 && t.order.ref == "ofm-UKN-2026-12-01", "1,500 of London's money left: 600 CFDs at 250p: " + r.second);
    r = london("sell");
    expect(r.first && u.waiting().size() == 1 && u.waiting()[0].share.secType == "CFD" && u.waiting()[0].qty == 600, "and the CFDs' sale for the opening auction: " + r.second);
  }

  // the steps on each market's own times
  const std::string tuesday = walk("2026-12-01", "");
  expect(tuesday == "plan 10:30 buy 15:50 sell 16:25 ", "a day that starts with nothing: " + tuesday);
  const std::string wednesday = walk("2026-12-02", "2026-12-01");
  expect(wednesday == "check 07:00 open 10:02 plan 10:30 buy 15:50 sell 16:25 ", "a day that starts holding: " + wednesday);
  for (const auto& [m, want] : {std::pair{"UK", "check 05:00 open 08:02 plan 08:30 buy 16:20 sell 16:55 "}, {"EU", "check 06:00 open 09:02 plan 09:30 buy 17:20 sell 17:55 "}, {"US", "check 06:30 open 09:32 plan 10:00 buy 15:50 sell 16:25 "}}) {
    const std::string day = walk("2026-12-02", "2026-12-01", m);
    expect(day == want, std::string(m) + "'s day that starts holding: " + day);
  }
  const std::string half = walk("2026-12-24", "2026-12-23");
  expect(half.find("buy") == std::string::npos && half.find("open 10:02") != std::string::npos, "an early-closing day: sold, nothing bought: " + half);
  expect(walk("2026-12-25", "2026-12-24").empty(), "a holiday: nothing");

  fs::remove_all(dir);
  std::cout << (bad ? "FAILED\n" : "the night trades: OK\n");
  return bad != 0;
}
