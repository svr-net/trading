// The world fund at IBKR: one index fund of the developed world's shares (iShares Core MSCI World, in London), kept at a
// quarter of the account's value beside the index trade and the share books, and held past Friday. Its rules are Synaptic's
// (fund/rules.synaptic, built into the bridge as a library): what is bought or sold, and when nothing is, they alone say;
// this reads the account and the quotes for them, and places the order. One look a day (bridge/schedule.hpp's `fund`).
// Its orders' references (ofm-UKF-<day>) are no share book's: neither the UK's record nor the costs it learns count them.
// The library starts at its first call: only in a step's own process (bridge/isolate.hpp), never in the bridge's.
#pragma once

#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/csv.hpp"
#include "bridge/holds.hpp"
#include "bridge/risk.hpp"
#include "fund_rules.h"  // made by `synaptic build --lib` (CMakeLists.txt)

namespace bridge::fund {

inline const std::string kMarket = "UK";  // whose sessions, hours and buying day it goes by
inline const std::string kRef = "ofm-UKF-";
inline Share share() { return {0, risk::kFund, "LSEETF", "", "GBP"}; }

// What the rules say: buy, sell, keep (nothing today) or wait (asked again soon), how many shares, and why.
struct Move {
  std::string what, why;
  double shares = 0;
};
// The rules' answer to a call; an error of theirs is thrown.
template <class T>
T answered(T x) {
  if (const char* e = synaptic_error()) throw std::runtime_error(std::string("the fund's rules: ") + e);
  return x;
}
inline Move decide(double worth, double everything, double value, double shares, double ask, double bid, bool buying, bool traded) {
  const auto n = answered(fund_move(worth, everything, value, std::llround(shares), ask, bid, buying, traded));
  const std::string s(static_cast<const char*>(synaptic_result()), n);
  const auto a = s.find('|'), b = s.find('|', a + 1);
  if (a == std::string::npos || b == std::string::npos) throw std::runtime_error("the fund's rules answered \"" + s + "\"");
  return {s.substr(0, a), s.substr(b + 1), std::stod(s.substr(a + 1, b - a - 1))};
}

class Fund {
 public:
  Fund(Broker& ib, std::string today, std::filesystem::path state) : ib_(ib), ref_(kRef + today), today_(std::move(today)), path_(std::move(state)) {
    st_ = ojson::parse(std::ifstream(path_), nullptr, false);
    if (!st_.is_object()) st_ = ojson::object();
  }

  // The day's look: whether it is done (else tried again), and what it did.
  std::pair<bool, std::string> run(bool buys) {
    const auto r = look(buys);
    st_["day"] = today_, st_["said"] = r.second;
    csv::writeAtomic(path_, st_.dump());
    return {r.first, "World fund: " + r.second};
  }
  bool acted() const { return acted_; }  // bought or sold

  // What it holds as the desk shows it (steps::state's otherBooks).
  static ojson desk(const ojson& st) {
    if (!st.is_object() || !st.contains("held")) return ojson::object();
    return {{risk::kFund, {{"since", st["held"].at("since")}, {"exit", "the world fund: kept at a quarter of the account, past Friday"}}}};
  }

 private:
  Broker& ib_;
  std::string ref_, today_;
  std::filesystem::path path_;
  ojson st_;
  bool acted_ = false;

  std::vector<Ord> working() {  // its orders at IBKR, any day's
    std::vector<Ord> r;
    for (const Ord& o : ib_.openOrders())
      if (o.ref.starts_with(kRef) && !o.dead() && o.status != "Filled") r.push_back(o);
    return r;
  }
  std::pair<double, double> filled() {  // today's fills under its reference: shares, and their average price
    double n = 0, value = 0;
    for (const Fill& f : ib_.fills())
      if (f.ref == ref_) n += f.shares, value += f.shares * f.price;
    return {n, n > 0 ? value / n : 0};
  }
  void holds(double shares) {
    if (!(shares > 0)) st_.erase("held");
    else if (!st_.contains("held")) st_["held"] = {{"since", today_}};
  }

  std::pair<bool, std::string> look(bool buys) {
    const Share c = ib_.qualify(share());
    if (!c.valid()) return {false, risk::kFund + " not found at IBKR"};
    if (!cancelled(ib_, working())) return {false, "an earlier order of its own is not cancelled in 10 seconds: looked at again"};
    const auto held = ib_.portfolio();
    double shares = 0, value = 0;
    for (const Holding& h : held)
      if (h.share.conId == c.conId) shares += h.qty, value += h.value;
    holds(shares);
    const risk::Account a(ib_.accountValues());
    const double pound = a.rate("GBP"), everything = risk::exposure(ib_, a, held, c.conId).all / pound;
    bool traded = false;  // today, by whatever order: a sale by hand is not bought back the same day
    for (const Fill& f : ib_.fills()) traded = traded || f.share.conId == c.conId;
    const auto quotes = ib_.quotes({c});
    const auto quote = [&](const char* side) {
      for (const char* k : {side, "last", "close"})
        if (!quotes.empty() && quotes[0].count(k) && quotes[0].at(k) > 0) return quotes[0].at(k);
      return ib_.referenceClose(c);
    };
    const double ask = quote("ask"), bid = quote("bid");
    const Move m = decide(a.value / pound, everything, value, shares, ask, bid, buys, traded);
    if (m.what == "wait") return {false, m.why + ": looked at again"};
    if (m.what == "keep") return {true, m.why};
    const bool buy = m.what == "buy";
    if ((!buy && m.what != "sell") || !(m.shares > 0)) throw std::runtime_error("the fund's rules answered \"" + m.what + "\"");

    const double most = buy ? answered(fund_dearest(ask)) : answered(fund_cheapest(bid)), step = ib_.ticks(c).at(most), at = roundTo(most, step, buy ? "down" : "up");
    const Fate f = settled(ib_, ib_.place(c, NewOrder::of(buy ? "BUY" : "SELL", "LMT", m.shares, at, 0, ref_, "DAY")), 40);
    // what does not fill at once is not left to fill later, at an older price; filled as it is being cancelled: counted
    const bool gone = f.fate != "live" || cancelled(ib_, working());
    const auto [n, price] = filled();
    acted_ = n > 0;
    if (n > 0) {
      holds(buy ? shares + n : shares - n);
      if (!st_.contains("trades")) st_["trades"] = ojson::array();
      st_["trades"].push_back({{"day", today_}, {"side", buy ? "buy" : "sell"}, {"shares", n}, {"price", price}});
      return {true, std::string(buy ? "bought " : "sold ") + g(n) + (n < m.shares ? " of " + g(m.shares) : "") + " at " + g(price) + " (it was " + m.why + ")" +
                        (gone ? "" : "; the rest of its order is not cancelled yet")};
    }
    return {false, std::string(buy ? "NOT BOUGHT" : "NOT SOLD") + ": " + (f.fate == "live" ? "no fill at " + g(at) + " in 20 seconds" + (gone ? "" : ", its order not cancelled yet") : f.fate + " at " + g(at) + ", in steps of " + g(step)) + said(f.messages)};
  }
};

}  // namespace bridge::fund
