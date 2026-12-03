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
  T* sell = b.find("XXX", "SELL");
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
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", true}, {"exitAbove", 0.02}, {"expected", 0.004}}});
  const std::string kept = run(b, "UK", "place", st, bk);
  check(bridge::num(state(st)["positions"]["XXX"], "exitAbove") == 0.02 && contains(kept, "+1.20% -> +2.00%"), kept);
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

static std::string bracketRebuy() {
  at("America/New_York", 9, 20);
  FakeBroker b;
  const fs::path st = dir / "holds-US-rebuy.json";
  ojson o = bracketOrder();
  o["bracketRebuy"] = 460.8;
  const std::string placed = run(b, "US", "place", st, book("uk", 1, 5, ojson::array({o})));
  T* buy = b.find("BRK B", "BUY");
  auto sells = b.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL"; });
  check(sells.size() == 2 && contains(placed, "bought back at"), placed);
  at("America/New_York", 10, 0);
  const std::string quiet = run(b, "US", "protect", st, ojson());
  const auto isRb = [](const T& t) { return startsWith(t.order.ref, "ofm-USSR-"); };
  check(b.where(isRb).empty(), "no buy-back before the stop sold: " + quiet);
  b.fill(buy, buy->order.qty, 482);
  T* stop = sells[1];
  b.fill(stop, stop->order.qty, 460.5);
  const std::string prot = run(b, "US", "protect", st, ojson());
  auto rb = b.where(isRb);
  check(rb.size() == 1, prot);
  T* back = rb[0];
  check(back->order.action == "BUY" && back->order.type == "STP" && back->order.aux >= 460.8 && back->order.qty == stop->order.qty && back->order.tif == "DAY" &&
            !back->order.transmit,
        "buy-back: " + prot);
  auto tk = b.where([&](const T& t) { return t.order.parentId == back->id; });
  check(tk.size() == 1 && tk[0]->order.type == "LMT" && tk[0]->order.limit >= 489.6 && tk[0]->order.transmit, "its take-profit: " + prot);
  const std::string again = run(b, "US", "protect", st, ojson());
  check(b.where(isRb).size() == 1, "placed once: " + again);
  at("America/New_York", 15, 52);
  const std::string closed = run(b, "US", "close", st, ojson());
  check(back->status == "Cancelled" && contains(closed, "not triggered"), "an untriggered buy-back cancelled at the close: " + closed);
  // filled: what it bought sold in the closing auction with its take-profit cancelled
  FakeBroker b2;
  const fs::path st2 = dir / "holds-US-rebuy2.json";
  at("America/New_York", 9, 20);
  run(b2, "US", "place", st2, book("uk", 1, 5, ojson::array({o})));
  T* buy2 = b2.find("BRK B", "BUY");
  b2.fill(buy2, buy2->order.qty, 482);
  T* stop2 = b2.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.type == "STP"; })[0];
  b2.fill(stop2, stop2->order.qty, 460.5);
  at("America/New_York", 10, 5);
  run(b2, "US", "protect", st2, ojson());
  T* back2 = b2.where(isRb)[0];
  b2.fill(back2, back2->order.qty, 461);
  at("America/New_York", 15, 52);
  const std::string closed2 = run(b2, "US", "close", st2, ojson());
  auto moc = b2.where([](const T& t) { return t.order.type == "MOC" && t.order.action == "SELL"; });
  check(moc.size() == 1 && moc[0]->order.qty == back2->order.qty, "the bought-back shares sold at the close: " + closed2);
  for (T* t : b2.where([&](const T& x) { return x.order.parentId == back2->id; })) check(t->status == "Cancelled", "its take-profit cancelled before the close: " + closed2);
  // under the stop: a buy limit
  FakeBroker b3;
  const fs::path st3 = dir / "holds-US-rebuy3.json";
  at("America/New_York", 9, 20);
  ojson o3 = o;
  o3["bracketRebuy"] = 450.2;
  run(b3, "US", "place", st3, book("uk", 1, 5, ojson::array({o3})));
  T* buy3 = b3.find("BRK B", "BUY");
  b3.fill(buy3, buy3->order.qty, 482);
  T* stop3 = b3.where([](const T& t) { return t.share.symbol == "BRK B" && t.order.type == "STP"; })[0];
  b3.fill(stop3, stop3->order.qty, 460.5);
  at("America/New_York", 10, 5);
  const std::string prot3 = run(b3, "US", "protect", st3, ojson());
  T* back3 = b3.where(isRb)[0];
  check(back3->order.type == "LMT" && back3->order.limit <= 450.2 && back3->order.limit > 449 && contains(prot3, "by a limit"), "a buy-back under the stop: a limit: " + prot3);
  return placed + prot + closed + closed2 + prot3;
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
  auto sells = b.where([](const T& t) { return t.order.action == "SELL"; });
  check(sells.size() == 2 && sells[0]->order.type == "LOC" && sells[1]->order.type == "LMT" && sells[1]->order.limit == 101.5 && sells[1]->order.tif == "DAY", closed);
  check(sells[1]->status == "Submitted" && contains(closed, "for the rest of the day instead: live"), closed);
  ojson s = state(st);
  sells[1]->status = "Cancelled";
  s["positions"]["XXX"]["closes"] = 4, s["positions"]["XXX"]["offered"] = "2000-01-01";
  save(st, s);
  const std::string last = run(b, "UK", "close", st, ojson());
  auto s2 = b.where([](const T& t) { return t.order.action == "SELL"; });
  check(s2.size() == 4 && s2[2]->order.type == "MOC" && s2[3]->order.type == "LMT" && contains(last, "limit at the 20-day low instead: live"), last);
  return closed + last;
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
  check(b.find("XXX", "SELL") == nullptr && contains(closed, "held (1 of at most 260 closes"), closed);
  bk["orders"] = ojson::array();
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", false}, {"exitAbove", nullptr}}});
  const std::string dropped = run(b, "UK", "place", st, bk);
  auto out = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && endsWith(t.order.ref, "-exit"); });
  check(out.size() == 1 && out[0]->order.type == "MKT" && out[0]->order.qty == 990, dropped);
  return placed + closed + dropped;
}

static std::vector<T*> liveOf(FakeBroker& b, const std::string& sym, const std::string& kind, const std::string& side) {
  return b.where([&](const T& t) { return t.share.symbol == sym && t.order.type == kind && t.order.action == side && t.status != "Cancelled" && t.status != "Filled"; });
}

static std::string strategyStops() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  ojson o = order("XXX", 100, 101, nullptr, 260, 1000, 1000);
  o["stopKind"] = "psar", o["stopPrice"] = 94.0;
  ojson bk = book("strategy", 260, 5, ojson::array({o}));
  bk["updates"] = ojson::array();
  const fs::path st = dir / "holds-UK-stops.json";
  const std::string placed = run(b, "UK", "place", st, bk);
  b.fill(b.find("XXX", "BUY"), 990, 100.0);
  at("Europe/London", 16, 30);
  const std::string closed = run(b, "UK", "close", st, ojson());
  const auto stopsLive = [&] { return b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.type == "STP" && t.status != "Cancelled"; }); };
  auto stops = stopsLive();
  check(stops.size() == 1 && stops[0]->order.aux == 94.0 && stops[0]->order.tif == "GTC" && stops[0]->order.qty == 990, closed);
  ojson s = state(st);
  s["positions"]["XXX"]["offered"] = "2000-01-01";
  save(st, s);
  at("Europe/London", 7, 50);
  bk["orders"] = ojson::array();
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", true}, {"exitAbove", nullptr}, {"stopPrice", 96.5}}});
  const std::string moved = run(b, "UK", "place", st, bk);
  auto live = stopsLive();
  check(live.size() == 1 && live[0]->order.aux == 96.5, moved);
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", false}, {"exitAbove", nullptr}, {"stopPrice", nullptr}}});
  const std::string dropped = run(b, "UK", "place", st, bk);
  auto out = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && endsWith(t.order.ref, "-exit"); });
  check(stopsLive().empty() && out.size() == 1, dropped);
  return placed + closed + moved + dropped;
}

static std::string strategyRebuy() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  ojson o = order("XXX", 100, 101, nullptr, 260, 1000, 1000);
  o["stopKind"] = "psar-vol", o["stopPrice"] = 94.0, o["rebuyStop"] = 0.01, o["rebuyStopRel"] = -0.05;
  ojson bk = book("strategy", 260, 5, ojson::array({o}));
  bk["updates"] = ojson::array();
  const fs::path st = dir / "holds-UK-rebuy.json";
  const std::string placed = run(b, "UK", "place", st, bk);
  b.fill(b.find("XXX", "BUY"), 990, 100.0);
  at("Europe/London", 16, 30);
  const std::string closed = run(b, "UK", "close", st, ojson());
  auto stop = liveOf(b, "XXX", "STP", "SELL"), back = liveOf(b, "XXX", "STP LMT", "BUY");
  check(stop.size() == 1 && stop[0]->order.aux == 94.0 && stop[0]->order.tif == "GTC" && !stop[0]->order.transmit, closed);
  check(back.size() == 1 && back[0]->order.parentId == stop[0]->id && back[0]->order.aux == 95.0 && back[0]->order.limit == 95.5 && back[0]->order.qty == 990 &&
            back[0]->order.tif == "GTC" && startsWith(back[0]->order.ref, "ofm-UKSB"),
        closed);
  at("Europe/London", 11, 0);
  b.fill(stop[0], 990, 94.0);
  b.fill(back[0], 990, 95.0);
  const std::string prot = run(b, "UK", "protect", st, ojson());
  ojson s = state(st);
  check(s["positions"].contains("XXX") && bridge::num(s["positions"]["XXX"], "entry") == 95.0 && s["stopped"].empty(), s.dump() + " " + prot);
  stop = liveOf(b, "XXX", "STP", "SELL");
  back = liveOf(b, "XXX", "STP LMT", "BUY");
  check(stop.size() == 1 && stop[0]->order.aux == 90.0 && back.size() == 1 && back[0]->order.aux == 91.0 && back[0]->order.parentId == stop[0]->id, prot);
  const std::string again = run(b, "UK", "protect", st, ojson());
  check(!contains(again, "bought back") && liveOf(b, "XXX", "STP", "SELL").size() == 1, again);
  b.fill(stop[0], 990, 90.0);
  at("Europe/London", 7, 50);
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", true}, {"exitAbove", nullptr}, {"stopPrice", nullptr}, {"rebuyStop", 0.01}, {"rebuyStopRel", -0.05}}});
  const std::string morning = run(b, "UK", "place", st, bk);
  s = state(st);
  check(s["stopped"].contains("XXX") && !s["positions"].contains("XXX") && liveOf(b, "XXX", "STP LMT", "BUY").size() == 1 && liveOf(b, "XXX", "MKT", "BUY").empty() &&
            liveOf(b, "XXX", "LMT", "BUY").empty() && contains(morning, "its buy-back order works"),
        s.dump() + " " + morning);
  bk["orders"] = ojson::array();
  bk["updates"] = ojson::array({{{"ticker", "XXX"}, {"keep", false}, {"exitAbove", nullptr}, {"stopPrice", nullptr}}});
  const std::string dropped = run(b, "UK", "place", st, bk);
  s = state(st);
  check(s["stopped"].empty() && liveOf(b, "XXX", "STP LMT", "BUY").empty() && contains(dropped, "buy-back order cancelled"), dropped);
  return placed + closed + prot + morning + dropped;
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

// 24 Nov: IB Gateway hung through the close's window; the catch-up records the day's buy and places its stop.
static std::string closeCatchUp() {
  at("Europe/London", 7, 50);
  FakeBroker b;
  ojson o = order("XXX", 100, 101, nullptr, 260, 1000, 1000);
  o["stopKind"] = "psar", o["stopPrice"] = 94.0;
  ojson bk = book("strategy", 260, 5, ojson::array({o}));
  bk["updates"] = ojson::array();
  const fs::path st = dir / "holds-UK-catchup.json";
  const std::string placed = run(b, "UK", "place", st, bk);
  b.fill(b.find("XXX", "BUY"), 990, 100.0);
  at("Europe/London", 19, 0);
  const std::string rec = run(b, "UK", "record", st, ojson());
  const ojson p = state(st)["positions"].value("XXX", ojson());
  auto stops = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.type == "STP" && t.status != "Cancelled"; });
  auto offers = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && t.order.type != "STP"; });
  check(!p.is_null() && bridge::num(p, "qty") == 990 && bridge::num(p, "closes") == 0 && stops.size() == 1 && stops[0]->order.aux == 94.0 && stops[0]->order.tif == "GTC" &&
            offers.empty() && state(st)["pending"].empty(),
        rec);
  const std::string again = run(b, "UK", "record", st, ojson());
  auto stops2 = b.where([](const T& t) { return t.share.symbol == "XXX" && t.order.type == "STP" && t.status != "Cancelled"; });
  check(stops2.size() == 1 && contains(again, "its stop kept"), again);
  return placed + rec + again;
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
  show(closeCatchUp(), "the close missed: caught up in the evening (the day's buy recorded, its stop placed, nothing offered; kept when run again); OK");
  show(adoptAcrossDates(), "APAC across dates: what IBKR holds that the book bought is recorded (from its plan, or its fills); a share bought by hand is not; OK");
  show(ukNoPrice(), "UK without IBKR's price: the buy skipped with its reason; OK");
  show(holdBook(), "hold book: bought in the opening auction only; offered at each close at or above its exit level; sold at any price on its last day; updated every morning; OK");
  show(strategyBook(), "strategy book: held with no exit level, sold at the open when the strategy drops it; OK");
  show(strategyStops(), "strategy book: a GTC stop at the PSAR level once bought, moved up each morning, cancelled before the sale at the open; OK");
  show(strategyRebuy(), "strategy book: the buy-back coupled to the stop, a position again with its own pair once filled, cancelled when the strategy drops it; OK");
  show(euBook(), "Europe: an EXCHANGE:CODE order in euros, good only through Paris's opening auction; OK");
  show(bracketBook(), "intraday bracket: the buy the parent, a take-profit limit and a stop its day-order children, the last transmitting all; OK");
  show(bracketHold(), "held over two sessions: its bracket good till cancelled, kept at the first close, placed again by the 5-minute protection when it stopped working, sold at the second close; OK");
  show(bracketIntraday(), "the 5-minute checks: the learnt rule kept at the placing; the stop trailed in place, a loser 2 sigma down sold (its bracket cancelled), nothing changed without a rule; OK");
  show(bracketRebuy(), "intraday buy-back: once the bracket stop sold, a buy-stop at or over its level (a limit under it) with the take-profit as its child, placed once, cancelled at the close when not triggered; OK");
  show(liquidateBook(), "leftovers: an earlier day's position sold at the next price, its stops cancelled, once; OK");
  show(usBook(), "US: BRK.B as BRK B, routed SMART, good only through New York's opening auction; OK");
  show(apacBook(), "Asia-Pacific: ASX until 10:12 Sydney, SGX until 09:02 Singapore in round lots; OK");
  show(indexBook(), "INDEX: a Xetra ETF on IBIS, good only through Frankfurt's opening auction; OK");
  show(legacyPositions(), "hold book: an earlier book's positions do not take the live book's slots; OK");
  show(closeOrdersRefused(), "hold book: where the exchange takes no LOC or MOC, a day limit at the exit level (the last day: at the 20-day low); OK");
  show(flattenCheck(), "flatten: the named positions sold at the next price, their working orders cancelled first; OK");
  fs::remove_all(dir);
}
