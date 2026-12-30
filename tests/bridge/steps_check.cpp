// The day's other steps (bridge::steps) on the stand-in IBKR: the leftovers, close and
// report cases (the state mirror, the charts and IBKR's reader have their own checks).
#include <cstdlib>
#include <iostream>

#include "bridge/chance.hpp"
#include "bridge/steps.hpp"
#include "fake_broker.hpp"

using bridge::NewOrder;
using bridge::ojson;
using bridge::test::FakeBroker;
using T = FakeBroker::T;

static const std::string TODAY = "2026-11-23";

static void check(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAILED: " << why << "\n";
    std::exit(1);
  }
}
static bool contains(const std::string& s, const std::string& x) { return s.find(x) != std::string::npos; }

static bridge::Share share(const std::string& sym) { return FakeBroker().qualify({0, sym, "LSE", "", "GBP"}); }

static T* buy(FakeBroker& b, const std::string& sym, double qty, const std::string& ref) {
  const int id = b.place(share(sym), NewOrder::of("BUY", "LMT", qty, bridge::test::closes().at(sym), 0, ref, "DAY"));
  for (auto& t : b.trades)
    if (t->id == id) return t.get();
  check(false, "not placed");
  return nullptr;
}

// The model's shares from an earlier day sold at the next price; the hold book's never; a share whose sale waits not sold twice.
static std::string leftovers() {
  FakeBroker b;
  b.fill(buy(b, "AAA", 10, "ofm-UK-2026-11-19"), 10, 350);
  b.fill(buy(b, "BBB", 5, "ofm-UKH-2026-11-20"), 5, 120);
  const auto c = bridge::steps::leftovers(b, "UK", "AAA,BBB", true, TODAY);
  check(c.code == 1 && c.last == "UK: 1 of the model's shares still held" && c.lines == std::vector<std::string>{"AAA: 10 shares still held"}, c.out());
  const auto s = bridge::steps::leftovers(b, "UK", "AAA,BBB", false, TODAY);
  auto sells = b.where([](const T& t) { return t.order.action == "SELL"; });
  check(s.code == 0 && sells.size() == 1 && sells[0]->share.symbol == "AAA" && sells[0]->order.qty == 10 && sells[0]->order.ref == "ofm-UK-leftover-" + TODAY &&
            s.last.rfind("UK leftovers: 1 held from earlier days: AAA", 0) == 0,
        s.out());
  const auto again = bridge::steps::leftovers(b, "UK", "AAA,BBB", false, TODAY);
  check(b.where([](const T& t) { return t.order.action == "SELL"; }).size() == 1 && contains(again.out(), "AAA: a sale is already waiting"), again.out());
  FakeBroker empty;
  const auto none = bridge::steps::leftovers(empty, "UK", "AAA", true, TODAY);
  check(none.code == 0 && none.last == "UK: none of the model's shares held", none.out());
  return s.out() + "\n" + again.out() + "\n";
}

// The close: today's orders cancelled, what they bought sold at the close (MOC), never twice.
static std::string close() {
  FakeBroker b;
  const std::string ref = "ofm-UK-" + TODAY;
  T* c = buy(b, "CCC", 20, ref);
  b.fill(c, 12, 80);  // partly filled: the rest still working
  T* d = buy(b, "DDD", 7, ref);  // never filled
  const auto r = bridge::steps::close(b, "UK", TODAY);
  auto sells = b.where([](const T& t) { return t.order.action == "SELL"; });
  check(c->status == "Cancelled" && d->status == "Cancelled", c->status + " " + d->status);
  check(r.code == 0 && sells.size() == 1 && sells[0]->share.symbol == "CCC" && sells[0]->order.qty == 12 && sells[0]->order.type == "MKT" && sells[0]->order.ref == ref + "-close",
        r.out());
  const auto again = bridge::steps::close(b, "UK", TODAY);
  check(b.where([](const T& t) { return t.order.action == "SELL"; }).size() == 1 && contains(again.out(), "CCC: its sale at the close is already placed"), again.out());
  FakeBroker empty;
  const auto nothing = bridge::steps::close(empty, "UK", TODAY);
  check(nothing.code == 0 && nothing.last == "UK close: nothing held", nothing.out());
  return r.out() + "\n" + again.out() + "\n";
}

// The fills the gateway no longer lists after midnight London: kept until the day ends in their market (Sydney's buys
// at 23:15 UTC in its summer), never into the next one, each once.
static std::string noted() {
  using namespace std::chrono;
  const auto file = std::filesystem::temp_directory_path() / "ofm-steps-check" / "fills.json";
  std::filesystem::remove_all(file.parent_path());
  const auto at = [](int day, int h, int m) { return sys_seconds{sys_days{2026y / 12 / 28} + days(day)} + hours(h) + minutes(m); };
  const auto fill = [](const char* id, const char* sym, const char* ref, const char* time) {
    bridge::Fill f;
    f.share.symbol = sym, f.side = "BOT", f.shares = 100, f.price = 1.25, f.ref = ref, f.execId = id, f.time = time, f.commission = 6;
    return f;
  };
  const auto ids = [&](const std::vector<bridge::Fill>& listed, sys_seconds now) {
    std::string s;
    for (const auto& f : bridge::withNoted(listed, file, now)) s += f.execId + " " + f.share.symbol + " " + f.time + ";";
    return s;
  };
  const auto uk = fill("1", "AAA", "ofm-UKH-2026-12-28", "15:00"), us = fill("2", "BBB", "ofm-USH-2026-12-28", "20:35"), au = fill("3", "CCC", "ofm-APACH-2026-12-29", "23:15"),
             sg = fill("4", "DDD", "ofm-APACH-2026-12-29", "01:10");
  check(ids({uk, us, au}, at(0, 23, 20)) == "1 AAA 15:00;2 BBB 20:35;3 CCC 23:15;", "before midnight: what the gateway lists, each once");
  check(ids({}, at(1, 0, 5)) == "2 BBB 20:35;3 CCC 23:15;", "after midnight London: New York's and Sydney's days go on, London's ended");
  check(ids({sg}, at(1, 5, 40)) == "3 CCC 23:15;4 DDD 01:10;", "New York's day ended; APAC's first buy beside its later one");
  check(bridge::withNoted({sg}, file, at(1, 5, 45))[0].commission == 6, "a noted fill whole");
  check(ids({}, at(1, 13, 5)).empty(), "Sydney's day ended");
  { std::ofstream(file) << "[{"; }
  check(ids({sg}, at(1, 1, 15)) == "4 DDD 01:10;" && ids({}, at(1, 1, 20)) == "4 DDD 01:10;", "a broken file: the gateway's list, noted again");
  std::filesystem::remove_all(file.parent_path());
  return "";
}

// The report: today's fills by share, the day's and the hold book's, with the return and how it was sold.
static std::string report() {
  FakeBroker b;
  b.fill(buy(b, "CCC", 10, "ofm-UK-" + TODAY), 10, 80);
  const int sid = b.place(share("CCC"), NewOrder::of("SELL", "MOC", 10, 0, 0, "ofm-UK-" + TODAY + "-close", "DAY"));
  for (auto& t : b.trades)
    if (t->id == sid) b.fill(t.get(), 10, 88);
  b.fill(buy(b, "AAA", 3, "ofm-UKH-" + TODAY), 3, 350);  // the hold book's buy, still held
  b.fill(buy(b, "DDD", 5, "ofm-UKH-" + TODAY), 5, 200);   // the hold book's buy, sold by the safety net's stop
  const int st = b.place(share("DDD"), NewOrder::of("SELL", "STP", 5, 0, 190, "ofm-UKSL-" + TODAY, "DAY"));
  for (auto& x : b.trades)
    if (x->id == st) b.fill(x.get(), 5, 190);
  b.fill(buy(b, "BBB", 4, "ofm-UK-2026-11-20"), 4, 120);  // another day's: not today's report
  b.fill(buy(b, "EEE", 2, "ofm-UKP-" + TODAY), 2, 50);      // another market's whose name starts the same: not its fills
  {  // the index trade's: its buy, and its stop placed on an earlier day
    FakeBroker x;
    x.fill(buy(x, "CCC", 1, "ofm-INDEXD-" + TODAY), 1, 80);
    const int sold = x.place(share("CCC"), NewOrder::of("SELL", "STP", 1, 0, 78, "ofm-INDEXD-2026-11-20-xL", "GTC"));
    for (auto& t : x.trades)
      if (t->id == sold) x.fill(t.get(), 1, 78);
    const ojson d = bridge::steps::report(x, "INDEX", TODAY)["trades"];
    check(d.size() == 1 && d[0]["bought"] == 1.0 && d[0]["sold"] == 1.0 && d[0]["soldBy"] == "stop", "the index trade's day: " + d.dump());
  }
  const ojson r = bridge::steps::report(b, "UK", TODAY);
  std::map<std::string, ojson> fl;  // each fill by share and side
  for (const auto& x : r["fills"]) fl[x["ticker"].get<std::string>() + " " + x["side"].get<std::string>()] = x;
  check(r["fills"].size() == 6 && !fl.count("EEE BOT") && fl["CCC BOT"]["type"] == "LMT" && fl["CCC BOT"]["limit"].is_number() && fl["CCC BOT"]["tif"] == "DAY" &&
            fl["CCC SLD"]["type"] == "MOC" && fl["CCC SLD"]["price"].get<double>() == 88 && fl["DDD SLD"]["type"] == "STP" && fl["DDD SLD"]["aux"].get<double>() == 190 &&
            fl["DDD SLD"]["ref"] == "ofm-UKSL-" + TODAY && fl["AAA BOT"]["shares"].get<double>() == 3 && fl.count("BBB BOT"),
        "every fill of the market's books, with its order's kind, limit and time in force: " + r["fills"].dump());
  std::map<std::string, ojson> t;
  for (const auto& x : r["trades"]) t[x["ticker"]] = x;
  check(t.size() == 3 && t["CCC"]["bought"].get<double>() == 10 && t["CCC"]["sold"].get<double>() == 10 &&
            std::fabs(t["CCC"]["ret"].get<double>() - 0.1) < 1e-12 && t["CCC"]["soldBy"] == "close",
        r.dump());
  check(t["AAA"]["bought"].get<double>() == 3 && t["AAA"]["sold"].get<double>() == 0 && t["AAA"]["ret"].is_null(), "the hold book's buy: " + r.dump());
  check(std::fabs(t["DDD"]["ret"].get<double>() + 0.05) < 1e-12 && t["DDD"]["soldBy"] == "stop", "the hold book's stop sale: " + r.dump());
  return r.dump() + "\n";
}

// The state (the desk's Today): a buy filled and sold at its take-profit, a buy waiting, a share held from an earlier day.
static std::string state() {
  FakeBroker b;
  const std::string ref = "ofm-UK-" + TODAY;
  b.fill(buy(b, "AAA", 3, "ofm-UK-2026-11-19"), 3, 350);
  b.fillsFrom = 1;  // IBKR gives today's fills only
  T* c = buy(b, "CCC", 10, ref);
  b.fill(c, 10, 80);
  const int tk = b.place(share("CCC"), NewOrder::of("SELL", "LMT", 10, 88, 0, "ofm-UKS" + std::string("T-") + TODAY, "DAY").child(c->id, true));
  (void)tk;
  T* take = b.where([&](const T& x) { return x.order.parentId == c->id; })[0];
  b.fill(take, 10, 88);
  buy(b, "DDD", 7, ref);
  // the hold book's safety net: a stop on the earlier day's share (working), an older one cancelled (not shown)
  b.place(share("AAA"), NewOrder::of("SELL", "STP", 3, 0, 300, "ofm-UKSL-2026-11-19", "GTC"));
  b.cancel(b.where([](const T& x) { return x.order.ref == "ofm-UKSL-2026-11-19"; })[0]->id);
  b.place(share("AAA"), NewOrder::of("SELL", "STP", 3, 0, 320, "ofm-UKSL-2026-11-19", "GTC"));
  ojson book = ojson::parse(R"({"positions": {"AAA": {"qty": 3, "since": "2026-11-19", "entry": 350, "bracketTake": 380, "bracketStop": 320,
                                                   "days": 2, "closes": 1}, "SOLD": {"qty": 5, "entry": 10}}})");
  const ojson s = bridge::steps::state(b, "UK", "CCC,DDD,AAA", TODAY, book);
  std::map<std::string, std::string> states;
  std::map<std::string, ojson> rows;
  for (const auto& r : s["shares"]) states[r["ticker"]] = r["state"], rows[r["ticker"]] = r;
  check(states["DDD"] == "waiting to buy" && states["AAA"] == "held from an earlier day, sale waiting" && s["shares"].size() == 3, s.dump());
  check(rows["AAA"]["stop"] == 320, "the safety net's working stop shown: " + rows["AAA"].dump());
  check(rows["CCC"]["sold"] == 10 && rows["CCC"]["pnl"] == 80 && rows["CCC"]["soldBy"] == "take-profit", "the book's take-profit sale counted: " + rows["CCC"].dump());
  // the day at a glance and the held rows, worked out here for the desk (it only shows them)
  const ojson& d = s["day"];
  check(d["bought"] == 1 && d["held"] == 1 && d["currency"] == "GBP" && std::fabs(d["pnl"].get<double>() - (rows["CCC"]["pnl"].get<double>() + rows["AAA"]["open"].get<double>())) < 1e-9,
        "the day: " + d.dump());
  check(s.contains("charge") && s.contains("pricing"), "what IBKR charged the last order, and its commission plan for the evening's tests");
  const ojson& h = s["held"];
  const double px = rows["AAA"]["price"].get<double>();
  check(h.size() == 1 && h[0]["ticker"] == "AAA" && h[0]["session"] == "2 of 2" && std::fabs(h[0]["takeRel"].get<double>() - (380 / px - 1)) < 1e-12 &&
            std::fabs(h[0]["stopRel"].get<double>() - (320 / px - 1)) < 1e-12 && std::fabs(h[0]["ret"].get<double>() - (px / 350 - 1)) < 1e-12,
        "the held rows (one sold since: not shown): " + h.dump());
  check(h[0]["status"] == "stop working" && h[0]["protected"] == true, "its protection as IBKR has it: its stop working, no take-profit: " + h[0].dump());
  check(h[0]["left"] == 1 && h[0]["even"] == 350, "the held row's sessions left, and the price that pays its costs: " + h[0].dump());
  // an LSE share: the book's prices in pence, IBKR's in pounds (DOCS, 18 Dec: shown at -99%, its stop 9,000% above): each
  // level shown in IBKR's unit, its moves from the price the same
  {
    ojson pence = book;
    for (const char* k : {"entry", "bracketTake", "bracketStop"}) pence["positions"]["AAA"][k] = pence["positions"]["AAA"][k].get<double>() * 100;
    const ojson hp = bridge::steps::state(b, "UK", "CCC,DDD,AAA", TODAY, pence)["held"];
    check(hp.size() == 1 && std::fabs(hp[0]["ret"].get<double>() - h[0]["ret"].get<double>()) < 1e-12 &&
              std::fabs(hp[0]["stopRel"].get<double>() - h[0]["stopRel"].get<double>()) < 1e-12 &&
              std::fabs(hp[0]["takeRel"].get<double>() - h[0]["takeRel"].get<double>()) < 1e-12 && std::fabs(hp[0]["stop"].get<double>() - 320) < 1e-9 &&
              std::fabs(hp[0]["entry"].get<double>() - 350) < 1e-9,
          "the book's prices in pence, IBKR's in pounds: " + hp.dump());
  }
  // today's buy, filled: held from its fill with the day's plan's bracket, before the close records it in the book (FAN,
  // 21 Dec: in no book on the desk all day)
  {
    FakeBroker bt;
    bt.fill(buy(bt, "EEE", 4, "ofm-UKH-" + TODAY), 4, 49);
    const ojson today = ojson::parse(R"({"pending": {"EEE": {"qty": 8, "limit": 49.5, "bracketTake": 55, "bracketStopAt": 46, "days": 1}}})");
    const ojson ht = bridge::steps::state(bt, "UK", "EEE", TODAY, today)["held"];
    check(ht.size() == 1 && ht[0]["ticker"] == "EEE" && ht[0]["qty"] == 4 && ht[0]["since"] == TODAY && ht[0]["session"] == "1 of 1" && ht[0]["stop"] == 46 &&
              ht[0]["take"] == 55 && ht[0]["entry"] == 49,
          "today's buy held from its fill: " + ht.dump());
    // the other books' shares (the index trade's): held rows beside the hold book's, said how
    // each leaves, protected by it (no bracket); the sessions only of the week's
    bt.fill(buy(bt, "CCC", 10, "ofm-UKD-" + TODAY), 10, 79);
    bt.place(share("CCC"), NewOrder::of("SELL", "MKT", 4, 0, 0, "ofm-UKSL-" + TODAY, "DAY"));  // 4 sold by another step
    bt.fill(bt.trades.back().get(), 4, 80);
    bt.fill(buy(bt, "DDD", 5, "ofm-UKD-2026-11-09"), 5, 98);
    bt.shorts = true;
    bt.place(share("BBB"), NewOrder::of("SELL", "MKT", 3, 0, 0, "ofm-UKSL-" + TODAY, "DAY"));  // sold though none is held: short, at 121 (120 now: a gain)
    bt.fill(bt.trades.back().get(), 3, 121);
    const ojson others = {{"CCC", {{"since", TODAY}, {"days", 4}, {"closes", 1}, {"qty", 10}, {"entry", 79}, {"exit", "the index trade: sold by the close of 2026-12-24"}}},
                          {"DDD", {{"since", "2026-11-09"}, {"qty", 5}, {"exit", "the index trade: sold after a close over the last high"}}},
                          {"BBB", {{"since", TODAY}, {"days", 1}, {"closes", 0}, {"exit", "short: bought back today"}}}};
    const ojson so = bridge::steps::state(bt, "UK", "EEE", TODAY, today, others);
    ojson ho = ojson::object();
    for (const auto& r : so["held"]) ho[r["ticker"].get<std::string>()] = r;
    check(ho.size() == 4 && ho["EEE"]["stop"] == 46 && ho["BBB"]["qty"] == -3 && ho["BBB"]["ret"].get<double>() > 0 && ho["BBB"]["status"] == "short: bought back today" && ho["CCC"]["status"] == "the index trade: sold by the close of 2026-12-24" && ho["CCC"]["protected"] == true &&
              ho["CCC"]["session"] == "2 of 4" && ho["CCC"]["entry"] == 79 && ho["CCC"]["qty"] == 6 && ho["CCC"]["stop"].is_null() && ho["DDD"]["session"].is_null() &&
              ho["DDD"]["status"] == "the index trade: sold after a close over the last high" && ho["DDD"]["since"] == "2026-11-09",
          "the other books' shares held beside the hold book's (no more than IBKR holds, a short sale too), each said how it leaves: " + ho.dump());
    // the card's day counts every book's shares (28 Dec: three positions of another book held, the card said none)
    std::map<std::string, ojson> sh;
    for (const auto& r : so["shares"]) sh[r["ticker"]] = r;
    check(so["day"]["bought"] == 3 && so["day"]["held"] == 4 && so["day"]["pnl"] == 4 && sh["BBB"]["state"] == "sold short, held" && sh["CCC"]["pnl"] == 4,
          "the day of every book: three bought, a short sale, four held, what the sale made: " + so["day"].dump());
    // a share bought on an earlier day and sold today: its profit is IBKR's (SYRE, 24 Dec: shown as 0)
    FakeBroker be;
    be.fill(buy(be, "AAA", 3, "ofm-UKD-2026-11-16"), 3, 350);
    be.fillsFrom = 1;
    be.place(share("AAA"), NewOrder::of("SELL", "LMT", 3, 380, 0, "ofm-UKD-2026-11-16-xT", "GTC"));
    be.fill(be.trades.back().get(), 3, 380);
    const ojson se = bridge::steps::state(be, "UK", "", TODAY);
    check(se["day"]["pnl"] == 90 && se["day"]["held"] == 0 && se["shares"][0]["state"] == "sold (take-profit)", "sold today, bought before: " + se.dump());
    // another book's positions keep their take-profit and stop (guarded): protected only while a stop works
    ojson g = others;
    g["CCC"]["guarded"] = true, g["CCC"]["bracketStop"] = 74, g["CCC"]["bracketTake"] = 88;
    const ojson bare = bridge::steps::state(bt, "UK", "EEE", TODAY, today, g);
    ojson hb = ojson::object();
    for (const auto& r : bare["held"]) hb[r["ticker"].get<std::string>()] = r;
    check(hb["CCC"]["status"] == "NO STOP WORKING; the index trade: sold by the close of 2026-12-24" && hb["CCC"]["protected"] == false && hb["CCC"]["stop"] == 74 &&
              hb["CCC"]["take"] == 88,
          "another book's position without its stop working: not protected, said so: " + hb["CCC"].dump());
    bt.place(share("CCC"), NewOrder::of("SELL", "STP", 6, 0, 74, "ofm-UKD-" + TODAY + "-xL", "GTC").oca("g"));
    bt.place(share("CCC"), NewOrder::of("SELL", "LMT", 6, 88, 0, "ofm-UKD-" + TODAY + "-xT", "GTC").oca("g"));
    const ojson guarded = bridge::steps::state(bt, "UK", "EEE", TODAY, today, g);
    ojson hg = ojson::object();
    for (const auto& r : guarded["held"]) hg[r["ticker"].get<std::string>()] = r;
    check(hg["CCC"]["status"] == "stop and take-profit working; the index trade: sold by the close of 2026-12-24" && hg["CCC"]["protected"] == true,
          "with its stop and take-profit working at IBKR: protected, both said, then how it leaves: " + hg["CCC"].dump());
  }
  b.cancel(b.where([](const T& x) { return x.order.ref == "ofm-UKSL-2026-11-19" && x.status != "Cancelled"; })[0]->id);
  const ojson s2 = bridge::steps::state(b, "UK", "CCC,DDD,AAA", TODAY, book);
  check(s2["held"][0]["status"] == "NO STOP WORKING" && s2["held"][0]["protected"] == false, "its stop cancelled: not protected, said so: " + s2["held"][0].dump());
  return s.dump() + "\n";
}

// The chance of a net profit: of sessions that rise 2% and fall 2% in turn (their trend out), one from 100 ends above
// 101 every other time; with a stop crossed on the way in every session, never; with a take-profit reached first, always.
static std::string chances() {
  namespace ch = bridge::chance;
  std::string csv = "date,ticker,open,high,low,close,volume\r\n";
  double c = 100;
  for (int k = 0; k < 200; ++k) {
    const double was = c;
    c *= k % 2 ? 1 / 1.02 : 1.02;
    csv += std::format("2026-01-01,AMS:AAA,{},{},{},{},1000\r\n2026-01-01,AMS:AAAB,7,7,7,7,1000\r\n", was, was * 1.03, was * 0.97, c);
  }
  const auto past = ch::sessions({csv}, "AAA");
  check(past.size() == 199 && ch::sessions({csv}, "AA").empty(), "its own sessions, by its code: " + std::to_string(past.size()));
  check(std::fabs(ch::of(past, 1, false, 100, 0, 0, 101) - 0.5) < 0.01 && ch::of(past, 2, false, 100, 0, 0, 101) == 0, "up every other session, over two never");
  check(ch::of(past, 1, false, 100, 0, 98, 97) == 1 && ch::of(past, 1, false, 100, 0, 98, 99) == 0, "its stop sells it at 98");
  check(ch::of(past, 3, true, 100, 102.5, 0, 101) == 1 && std::isnan(ch::of(past, 150, false, 100, 0, 0, 101)), "its take-profit sells it at 102.5; too few sessions: none");
  ojson s = {{"held", {{{"ticker", "AAA"}, {"qty", 5}, {"left", 1}, {"price", 100}, {"take", nullptr}, {"stop", 98}, {"even", 97}}, {{"ticker", "BBB"}, {"qty", 5}, {"left", nullptr}, {"price", 100}, {"even", 97}}}}};
  ch::add(s, false, [&](const std::string&) { return past; });
  check(s["held"][0]["p"] == 1 && !s["held"][1].contains("p"), "each held row's, where it counts its sessions: " + s.dump());
  return s.dump() + "\n";
}

// The account's tiles: the profits from IBKR's ledger in the base currency, the rest in the account's currency.
static std::string tiles() {
  const ojson t = bridge::steps::accountTiles({{"NetLiquidation:GBP", "50656.85"}, {"NetLiquidation:BASE", "50656.85"}, {"TotalCashValue:GBP", "44880.13"},
                                                {"UnrealizedPnL:GBP", "-1"}, {"$LEDGER-UnrealizedPnL:BASE", "-367.25"}, {"RealizedPnL:GBP", "0"},
                                                {"BuyingPower:GBP", "187632.46"}});
  std::map<std::string, ojson> by;
  for (const auto& x : t) by[x["label"]] = x;
  check(t.size() == 6 && by["Net liquidation"]["value"] == 50656.85 && by["Net liquidation"]["currency"] == "GBP" && by["Position profit"]["value"] == -367.25 &&
            by["Position profit"]["currency"] == "GBP" && by["Position profit"]["profit"] == true && by["In positions"]["value"].is_null(),
        t.dump());
  return t.dump() + "\n";
}

int main() {
  const bool quiet = std::getenv("QUIET") != nullptr;
  const auto show = [&](const std::string& out, const char* ok) {
    if (!quiet) std::cout << out;
    std::cout << ok << "\n";
  };
  show(leftovers(), "leftovers: the model's shares from earlier days sold at the next price, the hold book's never, a waiting sale not doubled; OK");
  show(close(), "close: today's orders cancelled, what they bought sold at the close, never twice; OK");
  show(report(), "report: today's fills by share with the return and how it was sold, the hold book's with its stops' sales, and every fill with its order; OK");
  show(noted(), "fills: those the gateway no longer lists after midnight London kept to the end of their market's day; OK");
  show(chances(), "the chance of a net profit: a held share's real sessions, its stop and take-profit, its costs; OK");
  show(tiles(), "tiles: the account's tiles, the profits from IBKR's ledger in the base currency; OK");
  show(state(), "state: the desk's Today (bought and sold, waiting to buy, held from an earlier day, the hold book's working stops, the day at a glance, the held rows); OK");
}
