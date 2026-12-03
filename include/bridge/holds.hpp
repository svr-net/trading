// The multi-day book: its own orders (orderRef ofm-<MARKET>H-<date>) and its positions kept in the
// hold-state file (the bridge's history folder).
//   place    the positions no longer held are dropped (sold); the daily update sells what the model no longer holds
//            and moves the others' stops; each order for a share not held is placed (a limit buy at its limit, or in
//            the opening auction only: entry "open", good till a few minutes after the open)
//   protect  a buy-back filled since the last run: a position again with its own stop and buy-back at once
//   close    today's fills become positions; today's unfilled buys are cancelled; each position is offered in the
//            closing auction (its last day at any price; before that at or above its exit level), its stop kept
//   record   the close's catch-up when its window was missed: the day's buys recorded, every stop placed
//   liquidate  every position from an earlier day sold now
// A stop: a good-till-cancelled stop sell at IBKR (orderRef ofm-<MARKET>S-...), with its buy-back coupled to it as a
// child (a buy stop-limit, or a trailing one), moved each morning to the day's level.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/broker.hpp"

namespace bridge {

using ojson = nlohmann::ordered_json;

struct Venue {
  std::string exchange, currency;
};
inline const std::map<std::string, Venue>& marketVenue() {
  static const std::map<std::string, Venue> v{{"UK", {"LSE", "GBP"}}, {"US", {"SMART", "USD"}}, {"APAC", {"ASX", "AUD"}}, {"EU", {"SBF", "EUR"}}, {"INDEX", {"IBIS", "EUR"}}};
  return v;
}
inline const std::map<std::string, Venue>& exchangeVenue() {
  static const std::map<std::string, Venue> v{
      {"AMEX", {"SMART", "USD"}}, {"ARCA", {"SMART", "USD"}}, {"NYSE", {"SMART", "USD"}}, {"NASDAQ", {"SMART", "USD"}}, {"BATS", {"SMART", "USD"}},
      {"PAR", {"SBF", "EUR"}},    {"AMS", {"AEB", "EUR"}},    {"BRU", {"ENEXT.BE", "EUR"}}, {"LIS", {"BVL", "EUR"}},     {"MSE", {"BM", "EUR"}},
      {"FRA", {"IBIS", "EUR"}},   {"OSL", {"OSE", "NOK"}},    {"ASX", {"ASX", "AUD"}},      {"SGX", {"SGX", "SGD"}}};
  return v;
}
struct OpenAt {
  std::string zone;
  int hour, minute;
};
inline const std::map<std::string, OpenAt>& marketOpen() {
  static const std::map<std::string, OpenAt> v{{"UK", {"Europe/London", 8, 0}}, {"EU", {"Europe/Paris", 9, 0}}, {"US", {"America/New_York", 9, 30}},
                                               {"APAC", {"Australia/Sydney", 10, 0}}, {"INDEX", {"Europe/Berlin", 9, 0}}};
  return v;
}
inline const std::map<std::string, OpenAt>& auctionEnd() {
  static const std::map<std::string, OpenAt> v{{"ASX", {"Australia/Sydney", 10, 12}}, {"SGX", {"Asia/Singapore", 9, 2}}};
  return v;
}
constexpr int kAuctionMinutes = 2;
inline int boardLot(const std::string& ex) { return ex == "SGX" ? 100 : 1; }

// The clock (the checks set their own day and time).
inline std::function<std::chrono::sys_seconds()>& clock() {
  static std::function<std::chrono::sys_seconds()> c = [] { return std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()); };
  return c;
}

// --- the helpers ----------------------------------------------------------------------------------------------------
inline std::string ibSymbol(std::string ticker, const std::string& market) {
  if (market == "US") std::replace(ticker.begin(), ticker.end(), '.', ' ');
  return ticker;
}

// The share of an order's ticker (EXCHANGE:SYMBOL, or the market's venue); invalid for an exchange not traded.
inline Share shareOf(const std::string& ticker, const std::string& market) {
  const auto k = ticker.find(':');
  if (k != std::string::npos) {
    const auto it = exchangeVenue().find(ticker.substr(0, k));
    if (it == exchangeVenue().end()) return {};
    return {0, ticker.substr(k + 1), it->second.exchange, "", it->second.currency};
  }
  const auto& v = marketVenue().at(market);
  return {0, ibSymbol(ticker, market), v.exchange, "", v.currency};
}

inline double roundTo(double x, double tick, const std::string& how) {
  double n = x / tick;
  n = how == "down" ? std::floor(n + 1e-9) : how == "up" ? std::ceil(n - 1e-9) : std::nearbyint(n);
  return std::round(n * tick * 1e10) / 1e10;
}

// A JSON value as a number: a number, a non-empty string's number, else NaN.
inline double num(const ojson& v) {
  if (v.is_number()) return v.get<double>();
  if (v.is_string() && !v.get<std::string>().empty()) return std::stod(v.get<std::string>());
  return NAN;
}
inline double num(const ojson& m, const std::string& k) { return m.is_object() && m.contains(k) ? num(m.at(k)) : NAN; }
inline bool has(const ojson& m, const std::string& k) { return m.is_object() && m.contains(k) && !m.at(k).is_null(); }
inline bool isTrue(const ojson& m, const std::string& k) { return has(m, k) && m.at(k).is_boolean() && m.at(k).get<bool>(); }
inline bool isFalse(const ojson& m, const std::string& k) { return has(m, k) && m.at(k).is_boolean() && !m.at(k).get<bool>(); }
inline std::string str(const ojson& m, const std::string& k) {
  if (!has(m, k)) return "";
  return m.at(k).is_string() ? m.at(k).get<std::string>() : m.at(k).dump();
}

// Python's {:g}
inline std::string g(double x) {
  if (std::isnan(x)) return "nan";
  char b[64];
  std::snprintf(b, sizeof b, "%.6g", x);
  std::string s = b;
  const auto e = s.find('e');
  const auto trim = [](std::string m) {
    if (m.find('.') != std::string::npos) {
      while (!m.empty() && m.back() == '0') m.pop_back();
      if (!m.empty() && m.back() == '.') m.pop_back();
    }
    return m;
  };
  if (e != std::string::npos) {
    const int ex = std::stoi(s.substr(e + 1));
    char t[16];
    std::snprintf(t, sizeof t, "e%c%02d", ex < 0 ? '-' : '+', std::abs(ex));
    return trim(s.substr(0, e)) + t;
  }
  return trim(s);
}

inline std::string fmtPct(double x) {  // "%+.2f"
  char b[32];
  std::snprintf(b, sizeof b, "%+.2f", x);
  return b;
}

inline double sharesFor(const ojson& o, double money, double price) {
  if (!(price > 0)) return 0;
  const std::string t = str(o, "ticker");
  const auto k = t.find(':');
  const int lot = boardLot(k == std::string::npos ? "" : t.substr(0, k));
  return std::floor(money / price / lot + 1e-9) * lot;
}

inline double capitalOf(const ojson& o, double capital) {
  const double c = has(o, "capital") && num(o, "capital") != 0 ? num(o, "capital") : capital;
  return has(o, "maxCapital") && num(o, "maxCapital") != 0 ? std::min(c, num(o, "maxCapital")) : c;
}

inline double perShare(const ojson& o, const std::string& market) { return market == "UK" ? num(o, "limit") / 100.0 : num(o, "limit"); }

inline std::string utcStamp(std::chrono::sys_seconds t) { return std::format("{:%Y%m%d-%H:%M:%S}", t); }

// The market's local time today at h:m, as UTC.
inline std::chrono::sys_seconds localToday(const std::string& zone, int h, int m) {
  using namespace std::chrono;
  const auto* tz = locate_zone(zone);
  const auto local = tz->to_local(clock()());
  const auto day = floor<days>(local);
  return floor<seconds>(tz->to_sys(day + hours(h) + minutes(m)));
}

inline std::string auctionEndUtc(const std::string& market, const std::string& ticker) {
  const auto k = ticker.find(':');
  const auto a = auctionEnd().find(k == std::string::npos ? "" : ticker.substr(0, k));
  if (a != auctionEnd().end()) return utcStamp(localToday(a->second.zone, a->second.hour, a->second.minute));
  const auto& o = marketOpen().at(market);
  return utcStamp(localToday(o.zone, o.hour, o.minute) + std::chrono::minutes(kAuctionMinutes));
}

inline std::string said(const std::vector<std::string>& msgs) {
  if (msgs.empty()) return "";
  std::string s = " [IBKR: ";
  for (std::size_t i = 0; i < msgs.size(); ++i) s += (i ? " | " : "") + msgs[i];
  return s + "]";
}

// The named shares' whole positions sold at the next price, in any market: each share's working orders cancelled,
// then a day market sell on its primary exchange (an exchange that is shut holds it for its next open). For positions
// no book manages (1 Dec: APAC and US shares from before the same-day books, held with borrowed AUD and SGD).
inline std::vector<std::string> flatten(Broker& ib, const std::vector<std::string>& symbols, const std::string& today) {
  std::vector<std::string> out;
  std::map<std::string, Position> held;
  for (const auto& p : ib.positions())
    if (p.qty > 0) held[p.share.symbol] = p;
  for (const auto& sym : symbols) {
    const auto it = held.find(sym);
    if (it == held.end()) {
      out.push_back(sym + ": not held");
      continue;
    }
    for (const auto& o : ib.openOrders())
      if (o.share.symbol == sym && !o.dead()) ib.cancel(o.orderId);
    const Share c = ib.exitShare(it->second.share);
    const int id = ib.place(c.valid() ? c : it->second.share, NewOrder::of("SELL", "MKT", it->second.qty, 0, 0, "ofm-FLAT-" + today, "DAY"));
    const Fate f = ib.fate(id, 15);
    out.push_back(sym + ": sell " + g(it->second.qty) + " at the next price: " + f.fate + said(f.messages));
  }
  return out;
}

// sell_out: at the close (MOC) or at the next price; a limit at the 20-day low when that does not survive.
inline std::pair<bool, std::string> sellOut(Broker& ib, const Share& share, double qty, const std::string& ref, bool atClose) {
  const Share c = ib.exitShare(share);
  if (!c.valid()) return {false, share.symbol + ": not found at IBKR, NOT SOLD"};
  const std::string kind = atClose ? "at the close" : "at market";
  const Fate f = ib.fate(ib.place(c, NewOrder::of("SELL", atClose ? "MOC" : "MKT", qty, 0, 0, ref, "DAY")), 20);
  const std::string s1 = said(f.messages);
  if (f.fate != "dead") return {true, c.symbol + ": sell " + g(qty) + " " + kind + ": " + f.fate + s1};
  const double lim = ib.floorPrice(c);
  if (std::isnan(lim)) return {false, c.symbol + ": sell " + kind + " did not survive" + s1 + "; no price for a limit: NOT SOLD"};
  const Fate f2 = ib.fate(ib.place(c, NewOrder::of("SELL", "LMT", qty, lim, 0, ref, "DAY")), 20);
  const std::string s2 = said(f2.messages);
  if (f2.fate == "dead") return {false, c.symbol + ": sell " + kind + " did not survive" + s1 + "; limit at the 20-day low did not survive either" + s2 + ": NOT SOLD"};
  return {true, c.symbol + ": sell " + kind + " did not survive" + s1 + "; limit at the 20-day low instead: " + f2.fate + s2};
}

// A yyyy-mm-dd day (std::chrono::parse is not in every compiler yet).
inline std::chrono::sys_days parseDay(const std::string& day) {
  int y = 1970, m = 1, d = 1;
  std::sscanf(day.c_str(), "%d-%d-%d", &y, &m, &d);
  return std::chrono::sys_days{std::chrono::year{y} / m / d};
}
// IBKR's yyyymmdd-hh:mm:ss (UTC).
inline std::chrono::sys_seconds parseStamp(const std::string& t) {
  int y = 1970, mo = 1, d = 1, h = 0, mi = 0, se = 0;
  std::sscanf(t.c_str(), "%4d%2d%2d-%d:%d:%d", &y, &mo, &d, &h, &mi, &se);
  return std::chrono::sys_days{std::chrono::year{y} / mo / d} + std::chrono::hours(h) + std::chrono::minutes(mi) + std::chrono::seconds(se);
}

inline std::string minusDays(const std::string& day, int n) { return std::format("{:%F}", parseDay(day) - std::chrono::days(n)); }

// --- the book ---------------------------------------------------------------------------------------------------
class Holds {
 public:
  Holds(Broker& ib, std::string market, std::string action, std::filesystem::path statePath, double capital, std::string today)
      : ib_(ib), market_(std::move(market)), action_(std::move(action)), statePath_(std::move(statePath)), capital_(capital), today_(std::move(today)) {
    stopRef_ = "ofm-" + market_ + "S";
    ref_ = "ofm-" + market_ + "H-" + today_;
    if (!statePath_.empty() && std::filesystem::exists(statePath_)) {
      std::ifstream in(statePath_);
      st_ = ojson::parse(in);
    } else {
      st_ = ojson::object();
    }
    for (const char* k : {"positions", "pending", "stopped", "plans"})
      if (!st_.contains(k) || !st_[k].is_object()) st_[k] = ojson::object();
  }

  // Runs the step; returns its last line (the step's summary).
  std::string run(const ojson& book) {
    held_.clear();
    for (const auto& p : ib_.positions())
      if (p.qty > 0) held_[p.share.symbol] = p;
    adopt(action_ == "record");
    if (action_ == "protect") protect();
    if (action_ == "record") record();
    if (action_ == "liquidate") liquidate();
    // a same-day book (its orders held one day): what the book still holds from an earlier day is sold at the open
    if (action_ == "place" && book.is_object() && has(book, "days") && num(book, "days") == 1) liquidate();
    if (action_ == "place") place(book.is_object() ? book : ojson::object());
    else if (action_ == "close") close();
    ib_.sleep(2);
    save();
    std::string s = market_ + " multi-day book (" + action_ + "): " + std::to_string(map("positions").size()) + " held";
    if (!lines_.empty()) {
      s += ": ";
      for (std::size_t i = 0; i < lines_.size(); ++i) s += (i ? "; " : "") + lines_[i];
    }
    return s;
  }

  const std::vector<std::string>& lines() const { return lines_; }
  const ojson& state() const { return st_; }

  void save() const {
    if (statePath_.empty()) return;
    const auto tmp = std::filesystem::path(statePath_.string() + ".tmp");
    {
      std::ofstream out(tmp);
      out << st_.dump();
    }
    std::filesystem::rename(tmp, statePath_);
  }

  // set_stop: the position's stop at `level` with (rebuy) its buy-back coupled to it; kept when both are there.
  std::string setStop(const std::string& sym, const Share& share, double qty, double level, const ojson& rebuyObj, const ojson& trailObj) {
    const Share c = share.valid() ? ib_.exitShare(share) : Share{};
    if (!c.valid()) return sym + ": not found at IBKR, NO STOP";
    const Ticks t = ib_.ticks(c);
    const bool trail = trailObj.is_boolean() && trailObj.get<bool>();
    const double rebuy = rebuyObj.is_null() ? 0 : num(rebuyObj);
    const double lim = roundTo(level, t.at(level), "down");
    const bool hasBack = rebuy != 0;
    const double back = hasBack ? roundTo(lim * (1 + rebuy), t.at(lim * (1 + rebuy)), "up") : 0;
    std::vector<Ord> sells, buys;
    for (const auto& o : stopsOf(sym)) (o.action == "SELL" ? sells : buys).push_back(o);
    if (sells.size() == 1 && std::fabs(sells[0].aux - lim) < 1e-9 && sells[0].qty == qty &&
        ((!hasBack && buys.empty()) || (hasBack && buys.size() == 1 && sameBack(buys[0], back, rebuy, trail))))
      return sym + ": its stop kept" + (hasBack ? ", with its buy-back" : "");
    cancelStops(sym);
    NewOrder stop = NewOrder::of("SELL", "STP", qty, 0, lim, stopRef_ + "-" + today_, "GTC");
    if (hasBack) stop = stop.held();
    const int stopId = ib_.place(c, stop);
    if (!hasBack) {
      const Fate f = ib_.fate(stopId, 20);
      return sym + ": stop placed (good till cancelled): " + f.fate + said(f.messages);
    }
    const double cap = roundTo(back * 1.01, t.at(back * 1.01), "down");
    NewOrder child;
    if (trail) {
      double off = roundTo(back * 0.01, t.at(back), "down");
      if (off == 0) off = t.at(back);
      child.action = "BUY", child.type = "TRAIL LIMIT", child.qty = qty, child.ref = stopRef_ + "B-" + today_, child.tif = "GTC", child.parentId = stopId;
      child.transmit = true, child.trailPercent = std::round(100 * rebuy * 100) / 100.0, child.trailStop = back, child.limitOffset = off;
    } else {
      child = NewOrder::of("BUY", "STP LMT", qty, cap, back, stopRef_ + "B-" + today_, "GTC").child(stopId, true);
    }
    const Fate f = ib_.fate(ib_.place(c, child), 20);
    const Fate f0 = ib_.fate(stopId, 20);
    std::vector<std::string> msgs = f0.messages;
    msgs.insert(msgs.end(), f.messages.begin(), f.messages.end());
    char how[96];
    if (trail) std::snprintf(how, sizeof how, "trailing %.2f%% over the lowest price after the stop", 100 * rebuy);
    else std::snprintf(how, sizeof how, "at its level (with a cap)");
    return sym + ": stop placed with its buy-back " + how + " coupled to it, good till cancelled: " + f0.fate + "/" + f.fate + said(msgs);
  }

 private:
  Broker& ib_;
  std::string market_, action_;
  std::filesystem::path statePath_;
  double capital_;
  std::string today_, stopRef_, ref_;
  ojson st_;
  std::vector<std::string> lines_;
  std::map<std::string, Position> held_;

  ojson& map(const std::string& k) { return st_[k]; }
  static ojson asMap(const ojson& v) { return v.is_object() ? v : ojson::object(); }
  // the value removed from the object (an empty object when it was not there)
  static ojson take(ojson& m, const std::string& k) {
    if (!m.contains(k)) return ojson::object();
    ojson v = m[k];
    m.erase(k);
    return v.is_object() ? v : ojson::object();
  }
  static std::vector<std::string> keys(const ojson& m) {
    std::vector<std::string> r;
    for (auto it = m.begin(); it != m.end(); ++it) r.push_back(it.key());
    return r;
  }

  std::vector<Ord> stopsOf(const std::string& sym) {
    std::vector<Ord> r;
    for (const auto& t : ib_.openOrders())
      if (t.share.symbol == sym && t.ref.rfind(stopRef_, 0) == 0 && !t.dead()) r.push_back(t);
    return r;
  }
  void cancelStops(const std::string& sym) {
    for (const auto& t : stopsOf(sym)) ib_.cancel(t.orderId);
  }
  std::vector<Ord> rebuysOf(const std::string& sym) {
    std::vector<Ord> r;
    for (const auto& t : stopsOf(sym))
      if (t.action == "BUY") r.push_back(t);
    return r;
  }
  static bool sameBack(const Ord& o, double back, double rebuy, bool trail) {
    if (trail) return o.type == "TRAIL LIMIT" && std::fabs(o.trailPercent - std::round(100 * rebuy * 100) / 100.0) < 1e-9;
    return o.type != "TRAIL LIMIT" && std::fabs(o.aux - back) < 1e-9;
  }

  static Share planShare(const ojson& plan) {
    if (!has(plan, "conId")) return {};
    return {int(num(plan, "conId")), "", "SMART", "", ""};
  }

  // bought_back: a share bought again by its buy-back order: a position again, its stop from the price paid.
  std::string boughtBack(const std::string& sym, double qty, double entry, const std::string& why) {
    const ojson plan = take(map("stopped"), sym);
    ojson pos = plan;
    pos.erase("stoppedOn");
    pos["qty"] = qty;
    pos["entry"] = entry;
    pos["since"] = today_;
    pos["closes"] = 0;
    pos.erase("offered");
    pos.erase("exiting");
    pos["stop"] = has(plan, "rebuyStopRel") ? entry * (1 + num(plan, "rebuyStopRel")) : 0.95 * entry;
    map("positions")[sym] = pos;
    return sym + ": bought back " + g(qty) + " (" + why + "); " +
           setStop(sym, planShare(plan), qty, num(pos, "stop"), plan.value("rebuyStop", ojson()), plan.value("rebuyTrail", ojson()));
  }

  // A position from its plan (kept at the placing): the price paid, its days, exit level, stop and buy-back.
  ojson position(long long conId, double q, double entry, const ojson& plan) const {
    ojson pos = ojson::object();
    pos["conId"] = conId;
    pos["qty"] = q;
    pos["entry"] = entry;
    pos["since"] = today_;
    pos["closes"] = 0;
    pos["exitAbove"] = plan.contains("exitAbove") && plan.at("exitAbove").is_null() ? ojson() : ojson(has(plan, "exitAbove") ? num(plan, "exitAbove") : 0.0);
    const long long days = st_.contains("bookDays") && st_.at("bookDays").is_number() ? st_.at("bookDays").get<long long>() : 5;
    pos["days"] = !has(plan, "days") || num(plan, "days") == 0 ? days : (long long)num(plan, "days");
    if (has(plan, "stopPrice")) {
      const double lvl = num(plan, "stopPrice");
      pos["stop"] = lvl < entry ? lvl : 0.95 * entry;
      pos["scale"] = !has(plan, "scale") || num(plan, "scale") == 0 ? 1.0 : num(plan, "scale");
    }
    if (has(plan, "rebuyStop")) {
      pos["rebuyStop"] = plan.at("rebuyStop");
      pos["rebuyStopRel"] = plan.value("rebuyStopRel", ojson());
      pos["rebuyTrail"] = isTrue(plan, "rebuyTrail");
    }
    if (has(plan, "bracketTake") && num(plan, "bracketTake") > 0) pos["bracketTake"] = num(plan, "bracketTake");
    if (has(plan, "bracketStopAt") && num(plan, "bracketStopAt") > 0) pos["bracketStop"] = num(plan, "bracketStopAt");
    return pos;
  }

  // IBKR is the truth: a share this book bought (its plan kept since the placing, or a fill or filled order with the
  // book's reference, any day) that IBKR holds but the book has not recorded becomes a position, at IBKR's average
  // cost. Only the same contract as the plan's, and at most the quantity the book bought.
  void adopt(bool withToday) {
    ojson& plans = map("plans");
    const std::string oldest = minusDays(today_, 14);
    for (const auto& k : keys(plans))
      if (str(asMap(plans[k]), "placed") < oldest) plans.erase(k);
    const std::string mine = "ofm-" + market_ + "H-";
    std::vector<std::string> boughtOrder;
    std::map<std::string, double> bought, paid;
    std::map<std::string, int> conIds;
    std::set<std::string> todays;  // filled under today's reference: the close records them from their fills
    const auto addBought = [&](const std::string& sym) {
      if (!bought.count(sym)) boughtOrder.push_back(sym);
    };
    for (const auto& f : ib_.fills()) {
      if (f.ref.rfind(mine, 0) != 0 || f.side != "BOT") continue;
      if (f.ref == ref_) todays.insert(f.share.symbol);
      addBought(f.share.symbol);
      bought[f.share.symbol] += f.shares;
      paid[f.share.symbol] += f.shares * f.price;
      conIds[f.share.symbol] = f.share.conId;
    }
    for (const auto& o : ib_.completedOrders()) {
      if (o.ref.rfind(mine, 0) != 0 || o.action != "BUY" || o.filled <= 0) continue;
      addBought(o.share.symbol);
      bought[o.share.symbol] = std::max(bought[o.share.symbol], o.filled);
      conIds.emplace(o.share.symbol, o.share.conId);
    }
    std::vector<std::string> cands;
    std::set<std::string> seen;
    for (const auto& list : {keys(map("pending")), keys(plans), boughtOrder})
      for (const auto& s : list)
        if (seen.insert(s).second) cands.push_back(s);
    for (const auto& sym : cands) {
      if (map("positions").contains(sym) || map("stopped").contains(sym) || (!withToday && todays.count(sym))) continue;
      const auto h = held_.find(sym);
      if (h == held_.end() || h->second.qty <= 0) continue;
      const Position& p = h->second;
      ojson plan = asMap(map("pending").value(sym, ojson()));
      if (plan.empty()) plan = asMap(plans.value(sym, ojson()));
      const long long want = has(plan, "conId") ? (long long)num(plan, "conId") : (conIds.count(sym) ? conIds[sym] : 0);
      if (want != 0 && p.share.conId != 0 && want != p.share.conId) continue;  // another share of the same symbol
      if (plan.empty() && !bought.count(sym)) continue;
      const double cap = has(plan, "qty") ? num(plan, "qty") : (bought.count(sym) ? bought[sym] : 0.0);
      const double q = cap > 0 ? std::min(p.qty, cap) : p.qty;
      const double entry = p.avgCost > 0 ? p.avgCost : (paid.count(sym) ? paid[sym] : 0.0) / std::max(1e-9, bought.count(sym) ? bought[sym] : 0.0);
      if (!(entry > 0)) {
        lines_.push_back(sym + ": IBKR holds it, bought by the book, but no price paid known: NOT RECORDED");
        continue;
      }
      ojson pos = position(p.share.conId, q, entry, plan);
      pos["adopted"] = today_;
      map("positions")[sym] = pos;
      plans.erase(sym);
      lines_.push_back(sym + ": recorded: IBKR holds " + g(q) + " the book bought but had not recorded" +
                       (plan.empty() ? " (its plan lost: no stop until the strategy updates it)" : ""));
    }
  }

  // The close's catch-up: the day's buys recorded from IBKR (with today's, see adopt) and every held position's stop
  // placed: good till cancelled, so valid after the close. Nothing is offered at the close.
  void record() {
    for (const auto& sym : keys(map("positions"))) {
      const auto h = held_.find(sym);
      const ojson pos = asMap(map("positions")[sym]);
      if (h == held_.end() || !has(pos, "stop") || num(pos, "stop") == 0) continue;
      const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : h->second.qty, h->second.qty);
      lines_.push_back(setStop(sym, h->second.share, qty, num(pos, "stop"), pos.value("rebuyStop", ojson()), pos.value("rebuyTrail", ojson())));
    }
    st_["pending"] = ojson::object();  // the day's buys not filled ended with the session (day orders)
  }

  // The same-day buy-back (the plan's bracketRebuy): once the day's bracket stop has sold (all of its order), a buy
  // order at that level for the shares it sold (a limit when under the stop's level, else a buy-stop), a day order,
  // with the trade's take-profit as its child. Placed once a day per share.
  void rebuyDay() {
    if (!st_.contains("rebuyDay") || !st_["rebuyDay"].is_object()) st_["rebuyDay"] = ojson::object();
    ojson& done = st_["rebuyDay"];
    const std::string lref = stopRef_ + "L-" + today_;
    std::vector<std::string> order;
    std::map<std::string, double> sold;
    std::map<std::string, Share> soldShare;
    for (const auto& f : ib_.fills()) {
      if (f.ref == lref && f.side == "SLD") {
        if (!sold.count(f.share.symbol)) order.push_back(f.share.symbol);
        sold[f.share.symbol] += f.shares;
        soldShare.emplace(f.share.symbol, f.share);
      }
    }
    for (const auto& sym : order) {
      if (str(done, sym) == today_) continue;
      const ojson plan = asMap(map("plans").value(sym, ojson()));
      if (str(plan, "placed") != today_ || !has(plan, "bracketRebuy") || num(plan, "bracketRebuy") <= 0) continue;
      bool partly = false;
      for (const auto& t : stopsOf(sym))
        if (t.ref == lref && t.remaining > 0) partly = true;
      if (partly) {
        lines_.push_back(sym + ": its stop partly sold (" + g(sold[sym]) + " so far): bought back once it has all sold");
        continue;
      }
      const Share c = ib_.exitShare(soldShare[sym]);
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR, NO BUY-BACK");
        done[sym] = today_;
        continue;
      }
      const Ticks tt = ib_.ticks(c);
      const double q = sold[sym], at = num(plan, "bracketRebuy");
      const bool takes = has(plan, "bracketTake") && num(plan, "bracketTake") > 0;
      // under the stop's level: a buy limit (bought on a further fall); at or over it: a buy-stop (bought on the recovery)
      const bool under = has(plan, "bracketStopAt") && at < num(plan, "bracketStopAt") - 1e-9;
      const double px = roundTo(at, tt.at(at), under ? "down" : "up");
      const int id = ib_.place(c, (under ? NewOrder::of("BUY", "LMT", q, px, 0, stopRef_ + "R-" + today_, "DAY")
                                         : NewOrder::of("BUY", "STP", q, 0, px, stopRef_ + "R-" + today_, "DAY"))
                                      .child(0, !takes));
      std::string how = "its stop sold: a buy-back of " + g(q) + (under ? " by a limit at " : " by a buy-stop at ") + g(px);
      if (takes) {
        const double tk = num(plan, "bracketTake");
        ib_.place(c, NewOrder::of("SELL", "LMT", q, roundTo(tk, tt.at(tk), "up"), 0, stopRef_ + "T-" + today_, "DAY").child(id, true));
        how += " with its take-profit at " + g(roundTo(tk, tt.at(tk), "up"));
      }
      const Fate f = ib_.fate(id, 20);
      done[sym] = today_;
      lines_.push_back(sym + ": " + how + " (the rest in the closing auction): " + f.fate + said(f.messages));
    }
  }

  // The leftovers of the book: every position it holds at IBKR from an earlier day sold now, at the next price, its
  // stops (and any buy-back) cancelled first; today's trades are left to their own bracket and the close.
  void liquidate() {
    for (const auto& sym : keys(map("positions"))) {
      ojson& pos = map("positions")[sym];
      if (!pos.is_object()) pos = ojson::object();
      if (!held_.count(sym) || str(pos, "since") == today_) continue;
      if (str(pos, "exiting") == today_) {
        lines_.push_back(sym + ": already being sold today");
        continue;
      }
      const Position& h = held_[sym];
      const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : h.qty, h.qty);
      cancelStops(sym);
      const auto [ok, msg] = sellOut(ib_, h.share, qty, ref_ + "-exit", false);
      if (ok) pos["exiting"] = today_;
      lines_.push_back(sym + ": held since " + str(pos, "since") + " (an earlier strategy's), sold now: " + msg);
    }
    for (const auto& sym : keys(map("stopped"))) {  // an earlier strategy's buy-backs: cancelled
      for (const auto& t : rebuysOf(sym)) ib_.cancel(t.orderId);
      map("stopped").erase(sym);
      lines_.push_back(sym + ": an earlier strategy's buy-back order cancelled");
    }
  }

  void protect() {
    rebuyDay();
    if (!st_.contains("rebuyExecs") || !st_["rebuyExecs"].is_array()) st_["rebuyExecs"] = ojson::array();
    std::set<std::string> seen;
    for (const auto& x : st_["rebuyExecs"])
      if (x.is_string()) seen.insert(x.get<std::string>());
    std::vector<std::string> order;
    std::map<std::string, std::pair<double, double>> got;
    std::map<std::string, std::vector<std::string>> ids;
    for (const auto& f : ib_.fills()) {
      if (f.ref.rfind(stopRef_ + "B", 0) == 0 && f.side == "BOT" && !seen.count(f.execId)) {
        if (!got.count(f.share.symbol)) order.push_back(f.share.symbol);
        auto& v = got[f.share.symbol];
        v.first += f.shares;
        v.second += f.shares * f.price;
        ids[f.share.symbol].push_back(f.execId);
      }
    }
    for (const auto& sym : order) {
      const double q = got[sym].first, v = got[sym].second;
      bool partly = false;
      for (const auto& t : rebuysOf(sym))
        if (t.filled > 0 && t.remaining > 0) partly = true;
      if (partly) {
        lines_.push_back(sym + ": its buy-back partly filled (" + g(q) + " so far): taken when complete");
        continue;
      }
      if (map("positions").contains(sym) && !map("stopped").contains(sym)) {
        ojson was = take(map("positions"), sym);
        was["stoppedOn"] = today_;
        map("stopped")[sym] = was;
      }
      if (map("stopped").contains(sym)) lines_.push_back(boughtBack(sym, q, v / q, "its buy-back order filled"));
      ojson all = st_["rebuyExecs"];
      for (const auto& e : ids[sym]) all.push_back(e);
      ojson kept = ojson::array();
      for (std::size_t i = all.size() > 500 ? all.size() - 500 : 0; i < all.size(); ++i) kept.push_back(all[i]);
      st_["rebuyExecs"] = kept;
    }
    guard();
    intraday();
  }

  // The 5-minute protection of the positions held over the night under their bracket (days > 1): each keeps its
  // take-profit and its stop working at IBKR, good till cancelled, one cancelling the other. A position whose take-profit
  // or stop is no longer working (cancelled, expired, refused) has what is left cancelled and both placed again at its
  // levels, for the quantity held. Not on its last session after the close's sale.
  void guard() {
    for (const auto& sym : keys(map("positions"))) {
      if (!held_.count(sym)) continue;
      const ojson pos = asMap(map("positions").value(sym, ojson()));
      const double tk = has(pos, "bracketTake") ? num(pos, "bracketTake") : 0, sl = has(pos, "bracketStop") ? num(pos, "bracketStop") : 0;
      const long long days = has(pos, "days") ? (long long)num(pos, "days") : 0;
      if ((tk <= 0 && sl <= 0) || days <= 1 || str(pos, "offered") == today_) continue;
      const Position& p = held_[sym];
      const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : p.qty, p.qty);
      if (qty <= 0) continue;
      bool hasTake = tk <= 0, hasStop = sl <= 0;
      for (const auto& o : stopsOf(sym)) {
        if (o.action != "SELL") continue;
        if (o.type == "LMT") hasTake = true;
        if (o.type == "STP") hasStop = true;
      }
      if (hasTake && hasStop) continue;
      cancelStops(sym);
      const Share c = ib_.exitShare(p.share);
      if (!c.valid()) {
        lines_.push_back(sym + ": its bracket is not working and IBKR does not find the share: NOT PROTECTED");
        continue;
      }
      const Ticks t = ib_.ticks(c);
      const std::string group = stopRef_ + "G-" + sym + "-" + today_;
      std::string what;
      if (tk > 0) {
        ib_.place(c, NewOrder::of("SELL", "LMT", qty, roundTo(tk, t.at(tk), "up"), 0, stopRef_ + "T-" + str(pos, "since"), "GTC").oca(group));
        what += "a take-profit at " + g(roundTo(tk, t.at(tk), "up"));
      }
      if (sl > 0) {
        ib_.place(c, NewOrder::of("SELL", "STP", qty, 0, roundTo(sl, t.at(sl), "down"), stopRef_ + "L-" + str(pos, "since"), "GTC").oca(group));
        what += std::string(what.empty() ? "" : " and ") + "a stop at " + g(roundTo(sl, t.at(sl), "down"));
      }
      lines_.push_back(sym + ": its bracket was not working: placed again (" + what + ", one cancels the other, " + g(qty) + ")");
    }
  }

  // The 5-minute checks (protect runs every 5 minutes through the session): each of today's bought positions under the
  // rule the scan learnt (the orders file's "intraday", kept at the placing), on the share's last finished 5-minute bar,
  // the rule the backtest replays (include/scan/intraday.hpp): sold at once when `cut` sigma under the buy (its bracket
  // cancelled first); the take-profit lowered to `takeCap` sigma over the buy; the stop raised to the buy from `be` sigma
  // over it, or trailed `trail` sigma under the bar's close from `trailAt` sigma. The bracket's legs changed in place
  // (their ids kept: still one-cancels-other); a stop only rises, a take-profit only falls.
  void intraday() {
    const ojson rule = st_.contains("intraday") && st_["intraday"].is_object() ? st_["intraday"] : ojson::object();
    if (rule.value("day", "") != today_) return;
    const auto val = [&](const char* k, double d) { return rule.contains(k) && rule[k].is_number() ? rule[k].get<double>() : d; };
    const double cut = val("cut", 0), cap = val("takeCap", 0), be = val("be", 0), trailAt = val("trailAt", 0), trail = val("trail", 1);
    if (cut <= 0 && cap <= 0 && be <= 0 && trailAt <= 0) return;
    std::vector<std::string> order;
    std::map<std::string, std::array<double, 3>> got;  // bought, cost, sold
    std::map<std::string, Share> shares;
    for (const auto& f : ib_.fills()) {
      if (f.ref.empty()) continue;
      const std::string& sym = f.share.symbol;
      if (!got.count(sym)) order.push_back(sym), got[sym] = {0, 0, 0};
      auto& v = got[sym];
      if (f.ref == ref_ && f.side == "BOT") v[0] += f.shares, v[1] += f.shares * f.price, shares[sym] = f.share;
      else if (f.ref.rfind("ofm-" + market_, 0) == 0 && f.side == "SLD") v[2] += f.shares;
    }
    for (const auto& sym : order) {
      const auto& v = got[sym];
      const double qty = v[0] - v[2];
      const ojson plan = asMap(map("plans").value(sym, ojson()));
      const double sigma = has(plan, "sigma") ? num(plan, "sigma") : 0;
      if (v[0] <= 0 || qty <= 1e-9 || !(sigma > 0)) continue;
      const double entry = v[1] / v[0];
      const auto bars = ib_.todayBars5(shares[sym]);
      if (bars.empty()) continue;
      const double c = bars.back()[3], z = (c / entry - 1) / sigma;
      std::optional<Ord> take, stop;
      for (const auto& o : stopsOf(sym)) {
        if (o.action != "SELL") continue;
        if (o.ref == stopRef_ + "T-" + today_) take = o;
        if (o.ref == stopRef_ + "L-" + today_) stop = o;
      }
      const Share cx = ib_.exitShare(shares[sym]);
      const Share& where = cx.valid() ? cx : shares[sym];
      const Ticks tk = ib_.ticks(where);
      if (cut > 0 && z <= -cut) {
        cancelStops(sym);
        ib_.place(where, NewOrder::of("SELL", "MKT", qty, 0, 0, stopRef_ + "X-" + today_, "DAY"));
        lines_.push_back(sym + ": " + g(z) + " sigma under the buy at the 5-minute check: sold (" + std::to_string((long long)qty) + ", its bracket cancelled)");
        continue;
      }
      if (cap > 0 && take) {
        const double lv = roundTo(entry * (1 + cap * sigma), tk.at(entry * (1 + cap * sigma)), "up");
        if (lv < take->limit - 1e-9 && ib_.modify(*take, lv, 0)) lines_.push_back(sym + ": take-profit lowered " + g(take->limit) + " -> " + g(lv) + " (+" + g(cap) + " sigma)");
      }
      double want = 0;
      if (trailAt > 0 && z >= trailAt) want = c * (1 - trail * sigma);
      else if (be > 0 && z >= be) want = entry;
      if (want > 0 && stop) {
        const double lv = roundTo(want, tk.at(want), "down");
        if (lv > stop->aux + 1e-9 && ib_.modify(*stop, 0, lv)) lines_.push_back(sym + ": stop raised " + g(stop->aux) + " -> " + g(lv) + " (" + g(z) + " sigma over the buy)");
      }
    }
  }

  void place(const ojson& book) {
    // the 5-minute rule the scan learnt for this book (ofm_scan, include/scan/intraday.hpp): protect applies it today
    if (book.contains("intraday") && book["intraday"].is_object()) {
      ojson rule = book["intraday"];
      rule["day"] = today_;
      st_["intraday"] = rule;
    }
    protect();
    for (const auto& sym : keys(map("stopped"))) {
      if (held_.count(sym) && !map("positions").contains(sym)) {
        const Position& h = held_[sym];
        const double entry = h.avgCost != 0 ? h.avgCost : (has(asMap(map("stopped")[sym]), "entry") ? num(asMap(map("stopped")[sym]), "entry") : 0.0);
        lines_.push_back(boughtBack(sym, h.qty, entry, "held again"));
      }
    }
    for (const auto& sym : keys(map("positions"))) {
      if (held_.count(sym)) continue;
      const ojson pos = take(map("positions"), sym);
      bool working = false;
      for (const auto& t : rebuysOf(sym))
        if (!t.dead()) working = true;
      if (has(pos, "rebuyStop") && num(pos, "rebuyStop") != 0 && working) {
        ojson was = pos;
        was["stoppedOn"] = today_;
        map("stopped")[sym] = was;
        lines_.push_back(sym + ": sold by its stop; its buy-back order works");
      } else {
        lines_.push_back(sym + ": sold (no longer held)");
      }
    }
    const ojson before = asMap(st_.value("pending", ojson()));
    st_["pending"] = ojson::object();
    std::set<std::string> working;
    for (const auto& t : ib_.openOrders())
      if (t.ref == ref_ && t.action == "BUY" && !t.dead()) working.insert(t.share.symbol);
    std::map<std::string, ojson> upd;
    if (book.contains("updates") && book.at("updates").is_array()) {
      for (const auto& x : book.at("updates")) {
        const ojson u = asMap(x);
        const std::string tk = str(u, "ticker");
        if (tk.empty()) continue;
        upd[ibSymbol(tk.substr(tk.rfind(':') == std::string::npos ? 0 : tk.rfind(':') + 1), market_)] = u;
      }
    }
    for (const auto& sym : keys(map("stopped"))) {  // a stopped share's buy-back works while the strategy still wants it
      const auto u = upd.find(sym);
      if (u == upd.end() || isFalse(u->second, "keep")) {
        for (const auto& t : rebuysOf(sym)) ib_.cancel(t.orderId);
        map("stopped").erase(sym);
        lines_.push_back(sym + ": the strategy no longer wants it: its buy-back order cancelled");
      } else if (has(u->second, "rebuyStopRel")) {
        if (!map("stopped")[sym].is_object()) map("stopped")[sym] = ojson::object();
        map("stopped")[sym]["rebuyStopRel"] = num(u->second, "rebuyStopRel");
      }
    }
    for (const auto& sym : keys(map("positions"))) {
      ojson& pos = map("positions")[sym];
      if (!pos.is_object()) pos = ojson::object();
      const auto u = upd.find(sym);
      if (u == upd.end() || !held_.count(sym)) continue;
      const Position& h = held_[sym];
      if (isFalse(u->second, "keep")) {
        if (str(pos, "exiting") == today_) {
          lines_.push_back(sym + ": already sold at the open today");
          continue;
        }
        const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : h.qty, h.qty);
        cancelStops(sym);
        const auto [ok, msg] = sellOut(ib_, h.share, qty, ref_ + "-exit", false);
        if (ok) pos["exiting"] = today_;
        lines_.push_back(sym + ": the model no longer holds it (" + fmtPct(100 * (has(u->second, "expected") ? num(u->second, "expected") : 0)) +
                         "% expected), sold at the open: " + msg);
      } else if (has(u->second, "stopPrice") && has(pos, "scale") && num(pos, "scale") != 0) {
        pos["stop"] = num(u->second, "stopPrice") * num(pos, "scale");
        if (has(u->second, "rebuyStop")) pos["rebuyStop"] = num(u->second, "rebuyStop");
        if (has(u->second, "rebuyStopRel")) pos["rebuyStopRel"] = num(u->second, "rebuyStopRel");
        if (has(u->second, "rebuyTrail")) pos["rebuyTrail"] = isTrue(u->second, "rebuyTrail");
        const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : h.qty, h.qty);
        lines_.push_back(setStop(sym, h.share, qty, num(pos, "stop"), pos.value("rebuyStop", ojson()), pos.value("rebuyTrail", ojson())));
      } else if (has(u->second, "exitAbove") &&
                 std::fabs(num(u->second, "exitAbove") - (has(pos, "exitAbove") ? num(pos, "exitAbove") : 0)) > 1e-9) {
        char b[96];
        std::snprintf(b, sizeof b, "%+.2f%% -> %+.2f%%", 100 * (has(pos, "exitAbove") ? num(pos, "exitAbove") : 0), 100 * num(u->second, "exitAbove"));
        lines_.push_back(sym + ": kept; its exit level " + b + " above the price paid");
        pos["exitAbove"] = num(u->second, "exitAbove");
      }
    }
    // The book's slots not held: its own positions only (positions with no plan of their own: an earlier book's).
    long long own = 0;
    for (const auto& p : map("positions"))
      if (p.is_object() && p.contains("days")) ++own;
    const long long slots = book.contains("slots") && book.at("slots").is_number() ? book.at("slots").get<long long>() : 10;
    long long free = std::max(0LL, slots - own);
    const long long nPos = (long long)map("positions").size();
    if (own < nPos)
      lines_.push_back(std::to_string(nPos - own) + " positions of an earlier book held (sold by their own rule); " + std::to_string(free) + " of the book's " +
                       std::to_string(slots) + " slots free");
    if (book.contains("days") && book.at("days").is_number()) st_["bookDays"] = book.at("days").get<long long>();
    const ojson orders = book.contains("orders") && book.at("orders").is_array() ? book.at("orders") : ojson::array();
    for (const auto& x : orders) {
      const ojson o = asMap(x);
      const std::string ticker = has(o, "ticker") ? str(o, "ticker") : "null";
      const auto colon = ticker.rfind(':');
      const std::string sym = ibSymbol(colon == std::string::npos ? ticker : ticker.substr(colon + 1), market_);
      if (free <= 0) {
        lines_.push_back(sym + ": every slot of the book held, not bought");
        continue;
      }
      if (working.count(sym)) {
        if (before.contains(sym)) map("pending")[sym] = before.at(sym);
        --free;
        lines_.push_back(sym + ": its buy of today is already working at IBKR, kept");
        continue;
      }
      if (held_.count(sym) || map("positions").contains(sym)) {
        lines_.push_back(sym + (held_.count(sym) ? ": held at IBKR (bought), not bought again" : ": in the book's positions, not bought again"));
        continue;
      }
      if (map("stopped").contains(sym)) {
        lines_.push_back(sym + ": its buy-back order works since its stop, not bought at the open");
        continue;
      }
      const Share c0 = shareOf(ticker, market_);
      const Share c = c0.valid() ? ib_.qualify(c0) : Share{};
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR");
        continue;
      }
      const double px = has(o, "limit") && num(o, "limit") != 0 ? num(o, "limit") : num(o, "close");
      double qty = 0;
      if (px > 0) {
        ojson withPx = o;
        withPx["limit"] = px;
        qty = sharesFor(o, capitalOf(o, capital_), perShare(withPx, market_));
      }
      if (qty < 1) {
        lines_.push_back(sym + ": the amount buys no share");
        continue;
      }
      NewOrder order;
      std::string how;
      double scale = 1.0;
      const bool openEntry = str(o, "entry") == "open" && has(o, "limit") && has(o, "close");
      if (openEntry || (!isTrue(o, "open") && has(o, "limit") && num(o, "limit") != 0)) {
        const double ibkrClose = ib_.referenceClose(c);
        bool haveR = true;
        double r = 1.0;
        if (!std::isnan(ibkrClose)) r = ibkrClose / num(o, "close");
        else if (market_ == "UK") haveR = false;
        double sc = NAN;
        if (haveR && r > 0)
          for (double s : {1.0, 0.01, 100.0})
            if (std::fabs(std::log(r / s)) < 0.05) {
              sc = s;
              break;
            }
        const Share c2 = ib_.exitShare(c);
        if (std::isnan(sc) || !c2.valid()) {
          lines_.push_back(sym + ": no IBKR price to check the price scale against; skipped");
          continue;
        }
        scale = sc;
        // the buy goes to c (SMART when that is where IBKR found it): its price on that venue's ticks, else the exit's
        const Ticks t = !c.exchange.empty() && c.exchange != c2.exchange ? ib_.ticks(c) : ib_.ticks(c2);
        const double lim = roundTo(num(o, "limit") * scale, t.at(num(o, "limit") * scale), "down");
        if (openEntry && isTrue(o, "entryDay")) {  // entryDay: the auction, then the whole session, at most its limit
          order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "DAY");
          how = "in the opening auction, then all day, at most its limit (a day order)";
        } else if (openEntry) {  // the auction only, at most its limit
          order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "GTD").until(auctionEndUtc(market_, ticker));
          how = "in the opening auction, at most its limit";
          if (order.goodTill <= utcStamp(clock()())) {
            order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "DAY");  // placed by hand after the auction
            how = "at most its limit (a day order: the opening auction is over)";
          }
        } else {
          order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "DAY");
          how = "at its limit";
        }
      } else {
        order = NewOrder::of("BUY", "MKT", qty, 0, 0, ref_, "DAY");
        how = "in the opening auction";
      }
      // The intraday bracket (bracketTake, bracketStop: the engine's levels, fixed from the decision's close): the buy
      // as the parent (not transmitted yet), then a take-profit limit and a stop, day orders, children of it; the last
      // transmits all three. One filling cancels the other; the close cancels what is left before the MOC sale.
      const bool bracket = has(o, "bracketTake") || has(o, "bracketStop");
      // held over several sessions (days > 1): the take-profit and the stop good till cancelled, working until one of
      // them sells or the close of its last session sells it (the 5-minute checks keep both working, protect)
      const long long holdDays = !has(o, "days") || num(o, "days") == 0 ? 5LL : (long long)num(o, "days");
      const std::string childTif = holdDays > 1 ? "GTC" : "DAY";
      double rebuyAt = NAN, takeAt = NAN, stopAt = NAN;
      int id;
      if (bracket) {
        const Share cx = ib_.exitShare(c);
        const Ticks tt = ib_.ticks(cx.valid() ? cx : c);
        id = ib_.place(c, order.child(0, false));
        const bool hasStop = has(o, "bracketStop") && num(o, "bracketStop") > 0;
        if (has(o, "bracketTake") && num(o, "bracketTake") > 0) {
          const double tk = num(o, "bracketTake") * scale;
          takeAt = tk;
          ib_.place(c, NewOrder::of("SELL", "LMT", qty, roundTo(tk, tt.at(tk), "up"), 0, stopRef_ + "T-" + today_, childTif).child(id, !hasStop));
          how += "; a take-profit at " + g(roundTo(tk, tt.at(tk), "up"));
        }
        if (hasStop) {
          const double sl = num(o, "bracketStop") * scale;
          stopAt = sl;
          if (has(o, "bracketRebuy") && num(o, "bracketRebuy") > 0) rebuyAt = num(o, "bracketRebuy") * scale;
          ib_.place(c, NewOrder::of("SELL", "STP", qty, 0, roundTo(sl, tt.at(sl), "down"), stopRef_ + "L-" + today_, childTif).child(id, true));
          how += "; a stop-loss at " + g(roundTo(sl, tt.at(sl), "down"));
        }
        how += holdDays > 1 ? " (a bracket: one cancels the other, good till cancelled; held at most " + std::to_string(holdDays) + " sessions, then sold in the closing auction)"
                            : " (a bracket: one cancels the other; the rest sold in the closing auction)";
      } else {
        id = ib_.place(c, order);
      }
      Fate f = ib_.fate(id, 20);
      if (f.fate == "dead" && order.tif == "GTD") {
        bool tifRefused = false;
        for (const auto& m : f.messages) {
          std::string lo = m;
          std::transform(lo.begin(), lo.end(), lo.begin(), ::tolower);
          if (m.find("GTD") != std::string::npos || lo.find("time in force") != std::string::npos || m.find("TIF") != std::string::npos) tifRefused = true;
        }
        if (tifRefused) {
          f = ib_.fate(ib_.place(c, NewOrder::of("BUY", "LMT", qty, order.limit, 0, ref_, "DAY")), 20);
          how += " (a day order: IBKR refused the good-till time)";
        }
      }
      ojson plan = ojson::object();
      plan["conId"] = (long long)c.conId;
      if (bracket) {  // the bracket's levels (IBKR's scale): the position keeps them (protect)
        plan["bracketTake"] = std::isnan(takeAt) ? ojson() : ojson(takeAt);
        plan["bracketStopAt"] = std::isnan(stopAt) ? ojson() : ojson(stopAt);
      }
      if (!std::isnan(rebuyAt)) {
        plan["bracketRebuy"] = rebuyAt;
        how += "; bought back at " + g(rebuyAt) + " if the stop sells and the price comes back";
      }
      plan["qty"] = qty;
      plan["exit"] = has(o, "exit") ? o.at("exit") : ojson("up");
      plan["exitAbove"] = has(o, "exitAbove") ? ojson(num(o, "exitAbove")) : ojson();
      plan["days"] = !has(o, "days") || num(o, "days") == 0 ? 5LL : (long long)num(o, "days");
      if (has(o, "stopPrice") && str(o, "entry") == "open") {
        plan["stopPrice"] = num(o, "stopPrice") * scale;
        plan["scale"] = scale;
      }
      if (has(o, "rebuyStop")) {
        plan["rebuyStop"] = num(o, "rebuyStop");
        plan["rebuyStopRel"] = has(o, "rebuyStopRel") ? ojson(num(o, "rebuyStopRel")) : ojson();
        plan["rebuyTrail"] = isTrue(o, "rebuyTrail");
      }
      map("pending")[sym] = plan;
      if (has(o, "sigma") && num(o, "sigma") > 0) plan["sigma"] = num(o, "sigma");
      ojson kept = plan;
      kept["placed"] = today_;
      map("plans")[sym] = kept;
      --free;
      lines_.push_back(sym + ": buy " + std::to_string((long long)qty) + " " + how + ": " + f.fate + said(f.messages));
    }
  }

  void close() {
    protect();
    // the same-day buy-backs not triggered: cancelled before the closing auction (their take-profits go with them)
    for (const auto& t : ib_.openOrders())
      if (t.ref == stopRef_ + "R-" + today_ && t.action == "BUY" && !t.dead()) {
        ib_.cancel(t.orderId);
        lines_.push_back(t.share.symbol + ": its buy-back not triggered: cancelled");
      }
    std::vector<std::string> order;
    std::map<std::string, std::pair<double, double>> got;
    std::map<std::string, Share> gotShare;
    for (const auto& f : ib_.fills()) {
      if (f.ref == ref_ && f.side == "BOT") {
        if (!got.count(f.share.symbol)) order.push_back(f.share.symbol);
        got[f.share.symbol].first += f.shares;
        got[f.share.symbol].second += f.shares * f.price;
        gotShare.emplace(f.share.symbol, f.share);
      }
    }
    for (const auto& t : ib_.openOrders())
      if (t.ref == ref_ && t.action == "BUY" && !t.dead()) ib_.cancel(t.orderId);
    const ojson pend = asMap(st_.value("pending", ojson()));
    for (const auto& sym : order) {
      const double q = got[sym].first, v = got[sym].second;
      if (str(asMap(map("positions").value(sym, ojson())), "since") == today_) continue;  // recorded by an earlier run today
      ojson plan = asMap(pend.value(sym, ojson()));
      if (plan.empty()) plan = asMap(map("plans").value(sym, ojson()));
      map("positions")[sym] = position(gotShare[sym].conId, q, v / q, plan);
      map("plans").erase(sym);
      lines_.push_back(sym + ": bought " + g(q));
    }
    st_["pending"] = ojson::object();
    for (const auto& sym : keys(map("positions"))) {
      if (!held_.count(sym)) continue;
      ojson& pos = map("positions")[sym];
      if (!pos.is_object()) pos = ojson::object();
      const Position& p = held_[sym];
      const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : p.qty, p.qty);
      if (str(pos, "offered") == today_) {
        lines_.push_back(sym + ": already offered at this close");
        continue;
      }
      if (str(pos, "exiting") == today_) {
        lines_.push_back(sym + ": being sold since the open (the daily update): not offered at the close");
        continue;
      }
      const long long closes = (has(pos, "closes") ? (long long)num(pos, "closes") : 0) + 1;
      pos["closes"] = closes;
      pos["offered"] = today_;
      const Share c = ib_.exitShare(p.share);
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR, NOT OFFERED");
        continue;
      }
      const Ticks ticks = ib_.ticks(c);
      const long long last = !has(pos, "days") || num(pos, "days") == 0 ? 5 : (long long)num(pos, "days");
      if (has(pos, "stop") && num(pos, "stop") != 0 && closes < last)
        lines_.push_back(setStop(sym, p.share, qty, num(pos, "stop"), pos.value("rebuyStop", ojson()), pos.value("rebuyTrail", ojson())));
      if (closes >= last) {
        cancelStops(sym);
        const auto [ok, msg] = sellOut(ib_, c, qty, ref_ + "-close", true);
        (void)ok;
        lines_.push_back(sym + ": its last day (" + std::to_string(last) + "): " + msg);
        continue;
      }
      if (pos.contains("exitAbove") && pos.at("exitAbove").is_null()) {
        lines_.push_back(sym + ": held (" + std::to_string(closes) + " of at most " + std::to_string(last) + " closes; sold when the strategy drops it)");
        continue;
      }
      const double entry = num(pos, "entry");
      const double tick = ticks.at(entry);
      const double level = entry * (1 + (has(pos, "exitAbove") ? num(pos, "exitAbove") : 0));
      const double lim = std::max(roundTo(entry + tick, tick, "up"), roundTo(level, ticks.at(level), "up"));
      std::string how = "in the closing auction only at or above its exit level (LOC, close " + std::to_string(closes) + " of " + std::to_string(last) + ")";
      const Fate f = ib_.fate(ib_.place(c, NewOrder::of("SELL", "LOC", qty, lim, 0, ref_ + "-close", "DAY")), 20);
      std::vector<std::string> msgs = f.messages;
      std::string fate = f.fate;
      bool noLoc = false;
      for (const auto& m : msgs)
        if (m.rfind("387", 0) == 0 || m.find("Error 387") != std::string::npos) noLoc = true;
      if (fate == "dead" && noLoc) {
        const Fate f2 = ib_.fate(ib_.place(c, NewOrder::of("SELL", "LMT", qty, lim, 0, ref_ + "-close", "DAY")), 20);
        how += " refused (IBKR " + msgs[0].substr(0, msgs[0].find(':')) + ": no LOC here); a limit at its exit level for the rest of the day instead";
        fate = f2.fate;
        msgs = f2.messages;
      }
      lines_.push_back(sym + ": sell " + g(qty) + " " + how + ": " + fate + said(msgs));
    }
  }
};

}  // namespace bridge
