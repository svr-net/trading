// The bridge's records that do not depend on the running scheduler. GET /orders (the day's
// orders file from svr-net/eod, each order's share count at the trade's amount) and GET /history (the orders placed,
// the model's results and IBKR's fills, by day and market, from HISTORY_DIR/history.jsonl).
#pragma once

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/calendar.hpp"
#include "bridge/csv.hpp"
#include "bridge/store.hpp"

namespace bridge::book {

using ojson = nlohmann::ordered_json;
namespace fs = std::filesystem;

inline const std::vector<std::string> MARKETS{"UK", "EU", "US", "APAC", "INDEX"};
inline double capital() { return std::stod(env("CAPITAL", "5000")); }
inline std::string cacheDir() { return env("ORDERS_DIR", "/tmp/ofm-orders"); }

// The day's orders file: a local one (ORDERS_FILE_<MARKET>), else svr-net/eod's orders/<MARKET>.json through the
// store's disk cache (unchanged: a 304; GitHub not answering: the last good copy).
inline fs::path fetch(const std::string& market) {
  const std::string local = env(("ORDERS_FILE_" + market).c_str());
  if (!local.empty()) return local;
  if (store::token().empty()) throw std::runtime_error("no EOD_TOKEN in the bridge (docker/ibkr/nas/.env)");
  store::Read r;
  try {
    r = store::read("orders/" + market + ".json");
  } catch (const store::Http& e) {
    if (e.code == 401) throw std::runtime_error("EOD_TOKEN rejected by GitHub (expired or revoked): put the current token in .env");
    throw std::runtime_error("GitHub answered " + std::to_string(e.code));
  }
  if (!r.body)
    throw std::runtime_error("orders/" + market + ".json not readable: the EOD_TOKEN has no access to svr-net/eod (Repository access, Contents read), or the " +
                             market + " job has not written it yet");
  const fs::path out = fs::path(cacheDir()) / (market + ".json");
  csv::writeAtomic(out, *r.body);
  return out;
}

inline double num(const ojson& v) { return v.is_number() ? v.get<double>() : 0.0; }

// GET /orders?market=: the orders file with each order's quantity (UK limits are in pence), the market and the capital.
inline ojson orders(const std::string& market) {
  ojson book = ojson::parse(csv::slurp(fetch(market).string()));
  if (book.contains("orders") && book["orders"].is_array()) {
    for (auto& o : book["orders"]) {
      if (!o.is_object()) continue;
      const double limit = num(o.value("limit", ojson()));
      const double share = market == "UK" ? limit / 100.0 : limit;
      const double cap = o.contains("capital") && num(o["capital"]) != 0 ? num(o["capital"]) : capital();
      o["quantity"] = share > 0 ? (long long)std::floor(cap / share) : 0LL;
    }
  }
  book["market"] = market;
  book["capital"] = capital();
  return book;
}

// Why the market's orders are not the last session's ("": they are): its own exchange's session, not the last weekday.
inline std::string stale(const ojson& book, const std::string& market, const std::string& day) {
  const std::string asOf = book.value("asOf", ""), last = calendar::previousSession(market, day);
  if (asOf.empty()) return "orders with no date";
  return asOf < last ? "orders from " + asOf + ", not from the last session (" + last + ")" : "";
}

// The account's money is every market's together and none beyond it (no margin). Each market's scan learns the split
// from every market's record as it stands then, so scans at different times see different records and their own
// shares need not add up (13 Dec: 117%, then 83% with money left idle). So every market takes its share from one split:
// the newest (budget.split, budget.at; each scan makes it again at publishing, on every market's newest record), its money and its orders' amounts scaled from the share its own scan gave
// it to that one (a market the newest split gives nothing: no buys). Books written before scans carried their split:
// the shares added up (sum) and scaled down only when over the whole.
inline ojson scaled(ojson book, double f) {
  if (book.contains("budget") && book["budget"].is_object())
    for (const char* k : {"total", "amount", "share"})
      if (book["budget"].contains(k) && book["budget"][k].is_number()) book["budget"][k] = num(book["budget"][k]) * f;
  for (const char* list : {"orders", "watch"})
    if (book.contains(list) && book[list].is_array())
      for (auto& o : book[list])
        if (o.is_object() && o.contains("capital") && o["capital"].is_number()) o["capital"] = num(o["capital"]) * f;
  book["withinAccount"] = f;
  return book;
}
// With the whole account's money in the market's currency (budget.full), a book is sized on the newest split directly:
// its money that share of the whole, each order's amount its money over the book's number of orders (at most an
// order's own cap), and a book whose own scan gave it nothing places its orders kept apart (unfunded) when the newest
// split funds it.
// A share under kSplitFloor is none: a split's weights never reach 0 exactly (US 2.4e-129, 18 Dec), and any share above it
// placed a market's kept orders at an amount of nothing.
constexpr double kSplitFloor = 1e-6;
inline ojson onSplit(ojson book, double target) {
  const double own = num(book["budget"].value("share", ojson()));  // no reference kept: adding a key moves the object's items
  if (!(target >= kSplitFloor)) {
    book["orders"] = ojson::array(), book["watch"] = ojson::array();
    for (const char* k : {"total", "amount", "share"}) book["budget"][k] = 0.0;
    book["withinAccount"] = 0.0;
    return book;
  }
  if ((!book.contains("orders") || book["orders"].empty()) && book.contains("unfunded") && book["unfunded"].is_array()) book["orders"] = book["unfunded"];
  const double total = target * num(book["budget"]["full"]), trades = std::max(1.0, num(book["budget"].value("trades", ojson(1.0)))), amount = total / trades;
  for (const char* list : {"orders", "watch"})
    if (book.contains(list) && book[list].is_array())
      for (auto& o : book[list])
        if (o.is_object()) o["capital"] = o.contains("maxCapital") && num(o["maxCapital"]) > 0 ? std::min(amount, num(o["maxCapital"])) : amount;
  book["budget"]["total"] = total, book["budget"]["amount"] = amount, book["budget"]["share"] = target;
  book["withinAccount"] = own > 0 ? target / own : 1.0;
  return book;
}
inline ojson withinAccount(ojson book, double sum, const std::string& market = "", const std::map<std::string, double>& split = {}) {
  const double own = book.contains("budget") && book["budget"].is_object() ? num(book["budget"].value("share", ojson())) : 0.0;
  if (!split.empty() && !market.empty() && book.contains("budget") && book["budget"].is_object() && num(book["budget"].value("full", ojson())) > 0) {
    double whole = 0;
    for (const auto& [m, v] : split) whole += std::max(0.0, v);
    return onSplit(std::move(book), split.count(market) ? std::max(0.0, split.at(market)) / std::max(1.0, whole) : 0.0);
  }
  if (!split.empty() && !market.empty() && own > 0) {
    double whole = 0;
    for (const auto& [m, v] : split) whole += std::max(0.0, v);
    const double target = split.count(market) ? std::max(0.0, split.at(market)) / std::max(1.0, whole) : 0.0;
    if (!(target >= kSplitFloor)) {  // the newest split gives this market nothing: no buys (an amount of 0 would mean the default)
      book["orders"] = ojson::array(), book["watch"] = ojson::array();
      return scaled(std::move(book), 0.0);
    }
    return std::abs(target / own - 1) < 1e-12 ? book : scaled(std::move(book), target / own);
  }
  return sum > 1 ? scaled(std::move(book), 1.0 / sum) : book;
}
// The newest scan's split of the account's money across the markets (none: no book carries one yet).
inline std::map<std::string, double> latestSplit() {
  std::string at;
  std::map<std::string, double> out;
  for (const auto& m : MARKETS) try {
      const ojson b = ojson::parse(csv::slurp(fetch(m).string()));
      if (!b.contains("budget") || !b["budget"].is_object()) continue;
      const ojson& bb = b["budget"];
      if (!bb.contains("split") || !bb["split"].is_object() || !bb.contains("at") || !bb["at"].is_string() || bb["at"].get<std::string>() <= at) continue;
      at = bb["at"].get<std::string>();
      out.clear();
      for (auto it = bb["split"].begin(); it != bb["split"].end(); ++it)
        if (it.value().is_number()) out[it.key()] = it.value().get<double>();
    } catch (...) {
    }
  return out;
}
// A book beside a market's own (its kind "momentum": orders/<MARKET>-<kind>.json) with its money: its own share
// of the newest split (<MARKET>-<kind>) of the whole account's money in the market's currency; none for it, no money.
inline ojson beside(const std::string& market, const std::string& kind) {
  ojson book = ojson::parse(csv::slurp(fetch(market + "-" + kind).string()));
  const ojson own = ojson::parse(csv::slurp(fetch(market).string()));
  const auto split = latestSplit();
  double whole = 0;
  for (const auto& [m, v] : split) whole += std::max(0.0, v);
  const auto it = split.find(market + "-" + kind);
  book["money"] = it == split.end() ? 0.0 : std::max(0.0, it->second) / std::max(1.0, whole) * num(own.at("budget").at("full"));
  return book;
}
// The markets' published shares of the account's money, added up (a market whose book cannot be read: none).
inline double sharesOfAll() {
  double sum = 0;
  for (const auto& m : MARKETS) try {
      const ojson b = ojson::parse(csv::slurp(fetch(m).string()));
      if (b.contains("budget") && b["budget"].is_object()) sum += num(b["budget"].value("share", ojson()));
    } catch (...) {
    }
  return sum;
}

// GET /history: by day and market (newest first): the orders placed, IBKR's fills (the day's latest report) and the model's own result.
inline ojson history(const std::string& dir = historyDir()) {
  std::vector<std::string> keys;
  std::map<std::string, ojson> days;
  std::ifstream f(fs::path(dir) / "history.jsonl");
  for (std::string line; std::getline(f, line);) {
    ojson r;
    try {
      r = ojson::parse(line);
    } catch (...) {
      continue;
    }
    if (!r.is_object() || !r.contains("date") || !r.contains("market") || r["date"].is_null() || r["market"].is_null()) continue;
    const auto str = [](const ojson& v) { return v.is_string() ? v.get<std::string>() : v.dump(); };
    const std::string key = str(r["date"]) + std::string(1, '\0') + str(r["market"]);
    if (!days.count(key)) {
      keys.push_back(key);
      days[key] = ojson{{"date", r["date"]}, {"market", r["market"]}, {"orders", ojson::array()}, {"trades", ojson::array()}, {"model", ojson::array()}};
    }
    ojson& d = days[key];
    const std::string kind = r.value("kind", "");
    if (kind == "placed") d["orders"] = r.value("orders", ojson::array());
    else if (kind == "result") d["trades"] = r.value("trades", ojson::array());
    else if (kind == "model") d["model"] = r.value("trades", ojson::array());
  }
  std::vector<ojson> out;
  for (const auto& k : keys) out.push_back(days[k]);
  const auto str = [](const ojson& v) { return v.is_string() ? v.get<std::string>() : v.dump(); };
  std::stable_sort(out.begin(), out.end(), [&](const ojson& a, const ojson& b) {
    const std::string da = str(a["date"]), db = str(b["date"]);
    if (da != db) return da > db;
    return str(a["market"]) > str(b["market"]);
  });
  return ojson(out);
}

}  // namespace bridge::book
