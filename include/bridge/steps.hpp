// The day's other order steps: the leftovers (the model's shares held from earlier days: listed, or sold at the next price),
// the close (today's orders cancelled, what they bought sold at the close), the report (today's fills by share) and
// the state (the desk's "Today at IBKR"). Each returns its output: its lines, its last line and its code.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/holds.hpp"

namespace bridge::steps {

// A step's result: its lines, its last line and its code.
struct Result {
  int code = 0;
  std::vector<std::string> lines;
  std::string last;
  std::string out() const {
    std::string b;
    for (const auto& l : lines) b += "  " + l + "\n";
    return b + last;
  }
};

inline const std::set<std::string>& currencies(const std::string& market) {
  static const std::map<std::string, std::set<std::string>> c{
      {"UK", {"GBP"}}, {"US", {"USD"}}, {"EU", {"EUR", "NOK"}}, {"APAC", {"AUD", "SGD"}}, {"INDEX", {"EUR", "USD"}}};
  return c.at(market);
}

inline std::vector<std::string> mine(const std::string& tickers, const std::string& market) {  // in order, without repeats
  std::vector<std::string> m;
  std::size_t a = 0;
  while (a <= tickers.size()) {
    std::size_t e = tickers.find(',', a);
    if (e == std::string::npos) e = tickers.size();
    const std::string t = tickers.substr(a, e - a);
    if (!t.empty()) {
      const auto k = t.rfind(':');
      const std::string s = ibSymbol(k == std::string::npos ? t : t.substr(k + 1), market);
      if (std::find(m.begin(), m.end(), s) == m.end()) m.push_back(s);
    }
    a = e + 1;
  }
  return m;
}
inline bool in(const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); }

inline std::string join(const std::vector<std::string>& v, const std::string& sep) {
  std::string s;
  for (std::size_t i = 0; i < v.size(); ++i) s += (i ? sep : "") + v[i];
  return s;
}

// The leftovers (or only listed): the model's shares still held from an earlier day (never the hold book's).
inline Result leftovers(Broker& ib, const std::string& market, const std::string& tickers, bool check, const std::string& today) {
  const auto my = mine(tickers, market);
  const auto& cur = currencies(market);
  std::vector<Position> held;
  for (const auto& p : ib.positions())
    if (p.qty > 0 && in(my, p.share.symbol) && (p.share.currency.empty() || cur.count(p.share.currency))) held.push_back(p);
  std::map<int, double> bookBought;
  for (const auto& f : ib.fills())
    if (f.ref.rfind("ofm-" + market + "H-", 0) == 0 && f.side == "BOT") bookBought[f.share.conId] += f.shares;
  std::erase_if(held, [&](const Position& p) { return p.qty - (bookBought.count(p.share.conId) ? bookBought[p.share.conId] : 0.0) <= 0; });
  Result r;
  if (check) {
    for (const auto& p : held) r.lines.push_back(p.share.symbol + ": " + g(p.qty) + " shares still held");
    r.code = held.empty() ? 0 : 1;
    r.last = held.empty() ? market + ": none of the model's shares held" : market + ": " + std::to_string(held.size()) + " of the model's shares still held";
    return r;
  }
  std::set<int> waiting;
  for (const auto& t : ib.openOrders())
    if (t.action == "SELL" && !t.dead()) waiting.insert(t.share.conId);
  const std::string day = "ofm-" + market + "-" + today;
  std::map<int, double> bought;
  for (const auto& f : ib.fills())
    if (f.ref.rfind(day, 0) == 0 && f.side == "BOT") bought[f.share.conId] += f.shares;
  bool okAll = true;
  int n = 0;
  for (const auto& p : held) {
    const double qty = p.qty - (bought.count(p.share.conId) ? bought[p.share.conId] : 0.0) - (bookBought.count(p.share.conId) ? bookBought[p.share.conId] : 0.0);
    if (qty <= 0) continue;
    ++n;
    if (waiting.count(p.share.conId)) {
      r.lines.push_back(p.share.symbol + ": a sale is already waiting");
      continue;
    }
    const auto [ok, msg] = sellOut(ib, p.share, qty, "ofm-" + market + "-leftover-" + today, false);
    okAll = okAll && ok;
    r.lines.push_back(msg);
  }
  ib.sleep(2);
  r.code = okAll ? 0 : 1;
  r.last = market + " leftovers: " + std::to_string(n) + " held from earlier days" + (r.lines.empty() ? "" : ": " + join(r.lines, "; "));
  return r;
}

// The close: today's orders cancelled (confirmed), what they bought sold at the close (never twice).
inline Result close(Broker& ib, const std::string& market, const std::string& today) {
  const std::string ref = "ofm-" + market + "-" + today;
  for (const auto& t : ib.openOrders())
    if (t.ref == ref) ib.cancel(t.orderId);
  for (int i = 0; i < 20; ++i) {
    bool done = true;
    for (const auto& t : ib.openOrders())
      if (t.ref == ref && !t.dead() && t.status != "Filled") done = false;
    if (done) break;
    ib.sleep(0.5);
  }
  std::vector<std::pair<int, std::string>> stuck;  // in order, one per share
  std::set<int> stuckIds, selling;
  for (const auto& t : ib.openOrders()) {
    if (t.dead() || t.status == "Filled" || t.status == "PendingCancel") continue;
    if (t.ref == ref) {
      if (stuckIds.insert(t.share.conId).second) stuck.emplace_back(t.share.conId, t.share.symbol);
      else
        for (auto& s : stuck)
          if (s.first == t.share.conId) s.second = t.share.symbol;
    }
    if (t.ref == ref + "-close" && t.action == "SELL") selling.insert(t.share.conId);
  }
  std::vector<int> order;
  std::map<int, std::pair<Share, double>> filled;
  for (const auto& f : ib.fills())
    if (f.ref == ref && f.side == "BOT") {
      if (!filled.count(f.share.conId)) order.push_back(f.share.conId), filled[f.share.conId] = {f.share, 0.0};
      filled[f.share.conId].second += f.shares;
    }
  std::map<int, double> held;
  for (const auto& p : ib.positions()) held[p.share.conId] = p.qty;
  bool okAll = true;
  Result r;
  for (const auto& s : stuck) {
    okAll = false;
    r.lines.push_back(s.second + ": an order of today could not be cancelled: NOT SOLD");
  }
  for (int id : order) {
    const Share& share = filled[id].first;
    const double qty = std::min(filled[id].second, held.count(id) ? held[id] : 0.0);
    if (qty > 0 && selling.count(id)) {
      r.lines.push_back(share.symbol + ": its sale at the close is already placed");
    } else if (qty > 0 && !stuckIds.count(id)) {
      const auto [ok, msg] = sellOut(ib, share, qty, ref + "-close", true);
      okAll = okAll && ok;
      r.lines.push_back(msg);
    }
  }
  ib.sleep(2);
  r.code = okAll ? 0 : 1;
  r.last = market + " close: " + (r.lines.empty() ? "nothing held" : join(r.lines, "; "));
  return r;
}

inline std::string soldBy(const std::string& ref, const std::string& type) {
  if (ref.size() >= 6 && ref.compare(ref.size() - 6, 6, "-close") == 0) return "close";
  if (type == "STP" || type == "TRAIL") return "stop";
  if (type == "LMT") return "take-profit";
  return "bracket";
}

inline ojson fin(double x) { return std::isfinite(x) && std::fabs(x) < 1e300 ? ojson(x) : ojson(); }

// An order reference of one of the market's books: the day's (ofm-<M>-), the hold book's (H-) and its stops (S), the
// last half-hour's (L-, LL-) and weekly momentum's (M-, MM-); never another market's whose name starts the same (UKP).
// Whatever day it names (a held position's stop placed days before fills today): IBKR's executions are today's.
inline bool marketRef(const std::string& ref, const std::string& market) {
  const std::string p = "ofm-" + market;
  if (ref.rfind(p, 0) != 0) return false;
  for (const std::string k : {"-", "H-", "S", "L-", "LL-", "M-", "MM-"})
    if (ref.compare(p.size(), k.size(), k) == 0) return true;
  return false;
}

// The report: today's fills of the model's orders (the day's and the hold book's), a share at a time; and every fill of
// the market's books, one by one, with its time and its order's kind, limit and time in force (what the backtest's prices
// are checked against: 26 Dec, the share totals alone could not tell an opening-auction buy from one during the day)
inline ojson report(Broker& ib, const std::string& market, const std::string& today) {
  // the day's orders (ofm-<M>-<day>), the hold book's buys and their close (ofm-<M>H-<day>), its brackets and the
  // safety net's stops (ofm-<M>S...): since the hold book (23 Nov), its buys and sales were all left out
  const std::string ref = "ofm-" + market + "-" + today, href = "ofm-" + market + "H-" + today, sref = "ofm-" + market + "S";
  std::map<long long, Ord> orders;
  auto all = ib.openOrders();
  for (const auto& o : ib.completedOrders()) all.push_back(o);
  for (const auto& o : all) orders[o.permId] = o;
  ojson per = ojson::object(), fills = ojson::array();
  const auto fills_ = ib.fills();
  for (const auto& f : fills_) {
    if (!marketRef(f.ref, market)) continue;
    const auto o = orders.find(f.permId);
    const bool known = o != orders.end();
    fills.push_back({{"time", f.time},
                     {"side", f.side},
                     {"ticker", f.share.symbol},
                     {"shares", f.shares},
                     {"price", fin(f.price)},
                     {"ref", f.ref},
                     {"type", known ? o->second.type : ""},
                     {"limit", known && o->second.limit > 0 ? fin(o->second.limit) : ojson()},
                     {"aux", known && o->second.aux > 0 ? fin(o->second.aux) : ojson()},
                     {"tif", known ? o->second.tif : ""},
                     {"commission", fin(f.commission)}});
  }
  for (const auto& f : fills_) {
    if (f.ref.rfind(ref, 0) != 0 && f.ref.rfind(href, 0) != 0 && f.ref.rfind(sref, 0) != 0) continue;
    if (!per.contains(f.share.symbol))
      per[f.share.symbol] = {{"ticker", f.share.symbol}, {"currency", f.share.currency}, {"bought", 0.0}, {"buy_value", 0.0}, {"sold", 0.0},
                             {"sell_value", 0.0},     {"pnl", 0.0},                    {"commission", 0.0}};
    ojson& e = per[f.share.symbol];
    const bool buy = f.side == "BOT";
    e[buy ? "bought" : "sold"] = e[buy ? "bought" : "sold"].get<double>() + f.shares;
    if (!buy) {
      e["soldBy"] = f.ref.size() >= 6 && f.ref.compare(f.ref.size() - 6, 6, "-close") == 0 ? "close" : soldBy("", orders.count(f.permId) ? orders[f.permId].type : "");
      e["soldAt"] = f.time.empty() ? ojson() : ojson(f.time);
    }
    e[buy ? "buy_value" : "sell_value"] = e[buy ? "buy_value" : "sell_value"].get<double>() + f.shares * f.price;
    if (f.commission != 0 && std::fabs(f.commission) < 1e300) e["commission"] = e["commission"].get<double>() + f.commission;
    if (f.realizedPnl != 0 && std::fabs(f.realizedPnl) < 1e300) e["pnl"] = e["pnl"].get<double>() + f.realizedPnl;
  }
  ojson out = ojson::array();
  for (const auto& e : per) {
    const double bought = e["bought"], sold = e["sold"];
    const ojson buy = bought != 0 ? ojson(e["buy_value"].get<double>() / bought) : ojson();
    const ojson sell = sold != 0 ? ojson(e["sell_value"].get<double>() / sold) : ojson();
    ojson m = ojson::object();
    m["ticker"] = e["ticker"], m["currency"] = e["currency"], m["bought"] = bought, m["buy"] = buy, m["sold"] = sold, m["sell"] = sell;
    m["ret"] = !buy.is_null() && !sell.is_null() ? ojson(sell.get<double>() / buy.get<double>() - 1) : ojson();
    m["pnl"] = e["pnl"], m["commission"] = e["commission"], m["soldBy"] = e.value("soldBy", ojson()), m["soldAt"] = e.value("soldAt", ojson());
    out.push_back(m);
  }
  return {{"date", today}, {"market", market}, {"trades", out}, {"fills", fills}};
}

// Now in the bridge's own zone, as ISO 8601 with its offset, without fractions ("Z" for UTC).
inline std::string isoNow() {
  using namespace std::chrono;
  const auto now = clock()();
  const time_zone* tz = nullptr;
  try {
    tz = current_zone();
  } catch (...) {
  }
  if (!tz) return std::format("{:%FT%T}Z", now);
  const auto info = tz->get_info(now);
  const auto local = tz->to_local(now);
  if (info.offset == seconds(0)) return std::format("{:%FT%T}Z", local);
  const long long off = duration_cast<minutes>(info.offset).count();
  return std::format("{:%FT%T}{}{:02}:{:02}", local, off < 0 ? '-' : '+', std::llabs(off) / 60, std::llabs(off) % 60);
}

// The state: the live state of the day's trades and the model's holdings (the desk's "Today at IBKR").
// holdBook: the market's hold book (holds-<M>.json: its positions held under their bracket), for the desk's held rows;
// otherBooks: the other books' shares by ticker (weekly momentum's, the last half-hour's: since, days, closes, qty, entry,
// "exit", how each leaves; "guarded" with bracketTake and bracketStop when its book keeps them working: weekly
// momentum's), held rows beside the hold book's.
inline ojson state(Broker& ib, const std::string& market, const std::string& tickers, double capital, const std::string& today,
                   const ojson& holdBook = ojson::object(), const ojson& otherBooks = ojson::object()) {
  // sref: the hold book's protective orders (any day's: a position's stop and take-profit, the safety net's stops)
  const std::string ref = "ofm-" + market + "-" + today, href = "ofm-" + market + "H-" + today, sref = "ofm-" + market + "S";
  const auto ours = [&](const std::string& r) { return r.rfind(ref, 0) == 0 || r.rfind(href, 0) == 0 || r.rfind(sref, 0) == 0; };
  const auto my = mine(tickers, market);
  ojson rows = ojson::object();
  const auto row = [&](const Share& c) -> ojson& {
    if (!rows.contains(c.symbol))
      rows[c.symbol] = {{"ticker", c.symbol}, {"currency", c.currency}, {"state", ""}, {"limit", nullptr}, {"stop", nullptr}, {"take", nullptr},
                        {"bought", 0.0},      {"buy", nullptr},         {"sold", 0.0}, {"sell", nullptr},  {"soldBy", ""},     {"held", 0.0},
                        {"price", nullptr},   {"pnl", 0.0},             {"open", nullptr}, {"fees", 0.0}, {"feesKnown", false}, {"ordered", nullptr},
                        {"note", ""}};
    return rows[c.symbol];
  };
  std::map<long long, Ord> orders;
  auto all = ib.openOrders();
  for (const auto& o : ib.completedOrders()) all.push_back(o);
  for (const auto& o : all) {
    if (!ours(o.ref)) continue;
    orders[o.permId] = o;  // a sale's order (what sold it)
    const bool protective = o.ref.rfind(sref, 0) == 0;
    if (protective && (o.dead() || o.status == "Filled")) continue;  // a protective order shown while it works
    ojson& r = row(o.share);
    if (o.action == "BUY" && o.parentId == 0 && o.type == "LMT") {
      r["limit"] = fin(o.limit);
      r["buyStatus"] = o.status;
      r["ordered"] = (r["ordered"].is_null() ? 0.0 : r["ordered"].get<double>()) + o.qty;
    } else if (o.action == "SELL" && (o.type == "STP" || o.type == "TRAIL")) {
      r["stop"] = o.type == "STP" ? fin(o.aux) : fin(o.trailStop);
    } else if (o.action == "SELL" && o.type == "LMT" && (o.parentId != 0 || protective)) {
      if (r["take"].is_null()) r["take"] = fin(o.limit);
    }
  }
  std::map<std::pair<std::string, std::string>, double> bv;
  for (const auto& f : ib.fills()) {
    if (!ours(f.ref)) continue;
    ojson& r = row(f.share);
    const std::string k = f.side == "BOT" ? "bought" : "sold";
    r[k] = r[k].get<double>() + f.shares;
    bv[{r["ticker"].get<std::string>(), k}] += f.shares * f.price;
    if (k == "sold") {
      const auto o = orders.find(f.permId);
      const std::string by = f.ref.size() >= 6 && f.ref.compare(f.ref.size() - 6, 6, "-close") == 0 ? "close"
                             : o == orders.end()                                                    ? "sale"
                             : o->second.type == "STP" || o->second.type == "TRAIL"                 ? "stop"
                             : o->second.type == "LMT"                                              ? "take-profit"
                                                                                                    : "sale";
      std::set<std::string> s;
      const std::string was = r["soldBy"].get<std::string>();
      for (std::size_t a = 0; a < was.size();) {
        std::size_t e = was.find(", ", a);
        if (e == std::string::npos) e = was.size();
        if (e > a) s.insert(was.substr(a, e - a));
        a = e + 2;
      }
      s.insert(by);
      r["soldBy"] = join({s.begin(), s.end()}, ", ");
    }
    if (f.commission != 0 && std::fabs(f.commission) < 1e300) {
      r["fees"] = r["fees"].get<double>() + f.commission;
      r["feesKnown"] = true;
    }
  }
  for (const auto& [key, value] : bv) {
    ojson& r = rows[key.first];
    const double q = r[key.second];
    r[key.second == "bought" ? "buy" : "sell"] = q != 0 ? ojson(value / q) : ojson();
  }
  for (auto& r : rows) {
    if (r["sold"].get<double>() != 0 && !r["buy"].is_null() && !r["sell"].is_null()) {
      double mag = 1.0;
      for (const auto& f : ib.fills()) {
        if (f.share.symbol != r["ticker"].get<std::string>()) continue;
        const Ticks t = ib.ticks(f.share);
        mag = t.magnifier == 0 ? 1.0 : t.magnifier;
        if (mag == 1.0 && !r["ordered"].is_null() && !r["limit"].is_null() && capital > 0) {
          const double k = r["ordered"].get<double>() * r["limit"].get<double>() / capital;
          mag = k > 0 && std::fabs(std::log(k / 100.0)) < std::fabs(std::log(k)) ? 100.0 : 1.0;
        }
        break;
      }
      r["pnl"] = std::min(r["sold"].get<double>(), r["bought"].get<double>()) * (r["sell"].get<double>() - r["buy"].get<double>()) / mag - r["fees"].get<double>();
    }
  }
  const auto holdings = ib.portfolio();
  for (const auto& it : holdings) {
    if (it.qty <= 0 || (!in(my, it.share.symbol) && !rows.contains(it.share.symbol))) continue;
    ojson& r = row(it.share);
    r["held"] = it.qty;
    r["price"] = fin(it.marketPrice);
    r["open"] = fin(it.unrealizedPnl);
    if (r["bought"].get<double>() == 0) r["buy"] = fin(it.avgCost);
  }
  std::set<std::string> waiting;
  for (const auto& t : ib.openOrders())
    if (t.action == "SELL" && !t.dead()) waiting.insert(t.share.symbol);
  for (auto& r : rows) {
    const std::string st = r.contains("buyStatus") && r["buyStatus"].is_string() ? r["buyStatus"].get<std::string>() : "";
    r.erase("buyStatus");
    const double held = r["held"], bought = r["bought"], sold = r["sold"];
    const bool w = waiting.count(r["ticker"].get<std::string>()) > 0;
    const std::string by = r["soldBy"].get<std::string>();
    if (held != 0 && bought == 0) r["state"] = std::string("held from an earlier day") + (w ? ", sale waiting" : "");
    else if (held != 0) r["state"] = std::string("bought, held") + (w ? ", sale placed" : "");
    else if (bought != 0 && sold >= bought) r["state"] = "sold (" + (by.empty() ? std::string("sale") : by) + ")";
    else if (st == "Cancelled" || st == "ApiCancelled" || st == "Inactive") r["state"] = st == "Cancelled" ? "not bought (expired)" : "refused by IBKR";
    else if (st == "Filled") r["state"] = "bought";
    else if (!st.empty() && st != "null") r["state"] = "waiting to buy";
    else r["state"] = "no order";
  }
  // each share's chance of a net profit at the bridge's last check today (its buy's, or its bracket's when held: the
  // hold book's record of its checks), by IBKR's name of the share
  // (with its fill), and its chance once bought
  std::map<std::string, double> pNow, pbNow;
  if (holdBook.contains("intraday") && holdBook["intraday"].is_object() && holdBook["intraday"].contains("levels") && holdBook["intraday"]["levels"].is_object() &&
      holdBook["intraday"]["levels"].contains(today))
    for (const auto& [sym, lv] : holdBook["intraday"]["levels"][today].items()) {
      if (!lv.is_array() || lv.empty() || !lv.back().is_array()) continue;
      if (lv.back().size() >= 5 && lv.back()[4].is_number()) pNow[sym] = lv.back()[4].get<double>();
      if (lv.back().size() >= 6 && lv.back()[5].is_number()) pbNow[sym] = lv.back()[5].get<double>();
    }
  for (auto& [sym, r] : rows.items()) {
    if (pNow.count(sym)) r["p"] = pNow.at(sym);
    if (pbNow.count(sym)) r["pb"] = pbNow.at(sym);
  }
  std::vector<ojson> shares;
  for (const auto& r : rows) shares.push_back(r);
  std::stable_sort(shares.begin(), shares.end(), [](const ojson& a, const ojson& b) {
    return std::make_tuple(a["held"].get<double>() == 0, a["bought"].get<double>() == 0, a["ticker"].get<std::string>()) <
           std::make_tuple(b["held"].get<double>() == 0, b["bought"].get<double>() == 0, b["ticker"].get<std::string>());
  });
  // the day at a glance (the market's card): today's P&L, realised and open, the shares bought and held
  const auto val = [](const ojson& o, const char* k) { return o.contains(k) && o[k].is_number() ? o[k].get<double>() : 0.0; };
  double dayPnl = 0;
  int bought = 0, heldN = 0;
  std::string cur;
  for (const auto& r : shares) {
    dayPnl += val(r, "pnl") + val(r, "open");
    if (cur.empty() && r["currency"].is_string()) cur = r["currency"];
    bought += val(r, "bought") > 0, heldN += val(r, "held") > 0;
  }
  // the hold book's positions still held at IBKR, as the desk shows them: each with its price and open P&L, its bracket's levels
  // as moves from the price, and its session of the ones it may be held; today's buys among them from their fill (the book
  // records them at the close: until then the day's plan and its bracket, at IBKR's price paid)
  ojson book = holdBook.contains("positions") && holdBook["positions"].is_object() ? holdBook["positions"] : ojson::object();
  if (holdBook.contains("pending") && holdBook["pending"].is_object())
    for (const auto& [t, p] : holdBook["pending"].items())
      if (p.is_object() && !book.contains(t))
        book[t] = {{"since", today}, {"days", p.value("days", ojson())}, {"bracketTake", p.value("bracketTake", ojson())}, {"bracketStop", p.value("bracketStopAt", ojson())}};
  if (otherBooks.is_object())
    for (const auto& [t, p] : otherBooks.items())
      if (p.is_object() && !book.contains(t)) book[t] = p;
  ojson held = ojson::array();
  for (const auto& [t, p] : book.items()) {
    if (!p.is_object()) continue;
    const Holding* h = nullptr;
    for (const auto& it : holdings) {
      std::string sym = it.share.symbol;
      std::replace(sym.begin(), sym.end(), ' ', '.');
      if (it.qty != 0 && sym == t) h = &it;  // a short sale too (the last half-hour's)
    }
    if (!h) continue;  // sold (the book forgets it at its next step): not held
    // IBKR's price and the book's levels can be in different units (an LSE share: IBKR's price in pounds, the book's
    // prices in pence): each level in IBKR's unit, by the factor (1 or 100) that brings it nearest IBKR's price
    const double px = h ? h->marketPrice : 0;
    const auto inPx = [px](double v) { return px > 0 && v > 0 && std::fabs(std::log(v / (100 * px))) < std::fabs(std::log(v / px)) ? v / 100 : v; };
    const double entry = val(p, "entry") > 0 ? inPx(val(p, "entry")) : h->avgCost, take = inPx(val(p, "bracketTake")), stop = inPx(val(p, "bracketStop"));
    const long long days = std::max(1LL, (long long)val(p, "days")), closes = (long long)val(p, "closes");
    // its protection as IBKR has it now: a stop and a take-profit working for it (the hold book's, or the other books'
    // own: weekly momentum's ofm-<M>M-<week>-xL and -xT, the last half-hour's ofm-<M>L-<day>-xL and -xT; a short
    // position's buy back), or being sold
    bool stopOn = false, takeOn = false;
    const std::string closing = h->qty < 0 ? "BUY" : "SELL";
    for (const auto& o : all) {
      std::string s = o.share.symbol;
      std::replace(s.begin(), s.end(), ' ', '.');
      const bool own = ours(o.ref) || o.ref.rfind("ofm-" + market + "M-", 0) == 0 || o.ref.rfind("ofm-" + market + "L-", 0) == 0;
      if (s != t || o.action != closing || o.dead() || o.status == "Filled" || !own) continue;
      stopOn = stopOn || o.type == "STP" || o.type == "TRAIL", takeOn = takeOn || o.type == "LMT";
    }
    // another book's share: its book's exit, after its stop and take-profit when its book keeps them (guarded: weekly
    // momentum's); one that keeps none (the last half-hour's, out by the close) protected by its exit; its sessions only
    // when it counts them
    const bool exiting = p.value("exiting", std::string()) == today, other = p.contains("exit") && p["exit"].is_string(), guarded = other && p.value("guarded", false);
    const std::string protection = exiting ? "being sold" : stopOn && takeOn ? "stop and take-profit working" : stopOn ? "stop working" : "NO STOP WORKING";
    const std::string status = guarded ? protection + "; " + p["exit"].get<std::string>() : other ? p["exit"].get<std::string>() : protection;
    held.push_back({{"ticker", t}, {"qty", val(p, "qty") > 0 ? std::min(val(p, "qty"), h->qty) : h->qty}, {"since", p.value("since", "")}, {"entry", fin(entry)}, {"price", px > 0 ? fin(px) : ojson()},
                    {"take", take > 0 ? fin(take) : ojson()}, {"stop", stop > 0 ? fin(stop) : ojson()},
                    {"takeRel", px > 0 && take > 0 ? fin(take / px - 1) : ojson()}, {"stopRel", px > 0 && stop > 0 ? fin(stop / px - 1) : ojson()},
                    {"session", other && !(val(p, "days") > 0) ? ojson() : ojson(std::to_string(std::min(closes + 1, days)) + " of " + std::to_string(days))},
                    {"open", h ? fin(h->unrealizedPnl) : ojson()}, {"ret", px > 0 && entry > 0 ? fin(h->qty < 0 ? 1 - px / entry : px / entry - 1) : ojson()},
                    {"status", status}, {"protected", (other && !guarded) || exiting || stopOn}, {"value", px > 0 ? fin(px * h->qty) : ojson()},
                    {"p", pNow.count(h->share.symbol) ? ojson(pNow.at(h->share.symbol)) : ojson()},
                    {"pb", pbNow.count(h->share.symbol) ? ojson(pbNow.at(h->share.symbol)) : ojson()}});
  }
  return {{"market", market}, {"date", today}, {"at", isoNow()}, {"shares", shares},
          {"day", {{"pnl", dayPnl}, {"currency", cur}, {"bought", bought}, {"held", heldN}}}, {"held", held}};
}

// The account's tiles as the desk shows them, from IBKR's account values: the profits IBKR's ledger totals in the base
// currency ($LEDGER-<key>:BASE), the others in the account's own currency (BASE named as the net liquidation's).
inline ojson accountTiles(const std::map<std::string, std::string>& acct) {
  const auto find = [&](const std::function<bool(const std::string&)>& f) -> const std::pair<const std::string, std::string>* {
    for (const auto& kv : acct)
      if (f(kv.first)) return &kv;
    return nullptr;
  };
  const auto ends = [](const std::string& a, const std::string& b) { return a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0; };
  std::string base;
  if (const auto* n = find([&](const std::string& k) { return k.rfind("NetLiquidation:", 0) == 0 && !ends(k, ":BASE"); })) base = n->first.substr(n->first.find(':') + 1);
  ojson out = ojson::array();
  for (const auto& [k, label] : std::vector<std::pair<std::string, std::string>>{{"NetLiquidation", "Net liquidation"}, {"TotalCashValue", "Cash"},
                                                                                 {"GrossPositionValue", "In positions"}, {"UnrealizedPnL", "Open profit"},
                                                                                 {"RealizedPnL", "Realised today"}, {"BuyingPower", "Buying power"}}) {
    const bool profit = k.find("PnL") != std::string::npos;
    const auto* hit = profit ? find([&](const std::string& x) { return x == "$LEDGER-" + k + ":BASE"; }) : nullptr;
    if (!hit) hit = find([&](const std::string& x) { return x.rfind(k + ":", 0) == 0 && !ends(x, ":BASE"); });
    if (!hit) hit = find([&](const std::string& x) { return x == k || x.rfind(k + ":", 0) == 0; });
    double v = NAN;
    std::string cur;
    if (hit) {
      try {
        v = std::stod(hit->second);
      } catch (...) {
      }
      const auto c = hit->first.find(':');
      cur = c == std::string::npos ? "" : hit->first.substr(c + 1);
      if (cur == "BASE") cur = base;
    }
    out.push_back({{"label", label}, {"value", fin(v)}, {"currency", cur}, {"profit", profit}});
  }
  return out;
}

}  // namespace bridge::steps
