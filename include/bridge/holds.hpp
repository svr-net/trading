// The multi-day book: its own orders (orderRef ofm-<MARKET>H-<date>) and its positions kept in the
// hold-state file (the bridge's history folder).
//   place    the positions no longer held are dropped (sold); the daily update sells what the model no longer holds;
//            each order for a share not held is placed (a limit buy in the opening auction, or all day: entryDay),
//            with its bracket (a take-profit and a stop, one cancelling the other) as its children
//   protect  every 5 minutes: a held position's bracket kept working (guard), today's buys under the learnt rule
//   close    today's fills become positions; today's unfilled buys are cancelled; each position is sold in the
//            closing auction on its last day (before that, with an exit level, offered at or above it)
//   record   the close's catch-up when its window was missed: the day's buys recorded
//   liquidate  every position from an earlier day sold now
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
// Each market's regular session in minutes (its daily volatility spread over them: a bar's normal volatility).
inline int sessionMinutes(const std::string& market) {
  static const std::map<std::string, int> v{{"UK", 510}, {"EU", 510}, {"US", 390}, {"APAC", 360}, {"INDEX", 510}};
  const auto it = v.find(market);
  return it == v.end() ? 390 : it->second;
}
// The protection's checks: every kCheckBase minutes at the normal volatility, sooner when it is higher, later when it is
// lower (the interval as the square of normal over realised: the price's expected move between checks kept), within
// [kCheckMin, kCheckMax] (IBKR's pacing: a bars request per position a check).
constexpr double kCheckBase = 5, kCheckMin = 2, kCheckMax = 15;
inline const std::map<std::string, OpenAt>& auctionEnd() {
  static const std::map<std::string, OpenAt> v{{"ASX", {"Australia/Sydney", 10, 12}}, {"SGX", {"Asia/Singapore", 9, 2}}};
  return v;
}
constexpr int kAuctionMinutes = 2;
constexpr int kFallbackMinutes = 30;
// A buy that missed at the open is watched by the checks for the price back at its limit until this long before the
// session's close (a buy at the very end has no session left for its bracket).
constexpr int kLateCutoffMinutes = 30;
// A stop for a trade that came without one (an orders file from before every trade had one, or a position bought so):
// the book's own median learnt stop under the close; a book with none, the UK backtest's median (6.5%, 8 Dec 2026)
constexpr double kStopPct = 0.065;  // a buy placed again after the auction (the share opened under its limit): good this long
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

// The end of the share's opening auction, and `delay` minutes more (its market data that far behind: a paper account
// fills from it, so on delayed data an auction-only buy must outlive the open by that much to see it at all).
inline std::string auctionEndUtc(const std::string& market, const std::string& ticker, int delay = 0) {
  const auto k = ticker.find(':');
  const auto a = auctionEnd().find(k == std::string::npos ? "" : ticker.substr(0, k));
  if (a != auctionEnd().end()) return utcStamp(localToday(a->second.zone, a->second.hour, a->second.minute) + std::chrono::minutes(delay));
  const auto& o = marketOpen().at(market);
  return utcStamp(localToday(o.zone, o.hour, o.minute) + std::chrono::minutes(kAuctionMinutes + delay));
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
    for (const char* k : {"positions", "pending", "plans"})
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


 private:
  Broker& ib_;
  std::string market_, action_;
  std::filesystem::path statePath_;
  double capital_;
  std::string today_, stopRef_, ref_;
  ojson st_;
  std::vector<std::string> lines_;
  std::map<std::string, Position> held_;
  int dataDelay_ = -1;  // the market data's delay in minutes (asked once a placing; -1: not yet)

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
  // A position from its plan (kept at the placing): the price paid, its days, exit level and bracket.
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
    if (has(plan, "bracketTake") && num(plan, "bracketTake") > 0) pos["bracketTake"] = num(plan, "bracketTake");
    if (has(plan, "bracketStopAt") && num(plan, "bracketStopAt") > 0) pos["bracketStop"] = num(plan, "bracketStopAt");
    if (plan.contains("openKeep") && plan.at("openKeep").is_object()) pos["openKeep"] = plan.at("openKeep");
    if (has(plan, "scale") && num(plan, "scale") != 0) pos["scale"] = num(plan, "scale");
    if (has(plan, "sigma") && num(plan, "sigma") > 0) pos["sigma"] = num(plan, "sigma");  // the 5-minute rule's scale on its later days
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
  }

  void protect() {
    auctionFallback();
    missedBuys();
    stopToday();
    openReset();
    guard();
    intraday();
  }

  // The daily opening reset of the positions held from an earlier session (the engine's openKeep: the opens at which
  // holding on still pays, from the share's own days when the trade was decided): once the session's first 5-minute
  // bar is in, an open outside the range has the position's bracket cancelled and the position sold at the next price;
  // inside it, the bracket works on. Once a session.
  void openReset() {
    const auto& mo = marketOpen().at(market_);
    if (clock()() < localToday(mo.zone, mo.hour, mo.minute) + std::chrono::minutes(6)) return;  // the session's first bar not finished
    for (const auto& sym : keys(map("positions"))) {
      if (!held_.count(sym)) continue;
      ojson& pos = map("positions")[sym];
      if (!pos.is_object() || !pos.contains("openKeep") || !pos["openKeep"].is_object()) continue;
      if (str(pos, "since") == today_ || str(pos, "openChecked") == today_ || str(pos, "exiting") == today_) continue;
      const Position& h = held_[sym];
      const auto bars = ib_.todayBars(h.share, 5);
      if (bars.empty() || !(bars.front()[0] > 0)) continue;  // the session's first bar not in yet: the next check
      pos["openChecked"] = today_;
      const double open = bars.front()[0], lo = num(pos["openKeep"], "lo"), hi = num(pos["openKeep"], "hi");
      if (open >= lo && open <= hi) {
        lines_.push_back(sym + ": opened at " + g(open) + ", within its range " + g(lo) + "-" + g(hi) + ": kept under its bracket");
        continue;
      }
      const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : h.qty, h.qty);
      cancelStops(sym);
      const auto [ok, msg] = sellOut(ib_, h.share, qty, ref_ + "-reset", false);
      if (ok) pos["exiting"] = today_;
      lines_.push_back(sym + ": opened at " + g(open) + (lo > hi ? " (no open keeps it)" : ", outside its range " + g(lo) + "-" + g(hi)) +
                       ": the opening reset sells it: " + msg);
    }
  }

  // The 5-minute protection of the positions held over the night under their bracket (days > 1): each keeps its
  // take-profit and its stop working at IBKR, good till cancelled, one cancelling the other. A position whose take-profit
  // or stop is no longer working (cancelled, expired, refused) has what is left cancelled and both placed again at its
  // levels, for the quantity held. Not on its last session after the close's sale.
  void guard() {
    for (const auto& sym : keys(map("positions"))) {
      if (!held_.count(sym)) continue;
      ojson pos = asMap(map("positions").value(sym, ojson()));
      const Position& p = held_[sym];
      const long long days = has(pos, "days") ? (long long)num(pos, "days") : 0;
      if (str(pos, "offered") == today_ || str(pos, "exiting") == today_) continue;
      double tk = has(pos, "bracketTake") ? num(pos, "bracketTake") : 0, sl = has(pos, "bracketStop") ? num(pos, "bracketStop") : 0;
      std::string added;
      if (!(sl > 0)) {  // no stop: one now, never a position without (8 Dec: MOON, a day's trade without one, -17% in an hour)
        const double pct = st_.contains("stopPct") && st_["stopPct"].is_number() ? st_["stopPct"].get<double>() : kStopPct;
        const double entry = has(pos, "entry") && num(pos, "entry") > 0 ? num(pos, "entry") : p.avgCost;
        sl = entry * (1 - pct);
        const auto bars = ib_.todayBars(p.share, 5);
        const double now = bars.empty() ? 0.0 : bars.back()[3];
        if (now > 0 && now <= sl) sl = now * (1 - pct);  // already under it: the same distance under the price now
        if (!(sl > 0)) continue;
        map("positions")[sym]["bracketStop"] = sl;
        added = " (it had no stop: one " + g(100 * pct) + "% under " + (sl < entry * (1 - pct) - 1e-9 ? "the price now" : "the price paid") + ")";
      }
      if (tk <= 0 && sl <= 0) continue;
      if (days <= 1 && added.empty()) continue;  // a day's trade with its own stop: its bracket is the buy's children
      const double qty = std::min(has(pos, "qty") ? num(pos, "qty") : p.qty, p.qty);
      if (qty <= 0) continue;
      bool hasTake = tk <= 0, hasStop = sl <= 0;
      for (const auto& o : stopsOf(sym)) {
        if (o.action != "SELL") continue;
        if (o.type == "LMT") hasTake = true;
        if (o.type == "STP") hasStop = true;
      }
      if (hasTake && hasStop && added.empty()) continue;
      cancelStops(sym);
      const std::string tif = days <= 1 ? "DAY" : "GTC";
      const Share c = ib_.exitShare(p.share);
      if (!c.valid()) {
        lines_.push_back(sym + ": its bracket is not working and IBKR does not find the share: NOT PROTECTED");
        continue;
      }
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

  // The checks (protect, every 5 minutes through the session at the normal volatility; protectEvery sets the next):
  // each of today's bought positions under the rule the scan learnt (the orders file's "intraday", kept at the
  // placing), on the share's last finished bar (5-minute; 1-minute when the checks come sooner than 5 minutes), the
  // rule the backtest replays on 5-minute bars (include/scan/intraday.hpp): sold at once when `cut` sigma under the buy (its bracket
  // cancelled first); the take-profit lowered to `takeCap` sigma over the buy; the stop raised to the buy from `be` sigma
  // over it, or trailed `trail` sigma under the bar's close from `trailAt` sigma. The bracket's legs changed in place
  // (their ids kept: still one-cancels-other); a stop only rises, a take-profit only falls.
  // The next check's interval from the positions' realised volatility over the last 30 minutes against their normal
  // (their daily volatility spread over the session): the most volatile position sets it (kCheckBase: none measured).
  void intraday() {
    const double every = st_.contains("protectEvery") && st_["protectEvery"].is_number() ? st_["protectEvery"].get<double>() : kCheckBase;
    const int barMin = every < kCheckBase ? 1 : 5;
    double next = 0, worst = 0;  // 0: no position measured (kCheckBase then)
    struct SetNext {  // the interval kept whichever way the checks end
      Holds* h;
      double& next;
      double& worst;
      double every;
      ~SetNext() {
        if (!(next > 0)) next = kCheckBase;
        h->st_["protectEvery"] = next;
        if (std::fabs(next - every) > 0.25)
          h->lines_.push_back("checks every " + g(std::round(next * 10) / 10) + " minutes (" +
                              (worst > 0 ? "volatility " + g(std::round(worst * 10) / 10) + " times its normal)" : "no position measured)"));
      }
    } setNext{this, next, worst, every};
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
    // every active position: today's buys (their fills) and the book's positions held from earlier days (their buy
    // price and daily volatility in the book, held at IBKR now)
    struct Active {
      std::string sym;
      double qty, entry, sigma;
    };
    std::vector<Active> act;
    for (const auto& sym : order) {
      const auto& v = got[sym];
      const ojson plan = asMap(map("plans").value(sym, ojson()));
      if (v[0] > 0 && v[0] - v[2] > 1e-9 && has(plan, "sigma") && num(plan, "sigma") > 0) act.push_back({sym, v[0] - v[2], v[1] / v[0], num(plan, "sigma")});
    }
    for (const auto& sym : keys(map("positions"))) {
      const ojson pos = asMap(map("positions").value(sym, ojson()));
      if (!held_.count(sym) || str(pos, "since") == today_ || shares.count(sym) || str(pos, "exiting") == today_) continue;
      const double entry = has(pos, "entry") && num(pos, "entry") > 0 ? num(pos, "entry") : held_[sym].avgCost, sigma = has(pos, "sigma") ? num(pos, "sigma") : 0;
      if (!(entry > 0 && sigma > 0 && held_[sym].qty > 0)) continue;
      shares[sym] = held_[sym].share;
      act.push_back({sym, held_[sym].qty, entry, sigma});
    }
    for (const auto& [sym, qty, entry, sigma] : act) {
      const auto bars = ib_.todayBars(shares[sym], barMin);
      if (bars.empty()) continue;
      {  // its realised volatility over the last 30 minutes against its normal: the next check's interval
        const std::size_t n = std::min<std::size_t>(bars.size(), 30 / std::size_t(barMin) + 1);
        double s2 = 0, k = 0;
        for (std::size_t q = bars.size() - n + 1; q < bars.size(); ++q)
          if (bars[q - 1][3] > 0 && bars[q][3] > 0) s2 += std::pow(std::log(bars[q][3] / bars[q - 1][3]), 2), k += 1;
        if (k >= 3) {
          const double ratio = std::sqrt(s2 / k) / (sigma * std::sqrt(double(barMin) / double(sessionMinutes(market_))));
          worst = std::max(worst, ratio);
          const double mine = ratio > 0 ? std::clamp(kCheckBase / (ratio * ratio), kCheckMin, kCheckMax) : kCheckMax;
          next = next > 0 ? std::min(next, mine) : mine;
        }
      }
      const double c = bars.back()[3], z = (c / entry - 1) / sigma;
      std::optional<Ord> take, stop;
      for (const auto& o : stopsOf(sym)) {  // its bracket, whenever placed (today's, or the day it was bought)
        if (o.action != "SELL") continue;
        if (o.ref.rfind(stopRef_ + "T-", 0) == 0) take = o;
        if (o.ref.rfind(stopRef_ + "L-", 0) == 0) stop = o;
      }
      const Share cx = ib_.exitShare(shares[sym]);
      const Share& where = cx.valid() ? cx : shares[sym];
      const Ticks tk = ib_.ticks(where);
      if (cut > 0 && z <= -cut) {
        cancelStops(sym);
        ib_.place(where, NewOrder::of("SELL", "MKT", qty, 0, 0, stopRef_ + "X-" + today_, "DAY"));
        lines_.push_back(sym + ": " + g(z) + " sigma under the buy at the " + std::to_string(barMin) + "-minute check: sold (" + std::to_string((long long)qty) + ", its bracket cancelled)");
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
      const double qty = v[0] - v[2];
      if (v[0] <= 0 || qty <= 1e-9) continue;
      double takeAt = 0;
      bool hasStop = false;
      for (const auto& o : stopsOf(sym)) {
        if (o.action != "SELL") continue;
        if (o.type == "STP" || o.type == "TRAIL") hasStop = true;
        if (o.type == "LMT") takeAt = o.limit;
      }
      if (hasStop) continue;
      const ojson plan = asMap(map("plans").value(sym, ojson()));
      if (has(plan, "bracketTake") && num(plan, "bracketTake") > 0) takeAt = num(plan, "bracketTake");
      const double entry = v[1] / v[0];
      double sl = entry * (1 - pct);
      const auto bars = ib_.todayBars(shares[sym], 5);
      const double now = bars.empty() ? 0.0 : bars.back()[3];
      const bool lower = now > 0 && now <= sl;
      if (lower) sl = now * (1 - pct);
      const Share cx = ib_.exitShare(shares[sym]);
      const Share& where = cx.valid() ? cx : shares[sym];
      const Ticks t = ib_.ticks(where);
      const long long days = has(plan, "days") ? (long long)num(plan, "days") : 1;
      const std::string tif = days > 1 ? "GTC" : "DAY", group = stopRef_ + "G-" + sym + "-" + today_;
      cancelStops(sym);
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
    how += holdDays > 1 ? " (a bracket: one cancels the other, good till cancelled; held at most " + std::to_string(holdDays) + " sessions, then sold in the closing auction)"
                        : " (a bracket: one cancels the other; the rest sold in the closing auction)";
    return id;
  }

  // The opening auction's check, at the first check after it: an auction-only buy of today that did not buy, though
  // the share opened at or under its limit (the trade the model made: bought at the open), is placed again as a limit
  // buy at the same limit, with its bracket, good for kFallbackMinutes (and the market data's delay); a share that
  // opened over its limit is left (the model would not have bought it). Once a share a day.
  void auctionFallback() {
    const std::string now = utcStamp(clock()());
    std::set<std::string> working;
    bool asked = false;
    for (const auto& sym : keys(map("plans"))) {
      ojson& p = map("plans")[sym];
      if (!p.is_object() || str(p, "placed") != today_ || !has(p, "auctionUntil") || has(p, "fallback")) continue;
      if (now < str(p, "auctionUntil")) continue;  // the auction-only buy still working
      if (held_.count(sym)) {
        p["fallback"] = "bought in the auction";
        continue;
      }
      if (!asked) {
        for (const auto& t : ib_.openOrders())
          if (t.ref == ref_ && t.action == "BUY" && !t.dead()) working.insert(t.share.symbol);
        asked = true;
      }
      if (working.count(sym)) continue;
      const Share c0 = shareOf(str(p, "ticker"), market_);
      const Share c = c0.valid() ? ib_.qualify(c0) : Share{};
      if (!c.valid()) continue;
      // the opening price: the session's first 5-minute bar, else (no 5-minute data for the market) its quote's open
      const auto bars = ib_.todayBars(c, 5);
      const double open = !bars.empty() && bars[0][0] > 0 ? bars[0][0] : ib_.openToday(c), lim = num(p, "limit");
      if (!(open > 0)) continue;  // not known yet: the next check
      if (!(open <= lim)) {
        p["fallback"] = "opened over its limit";
        lines_.push_back(sym + ": not bought in the auction; opened at " + g(open) + ", over its limit " + g(lim) + ": not bought (as the model)");
        continue;
      }
      if (dataDelay_ < 0) dataDelay_ = ib_.dataDelayMinutes(c);
      const NewOrder order = NewOrder::of("BUY", "LMT", num(p, "qty"), lim, 0, ref_, "GTD").until(utcStamp(clock()() + std::chrono::minutes(kFallbackMinutes + dataDelay_)));
      std::string how = "at most its limit, good " + std::to_string(kFallbackMinutes + dataDelay_) + " minutes";
      const long long holdDays = has(p, "days") ? (long long)num(p, "days") : 5LL;
      const Fate f = ib_.fate(placeBuy(c, order, num(p, "qty"), isTrue(p, "bracket"), num(p, "bracketTake"), num(p, "bracketStopAt"), holdDays, how), 20);
      p["fallback"] = today_;
      if (!map("pending").contains(sym)) map("pending")[sym] = p;
      lines_.push_back(sym + ": not bought in the auction though it opened at " + g(open) + ", at or under its limit " + g(lim) + ": bought again " + how + ": " + f.fate + said(f.messages));
    }
  }

  // The buys that missed at the open (the auction did not buy them, nor the fallback: opened over the limit, or the
  // fallback's order ended unfilled), watched at every check through the session: once a finished 5-minute bar closes
  // at or under the buy's limit (the price back where the model buys), the buy is placed again at its limit with its
  // bracket (the stop always), a day order, until kLateCutoffMinutes before the close. Once a share a day, never a share
  // already bought today. The plan keeps "late" (when, the bar's close): these buys' results apart from the auction's.
  void missedBuys() {
    const auto now = clock()();
    const auto& mo = marketOpen().at(market_);
    if (now >= localToday(mo.zone, mo.hour, mo.minute) + std::chrono::minutes(sessionMinutes(market_) - kLateCutoffMinutes)) return;
    std::set<std::string> working, bought;
    bool asked = false;
    // the book's missed orders first, then the watchlist in the engine's order
    std::vector<std::string> queue;
    for (const auto& sym : keys(map("plans")))
      if (!isTrue(map("plans")[sym], "watch")) queue.push_back(sym);
    std::vector<std::string> watchOrder;
    for (const auto& sym : keys(map("plans")))
      if (isTrue(map("plans")[sym], "watch")) watchOrder.push_back(sym);
    // in the engine's order (its watchlist ranked: the shortest recovery first, or the best expected gain)
    std::stable_sort(watchOrder.begin(), watchOrder.end(), [&](const std::string& a, const std::string& b) { return num(map("plans")[a], "rank") < num(map("plans")[b], "rank"); });
    queue.insert(queue.end(), watchOrder.begin(), watchOrder.end());
    long long used = -1;  // the book's slots taken: its positions, today's buys working and bought (counted when first needed)
    for (const auto& sym : queue) {
      ojson& p = map("plans")[sym];
      if (!p.is_object() || str(p, "placed") != today_ || !has(p, "fallback") || has(p, "late")) continue;
      if (str(p, "fallback") == "bought in the auction" || held_.count(sym)) continue;
      if (!asked) {
        for (const auto& t : ib_.openOrders())
          if (t.ref == ref_ && t.action == "BUY" && !t.dead()) working.insert(t.share.symbol);
        for (const auto& f : ib_.fills())
          if (f.ref == ref_ && f.side == "BOT") bought.insert(f.share.symbol);
        asked = true;
      }
      if (working.count(sym) || bought.count(sym)) continue;  // its buy still working, or bought (and sold) already today
      if (isTrue(p, "watch")) {  // a watched share only into a free slot of the book
        if (used < 0) {
          std::set<std::string> taken(working.begin(), working.end());
          taken.insert(bought.begin(), bought.end());
          for (const auto& [k, v] : map("positions").items())
            if (v.is_object() && v.contains("days")) taken.insert(k);
          used = (long long)taken.size();
        }
        const long long slots = st_.contains("slots") && st_["slots"].is_number() ? st_["slots"].get<long long>() : 10;
        if (used >= slots) continue;
      }
      const Share c0 = shareOf(str(p, "ticker"), market_);
      const Share c = c0.valid() ? ib_.qualify(c0) : Share{};
      if (!c.valid()) continue;
      const auto bars = ib_.todayBars(c, 5);
      const double lim = num(p, "limit"), last = bars.empty() ? 0 : bars.back()[3];
      if (!(last > 0 && last <= lim)) continue;  // not back at its limit: the next check
      const NewOrder order = NewOrder::of("BUY", "LMT", num(p, "qty"), lim, 0, ref_, "DAY");
      std::string how = "at most its limit (a day order)";
      const long long holdDays = has(p, "days") ? (long long)num(p, "days") : 5LL;
      const Fate f = ib_.fate(placeBuy(c, order, num(p, "qty"), isTrue(p, "bracket"), num(p, "bracketTake"), num(p, "bracketStopAt"), holdDays, how), 20);
      p["late"] = {{"at", utcStamp(now)}, {"close", last}};
      if (!map("pending").contains(sym)) map("pending")[sym] = p;
      if (isTrue(p, "watch") && used >= 0) ++used;
      lines_.push_back(sym + (isTrue(p, "watch") ? ": on the watchlist, at its limit" : ": missed at the open, back at its limit") + " (a 5-minute close " + g(last) +
                       ", its limit " + g(lim) + "): bought later " + how + ": " + f.fate + said(f.messages));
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
    for (const auto& sym : keys(map("positions"))) {
      if (held_.count(sym)) continue;
      map("positions").erase(sym);
      const auto left = stopsOf(sym);  // its bracket's (or an earlier strategy's) orders still working: cancelled
      for (const auto& t : left) ib_.cancel(t.orderId);
      lines_.push_back(sym + ": sold (no longer held)" + (left.empty() ? "" : "; its " + std::to_string(left.size()) + " working order(s) cancelled"));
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
      } else if (u->second.contains("openKeep") && u->second.at("openKeep").is_object() && has(u->second.at("openKeep"), "lo") && has(u->second.at("openKeep"), "hi")) {
        // the daily opening reset's range for today's open, from last evening's data (IBKR's scale)
        const double sc = has(pos, "scale") && num(pos, "scale") != 0 ? num(pos, "scale") : 1.0;
        pos["openKeep"] = {{"lo", num(u->second.at("openKeep"), "lo") * sc}, {"hi", num(u->second.at("openKeep"), "hi") * sc}};
        lines_.push_back(sym + ": kept; today's open is kept within " + g(num(pos["openKeep"], "lo")) + "-" + g(num(pos["openKeep"], "hi")));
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
      const double px = has(o, "limit") && num(o, "limit") != 0 ? num(o, "limit") : num(o, "close");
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
          if (dataDelay_ < 0) dataDelay_ = ib_.dataDelayMinutes(c);  // once a placing: the market's data, real time or delayed
          order = NewOrder::of("BUY", "LMT", qty, lim, 0, ref_, "GTD").until(auctionEndUtc(market_, ticker, dataDelay_));
          how = dataDelay_ > 0 ? "in the opening auction, at most its limit (good " + std::to_string(dataDelay_) + " minutes longer: the market data is delayed)"
                               : "in the opening auction, at most its limit";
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
      // held over several sessions (days > 1): the take-profit and the stop good till cancelled, working until one of
      // them sells or the close of its last session sells it (the 5-minute checks keep both working, protect)
      const long long holdDays = !has(o, "days") || num(o, "days") == 0 ? 5LL : (long long)num(o, "days");
      const double takeAt = has(o, "bracketTake") && num(o, "bracketTake") > 0 ? num(o, "bracketTake") * scale : NAN;
      double stopAt = has(o, "bracketStop") && num(o, "bracketStop") > 0 ? num(o, "bracketStop") * scale : NAN;
      if (std::isnan(stopAt) && num(o, "close") > 0) {  // no stop learnt (an older orders file): the book's median distance
        const double pct = st_.contains("stopPct") && st_["stopPct"].is_number() ? st_["stopPct"].get<double>() : kStopPct;
        stopAt = num(o, "close") * (1 - pct) * scale;
        how += " (no stop learnt: one added " + g(100 * pct) + "% under the close)";
      }
      const bool bracket = has(o, "bracketTake") || !std::isnan(stopAt);  // a stop always: a bracket always
      if (watching) {  // watched through the session (missedBuys), nothing placed now
        ojson plan = {{"conId", (long long)c.conId}, {"ticker", ticker}, {"limit", order.limit}, {"qty", qty}, {"bracket", bracket},
                      {"bracketTake", std::isnan(takeAt) ? ojson() : ojson(takeAt)}, {"bracketStopAt", std::isnan(stopAt) ? ojson() : ojson(stopAt)},
                      {"scale", scale}, {"exit", has(o, "exit") ? o.at("exit") : ojson("up")}, {"exitAbove", has(o, "exitAbove") ? ojson(num(o, "exitAbove")) : ojson()},
                      {"days", holdDays}, {"expected", has(o, "expected") ? num(o, "expected") : 0.0}, {"rank", watched}, {"watch", true}, {"fallback", "watching"}, {"placed", today_}};
        if (o.contains("openKeep") && o.at("openKeep").is_object() && has(o.at("openKeep"), "lo") && has(o.at("openKeep"), "hi"))
          plan["openKeep"] = {{"lo", num(o.at("openKeep"), "lo") * scale}, {"hi", num(o.at("openKeep"), "hi") * scale}};
        if (has(o, "sigma") && num(o, "sigma") > 0) plan["sigma"] = num(o, "sigma");
        map("plans")[sym] = plan;
        ++watched;
        continue;
      }
      bool auctionOnly = order.tif == "GTD";
      const int id = placeBuy(c, order, qty, bracket, takeAt, stopAt, holdDays, how);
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
          auctionOnly = false;
        }
      }
      ojson plan = ojson::object();
      plan["conId"] = (long long)c.conId;
      if (bracket) {  // the bracket's levels (IBKR's scale): the position keeps them (protect)
        plan["bracketTake"] = std::isnan(takeAt) ? ojson() : ojson(takeAt);
        plan["bracketStopAt"] = std::isnan(stopAt) ? ojson() : ojson(stopAt);
        // the daily opening reset: the later opens at which it is kept (IBKR's scale)
        plan["scale"] = scale;
        if (o.contains("openKeep") && o.at("openKeep").is_object() && has(o.at("openKeep"), "lo") && has(o.at("openKeep"), "hi"))
          plan["openKeep"] = {{"lo", num(o.at("openKeep"), "lo") * scale}, {"hi", num(o.at("openKeep"), "hi") * scale}};
      }
      plan["qty"] = qty;
      if (auctionOnly) {  // the opening auction's check after the open (auctionFallback): what to place again
        plan["ticker"] = ticker, plan["limit"] = order.limit, plan["auctionUntil"] = order.goodTill, plan["bracket"] = bracket;
      }
      plan["exit"] = has(o, "exit") ? o.at("exit") : ojson("up");
      plan["exitAbove"] = has(o, "exitAbove") ? ojson(num(o, "exitAbove")) : ojson();
      plan["days"] = !has(o, "days") || num(o, "days") == 0 ? 5LL : (long long)num(o, "days");
      map("pending")[sym] = plan;
      if (has(o, "sigma") && num(o, "sigma") > 0) plan["sigma"] = num(o, "sigma");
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
