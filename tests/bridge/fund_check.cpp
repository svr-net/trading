// The world fund (bridge/fund.hpp) against the stand-in IBKR, every order through the account's risk limits as at IBKR: its
// rules on made-up accounts; bought to a quarter, left alone, sold back; no order on what cannot be read, with
// buying off or on margin; an order that does not fill is taken back, a part of one is not bought again the same day; the
// UK's record never counts it. And the share books' loss budget (bridge/books.hpp)
// on the history's reports: which markets pause, when they buy again, and what is not counted.
#include <unistd.h>

#include <filesystem>
#include <iostream>
#include <string>

#include "bridge/books.hpp"
#include "bridge/fake_broker.hpp"
#include "bridge/fills.hpp"
#include "bridge/fund.hpp"
#include "bridge/steps.hpp"

using namespace bridge;
namespace fs = std::filesystem;

static int bad = 0;
static void expect(bool ok, const std::string& what, const std::string& why = "") {
  std::cout << what << (why.empty() ? "" : ": " + why) << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}
static bool says(const std::string& s, const std::string& x) { return s.find(x) != std::string::npos; }

static fs::path dir;
static const double kNone = NAN;

// An account of 50,000 pounds. An order within the ask fills at it: all of it, or `fills` shares.
struct Account : test::FakeBroker {
  double value = 50000, fills = 1e9, price = 10000;
  bool quoted = true, steps = true;  // `steps`: IBKR answers what the price's steps are
  Account() { shorts = true; }
  std::vector<std::string> accounts() const override { return {"DU0"}; }
  std::map<std::string, std::string> accountValues() const override {
    if (value <= 0) return {};
    return {{"NetLiquidation:GBP", std::to_string(value)}, {"$LEDGER-ExchangeRate:USD", "0.75"}};
  }
  std::vector<Holding> portfolio() override {  // as IBKR has it: a London share's value in pounds
    auto r = FakeBroker::portfolio();
    for (auto& h : r) h.value = h.share.secType == "CFD" ? 0 : h.qty * (h.share.symbol == risk::kFund ? price : h.avgCost) / 100;
    return r;
  }
  std::vector<std::map<std::string, double>> quotes(const std::vector<Share>& ss) override {
    if (!quoted) return FakeBroker::quotes(ss);
    return std::vector<std::map<std::string, double>>(ss.size(), {{"ask", price}, {"bid", price * 0.999}, {"last", price}});
  }
  Ticks ticks(const Share&) override { return steps ? Ticks{{{0, 0.5}, {10000, 1}}, 0.01, 1} : Ticks{{}, 0.01, 1}; }
  double referenceClose(const Share& s) override { return quoted ? FakeBroker::referenceClose(s) : NAN; }
  int place(const Share& s, const NewOrder& o) override {
    std::string why;
    {
      const risk::Lock lock(dir);
      why = risk::refused(*this, s, o, dir);
    }
    const int id = FakeBroker::place(s, o);
    T* t = trades.back().get();
    if (!why.empty()) t->status = "Inactive", t->log.push_back(risk::kSays + why);
    else if (std::fabs(o.limit - std::round(o.limit)) > 1e-9) t->status = "Inactive", t->log.push_back("IBKR: 110: The price does not conform to the minimum price variation for this contract.");
    else if (fills > 0 && (o.action == "BUY" ? o.limit >= price : o.limit <= price * 0.999)) fill(t, std::min(fills, o.qty), o.action == "BUY" ? price : price * 0.999);
    return id;
  }
  double has() {
    for (const auto& p : positions())
      if (p.share.symbol == risk::kFund) return p.qty;
    return 0;
  }
  void nextDay() { fillsFrom = fillList.size(); }
};

struct Look {
  bool done, acted;
  std::string said;
};
static Look look(Account& a, const std::string& day, bool buys = true) {
  fund::Fund f(a, day, dir / "fund.json");
  const auto [done, said] = f.run(buys);
  return {done, f.acted(), said};
}
static ojson state() { return ojson::parse(std::ifstream(dir / "fund.json")); }
static void fresh() {
  for (const char* f : {"fund.json", "risk-state.json", "risk.json"}) fs::remove(dir / f);
}

// ---- the rules alone (fund_rules.hpp, books_rules.hpp)
// An account of 50,000 pounds that holds `shares` of the fund at 100 pounds, and `beside` pounds of other things.
fund::Seen account(long long shares, double beside = 0) {
  const double value = static_cast<double>(shares) * 100;
  return {50000, value + beside, value, shares, 10000, 9990, true, false};
}
long long moved(const fund::Seen& s) {
  const fund::Move m = fund::decide(s);
  return m.what == fund::Move::Buy ? m.shares : m.what == fund::Move::Sell ? -m.shares : 0;
}
bool waits(const fund::Seen& s) { return fund::decide(s).what == fund::Move::Wait; }

void rules() {
  const auto with = [](fund::Seen s, auto change) { return change(s), s; };
  expect(moved(account(0)) == 124 && 124 * fund::dearest(10000) / 100 <= 12500, "nothing held: bought up to a quarter, never over it, at the most an order may pay");
  expect(moved(account(99)) == 25 && moved(account(100)) == 0, "19.8%: bought up to its part; 20%: left alone");
  expect(moved(account(125)) == 0 && moved(account(150)) == 0, "a quarter and 30%: left alone");
  expect(moved(account(151)) == -26 && moved(account(500)) == -375, "30.2% and far over: sold down to its part, never all of it");
  expect(fund::decide(account(125)).why == "25.0% of the account, as it should be", "it says where it stands");
  const auto off = [](fund::Seen& s) { s.buying = false; };
  const auto done = [](fund::Seen& s) { s.traded = true; };
  expect(moved(with(account(0), off)) == 0 && moved(with(account(200), off)) == -75, "buying off: nothing bought, still sold down to its part");
  expect(moved(with(account(0), done)) == 0 && moved(with(account(200), done)) == 0, "one order a day, even when the account does not show it yet");
  expect(moved(account(0, 40000)) == 99 && moved(account(0, 43751)) == 0 && moved(account(0, 60000)) == 0, "the account's own money only, and not when less than half of it fits");
  expect(!waits(account(0, 60000)) && !waits(account(125)), "decided for the day");
  for (const double x : {kNone, 0.0, -1.0}) expect(waits(with(account(0), [&](fund::Seen& s) { s.worth = x; })), "no value of the account: nothing done");
  for (const double x : {kNone, 0.0, 100.0, 1999.0}) {
    expect(waits(with(account(0), [&](fund::Seen& s) { s.ask = x; })), "a price in pounds, or none: nothing bought");
    expect(waits(with(account(200), [&](fund::Seen& s) { s.bid = x; })), "a price in pounds, or none: nothing sold");
  }
  expect(waits(with(account(0), [](fund::Seen& s) { s.everything = kNone; })), "the other positions' value unknown: nothing bought");
  expect(waits(with(account(125), [](fund::Seen& s) { s.fund = 0; })) && waits(with(account(0), [](fund::Seen& s) { s.fund = 5000; })), "shares without a value, a value without shares");
  expect(waits(with(account(0), [](fund::Seen& s) { s.bid = 11000; })), "quotes that cross");
}

// Every price from 2,000 to 40,000 pence: the limit is one London takes, no worse than the quote and at most kPast beyond it.
void theSteps() {
  bool tens = true, near = true;
  for (int k = 1; k < 76000; ++k) {
    const double p = fund::kPence + 0.5 * k, up = fund::dearest(p), down = fund::cheapest(p);
    tens = tens && std::fmod(up, 10) == 0 && std::fmod(down, 10) == 0;
    near = near && up >= p && up <= p * (1 + fund::kPast) && down <= p && down >= p * (1 - fund::kPast);
  }
  expect(tens, "every price: a limit in round tens of pence");
  expect(near, "every price: between the quote and a little beyond");
}

// Every account from empty to full, at every price the fund may have: the order leaves it in its band, within the money.
void everyAccount() {
  bool over = false, money = false, under = false, band = false;
  for (const double net : {5000.0, 50000.0, 1000000.0})
    for (const double price : {2100.0, 10243.0, 48000.0})
      for (int k = 0; k <= 100; ++k)
        for (int b = 0; b <= 100; ++b) {
          const auto shares = static_cast<long long>(net * k / 100 / (price / 100));
          const double value = static_cast<double>(shares) * price / 100, all = value + net * b / 100;
          const long long n = moved({net, all, value, shares, price, price, true, false});
          const double after = value + static_cast<double>(n) * price / 100;
          over = over || n < -shares;
          money = money || (n > 0 && (after > fund::kPart * net + 0.01 || all + static_cast<double>(n) * fund::dearest(price) / 100 > net + 0.01));
          under = under || (n < 0 && after < fund::kPart * net - 0.01);
          band = band || (n != 0 && value >= fund::kLeast * net && value <= fund::kMost * net);
        }
  expect(!over, "every account: never more sold than is held");
  expect(!money, "every account: never over its part, nor over the account's money");
  expect(!under, "every account: never sold under its part");
  expect(!band, "every account: no order inside the band");
}

// The share books' loss budget, on an account of 50,000 pounds.
void budget() {
  using books::whyPaused;
  expect(whyPaused(0, 0, 50000).empty() && whyPaused(900, 1200, 50000).empty() && whyPaused(-249, -249, 50000).empty(), "nothing or little lost: buying");
  expect(whyPaused(-250, -250, 50000) == "its shares lost 0.5% of the account in 90 days (0.5% at most)", "half a per cent lost: paused");
  expect(whyPaused(-120, -499, 50000).empty() && whyPaused(20, -500, 50000) == "the markets' shares together lost 1.0% of the account in 90 days (1.0% at most)", "every market pauses at one per cent together");
  expect(whyPaused(-250, -250, 60000).empty(), "of the account's value now");
  for (const double x : {kNone, 0.0, -1.0}) expect(!whyPaused(0, 0, x).empty(), "the account's value not known: paused");
  expect(!whyPaused(kNone, 0, 50000).empty() && !whyPaused(0, kNone, 50000).empty(), "a result not known: paused");
}

int main() {
  dir = fs::temp_directory_path() / ("ofm-fund-" + std::to_string(::getpid()));
  fs::create_directories(dir);
  const auto now = parseStamp("20261201-10:00:00");
  bridge::clock() = [now] { return now; };
  rules();
  theSteps();
  everyAccount();
  budget();
  {  // the quarter
    fresh();
    Account a;
    Look l = look(a, "2026-12-01");
    const Ord o = a.completedOrders().at(0);
    expect(l.done && l.acted && a.has() == 124, "nothing held: a quarter bought", l.said);
    expect(o.type == "LMT" && o.tif == "DAY" && o.limit <= 10050 && o.share.symbol == "SWDA" && o.share.exchange == "LSEETF", "a day's limit at most 0.5% over the ask, in London", g(o.limit));
    expect(state()["held"]["since"] == "2026-12-01" && state()["trades"].size() == 1, "its state: since when, its trades");
    l = look(a, "2026-12-01");
    expect(l.done && !l.acted && a.has() == 124 && says(l.said, "traded today"), "asked again the same day: nothing", l.said);
    a.nextDay();
    l = look(a, "2026-12-02");
    expect(l.done && !l.acted && says(l.said, "24.8% of the account, as it should be"), "the next day: left alone", l.said);
    a.price = 14000, a.value = 55000, a.nextDay();
    l = look(a, "2026-12-07");
    expect(l.done && l.acted && a.has() == 99 && state()["held"]["since"] == "2026-12-01", "31.6% after a rise: sold back to a quarter, held on", l.said);
    a.price = 9000, a.value = 50000, a.nextDay();
    l = look(a, "2026-12-08", false);
    expect(l.done && !l.acted && says(l.said, "buying is off"), "17.6% after a fall, buying off: nothing", l.said);
    l = look(a, "2026-12-09");
    expect(l.done && a.has() == 138, "buying on: back up to a quarter", l.said);
  }
  {  // the price's steps: whole pence, whether IBKR says so or not (30 December 2026: it did not, and refused the order)
    for (const bool steps : {true, false})
      for (const double price : {2003.0, 9871.5, 10243.0, 10867.0, 19999.0}) {
        fresh();
        Account a;
        a.price = price, a.steps = steps;
        look(a, "2026-12-01");
        const double bought = a.has(), limit = a.trades.empty() ? 0 : a.completedOrders().at(0).limit;
        a.nextDay(), a.value = 30000;  // now far over its part: the rest sold
        const Look l = look(a, "2026-12-02");
        expect(bought > 0 && a.has() > 0 && a.has() < bought && limit >= price && limit <= price * 1.005 && std::fmod(limit, 10) == 0,
               "bought and sold at a price IBKR takes, " + g(price) + (steps ? "" : ", its steps not known"), g(limit) + "; " + l.said);
      }
  }
  {  // the UK's own books and the page
    Account a;
    a.fill([&] { a.place(fund::share().valid() ? a.qualify(fund::share()) : Share{}, NewOrder::of("BUY", "LMT", 1, 1, 0, "ofm-UKF-2026-12-01", "DAY")); return a.trades.back().get(); }(), 100, 10000);
    expect(!marketRef("ofm-UKF-2026-12-01", "UK") && marketRef("ofm-UKH-2026-12-01", "UK"), "its orders are not the UK's: neither its record nor what its orders cost");
    expect(steps::report(a, "UK", "2026-12-01")["trades"].empty(), "nor in the UK's report of the day");
    const ojson s = steps::state(a, "UK", "", "2026-12-02", ojson::object(), fund::Fund::desk({{"held", {{"since", "2026-12-01"}}}}));
    expect(s["held"].size() == 1 && s["held"][0]["ticker"] == "SWDA" && s["held"][0]["protected"] == true && says(s["held"][0]["status"], "past Friday"), "the page: held, and why it has no stop", s["held"].dump().substr(0, 60));
    expect(fund::Fund::desk(ojson::object()).empty(), "nothing held: no row");
  }
  {  // what cannot be read: no order, and asked again
    for (const char* what : {"no value of the account", "no quote", "a quote in pounds"}) {
      fresh();
      Account a;
      if (what == std::string("no value of the account")) a.value = 0;
      if (what == std::string("no quote")) a.quoted = false;
      if (what == std::string("a quote in pounds")) a.price = 100;
      const Look l = look(a, "2026-12-01");
      expect(!l.done && !l.acted && a.trades.empty(), std::string(what) + ": no order, looked at again", l.said);
    }
    fresh();
    Account a;
    a.refused.insert("SWDA");
    expect(!look(a, "2026-12-01").done && a.trades.empty(), "a fund IBKR does not know: no order");
  }
  {  // the limits: the gate has the last word
    fresh();
    std::ofstream(dir / "risk.json") << R"({"perFund": 0.2})";
    Account a;
    Look l = look(a, "2026-12-01");
    expect(!l.done && a.has() == 0 && says(l.said, "over the 20% allowed"), "a limit set under a quarter: refused, never bought", l.said);
    fresh();
    std::ofstream(dir / "risk.json") << R"({"stop": true})";
    Account b;
    l = look(b, "2026-12-01");
    expect(!l.done && b.has() == 0 && says(l.said, "stopped by hand"), "the kill switch between the look and the order: refused", l.said);
    fresh();
    Account c;
    Share cfd{13, "IBUST100", "SMART", "", "USD"};
    cfd.secType = "CFD";
    c.fillList.push_back({cfd, "BOT", 2, 25000, "ofm-INDEXD-2026-11-30", 1, "e", "", 0, 0});
    c.nextDay();
    l = look(c, "2026-12-01");
    expect(l.done && c.has() == 124, "an index CFD at 75% of the account: just the account's own money left", l.said);
    fresh();
    Account d;
    d.fillList.push_back({cfd, "BOT", 3, 25000, "ofm-INDEXD-2026-11-30", 1, "e", "", 0, 0});
    d.nextDay();
    l = look(d, "2026-12-01");
    expect(l.done && d.has() == 0 && says(l.said, "no room"), "nothing left of it: nothing bought on margin", l.said);
  }
  {  // an order that does not fill, or in part
    fresh();
    Account a;
    a.fills = 0;
    Look l = look(a, "2026-12-01");
    expect(!l.done && a.openOrders().empty() && a.has() == 0 && says(l.said, "NOT BOUGHT"), "no fill: taken back, looked at again", l.said);
    a.fills = 40;
    l = look(a, "2026-12-01");
    expect(l.done && a.has() == 40 && a.openOrders().empty() && says(l.said, "40 of 124"), "a part of it: the rest taken back", l.said);
    a.fills = 1e9;
    l = look(a, "2026-12-01");
    expect(l.done && a.has() == 40, "not bought again the same day", l.said);
    a.nextDay();
    l = look(a, "2026-12-02");
    expect(a.has() == 124, "the rest the next day", l.said);
  }
  {  // sold by hand: not bought back the same day; the row gone
    Account a;
    fresh();
    look(a, "2026-12-01");
    a.nextDay();
    a.place(a.qualify(fund::share()), NewOrder::of("SELL", "LMT", 124, 1, 0, "ofm-flat", "DAY"));
    const Look l = look(a, "2026-12-02");
    expect(a.has() == 0 && l.done && !l.acted && !state().contains("held"), "sold by hand: not bought back that day", l.said);
  }
  {  // the share books' loss budget: 0.5% of the account a market, 1% together, over 90 days
    const std::vector<std::string> all{"UK", "EU", "US", "APAC", "INDEX"};
    const auto sold = [](const std::string& day, const std::string& m, const std::string& cur, ojson pnl, ojson trades = ojson::array()) {
      return ojson{{"date", day}, {"market", m}, {"kind", "result"}, {"trades", trades},
                   {"fills", {{{"side", "BOT"}, {"ticker", "A"}, {"currency", cur}, {"pnl", nullptr}}, {{"side", "SLD"}, {"ticker", "A"}, {"currency", cur}, {"pnl", pnl}}}}};
    };
    const auto paused = [&](const std::vector<ojson>& lines, const std::string& day = "2027-01-20") {
      std::ofstream f(dir / "history.jsonl");
      for (const auto& l : lines) f << l.dump() << "\n";
      f << "half a li";  // a line cut short by a restart
      f.close();
      std::string r;
      for (const auto& [m, why] : books::paused(dir, day, all)) r += (r.empty() ? "" : " | ") + m + " " + why;
      return r;
    };
    fresh();
    risk::note(dir, {{"NetLiquidation:GBP", "50000"}, {"$LEDGER-ExchangeRate:USD", "0.8"}, {"$LEDGER-ExchangeRate:EUR", "0.85"}, {"$LEDGER-ExchangeRate:BASE", "1"}});
    risk::note(dir, {{"NetLiquidation:GBP", "50000"}});  // a read without rates leaves them
    expect(paused({}).empty() && paused({sold("2027-01-05", "UK", "GBP", 80)}).empty(), "nothing lost: every market buys");
    const std::string uk = paused({sold("2027-01-05", "UK", "GBP", -200), sold("2027-01-06", "UK", "GBP", -60), sold("2027-01-06", "US", "USD", 40)});
    expect(uk == "UK its shares lost 0.5% of the account in 90 days (0.5% at most)", "260 lost of 50,000: the UK alone pauses", uk);
    expect(paused({sold("2027-01-05", "UK", "GBP", -200), sold("2027-01-05", "UK", "GBP", -240)}).empty(), "a day reported twice: the last report alone");
    expect(paused({sold("2027-01-05", "US", "USD", -300)}).empty() && says(paused({sold("2027-01-05", "US", "USD", -320)}), "US its shares lost"), "dollars at their rate: 240 pounds buy on, 256 pause");
    const auto three = [&](double usd) { return paused({sold("2027-01-05", "UK", "GBP", -200), sold("2027-01-05", "EU", "EUR", -200), sold("2027-01-06", "US", "USD", usd)}); };
    const std::string every = three(-200);  // 200 + 170 + 160
    expect(three(-120).empty() && says(every, "UK the markets'") && says(every, "APAC the markets' shares together lost 1.1% of the account"), "466 lost together: all buy; 530: every market pauses, one that sold nothing too", every.substr(0, 70));
    expect(!says(paused({sold("2027-01-05", "UK", "GBP", -900)}), "INDEX") && paused({sold("2027-01-05", "INDEX", "USD", -900)}).empty(), "the index trade: neither counted nor paused");
    expect(paused({sold("2026-12-30", "UK", "GBP", -900)}).empty(), "lost before the budget began: not counted");
    expect(says(paused({sold("2027-01-05", "UK", "GBP", -260)}, "2027-04-05"), "UK") && paused({sold("2027-01-05", "UK", "GBP", -260)}, "2027-04-06").empty(), "90 days on the UK buys again");
    ojson old = sold("2027-01-05", "UK", "GBP", nullptr, {{{"ticker", "A"}, {"currency", "GBP"}, {"soldBy", "close"}, {"pnl", -260}}});
    for (auto& f : old["fills"]) f["currency"] = nullptr;  // as the records of 28 December are
    expect(says(paused({old}), "UK its shares lost 0.5%"), "a fill without its result and currency: from the day's trades");
    expect(paused({sold("2027-01-05", "UK", "GBP", nullptr)}).empty(), "a sale whose result is nowhere: not counted");
    expect(says(paused({sold("2027-01-05", "APAC", "SGD", -5)}), "not known"), "a currency without a rate: paused until it is known");
    std::ofstream(dir / "risk.json") << R"({"resumed": "2027-01-10"})";
    risk::note(dir, {{"NetLiquidation:GBP", "50000"}, {"$LEDGER-ExchangeRate:USD", "0.8"}});
    expect(paused({sold("2027-01-05", "UK", "GBP", -900)}).empty(), "looked at by a person (\"resumed\"): counted from that day");
    fs::remove(dir / "history.jsonl");
  }
  fs::remove_all(dir);
  std::cout << (bad ? "FAILED" : "the world fund: every check OK") << "\n";
  return bad != 0;
}
