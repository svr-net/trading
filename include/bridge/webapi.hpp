// IBKR through its Web API (api.ibkr.com over HTTPS, OAuth 1.0a: bridge/oauth.hpp) behind the Broker interface: the
// bridge with no IB Gateway and no NAS, running wherever it is started (GitHub Actions). The same answers the hold book
// and the day's steps get from the socket client (bridge/ib.hpp), from the Web API's endpoints:
//   contracts   trsrv/stocks (by symbol), trsrv/secdef (by conid), iserver/contract/{conid}/info-and-rules (ticks)
//   bars        iserver/marketdata/history
//   account     portfolio/{account}/positions/0
//   orders      iserver/account/{account}/orders (a bracket in one request, children linked by the parent's cOID;
//               IBKR's questions answered yes through iserver/reply), iserver/account/orders, .../order/status/{id},
//               DELETE .../order/{id}; fills: iserver/account/trades
// Each order's cOID is its ref with a unique tail (ref#tail: IBKR wants one per order, the bridge's refs name a day's
// book): every ref read back is cut at '#'. IBKR's order ids (10 digits and more) are kept behind small handles. The
// Web API takes no good-till time: a GTD order is refused at once as IBKR refuses one (the hold book then places a day
// order). The transport is a function, so the checks run it against a scripted IBKR (tests/bridge/webapi_check.cpp).
#pragma once

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/broker.hpp"
#include "bridge/csv.hpp"
#include "bridge/holds.hpp"
#include "bridge/oauth.hpp"

namespace bridge {

struct HttpReply {
  long code = 0;
  std::string body, error;  // error: no answer (the transfer failed)
};
// method, path (under the API root, e.g. "iserver/accounts"), query, JSON body ("" none)
using Transport = std::function<HttpReply(const std::string&, const std::string&, const std::map<std::string, std::string>&, const std::string&)>;

namespace webapi {

using json = nlohmann::json;

inline std::string urlEncode(const std::string& s) {
  static const char* d = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += char(c);
    else o += '%', o += d[c >> 4], o += d[c & 15];
  }
  return o;
}

// The HTTPS transport: each request signed with the live session token (as ibind: the URL without its query).
inline Transport https(const oauth::Keys& keys, const std::string& liveSessionToken, const std::string& root) {
  return [keys, liveSessionToken, root](const std::string& method, const std::string& path, const std::map<std::string, std::string>& query,
                                        const std::string& body) {
    HttpReply r;
    std::string url = root + path, q;
    for (const auto& [k, v] : query) q += (q.empty() ? "?" : "&") + urlEncode(k) + "=" + urlEncode(v);
    CURL* c = curl_easy_init();
    if (!c) return r.error = "curl_easy_init", r;
    curl_slist* h = nullptr;
    h = curl_slist_append(h, ("Authorization: " + oauth::signedRequest(keys, liveSessionToken, method, url)).c_str());
    h = curl_slist_append(h, "Accept: */*");
    if (!body.empty()) h = curl_slist_append(h, "Content-Type: application/json");
    const std::string full = url + q;
    curl_easy_setopt(c, CURLOPT_URL, full.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "ofm-bridge");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method.c_str());
    if (!body.empty() || method == "POST") {
      curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
      curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, long(body.size()));
    }
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](char* p, size_t s, size_t n, void* u) {
      static_cast<std::string*>(u)->append(p, s * n);
      return s * n;
    });
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
    const CURLcode e = curl_easy_perform(c);
    if (e != CURLE_OK) r.error = curl_easy_strerror(e);
    else curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.code);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    return r;
  };
}

// The live session token: the Diffie-Hellman exchange with IBKR, checked against IBKR's own signature of it.
inline std::string liveSessionToken(const oauth::Keys& k, const std::string& root) {
  const std::string url = root + "oauth/live_session_token";
  const auto req = oauth::tokenRequest(k, url);
  CURL* c = curl_easy_init();
  std::string body;
  curl_slist* h = curl_slist_append(nullptr, ("Authorization: " + req.authorization).c_str());
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "ofm-bridge");
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
  curl_easy_setopt(c, CURLOPT_POST, 1L);
  curl_easy_setopt(c, CURLOPT_POSTFIELDS, "");
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](char* p, size_t s, size_t n, void* u) {
    static_cast<std::string*>(u)->append(p, s * n);
    return s * n;
  });
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
  const CURLcode e = curl_easy_perform(c);
  long code = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
  curl_slist_free_all(h);
  curl_easy_cleanup(c);
  if (e != CURLE_OK) throw std::runtime_error(std::string("IBKR's live session token: ") + curl_easy_strerror(e));
  if (code != 200) throw std::runtime_error("IBKR's live session token: HTTP " + std::to_string(code) + ": " + body.substr(0, 200));
  const json j = json::parse(body);
  const std::string lst = oauth::liveSessionToken(k.dhPrime, req.random, j.at("diffie_hellman_response").get<std::string>(), req.prepend);
  if (!oauth::validToken(lst, j.at("live_session_token_signature").get<std::string>(), k.consumerKey))
    throw std::runtime_error("IBKR's live session token does not match its signature: the OAuth keys need registering again");
  return lst;
}

// The keys from the environment (GitHub secrets): IBKR_CONSUMER_KEY, IBKR_ACCESS_TOKEN, IBKR_ACCESS_TOKEN_SECRET,
// IBKR_SIGNATURE_KEY, IBKR_ENCRYPTION_KEY (PEM), IBKR_DH_PRIME (hex), IBKR_DH_GENERATOR (2), IBKR_REALM (limited_poa).
inline oauth::Keys keysFromEnv() {
  oauth::Keys k;
  k.consumerKey = env("IBKR_CONSUMER_KEY"), k.accessToken = env("IBKR_ACCESS_TOKEN"), k.accessTokenSecret = env("IBKR_ACCESS_TOKEN_SECRET");
  k.signatureKey = env("IBKR_SIGNATURE_KEY"), k.encryptionKey = env("IBKR_ENCRYPTION_KEY"), k.dhPrime = env("IBKR_DH_PRIME");
  k.dhGenerator = env("IBKR_DH_GENERATOR", "2"), k.realm = env("IBKR_REALM", "limited_poa");
  for (auto* s : {&k.consumerKey, &k.accessToken, &k.accessTokenSecret, &k.signatureKey, &k.encryptionKey, &k.dhPrime})
    if (s->empty()) throw std::runtime_error("IBKR's OAuth keys are not all set (IBKR_CONSUMER_KEY, IBKR_ACCESS_TOKEN, IBKR_ACCESS_TOKEN_SECRET, IBKR_SIGNATURE_KEY, IBKR_ENCRYPTION_KEY, IBKR_DH_PRIME)");
  // a PEM stored in one line with \n written out
  for (auto* s : {&k.signatureKey, &k.encryptionKey})
    for (std::size_t p; (p = s->find("\\n")) != std::string::npos;) s->replace(p, 2, "\n");
  return k;
}

// IBKR's order type names (live orders, order status) as the bridge writes them.
inline std::string typeOf(std::string t) {
  for (auto& c : t) c = char(std::toupper(static_cast<unsigned char>(c)));
  for (auto& c : t)
    if (c == '_') c = ' ';
  if (t == "LIMIT" || t == "LMT") return "LMT";
  if (t == "MARKET" || t == "MKT") return "MKT";
  if (t == "STOP" || t == "STP") return "STP";
  if (t == "STOP LIMIT" || t == "STP LMT" || t == "STOPLIMIT") return "STP LMT";
  if (t == "TRAIL" || t == "TRAILING STOP") return "TRAIL";
  if (t == "TRAIL LIMIT" || t == "TRAILLMT" || t == "TRAILING STOP LIMIT") return "TRAIL LIMIT";
  if (t == "MOC" || t == "MARKET ON CLOSE") return "MOC";
  if (t == "LOC" || t == "LIMIT ON CLOSE") return "LOC";
  return t;
}
// The bridge's order type as the Web API's orderType.
inline std::string apiType(const std::string& t) {
  if (t == "TRAIL LIMIT") return "TRAILLMT";
  return t;
}
inline std::string cutRef(const std::string& r) { return r.substr(0, r.find('#')); }
inline double num(const json& v) {
  if (v.is_number()) return v.get<double>();
  if (v.is_string()) {
    try {
      return std::stod(v.get<std::string>());
    } catch (...) {
    }
  }
  return 0;
}
inline double numAt(const json& o, std::initializer_list<const char*> keys) {
  for (const char* k : keys)
    if (o.contains(k) && !o[k].is_null()) return num(o[k]);
  return 0;
}
inline std::string strAt(const json& o, std::initializer_list<const char*> keys) {
  for (const char* k : keys)
    if (o.contains(k) && !o[k].is_null()) return o[k].is_string() ? o[k].get<std::string>() : o[k].dump();
  return "";
}
// IBKR's duration ("2 D", "1 M", "20 D") as the history endpoint's period ("2d", "1m").
inline std::string period(const std::string& d) {
  std::string n, u;
  for (char c : d) (std::isdigit(static_cast<unsigned char>(c)) ? n : u) += c;
  u.erase(std::remove(u.begin(), u.end(), ' '), u.end());
  const char unit = u.empty() ? 'd' : char(std::tolower(static_cast<unsigned char>(u[0])));
  return n + (unit == 'm' ? "m" : unit == 'w' ? "w" : unit == 'y' ? "y" : "d");
}

}  // namespace webapi

// A bar of IBKR's history (the Web API's: time in ms since 1970, as yyyymmdd for a daily bar).
struct WebBar {
  std::string time;
  double open = 0, high = 0, low = 0, close = 0, volume = 0;
};

class WebApi : public Broker {
 public:
  using json = nlohmann::json;
  static constexpr const char* ROOT = "https://api.ibkr.com/v1/api/";

  WebApi(Transport t, std::string account, std::function<void(double)> wait = {})
      : t_(std::move(t)), account_(std::move(account)), wait_(wait ? std::move(wait) : [](double s) {
          std::this_thread::sleep_for(std::chrono::milliseconds(long(s * 1000)));
        }) {}

  // The live session token, the brokerage session and the account (IBKR_ACCOUNT, else the first IBKR lists).
  static std::unique_ptr<WebApi> connect(const oauth::Keys& keys, const std::string& root = ROOT) {
    const std::string lst = webapi::liveSessionToken(keys, root);
    auto api = std::make_unique<WebApi>(webapi::https(keys, lst, root), "");
    api->call("POST", "iserver/auth/ssodh/init", {}, json{{"publish", true}, {"compete", true}});
    api->openAccount(env("IBKR_ACCOUNT"));
    return api;
  }

  // IBKR's accounts (needed before any order), the one asked for or the first.
  void openAccount(const std::string& want) {
    const json a = call("GET", "iserver/accounts");
    std::vector<std::string> list;
    if (a.contains("accounts"))
      for (const auto& x : a["accounts"]) list.push_back(x.get<std::string>());
    if (!want.empty() && std::find(list.begin(), list.end(), want) == list.end() && !list.empty())
      throw std::runtime_error("IBKR_ACCOUNT " + want + " is not among the session's accounts");
    account_ = !want.empty() ? want : list.empty() ? "" : list[0];
    if (account_.empty()) throw std::runtime_error("IBKR listed no account for this session");
    call("GET", "portfolio/accounts");  // the portfolio endpoints' pre-flight
  }
  const std::string& account() const { return account_; }

  // Keeps the session alive (IBKR ends one after about 5 idle minutes).
  void tickle() { call("POST", "tickle"); }

  // --- contracts
  Share qualify(const Share& s) override {
    if (s.conId != 0) {
      const json r = call("GET", "trsrv/secdef", {{"conids", std::to_string(s.conId)}});
      if (!r.contains("secdef") || r["secdef"].empty()) return {};
      const json& d = r["secdef"][0];
      const std::string ex = webapi::strAt(d, {"listingExchange", "exchange"});
      return {s.conId, webapi::strAt(d, {"ticker", "symbol"}), s.exchange.empty() ? ex : s.exchange, ex, webapi::strAt(d, {"currency"})};
    }
    if (s.symbol.empty()) return {};
    const json r = call("GET", "trsrv/stocks", {{"symbols", s.symbol}});
    std::vector<std::pair<int, std::string>> all, us;  // conid, exchange
    if (r.contains(s.symbol))
      for (const auto& company : r[s.symbol]) {
        if (company.value("assetClass", "STK") != "STK" || !company.contains("contracts")) continue;
        for (const auto& c : company["contracts"]) {
          const int id = c.value("conid", 0);
          const std::string ex = c.value("exchange", "");
          if (id == 0 || std::any_of(all.begin(), all.end(), [&](const auto& x) { return x.first == id; })) continue;
          all.emplace_back(id, ex);
          if (c.value("isUS", false)) us.emplace_back(id, ex);
        }
      }
    std::vector<std::pair<int, std::string>> pick;
    if (s.exchange == "SMART") pick = us.empty() ? all : us;
    else
      for (const auto& x : all)
        if (x.second == s.exchange || x.second == s.primaryExchange || (s.exchange == "IBIS" && x.second == "IBIS2")) pick.push_back(x);
    if (pick.size() > 1 && !s.primaryExchange.empty()) {
      std::vector<std::pair<int, std::string>> on;
      for (const auto& x : pick)
        if (x.second == s.primaryExchange) on.push_back(x);
      if (on.size() == 1) pick = on;
    }
    if (pick.size() != 1) return {};
    return {pick[0].first, s.symbol, s.exchange, pick[0].second, s.currency};
  }

  Share exitShare(const Share& s) override {
    const Share q = qualify({s.conId, s.conId != 0 ? "" : s.symbol, s.conId != 0 ? "" : s.exchange, "", s.currency});
    if (!q.valid()) return {};
    return q.routed(!q.primaryExchange.empty() ? q.primaryExchange : q.exchange);
  }

  Ticks ticks(const Share& s) override {
    Ticks t{{}, 0.01, 1};
    const json r = call("GET", "iserver/contract/" + std::to_string(s.conId) + "/info-and-rules", {{"isBuy", "true"}});
    const json& rules = r.contains("rules") ? r["rules"] : r;
    if (rules.contains("increment")) t.minTick = webapi::num(rules["increment"]);
    if (rules.contains("incrementRules"))
      for (const auto& x : rules["incrementRules"]) t.ladder.emplace_back(webapi::numAt(x, {"lowerEdge"}), webapi::numAt(x, {"increment"}));
    std::sort(t.ladder.begin(), t.ladder.end());
    if (t.minTick <= 0) t.minTick = t.ladder.empty() ? 0.01 : t.ladder[0].second;
    return t;
  }

  // The share's daily bars over `duration` (IBKR's "2 D", "1 M"), regular hours, oldest first.
  std::vector<WebBar> bars(const Share& s, const std::string& duration) {
    return history(s, webapi::period(duration), "1d");
  }
  // The share's 5-minute bars over `duration`, regular hours.
  std::vector<WebBar> intradayBars(const Share& s, const std::string& duration) { return history(s, webapi::period(duration), "5min"); }

  double referenceClose(const Share& s) override {
    const auto b = bars(s, "2 D");
    return !b.empty() && b.back().close > 0 ? b.back().close : NAN;
  }
  double floorPrice(const Share& s) override {
    const auto b = bars(s, "1 M");
    std::vector<double> lows;
    for (std::size_t i = b.size() > 20 ? b.size() - 20 : 0; i < b.size(); ++i)
      if (b[i].low > 0) lows.push_back(b[i].low);
    if (lows.empty()) return NAN;
    const double lo = *std::min_element(lows.begin(), lows.end());
    return roundTo(lo, ticks(s).at(lo), "down");
  }

  // --- the account
  std::vector<Position> positions() override {
    std::vector<Position> out;
    for (const auto& h : portfolio()) out.push_back({h.share, h.qty, h.avgCost});
    return out;
  }
  std::vector<Holding> portfolio() override {
    std::vector<Holding> out;
    const json r = call("GET", "portfolio/" + account_ + "/positions/0");
    if (r.is_array())
      for (const auto& p : r) {
        const double qty = webapi::numAt(p, {"position"});
        if (qty == 0) continue;
        const std::string ex = webapi::strAt(p, {"listingExchange"});
        const Share sh{p.value("conid", 0), webapi::strAt(p, {"ticker", "contractDesc"}), ex, ex, webapi::strAt(p, {"currency"})};
        out.push_back({sh, qty, webapi::numAt(p, {"mktPrice"}), webapi::numAt(p, {"unrealizedPnl"}), webapi::numAt(p, {"avgCost"})});
      }
    return out;
  }

  // The account's values (portfolio/{account}/summary) by the socket client's names ("NetLiquidation:GBP", ...).
  std::map<std::string, std::string> accountValues() {
    static const std::map<std::string, std::string> names{{"netliquidation", "NetLiquidation"}, {"totalcashvalue", "TotalCashValue"},
                                                          {"grosspositionvalue", "GrossPositionValue"}, {"unrealizedpnl", "UnrealizedPnL"},
                                                          {"realizedpnl", "RealizedPnL"}, {"buyingpower", "BuyingPower"}};
    std::map<std::string, std::string> out;
    const json r = call("GET", "portfolio/" + account_ + "/summary");
    for (const auto& [k, name] : names) {
      if (!r.contains(k) || !r[k].is_object()) continue;
      const json& v = r[k];
      const std::string cur = webapi::strAt(v, {"currency"});
      out[name + (cur.empty() ? "" : ":" + cur)] = std::to_string(webapi::numAt(v, {"amount"}));
    }
    return out;
  }

  // --- orders
  std::vector<Ord> openOrders() override {
    std::vector<Ord> out;
    for (auto& o : dayOrders())
      if (!o.dead() && o.status != "Filled") out.push_back(o);
    for (const auto& p : pending_) out.push_back(pendingOrd(p));
    return out;
  }
  std::vector<Ord> completedOrders() override {
    std::vector<Ord> out;
    for (auto& o : dayOrders())
      if (o.dead() || o.status == "Filled") out.push_back(o);
    return out;
  }
  std::vector<Fill> fills() override {
    std::map<std::string, long long> idOfRef;  // cOID: IBKR's order id (the trades endpoint names the order by its cOID)
    for (const auto& o : rawOrders())
      if (!webapi::strAt(o, {"order_ref"}).empty()) idOfRef[webapi::strAt(o, {"order_ref"})] = (long long)webapi::numAt(o, {"orderId"});
    std::vector<Fill> out;
    const json r = call("GET", "iserver/account/trades", {{"days", "1"}});
    if (!r.is_array()) return out;
    for (const auto& x : r) {
      Fill f;
      const std::string ex = webapi::strAt(x, {"listing_exchange", "exchange"});
      f.share = {x.value("conid", 0), webapi::strAt(x, {"symbol"}), ex, ex, ""};
      const std::string side = webapi::strAt(x, {"side"});
      f.side = side.rfind("B", 0) == 0 ? "BOT" : side.rfind("S", 0) == 0 ? "SLD" : side;
      f.shares = webapi::numAt(x, {"size"}), f.price = webapi::numAt(x, {"price"}), f.execId = webapi::strAt(x, {"execution_id"});
      const std::string coid = webapi::strAt(x, {"order_ref"});
      f.ref = webapi::cutRef(coid);
      f.permId = x.contains("order_id") ? (long long)webapi::num(x["order_id"]) : idOfRef.count(coid) ? idOfRef[coid] : 0;
      f.commission = webapi::numAt(x, {"commission"});
      const long long ms = (long long)webapi::numAt(x, {"trade_time_r"});
      if (ms > 0) f.time = std::format("{:%H:%M}", std::chrono::sys_seconds(std::chrono::seconds(ms / 1000)));
      out.push_back(f);
    }
    return out;
  }

  int place(const Share& s, const NewOrder& n) override {
    const int h = ++next_;
    const std::string coid = (n.ref.empty() ? std::string("ofm") : n.ref) + "#" + tail();
    coidOf_[h] = coid;
    if (n.tif == "GTD") {  // the Web API takes no good-till time: refused as IBKR refuses one
      local_[h] = {"Inactive", {"10052: Invalid time in force: GTD is not taken by IBKR's Web API"}};
      return h;
    }
    pending_.push_back({h, s, n, coid});
    if (!n.transmit) {
      local_[h] = {"PendingSubmit", {}};
      return h;
    }
    // the order with the held orders it belongs with (its parent and the parent's other children): one request
    const int root = n.parentId != 0 ? n.parentId : h;
    std::vector<Held> group;
    for (auto it = pending_.begin(); it != pending_.end();) {
      if (it->handle == root || it->order.parentId == root || it->handle == h) group.push_back(*it), it = pending_.erase(it);
      else ++it;
    }
    submit(group);
    return h;
  }

  void cancel(int h) override {
    for (auto it = pending_.begin(); it != pending_.end(); ++it)
      if (it->handle == h) {
        pending_.erase(it);
        local_[h].status = "Cancelled";
        return;
      }
    const auto id = ibId_.find(h);
    if (id == ibId_.end()) return;
    try {
      call("DELETE", "iserver/account/" + account_ + "/order/" + id->second);
    } catch (const std::exception& e) {
      local_[h].log.push_back(std::string("cancel: ") + e.what());
    }
  }

  Fate fate(int h, int seconds) override {
    const auto lo = local_.find(h);
    if (lo != local_.end() && (lo->second.status == "Inactive" || lo->second.status == "Cancelled")) return {"dead", lo->second.log};
    const auto id = ibId_.find(h);
    if (id == ibId_.end()) return {"dead", lo == local_.end() ? std::vector<std::string>{} : lo->second.log};
    std::string st;
    for (int i = 0; i <= seconds; ++i) {
      try {
        const json r = call("GET", "iserver/account/order/status/" + id->second);
        st = webapi::strAt(r, {"order_status", "status"});
      } catch (const std::exception& e) {
        local_[h].log.push_back(e.what());
      }
      if (st == "Filled" || st == "Cancelled" || st == "Inactive" || st == "ApiCancelled" || st == "Submitted" || st == "PreSubmitted") break;
      if (i < seconds) sleep(1);
    }
    const auto& log = local_[h].log;
    if (st == "Filled") return {"filled", log};
    if (st == "Submitted" || st == "PreSubmitted") return {"live", log};
    return {"dead", log};
  }

  void sleep(double seconds) override { wait_(seconds); }

  // An order's IBKR id ("" none: not sent).
  std::string ibId(int h) const {
    const auto it = ibId_.find(h);
    return it == ibId_.end() ? "" : it->second;
  }

  // One Web API call: its JSON answer, or an error with IBKR's reason (an "error" field too).
  json call(const std::string& method, const std::string& path, const std::map<std::string, std::string>& query = {}, const json& body = nullptr) {
    const HttpReply r = t_(method, path, query, body.is_null() ? "" : body.dump());
    if (!r.error.empty()) throw std::runtime_error("IBKR " + path + ": " + r.error);
    json j;
    try {
      j = r.body.empty() ? json() : json::parse(r.body);
    } catch (...) {
      j = r.body;
    }
    if (r.code >= 400) {
      const std::string why = j.is_object() && j.contains("error") ? webapi::strAt(j, {"error"}) : r.body.substr(0, 200);
      throw std::runtime_error("IBKR " + path + ": HTTP " + std::to_string(r.code) + (why.empty() ? "" : ": " + why));
    }
    return j;
  }

 private:
  struct Held {
    int handle;
    Share share;
    NewOrder order;
    std::string coid;
  };
  struct Local {
    std::string status;
    std::vector<std::string> log;
  };
  Transport t_;
  std::string account_;
  std::function<void(double)> wait_;
  int next_ = 0;
  std::vector<Held> pending_;
  std::map<int, std::string> coidOf_, ibId_;
  std::map<std::string, int> handleOf_;
  std::map<int, Local> local_;

  std::string tail() {
    static const char* a = "abcdefghijklmnopqrstuvwxyz0123456789";
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::string s;
    for (long long v = now % 2176782336LL; s.size() < 6; v /= 36) s += a[v % 36];  // the time's last 6 base-36 digits
    return s + std::to_string(next_);
  }

  int handle(const std::string& ibId) {
    const auto it = handleOf_.find(ibId);
    if (it != handleOf_.end()) return it->second;
    const int h = ++next_;
    handleOf_[ibId] = h, ibId_[h] = ibId;
    return h;
  }

  json orderJson(const Held& p) const {
    const NewOrder& n = p.order;
    json o{{"acctId", account_}, {"conid", p.share.conId}, {"orderType", webapi::apiType(n.type)}, {"side", n.action}, {"quantity", n.qty},
           {"tif", n.tif.empty() ? "DAY" : n.tif}, {"cOID", p.coid}};
    if (!p.share.exchange.empty() && p.share.exchange != "SMART") o["conidex"] = std::to_string(p.share.conId) + "@" + p.share.exchange;
    if (n.type == "LMT" || n.type == "LOC") o["price"] = n.limit;
    else if (n.type == "STP") o["price"] = n.aux;  // the Web API's stop price
    else if (n.type == "STP LMT") o["price"] = n.limit, o["auxPrice"] = n.aux;
    else if (n.type == "TRAIL" || n.type == "TRAIL LIMIT") {
      o["trailingAmt"] = n.trailPercent, o["trailingType"] = "%";
      if (n.trailStop != 0) o["auxPrice"] = n.trailStop;
      if (n.type == "TRAIL LIMIT") o["price"] = n.trailStop + (n.action == "BUY" ? n.limitOffset : -n.limitOffset);
    }
    if (n.parentId != 0 && coidOf_.count(n.parentId)) o["parentId"] = coidOf_.at(n.parentId);
    return o;
  }

  void submit(const std::vector<Held>& group) {
    json orders = json::array();
    for (const auto& p : group) orders.push_back(orderJson(p)), local_[p.handle] = {"PendingSubmit", {}};
    std::vector<std::string> said;
    json r;
    try {
      r = call("POST", "iserver/account/" + account_ + "/orders", {}, json{{"orders", orders}});
      // IBKR's questions ("price exceeds the percentage constraint", ...), each answered yes
      for (int k = 0; k < 10 && r.is_array() && !r.empty() && r[0].contains("message") && r[0].contains("id"); ++k) {
        for (const auto& m : r[0]["message"]) said.push_back("IBKR asked: " + (m.is_string() ? m.get<std::string>() : m.dump()) + " (answered yes)");
        r = call("POST", "iserver/reply/" + webapi::strAt(r[0], {"id"}), {}, json{{"confirmed", true}});
      }
    } catch (const std::exception& e) {
      for (const auto& p : group) local_[p.handle] = {"Inactive", {e.what()}};
      return;
    }
    if (r.is_object() && r.contains("error")) {
      for (const auto& p : group) local_[p.handle] = {"Inactive", {"201: Order rejected: " + webapi::strAt(r, {"error"})}};
      return;
    }
    // each order's id: by its cOID when IBKR names it (local_order_id), else in the order sent
    std::size_t k = 0;
    for (const auto& x : r.is_array() ? r : json::array()) {
      if (!x.contains("order_id")) continue;
      const std::string coid = webapi::strAt(x, {"local_order_id", "cOID"});
      const Held* p = nullptr;
      for (const auto& g : group)
        if (!coid.empty() && g.coid == coid) p = &g;
      if (!p && k < group.size()) p = &group[k];
      ++k;
      if (!p) continue;
      const std::string id = webapi::strAt(x, {"order_id"});
      ibId_[p->handle] = id, handleOf_[id] = p->handle;
      local_[p->handle] = {webapi::strAt(x, {"order_status"}), said};
    }
    for (const auto& p : group)
      if (!ibId_.count(p.handle)) local_[p.handle] = {"Inactive", {"IBKR gave the order no id: " + r.dump().substr(0, 200)}};
  }

  // The day's orders as IBKR lists them (a pre-flight first: the first answer after force=true is empty).
  json rawOrders() {
    json r = call("GET", "iserver/account/orders", {{"force", "true"}});
    for (int i = 0; i < 3; ++i) {
      r = call("GET", "iserver/account/orders");
      if (r.is_object() && r.contains("orders") && (r.value("snapshot", true) || !r["orders"].empty())) break;
      sleep(1);
    }
    return r.is_object() && r.contains("orders") ? r["orders"] : json::array();
  }

  std::vector<Ord> dayOrders() {
    std::vector<Ord> out;
    for (const auto& x : rawOrders()) {
      Ord o;
      const std::string id = webapi::strAt(x, {"orderId", "order_id"});
      o.orderId = handle(id), o.permId = (long long)webapi::num(x.contains("orderId") ? x["orderId"] : x.value("order_id", json(0)));
      o.share = {x.value("conid", 0), webapi::strAt(x, {"ticker"}), webapi::strAt(x, {"listingExchange"}), webapi::strAt(x, {"listingExchange"}), webapi::strAt(x, {"cashCcy"})};
      std::string side = webapi::strAt(x, {"side"});
      for (auto& c : side) c = char(std::toupper(static_cast<unsigned char>(c)));
      o.action = side.rfind("B", 0) == 0 ? "BUY" : side.rfind("S", 0) == 0 ? "SELL" : side;
      o.type = webapi::typeOf(webapi::strAt(x, {"orderType", "origOrderType"}));
      o.filled = webapi::numAt(x, {"filledQuantity"}), o.remaining = webapi::numAt(x, {"remainingQuantity"});
      o.qty = x.contains("totalSize") ? webapi::numAt(x, {"totalSize"}) : o.filled + o.remaining;
      o.ref = webapi::cutRef(webapi::strAt(x, {"order_ref"})), o.tif = webapi::strAt(x, {"timeInForce", "tif"}), o.status = webapi::strAt(x, {"status", "order_status"});
      // prices: the fields when IBKR gives them, else the description's ("Buy 10 Limit 150.00, Day", "Sell 10 Stop 145.00, GTC")
      const double price = webapi::numAt(x, {"price", "limit_price"}), aux = webapi::numAt(x, {"auxPrice", "stop_price"});
      const double said = descPrice(webapi::strAt(x, {"orderDesc", "order_description"}));
      if (o.type == "LMT" || o.type == "LOC") o.limit = price != 0 ? price : said;
      else if (o.type == "STP") o.aux = aux != 0 ? aux : price != 0 ? price : said;
      else if (o.type == "STP LMT") o.limit = price, o.aux = aux != 0 ? aux : said;
      else if (o.type == "TRAIL" || o.type == "TRAIL LIMIT") o.trailStop = aux != 0 ? aux : said, o.trailPercent = webapi::numAt(x, {"trailingAmount", "trailing_amount"});
      out.push_back(o);
    }
    return out;
  }

  static double descPrice(const std::string& d) {
    // the first number after the size: "Buy 10 Limit 150.00, Day" -> 150
    std::vector<double> nums;
    std::string cur;
    for (std::size_t i = 0; i <= d.size(); ++i) {
      const char c = i < d.size() ? d[i] : ' ';
      if (std::isdigit(static_cast<unsigned char>(c)) || (c == '.' && !cur.empty())) cur += c;
      else if (!cur.empty()) {
        try {
          nums.push_back(std::stod(cur));
        } catch (...) {
        }
        cur.clear();
      }
    }
    return nums.size() >= 2 ? nums[1] : 0;
  }

  Ord pendingOrd(const Held& p) const {
    Ord o;
    o.orderId = p.handle, o.share = p.share, o.action = p.order.action, o.type = p.order.type, o.qty = p.order.qty, o.limit = p.order.limit, o.aux = p.order.aux;
    o.trailPercent = p.order.trailPercent, o.trailStop = p.order.trailStop, o.ref = p.order.ref, o.tif = p.order.tif, o.parentId = p.order.parentId;
    o.status = "PendingSubmit", o.remaining = p.order.qty;
    return o;
  }

  std::vector<WebBar> history(const Share& s, const std::string& per, const std::string& bar) {
    std::vector<WebBar> out;
    const json r = call("GET", "iserver/marketdata/history", {{"conid", std::to_string(s.conId)}, {"period", per}, {"bar", bar}, {"outsideRth", "false"}});
    if (!r.contains("data")) return out;
    for (const auto& x : r["data"]) {
      WebBar b;
      const long long ms = (long long)webapi::numAt(x, {"t"});
      b.time = bar == "1d" ? std::format("{:%Y%m%d}", std::chrono::sys_seconds(std::chrono::seconds(ms / 1000))) : std::to_string(ms);
      b.open = webapi::numAt(x, {"o"}), b.high = webapi::numAt(x, {"h"}), b.low = webapi::numAt(x, {"l"}), b.close = webapi::numAt(x, {"c"}), b.volume = webapi::numAt(x, {"v"});
      out.push_back(b);
    }
    return out;
  }
};

}  // namespace bridge
