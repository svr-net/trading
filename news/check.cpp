// The news rules and their replay on made-up facts and prices: it stops at the first mistake. (What synaptic reads: read.cpp check.)
#include "judge.hpp"

using namespace news;
using common::expect, common::dayOf;

static Fact fact(const std::string& subject, const std::string& kind, const std::string& object) { return {subject, true, kind, object}; }

static void theWords() {
  const Said none, up{Said::Good, "upgraded"}, down{Said::Bad, "downgraded"}, raised{Said::Good, "guidance raised"}, lowered{Said::Bad, "guidance lowered"};
  expect(said({{"boeing", false, "raise", "guidance"}}, 1) == none, "not raised: nothing");
  expect(said({fact("morgan stanley", "upgrade to", "overweight"), fact("morgan stanley", "upgrade", "micron")}, 1) == up, "an upgrade");
  expect(said({fact("intel", "downgrade at", "goldman sachs")}, 3) == down, "a downgrade, said the other way round");
  expect(said({fact("micron", "upgrade", "x")}, 4) == none, "a market column is no share's news");
  expect(said({fact("nike", "lower", "fy25 outlook")}, 1) == lowered && said({fact("micron guidance", "raise to", "billion 9")}, 1) == raised, "lowered, and raised the other way round");
  expect(said({fact("barclay", "raise", "nvidia price target")}, 1) == none, "a price target is not guidance");
  expect(said({fact("nike target", "raise on", "strong guidance")}, 1) == none, "nor one raised on it");
  expect(said({fact("micron", "guide above", "consensus")}, 1) == raised && said({fact("q2 eps", "guide below", "consensus")}, 1) == lowered, "guided above and below");
  expect(said({fact("rev", "come above", "consensus")}, 1) == none, "a past quarter's sales are not guidance");
  expect(said({fact("micron", "raise", "guidance"), fact("ubs", "downgrade", "micron")}, 1) == none, "good and bad at once");
}

static void theText() {
  expect(plain("{A:800015:L:en:K:n/a:C:0.97}!Micron raises guidance ") == "Micron raises guidance." && plain("{A:1").empty(), "IBKR's own marks taken off");
  expect(plain("Boeing won't raise, can't raise and doesn\u2019t raise") == "Boeing will not raise, can not raise and does not raise.", "what is denied, in words");
  expect(plain("Micron upgraded to Buy from Hold at B. Riley; tgt $175") == "Micron upgraded to Buy-rating from Hold-rating at B Riley; tgt 175.", "ratings and shortened names");
  expect(plain("Micron to buy Elpida") == "Micron to buy Elpida." && plain("Apple Inc. raises guidance.") == "Apple Inc raises guidance.", "what is bought is no rating");
  expect(doubtful("Nike may lower its outlook.") && doubtful("Will Nike lower its outlook?") && !doubtful("Nike lowers its outlook in Canada."), "only held possible, or asked");
}

static void theTargets() {
  using T = Target;
  expect(targetIn("Morgan Stanley reiterated Micron coverage with Overweight and target $1,175.50 from $1,150.") == T{1175.5, 1150}, "new and old");
  expect(targetIn("Micron target raised from 150 to 175 at UBS") == T{175, 150}, "the other way round");
  expect(targetIn("Nike Price Target Cut to $60.00/Share From $75.00 by UBS") == T{60, 75}, "a share");
  expect(targetIn("UBS reiterated Target coverage with Buy and target 95; Q2 due 14 May") == T{95, 0}, "Target's target, and nothing after the semicolon");
  expect(!targetIn("Micron raises Q2 guidance to 175"), "guidance is no target");
  expect(bookOf({110, 100}) == "up 10% or more" && bookOf({109, 100}) == "up less" && bookOf({90, 100}) == "down 10% or more" && bookOf({95, 100}) == "down less", "up and down");
  expect(bookOf({100, 100}).empty() && bookOf({100, 0}).empty() && bookOf({20, 200}).empty(), "no change, none known, a split");
  Readings read;
  std::vector<Headline> hs;
  for (int i = 0; i < 5; ++i) {
    const std::string share = "S" + std::to_string(i), t = "UBS reiterated " + share + " target " + std::to_string(100 + 20 * i) + ".";
    read[t] = {fact("ubs", "reiterate", common::lower(share)), fact("price target", "raise at", "ubs")};
    hs.push_back({i, share, t, 1});
  }
  const std::string later = "S1 target 150 at UBS.";
  read[later] = {fact("s1 target", "raise at", "ubs")};
  hs.push_back({86400, "S1", later, 1});
  expect(targets(hs, read) == std::vector<std::string>{"86400,S1,up 10% or more,\n"}, "a firm's own last target is the old one");
  expect(targets({hs.begin() + 1, hs.end()}, read).empty(), "under fewer than five shares it is no firm, and a target never is");
}

static void theClock() {
  const auto at = [](const char* s) { return unixOf(s).value(); };
  const long long winter = at("2026-01-05 14:35:00.0"), summer = at("2026-07-06T13:35:00");
  expect(newYork(winter).minute == 575 && newYork(summer).minute == 575, "9:35 in New York, winter and summer");
  expect(newYork(at("2026-03-08 06:59:00")).minute == 119 && newYork(at("2026-03-08 07:00:00")).minute == 180, "the clocks go forward");
  expect(newYork(at("2026-11-01 05:59:00")).minute == 119 && newYork(at("2026-11-01 06:00:00")).minute == 60, "and back");
  expect(newYork(at("2026-01-06 02:00:00")).day == dayOf("2026-01-05"), "the evening is still the day before");
  expect(!unixOf("yesterday") && !unixOf("yesterday at half past two"), "no time");
  const week::Market& us = week::markets()[0];
  const int mon = dayOf("2026-01-05");
  const std::vector<int> days = {mon, mon + 1, mon + 4, mon + 7};
  using P = Purchase;
  expect(buyOf(winter, days, 5, us) == P{0, 580, false}, "five minutes after, in the session");
  expect(buyOf(winter - 7200, days, 5, us) == P{0, 575, true}, "before the open: five minutes into it");
  expect(buyOf(winter + 7 * 3600, days, 30, us) == P{1, 600, true}, "after the close: the next session");
  expect(buyOf(winter + 6 * 3600 + 15 * 60, days, 5, us) == P{1, 575, true}, "too late in the session: the next one");
  expect(!buyOf(winter + 8 * 86400, days, 5, us), "past the prices there are");
  expect(weekEnd(days, 0) == 2 && weekEnd(days, 3) == 3, "the week's last session");
  const std::vector<week::Bar> bs = {{mon, 570, 100}, {mon, 575, 102}, {mon, 580, 103}, {mon + 4, 955, 107.1}};
  expect(std::abs(byBars(bs, mon, 580, mon + 4).value() - 0.05) < 0.000001, "from the start of the bar at that minute to the last close");
  expect(!byBars(bs, mon, 580, mon + 3) && !byBars(bs, mon + 4, 960, mon + 4), "no bars, no trade on them");
}

// Noise that is the same every time, from -1 to 1.
static double noise(long long k) {
  const double x = std::sin(static_cast<double>(k) * 12.9898 + 78.233) * 43758.5453;
  return 2 * (x - std::floor(x)) - 1;
}

// Three years of 60 shares; on every third day a share has good news, and then drifts up by `drift` a day to the week's end.
static week::Record planted(double drift) {
  std::vector<int> days;
  for (int d = dayOf("2020-01-06"), end = d + 1090; d < end; ++d)
    if (common::weekday(d) < 5) days.push_back(d);
  std::vector<Event> es;
  std::set<std::pair<int, int>> lift;
  for (std::size_t i = 260; i < days.size(); ++i) {
    if (i % 3 || common::weekday(days[i]) > 3) continue;
    const int k = static_cast<int>(i * 7 % 60);
    es.push_back({days[i] * 86400LL + 12 * 3600, k, "good", "upgraded"});
    for (int d = days[i]; d < days[i] + 5; ++d)
      if (week::weekOf(d) == week::weekOf(days[i])) lift.insert({k, d});
  }
  std::vector<week::Share> shares;
  for (int k = 0; k < 60; ++k) {
    week::Share s{"S" + std::to_string(k), {}, {}, {}, {}, {}};
    double level = 4;
    for (int d : days) {
      s.opened.push_back(level);
      level += 0.03 * noise(k * 5000 + d) + (lift.count({k, d}) ? drift : 0);
      s.day.push_back(d), s.level.push_back(level), s.close.push_back(std::exp(level)), s.traded.push_back(100000000);
    }
    shares.push_back(std::move(s));
  }
  return weekly(judge(es, shares, days, {}, "none", week::markets()[0], 5));
}

static void theReplay() {
  const week::Record found = planted(0.01), none = planted(0);
  std::cout << "planted 1% a day: " << common::percent(found.own) << " a week over its like (t " << common::fixed(found.ownT, 1) << "); nothing planted: " << common::percent(none.own) << " (t "
            << common::fixed(none.ownT, 1) << ")\n";
  expect(found.ownT > 4 && found.own > 0.015, "it finds a gain that is there");
  expect(std::abs(none.ownT) < 2.5, "and none that is not");
  expect(whyNot(found, found).empty() && !whyNot(none, found).empty() && !whyNot(found, none).empty(), "both halves must hold");
}

// The headlines' files, there and back.
static void theFiles() {
  const auto dir = std::filesystem::temp_directory_path() / ("news-check-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  common::write(dir / "A.csv", "time,provider,id,headline\n2026-01-05 14:35:00.0,P,1,\"{A:1}A, Inc. says \"\"yes\"\"\"\n2026-01-05 15:00:00.0,P,2,Both\n");
  common::write(dir / "B.csv", "time,provider,id,headline\n2026-01-05 15:00:00.0,P,2,Both\n2026-01-06 15:00:00.0,P,3,Both\n");
  const auto hs = headlines(dir);
  expect(hs.size() == 4 && hs[0].text == "A, Inc says \"yes\"." && hs[1].text == "Both." && hs[3].text == "Both.", "the headlines, as they are read");
  expect(hs[0].shares == 1 && hs[1].shares == 2 && hs[2].shares == 2 && hs[3].shares == 1, "how many shares each is filed under that day");
  const std::string body = written(hs[0], {Said::Good, "upgraded"}) + written(hs[1], {}) + written(hs[3], {Said::Bad, "downgraded"});
  expect(events(body, {{"A", 4}, {"B", 5}}) == std::vector<Event>{{hs[0].unix, 4, "good", "upgraded"}, {hs[1].unix, 4, "other", ""}, {hs[3].unix, 5, "bad", "downgraded"}}, "what they said, there and back");
  for (const char* f : {"A.csv", "B.csv"}) std::filesystem::remove(dir / f);
  std::filesystem::remove(dir);
}

int main() {
  return common::run([] {
    theWords(), theText(), theTargets(), theClock(), theFiles(), theReplay();
    std::cout << "news: OK\n";
    return 0;
  });
}
