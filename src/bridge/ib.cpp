// The C++ bridge's IBKR connection (bridge/ib.hpp) on IBKR's C++ client.
#include "bridge/ib.hpp"
#include "bridge/risk.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <iostream>
#include <mutex>
#include <regex>
#include <set>
#include <thread>

#include "Contract.h"
#include "DefaultEWrapper.h"
#include "EClientSocket.h"
#include "EReader.h"
#include "EReaderOSSignal.h"
#include "Execution.h"
#include "Order.h"
#include "OrderCancel.h"
#include "OrderState.h"
#include "CommissionAndFeesReport.h"
#include "PriceIncrement.h"
#include "bar.h"

#include "bridge/fills.hpp"
#include "bridge/holds.hpp"

namespace bridge {

namespace {

const std::set<std::string>& deadStatus() {
  static const std::set<std::string> d{"Cancelled", "ApiCancelled", "Inactive"};
  return d;
}

double num(Decimal d) {
  if (d.isUnset()) return 0;
  const double v = DecimalFunctions::decimalToDouble(d);
  return std::isfinite(v) ? v : 0;
}
double fin(double x) { return std::isfinite(x) && std::fabs(x) < 1e300 ? x : 0; }

::Contract contractOf(const Share& s) {
  ::Contract c;
  if (s.conId != 0) c.conId = s.conId;
  if (!s.symbol.empty() && s.conId == 0) c.symbol = s.symbol;
  c.secType = s.secType;
  if (!s.exchange.empty()) c.exchange = s.exchange;
  if (!s.currency.empty() && s.conId == 0) c.currency = s.currency;
  if (!s.primaryExchange.empty() && s.conId == 0) c.primaryExchange = s.primaryExchange;
  return c;
}
Share shareOf(const ::Contract& c) { return {int(c.conId), c.symbol, c.exchange, c.primaryExchange, c.currency, c.secType}; }

Ord ordOf(const ::Contract& c, const ::Order& o, const ::OrderState* st) {
  Ord r;
  r.orderId = int(o.orderId), r.permId = o.permId, r.parentId = int(o.parentId), r.share = shareOf(c), r.action = o.action, r.type = o.orderType;
  r.qty = num(o.totalQuantity), r.limit = fin(o.lmtPrice), r.aux = fin(o.auxPrice), r.trailPercent = fin(o.trailingPercent), r.trailStop = fin(o.trailStopPrice);
  r.ref = o.orderRef, r.tif = o.tif, r.goodTill = o.goodTillDate, r.ocaGroup = o.ocaGroup, r.status = st ? st->status : "", r.filled = 0, r.remaining = num(o.totalQuantity);
  return r;
}

// A request's answer: what came back, ended (or failed) when done.
struct Req {
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  std::vector<std::string> errors;
  std::vector<ContractDetails> details;
  std::vector<Bar> bars;
  std::vector<std::pair<::Contract, ::Execution>> execs;
  std::vector<Ord> ords;
  std::vector<Position> positions;
  std::vector<Holding> holdings;
  std::vector<PriceIncrement> increments;
  std::vector<Headline> news;
  bool asksNews = false, more = false;
  void finish() {
    {
      std::lock_guard<std::mutex> l(m);
      done = true;
    }
    cv.notify_all();
  }
  bool wait(int seconds) {
    std::unique_lock<std::mutex> l(m);
    return cv.wait_for(l, std::chrono::seconds(seconds), [&] { return done; });
  }
};

inline const std::string kWhatIf = "WhatIf";  // an order IBKR checked and would take (Ib::wouldTake)
// An order this connection placed, or saw: its last status and IBKR's messages.
struct Live {
  std::mutex m;
  std::string status;
  double filled = 0, remaining = 0;
  long long permId = 0;
  std::vector<std::string> log;
  double fee = NAN;  // a what-if's: what IBKR would charge
  std::string feeCurrency;
};

}  // namespace

struct Ib::Impl : public DefaultEWrapper {
  Ib* owner = nullptr;
  EReaderOSSignal signal{2000};
  EClientSocket client{this, &signal};
  std::unique_ptr<EReader> reader;
  std::thread pump;
  std::atomic<int> reqIds{1000};
  std::mutex sendM;
  // Every message to IBKR: its client sends from one thread at a time (a check's and the backfill's workers share a
  // connection, and two orders written into each other are neither).
  template <class F>
  void send(F message) {
    std::lock_guard<std::mutex> l(sendM);
    message(client);
  }

  mutable std::mutex mapsM;  // the maps below (never held while waiting)
  std::map<int, std::shared_ptr<Req>> reqs;
  std::map<int, std::shared_ptr<Live>> orders;
  std::map<std::string, std::pair<double, double>> commissions;  // execId: commission, realised profit
  std::map<int, std::map<int, double>> quotes;  // a stream's fields by IBKR's tick type
  std::map<int, int> dataTypes;
  std::map<int, std::pair<::Contract, ::Order>> sent;  // a top-level order's contract and order, for a re-place on 103
  // every order this connection placed, and every one of its client id IBKR lists open (placed by an earlier run of
  // the same step: each step connects anew), to change it in place
  std::map<int, std::pair<::Contract, ::Order>> placed;
  int clientId = -1;
  std::map<std::string, std::string> acct;
  std::vector<std::string> notesList;
  std::vector<std::string> accountList;
  std::string account;

  std::mutex callM;  // one list request at a time (open orders, positions, completed orders, the portfolio, market rules)
  std::shared_ptr<Req> openReq, positionsReq, completedReq, portfolioReq, ruleReq, providersReq;
  int ruleId = -1;

  std::mutex idM;
  int nextId = -1;
  std::mutex readyM;
  std::condition_variable readyCv;
  bool ready = false;
  std::mutex timeM;
  std::condition_variable timeCv;
  long long time = 0;
  bool timeAsked = false;

  std::shared_ptr<Req> req(int id) {
    auto r = std::make_shared<Req>();
    std::lock_guard<std::mutex> l(mapsM);
    reqs[id] = r;
    return r;
  }
  std::shared_ptr<Req> reqOf(int id) {
    std::lock_guard<std::mutex> l(mapsM);
    const auto it = reqs.find(id);
    return it == reqs.end() ? nullptr : it->second;
  }
  void drop(int id) {
    std::lock_guard<std::mutex> l(mapsM);
    reqs.erase(id);
  }
  std::shared_ptr<Live> live(int id, bool make) {
    std::lock_guard<std::mutex> l(mapsM);
    auto it = orders.find(id);
    if (it != orders.end()) return it->second;
    if (!make) return nullptr;
    return orders[id] = std::make_shared<Live>();
  }
  void note(const std::string& m) {
    std::lock_guard<std::mutex> l(mapsM);
    if (std::find(notesList.begin(), notesList.end(), m) == notesList.end()) notesList.push_back(m);
  }
  std::shared_ptr<Req> current(std::shared_ptr<Req>& slot) {
    std::lock_guard<std::mutex> l(mapsM);
    return slot;
  }
  void set(std::shared_ptr<Req>& slot, std::shared_ptr<Req> v) {
    std::lock_guard<std::mutex> l(mapsM);
    slot = std::move(v);
  }

  // --- EWrapper
  void nextValidId(int id) override {
    {
      std::lock_guard<std::mutex> l(idM);
      if (nextId < int(id)) nextId = int(id);
    }
    {
      std::lock_guard<std::mutex> l(readyM);
      ready = true;
    }
    readyCv.notify_all();
  }
  void managedAccounts(const std::string& list) override {
    std::vector<std::string> a;
    std::size_t p = 0;
    while (p <= list.size()) {
      std::size_t e = list.find(',', p);
      if (e == std::string::npos) e = list.size();
      std::string x = list.substr(p, e - p);
      x.erase(0, x.find_first_not_of(" \t"));
      x.erase(x.find_last_not_of(" \t") + 1);
      if (!x.empty()) a.push_back(x);
      p = e + 1;
    }
    if (a.empty()) return;
    std::lock_guard<std::mutex> l(mapsM);
    accountList = a;
    account = a[0];
  }
  void currentTime(long long t) override {
    {
      std::lock_guard<std::mutex> l(timeM);
      time = t;
      timeAsked = false;
    }
    timeCv.notify_all();
  }
  void tickSize(int id, TickType field, Decimal size) override {
    if (size.isUnset()) return;
    std::lock_guard<std::mutex> l(mapsM);
    const auto it = quotes.find(int(id));
    if (it != quotes.end()) it->second[int(field)] = num(size);
  }
  void tickPrice(int id, TickType field, double price, const TickAttrib&) override {
    std::lock_guard<std::mutex> l(mapsM);
    const auto it = quotes.find(int(id));
    if (it != quotes.end() && (price > 0 || int(field) == 36)) it->second[int(field)] = price;
  }
  void marketDataType(int id, int type) override {
    std::lock_guard<std::mutex> l(mapsM);
    if (quotes.count(int(id))) dataTypes[int(id)] = type;
  }
  void contractDetails(int reqId, const ContractDetails& d) override {
    if (auto r = reqOf(reqId)) {
      std::lock_guard<std::mutex> l(r->m);
      r->details.push_back(d);
    }
  }
  void contractDetailsEnd(int reqId) override {
    if (auto r = reqOf(reqId)) r->finish();
  }
  void historicalData(int reqId, const ::Bar& b) override {
    if (auto r = reqOf(int(reqId))) {
      Bar x;
      x.time = b.time, x.open = b.open, x.high = b.high, x.low = b.low, x.close = b.close, x.volume = b.volume.isUnset() ? NAN : num(b.volume);
      std::lock_guard<std::mutex> l(r->m);
      r->bars.push_back(x);
    }
  }
  void historicalDataEnd(int reqId, const std::string&, const std::string&) override {
    if (auto r = reqOf(reqId)) r->finish();
  }
  void newsProviders(const std::vector<NewsProvider>& ps) override {
    if (auto r = current(providersReq)) {
      {
        std::lock_guard<std::mutex> l(r->m);
        for (const auto& p : ps) r->news.push_back({"", p.providerCode, "", p.providerName});
      }
      r->finish();
    }
  }
  void historicalNews(int reqId, const std::string& at, const std::string& provider, const std::string& article, const std::string& headline) override {
    if (auto r = reqOf(reqId)) {
      std::lock_guard<std::mutex> l(r->m);
      r->news.push_back({at, provider, article, headline});
    }
  }
  void historicalNewsEnd(int reqId, bool hasMore) override {
    if (auto r = reqOf(reqId)) {
      {
        std::lock_guard<std::mutex> l(r->m);
        r->more = hasMore;
      }
      r->finish();
    }
  }
  void marketRule(int id, const std::vector<PriceIncrement>& inc) override {
    auto r = current(ruleReq);
    if (r && id == ruleId) {
      {
        std::lock_guard<std::mutex> l(r->m);
        r->increments = inc;
      }
      r->finish();
    }
  }
  void position(const std::string&, const ::Contract& c, Decimal pos, double avgCost) override {
    if (auto r = current(positionsReq)) {
      std::lock_guard<std::mutex> l(r->m);
      r->positions.push_back({shareOf(c), num(pos), avgCost});
    }
  }
  void positionEnd() override {
    if (auto r = current(positionsReq)) r->finish();
  }
  void updatePortfolio(const ::Contract& c, Decimal position, double marketPrice, double marketValue, double averageCost, double unrealizedPNL, double,
                       const std::string&) override {
    if (auto r = current(portfolioReq)) {
      std::lock_guard<std::mutex> l(r->m);
      r->holdings.push_back({shareOf(c), num(position), marketPrice, unrealizedPNL, averageCost, marketValue});
    }
  }
  void updateAccountValue(const std::string& key, const std::string& value, const std::string& currency, const std::string&) override {
    if (!current(portfolioReq)) return;
    std::lock_guard<std::mutex> l(mapsM);
    acct[key + (currency.empty() ? "" : ":" + currency)] = value;
  }
  void accountDownloadEnd(const std::string&) override {
    if (auto r = current(portfolioReq)) r->finish();
  }
  void openOrder(int orderId, const ::Contract& c, const ::Order& o, const OrderState& st) override {
    {
      std::lock_guard<std::mutex> l(idM);
      if (int(orderId) >= nextId && nextId >= 0) nextId = int(orderId) + 1;  // never an id an order IBKR lists already holds
    }
    if (o.whatIf) {  // the answer to wouldTake: no order of the account
      if (auto l = live(int(orderId), false)) {
        std::lock_guard<std::mutex> g(l->m);
        if (!st.warningText.empty()) l->log.push_back(st.warningText);
        if (st.commissionAndFees != UNSET_DOUBLE && st.commissionAndFees >= 0) l->fee = st.commissionAndFees, l->feeCurrency = st.commissionAndFeesCurrency;
        if (!deadStatus().count(l->status)) l->status = kWhatIf;
      }
      return;
    }
    if (auto l = live(int(orderId), false)) {
      std::lock_guard<std::mutex> g(l->m);
      if (l->permId == 0) l->permId = o.permId;
    }
    if (o.clientId == clientId) {  // this client id's own: changeable in place (only these: another's id is not ours)
      std::lock_guard<std::mutex> g(mapsM);
      placed.try_emplace(int(orderId), c, o);
    }
    if (auto r = current(openReq)) {
      std::lock_guard<std::mutex> l(r->m);
      r->ords.push_back(ordOf(c, o, &st));
    }
  }
  void openOrderEnd() override {
    if (auto r = current(openReq)) r->finish();
  }
  void completedOrder(const ::Contract& c, const ::Order& o, const OrderState& st) override {
    if (auto r = current(completedReq)) {
      std::lock_guard<std::mutex> l(r->m);
      r->ords.push_back(ordOf(c, o, &st));
    }
  }
  void completedOrdersEnd() override {
    if (auto r = current(completedReq)) r->finish();
  }
  void execDetails(int reqId, const ::Contract& c, const ::Execution& e) override {
    if (auto r = reqOf(reqId)) {
      std::lock_guard<std::mutex> l(r->m);
      r->execs.emplace_back(c, e);
    }
  }
  void execDetailsEnd(int reqId) override {
    if (auto r = reqOf(reqId)) r->finish();
  }
  void commissionAndFeesReport(const CommissionAndFeesReport& r) override {
    if (r.execId.empty()) return;
    std::lock_guard<std::mutex> l(mapsM);
    commissions[r.execId] = {r.commissionAndFees, r.realizedPNL};
  }
  void orderStatus(int id, const std::string& st, Decimal filled, Decimal remaining, double, long long permId, int, double, int, const std::string&,
                   double) override {
    auto l = live(int(id), true);
    std::lock_guard<std::mutex> g(l->m);
    l->status = st;
    l->filled = num(filled);
    l->remaining = num(remaining);
    if (permId != 0) l->permId = permId;
  }
  void error(int id, long long, int code, const std::string& msg, const std::string&) override {
    if (code == 2104 || code == 2106 || code == 2107 || code == 2108 || code == 2158 || code == 2119) return;  // data farm notices
    if (auto l = live(id, false)) {
      {
        std::lock_guard<std::mutex> g(l->m);
        l->log.push_back(std::to_string(code) + ": " + msg);
      }
      bool resend;
      {
        std::lock_guard<std::mutex> g(mapsM);
        resend = code == 103 && sent.count(id);
      }
      if (resend) {  // off the reader's thread (it must keep reading)
        std::thread([o = owner, id] { o->replace(id); }).detach();
        return;
      }
      // refused (2139 paper trading not acknowledged, 201 rejected, 203 not allowed, 110 price, 103 duplicate id)
      if (code == 2139 || code == 201 || code == 203 || code == 110 || code == 103) {
        std::lock_guard<std::mutex> g(l->m);
        l->status = "Inactive";
      }
      return;
    }
    if (auto r = reqOf(id); r && ((code != 2176 && code < 2100) || (r->asksNews && code >= 10000))) {  // a request failed (162 no data, 200 no such contract): it ends now
      {
        std::lock_guard<std::mutex> g(r->m);
        r->errors.push_back(std::to_string(code) + ": " + msg);
      }
      r->finish();
      return;
    }
    note(std::to_string(code) + ": " + msg);  // the data's messages too (354 not subscribed, 10089, 101 too many lines): diag reports them
  }
  void connectionClosed() override { note("the connection closed"); }
};

Ib::Ib() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }
Ib::~Ib() { close(); }

std::unique_ptr<Ib> Ib::connect(const std::string& host, int port, int clientId, int tries) {
  std::string last;
  for (int k = 0; k < tries; ++k) {
    auto ib = std::make_unique<Ib>();
    try {
      ib->open(host, port, clientId);
      return ib;
    } catch (const std::exception& e) {
      ib->close();
      last = e.what();
      if (k == tries - 1) break;
      std::cout << "  connecting as client " << clientId << ": " << last << "; again in 20 seconds" << std::endl;
      ib->sleep(20);
    }
  }
  throw std::runtime_error(last);
}

std::unique_ptr<Ib> Ib::connect(int clientId) {
  const char* h = std::getenv("IB_HOST");
  const char* p = std::getenv("IB_PORT");
  return connect(h && *h ? h : "127.0.0.1", p && *p ? std::atoi(p) : 4002, clientId, 3);
}

void Ib::open(const std::string& host, int port, int clientId) {
  auto& m = *impl_;
  if (!m.client.eConnect(host.c_str(), port, clientId)) throw std::runtime_error("IB Gateway did not accept the API connection at " + host + ":" + std::to_string(port));
  m.clientId = clientId;
  m.reader = std::make_unique<EReader>(&m.client, &m.signal);
  m.reader->start();
  m.pump = std::thread([&m] {
    while (m.client.isConnected()) {
      m.signal.waitForSignal();
      try {
        m.reader->processMsgs();
      } catch (const std::exception& e) {
        m.note(std::string("reader: ") + e.what());
      }
    }
  });
  std::unique_lock<std::mutex> l(m.readyM);
  if (!m.readyCv.wait_for(l, std::chrono::seconds(20), [&] { return m.ready; }))
    throw std::runtime_error("IB Gateway connected but sent no order id within 20 seconds");
}

bool Ib::connected() const { return impl_->client.isConnected(); }
std::string Ib::account() const {
  std::lock_guard<std::mutex> l(impl_->mapsM);
  return impl_->account;
}
std::vector<std::string> Ib::accounts() const {
  std::lock_guard<std::mutex> l(impl_->mapsM);
  return impl_->accountList;
}

void Ib::close() {
  auto& m = *impl_;
  // IBKR's client joins its reader's thread in eDisconnect (the reader registers itself with the client) and again in
  // the reader's destructor: a thread joined twice, undefined, the bridge's crashes (8 Dec 2026: EReader::~EReader in
  // every crash's stack). Unregistered, the reader's thread is joined once, by its destructor; it ends by itself once
  // the socket is closed.
  m.client.registerEReader(nullptr);
  if (m.client.isConnected()) m.client.eDisconnect();
  m.signal.issueSignal();  // the pump wakes, sees the connection closed and ends
  if (m.pump.joinable()) m.pump.join();
  m.reader.reset();
}

void Ib::sleep(double seconds) { std::this_thread::sleep_for(std::chrono::milliseconds(long(seconds * 1000))); }

// --- requests
namespace {
// The one listing IBKR's answer names (several: the one whose primary is the exchange asked for, when exactly one is).
Share pick(const std::vector<ContractDetails>& details, const Share& s) {
  std::vector<std::pair<long, ::Contract>> byId;
  const auto add = [](std::vector<std::pair<long, ::Contract>>& v, const ::Contract& c) {
    for (const auto& x : v)
      if (x.first == c.conId) return;
    v.emplace_back(c.conId, c);
  };
  for (const auto& x : details) add(byId, x.contract);
  if (byId.size() > 1 && !s.primaryExchange.empty()) {
    std::vector<std::pair<long, ::Contract>> on;
    for (const auto& x : details)
      if (x.contract.primaryExchange == s.primaryExchange) add(on, x.contract);
    if (on.size() == 1) byId = on;
  }
  if (byId.size() != 1) return {};
  const Share q = shareOf(byId[0].second);
  return q.conId == 0 ? Share{} : q;
}
}  // namespace

Share Ib::qualifyOne(const Share& s) {
  auto& m = *impl_;
  const int id = ++m.reqIds;
  auto r = m.req(id);
  m.send([&](auto& c) { c.reqContractDetails(id, contractOf(s)); });
  const bool ok = r->wait(kRequestTimeout);
  m.drop(id);
  if (!ok) return {};
  std::lock_guard<std::mutex> l(r->m);
  return pick(r->details, s);
}

// A day's bars alone: IBKR's delayed bars are the session before's for the market's first quarter of an hour, and taken
// as today's they had every position judged, and its bracket moved, on yesterday's close (29 Dec, ACN and ANF at 14:36).
Ib::DayBars Ib::dayBars(const std::vector<Bar>& all, const std::string& day) {
  std::string want = day;
  std::erase(want, '-');
  const auto dayOf = [](const Bar& b) { return b.time.substr(0, 8); };
  DayBars d;
  for (std::size_t q = 0; q < all.size(); ++q)
    if (dayOf(all[q]) < want) d.prevClose = all[q].close;
    else if (dayOf(all[q]) == want && q + 1 < all.size()) d.bars.push_back({all[q].open, all[q].high, all[q].low, all[q].close});
  return d;
}

// 5-minute bars: read once per 5 minutes per share (kept for every step that asks in them), two sessions at a time
// (the session before's close kept with them, for lastClose).
// A request IBKR does not answer in its time: no more asked in those 5 minutes (the bars last kept), so a check whose
// shares' bars go unanswered waits one request's time, not every share's (16 Dec: 13 minutes, every market's checks).
std::vector<std::array<double, 4>> Ib::todayBars(const Share& s, int minutes, const std::string& day) {
  if (minutes == 1) return dayBars(history(s, "", "1 D", "1 min", 30, "1-minute bars"), day).bars;
  const std::string key = s.conId ? std::to_string(s.conId) : s.symbol + "@" + s.exchange;
  const long long period = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() / 300;
  {
    std::lock_guard<std::mutex> l(barsM_);
    const auto it = barsKept_.find(key);
    if (it != barsKept_.end() && it->second.period == period && it->second.day == day) return it->second.bars;
    if (barsQuiet_ == period) return it != barsKept_.end() && it->second.day == day ? it->second.bars : std::vector<std::array<double, 4>>{};
  }
  const auto all = intradayBars(s, "", "2 D", 30);
  if (all.empty() && unanswered(barsError())) {
    std::lock_guard<std::mutex> l(barsM_);
    barsQuiet_ = period;
    const auto it = barsKept_.find(key);
    return it != barsKept_.end() && it->second.day == day ? it->second.bars : std::vector<std::array<double, 4>>{};
  }
  const Kept k{dayBars(all, day), period, day};
  std::lock_guard<std::mutex> l(barsM_);
  barsKept_[key] = k;
  return k.bars;
}
void Ib::each(std::size_t n, const std::function<void(std::size_t)>& work) {
  std::atomic<std::size_t> next{0};
  std::vector<std::thread> side;
  for (std::size_t w = 0; w < std::min(n, kSideBySide); ++w)
    side.emplace_back([&] {
      for (std::size_t k; (k = next++) < n;) work(k);
    });
  for (auto& t : side) t.join();
}
double Ib::lastClose(const Share& s) {
  std::lock_guard<std::mutex> l(barsM_);
  const auto it = barsKept_.find(s.conId ? std::to_string(s.conId) : s.symbol + "@" + s.exchange);
  return it == barsKept_.end() ? NAN : it->second.prevClose;
}

bool Ib::modify(int orderId, double limit, double aux, double qty) {
  auto& m = *impl_;
  std::pair<::Contract, ::Order> x;
  {
    std::lock_guard<std::mutex> l(m.mapsM);
    const auto it = m.placed.find(orderId);
    if (it == m.placed.end()) return false;
    if (limit != 0) it->second.second.lmtPrice = limit;
    if (aux != 0) it->second.second.auxPrice = aux;
    if (qty > 0) it->second.second.totalQuantity = DecimalFunctions::doubleToDecimal(qty);
    it->second.second.transmit = true;
    x = it->second;
  }
  m.send([&](auto& c) { c.placeOrder(orderId, x.first, x.second); });
  return true;
}

Share Ib::qualify(const Share& s) {
  Share q = qualifyOne(s);
  if (q.valid() || s.conId != 0 || s.symbol.empty()) return q;
  // Xetra's ETFs are IBIS2 at IBKR, not IBIS (24 Nov); then IBKR's SMART routing with the listing exchange as its primary
  if (s.exchange == "IBIS") {
    if ((q = qualifyOne({0, s.symbol, "IBIS2", "", s.currency})).valid()) return q;
    if ((q = qualifyOne({0, s.symbol, "SMART", "IBIS2", s.currency})).valid()) return q;
  }
  if (!s.exchange.empty() && s.exchange != "SMART")
    if ((q = qualifyOne({0, s.symbol, "SMART", s.exchange, s.currency})).valid()) return q;
  return {};
}

Share Ib::exitShare(const Share& s) {
  const Share q = qualify({s.conId, s.conId != 0 ? "" : s.symbol, "", "", s.conId != 0 ? "" : s.currency, s.secType});
  if (!q.valid()) return {};
  return q.routed(q.secType == "CFD" ? "SMART" : !q.primaryExchange.empty() ? q.primaryExchange : q.exchange);
}

Ticks Ib::ticks(const Share& s) {
  auto& m = *impl_;
  const int id = ++m.reqIds;
  auto r = m.req(id);
  m.send([&](auto& c) { c.reqContractDetails(id, contractOf(s)); });
  const bool ok = r->wait(kRequestTimeout);
  m.drop(id);
  Ticks t{{}, 0.01, 1};
  ContractDetails d;
  {
    std::lock_guard<std::mutex> l(r->m);
    if (!ok || r->details.empty()) return t;
    d = r->details[0];
  }
  const auto split = [](const std::string& x) {
    std::vector<std::string> v;
    std::size_t p = 0;
    while (p <= x.size()) {
      std::size_t e = x.find(',', p);
      if (e == std::string::npos) e = x.size();
      if (e > p) v.push_back(x.substr(p, e - p));
      p = e + 1;
    }
    return v;
  };
  const auto ids = split(d.marketRuleIds), exs = split(d.validExchanges);
  std::string rid;
  const auto at = std::find(exs.begin(), exs.end(), s.exchange);
  if (!s.exchange.empty() && at != exs.end() && ids.size() == exs.size()) rid = ids[std::size_t(at - exs.begin())];
  else if (!ids.empty()) rid = ids[0];
  if (!rid.empty()) {
    std::lock_guard<std::mutex> call(m.callM);
    for (int k = 0; k < 2 && t.ladder.empty(); ++k) {  // asked again once: without it a price can fall between two steps
      auto rr = std::make_shared<Req>();
      m.ruleId = std::atoi(rid.c_str());
      m.set(m.ruleReq, rr);
      m.send([&](auto& c) { c.reqMarketRule(m.ruleId); });
      const bool got = rr->wait(10);
      m.set(m.ruleReq, nullptr);
      std::lock_guard<std::mutex> l(rr->m);
      if (got)
        for (const auto& p : rr->increments) t.ladder.emplace_back(p.lowEdge, p.increment);
    }
    std::sort(t.ladder.begin(), t.ladder.end());
  }
  t.minTick = d.minTick;
  t.magnifier = d.priceMagnifier > 0 ? d.priceMagnifier : 1.0;
  return t;
}

std::string& Ib::barsError() {
  thread_local std::string e;
  return e;
}

std::vector<Bar> Ib::history(const Share& s, const std::string& end, const std::string& duration, const std::string& size, int seconds, const std::string& what,
                             const std::string& show) {
  auto& m = *impl_;
  const int id = ++m.reqIds;
  auto r = m.req(id);
  m.send([&](auto& c) { c.reqHistoricalData(id, contractOf(s), end, duration, size, s.secType == "CFD" && show == "TRADES" ? "MIDPOINT" : show, s.secType == "CFD" ? 0 : 1, 1, false, TagValueListSPtr()); });  // a CFD: its whole day, it is traded after the close
  const bool ok = r->wait(seconds);
  m.drop(id);
  if (!ok) {
    std::lock_guard<std::mutex> g(m.sendM);
    m.client.cancelHistoricalData(id);
    barsError() = "exception: " + what + ": no answer from IBKR in " + std::to_string(seconds) + " s";
    return {};
  }
  std::lock_guard<std::mutex> l(r->m);
  barsError() = r->errors.empty() ? (r->bars.empty() ? "no error: no bars" : "") : r->errors.back();
  return r->bars;
}

std::vector<Bar> Ib::bars(const Share& s, const std::string& duration, int seconds) { return history(s, "", duration, "1 day", seconds, "daily bars"); }
std::vector<Bar> Ib::dailyBars(const Share& s, const std::string& end, const std::string& duration, int seconds) { return history(s, end, duration, "1 day", seconds, "daily bars"); }
std::vector<Bar> Ib::intradayBars(const Share& s, const std::string& end, const std::string& duration, int seconds) {
  return history(s, end, duration, "5 mins", seconds, "5-minute bars");
}
std::vector<Bar> Ib::quoteBars(const Share& s, const std::string& duration, int seconds) { return history(s, "", duration, "5 mins", seconds, "5-minute quotes", "BID_ASK"); }

std::vector<std::string> Ib::newsProviders() {
  auto& m = *impl_;
  auto r = std::make_shared<Req>();
  std::lock_guard<std::mutex> call(m.callM);
  m.set(m.providersReq, r);
  m.send([&](auto& c) { c.reqNewsProviders(); });
  const bool ok = r->wait(kRequestTimeout);
  m.set(m.providersReq, nullptr);
  std::lock_guard<std::mutex> l(r->m);
  std::vector<std::string> out;
  for (const auto& p : r->news) out.push_back(p.provider);
  barsError() = !ok ? "exception: news providers: no answer from IBKR in " + std::to_string(kRequestTimeout) + " s" : out.empty() ? "no news provider for this account" : "";
  return out;
}

std::pair<std::vector<Headline>, bool> Ib::news(const Share& s, const std::string& providers, const std::string& before) {
  auto& m = *impl_;
  const int id = ++m.reqIds;
  auto r = m.req(id);
  r->asksNews = true;
  // IBKR's "start" is where the newest is taken from, back in time; with a start its "end" is not read. A start ten years
  // ago asks for what is older than that: nothing.
  m.send([&](auto& c) { c.reqHistoricalNews(id, s.conId, providers, before, "", 300, TagValueListSPtr()); });
  const bool ok = r->wait(kRequestTimeout);
  m.drop(id);
  std::lock_guard<std::mutex> l(r->m);
  barsError() = !ok ? "exception: news: no answer from IBKR in " + std::to_string(kRequestTimeout) + " s" : r->errors.empty() ? "" : r->errors.back();
  return {r->news, ok && r->more};
}

int Ib::stream(const Share& s, const std::string& generic, int type) {
  auto& m = *impl_;
  const int id = ++m.reqIds;
  {
    std::lock_guard<std::mutex> l(m.mapsM);
    m.quotes[id] = {};
  }
  m.send([&](auto& c) { c.reqMarketDataType(type), c.reqMktData(id, contractOf(s), generic, false, false, TagValueListSPtr()); });
  return id;
}
void Ib::unstream(int id) {
  impl_->send([&](auto& c) { c.cancelMktData(id); });
  std::lock_guard<std::mutex> l(impl_->mapsM);
  impl_->quotes.erase(id);
  impl_->dataTypes.erase(id);
}
std::map<std::string, double> Ib::fields(int id) const {
  std::map<int, double> q;
  {
    std::lock_guard<std::mutex> l(impl_->mapsM);
    const auto it = impl_->quotes.find(id);
    if (it != impl_->quotes.end()) q = it->second;
  }
  std::map<std::string, double> out;
  for (const auto& [k, v] : q) {
    std::string n;
    switch (k) {
      case 0: case 69: n = "bidSize"; break;
      case 1: case 66: n = "bid"; break;
      case 2: case 67: n = "ask"; break;
      case 3: case 70: n = "askSize"; break;
      case 4: case 68: n = "last"; break;
      case 6: case 72: n = "high"; break;
      case 7: case 73: n = "low"; break;
      case 8: case 74: n = "volume"; break;
      case 9: case 75: n = "close"; break;
      case 14: case 76: n = "open"; break;
      case 34: n = "auctionVolume"; break;
      case 35: n = "auctionPrice"; break;
      case 36: n = "auctionImbalance"; break;
      default: continue;
    }
    const bool price = !(n.size() >= 4 && n.compare(n.size() - 4, 4, "Size") == 0) && n != "volume" && n.rfind("auctionV", 0) != 0 && n != "auctionImbalance";
    if (std::isfinite(v) && std::fabs(v) < 1e300 && (price ? v > 0 : v > -1e300)) out[n] = v;
  }
  return out;
}
int Ib::dataType(int id) const {
  std::lock_guard<std::mutex> l(impl_->mapsM);
  const auto it = impl_->dataTypes.find(id);
  return it == impl_->dataTypes.end() ? 0 : it->second;
}
int Ib::dataDelayMinutes(const Share& s) {
  const int id = stream(s, "", 3);  // real time where the account has it, else delayed: IBKR says which (1/2 or 3/4)
  int t = 0;
  for (int i = 0; i < 16 && (t = dataType(id)) == 0; ++i) sleep(0.25);
  unstream(id);
  return t == 1 || t == 2 ? 0 : 20;  // real time (or its frozen copy) only when IBKR says so; delayed or no answer: delayed
}
// Many quotes at once: 40 shares at a time (the account's market data lines: 100), each batch's requests and
// cancellations 30 ms apart (IBKR's API takes at most 50 messages a second and drops a client that sends more), each
// batch given up to 6 seconds for every share's last price and one more for the rest of its fields.
std::vector<std::map<std::string, double>> Ib::quotes(const std::vector<Share>& shares) {
  std::vector<std::map<std::string, double>> out(shares.size());
  constexpr std::size_t kBatch = 40;
  for (std::size_t i = 0; i < shares.size(); i += kBatch) {
    const std::size_t n = std::min(kBatch, shares.size() - i);
    std::vector<int> ids;
    for (std::size_t k = 0; k < n; ++k) {
      ids.push_back(stream(shares[i + k], "", 4));
      sleep(0.03);
    }
    for (int t = 0; t < 12; ++t) {
      sleep(0.5);
      bool all = true;
      for (int id : ids) all = all && fields(id).count("last");
      if (all) break;
    }
    sleep(1.0);
    for (std::size_t k = 0; k < n; ++k) {
      out[i + k] = fields(ids[k]);
      unstream(ids[k]);
      sleep(0.03);
    }
  }
  return out;
}
std::map<std::string, double> Ib::quote(const Share& s, double seconds, const std::vector<std::string>& want) {
  const int id = stream(s, "", 4);
  std::map<std::string, double> got;
  for (int i = 0; i < seconds * 2; ++i) {
    sleep(0.5);
    got = fields(id);
    bool any = false;
    for (const auto& w : want) any = any || got.count(w);
    if (any) {
      sleep(1.0);  // the rest of the quote's fields
      got = fields(id);
      break;
    }
  }
  unstream(id);
  return got;
}

long long Ib::serverTime(int seconds) {
  auto& m = *impl_;
  {
    std::lock_guard<std::mutex> l(m.timeM);
    m.timeAsked = true;
  }
  m.send([](auto& c) { c.reqCurrentTime(); });
  std::unique_lock<std::mutex> l(m.timeM);
  return m.timeCv.wait_for(l, std::chrono::seconds(seconds), [&] { return !m.timeAsked; }) ? m.time : 0;
}

std::vector<std::string> Ib::notes() const {
  std::lock_guard<std::mutex> l(impl_->mapsM);
  return impl_->notesList;
}

std::map<std::string, std::string> Ib::accountValues() const {
  std::lock_guard<std::mutex> l(impl_->mapsM);
  return impl_->acct;
}

double Ib::referenceClose(const Share& s) {
  const auto b = bars(s, "2 D", 20);
  if (!b.empty() && b.back().close > 0) return b.back().close;
  const auto q = quote(s, 8, {"close", "last"});
  if (q.count("close")) return q.at("close");
  if (q.count("last")) return q.at("last");
  return NAN;
}

double Ib::floorPrice(const Share& s) {
  std::vector<double> lows;
  const auto b = bars(s, "1 M", 20);
  for (std::size_t i = b.size() > 20 ? b.size() - 20 : 0; i < b.size(); ++i)
    if (b[i].low > 0) lows.push_back(b[i].low);
  if (lows.empty()) {
    const auto q = quote(s, 10, {"low", "last", "bid", "close"});
    for (const char* k : {"low", "last", "bid", "close"})
      if (q.count(k)) lows.push_back(q.at(k));
  }
  if (lows.empty()) return NAN;
  const double lo = *std::min_element(lows.begin(), lows.end());
  return roundTo(lo, ticks(s).at(lo), "down");
}

std::vector<Position> Ib::positions() {
  auto& m = *impl_;
  std::lock_guard<std::mutex> call(m.callM);
  auto r = std::make_shared<Req>();
  m.set(m.positionsReq, r);
  m.send([](auto& c) { c.reqPositions(); });
  const bool ok = r->wait(kRequestTimeout);
  m.send([](auto& c) { c.cancelPositions(); });
  m.set(m.positionsReq, nullptr);
  if (!ok) throw std::runtime_error("positions: no answer from IBKR in " + std::to_string(kRequestTimeout) + " s");
  std::lock_guard<std::mutex> l(r->m);
  return r->positions;
}

std::vector<Holding> Ib::portfolio() {
  auto& m = *impl_;
  std::lock_guard<std::mutex> call(m.callM);
  auto r = std::make_shared<Req>();
  m.set(m.portfolioReq, r);
  const std::string a = account();
  m.send([&](auto& c) { c.reqAccountUpdates(true, a); });
  const bool ok = r->wait(kRequestTimeout);
  m.send([&](auto& c) { c.reqAccountUpdates(false, a); });
  m.set(m.portfolioReq, nullptr);
  if (!ok) throw std::runtime_error("portfolio: no answer from IBKR in " + std::to_string(kRequestTimeout) + " s");
  std::vector<Holding> out;
  std::lock_guard<std::mutex> l(r->m);
  for (const auto& h : r->holdings) {  // one per contract, the last
    const auto it = std::find_if(out.begin(), out.end(), [&](const Holding& x) { return x.share.conId == h.share.conId; });
    if (it != out.end()) *it = h;
    else out.push_back(h);
  }
  return out;
}

std::vector<Ord> Ib::openOrders() {
  auto& m = *impl_;
  std::lock_guard<std::mutex> call(m.callM);
  auto r = std::make_shared<Req>();
  m.set(m.openReq, r);
  m.send([](auto& c) { c.reqAllOpenOrders(); });
  const bool ok = r->wait(kRequestTimeout);
  m.set(m.openReq, nullptr);
  if (!ok) throw std::runtime_error("open orders: no answer from IBKR in " + std::to_string(kRequestTimeout) + " s");
  std::vector<Ord> out;
  std::vector<long long> keys;
  std::lock_guard<std::mutex> l(r->m);
  for (Ord o : r->ords) {
    if (auto lv = m.live(o.orderId, false)) {  // its latest status, when it is the same order
      std::lock_guard<std::mutex> g(lv->m);
      if (!lv->status.empty() && !(o.permId != 0 && lv->permId != 0 && lv->permId != o.permId)) o.status = lv->status, o.filled = lv->filled, o.remaining = lv->remaining;
    }
    const long long key = o.permId != 0 ? o.permId : -(long long)o.orderId;
    const auto at = std::find(keys.begin(), keys.end(), key);
    if (at != keys.end()) out[std::size_t(at - keys.begin())] = o;
    else keys.push_back(key), out.push_back(o);
  }
  return out;
}

std::vector<Ord> Ib::completedOrders() {
  auto& m = *impl_;
  std::lock_guard<std::mutex> call(m.callM);
  auto r = std::make_shared<Req>();
  m.set(m.completedReq, r);
  m.send([](auto& c) { c.reqCompletedOrders(false); });
  const bool ok = r->wait(20);
  m.set(m.completedReq, nullptr);
  if (!ok) {
    std::cerr << "  completed orders: no answer from IBKR in 20 s; without them" << std::endl;
    return {};
  }
  std::lock_guard<std::mutex> l(r->m);
  return r->ords;
}

std::vector<Fill> Ib::fills() {
  auto& m = *impl_;
  const int id = ++m.reqIds;
  auto r = m.req(id);
  m.send([&](auto& c) { c.reqExecutions(id, ExecutionFilter()); });
  const bool ok = r->wait(kRequestTimeout);
  m.drop(id);
  if (!ok) throw std::runtime_error("fills: no answer from IBKR in " + std::to_string(kRequestTimeout) + " s");
  sleep(0.5);  // their commission reports follow the list
  std::vector<Fill> out;
  std::lock_guard<std::mutex> l(r->m);
  for (const auto& [c, e] : r->execs) {
    Fill f;
    f.share = shareOf(c), f.side = e.side, f.shares = num(e.shares), f.price = e.price, f.ref = e.orderRef, f.permId = e.permId, f.execId = e.execId, f.time = hhmmUtc(e.time);
    std::lock_guard<std::mutex> g(m.mapsM);
    const auto cr = m.commissions.find(e.execId);
    if (cr != m.commissions.end()) f.commission = cr->second.first, f.realizedPnl = cr->second.second;
    out.push_back(f);
  }
  return withNoted(out, std::filesystem::path(historyDir()) / "fills.json", clock()());
}

std::string Ib::hhmmUtc(const std::string& t) {
  using namespace std::chrono;
  std::string s = t;
  s.erase(0, s.find_first_not_of(" \t"));
  s.erase(s.find_last_not_of(" \t") + 1);
  if (s.empty()) return "";
  std::vector<std::string> p;
  std::size_t a = 0;
  while (a < s.size()) {
    std::size_t e = s.find_first_of(" \t", a);
    if (e == std::string::npos) e = s.size();
    if (e > a) p.push_back(s.substr(a, e - a));
    a = e + 1;
  }
  try {
    if (p.size() >= 3) {
      const sys_seconds naive = parseStamp(p[0] + "-" + p[1]);
      const local_seconds local{naive.time_since_epoch()};
      const auto utc = locate_zone(p[2])->to_sys(local);
      return std::format("{:%H:%M}", utc);
    }
    const std::string x = p[0].find('-') != std::string::npos ? p[0] : p[0] + "-" + (p.size() > 1 ? p[1] : "00:00:00");
    return std::format("{:%H:%M}", parseStamp(x));
  } catch (...) {
    return "";
  }
}

// An order as IBKR's client takes it.
static ::Order orderOf(const NewOrder& n) {
  ::Order o;
  o.action = n.action;
  o.orderType = n.type;
  o.totalQuantity = DecimalFunctions::doubleToDecimal(n.qty);
  if (n.limit != 0) o.lmtPrice = n.limit;
  if (n.aux != 0) o.auxPrice = n.aux;
  if (n.trailPercent != 0) o.trailingPercent = n.trailPercent;
  if (n.trailStop != 0) o.trailStopPrice = n.trailStop;
  if (n.limitOffset != 0) o.lmtPriceOffset = n.limitOffset;
  if (!n.ref.empty()) o.orderRef = n.ref;
  if (!n.tif.empty()) o.tif = n.tif;
  if (!n.goodTill.empty()) o.goodTillDate = n.goodTill;
  if (n.parentId != 0) o.parentId = n.parentId;
  if (!n.ocaGroup.empty()) o.ocaGroup = n.ocaGroup, o.ocaType = 1;  // a fill cancels the others (with block)
  o.transmit = n.transmit, o.outsideRth = n.outside;
  return o;
}

// Every order the bridge sends, whichever step or endpoint asks: what the account's risk limits refuse (bridge/risk.hpp)
// never leaves, its fate dead with the reason; nor does the take-profit or stop of a buy that did not.
int Ib::place(const Share& s, const NewOrder& n) {
  auto& m = *impl_;
  int id;
  {
    std::lock_guard<std::mutex> l(m.idM);
    id = m.nextId++;
  }
  std::string why;
  if (n.parentId != 0)
    if (auto parent = m.live(n.parentId, false)) {
      std::lock_guard<std::mutex> l(parent->m);
      if (deadStatus().count(parent->status)) why = "its buy was not sent";
    }
  std::unique_ptr<risk::Lock> lock;  // a buy's until it is sent: the next one checked counts it
  try {
    if (n.action == "BUY" && why.empty()) lock = std::make_unique<risk::Lock>(historyDir());
    if (why.empty()) why = risk::refused(*this, s, n, historyDir());
  } catch (const std::exception& e) {
    if (n.action == "BUY") why = e.what();
  }
  if (!why.empty()) {
    auto l = std::make_shared<Live>();
    l->status = "Inactive", l->log.push_back(risk::kSays + why);
    std::lock_guard<std::mutex> g(m.mapsM);
    m.orders[id] = l;
    return id;
  }
  const ::Order o = orderOf(n);
  const ::Contract k = contractOf(s);
  {
    std::lock_guard<std::mutex> l(m.mapsM);
    m.orders[id] = std::make_shared<Live>();
    if (n.parentId == 0 && n.transmit) m.sent[id] = {k, o};
    m.placed[id] = {k, o};
  }
  m.send([&](auto& c) { c.placeOrder(id, k, o); });
  return id;
}

// The order checked and not placed: the risk limits, as place() asks them, then IBKR's what-if, which checks an order as a
// real one and answers with its margin (openOrder below) or refuses it (error). Never among the orders placed.
Fate Ib::wouldTake(const Share& s, const NewOrder& n) {
  auto& m = *impl_;
  if (n.action == "BUY") {
    try {
      const risk::Lock lock(historyDir());
      if (const std::string why = risk::refused(*this, s, n, historyDir()); !why.empty()) return {"dead", {risk::kSays + why}};
    } catch (const std::exception& e) {
      return {"dead", {risk::kSays + e.what()}};
    }
  }
  int id;
  {
    std::lock_guard<std::mutex> l(m.idM);
    id = m.nextId++;
  }
  ::Order o = orderOf(n);
  o.whatIf = true;
  const ::Contract k = contractOf(s);
  const auto l = std::make_shared<Live>();
  {
    std::lock_guard<std::mutex> g(m.mapsM);
    m.orders[id] = l;
  }
  m.send([&](auto& c) { c.placeOrder(id, k, o); });
  for (int i = 0; i < 30; ++i) {
    sleep(0.5);
    std::lock_guard<std::mutex> g(l->m);
    if (l->status == kWhatIf) return {"taken", l->log, l->fee, l->feeCurrency};
    if (deadStatus().count(l->status)) return {"dead", l->log};
  }
  std::lock_guard<std::mutex> g(l->m);
  return {l->log.empty() ? "unknown" : "dead", l->log};  // an error and no margin: refused, whatever its code
}

// IBKR refused an order's id as a duplicate (103: an id an earlier session's order still holds; 24 Nov, APAC): the
// order again under a fresh id, once; the same Live follows both ids. Only a top-level order.
bool Ib::replace(int id) {
  auto& m = *impl_;
  std::pair<::Contract, ::Order> x;
  std::shared_ptr<Live> l;
  {
    std::lock_guard<std::mutex> g(m.mapsM);
    const auto it = m.sent.find(id);
    const auto lo = m.orders.find(id);
    if (it == m.sent.end() || lo == m.orders.end()) return false;
    x = it->second;
    l = lo->second;
    m.sent.erase(it);
  }
  int fresh;
  {
    std::lock_guard<std::mutex> g(m.idM);
    if (m.nextId <= id) m.nextId = id + 1;
    fresh = m.nextId++;
  }
  {
    std::lock_guard<std::mutex> g(m.mapsM);
    m.orders[fresh] = l;
  }
  {
    std::lock_guard<std::mutex> g(l->m);
    l->log.push_back("placed again as order " + std::to_string(fresh) + " (IBKR refused id " + std::to_string(id) + " as a duplicate)");
  }
  m.send([&](auto& c) { c.placeOrder(fresh, x.first, x.second); });
  return true;
}

void Ib::cancel(int orderId) {
  impl_->send([&](auto& c) { c.cancelOrder(orderId, OrderCancel()); });
}

// Where an order stands after up to `seconds`: live (Submitted or PreSubmitted), filled, or dead (cancelled, inactive,
// refused). Without a clear status, whether IBKR lists it among its open orders, else its fills.
Fate Ib::fate(int orderId, int seconds) {
  auto l = impl_->live(orderId, true);
  const auto status = [&] {
    std::lock_guard<std::mutex> g(l->m);
    return l->status;
  };
  for (int i = 0; i < seconds * 2; ++i) {
    sleep(0.5);
    const std::string st = status();
    if (st == "Filled" || deadStatus().count(st) || st == "Submitted" || st == "PreSubmitted") break;
  }
  std::vector<std::string> msgs;
  long long permId;
  {
    std::lock_guard<std::mutex> g(l->m);
    static const std::regex numbers("\\d+\\.\\d+");
    for (const auto& m : l->log) {
      std::string x = m.starts_with(risk::kSays) ? m : std::regex_replace(m, numbers, "#");
      if (x.size() > 160 && !m.starts_with(risk::kSays)) x = x.substr(0, 160);
      if (std::find(msgs.begin(), msgs.end(), x) == msgs.end()) msgs.push_back(x);
    }
    permId = l->permId;
  }
  const std::string st = status();
  if (st == "Filled") return {"filled", msgs};
  if (deadStatus().count(st)) return {"dead", msgs};
  if (st == "Submitted" || st == "PreSubmitted") return {"live", msgs};
  try {
    for (const auto& o : openOrders())
      if (!o.dead() && (o.orderId == orderId || (permId != 0 && o.permId == permId))) return {"live", msgs};
    for (const auto& f : fills())
      if (permId != 0 && f.permId == permId) return {"filled", msgs};
  } catch (const std::exception& e) {
    msgs.push_back(e.what());
  }
  return {"dead", msgs};
}

}  // namespace bridge
