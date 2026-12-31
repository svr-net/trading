// A comment on every share, every week, written by rule from what was known at the time: how it moved against its like, how
// heavily it traded, where it stands in its year, and what was said of it. And whether such comments tell what comes next:
// the forecast is what followed the same comment before, leaning on the shorter one. (By rule, because whoever comments on
// the past by hand knows how it went on.)
//   comment check                      can it learn? A comment planted with a gain after it is found, and none where none is
//   comment judge EOD [SAID.CSV]       US shares: each week the 20 best forecasts bought at the first open, sold at the last close
//   comment now EOD MARKET SAID SHARES the comments on the last prices stored (SAID: said.csv, or "-"; SHARES: MU,NKE or "loud", the ten loudest)
#include "judge.hpp"

using namespace news;
using common::left, common::right, common::percent, common::fixed;

constexpr double kLean = 200;

enum class Move { FellHard, Fell, HeldStill, Rose, RoseHard };
enum class Place { Low, Between, High };
enum class Heard { NotKnown, Nobody, Good, Bad, Other };  // NotKnown: before the headlines the store has

struct Comment {
  Move move;
  bool heavy;
  Place place;
  Heard heard;
};

// ---- the words
static std::string words(Move m) {
  switch (m) {
    case Move::FellHard: return "fell hard against shares like it";
    case Move::Fell: return "fell against shares like it";
    case Move::HeldStill: return "moved with shares like it";
    case Move::Rose: return "rose against shares like it";
    case Move::RoseHard: return "rose hard against shares like it";
  }
  return "";
}
static std::string words(Place p) { return p == Place::Low ? ", near its low of the year" : p == Place::High ? ", near its high of the year" : ""; }
static std::string words(Heard h) {
  switch (h) {
    case Heard::NotKnown: return "";
    case Heard::Nobody: return "; nobody said why";
    case Heard::Good: return "; the news was good";
    case Heard::Bad: return "; the news was bad";
    case Heard::Other: return "; there was news, neither good nor bad";
  }
  return "";
}
static std::string without(const Comment& c) { return words(c.move) + (c.heavy ? " on heavy trading" : "") + words(c.place); }
static std::string sentence(const std::string& share, const Comment& c) { return share + " " + without(c) + words(c.heard) + "."; }

// The comment, and the shorter ones it leans on, the shortest first.
static std::vector<std::string> lengths(const Comment& c) {
  std::vector<std::string> r = {words(c.move), without(c)};
  if (c.heard != Heard::NotKnown) r.push_back(sentence("", c));
  return r;
}

// ---- what it is made from
static Move moveOf(double usualWeeks) {
  return usualWeeks < -1.5 ? Move::FellHard : usualWeeks < -0.5 ? Move::Fell : usualWeeks <= 0.5 ? Move::HeldStill : usualWeeks <= 1.5 ? Move::Rose : Move::RoseHard;
}
static Place placeOf(const week::Share& s, int p) {
  const auto [low, high] = std::minmax_element(s.level.begin() + std::max(0, p - 251), s.level.begin() + p + 1);
  const double at = (s.level[p] - *low) / std::max(0.000001, *high - *low);
  return at >= 0.8 ? Place::High : at <= 0.2 ? Place::Low : Place::Between;
}

struct News {
  int from = 1 << 30;
  std::vector<int> days;
  std::vector<std::string> books;
};

// What was said of a share from after session `since` to the open of `first`.
static Heard heardOf(const News& n, int since, int first) {
  if (since < n.from) return Heard::NotKnown;
  bool good = false, bad = false, any = false;
  for (std::size_t i = static_cast<std::size_t>(week::before(n.days, since + 1) + 1); i < n.days.size() && n.days[i] < first; ++i)
    any = true, good = good || n.books[i] == "good", bad = bad || n.books[i] == "bad";
  return !any ? Heard::Nobody : good && !bad ? Heard::Good : bad && !good ? Heard::Bad : Heard::Other;
}

// Each share's news by the day it can first be acted on at an open (a headline after 9:30 in New York: the day after). Known
// from the share's first headline on; for a share without any, from the middle one of the others' firsts.
static std::vector<News> newsOf(const std::vector<Event>& es, std::size_t shares) {
  std::vector<News> out(shares);
  for (const Event& e : es) {
    const Clock c = newYork(e.unix);
    const int day = c.day + (c.minute >= 570);
    News& n = out[e.share];
    if (n.days.empty()) n.from = day;
    n.days.push_back(day), n.books.push_back(e.book);
  }
  std::vector<int> firsts;
  for (const News& n : out)
    if (!n.days.empty()) firsts.push_back(n.from);
  std::sort(firsts.begin(), firsts.end());
  for (News& n : out)
    if (n.days.empty() && !firsts.empty()) n.from = firsts[firsts.size() / 2];
  return out;
}

struct Seen {
  int share;
  double vol, week;
  Comment comment;
};

// The market's comments before the open of `first`.
static std::vector<Seen> comments(const std::vector<week::Share>& shares, const std::vector<News>& news, int first, const week::Market& m) {
  const auto looks = common::each(shares.size(), [&](std::size_t k) { return week::look(shares[k], first); });
  std::vector<int> ids;
  std::vector<week::Look> ls;
  for (std::size_t k = 0; k < shares.size(); ++k)
    if (looks[k] && week::tradeable(*looks[k], m)) ids.push_back(static_cast<int>(k)), ls.push_back(*looks[k]);
  return common::each(ids.size(), [&](std::size_t q) {
    const week::Share& s = shares[ids[q]];
    const week::Look& l = ls[q];
    const int p = week::before(s.day, first);
    std::vector<double> like;
    for (const auto& o : ls)
      if (std::abs(std::log(o.vol / l.vol)) < 0.15) like.push_back(o.week);
    const double own = (l.week - week::mean(like)) / (l.vol * std::sqrt(5.0));
    const bool heavy = week::mean({s.traded.begin() + p - 4, s.traded.begin() + p + 1}) > 1.5 * l.turnover;
    return Seen{ids[q], l.vol, own, {moveOf(own), heavy, placeOf(s, p), news.empty() ? Heard::NotKnown : heardOf(news[ids[q]], s.day[p - 5], first)}};
  });
}

// ---- what followed the same comment before: how often it was made, and the sum of what followed
using Past = std::map<std::string, std::pair<double, double>>;

static void learn(Past& past, const Comment& c, double followed) {
  for (const auto& key : lengths(c)) past[key].first += 1, past[key].second += followed;
}
static double forecast(const Past& past, const Comment& c) {
  double f = 0;
  for (const auto& key : lengths(c))
    if (const auto it = past.find(key); it != past.end()) f = (it->second.second + kLean * f) / (it->second.first + kLean);
  return f;
}

struct Told {
  std::vector<week::Week> weeks;
  std::size_t comments = 0;
  Past past;
};

// The weeks from day `from` on, each year forecast from the comments of the weeks before it.
static Told weeksTold(const std::vector<week::Share>& shares, const std::vector<News>& news, const week::Market& m, int from, std::size_t most) {
  const auto days = week::sessions(shares);
  Told told;
  std::vector<std::pair<Comment, double>> waiting;
  int year = 0;
  for (int i = 0, j; i < static_cast<int>(days.size()); i = j + 1) {
    j = weekEnd(days, i);
    const int first = days[i], last = days[j];
    if (const int y = static_cast<int>(common::dateOf(first).year()); y != year) {
      year = y;
      for (const auto& [c, followed] : waiting) learn(told.past, c, followed);
      waiting.clear();
    }
    if (common::weekday(last) < 3 || j == i) continue;
    std::vector<Seen> there;
    std::vector<double> made;
    for (const Seen& c : comments(shares, news, first, m))
      if (const auto r = week::held(shares[c.share], first, last)) there.push_back(c), made.push_back(*r);
    if (there.size() < 30) continue;
    const auto peers = common::each(there.size(), [&](std::size_t a) {
      double sum = 0, n = 0;
      for (std::size_t o = 0; o < there.size(); ++o)
        if (std::abs(std::log(there[o].vol / there[a].vol)) < 0.15) sum += made[o], n += 1;
      return sum / std::max(1.0, n);
    });
    told.comments += there.size();
    if (first >= from) {
      std::vector<double> says;
      for (const Seen& c : there) says.push_back(forecast(told.past, c.comment));
      week::Week w{first, {}};
      for (int a : week::best(says, most))
        if (says[a] > 0) w.trades.push_back({there[a].share, made[a], peers[a], week::Act::LastClose, false});
      if (!w.trades.empty()) told.weeks.push_back(std::move(w));
    }
    for (std::size_t a = 0; a < there.size(); ++a) waiting.emplace_back(there[a].comment, made[a] - peers[a]);
  }
  return told;
}

static void say(const std::string& name, const week::Record& r) {
  std::cout << "  " << left(name, 26) << " " << right(std::to_string(r.weeks), 4) << " weeks: " << percent(r.made) << " after costs; " << percent(r.own) << " over its like (t " << fixed(r.ownT, 1) << ")\n";
}

// What followed each comment, before costs, the most telling first.
static void show(const Past& past, std::size_t most) {
  std::vector<std::pair<std::string, std::pair<double, double>>> of;
  for (const auto& x : past)
    if (x.second.first >= 200) of.push_back(x);
  const auto telling = [](const auto& x) { return std::abs(x.second.second) / std::sqrt(x.second.first); };
  std::stable_sort(of.begin(), of.end(), [&](const auto& a, const auto& b) { return telling(a) > telling(b); });
  for (std::size_t i = 0; i < std::min(most, of.size()); ++i)
    std::cout << "    " << right(fixed(of[i].second.first, 0), 6) << " times " << percent(of[i].second.second / of[i].second.first) << "   " << common::trim(of[i].first) << "\n";
}

// ---- can it learn
static double noise(long long k) {
  const double x = std::sin(static_cast<double>(k) * 12.9898 + 78.233) * 43758.5453;
  return 2 * (x - std::floor(x)) - 1;
}
static bool falls(int k, int w) { return noise(k * 101 + w * 53) > 0.6; }

// 80 made-up shares over seven years. In one week of five, at random, one falls hard; half the time somebody says something.
// Only where nobody did, `drift` a day the week after.
static week::Record planted(double drift) {
  const int start = common::dayOf("2015-01-05");
  std::vector<week::Share> shares;
  std::vector<Event> es;
  for (int k = 0; k < 80; ++k) {
    week::Share s{"S" + std::to_string(k), {}, {}, {}, {}, {}};
    double level = 4;
    es.push_back({start * 86400LL + 43200, k, "other", ""});
    for (int d = start; d < start + 2555; ++d) {
      if (common::weekday(d) > 4) continue;
      const int w = week::weekOf(d);
      s.opened.push_back(level);
      level += 0.02 * noise(k * 7919LL + d * 13LL);
      if (falls(k, w)) {
        level -= 0.012;
        if (noise(k * 31 + w * 17) > 0 && common::weekday(d) == 2) es.push_back({d * 86400LL + 43200, k, "other", ""});
      }
      if (falls(k, w - 1) && noise(k * 31 + (w - 1) * 17) <= 0) level += drift;
      s.day.push_back(d), s.level.push_back(level), s.close.push_back(std::exp(level)), s.traded.push_back(100000000);
    }
    shares.push_back(std::move(s));
  }
  std::stable_sort(es.begin(), es.end(), [](const Event& a, const Event& b) { return a.unix < b.unix; });
  return week::judged(weeksTold(shares, newsOf(es, 80), week::markets()[0], start + 900, 5).weeks, 0);
}

static int check() {
  using common::expect;
  const Comment c{Move::FellHard, true, Place::Low, Heard::Nobody};
  expect(sentence("MU", c) == "MU fell hard against shares like it on heavy trading, near its low of the year; nobody said why.", "a comment");
  expect(lengths(c).size() == 3 && lengths({Move::Rose, false, Place::High, Heard::NotKnown}).size() == 2, "what it leans on");
  expect(moveOf(-1.6) == Move::FellHard && moveOf(0) == Move::HeldStill && moveOf(1.6) == Move::RoseHard, "its moves");
  const News n{10, {10, 14, 15, 21}, {"other", "good", "good", "bad"}};
  expect(heardOf(n, 13, 20) == Heard::Good && heardOf(n, 13, 22) == Heard::Other && heardOf(n, 15, 21) == Heard::Nobody && heardOf(n, 9, 20) == Heard::NotKnown, "what was said");
  const week::Record found = planted(0.004), none = planted(0);
  say("a comment planted", found), say("none planted", none);
  expect(found.ownT > 4 && std::abs(none.ownT) < 2.5, "it learns what is there, and nothing where nothing is");
  return 0;
}

// ---- the stores
static int now(const std::string& eod, const std::string& market, const std::string& said, const std::string& which) {
  for (const week::Market& m : week::markets()) {
    if (m.name != market) continue;
    auto shares = week::readDays(eod + "/ibkr/" + market + "/daily");
    // the newest session that 30 shares or more have
    std::vector<int> ends;
    for (const auto& s : shares) ends.push_back(s.day.back());
    std::sort(ends.begin(), ends.end());
    const int last = ends[ends.size() > 30 ? ends.size() - 30 : 0];
    std::erase_if(shares, [&](const week::Share& s) { return s.day.back() != last; });
    for (auto& s : shares)  // the session to come, so that what is known at the last close is what is told
      s.day.push_back(last + 1), s.close.push_back(s.close.back()), s.opened.push_back(s.level.back()), s.level.push_back(s.level.back()), s.traded.push_back(s.traded.back());
    std::vector<News> news;
    if (said != "-") news = newsOf(events(common::read(said), idsOf(shares)), shares.size());
    auto all = comments(shares, news, last + 1, m);
    if (which == "loud") {
      std::stable_sort(all.begin(), all.end(), [](const Seen& a, const Seen& b) { return std::abs(a.week) > std::abs(b.week); });
      if (all.size() > 10) all.erase(all.begin() + 10, all.end());
    } else {
      const auto names = split(which, ',');
      std::erase_if(all, [&](const Seen& c) { return std::find(names.begin(), names.end(), shares[c.share].name) == names.end(); });
    }
    std::cout << "after the close of " << week::iso(last) << ":\n";
    for (const Seen& c : all) std::cout << "  " << sentence(shares[c.share].name, c.comment) << "\n";
  }
  return 0;
}

static int judgeAll(const std::string& eod, const std::string& said) {
  const week::Market& m = week::markets()[0];
  const auto shares = week::readDays(eod + "/ibkr/US/daily");
  std::vector<News> news;
  int from = common::dayOf("2018-01-01");
  if (!said.empty()) {
    news = newsOf(events(common::read(said), idsOf(shares)), shares.size());
    std::vector<int> firsts;
    for (const News& n : news) firsts.push_back(n.from);
    std::sort(firsts.begin(), firsts.end());
    from = std::max(from, firsts[firsts.size() / 2] + 365);
  }
  const Told t = weeksTold(shares, news, m, from, 20);
  if (t.weeks.size() < 4) throw std::runtime_error("too few weeks to judge it on");
  const auto mid = static_cast<long>(t.weeks.size() / 2);
  std::cout << t.comments << " comments; the halves from " << week::iso(t.weeks[0].day) << " and " << week::iso(t.weeks[static_cast<std::size_t>(mid)].day) << "\n";
  say("the best 20, first half", week::judged({t.weeks.begin(), t.weeks.begin() + mid}, week::roundTrip(m)));
  say("the best 20, second half", week::judged({t.weeks.begin() + mid, t.weeks.end()}, week::roundTrip(m)));
  std::cout << "  what followed, before costs, over its like in the week after:\n";
  show(t.past, 8);
  return 0;
}

int main(int n, char** args) {
  return common::run([&] {
    const std::vector<std::string> a(args + 1, args + n);
    if (a.size() == 1 && a[0] == "check") return check();
    if (a.size() == 5 && a[0] == "now") return now(a[1], a[2], a[3], a[4]);
    if ((a.size() == 2 || a.size() == 3) && a[0] == "judge") return judgeAll(a[1], a.size() == 3 ? a[2] : "");
    std::cerr << "comment check | judge EOD [SAID.CSV] | now EOD MARKET SAID|- SHARES|loud\n";
    return 2;
  });
}
