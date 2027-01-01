// IBKR as the checks' stand-in: the shares, closes and refusals, orders kept between runs, positions from the fills.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/holds.hpp"

namespace bridge::test {

inline const std::map<std::string, int>& conIds() {
  static const std::map<std::string, int> m{{"AAA", 1}, {"BBB", 2}, {"CCC", 3}, {"DDD", 4}, {"EEE", 5}, {"XXX", 6},
                                            {"MC", 7},  {"BRK B", 8}, {"BHP", 9}, {"D05", 10}, {"SPY", 11}, {"QQQ", 12}, {"IBUST100", 13}, {"SWDA", 14}};
  return m;
}
inline const std::map<std::string, double>& closes() {
  static const std::map<std::string, double> m{{"AAA", 350.0}, {"BBB", 120.0}, {"CCC", 80.0}, {"DDD", 100.0}, {"EEE", 50.0}, {"XXX", 100.0},
                                               {"MC", 500.0},  {"BRK B", 480.0}, {"BHP", 45.0}, {"D05", 50.0}, {"SPY", 600.0}, {"QQQ", 600.0}, {"IBUST100", 25000.0}, {"SWDA", 10000.0}};
  return m;
}

class FakeBroker : public Broker {
 public:
  // An order at the stand-in: what was placed and where it stands.
  struct T {
    Share share;
    NewOrder order;
    int id;
    std::string status = "Submitted";
    double filled = 0;
    std::vector<std::string> log;
  };

  std::vector<std::unique_ptr<T>> trades;
  std::vector<Fill> fillList;
  std::size_t fillsFrom = 0;  // fills() from here: today's only, as IBKR gives them (positions from every fill)
  std::string refusedGroup;  // this group ("*": any) takes no sale of the close's once it has orders
  std::set<std::string> noSales;  // every sale refused but its stop (and no price for a limit)
  int delay = 0;  // the market data's delay (minutes) the stand-in says
  int dataDelayMinutes(const Share&) override { return delay; }

  static std::string symOf(int conId) {
    for (const auto& [s, id] : conIds())
      if (id == conId) return s;
    return "";
  }

  Share qualify(const Share& s) override {
    const std::string sym = !s.symbol.empty() ? s.symbol : symOf(s.conId);
    if (!conIds().count(sym)) return {};
    const std::string ex = s.exchange.empty() ? "LSE" : s.exchange;
    if (refused.count(sym)) return {};
    Share q{conIds().at(sym), sym, ex, "LSE", "GBP"};
    q.secType = s.secType;
    return q;
  }
  Share exitShare(const Share& s) override {
    const Share q = qualify({s.conId, s.conId != 0 ? "" : s.symbol, "", "", "", s.secType});
    return q.valid() ? q.routed(q.primaryExchange) : Share{};
  }
  std::set<std::string> refused;  // shares IBKR does not know
  std::map<std::string, double> priceOf;  // a share's price now (else its last close)
  std::vector<Bar> daily;  // the daily bars of any share asked for
  std::vector<Bar> bars(const Share&, const std::string&, int) override { return daily; }
  double magnifier = 1;  // London's prices: 100, in pence
  Ticks ticks(const Share&) override { return {{}, 0.5, magnifier}; }
  double referenceClose(const Share& s) override { return closes().at(s.symbol); }
  double floorPrice(const Share& s) override { if (noSales.count(s.symbol)) return std::nan(""); return roundTo(closes().at(s.symbol) * 0.97, 0.5, "down"); }

  std::vector<Position> positions() override {
    std::vector<int> order;
    std::map<int, std::pair<Share, double>> held;
    std::map<int, std::pair<double, double>> paid[2];  // shares bought, sold, and their value: IBKR's average cost
    for (const auto& f : fillList) {
      if (!held.count(f.share.conId)) order.push_back(f.share.conId), held[f.share.conId] = {f.share, 0.0};
      held[f.share.conId].second += f.side == "BOT" ? f.shares : -f.shares;
      auto& c = paid[f.side == "BOT" ? 0 : 1][f.share.conId];
      c.first += f.shares, c.second += f.shares * f.price;
    }
    std::vector<Position> r;
    for (int id : order)
      if (held[id].second > 0 || (shorts && held[id].second < 0)) {
        const auto& c = paid[held[id].second > 0 ? 0 : 1][id];  // a long position at its buys, a short one at its sales
        r.push_back({held[id].first, held[id].second, c.first > 0 ? c.second / c.first : 0.0});
      }
    return r;
  }
  bool shorts = false;  // positions() gives short positions too (IBKR does)
  std::map<std::string, std::map<std::string, double>> quoteOf;  // each symbol's quote
  std::vector<std::map<std::string, double>> quotes(const std::vector<Share>& ss) override {
    std::vector<std::map<std::string, double>> r;
    for (const auto& x : ss) r.push_back(quoteOf.count(x.symbol) ? quoteOf[x.symbol] : std::map<std::string, double>{});
    return r;
  }
  std::vector<Holding> portfolio() override {
    std::vector<Holding> r;
    for (const auto& p : positions()) r.push_back({p.share, p.qty, priceOf.count(p.share.symbol) ? priceOf[p.share.symbol] : closes().at(p.share.symbol), 0, p.avgCost});
    return r;
  }
  static Ord ord(const T& t) {
    const NewOrder& o = t.order;
    Ord r;
    r.orderId = t.id, r.permId = t.id, r.parentId = o.parentId, r.share = t.share, r.action = o.action, r.type = o.type, r.qty = o.qty;
    r.limit = o.limit, r.aux = o.aux, r.trailPercent = o.trailPercent, r.trailStop = o.trailStop, r.ref = o.ref, r.tif = o.tif, r.goodTill = o.goodTill, r.ocaGroup = o.ocaGroup;
    r.status = t.status, r.filled = t.filled, r.remaining = o.qty - t.filled;
    return r;
  }
  std::vector<Ord> openOrders() override {
    std::vector<Ord> r;
    for (const auto& t : trades)
      if (t->status != "Filled" && t->status != "Cancelled" && t->status != "Inactive") r.push_back(ord(*t));
    return r;
  }
  std::vector<Ord> completedOrders() override {  // as IBKR's: the filled and the cancelled
    std::vector<Ord> r;
    for (const auto& t : trades)
      if (t->status == "Filled" || t->status == "Cancelled" || t->status == "Inactive") r.push_back(ord(*t));
    return r;
  }
  std::vector<Fill> fills() override { return {fillList.begin() + long(std::min(fillsFrom, fillList.size())), fillList.end()}; }
  int place(const Share& s, const NewOrder& o) override {
    auto t = std::make_unique<T>();
    t->share = s, t->order = o, t->id = ++nextId_;
    if (o.action == "SELL" && o.type != "STP" && noSales.count(s.symbol)) {  // nothing sells it but a stop
      t->status = "Cancelled";
      t->log.push_back("201: Order rejected");
    }
    if (!o.ocaGroup.empty() && (refusedGroup == "*" || o.ocaGroup == refusedGroup) && o.ref.ends_with("-close"))
      for (const auto& u : trades)
        if (u->order.ocaGroup == o.ocaGroup) {
          t->status = "Cancelled";
          t->log.push_back("201: Order rejected - reason: the OCA group is a bracket's");
          break;
        }
    if (s.symbol == "CCC" && o.tif == "GTD") {
      t->status = "Cancelled";
      t->log.push_back("10052: Invalid time in force: GTD is not allowed for this order");
    }
    const int id = t->id;
    trades.push_back(std::move(t));
    return id;
  }
  // what it would say of an order, nothing placed: a symbol's own answer, else a stop that is no whole number refused
  std::map<std::string, Fate> wouldSay;
  std::vector<NewOrder> askedOf;
  Fate wouldTake(const Share& s, const NewOrder& o) override {
    askedOf.push_back(o);
    if (wouldSay.count(o.type)) return wouldSay[o.type];
    if (o.aux != std::floor(o.aux)) return {"dead", {"110: The price does not conform to the minimum price variation for this contract."}};
    return {s.valid() ? "taken" : "dead", {}};
  }
  void cancel(int orderId) override {
    for (auto& t : trades)
      if (t->id == orderId && t->status != "Filled" && t->status != "Cancelled") t->status = "Cancelled";
  }
  Fate fate(int orderId, int) override {
    for (const auto& t : trades) {
      if (t->id != orderId) continue;
      const std::string f = t->status == "Filled" ? "filled" : t->status == "Cancelled" || t->status == "Inactive" ? "dead" : "live";
      return {f, t->log};
    }
    return {"dead", {}};
  }
  void sleep(double) override {}

  // today's finished 5-minute and 1-minute bars by symbol, as a check sets them (the minutes asked recorded); each
  // change in place: id, limit, stop
  std::map<std::string, std::vector<std::array<double, 4>>> bars5, bars1;
  std::map<std::string, double> before;  // the session before's close, as the last 5-minute bars give it
  double lastClose(const Share& s) override { return before.count(s.symbol) ? before[s.symbol] : NAN; }
  std::vector<int> barsAsked;
  std::vector<std::array<double, 3>> modified;
  bool modifyRefused = false;  // an order this connection cannot change (IBKR: placed under another client id)
  std::vector<std::array<double, 4>> todayBars(const Share& s, int minutes, const std::string&) override {
    barsAsked.push_back(minutes);
    const auto& m = minutes == 1 ? bars1 : bars5;
    const auto it = m.find(s.symbol);
    return it == m.end() ? std::vector<std::array<double, 4>>{} : it->second;
  }
  bool modify(const Ord& w, double limit, double aux) override {
    if (modifyRefused) return false;
    for (auto& t : trades)
      if (t->id == w.orderId) {
        if (limit != 0) t->order.limit = limit;
        if (aux != 0) t->order.aux = aux;
        modified.push_back({double(t->id), limit, aux});
        return true;
      }
    return false;
  }

  // the market
  void fill(T* t, double qty, double price) {
    t->filled += qty;
    if (t->filled >= t->order.qty) t->status = "Filled";
    Fill f;
    f.share = t->share, f.side = t->order.action == "BUY" ? "BOT" : "SLD", f.shares = qty, f.price = price, f.ref = t->order.ref;
    f.permId = t->id, f.execId = "e" + std::to_string(fillList.size());
    // what the fill closes of the position, at its average cost (IBKR's realised profit)
    for (const auto& p : positions())
      if (p.share.conId == t->share.conId && (p.qty > 0) == (f.side == "SLD"))
        f.realizedPnl = std::min(qty, std::fabs(p.qty)) * (price - p.avgCost) * (p.qty > 0 ? 1 : -1);
    fillList.push_back(f);
  }
  T* find(const std::string& sym, const std::string& action) {
    for (auto& t : trades)
      if (t->share.symbol == sym && t->order.action == action) return t.get();
    return nullptr;
  }
  std::vector<T*> where(const std::function<bool(const T&)>& p) {
    std::vector<T*> r;
    for (auto& t : trades)
      if (p(*t)) r.push_back(t.get());
    return r;
  }

 private:
  int nextId_ = 100;
};

}  // namespace bridge::test
