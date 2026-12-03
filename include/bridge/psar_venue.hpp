// The live PSAR session's venue on IBKR (include/intraday/session.hpp's Venue and Orders): one connection all session
// through IBKR's C++ client (bridge/ib.hpp): the shares qualified at once, the 5-minute bars streamed, a buy as a
// bracket (its GTC stop its child), the stops moved in place, the orders' statuses as IBKR sends them. The bridge
// (apps/ofm_bridge) runs a session a PSAR market on it.
#pragma once

#include <chrono>
#include <cmath>
#include <ctime>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "bridge/holds.hpp"
#include "bridge/ib.hpp"
#include "intraday/session.hpp"

namespace bridge {

// IBKR as the session's venue.
class IbVenue : public psar::Venue, public psar::Orders {
 public:
  IbVenue(std::string market, std::string day, int client) : market_(std::move(market)), day_(std::move(day)), client_(client) {}

  long long now() override { return (long long)std::time(nullptr); }
  void wait(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
  bool connected() override { return ib_ && ib_->connected(); }
  bool connect() override {
    try {
      ib_ = bridge::Ib::connect(client_);
      return true;
    } catch (const std::exception& e) {
      say(std::string("not connected: ") + e.what());
      ib_.reset();
      return false;
    }
  }
  std::vector<bool> qualify(const std::vector<std::string>& tickers) override {
    std::vector<bridge::Share> ask;
    for (const auto& t : tickers) ask.push_back(bridge::shareOf(t, market_));
    const auto got = ib_->qualifyAll(ask, 90);
    std::vector<bool> ok;
    for (std::size_t k = 0; k < tickers.size(); ++k) {
      ok.push_back(got[k].valid());
      if (got[k].valid()) shares_[tickers[k]] = got[k];
    }
    return ok;
  }
  int stream(const std::string& t, std::function<void(long long, const psar::Bar&)> sink) override {
    return ib_->streamBars5(shares_.at(t), [sink](const bridge::Bar& b) {
      sink(std::atoll(b.time.c_str()), psar::Bar{b.open, b.high, b.low, b.close, std::isfinite(b.volume) ? b.volume : 0});
    });
  }
  void unstream(int id) override {
    if (ib_) ib_->unstreamBars(id);
  }
  std::string streamError(int id) override { return ib_->streamError(id); }
  void onOrder(std::function<void(int, const std::string&, double)> sink) override {
    ib_->onOrder([sink](int id, const std::string& st, double filled, double) { sink(id, st, filled); });
  }
  std::map<std::string, double> held() override {
    std::map<std::string, std::string> tickerOf;
    for (const auto& [t, s] : shares_) tickerOf[s.symbol] = t;
    std::map<std::string, double> h;
    for (const auto& p : ib_->positions())
      if (p.qty > 0 && tickerOf.count(p.share.symbol)) h[tickerOf[p.share.symbol]] += p.qty;
    return h;
  }
  std::set<int> working() override {
    std::set<int> w;
    for (const auto& o : ib_->openOrders()) w.insert(o.orderId);
    return w;
  }
  psar::Orders& orders() override { return *this; }
  void say(const std::string& line) override {
    const std::string l = market_ + " PSAR: " + line;
    std::cout << l << std::endl;
    if (onSay) onSay(l);
  }
  std::function<void(const std::string&)> onSay;  // the bridge's log

  // the orders: levels on each share's price ticks
  double round(const std::string& t, double level) override {
    auto it = ticks_.find(t);
    if (it == ticks_.end()) it = ticks_.emplace(t, ib_->ticks(shares_.at(t))).first;
    return bridge::roundTo(level, it->second.at(level), "down");
  }
  std::pair<int, int> bracket(const std::string& t, double qty, double stop) override {
    const auto& s = shares_.at(t);
    const int buy = ib_->place(s, bridge::NewOrder::of("BUY", "MKT", qty, 0, 0, "ofm-" + market_ + "P-" + day_, "DAY").held());
    const int st = ib_->place(s, bridge::NewOrder::of("SELL", "STP", qty, 0, stop, ref(t), "GTC").child(buy, true));
    return {buy, st};
  }
  int stop(const std::string& t, double qty, double stop) override {
    return ib_->place(shares_.at(t), bridge::NewOrder::of("SELL", "STP", qty, 0, stop, ref(t), "GTC"));
  }
  bool moveStop(const std::string&, int id, double stop) override { return ib_->modify(id, 0, stop); }
  void cancel(int id) override { ib_->cancel(id); }

  void close() {
    if (ib_) ib_->close();
  }

 private:
  std::string market_, day_;
  int client_;
  std::unique_ptr<bridge::Ib> ib_;
  std::map<std::string, bridge::Share> shares_;
  std::map<std::string, bridge::Ticks> ticks_;
  std::string ref(const std::string& t) const { return "ofm-" + market_ + "PS-" + t; }
};


}  // namespace bridge
