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
  bk["orders"] = ojson::array();
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", true}, {"exitAbove", nullptr}, {"expected", 0.004}}});
  const std::string kept = run(b, "UK", "place", st, bk);
  check(state(st)["positions"].contains("XXX") && b.where([](const T& t) { return endsWith(t.order.ref, "-exit"); }).empty(), kept);
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", false}, {"exitAbove", 0.02}, {"expected", -0.001}}});
  const std::string dropped = run(b, "UK", "place", st, bk);
  auto out = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && endsWith(t.order.ref, "-exit"); });
  check(out.size() == 1 && out[0]->order.type == "MKT" && out[0]->order.qty == 990 && contains(dropped, "no longer holds it"), dropped);
  const std::string again2 = run(b, "UK", "place", st, bk);
  check(contains(again2, "already sold at the open today") && b.where([](const T& t) { return endsWith(t.order.ref, "-exit"); }).size() == 1, again2);
  const auto n = b.where([](const T& t) { return t.order.action == "SELL"; }).size();
  const std::string closed2 = run(b, "UK", "close", st, ojson());
  check(b.where([](const T& t) { return t.order.action == "SELL"; }).size() == n && contains(closed2, "being sold since the open"), closed2);
  return placed + closed + last + kept + dropped + closed2;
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

// The 5-minute checks: the learnt rule kept at the placing; the stop trailed in place, a loser sold, nothing without a rule.
static std::string bracketIntraday() {
  std::string out;
  const ojson rule{{"cut", 2.0}, {"takeCap", 3.0}, {"be", 1.0}, {"trailAt", 1.5}, {"trail", 1.0}};
  for (const std::string kase : {"trail", "cut", "fixed"}) {
    at("America/New_York", 9, 20);
    FakeBroker b;
    const fs::path st = dir / ("holds-US-intraday-" + kase + ".json");
    ojson o = bracketOrder();
    o["sigma"] = 0.01;
    ojson bk = book("uk", 1, 5, ojson::array({o}));
    if (kase != "fixed") bk["intraday"] = rule;
    run(b, "US", "place", st, bk);
    T* buy = b.find("BRK B", "BUY");
    b.fill(buy, buy->order.qty, 482);
    auto sells = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL"; });
    T *take = sells[0], *stop = sells[1];
    const double close = kase == "cut" ? 482 * (1 - 0.021) : 482 * 1.016;  // -2.1 sigma, or +1.6 sigma
    b.bars5["BRK B"] = {{482, 483, 481, 482.5}, {482.5, close + 0.5, std::min(close, 482.0) - 0.5, close}};
    at("America/New_York", 10, 40);
    const std::string prot = run(b, "US", "protect", st, ojson());
    if (kase == "trail") {
      check(stop->order.aux > 484 && stop->order.aux <= close * 0.99 + 1e-9 && b.modified.size() == 1 && contains(prot, "stop raised"), "the stop trailed in place: " + prot);
      check(take->order.limit >= 489.6 && stop->status != "Cancelled", "the take-profit not raised, the bracket kept: " + prot);
      const std::string again = run(b, "US", "protect", st, ojson());
      check(b.modified.size() == 1, "not changed again at the same level: " + again);
    } else if (kase == "cut") {
      const auto sold = b.where([](const T& t) { return startsWith(t.order.ref, "ofm-USSX-"); });
      check(take->status == "Cancelled" && stop->status == "Cancelled" && sold.size() == 1 && sold[0]->order.type == "MKT" && sold[0]->order.qty == buy->order.qty &&
                contains(prot, "sold"),
            "a loser 2 sigma down sold: " + prot);
    } else {
      check(b.modified.empty() && b.where([](const T& t) { return startsWith(t.order.ref, "ofm-USSX-"); }).empty(), "no rule: the fixed bracket: " + prot);
    }
    out += prot + "\n";
  }
  return out;
}

// The checks follow the volatility: a position moving 4 times its normal is checked every 2 minutes on 1-minute bars;
// a calm one every 15 minutes (5 at the normal: the expected move between checks kept)
static std::string adaptiveChecks() {
  at("America/New_York", 9, 20);
  FakeBroker b;
  const fs::path st = dir / "holds-US-adaptive.json";
  ojson o = bracketOrder();
  o["sigma"] = 0.01;
  ojson bk = book("uk", 2, 5, ojson::array({o}));
  bk["intraday"] = ojson{{"cut", 5.0}, {"takeCap", 0.0}, {"be", 0.0}, {"trailAt", 0.0}, {"trail", 1.0}};
  run(b, "US", "place", st, bk);
  T* buy = b.find("BRK B", "BUY");
  b.fill(buy, buy->order.qty, 482);
  std::vector<std::array<double, 4>> wild, calm;
  for (int q = 0; q < 8; ++q) {
    const double c = 482 * (q % 2 ? 1.005 : 0.995);  // +-0.5% a 5-minute bar: about 4.4 times its normal (0.11%)
    wild.push_back({c, c, c, c});
  }
  for (int q = 0; q < 31; ++q) {
    const double c = 482 * (q % 2 ? 1.0001 : 0.9999);  // +-0.01% a minute: a fraction of its normal
    calm.push_back({c, c, c, c});
  }
  b.bars5["BRK B"] = wild, b.bars1["BRK B"] = calm;
  at("America/New_York", 10, 40);
  const std::string fast = run(b, "US", "protect", st, ojson());
  check(bridge::num(state(st), "protectEvery") == 2 && b.barsAsked.back() == 5 && contains(fast, "checks every 2 minutes"), "volatile: checked every 2 minutes: " + fast);
  at("America/New_York", 10, 42);
  const std::string slow = run(b, "US", "protect", st, ojson());
  check(b.barsAsked.back() == 1 && bridge::num(state(st), "protectEvery") == 15 && contains(slow, "checks every 15 minutes"), "then 1-minute bars; calm: every 15 minutes: " + slow);
  return fast + "\n" + slow;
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

// The daily opening reset: a position held into its second session is kept under its bracket when the session opens
// within the engine's range (openKeep), and sold at once, its bracket cancelled, when it opens outside it
static std::string openResetCheck() {
  std::string out;
  for (const std::string kase : {"inside", "outside", "update"}) {
    at("America/New_York", 9, 20);
    FakeBroker b;
    const fs::path st = dir / ("holds-US-reset-" + kase + ".json");
    ojson o = bracketOrder();
    o["days"] = 2, o["openKeep"] = kase == "update" ? ojson{{"lo", 400.0}, {"hi", 600.0}} : ojson{{"lo", 470.0}, {"hi", 488.0}};
    run(b, "US", "place", st, book("uk", 2, 5, ojson::array({o})));
    T* buy = b.find("BRK B", "BUY");
    b.fill(buy, buy->order.qty, 482);
    at("America/New_York", 15, 52);
    run(b, "US", "close", st, ojson());
    check(state(st)["positions"]["BRK B"].contains("openKeep"), "the range kept with the position: " + state(st).dump());
    const std::string next = std::format("{:%F}", sys_days{bridge::parseDay(TODAY).time_since_epoch()} + days(1));
    const double open = kase == "inside" ? 485.0 : 466.0;
    b.bars5["BRK B"] = {{open, open + 1, open - 1, open + 0.5}};
    if (kase == "update") {  // the next morning's placing: last evening's range for today's open; before the open, no reset
      at("America/New_York", 9, 20);
      ojson bk = book("uk", 2, 5, ojson::array());
      bk["updates"] = ojson::array({{{"ticker", "BRK.B"}, {"keep", true}, {"exitAbove", nullptr}, {"openKeep", {{"lo", 470.0}, {"hi", 488.0}}}}});
      const std::string morning = run(b, "US", "place", st, bk, next);
      check(bridge::num(state(st)["positions"]["BRK B"]["openKeep"], "lo") == 470.0 && contains(morning, "today's open is kept within") && !contains(morning, "opening reset"),
            "the evening's range taken; nothing before the open: " + morning);
    }
    at("America/New_York", 9, 40);
    const std::string prot = run(b, "US", "protect", st, ojson(), next);
    const auto working = [](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL" && t.status != "Cancelled" && t.order.type != "MKT"; };
    const auto sold = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL" && endsWith(t.order.ref, "-reset"); });
    if (kase == "inside")
      check(sold.empty() && b.where(working).size() == 2 && contains(prot, "kept under its bracket"), "opened inside its range: kept: " + prot);
    else  // outside, or (update) outside the evening's narrower range
      check(sold.size() == 1 && sold[0]->order.qty == buy->order.qty && b.where(working).empty() && contains(prot, "the opening reset sells it"),
            "opened outside its range: sold, its bracket cancelled: " + prot);
    const std::string again = run(b, "US", "protect", st, ojson(), next);
    check(!contains(again, "opening reset") && !contains(again, "placed again"), "once a session, and no bracket placed again: " + again);
    out += prot + "\n";
  }
  return out;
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

// The buys that missed at the open, watched through the session: bought at the limit once a 5-minute bar closes at or
// under it (once, with its bracket, a day order); not while over it; not near the close; not a share bought today already.
static std::string missedBuysCheck() {
  std::string out;
  for (const std::string kase : {"back", "late", "sold"}) {
    at("America/New_York", 9, 20);
    FakeBroker b;
    const fs::path st = dir / ("holds-US-missed-" + kase + ".json");
    ojson o = bracketOrder();
    o["days"] = 2;
    run(b, "US", "place", st, book("uk", 2, 5, ojson::array({o})));
    T* buy = b.find("BRK B", "BUY");
    if (kase == "sold") {  // bought in the fallback and sold by its stop since: not bought again today
      buy->status = "Cancelled";
      b.bars5["BRK B"] = {{482.0, 487, 481, 485}};
      at("America/New_York", 9, 35);
      run(b, "US", "protect", st, ojson());
      T* again = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "BUY"; }).back();
      b.fill(again, again->order.qty, 483);
      T* stop = b.where([&](const T& t) { return t.order.parentId == again->id && t.order.type == "STP"; })[0];
      b.fill(stop, stop->order.qty, 470);  // sold by its stop since
    } else {
      buy->status = "Cancelled";
      b.bars5["BRK B"] = {{486.0, 487, 485, 486}};  // opened over its limit (484)
      at("America/New_York", 9, 35);
      const std::string first = run(b, "US", "protect", st, ojson());
      check(contains(first, "over its limit") && !contains(first, "bought later"), "opened over its limit: not bought at the open: " + first);
      b.bars5["BRK B"].push_back({486, 486, 484.5, 485});  // still over
      at("America/New_York", 9, 45);
      const std::string over = run(b, "US", "protect", st, ojson());
      check(!contains(over, "bought later"), "the price still over its limit: watched, not bought: " + over);
    }
    b.bars5["BRK B"].push_back({485, 485, 482, 483.5});  // a 5-minute close under the limit
    at("America/New_York", kase == "late" ? 15 : 10, kase == "late" ? 40 : 5);
    const std::string prot = run(b, "US", "protect", st, ojson());
    const auto buys = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "BUY"; });
    if (kase == "back") {
      const T* late = buys.back();
      const auto children = b.where([&](const T& t) { return t.order.parentId == late->id; });
      check(buys.size() == 2 && late->order.limit == 484 && late->order.tif == "DAY" && children.size() == 2 && contains(prot, "bought later"),
            "back at its limit: bought at the limit with its bracket, a day order: " + prot);
      const std::string again = run(b, "US", "protect", st, ojson());
      check(b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "BUY"; }).size() == 2 && !contains(again, "bought later"),
            "once a share a day: " + again);
    } else {
      check(!contains(prot, "bought later"), (kase == "late" ? "30 minutes before the close: not bought: " : "bought today already: not again: ") + prot);
    }
    out += prot + "\n";
  }
  return out;
}

// The watchlist: not placed at the open; a watched share bought at its limit once a 5-minute close comes down to it,
// in the engine's order, only into a free slot of the book; with its bracket.
static std::string watchlistCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-watch.json";
  ojson bk = book("uk", 2, 2, ojson::array({order("AAA", 350, 349, nullptr, 2, 1000, 20000)}));  // two slots: one order
  ojson w1 = order("BBB", 120, 118, nullptr, 2, 1000, 20000), w2 = order("CCC", 80, 79, nullptr, 2, 1000, 20000), w3 = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  w1["expected"] = 0.001, w2["expected"] = 0.003, w3["expected"] = 0.002;
  w1["bracketStop"] = 110, w2["bracketStop"] = 74, w3["bracketStop"] = 92;
  bk["watch"] = ojson::array({w2, w1, w3});  // the engine's order (CCC first: its ranking, not the expected gain)
  const std::string placed = run(b, "UK", "place", st, bk);
  const auto buys = [&](const std::string& s) { return b.where([&](const T& t) { return t.share.symbol == s && t.order.action == "BUY"; }).size(); };
  check(buys("AAA") == 1 && buys("BBB") + buys("CCC") + buys("DDD") == 0 && contains(placed, "3 more shares watched"), "the watchlist not placed at the open: " + placed);
  b.bars5["BBB"] = {{120.0, 121, 119, 120.5}}, b.bars5["CCC"] = {{80.0, 81, 79.5, 80.5}}, b.bars5["DDD"] = {{100.0, 101, 99.5, 100.5}};
  at("Europe/London", 9, 0);
  const std::string over = run(b, "UK", "protect", st, ojson());
  check(buys("BBB") + buys("CCC") + buys("DDD") == 0 && !contains(over, "bought later"), "the watched shares over their limits: not bought: " + over);
  b.bars5["BBB"].push_back({120, 120, 117, 117.5}), b.bars5["CCC"].push_back({80, 80, 78, 78.5}), b.bars5["DDD"].push_back({100, 100, 98, 98.5});
  at("Europe/London", 9, 5);
  const std::string prot = run(b, "UK", "protect", st, ojson());
  const auto ccc = b.where([](const T& t) { return t.share.symbol == "CCC" && t.order.action == "BUY"; });
  check(buys("CCC") == 1 && buys("BBB") + buys("DDD") == 0 && ccc[0]->order.limit == 79 && b.where([&](const T& t) { return t.order.parentId == ccc[0]->id; }).size() >= 1 &&
            contains(prot, "on the watchlist"),
        "all three at their limits, one slot free: the engine's first (CCC) bought at its limit with its stop: " + prot);
  const std::string again = run(b, "UK", "protect", st, ojson());
  check(buys("BBB") + buys("DDD") == 0 && buys("CCC") == 1, "the slots full: no more: " + again);
  return placed + prot;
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

// The 5-minute rule on a position held from an earlier day (its buy price and daily volatility in the book, its
// bracket placed the day it was bought): its stop trailed as a position bought today would be.
static std::string heldRule() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  b.fillList.push_back(bot("AAA", 10, 100.0, "ofm-UKH-2026-12-01", "xAAA"));
  const fs::path st = dir / "holds-UK-held-rule.json";
  ojson positions = ojson::object();
  positions["AAA"] = {{"conId", 1}, {"qty", 10}, {"entry", 100.0}, {"since", "2026-12-01"}, {"closes", 1}, {"days", 2}, {"sigma", 0.01},
                      {"bracketTake", 110.0}, {"bracketStop", 95.0}};
  save(st, {{"positions", positions}, {"pending", ojson::object()}});
  const bridge::Share aaa{bridge::test::conIds().at("AAA"), "AAA", "LSE", "LSE", "GBP"};
  b.place(aaa, bridge::NewOrder::of("SELL", "LMT", 10, 110, 0, "ofm-UKST-2026-12-01", "GTC").oca("g"));
  b.place(aaa, bridge::NewOrder::of("SELL", "STP", 10, 0, 95, "ofm-UKSL-2026-12-01", "GTC").oca("g"));
  ojson bk = book("uk", 2, 5, ojson::array());
  bk["intraday"] = ojson{{"cut", 0.0}, {"takeCap", 0.0}, {"be", 1.0}, {"trailAt", 1.5}, {"trail", 1.0}};
  run(b, "UK", "place", st, bk);
  b.bars5["AAA"] = {{100, 101, 100, 100.5}, {100.5, 102.2, 100.4, 102.0}};  // +2 sigma over its buy
  at("Europe/London", 9, 0);
  const std::string prot = run(b, "UK", "protect", st, ojson());
  T* stop = b.where([](const T& t) { return t.order.ref == "ofm-UKSL-2026-12-01"; })[0];
  check(stop->order.aux > 100 && contains(prot, "stop raised"), "a position held from an earlier day: its stop trailed by the 5-minute rule: " + prot);
  return prot;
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
  check(sells.size() == 2 && sells[0]->order.type == "LOC" && sells[1]->order.type == "LMT" && sells[1]->order.limit == 101.5 && sells[1]->order.tif == "DAY", closed);
  check(sells[1]->status == "Submitted" && contains(closed, "for the rest of the day instead: live"), closed);
  ojson s = state(st);
  sells[1]->status = "Cancelled";
  s["positions"]["XXX"]["closes"] = 4, s["positions"]["XXX"]["offered"] = "2000-01-01";
  save(st, s);
  const std::string last = run(b, "UK", "close", st, ojson());
  auto s2 = b.where([](const T& t) { return t.order.action == "SELL" && t.order.type != "STP"; });
  check(s2.size() == 4 && s2[2]->order.type == "MOC" && s2[3]->order.type == "LMT" && contains(last, "limit at the 20-day low instead: live"), last);
  return closed + last;
}

// 8 Dec, MOON: a day's trade bought without a stop, already 15% under its price paid: the guard gives it one, the
// book's median distance under the price now (not under the price paid, which would sell it at once), good for the day.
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
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", true}, {"exitAbove", nullptr}}});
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
  bk["orders"] = ojson::array();
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", false}, {"exitAbove", nullptr}}});
  const std::string dropped = run(b, "UK", "place", st, bk);
  auto out = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && endsWith(t.order.ref, "-exit"); });
  check(out.size() == 1 && out[0]->order.type == "MKT" && out[0]->order.qty == 990, dropped);
  return placed + closed + dropped;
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
  show(holdBook(), "hold book: bought in the opening auction only; offered at each close at or above its exit level; sold at any price on its last day; updated every morning; OK");
  show(todayNoStop(), "never without a stop: a buy of today found without one at a check, 15% down, given one under the price now with its take-profit, one cancelling the other, once; OK");
  show(noStopGuarded(), "never without a stop: a day's trade bought without one, already 15% down, given one under the price now, for the day; OK");
  show(strategyBook(), "strategy book: held with no exit level, sold at the open when the strategy drops it; OK");
  show(euBook(), "Europe: an EXCHANGE:CODE order in euros, good only through Paris's opening auction; OK");
  show(bracketBook(), "intraday bracket: the buy the parent, a take-profit limit and a stop its day-order children, the last transmitting all; OK");
  show(adaptiveChecks(), "the checks follow the volatility: every 2 minutes on 1-minute bars when it is 4 times its normal, every 15 when calm; OK");
  show(bracketHold(), "held over two sessions: its bracket good till cancelled, kept at the first close, placed again by the 5-minute protection when it stopped working, sold at the second close; OK");
  show(bracketIntraday(), "the 5-minute checks: the learnt rule kept at the placing; the stop trailed in place, a loser 2 sigma down sold (its bracket cancelled), nothing changed without a rule; OK");
  show(heldRule(), "the 5-minute rule on every active position: one held from an earlier day has its stop trailed; OK");
  show(watchlistCheck(), "the watchlist: not placed at the open; a watched share bought at its limit once a 5-minute close comes down to it, in the engine's order, only into a free slot, with its stop; OK");
  show(missedBuysCheck(), "the buys missed at the open: watched through the session, bought at the limit with the bracket once a 5-minute close is back under it; once, not near the close, not a share bought today; OK");
  show(auctionFallbackCheck(), "the opening auction's check: an auction-only buy not bought though the share opened under its limit placed again at the limit with its bracket, once; over its limit, or bought, left; OK");
  show(openResetCheck(), "the daily opening reset: kept under its bracket when the session opens within its range, sold at once (its bracket cancelled) outside it; the evening's range taken at the morning placing, nothing before the open; OK");
  show(liquidateBook(), "leftovers: an earlier day's position sold at the next price, its stops cancelled, once; OK");
  show(usBook(), "US: BRK.B as BRK B, routed SMART, good only through New York's opening auction; OK");
  show(apacBook(), "Asia-Pacific: ASX until 10:12 Sydney, SGX until 09:02 Singapore in round lots; OK");
  show(indexBook(), "INDEX: a Xetra ETF on IBIS, good only through Frankfurt's opening auction; OK");
  show(legacyPositions(), "hold book: an earlier book's positions do not take the live book's slots; OK");
  show(closeOrdersRefused(), "hold book: where the exchange takes no LOC or MOC, a day limit at the exit level (the last day: at the 20-day low); OK");
  show(goneCancelled(), "a position no longer held: dropped, its leftover orders cancelled; OK");
  show(flattenCheck(), "flatten: the named positions sold at the next price, their working orders cancelled first; OK");
  fs::remove_all(dir);
}
