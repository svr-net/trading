// The account's risk limits (bridge/risk.hpp) as every order meets them, against the stand-in IBKR: what a buy may cost,
// the day's loss, the fall from the highest value, the kill switch, an account that is not paper, what cannot be read; and
// the sales, which always pass but never for more than is held.
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "bridge/fake_broker.hpp"
#include "bridge/risk.hpp"

using namespace bridge;
using namespace std::chrono;
namespace fs = std::filesystem;

static int bad = 0;
static void expect(bool ok, const std::string& what, const std::string& why = "") {
  std::cout << what << (why.empty() ? "" : ": " + why) << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}

static fs::path dir;

// An account of 50,000 GBP; every order checked as Ib::place checks it, a refused one dead with the reason.
struct Account : test::FakeBroker {
  double value = 50000;
  std::vector<std::string> names{"DU0"};
  std::map<std::string, std::string> rates{{"USD", "0.75"}, {"EUR", "0.86"}};
  std::vector<std::string> accounts() const override { return names; }
  std::map<std::string, std::string> accountValues() const override {
    std::map<std::string, std::string> v{{"NetLiquidation:GBP", std::to_string(value)}};
    if (value <= 0) v.clear();
    for (const auto& [c, r] : rates) v["$LEDGER-ExchangeRate:" + c] = r;
    return v;
  }
  std::vector<Holding> portfolio() override {  // with each one's value in its currency, as IBKR has it: pounds for London
    auto r = FakeBroker::portfolio();
    for (auto& h : r) h.value = h.qty * h.avgCost / (h.share.currency == "GBP" ? 100 : 1);
    return r;
  }
  std::string why;  // the last order's refusal
  int place(const Share& s, const NewOrder& o) override {
    const risk::Lock lock(dir);
    why = risk::refused(*this, s, o, dir);
    const int id = FakeBroker::place(s, o);
    if (!why.empty()) trades.back()->status = "Inactive", trades.back()->log.push_back(risk::kSays + why);
    return id;
  }
  // bought at the limit and filled there; whether it passed
  bool buy(const Share& s, double qty, double limit, bool fills = true) {
    place(s, NewOrder::of("BUY", "LMT", qty, limit, 0, "x", "DAY"));
    if (why.empty() && fills) fill(trades.back().get(), qty, limit);
    return why.empty();
  }
  bool sell(const Share& s, double qty, const std::string& type = "MKT") {
    place(s, NewOrder::of("SELL", type, qty, 0, type == "STP" ? 1 : 0, "x", "DAY"));
    return why.empty();
  }
};

static void limits(const std::string& text) {
  if (text.empty()) fs::remove(dir / "risk.json");
  else std::ofstream(dir / "risk.json") << text;
}
static void fresh() { fs::remove(dir / "risk-state.json"), limits(""); }
static void now(const std::string& utc) {
  const auto t = parseStamp(utc);
  bridge::clock() = [t] { return t; };
}
static bool says(const std::string& s, const std::string& x) { return s.find(x) != std::string::npos; }

int main() {
  dir = fs::temp_directory_path() / ("ofm-risk-" + std::to_string(::getpid()));
  fs::create_directories(dir);
  const Share uk{6, "XXX", "SMART", "LSE", "GBP"}, us{1, "AAA", "SMART", "NASDAQ", "USD"}, eu{7, "MC", "SMART", "SBF", "EUR"}, oslo{4, "DDD", "SMART", "OSE", "NOK"};
  Share cfd{13, "IBUST100", "SMART", "", "USD"};
  cfd.secType = "CFD";
  now("20261130-15:00:00");

  // one share, at most 5% of the account: 2,500 GBP
  {
    fresh();
    Account a;
    expect(a.buy(uk, 1000, 249) && !a.buy(uk, 20, 249) && says(a.why, "over the 5% allowed"), "London in pence: 1,000 at 249p pass, 20 more do not", a.why);
    expect(!a.buy(us, 10, 350) && a.buy(us, 9, 350), "New York in dollars at IBKR's rate: 10 at 350 refused, 9 pass");
    expect(a.buy(eu, 3, 500, false) && !a.buy(eu, 3, 500), "a buy still working counts too", a.why);
    expect(!a.buy(oslo, 1, 100) && says(a.why, "no exchange rate"), "a currency IBKR gives no rate for", a.why);
    a.place(us, NewOrder::of("BUY", "MKT", 1, 0, 0, "x", "DAY"));
    expect(!a.why.empty(), "at market, with no quote: at its last close, over the 5%", a.why);
  }
  {  // the index CFD at its full exposure: at most half the account; and all of it together, at most the account
    fresh();
    Account a;
    a.quoteOf["IBUST100"] = {{"ask", 25000}};
    a.place(cfd, NewOrder::of("BUY", "MKT", 1, 0, 0, "x", "DAY"));
    expect(a.why.empty(), "one CFD of 25,000 USD, 37.5% of the account");
    a.fill(a.trades.back().get(), 1, 25000);
    a.place(cfd, NewOrder::of("BUY", "MKT", 1, 0, 0, "x", "DAY"));
    expect(says(a.why, "over the 50% allowed"), "a second one", a.why);
    limits(R"({"invested": 0.4})");
    expect(!a.buy(uk, 1000, 249) && says(a.why, "all positions together"), "everything together over its part", a.why);
  }
  {  // a CFD on one of London's shares: a share's part, in pence
    fresh();
    Account a;
    Share on = uk;
    on.secType = "CFD";
    expect(!a.buy(on, 1100, 249) && says(a.why, "over the 5% allowed") && a.buy(on, 1000, 249), "a CFD on a share at 249p: 1,000 pass, 1,100 do not", a.why);
  }
  {  // the world fund's own part: this one listing's alone
    fresh();
    Account a;
    const Share swda{14, "SWDA", "LSEETF", "", "GBP"};
    expect(a.buy(swda, 125, 10000, false), "a quarter of the account in the world fund");
    a.trades.clear();
    expect(!a.buy(swda, 151, 10000) && says(a.why, "over the 30% allowed"), "over its own part", a.why);
    expect(!a.buy({14, "SWDA", "SMART", "", "USD"}, 100, 100) && says(a.why, "over the 5% allowed"), "the same name in another currency: a share like any other", a.why);
  }
  {  // the day's loss
    fresh();
    Account a;
    expect(a.buy(uk, 100, 100), "the day's first buy");
    a.value = 49600;
    expect(a.buy(uk, 100, 100), "0.8% down: still bought");
    a.value = 49490;
    expect(!a.buy(uk, 100, 100) && says(a.why, "lost 1% since the day's start") && !risk::closed(dir).empty(), "1% down", a.why);
    a.value = 50000;
    expect(!a.buy(uk, 100, 100), "back up the same day: still none");
    expect(a.sell(uk, 200), "but sold");
    now("20261130-22:01:00");  // 17:01 in New York
    expect(a.buy(uk, 100, 100) && risk::closed(dir).empty(), "after 17:00 in New York: a new day");
  }
  {  // the fall from the highest value
    fresh();
    now("20261201-15:00:00");
    Account a;
    a.buy(uk, 1, 100);
    now("20261202-15:00:00"), a.value = 45900;
    expect(!a.buy(uk, 1, 100), "8.2% under the highest", a.why);
    now("20261203-15:00:00"), a.value = 45950;
    expect(!a.buy(uk, 1, 100) && says(a.why, "set \"resumed\""), "read twice: stopped until a person says so", a.why);
    now("20261210-15:00:00"), a.value = 52000;
    expect(!a.buy(uk, 1, 100), "even when it is back above");
    limits(R"({"resumed": "2026-12-10"})");
    expect(risk::closed(dir).empty() && a.buy(uk, 1, 100), "resumed by hand: counted afresh");
    a.value = 20000;  // one odd value
    expect(!a.buy(uk, 1, 100), "one low read stops the buys");
    now("20261211-23:00:00"), a.value = 52000;
    expect(a.buy(uk, 1, 100), "but not for good");
  }
  {  // the switch, a file that is wrong, a record that is broken
    fresh();
    Account a;
    a.buy(uk, 10, 100);
    limits(R"({"stop": true})");
    expect(!a.buy(uk, 1, 100) && says(a.why, "stopped by hand") && a.sell(uk, 5, "STP"), "the kill switch: no buys, sales pass");
    for (const char* wrong : {R"({"stop": "yes"})", R"({"perShares": 0.1})", R"({"perShare": 5})", "{"}) {
      limits(wrong);
      expect(!a.buy(uk, 1, 100) && says(a.why, "config/risk.json"), std::string("a file that cannot be used, ") + wrong + "", a.why);
    }
    limits("");
    std::ofstream(dir / "risk-state.json") << "[{";
    expect(!a.buy(uk, 1, 100) && says(a.why, "cannot be read"), "a broken record", a.why);
  }
  {  // the account
    fresh();
    Account a;
    a.names = {"U1234567"};
    expect(!a.buy(uk, 1, 100) && !says(a.why, "U1234567") && says(a.why, "not a paper account"), "real money: no order at all, and its number not said", a.why);
    a.names = {"DU0", "DU1"};
    expect(!a.buy(uk, 1, 100), "two accounts", a.why);
    a.names = {"DU0"}, a.value = 0;
    expect(!a.buy(uk, 1, 100), "no value from IBKR", a.why);
  }
  {  // sales, and a position sold short
    fresh();
    Account a;
    a.shorts = true;
    a.buy(uk, 10, 100);
    expect(a.sell(uk, 10, "STP") && a.sell(uk, 6), "a stop for all of it, then six sold at market");
    expect(!a.sell(uk, 6) && says(a.why, "leave the account short"), "six more", a.why);
    expect(!a.sell(us, 1), "a share not held", a.why);
    Fill f = a.fillList[0];
    f.side = "SLD", f.shares = 15;
    a.fillList.push_back(f);  // five short
    expect(!a.buy(us, 1, 350) && says(a.why, "sold short"), "short: nothing new bought", a.why);
    expect(a.buy(uk, 5, 100), "but bought back");
  }
  fs::remove_all(dir);
  std::cout << (bad ? "FAILED" : "the risk limits: every check OK") << "\n";
  return bad != 0;
}
