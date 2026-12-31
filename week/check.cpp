// The week's rules and the replay on made-up prices; it stops at the first mistake.
#include "weeks.hpp"

using namespace week;
using common::expect, common::dayOf;

static Check checkOf(bool first, bool last, int since, int left, int sessions, double move) { return {first, last, since, left, sessions, move, 0.02}; }
static bool near(double a, double b) { return std::abs(a - b) < 1e-9; }

// The week: bought on its first day alone, sold at its last close whatever else is true.
static void theWeek() {
  expect(enter(checkOf(true, false, 5, 385, 0, 0)) == Act::Buy, "bought five minutes after the week's first open");
  expect(enter(checkOf(true, false, 0, 390, 0, 0)) == Act::Wait, "not at the open itself");
  expect(enter(checkOf(true, false, 365, 25, 0, 0)) == Act::Wait, "not in the last half hour");
  expect(enter(checkOf(false, false, 60, 330, 0, 0)) == Act::Wait, "not later in the week");
  expect(enter(checkOf(true, true, 60, 330, 0, 0)) == Act::Wait, "not in a week of one session");
  expect(leave(checkOf(false, true, 385, 5, 5, 0.03), 0) == Act::LastClose, "all sold at the week's last close");
  expect(leave(checkOf(false, true, 385, 5, 2, -0.2), 2) == Act::LastClose, "the week's end comes before the stop");
  expect(leave(checkOf(false, true, 380, 10, 5, 0), 0) == Act::Hold, "not before it");
  expect(leave(checkOf(false, false, 385, 5, 5, 0), 0) == Act::FiveSessions, "five sessions at most");
  expect(leave(checkOf(false, false, 5, 385, 6, 0), 0) == Act::FiveSessions, "a sixth is sold at once");
  expect(leave(checkOf(false, false, 60, 330, 2, -0.05), 2) == Act::Stop, "two usual days down");
  expect(leave(checkOf(false, false, 60, 330, 2, -0.05), 0) == Act::Hold, "no stop asked for");
  expect(leave(checkOf(false, false, 60, 330, 2, -0.03), 2) == Act::Hold, "over the stop");
}

static void theChoice() {
  expect(placed({3, 1, 2}) == std::vector<double>{1, 0, 0.5}, "places");
  const auto s = scores({{0.5, -0.1, 0.02, 1}, {0.5, 0.1, 0.02, 1}, {-0.5, -0.05, 0.02, 1}});
  expect(s[0] > s[1] && s[0] > s[2], "a year's winner that fell this week first");
  expect(best(s, 1) == std::vector<int>{0} && best(s, 9).size() == 3, "at most the places there are");
  const Market uk{"UK", 480, 990, 200, 0.001, 0.002, 0.005, 0.004};
  expect(near(roundTrip(uk), 0.013), "both sides' commission at its least, the tax and the spread");
  expect(!tradeable({0, 0, 0.02, 199}, uk) && tradeable({0, 0, 0.02, 201}, uk), "enough of it trades");
}

static void theMoney() {
  const Record good{400, 0.004, 3, 0.002, 2.5}, kept{26, 0.001, 0.4, 0.001, 0.3};
  expect(refused(good, kept).empty(), "it may");
  expect(!refused({100, 0.004, 3, 0.002, 2.5}, kept).empty(), "too few weeks");
  expect(refused({400, 0.005, 2.7, 0.0006, 0.6}, kept) == "what its picks add is small enough to be luck", "a rising market is not the rule's own gain");
  expect(refused({400, 0.005, 2.7, -0.0006, -0.6}, kept) == "its picks do not earn their costs", "nor when they cost more than they add");
  expect(!refused(good, {5, 0.01, 2, 0.01, 2}).empty(), "too few weeks kept aside");
  expect(!refused(good, {25, -0.009, -0.7, 0.001, 0.2}).empty(), "it lost in the weeks kept aside");
  expect(!refused(good, {25, 0.009, 0.7, -0.001, -0.2}).empty(), "it did worse than its like in them");
  expect(near(tOf({1, 3}), 2 * std::sqrt(2.0)) && tOf({1, 1}) == 0 && mean({}) == 0, "the mean in its errors");
}

// One share's checks, a bar each: Monday 2026-06-01 to Friday the 5th.
static void theChecks() {
  const Market& us = markets()[0];
  const int mon = dayOf("2026-06-01");
  const std::vector<int> days = {mon, mon + 1, mon + 2, mon + 3, mon + 4};
  expect(common::weekday(mon) == 0 && weekOf(mon) == weekOf(mon + 6) && weekOf(mon) != weekOf(mon - 1) && iso(mon) == "2026-06-01", "a week starts on Monday");
  const std::vector<Bar> full = {{mon, 570, 100}, {mon, 575, 101}, {mon + 1, 570, 95}, {mon + 1, 575, 94}, {mon + 4, 950, 109}, {mon + 4, 955, 110}};
  const auto made = [&](const std::vector<Bar>& bs, double stop) { return checked(us, bs, days, 0.02, stop).value_or(Trade{0, NAN, 0, Act::Wait, false}); };
  expect(near(made(full, 0).made, 0.09) && made(full, 0).why == Act::LastClose, "from Monday's first bar to five minutes before Friday's close");
  expect(near(made(full, 2).made, -0.06) && made(full, 2).why == Act::Stop, "the stop sells at the check after");
  expect(near(made({{mon, 570, 100}, {mon + 4, 770, 104}, {mon + 4, 775, 105}}, 0).made, 0.04), "an early close is the week's last");
  expect(!checked(us, {full.begin(), full.begin() + 4}, days, 0.02, 0) && !checked(us, {}, days, 0.02, 0), "no bars on the last day, or at all: not judged on them");
  expect(!checked(us, {{mon, 570, 100}, {mon + 1, 570, 25}, {mon + 4, 955, 26}}, days, 0.02, 0), "a split among them");
  const std::string file = R"({"complete":true,"days":{"2026-06-01":[["09:30",3.0,1.0,2.5,2.0,9.0],["09:35",3.0,1.0,2.75]],"2026-06-02":[["09:30",4.0,3.0,3.5]]}})";
  const auto of = [&](int day) {
    std::vector<Bar> r;
    barsOf(file, day, r);
    return r;
  };
  expect(of(mon) == std::vector<Bar>{{mon, 570, 2.5}, {mon, 575, 2.75}} && of(mon + 1) == std::vector<Bar>{{mon + 1, 570, 3.5}}, "a file's day");
  expect(of(mon + 2).empty(), "a day it does not have");
}

// Forty shares over two years of weekdays; the first splits four for one on the way.
static void theStore() {
  const auto dir = std::filesystem::temp_directory_path() / ("week-check-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const int from = dayOf("2024-06-03");
  std::string body = "date,ticker,open,high,low,close,volume\n";
  long long seed = 7;
  std::vector<double> price;
  for (int i = 0; i < 40; ++i) price.push_back(50.0 + i);
  for (int d = from; d < from + 730; ++d) {
    if (common::weekday(d) > 4) continue;
    if (d == from + 700) price[0] /= 4;
    for (int i = 0; i < 40; ++i) {
      seed = (seed * 1103515245 + 12345) % 2147483648;
      const double open = price[i];
      price[i] = open * (1 + (static_cast<double>(seed % 1000) / 1000 - 0.5) * 0.04);
      body += iso(d) + ",S" + std::to_string(i) + "," + common::fixed(open, 10) + ",0,0," + common::fixed(price[i], 10) + ",9000000\n";
    }
  }
  common::write(dir / "2024-06.csv", body);
  const auto shares = readDays(dir);
  expect(shares.size() == 40 && shares[0].name == "S0", "every share is read");
  expect(std::abs(shares[0].level.back() - shares[0].level.front()) < 1, "the split is no fall");
  expect(!look(shares[1], shares[1].day[200]) && look(shares[1], shares[1].day[300]), "a year is needed");
  Share later = shares[1];
  for (std::size_t i = 300; i < later.level.size(); ++i) later.level[i] = 99, later.traded[i] = 0;
  expect(look(later, later.day[300]) == look(shares[1], later.day[300]), "nothing after the choice is known at it");
  const auto ws = weeksOf(markets()[0], shares, dir.string(), 0, 5);
  expect(ws.size() > 40, "a year of weeks");
  for (const Week& w : ws) {
    expect(w.trades.size() == 5 && common::weekday(w.day) == 0, "five shares every week, on its Monday");
    for (const Trade& t : w.trades) expect(std::abs(t.made) < 0.12 && !t.checked, "no trade is a split's");
  }
  std::filesystem::remove(dir / "2024-06.csv"), std::filesystem::remove(dir);
}

int main() {
  return common::run([] {
    theWeek(), theChoice(), theMoney(), theChecks(), theStore();
    std::cout << "the week's rules: OK\n";
    return 0;
  });
}
