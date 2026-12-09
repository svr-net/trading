// ofm_scan: the daily scan's orchestration.
//
//   ofm_scan run   --market UK [--config config/markets.json] [--publish-orders] [--fx data/futures.csv] [--engine ofm_strategy]
//                  -- <the engine's arguments: --csv data/stocks.csv --costs UK ...>
//       The market's model (config/markets.json's parameters) on the engine: no strategy, no filter. With a budget: the
//       model run once for each book size k (T/k each, in waves the memory holds), each day the k whose year before was
//       best (walk-forward), the market's share of the account's limit (the split that maximises the account's
//       risk-adjusted return over the markets' records after costs and their outlook), a book no larger than the money
//       allows, the final orders at the amount the bridge places, and the trades replayed on their real 5-minute bars
//       (the intraday rule; a market whose trades lose there after costs places nothing). Writes
//       report/ofm.json, report/ofm.txt, report/budget.json, report/strategies.json and, with --publish-orders, the
//       bridge's orders to data/eoddata/orders/<MARKET>.json.
//   ofm_scan track report/ofm.json web/data/track.json         the scan's last day added to the live record (once a date)
//   ofm_scan mail  report/ofm.json web/data/track.json [--print] the daily report by SMTP (SMTP_SERVER, SMTP_PORT,
//                  SMTP_USERNAME, SMTP_PASSWORD, MAIL_TO, MAIL_FROM); without SMTP_SERVER printed, nothing sent
//   ofm_scan index report/strategies.json web/data/strategies.json   the market's entry in the page's index
//   ofm_scan desk  STORE   the desk's history, ready to show: STORE/desk/history.json from the bridge's records published
//                  with the page (STORE/bridge/state.json's history.jsonl, then STORE/bridge/cloud/history.jsonl)
//   ofm_scan test  the money split's checks
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>
#include <map>
#include <thread>
#include <tuple>
#include <random>
#include <regex>
#include <optional>
#include <set>

#include "eod/common.hpp"
#include "eod/http.hpp"
#include "scan/dip.hpp"
#include "scan/intraday.hpp"

extern char** environ;

using namespace eod;
using ojson = nlohmann::ordered_json;

namespace {

const double MIN_ORDER = 500.0;  // the strategy engine's smallest order, in the market's currency
const std::size_t SPLIT_WINDOW = 250;  // the split's memory: a year of after-cost daily results (20 sessions until 1 Dec 2026:
                                       // a Sharpe from 20 days is noise, and a weak month shut out the one market with an edge)
const double HALF_LIFE = 60;           // a day this many sessions old counts half as much as the last
// The paper account's own days in a market's record (the split's): blended in at n / (n + LIVE_CREDIBILITY) for n days
// of them (half after 20 days, most after a few months); the reports from LIVE_FROM on (before it they left the
// multi-day book's trades out, every day empty).
const double LIVE_CREDIBILITY = 20;
const std::string LIVE_FROM = "2026-12-08";
const std::map<std::string, std::string> CURRENCY{{"UK", "GBP"}, {"EU", "EUR"}, {"US", "USD"}, {"APAC", "AUD"}, {"INDEX", "EUR"}, {"FOREX", "USD"}};

[[noreturn]] void die(const std::string& why, int code = 1) {
  std::cout.flush();
  std::cerr << "strategies: " << why << "\n";
  std::exit(code);
}

std::string g(double x) {  // Python's {:g}
  char b[64];
  std::snprintf(b, sizeof b, "%g", x);
  return b;
}
std::string thousands(double x, int decimals = 0) {  // Python's {:,.Nf}
  char b[64];
  std::snprintf(b, sizeof b, "%.*f", decimals, std::fabs(x));
  std::string s = b, intPart = s.substr(0, s.find('.')), frac = s.find('.') == std::string::npos ? "" : s.substr(s.find('.'));
  std::string out;
  for (std::size_t k = 0; k < intPart.size(); ++k) {
    if (k && (intPart.size() - k) % 3 == 0) out += ',';
    out += intPart[k];
  }
  return (x < 0 ? "-" : "") + out + frac;
}
std::string f(const char* fmt, double x) {
  char b[64];
  std::snprintf(b, sizeof b, fmt, x);
  return b;
}

// ------------------------------------------------------------------ the money split (pure functions)

std::vector<double> ewWeights(std::size_t n, double halfLife) {
  std::vector<double> w(n, 1.0);
  if (halfLife > 0)
    for (std::size_t i = 0; i < n; ++i) w[i] = std::pow(0.5, double(n - 1 - i) / halfLife);
  return w;
}

// The mean shrunk by its t statistic (a mean of no significance to 0); with a half-life, exponentially weighted.
double shrunk(const std::vector<double>& x, double halfLife = 0) {
  const std::size_t n = x.size();
  if (n < 2) return 0.0;
  const auto w = ewWeights(n, halfLife);
  double sw = 0, sw2 = 0, m = 0;
  for (std::size_t i = 0; i < n; ++i) sw += w[i], sw2 += w[i] * w[i], m += w[i] * x[i];
  m /= sw;
  double v = 0;
  for (std::size_t i = 0; i < n; ++i) v += w[i] * (x[i] - m) * (x[i] - m);
  v /= sw;
  const double neff = sw * sw / sw2, t = v > 0 ? m / std::sqrt(v) * std::sqrt(neff) : 0.0;
  return t != 0 ? m * std::max(0.0, 1 - 1 / (t * t)) : 0.0;
}

std::vector<double> solve(std::vector<std::vector<double>> m, std::vector<double> b) {  // Gauss-Jordan with pivoting
  const std::size_t n = b.size();
  for (std::size_t r = 0; r < n; ++r) m[r].push_back(b[r]);
  for (std::size_t c = 0; c < n; ++c) {
    std::size_t p = c;
    for (std::size_t r = c; r < n; ++r)
      if (std::fabs(m[r][c]) > std::fabs(m[p][c])) p = r;
    std::swap(m[c], m[p]);
    if (std::fabs(m[c][c]) < 1e-18) return std::vector<double>(n, 0.0);
    for (std::size_t r = 0; r < n; ++r) {
      if (r == c) continue;
      const double fct = m[r][c] / m[c][c];
      for (std::size_t j = 0; j <= n; ++j) m[r][j] -= fct * m[c][j];
    }
  }
  std::vector<double> x(n);
  for (std::size_t i = 0; i < n; ++i) x[i] = m[i][n] / m[i][i];
  return x;
}

using Record = std::map<std::string, double>;  // date -> the day's result

// The account's limit split over the markets to maximise its risk-adjusted return: each market's record gives its
// shrunk mean (half of it the outlook, where given) and the covariance, shrunk halfway to its diagonal; the
// mean-variance weights, none negative, adding up to the whole, none over the cap; on paper each at least the floor
// (floors: a market's own floor, where given, in place of floor_).
std::map<std::string, double> allocate(const std::map<std::string, Record>& records, double cap = 0.5, double floor_ = 0.0, const std::map<std::string, double>* forward = nullptr,
                                       double blend = 0.5, double halfLife = HALF_LIFE, std::size_t window = SPLIT_WINDOW,
                                       const std::map<std::string, double>* floors = nullptr) {
  const auto floorOf = [&](const std::string& m) { return floors && floors->count(m) ? floors->at(m) : floor_; };
  std::vector<std::string> names;
  for (const auto& [m, r] : records) names.push_back(m);
  if (names.empty()) return {};
  std::set<std::string> all;
  for (const auto& [m, r] : records)
    for (const auto& [d, v] : r) all.insert(d);
  std::vector<std::string> dates(all.begin(), all.end());
  if (dates.size() > window) dates.erase(dates.begin(), dates.end() - long(window));
  std::map<std::string, std::vector<double>> x;
  for (const auto& m : names) {
    for (const auto& d : dates) {
      const auto it = records.at(m).find(d);
      x[m].push_back(it == records.at(m).end() ? 0.0 : it->second);
    }
  }
  const std::size_t n = dates.size();
  std::map<std::string, double> mu, mean, w;
  for (const auto& m : names) {
    mu[m] = shrunk(x[m], halfLife);
    if (forward && forward->count(m)) mu[m] = (1 - blend) * mu[m] + blend * forward->at(m);
  }
  const auto ew = ewWeights(n, halfLife);
  double sw = 0;
  for (double e : ew) sw += e;
  if (sw == 0) sw = 1;
  for (const auto& m : names) {
    double s = 0;
    for (std::size_t i = 0; i < n; ++i) s += ew[i] * x[m][i];
    mean[m] = n ? s / sw : 0.0;
  }
  const auto cov = [&](const std::string& a, const std::string& b) {
    if (n < 2) return 0.0;
    double s = 0;
    for (std::size_t i = 0; i < n; ++i) s += ew[i] * (x[a][i] - mean[a]) * (x[b][i] - mean[b]);
    return s / sw;
  };
  std::vector<std::string> active;
  for (const auto& m : names) {
    w[m] = 0.0;
    if (mu[m] > 0 && cov(m, m) > 0) active.push_back(m);
  }
  while (!active.empty()) {  // the positive solution: a market given a negative weight dropped, solved again
    std::vector<std::vector<double>> a(active.size(), std::vector<double>(active.size()));
    std::vector<double> b;
    for (std::size_t p = 0; p < active.size(); ++p) {
      for (std::size_t q = 0; q < active.size(); ++q) a[p][q] = cov(active[p], active[q]) * (p == q ? 1.0 : 0.5);
      b.push_back(mu[active[p]]);
    }
    const auto sol = solve(a, b);
    std::vector<std::string> keep;
    for (std::size_t k = 0; k < active.size(); ++k)
      if (sol[k] > 0) keep.push_back(active[k]);
    if (keep.size() == active.size()) {
      for (std::size_t k = 0; k < active.size(); ++k) w[active[k]] = sol[k];
      break;
    }
    active = keep;
  }
  double total = 0;
  for (const auto& [m, v] : w) total += v;
  if (total > 0)
    for (auto& [m, v] : w) v /= total;
  for (std::size_t it = 0; it < names.size(); ++it) {  // none over the cap: the excess to the others in proportion
    std::map<std::string, double> over, rest;
    for (const auto& [m, v] : w) {
      if (v > cap + 1e-12) over[m] = v - cap;
      else if (v < cap - 1e-12 && v > 0) rest[m] = v;
    }
    if (over.empty()) break;
    double spare = 0;
    for (const auto& [m, v] : over) w[m] = cap, spare += v;
    if (rest.empty()) break;
    double t = 0;
    for (const auto& [m, v] : rest) t += v;
    for (const auto& [m, v] : rest) w[m] = v + spare * v / t;
  }
  bool anyFloor = floor_ > 0;
  if (floors)
    for (const auto& [m, f] : *floors) anyFloor = anyFloor || f > 0;
  if (anyFloor) {  // the floors from the limit left unused first, then from the others
    double lift = 0, sumW = 0, big = 0;
    for (const auto& [m, v] : w) lift += std::max(0.0, floorOf(m) - v), sumW += v, big += v > floorOf(m) ? v : 0.0;
    const double need = std::max(0.0, lift - std::max(0.0, 1.0 - sumW));
    for (auto& [m, v] : w) v = floorOf(m) - v > 0 ? floorOf(m) : v - need * (big > 0 ? v / big : 0);
  }
  return w;
}

// ------------------------------------------------------------------ the scan's files

std::map<std::string, double> fxRates(const std::string& path) {  // each currency's units for one EUR
  std::map<std::string, std::pair<std::string, double>> last;
  std::string text;
  if (tryRead(path, text)) {
    std::istringstream in(text);
    std::string line;
    std::getline(in, line);
    while (std::getline(in, line)) {
      const auto c = split(line, ',');
      if (c.size() >= 6 && c[1].rfind("FOREX:", 0) == 0 && std::atof(c[5].c_str()) > 0 && c[0] >= last[c[1]].first) last[c[1]] = {c[0], std::atof(c[5].c_str())};
    }
  }
  std::map<std::string, double> r{{"EUR", 1.0}};
  if (last.count("FOREX:EURGBP") && last["FOREX:EURGBP"].second > 0) {
    r["GBP"] = last["FOREX:EURGBP"].second;
    if (last.count("FOREX:GBPUSD") && last["FOREX:GBPUSD"].second > 0) r["USD"] = r["GBP"] * last["FOREX:GBPUSD"].second;
  }
  if (last.count("FOREX:EURAUD") && last["FOREX:EURAUD"].second > 0) r["AUD"] = last["FOREX:EURAUD"].second;
  return r;
}

// The intraday rule (include/scan/intraday.hpp): the budget run's trades (X_TRADELOG) replayed on their day's 5-minute
// bars from the store (OFM_INTRADAY, data/intraday: the market's exchanges of svr-net/eod-intraday, <EXCHANGE>/<SYMBOL>/<yyyy-mm>.json), the rule learnt
// walk-forward; its record out of sample beside the fixed bracket's. The bridge's 5-minute checks apply it.
// A market without 5-minute bars (INDEX) learns no rule of its own: it takes the rule another market learnt on the most
// real trades (the published books), so no position is left on an unchanged bracket; with none learnt anywhere, the
// unchanged bracket remains
ojson borrowedRule(const std::string& market, std::vector<std::string>& lines) {
  ojson best;
  std::string from;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator("data/eoddata/orders", ec)) {
    const std::string m = e.path().stem().string();
    if (m == market || e.path().extension() != ".json") continue;
    const auto j = ojson::parse(readFile(e.path().string()), nullptr, false);
    if (j.is_discarded() || !j.contains("intraday") || !j["intraday"].is_object() || j["intraday"].value("trades", 0) <= 0) continue;
    if (best.is_null() || j["intraday"].value("trades", 0) > best.value("trades", 0)) best = j["intraday"], from = m;
  }
  if (best.is_null()) return ojson(intraday::Rule{}.json());
  best["borrowed"] = from;
  lines.push_back("intraday " + market + ": no 5-minute bars of its own, the rule learnt in " + from + " on " +
                  std::to_string(best.value("trades", 0)) + " trades: " + best.value("name", std::string()));
  return best;
}

ojson intradayRule(const std::string& market, const std::string& tradeLog, const std::string& csvPath, std::vector<std::string>& lines, bool recovery = false) {
  std::map<std::string, std::vector<std::string>> days;
  std::map<std::pair<std::string, std::string>, double> closeOf;
  {
    std::ifstream in(csvPath);
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      const auto p = split(l, ',');
      if (p.size() < 6) continue;
      days[p[1]].push_back(p[0]);
      closeOf[{p[1], p[0]}] = std::atof(p[5].c_str());
    }
  }
  for (auto& [k, v] : days) std::sort(v.begin(), v.end());
  const char* ir = std::getenv("OFM_INTRADAY");
  const fs::path root = ir && *ir ? ir : "data/intraday";  // the 5-minute store's market exchanges (svr-net/eod-intraday)
  const std::vector<std::string> plain = market == "UK" ? std::vector<std::string>{"LSE"} : market == "US" ? std::vector<std::string>{"NYSE", "NASDAQ"} : std::vector<std::string>{};
  const auto num = [](const std::string& x) { return x.empty() || x == "null" || x == "nan" ? 0.0 : std::atof(x.c_str()); };
  std::vector<intraday::Trade> all;
  std::ifstream in(tradeLog);
  std::string l;
  if (!std::getline(in, l)) return nullptr;
  std::map<std::string, std::size_t> col;
  {
    const auto h = split(l, ',');
    for (std::size_t i = 0; i < h.size(); ++i) col[h[i]] = i;
  }
  for (const char* k : {"date", "ticker", "filled", "entry", "limit", "take", "stop", "sigma", "cost", "dayentry"})
    if (!col.count(k)) return nullptr;
  while (std::getline(in, l)) {
    const auto p = split(l, ',');
    if (p.size() < col.size() || p[col["filled"]] != "1") continue;
    intraday::Trade t;
    t.date = p[col["date"]], t.ticker = p[col["ticker"]];
    const auto& ds = days[t.ticker];
    // the log's date is the day the trade was made (the engine writes the session after its decision)
    if (!std::binary_search(ds.begin(), ds.end(), t.date)) continue;
    t.day = t.date;
    t.entry = num(p[col["entry"]]), t.limit = num(p[col["limit"]]), t.take = num(p[col["take"]]), t.stop = num(p[col["stop"]]);
    t.sigma = num(p[col["sigma"]]), t.cost = num(p[col["cost"]]), t.dayEntry = p[col["dayentry"]] == "1", t.close = closeOf[{t.ticker, t.day}];
    if (col.count("close")) t.prev = num(p[col["close"]]);  // the decision's close (the 30-minute check's gap)
    if (!(t.entry > 0 && t.sigma > 0 && t.close > 0)) continue;
    const auto c = t.ticker.find(':');
    const std::string sym = c == std::string::npos ? t.ticker : t.ticker.substr(c + 1);
    const std::vector<std::string> exs = c == std::string::npos ? plain : std::vector<std::string>{t.ticker.substr(0, c)};
    for (const auto& ex : exs) {
      if ((t.bars = intraday::barsOf(root / ex / sym, t.day)).empty()) continue;
      // hold: held over the night under its bracket, its next sessions' bars after its own (to its last session's
      // close; a session without 5-minute bars: the trade not replayed)
      const std::size_t hold = col.count("hold") ? std::size_t(std::max(1.0, num(p[col["hold"]]))) : 1;
      auto at = std::lower_bound(ds.begin(), ds.end(), t.day);
      bool whole = true;
      for (std::size_t h = 1; h < hold && whole; ++h) {
        if (at == ds.end() || ++at == ds.end()) { whole = false; break; }
        const auto more = intraday::barsOf(root / ex / sym, *at);
        if (more.empty()) { whole = false; break; }
        if (h == 1) t.later = t.bars.size();
        t.opens.push_back(t.bars.size());
        t.bars.insert(t.bars.end(), more.begin(), more.end());
        t.close = closeOf[{t.ticker, *at}];
      }
      if (!whole) t.bars.clear();
      break;
    }
    if (!t.bars.empty() && t.close > 0) all.push_back(std::move(t));
  }
  const auto L = intraday::learn(all, 0.1, 250, 30, 2.0, recovery);
  const auto f = intraday::scoreOf(L.fixed), c = intraday::scoreOf(L.chosen);
  std::vector<double> d;
  for (std::size_t k = 0; k < L.fixed.size(); ++k) d.push_back(L.chosen[k] - L.fixed[k]);
  const auto ds = intraday::scoreOf(d);
  const double t = ds.sd > 0 ? ds.mean / (ds.sd / std::sqrt(double(ds.n))) : 0.0;
  char line[512];
  std::snprintf(line, sizeof line, "intraday: %zu trades on %zu days with 5-minute bars; out of sample after costs: the fixed bracket %+.3f%% a trade, the rule learnt before each day %+.3f%% (t %+.2f); next session: %s",
                L.trades, L.days, 100 * f.mean, 100 * c.mean, t, L.rule.name().c_str());
  lines.push_back(line);
  {  // the 30-minute check, on the fixed bracket, learnt before each day: out of sample against the fixed bracket
    const auto k = intraday::scoreOf(L.checked);
    std::vector<double> dk;
    for (std::size_t q = 0; q < L.fixed.size(); ++q) dk.push_back(L.checked[q] - L.fixed[q]);
    const auto dks = intraday::scoreOf(dk);
    const double tk = dks.sd > 0 ? dks.mean / (dks.sd / std::sqrt(double(dks.n))) : 0.0;
    std::snprintf(line, sizeof line, "intraday: the 30-minute check learnt before each day: %+.3f%% a trade (t %+.2f against the fixed bracket; %zu trades checked, %zu sold at the check)",
                  100 * k.mean, tk, L.checks, L.checkSold);
    lines.push_back(line);
  }
  ojson out = L.rule.json();
  out["name"] = L.rule.name(), out["trades"] = L.trades, out["days"] = L.days;
  out["outOfSample"] = {{"fixed", f.mean}, {"rule", c.mean}, {"t", t}};
  return out;
}

Record daysOf(const std::string& path) {  // a run's daily results (X_TRADELOG.days: date,ret)
  Record out;
  std::istringstream in(readFile(path));
  std::string line;
  std::getline(in, line);
  while (std::getline(in, line)) {
    const auto c = split(line, ',');
    if (c.size() >= 2) out[c[0]] = std::atof(c[1].c_str());
  }
  return out;
}

// The paper account's daily results in a market from the bridge's reports (its history's "result" records, JSON
// lines): a day's result the sum of its trades' returns over the book's slots (each trade a slot of the money), the
// latest report of a day kept; trades not sold yet (no return) count nothing.
Record liveDays(const std::string& history, const std::string& market, int slots) {
  Record out;
  std::istringstream in(history);
  for (std::string l; std::getline(in, l);) {
    ojson r;
    try {
      r = ojson::parse(l);
    } catch (...) {
      continue;
    }
    if (!r.is_object() || r.value("kind", std::string()) != "result" || r.value("market", std::string()) != market) continue;
    const std::string d = r.value("date", std::string());
    if (d < LIVE_FROM || !r.contains("trades") || !r["trades"].is_array()) continue;
    double sum = 0;
    for (const auto& t : r["trades"])
      if (t.contains("ret") && t["ret"].is_number()) sum += t["ret"].get<double>();
    out[d] = sum / double(std::max(1, slots));
  }
  return out;
}

// A market's record with its live days blended in (n / (n + LIVE_CREDIBILITY) of each live day the account's own).
Record blendLive(Record record, const Record& live) {
  const double w = double(live.size()) / (double(live.size()) + LIVE_CREDIBILITY);
  for (const auto& [d, v] : live) record[d] = record.count(d) ? (1 - w) * record[d] + w * v : v;
  return record;
}

// The split's shares a market cannot use (its share of the account under one order for each slot of its smallest
// book) given to the others in proportion; need: each market's least usable share.
std::map<std::string, double> moveIdle(std::map<std::string, double> alloc, const std::map<std::string, double>& need) {
  for (bool moved = true; moved;) {
    moved = false;
    double idle = 0, rest = 0;
    for (auto& [m, v] : alloc)
      if (v > 0 && need.count(m) && v < need.at(m)) idle += v, v = 0, moved = true;
    if (!moved) break;
    for (const auto& [m, v] : alloc) rest += v;
    if (rest <= 0) break;
    for (auto& [m, v] : alloc) v += idle * v / rest;
  }
  return alloc;
}

struct Choice {
  std::vector<std::string> days;
  std::vector<int> picks;
  std::vector<double> meta;
  int next = 0;
};

// Walk-forward: each day the k with the best shrunk mean over the window before it (the most trades before `least` days).
Choice choose(const std::map<int, Record>& series, std::size_t window = 250, std::size_t least = 60) {
  Choice c;
  std::vector<int> ks;
  for (const auto& [k, r] : series) ks.push_back(k);
  std::set<std::string> common;
  bool first = true;
  for (const auto& [k, r] : series) {
    std::set<std::string> ds;
    for (const auto& [d, v] : r) ds.insert(d);
    if (first) common = ds, first = false;
    else {
      std::set<std::string> both;
      std::set_intersection(common.begin(), common.end(), ds.begin(), ds.end(), std::inserter(both, both.begin()));
      common = both;
    }
  }
  c.days.assign(common.begin(), common.end());
  const auto best = [&](std::size_t upto) {
    const std::size_t lo = upto > window ? upto - window : 0;
    if (upto - lo < least) return ks.back();
    int bk = ks.back();
    double bv = -1e300;
    for (auto it = ks.rbegin(); it != ks.rend(); ++it) {  // ties to the most trades (Python's max over reversed ks)
      std::vector<double> x;
      for (std::size_t i = lo; i < upto; ++i) x.push_back(series.at(*it).at(c.days[i]));
      const double v = shrunk(x);
      if (v > bv) bv = v, bk = *it;
    }
    return bk;
  };
  for (std::size_t i = 0; i < c.days.size(); ++i) {
    const int k = best(i);
    c.picks.push_back(k), c.meta.push_back(series.at(k).at(c.days[i]));
  }
  c.next = best(c.days.size());
  return c;
}

std::pair<double, double> stats(const std::vector<double>& x) {
  const std::size_t n = x.size();
  if (n < 2) return {0.0, 0.0};
  double m = 0;
  for (double y : x) m += y;
  m /= double(n);
  double v = 0;
  for (double y : x) v += (y - m) * (y - m);
  v /= double(n);
  return {252 * m, v > 0 ? m / std::sqrt(v) * std::sqrt(252.0) : 0.0};
}

ojson readOJson(const std::string& p) { return ojson::parse(readFile(p)); }
bool tryOJson(const std::string& p, ojson& out) {
  std::string t;
  if (!tryRead(p, t)) return false;
  try {
    out = ojson::parse(t);
    return true;
  } catch (...) {
    return false;
  }
}

std::map<std::string, ojson> publishedBudgets(const ojson& config) {
  std::map<std::string, ojson> out;
  for (auto it = config["markets"].begin(); it != config["markets"].end(); ++it) {
    ojson b;
    if (tryOJson("web/data/budget-" + lower(it.key()) + ".json", b)) out[it.key()] = b;
  }
  return out;
}
bool fresh(const ojson& b, int days = 10) {
  const std::string d = b.value("date", std::string());
  return d.size() >= 10 && isDay(d.substr(0, 10)) && daysBetween(d.substr(0, 10), today()) <= days;
}

// The market's outlook: its final orders' expected daily return before costs (times their chance to fill, per day held,
// over the book's slots), discounted by what the backtest delivered of its expectation lately (0 to 1).
std::tuple<double, double, double> forwardOf(const std::string& ordersPath, const std::string& tradelogPath, const std::string& since) {
  ojson book;
  if (!tryOJson(ordersPath, book)) return {0.0, 0.0, 0.0};
  const auto& orders = book.contains("orders") ? book["orders"] : ojson::array();
  const double slots = std::max(1.0, double(book.value("slots", 0) ? book.value("slots", 0) : (orders.empty() ? 1 : int(orders.size()))));
  double exp = 0;
  for (const auto& o : orders) {
    const auto gv = [&](const char* k) { return o.contains(k) && o[k].is_number() ? o[k].get<double>() : 0.0; };
    exp += (gv("expected") + gv("fill") * gv("cost")) / std::max(1.0, gv("holdDays") > 0 ? gv("holdDays") : 1.0);
  }
  exp /= slots;
  std::vector<std::tuple<std::string, double, double>> rows;
  std::string text;
  if (tryRead(tradelogPath, text)) {
    std::istringstream in(text);
    std::string line;
    std::getline(in, line);
    const auto head = split(line, ',');
    const auto col = [&](const char* k) { return long(std::find(head.begin(), head.end(), k) - head.begin()); };
    const long cd = col("date"), ce = col("expected"), cf = col("filled"), cr = col("ret");
    while (std::getline(in, line)) {
      const auto c = split(line, ',');
      if (long(c.size()) > std::max({cd, ce, cf, cr}) && c[size_t(cd)] >= since && std::atof(c[size_t(cf)].c_str()) > 0)
        rows.emplace_back(c[size_t(cd)], std::atof(c[size_t(cr)].c_str()), std::atof(c[size_t(ce)].c_str()));
    }
  }
  std::set<std::string> ds;
  for (const auto& r : rows) ds.insert(std::get<0>(r));
  std::map<std::string, double> age;
  std::size_t k = 0;
  for (const auto& d : ds) age[d] = double(ds.size() - 1 - k++);
  double got = 0, want = 0;
  for (const auto& [d, r, e] : rows) got += std::pow(0.5, age[d] / HALF_LIFE) * r, want += std::pow(0.5, age[d] / HALF_LIFE) * e;
  const double delivered = want > 0 ? std::min(1.0, std::max(0.0, got / want)) : 0.0;
  return {exp * delivered, exp, delivered};
}

std::map<std::string, std::vector<double>> ordersOf(const std::string& path) {  // each day's orders' results (unfilled 0)
  std::map<std::string, std::vector<double>> out;
  std::string text;
  if (!tryRead(path, text)) return out;
  std::istringstream in(text);
  std::string line;
  std::getline(in, line);
  const auto head = split(line, ',');
  const auto col = [&](const char* k) { return std::size_t(std::find(head.begin(), head.end(), k) - head.begin()); };
  const std::size_t cd = col("date"), cr = col("ret"), cf = col("filled");
  while (std::getline(in, line)) {
    const auto c = split(line, ',');
    if (c.size() > std::max({cd, cr, cf})) out[c[cd]].push_back(std::atof(c[cf].c_str()) > 0 ? std::atof(c[cr].c_str()) : 0.0);
  }
  return out;
}

std::tuple<double, double, double, double> expectedOf(const std::vector<std::string>& days, const std::vector<int>& picks, std::map<int, std::map<std::string, std::vector<double>>>& orders) {
  std::vector<double> per;
  double n = 0, filled = 0;
  for (std::size_t i = 0; i < days.size(); ++i) {
    const auto& o = orders[picks[i]][days[i]];
    double s = 0;
    for (double x : o) s += x, filled += x != 0;
    per.push_back(o.empty() ? 0.0 : s / double(o.size()));
    n += double(o.size());
  }
  if (per.empty()) return {0, 0, 0, 0};
  double daily = 0;
  for (double x : per) daily += x;
  daily /= double(per.size());
  return {daily, std::pow(1 + daily, 252) - 1, n / double(per.size()), n > 0 ? filled / n : 0.0};
}

// ------------------------------------------------------------------ running the engine

struct Proc {
  pid_t pid = -1;
};

// The command with the environment (this one's, less X_*, plus `env`), its output to `log`.
Proc spawn(const std::vector<std::string>& cmd, const std::map<std::string, std::string>& env, const std::string& log) {
  std::vector<std::string> envs;
  for (char** e = environ; *e; ++e)
    if (std::string(*e).rfind("X_", 0) != 0) envs.push_back(*e);
  for (const auto& [k, v] : env) envs.push_back(k + "=" + v);
  std::vector<char*> argv, envp;
  for (const auto& c : cmd) argv.push_back(const_cast<char*>(c.c_str()));
  argv.push_back(nullptr);
  for (auto& e : envs) envp.push_back(const_cast<char*>(e.c_str()));
  envp.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
  Proc p;
  if (posix_spawnp(&p.pid, argv[0], &fa, nullptr, argv.data(), envp.data()) != 0) p.pid = -1;
  posix_spawn_file_actions_destroy(&fa);
  return p;
}
int waitFor(Proc p) {
  if (p.pid < 0) return 127;
  int st = 0;
  waitpid(p.pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

// The engine's arguments with --capital at amount, and --venues' amounts scaled to it.
std::vector<std::string> withCapital(std::vector<std::string> a, double amount, const std::string& tag) {
  double base = 0;
  const auto it = std::find(a.begin(), a.end(), "--capital");
  if (it != a.end() && it + 1 != a.end()) base = std::atof((it + 1)->c_str()), *(it + 1) = g(amount);
  else a.push_back("--capital"), a.push_back(g(amount));
  const auto v = std::find(a.begin(), a.end(), "--venues");
  if (v != a.end() && v + 1 != a.end() && base > 0) {
    const std::string out = "data/budget/venues-" + tag + ".txt";
    std::istringstream in(readFile(*(v + 1)));
    std::string s, line;
    while (std::getline(in, line)) {
      std::istringstream w(line);
      std::vector<std::string> p;
      for (std::string x; w >> x;) p.push_back(x);
      if (line.rfind('#', 0) == 0 || p.size() < 4) {
        s += line + "\n";
        continue;
      }
      p[1] = g(std::atof(p[1].c_str()) * amount / base);
      for (std::size_t k = 0; k < p.size(); ++k) s += (k ? " " : "") + p[k];
      s += "\n";
    }
    writeFile(out, s);
    *(v + 1) = out;
  }
  return a;
}

int cmdRun(const std::vector<std::string>& args) {
  std::vector<std::string> mine, model;
  bool after = false;
  for (const auto& x : args) {
    if (!after && x == "--") {
      after = true;
      continue;
    }
    (after ? model : mine).push_back(x);
  }
  const std::string market = opt(mine, "market"), configPath = opt(mine, "config", "config/markets.json"), fxPath = opt(mine, "fx", "data/futures.csv"),
                    engineBin = opt(mine, "engine", "ofm_strategy");
  const bool publish = flag(mine, "publish-orders");
  if (market.empty()) die("--market");
  const ojson config = readOJson(configPath);
  if (!config["markets"].contains(market)) die(market + ": not in " + configPath);
  const ojson& mk = config["markets"][market];
  ojson s = mk["live"];
  const std::regex NAME("^[a-z0-9][a-z0-9-]{0,40}$");
  if (!std::regex_match(s.value("name", std::string()), NAME)) die(market + ": a bad name");
  for (const auto& x : s.value("args", ojson::array()))
    if (!x.is_string() || !std::regex_match(x.get<std::string>(), std::regex("^[A-Za-z0-9_.,:/=-]{1,64}$"))) die(market + ": bad args");
  if (mk.contains("shadows") && !mk["shadows"].empty()) std::cout << "strategies: " << market << ": shadows are not run (live only)\n";
  // The engine's command: its one model (no strategy, no filter), back end and parameters.
  std::vector<std::string> engine{engineBin};
  if (s.contains("backend")) engine.push_back("--backend"), engine.push_back(s["backend"].get<std::string>());
  std::string params;
  if (s.contains("params"))
    for (auto it = s["params"].begin(); it != s["params"].end(); ++it) {
      if (!it.value().is_number() || !std::regex_match(it.key(), std::regex("^[a-z][a-z0-9_]{0,30}$"))) die(market + ": bad params");
      engine.push_back("--param"), engine.push_back(it.key() + "=" + g(it.value().get<double>()));
      params += (params.empty() ? "" : " ") + it.key() + "=" + g(it.value().get<double>());
    }
  const std::string describe = std::string("the model") + (params.empty() ? "" : " (" + params + ")") + (s.contains("backend") ? " on " + s["backend"].get<std::string>() : "");
  std::map<std::string, std::string> senv;
  if (s.contains("env"))
    for (auto it = s["env"].begin(); it != s["env"].end(); ++it) {
      if (!std::regex_match(it.key(), std::regex("^X_[A-Z0-9_]+$"))) die(market + ": only X_* switches may be set");
      senv[it.key()] = it.value().is_string() ? it.value().get<std::string>() : it.value().dump();
    }
  std::vector<std::string> argsM = model;
  for (const auto& x : s.value("args", ojson::array())) argsM.push_back(x.get<std::string>());
  fs::create_directories("report");
  ojson index{{"market", market}, {"strategies", ojson::array()}};
  const auto entry = [&](const ojson& extra) {
    ojson e{{"name", s["name"]}, {"role", "live"}, {"env", s.value("env", ojson::object())}, {"strategy", "model"}, {"params", s.value("params", ojson::object())},
            {"report", "ofm.json"}};
    for (auto it = extra.begin(); it != extra.end(); ++it) e[it.key()] = it.value();
    return e;
  };
  if (!mk.contains("budget")) die(market + ": no budget in the config");
  // ------------------------------------------------------------------ the budget
  const ojson& b = mk["budget"];
  double total = b.value("total", 0.0);
  std::vector<int> slots;
  for (const auto& k : b.value("slots", ojson::array({2, 3, 5, 10})))
    if (k.get<int>() > 0) slots.push_back(k.get<int>());
  std::sort(slots.begin(), slots.end());
  slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
  if (total <= 0 || slots.empty()) die(market + ": a bad budget");
  fs::create_directories("data/budget");
  const ojson acc = config.value("account", ojson::object());
  const double daily = std::max(0.0, acc.value("daily_max", 0.0) - acc.value("reserve", 0.0));
  const std::string cur = acc.value("currency", std::string("EUR"));
  const bool paper = acc.value("paper", false);
  const auto rates = fxRates(fxPath);
  const std::string mcur = CURRENCY.at(market);
  if (daily > 0) {  // the runs at the whole limit (the record then shares it out)
    if (cur != "EUR" || !rates.count(mcur)) die(market + ": no rate for " + mcur + " (or the limit's currency " + cur + " is not EUR)");
    total = daily * rates.at(mcur);
  }
  const std::vector<std::string> finalArgs = argsM;
  // The runs the memory allows at once (a large market's run holds about 1 GB per million share-days).
  std::size_t rows = 0;
  const auto c = std::find(model.begin(), model.end(), "--csv");
  if (c != model.end() && c + 1 != model.end()) {
    std::ifstream in(*(c + 1));
    std::string l;
    while (std::getline(in, l)) ++rows;
  }
  double avail = 0;
  {
    std::ifstream mi("/proc/meminfo");
    for (std::string l; std::getline(mi, l);)
      if (l.rfind("MemAvailable", 0) == 0) avail = std::atof(l.substr(l.find(':') + 1).c_str()) * 1024;
  }
  const double per = double(std::max<std::size_t>(1, rows)) * 1000;
  // The engines are actors of their own (each run a process: its data, its learning, its report), run at once as the
  // memory allows; the CPU's threads shared out among those running (each engine's share actors spread over its own).
  const std::size_t cores = std::max(1u, std::thread::hardware_concurrency());
  const auto widthOf = [&](std::size_t n) { return avail > 0 ? std::max<std::size_t>(1, std::min<std::size_t>(n, std::size_t(0.7 * avail / per))) : n; };
  const auto threadsOf = [&](std::size_t running) { return std::to_string(std::max<std::size_t>(1, cores / std::max<std::size_t>(1, running))); };
  const std::size_t width = widthOf(slots.size());
  std::cout << "strategies: " << market << ": " << slots.size() << " budget runs, " << width << " at a time (" << rows << " share-days, " << f("%.1f", avail / 1073741824.0) << " GB free, "
            << cores << " threads)\n";
  std::cout.flush();
  {
    std::vector<std::pair<int, Proc>> running;
    std::size_t next = 0;
    while (next < slots.size() || !running.empty()) {
      while (next < slots.size() && running.size() < width) {
        const int k = slots[next++];
        auto env = senv;
        env["X_NPICK"] = std::to_string(k), env["X_TRADELOG"] = "data/budget/trades-" + std::to_string(k) + ".csv";
        env["OFM_THREADS"] = threadsOf(std::min(width, slots.size()));
        std::vector<std::string> cmd = engine;
        const auto wa = withCapital(argsM, total / k, std::to_string(k));
        cmd.insert(cmd.end(), wa.begin(), wa.end());
        for (const char* x : {"--json", "--orders"}) cmd.push_back(x), cmd.push_back(std::string("data/budget/") + (x[2] == 'j' ? "report-" : "orders-") + std::to_string(k) + ".json");
        running.emplace_back(k, spawn(cmd, env, "data/budget/report-" + std::to_string(k) + ".txt"));
      }
      const auto [k, p] = running.front();
      running.erase(running.begin());
      const int code = waitFor(p);
      if (code) {
        std::cout << readFile("data/budget/report-" + std::to_string(k) + ".txt");
        for (auto& r : running) kill(r.second.pid, SIGKILL), waitFor(r.second);
        die("the live strategy " + s["name"].get<std::string>() + " with " + std::to_string(k) + " trades failed (" + std::to_string(code) + ")");
      }
    }
  }
  std::map<int, Record> series;
  for (int k : slots) series[k] = daysOf("data/budget/trades-" + std::to_string(k) + ".csv.days");
  Choice ch = choose(series);
  const auto& days = ch.days;
  int nxt = ch.next;
  const double runTotal = total;
  Record record;  // the last year's daily results of the choice, before costs (the split's record)
  for (std::size_t i = days.size() > 250 ? days.size() - 250 : 0; i < days.size(); ++i) record[days[i]] = ch.meta[i];
  {  // the paper account's own days blended in (the bridge's reports, the store's bridge history)
    std::string hist;
    ojson st;
    if (tryOJson("data/eoddata/bridge/state.json", st) && st.contains("files") && st["files"].contains("history.jsonl") && st["files"]["history.jsonl"].is_string())
      hist = st["files"]["history.jsonl"].get<std::string>();
    const Record live = liveDays(hist, market, nxt);
    if (!live.empty()) {
      record = blendLive(record, live);
      std::cout << "budget:   " << live.size() << " days of the paper account's own results blended into the split's record ("
                << f("%.0f", 100 * double(live.size()) / (double(live.size()) + LIVE_CREDIBILITY)) << "%)\n";
    }
  }
  const std::vector<double> lastMeta(ch.meta.end() - long(std::min<std::size_t>(SPLIT_WINDOW, ch.meta.size())), ch.meta.end());
  const double score = shrunk(lastMeta, HALF_LIFE);
  const auto [outlook, fexp, fdel] = forwardOf("data/budget/orders-" + std::to_string(nxt) + ".json", "data/budget/trades-" + std::to_string(nxt) + ".csv",
                                               days.size() >= SPLIT_WINDOW ? days[days.size() - SPLIT_WINDOW] : "");
  double share = 1.0, floor_ = 0.0;
  std::map<std::string, double> alloc;
  if (daily > 0) {  // this market's share of the account's limit
    const auto pub = publishedBudgets(config);
    std::map<std::string, Record> recs;
    std::map<std::string, double> held, fwd;
    for (const auto& [m, bb] : pub) {
      if (m == market || !fresh(bb)) continue;
      if (bb.contains("record") && bb["record"].is_object() && !bb["record"].empty()) {
        for (auto it = bb["record"].begin(); it != bb["record"].end(); ++it) recs[m][it.key()] = it.value().get<double>();
        if (bb.contains("forward") && bb["forward"].is_object()) fwd[m] = bb["forward"].value("outlook", 0.0);
      } else {
        held[m] = bb.value("share", 0.0);
      }
    }
    recs[market] = record, fwd[market] = outlook;
    double room = 1.0;
    for (const auto& [m, v] : held) room -= v;
    room = std::max(0.0, room);
    floor_ = paper ? acc.value("paper_floor", 0.05) : 0.0;
    std::map<std::string, double> floors;  // paper_floors: a market's own floor on paper ({"US": 0.3, "UK": 0.1})
    if (paper && acc.contains("paper_floors") && acc["paper_floors"].is_object())
      for (auto it = acc["paper_floors"].begin(); it != acc["paper_floors"].end(); ++it) floors[it.key()] = it.value().get<double>();
    for (const auto& [m, v] : allocate(recs, acc.value("market_cap", 0.5), floor_, &fwd, 0.5, HALF_LIFE, SPLIT_WINDOW, &floors)) alloc[m] = v * room;
    {  // a share too small for the market's smallest book (one order a slot) given to the others
      std::map<std::string, double> need;
      for (const auto& [m, v] : alloc) {
        if (!config["markets"].contains(m) || !CURRENCY.count(m) || !rates.count(CURRENCY.at(m))) continue;
        int least = 0;
        for (const auto& k : config["markets"][m].value("budget", ojson::object()).value("slots", ojson::array()))
          if (k.is_number() && k.get<int>() > 0 && (least == 0 || k.get<int>() < least)) least = k.get<int>();
        if (least > 0 && daily > 0) need[m] = MIN_ORDER * least / (daily * rates.at(CURRENCY.at(m)));
      }
      alloc = moveIdle(alloc, need);
    }
    share = alloc.count(market) ? alloc[market] : 0.0;
    if (!paper) {  // growing only into its part of what is free
      std::vector<std::string> withBudget;
      for (auto it = config["markets"].begin(); it != config["markets"].end(); ++it)
        if (it.value().contains("budget")) withBudget.push_back(it.key());
      double others = 0;
      std::size_t growers = 1;
      for (const auto& m : withBudget) {
        if (m == market) continue;
        double sh = 1.0 / double(withBudget.size());
        if (pub.count(m) && fresh(pub.at(m))) sh = pub.at(m).value("share", 0.0);
        others += sh;
        const bool grows = !(pub.count(m) && fresh(pub.at(m)) && pub.at(m).contains("score")) || pub.at(m)["score"].get<double>() > 0;
        growers += grows;
      }
      double own = 1.0 / double(std::max<std::size_t>(1, withBudget.size()));
      if (pub.count(market) && pub.at(market).value("share", 0.0) > 0) own = pub.at(market)["share"].get<double>();
      const double freeRoom = std::max(0.0, 1.0 - own - others);
      share = std::min({share, own + freeRoom / double(growers), std::max(0.0, 1.0 - others)});
    }
    total = daily * share * rates.at(mcur);
  }
  std::vector<std::string> lines;
  {
    std::string each;
    for (std::size_t i = 0; i < slots.size(); ++i) each += (i ? ", " : "") + std::to_string(slots[i]) + ": " + thousands(runTotal / slots[i]);
    lines.push_back("budget: " + market + " " + thousands(runTotal) + " a day run over k trades (each " + each + "); each day the k whose year before was best (walk-forward)");
  }
  ojson annual = ojson::object(), chosen = ojson::object();
  for (int k : slots) {
    std::vector<double> x;
    for (const auto& d : days) x.push_back(series[k][d]);
    const auto [an, sh] = stats(x);
    const long cnt = std::count(ch.picks.begin(), ch.picks.end(), k);
    char line[256];
    std::snprintf(line, sizeof line, "budget:   %2d trades of %s: %+.1f%% a year, Sharpe %.2f; chosen on %ld of %zu days", k, thousands(runTotal / k).c_str(), 100 * an, sh, cnt, days.size());
    lines.push_back(line);
    annual[std::to_string(k)] = an, chosen[std::to_string(k)] = cnt;
  }
  const auto [aAll, shAll] = stats(ch.meta);
  {
    const std::size_t h = ch.meta.size() / 2;
    const auto [a1, s1] = stats(std::vector<double>(ch.meta.begin(), ch.meta.begin() + long(h)));
    const auto [a2, s2] = stats(std::vector<double>(ch.meta.begin() + long(h), ch.meta.end()));
    char line[256];
    std::snprintf(line, sizeof line, "budget:   chosen day by day: %+.1f%% a year, Sharpe %.2f | first half %+.1f%% %.2f | second half %+.1f%% %.2f", 100 * aAll, shAll, 100 * a1, s1, 100 * a2, s2);
    lines.push_back(line);
  }
  std::map<int, std::map<std::string, std::vector<double>>> orders;
  for (int k : slots) orders[k] = ordersOf("data/budget/trades-" + std::to_string(k) + ".csv");
  const auto [ed, ey, opd, fr] = expectedOf(days, ch.picks, orders);
  const std::size_t y0 = days.size() > 252 ? days.size() - 252 : 0;
  const auto [ed1, ey1, opd1, fr1] = expectedOf(std::vector<std::string>(days.begin() + long(y0), days.end()), std::vector<int>(ch.picks.begin() + long(y0), ch.picks.end()), orders);
  (void)opd1, (void)fr1;
  {
    char line[400];
    std::snprintf(line, sizeof line, "budget:   expected: a day's recommended orders %+.3f%% on average (an unfilled order 0; %.1f orders a day, %.0f%% filled), compounded %+.1f%% a year | the last year: %+.3f%% a day, %+.1f%% a year",
                  100 * ed, opd, 100 * fr, 100 * ey, 100 * ed1, 100 * ey1);
    lines.push_back(line);
  }
  if (daily > 0) {
    char line[400];
    std::snprintf(line, sizeof line, "budget:   the account's limit %s %s a day across the markets; this market's share %.0f%% (%s %s; its record before costs %+.3f%% a day shrunk)", g(daily).c_str(),
                  cur.c_str(), 100 * share, thousands(total).c_str(), mcur.c_str(), 100 * score);
    lines.push_back(line);
    std::snprintf(line, sizeof line, "budget:   the outlook: the next session's orders %+.3f%% a day expected (before costs, times their chance to fill), of which the backtest delivered %.0f%% over the last %zu sessions (recent trades counting most): %+.3f%% a day",
                  100 * fexp, 100 * fdel, SPLIT_WINDOW, 100 * outlook);
    lines.push_back(line);
    std::vector<std::pair<std::string, double>> sorted(alloc.begin(), alloc.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    std::string split_;
    for (std::size_t i = 0; i < sorted.size(); ++i) split_ += (i ? ", " : "") + sorted[i].first + " " + f("%.0f", 100 * sorted[i].second) + "%";
    lines.push_back("budget:   the split that maximises the account's risk-adjusted return (half the records after costs, half the outlook, over the last " + std::to_string(SPLIT_WINDOW) +
                    " sessions, the most recent counting most (half-life " + g(HALF_LIFE) + "); the markets' covariance; at most " + f("%.0f", 100 * acc.value("market_cap", 0.5)) + "% a market" +
                    (paper ? ", at least " + f("%.0f", 100 * floor_) + "% each on paper" : "") + "): " + split_);
  }
  // A book no larger than the money allows: each order at least the smallest, else fewer and larger positions.
  if (total > 0 && total / nxt < MIN_ORDER) {
    const int fit = int(total / MIN_ORDER);
    lines.push_back("budget:   " + std::to_string(nxt) + " trades of " + thousands(total / nxt) + " would each be under the smallest order (" + thousands(MIN_ORDER) + "): " +
                    (fit ? std::to_string(fit) + " of " + thousands(total / fit) + " instead" : std::string("no orders")));
    if (fit) nxt = fit;
    else total = 0.0;  // no orders: the book of nxt trades that was run stays the report
  }
  // The final orders at the amount the bridge places: the same strategy and book again, costs at the end. Their size
  // fitted to the costs (budget.fit_costs, default on): the broker's fixed minimums weigh less on a larger order, so
  // the market's money is also tried over fewer, larger trades (k, k/2, ... 1). The number kept is the one whose
  // final orders (those still expected to gain after their costs) carry the most expected profit after costs; more
  // trades among equals. Nothing before the final order list sees a cost: the backtests are the same.
  // Each size's final run an actor of its own, all at once as the memory allows; each one's expected profit after
  // costs of its final orders at total/kk each (-1: failed).
  const auto finalRuns = [&](const std::vector<int>& kks) {
    std::map<int, double> out;
    const std::size_t w = widthOf(kks.size());
    std::vector<std::pair<int, Proc>> running;
    std::size_t next = 0;
    while (next < kks.size() || !running.empty()) {
      while (next < kks.size() && running.size() < w) {
        const int kk = kks[next++];
        const std::string Kk = std::to_string(kk);
        auto env = senv;
        env["X_NPICK"] = Kk, env["OFM_THREADS"] = threadsOf(std::min(w, kks.size()));
        std::vector<std::string> cmd = engine;
        const auto wa = withCapital(finalArgs, total / kk, "final-" + Kk);
        cmd.insert(cmd.end(), wa.begin(), wa.end());
        cmd.insert(cmd.end(), {"--json", "data/budget/final-" + Kk + ".json", "--orders", "data/budget/final-orders-" + Kk + ".json"});
        running.emplace_back(kk, spawn(cmd, env, "data/budget/final-" + Kk + ".txt"));
      }
      const auto [kk, p] = running.front();
      running.erase(running.begin());
      double v = -1.0;
      if (!waitFor(p)) {
        ojson r;
        v = 0;
        if (tryOJson("data/budget/final-" + std::to_string(kk) + ".json", r) && r.contains("orders"))
          for (const auto& o : r["orders"]) v += o.value("expected", 0.0) * o.value("amount", 0.0);
      }
      out[kk] = v;
    }
    return out;
  };
  if (total > 0) {
    const bool fit = b.value("fit_costs", true);
    std::vector<int> tries{nxt};
    for (int kk = nxt; fit && kk > 1;) tries.push_back(kk = (kk + 1) / 2 == kk ? kk - 1 : (kk + 1) / 2);
    int best = nxt;
    double bestV = -1;
    std::string tried;
    const auto values = finalRuns(tries);
    for (int kk : tries) {
      const double v = values.at(kk);
      if (v < 0) {
        std::cout << readFile("data/budget/final-" + std::to_string(kk) + ".txt");
        die("the live strategy " + s["name"].get<std::string>() + "'s final run at " + thousands(total / kk) + " a trade failed");
      }
      ojson r;
      std::size_t n = 0;
      if (tryOJson("data/budget/final-" + std::to_string(kk) + ".json", r) && r.contains("orders")) n = r["orders"].size();
      tried += (tried.empty() ? "" : ", ") + std::to_string(kk) + " of " + thousands(total / kk) + ": " + std::to_string(n) + " order" + (n == 1 ? "" : "s") + " " + f("%+.2f", v);
      if (v > bestV + 1e-9) bestV = v, best = kk;
    }
    if (tries.size() > 1)
      lines.push_back("budget:   the orders' size fitted to the costs (the expected profit after costs of the final orders, in " + mcur + "): " + tried + "; kept " + std::to_string(best) +
                      (bestV > 0 ? "" : " (none expected to gain after costs at any size)"));
    if (bestV <= 0) best = nxt;
    nxt = best;
    const std::string Kb = std::to_string(nxt);
    fs::copy_file("data/budget/final-" + Kb + ".json", "data/budget/report-" + Kb + ".json", fs::copy_options::overwrite_existing);
    fs::copy_file("data/budget/final-orders-" + Kb + ".json", "data/budget/orders-" + Kb + ".json", fs::copy_options::overwrite_existing);
    fs::copy_file("data/budget/final-" + Kb + ".txt", "data/budget/report-" + Kb + ".txt", fs::copy_options::overwrite_existing);
  }
  lines.push_back("budget:   next session: " + std::to_string(nxt) + " trades of " + thousands(total / nxt) + (total <= 0 ? " (no orders: no positive record)" : "") + (paper ? " (paper account)" : ""));
  const std::string K = std::to_string(nxt);
  fs::copy_file("data/budget/report-" + K + ".json", "report/ofm.json", fs::copy_options::overwrite_existing);
  {
    std::string t;
    for (const auto& l : lines) t += l + "\n";
    writeFile("report/ofm.txt", t + readFile("data/budget/report-" + K + ".txt"));
  }
  // Each order's amount: the market's share over the orders actually made (at most the book's trades), so a day with
  // fewer signals than trades does not leave the rest of the share in cash.
  ojson book = readOJson("data/budget/orders-" + K + ".json");
  // the pool: every share in the market's data, whose daily bars the bridge fetches from IBKR after each day's report.
  // Without it the bridge fetched only the last orders' shares, and each scan saw fewer: the UK fell from about 450
  // shares to 1 between 12 November and 1 December 2026.
  if (const auto cv = std::find(model.begin(), model.end(), "--csv"); cv != model.end() && cv + 1 != model.end()) {
    std::set<std::string> tickers;
    std::map<std::string, int> perDay;  // the shares with a bar on each day
    std::ifstream in(*(cv + 1));
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      const auto a = l.find(','), z = a == std::string::npos ? a : l.find(',', a + 1);
      if (z == std::string::npos) continue;
      tickers.insert(l.substr(a + 1, z - a - 1));
      ++perDay[l.substr(0, a)];
    }
    book["pool"] = ojson::array();
    for (const auto& t : tickers) book["pool"].push_back(t);
    // the data's last day against its usual coverage (the median of the 60 days before): under half of it, the market
    // is decided on a fraction of its shares: no orders until the bars are complete again
    if (perDay.size() > 61) {
      std::vector<int> before;
      auto it = perDay.rbegin();
      const int last = it->second;
      const std::string lastDay = it->first;
      for (++it; it != perDay.rend() && before.size() < 60; ++it) before.push_back(it->second);
      std::nth_element(before.begin(), before.begin() + long(before.size() / 2), before.end());
      const int usual = before[before.size() / 2];
      if (last * 2 < usual && book.contains("orders") && !book["orders"].empty()) {
        book["orders"] = ojson::array(), book["watch"] = ojson::array();
        const std::string why = "data: " + std::to_string(last) + " shares with bars on " + lastDay + " against " + std::to_string(usual) +
                                " usually: the daily bars are incomplete, no orders";
        writeFile("report/ofm.txt", readFile("report/ofm.txt") + why + "\n");
        std::cout << why << "\n";
      }
    }
  }
  const int made = book.contains("orders") ? int(book["orders"].size()) : 0;
  const int split = std::max(1, std::min(nxt, made));
  for (const char* list : {"orders", "watch"})  // the watchlist's buys take a slot's amount as the orders' do
    if (book.contains(list))
      for (auto& o : book[list]) {
        const double cap = o.contains("maxCapital") && o["maxCapital"].is_number() && o["maxCapital"].get<double>() > 0 ? o["maxCapital"].get<double>() : 1e300;
        o["capital"] = std::min(total / split, cap);
      }
  if (total <= 0) book["orders"] = ojson::array(), book["watch"] = ojson::array();
  book["budget"] = {{"total", total}, {"trades", split}, {"amount", total / split}, {"share", share}};
  {  // the 5-minute rule learnt on this book's trades (the bridge's 5-minute checks apply it)
    std::vector<std::string> il;
    const auto cv = std::find(model.begin(), model.end(), "--csv");
    // the market's recovery (config/markets.json): the 5-minute rule chosen by its recovery period as the brackets are
    const bool recov = s.contains("params") && s["params"].value("recovery", 0.0) > 0;
    const ojson rule = cv != model.end() && cv + 1 != model.end() ? intradayRule(market, "data/budget/trades-" + K + ".csv", *(cv + 1), il, recov) : ojson();
    book["intraday"] = rule.is_null() || rule.value("trades", 0) <= 0 ? borrowedRule(market, il) : rule;
    // the daily bars' backtest assumes the day's path; the real 5-minute bars say what the trades made: a market whose
    // trades lose there after costs (50 or more replayed) places nothing
    if (!rule.is_null() && rule.value("trades", 0) >= 50 && rule.contains("outOfSample") && rule["outOfSample"].value("fixed", 0.0) <= 0 && book.contains("orders") && !book["orders"].empty()) {
      book["orders"] = ojson::array(), book["watch"] = ojson::array();
      il.push_back("intraday: the trades lose after costs on their real 5-minute bars: no orders");
    }
    if (il.empty()) il.push_back("intraday: no trade log for this book: the fixed bracket");
    std::string t = readFile("report/ofm.txt");
    for (const auto& x : il) t += x + "\n", std::cout << x << "\n";
    writeFile("report/ofm.txt", t);
  }
  writeFile("data/budget/orders-" + K + ".json", book.dump());
  if (publish) writeFile("data/eoddata/orders/" + market + ".json", book.dump());
  ojson rec = ojson::object();
  for (const auto& [d, v] : record) rec[d] = std::round(v * 1e8) / 1e8;
  ojson al = ojson::object();
  for (const auto& [m, v] : alloc) al[m] = v;
  ojson slotsJ = ojson::array();
  for (int k : slots) slotsJ.push_back(k);
  const ojson expectedJ{{"daily", ed}, {"yearly", ey}, {"ordersPerDay", opd}, {"filled", fr}, {"lastYearDaily", ed1}, {"lastYearYearly", ey1}};
  writeFile("report/budget.json", ojson{{"market", market}, {"date", days.empty() ? "" : days.back()}, {"score", score}, {"share", share}, {"allocation", al}, {"record", rec},
                                        {"forward", {{"outlook", outlook}, {"expectedDaily", fexp}, {"delivered", fdel}}}, {"total", total}, {"currency", mcur}, {"slots", slotsJ},
                                        {"next", nxt}, {"amount", total / nxt}, {"chosen", chosen}, {"annual", annual}, {"auto", {{"annual", aAll}, {"sharpe", shAll}}},
                                        {"expected", expectedJ}}
                                      .dump(1));
  ojson rj;
  if (tryOJson("report/ofm.json", rj)) {  // the page's report carries the expected return, the budget and the edge
    rj["expected"] = expectedJ;
    rj["budget"] = {{"total", total}, {"trades", nxt}, {"amount", total / nxt}, {"share", share}, {"currency", mcur}};
    rj["intraday"] = book["intraday"];  // the 5-minute rule learnt for the book (the page's parameters panel)
    writeFile("report/ofm.json", rj.dump());
  }
  std::cout << "strategies: " << market << " live " << s["name"].get<std::string>() << " (budget " << g(total) << ", " << nxt << " trades of " << g(total / nxt) << "): " << describe << "\n";
  std::cout << readFile("report/ofm.txt");
  index["strategies"].push_back(entry({{"budget", {{"total", total}, {"trades", nxt}, {"amount", total / nxt}}}}));
  writeFile("report/strategies.json", index.dump(1));
  return 0;
}

// ------------------------------------------------------------------ track, mail, index

std::string pct(const ojson& x, int d = 2) {
  if (!x.is_number()) return "–";
  char b[32];
  std::snprintf(b, sizeof b, "%+.*f%%", d, 100 * x.get<double>());
  return b;
}

ojson loadTrack(const std::string& p) {
  ojson t;
  if (!tryOJson(p, t)) t = {{"about", "Live record, only the days orders were made for: ret the model portfolio, day the daily trades (results only)."}, {"days", ojson::array()}};
  return t;
}

// The live record keeps only the days orders were made for: a scan with orders marks its date ("ordered": the
// close they were made after), and the next scan's day after that date is added (its result); a day without
// orders is not recorded.
int cmdTrack(const std::vector<std::string>& a) {
  if (a.size() < 3) die("track report/ofm.json web/data/track.json");
  const ojson scan = readOJson(a[1]);
  ojson track = loadTrack(a[2]);
  const std::string before = track.dump();
  const auto& recent = scan.contains("recent") ? scan["recent"] : ojson::array();
  const std::string asOf = scan.value("asOf", std::string()), ordered = track.value("ordered", std::string());
  std::string added;
  if (!recent.empty() && !ordered.empty()) {
    const ojson& day = recent.back();
    const std::string date = day.value("date", std::string());
    bool have = false;
    for (const auto& d : track["days"]) have = have || d["date"] == day["date"];
    if (!have && date > ordered) {
      ojson e{{"date", day["date"]}, {"ret", day.contains("ret") ? day["ret"] : day.value("day", ojson())}, {"ordersAfter", ordered}};
      if (day.contains("day") && !day["day"].is_null()) e["day"] = day["day"];
      track["days"].push_back(e);
      std::vector<ojson> v(track["days"].begin(), track["days"].end());
      std::stable_sort(v.begin(), v.end(), [](const ojson& x, const ojson& y) { return x["date"].get<std::string>() < y["date"].get<std::string>(); });
      track["days"] = v;
      added = date;
      track.erase("ordered");
    }
  }
  const auto& orders = scan.contains("orders") ? scan["orders"] : ojson::array();
  if (!orders.empty() && !asOf.empty()) track["ordered"] = asOf;
  else if (track.value("ordered", std::string()) == asOf) track.erase("ordered");  // a later scan of the same close dropped them
  if (track.dump() == before) {
    std::cout << "track: unchanged\n";
    return 0;
  }
  writeFile(a[2], track.dump(1));
  std::cout << "track: " << (added.empty() ? "no day added" : "added " + added) << (track.contains("ordered") ? "; orders after the close of " + track["ordered"].get<std::string>() : "; no orders pending") << "\n";
  return 0;
}

int cmdMail(const std::vector<std::string>& a) {
  if (a.size() < 3) die("mail report/ofm.json web/data/track.json");
  const ojson scan = readOJson(a[1]);
  const ojson track = loadTrack(a[2]);
  const auto& recent = scan.contains("recent") ? scan["recent"] : ojson::array();
  const ojson day = recent.empty() ? ojson::object() : recent.back();
  const std::string date = day.value("date", scan.value("asOf", std::string()));
  double w = 1;
  std::size_t n = 0;
  for (const auto& d : track["days"])
    if (d.contains("day") && d["day"].is_number()) w *= 1 + d["day"].get<double>(), ++n;
  const auto& orders = scan.contains("orders") ? scan["orders"] : ojson::array();
  const ojson& B = scan["backtest"];
  const char* m = std::getenv("MARKET");
  const std::string subject = std::string(m ? m : "UK") + " daily trades · " + date + ": " + pct(day.value("day", ojson())) + " · next open: " + std::to_string(orders.size()) + " trade" +
                              (orders.size() == 1 ? "" : "s");
  std::string text = "Day " + date + ": daily trades " + pct(day.value("day", ojson())) + "\nLive record: " + pct(w - 1) + " over " + std::to_string(n) + " days\nBacktest " +
                     B.value("from", std::string()) + " – " + B.value("to", std::string()) + ": " + pct(B["annualReturn"], 1) + " a year, Sharpe " + f("%.2f", B.value("sharpe", 0.0)) +
                     ", max drawdown " + f("%.1f", 100 * B.value("maxDrawdown", 0.0)) + "%\n\nTrades for the next open (after the close of " + scan.value("asOf", std::string()) + ")\n";
  if (orders.empty()) text += "  none: stay in cash\n";
  for (const auto& o : orders) {
    char t[64];
    std::snprintf(t, sizeof t, "  BUY %-6s", o.value("ticker", std::string()).c_str());
    text += std::string(t) + " expected " + pct(o.value("expected", ojson())) +
            (o.contains("ifFilled") && o.contains("fill") && o["fill"].is_number() ? " (if it buys " + pct(o["ifFilled"]) + ", chance " + f("%.0f", 100 * o["fill"].get<double>()) + "%)" : "") + "\n";
  }
  if (!text.empty() && text.back() == '\n') text.pop_back();
  const char* server = std::getenv("SMTP_SERVER");
  if (flag(a, "print") || !server || !*server) {
    if (!flag(a, "print")) std::cout << "SMTP_SERVER not set: nothing sent\n\n";
    std::cout << text << "\n";
    return 0;
  }
  Mail mail;
  mail.server = server, mail.port = std::getenv("SMTP_PORT") && *std::getenv("SMTP_PORT") ? std::atol(std::getenv("SMTP_PORT")) : 465;
  mail.user = std::getenv("SMTP_USERNAME") ? std::getenv("SMTP_USERNAME") : "", mail.password = std::getenv("SMTP_PASSWORD") ? std::getenv("SMTP_PASSWORD") : "";
  mail.from = std::getenv("MAIL_FROM") && *std::getenv("MAIL_FROM") ? std::getenv("MAIL_FROM") : mail.user;
  for (auto t : split(std::getenv("MAIL_TO") ? std::getenv("MAIL_TO") : "", ','))
    if (!t.empty()) mail.to.push_back(t);
  mail.subject = subject, mail.text = text, mail.html = "<pre>" + text + "</pre>";
  const std::string err = sendMail(mail);
  if (!err.empty()) die("mail: " + err);
  std::cout << "sent: " << subject << "\n";
  return 0;
}

int cmdIndex(const std::vector<std::string>& a) {  // the market's entry in the page's index (results only)
  if (a.size() < 3) die("index report/strategies.json web/data/strategies.json");
  const ojson s = readOJson(a[1]);
  ojson d;
  if (!tryOJson(a[2], d)) d = {{"about", "Each market's strategy (config/markets.json); results only."}, {"markets", ojson::object()}};
  ojson list = ojson::array();
  for (const auto& x : s["strategies"]) list.push_back({{"name", x["name"]}, {"role", x["role"]}, {"strategy", x.value("strategy", ojson())}, {"params", x.value("params", ojson::object())}});
  d["markets"][lower(s["market"].get<std::string>())] = list;
  writeFile(a[2], d.dump(1));
  return 0;
}

// ------------------------------------------------------------------ test

// ------------------------------------------------------------------ the desk's history (the page only shows it)

// A share's code as the desk shows it: the symbol without its exchange, a space as a dot (BT A -> BT.A).
std::string deskCode(const std::string& t) {
  std::string c = t.substr(t.find(':') == std::string::npos ? 0 : t.find(':') + 1);
  if (const auto sp = c.find(' '); sp != std::string::npos) c[sp] = '.';
  return c;
}

// The bridge's records (one JSON object a line, oldest first) by market and day: each day's orders placed, trades
// made and the model's trades (a later record of a kind replacing an earlier one); per market, the days with an order
// or a buy, newest first, each share's row (its return, the model's, the price paid against the model's, its profit
// and fees) and the totals. The page formats and shows it: nothing is worked out there.
ojson deskHistory(const std::vector<ojson>& lines) {
  struct Day {
    ojson orders = ojson::array(), trades = ojson::array(), model = ojson::array();
  };
  std::map<std::string, std::map<std::string, Day>> by;  // market -> date -> its records
  for (const auto& r : lines) {
    if (!r.is_object() || !r.contains("date") || !r.contains("market") || !r["date"].is_string() || !r["market"].is_string()) continue;
    const std::string date = r["date"], market = r["market"], kind = r.value("kind", std::string());
    if (date.empty() || market.empty()) continue;
    Day& d = by[market][date];
    if (kind == "placed") d.orders = r.contains("orders") && r["orders"].is_array() ? r["orders"] : ojson::array();
    else if (kind == "result") d.trades = r.contains("trades") && r["trades"].is_array() ? r["trades"] : ojson::array();
    else if (kind == "model") d.model = r.contains("trades") && r["trades"].is_array() ? r["trades"] : ojson::array();
  }
  // a price paid against the model's: the ratio in the same unit (pence against pounds: the nearest of 1, 0.01, 100)
  const auto ratio = [](double a, double b) {
    const double r = a / b;
    double best = 1;
    for (double x : {1.0, 0.01, 100.0})
      if (std::abs(std::log(r / x)) < std::abs(std::log(r / best))) best = x;
    return r / best;
  };
  const auto num = [](const ojson& o, const char* k) { return o.contains(k) && o[k].is_number() ? std::optional<double>(o[k].get<double>()) : std::nullopt; };
  ojson out = ojson::object();
  for (const auto& [market, days] : by) {
    std::size_t n = 0, wins = 0, placed = 0;
    std::map<std::string, double> total;
    ojson list = ojson::array();
    for (auto it = days.rbegin(); it != days.rend(); ++it) {
      const Day& d = it->second;
      std::map<std::string, const ojson*> traded, model;
      for (const auto& t : d.trades)
        if (t.contains("ticker") && t["ticker"].is_string()) traded[deskCode(t["ticker"])] = &t;
      for (const auto& t : d.model)
        if (t.contains("ticker") && t["ticker"].is_string()) model[deskCode(t["ticker"])] = &t;
      const bool reported = !d.trades.empty() || !d.model.empty();
      std::vector<std::string> names;  // the orders' shares, then any other share traded
      std::set<std::string> seen;
      for (const auto& o : d.orders)
        if (o.contains("ticker") && o["ticker"].is_string() && seen.insert(deskCode(o["ticker"])).second) names.push_back(deskCode(o["ticker"]));
      for (const auto& t : d.trades)
        if (t.contains("ticker") && t["ticker"].is_string() && seen.insert(deskCode(t["ticker"])).second) names.push_back(deskCode(t["ticker"]));
      std::size_t bought = 0;
      std::map<std::string, double> pnl;
      ojson rows = ojson::array();
      for (const auto& name : names) {
        const ojson* t = traded.count(name) ? traded[name] : nullptr;
        const ojson* mo = model.count(name) ? model[name] : nullptr;
        const bool filled = t && num(*t, "bought").value_or(0) > 0;
        ojson row{{"share", name}};
        if (filled) {
          ++n, ++bought;
          const auto ret = num(*t, "ret");
          if (ret && *ret > 0) ++wins;
          const std::string cur = t->value("currency", std::string());
          const double p = num(*t, "pnl").value_or(0);
          pnl[cur] += p, total[cur] += p;
          row["state"] = ret ? "closed" : "open";
          if (ret) row["ret"] = *ret;
          row["pnl"] = p, row["commission"] = num(*t, "commission").value_or(0), row["currency"] = cur;
        } else {
          row["state"] = reported ? "no buy" : "waiting";
        }
        if (mo) {
          const bool mf = num(*mo, "filled").value_or(0) > 0;
          row["model"] = mf ? ojson(num(*mo, "ret").value_or(0)) : ojson("no buy");
          const auto buy = t ? num(*t, "buy") : std::nullopt, entry = num(*mo, "entry");
          if (filled && mf && buy && entry && *entry > 0) row["gap"] = ratio(*buy, *entry) - 1;
        }
        rows.push_back(row);
      }
      placed += d.orders.size();
      if (d.orders.empty() && bought == 0) continue;  // a day without an order or a buy is not shown
      double all = 0;
      ojson pj = ojson::object();
      for (const auto& [c, v] : pnl) pj[c] = v, all += v;
      list.push_back({{"date", it->first}, {"orders", d.orders.size()}, {"bought", bought}, {"pnl", pj}, {"net", all}, {"rows", rows}});
    }
    ojson tj = ojson::object();
    for (const auto& [c, v] : total) tj[c] = v;
    out[market] = {{"days", list}, {"orders", placed}, {"bought", n}, {"gained", n ? double(wins) / double(n) : 0.0}, {"total", tj}};
  }
  return out;
}

std::vector<ojson> jsonLines(const std::string& text) {
  std::vector<ojson> v;
  std::istringstream in(text);
  for (std::string l; std::getline(in, l);) {
    if (l.find_first_not_of(" \t\r") == std::string::npos) continue;
    try {
      v.push_back(ojson::parse(l));
    } catch (...) {
    }
  }
  return v;
}

int cmdDesk(const std::vector<std::string>& a) {
  if (a.size() < 2) die("desk STORE");
  const std::string store = a[1];
  std::vector<ojson> lines;
  ojson st;
  if (tryOJson(store + "/bridge/state.json", st) && st.contains("files") && st["files"].contains("history.jsonl") && st["files"]["history.jsonl"].is_string())
    lines = jsonLines(st["files"]["history.jsonl"].get<std::string>());
  for (auto& x : jsonLines(fs::exists(store + "/bridge/cloud/history.jsonl") ? readFile(store + "/bridge/cloud/history.jsonl") : std::string())) lines.push_back(std::move(x));
  fs::create_directories(store + "/desk");
  const ojson h = deskHistory(lines);
  writeFile(store + "/desk/history.json", h.dump());
  for (auto it = h.begin(); it != h.end(); ++it) std::cout << "desk history " << it.key() << ": " << it.value()["days"].size() << " days\n";
  return 0;
}

// The desk's charts (SITE/store/charts/<MARKET>.json): each desk share's last 90 daily bars from IBKR (the store's
// ibkr/<MARKET>/daily/<yyyy-mm>.csv: date,ticker,open,high,low,close) as moves from its last close, no prices published.
// The desk's shares: the next session's orders (SITE/data/<market>.json), today's and the held (SITE/store/bridge/cloud/
// <MARKET>/state.json) and the account's positions in the market's currency (SITE/store/bridge/cloud/account.json).
// With INTRADAY (the 5-minute store, svr-net/eod-intraday: <EXCHANGE>/<SYMBOL>/<yyyy-mm>.json), each desk share's last
// 3 sessions of 5-minute bars the same way too (SITE/store/charts5/<MARKET>.json).
int cmdCharts(const std::vector<std::string>& a) {
  if (a.size() < 3) die("charts STORE SITE [INTRADAY]");
  const std::string store = a[1], site = a[2], intraday = a.size() > 3 ? a[3] : "";
  const std::map<std::string, std::vector<std::string>> exchanges{
      {"UK", {"LSE"}}, {"EU", {"AMS", "PAR", "BRU"}}, {"US", {"NASDAQ", "NYSE"}}, {"APAC", {"ASX", "SGX"}}, {"INDEX", {"INDEX", "EUREX"}}};
  if (!intraday.empty()) fs::create_directories(site + "/store/charts5");
  const auto r5 = [](double x) { return std::round(x * 1e5) / 1e5; };
  const auto code = [](std::string t) {
    t = t.substr(t.find_last_of(':') == std::string::npos ? 0 : t.find_last_of(':') + 1);
    std::replace(t.begin(), t.end(), ' ', '.');
    return t;
  };
  ojson account;
  tryOJson(site + "/store/bridge/cloud/account.json", account);
  fs::create_directories(site + "/store/charts");
  for (const auto& [M, currencies] : std::vector<std::pair<std::string, std::set<std::string>>>{
           {"UK", {"GBP"}}, {"EU", {"EUR"}}, {"US", {"USD"}}, {"APAC", {"AUD", "SGD"}}, {"INDEX", {"EUR"}}}) {
    std::set<std::string> want;
    std::string lower = M;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    ojson j;
    if (tryOJson(site + "/data/" + lower + ".json", j) && j.contains("orders") && j["orders"].is_array())
      for (const auto& o : j["orders"])
        if (o.contains("ticker") && o["ticker"].is_string()) want.insert(code(o["ticker"]));
    if (tryOJson(site + "/store/bridge/cloud/" + M + "/state.json", j))
      for (const char* k : {"shares", "held"})
        if (j.contains(k) && j[k].is_array())
          for (const auto& r : j[k])
            if (r.contains("ticker") && r["ticker"].is_string()) want.insert(code(r["ticker"]));
    if (account.contains("positions") && account["positions"].is_array())
      for (const auto& p : account["positions"])
        if (p.contains("symbol") && p["symbol"].is_string() && currencies.count(p.value("currency", std::string()))) want.insert(code(p["symbol"]));
    std::set<std::string> wantRaw;  // the tickers as the desk names them (an exchange's prefix kept)
    {
      ojson j2;
      if (tryOJson(site + "/data/" + lower + ".json", j2) && j2.contains("orders") && j2["orders"].is_array())
        for (const auto& o : j2["orders"])
          if (o.contains("ticker") && o["ticker"].is_string()) wantRaw.insert(o["ticker"]);
      for (const auto& w : want) wantRaw.insert(w);
    }
    if (!intraday.empty()) {  // the last 3 sessions' 5-minute bars, as moves from the last bar's close
      ojson out5 = ojson::object();
      std::set<std::string> done;
      std::vector<std::string> order(wantRaw.begin(), wantRaw.end());  // a ticker with its exchange first (its folder)
      std::stable_partition(order.begin(), order.end(), [](const std::string& t) { return t.find(':') != std::string::npos; });
      for (const auto& raw : order) {
        const std::string sym = code(raw);
        if (done.count(sym)) continue;
        std::vector<std::string> dirs;
        if (raw.find(':') != std::string::npos) dirs.push_back(raw.substr(0, raw.find(':')));
        for (const auto& e : exchanges.at(M)) dirs.push_back(e);
        for (const auto& ex : dirs) {
          const fs::path d = fs::path(intraday) / ex / sym;
          if (!fs::exists(d)) continue;
          std::vector<fs::path> months;
          for (const auto& e : fs::directory_iterator(d))
            if (e.path().extension() == ".json") months.push_back(e.path());
          std::sort(months.rbegin(), months.rend());
          std::map<std::string, ojson> days;  // the newest sessions first found, kept in date order
          for (const auto& mf : months) {
            ojson mj;
            if (!tryOJson(mf.string(), mj) || !mj.contains("days") || !mj["days"].is_object()) continue;
            for (auto it = mj["days"].begin(); it != mj["days"].end(); ++it) days[it.key()] = it.value();
            if (days.size() >= 3) break;
          }
          while (days.size() > 3) days.erase(days.begin());
          std::vector<std::pair<std::string, std::array<double, 4>>> b;
          for (const auto& [day, bars5] : days) {
            double prev = 0;
            for (const auto& x : bars5) {
              if (!x.is_array() || x.size() < 4) continue;
              const double h = x[1].get<double>(), l = x[2].get<double>(), c = x[3].get<double>();
              const double o = x.size() > 4 && x[4].is_number() && x[4].get<double>() > 0 ? x[4].get<double>() : prev > 0 ? prev : c;
              b.push_back({day.substr(5) + " " + x[0].get<std::string>(), {o, h, l, c}});
              prev = c;
            }
          }
          if (b.empty() || !(b.back().second[3] > 0)) continue;
          const double last = b.back().second[3];
          ojson rows = ojson::array();
          for (const auto& [t, v] : b) rows.push_back({t, r5(v[0] / last - 1), r5(v[1] / last - 1), r5(v[2] / last - 1), r5(v[3] / last - 1)});
          out5[raw] = rows;
          done.insert(sym);
          break;
        }
      }
      writeFile(site + "/store/charts5/" + M + ".json", out5.dump());
      std::cout << "5-minute charts " << M << ": " << out5.size() << " of " << want.size() << " desk shares\n";
    }
    std::vector<fs::path> files;
    const fs::path dir = fs::path(store) / "ibkr" / M / "daily";
    if (fs::exists(dir))
      for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".csv") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    std::map<std::string, std::vector<std::array<double, 4>>> bars;
    std::map<std::string, std::vector<std::string>> dates;
    for (const auto& f : files) {
      std::istringstream in(readFile(f.string()));
      std::string line;
      std::getline(in, line);  // the header
      while (std::getline(in, line)) {
        std::vector<std::string> c;
        std::stringstream ls(line);
        for (std::string x; std::getline(ls, x, ',');) c.push_back(x);
        if (c.size() < 6 || !want.count(code(c[1]))) continue;
        bars[c[1]].push_back({std::atof(c[2].c_str()), std::atof(c[3].c_str()), std::atof(c[4].c_str()), std::atof(c[5].c_str())});
        dates[c[1]].push_back(c[0].substr(0, 10));
      }
    }
    ojson out = ojson::object();
    for (const auto& [k, b] : bars) {
      const double last = b.back()[3];
      if (!(last > 0)) continue;
      ojson rows = ojson::array();
      for (std::size_t i = b.size() > 90 ? b.size() - 90 : 0; i < b.size(); ++i)
        rows.push_back({dates[k][i], r5(b[i][0] / last - 1), r5(b[i][1] / last - 1), r5(b[i][2] / last - 1), r5(b[i][3] / last - 1)});
      out[k] = rows;
    }
    writeFile(site + "/store/charts/" + M + ".json", out.dump());
    std::cout << "charts " << M << ": " << out.size() << " of " << want.size() << " desk shares\n";
  }
  return 0;
}

// The intraday entry (scan/dip.hpp) on a market's 5-minute store: its walk-forward backtest by halves (each share's
// trades under the rule learnt on its days before, the book's slots filled in the order the day's buys came, after
// costs) and, with --out, each liquid share's rule for the next session (the bridge's checks buy by it).
//   dip MARKET INTRADAY [--halflife H] [--slots K] [--minvalue V] [--stamp-free FILE] [--threads N] [--out FILE]
//       [--only TRADELOG]: the backtest trades only the engine's shares of each day (its orders, X_TRADELOG), the
//       learning on every day still
int cmdDip(const std::vector<std::string>& a) {
  if (a.size() < 3) die("dip MARKET INTRADAY [--halflife H] [--slots K] [--minvalue V] [--stamp-free FILE] [--threads N] [--out FILE]");
  const std::string market = a[1], ix = a[2];
  double halflife = 60, minValue = 100000;
  std::size_t slots = 5, features = 0;  // features: the incremental model's first inputs (0: the rule grid)
  double z = 2;                         // the incremental model buys a prediction over z of its standard errors
  unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  std::string out, stampFile, only, spreads, shadow;
  for (std::size_t k = 3; k + 1 < a.size(); k += 2) {
    if (a[k] == "--halflife") halflife = std::atof(a[k + 1].c_str());
    else if (a[k] == "--slots") slots = std::size_t(std::atoi(a[k + 1].c_str()));
    else if (a[k] == "--minvalue") minValue = std::atof(a[k + 1].c_str());
    else if (a[k] == "--stamp-free") stampFile = a[k + 1];
    else if (a[k] == "--threads") threads = unsigned(std::atoi(a[k + 1].c_str()));
    else if (a[k] == "--out") out = a[k + 1];
    else if (a[k] == "--only") only = a[k + 1];
    else if (a[k] == "--features") features = std::size_t(std::atoi(a[k + 1].c_str()));
    else if (a[k] == "--z") z = std::atof(a[k + 1].c_str());
    else if (a[k] == "--spreads") spreads = a[k + 1];
    else if (a[k] == "--shadow") shadow = a[k + 1];
    else die("dip: unknown option " + a[k]);
  }
  // the market's folders in the store and its round trip: IBKR's commission both ways and the quoted spread (about
  // 0.16% at the order's size), London's stamp duty on a buy (0.5%, none on AIM shares), Paris's tax on a buy (0.3%)
  const std::map<std::string, std::vector<std::string>> exchanges{{"UK", {"LSE"}}, {"EU", {"AMS", "PAR", "BRU"}}, {"US", {"NASDAQ", "NYSE"}}, {"APAC", {"ASX"}}};
  if (!exchanges.count(market)) die("dip: no 5-minute store for " + market);
  std::set<std::string> stampFree;
  if (!stampFile.empty()) {
    std::istringstream in(readFile(stampFile));
    for (std::string l; std::getline(in, l);)
      if (!l.empty()) stampFree.insert(l.substr(l.find(':') == std::string::npos ? 0 : l.find(':') + 1));
  }
  // --spreads DIR (the store's spreads/<MARKET>/: each share's quoted spread measured from IBKR's bid/ask bars): each
  // share pays its own median spread over the session instead of 0.06%, and a share without one is left out
  std::map<std::string, double> spread;
  if (!spreads.empty()) {
    std::map<std::string, std::vector<double>> got;
    if (fs::exists(spreads))
      for (const auto& e : fs::directory_iterator(spreads)) {
        std::istringstream in(readFile(e.path().string()));
        std::string l;
        std::getline(in, l);
        while (std::getline(in, l)) {
          std::vector<std::string> c;
          std::stringstream ls(l);
          for (std::string x; std::getline(ls, x, ',');) c.push_back(x);
          if (c.size() >= 4 && std::atof(c[3].c_str()) > 0) {
            std::string t = c[1].substr(c[1].find(':') == std::string::npos ? 0 : c[1].find(':') + 1);
            std::replace(t.begin(), t.end(), ' ', '.');
            got[t].push_back(std::atof(c[3].c_str()));
          }
        }
      }
    for (auto& [t, v] : got) {
      std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
      spread[t] = v[v.size() / 2];
    }
  }
  std::vector<fs::path> dirs;
  std::vector<double> cost;
  for (const auto& ex : exchanges.at(market))
    if (fs::exists(fs::path(ix) / ex))
      for (const auto& e : fs::directory_iterator(fs::path(ix) / ex))
        if (e.is_directory()) {
          const std::string sym = e.path().filename().string();
          if (!spreads.empty() && !spread.count(sym)) continue;
          dirs.push_back(e.path());
          const double sp = spreads.empty() ? 0.0006 : spread.at(sym);
          cost.push_back(0.001 + sp + (ex == "LSE" && !stampFree.count(sym) ? 0.005 : 0.0) + (ex == "PAR" ? 0.003 : 0.0));
        }
  // the shares grouped by their cost (the kernel takes one), each group its actors
  std::map<double, std::vector<fs::path>> byCost;
  for (std::size_t i = 0; i < dirs.size(); ++i) byCost[cost[i]].push_back(dirs[i]);
  std::vector<std::pair<dip::ShareResult, double>> res;
  const auto t0 = std::chrono::steady_clock::now();
  for (const auto& [c, ds] : byCost)
    for (auto& r : features ? dip::runOnline(ds, c, 0.1, halflife, std::min(features, dip::kMaxFeat), z, threads) : dip::run(ds, c, 0.1, halflife, threads))
      res.push_back({std::move(r), c});
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  // the book: each day the slots taken by the day's earliest buys of the liquid shares, each slot its share of the book
  std::set<std::pair<std::string, std::string>> engine;  // (date, symbol) of the engine's orders
  if (!only.empty()) {
    std::istringstream in(readFile(only));
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      const auto c1 = l.find(','), c2 = l.find(',', c1 + 1);
      if (c1 == std::string::npos || c2 == std::string::npos) continue;
      std::string t = l.substr(c1 + 1, c2 - c1 - 1);
      t = t.substr(t.find(':') == std::string::npos ? 0 : t.find(':') + 1);
      std::replace(t.begin(), t.end(), ' ', '.');
      engine.insert({l.substr(0, c1), t});
    }
  }
  std::map<std::string, std::vector<std::tuple<int, double, std::string>>> byDay;  // a day's buys: bar, return, share
  std::size_t liquid = 0;
  for (const auto& [r, c] : res) {
    if (r.medianValue < minValue) continue;
    ++liquid;
    for (const auto& t : r.learnt.trades)
      if (only.empty() || engine.count({t.date, r.symbol})) byDay[t.date].push_back({t.bar, std::expm1(t.ret), r.symbol});
  }
  std::vector<std::string> dates;
  std::vector<double> daily, perTrade;
  for (auto& [d, v] : byDay) {
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (std::size_t k = 0; k < v.size() && k < slots; ++k) sum += std::get<1>(v[k]), perTrade.push_back(std::get<1>(v[k]));
    dates.push_back(d), daily.push_back(sum / double(slots));
  }
  const auto stats = [](const std::vector<double>& x, std::size_t from, std::size_t to) {
    double s = 0, s2 = 0, lg = 0;
    for (std::size_t k = from; k < to; ++k) s += x[k], s2 += x[k] * x[k], lg += std::log1p(x[k]);
    const double n = double(to - from), m = n > 0 ? s / n : 0, sd = n > 0 ? std::sqrt(std::max(0.0, s2 / n - m * m)) : 0;
    char b[96];
    std::snprintf(b, sizeof b, "%+.1f%% a year, Sharpe %.2f", n > 0 ? 100 * std::expm1(lg * 252 / n) : 0.0, sd > 0 ? m / sd * std::sqrt(252.0) : 0.0);
    return std::string(b);
  };
  double tm = 0, ts = 0;
  for (double x : perTrade) tm += x, ts += x * x;
  const double nt = double(perTrade.size()), mt = nt > 0 ? tm / nt : 0, st = nt > 1 ? std::sqrt(std::max(0.0, ts / nt - mt * mt)) : 0;
  const std::size_t h = daily.size() / 2;
  std::printf("dip %s: %zu shares (%zu liquid), halflife %g, %zu slots, %.1f s on %u threads\n", market.c_str(), res.size(), liquid, halflife, slots, secs, threads);
  std::printf("dip %s: %zu trades, %+.3f%% a trade after costs (t %.2f), %.0f%% gained\n", market.c_str(), perTrade.size(), 100 * mt, st > 0 ? mt / st * std::sqrt(nt) : 0.0,
              nt > 0 ? 100.0 * double(std::count_if(perTrade.begin(), perTrade.end(), [](double x) { return x > 0; })) / nt : 0.0);
  if (!daily.empty())
    std::printf("dip %s: %s .. %s | %s .. %s: %s | %s | whole %s\n", market.c_str(), dates.front().c_str(), dates[h > 0 ? h - 1 : 0].c_str(), dates[h].c_str(), dates.back().c_str(),
                stats(daily, 0, h).c_str(), stats(daily, h, daily.size()).c_str(), stats(daily, 0, daily.size()).c_str());
  if (!shadow.empty() && !byDay.empty()) {
    // the forward record (--shadow FILE, JSON lines): each new day's buys as the model, learnt to the evening before,
    // makes them on the day's real bars (the book's slots by the earliest buys); the first run records only the last
    // day, so the record holds only days the model had not seen
    std::string lastDone;
    std::vector<double> fwd;
    {
      std::istringstream in(fs::exists(shadow) ? readFile(shadow) : std::string());
      for (std::string l; std::getline(in, l);) try {
          const ojson j = ojson::parse(l);
          lastDone = std::max(lastDone, j.value("date", std::string()));
          for (const auto& t : j.value("trades", ojson::array())) fwd.push_back(t.value("ret", 0.0));
        } catch (...) {
        }
    }
    std::string add;
    std::size_t days = 0;
    for (const auto& [d, v] : byDay) {
      if (lastDone.empty() ? d != byDay.rbegin()->first : d <= lastDone) continue;
      ojson trades = ojson::array();
      for (std::size_t k = 0; k < v.size() && k < slots; ++k) {
        trades.push_back({{"share", std::get<2>(v[k])}, {"bar", std::get<0>(v[k])}, {"ret", std::get<1>(v[k])}});
        fwd.push_back(std::get<1>(v[k]));
      }
      add += ojson({{"date", d}, {"market", market}, {"trades", trades}}).dump() + "\n";
      ++days;
    }
    writeFile(shadow, (fs::exists(shadow) ? readFile(shadow) : std::string()) + add);
    double fm = 0, fs2 = 0;
    for (double x : fwd) fm += x, fs2 += x * x;
    const double fn = double(fwd.size()), fmean = fn > 0 ? fm / fn : 0, fsd = fn > 1 ? std::sqrt(std::max(0.0, fs2 / fn - fmean * fmean)) : 0;
    std::printf("dip %s shadow: %zu new days recorded; forward so far %zu trades, %+.3f%% a trade after costs (t %.2f)\n", market.c_str(), days, fwd.size(), 100 * fmean,
                fsd > 0 ? fmean / fsd * std::sqrt(fn) : 0.0);
  }
  if (!out.empty()) {  // each liquid share's rule for the next session
    ojson rules = ojson::object();
    for (const auto& [r, c] : res)
      if (r.medianValue >= minValue && r.learnt.ok)
        rules[r.symbol] = {{"depth", r.learnt.next.depth}, {"take", r.learnt.next.take}, {"stop", r.learnt.next.stop}, {"expected", r.learnt.expected},
                           {"fills", r.learnt.fills}, {"cost", c}};
    writeFile(out, ojson({{"market", market}, {"halflife", halflife}, {"rules", rules}}).dump());
    std::printf("dip %s: %zu shares' rules for the next session -> %s\n", market.c_str(), rules.size(), out.c_str());
  }
  return 0;
}

// The daily bars' real paths (the engine's lowfirst column): for each day of STOCKS (date,ticker,open,high,low,close,
// volume) whether its low came before its high, from the share's 5-minute bars in INTRADAY (<EXCHANGE>/<SYMBOL>/
// <yyyy-mm>.json; the ticker's own exchange, else the market's): 1 low first, 0 high first, empty where not known (no
// bars, or both in one 5-minute bar). The engine's learning, backtest and simulation then take a day that reached a
// stop and a take-profit in its real order instead of the stop first. STOCKS rewritten in place.
//   lowfirst STOCKS INTRADAY MARKET
int cmdLowFirst(const std::vector<std::string>& a) {
  if (a.size() < 4) die("lowfirst STOCKS INTRADAY MARKET");
  const std::string path = a[1], ix = a[2], market = a[3];
  const std::map<std::string, std::vector<std::string>> exchanges{
      {"UK", {"LSE"}}, {"EU", {"AMS", "PAR", "BRU"}}, {"US", {"NASDAQ", "NYSE"}}, {"APAC", {"ASX", "SGX"}}, {"INDEX", {"INDEX", "EUREX"}}};
  const std::vector<std::string> mine = exchanges.count(market) ? exchanges.at(market) : std::vector<std::string>{};
  std::istringstream in(readFile(path));
  std::string header;
  std::getline(in, header);
  if (!header.empty() && header.back() == '\r') header.pop_back();
  const bool had = header.find(",lowfirst") != std::string::npos;  // lowfirst,open5 there already: made again
  // a share's months (its folder found once), each month's days: the bar index of its low and of its high
  std::map<std::string, fs::path> dirOf;
  // (symbol, yyyy-mm) -> date -> {lowfirst (-1 unknown), the first 5-minute bar's typical price (0 unknown)}
  std::map<std::pair<std::string, std::string>, std::map<std::string, std::pair<int, double>>> monthOf;
  const auto folder = [&](const std::string& ticker) -> fs::path {
    if (const auto it = dirOf.find(ticker); it != dirOf.end()) return it->second;
    std::string sym = ticker.substr(ticker.find(':') == std::string::npos ? 0 : ticker.find(':') + 1);
    std::replace(sym.begin(), sym.end(), ' ', '.');
    std::vector<std::string> tries;
    if (ticker.find(':') != std::string::npos) tries.push_back(ticker.substr(0, ticker.find(':')));
    for (const auto& e : mine) tries.push_back(e);
    fs::path got;
    for (const auto& e : tries)
      if (fs::exists(fs::path(ix) / e / sym)) {
        got = fs::path(ix) / e / sym;
        break;
      }
    return dirOf[ticker] = got;
  };
  std::string out = (had ? header.substr(0, header.find(",lowfirst")) : header) + ",lowfirst,open5\n";
  std::size_t rows = 0, known = 0;
  for (std::string l; std::getline(in, l);) {
    if (!l.empty() && l.back() == '\r') l.pop_back();
    if (l.empty()) continue;
    if (had) l = l.substr(0, l.rfind(',', l.rfind(',') - 1));
    ++rows;
    const auto c1 = l.find(','), c2 = l.find(',', c1 + 1);
    std::string lf, o5;
    if (c1 != std::string::npos && c2 != std::string::npos) {
      const std::string date = l.substr(0, std::min<std::size_t>(10, c1)), ticker = l.substr(c1 + 1, c2 - c1 - 1);
      const fs::path dir = folder(ticker);
      if (!dir.empty() && date.size() >= 7) {
        auto& m = monthOf[{dir.string(), date.substr(0, 7)}];
        if (m.empty()) {
          m[""] = {-1, 0.0};  // read once
          ojson j;
          if (tryOJson((dir / (date.substr(0, 7) + ".json")).string(), j) && j.contains("days") && j["days"].is_object())
            for (auto& [day, bars] : j["days"].items()) {
              int lo = -1, hi = -1;
              double L = 1e300, H = -1e300;
              int k = 0;
              std::vector<std::pair<std::string, std::array<double, 3>>> v;
              for (const auto& b : bars)
                if (b.is_array() && b.size() >= 4 && b[1].is_number() && b[2].is_number() && b[3].is_number())
                  v.push_back({b[0].get<std::string>(), {b[1].get<double>(), b[2].get<double>(), b[3].get<double>()}});
              std::sort(v.begin(), v.end());
              for (const auto& [tm, hlc] : v) {
                if (hlc[0] > H) H = hlc[0], hi = k;
                if (hlc[1] < L) L = hlc[1], lo = k;
                ++k;
              }
              // the open one could buy at: the first 5 minutes' typical price (the opening print of a thin share is
              // often the day's extreme, not a price an order gets)
              const double typ = v.empty() ? 0.0 : (v[0].second[0] + v[0].second[1] + v[0].second[2]) / 3;
              m[day] = {lo < 0 || hi < 0 || lo == hi ? -1 : lo < hi ? 1 : 0, typ};
            }
        }
        if (const auto it = m.find(date); it != m.end()) {
          if (it->second.first >= 0) lf = std::to_string(it->second.first), ++known;
          if (it->second.second > 0) o5 = f("%.6g", it->second.second);
        }
      }
    }
    out += l + "," + lf + "," + o5 + "\n";
  }
  writeFile(path, out);
  std::printf("lowfirst %s: %zu of %zu days with their real order from the 5-minute bars (%.0f%%)\n", market.c_str(), known, rows, rows ? 100.0 * double(known) / double(rows) : 0.0);
  return 0;
}

// The 5-minute rule's walk-forward backtest on a backtest's trades (the engine's X_TRADELOG) and their daily bars, as
// the scan learns it for the book: each trade replayed on its real 5-minute bars, out of sample after costs.
//   intraday MARKET TRADELOG STOCKS [--recovery]
int cmdIntraday(const std::vector<std::string>& a) {
  if (a.size() < 4) die("intraday MARKET TRADELOG STOCKS [--recovery]");
  std::vector<std::string> lines;
  const ojson r = intradayRule(a[1], a[2], a[3], lines, a.size() > 4 && a[4] == "--recovery");
  for (const auto& l : lines) std::cout << l << "\n";
  std::cout << "rule: " << r.dump() << "\n";
  return 0;
}

int cmdTest() {
  std::mt19937_64 rng(3);
  std::normal_distribution<double> z(0, 1);
  std::vector<std::string> days;
  for (int k = 0; k < 250; ++k) {
    char b[16];
    std::snprintf(b, sizeof b, "2026-%02d-%02d", 1 + k / 28, 1 + k % 28);
    days.push_back(b);
  }
  std::map<std::string, Record> rec;
  for (const auto& d : days) {
    const double common = 0.006 * z(rng);
    rec["UK"][d] = 0.002 + common + 0.003 * z(rng);   // an edge, moving with EU
    rec["EU"][d] = 0.002 + common + 0.003 * z(rng);   // the same edge, moving with UK
    rec["US"][d] = 0.002 + 0.0067 * z(rng);           // the same edge and risk, independent
    rec["APAC"][d] = -0.001 + 0.01 * z(rng);          // no edge
  }
  const auto check = [](bool ok, const std::string& what) {
    if (!ok) die("test: " + what);
  };
  auto w = allocate(rec, 0.5, 0, nullptr, 0.5, 60, 250);
  double sum = 0, mx = 0;
  for (const auto& [m, v] : w) sum += v, mx = std::max(mx, v);
  check(w["APAC"] == 0, "a market with no edge got money");
  check(std::fabs(sum - 1) < 1e-9, "the shares do not add up to the limit");
  check(mx <= 0.5 + 1e-9, "a market over the cap");
  check(w["US"] > w["UK"] && w["US"] > w["EU"], "the independent market did not get more than the two that move together");
  auto wp = allocate(rec, 0.5, 0.05, nullptr, 0.5, 60, 250);
  double mn = 1, sp = 0;
  for (const auto& [m, v] : wp) mn = std::min(mn, v), sp += v;
  check(mn >= 0.05 - 1e-9 && std::fabs(sp - 1) < 1e-9, "the paper floor");
  Record neg;
  for (const auto& d : days) neg[d] = -0.001;
  check(allocate({{"UK", neg}}, 0.5, 0, nullptr, 0.5, 60, 250)["UK"] == 0.0, "no edge anywhere: nothing");
  auto one = allocate({{"INDEX", rec["US"]}, {"UK", rec["APAC"]}, {"EU", rec["APAC"]}}, 0.5, 0.05, nullptr, 0.5, 60, 250);
  check(std::fabs(one["INDEX"] - 0.5) < 1e-9 && std::fabs(one["UK"] - 0.05) < 1e-9, "the floors came out of the capped market, not the unused limit");
  const std::map<std::string, double> fw{{"UK", 0.004}, {"EU", 0.0}};
  auto w0 = allocate({{"UK", rec["US"]}, {"EU", rec["US"]}}, 1.0, 0, nullptr, 0.5, 60, 250);
  auto w1 = allocate({{"UK", rec["US"]}, {"EU", rec["US"]}}, 1.0, 0, &fw, 0.5, 60, 250);
  check(std::fabs(w0["UK"] - w0["EU"]) < 1e-9 && w1["UK"] > w1["EU"], "the outlook does not shift the split");
  // the outlook's arithmetic (forwardOf)
  const fs::path d = fs::temp_directory_path() / "ofm_scan_test";
  fs::create_directories(d);
  writeFile(d / "o.json", R"({"slots": 2, "orders": [{"expected": 0.006, "holdDays": 3}, {"expected": 0.002, "holdDays": 2}]})");
  writeFile(d / "t.csv", "date,ticker,expected,filled,ret\n2026-01-02,A,0.01,1,0.004\n2026-01-03,B,0.01,1,0.001\n2026-01-03,C,0.02,0,0\n2025-01-01,D,0.01,1,0.05\n");
  const auto [out, exp, dl] = forwardOf((d / "o.json").string(), (d / "t.csv").string(), "2026-01-01");
  const double wa = std::pow(0.5, 1 / HALF_LIFE), want = (wa * 0.004 + 0.001) / (wa * 0.01 + 0.01);
  check(std::fabs(exp - (0.002 + 0.001) / 2) < 1e-12 && std::fabs(dl - want) < 1e-12 && std::fabs(out - exp * want) < 1e-12, "the outlook's arithmetic");
  // the most recent days count most
  Record late, early;
  for (std::size_t k = 0; k < days.size(); ++k) late[days[k]] = (k >= 190 ? 0.004 : -0.001) + 0.004 * z(rng);
  for (std::size_t k = 0; k < days.size(); ++k) early[days[k]] = late[days[249 - k]];
  auto wl = allocate({{"UK", late}, {"EU", early}}, 1.0, 0, nullptr, 0.5, 60, 250);
  check(wl["UK"] > wl["EU"], "recent gains did not count more");
  // the live split looks at the last SPLIT_WINDOW sessions only
  Record turn, fade;
  for (std::size_t k = 0; k < days.size(); ++k) {
    turn[days[k]] = (k < 250 - SPLIT_WINDOW ? -0.003 : 0.006) + 0.001 * z(rng);
    fade[days[k]] = (k < 250 - SPLIT_WINDOW ? 0.003 : -0.002) + 0.001 * z(rng);
  }
  auto ws = allocate({{"UK", turn}, {"EU", fade}}, 1.0);
  check(SPLIT_WINDOW == 250 && ws["UK"] > ws["EU"], "the split's window");
  // the walk-forward choice and the shrunk mean
  std::map<int, Record> series{{2, {}}, {5, {}}};
  for (std::size_t k = 0; k < days.size(); ++k) series[2][days[k]] = -0.001 + 0.001 * z(rng), series[5][days[k]] = 0.002 + 0.001 * z(rng);
  const Choice c = choose(series);
  check(c.next == 5 && c.days.size() == days.size(), "the walk-forward choice");
  check(shrunk({0.01, -0.01, 0.01, -0.01}) == 0.0, "a mean of no significance not shrunk to 0");
  std::cout << "allocate: the split maximises the risk-adjusted return, no money without an edge, capped, floored on paper; the outlook shifts it, the recent days count most, the last "
            << SPLIT_WINDOW << " sessions only; the walk-forward choice; OK\n";
  // the intraday rule: the replay on known paths (buy 100, sigma 2%: 1 sigma = 2), then the walk-forward choice
  {
    using intraday::Bar, intraday::Rule, intraday::Trade;
    const auto bar = [](double o, double h, double l, double cl) { return Bar{o, h, l, cl}; };
    Trade t;
    t.entry = 100, t.sigma = 0.02, t.take = 110, t.stop = 96, t.close = 95, t.day = "2026-01-02";
    t.bars = {bar(100, 102.5, 100, 102.5), bar(102.5, 104.2, 102.4, 104), bar(104, 104, 95, 95)};  // up 2 sigma, then down through the stop
    check(std::fabs(intraday::replay(t, Rule{}, 0) - -0.04) < 1e-9, "intraday: the fixed bracket's stop");
    check(std::fabs(intraday::replay(t, Rule{0, 0, 0, 1.5, 1}, 0) - (104 * 0.98 / 100 - 1)) < 1e-9, "intraday: the stop trailed after +1.5 sigma");
    check(std::fabs(intraday::replay(t, Rule{0, 0, 1, 0, 1}, 0) - 0.0) < 1e-9, "intraday: the stop to the buy after +1 sigma");
    Trade dn = t;
    dn.bars = {bar(100, 100.5, 97.9, 97.9), bar(97.9, 98, 95.5, 95.5)};  // down 1 sigma at the first close: cut there
    check(std::fabs(intraday::replay(dn, Rule{1, 0, 0, 0, 1}, 0) - -0.021) < 1e-9, "intraday: a loser cut at the bar's close");
    Trade b = t;
    b.dayEntry = true, b.limit = 99, b.entry = 99, b.bars = {bar(100, 100, 98.5, 99.5), bar(99.5, 101, 99.4, 100.8)};  // bought at the limit in the first bar
    check(std::fabs(intraday::replay(b, Rule{}, 0) - (95.0 / 99 - 1)) < 1e-9, "intraday: a limit buy from its bar on, sold at the day's close");
    // held over the night (hold): its next session's bars after its own; the next open through the stop sells at the
    // open, over the take-profit at the open; the 5-minute rule on the buy's day only; else its last session's close
    Trade h = t;
    h.bars = {bar(100, 101, 99.5, 101), bar(101, 101.5, 100.5, 101)};  // day 1: neither level
    h.later = 2, h.opens = {2}, h.close = 103;
    Trade gapDn = h;
    gapDn.bars.push_back(bar(94, 95, 93, 94.5));
    check(std::fabs(intraday::replay(gapDn, Rule{}, 0.5) - (94 * (1 - 0.5 * 0.02) / 100 - 1)) < 1e-9, "intraday: held, the next open through the stop sells there (its slip)");
    Trade gapUp = h;
    gapUp.bars.push_back(bar(111, 112, 110.5, 111));
    check(std::fabs(intraday::replay(gapUp, Rule{}, 0) - 0.11) < 1e-9, "intraday: held, the next open over the take-profit sells there");
    Trade rest = h;
    rest.bars.push_back(bar(101, 103.5, 100.8, 103));
    check(std::fabs(intraday::replay(rest, Rule{0, 0, 0, 0.4, 1}, 0) - 0.03) < 1e-9, "intraday: held, no level and no rule on the next session: its last close");
    // many trades that fall 1.5 sigma and on to the stop, and some that dip 1 sigma and recover: a cut at 1.5 pays clearly
    std::vector<Trade> many;
    for (int k = 0; k < 120; ++k) {
      Trade x = t;
      char day[16];
      std::snprintf(day, sizeof day, "2026-%02d-%02d", 1 + k / 28, 1 + k % 28);
      x.day = day, x.close = 101;
      x.bars = k % 3 ? std::vector<Bar>{bar(100, 100.2, 96.9, 96.9), bar(96.9, 97, 95.9, 96)} : std::vector<Bar>{bar(100, 100.2, 98, 98.2), bar(98.2, 101.2, 98.1, 101)};
      many.push_back(x);
    }
    auto L = intraday::learn(many, 0);
    check(L.rule.cut > 0 && L.rule.cut <= 1.5, "intraday: a cut that pays clearly is learnt");
    for (auto& x : many) x.bars = {bar(100, 101, 99, 100.5), bar(100.5, 101.5, 100, 101)}, x.close = 101;
    L = intraday::learn(many, 0);
    check(L.rule.off(), "intraday: nothing to gain: the fixed bracket kept");
    std::cout << "intraday: the replay on known paths (stops, trails, cuts, a limit buy, the close); a rule learnt only when it clearly pays; OK\n";
  }
  {  // the desk's history: the bridge's records merged by day, a later record replacing an earlier one
    const auto L = jsonLines(
        R"({"kind":"placed","date":"2026-11-20","market":"UK","orders":[{"ticker":"LSE:BBB"},{"ticker":"LSE:BT A"}]})"
        "\n"
        R"({"kind":"result","date":"2026-11-20","market":"UK","trades":[{"ticker":"BBB","bought":5,"buy":120,"ret":0.02,"pnl":12,"currency":"GBP","commission":3}]})"
        "\n"
        R"({"kind":"model","date":"2026-11-20","market":"UK","trades":[{"ticker":"BBB","filled":1,"entry":1.2,"ret":0.015}]})"
        "\n"
        R"({"kind":"result","date":"2026-11-27","market":"UK","trades":[{"ticker":"AAA","bought":10,"buy":349.5,"ret":-0.01,"pnl":-35,"currency":"GBP","commission":3}]})"
        "\n"
        R"({"kind":"result","date":"2026-11-27","market":"UK","trades":[{"ticker":"AAA","bought":10,"buy":349.5,"ret":-0.02,"pnl":-70,"currency":"GBP","commission":3}]})"
        "\n"
        R"({"kind":"placed","date":"2026-11-28","market":"EU","orders":[]})"
        "\n");
    const ojson h = deskHistory(L);
    const ojson& uk = h["UK"];
    check(uk["days"].size() == 2 && uk["days"][0]["date"] == "2026-11-27" && uk["orders"] == 2 && uk["bought"] == 2 && uk["total"]["GBP"].get<double>() == -58.0,
          "desk: the days newest first, a later record replacing an earlier one, the totals");
    const ojson& dy = uk["days"][1];
    check(dy["rows"].size() == 2 && dy["rows"][0]["share"] == "BBB" && std::fabs(dy["rows"][0]["gap"].get<double>()) < 1e-12 && dy["rows"][1]["share"] == "BT.A" &&
              dy["rows"][1]["state"] == "no buy" && dy["rows"][0]["model"].get<double>() == 0.015,
          "desk: a day's rows (the price paid against the model's in the same unit, a share not bought)");
    check(h["EU"]["days"].empty(), "desk: a day without an order or a buy is not shown");
    std::cout << "desk: the history merged by day, newest first, ready to show; OK\n";
  }
  {  // the split's own days and its idle shares
    const std::string hist = R"({"kind":"result","date":"2026-12-05","market":"UK","trades":[]})" "\n"
                             R"({"kind":"result","date":"2026-12-08","market":"UK","trades":[{"ret":0.02},{"ret":-0.01},{"ret":null}]})" "\n"
                             R"({"kind":"result","date":"2026-12-08","market":"EU","trades":[{"ret":0.05}]})" "\n"
                             R"({"kind":"placed","date":"2026-12-09","market":"UK","orders":[]})" "\n";
    const Record live = liveDays(hist, "UK", 10);
    check(live.size() == 1 && std::fabs(live.at("2026-12-08") - 0.001) < 1e-12, "split: a live day the trades' returns over the slots, the reports before the fix left out");
    const Record b = blendLive({{"2026-12-08", 0.011}, {"2026-12-05", 0.004}}, live);
    const double wLive = 1.0 / 21.0;
    check(std::fabs(b.at("2026-12-08") - ((1 - wLive) * 0.011 + wLive * 0.001)) < 1e-12 && b.at("2026-12-05") == 0.004, "split: a live day blended in at n / (n + 20)");
    const auto moved = moveIdle({{"UK", 0.5}, {"EU", 0.3}, {"US", 0.01}, {"INDEX", 0.19}}, {{"US", 0.05}, {"UK", 0.05}, {"EU", 0.05}, {"INDEX", 0.03}});
    check(moved.at("US") == 0.0 && std::fabs(moved.at("UK") + moved.at("EU") + moved.at("INDEX") - 1.0) < 1e-12 && std::fabs(moved.at("UK") / moved.at("EU") - 0.5 / 0.3) < 1e-9,
          "split: a share too small for one order a slot given to the others in proportion");
    std::cout << "split: the paper account's own days blended into each market's record; a share too small for its book given to the others; OK\n";
  }
  {  // the intraday entry's kernel: a dip of 0.5 sigma under the open bought at its level, sold at its take-profit
    dip::Day dd;
    dd.sigma = 0.02;
    const std::vector<std::array<double, 4>> bars{{100, 100.5, 99.8, 100}, {100, 100, 98.9, 99}, {99, 101.5, 99, 101.2}};  // o, h, l, c
    for (const auto& b : bars) dd.o.push_back(b[0]), dd.h.push_back(b[1]), dd.l.push_back(b[2]), dd.c.push_back(b[3]);
    for (int k = 0; k < 8; ++k) dd.o.push_back(101), dd.h.push_back(101), dd.l.push_back(101), dd.c.push_back(101);
    std::array<double, dip::nR> r{};
    std::array<int, dip::nD> fb{};
    dip::dayResults(dd, 0.001, 0.1, r, fb);
    const double E = 100 * (1 - 0.5 * 0.02);
    check(fb[1] == 1 && std::fabs(r[dip::ruleOf(1, 2, 0)] - std::log(1.02 - 0.001)) < 1e-12, "dip: bought at the dip's level, sold at its take-profit after costs");
    check(std::fabs(r[dip::ruleOf(1, 0, 4)] - std::log(101.0 / E - 0.001)) < 1e-12, "dip: no take-profit, the stop not reached: sold at the close");
    check(fb[5] == -1 && r[dip::ruleOf(5, 2, 0)] == 0.0, "dip: never down to 2 sigma: not bought, nothing");
    std::cout << "dip: the intraday entry's fused kernel (a dip's buy, its take-profit, the close, no buy); OK\n";
  }
  {  // the desk's charts: only the desk's shares (an order, a held row, a position in the market's currency), the last 90
     // bars as moves from the last close, across the month files
    const fs::path cd = fs::temp_directory_path() / "ofm_scan_charts";
    fs::remove_all(cd);
    fs::create_directories(cd / "eod/ibkr/UK/daily"), fs::create_directories(cd / "site/data"), fs::create_directories(cd / "site/store/bridge/cloud/UK");
    std::string m1 = "date,ticker,open,high,low,close\n", m2 = m1;
    for (int k = 0; k < 100; ++k) {
      std::string& f = k < 60 ? m1 : m2;
      char day[16];
      std::snprintf(day, sizeof day, "2026-%02d-%02d", k < 60 ? 10 : 11, k % 28 + 1);
      f += std::string(day) + ",LSE:AAA,100,110,90," + std::to_string(100 + k) + "\n" + day + ",LSE:BT A,10,11,9,10\n" + std::string(day) + ",LSE:ZZZ,1,1,1,1\n";
    }
    writeFile((cd / "eod/ibkr/UK/daily/2026-10.csv").string(), m1), writeFile((cd / "eod/ibkr/UK/daily/2026-11.csv").string(), m2);
    writeFile((cd / "site/data/uk.json").string(), R"({"orders":[{"ticker":"LSE:AAA"}]})");
    writeFile((cd / "site/store/bridge/cloud/UK/state.json").string(), R"({"held":[{"ticker":"CCC"}]})");
    writeFile((cd / "site/store/bridge/cloud/account.json").string(), R"({"positions":[{"symbol":"BT A","currency":"GBP"},{"symbol":"ZZZ","currency":"USD"}]})");
    // the 5-minute store: AAA's last 3 of 4 sessions over two months (the newest month first), a bar without its open
    fs::create_directories(cd / "ix/LSE/AAA");
    writeFile((cd / "ix/LSE/AAA/2026-10.json").string(), R"({"days":{"2026-10-30":[["08:00",2,1,1.5,1.2,9]],"2026-10-31":[["08:00",3,2,2.5,2.2,9]]}})");
    writeFile((cd / "ix/LSE/AAA/2026-11.json").string(), R"({"days":{"2026-11-02":[["08:00",4,3,3.5,3.2,9]],"2026-11-03":[["08:00",5,4,4.5,null,9],["08:05",6,5,5,5.5,9]]}})");
    cmdCharts({"charts", (cd / "eod").string(), (cd / "site").string(), (cd / "ix").string()});
    ojson c5;
    tryOJson((cd / "site/store/charts5/UK.json").string(), c5);
    check(c5.size() == 1 && c5.contains("LSE:AAA") && c5["LSE:AAA"].size() == 4 && c5["LSE:AAA"][0][0] == "10-31 08:00" && c5["LSE:AAA"].back()[0] == "11-03 08:05" &&
              c5["LSE:AAA"].back()[4] == 0.0 && std::fabs(c5["LSE:AAA"][2][1].get<double>() - (4.5 / 5 - 1)) < 1e-5,
          "charts: the 5-minute bars, the last 3 sessions across the months as moves from the last close, an open missing taken as its close");
    ojson ch;
    tryOJson((cd / "site/store/charts/UK.json").string(), ch);
    check(ch.size() == 2 && ch.contains("LSE:AAA") && ch.contains("LSE:BT A") && ch["LSE:AAA"].size() == 90 && ch["LSE:AAA"].back()[4] == 0.0 &&
              std::fabs(ch["LSE:AAA"][0][4].get<double>() - (110.0 / 199 - 1)) < 1e-5 && std::fabs(ch["LSE:AAA"][0][2].get<double>() - (110.0 / 199 - 1)) < 1e-5,
          "charts: the desk's shares only, the last 90 bars as moves from the last close");
    fs::remove_all(cd);
    std::cout << "charts: the desk's shares' last 90 bars and last 3 sessions of 5-minute bars as moves from the last close, no prices; OK\n";
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> a(argv + 1, argv + argc);
  if (a.empty()) die("usage: ofm_scan run|track|mail|index|desk|charts|test ...", 2);
  try {
    if (a[0] == "run") return cmdRun(std::vector<std::string>(a.begin() + 1, a.end()));
    if (a[0] == "track") return cmdTrack(a);
    if (a[0] == "mail") return cmdMail(a);
    if (a[0] == "index") return cmdIndex(a);
    if (a[0] == "desk") return cmdDesk(a);
    if (a[0] == "charts") return cmdCharts(a);
    if (a[0] == "dip") return cmdDip(a);
    if (a[0] == "lowfirst") return cmdLowFirst(a);
    if (a[0] == "intraday") return cmdIntraday(a);
    if (a[0] == "test") return cmdTest();
  } catch (const std::exception& e) {
    die(a[0] + ": " + e.what());
  }
  die("unknown command " + a[0], 2);
}
