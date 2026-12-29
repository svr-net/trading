// The live desk's health (ofm_scan live), read from the store: what no test of the code can see. In each open session
// the 5-minute checks run and search the market for new buys, and no market loses money on its real trades.
#pragma once

#include <cstdio>
#include <ctime>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "eod/common.hpp"

namespace live {
using ojson = nlohmann::ordered_json;

inline constexpr int kFirstMinutes = 45;  // the checks start 15 minutes after the open at the latest, six take 30 more
inline constexpr int kLateMinutes = 20;   // a check every 5 minutes, the store's copy a few minutes behind
inline constexpr int kDays = 14;          // the real trades judged: the last two weeks'
inline constexpr std::size_t kTrades = 5;  // fewer say nothing of a market

inline std::time_t utc(const std::string& at) {
  std::tm t{};
  if (std::sscanf(at.c_str(), "%d-%d-%dT%d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return 0;
  t.tm_year -= 1900, t.tm_mon -= 1;
  return timegm(&t);
}

// What is wrong with a market's 5-minute checks now ("" nothing, or no session open long enough), from the desk's file.
inline std::string checksFault(const ojson& state, std::time_t now) {
  for (const auto& s : state.value("sessions", ojson::array())) {
    const std::time_t opens = utc(s.value("opens", "")), closes = utc(s.value("closes", ""));
    if (now < opens + kFirstMinutes * 60 || now > closes) continue;
    const ojson ck = state.contains("checks") && state["checks"].is_object() ? state["checks"] : ojson::object();
    if (ck.value("day", "") != s.value("day", "")) return "no 5-minute check today, " + std::to_string((now - opens) / 60) + " minutes after the open";
    const auto old = (now - utc(ck.value("last", ""))) / 60;
    if (old > kLateMinutes) return "no 5-minute check for " + std::to_string(old) + " minutes";
    if (!ck.value("ok", true)) return "the last 5-minute check failed";
    return ck.value("fault", "");
  }
  return "";
}

// Each market's real trades closed since the day, from IBKR's own profit on each sale after its commissions.
struct Real {
  std::map<std::string, double> trades;  // a share and its day: a sale filled in parts is one trade
  std::string currency;
  double total() const {
    double t = 0;
    for (const auto& [k, v] : trades) t += v;
    return t;
  }
  std::size_t won() const {
    std::size_t n = 0;
    for (const auto& [k, v] : trades) n += v > 0;
    return n;
  }
  std::string text() const {
    char b[96];
    std::snprintf(b, sizeof b, "%zu trades closed, %zu won, %+.2f %s after costs", trades.size(), won(), total(), currency.c_str());
    return b;
  }
  bool losing() const { return trades.size() >= kTrades && total() < 0; }
};
inline std::map<std::string, Real> real(const std::vector<ojson>& records, const std::string& since) {
  std::map<std::string, Real> out;
  for (const auto& r : records) {
    if (r.value("kind", "") != "result" || r.value("date", "") < since) continue;
    // every book's sales, each with IBKR's profit; the records before 29 Dec 2026: the model's trades alone, a sum each
    const ojson fills = r.value("fills", ojson::array());
    const bool each = !fills.empty() && fills[0].contains("pnl");
    for (const auto& x : each ? fills : r.value("trades", ojson::array())) {
      if (!x.contains("pnl") || !x["pnl"].is_number() || (!each && x.value("sold", 0.0) <= 0)) continue;
      Real& m = out[r.value("market", "")];
      m.trades[r.value("date", "") + " " + x.value("ticker", "")] += x["pnl"].get<double>(), m.currency = x.value("currency", "");
    }
  }
  return out;
}

}  // namespace live
