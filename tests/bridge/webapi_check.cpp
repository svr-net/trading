// The bridge on IBKR's Web API (bridge::WebApi) against a scripted IBKR: what it sends (a bracket in one request with
// its children linked by the parent's cOID, MOC/LOC/STP as the Web API names them, IBKR's question answered yes, a
// cancel) and how it reads IBKR's answers (contracts by exchange, the day's orders with their refs cut at '#' and their
// prices, fills as BOT/SLD with their order, a GTD order refused as IBKR refuses one, so the hold book places a day order).
#include <cstdlib>
#include <iostream>

#include "bridge/webapi.hpp"

using json = nlohmann::json;
static void check(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAILED: " << why << "\n";
    std::exit(1);
  }
}

struct FakeIbkr {
  std::vector<std::string> calls;
  std::vector<json> posted;  // order requests
  json orders = json::array();
  int nextId = 1000000001, asked = 0;
  bool question = true;
  std::map<std::string, std::string> status;  // IBKR id: status

  bridge::HttpReply operator()(const std::string& m, const std::string& p, const std::map<std::string, std::string>& q, const std::string& body) {
    std::string line = m + " " + p;
    for (const auto& [k, v] : q) line += " " + k + "=" + v;
    calls.push_back(line);
    const auto ok = [](const json& j) { return bridge::HttpReply{200, j.dump(), ""}; };
    if (p == "iserver/accounts") return ok({{"accounts", {"DU111", "DU222"}}});
    if (p == "portfolio/accounts") return ok(json::array({{{"id", "DU111"}}}));
    if (p == "trsrv/stocks") {
      const std::string s = q.at("symbols");
      if (s == "AAA") return ok({{"AAA", {{{"name", "AAA PLC"}, {"assetClass", "STK"}, {"contracts", {{{"conid", 11}, {"exchange", "LSE"}, {"isUS", false}}, {{"conid", 12}, {"exchange", "IBIS"}, {"isUS", false}}}}}}}});
      if (s == "SPY") return ok({{"SPY", {{{"name", "SPDR"}, {"assetClass", "STK"}, {"contracts", {{{"conid", 21}, {"exchange", "ARCA"}, {"isUS", true}}, {{"conid", 22}, {"exchange", "MEXI"}, {"isUS", false}}}}}}}});
      return ok(json::object());
    }
    if (p == "trsrv/secdef") return ok({{"secdef", {{{"conid", 11}, {"ticker", "AAA"}, {"listingExchange", "LSE"}, {"currency", "GBP"}}}}});
    if (p == "iserver/contract/11/info-and-rules") return ok({{"rules", {{"increment", 0.5}, {"incrementRules", {{{"lowerEdge", 0}, {"increment", 0.25}}, {{"lowerEdge", 100}, {"increment", 0.5}}}}}}});
    if (p == "iserver/marketdata/history") return ok({{"data", {{{"t", 1764201600000LL}, {"o", 340}, {"h", 352}, {"l", 338}, {"c", 349.5}, {"v", 1e6}}, {{"t", 1764288000000LL}, {"o", 349}, {"h", 355}, {"l", 333.3}, {"c", 350}, {"v", 2e6}}}}});
    if (p == "iserver/account/DU111/orders") {
      posted.push_back(json::parse(body));
      if (question && asked++ == 0) return ok(json::array({{{"id", "q-1"}, {"message", {"price exceeds the Percentage constraint of 3%"}}, {"isSuppressed", false}}}));
      return ok(reply(posted.back()));
    }
    if (p == "iserver/reply/q-1") return ok(reply(posted.back()));
    if (p.rfind("iserver/account/order/status/", 0) == 0) return ok({{"order_status", status[p.substr(29)]}});
    if (m == "DELETE") {
      status[p.substr(p.rfind('/') + 1)] = "Cancelled";
      return ok({{"msg", "Request was submitted"}});
    }
    if (p == "iserver/account/orders") return ok(q.count("force") ? json{{"orders", json::array()}, {"snapshot", false}} : json{{"orders", orders}, {"snapshot", true}});
    if (p == "iserver/account/trades")
      return ok(json::array({{{"execution_id", "e1"}, {"symbol", "AAA"}, {"side", "B"}, {"size", 10.0}, {"price", "349.50"}, {"order_ref", "ofm-UK-2026-11-23#k2x9a1"},
                              {"commission", "3.10"}, {"trade_time_r", 1764320400000LL}, {"conid", 11}, {"listing_exchange", "LSE"}}}));
    if (p == "portfolio/DU111/positions/0")
      return ok(json::array({{{"conid", 11}, {"ticker", "AAA"}, {"position", 10.0}, {"mktPrice", 351.0}, {"avgCost", 349.5}, {"unrealizedPnl", 15.0}, {"currency", "GBP"}, {"listingExchange", "LSE"}},
                             {{"conid", 21}, {"ticker", "SPY"}, {"position", 0.0}}}));
    return {404, "{\"error\":\"no such endpoint\"}", ""};
  }
  json reply(const json& req) {
    json r = json::array();
    for (const auto& o : req["orders"]) {
      const std::string id = std::to_string(nextId++);
      status[id] = "Submitted";
      r.push_back({{"order_id", id}, {"order_status", "Submitted"}, {"local_order_id", o["cOID"]}});
    }
    return r;
  }
};

int main() {
  using bridge::NewOrder;
  auto fake = std::make_shared<FakeIbkr>();
  bridge::WebApi api([fake](auto&&... a) { return (*fake)(a...); }, "", [](double) {});
  api.openAccount("");
  check(api.account() == "DU111", "the first account");

  // contracts
  const bridge::Share aaa = api.qualify({0, "AAA", "LSE", "", "GBP"});
  check(aaa.conId == 11 && aaa.primaryExchange == "LSE" && aaa.exchange == "LSE" && aaa.currency == "GBP", "AAA on LSE");
  check(api.qualify({0, "SPY", "SMART", "", "USD"}).conId == 21, "SPY: the US listing for SMART");
  check(!api.qualify({0, "ZZZ", "LSE", "", "GBP"}).valid(), "no such share");
  check(api.exitShare({11, "", "", "", ""}).exchange == "LSE", "the exit share routed to its listing");
  const auto t = api.ticks(aaa);
  check(t.at(50) == 0.25 && t.at(150) == 0.5, "the tick ladder");
  check(api.referenceClose(aaa) == 350 && api.floorPrice(aaa) == 333.0, "the reference close and the 20-day floor rounded down");
  check(fake->calls.back() == "GET iserver/contract/11/info-and-rules isBuy=true", fake->calls.back());

  // a bracket: the parent held, one child held, the last child sends all three in one request; IBKR's question answered yes
  const int parent = api.place(aaa, NewOrder::of("BUY", "LMT", 10, 349.5, 0, "ofm-UK-2026-11-23", "DAY").held());
  const int take = api.place(aaa, NewOrder::of("SELL", "LMT", 10, 360, 0, "ofm-UKST-2026-11-23", "DAY").child(parent, false));
  check(fake->posted.empty() && api.openOrders().size() == 2, "nothing sent while held");
  const int stop = api.place(aaa, NewOrder::of("SELL", "STP", 10, 0, 340, "ofm-UKSL-2026-11-23", "DAY").child(parent, true));
  check(fake->posted.size() == 1, "one request for the bracket");
  const json& o = fake->posted[0]["orders"];
  const std::string pc = o[0]["cOID"];
  check(o.size() == 3 && pc.rfind("ofm-UK-2026-11-23#", 0) == 0 && o[1]["parentId"] == pc && o[2]["parentId"] == pc && !o[0].contains("parentId"), o.dump());
  check(o[0]["orderType"] == "LMT" && o[0]["price"] == 349.5 && o[0]["side"] == "BUY" && o[0]["conid"] == 11 && o[0]["conidex"] == "11@LSE" && o[0]["acctId"] == "DU111", o[0].dump());
  check(o[2]["orderType"] == "STP" && o[2]["price"] == 340 && !o[2].contains("auxPrice"), "a stop's price is the Web API's stop price");
  check(std::find(fake->calls.begin(), fake->calls.end(), "POST iserver/reply/q-1") != fake->calls.end(), "the question answered");
  const auto f = api.fate(stop, 5);
  check(f.fate == "live" && !f.messages.empty() && f.messages[0].find("answered yes") != std::string::npos, "live, with IBKR's question in its messages");
  check(api.ibId(parent) == "1000000001" && api.ibId(take) == "1000000002" && api.ibId(stop) == "1000000003", "IBKR's ids by cOID");

  // MOC and LOC as the Web API names them
  api.place(aaa.routed("LSE"), NewOrder::of("SELL", "MOC", 10, 0, 0, "ofm-UK-2026-11-23-close", "DAY"));
  check(fake->posted.back()["orders"][0]["orderType"] == "MOC" && !fake->posted.back()["orders"][0].contains("price"), "MOC");
  api.place(aaa, NewOrder::of("SELL", "LOC", 10, 345, 0, "ofm-UKH-2026-11-23", "DAY"));
  check(fake->posted.back()["orders"][0]["orderType"] == "LOC" && fake->posted.back()["orders"][0]["price"] == 345, "LOC with its limit");

  // GTD: refused as IBKR refuses a good-till time; nothing sent
  const std::size_t sent = fake->posted.size();
  const int gtd = api.place(aaa, NewOrder::of("BUY", "LMT", 5, 349, 0, "ofm-UKH-2026-11-23", "GTD").until("20261123-16:35:00"));
  const auto gf = api.fate(gtd, 5);
  check(fake->posted.size() == sent && gf.fate == "dead" && gf.messages[0].find("GTD") != std::string::npos, "GTD refused (the hold book then places a day order)");

  // cancel
  api.cancel(take);
  check(fake->calls.back() == "DELETE iserver/account/DU111/order/1000000002" && api.fate(take, 1).fate == "dead", "cancelled");

  // the day's orders: refs cut at '#', prices from the fields or the description, filled ones among the completed
  fake->orders = json::array({{{"orderId", 1000000003LL}, {"conid", 11}, {"ticker", "AAA"}, {"side", "SELL"}, {"orderType", "Stop"}, {"totalSize", 10.0}, {"filledQuantity", 0.0},
                               {"remainingQuantity", 10.0}, {"status", "PreSubmitted"}, {"order_ref", "ofm-UKSL-2026-11-23#k2x9a3"}, {"timeInForce", "DAY"}, {"orderDesc", "Sell 10 Stop 340.00, Day"}},
                              {{"orderId", 1000000001LL}, {"conid", 11}, {"ticker", "AAA"}, {"side", "BUY"}, {"orderType", "Limit"}, {"totalSize", 10.0}, {"filledQuantity", 10.0},
                               {"remainingQuantity", 0.0}, {"status", "Filled"}, {"order_ref", "ofm-UK-2026-11-23#k2x9a1"}, {"price", "349.50"}}});
  const auto open = api.openOrders();
  check(open.size() == 1 && open[0].ref == "ofm-UKSL-2026-11-23" && open[0].type == "STP" && open[0].aux == 340 && open[0].action == "SELL" && open[0].orderId == stop &&
            open[0].permId == 1000000003LL,
        "open: the stop, its ref and its price from the description");
  const auto done = api.completedOrders();
  check(done.size() == 1 && done[0].ref == "ofm-UK-2026-11-23" && done[0].limit == 349.5 && done[0].status == "Filled" && done[0].orderId == parent, "completed: the filled buy");

  // fills
  const auto fills = api.fills();
  check(fills.size() == 1 && fills[0].side == "BOT" && fills[0].ref == "ofm-UK-2026-11-23" && fills[0].shares == 10 && fills[0].price == 349.5 && fills[0].permId == 1000000001LL &&
            fills[0].commission == 3.1 && fills[0].time == "09:00" && fills[0].share.conId == 11,
        "the fill with its order");
  check(fake->calls.back() == "GET iserver/account/trades days=1", fake->calls.back());

  // positions
  const auto pos = api.positions();
  check(pos.size() == 1 && pos[0].share.symbol == "AAA" && pos[0].qty == 10 && pos[0].avgCost == 349.5, "positions without the closed one");
  check(api.portfolio()[0].marketPrice == 351, "the portfolio's price");

  // an order IBKR rejects
  fake->question = false;
  FakeIbkr* fk = fake.get();
  bridge::WebApi rej([fk](const std::string& m, const std::string& p, const auto& q, const std::string& b) {
    if (p == "iserver/account/DU111/orders") return bridge::HttpReply{200, "{\"error\":\"We cannot accept an order at the limit price you selected.\"}", ""};
    return (*fk)(m, p, q, b);
  }, "DU111", [](double) {});
  const int bad = rej.place(aaa, NewOrder::of("BUY", "LMT", 10, 1, 0, "ofm-UK-2026-11-23", "DAY"));
  const auto bf = rej.fate(bad, 5);
  check(bf.fate == "dead" && bf.messages[0].find("cannot accept") != std::string::npos, "IBKR's rejection in the order's messages");

  check(bridge::webapi::period("2 D") == "2d" && bridge::webapi::period("1 M") == "1m" && bridge::webapi::typeOf("Stop Limit") == "STP LMT" && bridge::webapi::typeOf("TRAILLMT") == "TRAIL LIMIT",
        "names");
  std::cout << "webapi: contracts, ticks, bars, a bracket in one request with IBKR's question answered, MOC/LOC, GTD refused, cancel, the day's orders, fills and positions; OK\n";
}
