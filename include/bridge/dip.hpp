// The index trade: the Nasdaq-100 bought just after a weak close, one position in its index CFD (INDEX's own trades: IBKR gives
// the account no 5-minute prices for Frankfurt's funds). The signal is the index fund's day (QQQ, IBKR's daily bars): its
// close in the lowest part of the day's range. Held until the first close over the last session's high, at most to the
// week's last close, with a stop at IBKR that rises with the price at every 5-minute check. How weak a close and how far
// the stop are learnt each evening on the fund's 10 years (learn), and tested on years the learning had not seen (test).
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/calendar.hpp"
#include "bridge/holds.hpp"
#include "bridge/risk.hpp"

namespace bridge::dip {

struct Day {
  std::string date;  // yyyy-mm-dd
  double open = 0, high = 0, low = 0, close = 0;
};
struct Rule {
  double weak = 0.2, stop = 5;  // bought on a close in the lowest `weak` of the range; the stop, in daily volatilities under the highest price since
};
struct Trade {
  std::string bought, sold;
  double made = 0;  // after costs
};
// a round trip's commission and spread, at least (more when IBKR would charge more: Dip::ready); a year's financing of the CFD (its benchmark and 1.5%, before dividends)
inline constexpr double kCosts = 0.0004, kSpread = 0.0002, kFinancing = 0.055;  // kSpread: the spread's part of kCosts
inline constexpr std::size_t kVol = 20, kEnough = 25;  // the volatility's sessions; the fewest trades a rule is learnt on

inline std::chrono::sys_days dayOf(const std::string& d) {
  using namespace std::chrono;
  return sys_days(year(std::stoi(d.substr(0, 4))) / std::stoi(d.substr(5, 2)) / std::stoi(d.substr(8, 2)));
}
inline long weekOf(const std::string& d) { return (dayOf(d).time_since_epoch().count() + 3) / 7; }  // Monday to Sunday
// The daily volatility at session i, on its last 20 moves.
inline double volatility(const std::vector<Day>& d, std::size_t i) {
  if (i < kVol) return 0;
  double s = 0;
  for (std::size_t k = i + 1 - kVol; k <= i; ++k) s += std::pow(std::log(d[k].close / d[k - 1].close), 2);
  return std::sqrt(s / double(kVol));
}
inline bool weak(const Day& x, double least) { return x.high > x.low && (x.close - x.low) / (x.high - x.low) < least; }
inline bool recovered(const Day& before, const Day& x) { return x.close > before.high; }

// The rule's trades on past sessions, bought at the close. The stop's worst case inside a session: its high first, the
// stop raised to it, then its low.
inline std::vector<Trade> trades(const std::vector<Day>& d, const Rule& r, double costs = kCosts) {
  std::vector<Trade> out;
  const auto weekEnds = [&](std::size_t i) { return weekOf(d[i + 1].date) != weekOf(d[i].date); };
  for (std::size_t i = kVol; i + 2 < d.size(); ++i) {
    if (!weak(d[i], r.weak) || weekEnds(i)) continue;
    const double under = 1 - r.stop * volatility(d, i);
    double top = d[i].close, sold = 0;
    std::size_t j = i + 1;
    for (; j + 1 < d.size(); ++j) {
      const Day& x = d[j];
      if (x.open <= top * under) sold = x.open;
      else if (x.low <= std::max(top, x.high) * under) sold = std::max(top, x.high) * under;
      else if (recovered(d[j - 1], x) || weekEnds(j)) sold = x.close;
      if (sold > 0) break;
      top = std::max(top, x.high);
    }
    if (!(sold > 0)) break;  // not over yet
    out.push_back({d[i].date, d[j].date, sold / d[i].close - 1 - costs - kFinancing * double((dayOf(d[j].date) - dayOf(d[i].date)).count()) / 365});
    i = sold == d[j].close ? j - 1 : j;
  }
  return out;
}

struct Learnt {
  Rule rule;
  std::vector<Trade> test;  // each year's trades of the rule learnt on the years before it
};
// The rule for the next session: the surest on every trade closed so far (its average against its spread).
inline Learnt learn(const std::vector<Day>& d, double costs = kCosts) {
  std::vector<std::pair<Rule, std::vector<Trade>>> all;
  for (const double w : {0.10, 0.15, 0.20, 0.25, 0.30})
    for (const double s : {2.0, 3.0, 4.0, 5.0}) all.push_back({{w, s}, trades(d, {w, s}, costs)});
  const auto best = [&](const std::string& before) -> const std::pair<Rule, std::vector<Trade>>* {
    const std::pair<Rule, std::vector<Trade>>* b = nullptr;
    double most = 0;
    for (const auto& x : all) {
      double sum = 0, squares = 0;
      std::size_t n = 0;
      for (const Trade& t : x.second)
        if (t.sold < before) sum += t.made, squares += t.made * t.made, ++n;
      if (n >= kEnough && squares > 0 && sum / std::sqrt(squares) > most) most = sum / std::sqrt(squares), b = &x;
    }
    return b;
  };
  Learnt out;
  if (d.empty()) return out;
  for (int y = std::stoi(d.front().date); y <= std::stoi(d.back().date); ++y)
    if (const auto* b = best(std::to_string(y)))
      for (const Trade& t : b->second)
        if (std::stoi(t.bought) == y) out.test.push_back(t);
  if (const auto* b = best("9999")) out.rule = b->first;
  else out.rule.weak = 0;  // no rule has made money: nothing bought
  return out;
}

inline const std::string kMarket = "INDEX";
// The size it was tested at, a part of the account, at the CFDs' full exposure: one CFD (a dollar a point) at some GBP
// 50,000, two at 100,000 (a tenth of one short still counts). Never under one: where that is over the risk limits'
// perIndex, they refuse it.
inline constexpr double kSize = 0.42;
inline double lots(const risk::Account& a, const Share& c, double price) {
  const double n = std::floor(kSize * a.value / (price * a.rate(c.currency)) + 0.1);
  return n > 1 ? n : 1;
}
// The stop's price in whole points: a multiple of any step IBKR may ask for, and nothing at some 25,000 of them. (Its steps
// not answered, a price to the cent can be refused: 30 December 2026, the world fund's first order.)
inline double stopAt(double level, double step) { return roundTo(level, std::max(1.0, step), "down"); }
inline Share fund() { return shareOf("NASDAQ:QQQ", "US"); }
inline Share index() {
  Share s{0, "IBUST100", "SMART", "", "USD"};
  s.secType = "CFD";
  return s;
}

// The trade at IBKR, in New York's days (its state: dip.json beside the history).
//   plan   through the day until New York's close: the rule learnt again on the sessions so far, and, holding nothing,
//          whether the buy and its stop would be taken now (the risk limits, IBKR's own check), nothing placed
//   guard  every 5 minutes while it holds: the stop raised with the highest price since the buy, never lowered; missing,
//          placed again (good till cancelled, day and night)
//   close  just after New York's close (IBKR's prices of the fund are 15 minutes late): what it holds sold when the fund
//          recovered, else, holding nothing, its CFDs bought on a weak close with their stop. On the week's last session,
//          before the close: what it holds sold, nothing bought.
//   sell   what it holds sold now
class Dip {
 public:
  Dip(Broker& ib, std::string today, std::filesystem::path state) : ib_(ib), today_(std::move(today)), path_(std::move(state)) {
    st_ = ojson::parse(std::ifstream(path_), nullptr, false);
    if (!st_.is_object()) st_ = ojson::object();
    ref_ = "ofm-" + kMarket + "D-" + today_;
  }

  // The step's outcome: whether it is done (else tried again), and what it did.
  std::pair<bool, std::string> run(const std::string& action, bool buys) {
    if (held() && !st_.contains("held")) adopt();
    const auto r = action == "plan"    ? plan()
                   : action == "guard" ? guard()
                   : action == "close" ? close(buys)
                   : action == "sell"  ? sell("asked for")
                                       : std::pair{false, "unknown step " + action};
    csv::writeAtomic(path_, st_.dump());
    return {r.first, "Nasdaq trade (" + action + "): " + r.second};
  }
  bool acted() const { return acted_; }  // bought, sold, or a stop placed or moved

  // What it holds as the desk shows it (steps::state's otherBooks).
  static ojson desk(const ojson& st) {
    if (!st.is_object() || !st.contains("held")) return ojson::object();
    const ojson& h = st["held"];
    return {{index().symbol, {{"since", h.at("since")}, {"entry", h.at("entry")}, {"bracketStop", h.value("stop", ojson())}, {"guarded", true},
                              {"exit", "sold after a close over the last session's high, by the close of " + calendar::weekLast("US", h.at("since"))}}}};
  }

 private:
  Broker& ib_;
  std::string today_, ref_;
  std::filesystem::path path_;
  ojson st_;
  std::vector<Day> days_;
  bool acted_ = false, partial_ = false;  // partial: IBKR gives today's bar as it forms

  // The fund's daily bars (10 years, today's as far as IBKR has it) and the rule learnt on them, for the desk too.
  // Until New York's close (`closed` false) today's bar so far is left out.
  bool look(bool closed) {
    days_.clear();
    const Share f = ib_.qualify(fund());
    if (f.valid())
      for (const Bar& b : ib_.bars(f, "10 Y", 60))
        if (b.time.size() >= 8 && b.close > 0) days_.push_back({b.time.substr(0, 4) + "-" + b.time.substr(4, 2) + "-" + b.time.substr(6, 2), b.open, b.high, b.low, b.close});
    if (!closed && !days_.empty() && days_.back().date == today_) days_.pop_back(), partial_ = true;
    if (days_.size() <= kVol) return false;
    const Learnt l = learn(days_, std::max(kCosts, st_.value("costs", 0.0)));
    double made = 0;
    int won = 0;
    for (const Trade& t : l.test) made += t.made, won += t.made > 0;
    const Day& x = days_.back();
    st_["fund"] = f.symbol, st_["index"] = index().symbol, st_["weak"] = l.rule.weak, st_["stop"] = l.rule.stop;
    st_["test"] = {{"bought", l.test.size()}, {"won", won}, {"after", l.test.empty() ? 0.0 : made / double(l.test.size())}, {"from", l.test.empty() ? "" : l.test.front().bought}};
    for (std::size_t k = l.test.size() - std::min<std::size_t>(20, l.test.size()); k < l.test.size(); ++k)  // the latest, for the page
      st_["test"]["last"].push_back({{"bought", l.test[k].bought}, {"sold", l.test[k].sold}, {"ticker", f.symbol}, {"after", l.test[k].made}});
    st_["day"] = {{"date", x.date}, {"at", x.high > x.low ? (x.close - x.low) / (x.high - x.low) : 0.5}};  // where in its range it closed
    return true;
  }
  double under() const { return st_.value("stop", 5.0) * volatility(days_, days_.size() - 1); }  // how far the stop is under the highest price

  std::optional<Position> held() {
    for (const Position& p : ib_.positions())
      if (p.qty > 0 && p.share.symbol == index().symbol && p.share.secType == "CFD") return p;
    return {};
  }
  std::vector<Ord> working(const std::string& ending, const std::string& action) {  // its orders at IBKR, by their reference's end
    std::vector<Ord> r;
    for (const Ord& o : ib_.openOrders())
      if (o.ref.starts_with("ofm-" + kMarket + "D-") && o.ref.ends_with(ending) && o.action == action && !o.dead() && o.status != "Filled") r.push_back(o);
    return r;
  }
  double filledAt(const std::string& ref) {  // the average price of today's fills under the reference; 0: none
    double n = 0, value = 0;
    for (const Fill& f : ib_.fills())
      if (f.ref == ref) n += f.shares, value += f.shares * f.price;
    return n > 0 ? value / n : 0;
  }
  NewOrder order(const std::string& action, const std::string& type, double qty, double at, const std::string& ref, const std::string& tif) const {
    NewOrder o = NewOrder::of(action, type, qty, 0, at, ref, tif);
    o.outside = true;  // the CFD trades on after New York's close, and through the night
    return o;
  }

  std::pair<bool, std::string> plan() {
    if (!look(false)) return {false, "no daily bars of " + fund().symbol + " from IBKR"};
    const auto [ok, asked] = ready();
    const ojson& t = st_["test"];
    return {ok, asked + std::to_string(days_.size()) + " days of " + fund().symbol + " to " + days_.back().date + (partial_ ? " and today's so far" : "") + "; " +
                      (st_["weak"] == 0.0 ? std::string("no rule has made money: nothing bought")
                                          : "buys a close in the lowest " + g(100 * num(st_, "weak")) + "% of the day's range, stop " + g(num(st_, "stop")) + " daily volatilities") +
                      "; on years it had not seen " + std::to_string(t["bought"].get<int>()) + " bought, " + std::to_string(t["won"].get<int>()) + " won, " + g(100 * num(t, "after")) +
                      "% each after costs"};
  }

  // The index's price now (NaN: none from IBKR), and its quoted spread.
  std::pair<double, double> priced(const Share& c) {
    double price = NAN, spread = NAN;
    if (const auto q = ib_.quotes({c}); !q.empty()) {
      for (const char* k : {"bid", "last", "ask", "close"})
        if (!(price > 0) && q[0].count(k)) price = q[0].at(k);
      if (q[0].count("bid") && q[0].count("ask") && q[0].at("bid") > 0 && q[0].at("ask") >= q[0].at("bid")) spread = q[0].at("ask") / q[0].at("bid") - 1;
    }
    return {price > 0 ? price : ib_.referenceClose(c), spread};
  }

  // What a round trip costs by IBKR's own answer, its commission twice, and the spread the rule counts: the rule is learnt
  // again with it when it is over kCosts (`costs` in its state, from the next look on). The spread quoted now is only said:
  // a wide one at a quiet hour is not what the buy just after New York's close pays.
  std::string costs(const Fate& buy, double qty, double price, double spread) {
    if (std::isnan(buy.fee) || buy.feeCurrency != index().currency)
      return std::isnan(buy.fee) ? "IBKR did not say what it would charge; " : "IBKR would charge " + g(buy.fee) + " " + buy.feeCurrency + " an order; ";
    const double round = 2 * buy.fee / (price * qty) + kSpread;
    st_["costs"] = round;
    return "IBKR would charge " + g(buy.fee) + " " + buy.feeCurrency + " an order" + (std::isnan(spread) ? "" : ", the spread now " + g(100 * spread) + "%") + ": a round trip costs " + g(100 * round) + "%, " +
           g(100 * std::max(kCosts, round)) + "% counted; ";
  }

  // Whether today's buy and its stop would be taken, asked before the close and nothing placed: what stands in their way is
  // known while there is time to mend it. The account's own stop of new buys is no fault.
  std::pair<bool, std::string> ready() {
    if (st_["weak"] == 0.0 || held()) return {true, ""};
    const Share c = ib_.qualify(index());
    if (!c.valid()) return {false, "NOT READY: " + index().symbol + " not found at IBKR; "};
    const auto [price, spread] = priced(c);
    const double qty = lots(risk::Account(ib_.accountValues()), c, price);
    const Fate buy = ib_.wouldTake(c, order("BUY", "MKT", qty, 0, ref_ + "-try", "DAY"));
    const std::string why = said(buy.messages);
    if (buy.fate == "dead") return {why.find("no new buys") != std::string::npos, "its buy would not be taken now" + why + "; "};
    if (!(price > 0)) return {false, "NOT READY: no price of " + index().symbol + " from IBKR; "};
    const double level = price * (1 - under()), at = stopAt(level, ib_.ticks(c).at(level));
    const Fate stop = ib_.wouldTake(c, order("SELL", "STP", qty, at, ref_ + "-tryL", "GTC"));
    if (stop.fate == "dead") return {false, "NOT READY: its stop would not be taken" + said(stop.messages) + "; "};
    const bool sure = buy.fate == "taken" && stop.fate == "taken";
    return {true, sure ? "IBKR would take its buy and its stop, " + g(qty) + (qty > 1 ? " CFDs; " : " CFD; ") + costs(buy, qty, price, spread) : "IBKR did not say whether it would take its " + std::string(buy.fate == "taken" ? "stop" : "buy") + why + said(stop.messages) + "; "};
  }

  // A position the state does not know (bought, then the state lost): from IBKR's average cost.
  void adopt() {
    look(false);
    const double paid = held()->avgCost;
    st_["held"] = {{"since", today_}, {"entry", paid}, {"top", paid}, {"under", days_.empty() ? 0.05 : under()}};
  }
  void closed(double price, const std::string& why) {
    const ojson h = st_["held"];
    if (!st_.contains("trades")) st_["trades"] = ojson::array();
    st_["trades"].push_back({{"bought", h["since"]}, {"sold", today_}, {"in", h["entry"]}, {"out", price > 0 ? ojson(price) : ojson()}, {"why", why}});
    st_.erase("held");
    acted_ = true;
  }

  std::pair<bool, std::string> guard() {
    const auto stops = working("-xL", "SELL");
    const auto p = held();
    if (!p) {
      if (!st_.contains("held")) return {true, "nothing held"};
      if (!stops.empty()) return {false, "IBKR lists its stop but not the position: kept"};
      const double at = filledAt(str(st_["held"], "stopRef"));
      closed(at, "stop");
      return {true, "sold by its stop" + (at > 0 ? " at " + g(at) : std::string(" (IBKR no longer lists the fill)"))};
    }
    ojson& h = st_["held"];
    double price = 0;
    for (const Holding& x : ib_.portfolio())
      if (x.share.conId == p->share.conId) price = x.marketPrice;
    h["top"] = std::max(num(h, "top"), price);
    if (!working("-x", "SELL").empty()) return {false, "NOT SOLD yet: its sale still waiting at IBKR"};  // no stop beside it: both could fill
    const Share c = ib_.qualify(index());
    if (!c.valid()) return {false, index().symbol + " not found at IBKR: its stop not checked"};
    const double level = num(h, "top") * (1 - num(h, "under")), at = stopAt(level, ib_.ticks(c).at(level));
    if (!stops.empty()) {
      if (at <= stops[0].aux + 1e-9) return {true, "held, stop " + g(stops[0].aux)};
      acted_ = ib_.modify(stops[0], 0, at);
      if (acted_) h["stop"] = at;
      return {acted_, "stop " + g(stops[0].aux) + (acted_ ? " raised to " : " NOT moved to ") + g(at)};
    }
    const std::string ref = ref_ + "-xL";
    const Fate f = ib_.fate(ib_.place(c, order("SELL", "STP", p->qty, at, ref, "GTC")), 5);
    acted_ = true;
    if (f.fate != "dead") h["stop"] = at, h["stopRef"] = ref;
    return {f.fate != "dead", (f.fate == "dead" ? "NO STOP: " : "stop placed: ") + g(at) + ", " + f.fate + said(f.messages)};
  }

  std::pair<bool, std::string> sell(const std::string& why) {
    const auto p = held();
    if (!p) return guard();  // nothing held, or its stop has sold it
    if (!working("-x", "SELL").empty()) return {false, "NOT SOLD yet: its sale still waiting at IBKR"};
    const Share c = ib_.qualify(index());
    if (!c.valid()) return {false, index().symbol + " not found at IBKR: NOT SOLD"};
    const auto left = freed(ib_, working("-xL", "SELL"), p->share.conId);  // its stop gone first: nothing sold twice
    if (!left) return {false, "its stop not cancelled in 10 seconds, it can still sell it: NOT SOLD"};
    if (*left <= 0) return guard();  // its stop has sold it
    const std::string ref = ref_ + "-x";
    const Fate f = settled(ib_, ib_.place(c, order("SELL", "MKT", *left, 0, ref, "DAY")), 10);
    acted_ = true;
    if (f.fate == "filled") {
      const double at = filledAt(ref), entry = num(st_["held"], "entry");
      closed(at, why);
      return {true, (at > 0 ? "sold at " + g(at) + " (" + g(100 * (at / entry - 1)) + "% from the buy): " : std::string("sold: ")) + why};
    }
    return {false, "NOT SOLD: " + f.fate + said(f.messages) + (f.fate == "dead" ? "; " + guard().second : "")};
  }

  std::pair<bool, std::string> close(bool buys) {
    const bool last = calendar::weekLast("US", today_) == today_;
    if (last) return held() ? sell("the week's last session") : std::pair{true, std::string("nothing bought on the week's last session")};
    if (!look(true) || days_.back().date != today_) return {false, "today's bar of " + fund().symbol + " not in yet"};
    const Day& x = days_.back();
    if (held()) return recovered(days_[days_.size() - 2], x) ? sell("closed over the last session's high") : guard();
    const std::string where = "closed at " + g(std::round(100 * num(st_["day"], "at"))) + "% of the day's range";
    if (!weak(x, num(st_, "weak"))) return {true, where + ", not in the lowest " + g(100 * num(st_, "weak")) + "%: nothing bought"};
    if (!buys) return {true, where + ", a weak close, but this market's buys are off"};
    const Share c = ib_.qualify(index());
    if (!c.valid()) return {false, index().symbol + " not found at IBKR: NOT BOUGHT"};
    const Fate f = settled(ib_, ib_.place(c, order("BUY", "MKT", lots(risk::Account(ib_.accountValues()), c, priced(c).first), 0, ref_, "DAY")), 10);
    acted_ = true;
    if (f.fate != "filled") {
      // never filled later, at another price and without its stop; filled as it is being cancelled: held, with its stop
      if (f.fate != "dead" && !cancelled(ib_, working(ref_, "BUY"))) return {false, where + ": its buy not cancelled in 10 seconds, it can still fill: looked at again in 2 minutes"};
      if (!held()) return {false, where + ": NOT BOUGHT: " + f.fate + said(f.messages)};
    }
    double at = filledAt(ref_);
    if (const auto p = held(); !(at > 0) && p) at = p->avgCost;
    st_["held"] = {{"since", today_}, {"entry", at}, {"top", at}, {"under", under()}};
    return {true, where + ": bought at " + g(at) + "; " + guard().second};
  }
};

}  // namespace bridge::dip
