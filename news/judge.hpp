// The headlines' share, moment and price: from what was said (read.cpp) to what buying on it made, against shares that swing
// as much over the same time. replay.cpp runs it over the stores, check.cpp over made-up ones.
#pragma once

#include <map>
#include <set>
#include <unordered_map>

#include "../week/weeks.hpp"
#include "rules.hpp"

namespace news {

struct Headline {
  long long unix;
  std::string share, text;
  int shares = 0;  // how many it is filed under that day
};

// Bought or, of bad news, only looked at.
struct Event {
  long long unix;
  int share;
  std::string book, why;
  bool operator==(const Event&) const = default;
};

struct Purchase {
  int session, minute;
  bool opening;
  bool operator==(const Purchase&) const = default;
};

struct Done {
  int day;
  std::string book, why;
  double made, own;
  bool fine;
};

using Readings = std::unordered_map<std::string, std::vector<Fact>>;
using Ids = std::unordered_map<std::string, int>;

inline Ids idsOf(const std::vector<week::Share>& shares) {
  Ids ids;
  for (std::size_t i = 0; i < shares.size(); ++i) ids[shares[i].name] = static_cast<int>(i);
  return ids;
}

// ---- the headlines
// "2026-12-30 14:05:00" (or with a T, or parts of a second), in UTC
inline std::optional<long long> unixOf(std::string_view s) {
  if (s.size() < 19 || s[4] != '-' || s[7] != '-' || s[13] != ':' || s[16] != ':') return std::nullopt;
  int p[6];
  const std::size_t at[] = {0, 5, 8, 11, 14, 17}, n[] = {4, 2, 2, 2, 2, 2};
  for (int i = 0; i < 6; ++i) {
    const auto x = common::number<int>(s.substr(at[i], n[i]));
    if (!x) return std::nullopt;
    p[i] = *x;
  }
  return common::dayOf(p[0], p[1], p[2]) * 86400LL + p[3] * 3600 + p[4] * 60 + p[5];
}

// Every share's headlines in a folder (news/US/<share>.csv), as they are read, each with how many shares it is filed under.
// time,provider,id,headline; only the headline can hold a comma, and then it is in quotes
inline std::vector<Headline> headlines(const std::filesystem::path& dir) {
  std::vector<Headline> out;
  std::unordered_map<std::string, int> filed;
  std::vector<std::string> keys;
  for (const auto& file : common::files(dir, ".csv")) {
    std::set<std::string> had;
    const std::string body = common::read(file);
    for (const auto line : common::lines(body)) {
      const auto f = split(line, ',');
      if (f.size() < 4) continue;
      const auto at = unixOf(f[0]);
      if (!at) continue;
      std::string said_(line.substr(static_cast<std::size_t>(f[3].data() - line.data())));
      if (said_.size() >= 2 && said_.front() == '"') said_ = common::replaced(said_.substr(1, said_.size() - 2), "\"\"", "\"");
      const std::string text = plain(said_), key = std::string(f[0].substr(0, 10)) + text;
      if (text.empty() || !had.insert(key).second) continue;
      out.push_back({*at, file.stem().string(), text, 0});
      keys.push_back(key), ++filed[key];
    }
  }
  for (std::size_t i = 0; i < out.size(); ++i) out[i].shares = filed[keys[i]];
  return out;
}

// ---- what they said: unix,share,book,why; the books are good, bad and other
inline std::string written(const Headline& h, const Said& s) {
  const std::string head = std::to_string(h.unix) + "," + h.share + ",";
  switch (s.of) {
    case Said::Good: return head + "good," + s.why + "\n";
    case Said::Bad: return head + "bad," + s.why + "\n";
    case Said::Nothing: break;
  }
  return h.shares > 3 ? "" : head + "other,\n";
}

// ---- the price targets: the same lines, a book for each size of change
// A firm is a name that does what analysts do under five shares or more: no list of them.
inline std::map<std::string, std::set<std::string>> firms(const std::vector<Headline>& hs, const Readings& read) {
  std::map<std::string, std::set<std::string>> under;
  for (const Headline& h : hs)
    for (const Fact& f : read.at(h.text))
      if (byAnalyst(f) && aName(f.subject)) under[f.subject].insert(h.share);
  return under;
}
inline std::string firmIn(const std::vector<Fact>& facts, const std::map<std::string, std::set<std::string>>& under) {
  for (const Fact& f : facts)
    if (byAnalyst(f))
      for (const std::string& name : {f.subject, f.object})
        if (const auto it = under.find(name); it != under.end() && it->second.size() >= 5) return name;
  return "";
}

inline std::vector<std::string> targets(std::vector<Headline> hs, const Readings& read) {
  const auto under = firms(hs, read);
  std::map<std::string, std::pair<double, long long>> last;
  std::vector<std::string> out;
  std::stable_sort(hs.begin(), hs.end(), [](const Headline& a, const Headline& b) { return a.unix < b.unix; });
  for (const Headline& h : hs) {
    if (h.shares > 3) continue;
    const std::string firm = firmIn(read.at(h.text), under);
    auto t = targetIn(h.text);
    if (firm.empty() || !t) continue;
    const std::string key = firm + "|" + h.share;
    if (const auto it = last.find(key); t->old == 0 && it != last.end() && h.unix - it->second.second < 400 * 86400) t->old = it->second.first;
    last[key] = {t->now, h.unix};
    if (const std::string book = bookOf(*t); !book.empty()) out.push_back(std::to_string(h.unix) + "," + h.share + "," + book + ",\n");
  }
  return out;
}

inline std::vector<Event> events(const std::string& body, const Ids& ids) {
  std::vector<Event> out;
  for (const auto line : common::lines(body)) {
    const auto f = split(line, ',');
    if (f.size() != 4) continue;
    const auto it = ids.find(std::string(f[1]));
    if (const auto at = common::number<long long>(f[0]); at && it != ids.end()) out.push_back({*at, it->second, std::string(f[2]), std::string(f[3])});
  }
  std::stable_sort(out.begin(), out.end(), [](const Event& a, const Event& b) { return a.unix < b.unix; });
  return out;
}

// ---- when it is bought
// The session and minute to buy at (none: past the last session the store has).
inline std::optional<Purchase> buyOf(long long unix, const std::vector<int>& days, int wait, const week::Market& m) {
  const Clock c = newYork(unix);
  int s = week::before(days, c.day) + 1;
  const int n = static_cast<int>(days.size()), minute = s < n && days[s] == c.day ? c.minute : 0;
  Purchase p{s, m.opens + wait, true};
  if (const auto at = buyMinute(minute, wait, m.opens, m.closes)) p.minute = *at, p.opening = minute <= m.opens;
  else ++p.session;
  return p.session >= n ? std::nullopt : std::optional(p);
}

// The week's last session from the one given.
inline int weekEnd(const std::vector<int>& days, int s) {
  while (s + 1 < static_cast<int>(days.size()) && week::weekOf(days[s + 1]) == week::weekOf(days[s])) ++s;
  return s;
}

// ---- what it made
// From the first 5-minute bar that starts at the minute or after to the last session's last bar (none: no such bars, or a
// split among them). A bar's price is its close, the next one's start.
inline std::optional<double> byBars(const std::vector<week::Bar>& bs, int first, int minute, int last) {
  if (bs.empty() || bs.back().day != last) return std::nullopt;
  double paid = 0;
  for (std::size_t i = 1; i < bs.size(); ++i) {
    if (paid <= 0 && bs[i].day == first && bs[i].minute >= minute && bs[i - 1].day == first) paid = bs[i - 1].price;
    if (paid > 0 && std::abs(std::log(bs[i].price / bs[i - 1].price)) > week::kSplit) return std::nullopt;
  }
  return paid <= 0 ? std::nullopt : std::optional(bs.back().price / paid - 1);
}

// A share's own open-to-close cost of the spread, where the store has it.
inline std::unordered_map<std::string, double> spreads(const std::string& body) {
  std::unordered_map<std::string, std::vector<double>> all;
  for (const auto line : common::lines(body))
    if (const auto f = split(line, ','); f.size() >= 4)
      if (const auto x = common::number(f[3])) all[std::string(f[1])].push_back(*x);
  std::unordered_map<std::string, double> r;
  for (const auto& [k, xs] : all) r[k] = week::mean(xs);
  return r;
}

struct Like {
  double vol, opened, later;
};

// What a share did from the session's open, and from its middle, to the week's last close.
inline std::optional<Like> likeOf(const week::Share& s, int day, int last, const week::Market& m) {
  const auto l = week::look(s, day);
  if (!l || !week::tradeable(*l, m)) return std::nullopt;
  const int from = week::before(s.day, day) + 1, to = week::before(s.day, last + 1);
  return Like{l->vol, std::exp(s.level[to] - s.opened[from]) - 1, std::exp(s.level[to] - (s.opened[from] + s.level[from]) / 2) - 1};
}

inline std::vector<Done> judge(const std::vector<Event>& es, const std::vector<week::Share>& shares, const std::vector<int>& days, const std::unordered_map<std::string, double>& spread,
                               const std::string& intraday, const week::Market& m, int wait) {
  std::vector<Done> out;
  std::set<std::string> held;
  std::vector<std::optional<Like>> likes;
  int of = -1;
  for (const Event& e : es) {
    const auto b = buyOf(e.unix, days, wait, m);
    if (!b) continue;
    const int end = weekEnd(days, b->session), first = days[b->session], last = days[end];
    // a week not over yet, or one trade in the share this week already
    if (end + 1 >= static_cast<int>(days.size()) && common::weekday(last) < 3) continue;
    const std::string key = std::to_string(e.share) + " " + std::to_string(week::weekOf(first)) + e.book;
    if (held.count(key)) continue;
    if (of != b->session) likes = common::each(shares.size(), [&](std::size_t k) { return likeOf(shares[k], first, last, m); }), of = b->session;
    const auto own = likes[e.share];
    if (!own) continue;
    held.insert(key);
    const std::string& name = shares[e.share].name;
    double made = own->opened;
    bool atOpen = true, fine = false;
    int from = b->session;
    if (first >= week::kBarsFrom)
      if (const auto x = byBars(week::bars(intraday, m.name, name, {days.begin() + b->session, days.begin() + end + 1}), first, b->minute, last)) made = *x, atOpen = b->opening, fine = true;
    if (!fine && !b->opening) {
      // no bars, and news in the session: the next session's open, in the same week
      if (++from > end) continue;
      const auto next = likeOf(shares[e.share], days[from], last, m);
      if (!next) continue;
      made = next->opened;
    }
    std::vector<double> peers;
    for (std::size_t k = 0; k < shares.size(); ++k) {
      if (!likes[k] || std::abs(std::log(likes[k]->vol / own->vol)) >= 0.15) continue;
      if (from != b->session) {
        if (const auto next = likeOf(shares[k], days[from], last, m)) peers.push_back(next->opened);
      } else {
        peers.push_back(atOpen ? likes[k]->opened : likes[k]->later);
      }
    }
    const auto its = spread.find(name);
    const double cost = week::roundTrip(m) + (its == spread.end() ? 0 : its->second);
    out.push_back({days[from], e.book, e.why, made - cost, made - week::mean(peers) - cost, fine});
  }
  return out;
}

// ---- the verdict: weeks, as the week's rules are judged
inline week::Record weekly(const std::vector<Done>& ds) {
  std::map<int, std::pair<std::vector<double>, std::vector<double>>> by;
  for (const Done& d : ds) by[week::weekOf(d.day)].first.push_back(d.made), by[week::weekOf(d.day)].second.push_back(d.own);
  std::vector<double> made, own;
  for (const auto& [w, x] : by) made.push_back(week::mean(x.first)), own.push_back(week::mean(x.second));
  return week::record(made, own);
}

// After 52 rules tried, luck alone passes t 2; t 3 in the first half, and over the costs in the second.
inline std::string whyNot(const week::Record& first, const week::Record& second) {
  if (first.weeks < 40 || second.weeks < 40) return "too few weeks to judge it on";
  if (first.ownT < 3) return "what it adds in the first half is small enough to be luck";
  if (second.own <= 0 || second.made <= 0) return "it lost in the second half";
  return "";
}

template <class F>
std::vector<Done> only(const std::vector<Done>& ds, F f) {
  std::vector<Done> r;
  std::copy_if(ds.begin(), ds.end(), std::back_inserter(r), f);
  return r;
}

// The book that would be traded, in halves of its weeks and by reason, then the others beside it.
inline std::string report(const std::vector<Done>& ds, int wait, const std::string& book, const std::vector<std::string>& whys, const std::vector<std::string>& others) {
  using common::left, common::right, common::percent;
  const auto line = [](const std::string& name, const std::vector<Done>& of) {
    const week::Record r = weekly(of);
    std::cout << "  " << left(name, 34) << " " << right(std::to_string(of.size()), 5) << " trades, " << r.weeks << " weeks: " << percent(r.made) << " after costs; " << percent(r.own)
              << " over its like (t " << common::fixed(r.ownT, 1) << ")\n";
  };
  const auto mine = only(ds, [&](const Done& d) { return d.book == book; });
  if (mine.empty()) return "nothing to judge";
  std::vector<int> ws;
  for (const Done& d : mine) ws.push_back(week::weekOf(d.day));
  std::sort(ws.begin(), ws.end());
  const int mid = ws[ws.size() / 2];
  const auto first = only(mine, [&](const Done& d) { return week::weekOf(d.day) < mid; }), second = only(mine, [&](const Done& d) { return week::weekOf(d.day) >= mid; });
  std::cout << "bought " << wait << " minutes after: " << week::iso(ds.front().day) << " to " << week::iso(ds.back().day) << ", "
            << std::count_if(ds.begin(), ds.end(), [](const Done& d) { return d.fine; }) << " of " << ds.size() << " on 5-minute bars\n";
  line(book + ", first half", first);
  line(book + ", second half", second);
  for (const auto& w : whys) line("  " + w, only(mine, [&](const Done& d) { return d.why == w; }));
  for (const auto& o : others) line(o + " (not traded)", only(ds, [&](const Done& d) { return d.book == o; }));
  const std::string no = whyNot(weekly(first), weekly(second));
  std::cout << (no.empty() ? "  the rule may trade" : "  no money for the rule: " + no) << "\n";
  return no;
}

}  // namespace news
