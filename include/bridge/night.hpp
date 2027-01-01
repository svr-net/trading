// A market's night trades at IBKR (learnt every evening by scan/night.hpp; the store's orders/<MARKET>-night.json): the
// evening's best shares bought ten minutes before the next session's close and sold in the opening auction after it, never
// over a weekend, while the market's own test pays. As IBKR's CFDs on the shares where the book says so ("cfd").
// Nothing trades between the two, so no stop could work there: the auction's sale is each share's exit, whatever the price.
//   plan   once a session: whether IBKR takes an order for the share's opening auction, and at the fee the test counts,
//          nothing placed (asked as a buy: a sale of what is not held would be a short one)
//   buy    the evening's picks, the best first, as far as the market's money goes; none while IBKR would charge more, or not sell them
//          in the auction, or has not in the last kMisses sales: sold after the open instead, at the bid, they lose money
//   sell   after the close, and again before the open: each share's sale in the opening auction placed, if it is not waiting
//   open   after the open: the sales noted; what the auction has not sold within kPatience minutes sold at market
//   now    what it holds sold at market now
#pragma once

#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/calendar.hpp"
#include "bridge/holds.hpp"

namespace bridge::nights {

inline constexpr int kMisses = 2, kPatience = 30;

class Nights {
 public:
  Nights(Broker& ib, std::string market, std::string today, std::filesystem::path state) : ib_(ib), market_(std::move(market)), today_(std::move(today)), path_(std::move(state)) {
    st_ = ojson::parse(std::ifstream(path_), nullptr, false);
    if (!st_.is_object()) st_ = ojson::object();
    for (const char* k : {"held", "trades"})
      if (!st_.contains(k)) st_[k] = *k == 'h' ? ojson::object() : ojson::array();
    mine_ = "ofm-" + market_ + "N-", ref_ = mine_ + today_;
  }

  // The step's outcome: whether it is done (else tried again), and what it did. `book`, `money`: the evening's, and the
  // market's money (none: its buys are off); `others`: the shares the market's own book holds or plans, never bought here (it
  // would take them for its own).
  std::pair<bool, std::string> run(const std::string& action, const ojson& book = ojson::object(), double money = 0, const std::set<std::string>& others = {}) {
    const bool ok = action == "plan"   ? plan(book)
                    : action == "buy"  ? buy(book, money, others)
                    : action == "sell" ? sell()
                    : action == "open" ? open()
                    : action == "now"  ? now()
                                       : (say("unknown step " + action), false);
    save();
    return {ok, (waiting_ ? "waiting: " : "night trades (" + action + "): ") + (said_.empty() ? "nothing held" : said_)};
  }
  bool acted() const { return acted_; }  // bought, sold, or a sale placed

  // What a state holds: since when (the earliest buy's day; "" nothing), and as the desk shows it (steps::state's otherBooks).
  static std::string since(const ojson& st) {
    std::string first;
    if (st.is_object() && st.contains("held"))
      for (const auto& h : st["held"]) first = first.empty() ? str(h, "since") : std::min(first, str(h, "since"));
    return first;
  }
  static ojson desk(const ojson& st, const std::string& market) {
    ojson out = ojson::object();
    if (!since(st).empty())
      for (const auto& [symbol, h] : st["held"].items()) out[symbol] = {{"since", h["since"]}, {"entry", h["entry"]}, {"exit", "sold in the opening auction of " + after(market, str(h, "since"))}};
    return out;
  }

 private:
  Broker& ib_;
  std::string market_, today_, mine_, ref_, said_;  // mine_: what its orders' references start with
  std::filesystem::path path_;
  ojson st_;
  bool acted_ = false, waiting_ = false;

  void say(const std::string& s) { said_ += (said_.empty() ? "" : "; ") + s; }
  void save() const { csv::writeAtomic(path_, st_.dump()); }
  static std::string after(const std::string& market, const std::string& day) {  // the session after it
    for (const auto& s : calendar::upcoming(market, day, 2))
      if (s.day > day) return s.day;
    return day;
  }
  std::vector<Ord> working(int conId, const std::string& action) {
    std::vector<Ord> r;
    for (const Ord& o : ib_.openOrders())
      if (o.ref.starts_with(mine_) && o.share.conId == conId && o.action == action && !o.dead() && o.status != "Filled") r.push_back(o);
    return r;
  }
  double filledAt(int conId, const std::string& side) {  // the average price of today's fills; 0: none
    double n = 0, value = 0;
    for (const Fill& f : ib_.fills())
      if (f.ref.starts_with(mine_) && f.share.conId == conId && f.side == side) n += f.shares, value += f.shares * f.price;
    return n > 0 ? value / n : 0;
  }
  static NewOrder inAuction(const std::string& action, double qty, const std::string& ref) { return NewOrder::of(action, "MKT", qty, 0, 0, ref, "OPG"); }
  Share contract(const std::string& ticker, bool cfd) const {
    Share s = shareOf(ticker, market_);
    if (cfd) s.secType = "CFD", s.exchange = "SMART";
    return s;
  }
  Share contract(const ojson& h, const std::string& symbol) const {  // of a share held
    Share s = contract(str(h, "ticker"), isTrue(h, "cfd"));
    s.conId = int(num(h, "conId")), s.symbol = symbol;
    return s;
  }
  double price(const Share& s) {  // the last one, in the currency itself (not pence)
    const auto q = ib_.quotes({s});
    const double last = !q.empty() && q[0].count("last") ? q[0].at("last") : NAN;
    return (last > 0 ? last : ib_.referenceClose(s)) / ib_.ticks(s).magnifier;
  }

  bool plan(const ojson& book) {
    const ojson& picks = book.at("picks");
    const std::string ticker = picks.empty() ? str(book, "probe") : str(picks[0], "ticker");
    const bool cfd = isTrue(book, "cfd");
    const Share c = ib_.qualify(contract(ticker, cfd));
    const std::string name = ticker + (cfd ? "'s CFD" : "");
    if (!c.valid()) return say(name + " not found at IBKR"), false;
    const double px = price(ib_.qualify(shareOf(ticker, market_))), qty = std::max(1.0, sharesFor({{"ticker", ticker}}, num(book, "order"), px));
    const Fate f = ib_.wouldTake(c, inAuction("BUY", qty, ref_ + "-try"));
    const bool taken = f.fate != "dead";
    const double fees = f.feeCurrency == c.currency ? 2 * f.fee / (qty * px) : NAN;  // both orders', a part of what it buys
    st_["auction"] = {{"day", today_}, {"taken", taken}, {"said", said(f.messages)}};
    if (fees >= 0) st_["auction"]["fees"] = fees;
    say(std::to_string(picks.size()) + " shares promise enough after costs; asked on " + name + ", IBKR " + (taken ? "takes" : "DOES NOT TAKE") + " orders for its opening auction" + (fees >= 0 ? std::format(", {:.2f}% for both", 100 * fees) : "") + said(f.messages));
    if (!picks.empty() && fees > num(picks[0], "cost")) return say(std::format("its test counts {:.2f}%, the spread too: TOO DEAR", 100 * num(picks[0], "cost"))), false;
    return taken;
  }

  bool buy(const ojson& book, double money, const std::set<std::string>& others) {
    const auto [session, sessions] = calendar::weekSession(market_, today_);
    if (session >= sessions) return say("the week's last session: nothing bought"), true;
    if (!isTrue(book.at("test"), "pays")) return say("its own test loses money after costs: nothing bought"), true;
    if (book.at("picks").empty()) return say("no share promises enough after its costs: nothing bought"), true;
    if (!(money > 0)) return say("no money for this market, or its buys are off: nothing bought"), true;
    if (st_.value("missed", 0) >= kMisses) return say("IBKR did not sell the last " + std::to_string(kMisses) + " in the opening auction: nothing bought"), true;
    if (!plan(book)) return false;
    const bool cfd = isTrue(book, "cfd");
    for (const Holding& h : ib_.portfolio())  // the money another book of the market has in shares
      if (h.share.currency == shareOf(str(book, "probe"), market_).currency && !isIndex(h.share)) money -= h.value != 0 && h.share.secType != "CFD" ? h.value : h.qty * h.marketPrice / pence(h.share);
    const double order = num(book, "order");
    std::size_t left = book.at("slots").get<std::size_t>();
    for (const auto& h : st_["held"]) left -= str(h, "since") == today_ && left > 0;  // bought by an earlier try
    for (const auto& p : book.at("picks")) {
      const double amount = std::min(order, money);
      if (left == 0 || amount < order / 2) break;
      const std::string ticker = str(p, "ticker");
      const Share share = ib_.qualify(shareOf(ticker, market_)), c = cfd ? ib_.qualify(contract(ticker, true)) : share;
      if (!c.valid() || !share.valid() || !calendar::shareOpen(market_, ticker, today_) || heldNow(ib_, c.conId) != 0 || st_["held"].contains(c.symbol) || others.count(c.symbol)) continue;
      const double px = price(share), qty = sharesFor(p, amount, px);
      if (qty < 1) continue;
      const Fate f = settled(ib_, ib_.place(c, NewOrder::of("BUY", "MKT", qty, 0, 0, ref_, "DAY")), 10);
      say(ticker + ": buy " + g(qty) + " at market: " + f.fate + said(f.messages));
      if (f.fate == "dead") {
        if (!f.messages.empty() && f.messages[0].starts_with("risk limits")) break;  // the account's, not the share's
        continue;
      }
      acted_ = true, --left, money -= qty * px;
      st_["held"][c.symbol] = {{"ticker", ticker}, {"cfd", cfd}, {"conId", c.conId}, {"since", today_}, {"qty", qty}, {"entry", filledAt(c.conId, "BOT")}, {"promise", p.at("promise")}, {"why", p.at("why")}};
      save();
    }
    if (!acted_) say("nothing bought");
    return true;
  }

  // Each share held: its price paid kept; one whose buy never filled forgotten. What IBKR holds of it.
  double looked(const std::string& symbol) {
    ojson& h = st_["held"][symbol];
    const int id = int(num(h, "conId"));
    if (const double paid = filledAt(id, "BOT"); paid > 0 && str(h, "since") == today_) h["entry"] = paid;
    return std::min(num(h, "qty"), heldNow(ib_, id));
  }
  std::vector<std::string> symbols() const {
    std::vector<std::string> r;
    for (const auto& [s, h] : st_["held"].items()) r.push_back(s);
    return r;
  }

  bool sell() {
    bool ok = true;
    for (const auto& s : symbols()) {
      const double qty = looked(s);
      const ojson& h = st_["held"][s];
      const int id = int(num(h, "conId"));
      if (qty <= 0) {
        if (num(h, "entry") > 0 || !working(id, "BUY").empty()) say(s + ": bought, but IBKR does not list it: NO SALE PLACED"), ok = false;
        else st_["held"].erase(s), say(s + ": its buy did not fill");
        continue;
      }
      if (const auto sales = working(id, "SELL"); !sales.empty()) {
        say(s + ": its sale waits for the opening auction");
        continue;
      }
      const Fate f = ib_.fate(ib_.place(ib_.exitShare(contract(h, s)), inAuction("SELL", qty, mine_ + str(h, "since") + "-o")), 5);
      acted_ = true, ok = ok && f.fate != "dead";
      say(s + (f.fate == "dead" ? ": NO SALE PLACED for the opening auction" : ": its sale placed for the opening auction") + said(f.messages));
    }
    return ok;
  }

  // Sold, `by` the auction, at market because the auction had missed it, or as asked.
  void sold(const std::string& s, const std::string& by) {
    const ojson h = st_["held"][s];
    const double in = num(h, "entry"), out = filledAt(int(num(h, "conId")), "SLD");
    if (by != "asked") st_["missed"] = by == "missed" ? st_.value("missed", 0) + 1 : 0;
    st_["trades"].push_back({{"ticker", h["ticker"]}, {"bought", h["since"]}, {"sold", today_}, {"in", in}, {"out", out}, {"by", by}, {"promise", h["promise"]}, {"why", h["why"]}});
    st_["held"].erase(s);
    acted_ = true;
    say(s + ": sold " + (by == "auction" ? "in the opening auction" : "at market") + (in > 0 && out > 0 ? std::format(" ({:+.2f}% from the buy, before costs)", 100 * (out / in - 1)) : ""));
  }
  // At market, its auction's sale cancelled and gone first: nothing sold twice.
  bool sellNow(const std::string& s, double qty, const std::string& by) {
    const ojson& h = st_["held"][s];
    const int id = int(num(h, "conId"));
    const auto left = freed(ib_, working(id, "SELL"), id);
    if (!left) return say(s + ": its sale not cancelled in 10 seconds, it can still fill: NOT SOLD"), false;
    if (*left <= 0) return sold(s, by), true;
    const Sale r = sellOut(ib_, contract(h, s), std::min(qty, *left), ref_ + "-x", false);
    acted_ = true;
    say(r.said);
    if (r.ok && !r.waiting) sold(s, by);
    return r.ok && !r.waiting;
  }

  bool open() {
    const auto& o = marketOpen().at(market_);
    const bool late = clock()() >= localToday(o.zone, o.hour, o.minute) + std::chrono::minutes(kPatience);
    bool ok = true, still = false;
    for (const auto& s : symbols()) {
      if (str(st_["held"][s], "since") >= today_) continue;
      const double qty = looked(s);
      if (qty <= 0) sold(s, isTrue(st_["held"][s], "missed") ? "missed" : "auction");
      else if (!late) still = true, ok = false, say(s + ": not sold by the opening auction yet");
      else st_["held"][s]["missed"] = true, ok = sellNow(s, qty, "missed") && ok;
    }
    waiting_ = still && !acted_;
    return ok;
  }

  bool now() {
    bool ok = true;
    for (const auto& s : symbols()) {
      const double qty = looked(s);
      if (qty > 0) ok = sellNow(s, qty, "asked") && ok;
      else if (working(int(num(st_["held"][s], "conId")), "BUY").empty()) st_["held"].erase(s);
    }
    return ok;
  }
};

}  // namespace bridge::nights
