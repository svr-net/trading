// The world fund (bridge/fund.hpp) against the stand-in IBKR, every order through the account's risk limits as at IBKR: its
// rules answer as Conforma's own check says; bought to a quarter, left alone, sold back; no order on what cannot be read, with
// buying off or on margin; an order that does not fill is taken back, a part of one is not bought again the same day; the
// UK's record never counts it; the rules answer in a step's own process. And the share books' loss budget (bridge/books.hpp)
// on the history's reports: which markets pause, when they buy again, and what is not counted.
#include <sys/wait.h>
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

int main() {
  dir = fs::temp_directory_path() / ("ofm-fund-" + std::to_string(::getpid()));
  fs::create_directories(dir);
  const auto now = parseStamp("20261201-10:00:00");
  bridge::clock() = [now] { return now; };
  {  // the rules in a step's own process, as the bridge asks them (bridge/isolate.hpp), twice: neither leaves anything to the other
    for (int k = 0; k < 2; ++k) {
      const pid_t p = ::fork();
      if (p == 0) {
        const auto m = fund::decide(50000, 0, 0, 0, 10000, 9990, true, false);
        ::_exit(m.what == "buy" && m.shares == 124 && says(m.why, "0.0% of the account") ? 0 : 1);
      }
      int status = 1;
      ::waitpid(p, &status, 0);
      expect(status == 0, "the rules asked in a process of their own, time " + std::to_string(k + 1));
    }
  }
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
  conforma_close();
  fs::remove_all(dir);
  std::cout << (bad ? "FAILED" : "the world fund: every check OK") << "\n";
  return bad != 0;
}
