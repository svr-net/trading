// The bridge with no NAS: the day's order steps on IBKR's Web API (OAuth 1.0a keys from the environment: GitHub
// secrets), run by GitHub Actions (.github/workflows/bridge-cloud.yml: every 5 minutes on weekdays, or started by hand
// or from the desk). All data goes to svr-net/eod (EOD_TOKEN), under bridge/cloud/:
//   account.json            the account's values and positions (the desk's tiles and Positions)
//   MARKET/state.json       the day's trades and the model's holdings (the desk's Today)
//   MARKET/DATE-report.json today's fills by share; history.jsonl gets the day's "result" record (the desk's History)
//   holds-MARKET.json       the multi-day book's positions, stops and plans (read before a hold step, written after)
//   marks/MARKET-DATE.json  the day's steps done (the tick runs each once)
//   runs.json               the last 100 runs: when, which step, its outcome and its lines (the desk's Activity)
//   conids-MARKET.json      IBKR's contract ids of the market's shares (found once)
// The private keys and the DH prime may be in the store instead of the secrets: bridge/keys/ibkr-paper.json.
// and beside it: ibkr/MARKET/daily/yyyy-mm.csv (IBKR's daily bars), shadow-checks/MARKET/DATE.jsonl (the 5-minute checks).
// The workflow logs are public: they show each step's outcome only; the details (shares, prices) go to the store.
//   ofm_bridge tick                        every automatic market's steps due now (AUTO_MARKETS, default UK,EU)
//   ofm_bridge check                       the keys, the session and the account answer (no order)
//   ofm_bridge account                     the account's values and positions to the store
//   ofm_bridge state MARKET [TICKERS]      the desk's Today to the store
//   ofm_bridge hold ACTION MARKET          the multi-day book: place, protect, close, liquidate or record
//   ofm_bridge leftovers MARKET [TICKERS] [--check]  the model's shares from earlier days sold at the next price
//   ofm_bridge close MARKET                today's orders cancelled, what they bought sold in the closing auction
//   ofm_bridge report MARKET               today's fills by share to the store and the history
//   ofm_bridge bars MARKET                 IBKR's daily bars of the market's shares to the store
//   ofm_bridge shadow MARKET               the 5-minute checks since the last one to the store
//   ofm_bridge test-order MARKET           does IBKR accept an order now (1 share far from the market, cancelled at once)
// TICKERS defaults to the model's lately ordered shares (the orders file's, the history's last 10 days), never the
// multi-day book's.
#include <curl/curl.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "bridge/holds.hpp"
#include "bridge/schedule.hpp"
#include "bridge/shadow.hpp"
#include "bridge/steps.hpp"
#include "bridge/store.hpp"
#include "bridge/webapi.hpp"

namespace {

using bridge::ojson;
namespace fs = std::filesystem;
using namespace std::chrono;
const std::string CLOUD = "bridge/cloud/";

sys_seconds now() { return floor<seconds>(system_clock::now()); }
std::string today(const std::string& market) {
  return std::format("{:%F}", floor<days>(zoned_time(locate_zone(bridge::marketOpen().at(market).zone), now()).get_local_time()));
}
std::string nowUtc() { return std::format("{:%FT%TZ}", now()); }

bool storeOn() { return !bridge::store::token().empty(); }
std::optional<std::string> fromStore(const std::string& path) { return storeOn() ? bridge::store::get(path) : std::nullopt; }
void toStore(const std::string& path, const std::string& data, const std::string& message) {
  if (!storeOn()) {
    std::cout << "  (no EOD_TOKEN: " << path << " not written)\n";
    return;
  }
  bridge::store::put(path, data, message);
}
// Written only when it changed (`at` aside), or when the store's copy is older than `minutes` (fewer commits).
void toStoreIfChanged(const std::string& path, ojson doc, const std::string& message, int minutes) {
  doc["at"] = nowUtc();
  try {
    if (const auto was = fromStore(path)) {
      ojson old = ojson::parse(*was);
      const std::string at = old.value("at", "");
      old.erase("at");
      ojson cur = doc;
      cur.erase("at");
      const auto age = at.empty() ? hours(999) : now() - bridge::parseStamp(at.substr(0, 4) + at.substr(5, 2) + at.substr(8, 2) + "-" + at.substr(11, 8));
      if (old == cur && age < std::chrono::minutes(minutes)) return;
    }
  } catch (...) {
  }
  toStore(path, doc.dump(1), message);
}

// A public file (the repository's config) over HTTPS, without credentials.
std::optional<std::string> fetchPublic(const std::string& url) {
  std::string body;
  CURL* c = curl_easy_init();
  if (!c) return std::nullopt;
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_USERAGENT, "ofm-bridge");
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](char* p, size_t s, size_t n, void* u) {
    static_cast<std::string*>(u)->append(p, s * n);
    return s * n;
  });
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
  long code = 0;
  const bool ok = curl_easy_perform(c) == CURLE_OK && curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 200;
  curl_easy_cleanup(c);
  return ok ? std::optional<std::string>(body) : std::nullopt;
}
const std::string RAW = "https://raw.githubusercontent.com/svr-net/trading/main/";

// The buying switch (config/nas-buys.json): new buys on, and the markets without them.
bool buysOn(const std::string& market) {
  try {
    const auto b = fetchPublic(bridge::env("BUYS_URL", RAW + "config/nas-buys.json"));
    if (!b) return true;
    const ojson j = ojson::parse(*b);
    if (j.contains("buys") && j["buys"].is_boolean() && !j["buys"].get<bool>()) return false;
    return !(j.contains("markets") && j["markets"].contains(market) && j["markets"][market].is_boolean() && !j["markets"][market].get<bool>());
  } catch (...) {
    return true;
  }
}

std::optional<ojson> ordersFile(const std::string& market) {
  const auto b = fromStore("orders/" + market + ".json");
  if (!b) return std::nullopt;
  return ojson::parse(*b);
}

// The multi-day book's held symbols (never sold by the leftovers step).
std::set<std::string> holdSymbols(const std::string& market) {
  std::set<std::string> out;
  try {
    if (const auto b = fromStore(CLOUD + "holds-" + market + ".json")) {
      const ojson j = ojson::parse(*b);
      if (j.contains("positions") && j["positions"].is_object())
        for (const auto& [k, v] : j["positions"].items()) out.insert(k);
    }
  } catch (...) {
  }
  return out;
}

// The model's lately ordered shares: the orders file's and the history's records of the last 10 days.
std::string modelTickers(const std::string& market) {
  std::set<std::string> out;
  try {
    if (const auto j = ordersFile(market))
      if (j->contains("orders"))
        for (const auto& o : (*j)["orders"])
          if (o.contains("ticker")) out.insert(o["ticker"].get<std::string>());
    if (const auto h = fromStore(CLOUD + "history.jsonl")) {
      const std::string since = bridge::minusDays(today(market), 10);
      std::istringstream in(*h);
      for (std::string line; std::getline(in, line);) {
        ojson r;
        try {
          r = ojson::parse(line);
        } catch (...) {
          continue;
        }
        if (r.value("market", "") != market || r.value("date", "") < since) continue;
        for (const char* k : {"orders", "trades"})
          if (r.contains(k) && r[k].is_array())
            for (const auto& o : r[k])
              if (o.contains("ticker")) out.insert(o["ticker"].get<std::string>());
      }
    }
  } catch (...) {
  }
  const auto keep = holdSymbols(market);
  std::string s;
  for (const auto& t : out) {
    const std::string sym = t.substr(t.rfind(':') == std::string::npos ? 0 : t.rfind(':') + 1);
    if (!keep.count(sym)) s += (s.empty() ? "" : ",") + t;
  }
  return s;
}

// A run into bridge/cloud/runs.json (the last 100, newest first).
void logRun(const std::string& step, const std::string& market, bool ok, const std::string& summary, const std::vector<std::string>& lines) {
  if (!storeOn()) return;
  try {
    ojson runs = ojson::array();
    if (const auto b = fromStore(CLOUD + "runs.json")) runs = ojson::parse(*b);
    runs.insert(runs.begin(), ojson{{"at", nowUtc()}, {"step", step}, {"market", market}, {"ok", ok}, {"summary", summary}, {"lines", lines}});
    while (runs.size() > 100) runs.erase(runs.end() - 1);
    toStore(CLOUD + "runs.json", runs.dump(1), "bridge run " + step + (market.empty() ? "" : " " + market));
  } catch (const std::exception& e) {
    std::cerr << "  the run log not written: " << e.what() << "\n";
  }
}

// A record into bridge/cloud/history.jsonl (one per market, day and kind: a newer one replaces it).
void addHistory(const ojson& rec) {
  std::string out;
  if (const auto h = fromStore(CLOUD + "history.jsonl")) {
    std::istringstream in(*h);
    for (std::string line; std::getline(in, line);) {
      if (line.empty()) continue;
      try {
        const ojson r = ojson::parse(line);
        if (r.value("market", "") == rec.value("market", "") && r.value("date", "") == rec.value("date", "") && r.value("kind", "") == rec.value("kind", "")) continue;
      } catch (...) {
      }
      out += line + "\n";
    }
  }
  out += rec.dump() + "\n";
  toStore(CLOUD + "history.jsonl", out, "bridge history " + rec.value("market", "") + " " + rec.value("date", ""));
}

// A step's outcome: whether it worked, its summary (public up to its first ": "), its lines (the store's only).
struct Outcome {
  bool ok = true;
  std::string summary;
  std::vector<std::string> lines;
  bool log = true;  // into runs.json
};
std::string outline(const std::string& s) { return s.substr(0, s.find(": ")); }

// Python's repr of a float (the bars files' numbers, as the Java bridge wrote them).
std::string py(double v) {
  if (std::isnan(v)) return "nan";
  std::string s = std::format("{}", v);
  if (s.find_first_of(".en") == std::string::npos) s += ".0";
  return s;
}

// The market's shares with IBKR's contract ids (bridge/cloud/conids-MARKET.json: found once, kept).
struct Conids {
  std::string market;
  ojson map = ojson::object();
  bool changed = false;
  explicit Conids(std::string m) : market(std::move(m)) {
    try {
      if (const auto b = fromStore(CLOUD + "conids-" + market + ".json")) map = ojson::parse(*b);
    } catch (...) {
    }
  }
  bridge::Share get(bridge::WebApi& ib, const std::string& ticker) {
    const bridge::Share s = bridge::shareOf(ticker, market);
    if (!s.valid()) return {};
    if (map.contains(ticker) && map[ticker].is_number_integer()) return {map[ticker].get<int>(), s.symbol, s.exchange, s.exchange, s.currency};
    bridge::Share q = ib.qualify(s);
    if (!q.valid() && s.exchange != "SMART") q = ib.qualify({0, s.symbol, "SMART", s.exchange, s.currency});  // its listing through SMART
    if (q.valid() && q.conId != 0) map[ticker] = q.conId, changed = true;
    return q;
  }
  void save() {
    if (changed) toStore(CLOUD + "conids-" + market + ".json", map.dump(1), "bridge " + market + " contract ids");
  }
};

// IBKR's daily bars of the market's shares (the orders file's pool, else its candidates): the last month when the
// store has the market's bars, two years when not; merged with the store's and written by month.
Outcome bars(bridge::WebApi& ib, const std::string& market) {
  const auto book = ordersFile(market);
  if (!book) return {false, "no orders/" + market + ".json in the store", {}};
  std::vector<std::string> pool;
  if (book->contains("pool") && (*book)["pool"].is_array() && !(*book)["pool"].empty())
    for (const auto& x : (*book)["pool"]) pool.push_back(x.is_string() ? x.get<std::string>() : x.dump());
  else
    for (const char* k : {"candidates", "orders"})
      if (pool.empty() && book->contains(k))
        for (const auto& x : (*book)[k])
          if (x.contains("ticker")) pool.push_back(x["ticker"].get<std::string>());
  const auto kept = bridge::store::getDaily(market);
  const std::string duration = kept && kept->size() > 100 ? "1 M" : "2 Y";
  Conids ids(market);
  std::vector<bridge::Row> fresh;
  int got = 0, missing = 0;
  for (std::size_t k = 0; k < pool.size(); ++k) {
    if (k % 40 == 39) ib.tickle();
    const bridge::Share q = ids.get(ib, pool[k]);
    std::vector<bridge::WebBar> b;
    if (q.valid()) {
      try {
        b = ib.bars(q, duration);
      } catch (const std::exception&) {
      }
    }
    if (b.empty()) {
      ++missing;
      continue;
    }
    ++got;
    for (const auto& x : b)
      fresh.push_back({x.time.substr(0, 4) + "-" + x.time.substr(4, 2) + "-" + x.time.substr(6, 2), pool[k], py(x.open), py(x.high), py(x.low), py(x.close), py(x.volume)});
  }
  ids.save();
  if (fresh.empty()) return {false, market + " bars: no bars from IBKR (" + std::to_string(missing) + " shares without)", {}};
  std::set<std::string> keys;
  for (const auto& r : fresh) keys.insert(r[0] + '\0' + r[1]);
  std::vector<bridge::Row> rows;
  if (kept) {
    auto old = bridge::csv::parse(*kept);
    for (std::size_t i = 1; i < old.size(); ++i)
      if (old[i].size() >= 2 && !keys.count(old[i][0].substr(0, 10) + '\0' + old[i][1])) rows.push_back(old[i]);
  }
  rows.insert(rows.end(), fresh.begin(), fresh.end());
  std::stable_sort(rows.begin(), rows.end(), [](const bridge::Row& x, const bridge::Row& y) {
    return std::tie(x[0], x[1]) < std::tie(y[0], y[1]);
  });
  std::vector<bridge::Row> all{{"date", "ticker", "open", "high", "low", "close", "volume"}};
  all.insert(all.end(), rows.begin(), rows.end());
  const int months = storeOn() ? bridge::store::putDailyByMonth(market, all, market + " daily bars from IBKR " + today(market)) : 0;
  return {true, market + " bars: " + std::to_string(got) + " shares from IBKR, " + std::to_string(missing) + " without bars; " + std::to_string(months) +
                    " month" + (months == 1 ? "" : "s") + " written to the store",
          {}};
}

// The 5-minute checks: every bar finished since the last check, for the day's first six orders (same-day books only).
Outcome shadowCheck(bridge::WebApi& ib, const std::string& market, const ojson& book, const ojson* pol) {
  if (!book.contains("days") || !book["days"].is_number() || book["days"].get<int>() != 1) return {true, market + " shadow: not a same-day market", {}, false};
  std::vector<ojson> orders;
  if (book.contains("orders"))
    for (const auto& o : book["orders"])
      if (o.is_object() && orders.size() < 6) orders.push_back(o);
  if (orders.empty()) return {true, market + " shadow: no orders today", {}, false};
  const std::string day = today(market), path = "shadow-checks/" + market + "/" + day + ".jsonl";
  std::string text = fromStore(path).value_or("");
  std::map<std::string, long long> last;  // ticker: the last bar checked
  {
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) try {
        const ojson r = ojson::parse(l);
        if (r.contains("bar")) last[r.value("ticker", "")] = std::max(last[r.value("ticker", "")], r["bar"].get<long long>());
      } catch (...) {
      }
  }
  const auto fills = ib.fills();
  const auto* zone = locate_zone(bridge::marketOpen().at(market).zone);
  Conids ids(market);
  int added = 0;
  for (const auto& o : orders) {
    const std::string ticker = o.value("ticker", "");
    const bridge::Share q = ids.get(ib, ticker);
    if (!q.valid()) continue;
    std::vector<bridge::shadow::Bar5> bars;
    for (const auto& b : ib.intradayBars(q, "1 D")) {
      const sys_seconds start{seconds(std::stoll(b.time) / 1000)};
      const sys_seconds end = start + minutes(5);
      if (std::format("{:%F}", floor<days>(zoned_time(zone, start).get_local_time())) != day || end > now()) continue;  // today's finished bars
      bars.push_back({std::format("{:%H:%M}", end), std::format("{:%H:%M}", floor<minutes>(zoned_time(zone, end).get_local_time())), b.close});
    }
    const std::size_t from = last.count(ticker) ? std::size_t(last[ticker] + 1) : 0;
    for (auto& r : bridge::shadow::rows(o, pol, q.symbol, bars, from, fills)) {
      r["date"] = day;
      text += r.dump() + "\n";
      ++added;
    }
  }
  ids.save();
  if (added) toStore(path, text, "bridge " + market + " shadow checks " + day);
  return {true, market + " shadow: " + std::to_string(added) + " checks", {}, false};
}

// Does IBKR accept an order now? A limit buy of 1 share of the market's probe share at half its last close (a day
// order that cannot fill), placed and cancelled at once (ref ofm-TEST, which no other step touches).
Outcome testOrder(bridge::WebApi& ib, const std::string& market) {
  static const std::map<std::string, bridge::Share> probe{{"UK", {0, "VOD", "LSE", "", "GBP"}}, {"US", {0, "AAPL", "SMART", "", "USD"}},
                                                          {"APAC", {0, "BHP", "ASX", "", "AUD"}}, {"EU", {0, "AIR", "SBF", "", "EUR"}},
                                                          {"INDEX", {0, "EXS1", "IBIS", "", "EUR"}}};
  const bridge::Share q = ib.qualify(probe.at(market));
  if (!q.valid()) return {false, "test order " + market + ": " + probe.at(market).symbol + " not found at IBKR", {}};
  const double close = ib.referenceClose(q);
  if (!(close > 0)) return {false, "test order " + market + ": no IBKR price for the probe share", {}};
  const double target = 0.5 * close;
  const double limit = bridge::roundTo(target, ib.ticks(q).at(target), "down");
  const int id = ib.place(q, bridge::NewOrder::of("BUY", "LMT", 1, limit, 0, "ofm-TEST", "DAY"));
  const auto f = ib.fate(id, 15);
  bool cancelled = false;
  if (f.fate == "live") {
    ib.cancel(id);
    cancelled = ib.fate(id, 10).fate == "dead";
  }
  std::vector<std::string> msgs;
  for (const auto& m : f.messages) msgs.push_back(m.size() > 160 ? m.substr(0, 160) : m);
  const bool accepted = f.fate == "live" || f.fate == "filled";
  return {accepted, "test order " + market + ": " + (accepted ? std::string("IBKR accepted it") + (cancelled ? " and it was cancelled" : " (NOT cancelled: cancel ofm-TEST by hand)")
                                                              : std::string("IBKR refused it")) + ": " + (msgs.empty() ? std::string("no messages") : msgs[0]),
          msgs};
}

// One step of the day in a market.
Outcome runStep(bridge::WebApi& ib, const std::string& step, const std::string& market, std::string tickers) {
  const std::string day = today(market);
  if (tickers.empty()) tickers = modelTickers(market);
  if (step.rfind("hold-", 0) == 0) {
    const std::string action = step.substr(5);
    const fs::path state = fs::temp_directory_path() / ("holds-" + market + ".json");
    fs::remove(state);
    if (const auto b = fromStore(CLOUD + "holds-" + market + ".json")) std::ofstream(state) << *b;
    ojson book = ojson::object();
    if (action == "place") {
      const auto b = ordersFile(market);
      if (!b) return {false, "no orders/" + market + ".json in the store", {}};
      book = *b;
      const std::string asOf = book.value("asOf", "");
      if (asOf.empty() || asOf < bridge::minusDays(day, 4)) return {false, "orders from " + (asOf.empty() ? "?" : asOf) + " are too old: not placed", {}};
      if (book.value("book", "") != "hold") return {false, "not a multi-day book (\"book\": \"hold\"): only multi-day books are placed", {}};
      if (!buysOn(market)) book["orders"] = ojson::array();  // no new buys: the book's updates only
    }
    bridge::Holds h(ib, market, action, state, std::stod(bridge::env("HOLD_CAPITAL", "1000")), day);
    Outcome out;
    try {
      out.summary = h.run(book);
    } catch (const std::exception& e) {
      out.ok = false, out.summary = std::string("failed: ") + e.what();
    }
    out.lines = h.lines();
    if (fs::exists(state)) toStore(CLOUD + "holds-" + market + ".json", bridge::csv::slurp(state.string()), "bridge " + market + " multi-day book " + action);
    if (action == "protect") {  // logged only when it did something
      out.log = false;
      for (const auto& l : out.lines)
        if (l.find("bought back") != std::string::npos || l.find("NO STOP") != std::string::npos || l.find("partly filled") != std::string::npos) out.log = true;
    }
    return out;
  }
  if (step == "leftovers" || step == "leftovers-check") {
    const auto r = bridge::steps::leftovers(ib, market, tickers, step == "leftovers-check", day);
    return {r.code == 0, r.last, r.lines};
  }
  if (step == "close") {
    const auto r = bridge::steps::close(ib, market, day);
    return {r.code == 0, r.last, r.lines};
  }
  if (step == "report") {
    const auto r = bridge::steps::report(ib, market, day);
    const std::size_t n = r.contains("trades") ? r["trades"].size() : 0;
    toStore(CLOUD + market + "/" + day + "-report.json", r.dump(1), "bridge " + market + " report " + day);
    addHistory({{"kind", "result"}, {"date", day}, {"market", market}, {"trades", r.value("trades", ojson::array())}});
    return {true, market + " report: " + std::to_string(n) + " shares traded today", {}};
  }
  if (step == "state") {
    ojson s = bridge::steps::state(ib, market, tickers, std::stod(bridge::env("CAPITAL", "5000")), day);
    const std::size_t n = s.contains("shares") ? s["shares"].size() : 0;
    toStoreIfChanged(CLOUD + market + "/state.json", s, "bridge " + market + " state " + day, 30);
    return {true, market + " state: " + std::to_string(n) + " shares", {}, false};
  }
  if (step == "bars") return bars(ib, market);
  if (step == "test-order") return testOrder(ib, market);
  if (step == "shadow") {
    const auto book = ordersFile(market);
    if (!book) return {false, "no orders/" + market + ".json in the store", {}, false};
    std::optional<ojson> pols;
    if (const auto p = fetchPublic(bridge::env("POLICY_URL", RAW + "config/intraday-policy.json"))) try {
        pols = ojson::parse(*p);
      } catch (...) {
      }
    const ojson* pol = pols && (*pols).contains("markets") && (*pols)["markets"].contains(market) ? &(*pols)["markets"][market] : nullptr;
    return shadowCheck(ib, market, *book, pol);
  }
  return {false, "unknown step " + step, {}};
}

void account(bridge::WebApi& ib) {
  ojson positions = ojson::array();
  for (const auto& h : ib.portfolio())
    positions.push_back({{"symbol", h.share.symbol}, {"exchange", h.share.primaryExchange}, {"currency", h.share.currency}, {"qty", h.qty}, {"avgCost", h.avgCost},
                         {"price", h.marketPrice}, {"value", h.qty * h.marketPrice}, {"unrealized", h.unrealizedPnl}});
  ojson acct = ojson::object();
  for (const auto& [k, v] : ib.accountValues()) acct[k] = v;
  toStoreIfChanged(CLOUD + "account.json", ojson{{"account", acct}, {"positions", positions}}, "bridge account", 30);
  std::cout << "account: " << positions.size() << " positions\n";
}

// Each automatic market's steps due now; the day's marks keep each step to its tries.
int tick(bridge::WebApi& ib) {
  std::vector<std::string> markets;
  {
    std::istringstream in(bridge::env("AUTO_MARKETS", "UK,EU"));
    for (std::string m; std::getline(in, m, ',');)
      if (bridge::marketOpen().count(m)) markets.push_back(m);
  }
  int failed = 0;
  bool ran = false;
  for (const auto& m : markets) {
    const std::string day = today(m), markPath = CLOUD + "marks/" + m + "-" + day + ".json";
    ojson marks = ojson::object();
    try {
      if (const auto b = fromStore(markPath)) marks = ojson::parse(*b);
    } catch (...) {
    }
    bridge::schedule::Book b;
    try {
      if (const auto o = ordersFile(m)) b.hold = o->value("book", "") == "hold", b.sameDay = o->contains("days") && (*o)["days"].is_number() && (*o)["days"].get<int>() == 1;
    } catch (...) {
    }
    b.buys = buysOn(m);
    std::vector<std::string> steps = bridge::schedule::due(m, now(), marks, b);
    if (bridge::schedule::barsDue(m, now(), marks) && std::find(steps.begin(), steps.end(), "report") == steps.end()) steps.push_back("bars");
    for (const auto& step : steps) {
      Outcome o;
      try {
        o = runStep(ib, step, m, "");
      } catch (const std::exception& e) {
        o = {false, std::string("failed: ") + e.what(), {}};
      }
      ran = true;
      std::cout << m << " " << step << ": " << (o.ok ? "ok" : "FAILED") << " · " << outline(o.summary) << "\n";
      if (!o.ok) ++failed;
      if (o.log || !o.ok) logRun(step, m, o.ok, o.summary, o.lines);
      if (step != "state" && step != "shadow" && step != "hold-protect") {
        auto& k = marks[step];
        k = {{"ok", o.ok}, {"tries", (k.is_object() ? k.value("tries", 0) : 0) + 1}, {"at", nowUtc()}, {"summary", outline(o.summary)}};
        toStore(markPath, marks.dump(1), "bridge " + m + " " + step + " " + day);
      }
    }
  }
  if (ran) account(ib);
  return failed ? 1 : 0;
}

int usage() {
  std::cerr << "usage: ofm_bridge tick | check | account | state MARKET [TICKERS] | hold place|protect|close|liquidate|record MARKET |"
               " leftovers MARKET [TICKERS] [--check] | close MARKET | report MARKET | bars MARKET | shadow MARKET | test-order MARKET\n";
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string cmd = argv[1];
  std::vector<std::string> a(argv + 2, argv + argc);
  std::string market;
  try {
    // no keys yet: the scheduled tick waits quietly (the workflow runs every 5 minutes)
    if (cmd == "tick" && bridge::env("IBKR_CONSUMER_KEY").empty()) {
      std::cout << "tick: no IBKR OAuth keys in the repository's secrets yet: nothing to do\n";
      return 0;
    }
    if (cmd == "tick") {
      // nothing due in any market (nights, weekends): no IBKR session at all
      bool any = false;
      std::istringstream in(bridge::env("AUTO_MARKETS", "UK,EU"));
      for (std::string m; std::getline(in, m, ',');)
        if (bridge::marketOpen().count(m)) {
          const auto& t = bridge::schedule::times().at(m);
          const auto n = now();
          if (bridge::schedule::weekday(m, n) && n >= bridge::schedule::at(m, t.place, n) - minutes(30) && n < bridge::schedule::at(m, t.report, n) + minutes(360)) any = true;
        }
      if (!any) {
        std::cout << "tick: no market in its day: nothing to do\n";
        return 0;
      }
    }
    // the private keys and the DH prime from the store when the secrets do not carry them (bridge/keys/ibkr-paper.json,
    // stored at the user's choice; IBKR_KEYS names another file)
    if (bridge::env("IBKR_SIGNATURE_KEY").empty() && storeOn()) {
      try {
        if (const auto b = fromStore(bridge::env("IBKR_KEYS", "bridge/keys/ibkr-paper.json"))) {
          const ojson k = ojson::parse(*b);
          for (const auto& [name, key] : {std::pair<const char*, const char*>{"IBKR_SIGNATURE_KEY", "signatureKey"}, {"IBKR_ENCRYPTION_KEY", "encryptionKey"},
                                          {"IBKR_DH_PRIME", "dhPrime"}, {"IBKR_DH_GENERATOR", "dhGenerator"}})
            if (bridge::env(name).empty() && k.contains(key) && k[key].is_string()) ::setenv(name, k[key].get<std::string>().c_str(), 1);
        }
      } catch (const std::exception& e) {
        std::cerr << "the keys in the store not read: " << outline(e.what()) << "\n";
      }
    }
    const auto keys = bridge::webapi::keysFromEnv();
    auto ib = bridge::WebApi::connect(keys);
    std::cout << "IBKR Web API: session open\n";
    if (cmd == "tick") return tick(*ib);
    if (cmd == "check") {
      const auto pos = ib->positions();
      const auto open = ib->openOrders();
      const auto fills = ib->fills();
      std::cout << "check: " << pos.size() << " positions, " << open.size() << " open orders, " << fills.size() << " fills today; OK\n";
      logRun("check", "", true, "the session and the account answer", {});
      return 0;
    }
    if (cmd == "account") {
      account(*ib);
      return 0;
    }
    std::string step = cmd;
    if (cmd == "hold") {
      if (a.size() < 2) return usage();
      step = "hold-" + a[0];
      a.erase(a.begin());
    }
    if (a.empty() || !bridge::marketOpen().count(a[0])) return usage();
    market = a[0];
    const bool only = std::find(a.begin(), a.end(), "--check") != a.end();
    if (step == "leftovers" && only) step = "leftovers-check";
    const std::string tickers = a.size() > 1 && a[1] != "--check" ? a[1] : "";
    const Outcome o = runStep(*ib, step, market, tickers);
    std::cout << step << " " << market << ": " << (o.ok ? "ok" : "FAILED") << " · " << outline(o.summary) << "\n";
    if (o.log || !o.ok || cmd != "state") logRun(step, market, o.ok, o.summary, o.lines);
    return o.ok ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "ofm_bridge " << cmd << ": " << outline(e.what()) << "\n";
    logRun(cmd, market, false, e.what(), {});
    return 1;
  }
}
