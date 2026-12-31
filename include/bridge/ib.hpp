// The one class that talks to IBKR: IBKR's
// own C++ client (TWS API, vendor/twsapi-cpp in the private store, with protobuf 3.12 and Intel's decimal library)
// behind the Broker interface, every request answered synchronously. Each step connects with its own client id,
// retrying a client id still held, and every request answers within a minute or fails (a gateway that no longer
// reaches IBKR's servers made steps hang for hours, 6 Nov). Its implementation (src/bridge/ib.cpp) is the only file
// that includes IBKR's headers.
#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "bridge/broker.hpp"

namespace bridge {

// A headline of IBKR's news, as IBKR gives it: its time (UTC, "yyyy-mm-dd hh:mm:ss.0"), who wrote it, its id, its text.
struct Headline {
  std::string time, provider, id, text;
};

// A bar of IBKR's history: its time as IBKR wrote it, its prices and volume (NaN: none).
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
  std::vector<std::string> accounts() const override;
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
  Fate wouldTake(const Share& s, const NewOrder& o) override;
  void cancel(int orderId) override;
  Fate fate(int orderId, int seconds) override;
  std::vector<std::array<double, 4>> todayBars(const Share& s, int minutes, const std::string& day) override;
  // A day's finished bars (the last one, still forming, left out) and the close of the session before it.
  struct DayBars {
    std::vector<std::array<double, 4>> bars;
    double prevClose = NAN;
  };
  static DayBars dayBars(const std::vector<Bar>& all, const std::string& day);
  double lastClose(const Share& s) override;
  // The requests asked side by side (each): IBKR answers up to 50 historical requests at once, and has lifted its
  // pacing limits for bars of a minute and longer (its 60 in 10 minutes holds only for bars of 30 seconds or less)
  static constexpr std::size_t kSideBySide = 8;
  void each(std::size_t n, const std::function<void(std::size_t)>& work) override;
  // its prices changed, at the size IBKR has it now: a bracket's leg IBKR cut as the other leg partly filled is never
  // sent again at the size first placed (the 5-minute checks move both legs: that would sell more than is held)
  bool modify(const Ord& o, double limit, double aux) override { return modify(o.orderId, limit, aux, o.qty); }
  void sleep(double seconds) override;

  // The account's values from the last portfolio() read (IBKR's keys, e.g. "NetLiquidation:GBP").
  std::map<std::string, std::string> accountValues() const override;
  // The share's daily bars (TRADES, regular hours), or none when IBKR does not answer (no data subscription: 162).
  std::vector<Bar> bars(const Share& s, const std::string& duration, int seconds) override;
  // The share's 5-minute bars (TRADES, regular hours) over `duration` to `end` ("" now; "yyyymmdd-hh:mm:ss" UTC).
  std::vector<Bar> dailyBars(const Share& s, const std::string& end, const std::string& duration, int seconds);
  std::vector<Bar> intradayBars(const Share& s, const std::string& end, const std::string& duration, int seconds);
  // The share's 5-minute quotes (BID_ASK, regular hours) over `duration` to now: each bar's open the time-averaged bid,
  // its close the time-averaged ask (its high the highest ask, its low the lowest bid).
  std::vector<Bar> quoteBars(const Share& s, const std::string& duration, int seconds);
  // The codes of the news providers this account may read by the API, or none (barsError says why).
  std::vector<std::string> newsProviders();
  // The share's newest 300 headlines from before `before` ("" now; yyyy-mm-dd hh:mm:ss), and whether IBKR has more.
  std::pair<std::vector<Headline>, bool> news(const Share& s, const std::string& providers, const std::string& before);
  // The calling thread's last bars or news request's IBKR error (code: message), "" when it had an answer.
  static std::string& barsError();
  // a bars request IBKR did not answer in its time (not refused: no answer at all)
  static bool unanswered(const std::string& err) { return err.find("no answer from IBKR") != std::string::npos; }
  // The free delayed quote (frozen when the market is shut): its fields by name, after up to `seconds`, once any of `want` has come.
  std::map<std::string, double> quote(const Share& s, double seconds, const std::vector<std::string>& want);
  // Streams the share's market data (generic: IBKR's generic ticks; type: 1 real time, 3 delayed, 4 delayed frozen); its id.
  int stream(const Share& s, const std::string& generic, int type);
  void unstream(int id);
  // A stream's latest fields by name (bid, ask, last, high, low, close, open, volume, bidSize, askSize, auctionPrice, ...).
  std::map<std::string, double> fields(int id) const;
  // A stream's market data type as IBKR said it (1 real time, 2 frozen, 3 delayed, 4 delayed frozen; 0 not said yet).
  int dataType(int id) const;
  // IBKR's delayed data is 15 to 20 minutes behind (the exchanges' rules): the longest unless IBKR says the share's
  // data is real time (no subscription: no answer at all, taken as delayed).
  int dataDelayMinutes(const Share& s) override;
  std::vector<std::map<std::string, double>> quotes(const std::vector<Share>& shares) override;
  // IBKR's clock (its servers' time, seconds since 1970), or 0 when it does not answer within `seconds`.
  long long serverTime(int seconds);
  // An order this connection placed changed in place (its id kept; a bracket's child stays its child): its new prices,
  // and its size when `qty` is given (IBKR's size for it now).
  bool modify(int orderId, double limit, double aux, double qty = 0);

  // IBKR's messages that belong to no request (the data's notices: 354 not subscribed, 2188, ...).
  std::vector<std::string> notes() const;

  // An execution's time (IBKR's "yyyymmdd hh:mm:ss zone", or "yyyymmdd-hh:mm:ss" in UTC) as hh:mm UTC.
  static std::string hhmmUtc(const std::string& t);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  void open(const std::string& host, int port, int clientId);
  std::vector<Bar> history(const Share& s, const std::string& end, const std::string& duration, const std::string& size, int seconds,
                           const std::string& what, const std::string& show = "TRADES");
  Share qualifyOne(const Share& s);
  bool replace(int id);
  // today's 5-minute bars kept for the 5 minutes they were read in (every step of a check, and the other markets',
  // ask IBKR once), with the session before's close; the bar requests of the last ten minutes
  struct Kept : DayBars {
    long long period = -1;
    std::string day;
  };
  std::mutex barsM_;
  std::map<std::string, Kept> barsKept_;
  long long barsQuiet_ = -1;  // the 5 minutes IBKR's bars went unanswered in: not asked again in them
};

}  // namespace bridge
