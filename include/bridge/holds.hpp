// The multi-day book: its own orders (orderRef ofm-<MARKET>H-<date>) and its positions kept in the
// hold-state file (the bridge's history folder).
//   place    the positions no longer held are dropped (sold); the daily update sells what the model no longer holds;
//            each order for a share not held is placed (a limit buy for the bar it goes in, or all day: entryDay),
//            with its bracket (a take-profit and a stop, one cancelling the other) as its children
//   protect  every 5 minutes: a held position's bracket kept working (guard), today's buys under the learnt rule
//   close    today's fills become positions; today's unfilled buys are cancelled; each position is sold at market
//            before the close on its last day (before that, with an exit level, offered at or above it for the rest
//            of the day)
//   record   the close's catch-up when its window was missed: the day's buys recorded
//   liquidate  every position from an earlier day sold now (before the open: in its opening auction); a position being
//            sold today takes none of the book's slots or money
// The bracket's orders carry the orderRef ofm-<MARKET>S-... (T: the take-profit, L: the stop).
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
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/broker.hpp"
#include "bridge/calendar.hpp"
#include "bridge/fills.hpp"
#include "scan/near.hpp"
#include "scan/opening.hpp"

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

// The rescan buys until this long before the session's close (a buy at the very end has no session left for its
// bracket).
constexpr int kLateCutoffMinutes = 30;
// The shares each 5-minute check discovers beyond the day's plans (the market's universe in turn: the US's 618 every
// hour or so), their bars asked side by side with the plans'.
constexpr std::size_t kDiscoverPerCheck = 40;
// A stop for a trade that came without one (an orders file from before every trade had one, or a position bought so):
// the book's own median learnt stop under the close; a book with none, the UK backtest's median (6.5%, 8 Dec 2026)
constexpr double kStopPct = 0.065;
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

// The engine's ticker of an IBKR share (shareOf's reverse): EXCHANGE:SYMBOL by its primary exchange, the bare symbol
// in the UK and the US; empty when its exchange is not one traded.
inline std::string tickerOf(const Share& s, const std::string& market) {
  if (market == "UK") return s.symbol;
  if (market == "US") {
    std::string t = s.symbol;
    std::replace(t.begin(), t.end(), ' ', '.');
    return t;
  }
  for (const std::string& ex : {s.primaryExchange, s.exchange})
    for (const auto& [code, v] : exchangeVenue())
      if (!ex.empty() && v.exchange == ex && v.currency == s.currency) return code + ":" + s.symbol;
  return "";
}

// The share of an order's ticker (EXCHANGE:SYMBOL, or the market's venue); invalid for an exchange not traded.
inline Share shareOf(const std::string& ticker, const std::string& market) {
  const auto k = ticker.find(':');
  if (ticker.starts_with("CFD:")) {  // an index CFD, by its symbol alone (IBKR knows its currency)
    Share s{0, ticker.substr(k + 1), "SMART", "", ""};
    s.secType = "CFD";
    return s;
  }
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

// Until when a buy placed now works: the bar it goes in (the model's: what does not fill there is not bought), and `delay`
// minutes more (its market data that far behind: a paper account fills from it). A share whose exchange opens later than its
// market's placing (Singapore, with Sydney's): until that bar of its own.
inline std::string entryEndUtc(const std::string& market, const std::string& ticker, int delay = 0) {
  const auto now = clock()();
  const auto k = ticker.find(':');
  const auto* x = calendar::listOf(calendar::exchangeOf(market, ticker));
  const int e = k == std::string::npos ? opening::entryOf(market) : opening::entryMinute(ticker.substr(0, k));
  return utcStamp((x ? std::max(now, localToday(x->zone, e / 60, e % 60)) : now) + std::chrono::minutes(opening::kEntryBar + delay));
}

inline std::string said(const std::vector<std::string>& msgs) {
  if (msgs.empty()) return "";
  std::string s = msgs[0].starts_with("risk limits") ? " [" : " [IBKR: ";
  for (std::size_t i = 0; i < msgs.size(); ++i) s += (i ? " | " : "") + msgs[i];
  return s + "]";
}

// The named shares' whole positions closed at the next price, in any market: each contract's working orders cancelled and
// gone, then what is left of it sold (one sold short bought back) by a day market order on its primary exchange (an
// exchange that is shut holds it for its next open). For positions no book manages (1 Dec: APAC and US shares from before
// the same-day books, held with borrowed AUD and SGD). A symbol held on two exchanges is closed by its contract id alone.
inline std::vector<std::string> flatten(Broker& ib, const std::vector<std::string>& names, const std::string& today) {
  std::vector<std::string> out;
  const auto all = ib.positions();
  for (const auto& name : names) {
    std::vector<Position> its;
    for (const auto& p : all)
      if (p.qty != 0 && (p.share.symbol == name || std::to_string(p.share.conId) == name)) its.push_back(p);
    if (its.size() != 1) {
      std::string ids;
      for (const auto& p : its) ids += (ids.empty() ? "" : ", ") + std::to_string(p.share.conId) + " (" + p.share.currency + ")";
      out.push_back(name + (its.empty() ? ": not held" : ": held under more than one contract, " + ids + ": NOT SOLD, name the one to close by its id"));
      continue;
    }
    const Position& p = its[0];
    std::vector<Ord> working;
    for (const auto& o : ib.openOrders())
      if (o.share.conId == p.share.conId && !o.dead()) working.push_back(o);
    const auto left = freed(ib, working, p.share.conId);
    if (!left) {
      out.push_back(name + ": its working orders not cancelled in 10 seconds, one can still fill: NOT SOLD, ask again");
      continue;
    }
    if (*left == 0) {
      out.push_back(name + ": closed by its own order as that was being cancelled");
      continue;
    }
    const Share c = ib.exitShare(p.share);
    const std::string side = *left > 0 ? "SELL" : "BUY";
    const Fate f = settled(ib, ib.place(c.valid() ? c : p.share, NewOrder::of(side, "MKT", std::fabs(*left), 0, 0, "ofm-FLAT-" + today, "DAY")), 10);
    out.push_back(name + (side == "SELL" ? ": sell " : ": buy back ") + g(std::fabs(*left)) + " at the next price: " + f.fate + said(f.messages));
  }
  return out;
}

// sell_out: at market (atClose: the close step's sale, some minutes before the close); a limit at the 20-day low when
// that does not survive. No closing-auction order: none ever sold here. Sent to the share's exchange, every one was
// refused (IBKR 387: Xetra 11 and 14 Dec, LSE 11 and 15-16 Dec, NYSE 15 Dec), the shares then sold at market; through
// IBKR's smart routing (#425) they were taken but never filled (LSE: DOCS 17 Dec, DOCS and BYIT 18 Dec), the shares
// held over the night with no stop.
// `waiting`: taken by IBKR but not filled in 10 seconds: not sold until it fills (Holds::saleOver).
struct Sale {
  bool ok = false;
  std::string said;
  bool waiting = false;
};
inline Sale sellOut(Broker& ib, const Share& share, double qty, const std::string& ref, bool atClose) {
  const Share c = ib.exitShare(share);
  if (!c.valid()) return {false, share.symbol + ": not found at IBKR, NOT SOLD"};
  const std::string kind = atClose ? "at market before the close" : "at market";
  const Fate f = settled(ib, ib.place(c, NewOrder::of("SELL", "MKT", qty, 0, 0, ref, "DAY")), 10);
  const std::string s1 = said(f.messages);
  if (f.fate != "dead") return {true, c.symbol + ": sell " + g(qty) + " " + kind + ": " + f.fate + s1, f.fate == "live"};
  const double lim = ib.floorPrice(c);
  if (std::isnan(lim)) return {false, c.symbol + ": sell " + kind + " did not survive" + s1 + "; no price for a limit: NOT SOLD"};
  const Fate f2 = settled(ib, ib.place(c, NewOrder::of("SELL", "LMT", qty, lim, 0, ref, "DAY")), 10);
  const std::string s2 = said(f2.messages);
  if (f2.fate == "dead") return {false, c.symbol + ": sell " + kind + " did not survive" + s1 + "; limit at the 20-day low did not survive either" + s2 + ": NOT SOLD"};
  return {true, c.symbol + ": sell " + kind + " did not survive" + s1 + "; limit at the 20-day low instead: " + f2.fate + s2, f2.fate == "live"};
}

// IBKR's yyyymmdd-hh:mm:ss (UTC).
inline std::chrono::sys_seconds parseStamp(const std::string& t) {
  int y = 1970, mo = 1, d = 1, h = 0, mi = 0, se = 0;
  std::sscanf(t.c_str(), "%4d%2d%2d-%d:%d:%d", &y, &mo, &d, &h, &mi, &se);
  return std::chrono::sys_days{std::chrono::year{y} / mo / d} + std::chrono::hours(h) + std::chrono::minutes(mi) + std::chrono::seconds(se);
}

inline std::string minusDays(const std::string& day, int n) { return std::format("{:%F}", parseDay(day) - std::chrono::days(n)); }

// The least a check moves a take-profit to: the price paid and the round trip's costs (a fraction of it) on top. Learnt from
// the price now, a falling share's would come under what it cost and sell it at a sure loss (28 Dec: MANH, paid 233.49, sold
// by its own take-profit at 231.73): the way out of a loss is its stop, or its last close.
inline double paysOver(double paid, double cost) { return paid * (1 + std::max(0.0, cost)); }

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
    for (const char* k : {"positions", "pending", "plans"})
      if (!st_.contains(k) || !st_[k].is_object()) st_[k] = ojson::object();
  }

  // Runs the step; returns its last line (the step's summary).
  std::string run(const ojson& book) {
    readHeld();
    adopt(action_ == "record");
    if (action_ == "protect" && book.is_object()) takeMoney(book), refreshTables(book), rankedFrom(book);
    if (action_ == "protect") protect();
    if (action_ == "record") record(), guard(true);
    if (action_ == "near") nearClose(book);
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
  // A sale refused or still waiting, or a position that could not be given its stop: the step is not done.
  bool failed() const { return failed_; }

  // The engine's 5-minute rescan (the bridge runs ofm_strategy --rescan): each candidate's bars so far today, in the
  // engine's prices, by its ticker in; its orders file out (null: no answer).
  // the rescan: each share's 5-minute bars so far, and the shares held (each with the sessions it may still be held,
  // today's included)
  using Rescan = std::function<ojson(const std::map<std::string, std::vector<std::array<double, 4>>>&, const std::map<std::string, long long>&)>;
  void setRescan(Rescan r) { rescan_ = std::move(r); }
  // The market's shares the rescan can judge, each with its last close in the engine's prices (rescan::universe): the
  // shares the checks discover beyond the day's plans.
  using Universe = std::function<std::map<std::string, double>()>;
  void setUniverse(Universe u) { universe_ = std::move(u); }
  // A lead market's move each of its sessions (lead::moves, from its daily bars): the placing sets a book with a lead
  // ("lead": its market, beta, the close it was set after, the move it used) from the open the lead's sessions since
  // imply, as the engine learnt it (strat::leadRefs)
  using LeadMoves = std::function<std::map<std::string, double>(const std::string&)>;
  void setLead(LeadMoves f) { leadMoves_ = std::move(f); }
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


 private:
  Broker& ib_;
  std::string market_, action_;
  std::filesystem::path statePath_;
  double capital_;
  std::string today_, stopRef_, ref_;
  ojson st_;
  std::vector<std::string> lines_;
  std::map<std::string, Position> held_;  // IBKR's positions, the other books' shares left out
  bool failed_ = false;
  std::set<std::string> soldNow_;  // sales sent in this run
  int dataDelay_ = -1;
  Rescan rescan_;
  Universe universe_;
  LeadMoves leadMoves_;
  std::vector<std::string> ranked_;  // the newest scan's candidates by their rank (discovered first)

  // The contract the book has for the symbol: its position's, else its buy's of today, else its plan's (0: none).
  long long contractOf(const std::string& sym) {
    for (const char* k : {"positions", "pending", "plans"})
      if (const ojson x = asMap(map(k).value(sym, ojson())); has(x, "conId") && num(x, "conId") != 0) return (long long)num(x, "conId");
    return 0;
  }
  // The shares IBKR holds, by symbol. Two companies can share one (a listing in New York and one in Sydney): of a symbol
  // the book knows, its own contract alone.
  void readHeld() {
    held_.clear();
    for (const auto& p : ib_.positions()) {
      const long long own = contractOf(p.share.symbol);
      if (p.qty > 0 && p.share.secType != "CFD" && (own == 0 || p.share.conId == 0 || own == p.share.conId)) held_[p.share.symbol] = p;
    }
  }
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

  // The share's own orders working at IBKR (its contract's, when the book knows it) that `mine` picks.
  std::vector<Ord> workingOf(const std::string& sym, const std::function<bool(const Ord&)>& mine) {
    const long long own = contractOf(sym);
    std::vector<Ord> r;
    for (const auto& t : ib_.openOrders())
      if (t.share.symbol == sym && (own == 0 || t.share.conId == 0 || t.share.conId == own) && !t.dead() && mine(t)) r.push_back(t);
    return r;
  }
  bool isSale(const Ord& t) const { return t.ref == ref_ + "-exit" || t.ref == ref_ + "-close" || t.ref == stopRef_ + "X-" + today_; }
  std::vector<Ord> stopsOf(const std::string& sym) {
    return workingOf(sym, [&](const Ord& t) { return t.ref.rfind(stopRef_, 0) == 0 && !isSale(t); });
  }
  // A position sold: its take-profit, stop and any earlier sale cancelled and gone first, then what is left of it. One of
  // them can fill as it is being cancelled; sold again, the account would be short.
  Sale sell(const std::string& sym, const Share& share, double qty, const std::string& ref, bool atClose) {
    const auto left = freed(ib_, workingOf(sym, [&](const Ord& t) { return t.action == "SELL" && (t.ref.rfind(stopRef_, 0) == 0 || isSale(t)); }), share.conId);
    Sale r;
    if (!left) r = {false, sym + ": its stop and take-profit not cancelled in 10 seconds, one can still sell it: NOT SOLD"};
    else if (*left <= 0) return {true, sym + ": sold by its own stop or take-profit as they were being cancelled"};
    else r = sellOut(ib_, share, std::min(qty, *left), ref, atClose);
    if (r.ok) soldNow_.insert(sym);
    failed_ = failed_ || !r.ok || (r.waiting && atClose);
    return r;
  }
  // A position sent to be sold today: whether that is over without selling it all (IBKR cancelled the sale, or the session
  // ended). Its marks are taken off then: the book's again, its stop placed again (guard).
  bool saleOver(const std::string& sym, ojson& pos) {
    if (soldNow_.count(sym)) return false;
    const auto sales = workingOf(sym, [&](const Ord& t) { return isSale(t) && t.status != "Filled"; });
    if (heldNow(ib_, held_[sym].share.conId) <= 0) return false;
    if (!sales.empty()) {
      if (sales[0].type == "MKT") lines_.push_back(sym + ": NOT SOLD yet, its sale at market still waiting at IBKR"), failed_ = true;
      return false;
    }
    if (str(pos, "exiting") == today_ || str(pos, "selling") == today_) lines_.push_back(sym + ": NOT SOLD, its sale ended without a fill: the book's again"), failed_ = true;
    pos.erase("exiting"), pos.erase("offered"), pos.erase("selling");
    return true;
  }
  // A position from its plan (kept at the placing): the price paid, its days, exit level and bracket.
  ojson position(long long conId, double q, double entry, const ojson& plan) const {
    ojson pos = ojson::object();
    pos["conId"] = conId;
    pos["qty"] = q;
    pos["entry"] = entry;
    pos["since"] = today_;
    pos["closes"] = has(plan, "closes") ? (long long)num(plan, "closes") : 0LL;
    if (has(plan, "near")) pos["near"] = plan.at("near");  // a near-close buy (nearClose)
    pos["exitAbove"] = plan.contains("exitAbove") && plan.at("exitAbove").is_null() ? ojson() : ojson(has(plan, "exitAbove") ? num(plan, "exitAbove") : 0.0);
    const long long days = st_.contains("bookDays") && st_.at("bookDays").is_number() ? st_.at("bookDays").get<long long>() : 5;
    pos["days"] = !has(plan, "days") || num(plan, "days") == 0 ? days : (long long)num(plan, "days");
    if (has(plan, "bracketTake") && num(plan, "bracketTake") > 0) pos["bracketTake"] = num(plan, "bracketTake");
    if (has(plan, "bracketStopAt") && num(plan, "bracketStopAt") > 0) pos["bracketStop"] = num(plan, "bracketStopAt");
    if (has(plan, "scale") && num(plan, "scale") != 0) pos["scale"] = num(plan, "scale");
    if (has(plan, "ticker")) pos["ticker"] = plan.at("ticker");  // the engine's name for it (the rescan's)
    carryOpening(plan, pos);  // its opening (openingStops)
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
      if (map("positions").contains(sym) || (!withToday && todays.count(sym))) continue;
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
      const double entry = paid.count(sym) && bought[sym] > 0 ? paid[sym] / bought[sym] : p.avgCost;  // IBKR's average has the commission in it
      if (!(entry > 0)) {
        lines_.push_back(sym + ": IBKR holds it, bought by the book, but no price paid known: NOT RECORDED");
        continue;
      }
      ojson pos = position(p.share.conId, q, entry, plan);
      pos["adopted"] = today_;
      map("positions")[sym] = pos;
      plans.erase(sym);
      lines_.push_back(sym + ": recorded: IBKR holds " + g(q) + " the book bought but had not recorded" +
                       (plan.empty() ? " (its plan lost: no bracket)" : ""));
    }
  }

  // The close's catch-up: the day's buys recorded from IBKR (with today's, see adopt). Nothing is offered at the close.
  void record() {
    st_["pending"] = ojson::object();  // the day's buys not filled ended with the session (day orders)
  }

  // The leftovers of the book: every position it holds at IBKR from an earlier day sold now, at the next price, its
  // bracket cancelled first; today's trades are left to their own bracket and the close.
  void liquidate() {
    for (const auto& sym : keys(map("positions"))) {
      ojson& pos = map("positions")[sym];
      if (!pos.is_object()) pos = ojson::object();
      if (!held_.count(sym) || str(pos, "since") == today_ || (action_ == "place" && has(pos, "near"))) continue;
      if (str(pos, "exiting") == today_) {
        lines_.push_back(sym + ": already being sold today");
        continue;
      }
      if (!tradesToday(str(pos, "ticker"))) {
        lines_.push_back(sym + ": its exchange does not trade through today's close: sold on its next session");
        continue;
      }
      const Position& h = held_[sym];
      const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : h.qty, h.qty);
      const Sale sale = sell(sym, h.share, qty, ref_ + "-exit", false);
      if (sale.ok) pos["exiting"] = today_;
      lines_.push_back(sym + ": held since " + str(pos, "since") + " (an earlier strategy's), sold now: " + sale.said);
    }
  }

  void protect() {
    rescanStep();
    stopToday();
    followNear();
    guard();
    openingStops();
    recordLevels();
  }

  // The day's record for the desk's 5-minute charts, in the bridge's state (svr-net/eod; the bars' history is
  // svr-net/eod-intraday's): each watched or held share's bars today as the checks read them, and its working buy
  // limit (once held, the price paid), take-profit and stop at every check where one changed (the market's time, IBKR's
  // prices). Today's bars only; the levels of the last 3 sessions.
  static std::string hhmm(int minute) {
    char b[8];
    std::snprintf(b, sizeof b, "%02d:%02d", minute / 60 % 24, minute % 60);
    return b;
  }
  int minuteOfDay() const {
    using namespace std::chrono;
    const auto local = locate_zone(marketOpen().at(market_).zone)->to_local(clock()());
    return int(duration_cast<minutes>(local - floor<days>(local)).count());
  }
  static double sig6(double x) { return std::isfinite(x) && x != 0 ? std::stod(g(x)) : x; }
  void recordBars(const Share& share, const std::string& sym, const std::vector<std::array<double, 4>>& b) {
    ojson& rec = st_["intraday"];
    if (!rec.is_object() || str(asMap(rec), "day") != today_) rec = {{"day", today_}, {"bars", ojson::object()}, {"levels", rec.is_object() && rec.contains("levels") ? rec["levels"] : ojson::object()}};
    ojson rows = ojson::array();
    for (std::size_t q = 0; q < b.size(); ++q) rows.push_back({hhmm(minuteNow(q + 1)), sig6(b[q][0]), sig6(b[q][1]), sig6(b[q][2]), sig6(b[q][3])});
    rec["bars"][sym] = rows;
    if (const double pc = ib_.lastClose(share); std::isfinite(pc)) rec["close"][sym] = pc;
  }
  void recordLevels() {
    if (!st_.contains("intraday") || !st_["intraday"].is_object() || !st_["intraday"].contains("bars")) return;
    ojson& rec = st_["intraday"];
    std::map<std::string, std::array<double, 3>> now;
    for (const auto& [sym, b] : rec["bars"].items()) now[sym] = {NAN, NAN, NAN};
    for (const auto& [sym, p] : held_)
      if (now.count(sym) && p.avgCost > 0) now[sym][0] = p.avgCost;
    if (now.empty()) return;
    for (const auto& t : ib_.openOrders()) {
      const auto it = now.find(t.share.symbol);
      if (it == now.end() || t.dead()) continue;
      if (t.action == "BUY" && t.type == "LMT" && t.ref == ref_) it->second[0] = t.limit;
      if (t.action != "SELL" || t.ref.rfind(stopRef_, 0) != 0) continue;
      if (t.type == "LMT") it->second[1] = t.limit;
      if (t.type == "STP") it->second[2] = t.aux;
    }
    ojson& lv = rec["levels"];
    if (!lv.is_object()) lv = ojson::object();
    for (const auto& [sym, x] : now) {
      ojson& rows = lv[today_][sym];
      if (!rows.is_array()) rows = ojson::array();
      const auto val = [](double v) { return std::isfinite(v) ? ojson(sig6(v)) : ojson(); };
      ojson row{hhmm(minuteOfDay()), val(x[0]), val(x[1]), val(x[2])};
      if (!rows.empty()) {  // only a change: in a level, or in a chance
        ojson was = rows.back(), is = row;
        was.erase(0), is.erase(0);
        if (was == is) continue;
      }
      if (rows.empty() && row[1].is_null() && row[2].is_null() && row[3].is_null()) continue;
      rows.push_back(row);
    }
    while (lv.size() > 3) lv.erase(lv.begin().key());
  }

  // A plan's opening (learnt by the scan from the share's bars): kept with it, and with the position it becomes. No
  // buy limits or brackets learnt through the session: their tables, learnt and chosen on the same 60 sessions, lost
  // money in the replay (the year's UK: the rescan +5.9% a year with them, +20.9% on the engine's own levels); an
  // older book's are dropped.
  static void carryOpening(const ojson& from, ojson& to) {
    if (from.contains("openUntil") && from.at("openUntil").is_string() && has(from, "openDrop") && num(from, "openDrop") >= 0)
      to["openUntil"] = from.at("openUntil"), to["openDrop"] = num(from, "openDrop");
    to.erase("dips"), to.erase("brackets");
    if (has(from, "cost") && num(from, "cost") >= 0) to["cost"] = num(from, "cost");  // its round trip's costs (a fraction): the net profit's bar
  }
  // The learnt openings of the book's plans and positions refreshed from the newest scan's orders, by the engine's name
  // of each share: a scan during the session reaches the checks at once, not at the next placing. Only the openings: no
  // limit, quantity or bracket changes here.
  void refreshTables(const ojson& book) {
    std::map<std::string, const ojson*> by, funded;
    for (const char* k : {"orders", "watch", "unfunded"})
      if (book.contains(k) && book.at(k).is_array())
        for (const auto& o : book.at(k))
          if (o.is_object() && o.contains("ticker") && o.at("ticker").is_string()) {
            by[o.at("ticker").get<std::string>()] = &o;
            // only the book's funded lists are bought: its kept-apart (unfunded) orders carry the scan's judging amount,
            // not this market's money (onSplit moves them into the orders, sized on the split, once the split funds it)
            if (std::string(k) != "unfunded") funded[o.at("ticker").get<std::string>()] = &o;
          }
    std::size_t n = 0;
    std::vector<std::string> dropped;
    for (const char* where : {"plans", "positions"})
      for (auto& [sym, x] : map(where).items()) {
        if (!x.is_object() || !x.contains("ticker") || !x.at("ticker").is_string()) continue;
        const auto it = by.find(x.at("ticker").get<std::string>());
        // a share of today's plans that the newest scan no longer lists (not bought): no longer bought today, its
        // tables being an older scan's; listed again by a later scan: bought again
        if (std::string(where) == "plans" && !held_.count(sym) && str(x, "placed") == today_ && !by.empty() && !isTrue(x, "discovered")) {
          if (it == by.end() && str(x, "dropped") != today_) x["dropped"] = today_, dropped.push_back(x.at("ticker").get<std::string>());
          if (it != by.end() && x.contains("dropped")) x.erase("dropped");
        }
        if (it == by.end()) continue;
        const ojson before = x;
        carryOpening(*it->second, x);
        n += x != before;
      }
    if (n) lines_.push_back("learnt openings refreshed from the newest scan for " + std::to_string(n) + " share" + (n == 1 ? "" : "s"));
    if (!dropped.empty()) {
      std::string list;
      for (const auto& t : dropped) list += (list.empty() ? "" : ", ") + t;
      lines_.push_back(std::to_string(dropped.size()) + " share" + (dropped.size() == 1 ? "" : "s") + " the newest scan no longer lists, no longer bought today: " + list);
    }
    // a share of the book with no plan yet (its market had no money at the placing): watched from now, so the checks
    // buy it as soon as the market's money and the rescan allow
    std::size_t added = 0;
    if (st_.contains("money") && st_["money"].is_number() && st_["money"].get<double>() > 0)
      for (const auto& [tk, o] : funded) added += addWatchPlan(*o);
    if (added) lines_.push_back(std::to_string(added) + " more share" + (added == 1 ? "" : "s") + " watched through the session (the market's money now allows buys)");
  }
  // The market's money taken from the newest split at every check (the book sized on it, as the placing is): a scan
  // during the session moves the money between the markets at once; never more than the account's own (no margin).
  void takeMoney(const ojson& book) {
    if (!book.contains("budget") || !book.at("budget").is_object() || !book.at("budget").contains("total") || !book.at("budget").at("total").is_number()) return;
    const double now = std::max(0.0, book.at("budget").at("total").get<double>());
    const double was = st_.contains("money") && st_["money"].is_number() ? st_["money"].get<double>() : NAN;
    // a move to or from nothing is always taken: a tiny leftover (a split's weight under the floor, times the whole) is
    // within the tolerance of 0 and kept the market's money above 0 (US, 18 Dec)
    if (std::isfinite(was) && (now > 0) == (was > 0) && std::fabs(now - was) <= 0.005 * std::max(1.0, was)) return;
    st_["money"] = now;
    if (book.contains("slots") && book.at("slots").is_number() && book.at("slots").get<long long>() > 0) st_["slots"] = book.at("slots").get<long long>();
    lines_.push_back("the market's money from the newest split: " + g(now) + (std::isfinite(was) ? " (was " + g(was) + ")" : ""));
  }
  // A watched plan for a share of the book not planned yet (as the placing watches one): its contract, its price scale
  // against IBKR's last close, its learnt limit, bracket and opening; the 5-minute rescan buys it.
  bool addWatchPlan(const ojson& o) {
    const std::string ticker = str(o, "ticker");
    const auto colon = ticker.rfind(':');
    const std::string sym = ibSymbol(colon == std::string::npos ? ticker : ticker.substr(colon + 1), market_);
    if (ticker.empty() || map("plans").contains(sym) || map("positions").contains(sym) || held_.count(sym) || !(num(o, "close") > 0)) return false;
    const Share c0 = shareOf(ticker, market_);
    const Share c = c0.valid() ? ib_.qualify(c0) : Share{};
    if (!c.valid()) return false;
    const double scale = ibkrScale(ib_.referenceClose(c), num(o, "close"));
    if (std::isnan(scale)) return false;
    ojson withPx = o;
    withPx["limit"] = has(o, "limit") && num(o, "limit") > 0 ? num(o, "limit") : num(o, "close");
    const double qty = sharesFor(o, capitalOf(o, capital_), perShare(withPx, market_));
    if (qty < 1) return false;
    ojson plan = {{"conId", (long long)c.conId}, {"ticker", ticker}, {"limit", num(withPx, "limit") * scale}, {"qty", qty}, {"bracket", true},
                  {"bracketTake", has(o, "bracketTake") && num(o, "bracketTake") > 0 ? ojson(num(o, "bracketTake") * scale) : ojson()},
                  {"bracketStopAt", has(o, "bracketStop") && num(o, "bracketStop") > 0 ? ojson(num(o, "bracketStop") * scale) : ojson()},
                  {"scale", scale}, {"exit", "up"}, {"exitAbove", ojson()}, {"days", has(o, "days") && num(o, "days") > 0 ? (long long)num(o, "days") : 1LL},
                  {"expected", has(o, "expected") ? num(o, "expected") : 0.0}, {"watch", true}, {"placed", today_}};
    if (has(o, "sigma") && num(o, "sigma") > 0) plan["sigma"] = num(o, "sigma");
    carryOpening(o, plan);
    map("plans")[sym] = plan;
    return true;
  }
  // IBKR's price over the engine's (1, or a hundredth or a hundred: pence and pounds), from the same close of each;
  // NaN: neither within 5%.
  static double ibkrScale(double ibkr, double engine) {
    const double r = std::isfinite(ibkr) && engine > 0 ? ibkr / engine : NAN;
    for (double sc : {1.0, 0.01, 100.0})
      if (r > 0 && std::fabs(std::log(r / sc)) < 0.05) return sc;
    return NAN;
  }
  void rankedFrom(const ojson& book) {
    ranked_.clear();
    if (book.contains("candidates") && book.at("candidates").is_array())
      for (const auto& c : book.at("candidates"))
        if (c.is_object() && c.contains("ticker") && c.at("ticker").is_string()) ranked_.push_back(c.at("ticker").get<std::string>());
  }
  // The next shares to discover this check: the market's universe in turn (the newest scan's candidates first, by their
  // rank, then the rest), at most kDiscoverPerCheck, none the book holds, plans or watches today, nor another book's; the
  // turn kept in the state (discover: day, next) so a session goes round the whole market, with the day's count (tried, and
  // searched: those IBKR gave a price for), which the live check reads (schedule.hpp searchFault).
  std::vector<std::pair<std::string, double>> discoverNext(const std::set<std::string>& known) {
    const auto uni = universe_ ? universe_() : std::map<std::string, double>{};
    std::vector<std::string> order;
    std::set<std::string> seen;
    for (const auto& tk : ranked_)
      if (uni.count(tk) && seen.insert(tk).second) order.push_back(tk);
    for (const auto& [tk, c] : uni)
      if (seen.insert(tk).second) order.push_back(tk);
    ojson& d = st_["discover"];
    if (!d.is_object() || str(asMap(d), "day") != today_) d = {{"day", today_}, {"next", 0}};
    std::size_t next = has(d, "next") ? std::size_t(num(d, "next")) : 0;
    std::vector<std::pair<std::string, double>> out;
    std::size_t k = 0;
    for (; k < order.size() && out.size() < kDiscoverPerCheck; ++k) {
      const std::string& tk = order[(next + k) % order.size()];
      const auto colon = tk.rfind(':');
      const std::string sym = ibSymbol(colon == std::string::npos ? tk : tk.substr(colon + 1), market_);
      if (known.count(tk) || map("plans").contains(sym) || map("positions").contains(sym) || held_.count(sym)) continue;
      out.emplace_back(tk, uni.at(tk));
    }
    if (!order.empty()) d["next"] = (next + k) % order.size();
    d["whole"] = !order.empty() && out.empty();  // every share of the market judged already: none left to search
    return out;
  }
  // The market's minute (its time of day) of the session's n-th 5-minute bar's start.
  int minuteNow(std::size_t n) const {
    const auto& mo = marketOpen().at(market_);
    return mo.hour * 60 + mo.minute + 5 * int(n > 0 ? n - 1 : 0);
  }
  // Its opening's noise not over yet (the market's time now before its openUntil, today).
  // A share of the book trades today (bridge/calendar.hpp): one listed on another exchange than its market's, closed
  // today or closing before the market does, is left alone (not bought, not adjusted, not sold, its session not counted).
  bool tradesToday(const std::string& ticker) const { return calendar::shareOpen(market_, ticker, today_); }
  bool inOpening(const ojson& pos) const {
    if (!pos.is_object() || !pos.contains("openUntil") || !pos.at("openUntil").is_string() || !has(pos, "openDrop")) return false;
    const std::string u = pos.at("openUntil").get<std::string>();
    if (u.size() < 5) return false;
    const auto& mo = marketOpen().at(market_);
    return clock()() < localToday(mo.zone, std::stoi(u.substr(0, 2)), std::stoi(u.substr(3, 2)));
  }
  // Each held share's stop through its opening: until its opening's noise is over (its openUntil), the stop rests that
  // much further down (its bracket's stop less the deepest its opening has gone under the last close, openDrop); then
  // back at its bracket's level. A stop resting at its level from the opening print sold into the widest spreads at the
  // most extreme prices of the day (the UK's year replayed: 122 of 161 stop-outs in the first 30 minutes, the close back
  // over the sale on 55% of those days). The 5-minute rescan decides through the opening as after it; moving a resting
  // order costs nothing.
  void openingStops() {
    for (const auto& [sym, held] : held_) {  // a position, or a share bought today (its plan, a position from the session's record)
      const bool recorded = map("positions").contains(sym);
      const ojson pos = asMap((recorded ? map("positions") : map("plans")).value(sym, ojson()));
      const double level = has(pos, "bracketStop") && num(pos, "bracketStop") > 0 ? num(pos, "bracketStop") : has(pos, "bracketStopAt") ? num(pos, "bracketStopAt") : 0;
      if (!(pos.contains("openUntil") || has(pos, "near")) || !(level > 0)) continue;
      const bool early = inOpening(pos);
      const double want = early ? level * (1 - num(pos, "openDrop")) : level;
      const Share cx = ib_.exitShare(held.share);
      const Ticks t = ib_.ticks(cx.valid() ? cx : held.share);
      const double lv = roundTo(want, t.at(want), "down");
      for (const auto& o : stopsOf(sym)) {
        if (o.action != "SELL" || o.type != "STP" || std::fabs(o.aux - lv) < 1e-9) continue;
        if (!ib_.modify(o, 0, lv)) {
          lines_.push_back(sym + ": its stop " + g(o.aux) + " -> " + g(lv) + " NOT moved: IBKR's order not changeable from this connection");
          continue;
        }
        lines_.push_back(sym + (early ? ": its stop kept down through its opening (until " + pos.at("openUntil").get<std::string>() + "): " : has(pos, "near") ? ": its stop at its learnt level: " : ": its opening over: its stop back at its level: ") +
                         g(o.aux) + " -> " + g(lv));
      }
    }
  }

  // The near-close buy (scan/near.hpp): the market's shares ranked by the evening's models on their prices now, the best
  // that the money buys bought at market under its learnt stop, and sold at the week's last close at the latest. One a day,
  // for its part of the market's money (evening.slots), less in a wild share (near::partOf); none on the week's last session, nor on prices for less than half
  // the shares, nor with less than half that part left (its costs weigh too much on less). The test and each share must
  // also pay what IBKR charged the market's last order over what they counted (29 Dec: EUR 4 where they counted 1.25).
  void nearClose(const ojson& book) {
    const auto say = [&](const std::string& s) { lines_.push_back("near the close: " + s); };
    const auto [session, sessions] = calendar::weekSession(market_, today_);
    if (session >= sessions) return say("the week's last session: nothing bought");
    takeMoney(book);
    const near::Book evening = near::Book::from(book.at("near"));
    if (!evening.open()) return say(evening.test.at("under").at("fund").get<std::string>() + " over its 200-day average: nothing bought");
    const double unit = market_ == "UK" ? 100.0 : 1.0, part = (has(st_, "money") ? num(st_, "money") : 0) / evening.slots, money = std::min(part, moneyLeft());
    if (!(money > part / 2)) return say("no money of the market's left: nothing bought");
    const double charge = lastCharge(market_), dearer = 2 * std::max(0.0, charge - evening.test.value("commission", 0.0));  // a round trip, over what the test counted
    if (!(evening.test.value("after", 0.0) > dearer / evening.test.value("order", part))) return say("its test makes nothing after costs, IBKR charging " + g(charge) + " an order: nothing bought");
    std::vector<const near::Listed*> listed;
    std::vector<Share> shares;
    for (const auto& l : evening.shares) {
      const Share s = shareOf(l.ticker, market_);
      if (!s.valid() || held_.count(s.symbol) || map("positions").contains(s.symbol) || !tradesToday(l.ticker)) continue;
      listed.push_back(&l), shares.push_back(s);
    }
    const auto quotes = ib_.quotes(shares);
    std::vector<near::Offer> offers;
    std::vector<double> scale;
    std::size_t priced = 0;
    for (std::size_t k = 0; k < shares.size(); ++k) {
      const auto at = [&](const char* f) { const auto i = quotes[k].find(f); return i == quotes[k].end() ? NAN : i->second; };
      const double sc = ibkrScale(at("close"), listed[k]->past.close1);  // none: another share's price, or a split since
      scale.push_back(sc), priced += at("last") / sc > 0;
      offers.push_back({&listed[k]->past, {int(parseDay(today_).time_since_epoch().count()), at("open") / sc, at("high") / sc, at("low") / sc, at("last") / sc, 0}, listed[k]->cost});
    }
    if (2 * priced < shares.size() || !priced) return say("prices for " + std::to_string(priced) + " of " + std::to_string(shares.size()) + " shares: nothing bought");
    const long long days = sessions - session + 1;
    struct Buy {
      near::Pick p;
      double px, qty;
    };
    std::vector<Buy> buys;
    for (near::Pick p : near::rank(evening.models, offers, evening.market5)) {
      const double px = offers[p.offer].now.close * scale[p.offer], qty = sharesFor({{"ticker", listed[p.offer]->ticker}}, money * near::partOf(p.vol), px / unit);
      if (qty >= 1 && (p.gain -= dearer / (qty * px / unit)) > 0) buys.push_back({p, px, qty});
    }
    std::stable_sort(buys.begin(), buys.end(), [](const Buy& a, const Buy& b) { return a.p.gain > b.p.gain; });
    for (const auto& [p, px, qty] : buys) {
      const std::string& ticker = listed[p.offer]->ticker;
      const Share c = ib_.qualify(shares[p.offer]);
      if (!c.valid()) continue;
      const auto& l = evening.limits;
      const double stopAt = l.stopAt(px, px, p.vol), takeAt = l.takeAt(px, p.vol);
      map("plans")[c.symbol] = {{"conId", (long long)c.conId}, {"ticker", ticker}, {"scale", scale[p.offer]}, {"qty", qty}, {"bracketStopAt", stopAt}, {"bracketTake", takeAt}, {"exitAbove", ojson()},
                                {"days", days}, {"closes", 1}, {"cost", listed[p.offer]->cost}, {"expected", p.gain}, {"placed", today_},
                                {"near", {{"vol", p.vol}, {"stop", l.stop}, {"take", l.take}, {"trail", l.trail}, {"top", 0.0}, {"high", 0.0}, {"day", today_}}}};
      std::string how = "at market";
      const Fate f = ib_.fate(placeBuy(c, NewOrder::of("BUY", "MKT", qty, 0, 0, ref_, "DAY"), qty, true, takeAt, stopAt, days, how), 20);
      say(ticker + ", the best of " + std::to_string(priced) + " shares: buy " + g(qty) + " " + how + ": " + f.fate + said(f.messages));
      if (f.fate != "dead") {
        ib_.sleep(20);
        readHeld(), adopt(true);  // recorded at once when it filled; else at the next check IBKR holds it
        return;
      }
      map("plans").erase(c.symbol);
      if (!f.messages.empty() && f.messages[0].starts_with("risk limits")) return;  // the account's, not the share's
    }
    say("none of " + std::to_string(priced) + " shares expected to pay its costs: nothing bought");
  }
  // A near-close buy's stop where its learnt limits have it: under the price paid or, trailing, under the highest price of
  // its finished sessions (openingStops moves the order there).
  void followNear() {
    for (auto& [sym, pos] : map("positions").items()) {
      if (!held_.count(sym) || !has(pos, "near")) continue;
      ojson& n = pos["near"];
      if (str(n, "day") != today_) n["top"] = std::max(num(n, "top"), num(n, "high")), n["high"] = 0.0, n["day"] = today_;
      for (const auto& b : ib_.todayBars(held_[sym].share, 5, today_)) n["high"] = std::max(num(n, "high"), b[1]);
      pos["bracketStop"] = near::Limits{num(n, "stop"), num(n, "take"), isTrue(n, "trail")}.stopAt(num(pos, "entry"), num(n, "top"), num(n, "vol"));
    }
  }

  // The 5-minute rescan: the evening's model run again (ofm_strategy --rescan) on the session so far, its candidates
  // the book's shares: its positions, today's orders and watchlist not bought. Its answer is the book now: a position it
  // still holds gets its newly learnt bracket, one it no longer holds is sold, and a share it holds that is not bought
  // yet is bought at its new limit with its bracket while a slot is free (until kLateCutoffMinutes before the close).
  // Only shares with bars today are asked about, and nothing changes when the rescan does not answer.
  // The market's money left for a new buy (no margin): its budget (the scan's share of the account, never more than
  // the account's own) less what its own book holds (its positions, today's buys once filled; none being sold today:
  // the sale pays for the day's buys) and its buys working ask. No budget known: no limit here (the account's are: risk.hpp). Another market's
  // position takes none of it (21 Dec: every position at IBKR counted, the UK's DOCS left Europe and INDEX no money).
  double moneyLeft() {
    if (!st_.contains("money") || !st_["money"].is_number()) return INFINITY;
    const double unit = market_ == "UK" ? 100.0 : 1.0;
    double used = 0;
    for (const auto& [sym, p] : held_) {
      const ojson pos = asMap(map("positions").value(sym, map("pending").value(sym, ojson())));
      if (pos.empty() || (has(pos, "conId") && num(pos, "conId") != p.share.conId)) continue;  // not this book's
      if (str(pos, "exiting") == today_) continue;
      const double px = has(pos, "entry") && num(pos, "entry") > 0 ? num(pos, "entry") : has(pos, "limit") && num(pos, "limit") > 0 ? num(pos, "limit") : p.avgCost;
      used += p.qty * px / unit;  // a position at its entry, today's buy at its limit (as while it worked)
    }
    for (const auto& t : ib_.openOrders())
      if (t.action == "BUY" && !t.dead() && t.ref.rfind("ofm-" + market_ + "H", 0) == 0) used += std::max(0.0, t.qty - t.filled) * t.limit / unit;
    return st_["money"].get<double>() - used;
  }

  void rescanStep() {
    if (!rescan_) return;
    const auto now = clock()();
    const auto& mo = marketOpen().at(market_);
    const auto open = localToday(mo.zone, mo.hour, mo.minute);
    if (now < open + std::chrono::minutes(6)) return;  // the session's first bar not finished
    struct Cand {
      std::string sym;
      Share share;
      double scale;
      bool held;
      std::string where;  // the record that says it is being sold: "positions" (held from an earlier day) or "plans"
    };
    const auto scaleOf = [](const ojson& m) { return has(m, "scale") && num(m, "scale") != 0 ? num(m, "scale") : 1.0; };
    std::map<std::string, Cand> cands;  // by the engine's ticker
    for (const auto& sym : keys(map("positions"))) {  // held from an earlier day
      ojson& pos = map("positions")[sym];
      if (!held_.count(sym) || str(asMap(pos), "exiting") == today_ || has(pos, "near")) continue;  // a near-close buy: its own limits
      if (!has(pos, "ticker")) {  // recorded before positions kept it: the engine's name from IBKR's contract
        const std::string tk = tickerOf(ib_.qualify(held_[sym].share), market_);
        if (tk.empty()) continue;
        pos["ticker"] = tk;
      }
      cands[str(pos, "ticker")] = {sym, held_[sym].share, scaleOf(pos), true, "positions"};
    }
    for (const auto& sym : keys(map("plans"))) {  // today's orders and watchlist: bought (held) or not
      const ojson p = asMap(map("plans")[sym]);
      if (str(p, "placed") != today_ || !has(p, "ticker") || cands.count(str(p, "ticker")) || str(p, "exiting") == today_) continue;
      if (!held_.count(sym) && str(p, "dropped") == today_) continue;  // the newest scan no longer lists it
      if (held_.count(sym)) {
        cands[str(p, "ticker")] = {sym, held_[sym].share, scaleOf(p), true, "plans"};
        continue;
      }
      const Share c0 = shareOf(str(p, "ticker"), market_);
      const Share c = c0.valid() ? ib_.qualify(c0) : Share{};
      if (c.valid()) cands[str(p, "ticker")] = {sym, c, scaleOf(p), false, "plans"};
    }
    std::erase_if(cands, [&](const auto& kv) { return !tradesToday(kv.first); });
    // the shares discovered beyond the day's plans (the market's universe in turn): bought by the rescan as any other
    // when it learns a buy from the price now; none late in the session or without the market's money
    const bool late = now >= open + std::chrono::minutes(sessionMinutes(market_) - kLateCutoffMinutes);
    std::vector<std::pair<std::string, double>> found;  // ticker, its last close in the engine's prices
    if (!late && st_.contains("money") && st_["money"].is_number() && st_["money"].get<double>() > 0) {
      std::set<std::string> known;
      for (const auto& [tk, cd] : cands) known.insert(tk);
      found = discoverNext(known);
      std::erase_if(found, [&](const auto& f) { return !tradesToday(f.first); });
    }
    std::map<std::string, std::vector<std::array<double, 4>>> bars;  // the engine's prices (IBKR's over the scale)
    // the bars asked for side by side, in the order that matters: the shares held, today's orders, the watched ones
    // by their rank, then the shares discovered (each its contract first)
    std::vector<std::string> ask;
    for (const auto& [tk, cd] : cands) ask.push_back(tk);
    const auto rankOf = [&](const std::string& tk) {
      const Cand& cd = cands.at(tk);
      if (cd.held) return -2.0;
      const ojson p = asMap(map("plans").value(cd.sym, ojson()));
      return isTrue(p, "watch") ? (has(p, "rank") ? num(p, "rank") : 1e9) : -1.0;
    };
    std::stable_sort(ask.begin(), ask.end(), [&](const std::string& a, const std::string& b) { return rankOf(a) < rankOf(b); });
    const std::size_t nCore = ask.size();
    std::vector<Share> shares(nCore + found.size());
    std::vector<std::vector<std::array<double, 4>>> got(shares.size());
    std::vector<double> before(shares.size(), NAN);  // the session before's close at IBKR (a discovered share's scale)
    for (std::size_t k = 0; k < nCore; ++k) shares[k] = cands.at(ask[k]).share;
    ib_.each(shares.size(), [&](std::size_t k) {
      if (k >= nCore) {
        const Share c0 = shareOf(found[k - nCore].first, market_);
        if (!c0.valid() || !(shares[k] = ib_.qualify(c0)).valid()) return;
      }
      got[k] = ib_.todayBars(shares[k], 5, today_);
      if (k >= nCore) before[k] = ib_.lastClose(shares[k]);
    });
    std::size_t discovered = 0;
    for (std::size_t k = 0; k < shares.size(); ++k) {
      if (got[k].empty()) continue;
      std::string tk;
      if (k < nCore) {
        tk = ask[k];
        recordBars(shares[k], cands.at(tk).sym, got[k]);
      } else {
        const double scale = ibkrScale(before[k], found[k - nCore].second);
        if (std::isnan(scale)) continue;  // its price at IBKR not the evening's (another share, or no close)
        tk = found[k - nCore].first;
        cands[tk] = {shares[k].symbol, shares[k], scale, false, "discover"};
        ++discovered;
      }
      for (auto& x : got[k])
        for (double& v : x) v /= cands.at(tk).scale;
      bars[tk] = std::move(got[k]);
    }
    if (!found.empty()) st_["discover"]["tried"] = st_["discover"].value("tried", 0) + int(found.size());
    if (bars.empty()) return;
    // the positions: each judged by holding it from now, over the sessions it has left (its holding period less the
    // closes it has been held through; today's included), at most the week's
    std::map<std::string, long long> left;
    const auto [session, sessions] = calendar::weekSession(market_, today_);
    const long long weekLeft = std::max(1, sessions - session + 1);
    for (const auto& [tk, cd] : cands) {
      if (!cd.held || !bars.count(tk)) continue;
      const ojson p = asMap(map(cd.where)[cd.sym]);
      const long long days = has(p, "days") && num(p, "days") > 0 ? (long long)num(p, "days") : 1LL, closes = has(p, "closes") ? (long long)num(p, "closes") : 0LL;
      left[tk] = std::clamp(days - closes, 1LL, weekLeft);
    }
    const ojson out = rescan_(bars, left);
    const bool answered = out.is_object() && out.contains("orders") && out["orders"].is_array();
    // the last rescan, kept in the book's state (mirrored to the store): when, on how many shares, its answer
    st_["rescan"] = {{"at", utcStamp(now)}, {"asked", bars.size()}, {"discovered", discovered}, {"answered", answered}, {"chosen", answered ? out["orders"].size() : 0}};
    if (ojson& d = st_["discover"]; d.is_object())  // searched once the engine has judged them; its answers missing in a row
      d["searched"] = d.value("searched", 0) + (answered ? int(discovered) : 0), d["unanswered"] = answered ? 0 : d.value("unanswered", 0) + 1;
    if (!answered) {
      lines_.push_back("the 5-minute rescan did not answer: the book kept as it was");
      return;
    }
    std::map<std::string, ojson> chosen;
    for (const auto& o : out["orders"]) chosen[str(o, "ticker")] = o;
    // the positions: one the rescan holds on (holding it from now expected to gain, its buying cost paid already) gets
    // its new bracket; one it does not is sold
    for (const auto& [tk, cd] : cands) {
      if (!cd.held || !bars.count(tk)) continue;
      ojson& pos = map(cd.where)[cd.sym];
      const auto ch = chosen.find(tk);
      if (ch == chosen.end()) {
        const double qty = cd.where == "positions" && has(pos, "qty") ? std::min(num(pos, "qty"), held_[cd.sym].qty) : held_[cd.sym].qty;
        const Sale sale = sell(cd.sym, held_[cd.sym].share, qty, stopRef_ + "X-" + today_, false);
        if (sale.ok) pos["exiting"] = today_;
        lines_.push_back(cd.sym + ": the rescan no longer holds it: sold: " + sale.said);
        continue;
      }
      const Share cx = ib_.exitShare(cd.share);
      const Ticks t = ib_.ticks(cx.valid() ? cx : cd.share);
      // its bracket now: the rescan's, the engine's own levels from the session so far
      const ojson& learnt = ch->second;
      for (const auto& o : stopsOf(cd.sym)) {
        if (o.action != "SELL") continue;
        const bool isTake = o.ref.rfind(stopRef_ + "T-", 0) == 0, isStop = o.ref.rfind(stopRef_ + "L-", 0) == 0;
        const char* k = isTake ? "bracketTake" : "bracketStop";
        if (!(isTake || isStop) || !has(learnt, k) || !(num(learnt, k) > 0)) continue;
        const double paid = has(pos, "entry") && num(pos, "entry") > 0 ? num(pos, "entry") : held_[cd.sym].avgCost;
        const double level = num(learnt, k) * cd.scale, want = isTake ? std::max(level, paysOver(paid, has(pos, "cost") ? num(pos, "cost") : 0.0)) : level;
        const double lv = roundTo(want, t.at(want), isTake ? "up" : "down"), was = isTake ? o.limit : o.aux;
        if (isStop && inOpening(pos)) {  // kept down through the opening (openingStops): only its bracket's level moves
          pos["bracketStop"] = lv;
          continue;
        }
        if (std::fabs(lv - was) < 1e-9) continue;
        if (!ib_.modify(o, isTake ? lv : 0, isTake ? 0 : lv)) {
          lines_.push_back(cd.sym + ": its " + (isTake ? "take-profit " : "stop ") + g(was) + " -> " + g(lv) + " NOT moved: IBKR's order not changeable from this connection");
          continue;
        }
        pos[isTake ? "bracketTake" : "bracketStop"] = lv;
        lines_.push_back(cd.sym + ": its " + (isTake ? "take-profit " : "stop ") + g(was) + " -> " + g(lv) + " (the rescan's)");
      }
    }
    // the buys: the rescan's book as working orders. Each share it holds that is not bought yet has a day buy at its
    // newly learnt limit with its bracket (a limit is learnt from the price now: it works until the price comes to
    // it, as the engine learns it); a buy whose limit moved is placed again at the new one, a buy for a share it no
    // longer holds is cancelled. Into the free slots, in its order; none in the session's last kLateCutoffMinutes.
    std::map<std::string, Ord> working;  // symbol -> its buy of today working
    std::set<std::string> bought;
    for (const auto& t : ib_.openOrders())
      if (t.ref == ref_ && t.action == "BUY" && !t.dead()) working[t.share.symbol] = t;
    for (const auto& f : ib_.fills())
      if (f.ref == ref_ && f.side == "BOT") bought.insert(f.share.symbol);
    std::set<std::string> keep;  // the symbols the rescan buys
    for (const auto& o : out["orders"])
      if (const auto cd = cands.find(str(o, "ticker")); cd != cands.end()) keep.insert(cd->second.sym);
    for (const auto& [sym, t] : working)  // a buy the rescan no longer holds (or too late in the session): cancelled
      if ((!keep.count(sym) || late) && t.filled <= 0) {
        ib_.cancel(t.orderId);
        lines_.push_back(sym + (late ? ": the session nearly over: its buy cancelled" : ": the rescan no longer buys it: its buy cancelled"));
      }
    if (late) return;
    long long taken = (long long)bought.size();
    for (const auto& [k, v] : map("positions").items())
      if (v.is_object() && v.contains("days") && !has(v, "near") && str(v, "exiting") != today_ && !bought.count(k)) ++taken;
    for (const auto& [sym, t] : working)
      if (keep.count(sym) && !bought.count(sym)) ++taken;
    const long long slots = st_.contains("slots") && st_["slots"].is_number() ? st_["slots"].get<long long>() : 10;
    long long free = slots - taken;
    for (const auto& o : out["orders"]) {
      const std::string tk = str(o, "ticker");
      const auto cd = cands.find(tk);
      if (cd == cands.end() || cd->second.held || bought.count(cd->second.sym) || !bars.count(tk) || !(num(o, "limit") > 0)) continue;
      const Cand& c = cd->second;
      // a trade the engine learnt only as the day's buys go in (entryDay false): that is over, so it is not the
      // trade learnt; a limit resting through the session fills mostly as the share falls through it (the UK's replayed
      // year: the rescan's buys lost after costs in both halves, its buys near the open gained). Said once a session.
      if (has(o, "entryDay") && !isTrue(o, "entryDay")) {
        if (c.where == "discover") continue;
        ojson& p = map("plans")[c.sym];
        if (str(asMap(p), "entryOnly") != today_) {
          p["entryOnly"] = today_;
          lines_.push_back(c.sym + ": the rescan's trade is bought only as the day's buys go in (that is over): not bought");
        }
        continue;
      }
      const Share cx = ib_.exitShare(c.share);
      const Ticks t = !c.share.exchange.empty() && cx.valid() && c.share.exchange != cx.exchange ? ib_.ticks(c.share) : ib_.ticks(cx.valid() ? cx : c.share);
      double lim = roundTo(num(o, "limit") * c.scale, t.at(num(o, "limit") * c.scale), "down");
      const auto w = working.find(c.sym);
      if (w != working.end()) {
        if (std::fabs(w->second.limit - lim) < t.at(lim) / 2 || w->second.filled > 0) continue;  // working at it already
        // its limit moved: placed again at the new one (its slot kept), once the old one is gone unfilled
        const auto oldQty = freed(ib_, {w->second}, c.share.conId);
        if (!oldQty || *oldQty > 0) {
          lines_.push_back(c.sym + (oldQty ? ": bought at " : ": its buy not cancelled in 10 seconds, kept at ") + g(w->second.limit) + (oldQty ? " as the rescan was moving its limit" : ""));
          continue;
        }
      } else if (free <= 0) {
        continue;
      } else {
        --free;
      }
      ojson withPx = o;
      withPx["limit"] = num(o, "limit");
      const double qty = sharesFor(o, capitalOf(o, capital_), perShare(withPx, market_));
      // its bracket measured from the price the buy is placed at, as the engine learns it: the take-profit and the stop at
      // their learnt distances from the engine's limit, moved with the buy to its price on the tick; never a stop over
      // it (a buy placed away from the engine's limit with the engine's own levels had its stop over the price paid and
      // was stopped out as it filled: EU SIFG 17 Dec, bought at 2.555, its stop at 2.635; US EQH 16 Dec, 46.69 and 46.72)
      const double base = num(o, "limit") * c.scale, moved = base > 0 ? lim / base : NAN;
      const double takeAt = has(o, "bracketTake") && num(o, "bracketTake") > 0 ? num(o, "bracketTake") * c.scale * moved : NAN;
      const double stopAt = has(o, "bracketStop") && num(o, "bracketStop") > 0 ? num(o, "bracketStop") * c.scale * moved : NAN;
      if (qty < 1 || !(stopAt < lim) || (std::isfinite(takeAt) && !(takeAt > lim))) continue;  // never without a stop under it
      if (qty * perShare(withPx, market_) > moneyLeft()) {  // no margin: the market's money held or asked already
        if (w == working.end()) ++free;
        continue;
      }
      const long long holdDays = has(o, "days") && num(o, "days") > 0 ? (long long)num(o, "days") : 1LL;
      std::string how = "at its rescanned limit (a day order)";
      const Fate f = ib_.fate(placeBuy(c.share, NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "DAY"), qty, true, takeAt, stopAt, holdDays, how), 20);
      ojson& p = map("plans")[c.sym];
      if (c.where == "discover")  // one of today's plans from now (the later checks judge it, its fill recorded as any)
        p = {{"conId", (long long)c.share.conId}, {"ticker", tk}, {"scale", c.scale}, {"placed", today_}, {"discovered", true}, {"exit", "up"}, {"exitAbove", ojson()}};
      p["limit"] = lim, p["qty"] = qty, p["bracket"] = true, p["bracketTake"] = std::isnan(takeAt) ? ojson() : ojson(takeAt), p["bracketStopAt"] = stopAt;
      p["days"] = holdDays, p["late"] = {{"at", utcStamp(now)}, {"close", bars[tk].back()[3] * c.scale}};
      if (has(o, "sigma")) p["sigma"] = num(o, "sigma");
      map("pending")[c.sym] = p;
      lines_.push_back(c.sym + (c.where == "discover" ? " (discovered)" : "") + (w != working.end() ? ": the rescan moved its buy " + g(w->second.limit) + " -> " + g(lim) : ": the rescan buys it at " + g(lim)) + ", " + how + ": " +
                       f.fate + said(f.messages));
    }
  }

  // The 5-minute protection of the positions held over the night under their bracket (days > 1): each keeps its
  // take-profit and its stop working at IBKR, good till cancelled, one cancelling the other. A position whose take-profit
  // or stop is no longer working (cancelled, expired, refused) has what is left cancelled and both placed again at its
  // levels, for the quantity held. One being sold today is left to its sale while that works. `night`: the close is over
  // or its sale failed: a day's trade still held too, its stop good till cancelled.
  void guard(bool night = false) {
    for (const auto& sym : keys(map("positions"))) {
      if (!held_.count(sym)) continue;
      ojson& kept = map("positions")[sym];
      if (!kept.is_object()) kept = ojson::object();
      if ((str(kept, "offered") == today_ || str(kept, "exiting") == today_) && !saleOver(sym, kept)) continue;
      ojson pos = kept;
      const Position& p = held_[sym];
      const long long days = has(pos, "days") ? (long long)num(pos, "days") : 0;
      double tk = has(pos, "bracketTake") ? num(pos, "bracketTake") : 0, sl = has(pos, "bracketStop") ? num(pos, "bracketStop") : 0;
      std::string added;
      if (!(sl > 0)) {  // no stop: one now, never a position without (8 Dec: MOON, a day's trade without one, -17% in an hour)
        const double pct = st_.contains("stopPct") && st_["stopPct"].is_number() ? st_["stopPct"].get<double>() : kStopPct;
        const double entry = has(pos, "entry") && num(pos, "entry") > 0 ? num(pos, "entry") : p.avgCost;
        sl = entry * (1 - pct);
        const auto bars = ib_.todayBars(p.share, 5, today_);
        const double now = bars.empty() ? 0.0 : bars.back()[3];
        if (now > 0 && now <= sl) sl = now * (1 - pct);  // already under it: the same distance under the price now
        if (!(sl > 0)) continue;
        map("positions")[sym]["bracketStop"] = sl;
        added = " (it had no stop: one " + g(100 * pct) + "% under " + (sl < entry * (1 - pct) - 1e-9 ? "the price now" : "the price paid") + ")";
      }
      if (tk <= 0 && sl <= 0) continue;
      const bool dayOnly = days <= 1 && str(pos, "since") == today_ && !night;
      if (dayOnly && added.empty()) continue;  // a day's trade on its day: its bracket is the buy's children
      double qty = std::min(has(pos, "qty") ? num(pos, "qty") : p.qty, p.qty);
      if (qty <= 0) continue;
      bool hasTake = tk <= 0, hasStop = sl <= 0;
      for (const auto& o : stopsOf(sym)) {
        if (o.action != "SELL") continue;
        if (o.type == "LMT") hasTake = true;
        if (o.type == "STP") hasStop = true;
      }
      if (hasTake && hasStop && added.empty()) continue;
      // still held now (IBKR asked again): a stop that filled since the positions were read leaves nothing to protect,
      // and a new stop on it would sell a second time, short (the replay found it: BAMNB, 21 Nov 2025)
      if (heldNow(ib_, p.share.conId) <= 0) continue;
      const Share c = ib_.exitShare(p.share);
      if (!c.valid()) {
        lines_.push_back(sym + ": its bracket is not working and IBKR does not find the share: NOT PROTECTED"), failed_ = true;
        continue;
      }
      const auto left = freed(ib_, stopsOf(sym), p.share.conId);
      if (!left) {
        lines_.push_back(sym + ": what is left of its bracket not cancelled in 10 seconds: NOT PROTECTED until the next check"), failed_ = true;
        continue;
      }
      if (*left <= 0) continue;
      qty = std::min(qty, *left);
      const std::string tif = dayOnly ? "DAY" : "GTC";
      const Ticks t = ib_.ticks(c);
      const std::string group = stopRef_ + "G-" + sym + "-" + today_;
      std::string what;
      if (tk > 0) {
        ib_.place(c, NewOrder::of("SELL", "LMT", qty, roundTo(tk, t.at(tk), "up"), 0, stopRef_ + "T-" + str(pos, "since"), tif).oca(group));
        what += "a take-profit at " + g(roundTo(tk, t.at(tk), "up"));
      }
      if (sl > 0) {
        ib_.place(c, NewOrder::of("SELL", "STP", qty, 0, roundTo(sl, t.at(sl), "down"), stopRef_ + "L-" + str(pos, "since"), tif).oca(group));
        what += std::string(what.empty() ? "" : " and ") + "a stop at " + g(roundTo(sl, t.at(sl), "down"));
      }
      lines_.push_back(sym + (added.empty() ? ": its bracket was not working: placed again (" : ": its bracket placed again with a stop" + added + " (") + what + ", one cancels the other, " +
                       g(qty) + ")");
    }
  }

  // Today's buys never without a stop, whatever the checks' rule: a share bought today (its fills) with no stop working
  // gets one (the book's median distance under the price paid, or under the price now when it is already lower: never
  // a sale forced by the stop itself), placed with its take-profit again, one cancelling the other (a stop alone would
  // outlive a take-profit's sale), for the day or, held over several sessions, till cancelled. 8 Dec: MOON, bought for
  // the day with a take-profit only, fell 17% in its first hour.
  void stopToday() {
    std::vector<std::string> order;
    std::map<std::string, std::array<double, 3>> got;  // bought, cost, sold
    std::map<std::string, Share> shares;
    for (const auto& f : ib_.fills()) {
      const std::string& sym = f.share.symbol;
      if (f.ref == ref_ && f.side == "BOT") {
        if (!got.count(sym)) order.push_back(sym), got[sym] = {0, 0, 0};
        got[sym][0] += f.shares, got[sym][1] += f.shares * f.price, shares[sym] = f.share;
      } else if (f.ref.rfind("ofm-" + market_, 0) == 0 && f.side == "SLD") got[sym][2] += f.shares;
    }
    const double pct = st_.contains("stopPct") && st_["stopPct"].is_number() ? st_["stopPct"].get<double>() : kStopPct;
    for (const auto& sym : order) {
      const auto& v = got[sym];
      double qty = v[0] - v[2];
      if (v[0] <= 0 || qty <= 1e-9) continue;
      double takeAt = 0;
      bool hasStop = false;
      for (const auto& o : stopsOf(sym)) {
        if (o.action != "SELL") continue;
        if (o.type == "STP" || o.type == "TRAIL") hasStop = true;
        if (o.type == "LMT") takeAt = o.limit;
      }
      if (hasStop || !workingOf(sym, [&](const Ord& t) { return isSale(t); }).empty()) continue;  // protected, or being sold
      const ojson plan = asMap(map("plans").value(sym, ojson()));
      if (has(plan, "bracketTake") && num(plan, "bracketTake") > 0) takeAt = num(plan, "bracketTake");
      const double entry = v[1] / v[0];
      double sl = entry * (1 - pct);
      const auto bars = ib_.todayBars(shares[sym], 5, today_);
      const double now = bars.empty() ? 0.0 : bars.back()[3];
      const bool lower = now > 0 && now <= sl;
      if (lower) sl = now * (1 - pct);
      const Share cx = ib_.exitShare(shares[sym]);
      const Share& where = cx.valid() ? cx : shares[sym];
      const Ticks t = ib_.ticks(where);
      const long long days = has(plan, "days") ? (long long)num(plan, "days") : 1;
      const std::string tif = days > 1 ? "GTC" : "DAY", group = stopRef_ + "G-" + sym + "-" + today_;
      const auto left = freed(ib_, stopsOf(sym), shares[sym].conId);
      if (!left) {
        lines_.push_back(sym + ": bought today without a stop, its take-profit not cancelled in 10 seconds: NOT PROTECTED until the next check"), failed_ = true;
        continue;
      }
      if (*left <= 0) continue;
      qty = std::min(qty, *left);
      std::string what;
      if (takeAt > 0) {
        ib_.place(where, NewOrder::of("SELL", "LMT", qty, roundTo(takeAt, t.at(takeAt), "up"), 0, stopRef_ + "T-" + today_, tif).oca(group));
        what = "its take-profit at " + g(roundTo(takeAt, t.at(takeAt), "up")) + " again and ";
      }
      ib_.place(where, NewOrder::of("SELL", "STP", qty, 0, roundTo(sl, t.at(sl), "down"), stopRef_ + "L-" + today_, tif).oca(group));
      lines_.push_back(sym + ": bought today without a stop: " + what + "a stop at " + g(roundTo(sl, t.at(sl), "down")) + " (" + g(100 * pct) + "% under " +
                       (lower ? "the price now" : "the price paid") + "; one cancels the other, " + g(qty) + ")");
    }
  }

  // A buy placed, with its bracket when it has one (bracket: the buy the parent, not transmitted, then a take-profit
  // limit and a stop as its children, one cancelling the other; good till cancelled when held over several sessions);
  // `how` says what was placed. Its id.
  int placeBuy(const Share& c, const NewOrder& order, double qty, bool bracket, double takeAt, double stopAt, long long holdDays, std::string& how) {
    if (!bracket) return ib_.place(c, order);
    const std::string childTif = holdDays > 1 ? "GTC" : "DAY";
    const Share cx = ib_.exitShare(c);
    const Ticks tt = ib_.ticks(cx.valid() ? cx : c);
    const int id = ib_.place(c, order.child(0, false));
    const bool hasStop = stopAt > 0;
    if (takeAt > 0) {
      ib_.place(c, NewOrder::of("SELL", "LMT", qty, roundTo(takeAt, tt.at(takeAt), "up"), 0, stopRef_ + "T-" + today_, childTif).child(id, !hasStop));
      how += "; a take-profit at " + g(roundTo(takeAt, tt.at(takeAt), "up"));
    }
    if (hasStop) {
      ib_.place(c, NewOrder::of("SELL", "STP", qty, 0, roundTo(stopAt, tt.at(stopAt), "down"), stopRef_ + "L-" + today_, childTif).child(id, true));
      how += "; a stop-loss at " + g(roundTo(stopAt, tt.at(stopAt), "down"));
    }
    how += holdDays > 1 ? " (a bracket: one cancels the other, good till cancelled; held at most " + std::to_string(holdDays) + " sessions, then sold at market before the close)"
                        : " (a bracket: one cancels the other; the rest sold at market before the close)";
    return id;
  }

  // The book's prices from the open its lead implies: exp(beta (move - used)), the move the lead's sessions since the
  // book's close (its calendar's, before today) made, each in its daily bars; 1 (from the close, as the engine set them)
  // without a lead, or with one of those sessions not in its bars yet. At most 10% either way.
  double leadShift(const ojson& book) {
    if (!book.contains("lead") || !book.at("lead").is_object() || !leadMoves_) return 1.0;
    const ojson& l = book.at("lead");
    const std::string lm = str(l, "market"), after = str(l, "after");
    if (lm.empty() || after.size() != 10 || !has(l, "beta")) return 1.0;
    const auto moves = leadMoves_(lm);
    double move = 0;
    std::string seen;
    for (const auto& s : calendar::upcoming(lm, after, 10)) {
      if (s.day >= today_) break;
      const auto it = moves.find(s.day);
      if (it == moves.end()) {
        lines_.push_back(lm + "'s session of " + s.day + " not in its daily bars yet: the book set from the close");
        return 1.0;
      }
      move += it->second, seen += (seen.empty() ? "" : ", ") + s.day;
    }
    const double k = std::exp(std::clamp(num(l, "beta") * (move - (has(l, "used") ? num(l, "used") : 0.0)), -0.1, 0.1));
    lines_.push_back(lm + " since the book's close (" + (seen.empty() ? "no session" : seen) + "): " + std::format("{:+.2f}", 100 * std::expm1(move)) +
                     "%; the book's limits and brackets set from the open it implies (" + std::format("{:+.2f}", 100 * (k - 1)) + "%, beta " + g(num(l, "beta")) + ")");
    return k;
  }

  void place(const ojson& book) {
    protect();
    const double lk = leadShift(book);
    for (const auto& sym : keys(map("positions"))) {
      if (held_.count(sym)) continue;
      const auto left = stopsOf(sym);  // its bracket's (or an earlier strategy's) orders still working: cancelled
      map("positions").erase(sym);
      for (const auto& t : left) ib_.cancel(t.orderId);
      lines_.push_back(sym + ": sold (no longer held)" + (left.empty() ? "" : "; its " + std::to_string(left.size()) + " working order(s) cancelled"));
    }
    const ojson before = asMap(st_.value("pending", ojson()));
    st_["pending"] = ojson::object();
    std::set<std::string> working;
    for (const auto& t : ib_.openOrders())
      if (t.ref == ref_ && t.action == "BUY" && !t.dead()) working.insert(t.share.symbol);
    // The book's slots not held: its own positions only (positions with no plan of their own: an earlier book's), none
    // being sold today (liquidate: sold at the open, its slot the day's).
    long long own = 0, nPos = 0;
    for (const auto& p : map("positions")) {
      if (p.is_object() && (str(p, "exiting") == today_ || has(p, "near"))) continue;
      ++nPos;
      if (p.is_object() && p.contains("days")) ++own;
    }
    const long long slots = book.contains("slots") && book.at("slots").is_number() ? book.at("slots").get<long long>() : 10;
    long long free = std::max(0LL, slots - own);
    if (own < nPos)
      lines_.push_back(std::to_string(nPos - own) + " positions of an earlier book held (sold by their own rule); " + std::to_string(free) + " of the book's " +
                       std::to_string(slots) + " slots free");
    if (book.contains("days") && book.at("days").is_number()) st_["bookDays"] = book.at("days").get<long long>();
    {  // the book's median learnt stop under the close (a stop for an order or a position without one)
      std::vector<double> d;
      if (book.contains("orders") && book.at("orders").is_array())
        for (const auto& x : book.at("orders"))
          if (has(x, "bracketStop") && num(x, "bracketStop") > 0 && has(x, "close") && num(x, "close") > 0) d.push_back(1 - num(x, "bracketStop") / num(x, "close"));
      if (!d.empty()) {
        std::nth_element(d.begin(), d.begin() + long(d.size() / 2), d.end());
        if (d[d.size() / 2] > 0) st_["stopPct"] = d[d.size() / 2];
      }
    }
    st_["slots"] = slots;
    // the market's money (the newest split's share of the account): no buy beyond it, positions and working buys
    // together (no margin); a budget of none: no new buys at all (the checks too), not "no limit"
    if (book.contains("budget") && book.at("budget").is_object() && book.at("budget").contains("total") && book.at("budget").at("total").is_number())
      st_["money"] = std::max(0.0, book.at("budget").at("total").get<double>());
    // the book's orders (placed now), then its watchlist (not placed: missedBuys buys one at its limit while a slot is free)
    std::vector<std::pair<ojson, bool>> list;
    for (const char* k : {"orders", "watch"})
      if (book.contains(k) && book.at(k).is_array())
        for (const auto& x : book.at(k)) list.push_back({x, std::string(k) == "watch"});
    int watched = 0;
    for (const auto& [x, watching] : list) {
      const ojson o = asMap(x);
      const std::string ticker = has(o, "ticker") ? str(o, "ticker") : "null";
      const auto colon = ticker.rfind(':');
      const std::string sym = ibSymbol(colon == std::string::npos ? ticker : ticker.substr(colon + 1), market_);
      if (!tradesToday(ticker)) {
        if (!watching) lines_.push_back(sym + ": its exchange does not trade through today's close, not bought");
        continue;
      }
      if (!watching && free <= 0) {
        lines_.push_back(sym + ": every slot of the book held, not bought");
        continue;
      }
      if (watching && (working.count(sym) || held_.count(sym) || map("positions").contains(sym) ||
                       (map("plans").contains(sym) && str(map("plans")[sym], "placed") == today_)))
        continue;  // bought, held, or one of today's orders already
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
      const Share c0 = shareOf(ticker, market_);
      const Share c = c0.valid() ? ib_.qualify(c0) : Share{};
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR");
        continue;
      }
      const double px = (has(o, "limit") && num(o, "limit") != 0 ? num(o, "limit") : num(o, "close")) * lk;
      double qty = 0;
      if (px > 0) {
        ojson withPx = o;
        withPx["limit"] = px;
        qty = sharesFor(o, capitalOf(o, capital_), perShare(withPx, market_));
      }
      if (qty < 1) {
        if (!watching) lines_.push_back(sym + ": the amount buys no share");
        continue;
      }
      if (!watching && qty * px / (market_ == "UK" ? 100.0 : 1.0) > moneyLeft()) {  // no margin: the rest wait for money (the checks)
        lines_.push_back(sym + ": the market's money is held or asked already (no margin): not placed now");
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
        const double lim = roundTo(num(o, "limit") * scale * lk, t.at(num(o, "limit") * scale * lk), "down");
        if (openEntry && isTrue(o, "entryDay")) {  // entryDay: now, then the rest of the session, at most its limit
          order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "DAY");
          how = "now, then all day, at most its limit (a day order)";
        } else if (openEntry) {  // as it goes in only, at most its limit
          if (dataDelay_ < 0) dataDelay_ = ib_.dataDelayMinutes(c);  // once a placing: the market's data, real time or delayed
          order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "GTD").until(entryEndUtc(market_, ticker, dataDelay_));
          how = "as it goes in, at most its limit (good " + std::to_string(opening::kEntryBar) + " minutes" +
                (dataDelay_ > 0 ? ", and " + std::to_string(dataDelay_) + " more: the market data is delayed)" : ")");
        } else {
          order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "DAY");
          how = "at its limit";
        }
      } else {
        order = NewOrder::of("BUY", "MKT", qty, 0, 0, ref_, "DAY");
        how = "at market";
      }
      // The intraday bracket (bracketTake, bracketStop: the engine's levels, fixed from the decision's close): the buy
      // as the parent (not transmitted yet), then a take-profit limit and a stop, day orders, children of it; the last
      // transmits all three. One filling cancels the other; the close cancels what is left before the MOC sale.
      // held over several sessions (days > 1): the take-profit and the stop good till cancelled, working until one of
      // them sells or the close of its last session sells it (the 5-minute checks keep both working, protect)
      const long long holdDays = !has(o, "days") || num(o, "days") == 0 ? 5LL : (long long)num(o, "days");
      const double takeAt = has(o, "bracketTake") && num(o, "bracketTake") > 0 ? num(o, "bracketTake") * scale * lk : NAN;
      double stopAt = has(o, "bracketStop") && num(o, "bracketStop") > 0 ? num(o, "bracketStop") * scale * lk : NAN;
      if (std::isnan(stopAt) && num(o, "close") > 0) {  // no stop learnt (an older orders file): the book's median distance
        const double pct = st_.contains("stopPct") && st_["stopPct"].is_number() ? st_["stopPct"].get<double>() : kStopPct;
        stopAt = num(o, "close") * (1 - pct) * scale * lk;
        how += " (no stop learnt: one added " + g(100 * pct) + "% under the close)";
      }
      const bool bracket = has(o, "bracketTake") || !std::isnan(stopAt);  // a stop always: a bracket always
      if (watching) {  // watched through the session (missedBuys), nothing placed now
        ojson plan = {{"conId", (long long)c.conId}, {"ticker", ticker}, {"limit", order.limit}, {"qty", qty}, {"bracket", bracket},
                      {"bracketTake", std::isnan(takeAt) ? ojson() : ojson(takeAt)}, {"bracketStopAt", std::isnan(stopAt) ? ojson() : ojson(stopAt)},
                      {"scale", scale}, {"exit", has(o, "exit") ? o.at("exit") : ojson("up")}, {"exitAbove", has(o, "exitAbove") ? ojson(num(o, "exitAbove")) : ojson()},
                      {"days", holdDays}, {"expected", has(o, "expected") ? num(o, "expected") : 0.0}, {"rank", watched}, {"watch", true}, {"placed", today_}};
        if (has(o, "sigma") && num(o, "sigma") > 0) plan["sigma"] = num(o, "sigma");
        carryOpening(o, plan);
        map("plans")[sym] = plan;
        ++watched;
        continue;
      }

      // its stop placed down through its opening when bought in it (openingStops puts it back at its level after)
      const double childStop = !std::isnan(stopAt) && inOpening(o) ? stopAt * (1 - num(o, "openDrop")) : stopAt;
      const int id = placeBuy(c, order, qty, bracket, takeAt, childStop, holdDays, how);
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
      plan["ticker"] = ticker, plan["scale"] = scale;  // the engine's name and price scale (the rescan's)
      if (bracket) {  // the bracket's levels (IBKR's scale): the position keeps them (protect)
        plan["bracketTake"] = std::isnan(takeAt) ? ojson() : ojson(takeAt);
        plan["bracketStopAt"] = std::isnan(stopAt) ? ojson() : ojson(stopAt);
      }
      plan["qty"] = qty;

      plan["exit"] = has(o, "exit") ? o.at("exit") : ojson("up");
      plan["exitAbove"] = has(o, "exitAbove") ? ojson(num(o, "exitAbove")) : ojson();
      plan["days"] = !has(o, "days") || num(o, "days") == 0 ? 5LL : (long long)num(o, "days");
      if (has(o, "sigma") && num(o, "sigma") > 0) plan["sigma"] = num(o, "sigma");
      carryOpening(o, plan);
      map("pending")[sym] = plan;
      ojson kept = plan;
      kept["placed"] = today_;
      map("plans")[sym] = kept;
      --free;
      lines_.push_back(sym + ": buy " + std::to_string((long long)qty) + " " + how + ": " + f.fate + said(f.messages));
    }
    if (watched) lines_.push_back(std::to_string(watched) + " more shares watched through the session: bought at their limit while a slot is free");
  }

  void close() {
    protect();
    const bool weekOver = calendar::weekLast(market_, today_) == today_;
    bool unsold = false;
    std::vector<Ord> buys;
    for (const auto& t : ib_.openOrders())
      if (t.ref == ref_ && t.action == "BUY" && !t.dead()) buys.push_back(t);
    if (!cancelled(ib_, buys)) lines_.push_back("a buy of today not cancelled in 10 seconds: it can still fill"), failed_ = true;
    if (!buys.empty()) readHeld();  // one filled as it was being cancelled is held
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
      if (!tradesToday(str(pos, "ticker"))) {
        lines_.push_back(sym + ": its exchange does not trade through today's close: not offered, the session not counted");
        continue;
      }
      const long long closes = (has(pos, "closes") ? (long long)num(pos, "closes") : 0) + (str(pos, "closedOn") == today_ ? 0 : 1);  // once a day, however often it is tried
      pos["closes"] = closes, pos["closedOn"] = today_;
      pos["offered"] = today_;
      const Share c = ib_.exitShare(p.share);
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR, NOT OFFERED"), failed_ = true;
        pos.erase("offered");
        continue;
      }
      const Ticks ticks = ib_.ticks(c);
      const long long last = !has(pos, "days") || num(pos, "days") == 0 ? 5 : (long long)num(pos, "days");
      if (closes >= last || weekOver) {  // never held past its week
        const Sale sale = sell(sym, c, qty, ref_ + "-close", true);
        lines_.push_back(sym + (closes >= last ? ": its last day (" + std::to_string(last) + "): " : ": the week's last close: ") + sale.said);
        if (sale.ok) pos["selling"] = today_;
        else pos.erase("offered"), unsold = true;  // still held: its stop and take-profit go back on below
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
      // a day limit at its exit level (no closing-auction order: see sellOut), in its bracket's group: one fill
      // cancels the others, never sold twice
      const std::string how = "at or above its exit level for the rest of the day (a day limit, close " + std::to_string(closes) + " of " + std::to_string(last) + ")";
      const std::vector<Ord> bracket = stopsOf(sym);
      std::string group, also;
      for (const auto& w : bracket)
        if (w.action == "SELL" && !w.ocaGroup.empty()) group = w.ocaGroup;
      double n = qty;
      Fate f{"dead", {}};
      if (bracket.empty() || !group.empty()) {
        const NewOrder o = NewOrder::of("SELL", "LMT", n, lim, 0, ref_ + "-close", "DAY");
        f = ib_.fate(ib_.place(c, group.empty() ? o : o.oca(group)), 20);
      }
      if (f.fate == "dead" && !bracket.empty()) {
        // no group to join, or it refused: beside a bracket it cannot cancel, both would sell, the second one short (the
        // replay: GNRC, 17 Nov 2026, sold at its exit level, its take-profit filled at the next open). Its bracket goes
        // first, and it is offered again in a new group with its stop; the take-profit is back after the close (guard)
        const auto left = freed(ib_, bracket, p.share.conId);
        if (!left || *left <= 0) {
          lines_.push_back(sym + (left ? ": sold by its own stop or take-profit as they were being cancelled" : ": its bracket not cancelled in 10 seconds: NOT OFFERED"));
          if (!left) pos.erase("offered"), unsold = failed_ = true;
          continue;
        }
        n = std::min(qty, *left);
        also = group.empty() ? " (in a new group with its stop)" : " (its bracket's group refused it" + said(f.messages) + "; in a new one with its stop)";
        group = stopRef_ + "C-" + sym + "-" + today_;
        double sl = has(pos, "bracketStop") ? num(pos, "bracketStop") : 0;
        for (const auto& w : bracket)
          if (w.action == "SELL" && w.type == "STP" && w.aux > 0) sl = w.aux;  // as it was working
        if (sl > 0) ib_.place(c, NewOrder::of("SELL", "STP", n, 0, roundTo(sl, ticks.at(sl), "down"), stopRef_ + "L-" + str(pos, "since"), "GTC").oca(group));
        f = ib_.fate(ib_.place(c, NewOrder::of("SELL", "LMT", n, lim, 0, ref_ + "-close", "DAY").oca(group)), 20);
        if (f.fate == "dead") pos.erase("offered"), unsold = true;  // its whole bracket back on below
      }
      lines_.push_back(sym + ": sell " + g(n) + " " + how + also + ": " + f.fate + said(f.messages));
    }
    if (unsold) guard(true);  // never left over the night without a stop
  }
};

}  // namespace bridge
