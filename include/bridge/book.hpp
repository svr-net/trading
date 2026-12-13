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

#include "bridge/csv.hpp"
#include "bridge/store.hpp"

namespace bridge::book {

using ojson = nlohmann::ordered_json;
namespace fs = std::filesystem;

inline const std::vector<std::string> MARKETS{"UK", "EU", "US", "APAC", "INDEX"};
inline double capital() { return std::stod(env("CAPITAL", "5000")); }
inline std::string cacheDir() { return env("ORDERS_DIR", "/tmp/ofm-orders"); }
inline std::string historyDir() { return env("HISTORY_DIR", env("ORDERS_DIR", "/tmp/ofm-orders")); }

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
  store::writeAtomic(out, *r.body);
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

// The account's money is every market's together and none beyond it (no margin): each market's scan decides its own
// share from the others' last ones, so the published shares can add up to more than the whole (13 Dec: 117%). Then each
// book's money and its orders' amounts are scaled down in proportion (sum: the markets' published shares), so that
// together they are the whole; at or under it, the book as it is.
inline ojson withinAccount(ojson book, double sum) {
  if (!(sum > 1)) return book;
  const double f = 1.0 / sum;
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
