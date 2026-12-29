// The chance that a held share leaves with a net profit: from its price now, every run of its real sessions in the last
// year as long as it may still be held, without the year's own trend; its stop and take-profit working, sold at the last
// session's close; a profit when the sale pays more than the buy and both orders' costs.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace bridge::chance {

struct Session {
  double open, high, low, close;  // over the close before
};
inline constexpr std::size_t kYear = 250, kLeast = 60;

// A share's sessions from its daily bars (date,ticker,open,high,low,close,..; months in order), by the ticker's code.
inline std::vector<Session> sessions(const std::vector<std::string>& months, const std::string& code) {
  std::vector<Session> out;
  double before = 0, trend = 0;
  for (const auto& month : months) {
    std::istringstream in(month);
    for (std::string l; std::getline(in, l);) {
      const std::size_t a = l.find(',') + 1, z = l.find(',', a), c = l.rfind(':', z);
      if (a == 0 || z == std::string::npos || l.compare(c == std::string::npos || c < a ? a : c + 1, z - (c == std::string::npos || c < a ? a : c + 1), code) != 0) continue;
      double p[4] = {};
      const char* at = l.c_str() + z;
      for (double& x : p) {
        char* end = nullptr;
        x = *at ? std::strtod(at + 1, &end) : 0;
        at = end ? end : at;
      }
      if (std::min({p[0], p[1], p[2], p[3]}) <= 0) continue;
      if (before > 0 && std::fabs(std::log(p[3] / before)) < 0.4) out.push_back({p[0] / before, p[1] / before, p[2] / before, p[3] / before});  // a longer jump: a split
      before = p[3];
    }
  }
  if (out.size() > kYear) out.erase(out.begin(), out.end() - kYear);
  for (const auto& s : out) trend += std::log(s.close) / double(out.size());
  const double flat = std::exp(-trend);
  for (auto& s : out) s.open *= flat, s.high *= flat, s.low *= flat, s.close *= flat;
  return out;
}

// `left`: the sessions it may still be held, today's included; `open`: today's has begun (no night before it). NAN: too
// few sessions to tell.
inline double of(const std::vector<Session>& past, int left, bool open, double price, double take, double stop, double even) {
  const std::size_t n = std::size_t(std::max(1, left));
  if (past.size() < kLeast + n || !(price > 0 && even > 0)) return NAN;
  std::size_t won = 0, runs = past.size() - n + 1;
  for (std::size_t q = 0; q < runs; ++q) {
    double p = price, sale = 0;
    for (std::size_t k = q; k < q + n && !(sale > 0); ++k) {
      const double from = open && k == q ? p / past[k].open : p, o = from * past[k].open;
      if ((stop > 0 && o <= stop) || (take > 0 && o >= take)) sale = o;
      else if (stop > 0 && from * past[k].low <= stop) sale = stop;
      else if (take > 0 && from * past[k].high >= take) sale = take;
      p = from * past[k].close;
    }
    won += (sale > 0 ? sale : p) > even;
  }
  return double(won) / double(runs);
}

// Each held row of the desk's state (steps::state) with its chance, as `p`.
inline void add(nlohmann::ordered_json& state, bool open, const std::function<std::vector<Session>(const std::string&)>& pastOf) {
  const auto num = [](const nlohmann::ordered_json& r, const char* k) { return r.contains(k) && r[k].is_number() ? r[k].get<double>() : 0.0; };
  if (state.contains("held"))
    for (auto& r : state["held"])
      if (num(r, "left") > 0 && num(r, "qty") > 0)
        if (const double p = of(pastOf(r["ticker"]), int(num(r, "left")), open, num(r, "price"), num(r, "take"), num(r, "stop"), num(r, "even")); std::isfinite(p)) r["p"] = p;
}

}  // namespace bridge::chance
