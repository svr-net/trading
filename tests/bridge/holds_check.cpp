// The hold book (bridge::Holds) through its scenarios, against the stand-in IBKR (tests/bridge/fake_broker.hpp).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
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
  const auto closing = [](const T& t) { return t.share.symbol == "XXX" && t.order.action == "SELL" && t.order.ref.ends_with("-close"); };  // its bracket: sells too
  const auto offers = b.where(closing);
  T* sell = offers.empty() ? nullptr : offers[0];
  // offered at its exit level for the rest of the day: a day limit, no closing-auction order (none ever sold, 11-18 Dec)
  check(offers.size() == 1 && sell->order.type == "LMT" && sell->order.tif == "DAY" && sell->order.limit == 101.5 && sell->order.qty == 990 &&
            contains(closed, "at or above its exit level for the rest of the day"),
        closed);
  ojson s = state(st);
  ojson& p = s["positions"]["XXX"];
  check(bridge::num(p, "entry") == 100 && bridge::num(p, "exitAbove") == 0.012 && bridge::num(p, "days") == 5 && bridge::num(p, "closes") == 1, p.dump());
  sell->status = "Cancelled";
  p["closes"] = 4, p["offered"] = p["closedOn"] = "2000-01-01";
  save(st, s);
  const std::string last = run(b, "UK", "close", st, ojson());
  auto sale = b.where([&](const T& t) { return closing(t) && t.order.type == "MKT"; });
  check(sale.size() == 1 && sale[0]->order.qty == 990 && contains(last, "its last day (5)") && contains(last, "at market before the close"), last);
  sale[0]->status = "Cancelled";
  s = state(st);
  s["positions"]["XXX"]["closes"] = 2, s["positions"]["XXX"]["offered"] = "2000-01-01";
  save(st, s);
  return placed + closed + last;
}

static std::string euBook() {
  at("Europe/Paris", 9, 5);
  FakeBroker b;
  const ojson bk = book("uk", 5, 5, ojson::array({order("PAR:MC", 500, 503, 0.01, 5, 6000, 8000)}));
  const std::string placed = run(b, "EU", "place", dir / "holds-EU.json", bk);
  T* buy = b.find("MC", "BUY");
  const auto u = until(buy->order.goodTill, "Europe/Paris");
  check(buy->order.tif == "GTD" && buy->order.limit == 503 && buy->order.qty == 11 && buy->share.exchange == "SBF", placed);
  check(u.first == 9 && u.second == 10, "good till " + buy->order.goodTill);
  {  // the market data delayed (a paper account without real-time data): the buy outlives the open by the delay
    FakeBroker bd;
    bd.delay = 20;
    const std::string pd = run(bd, "EU", "place", dir / "holds-EU-delayed.json", bk);
    const auto ud = until(bd.find("MC", "BUY")->order.goodTill, "Europe/Paris");
    check(ud.first == 9 && ud.second == 30 && contains(pd, "20 more"), "delayed data: good till " + bd.find("MC", "BUY")->order.goodTill + "; " + pd);
  }
  at("Europe/Paris", 10, 30);
  FakeBroker b2;
  const std::string late = run(b2, "EU", "place", dir / "holds-EU-late.json", bk);
  T* buy2 = b2.find("MC", "BUY");
  const auto ul = until(buy2->order.goodTill, "Europe/Paris");
  check(buy2->order.tif == "GTD" && buy2->order.limit == 503 && ul.first == 10 && ul.second == 35, "placed late: good for the bar it goes in: " + late);
  at("Europe/Paris", 9, 5);
  FakeBroker b3;
  ojson od = order("PAR:MC", 500, 503, 0.01, 5, 6000, 8000);
  od["entryDay"] = true;
  const std::string day = run(b3, "EU", "place", dir / "holds-EU-day.json", book("uk", 5, 5, ojson::array({od})));
  T* buy3 = b3.find("MC", "BUY");
  check(buy3->order.tif == "DAY" && buy3->order.limit == 503 && contains(day, "then all day"), day);
  for (const auto& x : {placed, late, day}) check(!contains(x, "503") && !contains(x, "500"), x);  // the summaries name no price
  {  // 31 Dec: Frankfurt shut while Euronext trades its half day (bridge/calendar.hpp): Paris's share bought, not Frankfurt's
    at("Europe/Paris", 8, 50);
    FakeBroker bf;
    const ojson two = book("uk", 5, 5, ojson::array({order("PAR:MC", 500, 503, 0.01, 5, 6000, 8000), order("FRA:SAP", 200, 201, 0.01, 5, 6000, 8000)}));
    const std::string nye = run(bf, "EU", "place", dir / "holds-EU-nye.json", two, "2026-12-31");
    check(bf.find("MC", "BUY") && !bf.find("SAP", "BUY") && contains(nye, "SAP: its exchange does not trade through today's close, not bought"), nye);
  }
  // another market's position takes none of this market's money (21 Dec: the UK's DOCS counted in every market's, Europe
  // and INDEX left no money for their books)
  FakeBroker b4;
  bridge::Fill f;
  f.share = b4.qualify({0, "AAA", "", "", ""}), f.side = "BOT", f.shares = 20, f.price = 350, f.ref = "ofm-UKH-" + dayPlus(TODAY, -1);
  b4.fillList.push_back(f);
  ojson funded = bk;
  funded["budget"] = {{"total", 6000.0}};
  const std::string money = run(b4, "EU", "place", dir / "holds-EU-money.json", funded);
  check(b4.find("MC", "BUY") != nullptr && !contains(money, "held or asked"), "another market's position takes none of its money: " + money);
  return placed + late + day + money;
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
// other, once); sold at market before the close of its second session, its bracket cancelled first.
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
  const auto auction = [](const T& t) { return t.share.symbol == "BRK B" && t.order.action == "SELL" && t.order.ref.ends_with("-close"); };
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

// A trade with sessions left is sold at its week's last close all the same (Thursday 31 Dec: the US is closed on the Friday).
static std::string weekEnd() {
  const std::string saved = TODAY;
  TODAY = "2026-12-31";
  at("America/New_York", 15, 52);
  FakeBroker b;
  const bridge::Share x = b.qualify({0, "XXX", "", "", ""});
  bridge::Fill f;
  f.share = x, f.side = "BOT", f.shares = 10, f.price = 100;
  b.fillList.push_back(f);
  const fs::path st = dir / "holds-US-week.json";
  save(st, {{"positions", {{"XXX", {{"conId", (long long)x.conId}, {"qty", 10}, {"entry", 100.0}, {"since", "2026-12-30"}, {"closes", 1}, {"days", 5}, {"bracketStop", 95.0}}}}}});
  const std::string out = run(b, "US", "close", st, ojson(), TODAY);
  const auto sale = b.where([](const T& t) { return t.order.action == "SELL" && t.order.ref.ends_with("-close"); });
  check(sale.size() == 1 && sale[0]->order.qty == 10 && contains(out, "the week's last close"), "sold at the week's last close: " + out);
  TODAY = saved;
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
  // the day's book placed while it is being sold (one slot, money for one buy): the position takes neither
  ojson day = book("uk", 260, 1, ojson::array({order("DDD", 100, 101, nullptr, 260, 10000, 20000)}));
  day["budget"] = {{"total", 12000.0}};
  at("America/New_York", 10, 5);
  const std::string placed = run(b, "US", "place", st, day);
  check(b.find("DDD", "BUY") != nullptr, "the day's buy in the slot and money of the position being sold: " + placed);
  return liq;
}

static std::string usBook() {
  at("America/New_York", 9, 35);
  FakeBroker b;
  const std::string placed = run(b, "US", "place", dir / "holds-US.json", book("uk", 5, 5, ojson::array({order("BRK.B", 480, 484, 0.004, 5, 10000, 20000)})));
  T* buy = b.find("BRK B", "BUY");
  const auto u = until(buy->order.goodTill, "America/New_York");
  check(buy->order.tif == "GTD" && buy->order.limit == 484 && buy->order.qty == 20 && buy->share.exchange == "SMART", placed);
  check(u.first == 9 && u.second == 40, "good till " + buy->order.goodTill);
  return placed;
}

static std::string apacBook() {
  at("Australia/Sydney", 10, 15);
  FakeBroker b;
  const std::string placed = run(b, "APAC", "place", dir / "holds-APAC.json",
                                 book("uk", 5, 5, ojson::array({order("ASX:BHP", 45, 45.5, 0.01, 5, 5000, 9000), order("SGX:D05", 50, 50.4, 0.01, 5, 6000, 9000)})));
  const auto bhp = until(b.find("BHP", "BUY")->order.goodTill, "Australia/Sydney");
  const auto d05 = until(b.find("D05", "BUY")->order.goodTill, "Asia/Singapore");
  check(bhp.first == 10 && bhp.second == 20 && d05.first == 9 && d05.second == 10, "Sydney's for the bar it goes in, Singapore's (not open yet) for its own first: " + placed);
  check(b.find("D05", "BUY")->order.qty == 100, "D05 in round lots");
  return placed;
}

// A book with a lead (APAC's the US): its limit and bracket set from the open the lead's sessions since its close imply
// (exp(beta (move - used)): +5% at beta 1), once at the placing; a lead's session not in its bars yet: from the close.
static std::string apacLead() {
  at("Australia/Sydney", 9, 45);
  std::string after;  // the US's last session before today: the book's close was the one before it in Sydney
  for (const auto& s : bridge::calendar::upcoming("US", dayPlus(TODAY, -10), 20))
    if (s.day < TODAY) after = s.day;
  const auto place = [&](FakeBroker& b, const std::string& name, const std::map<std::string, double>& moves) {
    ojson o = order("ASX:BHP", 45, 45.5, nullptr, 2, 5000, 9000);
    o["bracketTake"] = 46.0, o["bracketStop"] = 44.0;
    ojson bk = book("uk", 2, 5, ojson::array({o}));
    bk["lead"] = {{"market", "US"}, {"beta", 1.0}, {"after", after}, {"used", 0.0}};
    bridge::Holds h(b, "APAC", "place", dir / name, 5000, TODAY);
    h.setLead([moves](const std::string& m) { return m == "US" ? moves : std::map<std::string, double>{}; });
    const std::string last = h.run(ojson::parse(bk.dump()));
    std::string s;
    for (const auto& l : h.lines()) s += "  " + l + "\n";
    return s + last + "\n";
  };
  FakeBroker b;
  const std::string placed = place(b, "holds-APAC-lead.json", {{after, std::log(1.05)}});
  const T* buy = b.find("BHP", "BUY");
  auto sells = b.where([](const T& t) { return t.share.symbol == "BHP" && t.order.action == "SELL"; });
  check(buy && buy->order.limit == 47.5 && contains(placed, "+5.00%; the book's limits and brackets set from the open it implies (+5.00%"), placed);
  check(sells.size() == 2 && sells[0]->order.limit >= 48.3 && sells[0]->order.limit <= 48.8 && sells[1]->order.aux >= 45.7 && sells[1]->order.aux <= 46.2,
        "the bracket moved with it: " + placed);
  FakeBroker b2;
  const std::string missing = place(b2, "holds-APAC-lead2.json", {});
  check(b2.find("BHP", "BUY") && b2.find("BHP", "BUY")->order.limit == 45.5 && contains(missing, "not in its daily bars yet: the book set from the close"), missing);
  return placed + missing;
}

static std::string indexBook() {
  at("Europe/Berlin", 9, 5);
  FakeBroker b;
  const std::string placed = run(b, "INDEX", "place", dir / "holds-INDEX.json", book("uk", 5, 5, ojson::array({order("FRA:SPY", 600, 603, 0.003, 5, 7000, 1e9)})));
  T* buy = b.find("SPY", "BUY");
  const auto u = until(buy->order.goodTill, "Europe/Berlin");
  check(buy->share.exchange == "IBIS" && buy->order.qty == 11 && u.first == 9 && u.second == 10, placed);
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

// The close's orders: an offer at the exit level is a day limit in its bracket's group (one fill cancels the others:
// the take-profit and the offer never both sold), in a new group when that one refuses it; its last day sold at market
// before the close. No closing-auction order: sent to the exchange, every one was refused (IBKR 387, 11-16 Dec);
// through smart routing they were taken but never filled (LSE 17-18 Dec: DOCS and BYIT held over the night, no stop).
static std::string closeOrders() {
  at("Europe/London", 16, 20);
  FakeBroker b;
  b.fillList.push_back(bot("XXX", 990, 100.0, "ofm-UKH-" + TODAY, "x1"));
  const fs::path st = dir / "holds-UK-closing.json";
  ojson pending = ojson::object();
  pending["XXX"] = {{"conId", 6}, {"qty", 990}, {"exitAbove", 0.012}, {"days", 5}};
  save(st, {{"positions", ojson::object()}, {"pending", pending}});
  // its bracket working: a take-profit and a stop, one cancelling the other
  b.place(b.qualify({0, "XXX", "LSE", "", "GBP"}), bridge::NewOrder::of("SELL", "LMT", 990, 104, 0, "ofm-UKST-" + TODAY, "GTC").oca("grp-XXX"));
  b.place(b.qualify({0, "XXX", "LSE", "", "GBP"}), bridge::NewOrder::of("SELL", "STP", 990, 0, 95, "ofm-UKSL-" + TODAY, "GTC").oca("grp-XXX"));
  const std::string closed = run(b, "UK", "close", st, ojson());
  const auto closing = [](const T& t) { return t.order.action == "SELL" && t.order.ref.ends_with("-close"); };
  auto sells = b.where(closing);
  check(sells.size() == 1 && sells[0]->order.type == "LMT" && sells[0]->order.limit == 101.5 && sells[0]->order.tif == "DAY" && sells[0]->order.ocaGroup == "grp-XXX" &&
            sells[0]->status == "Submitted" && contains(closed, "for the rest of the day (a day limit, close 1 of 5): live"),
        closed);
  check(b.where([](const T& t) { return t.order.type == "MOC" || t.order.type == "LOC" || t.share.exchange == "SMART"; }).empty(), "no closing-auction order: " + closed);
  ojson s = state(st);
  sells[0]->status = "Cancelled";
  s["positions"]["XXX"]["closes"] = 4, s["positions"]["XXX"]["offered"] = s["positions"]["XXX"]["closedOn"] = "2000-01-01";
  save(st, s);
  const std::string last = run(b, "UK", "close", st, ojson());
  auto s2 = b.where(closing);
  check(s2.size() == 2 && s2[1]->order.type == "MKT" && s2[1]->share.exchange != "SMART" && contains(last, "its last day (5): XXX: sell 990 at market before the close: live"), last);
  check(b.where([](const T& t) { return t.order.ref.rfind("ofm-UKS", 0) == 0 && t.status != "Cancelled"; }).empty(), "its bracket cancelled for the sale: " + last);
  // the group refusing the offer (IBKR may not take a new order into a bracket's group), or a bracket with none: never
  // offered beside a bracket it cannot cancel (both would sell, the second one short), but in a new group with its stop;
  // that refused too, its bracket back and nothing offered
  const auto offer = [](FakeBroker& r, const std::string& name, const std::string& group) {
    r.fillList.push_back(bot("DDD", 50, 100.0, "ofm-UKH-" + TODAY, "y1"));
    const fs::path at2 = dir / ("holds-UK-closing-" + name + ".json");
    ojson p2 = ojson::object();
    p2["DDD"] = {{"conId", 4}, {"qty", 50}, {"exitAbove", 0.012}, {"days", 5}, {"bracketStopAt", 95.0}, {"bracketTake", 104.0}};
    save(at2, {{"positions", ojson::object()}, {"pending", p2}});
    for (const auto& leg : {bridge::NewOrder::of("SELL", "STP", 50, 0, 95, "ofm-UKSL-" + TODAY, "GTC"), bridge::NewOrder::of("SELL", "LMT", 50, 104, 0, "ofm-UKST-" + TODAY, "GTC")})
      r.place(r.qualify({0, "DDD", "LSE", "", "GBP"}), group.empty() ? leg : leg.oca(group));
    return run(r, "UK", "close", at2, ojson());
  };
  const auto works = [](FakeBroker& r) { return r.where([](const T& t) { return t.order.action == "SELL" && t.status != "Cancelled" && t.status != "Inactive"; }); };
  const auto all = [](const std::vector<T*>& w) {
    std::string r;
    for (const T* t : w) r += "; " + t->order.type + " " + bridge::g(t->order.limit) + "/" + bridge::g(t->order.aux) + " in " + t->order.ocaGroup;
    return r;
  };
  std::string regrouped;
  for (const std::string group : {"", "grp-DDD"}) {
    FakeBroker r;
    if (!group.empty()) r.refusedGroup = group;
    const std::string said = offer(r, group.empty() ? "none" : "refused", group);
    const auto w = works(r);
    const bool one = w.size() == 2 && !w[0]->order.ocaGroup.empty() && w[0]->order.ocaGroup == w[1]->order.ocaGroup && w[0]->order.type == "STP" && w[0]->order.aux == 95 && w[1]->order.limit == 101.5;
    check(one && contains(said, group.empty() ? "in a new group with its stop): live" : "its bracket's group refused it"), "the offer and the stop in one new group: " + said + all(w));
    regrouped += said;
  }
  FakeBroker none;
  none.refusedGroup = "*";
  const std::string alone = offer(none, "never", "grp-DDD");
  const auto kept = works(none);
  check(kept.size() == 2 && kept[0]->order.limit == 104 && kept[1]->order.aux == 95 && kept[0]->order.ocaGroup == kept[1]->order.ocaGroup, "no offer beside a bracket that cannot cancel it, its bracket working: " + alone + all(kept));
  return closed + last + regrouped + alone;
}

// 11 Dec, SXR8: a day's trade on its last day whose sale IBKR refused (no closing auction, no price for a limit) was
// left over the weekend with no stop, its bracket cancelled for the sale. Now its stop and take-profit go back on at
// once, good till cancelled, and the next session's checks keep them working.
static std::string unsoldProtected() {
  at("Europe/London", 16, 20);
  FakeBroker b;
  b.noSales = {"XXX"};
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

// The review of 30 Dec: a sale at IBKR is a request, and so is a cancel.
// A position on its last day, 100 bought at 100, its stop working at 95.
struct LastDay : FakeBroker {
  bool stopRaces = false;  // the stop fills at the exchange while its cancel is under way
  bool deaf = false;       // cancels are not carried out
  LastDay() {
    shorts = true;
    fillList.push_back(bot("XXX", 100, 100.0, "ofm-UKH-2026-11-20", "x0"));
    place(qualify({0, "XXX", "", "", ""}), bridge::NewOrder::of("SELL", "STP", 100, 0, 95, "ofm-UKS-XXX", "GTC"));
  }
  void cancel(int id) override {
    for (auto& t : trades)
      if (stopRaces && t->id == id && t->order.type == "STP" && t->status == "Submitted") return fill(t.get(), t->order.qty, t->order.aux);
    if (!deaf) FakeBroker::cancel(id);
  }
  bridge::Share exitShare(const bridge::Share& s) override { return s.conId == 99 ? s : FakeBroker::exitShare(s); }
  double net(int conId) const {
    double q = 0;
    for (const auto& f : fillList)
      if (f.share.conId == conId) q += f.side == "BOT" ? f.shares : -f.shares;
    return q;
  }
  std::vector<T*> sales() {
    return where([](const T& t) { return t.order.action == "SELL" && t.order.type == "MKT"; });
  }
  std::vector<T*> stops() {
    return where([](const T& t) { return t.order.type == "STP" && t.status == "Submitted"; });
  }
  static ojson kept(int conId = 6) {
    ojson p = {{"qty", 100}, {"entry", 100.0}, {"since", "2026-11-20"}, {"closes", 1}, {"days", 2}, {"stop", 95.0}, {"bracketStop", 95.0}};
    if (conId != 0) p["conId"] = conId;
    return {{"positions", {{"XXX", p}}}};
  }
};
// Its stop fills as the close cancels it: nothing is left to sell, the account never short.
static std::string stopRacesSale() {
  at("Europe/London", 16, 21);
  std::string out;
  for (const std::string how : {"close", "liquidate"}) {
    LastDay b;
    b.stopRaces = true;
    const fs::path st = dir / ("holds-UK-race-" + how + ".json");
    save(st, LastDay::kept());
    out += run(b, "UK", how, st, ojson());
    check(b.sales().empty() && b.net(6) == 0 && contains(out, "sold by its own stop"), out);
  }
  LastDay b;  // its cancel not carried out: it may still fill, so nothing is sold beside it, and it stays
  b.deaf = true;
  const fs::path st = dir / "holds-UK-deaf.json";
  save(st, LastDay::kept());
  bridge::Holds h(b, "UK", "close", st, 5000, TODAY);
  h.run(ojson());
  for (const auto& l : h.lines()) out += "  " + l + "\n";
  check(b.sales().empty() && b.stops().size() == 1 && h.failed() && contains(out, "NOT SOLD"), out);
  return out;
}
// Another company's share with the same symbol, held by another book or by hand: neither sold nor protected by this one.
static std::string sameSymbol() {
  at("Europe/London", 16, 21);
  std::string out;
  LastDay b;
  bridge::Fill other = bot("XXX", 40, 30.0, "by hand", "y0");
  other.share = {99, "XXX", "NYSE", "NYSE", "USD"};
  b.fillList.push_back(other);
  const fs::path st = dir / "holds-UK-same.json";
  save(st, LastDay::kept());
  out += run(b, "UK", "protect", st, ojson());
  check(b.stops().size() == 1 && b.stops()[0]->share.conId == 6, out);
  out += run(b, "UK", "close", st, ojson());
  check(b.sales().size() == 1 && b.sales()[0]->share.conId == 6 && b.sales()[0]->order.qty == 100, out);
  const auto both = bridge::flatten(b, {"XXX"}, TODAY);
  check(both.size() == 1 && contains(both[0], "NOT SOLD") && b.sales().size() == 1, both[0]);
  const auto one = bridge::flatten(b, {"99"}, TODAY);
  check(b.sales().size() == 2 && b.sales()[1]->share.conId == 99 && b.sales()[1]->order.qty == 40, one[0]);
  LastDay s;  // one sold short is bought back, not sold again
  s.fillList.push_back(s.fillList[0]);
  s.fillList.back().side = "SLD", s.fillList.back().shares = 130;
  const auto back = bridge::flatten(s, {"XXX"}, TODAY);
  check(s.sales().empty() && s.find("XXX", "BUY") && s.find("XXX", "BUY")->order.qty == 30, back[0]);
  return out + both[0] + "\n" + one[0] + "\n" + back[0] + "\n";
}
// A sale IBKR takes but does not fill (a halted share): said, tried as failed; once it is gone the position gets its
// stop back, never a stop beside a sale that can still fill.
static std::string saleWaits() {
  at("Europe/London", 16, 21);
  LastDay b;
  const fs::path st = dir / "holds-UK-waits.json";
  save(st, LastDay::kept());
  bridge::Holds h(b, "UK", "close", st, 5000, TODAY);
  h.run(ojson());
  std::string out;
  for (const auto& l : h.lines()) out += "  " + l + "\n";
  check(h.failed() && b.sales().size() == 1 && b.stops().empty(), out);
  out += run(b, "UK", "protect", st, ojson());
  check(b.stops().empty() && contains(out, "NOT SOLD yet"), out);
  b.sales()[0]->status = "Cancelled";  // the session over: IBKR drops it
  at("Europe/London", 16, 50);
  const std::string after = run(b, "UK", "record", st, ojson());
  check(b.stops().size() == 1 && b.stops()[0]->order.aux == 95 && b.stops()[0]->order.tif == "GTC" && contains(after, "NOT SOLD, its sale ended"), after);
  check(!state(st)["positions"]["XXX"].contains("offered"), state(st).dump());
  return out + after;
}

// The 5-minute rescan (the engine run again on the session so far): its book is the book now. A held position it
// keeps gets its new bracket, one it drops is sold; an order not bought that it keeps is bought at its new limit when
// the price is there, into a free slot, with its stop (not one learnt only as the day's buys go in); nothing changes
// when it does not answer, nor near the close.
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
  b.find("EEE", "BUY")->status = "Cancelled";  // the entry missed it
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
  // a take-profit learnt under the price paid (349, its costs on top) stays over it: never a sure loss
  answer["orders"][1]["bracketTake"] = 345.0;
  const std::string under = check5(9, 7);
  const auto aTake = b.where([](const T& t) { return t.share.symbol == "AAA" && t.order.action == "SELL" && t.order.type == "LMT" && t.status != "Cancelled"; });
  check(aTake.size() == 1 && aTake[0]->order.limit >= 349, "the take-profit learnt at 345 kept at the price paid, 349, or over: " + under);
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
  answer = ojson{{"orders", ojson::array({{{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}, {"entryDay", false}}})}};
  const std::string entryOnly = check5(9, 25), again = check5(9, 30);
  std::string dddLeft;
  for (const T* t : b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; })) dddLeft += " " + t->status;
  check(dddLeft.empty() &&
            contains(entryOnly, "only as the day's buys go in") && !contains(again, "only as the day's buys go in"),
        "a trade the engine learnt only as the buys go in: not bought later, said once:" + dddLeft + " " + entryOnly + again);
  answer = ojson{{"orders", ojson::array({{{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}};
  const std::string late = check5(16, 10);
  check(b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; }).empty(), "30 minutes before the close: no buy: " + late);
  return placed + none + acted + dropped + moved + droppedBuy + entryOnly + late;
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

// A scan during the session: its learnt openings reach the book's plans at the next check (by the engine's name),
// nothing else changed, an older book's dip tables dropped; the check then buys at the rescan's own limit.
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
  check(!state(st)["plans"]["DDD"].contains("openUntil"), "placed without an opening");
  ojson old = state(st);  // an older book's tables in the plan: dropped at the refresh, never used
  old["plans"]["DDD"]["dips"] = {{"minute", ojson::array({480})}, {"rest", ojson::array({0.02})}, {"score", ojson::array({ojson::array({0.001, 0.003})})}};
  save(st, old);
  b.bars5["DDD"] = {{100.0, 100.5, 99.8, 100.0}};
  b.bars5["EEE"] = {{50.0, 50.2, 49.4, 49.5}};
  ojson d2 = d;
  d2["limit"] = 50.0;  // another limit in the newer scan: not taken from it (only its tables)
  d2["openUntil"] = "08:30", d2["openDrop"] = 0.02;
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
  check(pl.value("openUntil", std::string()) == "08:30" && !pl.contains("dips") && pl.value("limit", 0.0) != 50.0 && contains(out, "learnt openings refreshed from the newest scan for 1 share"),
        "the newer scan's opening in the plan, the older tables dropped, its limit not: " + out);
  const auto ddd = b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY" && t.status != "Cancelled"; });
  check(ddd.size() == 1 && ddd[0]->order.limit == 99 && contains(out, "at its rescanned limit"), "bought at the rescan's own limit, not a dip: " + out);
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

// A market the newest split gives nothing, its money a tiny leftover from an older split (US, 18 Dec: a weight of 2.4e-129
// times the whole): the check takes its money to 0, and never watches its kept-apart (unfunded) orders, whose amount is
// the scan's judging one, not this market's money.
static std::string unfundedCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-unfunded.json";
  ojson d = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  d["bracketStop"] = 92;
  ojson bk = book("uk", 2, 3, ojson::array());
  bk["budget"] = {{"total", 0.0}};
  bk["unfunded"] = ojson::array({d});
  const std::string placed = run(b, "UK", "place", st, bk);
  ojson s0 = state(st);
  s0["money"] = 1.3e-124;  // the leftover an older split's weight left in the market's money
  save(st, s0);
  b.bars5["DDD"] = {{100.0, 100.5, 99.8, 100.0}};
  at("Europe/London", 11, 0);
  bridge::Holds hd(b, "UK", "protect", st, 5000, TODAY);
  hd.setRescan([&](const auto& bars, const auto&) {
    return bars.count("DDD") ? ojson{{"orders", ojson::array({{{"ticker", "DDD"}, {"limit", 99.0}, {"bracketStop", 95.0}, {"days", 1}, {"capital", 1000}}})}} : ojson{{"orders", ojson::array()}};
  });
  std::string out = hd.run(ojson::parse(bk.dump()));
  for (const auto& l : hd.lines()) out += "\n  " + l;
  const ojson s1 = state(st);
  check(s1.value("money", -1.0) == 0 && contains(out, "the market's money from the newest split: 0"), "a tiny leftover taken to 0: " + out);
  check(!contains(out, "more share") && !s1["plans"].contains("DDD"), "a kept-apart order never watched: " + out);
  check(b.where([](const T& t) { return t.share.symbol == "DDD" && t.order.action == "BUY"; }).empty(), "nothing bought: " + out);
  // money from the market's own book while the share is still only kept apart: still not watched
  ojson withMoney = bk;
  withMoney["budget"] = {{"total", 5000.0}};
  at("Europe/London", 11, 5);
  bridge::Holds h2(b, "UK", "protect", st, 5000, TODAY);
  std::string again = h2.run(ojson::parse(withMoney.dump()));
  for (const auto& l : h2.lines()) again += "\n  " + l;
  check(!contains(again, "more share") && !state(st)["plans"].contains("DDD"), "kept apart with money: still not watched: " + again);
  return placed + out + "\n" + again + "\n";
}

// The checks discover beyond the day's plans: the market's other shares in turn (the newest scan's candidates first),
// each priced at IBKR as the evening's close says (pence or pounds), asked with the plans; a discovered share the rescan
// buys from the price now becomes one of today's plans (judged by the later checks, never dropped as unlisted); an
// entry-only trade, a share whose IBKR price is not the evening's, and the book's own plans are not discovered.
static std::string discoveryCheck() {
  at("Europe/London", 7, 45);
  FakeBroker b;
  const fs::path st = dir / "holds-UK-discover.json";
  ojson d = order("DDD", 100, 99, nullptr, 2, 1000, 20000);
  d["bracketStop"] = 92;
  ojson bk = book("uk", 2, 3, ojson::array({d}));
  bk["budget"] = {{"total", 5000.0}};
  bk["candidates"] = ojson::array({{{"ticker", "EEE"}, {"rank", 1}}, {{"ticker", "DDD"}, {"rank", 2}}});
  std::string out = run(b, "UK", "place", st, bk);
  b.bars5 = {{"DDD", {{100.0, 100.5, 99.8, 100.0}}}, {"EEE", {{50.0, 50.4, 49.6, 50.0}}}, {"CCC", {{80.0, 81.0, 79.0, 80.5}}}, {"BBB", {{120.0, 121.0, 119.0, 120.0}}}};
  b.before = {{"EEE", 49.8}, {"CCC", 79.5}, {"BBB", 120.0}};
  // the evening's universe in the engine's prices: CCC in pounds (IBKR's pence over 100), BBB's close not IBKR's
  const std::map<std::string, double> uni{{"BBB", 61.0}, {"CCC", 0.8}, {"DDD", 100.0}, {"EEE", 50.0}};
  std::vector<std::map<std::string, std::vector<std::array<double, 4>>>> asked;
  const auto answer = [&](const auto& bars, const auto&) {
    asked.push_back(bars);
    ojson o = ojson::array({{{"ticker", "EEE"}, {"limit", 49.5}, {"bracketTake", 51.0}, {"bracketStop", 48.0}, {"days", 2}, {"capital", 1000}, {"entryDay", true}}});
    if (bars.count("CCC")) o.push_back({{"ticker", "CCC"}, {"limit", 0.79}, {"bracketStop", 0.77}, {"days", 1}, {"capital", 1000}, {"entryDay", false}});
    return ojson{{"orders", o}};
  };
  for (int minute : {0, 5}) {
    at("Europe/London", 11, minute);
    bridge::Holds hd(b, "UK", "protect", st, 5000, TODAY);
    hd.setRescan(answer);
    hd.setUniverse([&] { return uni; });
    out += hd.run(ojson::parse(bk.dump()));
    for (const auto& l : hd.lines()) out += "\n  " + l;
    out += "\n";
  }
  const ojson s = state(st);
  check(asked.size() == 2 && asked[0].count("DDD") && asked[0].count("EEE") && asked[0].count("CCC") && !asked[0].count("BBB"),
        "the book's plan and the market's other shares asked (BBB, its IBKR price not the evening's, left out): " + out);
  check(asked[0].count("CCC") && std::fabs(asked[0].at("CCC")[0][3] - 0.805) < 1e-9, "a discovered share in the engine's prices (IBKR's pence over 100)");
  const auto eee = b.where([](const T& t) { return t.share.symbol == "EEE" && t.order.action == "BUY"; });
  check(eee.size() == 1 && eee[0]->status != "Cancelled" && eee[0]->order.limit == 49.5 && contains(out, "EEE (discovered): the rescan buys it at 49.5"),
        "a discovered share the rescan buys: bought at its limit, its buy kept by the next check: " + out);
  check(s["plans"].contains("EEE") && s["plans"]["EEE"].value("discovered", false) && s["plans"]["EEE"].value("placed", "") == TODAY &&
            s["plans"]["EEE"].value("ticker", "") == "EEE" && !s["plans"]["EEE"].contains("dropped") && s["plans"]["EEE"].contains("exitAbove") && s["plans"]["EEE"]["exitAbove"].is_null(),
        "one of today's plans from its buy (its bracket its only exit: never offered at the close beside it), never dropped as unlisted: " + s["plans"].dump());
  check(asked[1].count("EEE") && !s["plans"].contains("CCC") && b.where([](const T& t) { return t.share.symbol == "CCC"; }).empty(),
        "judged by the next check as a plan; an entry-only trade neither bought nor planned");
  check(s["rescan"].value("discovered", -1) == 1 && s["discover"].value("day", "") == TODAY && s["discover"].value("searched", 0) == 3 && s["discover"].value("tried", 0) == 5 &&
            !s["discover"].value("whole", true),
        "the shares searched counted over the day's checks, the turn kept for the session: " + s["rescan"].dump() + s["discover"].dump());
  {  // bought, held two sessions: at the close it is held under its bracket alone (the replay sold DSCV twice, 16-17 Apr, its close offer
     // beside its bracket: the take-profit sold the whole buy again the next morning)
    b.fill(eee[0], eee[0]->order.qty, 49.5);
    at("Europe/London", 16, 35);
    out += run(b, "UK", "close", st, ojson());
    check(b.where([](const T& t) { return t.share.symbol == "EEE" && t.order.action == "SELL" && t.order.ref.find("-close") != std::string::npos; }).empty(),
          "a discovered share bought: no sale offered at the close beside its bracket: " + out);
  }
  return out;
}

// The near-close buy: the share the evening's models rank first on the prices now, a quarter of the money, its stop following
// its finished sessions' highest price, left alone by the rescan and sold at the week's last close.
static std::string nearCheck() {
  struct Filled : FakeBroker {  // a market buy fills while the step waits
    void sleep(double) override {
      for (auto* t : where([](const T& x) { return x.order.action == "BUY" && x.order.type == "MKT" && x.status != "Filled"; })) fill(t, t->order.qty, 98);
    }
  } b;
  const std::string saved = TODAY;
  TODAY = "2026-12-02";  // a Wednesday
  std::vector<near::Traits> x(6000, near::Traits{});
  std::vector<const near::Traits*> at0;
  std::vector<float> y;
  for (std::size_t i = 0; i < x.size(); ++i) x[i][0] = float(i % 7) - 3, at0.push_back(&x[i]), y.push_back(x[i][0] < 0 ? 1.f : -1.f);  // a fall today pays
  near::Book evening;
  evening.asOf = "2026-12-01", evening.limits = {3, 0, true}, evening.test = {{"after", 0.01}};
  evening.models.each.resize(1), evening.models.each[0].fit(at0, y);
  std::vector<near::Bar> bars;
  for (int k = 0; k <= near::kPast; ++k) bars.push_back({k, 100, 101, 99, 100.0 + (k % 2 ? 1 : 0), 1e6});
  const near::Past past = *near::pastOf(bars.data() + bars.size());
  for (const char* t : {"BBB", "CCC", "DDD", "EEE"}) evening.shares.push_back({t, past, 0.001});
  const auto quote = [](double last) { return std::map<std::string, double>{{"close", 100}, {"open", 100}, {"high", 102}, {"low", 97}, {"last", last}}; };
  b.quoteOf = {{"BBB", quote(101)}, {"DDD", quote(98)}, {"EEE", quote(101.5)}};  // CCC: no price
  ojson bk = book("uk", 2, 3, ojson::array());
  bk["budget"] = {{"total", 5000.0}}, bk["near"] = evening.json();
  const fs::path st = dir / "holds-UK-near.json";
  {  // a share twice as wild as a full position's: half the money
    Filled w;
    w.quoteOf = b.quoteOf;
    ojson wild = bk;
    for (auto& s : wild["near"]["shares"]) s["past"][6] = 19 * std::pow(2 * near::kFullVol, 2);
    at("Europe/London", 16, 21);
    const std::string half = run(w, "UK", "near", dir / "holds-UK-wild.json", wild);
    check(std::fabs(w.trades.at(0)->order.qty * 98 / 62500 - 1) < 0.03, "half the money in a share twice as wild: " + half);
  }
  const auto charging = [&](double commission) {  // what IBKR charged the last order; the test counted 1.25
    Filled w;
    w.quoteOf = b.quoteOf;
    ojson counted = bk;
    counted["near"]["test"]["commission"] = 1.25, counted["near"]["test"]["order"] = 1250.0;
    const ojson fill = {{"side", "BOT"}, {"ticker", "AAA"}, {"ref", "ofm-UKH-2026-12-01"}, {"commission", commission}};
    save(dir / "history.jsonl", {{"kind", "result"}, {"market", "UK"}, {"fills", ojson::array({fill})}});
    setenv("HISTORY_DIR", dir.c_str(), 1);
    const std::string said = run(w, "UK", "near", dir / ("holds-UK-" + std::to_string(int(commission)) + ".json"), counted);
    unsetenv("HISTORY_DIR");
    return std::pair(w.trades.size(), said);
  };
  const auto [some, cheap] = charging(4);
  check(some == 2, "bought where its test pays what IBKR charges: " + cheap);
  const auto [none, dear] = charging(8);
  check(none == 0 && contains(dear, "makes nothing after costs, IBKR charging 8 an order"), "not where that eats what its test made: " + dear);
  at("Europe/London", 16, 21);
  {  // bought only under its fund's average: over it, nothing
    ojson over = bk;
    over["near"]["test"]["under"] = {{"fund", "FRA:XXX"}, {"now", false}};
    const std::string said = run(b, "UK", "near", dir / "holds-UK-over.json", over);
    check(b.trades.empty() && contains(said, "FRA:XXX over its 200-day average: nothing bought"), "none while its fund is over its average: " + said);
    bk["near"]["test"]["under"] = {{"fund", "FRA:XXX"}, {"now", true}};
  }
  std::string out = run(b, "UK", "near", st, bk);
  const auto buys = b.where([](const T& t) { return t.order.action == "BUY"; });
  check(buys.size() == 1 && buys[0]->share.symbol == "DDD" && buys[0]->order.type == "MKT" && buys[0]->order.qty == std::floor(125000 / 98.0), "the best share bought, a quarter of the money: " + out);
  T* stop = b.find("DDD", "SELL");
  const ojson pos = state(st)["positions"]["DDD"];
  const double vol = pos["near"]["vol"];
  check(stop->order.type == "STP" && stop->order.tif == "GTC" && stop->order.aux < 98 && stop->order.parentId == buys[0]->id, "never without its stop: " + out);
  check(pos["since"] == TODAY && pos["closes"] == 1 && pos["days"] == 3 && pos["entry"] == 98.0, "recorded as it filled, its sessions the week's left: " + pos.dump());
  const auto protect = [&] {
    bridge::Holds h(b, "UK", "protect", st, 5000, TODAY);
    h.setRescan([](const auto&, const auto&) { return ojson{{"orders", ojson::array()}}; });  // the engine would sell it
    out += h.run(ojson()) + "\n";
  };
  const auto stopNow = [&](double top) { return std::fabs(stop->order.aux - bridge::roundTo(top * std::exp(-3 * vol), 0.5, "down")) < 1e-9 && stop->status != "Cancelled"; };
  TODAY = "2026-12-03", b.bars5 = {{"DDD", {{100, 110, 99, 108}}}};
  at("Europe/London", 11, 0), protect();
  check(stopNow(98), "under the price paid until a session is over, not sold by the rescan: " + out);
  at("Europe/London", 16, 20), out += run(b, "UK", "close", st, ojson());
  ojson whole = bk;  // all the money in one position: DDD leaves less than half of it
  whole["near"]["slots"] = 1, whole["near"]["asOf"] = "2026-12-02", whole["budget"]["total"] = 2000.0;
  at("Europe/London", 16, 21), out += run(b, "UK", "near", st, whole);
  check(b.where([](const T& t) { return t.order.action == "BUY"; }).size() == 1 && contains(out, "no money of the market's left"), "none without a free position: " + out);
  TODAY = "2026-12-04", b.bars5.clear();
  at("Europe/London", 7, 50), protect();
  check(stopNow(110), "then under its highest price: " + out);
  at("Europe/London", 16, 20), out += run(b, "UK", "close", st, ojson());
  check(b.where([](const T& t) { return t.order.action == "SELL" && t.order.type == "MKT"; }).size() == 1, "sold at the week's last close: " + out);
  bk["near"]["asOf"] = "2026-12-03";
  out += run(b, "UK", "near", st, bk);
  check(b.where([](const T& t) { return t.order.action == "BUY"; }).size() == 1 && contains(out, "the week's last session: nothing bought"), "none on the week's last session: " + out);
  TODAY = saved;
  return out;
}

int main() {
  // the checks' day: today, or the next day every exchange they place on has a full session (a closed exchange's shares
  // are not placed, and CI runs on weekends and holidays too: on 26 Dec, ASX's Boxing Day, APAC's placing found no buy),
  // never a week's last (everything is sold at its close)
  TODAY = std::format("{:%F}", floor<days>(system_clock::now()));
  const auto allOpen = [](const std::string& d) {
    for (const char* x : {"LSE", "ENX", "XETR", "NYSE", "ASX", "SGX"})
      if (!bridge::calendar::exchangeSession(x, d) || !bridge::calendar::exchangeEarly(x, d).empty()) return false;
    for (const char* m : {"UK", "US", "APAC"})
      if (bridge::calendar::weekLast(m, d) == d) return false;
    return true;
  };
  while (!allOpen(TODAY)) TODAY = dayPlus(TODAY, 1);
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
  show(holdBook(), "hold book: bought as it goes in, 5 minutes after the open; offered at each close at or above its exit level; sold at any price on its last day; OK");
  show(todayNoStop(), "never without a stop: a buy of today found without one at a check, 15% down, given one under the price now with its take-profit, one cancelling the other, once; OK");
  show(guardRechecks(), "the guard asks IBKR again before it protects: a position its stop sold since gets no second stop; OK");
  show(noStopGuarded(), "never without a stop: a day's trade bought without one, already 15% down, given one under the price now, for the day; OK");
  show(strategyBook(), "strategy book: held with no exit level; OK");
  show(euBook(), "Europe: an EXCHANGE:CODE order in euros, good only for the bar it goes in; OK");
  show(bracketBook(), "intraday bracket: the buy the parent, a take-profit limit and a stop its day-order children, the last transmitting all; OK");
  show(bracketHold(), "held over two sessions: its bracket good till cancelled, kept at the first close, placed again by the 5-minute protection when it stopped working, sold at the second close; OK");
  check(bridge::tickerOf({7, "WKL", "SMART", "AEB", "EUR"}, "EU") == "AMS:WKL" && bridge::tickerOf({8, "IFX", "IBIS", "IBIS", "EUR"}, "INDEX") == "FRA:IFX" &&
            bridge::tickerOf({9, "BRK B", "SMART", "NYSE", "USD"}, "US") == "BRK.B" && bridge::tickerOf({10, "VTU", "LSE", "LSE", "GBP"}, "UK") == "VTU",
        "tickerOf: the engine's name of an IBKR share");
  show(weekEnd(), "a trade with sessions left sold at its week's last close, a holiday's Thursday; OK");
  show(openingCheck(), "a share's opening: its stop kept down by its learnt drop until its opening's noise is over, then back at its level; again before each open; OK");
  show(refreshTablesCheck(), "a scan during the session: its learnt openings refresh the plans at the next check (nothing else, an older book's dip tables dropped), the buy at the rescan's limit; a share it no longer lists not bought, bought again when listed again; OK");
  show(fundedLaterCheck(), "a market given money during the session: its money from the newest split at the next check, its book's shares watched, the rescan buys; OK");
  show(unfundedCheck(), "a market the newest split gives nothing: a tiny leftover of money taken to 0, its kept-apart orders never watched or bought; OK");
  show(rescanCheck(), "the 5-minute rescan: its book is the book now: a held position's new bracket, a dropped one sold; a buy working at each new limit with its stop, moved with it, cancelled when dropped; nothing without an answer or near the close; OK");
  show(liquidateBook(), "leftovers: an earlier day's position sold at the next price, its stops cancelled, once; the day's buy in its slot and money; OK");
  show(usBook(), "US: BRK.B as BRK B, routed SMART, good only for the bar it goes in; OK");
  show(apacBook(), "Asia-Pacific: ASX until 10:12 Sydney, SGX until 09:02 Singapore in round lots; OK");
  show(apacLead(), "a book with a lead: its limit and bracket set from the open the US's session since its close implies; from the close while that session is not in the bars; OK");
  show(indexBook(), "INDEX: a Xetra ETF on IBIS, good only for the bar it goes in; OK");
  show(legacyPositions(), "hold book: an earlier book's positions do not take the live book's slots; OK");
  show(unsoldProtected(), "hold book: a last-day sale IBKR refuses leaves the position under its stop and take-profit (good till cancelled), kept by the next checks; OK");
  show(closeOrders(), "hold book: no closing-auction order: the exit level offered by a day limit in its bracket's group (in a new one with its stop when refused, never beside it), the last day sold at market before the close; OK");
  show(goneCancelled(), "a position no longer held: dropped, its leftover orders cancelled; OK");
  show(discoveryCheck(), "the checks discover the market's other shares in turn (priced as the evening's close says), the rescan buys one from the price now: one of today's plans, judged by the later checks; OK");
  show(nearCheck(), "the near-close buy: the best share on the prices now with its stop, following its highest price, kept from the rescan, sold at the week's last close; OK");
  show(stopRacesSale(), "a stop that fills while it is cancelled is the sale: nothing sold twice, nothing sold beside an order that may still fill; OK");
  show(sameSymbol(), "another company's share with the same symbol left alone; flatten asks which, and buys back one sold short; OK");
  show(saleWaits(), "a sale taken but not filled: said, and the position gets its stop back once the sale is gone; OK");
  show(flattenCheck(), "flatten: the named positions sold at the next price, their working orders cancelled first; OK");
  fs::remove_all(dir);
}
