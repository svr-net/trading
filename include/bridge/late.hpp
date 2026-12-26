// The last half-hour, long and short (scan/late.hpp has the signal and its test): the bridge's part. The evening's scan
// writes each US share's mean last half-hour over its last 40 sessions (svr-net/eod orders/US-late.json); at 15:30 the
// bridge reads every one's quote (its open and its price now), ranks today's move from the open (reversed) with that
// mean, buys the highest and sells the lowest short at market, each under its learnt stop and take-profit until 15:49,
// then closes what is left in the closing auction:
//   enter   15:30: the picks placed at market (no share the account already holds or the multi-day book has)
//   cover   15:31 .. 15:48, every 2 minutes: each position's stop and take-profit (one OCA group; the distances in its
//           own spread of its last half-hour, learnt by the evening's scan: stopSd, takeSd) from what its entry paid;
//           a closing-auction order (MOC, on the share's primary exchange) for whatever the day's entries still hold
//           (a late fill, a refused MOC: placed again; one that would close more than a filled limit left: replaced)
//   final   15:49, before the closing auction takes no cancel (15:50): the stops and take-profits cancelled, the
//           closing-auction orders matched to what is left
//   close   15:52 .. 15:58: the entries still working cancelled; anything no working MOC closes closed at market
//   after   from 16:05: what the day made (each pick's in and out from its fills, the commissions); anything still held
//           (a MOC that did not fill) recorded and closed at the next open
//   left    the next session from its open: what the last session left, closed at market
// Its own references (ofm-USL-<day>, its exits ofm-USL-<day>-x, its stops -xL and take-profits -xT, the next day's
// ofm-USLL-<day>) and state
// (late-US.json beside the history): no other step's references start with them, and it trades only shares no other
// step holds, so the multi-day book, the close and the leftovers never touch its positions, nor it theirs.
#pragma once

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/holds.hpp"
#include "scan/late.hpp"

namespace bridge {

class Late {
 public:
  Late(Broker& ib, std::string market, std::string today, std::filesystem::path statePath)
      : ib_(ib), market_(std::move(market)), today_(std::move(today)), path_(std::move(statePath)) {
    ref_ = "ofm-" + market_ + "L-" + today_;
    exitRef_ = ref_ + "-x";
    stopRef_ = exitRef_ + "L", takeRef_ = exitRef_ + "T";
    leftRef_ = "ofm-" + market_ + "LL-" + today_;
    try {
      st_ = ojson::parse(std::ifstream(path_));
    } catch (...) {
      st_ = ojson::object();
    }
    if (!st_.is_object()) st_ = ojson::object();
    for (const char* k : {"picks", "left"})
      if (!st_.contains(k) || !st_[k].is_object()) st_[k] = ojson::object();
    if (!st_.contains("days") || !st_["days"].is_array()) st_["days"] = ojson::array();
    if (st_.value("day", std::string()) != today_) st_["day"] = today_, st_["picks"] = ojson::object(), st_.erase("result");
  }

  // Runs the step (enter, cover, final, close, after, left); returns its summary. `book`: the evening's file (enter only);
  // `avoid`: the symbols the multi-day book holds or plans; `buys`: new positions allowed.
  std::string run(const std::string& action, const ojson& book = ojson(), const std::set<std::string>& avoid = {}, bool buys = true) {
    std::string s;
    if (action == "enter") s = enter(book, avoid, buys);
    else if (action == "cover") s = cover();
    else if (action == "final") s = finish();
    else if (action == "close") s = closeOut();
    else if (action == "after") s = after();
    else if (action == "left") s = left();
    else s = "unknown step " + action;
    save();
    return market_ + " last half-hour (" + action + "): " + s;
  }
  const std::vector<std::string>& lines() const { return lines_; }
  bool hasLeft() const { return !st_["left"].empty(); }
  const ojson& state() const { return st_; }
  // The book's shares as the desk shows them (its held rows, beside the multi-day book's): today's, under their stop
  // and take-profit until 15:49 (guarded), closed in today's closing auction (a buy sold, a short sale bought back);
  // what an earlier day left, closed at market.
  static ojson desk(const ojson& st, const std::string& today) {
    ojson out = ojson::object();
    if (!st.is_object()) return out;
    const bool limitsOn = st.value("final", std::string()) != today;
    if (st.value("day", std::string()) == today && st.contains("picks") && st["picks"].is_object())
      for (const auto& [sym, p] : st["picks"].items())
        out[sym] = {{"since", today}, {"days", 1}, {"closes", 0}, {"guarded", limitsOn && n(p, "stop") > 0},
                    {"bracketStop", n(p, "stop") > 0 ? ojson(n(p, "stop")) : ojson()}, {"bracketTake", n(p, "take") > 0 ? ojson(n(p, "take")) : ojson()},
                    {"exit", n(p, "side") < 0 ? "last half-hour, short: bought back in today's closing auction" : "last half-hour: sold in today's closing auction"}};
    if (st.contains("left") && st["left"].is_object())
      for (const auto& [sym, p] : st["left"].items())
        if (p.is_object())
          out[sym] = {{"since", p.value("day", today)}, {"qty", n(p, "qty")},
                      {"exit", "last half-hour, left from " + p.value("day", today) + (n(p, "qty") < 0 ? ": bought back at market" : ": sold at market")}};
    return out;
  }

  // The book fresh enough: its window ends at most 3 sessions before today (its mean moves little in a day; the
  // evening's 5-minute bars are sometimes not in the store yet when the scan runs).
  static bool fresh(const ojson& book, const std::string& today) {
    const std::string asOf = book.is_object() ? book.value("asOf", std::string()) : std::string();
    if (asOf.empty() || asOf >= today) return false;
    auto d = parseDay(today);
    for (int n = 0; n < 3;) {
      d -= std::chrono::days(1);
      if (std::chrono::weekday{d}.iso_encoding() < 6) ++n;
    }
    return asOf >= std::format("{:%F}", d);
  }

 private:
  Broker& ib_;
  std::string market_, today_, ref_, exitRef_, stopRef_, takeRef_, leftRef_;
  std::filesystem::path path_;
  ojson st_;
  std::vector<std::string> lines_;

  void save() {
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    const auto tmp = path_.string() + ".tmp";
    { std::ofstream(tmp) << st_.dump(1); }
    std::filesystem::rename(tmp, path_, ec);
  }
  static double n(const ojson& o, const char* k) { return o.contains(k) && o[k].is_number() ? o[k].get<double>() : 0.0; }

  std::string enter(const ojson& book, const std::set<std::string>& avoid, bool buys) {
    if (!buys) return "no new buys (config/buys.json): nothing placed";
    if (!fresh(book, today_)) return "no fresh signal file (orders/" + market_ + "-late.json from " + (book.is_object() ? book.value("asOf", std::string("?")) : std::string("?")) + "): nothing placed";
    if (!st_["picks"].empty()) return "placed already today";
    // the limits' distances, in each share's spread of its last half-hour (learnt by the evening's scan)
    st_["stopSd"] = n(book, "stopSd"), st_["takeSd"] = book.contains("takeSd") && book["takeSd"].is_number() ? book["takeSd"] : ojson();
    std::map<std::string, double> sdOf;
    const int names = int(n(book, "names"));
    const double side = n(book, "money") / 2, minPrice = book.contains("minPrice") ? n(book, "minPrice") : 50.0;
    if (names <= 0 || side <= 0) return "no names, or no money in the newest split: nothing placed";
    std::set<std::string> busy(avoid);
    for (const auto& p : ib_.positions())
      if (p.qty != 0) busy.insert(p.share.symbol);
    for (const auto& o : ib_.openOrders())
      if (!o.dead()) busy.insert(o.share.symbol);
    std::vector<late::Candidate> cands;
    std::vector<Share> shares;
    if (book.contains("shares") && book["shares"].is_array())
      for (const auto& x : book["shares"]) {
        if (!x.is_object() || !x.contains("ticker") || !x["ticker"].is_string() || !x.contains("hks") || !x["hks"].is_number()) continue;
        const std::string t = x["ticker"].get<std::string>();
        if (x.contains("sd") && x["sd"].is_number()) sdOf[t] = x["sd"].get<double>();
        const Share sh = shareOf(t, market_);
        if (!sh.valid() || busy.count(sh.symbol)) continue;
        cands.push_back({t, x["hks"].get<double>(), NAN, NAN});
        shares.push_back(sh);
      }
    const auto q = ib_.quotes(shares);
    int quoted = 0;
    for (std::size_t i = 0; i < cands.size() && i < q.size(); ++i) {
      const auto o = q[i].find("open"), l = q[i].find("last");
      if (o != q[i].end()) cands[i].open = o->second;
      if (l != q[i].end()) cands[i].last = l->second;
      if (cands[i].open > 0 && cands[i].last > 0) ++quoted;
    }
    const auto picks = late::choose(cands, names, minPrice);
    if (picks.empty())
      return std::to_string(quoted) + " of " + std::to_string(cands.size()) + " shares quoted (their open and price now): too few at $" + g(minPrice) +
             " or more for " + std::to_string(names) + " a side: nothing placed";
    int placed = 0;
    for (const auto& p : picks) {
      const Share c0 = shareOf(p.ticker, market_);
      const Share c = ib_.qualify(c0);
      double last = NAN;
      for (const auto& x : cands)
        if (x.ticker == p.ticker) last = x.last;
      if (!c.valid() || !(last > 0)) {
        lines_.push_back(p.ticker + ": not found at IBKR, not placed");
        continue;
      }
      const double qty = std::floor(side / names / last);
      if (qty < 1) continue;
      const std::string act = p.side > 0 ? "BUY" : "SELL";
      const int id = ib_.place(c, NewOrder::of(act, "MKT", qty, 0, 0, ref_, "DAY"));
      const Fate f = ib_.fate(id, 10);
      st_["picks"][c.symbol] = {{"ticker", p.ticker}, {"conId", c.conId}, {"side", p.side}, {"qty", qty}, {"last", last}, {"score", p.score}, {"move", p.move},
                                {"sd", sdOf.count(p.ticker) ? ojson(sdOf[p.ticker]) : ojson()}, {"orderId", id}, {"fate", f.fate}};
      lines_.push_back(c.symbol + ": " + (p.side > 0 ? "buy " : "sell short ") + g(qty) + " at market (today " + g(100 * p.move) + "% from the open): " + f.fate + said(f.messages));
      if (f.fate != "dead") ++placed;
    }
    const std::string covered = cover();
    return std::to_string(placed) + " of " + std::to_string(picks.size()) + " placed (" + std::to_string(quoted) + " of " + std::to_string(cands.size()) +
           " shares quoted); " + covered;
  }

  // A fill of the day's entries or of any of their exits (the closing auction's, the stops', the take-profits').
  bool dayFill(const Fill& f) const { return f.ref == ref_ || f.ref.rfind(exitRef_, 0) == 0; }
  // What the day's entries hold now, by share (bought: more than 0, sold short: less), net of their exits' fills.
  std::map<int, double> held(std::map<int, Share>& shares) {
    std::map<int, double> net;
    for (const auto& f : ib_.fills()) {
      if (!dayFill(f)) continue;
      net[f.share.conId] += f.side == "BOT" ? f.shares : -f.shares;
      shares[f.share.conId] = f.share;
    }
    return net;
  }
  // The working exits' cover by share: a working sale covers a long (less than 0), a working buy a short.
  std::map<int, double> working() {
    std::map<int, double> w;
    for (const auto& o : ib_.openOrders()) {
      if (o.ref != exitRef_ || o.dead()) continue;
      const double rest = o.remaining > 0 ? o.remaining : o.qty - o.filled;
      w[o.share.conId] += o.action == "SELL" ? -rest : rest;
    }
    return w;
  }
  // An exit for what is still open of the share: a closing-auction order (atClose false), else at market.
  std::string exitOne(const Share& s, double open, bool atMarket) {
    const Share c = ib_.exitShare(s);
    if (!c.valid()) return s.symbol + ": not found at IBKR, NOT CLOSED";
    const std::string act = open > 0 ? "SELL" : "BUY";
    const int id = ib_.place(atMarket ? c : c.auctionRoute(), NewOrder::of(act, atMarket ? "MKT" : "MOC", std::fabs(open), 0, 0, exitRef_, "DAY"));
    const Fate f = ib_.fate(id, atMarket ? 15 : 5);
    return c.symbol + ": " + (act == "SELL" ? "sell " : "buy back ") + g(std::fabs(open)) + (atMarket ? " at market" : " in the closing auction") + ": " + f.fate + said(f.messages);
  }

  // The closing-auction orders matched to what each share holds now: one that would close more than is held (a stop
  // or a take-profit filled) cancelled; what no working one closes, a closing-auction order placed for. How many placed.
  int matchAuction() {
    std::map<int, Share> shares;
    const auto net = held(shares);
    auto w = working();
    bool cancelled = false;
    for (const auto& [id, cov] : w) {
      const double q = net.count(id) ? net.at(id) : 0.0;
      if (cov == 0 || (q != 0 && (q > 0) == (cov < 0) && std::fabs(cov) <= std::fabs(q) + 1e-9)) continue;
      for (const auto& o : ib_.openOrders())
        if (o.ref == exitRef_ && o.share.conId == id && !o.dead()) ib_.cancel(o.orderId);
      lines_.push_back(shares[id].symbol + ": its closing-auction order would close " + g(std::fabs(cov)) + " of " + g(std::fabs(q)) + " held: cancelled");
      cancelled = true;
    }
    if (cancelled) ib_.sleep(2), w = working();
    int placed = 0;
    for (const auto& [id, q] : net) {
      if (q == 0) continue;
      const double rest = q + (w.count(id) ? w.at(id) : 0.0);
      if (rest == 0 || (q > 0) != (rest > 0)) continue;  // closed by working exits (never more than it holds)
      lines_.push_back(exitOne(shares[id], rest, false));
      ++placed;
    }
    return placed;
  }
  // Each position's stop and take-profit at IBKR: from what its entry paid, at its learnt distances in its own spread,
  // one OCA group for the day; one for another quantity than held placed again. How many placed.
  int limits() {
    if (!(n(st_, "stopSd") > 0)) {
      lines_.push_back("NO STOP: the signal file has no learnt stop distance");
      return 0;
    }
    std::map<int, Share> shares;
    const auto net = held(shares);
    std::map<int, double> paid, bought;  // the entries' fills: value and shares, by share
    for (const auto& f : ib_.fills())
      if (f.ref == ref_) paid[f.share.conId] += f.shares * f.price, bought[f.share.conId] += f.shares;
    const auto open = ib_.openOrders();
    int placed = 0;
    for (const auto& [id, q] : net) {
      const std::string sym = shares[id].symbol;
      std::vector<const Ord*> lim;
      for (const auto& o : open)
        if ((o.ref == stopRef_ || o.ref == takeRef_) && o.share.conId == id && !o.dead() && o.status != "Filled") lim.push_back(&o);
      const auto rest = [](const Ord* o) { return o->remaining > 0 ? o->remaining : o->qty - o->filled; };
      bool fits = !lim.empty();
      for (const Ord* o : lim) fits = fits && std::fabs(rest(o) - std::fabs(q)) < 1e-9;
      if (fits || q == 0) {
        if (q == 0)
          for (const Ord* o : lim) ib_.cancel(o->orderId);
        continue;
      }
      for (const Ord* o : lim) ib_.cancel(o->orderId);
      if (!lim.empty()) ib_.sleep(1);
      ojson& p = st_["picks"][sym];
      const double sd = n(p, "sd"), entry = bought[id] > 0 ? paid[id] / bought[id] : 0.0, side = q > 0 ? 1.0 : -1.0;
      const Share c = ib_.exitShare(shares[id]);
      if (!(sd > 0) || !(entry > 0) || !c.valid()) {
        lines_.push_back(sym + ": NO STOP placed (" + (!(sd > 0) ? "no spread of its last half-hour" : !(entry > 0) ? "no entry price" : "not found at IBKR") + ")");
        continue;
      }
      const Ticks t = ib_.ticks(c);
      const double stop0 = entry * (1 - side * n(st_, "stopSd") * sd), stop = roundTo(stop0, t.at(stop0), side > 0 ? "down" : "up");
      const double take0 = st_["takeSd"].is_number() ? entry * (1 + side * st_["takeSd"].get<double>() * sd) : 0.0;
      const double take = take0 > 0 ? roundTo(take0, t.at(take0), side > 0 ? "up" : "down") : 0.0;
      const std::string act = side > 0 ? "SELL" : "BUY", group = stopRef_ + "-" + sym;
      const Fate fs = ib_.fate(ib_.place(c, NewOrder::of(act, "STP", std::fabs(q), 0, stop, stopRef_, "DAY").oca(group)), 5);
      std::string msg = sym + ": stop " + g(stop) + said(fs.messages) + " (" + fs.fate + ")";
      if (fs.fate != "dead") p["stop"] = stop, ++placed;
      if (take > 0) {
        const Fate ft = ib_.fate(ib_.place(c, NewOrder::of(act, "LMT", std::fabs(q), take, 0, takeRef_, "DAY").oca(group)), 5);
        msg += ", take-profit " + g(take) + said(ft.messages) + " (" + ft.fate + ")";
        if (ft.fate != "dead") p["take"] = take;
      }
      lines_.push_back(msg + ", from " + g(entry) + " paid");
    }
    return placed;
  }

  std::string cover() {
    std::map<int, Share> shares;
    int open = 0;
    for (const auto& [id, q] : held(shares)) open += q != 0;
    const int lim = st_.value("final", std::string()) == today_ ? 0 : limits();
    const int n1 = matchAuction();
    return std::to_string(open) + " held, " + std::to_string(lim) + " stop" + (lim == 1 ? "" : "s") + " placed, " + std::to_string(n1) + " closing-auction order" +
           (n1 == 1 ? "" : "s") + " placed";
  }

  // 15:49: the stops and take-profits cancelled (the closing auction takes no cancel after 15:50: nothing may sell
  // twice), the closing-auction orders matched to what is left.
  std::string finish() {
    int k = 0;
    for (const auto& o : ib_.openOrders())
      if ((o.ref == stopRef_ || o.ref == takeRef_) && !o.dead() && o.status != "Filled") ib_.cancel(o.orderId), ++k;
    if (k) ib_.sleep(2);
    st_["final"] = today_;
    const int n1 = matchAuction();
    return std::to_string(k) + " stop and take-profit order" + (k == 1 ? "" : "s") + " cancelled, " + std::to_string(n1) + " closing-auction order" + (n1 == 1 ? "" : "s") + " placed";
  }

  std::string closeOut() {
    for (const auto& o : ib_.openOrders())
      if ((o.ref == ref_ || o.ref == stopRef_ || o.ref == takeRef_) && !o.dead() && o.status != "Filled") {
        ib_.cancel(o.orderId);
        lines_.push_back(o.share.symbol + (o.ref == ref_ ? ": the entry still working, cancelled" : ": its stop or take-profit still working, cancelled"));
      }
    ib_.sleep(2);
    std::map<int, Share> shares;
    const auto net = held(shares);
    const auto w = working();
    int n1 = 0;
    for (const auto& [id, q] : net) {
      const double rest = q + (w.count(id) ? w.at(id) : 0.0);
      if (q == 0 || rest == 0 || (q > 0) != (rest > 0)) continue;
      lines_.push_back(exitOne(shares[id], rest, true) + " (no working closing-auction order)");
      ++n1;
    }
    return std::to_string(n1) + " closed at market before the close";
  }

  std::string after() {
    std::map<int, Share> shares;
    std::map<int, double> net, in, out, comm;
    for (const auto& f : ib_.fills()) {
      if (!dayFill(f)) continue;
      net[f.share.conId] += f.side == "BOT" ? f.shares : -f.shares;
      shares[f.share.conId] = f.share;
      (f.side == "BOT" ? in : out)[f.share.conId] += f.shares * f.price;
      comm[f.share.conId] += std::isfinite(f.commission) && std::fabs(f.commission) < 1e9 ? f.commission : 0.0;
    }
    double pnl = 0, fees = 0, gross = 0;
    int closed = 0;
    ojson res = ojson::array();
    for (const auto& [id, q] : net) {
      const Share& s = shares[id];
      if (q != 0) {
        st_["left"][s.symbol] = {{"conId", id}, {"qty", q}, {"day", today_}};
        lines_.push_back(s.symbol + ": NOT FLAT after the close, " + (q > 0 ? "long " : "short ") + g(std::fabs(q)) + ": closed at the next open");
        continue;
      }
      ++closed;
      const double p = out[id] - in[id];
      pnl += p - comm[id], fees += comm[id], gross += in[id];
      res.push_back({{"symbol", s.symbol}, {"made", p - comm[id]}, {"commission", comm[id]}, {"in", in[id]}});
    }
    if (net.empty()) return "nothing traded today";
    const ojson day = {{"date", today_}, {"closed", closed}, {"left", int(net.size()) - closed}, {"made", pnl}, {"commission", fees}, {"traded", gross}, {"trades", res}};
    st_["result"] = day;
    auto& days = st_["days"];
    for (std::size_t i = 0; i < days.size(); ++i)
      if (days[i].is_object() && days[i].value("date", std::string()) == today_) days.erase(days.begin() + long(i)), --i;
    days.push_back(day);
    while (days.size() > 250) days.erase(days.begin());
    return std::to_string(closed) + " closed in the day, made " + g(pnl) + " after " + g(fees) + " commission" +
           (closed == int(net.size()) ? "; flat" : "; " + std::to_string(int(net.size()) - closed) + " NOT FLAT");
  }

  std::string left() {
    auto& lf = st_["left"];
    if (lf.empty()) return "nothing left from the last session";
    std::map<int, Position> pos;
    for (const auto& p : ib_.positions()) pos[p.share.conId] = p;
    int done = 0;
    for (const auto& sym : [&] {
           std::vector<std::string> k;
           for (const auto& [x, v] : lf.items()) k.push_back(x);
           return k;
         }()) {
      const ojson& v = lf[sym];
      const int id = int(n(v, "conId"));
      const double q = n(v, "qty");
      const auto it = pos.find(id);
      const double now = it == pos.end() ? 0.0 : it->second.qty;
      // closed already (the account no longer holds it that way): nothing to do
      if (q == 0 || now == 0 || (q > 0) != (now > 0)) {
        lines_.push_back(sym + ": no longer held");
        lf.erase(sym);
        ++done;
        continue;
      }
      bool waiting = false;
      for (const auto& o : ib_.openOrders()) waiting = waiting || (o.ref == leftRef_ && o.share.conId == id && !o.dead());
      if (waiting) {
        lines_.push_back(sym + ": its sale at market is waiting");
        continue;
      }
      const double qty = std::min(std::fabs(q), std::fabs(now));
      const Share c = ib_.exitShare(it->second.share);
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR, NOT CLOSED");
        continue;
      }
      const int oid = ib_.place(c, NewOrder::of(q > 0 ? "SELL" : "BUY", "MKT", qty, 0, 0, leftRef_, "DAY"));
      const Fate f = ib_.fate(oid, 15);
      lines_.push_back(sym + ": " + (q > 0 ? "sell " : "buy back ") + g(qty) + " left from " + v.value("day", std::string("?")) + " at market: " + f.fate + said(f.messages));
      if (f.fate == "filled") lf.erase(sym), ++done;
    }
    return std::to_string(done) + " closed, " + std::to_string(lf.size()) + " still left";
  }
};

}  // namespace bridge
