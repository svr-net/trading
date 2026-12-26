// A share's opening, learnt from its own 5-minute bars (the store's month files: {"days": {date: [[hh:mm, high, low,
// close, open, volume]]}}): how long its opening's noise lasts, and how far under the last close that noise has gone.
// The bridge keeps a held share's stop that far further down until the noise is over, then puts it back at its
// bracket's level: a stop resting at its level from the opening print sold into the session's widest spreads at its
// most extreme prices (the UK's year replayed, 14 Dec: 122 of its 161 stop-outs in the first 30 minutes, the close
// back over the sale on 55% of those days).
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace opening {

struct Bar {
  int minute;  // the bar's start, minutes after midnight (the market's time)
  double o, h, l, c, v;
};
using Days = std::map<std::string, std::vector<Bar>>;  // date -> its bars in time order

// A share's 5-minute bars by day, from its folder of month files.
inline Days loadBars(const std::filesystem::path& dir) {
  Days out;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    if (e.path().extension() != ".json") continue;
    nlohmann::ordered_json j;
    try {
      j = nlohmann::ordered_json::parse(std::ifstream(e.path()));
    } catch (...) {
      continue;
    }
    if (!j.contains("days") || !j["days"].is_object()) continue;
    for (const auto& [day, bars] : j["days"].items()) {
      auto& v = out[day];
      for (const auto& b : bars)
        if (b.is_array() && b.size() >= 5 && b[0].is_string() && b[1].is_number() && b[2].is_number() && b[3].is_number() && b[4].is_number()) {
          const std::string t = b[0].get<std::string>();
          v.push_back({std::stoi(t.substr(0, 2)) * 60 + std::stoi(t.substr(3, 2)), b[4].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>(),
                       b.size() > 5 && b[5].is_number() ? b[5].get<double>() : 0.0});
        }
      std::sort(v.begin(), v.end(), [](const Bar& a, const Bar& b) { return a.minute < b.minute; });
    }
  }
  return out;
}

// A ticker's place in the store: its exchanges' folders to look in (the UK's LSE, the US's NYSE or NASDAQ, any other
// its own prefix: FRA:QDVE under FRA) and its own folder's name (its symbol, a space a dot).
inline std::vector<std::string> exchangesOf(const std::string& market, const std::string& ticker) {
  const auto c = ticker.find(':');
  if (c != std::string::npos) return {ticker.substr(0, c)};
  return market == "UK" ? std::vector<std::string>{"LSE"} : market == "US" ? std::vector<std::string>{"NYSE", "NASDAQ"} : std::vector<std::string>{};
}
inline std::string symbolFolder(const std::string& ticker) {
  const auto c = ticker.find(':');
  std::string folder = c == std::string::npos ? ticker : ticker.substr(c + 1);
  std::replace(folder.begin(), folder.end(), ' ', '.');
  return folder;
}
// The folder of a ticker's bars under the store's root; "" when it has none.
inline std::string folderOf(const std::string& root, const std::string& market, const std::string& ticker) {
  for (const auto& ex : exchangesOf(market, ticker)) {
    std::error_code ec;
    const auto p = std::filesystem::path(root) / ex / symbolFolder(ticker);
    if (std::filesystem::is_directory(p, ec)) return p.string();
  }
  return "";
}

// The minute (its exchange's own time) a share's evening buys go in: 5 minutes after its opening auction is over (the
// ASX's: staggered, over by 10:10), at the start of a 5-minute bar. The opening print itself trades too little to
// fill an order, so nothing is learnt, tested or bought at it.
inline int entryMinute(const std::string& exchange) {
  static const std::map<std::string, int> opened{{"LSE", 480}, {"LIS", 480}, {"NYSE", 570}, {"NASDAQ", 570}, {"AMEX", 570}, {"ARCA", 570}, {"BATS", 570}, {"ASX", 610}};
  const auto it = opened.find(exchange);
  return (it == opened.end() ? 540 : it->second) + 5;
}

// The market's: its main exchange's, when the bridge places its buys.
inline int entryOf(const std::string& market) { return entryMinute(market == "UK" ? "LSE" : market == "US" ? "NYSE" : market == "APAC" ? "ASX" : ""); }
constexpr int kEntryBar = 5;  // a buy fills in its first bar, these minutes

// A session from the minute `cut` on: the price then (the last bar's before it), its first bar's open, the high and low
// after it and which came first, the part of the session's volume after it, and the value its first bar traded (0 when
// no bar starts at `cut`: nothing traded as an order went in). Not ok: no bars after it. price 0: none before it.
struct Rest {
  bool ok = false;
  double price = 0, open = 0, high = 0, low = 0, part = 0, first = 0;
  int order = 0;  // 1 the high first, -1 the low, 0 both in one bar
};
inline Rest rest(const std::vector<Bar>& v, int cut) {
  Rest r;
  const auto at = std::find_if(v.begin(), v.end(), [&](const Bar& b) { return b.minute >= cut; });
  if (at == v.end()) return r;
  auto hi = at, lo = at;
  double before = 0, after = 0;
  for (auto b = v.begin(); b != at; ++b) before += b->v;
  for (auto b = at; b != v.end(); ++b) {
    if (b->h > hi->h) hi = b;
    if (b->l < lo->l) lo = b;
    after += b->v;
  }
  r.price = at == v.begin() ? 0 : std::prev(at)->c, r.open = at->o, r.high = hi->h, r.low = lo->l, r.order = hi < lo ? 1 : lo < hi ? -1 : 0;
  r.part = before + after > 0 ? after / (before + after) : double(v.end() - at) / double(v.size());
  r.first = at->minute == cut ? at->v * (at->h + at->l + at->c) / 3 : 0;
  r.ok = r.open > 0 && r.low > 0;
  return r;
}

// The outliers' fence of a sample (Tukey's: its upper quartile and one and a half times its spread between quartiles
// over it): a value over it is an outlier among the rest.
inline double fence(std::vector<double> v) {
  if (v.empty()) return INFINITY;
  std::sort(v.begin(), v.end());
  const auto q = [&](double f) { return v[std::size_t(f * double(v.size() - 1) + 0.5)]; };
  return q(0.75) + 1.5 * (q(0.75) - q(0.25));
}

struct Window {
  int until = -1;          // the minute (the market's time) from which its 5-minute moves are no larger than its day's usual; -1: no opening noise
  double drop = 0;         // the deepest its price went under the last close before `until`, over the sessions learnt from, the outliers (news) left out (a fraction)
  std::size_t sessions = 0;
};

// Learnt from its last `sessions` full sessions before `before` (a session with at least 90% of the most bars any of
// them has). The opening's noise: the bars whose typical move (its mean absolute move, the first bar's from its own
// open) is an outlier among the day's bars; it is over at the first bar that is not. Its depth: the deepest fall under
// the last close before then that is not an outlier among the sessions' (a news day's fall is the decision's to act on).
inline Window of(const Days& days, const std::string& before, std::size_t sessions) {
  Window w;
  std::vector<const std::vector<Bar>*> list;
  std::vector<double> prevClose;
  std::size_t most = 0;
  for (auto it = days.lower_bound(before); it != days.begin() && list.size() < sessions + 1;) {
    --it;
    if (it->second.empty()) continue;
    most = std::max(most, it->second.size());
    list.push_back(&it->second);
  }
  if (list.size() < 2 || most == 0) return w;
  std::map<int, std::pair<double, std::size_t>> move;  // minute -> sum of absolute moves, count
  std::vector<std::size_t> used;
  for (std::size_t s = 0; s + 1 < list.size() && used.size() < sessions; ++s) {  // list[s+1]: the session before list[s]
    const auto& b = *list[s];
    if (b.size() < 0.9 * double(most) || list[s + 1]->empty()) continue;
    used.push_back(s);
    for (std::size_t k = 0; k < b.size(); ++k) {
      const double from = k ? b[k - 1].c : b[k].o;
      if (from > 0 && b[k].c > 0) {
        auto& m = move[b[k].minute];
        m.first += std::fabs(std::log(b[k].c / from)), ++m.second;
      }
    }
  }
  w.sessions = used.size();
  if (used.size() < 2) return w;
  std::vector<std::pair<int, double>> mean;
  for (const auto& [mi, m] : move)
    if (m.second * 2 >= used.size()) mean.push_back({mi, m.first / double(m.second)});
  if (mean.empty()) return w;
  std::vector<double> v;
  for (const auto& x : mean) v.push_back(x.second);
  const double over = fence(v);
  std::size_t k = 0;
  while (k < mean.size() && mean[k].second > over) ++k;
  if (k == 0 || k == mean.size()) return w;  // no opening noise (or no quiet bar at all)
  w.until = mean[k].first;
  std::vector<double> drops;
  for (const std::size_t s : used) {
    const double pc = list[s + 1]->back().c;
    double low = INFINITY;
    for (const auto& x : *list[s])
      if (x.minute < w.until) low = std::min(low, x.l);
    if (pc > 0 && std::isfinite(low) && low > 0) drops.push_back(std::max(0.0, 1 - low / pc));
  }
  const double deep = fence(drops);
  for (const double d : drops)
    if (d <= deep) w.drop = std::max(w.drop, d);
  return w;
}

inline std::string hhmm(int minute) {
  const char d[] = "0123456789";
  std::string s = "00:00";
  s[0] = d[minute / 600 % 10], s[1] = d[minute / 60 % 10], s[3] = d[minute % 60 / 10], s[4] = d[minute % 10];
  return s;
}

}  // namespace opening
