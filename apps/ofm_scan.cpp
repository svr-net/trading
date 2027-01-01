// ofm_scan: the daily scan's orchestration.
//
//   ofm_scan run   --market UK [--config config/markets.json] [--publish-orders] [--fx data/futures.csv] [--engine ofm_strategy]
//                  [--intraday data/intraday [--replay ofm_replay]] -- <the engine's arguments: --csv data/stocks.csv --costs UK ...>
//       The market's model (config/markets.json's parameters) on the engine: no strategy, no filter. With a budget: the
//       model run once for each book size k (T/k each, in waves the memory holds), each day the k whose year before was
//       best (walk-forward; with --intraday each run's record the replay's: its books traded by the bridge's own code
//       on the market's 5-minute bars, the engine's own days only where a session had no bars), the market's share of the account's limit (the split by the rule that, walk-forward on
//       the markets' records after costs, grew the account most), a book no larger than the money
//       allows, the final orders at the amount the bridge places. Writes report/ofm.json, report/ofm.txt,
//       report/budget.json, report/strategies.json and, with --publish-orders, the bridge's orders to
//       data/eoddata/orders/<MARKET>.json and the bridge's 5-minute rescans' inputs (OFM_LEARN_CACHE/rescan).
//   ofm_scan split --market UK [--config config/markets.json] [--fx data/futures.csv]   the account's split made again at
//                  publishing, on every market's newest published record, into the book and the reports (stamped now)
//   ofm_scan track report/ofm.json web/data/track.json         the scan's last day added to the live record (once a date)
//   ofm_scan mail  report/ofm.json web/data/track.json [--print] the daily report by SMTP (SMTP_SERVER, SMTP_PORT,
//                  SMTP_USERNAME, SMTP_PASSWORD, MAIL_TO, MAIL_FROM); without SMTP_SERVER printed, nothing sent
//   ofm_scan index report/strategies.json web/data/strategies.json   the market's entry in the page's index
//   ofm_scan desk  STORE   the desk's history, ready to show: STORE/desk/history.json from the bridge's records published
//                  with the page (STORE/bridge/state.json's history.jsonl, then STORE/bridge/cloud/history.jsonl)
//   ofm_scan live  STORE [--results]   the live desk's health (include/scan/live.hpp), a line a market; fails when an open
//                  market's 5-minute checks stop or search no new share; with --results, when a market's real trades lose too
//   ofm_scan test  the money split's checks
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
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
#include "strategy/groups.hpp"
#include "scan/opening.hpp"
#include "strategy/spreads.hpp"
#include "scan/lead.hpp"
#include "scan/live.hpp"
#include "scan/neartest.hpp"
#include "scan/night.hpp"
#include "scan/months.hpp"

extern char** environ;

using namespace eod;
using ojson = nlohmann::ordered_json;

namespace {

const double MIN_ORDER = 500.0;  // the strategy engine's smallest order, in the market's currency
const std::size_t SPLIT_WINDOW = 250;  // the split's memory: a year of after-cost daily results (20 sessions until 1 Dec 2026:
                                       // a Sharpe from 20 days is noise, and a weak month shut out the one market with an edge)
const double HALF_LIFE = 60;           // a day this many sessions old counts half as much as the last
// The split's filter state a book carries counts only from a scan that stamped it with this (the books before it were
// learnt without the near-close buys: no start for a split learnt on them).
const int SPLIT_STATE = 4;
// the least share of the account's money a split gives a market: under it none (the bridge's and the page's rule too)
const double SPLIT_FLOOR = 1e-6;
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
// An amount to two significant figures (9,587 -> 9,600): the budget runs' order size, so a day's exchange rate does
// not make it a new amount, the learn cache's every entry learnt again (the cache is keyed on the order's size)
double twoFigures(double x) {
  if (!(x > 0)) return x;
  const double p = std::pow(10.0, std::floor(std::log10(x)) - 1);
  return std::round(x / p) * p;
}

// The account's money in words (Python's {:,.Nf}); "#" in GitHub's logs, which anyone can read.
std::string thousands(double x, int decimals = 0) {
  if (std::getenv("GITHUB_ACTIONS")) return "#";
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

// The split's rules: the markets' weights from their records (before the cap and the floors).
enum class Rule { MeanVariance, Equal, InverseVariance, MeanOverVariance };
inline const char* ruleName(Rule r) {
  switch (r) {
    case Rule::MeanVariance: return "mean-variance (each market's shrunk mean, the markets' covariance)";
    case Rule::Equal: return "equal among the markets whose record gains";
    case Rule::InverseVariance: return "inverse variance among the markets whose record gains";
    default: return "mean over variance among the markets whose record gains";
  }
}

// The account's limit split over the markets by a rule (mean-variance: each market's record gives its shrunk mean and
// the covariance, shrunk halfway to its diagonal; the others: over the markets whose record's mean gains), the weights
// none negative, adding up to the whole, none over the cap; on paper each at least the floor (floors: a market's own
// floor, where given, in place of floor_).
std::map<std::string, double> allocate(const std::map<std::string, Record>& records, double cap = 0.5, double floor_ = 0.0, double halfLife = HALF_LIFE,
                                       std::size_t window = SPLIT_WINDOW,
                                       const std::map<std::string, double>* floors = nullptr, Rule rule = Rule::MeanVariance) {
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
  for (const auto& m : names) mu[m] = shrunk(x[m], halfLife);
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
  if (rule != Rule::MeanVariance) {  // the markets whose record's plain mean gains
    active.clear();
    for (const auto& m : names) {
      double s = 0, s2 = 0;
      for (double v : x[m]) s += v, s2 += v * v;
      const double mm = n ? s / double(n) : 0.0, var = n > 1 ? (s2 - double(n) * mm * mm) / double(n - 1) : 0.0;
      if (mm > 0 && var > 0) w[m] = rule == Rule::Equal ? 1.0 : rule == Rule::InverseVariance ? 1.0 / var : mm / var;
    }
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

// The split learnt from the rules: each rule's split from the days before each day of the markets' records, realised
// on that day (the account's day: the weights times the markets' results); the rules' splits on the records then taken
// together, each in proportion to the wealth its own splits made over those days (a Bayesian mixture of the rules: the
// rule that grew the account most weighs most, and a small change in the records moves the split a little instead of
// from one rule to another; picking the one best rule made the scans' splits jump: 0%, 25% each, then 50/44/6 on 13
// Dec). Returns the split, each rule's growth a year and its weight; rule: the rule weighing most.
struct LearntSplit {
  std::map<std::string, double> w;
  Rule rule = Rule::MeanVariance;
  std::vector<std::pair<Rule, double>> growth;  // each rule's walk-forward growth a year
  std::vector<double> weight;                   // each rule's weight in the split (its walk-forward wealth's share)
  std::size_t days = 0;
};
LearntSplit learntSplit(const std::map<std::string, Record>& records, double cap, double floor_, const std::map<std::string, double>* floors) {
  std::set<std::string> all;
  for (const auto& [m, r] : records)
    for (const auto& [d, v] : r) all.insert(d);
  std::vector<std::string> dates(all.begin(), all.end());
  if (dates.size() > SPLIT_WINDOW) dates.erase(dates.begin(), dates.end() - long(SPLIT_WINDOW));
  LearntSplit out;
  double best = -1e300;
  std::vector<double> lgs;
  const std::vector<Rule> rules{Rule::MeanVariance, Rule::Equal, Rule::InverseVariance, Rule::MeanOverVariance};
  for (Rule rule : rules) {
    double lg = 0;
    std::size_t n = 0;
    for (std::size_t q = 2; q < dates.size(); ++q) {
      std::map<std::string, Record> before;
      for (const auto& [m, r] : records)
        for (auto it = r.begin(); it != r.end() && it->first < dates[q]; ++it)
          if (it->first >= dates.front()) before[m][it->first] = it->second;
      double day = 0;
      for (const auto& [m, v] : allocate(before, cap, floor_, HALF_LIFE, SPLIT_WINDOW, floors, rule))
        if (const auto it = records.at(m).find(dates[q]); it != records.at(m).end()) day += v * it->second;
      lg += std::log1p(std::max(day, -0.99)), ++n;
    }
    out.growth.push_back({rule, n ? std::expm1(lg * 252.0 / double(n)) : 0.0});
    lgs.push_back(lg);
    if (n && lg > best + 1e-12) best = lg, out.rule = rule;
    out.days = n;
  }
  const double top = *std::max_element(lgs.begin(), lgs.end());
  double z = 0;
  for (double lg : lgs) out.weight.push_back(std::exp(lg - top)), z += out.weight.back();
  for (auto& x : out.weight) x /= z;
  for (std::size_t r = 0; r < rules.size(); ++r)
    for (const auto& [m, v] : allocate(records, cap, floor_, HALF_LIFE, SPLIT_WINDOW, floors, rules[r])) out.w[m] += out.weight[r] * v;
  return out;
}

// How far a scan's split can be trusted: each market's share's variance over the splits learnt again with every
// market's record moved by a draw within its own standard error (its mean's: its days' spread over their square root),
// the days' order kept. The same draws every scan (repeatable).
std::map<std::string, double> splitNoise(const std::map<std::string, Record>& records, double cap, double floor_, const std::map<std::string, double>* floors,
                                         const std::map<std::string, double>& w) {
  std::map<std::string, double> se, var;
  for (const auto& [m, r] : records) {
    double s1 = 0, s2 = 0;
    for (const auto& [d, v] : r) s1 += v, s2 += v * v;
    const double n = double(r.size());
    se[m] = n > 1 ? std::sqrt(std::max(0.0, (s2 - s1 * s1 / n) / (n - 1)) / n) : 0.0;
  }
  std::mt19937_64 rng(1);
  std::normal_distribution<double> z(0, 1);
  const int draws = 32;  // enough for each share's spread; each a whole split learnt again
  for (int b = 0; b < draws; ++b) {
    std::map<std::string, Record> moved = records;
    for (auto& [m, r] : moved) {
      const double shift = se[m] * z(rng);
      for (auto& [d, v] : r) v += shift;
    }
    for (const auto& [m, v] : learntSplit(moved, cap, floor_, floors).w) {
      const auto it = w.find(m);
      const double e = v - (it == w.end() ? 0.0 : it->second);
      var[m] += e * e / draws;
    }
  }
  return var;
}

// The split moved incrementally across the scans (a Kalman filter on each market's share): each scan's split is a
// measurement of what each share should be, as noisy as splitNoise says; the share moves toward it by the part of the
// uncertainty that is the split's own (its gain: what the filter does not know yet against what this scan's noise
// adds), so a scan whose records barely carry the difference moves the money little and a steady difference moves it
// all the way. How fast the true split itself changes is learnt from the scans: the part of each scan's surprise that
// neither the filter's uncertainty nor the scan's noise explains, averaged over the scans (over the split's window).
// Without an earlier state a market's share is this scan's, and so after a change of the cap a market's share has (a
// state learnt under another cap measured another split: after the cap went from 50% to 60%, 26 Dec, the filter, sure of
// the UK's 49% from its scans at 50%, took this scan's 60% for noise and moved it 0.1 points). The shares together never
// more than the whole.
struct SplitState {
  double w = 0;   // the share
  double p = -1;  // its uncertainty (a variance; < 0: none yet)
  double q = 0;   // how much the true share moves from one scan to the next (a variance, learnt)
  double n = 0;   // the scans it has learnt from
};
std::map<std::string, double> filterSplit(const std::map<std::string, double>& raw, const std::map<std::string, double>& noise, std::map<std::string, SplitState>& st) {
  std::set<std::string> all;
  for (const auto& [m, v] : raw) all.insert(m);
  for (const auto& [m, v] : st) all.insert(m);
  std::map<std::string, double> w;
  for (const auto& m : all) {
    const double r = raw.count(m) ? raw.at(m) : 0.0, R = std::max(noise.count(m) ? noise.at(m) : 0.0, 1e-12);
    SplitState& s = st[m];
    if (s.p < 0) {
      s = {r, R, 0, 1};
    } else {
      const double pm = s.p + s.q, e = r - s.w, k = pm / (pm + R);
      s.q = std::max(0.0, s.q + ((e * e - s.p - R) - s.q) / (std::min(s.n, double(SPLIT_WINDOW)) + 1));
      s.w += k * e, s.p = (1 - k) * pm, s.n += 1;
    }
    w[m] = std::max(0.0, s.w);
  }
  double t = 0;
  for (const auto& [m, v] : w) t += v;
  if (t > 1)
    for (auto& [m, v] : w) v /= t, st[m].w = v;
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

inline constexpr std::size_t kReplayed = 250;  // the sessions replayed: the split's year (the last 250)

// A run's record with the replay's days in place of the engine's (ofm_replay --out: date,ret,bars): each session
// the replay traded (bars > 0: its book's orders had 5-minute bars) is the live system's own result, the bridge's code
// on the real bars; a session without bars keeps the engine's day. used: the days taken from the replay.
Record withReplay(Record record, const std::string& path, std::size_t& used) {
  used = 0;
  std::istringstream in(readFile(path));
  std::string line;
  std::getline(in, line);
  while (std::getline(in, line)) {
    const auto c = split(line, ',');
    if (c.size() >= 3 && std::atof(c[2].c_str()) > 0) record[c[0]] = std::atof(c[1].c_str()), ++used;
  }
  return record;
}

// The page's orders are the bridge's: the report's rows of the orders the bridge was given, each with its amount and
// whether the market's money places it at the open (in rank order while the money lasts, as the bridge does: no
// margin) or it waits for money to free up; none when the market has no money.
ojson deskOrders(const ojson& report, const ojson& book, double total) {
  std::map<std::string, double> capOf;
  for (const auto& o : book) capOf[o.value("ticker", "")] = o.contains("capital") && o["capital"].is_number() ? o["capital"].get<double>() : 0.0;
  ojson out = ojson::array();
  double used = 0;
  for (auto o : report) {
    const auto c = capOf.find(o.value("ticker", ""));
    if (!(total > 0) || c == capOf.end()) continue;
    const bool placed = used + c->second <= total * (1 + 1e-9);
    if (placed) used += c->second;
    o["capital"] = c->second, o["placed"] = placed;
    out.push_back(o);
  }
  return out;
}

// A published record's days (date -> the day's result): a day published without a number (null: APAC's two days of
// 8 June 2026 made every other market's scan fail reading it) left out.
Record recordOf(const ojson& r) {
  Record out;
  if (r.is_object())
    for (auto it = r.begin(); it != r.end(); ++it)
      if (it.value().is_number()) out[it.key()] = it.value().get<double>();
  return out;
}

// fund_t (the account's): a market gets more than its floor (paper_floor) only while its own record shows an edge, judged
// on its realised trades alone (a day with none, nothing proposed or nothing filled, is no evidence): those days' mean
// result at least fund_t standard errors over nothing (t = mean / sd * sqrt(days), 60 days at least) and still gaining,
// its cumulative growth over its last 120 such days above nothing (an edge that has gone: the US, 18 Dec, replayed +22% a
// year, +61% to June, -7% since). No fund_t: every market's record counts. The reason, said: t, the days, the cumulative
// growth and the recent one.
bool edgeShown(const Record& r, double tMin, std::string* why = nullptr) {
  std::vector<double> v;
  for (const auto& [d, x] : r)
    if (x != 0) v.push_back(x);
  const std::size_t n = v.size(), k = std::min<std::size_t>(120, n);
  double m = 0, q = 0, lg = 0, lr = 0;
  for (std::size_t i = 0; i < n; ++i) m += v[i], lg += std::log1p(v[i]), lr += i >= n - k ? std::log1p(v[i]) : 0.0;
  m = n ? m / double(n) : 0.0;
  for (double x : v) q += (x - m) * (x - m);
  const double sd = n > 1 ? std::sqrt(q / double(n - 1)) : 0.0, t = sd > 0 ? m / sd * std::sqrt(double(n)) : 0.0;
  if (why) *why = f("t %.2f on its ", t) + std::to_string(n) + " days of realised trades, " + f("%+.1f%% cumulative, the last ", 100 * std::expm1(lg)) + std::to_string(k) + f(" %+.1f%%", 100 * std::expm1(lr));
  return n >= 60 && t >= tMin && lr > 0;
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

// Walk-forward: each day the k with the best shrunk mean over the window before it, `start` (the one in use) unless
// another did better: a market that traded nothing all year has no case for a change. Its record starts once it chooses:
// the first `least` days, before it has a record to choose on, are no choice of its (the first listed would stand in
// for one: EU's and INDEX's first 60 days, 23 Dec, on their worst setting, the auction-only ones chosen on every day after),
// so they are not in its days.
Choice choose(const std::map<int, Record>& series, std::size_t window, std::size_t least, int start) {
  Choice c;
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
  const std::vector<std::string> all(common.begin(), common.end());
  const auto best = [&](std::size_t upto) {
    const std::size_t lo = upto > window ? upto - window : 0;
    if (upto - lo < least) return start;
    const auto score = [&](int k) {
      std::vector<double> x;
      for (std::size_t i = lo; i < upto; ++i) x.push_back(series.at(k).at(all[i]));
      return shrunk(x);
    };
    int bk = start;
    double bv = score(start);
    for (const auto& [k, r] : series)
      if (const double v = score(k); v > bv) bv = v, bk = k;
    return bk;
  };
  for (std::size_t i = least; i < all.size(); ++i) {
    const int k = best(i);
    c.days.push_back(all[i]), c.picks.push_back(k), c.meta.push_back(series.at(k).at(all[i]));
  }
  c.next = best(all.size());
  return c;
}

// A record's days, compounded: the money's cumulative growth (each day's result, its realised trades after costs, kept
// in), that growth a year (252 sessions) and the Sharpe. A day with no realised trade (0) leaves the growth as it was.
struct Perf {
  double cum = 0, annual = 0, sharpe = 0;
};
Perf perfOf(const std::vector<double>& x) {
  const std::size_t n = x.size();
  if (n < 2) return {};
  double m = 0, lg = 0;
  for (double y : x) m += y, lg += std::log1p(y);
  m /= double(n);
  double v = 0;
  for (double y : x) v += (y - m) * (y - m);
  v /= double(n);
  return {std::expm1(lg), std::expm1(lg * 252.0 / double(n)), v > 0 ? m / std::sqrt(v) * std::sqrt(252.0) : 0.0};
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
// The newest published split and its filter's state (the store's orders files: the book whose split is newest, as the
// bridge takes it); a market without a filter's state has none yet (its share starts at a scan's).
std::map<std::string, SplitState> priorSplit(const ojson& config) {
  ojson best;
  std::string at;
  for (auto it = config["markets"].begin(); it != config["markets"].end(); ++it) {
    ojson b;
    if (!tryOJson("data/eoddata/orders/" + it.key() + ".json", b) || !b.contains("budget") || !b["budget"].is_object()) continue;
    const ojson& bb = b["budget"];
    if (bb.value("splitState", 0) != SPLIT_STATE) continue;  // an older engine's split: no start for this one
    if (bb.contains("split") && bb["split"].is_object() && bb.contains("at") && bb["at"].is_string() && bb["at"].get<std::string>() > at) at = bb["at"].get<std::string>(), best = bb;
  }
  std::map<std::string, SplitState> st;
  if (best.is_null() || !best.contains("filter") || !best["filter"].is_object()) return st;
  if (std::fabs(best.value("splitCap", 0.5) - config.value("account", ojson::object()).value("market_cap", 0.5)) > 1e-9) return st;  // learnt under another cap
  for (auto it = best["split"].begin(); it != best["split"].end(); ++it) {
    if (!it.value().is_number()) continue;
    SplitState s;
    s.w = it.value().get<double>();
    if (best["filter"].contains(it.key()) && best["filter"][it.key()].is_object()) {
      const ojson& f_ = best["filter"][it.key()];
      s.p = f_.value("p", -1.0), s.q = f_.value("q", 0.0), s.n = f_.value("n", 0.0);
    }
    st[it.key()] = s;
  }
  return st;
}
bool fresh(const ojson& b, int days = 10) {
  const std::string d = b.value("date", std::string());
  return d.size() >= 10 && isDay(d.substr(0, 10)) && daysBetween(d.substr(0, 10), today()) <= days;
}

// The account's daily limit across the markets, in EUR: its daily_max less the reserve, and no margin: never more than
// the account's own money (its net liquidation, the bridge's last read of it in the store's bridge/cloud/account.json),
// the reserve kept out.
double dailyOf(const ojson& acc, const std::map<std::string, double>& rates) {
  double daily = std::max(0.0, acc.value("daily_max", 0.0) - acc.value("reserve", 0.0));
  ojson a;
  if (daily > 0 && tryOJson("data/eoddata/bridge/cloud/account.json", a) && a.contains("tiles") && a["tiles"].is_array())
    for (const auto& t : a["tiles"])
      if (t.value("label", std::string()) == "Net liquidation" && t.contains("value") && t["value"].is_number()) {
        const std::string c = t.value("currency", std::string("EUR"));
        if (c == "EUR" || rates.count(c)) {
          const double own = std::max(0.0, t["value"].get<double>() / (c == "EUR" ? 1.0 : rates.at(c)) - acc.value("reserve", 0.0));
          if (own < daily)
            std::cout << "budget:   the account's own money " << thousands(own) << " EUR a day (its net liquidation less the reserve) under the limit " << thousands(daily) << ": no margin\n";
          daily = std::min(daily, own);
        }
      }
  return daily;
}

Record plus(Record a, const Record& b) {
  for (const auto& [d, x] : b) a[d] += x;
  return a;
}
// A market's near-close buys and night trades as their tests have them (scan/near.hpp, scan/night.hpp): each session's
// result, a part of the market's money. This scan's own (report/near.json, report/night.json) once made, else as published;
// none while the bridge makes none of them.
Record closeOf(const std::string& market, bool own) {
  Record all;
  for (const std::string k : {"near", "night"}) {
    ojson n;
    if (!(own && tryOJson("report/" + k + ".json", n)) && tryOJson("web/data/" + lower(market) + ".json", n)) n = n.value(k, ojson::object());
    if (n.is_object() && n.value("pays", n.value("after", 0.0) > 0) && fresh({{"date", n.value("asOf", std::string())}})) all = plus(all, recordOf(n.value("record", ojson::object())));
  }
  return all;
}

// The account's split of its money across the markets, and this market's share of it: the learnt rule on every market's
// record as published (web/data/budget-*.json) and this market's own, moved from the newest published split (the store's
// books) by this one's evidence.
struct Split {
  std::map<std::string, double> alloc;       // each market's share of the account's limit
  std::map<std::string, SplitState> filter;  // the split's filter, carried to the next scan in the book
  double share = 1.0, floor = 0.0;           // this market's share; the least each market has on paper
  double cap = 0.5;                          // the most a market has (account.market_cap): what the filter learnt under
  std::string moved, rule, edges;            // said: the split moved, the rule learnt, each market's case for money (fund_t)
};
Split splitOf(const ojson& config, const std::string& market, const Record& record, double daily, const std::map<std::string, double>& rates, bool paper) {
  const ojson acc = config.value("account", ojson::object());
  std::map<std::string, double> alloc;
  std::map<std::string, SplitState> filterState;
  double share = 1.0, floor_ = 0.0;
  std::string moved, splitRule, splitEdges;
  const auto pub = publishedBudgets(config);
  std::map<std::string, Record> recs;
  const bool byEdge = acc.contains("fund_t") && acc["fund_t"].is_number();
  std::string edges;  // fund_t: each market's case, said
  const auto evidence = [&](const std::string& m, const Record& r) {  // the record the split learns from: none without an edge (the floor alone)
    if (!byEdge) return r;
    std::string why;
    const bool shown = edgeShown(r, acc["fund_t"].get<double>(), &why);
    edges += std::string(edges.empty() ? "" : "; ") + m + (shown ? " an edge (" : " the floor alone (") + why + ")";
    return shown ? r : Record{};
  };
  for (const auto& [m, bb] : pub)
    if (m != market && fresh(bb)) recs[m] = evidence(m, plus(recordOf(bb.value("record", ojson::object())), closeOf(m, false)));
  recs[market] = evidence(market, record);
  if (!edges.empty()) splitEdges = edges;
  floor_ = paper ? acc.value("paper_floor", 0.05) : 0.0;
  std::map<std::string, double> floors;  // paper_floors: a market's own floor on paper ({"US": 0.3, "UK": 0.1})
  if (paper && acc.contains("paper_floors") && acc["paper_floors"].is_object())
    for (auto it = acc["paper_floors"].begin(); it != acc["paper_floors"].end(); ++it) floors[it.key()] = it.value().get<double>();
  const double cap = acc.value("market_cap", 0.5);
  const LearntSplit ls = learntSplit(recs, cap, floor_, &floors);
  {  // the split moved from the newest published one (its filter's state) toward this scan's by this scan's evidence
    const auto noise = splitNoise(recs, cap, floor_, &floors, ls.w);
    filterState = priorSplit(config);
    const bool had = !filterState.empty();
    const auto w = filterSplit(ls.w, noise, filterState);
    std::string each;
    for (const auto& [m, v] : w)
      each += std::string(each.empty() ? "" : ", ") + m + " " + f("%.1f%%", 100 * v) + " (this scan's " + f("%.1f%%", 100 * (ls.w.count(m) ? ls.w.at(m) : 0.0)) + ", its noise " +
              f("%.1f", 100 * std::sqrt(noise.count(m) ? noise.at(m) : 0.0)) + " points)";
    moved = std::string("budget:   the split moved ") + (had ? "from the newest published one toward this scan's by its evidence" : "to this scan's (no earlier state)") + ": " + each;
    for (const auto& [m, v] : w) alloc[m] = v;
  }
  {
    std::string each;
    for (std::size_t r = 0; r < ls.growth.size(); ++r)
      each += std::string(each.empty() ? "" : "; ") + ruleName(ls.growth[r].first) + " " + f("%+.1f%%", 100 * ls.growth[r].second) + " (weight " + f("%.0f%%", 100 * ls.weight[r]) + ")";
    splitRule = "budget:   the split learnt on the markets' records (each rule's split from the days before, realised on the next, " + std::to_string(ls.days) +
                " days, a year's growth; the rules together, each weighted by the wealth it made): " + each;
  }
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
  return {alloc, filterState, share, floor_, cap, moved, splitRule, splitEdges};
}
// The split written into a budget, and when: the bridge sizes every market on the newest one. A share under SPLIT_FLOOR
// written as none: the split's weights never reach 0 exactly (US 2.4e-129, EU 4e-13, 18 Dec), and a market given any share
// was taken as funded (the desk listed its kept orders at 0, the bridge watched them).
void stampSplit(ojson& b, const Split& sp) {
  if (sp.alloc.empty()) return;
  ojson w = ojson::object();
  for (const auto& [m, v] : sp.alloc) w[m] = v >= SPLIT_FLOOR ? v : 0.0;
  b["split"] = w;
  if (!sp.filter.empty()) {
    ojson fs_ = ojson::object();
    for (const auto& [m, fst] : sp.filter) fs_[m] = {{"p", fst.p}, {"q", fst.q}, {"n", fst.n}};
    b["filter"] = fs_, b["splitState"] = SPLIT_STATE, b["splitCap"] = sp.cap;
  }
  const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm u{};
  gmtime_r(&now, &u);
  char at[32];
  std::strftime(at, sizeof at, "%Y-%m-%dT%H:%M:%SZ", &u);
  b["at"] = at;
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

// The most one order may be, in EUR: what the bridge lets one share be of the account (config/risk.json), and 3% under it, as
// the account may be worth a little less once the order is placed.
double mostOf(const ojson& acc, double daily) {
  return 0.97 * readOJson("config/risk.json").at("perShare").get<double>() * (daily + acc.value("reserve", 0.0));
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

// The engine's arguments that name an input file or folder besides its bars (--csv): the checks' copies and the
// replay's paths carry each.
bool engineInput(const std::string& a) { return a == "--venues" || a == "--stamp-free" || a == "--spreads" || a == "--lead"; }

// The bridge's 5-minute rescans (ofm_strategy --rescan): everything the evening's final run read, in one folder of the
// store beside the learn cache (OFM_LEARN_CACHE/rescan): its arguments (args.json, every file they name copied in and
// named relatively), its network (net.bin). The bridge runs the same engine on the same data, its last day the session
// so far (include/bridge/rescan.hpp).
void writeRescan(std::vector<std::string> args, const std::string& net, int slots) {
  const char* lc = std::getenv("OFM_LEARN_CACHE");
  if (!lc || !*lc) return;
  const fs::path dir = fs::path(lc) / "rescan";
  fs::remove_all(dir);
  fs::create_directories(dir);
  for (std::size_t k = 0; k + 1 < args.size(); ++k) {
    const std::string& a = args[k];
    if (a != "--csv" && !engineInput(a)) continue;
    const fs::path from = args[k + 1], to = dir / a.substr(2);
    if (a == "--csv") months::split(from, to);  // a month a file in the store (scan/months.hpp)
    else if (fs::is_directory(from)) fs::copy(from, to, fs::copy_options::recursive);
    else fs::copy_file(from, to);
    args[k + 1] = a.substr(2);
  }
  for (const char* x : {"--json", "--orders", "--net", "--rescan", "--slots"})
    if (const auto it = std::find(args.begin(), args.end(), x); it != args.end()) args.erase(it, it + 2 <= args.end() ? it + 2 : args.end());
  args.push_back("--slots"), args.push_back(std::to_string(slots));
  fs::copy_file(net, dir / "net.bin");
  writeFile((dir / "args.json").string(), ojson(args).dump());
}

// The 5-minute checks' engine arguments: the evening's whole model (the engine's own arguments: its back end and every
// learnt parameter), then the run's (its costs, its money, its files). The checks rescan with the model that chose the
// book: without the parameters they ran another model (its defaults) against the book every 5 minutes (until 13 Dec).
std::vector<std::string> checksArgs(const std::vector<std::string>& engine, const std::vector<std::string>& run) {
  std::vector<std::string> a(engine.size() > 1 ? engine.begin() + 1 : engine.end(), engine.end());
  a.insert(a.end(), run.begin(), run.end());
  return a;
}

// The replays' check learning kept between nights (OFM_CHECKS_CACHE: <fingerprint>/<session>.bin, one file a session):
// the sessions before `first`, which no replay reaches now, let go. The bytes kept and the files let go.
std::pair<std::uintmax_t, std::size_t> pruneChecks(const fs::path& dir, const std::string& first) {
  std::vector<fs::path> gone;
  std::uintmax_t kept = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    if (!e.is_regular_file()) continue;
    if (e.path().extension() == ".bin" && e.path().stem().string() < first) gone.push_back(e.path());
    else kept += e.file_size();
  }
  for (const auto& p : gone) fs::remove(p);
  return {kept, gone.size()};
}

// A market's learnt settings: its live.learn gives each one's range ({"hold": [1, 5], "mccost": [0, 1]}), its live.params
// where it started. A night runs the settings in use (the last book's) and, for as many of them in turn as its runs
// allow, one step either way (a half and the double, within the range; a switch the other way), the rest as in use: the
// choice, on each run's own days, is what the next night starts from. Each its label ("hold=2,mccost=1") and its --param
// overrides (after the live params, so they win); no learn: one, the live params alone. Never what a fill costs or how
// much of one is had (stopslip, entrypart, minvalue): learnt on the backtest they would only flatter it.
constexpr std::size_t kNightRuns = 8;
struct Variant {
  std::string label;              // its settings, said (none: the live params alone)
  std::vector<std::string> args;  // its --param overrides
  ojson params = ojson::object();
};
std::vector<Variant> learnVariants(const ojson& live, const ojson& inUse, long night, const std::string& market) {
  if (!live.contains("learn")) return {Variant{}};
  struct Setting {
    std::string name;
    double lo, hi, now;
  };
  std::vector<Setting> settings;
  for (const auto& [name, range] : live["learn"].items()) {
    const auto number = [&](const ojson& o) { return o.is_object() && o.contains(name) && o[name].is_number(); };
    static const std::set<std::string> facts{"stopslip", "entrypart", "minvalue"};
    if (facts.count(name) || !range.is_array() || range.size() != 2 || !range[0].is_number() || !range[1].is_number() || !(range[0] < range[1]) || !number(live["params"]))
      die(market + ": bad learn: " + name);
    const double lo = range[0], hi = range[1];
    settings.push_back({name, lo, hi, std::clamp((number(inUse) ? inUse : live["params"])[name].get<double>(), lo, hi)});
  }
  const auto with = [&](std::size_t changed, double to) {
    Variant v;
    for (std::size_t k = 0; k < settings.size(); ++k) {
      const std::string x = settings[k].name + "=" + g(k == changed ? to : settings[k].now);
      v.label += (k ? "," : "") + x, v.args.push_back("--param"), v.args.push_back(x);
      v.params[settings[k].name] = k == changed ? to : settings[k].now;
    }
    return v;
  };
  std::vector<Variant> runs{with(settings.size(), 0)};
  const std::size_t n = settings.size(), aNight = (kNightRuns - 1) / 2;  // the settings a night moves
  for (std::size_t q = 0; q < std::min(n, aNight); ++q) {
    const std::size_t k = (std::size_t(night) * aNight + q) % n;
    const Setting& x = settings[k];
    const auto step = [&](double to) {
      to = std::clamp(x.lo == std::floor(x.lo) && x.hi == std::floor(x.hi) ? std::round(to) : to, x.lo, x.hi);
      if (to != x.now) runs.push_back(with(k, to));
    };
    if (x.lo == 0 && x.hi == 1) step(1 - x.now);
    else step(x.now / 2), step(x.now * 2);
  }
  return runs;
}

// The settings the market's last published book was made with (none: null).
ojson settingsOf(const std::string& market) {
  ojson book;
  return tryOJson("data/eoddata/orders/" + market + ".json", book) && book.contains("settings") ? book["settings"] : ojson();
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
                    engineBin = opt(mine, "engine", "ofm_strategy"), intraday = opt(mine, "intraday"), replayBin = opt(mine, "replay", "ofm_replay");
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
  // the replay's fills at most the part of a bar the engine learns a buy takes as it goes in (entrypart): judged on the
  // same market it learnt on, not on whole bars it could not have bought
  const double replayPart = s.contains("params") && s["params"].contains("entrypart") && s["params"]["entrypart"].is_number() ? s["params"]["entrypart"].get<double>() : 1.0;
  const std::string describe = std::string("the model") + (params.empty() ? "" : " (" + params + ")") + (s.contains("backend") ? " on " + s["backend"].get<std::string>() : "");
  std::map<std::string, std::string> senv;
  if (s.contains("env"))
    for (auto it = s["env"].begin(); it != s["env"].end(); ++it) {
      if (!std::regex_match(it.key(), std::regex("^X_[A-Z0-9_]+$"))) die(market + ": only X_* switches may be set");
      senv[it.key()] = it.value().is_string() ? it.value().get<std::string>() : it.value().dump();
    }
  std::vector<std::string> argsM = model;
  for (const auto& x : s.value("args", ojson::array())) argsM.push_back(x.get<std::string>());
  // the settings the market learns, tonight's runs of them: chosen walk-forward with the number of trades, each day the
  // one whose year before was best, the live book the chosen one's and the next night's start
  const std::vector<Variant> variants = learnVariants(s, settingsOf(market), long(std::time(nullptr) / 86400), market);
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
  // The number of orders: learnt by the engine each evening (no budget.slots: --money, the market's money split evenly
  // over the count that gives the book the most value, each order at its size's cost), its trades learnt at the size
  // of the count last published (the store's orders file; one run); else each listed count run, chosen walk-forward.
  const bool learnt = !b.contains("slots");
  ojson prevBook;  // the book last published (the store's orders file): its count and its share of the money
  tryOJson("data/eoddata/orders/" + market + ".json", prevBook);
  const ojson prevBudget = prevBook.is_object() && prevBook.contains("budget") && prevBook["budget"].is_object() ? prevBook["budget"] : ojson::object();
  std::vector<int> slots;
  if (learnt) {
    int prev = prevBudget.value("trades", 0);
    if (prev <= 0 && prevBook.is_object()) prev = prevBook.value("slots", 0);
    slots.push_back(std::max(1, prev));
  }
  for (const auto& k : b.value("slots", ojson::array()))
    if (k.get<int>() > 0) slots.push_back(k.get<int>());
  std::sort(slots.begin(), slots.end());
  slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
  if (total <= 0 || slots.empty()) die(market + ": a bad budget");
  // the candidates: every number of trades with every learnt combination; each one's files by its id (the number of
  // trades alone without learn: as before)
  struct Cand {
    int k;
    std::size_t v;
    std::string id, label;
  };
  std::vector<Cand> cands;
  for (int k : slots)
    for (std::size_t v = 0; v < variants.size(); ++v) {
      const std::string id = variants.size() > 1 ? std::to_string(k) + "v" + std::to_string(v) : std::to_string(k);
      const std::string label = variants.size() > 1 ? (slots.size() > 1 ? std::to_string(k) + " trades, " : std::string()) + variants[v].label : std::to_string(k);
      cands.push_back({k, v, id, label});
    }
  const auto argsOf = [&](const Cand& c) {  // a candidate's engine arguments: the live ones, then its learnt settings
    std::vector<std::string> a = argsM;
    a.insert(a.end(), variants[c.v].args.begin(), variants[c.v].args.end());
    return a;
  };
  fs::create_directories("data/budget");
  const ojson acc = config.value("account", ojson::object());
  const std::string cur = acc.value("currency", std::string("EUR"));
  const bool paper = acc.value("paper", false);
  const auto rates = fxRates(fxPath);
  const double daily = dailyOf(acc, rates);
  const std::string mcur = CURRENCY.at(market);
  double most = INFINITY;  // an order's most, in the market's currency: judged and placed at the same size
  if (daily > 0) {  // the runs at the whole limit (the record then shares it out)
    if (cur != "EUR" || !rates.count(mcur)) die(market + ": no rate for " + mcur + " (or the limit's currency " + cur + " is not EUR)");
    total = daily * rates.at(mcur), most = mostOf(acc, daily) * rates.at(mcur);
    if (learnt) {
      // every market judged at the same size every evening: an equal part of the account's money among the markets.
      // Never at its own last share: that made a loop (its share set its orders' size, the size its record, the record
      // its next share: the EU on 14 Dec, judged at 20% +11.6% a year and given 24%, judged at that 24% three hours
      // later +0.5% and given nothing). Nor at the whole limit: orders too large for its shares to fill (the EU, 13 Dec:
      // one order of 48,225 EUR, 3% filled, 10 buys in a year).
      const double part = 1.0 / double(std::max<std::size_t>(1, config["markets"].size()));
      total *= part;
      std::cout << "budget:   " << market << " judged at " << f("%.0f", 100 * part) << "% of the account's money (" << thousands(total) << " " << mcur
                << "): an equal part among the " << config["markets"].size() << " markets, an order at most " << thousands(most) << "\n";
    }
  }
  // The runs the memory allows at once (a large market's run holds about 1 GB per million share-days).
  std::size_t rows = 0;
  const auto c = std::find(model.begin(), model.end(), "--csv");
  const std::string csvPath = c != model.end() && c + 1 != model.end() ? *(c + 1) : "";
  // the replay (ofm_replay): the live system on the market's 5-minute bars, each run's books replayed by the bridge's
  // own code; its days are the record (the engine's own where a session had no bars)
  std::error_code iec;
  const bool replayOn = !intraday.empty() && !csvPath.empty() && fs::is_directory(intraday, iec) && !fs::is_empty(intraday, iec);
  if (!csvPath.empty()) {
    std::ifstream in(csvPath);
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
  const std::size_t width = widthOf(cands.size());
  std::cout << "strategies: " << market << ": " << cands.size() << " budget runs, " << width << " at a time (" << rows << " share-days, " << f("%.1f", avail / 1073741824.0) << " GB free, "
            << cores << " threads)\n";
  std::cout.flush();
  {
    std::vector<std::pair<int, Proc>> running;
    std::size_t next = 0;
    while (next < cands.size() || !running.empty()) {
      while (next < cands.size() && running.size() < width) {
        const int ci = int(next);
        const Cand& cd = cands[next++];
        auto env = senv;
        env["X_NPICK"] = std::to_string(cd.k), env["X_TRADELOG"] = "data/budget/trades-" + cd.id + ".csv";
        env["OFM_THREADS"] = threadsOf(std::min(width, cands.size()));
        std::vector<std::string> cmd = engine;
        const auto wa = withCapital(argsOf(cd), twoFigures(std::min(total / cd.k, most)), cd.id);
        cmd.insert(cmd.end(), wa.begin(), wa.end());
        if (learnt) cmd.push_back("--money"), cmd.push_back(g(total));
        for (const char* x : {"--json", "--orders"}) cmd.push_back(x), cmd.push_back(std::string("data/budget/") + (x[2] == 'j' ? "report-" : "orders-") + cd.id + ".json");
        if (replayOn) {  // each evening's book, for the replay
          const std::string bk = "data/budget/books-" + cd.id;
          fs::remove_all(bk), cmd.push_back("--books"), cmd.push_back(bk);
        }
        running.emplace_back(ci, spawn(cmd, env, "data/budget/report-" + cd.id + ".txt"));
      }
      const auto [ci, p] = running.front();
      running.erase(running.begin());
      const int code = waitFor(p);
      if (code) {
        std::cout << readFile("data/budget/report-" + cands[std::size_t(ci)].id + ".txt");
        for (auto& r : running) kill(r.second.pid, SIGKILL), waitFor(r.second);
        die("the live strategy " + s["name"].get<std::string>() + " with " + cands[std::size_t(ci)].label + " failed (" + std::to_string(code) + ")");
      }
    }
  }
  // the candidates' own backtests, by their place in cands (the walk-forward choice's keys: ties to the last, the most
  // trades). Each day's setting is chosen on them and only that one is replayed: a year of 5-minute checks is nearly
  // all of a scan's work, and with every setting replayed five sixths of it was thrown away.
  std::map<int, Record> series;
  for (std::size_t ci = 0; ci < cands.size(); ++ci) series[int(ci)] = daysOf("data/budget/trades-" + cands[ci].id + ".csv.days");
  // before a record (the first 60 days, not in the choice's record), the next session's: the most trades with the
  // market's first listed combination (each market's list starts with its settings before: the scan's own choice
  // decides only once its records do; the last listed, the day entries in the UK's first scan, 18 Dec, had the
  // replay's record +5.4% a year where the first had +10.2%)
  int startC = 0;
  for (std::size_t ci = 0; ci < cands.size(); ++ci)
    if (cands[ci].k == slots.back() && cands[ci].v == 0) startC = int(ci);
  Choice ch = choose(series, 250, 60, startC);
  const auto& days = ch.days;
  std::size_t replayed = 0;  // the chosen days the replay traded
  if (replayOn && !days.empty()) {
    // The live system: the evening's book placed by the bridge's own code, and its 5-minute checks run as the bridge
    // runs them (the engine's rescan on the session so far: buys, limits and brackets moved, sales), each session's
    // checks with that evening's network. The split's year in blocks of one setting, one a core at once (a block starts
    // with nothing held: a position carried over a block's edge is left out; each holds the market's 5-minute bars, the
    // UK's about 0.5 GB). A failed block leaves the engine's record, said.
    const std::string engineAbs = [&] {  // the engine's path (the checks start it from the session's own folder)
      if (engineBin.find('/') != std::string::npos) return fs::absolute(engineBin).string();
      std::istringstream ps(std::getenv("PATH") ? std::getenv("PATH") : "");
      for (std::string d; std::getline(ps, d, ':');)
        if (fs::exists(fs::path(d) / engineBin)) return (fs::path(d) / engineBin).string();
      return engineBin;
    }();
    const char* lcDir = std::getenv("OFM_LEARN_CACHE");
    // the checks' learning kept between nights (OFM_CHECKS_CACHE, a session a file): its path whole, as each check runs
    // in its own folder
    const char* checksDir = std::getenv("OFM_CHECKS_CACHE");
    if (checksDir && *checksDir) setenv("OFM_CHECKS_CACHE", fs::absolute(checksDir).c_str(), 1), checksDir = std::getenv("OFM_CHECKS_CACHE");
    // the checks' engine arguments: the budget run's, its files' paths absolute (the checks run in their own folders)
    const auto checksFile = [&](const Cand& cd) {
      std::vector<std::string> ra = withCapital(argsOf(cd), twoFigures(std::min(total / cd.k, most)), cd.id);
      if (learnt) ra.push_back("--money"), ra.push_back(g(total));
      ra.push_back("--slots"), ra.push_back(std::to_string(cd.k));  // as the run's (its X_NPICK), as the live checks' (writeRescan)
      ra = checksArgs(engine, ra);
      for (std::size_t q = 0; q + 1 < ra.size(); ++q)
        if (ra[q] == "--csv") ra.erase(ra.begin() + long(q), ra.begin() + long(q) + 2), --q;
        else if (engineInput(ra[q])) ra[q + 1] = fs::absolute(ra[q + 1]).string();
      const std::string path = "data/budget/rescan-args-" + cd.id + ".json";
      writeFile(path, ojson(ra).dump());
      return path;
    };
    struct ReplayJob {
      std::string id;
      std::vector<std::string> cmd;
      int code = -1;
    };
    std::vector<ReplayJob> rp;
    const std::size_t from = days.size() > kReplayed ? days.size() - kReplayed : 0, inBlock = (days.size() - from + cores - 1) / cores;
    for (std::size_t i = from, z = from; i < days.size(); i = z) {
      while (z < days.size() && z - i < inBlock && ch.picks[z] == ch.picks[i]) ++z;
      const Cand& cd = cands[std::size_t(ch.picks[i])];
      const std::string B = std::to_string(rp.size());
      std::vector<std::string> cmd{replayBin, "--market", market, "--books", "data/budget/books-" + cd.id, "--intraday", intraday, "--csv", csvPath,
                                   "--capital", g(learnt ? total : twoFigures(total / cd.k)), "--slots", learnt ? "1" : std::to_string(cd.k),
                                   "--from", days[i], "--to", days[z - 1], "--out", "data/budget/replay-" + B + ".csv"};
      if (lcDir) cmd.insert(cmd.end(), {"--rescan", checksFile(cd), "--learn-cache", lcDir});
      if (replayPart < 1) cmd.insert(cmd.end(), {"--participation", g(replayPart)});
      rp.push_back({B, cmd});
    }
    std::vector<std::pair<std::size_t, Proc>> running;
    std::size_t next = 0;
    while (next < rp.size() || !running.empty()) {
      while (next < rp.size() && running.size() < cores) {
        const ReplayJob& j = rp[next];
        running.emplace_back(next++, spawn(j.cmd, {{"OFM_ENGINE", engineAbs}, {"OFM_THREADS", "1"}}, "data/budget/replay-" + j.id + ".txt"));
      }
      const auto [jx, p] = running.front();
      running.erase(running.begin());
      rp[jx].code = waitFor(p);
    }
    std::string merged = "date,ret,bars\n";  // the blocks' days together
    for (const auto& j : rp) {
      if (j.code) {
        std::cout << "budget:   a block of the replay failed (" << j.code << "): the engine's own record\n" << readFile("data/budget/replay-" + j.id + ".txt");
        continue;
      }
      std::istringstream in(readFile("data/budget/replay-" + j.id + ".csv"));
      std::string line;
      std::getline(in, line);
      while (std::getline(in, line)) merged += line + "\n";
    }
    writeFile("data/budget/replay.csv", merged);
    Record path;
    for (std::size_t i = 0; i < days.size(); ++i) path[days[i]] = ch.meta[i];
    path = withReplay(std::move(path), "data/budget/replay.csv", replayed);
    for (std::size_t i = 0; i < days.size(); ++i) ch.meta[i] = path[days[i]];
    std::cout << "budget:   the replay of the chosen settings: " << replayed << " sessions in " << rp.size() << " blocks" << (lcDir ? "" : " (no learn cache: without the checks)") << "\n";
    if (checksDir && *checksDir && fs::is_directory(checksDir)) {
      const auto [kept, gone] = pruneChecks(checksDir, days[from]);
      std::cout << "budget:   the checks' learning kept for the next night: " << g(double(kept) / 1048576.0) << " MB (" << gone << " sessions before " << days[from] << " let go)\n";
    }
  }
  const Cand chosenC = cands[std::size_t(ch.next)];  // the candidate chosen for the next session: its trades, its settings
  const Variant& chosenV = variants[chosenC.v];
  int nxt = chosenC.k;
  std::vector<std::string> finalArgs = argsOf(chosenC);  // the final run's and the live checks' arguments: the chosen settings
  const double runTotal = total;
  // the last year's daily results of the choice, after costs (the split's record): the engine's own walk-forward
  // results alone (no paper-account days)
  Record record;
  for (std::size_t i = days.size() > 250 ? days.size() - 250 : 0; i < days.size(); ++i)
    if (std::isfinite(ch.meta[i])) record[days[i]] = ch.meta[i];  // a day without a number (written as null) left out
  const std::vector<double> lastMeta(ch.meta.end() - long(std::min<std::size_t>(SPLIT_WINDOW, ch.meta.size())), ch.meta.end());
  const double score = shrunk(lastMeta, HALF_LIFE);
  double share = 1.0, floor_ = 0.0;
  std::map<std::string, double> alloc;
  std::string splitRule;  // the split's rule learnt, said
  std::string splitEdges;  // fund_t: each market's case for more than its floor, said
  if (daily > 0) {  // this market's share of the account's limit, on the records as this scan finds them: its orders'
                    // money. The published split is made again at publishing, on every market's newest record (split).
    const Split sp = splitOf(config, market, plus(record, closeOf(market, false)), daily, rates, paper);
    std::cout << sp.moved << "\n";
    alloc = sp.alloc, share = sp.share, floor_ = sp.floor, splitRule = sp.rule, splitEdges = sp.edges;
    total = daily * share * rates.at(mcur);
    // less than one order is no money (the split's leftovers, 3e-08 of a share, made a final run at nothing: it learnt
    // nothing and wrote its empty learn cache over the budget run's, the same configuration's)
    if (total < MIN_ORDER) total = 0.0, share = 0.0;
  }
  std::vector<std::string> lines;
  {
    std::string each;
    for (std::size_t i = 0; i < slots.size(); ++i) each += (i ? ", " : "") + std::to_string(slots[i]) + ": " + thousands(runTotal / slots[i]);
    lines.push_back("budget: " + market + " " + thousands(runTotal) + " a day run over k trades (each " + each + ")" +
                    (variants.size() > 1 ? " and " + std::to_string(variants.size()) + " runs of its learnt settings (those in use, and a step either way)" : std::string()) +
                    "; each day the one whose year before was best (walk-forward)");
  }
  ojson annual = ojson::object(), chosen = ojson::object();
  for (std::size_t ci = 0; ci < cands.size(); ++ci) {
    const int k = int(ci);
    std::vector<double> x;
    for (const auto& d : days) x.push_back(series[k][d]);
    const Perf p = perfOf(x);
    const long cnt = std::count(ch.picks.begin(), ch.picks.end(), k);
    char line[320];
    std::snprintf(line, sizeof line, "budget:   %2d trades of %s%s: %+.1f%% cumulative (%+.1f%% a year), Sharpe %.2f; chosen on %ld of %zu days", cands[ci].k, thousands(runTotal / cands[ci].k).c_str(),
                  variants.size() > 1 ? (", " + variants[cands[ci].v].label).c_str() : "", 100 * p.cum, 100 * p.annual, p.sharpe, cnt, days.size());
    lines.push_back(line);
    annual[cands[ci].label] = p.annual, chosen[cands[ci].label] = cnt;
  }
  if (replayOn)
    lines.push_back("budget:   the chosen settings replayed (the bridge's own code on the 5-minute bars, its 5-minute checks too) on " + std::to_string(replayed) + " sessions; the engine's own backtest on the others");
  if (variants.size() > 1) lines.push_back("budget:   learnt settings for the next session: " + chosenV.label);
  const Perf all = perfOf(ch.meta);
  const double aAll = all.annual, shAll = all.sharpe;
  {
    const std::size_t h = ch.meta.size() / 2;
    const Perf p1 = perfOf(std::vector<double>(ch.meta.begin(), ch.meta.begin() + long(h))), p2 = perfOf(std::vector<double>(ch.meta.begin() + long(h), ch.meta.end()));
    char line[320];
    std::snprintf(line, sizeof line, "budget:   chosen day by day: %+.1f%% cumulative over %zu days (%+.1f%% a year), Sharpe %.2f | first half %+.1f%% %.2f | second half %+.1f%% %.2f", 100 * all.cum,
                  ch.meta.size(), 100 * aAll, shAll, 100 * p1.cum, p1.sharpe, 100 * p2.cum, p2.sharpe);
    lines.push_back(line);
  }
  std::map<int, std::map<std::string, std::vector<double>>> orders;
  for (std::size_t ci = 0; ci < cands.size(); ++ci) orders[int(ci)] = ordersOf("data/budget/trades-" + cands[ci].id + ".csv");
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
    std::vector<std::pair<std::string, double>> sorted(alloc.begin(), alloc.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    std::string split_;
    for (std::size_t i = 0; i < sorted.size(); ++i) split_ += (i ? ", " : "") + sorted[i].first + " " + f("%.0f", 100 * sorted[i].second) + "%";
    if (!splitRule.empty()) lines.push_back(splitRule);
    lines.push_back("budget:   the split (the learnt rule on their records after costs, the replay's, over the last " + std::to_string(SPLIT_WINDOW) + " sessions; at most " +
                    f("%.0f", 100 * acc.value("market_cap", 0.5)) + "% a market" + (paper ? ", at least " + f("%.0f", 100 * floor_) + "% each on paper" : "") +
                    (acc.contains("fund") && acc["fund"].is_object() && !acc["fund"].empty() ? "; the account's own funding " + acc["fund"].dump() : "") + "): " + split_);
    if (!splitEdges.empty()) lines.push_back("budget:   more than the floor only on a record's edge (t at least " + g(acc["fund_t"].get<double>()) + ", still gaining over its last 120 days): " + splitEdges);
  }
  // A book no larger than the money allows: each order at least the smallest, else fewer and larger positions.
  if (!learnt && total > 0 && total / nxt < MIN_ORDER) {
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
  // the desk's held shares (the bridge's state in the store): their learnt brackets day by day too, for the charts
  std::string heldList;
  if (ojson hs; tryOJson("data/eoddata/bridge/cloud/" + market + "/state.json", hs))
    for (const char* k : {"held", "shares"})
      if (hs.contains(k) && hs[k].is_array())
        for (const auto& r : hs[k])
          if (r.contains("ticker") && r["ticker"].is_string()) heldList += (heldList.empty() ? "" : ",") + r["ticker"].get<std::string>();
  // the orders are made whether this market's own split gives it money or not, at its money or else at the run's (the
  // money its record was judged on): the bridge sizes every market on the newest scan's split, which may fund it
  const double money = total > 0 ? total : runTotal;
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
        const auto wa = withCapital(finalArgs, std::min(money / kk, most), "final-" + Kk);
        cmd.insert(cmd.end(), wa.begin(), wa.end());
        if (learnt) cmd.push_back("--money"), cmd.push_back(g(money));
        cmd.insert(cmd.end(), {"--json", "data/budget/final-" + Kk + ".json", "--orders", "data/budget/final-orders-" + Kk + ".json", "--net", "data/budget/net-" + Kk + ".bin",
                               "--levels", "data/budget/levels-" + Kk + ".json", "--levels-for", heldList});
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
  if (money > 0) {
    const bool fit = !learnt && b.value("fit_costs", true);
    std::vector<int> tries{nxt};
    for (int kk = nxt; fit && kk > 1;) tries.push_back(kk = (kk + 1) / 2 == kk ? kk - 1 : (kk + 1) / 2);
    int best = nxt;
    double bestV = -1;
    std::string tried;
    // the store keeps the learnt trades of the final runs alone, the next night's settings in use: the steps not chosen,
    // different ones every night, are let go with what else no run after this mark wrote
    if (const char* kept = std::getenv("OFM_LEARN_CACHE"); kept && fs::exists(fs::path(kept) / ".run-start"))
      fs::last_write_time(fs::path(kept) / ".run-start", fs::file_time_type::clock::now());
    const auto values = finalRuns(tries);
    for (int kk : tries) {
      const double v = values.at(kk);
      if (v < 0) {
        std::cout << readFile("data/budget/final-" + std::to_string(kk) + ".txt");
        die("the live strategy " + s["name"].get<std::string>() + "'s final run at " + thousands(money / kk) + " a trade failed");
      }
      ojson r;
      std::size_t n = 0;
      if (tryOJson("data/budget/final-" + std::to_string(kk) + ".json", r) && r.contains("orders")) n = r["orders"].size();
      tried += (tried.empty() ? "" : ", ") + std::to_string(kk) + " of " + thousands(money / kk) + ": " + std::to_string(n) + " order" + (n == 1 ? "" : "s") + " " + f("%+.2f", v);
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
    if (publish) {
      auto ra = withCapital(finalArgs, std::min(money / nxt, most), "final-" + Kb);
      if (learnt) ra.push_back("--money"), ra.push_back(g(money));
      writeRescan(checksArgs(engine, ra), "data/budget/net-" + Kb + ".bin", nxt);
    }
  }
  const std::string K = money > 0 ? std::to_string(nxt) : chosenC.id;  // the run whose orders are the book (its files)
  // the book's number of orders: the run's count, or the one the engine learnt for the next session
  int trades = nxt;
  if (ojson fb; learnt && money > 0 && tryOJson("data/budget/orders-" + K + ".json", fb)) trades = std::max(1, fb.value("slots", nxt));
  lines.push_back("budget:   next session: " + std::to_string(trades) + " trades of " + thousands(total / trades) + (learnt ? " (the number learnt)" : "") +
                  (total <= 0 ? " (no money in its own split: its orders kept for the newest split)" : "") + (paper ? " (paper account)" : ""));
  fs::copy_file("data/budget/report-" + K + ".json", "report/ofm.json", fs::copy_options::overwrite_existing);
  {
    std::string t;
    for (const auto& l : lines) t += l + "\n";
    writeFile("report/ofm.txt", t + readFile("data/budget/report-" + K + ".txt"));
  }
  // Each order's amount: the market's share over the orders actually made (at most the book's trades), so a day with
  // fewer signals than trades does not leave the rest of the share in cash.
  ojson book = readOJson("data/budget/orders-" + K + ".json");
  if (book.contains("lead") && book["lead"].is_object() && mk.contains("lead")) book["lead"]["market"] = mk["lead"];  // whose daily bars the bridge reads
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
  const int split = std::max(1, std::min(trades, made));
  for (const char* list : {"orders", "watch"})  // the watchlist's buys take a slot's amount as the orders' do
    if (book.contains(list))
      for (auto& o : book[list]) {
        const double cap = o.contains("maxCapital") && o["maxCapital"].is_number() && o["maxCapital"].get<double>() > 0 ? o["maxCapital"].get<double>() : 1e300;
        o["capital"] = std::min(money / split, cap);
      }
  if (total <= 0)  // no money in its own split: no buys from this book as it is; its orders kept apart for the bridge,
                   // which places them only when the newest split gives this market money
    book["unfunded"] = book.value("orders", ojson::array()), book["orders"] = ojson::array(), book["watch"] = ojson::array();
  book["budget"] = {{"total", total}, {"trades", split}, {"amount", total / split}, {"share", share}};
  if (daily > 0) book["budget"]["full"] = daily * rates.at(mcur);  // the whole account's money in this market's currency
  // each share's opening, learnt from its 5-minute bars so far (scan/opening.hpp): how long its opening's noise lasts
  // and how deep it goes; the bridge keeps the share's stop that much further down until it is over
  if (!intraday.empty()) {
    std::size_t sessions = 60;  // the engine's half-life, as the replay learns it
    if (const double h = chosenV.params.value("halflife", 0.0); h > 0) sessions = std::size_t(std::max(2.0, h));
    int openings = 0, asked = 0;
    for (const char* list : {"orders", "watch", "unfunded"})
      if (book.contains(list))
        for (auto& o : book[list]) {
          ++asked;
          const std::string dir = opening::folderOf(intraday, market, o.value("ticker", ""));
          if (dir.empty()) continue;
          const auto bars5 = opening::loadBars(dir);
          const auto w = opening::of(bars5, "9999-12-31", sessions);
          if (w.until >= 0) o["openUntil"] = opening::hhmm(w.until), o["openDrop"] = w.drop, ++openings;
        }
    std::cout << "budget:   the openings learnt from the 5-minute bars (the bridge's checks use them): " << openings << " of " << asked << " shares\n";
  }
  if (variants.size() > 1) book["settings"] = chosenV.params;  // the next night's start
  writeFile("data/budget/orders-" + K + ".json", book.dump());
  if (publish) {
    // the split published before stays the newest until the publishing makes this one, on every market's newest
    // record (split): its state is that one's start, as it was this scan's
    if (ojson was; tryOJson("data/eoddata/orders/" + market + ".json", was) && was.contains("budget") && was["budget"].is_object())
      for (const char* k : {"split", "filter", "splitState", "at"})
        if (was["budget"].contains(k)) book["budget"][k] = was["budget"][k];
    writeFile("data/eoddata/orders/" + market + ".json", book.dump());
    // the desk shares' learnt brackets day by day (the page's charts draw them as bands over the bars)
    if (fs::exists("data/budget/levels-" + K + ".json"))
      fs::create_directories("data/eoddata/levels"), fs::copy_file("data/budget/levels-" + K + ".json", "data/eoddata/levels/" + market + ".json", fs::copy_options::overwrite_existing);
  }
  ojson rec = ojson::object();
  for (const auto& [d, v] : record) rec[d] = std::round(v * 1e8) / 1e8;
  ojson al = ojson::object();
  for (const auto& [m, v] : alloc) al[m] = v;
  ojson slotsJ = ojson::array();
  for (int k : slots) slotsJ.push_back(k);
  const ojson expectedJ{{"daily", ed}, {"yearly", ey}, {"ordersPerDay", opd}, {"filled", fr}, {"lastYearDaily", ed1}, {"lastYearYearly", ey1}};
  writeFile("report/budget.json", ojson{{"market", market}, {"date", days.empty() ? "" : days.back()}, {"score", score}, {"share", share}, {"allocation", al}, {"record", rec},
                                        {"total", total}, {"currency", mcur}, {"slots", slotsJ},
                                        {"next", trades}, {"amount", total / trades}, {"chosen", chosen}, {"annual", annual}, {"auto", {{"annual", aAll}, {"cumulative", all.cum}, {"sharpe", shAll}}},
                                        {"expected", expectedJ}, {"learnt", variants.size() > 1 ? ojson{{"settings", chosenV.label}, {"params", chosenV.params}} : ojson()}}
                                      .dump(1));
  ojson rj;
  if (tryOJson("report/ofm.json", rj)) {  // the page's report carries the expected return, the budget and the edge
    rj["expected"] = expectedJ;
    rj["budget"] = {{"total", total}, {"trades", trades}, {"amount", total / trades}, {"share", share}, {"currency", mcur}};
    for (const char* k : {"full", "split", "at"})
      if (book["budget"].contains(k)) rj["budget"][k] = book["budget"][k];
    const ojson report = rj.value("orders", ojson::array());
    rj["orders"] = deskOrders(report, book.value("orders", ojson::array()), total);
    if (book.contains("unfunded")) rj["unfunded"] = deskOrders(report, book["unfunded"], money);  // the page funds them as the bridge does
    writeFile("report/ofm.json", rj.dump());
  }
  std::cout << "strategies: " << market << " live " << s["name"].get<std::string>() << " (budget " << g(total) << ", " << trades << " trades of " << g(total / trades) << "): " << describe << (variants.size() > 1 ? ", learnt: " + chosenV.label : std::string()) << "\n";
  std::cout << readFile("report/ofm.txt");
  {
    ojson ps = s.value("params", ojson::object());  // the live params with the settings learnt for the next session
    for (auto it = chosenV.params.begin(); it != chosenV.params.end(); ++it) ps[it.key()] = it.value();
    index["strategies"].push_back(entry({{"budget", {{"total", total}, {"trades", trades}, {"amount", total / trades}}}, {"params", ps}}));
  }
  writeFile("report/strategies.json", index.dump(1));
  return 0;
}

// ofm_scan split --market UK [--config config/markets.json] [--fx data/futures.csv]: the account's split made again at
// publishing, on every market's newest published record (web/data/budget-*.json as main holds them now) and this scan's
// own (report/budget.json), stamped now: into the market's book (data/eoddata/orders/<MARKET>.json, when published), the
// page's report (report/ofm.json) and its budget (report/budget.json). The scan's publishing runs it after every fetch of
// main, so the scan that publishes last has seen every market's newest record, and its split, the newest, is the one the
// bridge and the page size every market on. Before (19 Dec), each scan split the money on the records as they were when
// it started: the US's, started before APAC's had finished, gave APAC 10% on APAC's record of the day before.
int cmdSplit(const std::vector<std::string>& a) {
  const std::string market = opt(a, "market"), configPath = opt(a, "config", "config/markets.json"), fxPath = opt(a, "fx", "data/futures.csv");
  if (market.empty()) die("--market");
  const ojson config = readOJson(configPath);
  if (!config["markets"].contains(market)) die(market + ": not in " + configPath);
  const ojson acc = config.value("account", ojson::object());
  const auto rates = fxRates(fxPath);
  const double daily = dailyOf(acc, rates);
  const std::string mcur = CURRENCY.at(market);
  ojson own;
  if (!(daily > 0) || !rates.count(mcur) || !tryOJson("report/budget.json", own)) {
    std::cout << "split: " << market << ": no limit, rate or budget: none made\n";
    return 0;
  }
  const Split sp = splitOf(config, market, plus(recordOf(own.value("record", ojson::object())), closeOf(market, true)), daily, rates, acc.value("paper", false));
  double share = sp.share, total = daily * share * rates.at(mcur);
  if (total < MIN_ORDER) total = 0.0, share = 0.0;  // less than one order is no money, as in the scan
  ojson al = ojson::object();
  for (const auto& [m, v] : sp.alloc) al[m] = v;
  const double next = std::max(1.0, own.value("next", 1.0));
  own["share"] = share, own["total"] = total, own["amount"] = total / next, own["allocation"] = al;
  writeFile("report/budget.json", own.dump(1));
  ojson stamp = ojson::object();
  stampSplit(stamp, sp);
  const auto restamp = [&](const std::string& path) {  // a file's budget: this market's money and the split, now
    ojson j;
    if (!tryOJson(path, j)) return;
    ojson& b = j["budget"];
    const double trades = std::max(1.0, b.value("trades", 1.0));
    b["share"] = share, b["total"] = total, b["amount"] = total / trades;
    for (auto it = stamp.begin(); it != stamp.end(); ++it) b[it.key()] = it.value();
    writeFile(path, j.dump());
  };
  restamp("data/eoddata/orders/" + market + ".json");
  restamp("report/ofm.json");
  std::vector<std::pair<std::string, double>> sorted(sp.alloc.begin(), sp.alloc.end());
  std::stable_sort(sorted.begin(), sorted.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
  std::string each;
  for (const auto& [m, v] : sorted) each += (each.empty() ? "" : ", ") + m + " " + f("%.1f%%", 100 * v);
  std::cout << sp.moved << "\n";
  if (!sp.edges.empty()) std::cout << "budget:   more than the floor only on a record's edge: " << sp.edges << "\n";
  std::cout << "split: " << market << " at publishing, on every market's newest record (" << stamp.value("at", std::string("-")) << "): " << each << "; " << market << " "
            << thousands(total) << " " << mcur << "\n";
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

int cmdLive(const std::vector<std::string>& a) {
  if (a.size() < 2) die("live STORE [--results]");
  const std::string bridge = a[1] + "/bridge";
  const std::vector<std::string> markets{"UK", "EU", "US", "APAC", "INDEX"};
  const std::string since = addDays(today(), -live::kDays);
  live::Ranges ranges;  // this month's daily bars and those of the first day judged
  for (const auto& m : markets)
    for (const auto& month : std::set<std::string>{since.substr(0, 7), today().substr(0, 7)}) {
      std::ifstream bars(a[1] + "/ibkr/" + m + "/daily/" + month + ".csv");
      live::addBars(ranges, m, bars);
    }
  const auto real = live::real(jsonLines(readOJson(bridge + "/state.json").at("files").at("history.jsonl").get<std::string>()), since, ranges);
  int faults = 0;
  for (const auto& m : markets) {
    const ojson st = readOJson(bridge + "/cloud/" + m + "/state.json");
    const std::string fault = live::checksFault(st, std::time(nullptr));
    const auto r = real.find(m);
    const bool losing = r != real.end() && r->second.losing();
    const ojson ck = st.contains("checks") && st["checks"].is_object() ? st["checks"] : ojson::object();
    std::cout << m << ": " << ck.value("count", 0) << " checks on " << ck.value("day", "no day") << ", " << ck.value("searched", 0) << " new shares searched"
              << (fault.empty() ? "" : "; FAULT: " + fault) << "; the last " << live::kDays << " days: " << (r == real.end() ? "no trade closed" : r->second.text()) << (losing ? "; LOSING" : "") << "\n";
    faults += !fault.empty() + (losing && flag(a, "results"));
  }
  return faults ? 1 : 0;
}

// What the near-close buys and the night trades are made on: the market's money on their test's record (added to the
// market's own, report/budget.json: the account's split), and each market's costs as IBKR charges the account.
struct Evening {
  std::string market, store;
  ojson config = readOJson("config/markets.json"), acc = config.value("account", ojson::object());
  std::map<std::string, double> rates = fxRates("data/futures.csv");
  double daily = dailyOf(acc, rates);
  Record ordinary;
  bool tiered = false;
  Evening(std::string m, std::string s) : market(std::move(m)), store(std::move(s)) {
    ojson budget = ojson::object(), desk = ojson::object();
    if (tryOJson("report/budget.json", budget)) ordinary = recordOf(budget.value("record", ojson::object()));
    // IBKR's commission plan as the account's own fills show it (the bridge's state: bridge::pricing); not known: the dearer, fixed
    tiered = tryOJson(store + "/bridge/cloud/US/state.json", desk) && desk.is_object() && desk.value("pricing", std::string()) == "tiered";
  }
  double most() const { return mostOf(acc, daily) * rate(); }
  double rate() const { return rates.count(CURRENCY.at(market)) ? rates.at(CURRENCY.at(market)) : 0.0; }
  double money(const std::map<int, double>& test, double none) const {  // `none`: when the market has none
    Record r = ordinary;
    for (const auto& [d, x] : test) r[near::dateOf(d)] += x;
    const double own = daily * splitOf(config, market, r, daily, rates, acc.value("paper", false)).share * rate();
    return own >= MIN_ORDER ? own : none;
  }
  Costs costs(const std::string& m) const {
    return Costs::read(m, tiered, m == "UK" ? "tools/eoddata/aim.txt" : "", store + "/spreads/" + m, m == "EU" || m == "APAC" ? "tools/venues.txt" : "");
  }
};

// near MARKET STORE INTRADAY REPORT: the market's near-close buys (scan/near.hpp) tested on its 5-minute bars at the money
// the account's split gives it on that test and its own record (report/budget.json), learnt again on every market's bars
// and written for the bridge (STORE/orders/<MARKET>-near.json), its test (results only) to REPORT.
int cmdNear(const std::vector<std::string>& a) {
  if (a.size() < 5) die("near MARKET STORE INTRADAY REPORT");
  const std::string market = a[1], store = a[2];
  const Evening e(market, store);
  const ojson setting = e.config["markets"][market].value("near", ojson());
  const near::Book b = near::evening(market, setting.is_object() ? setting.value("under", std::string()) : "", store, a[3], [&](const std::string& m) { return e.costs(m); },
                                     [&](const auto& test) { return std::min(e.money(test, near::kOrder * near::kSlots), e.most() * near::kSlots); });
  writeFile(store + "/orders/" + market + "-near.json", b.json().dump());
  writeFile(a[4], b.test.dump());
  std::printf("near-close: %s after %s: %d bought of %d sessions, %d won, %+.2f%% a trade before costs, %+.2f%% after; %zu shares to rank next\n", market.c_str(), b.asOf.c_str(),
              b.test.value("bought", 0), b.test.value("sessions", 0), b.test.value("won", 0), 100 * b.test.value("before", 0.0), 100 * b.test.value("after", 0.0), b.shares.size());
  return 0;
}

// night MARKET STORE INTRADAY REPORT [PATTERNS]: the market's night trades (scan/night.hpp), each share's nights learnt again and
// tested, by the market's "night" in config/markets.json: its "exchanges" (none: all of them), and "cfd" where IBKR's CFDs
// cost less than the shares (their commission, and the tax on buying); an order the most the account's limits let one
// share have. PATTERNS: the behaviour templates' file, whose shares are picked too. For the bridge:
// STORE/orders/<MARKET>-night.json; its test and the shares to buy, results only, to REPORT.
int cmdNight(const std::vector<std::string>& a) {
  if (a.size() < 5) die("night MARKET STORE INTRADAY REPORT [PATTERNS]");
  const std::string market = a[1], store = a[2];
  const Evening e(market, store);
  const ojson setting = e.config["markets"][market].at("night");
  Costs costs = e.costs(market);
  costs.cfd = setting.value("cfd", false);
  const double most = e.most() >= MIN_ORDER ? e.most() : near::kOrder;
  ojson patterns;
  if (a.size() > 5) tryOJson(a[5], patterns);
  const night::Book b = night::evening(market, setting.value("exchanges", std::vector<std::string>()), store, a[3], costs, most, [&](const auto& test) { return e.money(test, most); }, patterns);
  writeFile(store + "/orders/" + market + "-night.json", b.json().dump());
  ojson report = b.test;
  for (std::size_t i = 0; i < std::min(b.picks.size(), b.slots); ++i) report["picks"].push_back({{"ticker", b.picks[i].ticker}, {"promise", b.picks[i].promise}, {"why", b.picks[i].why}});
  writeFile(a[4], report.dump());
  std::printf("nights: %s after %s: %d bought, %d won, %+.2f%% a night before costs, %+.2f%% after, %+.2f%% on 5-minute prices (%d): %s; the next: %zu of up to %zu%s%s\n", market.c_str(), b.asOf.c_str(), b.test.value("bought", 0), b.test.value("won", 0),
              100 * b.test.value("before", 0.0), 100 * b.test.value("after", 0.0), 100 * b.test["real"].value("after", 0.0), b.test["real"].value("bought", 0), b.test.value("pays", false) ? "it pays" : "it loses", std::min(b.picks.size(), b.slots), b.slots, b.picks.empty() ? "" : ", first ", b.picks.empty() ? "" : b.picks[0].ticker.c_str());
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
      {"UK", {"LSE"}}, {"EU", {"AMS", "PAR", "BRU"}}, {"US", {"NASDAQ", "NYSE"}}, {"APAC", {"ASX", "SGX"}}, {"INDEX", {"FRA", "INDEX", "EUREX"}}};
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
    if (tryOJson(site + "/data/" + lower + ".json", j))
      for (const char* list : {"orders", "unfunded"})  // a market its own scan gave no money keeps its orders apart: the
                                                       // desk places them when the newest split funds it, charts and all
        if (j.contains(list) && j[list].is_array())
          for (const auto& o : j[list])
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
      if (tryOJson(site + "/data/" + lower + ".json", j2))
        for (const char* list : {"orders", "unfunded"})
          if (j2.contains(list) && j2[list].is_array())
            for (const auto& o : j2[list])
              if (o.contains("ticker") && o["ticker"].is_string()) wantRaw.insert(o["ticker"]);
      for (const auto& w : want) wantRaw.insert(w);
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
    // each share's learnt bracket (STORE/levels/<MARKET>.json, the scan's: decided after a day's close, the buy limit,
    // the take-profit and the stop as moves from that close) as prices of the session it works on, the next one: by
    // the session's date (the daily bars' dates)
    std::map<std::string, std::map<std::string, std::array<double, 3>>> lv;  // code -> decision date -> its moves
    if (ojson lj; tryOJson(store + "/levels/" + M + ".json", lj))
      for (auto it = lj.begin(); it != lj.end(); ++it)
        for (const auto& r : it.value())
          if (r.is_array() && r.size() >= 4) {
            std::array<double, 3> x{};
            for (std::size_t q = 0; q < 3; ++q) x[q] = r[q + 1].is_number() ? r[q + 1].get<double>() : NAN;
            lv[code(it.key())][r[0].get<std::string>()] = x;
          }
    std::map<std::string, std::map<std::string, std::array<double, 3>>> bracket;  // code -> session date -> its prices
    for (const auto& [k, b] : bars)
      if (const auto L = lv.find(code(k)); L != lv.end())
        for (std::size_t i = 0; i + 1 < b.size(); ++i)
          if (const auto d = L->second.find(dates[k][i]); d != L->second.end())
            for (std::size_t q = 0; q < 3; ++q) bracket[code(k)][dates[k][i + 1]][q] = (1 + d->second[q]) * b[i][3];
    // a bar's bracket on the chart's scale (moves from the last close), empty where it has none
    const auto withBracket = [&](ojson& row, const std::string& sym, const std::string& session, double last) {
      const auto B = bracket.find(sym);
      if (B == bracket.end()) return;
      const auto d = B->second.find(session);
      if (d == B->second.end()) return;
      for (double x : d->second) row.push_back(std::isfinite(x) && x > 0 ? ojson(r5(x / last - 1)) : ojson());
    };
    // the bridge's record (svr-net/eod: its state's holds-<MARKET>.json): today's bars as its 5-minute checks read
    // them, and each share's working buy limit, take-profit and stop at every check that changed one, by session
    ojson rec = ojson::object();
    if (ojson bs; tryOJson(store + "/bridge/state.json", bs) && bs.contains("files") && bs["files"].is_object()) {
      const auto file = [&](const std::string& name) {
        const auto x = bs["files"].find(name + "-" + M + ".json");
        const ojson was = x != bs["files"].end() && x->is_string() ? ojson::parse(x->get<std::string>(), nullptr, false) : ojson();
        return was.is_object() ? was : ojson::object();
      };
      if (const ojson h = file("holds"); h.contains("intraday") && h["intraday"].is_object()) rec = h["intraday"];
    }
    const auto recOf = [&](const char* k, const std::string& sym) -> const ojson* {  // by the desk's name of the share
      if (!rec.contains(k) || !rec[k].is_object()) return nullptr;
      for (auto it = rec[k].begin(); it != rec[k].end(); ++it)
        if (code(it.key()) == sym) return &it.value();
      return nullptr;
    };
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
        for (std::size_t ei = 0; ei <= dirs.size(); ++ei) {  // its store folder, else (last) the bridge's bars of today alone
          std::map<std::string, ojson> days;  // the newest sessions first found, kept in date order
          if (ei < dirs.size()) {
            const fs::path d = fs::path(intraday) / dirs[ei] / sym;
            if (!fs::exists(d)) continue;
            std::vector<fs::path> months;
            for (const auto& e : fs::directory_iterator(d))
              if (e.path().extension() == ".json") months.push_back(e.path());
            std::sort(months.rbegin(), months.rend());
            for (const auto& mf : months) {
              ojson mj;
              if (!tryOJson(mf.string(), mj) || !mj.contains("days") || !mj["days"].is_object()) continue;
              for (auto it = mj["days"].begin(); it != mj["days"].end(); ++it) days[it.key()] = it.value();
              if (days.size() >= 3) break;
            }
          }
          // the last session as the bridge's checks read it, until the store has as many of its bars ([hh:mm, high, low,
          // close, open])
          if (const ojson* rb = recOf("bars", sym); rb && rb->is_array() && !rb->empty() && rec.contains("day") && rec["day"].is_string() &&
                                                      (!days.count(rec["day"].get<std::string>()) || days[rec["day"].get<std::string>()].size() < rb->size())) {
            ojson t = ojson::array();
            for (const auto& x : *rb)
              if (x.is_array() && x.size() >= 5) t.push_back({x[0], x[2], x[3], x[4], x[1]});
            days[rec["day"].get<std::string>()] = t;
          }
          if (days.empty()) continue;
          while (days.size() > 3) days.erase(days.begin());
          std::vector<std::pair<std::string, std::array<double, 4>>> b;
          std::vector<std::string> sessionOf;  // each bar's session date
          for (const auto& [day, bars5] : days) {
            double prev = 0;
            for (const auto& x : bars5) {
              if (!x.is_array() || x.size() < 4) continue;
              const double h = x[1].get<double>(), l = x[2].get<double>(), c = x[3].get<double>();
              const double o = x.size() > 4 && x[4].is_number() && x[4].get<double>() > 0 ? x[4].get<double>() : prev > 0 ? prev : c;
              b.push_back({day.substr(5) + " " + x[0].get<std::string>(), {o, h, l, c}}), sessionOf.push_back(day);
              prev = c;
            }
          }
          if (b.empty() || !(b.back().second[3] > 0)) continue;
          const double last = b.back().second[3];
          ojson rows = ojson::array();
          for (std::size_t q = 0; q < b.size(); ++q) {
            const auto& [t, v] = b[q];
            ojson row{t, r5(v[0] / last - 1), r5(v[1] / last - 1), r5(v[2] / last - 1), r5(v[3] / last - 1)};
            // the bracket working then: the bridge's levels at its last check by this bar (they step at each check
            // that moved one), else the session's learnt bracket
            const ojson* steps = nullptr;
            if (rec.contains("levels") && rec["levels"].is_object() && rec["levels"].contains(sessionOf[q]))
              for (auto it = rec["levels"][sessionOf[q]].begin(); it != rec["levels"][sessionOf[q]].end(); ++it)
                if (code(it.key()) == sym) steps = &it.value();
            const ojson* at = nullptr;
            if (steps && steps->is_array())
              for (const auto& x : *steps)
                if (x.is_array() && x.size() >= 4 && x[0].is_string() && x[0].get<std::string>() <= t.substr(6)) at = &x;
            if (at) {
              for (std::size_t k = 1; k <= 3; ++k) row.push_back((*at)[k].is_number() && (*at)[k].get<double>() > 0 ? ojson(r5((*at)[k].get<double>() / last - 1)) : ojson());
            } else
              withBracket(row, sym, sessionOf[q], last);  // the bracket working that session
            rows.push_back(row);
          }
          out5[raw] = rows;
          done.insert(sym);
          break;
        }
      }
      writeFile(site + "/store/charts5/" + M + ".json", out5.dump());
      std::cout << "5-minute charts " << M << ": " << out5.size() << " of " << want.size() << " desk shares\n";
    }
    ojson out = ojson::object();
    for (const auto& [k, b] : bars) {
      const double last = b.back()[3];
      if (!(last > 0)) continue;
      ojson rows = ojson::array();
      for (std::size_t i = b.size() > 90 ? b.size() - 90 : 0; i < b.size(); ++i) {
        ojson row{dates[k][i], r5(b[i][0] / last - 1), r5(b[i][1] / last - 1), r5(b[i][2] / last - 1), r5(b[i][3] / last - 1)};
        withBracket(row, code(k), dates[k][i], last);  // the bracket working that session (decided after the close before)
        rows.push_back(row);
      }
      out[k] = rows;
    }
    writeFile(site + "/store/charts/" + M + ".json", out.dump());
    std::cout << "charts " << M << ": " << out.size() << " of " << want.size() << " desk shares\n";
  }
  return 0;
}


// The lead market's move each of its sessions (ofm_strategy --lead), from its daily bars in DAILY (the store's
// ibkr/<LEAD>/daily month files: date,ticker,open,high,low,close,volume): the mean of its shares' moves from their last
// close (each under 20%; a session with at least 30 shares), as a log move, "date,move" a line in OUT. Asia-Pacific's
// lead is the US: its session falls after Sydney's close and before its next open.
//   lead DAILY OUT
int cmdLead(const std::vector<std::string>& a) {
  if (a.size() < 3) die("lead DAILY OUT");
  std::vector<lead::Bar> bars;
  for (const auto& e : fs::directory_iterator(a[1])) {
    if (e.path().extension() != ".csv") continue;
    std::vector<std::vector<std::string>> rows;
    std::istringstream in(readFile(e.path().string()));
    for (std::string l; std::getline(in, l);) rows.push_back(split(l, ','));
    lead::bars(rows, bars);
  }
  std::set<std::string> shares;
  for (const auto& b : bars) shares.insert(std::get<1>(b));
  const auto moves = lead::moves(std::move(bars));
  std::string out = "date,move\n";
  for (const auto& [day, m] : moves) out += day + "," + g(m) + "\n";
  writeFile(a[2], out);
  std::cout << "lead: " << moves.size() << " sessions of " << shares.size() << " shares (" << (moves.empty() ? "none" : moves.begin()->first + " to " + moves.rbegin()->first) << ") in " << a[2] << "\n";
  return 0;
}

// What the daily bars do not say, from the share's 5-minute bars in INTRADAY (<EXCHANGE>/<SYMBOL>/<yyyy-mm>.json), as
// columns added to each day of STOCKS (date,ticker,open,high,low,close,volume), empty where not known:
//   lowfirst     whether its low came before its high (1 low first, 0 high first), so the engine takes a day that
//                reached a stop and a take-profit in their real order
//   entry...     the session from the minute its buys go in (opening::entryMinute): the price then, the high, low and
//                volume after it, which came first (as lowfirst), and the value its first 5-minute bar traded, the most
//                a buy could have filled. In the day's own prices: over the session's first bar's open, times the day's
//                open (a share split since its bars were fetched has its daily bars in the new units).
// STOCKS rewritten in place.
//   lowfirst STOCKS INTRADAY MARKET
int cmdLowFirst(const std::vector<std::string>& a) {
  if (a.size() < 4) die("lowfirst STOCKS INTRADAY MARKET");
  const std::string path = a[1], root = a[2], market = a[3];
  const auto cells = [](const std::string& l) {
    std::vector<std::string> v;
    std::istringstream in(l);
    for (std::string c; std::getline(in, c, ',');) v.push_back(c);
    return v;
  };
  std::istringstream in(readFile(path));
  std::string l;
  std::getline(in, l);
  std::vector<std::vector<std::string>> rows;            // each day's first 7 cells (an earlier run's columns dropped)
  std::map<std::string, std::vector<std::size_t>> of;    // each share's rows: its bars read once, and let go after them
  while (std::getline(in, l)) {
    if (!l.empty() && l.back() == '\r') l.pop_back();
    auto c = cells(l);
    if (c.size() < 7) continue;
    c.resize(7), of[c[1]].push_back(rows.size()), rows.push_back(std::move(c));
  }
  std::vector<std::string> added(rows.size(), ",,,,,,,");
  std::size_t ordered = 0, entries = 0;
  for (const auto& [ticker, mine] : of) {
    const std::string dir = opening::folderOf(root, market, ticker);
    if (dir.empty()) continue;
    const int cut = opening::entryMinute(fs::path(dir).parent_path().filename().string());
    const auto days = opening::loadBars(dir);
    for (const std::size_t k : mine) {
      const auto d = days.find(rows[k][0].substr(0, 10));
      if (d == days.end() || d->second.empty()) continue;
      const auto& v = d->second;
      const auto [lo, hi] = std::pair{std::min_element(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.l < y.l; }),
                                      std::max_element(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.h < y.h; })};
      std::string s = "," + std::string(lo < hi ? "1" : hi < lo ? "0" : "");
      ordered += lo != hi;
      const auto r = opening::rest(v, cut);
      const double u = v[0].o > 0 ? std::atof(rows[k][2].c_str()) / v[0].o : 0;
      if (r.ok && u > 0) {
        s += "," + f("%.8g", r.open * u) + "," + f("%.8g", r.high * u) + "," + f("%.8g", r.low * u) + "," + f("%.8g", r.part * std::atof(rows[k][6].c_str())) + "," +
             (r.order > 0 ? "0" : r.order < 0 ? "1" : "") + "," + f("%.6g", r.first);
        ++entries;
      } else {
        s += ",,,,,,";
      }
      added[k] = s;
    }
  }
  std::string out = "date,ticker,open,high,low,close,volume,lowfirst,entry,entryhigh,entrylow,entryvolume,entryfirst,entryvalue\n";
  for (std::size_t k = 0; k < rows.size(); ++k) {
    for (std::size_t c = 0; c < 7; ++c) out += (c ? "," : "") + rows[k][c];
    out += added[k] + "\n";
  }
  writeFile(path, out);
  const double n = double(std::max<std::size_t>(1, rows.size()));
  std::printf("lowfirst %s: of %zu days, %zu with their real order (%.0f%%) and %zu with the price their buys go in at (%.0f%%), from the 5-minute bars\n", market.c_str(), rows.size(),
              ordered, 100 * double(ordered) / n, entries, 100 * double(entries) / n);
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
  {  // the checks run the evening's model: its parameters and back end, then the run's arguments
    const auto a = checksArgs({"ofm_strategy", "--backend", "threads", "--param", "hold=2", "--param", "groups=4"}, {"--costs", "UK", "--capital", "2683"});
    const std::vector<std::string> want{"--backend", "threads", "--param", "hold=2", "--param", "groups=4", "--costs", "UK", "--capital", "2683"};
    check(a == want, "the checks' arguments are not the evening's model");
  }
  {  // the lead's moves: each session's mean move from the shares' last closes (a move of 20% or more left out, a session
     // with under 30 shares none), from every month file, a bar twice counted once
    const fs::path dir = fs::temp_directory_path() / ("ofm-lead-test-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::string nov = "date,ticker,open,high,low,close,volume\n", dec = nov;
    for (int k = 0; k < 40; ++k) {
      const std::string t = "S" + std::to_string(k), up = k == 0 ? "150" : "102";  // S0 jumps 50%: left out
      nov += "2026-11-30," + t + ",1,1,1,100,1\n";
      dec += "2026-12-01," + t + ",1,1,1," + up + ",1\n" + "2026-12-01," + t + ",1,1,1," + up + ",1\n";
      if (k < 20) dec += "2026-12-02," + t + ",1,1,1,103,1\n";  // 20 shares: too few
    }
    writeFile((dir / "2026-11.csv").string(), nov), writeFile((dir / "2026-12.csv").string(), dec);
    cmdLead({"lead", dir.string(), (dir / "lead.csv").string()});
    check(readFile((dir / "lead.csv").string()) == "date,move\n2026-12-01," + g(std::log1p(0.02)) + "\n",
          "the lead's moves: not the mean move of the shares it counts, or a jump, a thin session or a twice-counted bar in it");
    fs::remove_all(dir);
  }
  {  // a session from its entry: the UK's 08:05 bar's open, the high, low and volume from it on, in the daily bar's own
     // units (a 2 for 1 split since: half the 5-minute bars'); no trade at 08:05: a price, nothing filled; no bars: empty
    const fs::path dir = fs::temp_directory_path() / ("ofm-entry-test-" + std::to_string(::getpid()));
    fs::create_directories(dir / "LSE" / "AAA");
    writeFile((dir / "LSE" / "AAA" / "2026-12.json").string(),
              R"({"days":{"2026-12-01":[["08:00",12,10,11,10,50],["08:05",11,9,10,11,30],["08:10",13,10,12,10,20]],"2026-12-02":[["08:00",10,10,10,10,60],["08:10",12,8,9,9,40]]}})");
    const std::string daily = "date,ticker,open,high,low,close,volume\n2026-12-01,AAA,5,6.5,4.5,6,1000\n2026-12-02,AAA,10,12,8,9,100\n2026-12-03,AAA,9,9,9,9,1\n";
    writeFile((dir / "s.csv").string(), daily);
    cmdLowFirst({"lowfirst", (dir / "s.csv").string(), dir.string(), "UK"});
    check(readFile((dir / "s.csv").string()) ==
              "date,ticker,open,high,low,close,volume,lowfirst,entry,entryhigh,entrylow,entryvolume,entryfirst,entryvalue\n"
              "2026-12-01,AAA,5,6.5,4.5,6,1000,1,5.5,6.5,4.5,500,1,300\n2026-12-02,AAA,10,12,8,9,100,,9,12,8,40,,0\n2026-12-03,AAA,9,9,9,9,1,,,,,,,\n",
          "a session from its entry: not its price, range, volume, order or first bar's value: " + readFile((dir / "s.csv").string()));
    fs::remove_all(dir);
  }
  {  // the checks' daily bars a month a file in the store and back: the bridge's file the scan's byte for byte
    const fs::path dir = fs::temp_directory_path() / ("ofm-months-test-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string body = "date,ticker,close\n2026-11-27,AAA,1\n2026-11-30,AAA,2\n2026-11-30,BBB,3\n2026-12-01,AAA,4\n2027-01-04,AAA,5\n";
    writeFile((dir / "stocks.csv").string(), body);
    months::split(dir / "stocks.csv", dir / "csv");
    std::size_t files = 0;
    for (const auto& e : fs::directory_iterator(dir / "csv")) files += e.path().extension() == ".csv";
    const std::string dec = readFile((dir / "csv" / "2026-12.csv").string());
    months::join(dir / "csv");
    check(files == 3 && dec == "date,ticker,close\n2026-12-01,AAA,4\n" && readFile((dir / "csv").string()) == body,
          "the checks' daily bars a month a file: not one file a month with its header, or not the same file put together again");
    writeFile((dir / "bad.csv").string(), "date,ticker,close\n2026-12-01,AAA,1\n2026-11-30,AAA,2\n");
    bool threw = false;
    try {
      months::split(dir / "bad.csv", dir / "bad");
    } catch (const std::exception&) {
      threw = true;
    }
    check(threw, "the checks' daily bars a month a file: rows out of their dates' order not refused");
    fs::remove_all(dir);
  }
  {  // the replays' check learning: the sessions no replay reaches let go, every other file kept
    const fs::path dir = fs::temp_directory_path() / ("ofm-checks-test-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    for (const char* f : {"a/2026-01-30.bin", "a/2026-02-02.bin", "b/2026-03-02.bin"}) fs::create_directories((dir / f).parent_path()), writeFile((dir / f).string(), "12345678");
    const auto [kept, gone] = pruneChecks(dir, "2026-02-02");
    check(gone == 1 && kept == 16 && !fs::exists(dir / "a/2026-01-30.bin") && fs::exists(dir / "a/2026-02-02.bin") && fs::exists(dir / "b/2026-03-02.bin"),
          "the checks' learning: a session before the replays not let go, or one they reach let go");
    fs::remove_all(dir);
  }
  auto w = allocate(rec, 0.5, 0, 60, 250);
  double sum = 0, mx = 0;
  for (const auto& [m, v] : w) sum += v, mx = std::max(mx, v);
  check(w["APAC"] == 0, "a market with no edge got money");
  check(std::fabs(sum - 1) < 1e-9, "the shares do not add up to the limit");
  check(mx <= 0.5 + 1e-9, "a market over the cap");
  check(w["US"] > w["UK"] && w["US"] > w["EU"], "the independent market did not get more than the two that move together");
  auto wp = allocate(rec, 0.5, 0.05, 60, 250);
  double mn = 1, sp = 0;
  for (const auto& [m, v] : wp) mn = std::min(mn, v), sp += v;
  check(mn >= 0.05 - 1e-9 && std::fabs(sp - 1) < 1e-9, "the paper floor");
  Record neg;
  for (const auto& d : days) neg[d] = -0.001;
  check(allocate({{"UK", neg}}, 0.5, 0, 60, 250)["UK"] == 0.0, "no edge anywhere: nothing");
  auto one = allocate({{"INDEX", rec["US"]}, {"UK", rec["APAC"]}, {"EU", rec["APAC"]}}, 0.5, 0.05, 60, 250);
  check(std::fabs(one["INDEX"] - 0.5) < 1e-9 && std::fabs(one["UK"] - 0.05) < 1e-9, "the floors came out of the capped market, not the unused limit");
  // the most recent days count most
  Record late, early;
  for (std::size_t k = 0; k < days.size(); ++k) late[days[k]] = (k >= 190 ? 0.004 : -0.001) + 0.004 * z(rng);
  for (std::size_t k = 0; k < days.size(); ++k) early[days[k]] = late[days[249 - k]];
  auto wl = allocate({{"UK", late}, {"EU", early}}, 1.0, 0, 60, 250);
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
  const Choice c = choose(series, 250, 60, 2);
  check(c.next == 5 && c.days.size() == days.size() - 60 && c.days.front() == days[60], "the walk-forward choice: its record from its first choice");
  check(std::count(c.picks.begin(), c.picks.end(), 2) == 0, "the walk-forward choice: the start (the losing one) not in its record");
  const Choice unchosen = choose(series, 250, days.size() + 1, 2);
  check(unchosen.days.empty() && unchosen.next == 2, "the walk-forward choice: no record yet: the start next");
  std::map<int, Record> idle{{0, {}}, {1, {}}, {2, {}}};
  for (auto& [k, r] : idle)
    for (const auto& d : days) r[d] = 0;
  const Choice kept = choose(idle, 250, 60, 1);
  check(kept.next == 1 && std::count(kept.picks.begin(), kept.picks.end(), 1) == long(kept.picks.size()), "the walk-forward choice: no trade all year: the one in use kept");
  check(shrunk({0.01, -0.01, 0.01, -0.01}) == 0.0, "a mean of no significance not shrunk to 0");
  {  // the rules: each a whole split within the cap; equal: the same to every market that gains; the learnt rule the one
     // whose walk-forward splits grew most
    for (Rule r : {Rule::Equal, Rule::InverseVariance, Rule::MeanOverVariance}) {
      double t = 0, top = 0;
      for (const auto& [m, v] : allocate(rec, 0.5, 0, 60, 250, nullptr, r)) t += v, top = std::max(top, v);
      check(std::fabs(t - 1) < 1e-9 && top <= 0.5 + 1e-9, std::string("the rule ") + ruleName(r) + ": not a whole split within the cap");
    }
    const auto eq = allocate(rec, 1.0, 0, 60, 250, nullptr, Rule::Equal);
    check(eq.at("APAC") == 0 && std::fabs(eq.at("UK") - 1.0 / 3) < 1e-9 && std::fabs(eq.at("US") - 1.0 / 3) < 1e-9, "equal among the markets that gain");
    const LearntSplit ls = learntSplit(rec, 0.5, 0, nullptr);
    double most = -1e300;
    for (const auto& [r, gr] : ls.growth) most = std::max(most, gr);
    const auto used = std::find_if(ls.growth.begin(), ls.growth.end(), [&](const auto& x) { return x.first == ls.rule; });
    check(ls.growth.size() == 4 && used != ls.growth.end() && used->second == most && ls.days == days.size() - 2, "the split's rule learnt walk-forward");
    {  // the split: the rules' splits weighted by their walk-forward wealth (weights summing to 1, the best the heaviest)
      double sw = 0, wsum = 0;
      std::size_t heaviest = 0;
      for (std::size_t r = 0; r < ls.weight.size(); ++r) sw += ls.weight[r], heaviest = ls.weight[r] > ls.weight[heaviest] ? r : heaviest;
      std::map<std::string, double> mix;
      const std::vector<Rule> rules{Rule::MeanVariance, Rule::Equal, Rule::InverseVariance, Rule::MeanOverVariance};
      for (std::size_t r = 0; r < rules.size(); ++r)
        for (const auto& [m, v] : allocate(rec, 0.5, 0, HALF_LIFE, SPLIT_WINDOW, nullptr, rules[r])) mix[m] += ls.weight[r] * v;
      bool same = mix.size() == ls.w.size();
      for (const auto& [m, v] : mix) same = same && std::fabs(ls.w.at(m) - v) < 1e-12, wsum += v;
      check(std::fabs(sw - 1) < 1e-12 && rules[heaviest] == ls.rule && same && wsum <= 1 + 1e-9, "the split: the rules weighted by the wealth each made");
    }
  }
  {  // the split across scans: its noise from the records' own error; moved by the evidence (steady under noise,
     // following a real change), never more than the whole
    const auto t0 = std::chrono::steady_clock::now();
    const LearntSplit base = learntSplit(rec, 0.5, 0, nullptr);
    const auto noise = splitNoise(rec, 0.5, 0, nullptr, base.w);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    bool some = false;
    for (const auto& [m, v] : noise) some = some || v > 0;
    check(some && noise.size() == base.w.size(), "the split's noise: none measured");
    std::mt19937_64 g(7);
    std::normal_distribution<double> e(0, 1);
    std::map<std::string, SplitState> st;
    double rawMove = 0, filtMove = 0, prevRaw = 0.3, prevFilt = 0.3;
    for (int k = 0; k < 40; ++k) {  // a steady 30% measured with 8 points of noise
      const double r = 0.3 + 0.08 * e(g);
      const auto fw = filterSplit({{"UK", r}, {"EU", 0.2}}, {{"UK", 0.0064}, {"EU", 0.0064}}, st);
      if (k) rawMove += std::fabs(r - prevRaw), filtMove += std::fabs(fw.at("UK") - prevFilt);
      prevRaw = r, prevFilt = fw.at("UK");
    }
    check(filtMove < rawMove / 3 && std::fabs(prevFilt - 0.3) < 0.05, "the split's filter: steady under noise");
    double last = 0;
    for (int k = 0; k < 40; ++k) last = filterSplit({{"UK", 0.45}, {"EU", 0.2}}, {{"UK", 0.0064}, {"EU", 0.0064}}, st).at("UK");  // a real change
    check(last > 0.4, "the split's filter: follows a real change");
    std::map<std::string, SplitState> full;
    const auto w2 = filterSplit({{"UK", 0.5}, {"EU", 0.5}, {"US", 0.4}}, {}, full);
    double t = 0;
    for (const auto& [m, v] : w2) t += v;
    check(std::fabs(t - 1) < 1e-9, "the split's filter: never more than the whole");
    std::cout << "the split across scans: each scan's noise from the records' own error (" << f("%.1f", secs) << " s), the shares moved by the evidence: steady under noise (moved "
              << f("%.0f%%", 100 * filtMove / rawMove) << " of the scans' moves), following a real change; OK\n";
  }
  {  // the split on evidence
    {  // fund_t: more than the floor only on a record's edge, and only while it still gains
      Record steady, faded, flat;
      std::mt19937 gen7(7);
      std::normal_distribution<double> noise(0.0, 0.01);
      for (int i = 0; i < 250; ++i) {
        char d[16];
        std::snprintf(d, sizeof d, "2026-%02d-%02d", 1 + i / 28, 1 + i % 28);
        steady[d] = 0.0015 + noise(gen7), faded[d] = (i < 130 ? 0.004 : -0.0015) + noise(gen7), flat[d] = noise(gen7);
      }
      std::string why;
      check(edgeShown(steady, 1.0, &why) && !edgeShown(faded, 1.0) && !edgeShown(flat, 1.0) && !edgeShown(Record{{"2026-01-01", 0.01}}, 1.0),
            "more than the floor only on a record's edge (" + why + "), none once it has gone or without one");
    }
    {  // the split made again at publishing (split), on every market's newest published record, stamped now: a record
       // published since the scan began moves it (19 Dec: the US's split gave APAC 10% on APAC's record of the day before)
      const fs::path sd = fs::temp_directory_path() / "ofm_scan_split", home = fs::current_path();
      fs::remove_all(sd);
      for (const char* d : {"web/data", "report", "data/eoddata/orders"}) fs::create_directories(sd / d);
      fs::current_path(sd);
      writeFile("config.json", R"({"markets": {"UK": {}, "EU": {}}, "account": {"daily_max": 20000, "currency": "EUR", "paper": true, "paper_floor": 0, "market_cap": 1}})");
      writeFile("fx.csv", "date,ticker,open,high,low,close\n2026-12-18,FOREX:EURGBP,0.85,0.85,0.85,0.85\n");
      const auto recJ = [](const Record& r) {
        ojson j = ojson::object();
        for (const auto& [d, v] : r) j[d] = v;
        return j;
      };
      writeFile("report/budget.json", ojson{{"market", "UK"}, {"date", today()}, {"record", recJ(rec["UK"])}, {"next", 2}}.dump());
      writeFile("report/ofm.json", ojson{{"budget", {{"trades", 2}}}}.dump());
      writeFile("data/eoddata/orders/UK.json", ojson{{"orders", ojson::array()}, {"budget", {{"full", 17000.0}, {"trades", 2}, {"split", {{"UK", 0.5}, {"EU", 0.5}}}, {"at", "2026-01-01T00:00:00Z"}}}}.dump());
      std::string said;  // the newest publishing's words
      const auto splitWith = [&](const Record& eu) {  // EU's record as main holds it when the publishing runs
        writeFile("web/data/budget-eu.json", ojson{{"market", "EU"}, {"date", today()}, {"record", recJ(eu)}}.dump());
        std::ostringstream s;
        auto* out = std::cout.rdbuf(s.rdbuf());
        cmdSplit({"split", "--market", "UK", "--config", "config.json", "--fx", "fx.csv"});
        std::cout.rdbuf(out);
        said = s.str();
        return readOJson("data/eoddata/orders/UK.json")["budget"];
      };
      const ojson edge = splitWith(rec["EU"]), gone = splitWith(rec["APAC"]);  // EU's newest record: an edge, then none
      const ojson budgetJ = readOJson("report/budget.json"), page = readOJson("report/ofm.json")["budget"];
      writeFile("config.json", R"({"markets": {"UK": {}, "EU": {}}, "account": {"daily_max": 20000, "currency": "EUR", "paper": true, "paper_floor": 0.05, "market_cap": 1, "fund_t": 1}})");
      const ojson edgeB = splitWith(rec["EU"]), floorB = splitWith(Record{});  // EU's newest record an edge, then without one
      const bool carried = said.find("from the newest published one") != std::string::npos;
      writeFile("config.json", R"({"markets": {"UK": {}, "EU": {}}, "account": {"daily_max": 20000, "currency": "EUR", "paper": true, "paper_floor": 0.05, "market_cap": 0.6, "fund_t": 1}})");
      const ojson capB = splitWith(rec["APAC"]);  // the cap changed: the filter's state, learnt under the old one, not carried
      const bool fresh_ = said.find("(no earlier state)") != std::string::npos;
      fs::current_path(home);
      fs::remove_all(sd);
      const double e1 = edge["split"].value("EU", 0.0), e2 = gone["split"].value("EU", 0.0);
      check(e1 > 0.2 && e2 < e1 - 0.1 && edge.value("at", "") > "2026-01-01T00:00:00Z" && gone.contains("filter") && std::fabs(budgetJ["allocation"].value("UK", 0.0) - gone["split"].value("UK", -1.0)) < 1e-12 &&
                page["split"] == gone["split"] && page["at"] == gone["at"] && std::fabs(gone.value("total", 0.0) - 17000.0 * budgetJ.value("share", 0.0)) < 1e-6,
            "the split made again at publishing, on every market's newest record: EU " + f("%.0f%%", 100 * e1) + " on its record with an edge, " + f("%.0f%%", 100 * e2) +
                " once its newest has none; the book, the page and the budget alike");
      const double fe = floorB["split"].value("EU", 0.0), fu = floorB["split"].value("UK", 0.0);
      check(edgeB["split"].value("EU", 0.0) > fe + 0.05 && fe >= 0.05 - 1e-12 && fu >= 0.05 - 1e-12 && fe + fu <= 1 + 1e-12,
            "the split by evidence: EU " + f("%.0f%%", 100 * edgeB["split"].value("EU", 0.0)) + " on its edge, moving to its floor without one (" + f("%.0f%%", 100 * fe) + "; UK " + f("%.0f%%", 100 * fu) + ")");
      check(carried && fresh_ && std::fabs(floorB.value("splitCap", 0.0) - 1.0) < 1e-12 && std::fabs(capB.value("splitCap", 0.0) - 0.6) < 1e-12 && capB["split"].value("UK", 1.0) <= 0.6 + 1e-12,
            "the split's filter carried under the same cap and started afresh at a new one (UK " + f("%.0f%%", 100 * capB["split"].value("UK", 0.0)) + " at a cap of 60%)");
    }
    {  // each market's learnt settings: the ones in use and a step either way, other settings the next night; none without learn
      const ojson live = ojson::parse(R"({"params": {"a": 2, "b": 0.1, "c": 1, "d": 8, "e": 3}, "learn": {"a": [1, 5], "b": [0.05, 0.4], "c": [0, 1], "d": [1, 8], "e": [1, 5]}})");
      const auto said = [&](const ojson& inUse, long night) {
        std::string all;
        for (const auto& v : learnVariants(live, inUse, night, "T")) all += (all.empty() ? "" : "; ") + v.label;
        return all;
      };
      const auto none = learnVariants(ojson::parse(R"({"params": {"hold": 2}})"), ojson(), 0, "T");
      check(none.size() == 1 && none[0].label.empty() && none[0].args.empty(), "no settings to learn: the live ones alone");
      check(said(ojson(), 0) == "a=2,b=0.1,c=1,d=8,e=3; a=1,b=0.1,c=1,d=8,e=3; a=4,b=0.1,c=1,d=8,e=3; a=2,b=0.05,c=1,d=8,e=3; a=2,b=0.2,c=1,d=8,e=3; a=2,b=0.1,c=0,d=8,e=3",
            "the first night's settings: " + said(ojson(), 0));
      check(said(ojson::parse(R"({"a": 4, "d": 99})"), 1) == "a=4,b=0.1,c=1,d=8,e=3; a=4,b=0.1,c=1,d=4,e=3; a=4,b=0.1,c=1,d=8,e=2; a=4,b=0.1,c=1,d=8,e=5; a=2,b=0.1,c=1,d=8,e=3; a=5,b=0.1,c=1,d=8,e=3",
            "the next night's, from the ones chosen, inside their ranges: " + said(ojson::parse(R"({"a": 4, "d": 99})"), 1));
      const auto vs = learnVariants(live, ojson(), 0, "T");
      check(vs[1].args == std::vector<std::string>{"--param", "a=1", "--param", "b=0.1", "--param", "c=1", "--param", "d=8", "--param", "e=3"} && vs[1].params.value("a", 0.0) == 1,
            "a night's run: its settings as the engine takes them");
    }
    const Record r = recordOf(ojson::parse(R"({"2026-06-05": 0.01, "2026-06-08": null, "2026-06-09": -0.002})"));
    check(r.size() == 2 && r.at("2026-06-05") == 0.01 && !r.count("2026-06-08"), "a published record's day without a number left out");
  }
  std::cout << "allocate: the split's rules (mean-variance, equal, inverse variance, mean over variance), the rule learnt walk-forward, no money without an edge, capped, floored on paper; the recent days count most, the last "
            << SPLIT_WINDOW << " sessions only; more than the floor only on an edge; the walk-forward choice; each market's learnt settings, from those in use a step either way; OK\n";
  {  // the live check: an open market's 5-minute checks and its real trades
    const auto state = [](const char* checks) {
      return ojson::parse(std::string(R"({"sessions":[{"day":"2026-12-29","opens":"2026-12-29T08:00:00Z","closes":"2026-12-29T16:30:00Z"}],"checks":)") + checks + "}");
    };
    const auto at = [&](const char* checks, const char* now) { return live::checksFault(state(checks), live::utc(now)); };
    const char* good = R"({"day":"2026-12-29","count":9,"last":"2026-12-29T09:00:00Z","ok":true,"searched":300,"fault":""})";
    const char* blind = R"({"day":"2026-12-29","count":9,"last":"2026-12-29T09:00:00Z","ok":true,"searched":0,"fault":"no new share searched in 9 checks today"})";
    check(at(good, "2026-12-29T09:04:00Z").empty() && at("null", "2026-12-29T08:30:00Z").empty() && at("null", "2026-12-29T17:00:00Z").empty(), "live: checks that search, a session just open or closed: no fault");
    check(at(blind, "2026-12-29T09:04:00Z") == "no new share searched in 9 checks today" && at("null", "2026-12-29T08:50:00Z") == "no 5-minute check today, 50 minutes after the open" &&
              at(good, "2026-12-29T09:30:00Z") == "no 5-minute check for 30 minutes",
          "live: checks that search nothing, none today, or stopped: said");
    std::vector<ojson> records;
    for (int d = 21; d < 27; ++d)
      records.push_back(ojson::parse(R"({"kind":"result","market":"US","date":"2026-12-)" + std::to_string(d) +
                                  R"(","fills":[{"side":"BOT","ticker":"A","pnl":null},{"side":"SLD","ticker":"A","pnl":-3,"currency":"USD"},{"side":"SLD","ticker":"A","pnl":1,"currency":"USD"}]})"));
    records.push_back(ojson::parse(R"({"kind":"result","market":"UK","date":"2026-12-21","trades":[{"ticker":"B","sold":4,"pnl":2.5,"currency":"GBP"},{"ticker":"C","sold":0,"pnl":-1,"currency":"GBP"}],"fills":[]})"));
    records.push_back(records.back());  // the day reported again
    check(live::real(records, "2026-12-20").at("UK").text() == "1 trades closed, 1 won, +2.50 GBP after costs", "live: a record without each sale's profit: its trades', a day reported twice counted once");
    const auto lost = live::real(records, "2026-12-22"), few = live::real(records, "2026-12-23");
    std::istringstream bars("date,ticker,open,high,low,close,volume\n2026-12-24,NYSE:S,105,107.7,104.2,105.7,1\n2026-12-28,S,105,106.6,102,102.6,1\n2026-12-28,T,10,11,9,10,1\n");
    live::Ranges ranges;
    live::addBars(ranges, "US", bars);
    const std::vector<ojson> paper{ojson::parse(R"({"kind":"result","market":"US","date":"2026-12-24","trades":[{"ticker":"S","bought":8,"buy":102.5,"sold":0,"sell":null,"pnl":0,"currency":"USD"}],"fills":[]})"),
                                   ojson::parse(R"({"kind":"result","market":"US","date":"2026-12-28","fills":[{"side":"SLD","ticker":"S","price":105,"pnl":20,"currency":"USD"},{"side":"SLD","ticker":"T","price":11.5,"pnl":9,"currency":"USD"},{"side":"SLD","ticker":"T","price":10.5,"pnl":-2,"currency":"USD"}]})")};
    const auto counted = live::real(paper, "2026-12-27", ranges).at("US");
    check(counted.total() == -2 && counted.apart.size() == 2 && counted.apartPnl == 29 &&
              counted.text() == "1 trades closed, 0 won, -2.00 USD after costs (2 more, +29.00, at prices the session never reached: not counted)",
          "live: a paper fill outside its day's range, or the sale of one, counted apart: " + counted.text());
    check(lost.at("US").losing() && lost.at("US").text() == "5 trades closed, 0 won, -10.00 USD after costs" && !few.at("US").losing(), "live: a market losing on its real trades: said; too few: not judged");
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
  {  // the split's idle shares
    const auto moved = moveIdle({{"UK", 0.5}, {"EU", 0.3}, {"US", 0.01}, {"INDEX", 0.19}}, {{"US", 0.05}, {"UK", 0.05}, {"EU", 0.05}, {"INDEX", 0.03}});
    check(moved.at("US") == 0.0 && std::fabs(moved.at("UK") + moved.at("EU") + moved.at("INDEX") - 1.0) < 1e-12 && std::fabs(moved.at("UK") / moved.at("EU") - 0.5 / 0.3) < 1e-9,
          "split: a share too small for one order a slot given to the others in proportion");
    std::cout << "split: a share too small for its book given to the others; OK\n";
  }
  {  // the groups from the data: two pairs that move alike apart from the common move, one share on its own
    std::vector<std::vector<double>> r(5, std::vector<double>(120));
    std::mt19937 gen(3);
    std::normal_distribution<double> nz(0, 0.01);
    for (std::size_t t = 0; t < 120; ++t) {
      const double m = nz(gen), p = nz(gen), q = nz(gen);
      r[0][t] = m + p + 0.3 * nz(gen), r[1][t] = m + p + 0.3 * nz(gen), r[2][t] = m + q + 0.3 * nz(gen), r[3][t] = m + q + 0.3 * nz(gen), r[4][t] = m + nz(gen);
    }
    const auto gr = strat::groupsAlike(r);
    check(gr[0] == gr[1] && gr[2] == gr[3] && gr[0] != gr[2] && gr[4] != gr[0] && gr[4] != gr[2], "the groups from the data: shares alike beyond the common move together, a share unlike any alone");
  }
  check(twoFigures(9587) == 9600 && twoFigures(14448) == 14000 && twoFigures(735.4) == 740 && twoFigures(0) == 0 && twoFigures(73427.0 / 10) == 7300,
        "the budget runs' order size to two figures (a day's exchange rate keeps it, and the learn cache)");
  {  // the page's orders: the bridge's, placed in rank order while the money lasts, the rest waiting; none without money
    const ojson rep = ojson::parse(R"([{"ticker":"A"},{"ticker":"B"},{"ticker":"C"},{"ticker":"D"}])");
    const ojson bk = ojson::parse(R"([{"ticker":"A","capital":60},{"ticker":"B","capital":50},{"ticker":"C","capital":30}])");
    const ojson dk = deskOrders(rep, bk, 100), none = deskOrders(rep, bk, 0);
    check(dk.size() == 3 && dk[0]["placed"] == true && dk[1]["placed"] == false && dk[2]["placed"] == true && dk[2]["capital"] == 30 && none.empty(),
          "the page's orders: the bridge's, placed while the money lasts, the rest waiting, none without money");
    std::cout << "the page's orders: the bridge's, placed in rank order while the market's money lasts, the rest waiting, none without money; OK\n";
  }
  {  // the record: the replay's sessions in place of the engine's, a session without bars kept
    const fs::path rf = fs::temp_directory_path() / "ofm_scan_replay.csv";
    writeFile(rf.string(), "date,ret,bars\n2026-12-01,0.002,3\n2026-12-02,0,0\n2026-12-03,-0.001,1\n");
    std::size_t used = 0;
    const Record r = withReplay({{"2026-12-01", 0.01}, {"2026-12-02", 0.004}, {"2026-12-03", 0.0}, {"2026-11-28", 0.003}}, rf.string(), used);
    check(used == 2 && r.at("2026-12-01") == 0.002 && r.at("2026-12-02") == 0.004 && r.at("2026-12-03") == -0.001 && r.at("2026-11-28") == 0.003,
          "the record: the replay's sessions with bars, the engine's days otherwise");
    std::cout << "the record: the replay's sessions (the bridge's code on the 5-minute bars) in place of the engine's, a session without bars the engine's; OK\n";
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
    // AAA's learnt brackets (the scan's levels: decided after a day's close, the buy, the take-profit, the stop from that
    // close), each working on the session after: 11-15's on 11-16 (the last daily bar), 11-02's on 11-03 (5-minute bars)
    fs::create_directories(cd / "eod/levels");
    writeFile((cd / "eod/levels/UK.json").string(), R"({"LSE:AAA":[["2026-11-15",-0.01,0.02,-0.03],["2026-11-02",0.0,0.01,-0.01]]})");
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
    const auto& lastRow = ch["LSE:AAA"].back();
    const auto near = [](const ojson& x, double v) { return x.is_number() && std::fabs(x.get<double>() - v) < 1e-5; };
    check(lastRow.size() == 8 && near(lastRow[5], 0.99 * 198 / 199 - 1) && near(lastRow[6], 1.02 * 198 / 199 - 1) && near(lastRow[7], 0.97 * 198 / 199 - 1) &&
              ch["LSE:BT A"].back().size() == 5,
          "charts: the bracket decided after a close on the session after it, on the bars' scale (its prices over the last close); none where it has none");
    const auto& last5 = c5["LSE:AAA"].back();
    check(last5.size() == 8 && near(last5[5], 1.0 * 185 / 5 - 1) && near(last5[6], 1.01 * 185 / 5 - 1) && c5["LSE:AAA"][0].size() == 5,
          "charts: the 5-minute bars carry their session's bracket the same way");
    {  // a market its own scan gave no money: its kept (unfunded) orders charted too, as the desk places them when the
       // newest split funds it (none were, 18 Dec: the US's and the EU's orders opened no chart)
      fs::create_directories(cd / "eod/ibkr/EU/daily");
      std::string e = "date,ticker,open,high,low,close\n";
      for (int k = 1; k <= 20; ++k) {
        char day[16];
        std::snprintf(day, sizeof day, "2026-11-%02d", k);
        e += std::string(day) + ",AMS:EEE,10,11,9," + std::to_string(10 + k % 3) + "\n";
      }
      writeFile((cd / "eod/ibkr/EU/daily/2026-11.csv").string(), e);
      writeFile((cd / "site/data/eu.json").string(), R"({"orders":[],"unfunded":[{"ticker":"AMS:EEE"}]})");
      cmdCharts({"charts", (cd / "eod").string(), (cd / "site").string(), (cd / "ix").string()});
      ojson ce;
      tryOJson((cd / "site/store/charts/EU.json").string(), ce);
      check(ce.contains("AMS:EEE") && ce["AMS:EEE"].size() == 20, "charts: a market's kept (unfunded) orders charted too: " + ce.dump().substr(0, 200));
    }
    {  // the bridge's record (svr-net/eod): today's bars as its checks read them added as the newest session, and the
       // levels it worked at each check stepping through each session (the session's learnt bracket before the first)
      const ojson holdsUK = {{"intraday", {{"day", "2026-11-04"},
                                           {"bars", {{"AAA", ojson::array({ojson::array({"08:00", 5, 6, 4.5, 5.5}), ojson::array({"08:05", 5.5, 6, 5, 6})})}}},
                                           {"levels", {{"2026-11-03", {{"AAA", ojson::array({ojson::array({"08:05", 4.8, 6.5, 4.0})})}}},
                                                       {"2026-11-04", {{"AAA", ojson::array({ojson::array({"08:00", 5.0, nullptr, 4.5}), ojson::array({"08:05", 5.2, nullptr, 4.6})})}}}}}}}};
      fs::create_directories(cd / "eod/bridge");
      writeFile((cd / "eod/bridge/state.json").string(), ojson{{"files", {{"holds-UK.json", holdsUK.dump()}}}}.dump());
      writeFile((cd / "ix/LSE/AAA/2026-11.json").string(),  // the store's 11-04 cut short: the bridge's has more of it
                R"({"days":{"2026-11-02":[["08:00",4,3,3.5,3.2,9]],"2026-11-03":[["08:00",5,4,4.5,null,9],["08:05",6,5,5,5.5,9]],"2026-11-04":[["08:00",9,8,8.5,8,9]]}})");
      cmdCharts({"charts", (cd / "eod").string(), (cd / "site").string(), (cd / "ix").string()});
      ojson r5;
      tryOJson((cd / "site/store/charts5/UK.json").string(), r5);
      const auto& a5 = r5["LSE:AAA"];
      check(a5.size() == 5 && a5.back()[0] == "11-04 08:05" && a5.back()[4] == 0.0 && a5[3][0] == "11-04 08:00", "charts: today's bars from the bridge as the newest session");
      check(near(a5[3][5], 5.0 / 6 - 1) && a5[3][6].is_null() && near(a5[3][7], 4.5 / 6 - 1) && near(a5[4][5], 5.2 / 6 - 1) && near(a5[4][7], 4.6 / 6 - 1),
            "charts: the bridge's levels stepping at each check");
      check(near(a5[2][5], 4.8 / 6 - 1) && near(a5[2][6], 6.5 / 6 - 1) && near(a5[1][5], 1.0 * 185 / 6 - 1),
            "charts: an earlier session's levels from its checks, its learnt bracket before the first");
    }
    fs::remove_all(cd);
    std::cout << "charts: the desk's shares' last 90 bars and last 3 sessions of 5-minute bars as moves from the last close (today's from the bridge's checks), the brackets stepping at each check, no prices; OK\n";
  }
  {  // the near-close learner: taught by the weeks before the one it judges alone, its limits as the bridge works them
    std::vector<near::Lesson> lessons;
    for (int i = 0; i < 60000; ++i) {
      near::Traits f{};
      f[0] = float(i % 7) - 3;
      const int week = i % 60;
      lessons.push_back({week, f, (f[0] < 0) == (week < 50) ? 1.f : -1.f});  // from week 50 the opposite pays
    }
    near::Traits fell{}, rose{};
    fell[0] = -2, rose[0] = 2;
    const near::Model before = near::taught(lessons, 50, 0), after = near::taught(lessons, 60, 0);
    check(before(fell) > 0.9f && before(rose) < -0.9f && after(fell) < before(fell) - 0.1f, "near-close: a week's models never see it or a later one");
    check(near::Model::from(ojson::parse(before.json().dump()))(fell) == before(fell), "near-close: a model read back forecasts the same");
    const near::Bar week[2] = {{0, 100, 110, 99, 108, 1}, {1, 108, 109, 100, 101, 1}};
    const near::Held trail = near::heldTo(week, 2, 100, 0.02, {3, 0, true}), fixed = near::heldTo(week, 2, 100, 0.02, {3, 0, false});
    check(std::fabs(trail.made - (1.1 * std::exp(-0.06) - 1)) < 1e-9 && trail.sessions == 2 && std::fabs(fixed.made - 0.01) < 1e-9, "near-close: a stop under the highest price of the sessions before; without one, sold at the last close");
    near::Market m;
    m.least = 1;
    std::map<int, std::vector<near::Quoted>> offered;  // a Monday and a Tuesday, two shares that fall
    for (std::size_t k = 0; k < 2; ++k) {
      near::Share s{k ? "BBB" : "AAA", {}, 0};
      for (int d = 504; d < 704; ++d) s.bars.push_back({d, 100, 101, 99, 100.0 + d % 2, 1e6});
      for (int d : {704, 705, 706, 707, 708, 711}) s.bars.push_back({d, 98, 98.5, 97.5, 98, 1e6}), m.moved[d] = {0, 0};
      for (int d = 704; d < 706; ++d) offered[d].push_back({k, std::size_t(d - 504), *near::pastOf(s.bars.data() + (d - 504)), {d, 98, 98, 95, 96, 0}, 96});
      m.shares.push_back(std::move(s));
    }
    Costs costs;
    costs.market = "US", costs.spreadOther = 0.001;
    const auto run = [&](int slots) { return near::tested(m, offered, {near::Models{{before}}}, near::spreadOver(m, costs, 1000 * slots, slots)); };
    const near::Test four = run(4);
    m.under = {{703, false}, {704, true}, {705, false}};
    const near::Test fell704 = run(4);
    m.under.clear();
    check(fell704.trades.size() == 1 && fell704.trades[0].day == 705, "near-close: only bought the day after its fund ended under its average");
    check(four.trades.size() == 2 && run(1).trades.size() == 1, "near-close: one buy a day, into a free position");
    double made = 0;
    for (const auto& [d, x] : four.record(m)) made += x;
    check(four.record(m).size() == 6 && std::fabs(made - (four.trades[0].after + four.trades[1].after) / 4) < 1e-12, "near-close: every session in its record, together what it made");
    near::Test many = four;
    while (many.trades.size() < near::kEnough) many.trades.push_back(four.trades[many.trades.size() % 2]);
    check(many.sure(m) > 0 && four.sure(m) < -1e9, "near-close: its positions chosen only on trades enough to tell");
    check(four.trades[0].part == 1 && near::partOf(2 * near::kFullVol) == 0.5, "near-close: a full position in a calm share, half in one twice as wild");
    std::cout << "near-close: taught by the weeks before alone, a model read back the same, its limits, its positions; OK\n";
  }
  {  // the night trades: 40 shares, eight of which rise every night and give it back by day; the rest only noise
    const auto bars = [](int sessions, bool pay) {
      std::map<std::string, std::vector<near::Bar>> out;
      for (int k = 0; k < 40; ++k) {
        std::mt19937 drawn(unsigned(k) + 1);
        std::normal_distribution<double> noise(0, 0.01);
        double close = 10;
        int day = 14613;  // a Monday
        auto& v = out["ASX:S" + std::to_string(100 + k)];
        for (int i = 0; i < sessions; ++i, day += i % 5 ? 1 : 3) {
          const double lift = pay && k < 8 ? 0.008 : 0, open = close * std::exp(noise(drawn) / 2 + lift), end = open * std::exp(noise(drawn) - lift);
          v.push_back({day, open, std::max(open, end) * 1.002, std::min(open, end) * 0.998, end, 1e6}), close = end;
        }
      }
      return out;
    };
    Costs costs;
    costs.market = "APAC", costs.spreadOther = 0.001;
    const auto shopOf = [&](const night::Board& m) {
      return night::Shop{m, costs, night::spreadsOf(m, costs), std::vector<night::Seen>(m.lines.size(), {std::vector<float>(m.days.size(), 1e6f), std::vector<float>(m.days.size(), 1.f)})};
    };
    const auto trades = [&](const night::Board& m, const std::vector<night::Offer>& offers) { return night::tested(shopOf(m), offers, 10000, 3); };
    const night::Board m = night::boardOf(bars(900, true), 1), luck = night::boardOf(bars(900, false), 1), before = night::boardOf(bars(840, true), 1);
    const auto offers = night::offersOf(m, night::sentencesOf(m, 1e5)), past = night::offersOf(before, night::sentencesOf(before, 1e5));
    const night::Test t = trades(m, offers), none = trades(luck, night::offersOf(luck, night::sentencesOf(luck, 1e5)));
    std::size_t right = 0, weekend = 0;
    double made = 0;
    for (const auto& x : t.trades) right += x.share < 8, weekend += near::weekOf(m.days[x.bought]) != near::weekOf(m.days[x.sold]), made += x.after / double(t.trades.size());
    check(t.trades.size() > 200 && double(right) > 0.95 * double(t.trades.size()) && weekend == 0 && made > 0.003, "nights: the shares that rise at night are bought, never over a weekend");
    check(none.trades.size() * 10 < t.trades.size(), "nights: next to nothing is bought of noise");
    std::size_t same = 0, known = 0;
    for (const auto& x : past)
      if (x.at + 2 < before.days.size()) ++known, same += offers[known - 1].at == x.at && offers[known - 1].share == x.share && offers[known - 1].promise == x.promise;
    check(known > 500 && same == known, "nights: no evening's promise changes with a later session");
    check(!past.empty() && past.back().at + 1 == before.days.size() && !past.back().why.empty() && past.front().why.empty(), "nights: the last evening's offers, with the words that speak for them");
    {  // the evening's shares: its own, and the patterns' at the same costs, each once, the best first
      const auto own = night::picksOf(shopOf(m), offers, {}, 10000);
      const auto isOwn = [&](const std::string& ticker) { return std::any_of(own.begin(), own.end(), [&](const auto& p) { return p.ticker == ticker; }); };
      std::size_t other = 39;
      while (isOwn(m.lines[other].ticker)) --other;
      const auto held = std::size_t(std::find_if(m.lines.begin(), m.lines.end(), [&](const auto& l) { return isOwn(l.ticker); }) - m.lines.begin());
      const auto both = night::picksOf(shopOf(m), offers, {{other, 0.05}, {other - 1, 0.0001}, {held, 0.05}}, 10000);
      check(!own.empty() && both.size() == std::min(own.size() + 1, 2 * night::kPicks) && both[0].ticker == m.lines[other].ticker && std::fabs(both[0].promise + both[0].cost - 0.05) < 1e-12 &&
                std::is_sorted(both.begin(), both.end(), [](const auto& x, const auto& y) { return x.promise > y.promise; }),
            "nights: a pattern's share that should gain after its costs joins the evening's, one that should not does not, none twice");
    }
    std::vector<float> traded(30, 50000);
    check(night::roomOf(traded, 29) == 10000.0 && !night::roomOf(traded, 3) && !night::roomOf({}, 29), "nights: an order a fifth of what its auctions trade, none where that is not known");
    std::cout << "nights: what repeats is bought, noise is not, no evening sees a later one; OK\n";
  }
  {  // a share's opening: its first three bars swing (an outlier among the day's), the rest are quiet; its depth under
     // the last close the deepest of the sessions' falls before then, a news day's left out
    opening::Days d;
    for (int k = 0; k < 30; ++k) {
      char day[16];
      std::snprintf(day, sizeof day, "2026-03-%02d", 1 + k);
      std::vector<opening::Bar> v;
      double p = 100;
      for (int b = 0; b < 102; ++b) {
        const double sw = b < 3 ? (b % 2 ? 1.03 : 0.97) : (b % 2 ? 1.001 : 0.999);
        const double lo = b == 0 ? (k == 29 ? 80.0 : 96.0 - 0.1 * (k % 10)) : p * std::min(1.0, sw) - 0.01;
        v.push_back({480 + 5 * b, p, p * std::max(1.0, sw) + 0.01, lo, p * sw, 1000});
        p *= sw;
      }
      d[day] = v;
    }
    const auto ow = opening::of(d, "2026-04-01", 60);
    check(ow.until == 480 + 15 && opening::hhmm(ow.until) == "08:15", "opening: its noise over at its first quiet bar");
    check(ow.sessions == 29, "opening: the sessions with one before them");
    const double prev = d["2026-03-05"].back().c;
    check(std::fabs(ow.drop - (1 - 95.1 / prev)) < 1e-9, "opening: the deepest fall, the news day's (80) left out");
    check(opening::of(d, "2026-03-02", 60).until == -1, "opening: one session is not enough");
    std::cout << "opening: the share's opening noise (its outlier bars) and its depth (its sessions' deepest fall, news left out), from its 5-minute bars; OK\n";
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> a(argv + 1, argv + argc);
  if (a.empty()) die("usage: ofm_scan run|split|track|mail|index|desk|charts|lowfirst|lead|live|near|night|test ...", 2);
  try {
    if (a[0] == "run") return cmdRun(std::vector<std::string>(a.begin() + 1, a.end()));
    if (a[0] == "track") return cmdTrack(a);
    if (a[0] == "mail") return cmdMail(a);
    if (a[0] == "index") return cmdIndex(a);
    if (a[0] == "desk") return cmdDesk(a);
    if (a[0] == "charts") return cmdCharts(a);
    if (a[0] == "lowfirst") return cmdLowFirst(a);
    if (a[0] == "lead") return cmdLead(a);
    if (a[0] == "split") return cmdSplit(a);
    if (a[0] == "live") return cmdLive(a);
    if (a[0] == "near") return cmdNear(a);
    if (a[0] == "night") return cmdNight(a);
    if (a[0] == "test") return cmdTest();
  } catch (const std::exception& e) {
    die(a[0] + ": " + e.what());
  }
  die("unknown command " + a[0], 2);
}
