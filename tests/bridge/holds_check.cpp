// The hold book (bridge::Holds) through its scenarios, against the stand-in IBKR (tests/bridge/fake_broker.hpp).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

#include "fake_broker.hpp"

using bridge::ojson;
using bridge::test::FakeBroker;
using T = FakeBroker::T;
namespace fs = std::filesystem;
using namespace std::chrono;

static std::string TODAY;
static fs::path dir;

static std::string dayPlus(const std::string& d, int n) { return std::format("{:%F}", bridge::parseDay(d) + days(n)); }

static void at(const std::string& zone, int h, int m) {
  const local_days d{bridge::parseDay(TODAY).time_since_epoch()};
  const auto t = floor<seconds>(locate_zone(zone)->to_sys(d + hours(h) + minutes(m)));
  bridge::clock() = [t] { return t; };
}

static void check(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAILED: " << why << "\n";
    std::exit(1);
  }
}

static ojson order(const std::string& ticker, double close, double limit, ojson exitAbove, long long days, double capital, double maxCapital) {
  ojson o = ojson::object();
  o["ticker"] = ticker, o["close"] = close, o["entry"] = "open", o["open"] = true, o["limit"] = limit, o["stop"] = nullptr, o["take"] = nullptr;
  o["exitAbove"] = exitAbove, o["days"] = days, o["capital"] = capital, o["maxCapital"] = maxCapital;
  return o;
}

static ojson book(const std::string& model, long long days, long long slots, ojson orders) {
  ojson b = ojson::object();
  b["model"] = model, b["book"] = "hold", b["days"] = days, b["slots"] = slots, b["asOf"] = TODAY, b["orders"] = orders;
  return b;
}

static std::string run(FakeBroker& b, const std::string& market, const std::string& action, const fs::path& state, const ojson& bk,
                       const std::string& day = TODAY) {
  bridge::Holds h(b, market, action, state, 5000, day);
  const std::string last = h.run(bk.is_null() ? ojson() : ojson::parse(bk.dump()));  // as read from the orders file
  std::string s;
  for (const auto& l : h.lines()) s += "  " + l + "\n";
  return s + last + "\n";
}

static ojson state(const fs::path& p) {
  std::ifstream in(p);
  return ojson::parse(in);
}
static void save(const fs::path& p, const ojson& st) {
  std::ofstream out(p);
  out << st.dump();
}
static bool contains(const std::string& s, const std::string& x) { return s.find(x) != std::string::npos; }
static bool startsWith(const std::string& s, const std::string& x) { return s.rfind(x, 0) == 0; }
static bool endsWith(const std::string& s, const std::string& x) { return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0; }

static std::pair<int, int> until(const std::string& gtd, const std::string& zone) {  // the good-till time's hour and minute in the zone
  const sys_seconds t = bridge::parseStamp(gtd);
  const auto local = locate_zone(zone)->to_local(t);
  const auto tod = hh_mm_ss(local - floor<days>(local));
  return {int(tod.hours().count()), int(tod.minutes().count())};
}

static std::string holdBook() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  ojson bk = book("uk", 5, 5, ojson::array({order("XXX", 100, 101, 0.012, 5, 1000, 1000)}));
  const fs::path st = dir / "holds-UK.json";
  const std::string placed = run(b, "UK", "place", st, bk);
  T* buy = b.find("XXX", "BUY");
  check(buy->order.type == "LMT" && buy->order.tif == "GTD" && buy->order.limit == 101 && buy->order.qty == 990, placed);
  const std::string again = run(b, "UK", "place", st, bk);
  check(b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "BUY"; }).size() == 1 && contains(again, "already working at IBKR, kept"), again);
  check(state(st)["pending"].contains("XXX"), again);
  b.fill(buy, 990, 100.0);
  at("Europe/London", 16, 30);
  const std::string closed = run(b, "UK", "close", st, ojson());
  const auto locs = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && t.order.type == "LOC"; });  // its stop: a sell too
  T* sell = locs.empty() ? nullptr : locs[0];
  check(sell && sell->order.type == "LOC" && sell->order.limit == 101.5 && sell->order.qty == 990, closed);
  ojson s = state(st);
  ojson& p = s["positions"]["XXX"];
  check(bridge::num(p, "entry") == 100 && bridge::num(p, "exitAbove") == 0.012 && bridge::num(p, "days") == 5 && bridge::num(p, "closes") == 1, p.dump());
  sell->status = "Cancelled";
  p["closes"] = 4, p["offered"] = "2000-01-01";
  save(st, s);
  const std::string last = run(b, "UK", "close", st, ojson());
  auto moc = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && t.order.type == "MOC"; });
  check(moc.size() == 1 && moc[0]->order.qty == 990 && contains(last, "its last day (5)"), last);
  moc[0]->status = "Cancelled";
  s = state(st);
  s["positions"]["XXX"]["closes"] = 2, s["positions"]["XXX"]["offered"] = "2000-01-01";
  save(st, s);
  return placed + closed + last;
}

static std::string euBook() {
  at("Europe/Paris", 8, 50);
  FakeBroker b;
  const ojson bk = book("uk", 5, 5, ojson::array({order("PAR:MC", 500, 503, 0.01, 5, 6000, 8000)}));
  const std::string placed = run(b, "EU", "place", dir / "holds-EU.json", bk);
  T* buy = b.find("MC", "BUY");
  const auto u = until(buy->order.goodTill, "Europe/Paris");
  check(buy->order.tif == "GTD" && buy->order.limit == 503 && buy->order.qty == 11 && buy->share.exchange == "SBF", placed);
  check(u.first == 9 && u.second == 2, "good till " + buy->order.goodTill);
  {  // the market data delayed (a paper account without real-time data): the buy outlives the open by the delay
    FakeBroker bd;
    bd.delay = 20;
    const std::string pd = run(bd, "EU", "place", dir / "holds-EU-delayed.json", bk);
    const auto ud = until(bd.find("MC", "BUY")->order.goodTill, "Europe/Paris");
    check(ud.first == 9 && ud.second == 22 && contains(pd, "20 minutes longer"), "delayed data: good till " + bd.find("MC", "BUY")->order.goodTill + "; " + pd);
  }
  at("Europe/Paris", 10, 30);
  FakeBroker b2;
  const std::string late = run(b2, "EU", "place", dir / "holds-EU-late.json", bk);
  T* buy2 = b2.find("MC", "BUY");
  check(buy2->order.tif == "DAY" && buy2->order.limit == 503 && contains(late, "the opening auction is over"), late);
  at("Europe/Paris", 8, 50);
  FakeBroker b3;
  ojson od = order("PAR:MC", 500, 503, 0.01, 5, 6000, 8000);
  od["entryDay"] = true;
  const std::string day = run(b3, "EU", "place", dir / "holds-EU-day.json", book("uk", 5, 5, ojson::array({od})));
  T* buy3 = b3.find("MC", "BUY");
  check(buy3->order.tif == "DAY" && buy3->order.limit == 503 && contains(day, "then all day"), day);
  for (const auto& x : {placed, late, day}) check(!contains(x, "503") && !contains(x, "500"), x);  // the summaries name no price
  return placed + late + day;
}

static ojson bracketOrder() {
  ojson o = order("BRK.B", 480, 484, nullptr, 1, 10000, 20000);
  o["bracketTake"] = 489.6, o["bracketStop"] = 460.8;
  return o;
}

static std::string bracketBook() {
  at("America/New_York", 9, 20);
  FakeBroker b;
  const std::string placed = run(b, "US", "place", dir / "holds-US-bracket.json", book("uk", 1, 5, ojson::array({bracketOrder()})));
  T* buy = b.find("BRK B", "BUY");
  auto sells = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL"; });
  check(sells.size() == 2, placed);
  T *take = sells[0], *stop = sells[1];
  check(!buy->order.transmit && buy->order.parentId == 0, "the buy waits for its children: " + placed);
  check(take->order.type == "LMT" && take->order.limit >= 489.6 && take->order.parentId == buy->id && !take->order.transmit && take->order.tif == "DAY", "take-profit: " + placed);
  check(stop->order.type == "STP" && stop->order.aux <= 460.8 && stop->order.parentId == buy->id && stop->order.transmit && stop->order.tif == "DAY", "stop-loss: " + placed);
  check(startsWith(take->order.ref, "ofm-USS") && startsWith(stop->order.ref, "ofm-USS"), "cancelled with the stops at the close: " + placed);
  check(contains(placed, "a bracket"), placed);
  return placed;
}

// Held over two sessions under its bracket: good till cancelled; kept at the first close (not sold, the bracket
// working); the 5-minute protection places a bracket that is no longer working again (both levels, one cancelling the
// other, once); sold in the closing auction of its second session, its bracket cancelled first.
static std::string bracketHold() {
  at("America/New_York", 9, 20);
  FakeBroker b;
  const fs::path st = dir / "holds-US-hold.json";
  ojson o = bracketOrder();
  o["days"] = 2;
  const std::string placed = run(b, "US", "place", st, book("uk", 2, 5, ojson::array({o})));
  T* buy = b.find("BRK B", "BUY");
  auto sells = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL"; });
  check(sells.size() == 2 && sells[0]->order.tif == "GTC" && sells[1]->order.tif == "GTC" && contains(placed, "held at most 2 sessions"), "good till cancelled: " + placed);
  b.fill(buy, buy->order.qty, 482);
  at("America/New_York", 15, 52);
  const std::string first = run(b, "US", "close", st, ojson());
  const auto auction = [](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL" && (t.order.type == "MOC" || t.order.type == "LOC"); };
  check(b.where(auction).empty() && sells[0]->status != "Cancelled" && sells[1]->status != "Cancelled" && contains(first, "held (1 of at most 2"),
        "kept over the night, its bracket working: " + first);
  const std::string next = std::format("{:%F}", sys_days{bridge::parseDay(TODAY).time_since_epoch()} + days(1));
  at("America/New_York", 10, 0);
  sells[1]->status = "Cancelled";  // the stop no longer working
  const std::string prot = run(b, "US", "protect", st, ojson(), next);
  const auto working = [](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL" && t.status != "Cancelled"; };
  auto again = b.where(working);
  check(sells[0]->status == "Cancelled" && again.size() == 2 && contains(prot, "placed again"), "the bracket placed again: " + prot);
  T *tk = again[0]->order.type == "LMT" ? again[0] : again[1], *sl = again[0]->order.type == "STP" ? again[0] : again[1];
  check(tk->order.type == "LMT" && sl->order.type == "STP" && tk->order.limit >= 489.6 && sl->order.aux <= 460.8 && tk->order.qty == buy->order.qty &&
            sl->order.qty == buy->order.qty && tk->order.tif == "GTC" && sl->order.tif == "GTC" && !tk->order.ocaGroup.empty() && tk->order.ocaGroup == sl->order.ocaGroup,
        "at its levels, one cancelling the other: " + prot);
  const std::string quiet = run(b, "US", "protect", st, ojson(), next);
  check(b.where(working).size() == 2 && !contains(quiet, "placed again"), "placed once: " + quiet);
  at("America/New_York", 15, 52);
  const std::string last = run(b, "US", "close", st, ojson(), next);
  auto moc = b.where(auction);
  check(moc.size() == 1 && moc[0]->order.qty == buy->order.qty && tk->status == "Cancelled" && sl->status == "Cancelled" && contains(last, "its last day (2)"),
        "sold at its second close: " + last);
  return placed + first + prot + last;
}

static std::string liquidateBook() {
  FakeBroker b;
  const fs::path st = dir / "holds-US-liq.json";
  const std::string d1 = dayPlus(TODAY, -3);
  at("America/New_York", 9, 20);
  run(b, "US", "place", st, book("uk", 260, 5, ojson::array({order("BRK.B", 480, 484, nullptr, 260, 10000, 20000)})), d1);
  T* buy = b.find("BRK B", "BUY");
  b.fill(buy, buy->order.qty, 482);
  at("America/New_York", 15, 52);
  run(b, "US", "close", st, ojson(), d1);
  at("America/New_York", 10, 0);
  const std::string liq = run(b, "US", "liquidate", st, ojson());
  auto sells = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL" && endsWith(t.order.ref, "-exit"); });
  check(sells.size() == 1 && sells[0]->order.qty == buy->order.qty && sells[0]->order.type != "MOC", "sold now: " + liq);
  check(b.where([](const T& t) { return startsWith(t.order.ref, "ofm-USS") && t.status != "Cancelled" && t.status != "Filled"; }).empty(), "its stops cancelled: " + liq);
  const std::string again = run(b, "US", "liquidate", st, ojson());
  check(b.where([](const T& t) { return t.share.symbol == "BRK B" && endsWith(t.order.ref, "-exit"); }).size() == 1, "sold once: " + again);
  return liq;
}

// The opening auction's check: an auction-only buy that did not buy though the share opened under its limit is
// placed again as a limit buy at the same limit with its bracket (once); one that opened over its limit is left.
static std::string auctionFallbackCheck() {
  std::string out;
  for (const std::string kase : {"under", "over", "bought", "quote"}) {
    at("America/New_York", 9, 20);
    FakeBroker b;
    const fs::path st = dir / ("holds-US-fallback-" + kase + ".json");
    ojson o = bracketOrder();
    o["days"] = 2;
    run(b, "US", "place", st, book("uk", 2, 5, ojson::array({o})));
    T* buy = b.find("BRK B", "BUY");
    check(buy->order.tif == "GTD", "an auction-only buy: " + buy->order.tif);
    if (kase == "bought") b.fill(buy, buy->order.qty, 483);
    else buy->status = "Cancelled";  // expired with the auction, not bought
    if (kase == "quote") b.opens["BRK B"] = 482.0;  // no 5-minute bars for the market: its quote's open
    else b.bars5["BRK B"] = {{kase == "over" ? 486.0 : 482.0, 487, 481, 485}};
    at("America/New_York", 9, 31);  // the auction-only buy still good: nothing yet
    const std::string early = run(b, "US", "protect", st, ojson());
    check(!contains(early, "auction"), "while the auction-only buy is good, no check: " + early);
    at("America/New_York", 9, 35);
    const std::string prot = run(b, "US", "protect", st, ojson());
    const auto buys = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "BUY"; });
    if (kase == "under" || kase == "quote") {
      const T* again = buys.back();
      const auto children = b.where([&](const T& t) { return t.order.parentId == again->id; });
      const auto u = until(again->order.goodTill, "America/New_York");
      check(buys.size() == 2 && again->order.type == "LMT" && again->order.limit == buy->order.limit && again->order.qty == buy->order.qty && children.size() == 2 &&
                u.first == 10 && u.second == 5 && contains(prot, "bought again"),
            "opened under its limit: bought again at the limit, its bracket with it, good 30 minutes: " + prot);
    } else if (kase == "over") {
      check(buys.size() == 1 && contains(prot, "over its limit"), "opened over its limit: not bought, as the model: " + prot);
    } else {
      check(buys.size() == 1 && !contains(prot, "bought again"), "bought in the auction: nothing more: " + prot);
    }
    const std::string again = run(b, "US", "protect", st, ojson());
    check(b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "BUY"; }).size() == buys.size() && !contains(again, "bought again"),
          "once a share a day: " + again);
    out += prot + "\n";
  }
  return out;
}

static std::string usBook() {
  at("America/New_York", 9, 20);
  FakeBroker b;
  const std::string placed = run(b, "US", "place", dir / "holds-US.json", book("uk", 5, 5, ojson::array({order("BRK.B", 480, 484, 0.004, 5, 10000, 20000)})));
  T* buy = b.find("BRK B", "BUY");
  const auto u = until(buy->order.goodTill, "America/New_York");
  check(buy->order.tif == "GTD" && buy->order.limit == 484 && buy->order.qty == 20 && buy->share.exchange == "SMART", placed);
  check(u.first == 9 && u.second == 32, "good till " + buy->order.goodTill);
  return placed;
}

static std::string apacBook() {
  at("Australia/Sydney", 9, 45);
  FakeBroker b;
  const std::string placed = run(b, "APAC", "place", dir / "holds-APAC.json",
                                 book("uk", 5, 5, ojson::array({order("ASX:BHP", 45, 45.5, 0.01, 5, 5000, 9000), order("SGX:D05", 50, 50.4, 0.01, 5, 6000, 9000)})));
  const auto bhp = until(b.find("BHP", "BUY")->order.goodTill, "Australia/Sydney");
  const auto d05 = until(b.find("D05", "BUY")->order.goodTill, "Asia/Singapore");
  check(bhp.first == 10 && bhp.second == 12 && d05.first == 9 && d05.second == 2, placed);
  check(b.find("D05", "BUY")->order.qty == 100, "D05 in round lots");
  return placed;
}

static std::string indexBook() {
  at("Europe/Berlin", 8, 46);
  FakeBroker b;
  const std::string placed = run(b, "INDEX", "place", dir / "holds-INDEX.json", book("uk", 5, 5, ojson::array({order("FRA:SPY", 600, 603, 0.003, 5, 7000, 1e9)})));
  T* buy = b.find("SPY", "BUY");
  const auto u = until(buy->order.goodTill, "Europe/Berlin");
  check(buy->share.exchange == "IBIS" && buy->order.qty == 11 && u.first == 9 && u.second == 2, placed);
  return placed;
}

static bridge::Fill bot(const std::string& sym, double qty, double price, const std::string& ref, const std::string& execId) {
  bridge::Fill f;
  f.share = {bridge::test::conIds().at(sym), sym, "LSE", "LSE", "GBP"}, f.side = "BOT", f.shares = qty, f.price = price, f.ref = ref, f.execId = execId;
  return f;
}

static std::string legacyPositions() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  for (const char* sym : {"AAA", "BBB"}) b.fillList.push_back(bot(sym, 10, 100.0, "ofm-UKH-2026-11-05", std::string("x") + sym));
  const fs::path st = dir / "holds-UK-legacy.json";
  ojson positions = ojson::object();
  positions["AAA"] = {{"conId", 1}, {"qty", 10}, {"entry", 100.0}, {"since", "2026-11-05"}, {"closes", 2}};
  positions["BBB"] = {{"conId", 2}, {"qty", 10}, {"entry", 100.0}, {"since", "2026-11-05"}, {"closes", 2}};
  save(st, {{"positions", positions}, {"pending", ojson::object()}});
  const std::string placed = run(b, "UK", "place", st,
                                 book("uk", 5, 2, ojson::array({order("XXX", 100, 101, 0.01, 5, 1000, 1000), order("DDD", 100, 101, 0.01, 5, 1000, 1000)})));
  std::vector<std::string> buys;
  for (T* t : b.where([](const T& x) { return x.order.action == "BUY"; })) buys.push_back(t->share.symbol);
  std::sort(buys.begin(), buys.end());
  check(buys == std::vector<std::string>{"DDD", "XXX"} && contains(placed, "2 positions of an earlier book held"), placed);
  return placed;
}

static std::string closeOrdersRefused() {
  at("Europe/London", 16, 20);
  FakeBroker b;
  b.noCloseOrders = {"XXX"};
  b.fillList.push_back(bot("XXX", 990, 100.0, "ofm-UKH-" + TODAY, "x1"));
  const fs::path st = dir / "holds-UK-refused.json";
  ojson pending = ojson::object();
  pending["XXX"] = {{"conId", 6}, {"qty", 990}, {"exitAbove", 0.012}, {"days", 5}};
  save(st, {{"positions", ojson::object()}, {"pending", pending}});
  const std::string closed = run(b, "UK", "close", st, ojson());
  auto sells = b.where([](const T& t) { return t.order.action == "SELL" && t.order.type != "STP"; });  // the closing sales (its stop aside)
  // the LOC refused through smart routing and on the exchange itself: a day limit at the exit level
  check(sells.size() == 3 && sells[0]->order.type == "LOC" && sells[0]->share.exchange == "SMART" && sells[1]->order.type == "LOC" && sells[1]->share.exchange != "SMART" &&
            sells[2]->order.type == "LMT" && sells[2]->order.limit == 101.5 && sells[2]->order.tif == "DAY", closed);
  check(sells[2]->status == "Submitted" && contains(closed, "for the rest of the day instead: live"), closed);
  ojson s = state(st);
  sells[2]->status = "Cancelled";
  s["positions"]["XXX"]["closes"] = 4, s["positions"]["XXX"]["offered"] = "2000-01-01";
  save(st, s);
  const std::string last = run(b, "UK", "close", st, ojson());
  auto s2 = b.where([](const T& t) { return t.order.action == "SELL" && t.order.type != "STP"; });
  check(s2.size() == 6 && s2[3]->order.type == "MOC" && s2[4]->order.type == "MOC" && s2[5]->order.type == "MKT" && contains(last, "at market instead: live"), last);
  return closed + last;
}

// An exchange that refuses closing orders sent to it directly but takes them through IBKR's smart routing (every
// closing order refused 14-16 Dec): its last day's sale in the closing auction, through smart routing.
static std::string closeThroughSmart() {
  at("Europe/London", 16, 20);
  FakeBroker b;
  b.noCloseDirect = {"XXX"};
  b.fillList.push_back(bot("XXX", 990, 100.0, "ofm-UKH-" + TODAY, "x1"));
  const fs::path st = dir / "holds-UK-smart.json";
  ojson pending = ojson::object();
  pending["XXX"] = {{"conId", 6}, {"qty", 990}, {"exitAbove", 0.012}, {"days", 5}};
  save(st, {{"positions", ojson::object()}, {"pending", pending}});
  run(b, "UK", "close", st, ojson());
  ojson s = state(st);
  s["positions"]["XXX"]["closes"] = 4, s["positions"]["XXX"]["offered"] = "2000-01-01";
  save(st, s);
  for (auto& t : b.trades)
    if (t->order.action == "SELL" && t->order.type != "STP") t->status = "Cancelled";
  const std::string last = run(b, "UK", "close", st, ojson());
  const auto moc = b.where([](const T& t) { return t.order.action == "SELL" && t.order.type == "MOC"; });
  const auto mkt = b.where([](const T& t) { return t.order.action == "SELL" && t.order.type == "MKT"; });
  check(moc.size() == 1 && moc[0]->share.exchange == "SMART" && moc[0]->status != "Cancelled" && mkt.empty() && contains(last, "at the close (smart routing): live"), last);
  return last;
}

// 11 Dec, SXR8: a day's trade on its last day whose sale IBKR refused (no closing auction, no price for a limit) was
// left over the weekend with no stop, its bracket cancelled for the sale. Now its stop and take-profit go back on at
// once, good till cancelled, and the next session's checks keep them working.
static std::string unsoldProtected() {
  at("Europe/London", 16, 20);
  FakeBroker b;
  b.noCloseOrders = {"XXX"}, b.noSales = {"XXX"};
  const fs::path st = dir / "holds-UK-unsold.json";
  ojson pos = {{"conId", 6}, {"qty", 990}, {"entry", 100.0}, {"since", "2000-01-01"}, {"closes", 0}, {"days", 1}, {"bracketStop", 98.0}, {"bracketTake", 102.0}};
  save(st, {{"positions", {{"XXX", pos}}}});
  b.fillList.push_back(bot("XXX", 990, 100.0, "ofm-UKH-2000-01-01", "x0"));
  const std::string closed = run(b, "UK", "close", st, ojson());
  auto stops = b.where([](const T& t) { return t.order.type == "STP" && t.status != "Cancelled"; });
  check(contains(closed, "NOT SOLD") && stops.size() == 1 && stops[0]->order.aux == 98.0 && stops[0]->order.tif == "GTC", closed);
  check(!state(st)["positions"]["XXX"].contains("offered"), closed);
  at("Europe/London", 8, 10);
  b.cancel(stops[0]->id);  // gone over the night: the next check puts it back
  const std::string next = run(b, "UK", "protect", st, ojson());
  check(b.where([](const T& t) { return t.order.type == "STP" && t.status != "Cancelled"; }).size() == 1, next);
  return closed + next;
}

// 8 Dec, MOON: a day's trade bought without a stop, already 15% under its price paid: the guard gives it one, the
// book's median distance under the price now (not under the price paid, which would sell it at once), good for the day.
// The guard asks IBKR again before it protects: a position whose stop filled after the positions were read gets no new
// stop (a second stop would sell it again, short; the replay found it: BAMNB, 21 Nov 2025).
static std::string guardRechecks() {
  struct Racing : FakeBroker {
    int asked = 0;
    bridge::Share share;  // held when the positions were first read, sold by its stop since
    std::vector<bridge::Position> positions() override { return ++asked == 1 ? std::vector<bridge::Position>{{share, 990, 100}} : FakeBroker::positions(); }
  };
  at("Europe/London", 7, 50);
  Racing b;
  ojson o = order("XXX", 100, 101, nullptr, 2, 1000, 1000);
  o["bracketStop"] = 95.0;
  const fs::path st = dir / "holds-UK-race.json";
  save(st, ojson::object());
  run(b, "UK", "place", st, book("uk", 2, 5, ojson::array({o})));
  b.fill(b.find("XXX", "BUY"), 990, 100.0);
  b.share = b.find("XXX", "BUY")->share;
  for (auto* t : b.where([](const T& t) { return t.order.type == "STP"; })) b.fill(t, 990, 95.0);  // its stop sold it
  ojson s = state(st);
  s["positions"]["XXX"] = {{"conId", s["pending"]["XXX"]["conId"]}, {"qty", 990}, {"entry", 100.0}, {"since", TODAY}, {"closes", 0}, {"days", 2}, {"bracketStop", 95.0}};
  s["pending"] = ojson::object();
  save(st, s);
  at("Europe/London", 9, 0);
  b.asked = 0;
  const std::string prot = run(b, "UK", "protect", st, ojson());
  check(b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.type == "STP" && t.status != "Filled"; }).empty() && !contains(prot, "placed again"),
        "a position sold since the positions were read: no new stop: " + prot);
  return prot;
}

static std::string noStopGuarded() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  ojson o = order("XXX", 100, 101, nullptr, 1, 1000, 1000);
  o["bracketTake"] = 104.0;  // a take-profit only, as MOON's
  ojson bk = book("uk", 1, 5, ojson::array({o}));
  const fs::path st = dir / "holds-UK-nostop.json";
  ojson s0;
  save(st, s0);
  ojson legacy = bk;
  run(b, "UK", "place", st, legacy);
  // as MOON on 8 Dec: its order placed before every trade had a stop (no stop child), bought, the price down 15%
  for (auto* t : b.where([](const T& t) { return t.order.type == "STP"; })) t->status = "Cancelled";
  b.fill(b.find("XXX", "BUY"), 990, 100.0);
  ojson s = state(st);  // held: the position as the book records it, its take-profit and no stop
  const ojson plan = s["pending"]["XXX"];
  s["positions"]["XXX"] = {{"conId", plan["conId"]}, {"qty", 990}, {"entry", 100.0}, {"since", TODAY}, {"closes", 0}, {"days", 1}, {"bracketTake", 104.0}};
  s["pending"] = ojson::object();
  save(st, s);
  at("Europe/London", 9, 0);
  b.bars5["XXX"] = {{86, 86, 85, 85}};
  const std::string prot = run(b, "UK", "protect", st, ojson());
  auto stops = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.type == "STP" && t.status != "Cancelled"; });
  check(stops.size() == 1 && stops[0]->order.aux < 85 && stops[0]->order.aux > 75 && stops[0]->order.tif == "DAY" && contains(prot, "under the price now"),
        "a day's trade without a stop, 15% down: a stop under the price now, for the day: " + prot);
  return prot;
}

// 8 Dec, MOON as it was: bought today with a take-profit only (its stop not there), 15% down at the check: a stop under
// the price now with its take-profit again, one cancelling the other, for the day; once.
static std::string todayNoStop() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  ojson o = order("XXX", 100, 101, nullptr, 1, 1000, 1000);
  o["bracketTake"] = 104.0;
  const fs::path st = dir / "holds-UK-todaynostop.json";
  run(b, "UK", "place", st, book("uk", 1, 5, ojson::array({o})));
  for (auto* t : b.where([](const T& t) { return t.order.type == "STP"; })) t->status = "Cancelled";  // as before every buy had one
  b.fill(b.find("XXX", "BUY"), 990, 100.0);
  b.bars5["XXX"] = {{100, 100, 85, 85}};
  at("Europe/London", 9, 0);
  const std::string prot = run(b, "UK", "protect", st, ojson());
  const auto live = [&](const std::string& type) { return b.where([&](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && t.order.type == type && t.status != "Cancelled"; }); };
  const auto stops = live("STP"), takes = live("LMT");
  check(stops.size() == 1 && stops[0]->order.aux < 85 && stops[0]->order.tif == "DAY" && takes.size() == 1 && takes[0]->order.limit == 104 &&
            stops[0]->order.ocaGroup == takes[0]->order.ocaGroup && !stops[0]->order.ocaGroup.empty() && contains(prot, "bought today without a stop"),
        "bought today without a stop, 15% down: a stop under the price now with its take-profit, one cancelling the other: " + prot);
  const std::string again = run(b, "UK", "protect", st, ojson());
  check(live("STP").size() == 1 && !contains(again, "without a stop"), "once: " + again);
  return prot;
}

static std::string strategyBook() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  ojson bk = book("strategy", 260, 5, ojson::array({order("XXX", 100, 101, nullptr, 260, 1000, 1000)}));
  const fs::path st = dir / "holds-UK-strategy.json";
  const std::string placed = run(b, "UK", "place", st, bk);
  b.fill(b.find("XXX", "BUY"), 990, 100.0);
  at("Europe/London", 16, 30);
  const std::string closed = run(b, "UK", "close", st, ojson());
  const ojson p = state(st)["positions"]["XXX"];
  check(p.contains("exitAbove") && p["exitAbove"].is_null() && bridge::num(p, "days") == 260 && bridge::num(p, "closes") == 1, p.dump());
  // no sale at the close: only the stop every buy has (one added, the order came without)
  check(b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && t.order.type != "STP"; }).empty() &&
            b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && t.order.type == "STP"; }).size() == 1 &&
            contains(closed, "held (1 of at most 260 closes") && contains(placed, "no stop learnt: one added"),
        closed + placed);
  return placed + closed;
}

// 24 Nov: the UK with no IBKR price to check the scale against (no market data): skipped.
static std::string ukNoPrice() {
  at("Europe/London", 7, 50);
  struct NoPrice : FakeBroker {
    double referenceClose(const bridge::Share&) override { return NAN; }
  } b;
  const std::string placed = run(b, "UK", "place", dir / "holds-UK-noprice.json", book("uk", 5, 5, ojson::array({order("XXX", 100, 101, 0.012, 5, 1000, 1000)})));
  check(b.find("XXX", "BUY") == nullptr && contains(placed, "no IBKR price to check the price scale against"), placed);
  return placed;
}

// 24 Nov, APAC: the buys tagged with one date, the close run with another: the book records what IBKR holds that it bought.
static std::string adoptAcrossDates() {
  at("Australia/Sydney", 9, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-APAC-dates.json";
  const std::string d1 = dayPlus(TODAY, -1);
  const std::string placed = run(b, "APAC", "place", st, book("uk", 5, 5, ojson::array({order("ASX:BHP", 45, 45.5, 0.01, 5, 5000, 9000)})), d1);
  T* buy = b.find("BHP", "BUY");
  check(buy && buy->order.ref == "ofm-APACH-" + d1, placed);
  b.fill(buy, buy->order.qty, 45.2);
  at("Australia/Sydney", 15, 50);
  const std::string closed = run(b, "APAC", "close", st, ojson(), TODAY);
  ojson p = state(st)["positions"].value("BHP", ojson());
  check(!p.is_null() && bridge::num(p, "qty") == buy->order.qty && bridge::num(p, "days") == 5 && contains(closed, "BHP: recorded"), closed);
  check(!state(st)["plans"].contains("BHP"), state(st).dump());
  ojson s = state(st);  // the plan lost: recorded from the fills with the book's reference, any day
  s["positions"] = ojson::object();
  s.erase("plans");
  save(st, s);
  at("Australia/Sydney", 9, 45);
  const std::string next = run(b, "APAC", "place", st, book("uk", 5, 5, ojson::array()), dayPlus(TODAY, 1));
  p = state(st)["positions"].value("BHP", ojson());
  check(!p.is_null() && contains(next, "BHP: recorded") && contains(next, "its plan lost"), next);
  FakeBroker b2;  // a share of the same symbol bought by hand (no plan, no fill of the book): not taken
  b2.fillList.push_back(bot("AAA", 10, 100.0, "manual", "m1"));
  const fs::path s2 = dir / "holds-UK-hand.json";
  const std::string hand = run(b2, "UK", "place", s2, book("uk", 5, 5, ojson::array()));
  check(state(s2)["positions"].empty() && !contains(hand, "recorded"), hand);
  return placed + closed + next;
}

// 24 Nov: IB Gateway hung through the close's window; the catch-up records the day's buy (nothing offered).
static std::string closeCatchUp() {
  at("America/New_York", 9, 20);
  FakeBroker b;
  ojson bk = book("model", 2, 5, ojson::array({bracketOrder()}));
  bk["updates"] = ojson::array();
  const fs::path st = dir / "holds-US-catchup.json";
  const std::string placed = run(b, "US", "place", st, bk);
  T* buy = b.find("BRK B", "BUY");
  check(buy != nullptr, placed);
  const double q = buy->order.qty;
  b.fill(buy, q, 482.0);
  at("America/New_York", 19, 0);
  const std::string rec = run(b, "US", "record", st, ojson());
  const auto pos = state(st)["positions"];
  check(pos.size() == 1 && bridge::num(pos.begin().value(), "qty") == q && bridge::num(pos.begin().value(), "closes") == 0 && state(st)["pending"].empty(), rec);
  check(b.where([](const T& t) { return t.order.action == "SELL" && t.order.type != "STP" && t.order.type != "LMT"; }).empty(), rec);
  const std::string again = run(b, "US", "record", st, ojson());
  check(state(st)["positions"].size() == 1, again);
  return placed + rec + again;
}

// a recorded position IBKR no longer holds: dropped at the placing, its book's orders still working (a leftover
// buy-back of an earlier strategy) cancelled
static std::string goneCancelled() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-gone.json";
  ojson s = ojson::object();
  s["positions"]["XXX"] = {{"qty", 10}, {"entry", 100.0}, {"since", "2026-11-25"}, {"days", 260}, {"closes", 2}, {"exitAbove", nullptr}};
  save(st, s);
  const int back = b.place(b.qualify({0, "XXX", "LSE", "", "GBP"}), bridge::NewOrder::of("BUY", "STP LMT", 10, 101, 100, "ofm-UKSB-2026-11-25", "GTC"));
  const std::string placed = run(b, "UK", "place", st, book("model", 2, 5, ojson::array()));
  check(!state(st)["positions"].contains("XXX") && b.where([&](const T& t) { return t.id == back && t.status == "Cancelled"; }).size() == 1 &&
            contains(placed, "1 working order(s) cancelled"),
        placed);
  return placed;
}

// the named positions sold at the next price, their orders cancelled first; an unknown share reported
static std::string flattenCheck() {
  FakeBroker fb;
  auto held = std::make_unique<T>();
  held->share = fb.qualify({0, "BHP", "ASX", "", "AUD"}), held->order = bridge::NewOrder::of("BUY", "MKT", 40, 0, 0, "old", "DAY"), held->id = 1;
  T* h = held.get();
  fb.trades.push_back(std::move(held));
  fb.fill(h, 40, 45);
  const int stopId = fb.place(fb.qualify({0, "BHP", "ASX", "", "AUD"}), bridge::NewOrder::of("SELL", "STP", 40, 0, 40, "ofm-APACS-x", "DAY"));
  const auto fl = bridge::flatten(fb, {"BHP", "ZZZ"}, "2026-12-01");
  const auto sold = fb.where([](const T& t) { return t.order.ref == "ofm-FLAT-2026-12-01"; });
  std::string out;
  for (const auto& l : fl) out += l + "\n";
  check(sold.size() == 1 && sold[0]->order.type == "MKT" && sold[0]->order.qty == 40 && sold[0]->order.action == "SELL", out);
  check(fb.where([&](const T& t) { return t.id == stopId && t.status == "Cancelled"; }).size() == 1 && fl[1].find("not held") != std::string::npos, out);
  return out;
}

// The 5-minute rescan (the engine run again on the session so far): its book is the book now. A held position it
// keeps gets its new bracket, one it drops is sold; an order not bought that it keeps is bought at its new limit when
// the price is there, into a free slot, with its stop; nothing changes when it does not answer, nor near the close.
static std::string rescanCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-rescan.json";
  ojson a = order("AAA", 350, 349, nullptr, 2, 1000, 20000), c = order("EEE", 50, 49, nullptr, 2, 1000, 20000), d = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  a["bracketStop"] = 330, a["bracketTake"] = 360, c["bracketStop"] = 46, d["bracketStop"] = 92;
  ojson bk = book("uk", 2, 3, ojson::array({a, c}));
  bk["watch"] = ojson::array({d});
  const std::string placed = run(b, "UK", "place", st, bk);
  b.fill(b.find("AAA", "BUY"), 2, 349.0);
  b.find("EEE", "BUY")->status = "Cancelled";  // the auction missed it
  b.bars5["AAA"] = {{349.0, 352, 348, 351}}, b.bars5["EEE"] = {{51.0, 51.5, 50.5, 50.8}}, b.bars5["DDD"] = {{101.0, 101, 100, 100.5}};
  ojson answer;  // what the engine answers (null: no answer)
  std::vector<std::map<std::string, std::vector<std::array<double, 4>>>> asked;
  std::vector<std::map<std::string, long long>> heldAsked;  // the positions the rescan was told of, their sessions left
  const auto check5 = [&](int h, int m) {
    at("Europe/London", h, m);
    bridge::Holds hd(b, "UK", "protect", st, 5000, TODAY);
    hd.setRescan([&](const auto& bars, const auto& held) { asked.push_back(bars), heldAsked.push_back(held); return answer; });
    std::string out = hd.run(ojson());
    for (const auto& l : hd.lines()) out += "\n  " + l;
    return out;
  };
  const std::string none = check5(9, 0);
  check(asked.size() == 1 && asked[0].size() == 3 && asked[0].at("AAA").size() == 1 && contains(none, "did not answer") &&
            b.where([](const T& t) { return t.share.symbol == "EEE" && t.order.action == "BUY"; }).size() == 1,
        "the rescan asked about the position, the missed order and the watched share; no answer: nothing changed: " + none);
  check(heldAsked.size() == 1 && heldAsked[0].size() == 1 && heldAsked[0].count("AAA") && heldAsked[0].at("AAA") == 2,
        "the rescan told AAA is held, with its 2 sessions left (bought today, held at most 2), the others not: " + std::to_string(heldAsked.empty() ? 0 : heldAsked[0].size()));
  answer = ojson{{"orders", ojson::array({{{"ticker", "EEE"}, {"limit", 51.0}, {"bracketStop", 48.0}, {"bracketTake", 53.0}, {"days", 1}, {"capital", 1000}},
                                          {{"ticker", "AAA"}, {"limit", 350.0}, {"bracketStop", 340.0}, {"bracketTake", 365.0}, {"days", 2}, {"capital", 1000}},
                                          {{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}};
  const std::string acted = check5(9, 5);
  const auto eee = b.where([](const T& t) { return t.share.symbol == "EEE" && t.order.action == "BUY" && t.status != "Cancelled"; });
  const auto aStop = b.where([](const T& t) { return t.share.symbol == "AAA" && t.order.action == "SELL" && t.order.type == "STP"; });
  check(eee.size() == 1 && eee[0]->order.limit == 51 && b.where([&](const T& t) { return t.order.parentId == eee[0]->id && t.order.type == "STP" && t.order.aux == 48; }).size() == 1,
        "the missed order bought at its rescanned limit with its new stop: " + acted);
  const auto ddd = b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; });
  check(ddd.size() == 1 && ddd[0]->order.limit == 99 && ddd[0]->order.type == "LMT" && ddd[0]->order.tif == "DAY",
        "the watched share over its new limit: a buy working at it, a day order: " + acted);
  check(!aStop.empty() && aStop[0]->order.aux == 340 && contains(acted, "its stop 330 -> 340 (the rescan's)"), "the held position's stop moved to the rescan's: " + acted);
  const ojson rs = state(st)["rescan"];
  check(rs.value("asked", 0) == 3 && rs.value("answered", false) && rs.value("chosen", 0) == 3 && !rs.value("at", std::string()).empty(), "the last rescan kept in the state: " + rs.dump());
  answer = ojson{{"orders", ojson::array({{{"ticker", "EEE"}, {"limit", 51.0}, {"bracketStop", 48.0}, {"days", 1}}, {{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}};
  const std::string dropped = check5(9, 10);
  check(b.where([](const T& t) { return t.share.symbol == "AAA" && t.order.action == "SELL" && t.order.type == "MKT"; }).size() == 1 && contains(dropped, "no longer holds it: sold"),
        "the held position the rescan dropped: sold: " + dropped);
  answer = ojson{{"orders", ojson::array({{{"ticker", "EEE"}, {"limit", 51.0}, {"bracketStop", 48.0}, {"days", 1}}, {{"ticker", "DDD"}, {"limit", 98.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}};
  const std::string moved = check5(9, 15);
  const auto ddd2 = b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; });
  check(ddd2.size() == 1 && ddd2[0]->order.limit == 98 && contains(moved, "the rescan moved its buy 99 -> 98"), "its limit moved: the buy placed again at the new one: " + moved);
  answer = ojson{{"orders", ojson::array({{{"ticker", "EEE"}, {"limit", 51.0}, {"bracketStop", 48.0}, {"days", 1}}})}};
  const std::string droppedBuy = check5(9, 20);
  check(b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; }).empty() && contains(droppedBuy, "the rescan no longer buys it"),
        "a share the rescan no longer holds: its buy cancelled: " + droppedBuy);
  answer = ojson{{"orders", ojson::array({{{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}};
  const std::string late = check5(16, 10);
  check(b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; }).empty(), "30 minutes before the close: no buy: " + late);
  return placed + none + acted + dropped + moved + droppedBuy + late;
}

// A share's opening (learnt by the scan from its bars: openUntil, openDrop): its stop rests that much further down
// until its opening's noise is over, then back at its bracket's level; again each session before its open.
static std::string openingCheck() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-opening.json";
  save(st, ojson::object());
  ojson o = order("XXX", 100, 101, nullptr, 2, 1000, 1000);
  o["bracketTake"] = 105.0, o["bracketStop"] = 95.0, o["openUntil"] = "08:30", o["openDrop"] = 0.04;
  const std::string placed = run(b, "UK", "place", st, book("uk", 2, 5, ojson::array({o})));
  T* buy = b.find("XXX", "BUY");
  const auto stopOf = [&b]() -> T* {
    auto v = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.type == "STP" && t.status != "Cancelled" && t.status != "Filled"; });
    return v.size() == 1 ? v[0] : nullptr;
  };
  check(buy && stopOf() && stopOf()->order.aux == 91.0, "bought in its opening: its stop placed down by its opening's drop: " + placed);
  b.fill(buy, buy->order.qty, 100.0);
  at("Europe/London", 8, 10);
  const std::string early = run(b, "UK", "protect", st, ojson());
  check(stopOf() && stopOf()->order.aux == 91.0 && !contains(early, "opening over"), "kept down through its opening: " + early);
  at("Europe/London", 8, 35);
  const std::string after = run(b, "UK", "protect", st, ojson());
  check(stopOf() && stopOf()->order.aux == 95.0 && contains(after, "its opening over"), "back at its level after it: " + after);
  const std::string quiet = run(b, "UK", "protect", st, ojson());
  check(stopOf() && stopOf()->order.aux == 95.0 && !contains(quiet, "opening"), "moved once: " + quiet);
  const std::string today = TODAY;
  TODAY = dayPlus(today, 1);
  at("Europe/London", 7, 50);
  const std::string next = run(b, "UK", "place", st, book("uk", 2, 5, ojson::array()), TODAY);
  const bool down = stopOf() && stopOf()->order.aux == 91.0 && contains(next, "kept down through its opening");
  at("Europe/London", 8, 30);
  const std::string open2 = run(b, "UK", "protect", st, ojson(), TODAY);
  TODAY = today;
  check(down, "the next session: down again before its open: " + next);
  check(stopOf() && stopOf()->order.aux == 95.0 && contains(open2, "its opening over"), "the next session: back at its level from its openUntil: " + open2);
  return placed + early + after + next + open2;
}

// The learnt limits through the session (the scan's tables from the shares' 5-minute bars): a buy placed at the dip
// that pays most now, none when no dip pays (a working buy cancelled); a held share's take-profit and stop moved to the
// bracket learnt for now (among those that gain, the one whose stop-out its gain wins back soonest).
static std::string learntLimitsCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-learnt.json";
  ojson a = order("AAA", 350, 349, nullptr, 2, 1000, 20000), d = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  a["bracketStop"] = 330, a["bracketTake"] = 360, d["bracketStop"] = 92;
  ojson sc = ojson::array();  // AAA's brackets: only a take of 1 move and a stop of half a move gain
  for (int q = 0; q < 16; ++q) sc.push_back(q == 1 * 4 + 0 ? 0.002 : -0.001);
  a["brackets"] = {{"rows", ojson::array({{{"minute", 480}, {"left", 2}, {"rest", 0.04}, {"score", sc}}})}};
  d["dips"] = {{"minute", ojson::array({480})}, {"rest", ojson::array({0.02})}, {"score", ojson::array({ojson::array({0.001, 0.003, -0.001, -0.002, -0.003, -0.004, -0.005})})}};
  ojson bk = book("uk", 2, 3, ojson::array({a}));
  bk["watch"] = ojson::array({d});
  const std::string placed = run(b, "UK", "place", st, bk);
  b.fill(b.find("AAA", "BUY"), 2, 349.0);
  b.bars5["AAA"] = {{349.0, 352, 348, 351}}, b.bars5["DDD"] = {{100.0, 100.5, 99.8, 100.0}};
  ojson answer{{"orders", ojson::array({{{"ticker", "AAA"}, {"held", true}, {"bracketTake", nullptr}, {"bracketStop", nullptr}, {"days", 2}, {"expected", 0.001}},
                                         {{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}};
  const auto check5 = [&](int h, int m) {
    at("Europe/London", h, m);
    bridge::Holds hd(b, "UK", "protect", st, 5000, TODAY);
    hd.setRescan([&](const auto&, const auto&) { return answer; });
    std::string out = hd.run(ojson());
    for (const auto& l : hd.lines()) out += "\n  " + l;
    return out;
  };
  const std::string first = check5(9, 0);
  const auto ddd = b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; });
  check(ddd.size() == 1 && ddd[0]->order.limit == 99.5 && contains(first, "at the dip most likely to end in a net profit now"), "bought at the learnt dip (a quarter of its 2% move left under 100): " + first);
  const auto aTake = b.where([](const T& t) { return t.share.symbol == "AAA" && t.order.action == "SELL" && t.order.type == "LMT" && t.status != "Cancelled"; });
  const auto aStop = b.where([](const T& t) { return t.share.symbol == "AAA" && t.order.action == "SELL" && t.order.type == "STP" && t.status != "Cancelled"; });
  check(aTake.size() == 1 && aTake[0]->order.limit == 365.5 && aStop.size() == 1 && aStop[0]->order.aux == 343.5 && contains(first, "(learnt for now)"),
        "the held share's bracket learnt for now: a take 4% over 351, a stop 2% under it: " + first);
  const ojson rec = state(st)["intraday"];  // the day's record for the desk's 5-minute charts
  check(rec.value("day", std::string()) == TODAY && rec["bars"].contains("DDD") && rec["bars"]["DDD"][0][0] == "08:00" && rec["bars"]["DDD"][0][4] == 100.0 &&
            rec["levels"][TODAY]["DDD"].back()[1] == 99.5 && rec["levels"][TODAY]["DDD"].back()[3] == 95.0 && rec["levels"][TODAY]["AAA"].back()[2] == 365.5 &&
            rec["levels"][TODAY]["AAA"].back()[3] == 343.5 && rec["levels"][TODAY]["AAA"].back()[0] == "09:00",
        "the day's record: today's bars as read, the levels working at the check: " + rec.dump());
  ojson s2 = state(st);
  s2["plans"]["DDD"]["dips"]["score"] = ojson::array({ojson::array({-0.001, -0.002, -0.001, -0.002, -0.003, -0.004, -0.005})});
  save(st, s2);
  const std::string none = check5(9, 5);
  check(b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; }).empty() && contains(none, "no dip pays now: its buy cancelled"),
        "no dip pays now: its buy cancelled: " + none);
  return placed + first + none + "\n";
}

// A rescan buy placed at a dip under the engine's limit: its bracket moved with it, the take-profit and the stop at their
// learnt distances from the buy, never a stop over the price paid (EU SIFG 17 Dec: bought at 2.555, its stop at 2.635).
static std::string dipBracketCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-dipbracket.json";
  ojson d = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  d["bracketStop"] = 92;
  d["dips"] = {{"minute", ojson::array({480})}, {"rest", ojson::array({0.02})}, {"score", ojson::array({ojson::array({0.001, 0.003, -0.001, -0.002, -0.003, -0.004, -0.005})})}};
  ojson bk = book("uk", 2, 3, ojson::array());
  bk["watch"] = ojson::array({d});
  const std::string placed = run(b, "UK", "place", st, bk);
  b.bars5["DDD"] = {{100.0, 100, 89.8, 90.0}};  // fallen 10% since the engine's limit
  const ojson answer{{"orders", ojson::array({{{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 98.0}, {"bracketTake", 102.0}, {"days", 1}, {"capital", 1000}}})}};
  at("Europe/London", 9, 0);
  bridge::Holds hd(b, "UK", "protect", st, 5000, TODAY);
  hd.setRescan([&](const auto&, const auto&) { return answer; });
  std::string out = hd.run(ojson());
  for (const auto& l : hd.lines()) out += "\n  " + l;
  const auto buy = b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; });
  check(buy.size() == 1 && buy[0]->order.limit == 89.5, "bought at the dip, a quarter of its 2% move under 90: " + out);
  const int id = buy.empty() ? -1 : buy[0]->id;
  const auto stop = b.where([&](const T& t) { return t.order.parentId == id && t.order.type == "STP"; });
  const auto take = b.where([&](const T& t) { return t.order.parentId == id && t.order.type == "LMT"; });
  // 98 and 102 are 1% under and 3% over the engine's 99: from 89.5, 88.6 (down to 88.5) and 92.2 (up to 92.5)
  check(stop.size() == 1 && stop[0]->order.aux == 88.5 && take.size() == 1 && take[0]->order.limit == 92.5,
        "its stop 1% under the buy and its take-profit 3% over it, not at the engine's 98 and 102: " + out);
  const ojson p = state(st)["plans"]["DDD"];
  check(p["bracketStopAt"].get<double>() < p["limit"].get<double>() && p["bracketTake"].get<double>() > p["limit"].get<double>(),
        "the plan's bracket around its buy: " + p.dump());
  return placed + out + "\n";
}

// A scan during the session: its learnt tables reach the book's plans at the next check (by the engine's name),
// nothing else changed; the check then buys at the learnt dip.
static std::string refreshTablesCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-refresh.json";
  ojson d = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  d["bracketStop"] = 92;
  ojson e = order("EEE", 50, 49.5, nullptr, 2, 1000, 20000);
  e["bracketStop"] = 46;
  ojson bk = book("uk", 2, 3, ojson::array({e}));
  bk["watch"] = ojson::array({d});
  const std::string placed = run(b, "UK", "place", st, bk);
  check(!state(st)["plans"]["DDD"].contains("dips"), "placed without tables");
  b.bars5["DDD"] = {{100.0, 100.5, 99.8, 100.0}};
  b.bars5["EEE"] = {{50.0, 50.2, 49.4, 49.5}};
  ojson d2 = d;
  d2["limit"] = 50.0;  // another limit in the newer scan: not taken from it (only its tables)
  d2["dips"] = {{"minute", ojson::array({480})}, {"rest", ojson::array({0.02})}, {"score", ojson::array({ojson::array({0.001, 0.003, -0.001, -0.002, -0.003, -0.004, -0.005})})}};
  ojson newer = book("uk", 2, 3, ojson::array());
  newer["watch"] = ojson::array({d2});
  at("Europe/London", 9, 0);
  bridge::Holds hd(b, "UK", "protect", st, 5000, TODAY);
  const auto rescan = [&](const auto&, const auto&) {
    return ojson{{"orders", ojson::array({{{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}},
                                          {{"ticker", "EEE"}, {"limit", 49.5}, {"bracketStop", 47.0}, {"days", 1}, {"capital", 1000}}})}};
  };
  hd.setRescan(rescan);
  std::string out = hd.run(ojson::parse(newer.dump()));
  for (const auto& l : hd.lines()) out += "\n  " + l;
  const ojson pl = state(st)["plans"]["DDD"];
  check(pl.contains("dips") && pl.value("limit", 0.0) != 50.0 && contains(out, "learnt tables refreshed from the newest scan for 1 share"), "the newer scan's tables in the plan, its limit not: " + out);
  const auto ddd = b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; });
  check(ddd.size() == 1 && ddd[0]->order.limit == 99.5, "bought at the refreshed table's dip: " + out);
  const auto eee = [&] { return b.where([](const T& t) { return t.share.symbol == "EEE" && t.order.action == "BUY" && t.status != "Cancelled"; }); };
  check(eee().empty() && contains(out, "1 share the newest scan no longer lists, no longer bought today: EEE"),
        "a share the newest scan dropped: not bought on its older tables: " + placed + out);
  // a later scan lists it again: bought again
  ojson later = newer;
  later["watch"] = ojson::array({d2, e});
  at("Europe/London", 9, 5);
  bridge::Holds h2(b, "UK", "protect", st, 5000, TODAY);
  h2.setRescan(rescan);
  std::string again = h2.run(ojson::parse(later.dump()));
  for (const auto& l : h2.lines()) again += "\n  " + l;
  check(eee().size() == 1 && !state(st)["plans"]["EEE"].contains("dropped"), "listed again by a later scan: bought: " + again);
  return placed + out + "\n" + again + "\n";
}

// A market with no money at the placing, given money by a scan during the session: the check takes the market's
// money from the newest split, watches the book's shares not planned yet, and the rescan buys one.
static std::string fundedLaterCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-funded.json";
  ojson d = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  d["bracketStop"] = 92;
  ojson bk = book("uk", 2, 3, ojson::array({d}));
  bk["budget"] = {{"total", 0.0}};
  const std::string placed = run(b, "UK", "place", st, bk);
  check(b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY"; }).empty(), "no money at the placing: nothing placed: " + placed);
  b.bars5["DDD"] = {{100.0, 100.5, 99.8, 100.0}};
  ojson funded = book("uk", 2, 3, ojson::array({d}));
  funded["budget"] = {{"total", 5000.0}};
  at("Europe/London", 11, 0);
  bridge::Holds hd(b, "UK", "protect", st, 5000, TODAY);
  hd.setRescan([&](const auto& bars, const auto&) {
    return bars.count("DDD") ? ojson{{"orders", ojson::array({{{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}} : ojson{{"orders", ojson::array()}};
  });
  std::string out = hd.run(ojson::parse(funded.dump()));
  for (const auto& l : hd.lines()) out += "\n  " + l;
  const ojson s2 = state(st);
  check(s2.value("money", 0.0) == 5000 && contains(out, "the market's money from the newest split: 5000"), "the market's money from the newest split: " + out);
  const auto ddd = b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; });
  check(contains(out, "1 more share watched") && ddd.size() == 1 && ddd[0]->order.limit == 99, "watched from now, bought by the rescan: " + out);
  return placed + out + "\n";
}

int main() {
  TODAY = std::format("{:%F}", floor<days>(system_clock::now()));
  dir = fs::temp_directory_path() / ("holds-check-" + std::to_string(::getpid()));
  fs::create_directories(dir);
  const bool quiet = std::getenv("QUIET") != nullptr;
  const auto show = [&](const std::string& out, const char* ok) {
    if (!quiet) std::cout << out;
    std::cout << ok << "\n";
  };
  show(closeCatchUp(), "the close missed: caught up in the evening (the day's buy recorded, nothing offered; once when run again); OK");
  show(adoptAcrossDates(), "APAC across dates: what IBKR holds that the book bought is recorded (from its plan, or its fills); a share bought by hand is not; OK");
  show(ukNoPrice(), "UK without IBKR's price: the buy skipped with its reason; OK");
  show(holdBook(), "hold book: bought in the opening auction only; offered at each close at or above its exit level; sold at any price on its last day; OK");
  show(todayNoStop(), "never without a stop: a buy of today found without one at a check, 15% down, given one under the price now with its take-profit, one cancelling the other, once; OK");
  show(guardRechecks(), "the guard asks IBKR again before it protects: a position its stop sold since gets no second stop; OK");
  show(noStopGuarded(), "never without a stop: a day's trade bought without one, already 15% down, given one under the price now, for the day; OK");
  show(strategyBook(), "strategy book: held with no exit level; OK");
  show(euBook(), "Europe: an EXCHANGE:CODE order in euros, good only through Paris's opening auction; OK");
  show(bracketBook(), "intraday bracket: the buy the parent, a take-profit limit and a stop its day-order children, the last transmitting all; OK");
  show(bracketHold(), "held over two sessions: its bracket good till cancelled, kept at the first close, placed again by the 5-minute protection when it stopped working, sold at the second close; OK");
  check(bridge::tickerOf({7, "WKL", "SMART", "AEB", "EUR"}, "EU") == "AMS:WKL" && bridge::tickerOf({8, "IFX", "IBIS", "IBIS", "EUR"}, "INDEX") == "FRA:IFX" &&
            bridge::tickerOf({9, "BRK B", "SMART", "NYSE", "USD"}, "US") == "BRK.B" && bridge::tickerOf({10, "VTU", "LSE", "LSE", "GBP"}, "UK") == "VTU",
        "tickerOf: the engine's name of an IBKR share");
  show(openingCheck(), "a share's opening: its stop kept down by its learnt drop until its opening's noise is over, then back at its level; again before each open; OK");
  show(learntLimitsCheck(), "the learnt limits through the session: a buy at the dip that pays most now, none when no dip pays; a held share's bracket learnt for now; OK");
  show(dipBracketCheck(), "a rescan buy at a dip under the engine's limit: its bracket moved with it, its stop under the buy; OK");
  show(refreshTablesCheck(), "a scan during the session: its learnt tables refresh the plans at the next check (nothing else), the buy at the refreshed dip; a share it no longer lists not bought, bought again when listed again; OK");
  show(fundedLaterCheck(), "a market given money during the session: its money from the newest split at the next check, its book's shares watched, the rescan buys; OK");
  show(rescanCheck(), "the 5-minute rescan: its book is the book now: a held position's new bracket, a dropped one sold; a buy working at each new limit with its stop, moved with it, cancelled when dropped; nothing without an answer or near the close; OK");
  show(auctionFallbackCheck(), "the opening auction's check: an auction-only buy not bought though the share opened under its limit placed again at the limit with its bracket, once; over its limit, or bought, left; OK");
  show(liquidateBook(), "leftovers: an earlier day's position sold at the next price, its stops cancelled, once; OK");
  show(usBook(), "US: BRK.B as BRK B, routed SMART, good only through New York's opening auction; OK");
  show(apacBook(), "Asia-Pacific: ASX until 10:12 Sydney, SGX until 09:02 Singapore in round lots; OK");
  show(indexBook(), "INDEX: a Xetra ETF on IBIS, good only through Frankfurt's opening auction; OK");
  show(legacyPositions(), "hold book: an earlier book's positions do not take the live book's slots; OK");
  show(unsoldProtected(), "hold book: a last-day sale IBKR refuses leaves the position under its stop and take-profit (good till cancelled), kept by the next checks; OK");
  show(closeOrdersRefused(), "hold book: where the exchange takes no LOC or MOC, a day limit at the exit level (the last day: at market); OK");
  show(closeThroughSmart(), "hold book: an exchange refusing closing orders sent to it takes them through smart routing: the last day sold in the closing auction; OK");
  show(goneCancelled(), "a position no longer held: dropped, its leftover orders cancelled; OK");
  show(flattenCheck(), "flatten: the named positions sold at the next price, their working orders cancelled first; OK");
  fs::remove_all(dir);
}
