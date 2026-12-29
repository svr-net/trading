// Weekly momentum, long only: the bridge's part. Stopped on 29 Dec 2026 (no ranking is written and it has no money, so
// nothing more is bought); the last week's shares are guarded and sold as before. The evening's scan ranked every US
// share by its gain from 126 to 21 sessions back (svr-net/eod orders/US-momentum.json); on the week's first session at
// 10:00 New York (never at the open, nor in an auction) the bridge buys the top 10 at equal weights at market, holds
// them through the week under their learnt take-profit and stop, and sells what is left in the closing auction of the
// week's last session (a Friday, or the session before a Friday holiday; the 13:00 close of an early-closing day):
// never held over a weekend.
//   enter   the week's first session, 10:00: the top names bought at market (no share the account holds or has an
//           order for, none the multi-day book holds or plans), each the money's equal part at its price now
//   fills   the same day: what each bought filled, at what price and commission (IBKR gives a day's fills that day
//           only: kept in the state for the week's result)
//   guard   every 5 minutes through the week until 30 minutes before its last close: each held pick's take-profit and
//           stop at IBKR, at the levels the engine's 5-minute rescan learns for it (held from now to the week's close;
//           the multi-day book's rescan asks, holds.hpp setGuarded): placed once learnt (one OCA group, GTC), the
//           take-profit moved to each newly learnt level but never under the price paid and its costs, the stop only ever
//           up; what they sell kept for the week's result
//   cover   the week's last session, 29 to 12 minutes before its close, every 2 minutes: the take-profits and stops
//           cancelled, then a closing-auction order (MOC, on the share's primary exchange) for what each still holds
//           that no working one sells yet
//   close   8 to 2 minutes before the close: anything no working closing-auction order sells, sold at market
//   after   from 5 minutes after the close: the week's result (each share's buy from the state, its sale from the
//           day's fills, the commissions); anything still held noted and sold at the next open
//   left    the next session from its open: what an earlier week left, sold at market
// Tested on the store's US bars (bridge's rule: Monday 10:00 to Friday's close, 6-1 momentum, 10 shares, nothing
// tuned on the held-back year): Dec 2025 - Dec 2026 +5.2% a year after costs (Sharpe 0.34) against -4.7% for every
// eligible share held the same way, above 80 of 100 random 10-share books; Sep 2024 - Nov 2025 +34.1% (Sharpe 0.91).
// Its own references (ofm-USM-<week's first session>, its sales ofm-USM-<week>-x, its take-profits -xT and stops -xL,
// the leftovers' ofm-USMM-<day>) and
// state (momentum-US.json beside the history); the leftovers and flat steps leave its shares alone.
#pragma once

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/calendar.hpp"
#include "bridge/holds.hpp"

namespace bridge {

class Momentum {
 public:
  Momentum(Broker& ib, std::string market, std::string today, std::filesystem::path statePath)
      : ib_(ib), market_(std::move(market)), today_(std::move(today)), path_(std::move(statePath)) {
    week_ = calendar::weekFirst(market_, today_);
    if (week_.empty()) week_ = today_;
    ref_ = "ofm-" + market_ + "M-" + week_;
    exitRef_ = ref_ + "-x";
    takeRef_ = exitRef_ + "T", stopRef_ = exitRef_ + "L";
    leftRef_ = "ofm-" + market_ + "MM-" + today_;
    try {
      st_ = ojson::parse(std::ifstream(path_));
    } catch (...) {
      st_ = ojson::object();
    }
    if (!st_.is_object()) st_ = ojson::object();
    for (const char* k : {"picks", "left", "sales"})
      if (!st_.contains(k) || !st_[k].is_object()) st_[k] = ojson::object();
    if (!st_.contains("weeks") || !st_["weeks"].is_array()) st_["weeks"] = ojson::array();
    if (st_.value("week", std::string()) != week_) {
      // a new week: what an earlier week bought and never settled (its result step missed) sold at the next chance
      if (!st_.value("settled", false))
        for (const auto& [sym, p] : st_["picks"].items())
          if (n(p, "filled") > 0) st_["left"][sym] = {{"conId", n(p, "conId")}, {"qty", n(p, "filled")}, {"day", st_.value("week", std::string("?"))}};
      st_["week"] = week_, st_["picks"] = ojson::object(), st_["sales"] = ojson::object(), st_["seen"] = ojson::array(), st_["settled"] = false;
      st_.erase("result");
    }
  }

  // Runs the step (enter, fills, guard, cover, close, after, left); returns its summary. `book`: the evening's ranking
  // (enter), the rescan's learnt levels by symbol (guard); `avoid`: the symbols the multi-day book holds or plans; `buys`:
  // new positions allowed.
  std::string run(const std::string& action, const ojson& book = ojson(), const std::set<std::string>& avoid = {}, bool buys = true) {
    if (st_["picks"].empty() && today_ == week_) recover();
    std::string s;
    if (action == "enter") s = enter(book, avoid, buys);
    else if (action == "fills") s = fills();
    else if (action == "guard") s = guard(book);
    else if (action == "cover") s = cover();
    else if (action == "close") s = closeOut();
    else if (action == "after") s = after();
    else if (action == "left") s = left();
    else s = "unknown step " + action;
    save();
    return market_ + " weekly momentum (" + action + "): " + s;
  }
  const std::vector<std::string>& lines() const { return lines_; }
  bool hasLeft() const { return !st_["left"].empty(); }
  bool entered() const { return !st_["picks"].empty(); }
  // Every share it holds or may hold (this week's picks, what is left): the other steps leave them alone.
  std::set<std::string> symbols() const {
    std::set<std::string> s;
    for (const char* k : {"picks", "left"})
      for (const auto& [sym, v] : st_[k].items()) s.insert(sym);
    return s;
  }
  const ojson& state() const { return st_; }
  // The week's picks held, each with the sessions it may still be held (today's included): the positions whose limits
  // the multi-day book's 5-minute rescan learns (holds.hpp setGuarded). None from an earlier week (its shares are left).
  static std::map<std::string, long long> guarded(const ojson& st, const std::string& market, const std::string& today) {
    std::map<std::string, long long> out;
    if (!st.is_object() || st.value("week", std::string()) != calendar::weekFirst(market, today) || !st.contains("picks") || !st["picks"].is_object()) return out;
    const auto [k, all] = calendar::weekSession(market, today);
    for (const auto& [sym, p] : st["picks"].items())
      if (n(p, "filled") > 0) out[sym] = std::max(1, all - k + 1);
    return out;
  }
  // The book's shares as the desk shows them (its held rows, beside the multi-day book's): the week's buys since its first
  // session, at the price paid, sold at the close of its last session; what an earlier week left, sold at market.
  static ojson desk(const ojson& st, const std::string& market, const std::string& today) {
    ojson out = ojson::object();
    if (!st.is_object()) return out;
    const std::string week = st.value("week", today);
    const auto [k, all] = calendar::weekSession(market, today);
    if (st.contains("picks") && st["picks"].is_object())
      for (const auto& [sym, p] : st["picks"].items())
        if (n(p, "filled") > 0)
          out[sym] = {{"since", week}, {"days", all}, {"closes", k - 1}, {"qty", n(p, "filled")}, {"entry", n(p, "value") / n(p, "filled")},
                      {"bracketTake", n(p, "take") > 0 ? ojson(n(p, "take")) : ojson()}, {"bracketStop", n(p, "stop") > 0 ? ojson(n(p, "stop")) : ojson()},
                      {"guarded", true}, {"exit", "weekly momentum: sold at the close of " + calendar::weekLast(market, week)}};
    if (st.contains("left") && st["left"].is_object())
      for (const auto& [sym, p] : st["left"].items())
        if (p.is_object())
          out[sym] = {{"since", p.value("day", week)}, {"qty", n(p, "qty")}, {"exit", "weekly momentum, left from " + p.value("day", std::string("an earlier week")) + ": sold at market"}};
    return out;
  }

  // The ranking fresh enough: from one of the 3 sessions before today (it moves little in a few days; the evening's
  // scan may miss a day).
  static bool fresh(const ojson& book, const std::string& market, const std::string& today) {
    const std::string asOf = book.is_object() ? book.value("asOf", std::string()) : std::string();
    if (asOf.empty() || asOf >= today) return false;
    std::string d = today;
    for (int i = 0; i < 3; ++i) d = calendar::previousSession(market, d);
    return asOf >= d;
  }

 private:
  Broker& ib_;
  std::string market_, today_, week_, ref_, exitRef_, takeRef_, stopRef_, leftRef_;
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
  static double n(const ojson& o, const char* k) { return o.is_object() && o.contains(k) && o[k].is_number() ? o[k].get<double>() : 0.0; }
  static double commissionOf(const Fill& f) { return std::isfinite(f.commission) && std::fabs(f.commission) < 1e9 ? f.commission : 0.0; }

  std::string enter(const ojson& book, const std::set<std::string>& avoid, bool buys) {
    if (today_ != week_) return "not the week's first session (" + week_ + "): nothing placed";
    if (!buys) return "no new buys (config/buys.json): nothing placed";
    if (!fresh(book, market_, today_))
      return "no fresh ranking (orders/" + market_ + "-momentum.json from " + (book.is_object() ? book.value("asOf", std::string("?")) : std::string("?")) + "): nothing placed";
    if (!st_["picks"].empty()) return "placed already this week";
    const int names = int(n(book, "names"));
    const double money = n(book, "money"), minPrice = 5.0;
    if (names <= 0 || money <= 0) return "no names, or no money in the newest split: nothing placed";
    std::set<std::string> busy(avoid);
    for (const auto& p : ib_.positions())
      if (p.qty != 0) busy.insert(p.share.symbol);
    for (const auto& o : ib_.openOrders())
      if (!o.dead()) busy.insert(o.share.symbol);
    for (const auto& [sym, v] : st_["left"].items()) busy.insert(sym);
    // the ranking's order: the first `names` with a price now; up to twice that many asked for their quote
    std::vector<std::pair<std::string, double>> cands;
    std::vector<Share> shares;
    if (book.contains("ranked") && book["ranked"].is_array())
      for (const auto& x : book["ranked"]) {
        if (int(cands.size()) >= 2 * names) break;
        if (!x.is_object() || !x.contains("ticker") || !x["ticker"].is_string()) continue;
        const std::string t = x["ticker"].get<std::string>();
        const Share sh = shareOf(t, market_);
        if (!sh.valid() || busy.count(sh.symbol)) continue;
        cands.push_back({t, n(x, "mom")});
        shares.push_back(sh);
      }
    if (cands.empty()) return "no share of the ranking free to buy: nothing placed";
    const auto q = ib_.quotes(shares);
    int placed = 0, tried = 0;
    for (std::size_t i = 0; i < cands.size() && tried < names; ++i) {
      double last = NAN;
      if (i < q.size())
        if (const auto l = q[i].find("last"); l != q[i].end()) last = l->second;
      if (!(last >= minPrice)) continue;
      const Share c = ib_.qualify(shares[i]);
      if (!c.valid()) {
        lines_.push_back(cands[i].first + ": not found at IBKR, not placed");
        continue;
      }
      const double qty = std::floor(money / names / last);
      if (qty < 1) continue;
      ++tried;
      const int id = ib_.place(c, NewOrder::of("BUY", "MKT", qty, 0, 0, ref_, "DAY"));
      const Fate f = ib_.fate(id, 10);
      st_["picks"][c.symbol] = {{"ticker", cands[i].first}, {"conId", c.conId}, {"qty", qty}, {"last", last}, {"mom", cands[i].second}, {"orderId", id}, {"fate", f.fate},
                                {"filled", 0.0}, {"value", 0.0}, {"commission", 0.0}};
      lines_.push_back(c.symbol + ": buy " + g(qty) + " at market (6-1 momentum " + g(100 * cands[i].second) + "%): " + f.fate + said(f.messages));
      if (f.fate != "dead") ++placed;
    }
    if (tried == 0) return "no quote at $" + g(minPrice) + " or more for any of " + std::to_string(cands.size()) + " shares: nothing placed";
    return std::to_string(placed) + " of " + std::to_string(tried) + " placed; " + fills();
  }

  // The week's picks rebuilt from IBKR on its first session when the state lost them (21 Dec: the bridge kept no state
  // of this book between its runs; its Friday sale would have found nothing to sell): its buys under the week's
  // reference, any still working and those filled (IBKR gives a day's fills that day only).
  void recover() {
    ojson& picks = st_["picks"];
    const auto add = [&](const Share& s) -> ojson& {
      if (!picks.contains(s.symbol))
        picks[s.symbol] = {{"ticker", tickerOf(s, market_)}, {"conId", s.conId}, {"qty", 0.0}, {"filled", 0.0}, {"value", 0.0}, {"commission", 0.0}, {"recovered", today_}};
      return picks[s.symbol];
    };
    for (const auto& o : ib_.openOrders())
      if (o.ref == ref_ && o.action == "BUY" && !o.dead()) add(o.share)["qty"] = o.qty;
    for (const auto& f : ib_.fills())
      if (f.ref == ref_ && f.side == "BOT") {
        ojson& p = add(f.share);
        p["filled"] = n(p, "filled") + f.shares, p["value"] = n(p, "value") + f.shares * f.price, p["commission"] = n(p, "commission") + commissionOf(f);
      }
    if (picks.empty()) return;
    std::string list;
    for (auto& [sym, p] : picks.items()) {
      if (n(p, "qty") < n(p, "filled")) p["qty"] = n(p, "filled");
      list += (list.empty() ? "" : ", ") + sym;
    }
    lines_.push_back("the week's picks rebuilt from IBKR (the state had lost them): " + list);
  }

  // The entries' fills today (by share): filled, value, commission into the picks; the day's sales kept (after the close
  // too: a stop or a take-profit that fills after the session's last check).
  std::string fills() {
    recordSales();
    std::map<int, double> qty, val, com;
    for (const auto& f : ib_.fills()) {
      if (f.ref != ref_ || f.side != "BOT") continue;
      qty[f.share.conId] += f.shares, val[f.share.conId] += f.shares * f.price, com[f.share.conId] += commissionOf(f);
    }
    if (today_ != week_) return "not the week's first session: its fills are kept from then";
    int full = 0, part = 0;
    for (auto& [sym, p] : st_["picks"].items()) {
      const int id = int(n(p, "conId"));
      if (!qty.count(id)) continue;
      p["filled"] = qty[id], p["value"] = val[id], p["commission"] = com[id];
      (qty[id] >= n(p, "qty") ? full : part)++;
    }
    int working = 0;
    for (const auto& o : ib_.openOrders()) working += o.ref == ref_ && !o.dead() && o.status != "Filled";
    return std::to_string(full) + " filled, " + std::to_string(part) + " in part, " + std::to_string(working) + " still working";
  }

  // What each pick holds now (never more than its buy: the account held none of it before), by share.
  std::map<int, std::pair<Share, double>> held() {
    std::map<int, double> qtyOf;
    for (const auto& [sym, p] : st_["picks"].items()) qtyOf[int(n(p, "conId"))] = n(p, "qty");
    std::map<int, std::pair<Share, double>> out;
    for (const auto& p : ib_.positions())
      if (p.qty > 0 && qtyOf.count(p.share.conId)) out[p.share.conId] = {p.share, std::min(p.qty, qtyOf[p.share.conId])};
    return out;
  }
  std::map<int, double> working() {
    std::map<int, double> w;
    for (const auto& o : ib_.openOrders())
      if (o.ref == exitRef_ && !o.dead() && o.action == "SELL") w[o.share.conId] += o.remaining > 0 ? o.remaining : o.qty - o.filled;
    return w;
  }
  std::string sellOne(const Share& s, double qty, bool atMarket) {
    const Share c = ib_.exitShare(s);
    if (!c.valid()) return s.symbol + ": not found at IBKR, NOT SOLD";
    const int id = ib_.place(atMarket ? c : c.auctionRoute(), NewOrder::of("SELL", atMarket ? "MKT" : "MOC", qty, 0, 0, exitRef_, "DAY"));
    const Fate f = ib_.fate(id, atMarket ? 15 : 5);
    return c.symbol + ": sell " + g(qty) + (atMarket ? " at market" : " in the closing auction") + ": " + f.fate + said(f.messages);
  }

  // Each held pick's take-profit and stop at IBKR at its levels learnt by the 5-minute rescan (`levels`: symbol -> take,
  // stop and the price they were learnt from, in IBKR's prices): placed once learnt, as one OCA group good till
  // cancelled (a held position's protection works overnight too); the take-profit at each newly learnt level (never
  // under the price paid and its costs: paysOver), the stop only ever up (never loosened); a bracket for another quantity
  // than held placed again whole. The stop is learnt from the price now, so it is measured from the price paid too: never
  // further under it than the learnt distance, and a pick already that far under (a loss taken before its limits were
  // learnt, or a gap) sold at market now.
  std::string guard(const ojson& levels) {
    recordSales();
    const auto h = held();
    const auto open = ib_.openOrders();
    const auto selling = working();
    int placed = 0, moved = 0, stuck = 0, bare = 0, sold = 0;
    for (const auto& [id, sq] : h) {
      const Share& s = sq.first;
      const double qty = sq.second;
      const std::string sym = s.symbol;
      if (selling.count(id) && selling.at(id) >= qty - 1e-9) continue;  // being sold already, at market
      const ojson lv = levels.is_object() && levels.contains(sym) ? levels[sym] : ojson();
      double wantStop = n(lv, "stop");
      const double at = n(lv, "close");
      ojson& p = st_["picks"][sym];
      const double paid = n(p, "filled") > 0 ? n(p, "value") / n(p, "filled") : 0.0;
      const double costs = paid > 0 ? 2 * n(p, "commission") / n(p, "value") : 0.0;  // the sale's commission as the buy's
      const double wantTake = n(lv, "take") > 0 ? std::max(n(lv, "take"), paysOver(paid, costs)) : 0.0;
      if (wantStop > 0 && at > 0 && paid > 0) {
        const double fromPaid = paid * wantStop / at;
        if (at <= fromPaid) {
          for (const auto& o : open)
            if (o.share.conId == id && (o.ref == stopRef_ || o.ref == takeRef_) && !o.dead() && o.status != "Filled") ib_.cancel(o.orderId);
          ib_.sleep(1);
          lines_.push_back(sym + ": " + g(100 * (at / paid - 1)) + "% from the price paid, past its learnt stop measured from there (" + g(fromPaid) +
                           "): " + sellOne(s, qty, true));
          ++sold;
          continue;
        }
        wantStop = std::max(wantStop, fromPaid);
      }
      const Ord* stop = nullptr;
      const Ord* take = nullptr;
      for (const auto& o : open)
        if (o.share.conId == id && o.action == "SELL" && !o.dead() && o.status != "Filled") {
          if (o.ref == stopRef_) stop = &o;
          if (o.ref == takeRef_) take = &o;
        }
      const auto rest = [](const Ord* o) { return o->remaining > 0 ? o->remaining : o->qty - o->filled; };
      if ((stop && std::fabs(rest(stop) - qty) > 1e-9) || (take && std::fabs(rest(take) - qty) > 1e-9)) {
        for (const Ord* o : {stop, take})
          if (o) ib_.cancel(o->orderId);
        lines_.push_back(sym + ": its take-profit and stop were for " + g(stop ? rest(stop) : rest(take)) + " of " + g(qty) + " held: placed again");
        stop = take = nullptr;
        ib_.sleep(1);
      }
      if (!stop && !(wantStop > 0)) {
        lines_.push_back(sym + ": NO STOP yet: the 5-minute rescan has not learnt its levels");
        ++bare;
        continue;
      }
      const Share c = ib_.exitShare(s);
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR, NO STOP placed");
        ++bare;
        continue;
      }
      const Ticks t = ib_.ticks(c);
      const double sl = wantStop > 0 ? roundTo(wantStop, t.at(wantStop), "down") : 0.0, tk = wantTake > 0 ? roundTo(wantTake, t.at(wantTake), "up") : 0.0;
      if (!stop) {
        const std::string group = exitRef_ + "G-" + sym + "-" + today_;
        const Fate fs = ib_.fate(ib_.place(c, NewOrder::of("SELL", "STP", qty, 0, sl, stopRef_, "GTC").oca(group)), 5);
        std::string msg = sym + ": stop " + g(sl) + " placed (learnt by the 5-minute rescan): " + fs.fate + said(fs.messages);
        if (fs.fate != "dead") p["stop"] = sl;
        if (tk > 0) {
          const Fate ft = ib_.fate(ib_.place(c, NewOrder::of("SELL", "LMT", qty, tk, 0, takeRef_, "GTC").oca(group)), 5);
          msg += "; take-profit " + g(tk) + ": " + ft.fate + said(ft.messages);
          if (ft.fate != "dead") p["take"] = tk;
        }
        lines_.push_back(msg);
        fs.fate == "dead" ? ++bare : ++placed;
        continue;
      }
      p["stop"] = stop->aux;
      const auto moveTo = [&](const Ord& o, double limit, double aux, const char* what) {
        const bool ok = ib_.modify(o, limit, aux);
        lines_.push_back(sym + ": its " + what + " " + g(aux > 0 ? o.aux : o.limit) + " -> " + g(aux > 0 ? aux : limit) +
                         (ok ? " (the rescan's)" : " NOT moved: IBKR's order not changeable from this connection"));
        ok ? ++moved : ++stuck;
        return ok;
      };
      if (sl > stop->aux + 1e-9 && moveTo(*stop, 0, sl, "stop")) p["stop"] = sl;
      if (!(tk > 0)) continue;
      if (!take) {
        const Fate ft = ib_.fate(ib_.place(c, NewOrder::of("SELL", "LMT", qty, tk, 0, takeRef_, "GTC").oca(stop->ocaGroup)), 5);
        lines_.push_back(sym + ": take-profit " + g(tk) + " placed (the rescan's): " + ft.fate + said(ft.messages));
        if (ft.fate != "dead") p["take"] = tk, ++moved;
        continue;
      }
      p["take"] = take->limit;
      if (std::fabs(tk - take->limit) > 1e-9 && moveTo(*take, tk, 0, "take-profit")) p["take"] = tk;
    }
    return std::to_string(h.size()) + " held: " + std::to_string(placed) + " take-profit and stop placed, " + std::to_string(moved) + " level" + (moved == 1 ? "" : "s") +
           " moved" + (stuck ? ", " + std::to_string(stuck) + " NOT moved" : "") + (sold ? ", " + std::to_string(sold) + " sold past its stop from the price paid" : "") +
           (bare ? ", " + std::to_string(bare) + " with NO STOP" : "");
  }
  // The take-profits and stops cancelled (before the week's closing sale: nothing sold twice); how many.
  int cancelBracket() {
    int k = 0;
    for (const auto& o : ib_.openOrders())
      if ((o.ref == stopRef_ || o.ref == takeRef_) && !o.dead() && o.status != "Filled") ib_.cancel(o.orderId), ++k;
    if (k) ib_.sleep(2);
    return k;
  }
  // What a stop, a take-profit or a sale of the week's sold, kept by the day it is first listed for the week's result:
  // each of IBKR's fills once, by its execution id (IBKR lists a day's fills that day only, and a fill after the close on
  // the next day too: 22 Dec, the day's list put in its day's place missed BRZE's sale at the close and CRL's after it).
  void recordSales() {
    const auto all = ib_.fills();
    if (!st_.contains("seen") || !st_["seen"].is_array()) {
      // a state from before the ids (23 Dec): the fills listed now that the day's sales hold already, up to their quantity
      st_["seen"] = ojson::array();
      std::map<std::string, double> kept;
      if (st_["sales"].contains(today_))
        for (const auto& [sym, x] : st_["sales"][today_].items()) kept[sym] = n(x, "qty");
      for (const auto& f : all)
        if (f.side == "SLD" && f.ref.rfind(exitRef_, 0) == 0 && kept[f.share.symbol] >= f.shares - 1e-9)
          kept[f.share.symbol] -= f.shares, st_["seen"].push_back(f.execId);
    }
    std::set<std::string> seen;
    for (const auto& id : st_["seen"])
      if (id.is_string()) seen.insert(id.get<std::string>());
    for (const auto& f : all) {
      if (f.side != "SLD" || f.ref.rfind(exitRef_, 0) != 0 || f.execId.empty() || !seen.insert(f.execId).second) continue;
      ojson& x = st_["sales"][today_][f.share.symbol];
      x["conId"] = f.share.conId, x["qty"] = n(x, "qty") + f.shares, x["value"] = n(x, "value") + f.shares * f.price, x["commission"] = n(x, "commission") + commissionOf(f);
      st_["seen"].push_back(f.execId);
      // when and by which order: the evidence for a fill outside the session's hours
      lines_.push_back(f.share.symbol + ": sold " + g(f.shares) + " at " + g(f.price) + (f.time.empty() ? "" : ", " + f.time + " UTC") + " (" +
                       (f.ref == stopRef_ ? "its stop" : f.ref == takeRef_ ? "its take-profit" : "its sale") + ")");
    }
  }

  std::string cover() {
    if (const int k = cancelBracket()) lines_.push_back(std::to_string(k) + " take-profit and stop order" + (k == 1 ? "" : "s") + " cancelled for the closing sale");
    const auto h = held();
    const auto w = working();
    int placed = 0;
    for (const auto& [id, sq] : h) {
      const double rest = sq.second - (w.count(id) ? w.at(id) : 0.0);
      if (rest <= 0) continue;
      lines_.push_back(sellOne(sq.first, rest, false));
      ++placed;
    }
    return std::to_string(h.size()) + " held, " + std::to_string(placed) + " closing-auction order" + (placed == 1 ? "" : "s") + " placed";
  }

  std::string closeOut() {
    if (const int k = cancelBracket()) lines_.push_back(std::to_string(k) + " take-profit and stop order" + (k == 1 ? "" : "s") + " still working, cancelled");
    for (const auto& o : ib_.openOrders())
      if (o.ref == ref_ && !o.dead() && o.status != "Filled") {
        ib_.cancel(o.orderId);
        lines_.push_back(o.share.symbol + ": the buy still working, cancelled");
      }
    ib_.sleep(2);
    const auto h = held();
    const auto w = working();
    int sold = 0;
    for (const auto& [id, sq] : h) {
      const double rest = sq.second - (w.count(id) ? w.at(id) : 0.0);
      if (rest <= 0) continue;
      lines_.push_back(sellOne(sq.first, rest, true) + " (no working closing-auction order)");
      ++sold;
    }
    return std::to_string(sold) + " sold at market before the close";
  }

  std::string after() {
    if (st_["picks"].empty()) return "nothing bought this week";
    // every sale of the week: its stops and take-profits on the days they filled, the closing sale today
    recordSales();
    std::map<int, double> sq, sv, sc;
    for (const auto& [day, sales] : st_["sales"].items())
      for (const auto& [sym, x] : sales.items()) {
        const int id = int(n(x, "conId"));
        sq[id] += n(x, "qty"), sv[id] += n(x, "value"), sc[id] += n(x, "commission");
      }
    const auto h = held();
    double made = 0, fees = 0, traded = 0;
    int sold = 0, bought = 0, unknown = 0;
    ojson res = ojson::array();
    for (const auto& [sym, p] : st_["picks"].items()) {
      const double filled = n(p, "filled");
      if (filled <= 0) continue;
      ++bought;
      const int id = int(n(p, "conId"));
      const double avg = n(p, "value") / filled, q = sq.count(id) ? sq[id] : 0.0;
      if (q > 0) {
        const double c = n(p, "commission") * std::min(1.0, q / filled) + sc[id];
        const double m = sv[id] - q * avg - c;
        made += m, fees += c, traded += q * avg, ++sold;
        res.push_back({{"symbol", sym}, {"made", m}, {"commission", c}, {"in", q * avg}, {"bought", avg}, {"sold", sv[id] / q}});
      }
      const double still = h.count(id) ? h.at(id).second : 0.0;
      if (q + still < filled - 1e-9) {  // sold, but no fill kept: said, never dropped from the result unseen (22 Dec: BRZE, CRL)
        ++unknown;
        lines_.push_back(sym + ": " + g(filled - q - still) + " sold without a fill the bridge kept (IBKR lists a day's fills that day only): NOT IN THE RESULT");
      }
      if (still > 0) {
        st_["left"][sym] = {{"conId", id}, {"qty", still}, {"day", today_}};
        lines_.push_back(sym + ": NOT SOLD at the week's close, " + g(still) + " held: sold at the next open");
      }
    }
    st_["settled"] = true;
    const ojson wk = {{"week", week_}, {"sold", today_}, {"bought", bought}, {"closed", sold}, {"made", made}, {"commission", fees}, {"traded", traded},
                      {"return", traded > 0 ? made / traded : 0.0}, {"trades", res}};
    st_["result"] = wk;
    auto& weeks = st_["weeks"];
    for (std::size_t i = 0; i < weeks.size(); ++i)
      if (weeks[i].is_object() && weeks[i].value("week", std::string()) == week_) weeks.erase(weeks.begin() + long(i)), --i;
    weeks.push_back(wk);
    while (weeks.size() > 104) weeks.erase(weeks.begin());
    return std::to_string(sold) + " of " + std::to_string(bought) + " sold at the week's close, made " + g(made) + " after " + g(fees) + " commission (" +
           g(traded > 0 ? 100 * made / traded : 0.0) + "%)" + (unknown ? "; " + std::to_string(unknown) + " NOT IN THE RESULT (their sales not kept)" : "") +
           (hasLeft() ? "; " + std::to_string(st_["left"].size()) + " NOT SOLD" : "");
  }

  std::string left() {
    auto& lf = st_["left"];
    if (lf.empty()) return "nothing left from an earlier week";
    std::map<int, Position> pos;
    for (const auto& p : ib_.positions()) pos[p.share.conId] = p;
    std::vector<std::string> keys;
    for (const auto& [x, v] : lf.items()) keys.push_back(x);
    int done = 0;
    for (const auto& sym : keys) {
      const ojson v = lf[sym];
      const int id = int(n(v, "conId"));
      const auto it = pos.find(id);
      const double now = it == pos.end() ? 0.0 : it->second.qty;
      if (now <= 0) {
        lines_.push_back(sym + ": no longer held");
        lf.erase(sym);
        ++done;
        continue;
      }
      bool waiting = false;
      for (const auto& o : ib_.openOrders()) waiting = waiting || (o.ref == leftRef_ && o.share.conId == id && !o.dead() && o.status != "Filled");
      if (waiting) {
        lines_.push_back(sym + ": its sale at market is waiting");
        continue;
      }
      // its week's take-profit and stop (good till cancelled) cancelled first: nothing sells it twice
      for (const auto& o : ib_.openOrders())
        if (o.share.conId == id && o.action == "SELL" && !o.dead() && o.status != "Filled" && o.ref.rfind("ofm-" + market_ + "M-", 0) == 0 && o.ref != exitRef_) ib_.cancel(o.orderId);
      const double qty = std::min(n(v, "qty"), now);
      const Share c = ib_.exitShare(it->second.share);
      if (!c.valid()) {
        lines_.push_back(sym + ": not found at IBKR, NOT SOLD");
        continue;
      }
      const int oid = ib_.place(c, NewOrder::of("SELL", "MKT", qty, 0, 0, leftRef_, "DAY"));
      const Fate f = ib_.fate(oid, 15);
      lines_.push_back(sym + ": sell " + g(qty) + " left from " + v.value("day", std::string("?")) + " at market: " + f.fate + said(f.messages));
      if (f.fate == "filled") lf.erase(sym), ++done;
    }
    return std::to_string(done) + " sold, " + std::to_string(lf.size()) + " still left";
  }
};

}  // namespace bridge
