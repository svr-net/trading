// Shadow mode (the Java bridge's Shadow, for the bridge on GitHub Actions): at each 5-minute bar of the session, each
// of the day's first six orders in its state (not filled yet: the price's distance above its limit; bought: its move
// since the buy; both in the share's daily volatilities, at the bar's close) and the action the learnt intraday policy
// (config/intraday-policy.json) would take there. Only recorded: no order is changed. The bridge's tick runs every 10
// minutes, so one check records every bar finished since the last one (the fills counted up to each bar's end).
#pragma once

#include <cmath>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/broker.hpp"

namespace bridge::shadow {

using ojson = nlohmann::ordered_json;

// A finished 5-minute bar: its end as hh:mm UTC (fills up to then count), its time to show (hh:mm, the market's), its close.
struct Bar5 {
  std::string endUtc, shown;
  double close = 0;
};

inline int bucket(double x, const std::vector<double>& edges) {
  int n = 0;
  for (double v : edges)
    if (x > v) ++n;
  return n;
}
inline std::vector<double> buckets(const ojson* pol, const char* key, std::vector<double> fallback) {
  if (!pol || !pol->contains(key) || !(*pol)[key].is_array() || (*pol)[key].empty()) return fallback;
  std::vector<double> b;
  for (const auto& x : (*pol)[key]) b.push_back(x.is_number() ? x.get<double>() : NAN);
  return b;
}
inline double num(const ojson& o, const char* k) { return o.contains(k) && o[k].is_number() ? o[k].get<double>() : NAN; }
// Whether a fill at hh:mm UTC came by a bar's end at hh:mm UTC: within the 12 hours before it (Sydney's session
// crosses midnight UTC); a fill without a time counts.
inline bool byEnd(const std::string& fill, const std::string& end) {
  if (fill.size() < 5 || end.size() < 5) return true;
  const int f = std::stoi(fill.substr(0, 2)) * 60 + std::stoi(fill.substr(3, 2)), e = std::stoi(end.substr(0, 2)) * 60 + std::stoi(end.substr(3, 2));
  return ((e - f) % 1440 + 1440) % 1440 < 720;
}

// One order's rows for the bars from index `from` on (the bar's index in the day is the policy's check).
inline std::vector<ojson> rows(const ojson& order, const ojson* pol, const std::string& symbol, const std::vector<Bar5>& bars, std::size_t from,
                               const std::vector<Fill>& fills) {
  std::vector<ojson> out;
  const std::string ticker = order.value("ticker", "");
  const double sigma = num(order, "sigma"), limit = num(order, "limit");
  const bool dayEntry = order.contains("entryDay") && order["entryDay"].is_boolean() && order["entryDay"].get<bool>();
  for (std::size_t c = from; c < bars.size(); ++c) {
    ojson row{{"time", bars[c].shown}, {"ticker", ticker}};
    if (!(sigma > 0)) {
      row["status"] = "no volatility in the orders file";
      out.push_back(row);
      continue;
    }
    const double px = bars[c].close;
    double bought = 0, sold = 0, cost = 0;
    for (const auto& f : fills) {
      if (f.share.symbol != symbol || f.ref.rfind("ofm-", 0) != 0 || !byEnd(f.time, bars[c].endUtc)) continue;
      if (f.side == "BOT") bought += f.shares, cost += f.shares * f.price;
      else if (f.side == "SLD") sold += f.shares;
    }
    row["price"] = px;
    row["bar"] = (long long)c;
    std::string kind;
    int b;
    if (bought > 0 && bought - sold > 1e-9) {
      const double entry = cost / bought, z = (px / entry - 1) / sigma;
      kind = "pos";
      b = bucket(z, buckets(pol, "zBuckets", {-1.5, -0.75, -0.25, 0.25, 0.75, 1.5}));
      row["status"] = "bought", row["entry"] = entry, row["moveSigma"] = z;
    } else if (bought > 0) {
      row["status"] = "sold today (take-profit, stop or close)";
      out.push_back(row);
      continue;
    } else {
      const double g = limit > 0 ? (px / limit - 1) / sigma : NAN;
      kind = "wait";
      b = bucket(g, buckets(pol, "gapBuckets", {0.25, 0.5, 1.0, 2.0}));
      row["status"] = "not filled", row["limit"] = limit;
      row["gapSigma"] = std::isfinite(g) ? ojson(g) : ojson();
    }
    row["state"] = kind + " " + std::to_string(b);
    const std::string base = kind == "pos" ? "hold" : "keep";
    if (!pol) {
      row["action"] = base;
      row["policy"] = "none yet (recorded only)";
    } else {
      const int every = std::max(1, (int)(std::isfinite(num(*pol, "every")) ? num(*pol, "every") : 1));
      std::string act = base;
      if ((int(c) + 1) % every == 0 && pol->contains("states") && (*pol)["states"].is_array())
        for (const auto& st : (*pol)["states"]) {
          if (st.value("kind", "") != kind || (int)num(st, "check") != int(c) / every || (int)num(st, "bucket") != b) continue;
          if (kind == "wait" && (st.contains("dayEntry") && st["dayEntry"].is_boolean() && st["dayEntry"].get<bool>()) != dayEntry) continue;
          act = st.value("action", base);
        }
      row["action"] = act;
      row["policy"] = "learnt " + (pol->contains("learnt") ? (*pol)["learnt"].get<std::string>() : std::string("?"));
    }
    out.push_back(row);
  }
  return out;
}

}  // namespace bridge::shadow
