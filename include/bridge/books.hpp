// The share books' loss budget (fund/books.conforma, in the same library as the world fund's rules): which markets' share
// buying is paused now, and why. What each market's shares made is IBKR's own realised result after fees, from the history's
// reports (history.jsonl); the account's value and the currencies' rates are those of its last read (risk-state.json).
// The library starts at its first call: only in a step's own process (bridge/isolate.hpp), never in the bridge's.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "bridge/calendar.hpp"
#include "bridge/csv.hpp"
#include "bridge/dip.hpp"
#include "bridge/fund.hpp"
#include "bridge/risk.hpp"

namespace bridge::books {

inline const std::string kFrom = "2026-12-31";  // the budget's first day: what was lost before it is not counted

// The first day that counts: `days` back, or the budget's first, or the day the account was last looked at by a person.
inline std::string since(const std::string& today, long long days, const std::string& resumed) {
  const std::chrono::sys_days d{parseDay(today)};
  return std::max({std::format("{:%F}", d - std::chrono::days(days)), kFrom, resumed});
}

// What a market's report of a day says its sold shares made, by currency. A sale without IBKR's result, in its fill or in
// the day's trades, is not counted: the account's own limits (risk.hpp), on its whole value, still hold.
inline std::map<std::string, double> madeIn(const ojson& report) {
  std::map<std::string, double> r;
  const auto rows = [&](const char* k) { return report.contains(k) && report[k].is_array() ? report[k] : ojson::array(); };
  std::set<std::string> missing;  // sold, IBKR's result not in the fill: from the day's trades, with their currency
  for (const auto& f : rows("fills")) {
    if (f.value("side", std::string()) != "SLD") continue;
    if (has(f, "pnl") && has(f, "currency")) r[str(f, "currency")] += num(f, "pnl");
    else missing.insert(str(f, "ticker"));
  }
  for (const auto& t : rows("trades"))
    if (missing.count(str(t, "ticker")) && has(t, "soldBy") && has(t, "pnl") && has(t, "currency")) r[str(t, "currency")] += num(t, "pnl");
  return r;
}

// The markets whose share buying is paused, each with why. `dir`: the history folder.
inline std::map<std::string, std::string> paused(const std::filesystem::path& dir, const std::string& today, const std::vector<std::string>& markets) {
  const ojson account = risk::kept(dir);
  const double worth = account.is_object() && has(account, "last") ? num(account, "last") : NAN;
  const std::string from = since(today, fund::answered(books_days()), risk::limits(dir / "risk.json").resumed);
  std::map<std::pair<std::string, std::string>, ojson> reports;  // a day's last report of a market holds the whole day
  std::ifstream f(dir / "history.jsonl");
  for (std::string line; std::getline(f, line);) {
    const ojson r = ojson::parse(line, nullptr, false);
    if (!r.is_object() || r.value("kind", std::string()) != "result" || str(r, "date") < from) continue;
    if (const std::string m = str(r, "market"); m != dip::kMarket) reports[{str(r, "date"), m}] = r;
  }
  std::map<std::string, double> made;
  double together = 0;
  for (const auto& [k, r] : reports)
    for (const auto& [cur, x] : madeIn(r)) {
      const double rate = account.is_object() && account.contains("rates") && has(account["rates"], cur) ? num(account["rates"], cur) : NAN;
      const double v = x == 0 ? 0 : x * rate;
      made[k.second] += v, together += v;
    }
  std::map<std::string, std::string> r;
  if (reports.empty()) return r;  // nothing sold since: nothing lost
  for (const auto& m : markets) {
    if (m == dip::kMarket) continue;
    const auto n = fund::answered(books_paused(made[m], together, worth));
    if (n > 0) r[m] = std::string(static_cast<const char*>(conforma_result()), std::size_t(n));
  }
  return r;
}

}  // namespace bridge::books
