// The week's rules over the stored prices: svr-net/eod's daily bars choose the shares, svr-net/eod-intraday's 5-minute
// bars are the checks (a share or a week without them: the day's open and the week's last close).
#pragma once

#include <map>
#include <unordered_map>

#include "common.hpp"
#include "rules.hpp"

namespace week {

using common::iso;
using common::weekOf;

// A share's days, oldest first. `level`: its log close with splits taken out; `opened`: its log open on the same scale.
struct Share {
  std::string name;
  std::vector<int> day;
  std::vector<double> close, opened, level, traded;
};

struct Bar {
  int day, minute;
  double price;
  bool operator==(const Bar&) const = default;
};

struct Trade {
  int share = 0;
  double made = 0, peers = 0;
  Act why = Act::LastClose;
  bool checked = false;
};

struct Week {
  int day;
  std::vector<Trade> trades;
};

// a day's log move beyond this is a split, not a price
inline constexpr double kSplit = 0.6;

inline const std::vector<Market>& markets() {
  static const std::vector<Market> ms = {{"US", 570, 960, 20000000, 0.0002, 0.0002, 0, 0.0008},
                                         {"UK", 480, 990, 200000000, 0.001, 0.001, 0.005, 0.0045},
                                         {"EU", 540, 1050, 3000000, 0.001, 0.001, 0, 0.0012},
                                         {"APAC", 600, 960, 2000000, 0.0008, 0.0009, 0, 0.0015}};
  return ms;
}

inline double unlessSplit(double move) { return std::abs(move) < kSplit ? move : 0; }

// ---- the daily bars: date,ticker,open,high,low,close,volume
inline std::vector<Share> readDays(const std::filesystem::path& dir) {
  std::vector<Share> shares;
  std::unordered_map<std::string, std::size_t> at;
  for (const auto& file : common::files(dir, ".csv")) {
    const std::string body = common::read(file);
    std::string_view date;
    int day = 0;
    for (const auto line : common::lines(body)) {
      const auto f = common::split(line, ',');
      if (f.size() < 7 || f[0] == "date") continue;
      const double o = common::number(f[2]).value_or(0), c = common::number(f[5]).value_or(0);
      if (o <= 0 || c <= 0) continue;
      if (f[0] != date) date = f[0], day = common::dayOf(date);
      const auto [it, isNew] = at.try_emplace(std::string(f[1]), shares.size());
      if (isNew) shares.push_back({it->first, {}, {}, {}, {}, {}});
      Share& s = shares[it->second];
      if (!s.day.empty() && s.day.back() >= day) continue;
      const double before = std::log(s.day.empty() ? c : s.close.back()), level = s.day.empty() ? 0 : s.level.back();
      s.opened.push_back(level + unlessSplit(std::log(o) - before));
      s.level.push_back(level + unlessSplit(std::log(c) - before));
      s.day.push_back(day);
      s.close.push_back(c);
      s.traded.push_back(c * common::number(f[6]).value_or(0));
    }
  }
  return shares;
}

// The days the market held a session: those many of its shares have.
inline std::vector<int> sessions(const std::vector<Share>& shares) {
  std::map<int, int> seen;
  for (const Share& s : shares)
    for (int d : s.day) ++seen[d];
  std::vector<int> r;
  int most = 0;
  for (const auto& [d, n] : seen) {
    most = std::max(most * 99 / 100, n);
    if (n * 10 > most * 4) r.push_back(d);
  }
  return r;
}

// Where the last of `days` before `day` stands (-1: none).
inline int before(const std::vector<int>& days, int day) { return static_cast<int>(std::lower_bound(days.begin(), days.end(), day) - days.begin()) - 1; }

// What was known of a share before the day (none: too little, or it did not trade then).
inline std::optional<Look> look(const Share& s, int day) {
  const int p = before(s.day, day);
  if (p < 253 || p + 1 >= static_cast<int>(s.day.size()) || s.day[p + 1] != day || day - s.day[p] > 7) return std::nullopt;
  double sum = 0, squares = 0;
  for (int i = p - 59; i <= p; ++i) {
    const double r = s.level[i] - s.level[i - 1];
    sum += r, squares += r * r;
  }
  std::vector<double> traded(s.traded.begin() + p - 59, s.traded.begin() + p + 1);
  std::sort(traded.begin(), traded.end());
  return Look{s.level[p - 21] - s.level[p - 252], s.level[p] - s.level[p - 5], std::sqrt(std::max(0.0, (squares - sum * sum / 60) / 59)), (traded[29] + traded[30]) / 2};
}

// From the open of the week's first session to its last close.
inline std::optional<double> held(const Share& s, int first, int last) {
  const int from = before(s.day, first) + 1, to = before(s.day, last + 1);
  if (from > to || s.day[from] != first) return std::nullopt;
  return std::exp(s.level[to] - s.opened[from]) - 1;
}

// ---- the 5-minute bars: {"days":{"2026-09-01":[["09:30",high,low,close,open,volume],...],...}}
inline void barsOf(std::string_view body, int day, std::vector<Bar>& out) {
  const std::string key = "\"" + iso(day) + "\":[";
  const auto start = body.find(key);
  if (start == body.npos) return;
  const auto stop = body.find("]]", start);
  std::string_view rows = body.substr(start + key.size(), (stop == body.npos ? body.size() : stop) - start - key.size());
  for (const auto row : common::split(rows, ']')) {
    const auto open = row.find('[');
    if (open == row.npos) continue;
    const auto f = common::split(row.substr(open + 1), ',');
    if (f.size() < 4 || f[0].size() != 7) continue;
    const double price = common::number(f[3]).value_or(0);
    if (price > 0) out.push_back({day, common::number<int>(f[0].substr(1, 2)).value_or(0) * 60 + common::number<int>(f[0].substr(4, 2)).value_or(0), price});
  }
}

inline std::vector<Bar> bars(const std::string& root, const std::string& market, const std::string& share, const std::vector<int>& days) {
  std::vector<std::string> names = {common::replaced(share, ":", "/")};
  if (market == "US") names = {"NYSE/" + share, "NASDAQ/" + share};
  if (market == "UK") names = {"LSE/" + share};
  std::vector<Bar> out;
  std::string month, body;
  for (int day : days) {
    if (const std::string m = iso(day).substr(0, 7); m != month) {
      month = m, body.clear();
      for (const auto& n : names)
        if (const auto p = root + "/" + n + "/" + month + ".json"; body.empty() && std::filesystem::exists(p)) body = common::read(p);
    }
    if (!body.empty()) barsOf(body, day, out);
  }
  return out;
}

// The week's checks of one share, one a bar, in the rules' hands: what it made and why it was sold (none: no such bars,
// or never bought).
inline std::optional<Trade> checked(const Market& m, const std::vector<Bar>& bs, const std::vector<int>& days, double vol, double stop) {
  if (bs.empty() || bs.back().day != days.back()) return std::nullopt;
  const int early = std::min(m.closes, bs.back().minute + 5);  // the last session may close early
  double paid = 0;
  int bought = 0;
  for (std::size_t i = 0; i < bs.size(); ++i) {
    const Bar& b = bs[i];
    const bool last = b.day == days.back();
    const int closes = last ? early : m.closes, session = before(days, b.day + 1);
    const Check c{b.day == days[0], last, b.minute + 5 - m.opens, closes - b.minute - 5, session - bought + 1, b.price / std::max(paid, 0.000001) - 1, vol};
    if (paid <= 0) {
      if (enter(c) == Act::Buy) paid = b.price, bought = session;
      continue;
    }
    if (std::abs(std::log(b.price / bs[i - 1].price)) > kSplit) return std::nullopt;
    const Act a = leave(c, stop);
    if (a == Act::Hold) continue;
    // a stop is sold at the next check's price, five minutes on
    return Trade{0, a == Act::Stop ? bs[std::min(i + 1, bs.size() - 1)].price / paid - 1 : c.move, 0, a, true};
  }
  return std::nullopt;
}

// 2023-09-01: where the 5-minute bars begin
inline constexpr int kBarsFrom = 19601;

// ---- a market's weeks
inline std::vector<Week> weeksOf(const Market& m, const std::vector<Share>& shares, const std::string& intraday, double stop, std::size_t places) {
  const auto days = sessions(shares);
  std::vector<Week> out;
  for (std::size_t i = 0, j; i < days.size(); i = j) {
    for (j = i + 1; j < days.size() && weekOf(days[j]) == weekOf(days[i]);) ++j;
    const std::vector<int> days_(days.begin() + static_cast<long>(i), days.begin() + static_cast<long>(j));
    const int first = days_.front(), last = days_.back();
    // a week not over yet (its last session is not a Thursday or later) is left out
    if (common::weekday(last) < 3 || days_.size() < 2) continue;
    const auto found = common::each(shares.size(), [&](std::size_t k) { return look(shares[k], first); });
    std::vector<int> ids;
    std::vector<Look> looks;
    std::vector<double> moves;
    for (std::size_t k = 0; k < shares.size(); ++k)
      if (found[k] && tradeable(*found[k], m))
        if (const auto r = held(shares[k], first, last)) ids.push_back(static_cast<int>(k)), looks.push_back(*found[k]), moves.push_back(*r);
    if (ids.size() < 30) continue;
    const auto chosen = best(scores(looks), places);
    const auto trade = [&](std::size_t n) {
      const int k = chosen[n];
      std::vector<double> like;
      for (std::size_t q = 0; q < ids.size(); ++q)
        if (std::abs(std::log(looks[q].vol / looks[k].vol)) < 0.15) like.push_back(moves[q]);
      Trade t{ids[k], moves[k], mean(like), Act::LastClose, false};
      if (first >= kBarsFrom)
        if (const auto x = checked(m, bars(intraday, m.name, shares[ids[k]].name, days_), days_, looks[k].vol, stop)) t.made = x->made, t.why = x->why, t.checked = true;
      return t;
    };
    out.push_back({first, common::each(chosen.size(), trade, 4)});
  }
  return out;
}

// What each week made, and over its like, a trade: after the cost.
inline Record judged(const std::vector<Week>& ws, double cost) {
  std::vector<double> made, own;
  for (const Week& w : ws) {
    std::vector<double> a, b;
    for (const Trade& t : w.trades) a.push_back(t.made), b.push_back(t.made - t.peers);
    made.push_back(mean(a) - cost), own.push_back(mean(b) - cost);
  }
  return record(made, own);
}

}  // namespace week
