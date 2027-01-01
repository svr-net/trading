// The broker's costs (IBKR): commissions, taxes and the quoted spread. One model for every order the engine lists
// (apps/ofm_strategy.cpp) and every near-close pick (scan/near.hpp).
#pragma once

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "strategy/spreads.hpp"

struct Costs {
  std::string market;
  bool tiered = false;
  bool cfd = false;  // the shares traded as IBKR's CFDs, held a night: 0.05% an order, 3 in its currency at least, no tax on buying
  std::set<std::string> stampFree;
  std::map<std::string, std::vector<double>> venue;  // amount, rate, minimum, fee, tax on buying, tax both sides, tax on buying held
  std::map<std::string, double> spread;  // each share's quoted spread measured at IBKR (its median over the session, a fraction)
  double spreadOther = 0;                // a share not measured: the measured shares' median

  const std::vector<double>* venueOf(const std::string& t) const {
    const auto k = t.find(':');
    if (k == std::string::npos) return nullptr;
    const auto v = venue.find(t.substr(0, k));
    return v == venue.end() ? nullptr : &v->second;
  }
  double commission(double value, const std::string& t, double price) const {
    if (!(value > 0)) return 0;
    if (cfd) return std::max(3.0, 0.0005 * value);
    if (market == "US") {
      const double sh = price > 0 ? std::max(1.0, std::floor(value / price)) : 1.0;
      return tiered ? std::max(0.35, 0.0035 * sh) + 0.0005 * sh : std::min(0.01 * value, std::max(1.0, 0.005 * sh));
    }
    // fixed pricing as the account's fills charge it (8-16 Dec 2026): GBP 4 an order in London (every order, GBP 843 to
    // 3,747); 0.1% above GBP 4,000 as in the euro area's exchanges, where the fills charged 0.1%, at least EUR 4 (not yet
    // seen on a London order that large)
    if (market == "UK") return tiered ? std::max(1.0, 0.0005 * value) + std::max(0.10, 0.000045 * value) + 0.06 : std::max(4.0, 0.001 * value);
    const auto* v = venueOf(t);
    if (!v) return std::max(4.0, 0.001 * value);
    // tiered pricing in the euro area's exchanges (IBKR: 0.05% of the value at the lowest monthly tier, at least EUR 1.25
    // an order, instead of fixed pricing's 0.1%, at least EUR 4: the table's rate is the fixed one, so not that), plus
    // about 0.01% for the exchange's and clearing fees fixed pricing includes; elsewhere (Oslo, ASX, SGX) the table's
    // fixed rates are kept
    if (tiered && euro(t)) return std::max(1.25, 0.0005 * value) + ((*v)[3] + (*v)[5] + 0.0001) * value;
    return std::max((*v)[2], (*v)[1] * value) + ((*v)[3] + (*v)[5]) * value;
  }
  static bool euro(const std::string& t) {
    const std::string ex = t.substr(0, t.find(':'));
    return ex == "PAR" || ex == "AMS" || ex == "BRU" || ex == "LIS" || ex == "MSE" || ex == "FRA";
  }
  double buyTax(const std::string& t) const {
    if (cfd) return 0.05 / 360;  // none, but a night's financing: IBKR's benchmark and up to 2.5%
    if (market == "UK") return stampFree.count(t) ? 0.0 : 0.005;
    if (market == "US") return 0.0;
    const auto* v = venueOf(t);
    return v ? (*v)[6] : 0.0;
  }
  double saleFees(double value, double price) const {
    if (market != "US" || !(value > 0)) return 0;
    return 0.0000278 * value + std::min(8.30, 0.000166 * (price > 0 ? std::floor(value / price) : 0.0));
  }
  double spreadOf(const std::string& t) const {
    const auto sp = spread.find(t);
    return sp != spread.end() ? sp->second : spreadOther;
  }
  // The round trip as a share of the order's value; price in the currency (not pence).
  double roundTrip(double value, const std::string& t, double price) const {
    // the spread crossed once over the round trip (half buying at the ask, half selling at the bid)
    return value > 0 ? (2 * commission(value, t, price) + saleFees(value, price)) / value + buyTax(t) + spreadOf(t) : 0.0;
  }

  // What the costs rest on, each from its file ("": none): the shares free of stamp duty (one a line), the spreads
  // measured at IBKR (the store's spreads/<MARKET>) and the exchanges' commissions and taxes (tools/venues.txt).
  static Costs read(const std::string& market, bool tiered, const std::string& stampFree, const std::string& spreadsDir, const std::string& venues) {
    Costs c;
    c.market = market, c.tiered = tiered;
    std::ifstream free(stampFree), at(venues);
    for (std::string l; !stampFree.empty() && std::getline(free, l);)
      if (!l.empty() && l[0] != '#') c.stampFree.insert(l.substr(0, l.find_first_of(", \t\r")));
    if (!spreadsDir.empty()) {
      auto sp = spreads::read(spreadsDir);
      c.spread = std::move(sp.of), c.spreadOther = std::max(0.0, sp.other);
    }
    for (std::string l; !venues.empty() && std::getline(at, l);) {
      if (l.empty() || l[0] == '#') continue;
      std::istringstream s(l);
      std::string ex;
      s >> ex;
      std::vector<double> v;
      for (double x; s >> x;) v.push_back(x);
      if (v.size() < 6) continue;
      if (v.size() < 7) v.push_back(v[4]);
      c.venue[ex] = v;
    }
    return c;
  }
};
