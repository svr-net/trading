// The one class that talks to IBKR (the C++ bridge's port of the Java bridge's Ib, tools/ibkr/java/.../Ib.java): IBKR's
// own C++ client (TWS API, vendor/twsapi-cpp in the private store, with protobuf 3.12 and Intel's decimal library)
// behind the Broker interface, every request answered synchronously. Each step connects with its own client id,
// retrying a client id still held, and every request answers within a minute or fails (a gateway that no longer
// reaches IBKR's servers made steps hang for hours, 6 Nov). Its implementation (src/bridge/ib.cpp) is the only file
// that includes IBKR's headers.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "bridge/broker.hpp"

namespace bridge {

// A bar of IBKR's history: its time as IBKR wrote it, its prices and volume (NaN: none).
struct Bar {
  std::string time;
  double open = 0, high = 0, low = 0, close = 0, volume = 0;
};

class Ib : public Broker {
 public:
  static constexpr int kRequestTimeout = 60;

  // Connects, retrying: a client id still held (a process ending, a gateway restarting) is often free again within a minute.
  static std::unique_ptr<Ib> connect(const std::string& host, int port, int clientId, int tries);
  // IB_HOST and IB_PORT (127.0.0.1:4002), three tries.
  static std::unique_ptr<Ib> connect(int clientId);

  Ib();
  ~Ib() override;
  Ib(const Ib&) = delete;
  Ib& operator=(const Ib&) = delete;

  bool connected() const;
  std::string account() const;
  std::vector<std::string> accounts() const;
  void close();

  // Broker
  Share qualify(const Share& s) override;
  Share exitShare(const Share& s) override;
  Ticks ticks(const Share& s) override;
  double referenceClose(const Share& s) override;
  double floorPrice(const Share& s) override;
  std::vector<Position> positions() override;
  std::vector<Holding> portfolio() override;
  std::vector<Ord> openOrders() override;
  std::vector<Ord> completedOrders() override;
  std::vector<Fill> fills() override;
  int place(const Share& s, const NewOrder& o) override;
  void cancel(int orderId) override;
  Fate fate(int orderId, int seconds) override;
  std::vector<std::array<double, 4>> todayBars5(const Share& s) override;
  bool modify(const Ord& o, double limit, double aux) override { return modify(o.orderId, limit, aux); }
  void sleep(double seconds) override;

  // The account's values from the last portfolio() read (IBKR's keys, e.g. "NetLiquidation:GBP").
  std::map<std::string, std::string> accountValues() const;
  // The share's daily bars (TRADES, regular hours), or none when IBKR does not answer (no data subscription: 162).
  std::vector<Bar> bars(const Share& s, const std::string& duration, int seconds);
  // The share's 5-minute bars (TRADES, regular hours) over `duration` to `end` ("" now; "yyyymmdd-hh:mm:ss" UTC).
  std::vector<Bar> intradayBars(const Share& s, const std::string& end, const std::string& duration, int seconds);
  // The calling thread's last bars request's IBKR error (code: message), "" when it had bars.
  static std::string& barsError();
  // The free delayed quote (frozen when the market is shut): its fields by name, after up to `seconds`, once any of `want` has come.
  std::map<std::string, double> quote(const Share& s, double seconds, const std::vector<std::string>& want);
  // Streams the share's market data (generic: IBKR's generic ticks; type: 1 real time, 3 delayed, 4 delayed frozen); its id.
  int stream(const Share& s, const std::string& generic, int type);
  void unstream(int id);
  // A stream's latest fields by name (bid, ask, last, high, low, close, open, volume, bidSize, askSize, auctionPrice, ...).
  std::map<std::string, double> fields(int id) const;
  // A stream's market data type as IBKR said it (1 real time, 2 frozen, 3 delayed, 4 delayed frozen; 0 not said yet).
  int dataType(int id) const;
  // IBKR's clock (its servers' time, seconds since 1970), or 0 when it does not answer within `seconds`.
  long long serverTime(int seconds);
  // --- the live PSAR book's (bridge/psar_venue.hpp): one connection all session, answers as IBKR sends them
  // The shares qualified at once: every request sent (at most 40 a second, IBKR's 50 messages a second), then the
  // answers awaited together, up to `seconds` (an invalid share: IBKR does not know it, or did not answer).
  std::vector<Share> qualifyAll(const std::vector<Share>& shares, int seconds);
  // The share's 5-minute bars streamed (TRADES, regular hours, IBKR keeping them up to date): the day's bars at once,
  // then the forming bar each time it changes; `sink` gets each (its time: the bar's start, seconds since 1970), on
  // IBKR's reader thread. Its id.
  int streamBars5(const Share& s, std::function<void(const Bar&)> sink);
  void unstreamBars(int id);
  // A stream's IBKR error (code: message), "" when none.
  std::string streamError(int id) const;
  // An order this connection placed changed in place (its id kept; a bracket's child stays its child): its new prices.
  bool modify(int orderId, double limit, double aux);
  // Each order's status as IBKR sends it (id, status, filled, remaining), on IBKR's reader thread.
  void onOrder(std::function<void(int, const std::string&, double, double)> sink);

  // IBKR's messages that belong to no request (the data's notices: 354 not subscribed, 2188, ...).
  std::vector<std::string> notes() const;

  // An execution's time (IBKR's "yyyymmdd hh:mm:ss zone", or "yyyymmdd-hh:mm:ss" in UTC) as hh:mm UTC.
  static std::string hhmmUtc(const std::string& t);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  void open(const std::string& host, int port, int clientId);
  std::vector<Bar> history(const Share& s, const std::string& end, const std::string& duration, const std::string& size, int seconds,
                           const std::string& what);
  Share qualifyOne(const Share& s);
  bool replace(int id);
};

}  // namespace bridge
