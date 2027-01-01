// The bridge's view of IBKR: what the order steps need, as plain values. The only class that talks to IBKR's API implements it (bridge/ib.hpp, on IBKR's
// C++ client); the checks use a stand-in (tests/bridge/fake_broker.hpp). Prices are IBKR's (LSE shares in its own scale).
#pragma once

#include <cmath>
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace bridge {

// A share at IBKR: its id, symbol, exchange (routing), primary exchange and currency.
struct Share {
  int conId = 0;
  std::string symbol, exchange, primaryExchange, currency;
  std::string secType = "STK";  // the index trade's: CFD
  Share routed(const std::string& ex) const { return {conId, symbol, ex, primaryExchange, currency, secType}; }
  // Its closing-auction order's route: a US share's through IBKR's SMART routing to its listing exchange (21 and 22 Dec:
  // sent straight to it, Nasdaq orders filled at once, at the entry, and NYSE orders were refused,
  // closed at market after 15:50); elsewhere straight to its exchange, as its auction takes it.
  Share auctionRoute() const { return currency == "USD" && !primaryExchange.empty() ? routed("SMART") : *this; }
  bool valid() const { return conId != 0 || !symbol.empty(); }
};

// A holding: its share, shares held, average cost.
struct Position {
  Share share;
  double qty = 0, avgCost = 0;
};

// An order: what it is and where it stands (an id, IBKR's permanent id, its status and fills).
struct Ord {
  int orderId = 0;
  long long permId = 0;
  int parentId = 0;
  Share share;
  std::string action, type;
  double qty = 0, limit = 0, aux = 0, trailPercent = 0, trailStop = 0;
  std::string ref, tif, goodTill, status;
  std::string ocaGroup;  // its one-cancels-the-others group, if any
  double filled = 0, remaining = 0;
  bool dead() const { return status == "Cancelled" || status == "ApiCancelled" || status == "Inactive"; }
};

// A fill: its share, side (BOT or SLD), shares, price, the order's reference and permanent id, its id, the time, its commission.
struct Fill {
  Share share;
  std::string side;
  double shares = 0, price = 0;
  std::string ref;
  long long permId = 0;
  std::string execId, time;
  double commission = 0, realizedPnl = 0;
};

// An index CFD (the index trade's: IBUST100), not a CFD on a share; and London's prices are in pence, an index CFD's not.
inline bool isIndex(const Share& s) { return s.secType == "CFD" && s.symbol.starts_with("IB") && std::isdigit(static_cast<unsigned char>(s.symbol.back())); }
inline double pence(const Share& s) { return s.currency == "GBP" && !isIndex(s) ? 100 : 1; }

// The share's price increments by price band (low edge, increment), its smallest tick and price magnifier.
struct Bar {
  std::string time;
  double open = 0, high = 0, low = 0, close = 0, volume = 0;
};
struct Ticks {
  std::vector<std::pair<double, double>> ladder;
  double minTick = 0, magnifier = 1;
  double at(double price) const {
    double inc = minTick;
    for (const auto& [lo, step] : ladder)
      if (price >= lo - 1e-12) inc = step;
    return inc > 0 ? inc : 0.01;
  }
};

// A holding in the account's portfolio: its share, shares, IBKR's price, unrealised profit, average cost and its value
// in its own currency (0: not given).
struct Holding {
  Share share;
  double qty = 0, marketPrice = 0, unrealizedPnl = 0, avgCost = 0, value = 0;
};

// A new order to place (the fields an order step sets; zero or empty: not set).
struct NewOrder {
  std::string action, type;
  double qty = 0, limit = 0, aux = 0;
  std::string ref, tif, goodTill;
  int parentId = 0;
  bool transmit = true;
  double trailPercent = 0, trailStop = 0, limitOffset = 0;
  std::string ocaGroup;  // one cancels the others in the group (a held position's take-profit and stop)
  bool outside = false;  // fills and triggers outside the regular session too

  static NewOrder of(const std::string& action, const std::string& type, double qty, double limit, double aux, const std::string& ref,
                     const std::string& tif) {
    NewOrder o;
    o.action = action, o.type = type, o.qty = qty, o.limit = limit, o.aux = aux, o.ref = ref, o.tif = tif;
    return o;
  }
  NewOrder child(int parent, bool transmitNow) const {
    NewOrder o = *this;
    o.parentId = parent, o.transmit = transmitNow;
    return o;
  }
  NewOrder held() const {  // not sent yet: its child sends both
    NewOrder o = *this;
    o.transmit = false;
    return o;
  }
  NewOrder oca(const std::string& group) const {
    NewOrder o = *this;
    o.ocaGroup = group;
    return o;
  }
  NewOrder until(const std::string& goodTillUtc) const {
    NewOrder o = *this;
    o.goodTill = goodTillUtc;
    return o;
  }
};

// IBKR's answer to an order after a wait: live (working), filled or dead, with its messages (numbers masked).
struct Fate {
  std::string fate;
  std::vector<std::string> messages;
  double fee = NAN;  // wouldTake's: what IBKR would charge for the order, in feeCurrency (NaN: not said)
  std::string feeCurrency = {};
};

class Broker {
 public:
  virtual ~Broker() = default;
  // The share, qualified at IBKR (invalid: IBKR does not know it).
  virtual Share qualify(const Share& s) = 0;
  // The share's sale contract (its id, routed to its primary exchange); invalid when unknown.
  virtual Share exitShare(const Share& s) = 0;
  virtual Ticks ticks(const Share& s) = 0;
  // IBKR's last close (its daily bars, else the delayed quote's close or last); NaN when neither answers.
  virtual double referenceClose(const Share& s) = 0;
  // The lowest low of the last 20 days (else the delayed quote's lowest field); NaN when neither answers.
  virtual double floorPrice(const Share& s) = 0;
  virtual std::vector<Position> positions() = 0;
  // The account's portfolio (IBKR's prices and unrealised profit).
  virtual std::vector<Holding> portfolio() = 0;
  // The account's values from the last portfolio() read (IBKR's keys, "NetLiquidation:GBP"), and the accounts the
  // connection trades (their ids).
  virtual std::map<std::string, std::string> accountValues() const { return {}; }
  virtual std::vector<std::string> accounts() const { return {}; }
  // The open orders of every client of the account.
  virtual std::vector<Ord> openOrders() = 0;
  // The completed orders of the day (empty when IBKR does not answer in time).
  virtual std::vector<Ord> completedOrders() = 0;
  // The day's fills of the account.
  virtual std::vector<Fill> fills() = 0;
  // Places the order (its id set here) and returns its id.
  virtual int place(const Share& s, const NewOrder& o) = 0;
  // Whether the order would be taken, nothing placed: a buy by the account's risk limits first, then either by IBKR's own
  // check of it ("what if"). "taken", else "dead" with why, or "unknown": no answer.
  virtual Fate wouldTake(const Share&, const NewOrder&) { return {"unknown", {}}; }
  virtual void cancel(int orderId) = 0;
  // The share's finished bars of `day` (yyyy-mm-dd, the market's today) of `minutes` (1 or 5: open, high, low, close),
  // oldest first; none by default, and none while IBKR's newest are an earlier day's.
  virtual std::vector<std::array<double, 4>> todayBars(const Share&, int /*minutes*/, const std::string& /*day*/) { return {}; }
  // The share's daily bars over the duration ("10 Y"), oldest first, today's so far among them.
  virtual std::vector<Bar> bars(const Share&, const std::string& /*duration*/, int /*seconds*/) { return {}; }
  // The session before today's last close, as the share's last todayBars read it (asks IBKR nothing); NaN: not read.
  virtual double lastClose(const Share&) { return NAN; }
  // Many shares' quotes at once (delayed allowed), each its fields by name (open, last, close, bid, ask ...; empty: no
  // answer), in the shares' order. None by default.
  virtual std::vector<std::map<std::string, double>> quotes(const std::vector<Share>& shares) { return std::vector<std::map<std::string, double>>(shares.size()); }
  // How far behind the share's market data is, in minutes (0: real time). A paper account fills its orders from the
  // data it has: on delayed data the open reaches it that much later.
  virtual int dataDelayMinutes(const Share&) { return 0; }
  // A working order changed in place, its id kept (a bracket's legs stay one-cancels-other): its limit and stop prices.
  virtual bool modify(const Ord&, double /*limit*/, double /*aux*/) { return false; }
  // Where the order stands after up to `seconds` (order_fate).
  virtual Fate fate(int orderId, int seconds) = 0;
  // work(0) .. work(n - 1), each asking the broker for one share (its contract, its bars): one after another by default,
  // several at once at IBKR (its requests answered side by side; the checks' many shares in seconds, not minutes).
  virtual void each(std::size_t n, const std::function<void(std::size_t)>& work) {
    for (std::size_t k = 0; k < n; ++k) work(k);
  }
  virtual void sleep(double seconds) = 0;
};

// --- a sale never beyond what is held: IBKR takes a cancel as a request, and the order can still fill until it is gone

// The orders cancelled, and IBKR asked until it lists none of them (10 seconds at most). False: one can still fill.
inline bool cancelled(Broker& ib, const std::vector<Ord>& orders) {
  if (orders.empty()) return true;
  for (const Ord& o : orders) ib.cancel(o.orderId);
  for (int k = 0; k < 20; ++k) {
    ib.sleep(0.5);
    bool gone = true;
    for (const Ord& now : ib.openOrders())
      for (const Ord& o : orders)
        if ((o.permId != 0 ? now.permId == o.permId : now.orderId == o.orderId) && !now.dead() && now.status != "Filled") gone = false;
    if (gone) return true;
  }
  return false;
}
// What IBKR holds of the contract now (negative: short).
inline double heldNow(Broker& ib, int conId) {
  double n = 0;
  for (const Position& p : ib.positions())
    if (p.share.conId == conId) n += p.qty;
  return n;
}
// A position freed of its working orders: what is left of it to sell (0 or less: one of them sold it meanwhile). None:
// an order is not cancelled yet and can still sell it, so nothing may be sold beside it.
inline std::optional<double> freed(Broker& ib, const std::vector<Ord>& orders, int conId) {
  if (!cancelled(ib, orders)) return {};
  if (!orders.empty()) ib.sleep(1);  // a fill on its way as the order went
  return heldNow(ib, conId);
}
// Where an order ends: filled, dead, or live when neither within the seconds (IBKR says "working" before it fills).
inline Fate settled(Broker& ib, int orderId, int seconds) {
  Fate f = ib.fate(orderId, 20);
  for (int k = 0; k < seconds && f.fate == "live"; ++k) ib.sleep(0.5), f = ib.fate(orderId, 1);
  return f;
}

}  // namespace bridge
