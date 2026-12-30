// The live desk's health (ofm_scan live), read from the store: what no test of the code can see. In each open session
// the 5-minute checks run and search the market for new buys, and no market loses money on its real trades.
#pragma once

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <istream>
#include <map>
#include <set>
#include <sstream>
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

// Each share-day's low and high in the regular session ("UK 2026-12-21 FAN"), from IBKR's daily bars.
using Ranges = std::map<std::string, std::pair<double, double>>;
inline void addBars(Ranges& out, const std::string& market, std::istream& csv) {
  for (std::string line; std::getline(csv, line);) {
    std::istringstream in(line);
    std::string day, share, open, high, low;
    if (!std::getline(in, day, ',') || !eod::isDay(day) || !std::getline(in, share, ',') || !std::getline(in, open, ',') || !std::getline(in, high, ',') || !std::getline(in, low, ',')) continue;
    out[market + " " + day + " " + share.substr(share.find(':') + 1)] = {std::atof(low.c_str()), std::atof(high.c_str())};
  }
}

// Each market's real trades closed since the day, from IBKR's own profit on each sale after its commissions. A paper
// account also fills at prices the session never reaches (SYRE: bought under its day's low on 24 Dec 2026, sold 7% over
// the day's high on the 28th): a trade bought or sold outside its day's range is counted apart, never as a result.
struct Real {
  std::map<std::string, double> trades;  // a share and its day: a sale filled in parts is one trade
  std::set<std::string> apart;
  double apartPnl = 0;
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
    char b[200];
    std::snprintf(b, sizeof b, "%zu trades closed, %zu won, %+.2f %s after costs", trades.size(), won(), total(), currency.c_str());
    std::string s = b;
    if (!apart.empty()) std::snprintf(b, sizeof b, " (%zu more, %+.2f, at prices the session never reached: not counted)", apart.size(), apartPnl), s += b;
    return s;
  }
  bool losing() const { return trades.size() >= kTrades && total() < 0; }
};
inline std::map<std::string, Real> real(const std::vector<ojson>& records, const std::string& since, const Ranges& ranges = {}) {
  std::map<std::string, Real> out;
  std::set<std::string> bad;  // the shares held from a buy outside its day's range
  std::map<std::string, const ojson*> last;  // a day reported again (the index trade's, after New York's close): its last report
  for (const auto& r : records)
    if (r.value("kind", "") == "result") last[r.value("market", "") + r.value("date", "")] = &r;
  for (const auto& r : records) {
    const std::string market = r.value("market", ""), day = r.value("date", "");
    if (r.value("kind", "") != "result" || last[market + day] != &r) continue;
    const auto off = [&](const std::string& share, const ojson& price) {
      const auto g = ranges.find(market + " " + day + " " + share);
      return g != ranges.end() && price.is_number() && (price.get<double>() < g->second.first * 0.9999 || price.get<double>() > g->second.second * 1.0001);
    };
    const auto close = [&](const std::string& share, const ojson& price, const ojson& pnl, const std::string& currency) {
      const bool apart = off(share, price) || bad.erase(market + " " + share);
      if (day < since || !pnl.is_number()) return;
      Real& m = out[market];
      m.currency = currency;
      if (apart) m.apart.insert(day + " " + share), m.apartPnl += pnl.get<double>();
      else m.trades[day + " " + share] += pnl.get<double>();
    };
    // every book's sales, each with IBKR's profit; the records before 29 Dec 2026: the model's trades alone, a sum each
    const ojson fills = r.value("fills", ojson::array());
    if (!fills.empty() && fills[0].contains("pnl")) {
      for (const auto& f : fills) {
        const std::string share = f.value("ticker", "");
        if (f.value("side", "") == "SLD") close(share, f.value("price", ojson()), f["pnl"], f.value("currency", ""));
        else if (off(share, f.value("price", ojson()))) bad.insert(market + " " + share);
      }
    } else {
      for (const auto& t : r.value("trades", ojson::array())) {
        const std::string share = t.value("ticker", "");
        if (t.value("bought", 0.0) > 0 && off(share, t.value("buy", ojson()))) bad.insert(market + " " + share);
        if (t.value("sold", 0.0) > 0) close(share, t.value("sell", ojson()), t.value("pnl", ojson()), t.value("currency", ""));
      }
    }
  }
  return out;
}

}  // namespace live
