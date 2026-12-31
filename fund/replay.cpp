// What the world fund's rule (include/bridge/fund_rules.hpp, the bridge's own) would have made on the stored prices
// (svr-net/eod's store/LSE/SWDA.json), with the index trade beside it.
//   replay EOD [FROM: 2019-01-01] [START: pounds, 50000]
//   replay check
#include <nlohmann/json.hpp>

#include "../week/common.hpp"
#include "bridge/fund_rules.hpp"

using namespace bridge;
using common::dayOf;

// A day's open and close, in pence.
struct Day {
  int day;
  double opened, close;
  bool operator==(const Day&) const = default;
};
// The index trade's (include/bridge/dip.hpp): the days it was bought and sold, what it made after costs.
struct Trade {
  int bought, sold;
  double made;
};
struct Played {
  std::vector<double> worth;
  int orders = 0;
  double costs = 0;
};

// The index trade's part of the account, at its full exposure (one CFD).
constexpr double kIndex = 0.42;
// IBKR's commission, a part of the order and at least so many pounds; half the fund's spread.
constexpr double kFee = 0.001, kCharge = 4, kHalf = 0.0005;

// The store has a few prices in pounds among those in pence, and a few that cannot be: over 15% from the close before.
static double like(double x, double last) {
  while (x > 0 && x < last / 20) x *= 100;
  while (x > last * 20) x /= 100;
  return x;
}
static std::vector<Day> cleaned(const std::vector<Day>& raw) {
  std::vector<Day> r;
  for (const Day& d : raw) {
    const double last = !r.empty() ? r.back().close : d.opened > 0 ? std::max(d.opened, d.close) : d.close;
    const double close = like(d.close, last), opened = like(d.opened, last);
    if (!(close > 0) || std::abs(close / last - 1) > 0.15) continue;
    r.push_back({d.day, opened > 0 && std::abs(opened / last - 1) <= 0.15 ? opened : close, close});
  }
  return r;
}
static std::vector<Day> readFund(const std::string& file, int from) {
  const auto price = [](const nlohmann::json& d, const char* k) { return d.contains(k) && d[k].is_number() ? d[k].get<double>() : 0.0; };
  std::vector<Day> r;
  const auto store = nlohmann::json::parse(common::read(file));
  for (const auto& [day, d] : store.items()) r.push_back({dayOf(day), price(d, "o"), price(d, "c")});
  r = cleaned(r);
  std::erase_if(r, [&](const Day& d) { return d.day < from; });
  return r;
}
// bought,sold,made: a line a trade, oldest first, under a line of names
static std::vector<Trade> readTrades(const std::string& file) {
  std::vector<Trade> r;
  const std::string body = common::read(file);
  for (const auto line : common::lines(body))
    if (const auto c = common::split(line, ','); c.size() == 3 && c[0] != "bought") r.push_back({dayOf(c[0]), dayOf(c[1]), common::number(c[2]).value()});
  return r;
}

// The account from `start` pounds in cash: one look a day at the fund's open, by the bridge's own rule; the index trade
// beside it at kIndex of the account. The money not invested earns nothing.
static Played played(const std::vector<Day>& days, const std::vector<Trade>& trades, double start) {
  Played p;
  double cash = start;
  long long shares = 0;
  std::size_t next = 0;
  for (const Day& d : days) {
    const auto n = static_cast<double>(shares);
    const double value = n * d.opened / 100, now = cash + value;
    const double beside = next < trades.size() && trades[next].bought < d.day ? kIndex * now : 0;
    const fund::Seen s{now, value + beside, value, shares, d.opened * (1 + kHalf), d.opened * (1 - kHalf), true, false};
    const fund::Move m = fund::decide(s);
    if (m.what == fund::Move::Buy || m.what == fund::Move::Sell) {
      const bool buy = m.what == fund::Move::Buy;
      const auto k = static_cast<double>(buy ? m.shares : -m.shares);
      const double paid = k * (buy ? s.ask : s.bid) / 100, fee = std::max(kCharge, kFee * std::abs(paid));
      cash -= paid + fee, p.costs += fee + std::abs(k) * d.opened * kHalf / 100;
      shares += buy ? m.shares : -m.shares, ++p.orders;
    }
    const double at = static_cast<double>(shares) * d.close / 100;
    for (; next < trades.size() && trades[next].sold <= d.day; ++next)
      if (trades[next].bought >= days[0].day) cash += trades[next].made * kIndex * (cash + at);
    p.worth.push_back(cash + at);
  }
  return p;
}
static double worst(const std::vector<double>& worth) {
  double peak = 0, fall = 0;
  for (double x : worth) peak = std::max(peak, x), fall = std::min(fall, x / peak - 1);
  return fall;
}

// The account's risk limits (config/risk.json) on the way: the days it lost 1%, and the times it stood 8% under its highest
// value, counted afresh after each.
static std::pair<int, int> stops(const std::vector<double>& worth) {
  int lost = 0, halted = 0;
  double peak = worth[0];
  for (std::size_t i = 1; i < worth.size(); ++i) {
    lost += worth[i] <= worth[i - 1] * 0.99, peak = std::max(peak, worth[i]);
    if (worth[i] <= peak * 0.92) ++halted, peak = worth[i];
  }
  return {lost, halted};
}

static void said(const std::string& name, const std::vector<Day>& days, const Played& p, double start) {
  const auto percent = [](double x) { return common::percent(x, 1); };
  const double years = (days.back().day - days.front().day) / 365.25;
  std::string by;
  double before = start;
  for (std::size_t i = 0; i < days.size(); ++i) {
    const std::string year = common::iso(days[i].day).substr(0, 4);
    if (i + 1 == days.size() || year != common::iso(days[i + 1].day).substr(0, 4)) by += " " + year.substr(2) + ":" + percent(p.worth[i] / before - 1), before = p.worth[i];
  }
  const auto [lost, halted] = stops(p.worth);
  std::cout << common::left(name, 34) << " " << percent(std::exp(std::log(p.worth.back() / start) / years) - 1) << " a year, worst fall " << percent(worst(p.worth)) << ", " << p.orders
            << " orders, costs " << percent(p.costs / start) << " in all; " << lost << " days down 1%, " << halted << " times 8% under |" << by << "\n";
}

static int check() {
  const auto line = [](double step) {
    std::vector<Day> r;
    for (int i = 0; i < 300; ++i) r.push_back({i, 10000 + step * i, 10000 + step * i});
    return r;
  };
  const Played still = played(line(0), {}, 50000), rose = played(line(100), {}, 50000), fell = played(line(-25), {}, 50000), beside = played(line(0), {{10, 12, 0.01}}, 50000);
  using common::expect;
  expect(still.orders == 1 && std::abs(still.worth.back() / 50000 - 1) < 0.001, "a price that stands still: bought once, its costs lost");
  expect(rose.orders > 2 && rose.worth.back() > 60000 && worst(rose.worth) > -0.002, "a rising price: sold back to its part, and again");
  expect(fell.orders > 2 && fell.worth.back() < 40000, "a falling price: bought back to its part");
  expect(std::abs(worst({1, 2, 1, 3}) + 0.5) < 1e-9, "the worst fall is from the highest before it");
  expect(std::abs(beside.worth.back() / still.worth.back() - 1 - 0.01 * kIndex) < 0.0001, "the index trade beside it, at its part of the account");
  expect(cleaned({{0, 100, 10000}, {1, 101, 102}, {2, 10300, 10250}, {3, 20000, 20000}}) == std::vector<Day>{{0, 10000, 10000}, {1, 10100, 10200}, {2, 10300, 10250}},
         "pounds among pence, and a price that cannot be");
  std::cout << "the world fund's replay: OK\n";
  return 0;
}

int main(int n, char** args) {
  return common::run([&] {
    if (n == 2 && std::string(args[1]) == "check") return check();
    if (n < 2) {
      std::cerr << "replay EOD [FROM 2019-01-01] [START 50000] | check\n";
      return 2;
    }
    const std::string eod = args[1];
    const double start = n > 3 ? common::number(args[3]).value_or(50000) : 50000;
    const auto days = readFund(eod + "/store/LSE/SWDA.json", dayOf(n > 2 ? args[2] : "2019-01-01"));
    if (days.size() < 2) throw std::runtime_error("no days of the fund from then on");
    std::cout << days.size() << " days from " << common::iso(days.front().day) << " to " << common::iso(days.back().day) << "\n";
    said("the fund at a quarter, alone", days, played(days, {}, start), start);
    said("and the index trade", days, played(days, readTrades(eod + "/research/index-trades.csv"), start), start);
    return 0;
  });
}
