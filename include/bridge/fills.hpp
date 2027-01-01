// The day's fills. IB Gateway lists only those since midnight London, which falls inside APAC's session while Sydney
// opens at 23:00 UTC: its buys, placed from 23:15, were gone from the report, the record and the market's card an hour
// later. What the gateway lists is noted in one file, and a noted fill it no longer lists counts until the day of its
// market ends.
#pragma once

#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/broker.hpp"
#include "bridge/calendar.hpp"
#include "bridge/csv.hpp"

namespace bridge {

// An order reference of one of the market's books: the day's (ofm-<M>-), the hold book's (H-) and its stops (S), and
// the index trade's (D-); never another market's whose name starts the same (UKP), nor the world fund's (UKF-: its
// orders cost what no share's does).
// Whatever day it names (a held position's stop placed days before fills today): IBKR's executions are today's.
inline bool marketRef(const std::string& ref, const std::string& market) {
  const std::string p = "ofm-" + market;
  if (ref.rfind(p, 0) != 0) return false;
  for (const std::string k : {"-", "H-", "S", "D-", "N-"})
    if (ref.compare(p.size(), k.size(), k) == 0) return true;
  return false;
}

// Whether the moment is in the day it is now in the market the order reference names.
inline bool sameMarketDay(const std::string& ref, std::chrono::sys_seconds t, std::chrono::sys_seconds now) {
  using namespace std::chrono;
  for (const auto& [market, open] : marketOpen()) {
    if (!marketRef(ref, market)) continue;
    const auto* z = locate_zone(open.zone);
    return floor<days>(z->to_local(t)) == floor<days>(z->to_local(now));
  }
  return false;
}

// The fills the gateway lists now, after the noted ones of the market's day it no longer lists; the file kept up to date.
inline std::vector<Fill> withNoted(const std::vector<Fill>& listed, const std::filesystem::path& file, std::chrono::sys_seconds now) {
  using namespace std::chrono;
  using json = nlohmann::json;
  std::set<std::string> ids;
  for (const auto& f : listed) ids.insert(f.execId);
  std::vector<Fill> all;
  json was = json::array(), notes = json::array();
  try {
    if (std::filesystem::exists(file)) was = json::parse(csv::slurp(file.string()));
    for (const auto& r : was) {
      const std::string ref = r.at("ref"), id = r.at("execId");
      if (ids.count(id) || !sameMarketDay(ref, sys_seconds{seconds{r.at("at").get<long long>()}}, now)) continue;
      Fill f;
      f.share = {r.at("conId"), r.at("symbol"), r.at("exchange"), r.at("primaryExchange"), r.at("currency")};
      f.side = r.at("side"), f.shares = r.at("shares"), f.price = r.at("price"), f.ref = ref, f.permId = r.at("permId"), f.execId = id, f.time = r.at("time");
      f.commission = r.at("commission"), f.realizedPnl = r.at("realizedPnl");
      all.push_back(f), notes.push_back(r);
    }
  } catch (const std::exception& e) {
    std::cerr << "  noted fills not read: " << e.what() << std::endl;
  }
  for (const auto& f : listed) {
    all.push_back(f);
    int h = 0, m = 0;
    if (f.execId.empty() || std::sscanf(f.time.c_str(), "%d:%d", &h, &m) != 2) continue;
    // its time of day (UTC) as a moment: the last one, a minute allowed between the clocks
    sys_seconds t = floor<days>(now) + hours(h) + minutes(m);
    if (t > now + minutes(1)) t -= days(1);
    notes.push_back({{"at", t.time_since_epoch().count()}, {"conId", f.share.conId}, {"symbol", f.share.symbol}, {"exchange", f.share.exchange},
                     {"primaryExchange", f.share.primaryExchange}, {"currency", f.share.currency}, {"side", f.side}, {"shares", f.shares}, {"price", f.price},
                     {"ref", f.ref}, {"permId", f.permId}, {"execId", f.execId}, {"time", f.time}, {"commission", f.commission}, {"realizedPnl", f.realizedPnl}});
  }
  if (notes != was) try {
      csv::writeAtomic(file, notes.dump());
    } catch (const std::exception& e) {
      std::cerr << "  fills not noted: " << e.what() << std::endl;
    }
  return all;
}


// What IBKR took for the market's last filled order (the history's results), in its currency; 0: none known.
inline double lastCharge(const std::string& market, const std::filesystem::path& dir = historyDir()) {
  double charge = 0;
  std::ifstream f(dir / "history.jsonl");
  for (std::string line; std::getline(f, line);) {
    const auto r = nlohmann::json::parse(line, nullptr, false);
    if (!r.is_object() || r.value("kind", "") != "result" || r.value("market", "") != market || !r.contains("fills")) continue;
    std::string order;
    for (const auto& x : r["fills"]) {
      const auto c = x.value("commission", nlohmann::json());
      if (!c.is_number() || !(c > 0)) continue;
      const std::string of = x.value("ref", "") + " " + x.value("side", "") + " " + x.value("ticker", "");
      charge = (of == order ? charge : 0) + c.get<double>(), order = of;
    }
  }
  return charge;
}

// The commission plan IBKR charges the account by, read from the newest filled order whose fee tells its two plans apart:
// "fixed" (USD 0.005 a share, at least 1; GBP and EUR 0.1%, at least 4) or "tiered" (USD 0.0035 a share, at least 0.35, and
// its fees; 0.05%, at least GBP 1 or EUR 1.25, and theirs); "" none yet. The evening's tests count what it says, not what
// the account is thought to be on (18 to 29 December 2026: tiered counted, fixed charged on every order). London's buys
// carry stamp duty in their fee: only its sales are read.
inline std::string pricing(const std::filesystem::path& dir = historyDir()) {
  std::string plan;
  std::ifstream f(dir / "history.jsonl");
  for (std::string line; std::getline(f, line);) {
    const auto r = nlohmann::json::parse(line, nullptr, false);
    if (!r.is_object() || r.value("kind", "") != "result" || !r.contains("fills") || !r["fills"].is_array()) continue;
    const std::string market = r.value("market", "");
    struct Sum {
      double shares = 0, value = 0, fee = 0;
    };
    std::vector<std::pair<std::string, Sum>> orders;  // an order's fills together, in their order
    for (const auto& x : r["fills"]) {
      const auto fee = x.value("commission", nlohmann::json()), n = x.value("shares", nlohmann::json()), price = x.value("price", nlohmann::json());
      const std::string side = x.value("side", "");
      if (!fee.is_number() || !(fee > 0) || !n.is_number() || !price.is_number() || (market == "UK" && side != "SLD")) continue;
      const std::string of = x.value("ref", "") + " " + side + " " + x.value("ticker", "");
      if (orders.empty() || orders.back().first != of) orders.push_back({of, {}});
      Sum& s = orders.back().second;
      s.shares += n.get<double>(), s.value += n.get<double>() * price.get<double>() / (market == "UK" ? 100 : 1), s.fee += fee.get<double>();
    }
    for (const auto& [of, s] : orders) {
      double fixed = 0, tiered = 0;
      if (market == "US") fixed = std::max(1.0, 0.005 * s.shares), tiered = std::max(0.35, 0.0035 * s.shares) + 0.0005 * s.shares;
      else if (market == "UK") fixed = std::max(4.0, 0.001 * s.value), tiered = std::max(1.0, 0.0005 * s.value) + std::max(0.10, 0.000045 * s.value) + 0.06;
      else if (market == "EU") fixed = std::max(4.0, 0.001 * s.value), tiered = std::max(1.25, 0.0005 * s.value) + 0.0001 * s.value;
      else continue;
      if (fixed > 1.2 * tiered) plan = s.fee * s.fee > fixed * tiered ? "fixed" : "tiered";  // the nearer of the two, as a ratio
    }
  }
  return plan;
}

}  // namespace bridge
