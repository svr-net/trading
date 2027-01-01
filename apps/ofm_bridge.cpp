// ofm_bridge: the broker bridge beside IB Gateway, in C++ on IBKR's
// C++ client. Every market's automatic day, IBKR's bars into the store, and the endpoints the gateway workflow
// calls. Its parts (each checked on its own: tests/bridge, tests/eod):
//   bridge/schedule.hpp    which steps start now (a pure function of the time, the day's marks, what runs)
//   bridge/holds.hpp       the multi-day book (placed, protected every 5 minutes, closed), flatten
//   bridge/steps.hpp       the leftovers, the close, the day's report, today's trades
//   bridge/recordings.hpp  the daily bars, the 5-minute backfill (IBKR's pacing), the IBKR check, the watchdog's ping
//   bridge/store.hpp       svr-net/eod through libgit2 (a bare clone; a write one commit)
//   bridge/mirror.hpp      the bridge's state into the store (restored at the start)
//   bridge/http.hpp        the endpoints (HTTP on a Unix socket beside the history: no network port)
// Loops: the scheduler (30 s), the watchdog (60 s: IB Gateway restarted through IBC when its API stays silent), the
// background reads (20 s: today's trades, the account, the IBKR check). A loop's failure is logged and it starts again.
// GET /live answers 503 when a loop is late (the container then restarts the bridge).
//
// Environment: AUTO_MARKETS (automatic markets), BRIDGE_KEY (the endpoints' key),
// BRIDGE_SOCKET (the endpoints' Unix socket: HISTORY_DIR/bridge.sock), HISTORY_DIR, ORDERS_DIR, EOD_TOKEN, EOD_CLONE, IB_HOST, IB_PORT, CAPITAL, BRIDGE_VERSION.
#include <atomic>
#include <chrono>
#include <csignal>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "bridge/book.hpp"
#include "bridge/books.hpp"
#include "bridge/chance.hpp"
#include "bridge/dip.hpp"
#include "bridge/fund.hpp"
#include "bridge/holds.hpp"
#include "bridge/http.hpp"
#include "bridge/isolate.hpp"
#include "bridge/rescan.hpp"
#include "bridge/risk.hpp"
#include "bridge/mirror.hpp"
#include "bridge/night.hpp"
#include "bridge/recordings.hpp"
#include "bridge/schedule.hpp"
#include "bridge/services.hpp"
#include "bridge/steps.hpp"
#include "bridge/store.hpp"
#include "bridge/zoneinfo.hpp"
#include "scan/lead.hpp"

namespace {

using namespace bridge;
using namespace std::chrono;
namespace fs = std::filesystem;
namespace sch = bridge::schedule;

std::vector<std::string> listOf(const std::string& s) {
  std::vector<std::string> v;
  std::size_t p = 0;
  while (p <= s.size()) {
    std::size_t e = s.find(',', p);
    if (e == std::string::npos) e = s.size();
    std::string x = s.substr(p, e - p);
    x.erase(0, x.find_first_not_of(" \t"));
    x.erase(x.find_last_not_of(" \t") + 1);
    for (auto& c : x) c = char(std::toupper((unsigned char)c));
    if (!x.empty()) v.push_back(x);
    p = e + 1;
  }
  return v;
}
// The bridge's clock: the system's, or from BRIDGE_CLOCK (a UTC time, yyyymmdd-hh:mm:ss: the moment the bridge starts
// at; the checks' end-to-end run of a day's steps) on.
inline system_clock::time_point clockNow() {
  static const auto offset = [] {
    const std::string c = env("BRIDGE_CLOCK", "");
    return c.empty() ? system_clock::duration{0} : system_clock::time_point{parseStamp(c)} - system_clock::now();
  }();
  return system_clock::now() + offset;
}
// A log line's time: the market's own; UTC when its zone cannot be read (a failure's record must not fail itself)
std::string stamp(const std::string& market = "") {
  const auto now = floor<minutes>(clockNow());
  if (!market.empty() && marketOpen().count(market)) try {
      return std::format("{:%Y-%m-%d %H:%M %Z}", zoned_time(sch::zoneOf(market), now));
    } catch (const std::exception&) {
    }
  return std::format("{:%Y-%m-%d %H:%M} UTC", now);
}
long long ago(steady_clock::time_point t) { return duration_cast<seconds>(steady_clock::now() - t).count(); }
void err(const std::string& s) { std::cerr << "bridge: " << s << std::endl; }

struct Done {
  bool ok;
  std::string summary;
  bool active = true;  // an outcome (orders placed, a trade, a stop set) or a failure; false: nothing to do this time
  std::vector<std::string> lines = {};  // what it did, share by share (IBKR's answers): the market's day log
};

// --- the bridge's state ------------------------------------------------------------------------------------------
struct Action {
  std::string when, market, action;
  bool ok;
  std::string summary;
  std::string at;      // UTC (yyyy-mm-ddThh:mm:ssZ): the order across markets' zones
  bool active = true;  // the desk's Activity lists only these: an outcome or a failure
};

class Bridge {
 public:
  const std::vector<std::string> automatic = listOf(env("AUTO_MARKETS", ""));
  // BRIDGE_ROLE (or the first argument): "trade" the trading bridge (the steps, the checks, the desk's reads, the state
  // in the store, the watchdog), "data" the data bridge (IBKR's daily and 5-minute bars, the spreads, the backfills),
  // each its own process, IBKR connections and socket, so a long fetch never holds a step back; empty: both in one
  std::string role = env("BRIDGE_ROLE", "");
  bool trading() const { return role != "data"; }
  bool fetches() const { return role != "trade"; }
  static bool dataStep(const std::string& s) { return s == "bars" || s == "intraday"; }
  const std::string key = env("BRIDGE_KEY", ""), version = env("BRIDGE_VERSION", "unknown");
  const fs::path history = historyDir(), cache = book::cacheDir();
  const std::string started = stamp();
  const steady_clock::time_point startedAt = steady_clock::now();
  Mirror mirror;
  std::string restored = "not started";

  // the day's done marks: files (history/state/<day>/<MARKET>-<step>), kept with the state in the store
  fs::path mark(const std::string& m, const std::string& step) const { return history / "state" / sch::day(m, floor<seconds>(clockNow())) / (m + "-" + step); }
  bool isDone(const std::string& m, const std::string& step) const { return fs::exists(mark(m, step)); }
  // A step's lines (each order and IBKR's answer) appended to the market's day log, state/<day>/<MARKET>-log: kept in the
  // store with the day's marks, 7 days (22 Dec: a book's lines were dropped, only their
  // summaries kept, and a day's closing-auction orders that never worked could not be traced).
  void dayLog(const std::string& m, const std::string& step, const std::vector<std::string>& lines) {
    if (lines.empty()) return;
    const fs::path f = mark(m, "log");
    std::error_code ec;
    fs::create_directories(f.parent_path(), ec);
    std::ofstream o(f, std::ios::app);
    const std::string at = std::format("{:%T}", floor<seconds>(clockNow()));
    for (const auto& l : lines) o << at << " " << step << ": " << l << "\n";
    o.flush();
    mirror.changed();
  }
  void markDone(const std::string& m, const std::string& step) {
    std::error_code ec;
    fs::create_directories(mark(m, step).parent_path(), ec);
    std::ofstream(mark(m, step)).flush();
    mirror.changed();
  }

  // a job's IBKR work in a process of its own (isolate.hpp), stopped past this: a hung job never holds its market's
  // next checks (its requests time out within a minute or two each; a book's step is a few of them per share)
  static constexpr double kJobSeconds = 600;
  // a live read awaited this long by the desk's ask (the gateway workflow's own limit 60 s)
  static constexpr double kLiveReadSeconds = 45;

  std::mutex m_;  // the maps below
  std::map<std::string, sch::Attempt> attempts;  // "<MARKET> <step> <day>"
  std::set<std::string> running;                // "<MARKET> <step>"
  std::set<std::string> barsRunning;            // markets fetching the day's bars (the schedule's bars and intraday)
  std::set<std::string> backfilling;
  std::set<std::string> spreading;  // a market's quoted spreads fetching (one at a time)
  std::set<std::string> newsing;    // a market's news fetching (one at a time)
  std::map<std::string, ojson> checksLog;  // each market's checks today (the desk's: their count, the last, its outcome)            // a market's 5-minute backfill (one at a time; never holds back the day's)
  std::deque<Action> last;
  std::map<std::string, steady_clock::time_point> beats;
  std::map<std::string, std::pair<steady_clock::time_point, ojson>> trades;
  std::map<std::string, std::string> tradesNote;
  std::map<std::string, std::pair<std::string, std::vector<chance::Session>>> pasts;  // "<MARKET> <share>": the day it was read, its last year
  std::optional<std::pair<steady_clock::time_point, ojson>> portfolio, ibdiag;
  std::string portfolioNote;
  std::set<std::string> finalReads;  // "trades-<MARKET>", "portfolio": the cached read was taken once the day was over
  std::set<std::string> reading;
  std::map<std::string, std::pair<std::string, bool>> liveHold;  // market -> (day, is a hold book)
  struct Gateway {
    std::optional<bool> ok;
    int fails = 0, closed = 0, restarts = 0;
    std::string checked, restarted, note;
  } gateway;
  bool buys = false;                     // automatic buying: nothing until config/buys.json is read
  enum class Buys { none, near, all };  // its markets: false; "near" (its near-close buys alone); else all
  std::optional<std::map<std::string, Buys>> buysIn;  // the markets that do not make them all (none: not read yet)
  bool fundBuys = false;  // the world fund's: only when its FUND is set to true there
  std::string buysNote = "off until config/buys.json is read";
  std::string riskNote;  // why the account's risk limits stop new buys in every market now (bridge/risk.hpp); "" they do not
  std::map<std::string, std::string> booksPaused;  // the markets whose share buying their loss budget pauses, and why (bridge/books.hpp)
  std::string booksRead;                           // what the budget was last judged on

  // The bridge's last actions, kept in its history folder (actions-<role>.json): a restart or an update keeps them,
  // and the trading bridge's status shows the data bridge's with its own.
  fs::path actionsFile(const std::string& r) const { return history / ("actions-" + (r.empty() ? std::string("all") : r) + ".json"); }
  static ojson actionJson(const Action& a) { return {{"when", a.when}, {"market", a.market}, {"action", a.action}, {"ok", a.ok}, {"summary", a.summary}, {"at", a.at}, {"active", a.active}}; }
  void log(const std::string& market, const std::string& action, bool ok, const std::string& summary, bool active = true) {
    std::lock_guard<std::mutex> l(m_);
    last.push_front({stamp(market), market, action, ok, summary, std::format("{:%FT%TZ}", floor<seconds>(clockNow())), active || !ok});
    while (last.size() > 10) last.pop_back();
    ojson j = ojson::array();
    for (const auto& a : last) j.push_back(actionJson(a));
    std::error_code ec;
    const fs::path f = actionsFile(role), tmp = f.string() + ".tmp";
    { std::ofstream(tmp) << j.dump(); }
    fs::rename(tmp, f, ec);
  }
  void loadActions() {  // the last actions a bridge of the same role kept before this one started
    try {
      const ojson j = ojson::parse(std::ifstream(actionsFile(role)));
      std::lock_guard<std::mutex> l(m_);
      for (const auto& a : j)
        if (a.is_object()) last.push_back({a.value("when", ""), a.value("market", ""), a.value("action", ""), a.value("ok", false), a.value("summary", ""), a.value("at", ""), a.value("active", true)});
    } catch (...) {
    }
  }
  void beat(const std::string& loop) {
    std::lock_guard<std::mutex> l(m_);
    beats[loop] = steady_clock::now();
  }
  bool isRunning(const std::string& m, const std::string& step) {
    std::lock_guard<std::mutex> l(m_);
    return running.count(m + " " + step) > 0;
  }

  // --- the history (history.jsonl: the orders placed, the day's results)
  std::vector<ojson> historyLines() const {
    std::vector<ojson> out;
    std::ifstream f(history / "history.jsonl");
    for (std::string line; std::getline(f, line);) {
      try {
        out.push_back(ojson::parse(line));
      } catch (...) {
      }
    }
    return out;
  }
  void historyAdd(const ojson& r) {
    static std::mutex hm;
    std::lock_guard<std::mutex> l(hm);
    std::error_code ec;
    fs::create_directories(history, ec);
    std::ofstream(history / "history.jsonl", std::ios::app) << r.dump() << "\n";
    mirror.changed();
  }
  // the step marks the history proves (a restart the same day: placed and reported markets not again)
  void seedDone() {
    auto lines = historyLines();
    for (std::size_t i = lines.size() > 200 ? lines.size() - 200 : 0; i < lines.size(); ++i) {
      const ojson& r = lines[i];
      const std::string m = r.value("market", ""), kind = r.value("kind", "");
      const std::string step = kind == "placed" ? "place" : kind == "result" ? "report" : "";
      if (marketOpen().count(m) && !step.empty() && r.value("date", "") == today(m) && !isDone(m, step)) markDone(m, step);
    }
  }

  std::string today(const std::string& m) const { return sch::day(m, floor<seconds>(clockNow())); }
  fs::path holdState(const std::string& m) const { return history / ("holds-" + m + ".json"); }
  // the multi-day book's shares, held or ordered today
  std::set<std::string> holdSymbols(const std::string& m) const { return symbolsIn(holdState(m), {"positions", "pending"}); }
  // a book's state file (an empty object when missing or unreadable), and the shares under its keys
  static ojson stateOf(const fs::path& state) {
    try {
      const ojson st = ojson::parse(std::ifstream(state));
      return st.is_object() ? st : ojson::object();
    } catch (...) {
      return ojson::object();
    }
  }
  static std::set<std::string> symbolsIn(const fs::path& state, std::initializer_list<const char*> keys) {
    std::set<std::string> out;
    const ojson st = stateOf(state);
    for (const char* k : keys)
      if (st.contains(k) && st[k].is_object())
        for (const auto& [s, v] : st[k].items()) out.insert(s);
    return out;
  }
  // the day's search for new buys as the hold book counted it, and whether the market has money to buy with (one that
  // buys near the close alone does not search)
  ojson searchOf(const std::string& m) {
    const ojson st = stateOf(holdState(m));
    ojson s = st.contains("discover") && st["discover"].is_object() && st["discover"].value("day", "") == today(m) ? st["discover"] : ojson::object();
    s["funded"] = marketBuys(m) == Buys::all && st.contains("money") && st["money"].is_number() && st["money"].get<double>() > 0;
    return s;
  }
  // the shares the model placed in this market lately (the leftovers step's only shares; never the book's, nor the night's)
  std::vector<std::string> modelTickers(const std::string& m) const {
    const std::string since = std::format("{:%F}", floor<days>(clockNow()) - days(10));
    std::set<std::string> out;
    for (const auto& r : historyLines()) {
      if (r.value("kind", "") != "placed" || r.value("market", "") != m || r.value("date", "") < since) continue;
      if (r.contains("orders") && r["orders"].is_array())
        for (const auto& o : r["orders"])
          if (o.is_object() && o.contains("ticker")) out.insert(o["ticker"].get<std::string>());
    }
    auto keep = holdSymbols(m);
    keep.merge(symbolsIn(nightState(m), {"held"}));
    std::vector<std::string> v;
    for (const auto& t : out)
      if (!keep.count(t.substr(t.rfind(':') == std::string::npos ? 0 : t.rfind(':') + 1))) v.push_back(t);
    return v;
  }

  // --- the orders file, and whether it is from the last session
  ojson orders(const std::string& m) const { return book::orders(m); }
  std::string stale(const ojson& bk, const std::string& m) const { return book::stale(bk, m, today(m)); }
  bool liveIsHold(const std::string& m) {
    const std::string d = today(m);
    {
      std::lock_guard<std::mutex> l(m_);
      const auto it = liveHold.find(m);
      if (it != liveHold.end() && it->second.first == d) return it->second.second;
    }
    try {
      const bool v = orders(m).value("book", "") == "hold";
      std::lock_guard<std::mutex> l(m_);
      liveHold[m] = {d, v};
      return v;
    } catch (...) {
      return false;
    }
  }

  // --- automatic buying (config/buys.json, written beside the history by the gateway workflow every round)
  void readBuys() {
    try {
      const ojson j = ojson::parse(std::ifstream(history / "buys.json"));
      std::map<std::string, Buys> in;
      if (j.contains("markets") && j["markets"].is_object())
        for (const auto& [k, v] : j["markets"].items())
          if (v == false || v == "near") in[k] = v == false ? Buys::none : Buys::near;
      std::lock_guard<std::mutex> l(m_);
      buys = !(j.contains("buys") && j["buys"].is_boolean() && !j["buys"].get<bool>());
      buysIn = in;
      fundBuys = buys && j.contains("markets") && j["markets"].is_object() && j["markets"].value("FUND", ojson()) == true;
      std::string o;
      for (const auto& [k, v] : in) o += (v == Buys::none ? ", no new buys in " : ", only near the close in ") + k;
      buysNote = std::string(buys ? "on" : "off") + o + (fundBuys ? ", the world fund's on" : ", the world fund's off") + " (config/buys.json, read " + stamp() + ")";
    } catch (...) {
    }
  }
  // The account's risk limits as they stand (config/risk.json, beside config/buys.json), said once when they stop the new
  // buys and once when they allow them again. Ib::place refuses each order by itself: this keeps the steps from asking.
  void readRisk() {
    const std::string now = risk::closed(history);
    {
      std::lock_guard<std::mutex> l(m_);
      if (now == riskNote) return;
      riskNote = now;
    }
    log("-", "risk limits", now.empty(), now.empty() ? "new buys allowed again" : "no new buys: " + now);
    mirror.changed();
  }
  // The share books' loss budget (bridge/books.hpp), judged again when a result, the account's value or the day is new; said
  // when a market pauses and when it buys again. When it cannot be judged, the last answer holds.
  void readBooks() {
    const auto written = [&](const char* f) {
      std::error_code ec;
      const auto t = fs::last_write_time(history / f, ec);
      return ec ? std::string("-") : std::to_string(t.time_since_epoch().count());
    };
    const std::string day = today("UK"), now = day + " " + written("history.jsonl") + " " + written("risk-state.json") + " " + written("risk.json");
    if (now == booksRead) return;
    booksRead = now;
    std::map<std::string, std::string> was, is;
    try {
      const ojson r = isolated("the share books' budget", 60, [&] { return ojson(books::paused(history, day, automatic)); });
      for (const auto& [m, why] : r.items()) is[m] = why.get<std::string>();
    } catch (const std::exception& e) {
      std::cerr << "bridge: the share books' budget not judged: " << e.what() << "\n";
      return;
    }
    {
      std::lock_guard<std::mutex> l(m_);
      was = booksPaused, booksPaused = is;
    }
    for (const auto& m : automatic)
      if (was.count(m) != is.count(m)) log(m, "loss budget", !is.count(m), is.count(m) ? "no new shares: " + is[m] : "new shares bought again");
  }
  Buys marketBuys(const std::string& m) {
    std::lock_guard<std::mutex> l(m_);
    if (!buysIn || !riskNote.empty() || booksPaused.count(m)) return Buys::none;
    const auto i = buysIn->find(m);
    return i == buysIn->end() ? Buys::all : i->second;
  }

  // --- a step: the bars fetches paused while it runs (they slow the gateway's other answers)
  template <class F>
  Done step(F f) {
    rec::Pause& p = rec::pause();
    p.hold();
    bool fetching;
    {
      std::lock_guard<std::mutex> l(m_);
      fetching = !barsRunning.empty() || !backfilling.empty() || p.fetchingElsewhere();
    }
    if (fetching)
      for (int i = 0; i < 150 && !p.acked(); ++i) rec::sleepFor(1);
    try {
      Done d = f();
      p.release();
      return d;
    } catch (const std::exception& e) {
      p.release();
      return {false, e.what()};
    }
  }
  steps::Result holds(const std::string& m, const std::string& action, const ojson& bk) {
    const fs::path statePath = holdState(m);
    const std::string day = today(m);
    ojson r;
    try {
      r = isolated(m + " " + action, kJobSeconds, [&] {
        auto ib = Ib::connect(rec::clientId(m) + 7);
        Holds h(*ib, m, action, statePath, 1000.0, day);
        // a lead market's moves (APAC's the US) from its daily bars as the bridge keeps them, else the store's
        h.setLead([&](const std::string& lm) {
          const fs::path kept = history / ("ibkr-" + lm + ".csv");
          std::vector<lead::Bar> b;
          if (fs::exists(kept)) lead::bars(csv::read(kept.string()), b);
          if (b.empty())
            if (const auto s = store::getDaily(lm)) lead::bars(csv::parse(*s), b);
          return lead::moves(std::move(b));
        });
        h.setRescan([&](const rescan::Bars& bars, const std::map<std::string, long long>& held) { return rescan::run(m, day, bars, held); });
        h.setUniverse([&] { return rescan::universe(m, day); });
        const std::string summary = h.run(bk);
        ib->close();
        return ojson{{"lines", h.lines()}, {"last", summary}, {"failed", h.failed()}};
      });
    } catch (...) {
      mirror.changed();
      throw;
    }
    mirror.changed();
    // the placing is not tried again for a sale of its own that waits (its exchange not open yet): the checks follow it
    return {r.value("failed", false) && action != "place" ? 1 : 0, r.value("lines", std::vector<std::string>{}), r.value("last", "")};
  }

  // --- the day's steps
  Done place(const std::string& m) {
    try {
      const ojson bk = orders(m);
      const std::string old = stale(bk, m);
      if (!old.empty()) return {false, old + ": not placed (" + bk.value("asOf", "?") + ")"};
      if (bk.value("book", "") == "hold") {
        {
          std::lock_guard<std::mutex> l(m_);
          liveHold[m] = {today(m), true};
        }
        markDone(m, "place");
        const std::size_t n = bk.contains("orders") && bk["orders"].is_array() ? bk["orders"].size() : 0;
        return {true, "a multi-day book (" + std::to_string(n) + " orders, held up to " + g(bk.value("days", 5.0)) + " days): placed by hold-place", false};
      }
      return {false, "not a multi-day book (\"book\": \"hold\"): the bridge places only multi-day books"};
    } catch (const std::exception& e) {
      return {false, e.what()};
    }
  }
  // The market's book on the newest split: together never more than the account's money. These buys of the market's
  // switched off: no orders and no money, so neither the placing nor a check's search buys.
  ojson sized(const std::string& m, double shares, const std::map<std::string, double>& split, Buys which = Buys::all) {
    ojson bk = book::withinAccount(orders(m), shares, m, split);
    return marketBuys(m) >= which ? bk : book::onSplit(std::move(bk), 0);
  }
  Done placeHolds(const std::string& m) {
    return step([&]() -> Done {
      const double shares = book::sharesOfAll();
      const auto split = book::latestSplit();
      ojson bk = sized(m, shares, split);
      const std::string old = stale(bk, m);
      if (!old.empty()) bk["orders"] = ojson::array();  // no new buys: its book's updates only
      const auto r = holds(m, "place", bk);
      const double f = bk.contains("withinAccount") ? bk["withinAccount"].get<double>() : 1.0;
      const std::string scaled = f == 1.0 ? ""
                                 : !split.empty() ? "this book's money scaled by " + g(f) + " to the newest split's share (" + g(100 * (split.count(m) ? split.at(m) : 0.0)) + "%, every market on one split; no margin); "
                                                  : "the markets' shares add up to " + g(100 * shares) + "% of the account's money: this book's scaled to " + g(100 / shares) + "% of it (no margin); ";
      return {r.code == 0, scaled + (old.empty() ? r.last : old + ": no new buys; " + r.last), !r.lines.empty(), r.lines};
    });
  }
  // The near-close buy on the evening's models (orders/<MARKET>-near.json; none: the market does not trade it), while its
  // test makes money after costs.
  Done nearClose(const std::string& m) {
    return step([&]() -> Done {
      const auto evening = store::read("orders/" + m + "-near.json");
      if (!evening.body) return {true, "no near-close buys in this market", false};
      ojson bk = sized(m, book::sharesOfAll(), book::latestSplit(), Buys::near);
      bk["near"] = ojson::parse(*evening.body);
      if (const std::string old = stale(bk["near"], m); !old.empty()) return {false, old + ": no near-close buy"};
      const auto r = holds(m, "near", bk);
      return {r.code == 0, r.last, !r.lines.empty(), r.lines};
    });
  }
  Done protectHolds(const std::string& m) {
    const Done d = step([&]() -> Done {
      ojson bk;  // the newest scan's orders, sized on the newest split: the market's money and the learnt tables at every check
      try {
        bk = sized(m, book::sharesOfAll(), book::latestSplit());
      } catch (...) {
        bk = ojson();
      }
      const auto r = holds(m, "protect", bk);
      std::string acted;
      for (const auto& x : r.lines)
        if (x.find("bought back") != std::string::npos || x.find("NO STOP") != std::string::npos || x.find("partly filled") != std::string::npos ||
            x.find("the rescan") != std::string::npos ||
            x.find("without a stop") != std::string::npos || x.find("with a stop") != std::string::npos || x.find("bought later") != std::string::npos ||
            x.find("(learnt for now)") != std::string::npos || x.find("no dip pays") != std::string::npos || x.find("its opening") != std::string::npos ||
            x.find("tables refreshed") != std::string::npos || x.find("the market's money from") != std::string::npos || x.find("more share") != std::string::npos ||
            x.find("NOT moved") != std::string::npos || x.find("NOT SOLD") != std::string::npos || x.find("NOT PROTECTED") != std::string::npos)
          acted += (acted.empty() ? "" : "; ") + x;
      // its lines in the day log when it acted or failed (a quiet check every 5 minutes would fill it with nothing)
      return {r.code == 0, acted, true, acted.empty() && r.code == 0 ? std::vector<std::string>{} : r.lines};
    });
    bool failedBefore = false;  // the market's last check logged failed (kept across restarts): its recovery logged too
    {
      std::lock_guard<std::mutex> l(m_);
      for (const auto& a : last)
        if (a.market == m && a.action == "hold-protect") {
          failedBefore = !a.ok;
          break;
        }
    }
    if (!d.ok || !d.summary.empty() || failedBefore) log(m, "hold-protect", d.ok, d.ok && d.summary.empty() ? "checked again: OK" : d.summary, !d.summary.empty());
    const ojson search = searchOf(m);
    {
      std::lock_guard<std::mutex> l(m_);
      sch::countCheck(checksLog[m], today(m), std::format("{:%FT%TZ}", floor<seconds>(clockNow())), d.ok, d.summary, search);
    }
    return d;
  }
  // --- the index trade (bridge/dip.hpp), INDEX's: its own references, state (dip.json) and IBKR connection
  fs::path dipState() const { return history / "dip.json"; }
  Done dipAction(const std::string& action) {
    const std::string m = dip::kMarket;
    const bool buysOn = marketBuys(m) != Buys::none;
    const Done d = step([&]() -> Done {
      const ojson r = isolated("index " + action, kJobSeconds, [&] {
        auto ib = Ib::connect(rec::clientId(m) + 4);
        dip::Dip trade(*ib, today("US"), dipState());
        const auto [done, said] = trade.run(action, buysOn);
        ib->close();
        return ojson{{"done", done}, {"said", said}, {"acted", trade.acted()}};
      });
      const std::string said = r.value("said", std::string());
      return {r.value("done", false), said, r.value("acted", false), {said}};
    });
    mirror.changed();
    if (d.ok && d.active && action != "plan") report(m);  // INDEX's day was reported at Xetra's close: again, with this
    return d;
  }
  // --- a market's night trades (bridge/night.hpp): their own references, state (night-<MARKET>.json) and IBKR connection,
  // on the evening's picks (orders/<MARKET>-night.json; none: the market has no night trades) and the market's money on the
  // newest split
  fs::path nightState(const std::string& m) const { return history / ("night-" + m + ".json"); }
  Done nightAction(const std::string& m, const std::string& action) {
    const Done d = step([&]() -> Done {
      ojson bk = ojson::object();
      double money = 0;
      if (action == "plan" || action == "buy") {
        const auto evening = store::read("orders/" + m + "-night.json");
        if (!evening.body) return {true, "no night trades in this market", false};
        bk = ojson::parse(*evening.body);
        if (const std::string old = stale(bk, m); !old.empty()) return {false, "night trades: " + old + ": nothing bought"};
        if (marketBuys(m) != Buys::none) money = std::max(0.0, num(sized(m, book::sharesOfAll(), book::latestSplit(), Buys::near).value("budget", ojson::object()), "total"));
      }
      const ojson r = isolated("night trades " + action, kJobSeconds, [&] {
        auto ib = Ib::connect(rec::clientId(m) + 4);
        nights::Nights held(*ib, m, today(m), nightState(m));
        const auto [done, said] = held.run(action, bk, money, symbolsIn(holdState(m), {"positions", "pending", "plans"}));
        ib->close();
        return ojson{{"done", done}, {"said", said}, {"acted", held.acted()}};
      });
      const std::string said = r.value("said", std::string());
      return {r.value("done", false), said, r.value("acted", false), {said}};
    });
    mirror.changed();
    return d;
  }
  // --- the world fund (bridge/fund.hpp), on the UK's day: its own references, state (fund.json) and IBKR connection
  fs::path fundState() const { return history / "fund.json"; }
  Done fundLook() {
    bool on = false;
    {
      std::lock_guard<std::mutex> l(m_);
      on = fundBuys && riskNote.empty();
    }
    const Done d = step([&]() -> Done {
      const ojson r = isolated("world fund", kJobSeconds, [&] {
        auto ib = Ib::connect(rec::clientId(fund::kMarket) + 4);
        fund::Fund book(*ib, today(fund::kMarket), fundState());
        const auto [done, said] = book.run(on);
        ib->close();
        return ojson{{"done", done}, {"said", said}, {"acted", book.acted()}};
      });
      const std::string said = r.value("said", std::string());
      return {r.value("done", false), said, r.value("acted", false), {said}};
    });
    mirror.changed();
    return d;
  }
  Done holdsAction(const std::string& m, const std::string& action) {
    return step([&]() -> Done {
      const auto r = holds(m, action, ojson());
      return {r.code == 0, r.last, !r.lines.empty(), r.lines};
    });
  }
  steps::Result leftovers(const std::string& m, const std::vector<std::string>& tickers, bool check) {
    steps::Result out;
    step([&]() -> Done {
      auto ib = Ib::connect(rec::clientId(m) + 5);
      std::string t;
      for (const auto& x : tickers) t += (t.empty() ? "" : ",") + x;
      out = steps::leftovers(*ib, m, t, check, today(m));
      ib->close();
      return {out.code == 0, out.last};
    });
    return out;
  }
  Done sellLeftovers(const std::string& m) {
    const auto t = modelTickers(m);
    if (t.empty()) return {true, "none placed lately", false};
    const auto r = leftovers(m, t, false);
    return {r.code == 0, r.last, !r.lines.empty()};
  }
  Done flatCheck(const std::string& m) {
    const auto t = modelTickers(m);
    if (t.empty()) {
      markDone(m, "flat");
      return {true, "none placed lately", false};
    }
    const auto r = leftovers(m, t, true);
    if ((r.code == 0 || r.code == 1) && r.last.find("held") != std::string::npos) markDone(m, "flat");
    return {r.code == 0, r.last + (r.code == 1 ? ": sold at the next open" : ""), !r.lines.empty()};
  }
  Done closeMarket(const std::string& m) {
    steps::Result r;
    step([&]() -> Done {
      auto ib = Ib::connect(rec::clientId(m));
      r = steps::close(*ib, m, today(m));
      ib->close();
      return {r.code == 0, r.last};
    });
    std::string lastLine = r.last;
    int code = r.code;
    bool acted = !r.lines.empty();
    const auto t = modelTickers(m);
    if (!t.empty()) {
      const auto r2 = leftovers(m, t, false);
      acted = acted || !r2.lines.empty();
      const auto i = r2.last.find(':');
      if (r2.last.find("held from earlier days") != std::string::npos && i != std::string::npos && r2.last.substr(i + 1).find("0 held") != 1) lastLine += "; " + r2.last;
      code = code != 0 ? code : r2.code;
    }
    return {code == 0, lastLine, acted};
  }
  Done report(const std::string& m) {
    ojson rec;
    const Done d = step([&]() -> Done {
      auto ib = Ib::connect(rec::clientId(m));
      rec = steps::report(*ib, m, today(m));
      ib->close();
      return {true, ""};
    });
    if (!d.ok || rec.is_null()) return {false, d.summary.empty() ? "no report" : d.summary};
    rec["kind"] = "result";
    historyAdd(rec);
    const std::size_t n = rec.value("trades", ojson::array()).size();
    return {true, std::to_string(n) + " shares traded", n > 0};
  }

  // --- IBKR's bars into the store: the day's fetches one at a time across the markets, a backfill one at a time
  // beside them (it can run for hours: the day's bars, which the evening's orders need, are never held back by it; all
  // share IBKR's pacing, rec::pace)
  bool claim(std::set<std::string>& fetching, const std::string& m) {
    std::lock_guard<std::mutex> l(m_);
    if (!fetching.empty()) return false;
    fetching.insert(m);
    rec::pause().fetching(true);  // the trading bridge's steps wait for this one's pause (BRIDGE_SHARED)
    return true;
  }
  void release(std::set<std::string>& fetching, const std::string& m) {
    std::lock_guard<std::mutex> l(m_);
    fetching.erase(m);
    rec::pause().fetching(!barsRunning.empty() || !backfilling.empty() || !spreading.empty() || !newsing.empty());
  }
  bool claimBars(const std::string& m) { return claim(barsRunning, m); }
  void releaseBars(const std::string& m) { release(barsRunning, m); }
  Done fetchBars(const std::string& m, bool daily) {
    if (!claimBars(m)) return {false, "waiting: another market's bars fetching"};
    struct Release {
      Bridge* b;
      std::string m;
      ~Release() { b->releaseBars(m); }
    } release{this, m};
    try {
      const fs::path kept = history / ("ibkr-" + m + ".csv");
      std::error_code ec;
      fs::create_directories(history, ec);
      if (!(fs::exists(kept) && fs::file_size(kept) > 100))
        if (const auto k = store::getDaily(m); k && k->size() > 100) csv::writeAtomic(kept, *k);
      const bool have = fs::exists(kept) && fs::file_size(kept) > 100;
      rec::pause().clearIfFree();
      // each share's history fetched whole once (rec::kWhole: 10 years), its first day at IBKR kept in the store's
      // ibkr/<MARKET>/first.csv; after that a month back a day; all of them whole when asked (`daily` false)
      std::vector<Row> keptRows = have ? csv::read(kept.string()) : std::vector<Row>{};
      std::map<std::string, std::string> lastKept;
      for (std::size_t i = 1; i < keptRows.size(); ++i)
        if (keptRows[i].size() > 1 && keptRows[i][0].size() >= 10) {
          std::string& l = lastKept[keptRows[i][1]];
          if (keptRows[i][0].compare(0, 10, l) > 0) l = keptRows[i][0].substr(0, 10);
        }
      const std::string firstPath = "ibkr/" + m + "/first.csv";
      auto first = rec::firsts(csv::parse(store::get(firstPath).value_or("")));
      const ojson book = orders(m);
      std::vector<std::string> pool;
      if (book.contains("pool") && book["pool"].is_array())
        for (const auto& x : book["pool"])
          if (x.is_string()) pool.push_back(x.get<std::string>());
      std::set<std::string> whole = rec::wholeOf(pool, first, lastKept, minusDays(today(m), 25), !daily);
      std::vector<Row> fresh;
      rec::Result r{0, ""};
      const auto fetch = [&](const std::vector<std::string>& part, const char* span) -> bool {
        ojson b2 = book;
        if (!part.empty()) b2["pool"] = part;
        std::vector<Row> got;
        const auto r2 = rec::bars(m, b2, span, got);
        r.last += (r.last.empty() ? "" : "; ") + r2.last + " (" + span + ")";
        if (r2.code != 0) return false;
        if (fresh.empty()) fresh = std::move(got);
        else fresh.insert(fresh.end(), std::make_move_iterator(got.begin() + 1), std::make_move_iterator(got.end()));
        return true;
      };
      if (pool.empty()) {  // a book without its pool: its candidates (or orders), a month back once the kept file has them
        if (!fetch({}, daily && have ? "1 M" : rec::kWhole)) return {false, r.last.empty() ? "failed" : r.last};
      } else {
        std::vector<std::string> month;
        for (const auto& t : pool)
          if (!whole.count(t)) month.push_back(t);
        if (!month.empty()) {
          if (!fetch(month, "1 M")) return {false, r.last.empty() ? "failed" : r.last};
          // a share whose month back disagrees with its kept days: fetched whole again, its month back dropped
          const auto off = rec::disagree(keptRows, fresh);
          if (!off.empty()) {
            fresh.erase(std::remove_if(fresh.begin() + 1, fresh.end(), [&](const Row& x) { return x.size() > 1 && off.count(x[1]); }), fresh.end());
            whole.insert(off.begin(), off.end());
            r.last += "; " + std::to_string(off.size()) + " whose month back disagrees with the kept days (a split or IBKR's adjustment): fetched whole again";
          }
        }
        if (!whole.empty() && !fetch(std::vector<std::string>(whole.begin(), whole.end()), rec::kWhole)) return {false, r.last.empty() ? "failed" : r.last};
      }
      if (fresh.size() < 2) return {false, r.last + ": no bars from IBKR; the kept file unchanged"};
      // the market's session not over yet (an early close's included): today's bars are partial (IBKR's bar so far), not
      // kept; the fetch after the close brings the day's own
      const std::string open = rec::unfinished(m, today(m), floor<seconds>(clockNow()));
      const auto cut = std::remove_if(fresh.begin() + 1, fresh.end(), [&](const Row& x) { return x[0].compare(0, 10, open) == 0; });
      const auto partial = std::size_t(fresh.end() - cut);
      fresh.erase(cut, fresh.end());
      // the shares fetched whole that IBKR answered: their kept days replaced by the answer, their first day kept
      std::set<std::string> answered;
      std::map<std::string, std::string> earliest;
      for (std::size_t i = 1; i < fresh.size(); ++i)
        if (whole.count(fresh[i][1])) {
          answered.insert(fresh[i][1]);
          std::string& e = earliest[fresh[i][1]];
          if (e.empty() || fresh[i][0].compare(0, 10, e) < 0) e = fresh[i][0].substr(0, 10);
        }
      for (const auto& [t, d] : earliest) first[t] = d;
      const auto all = rec::mergeDaily(std::move(keptRows), fresh, answered);
      csv::write(kept.string() + ".tmp", all);
      fs::rename(kept.string() + ".tmp", kept);
      std::set<std::string> shares;
      for (std::size_t i = 1; i < all.size(); ++i) shares.insert(all[i][1]);
      const int months = store::putDailyByMonth(m, all, m + " daily bars from IBKR " + today(m), {{firstPath, csv::text(rec::firstRows(first))}});
      return {true, r.last + (partial ? "; " + std::to_string(partial) + " of today's bars left out (the day not over)" : "") +
                        (answered.empty() ? "" : "; " + std::to_string(answered.size()) + " shares' whole history (from " + std::min_element(earliest.begin(), earliest.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->second + ")") +
                        "; " + std::to_string(all.size() - 1) + " rows kept, " + std::to_string(shares.size()) + " shares, " + all[1][0].substr(0, 10) + " to " +
                        all.back()[0].substr(0, 10) + "; " + std::to_string(months) + " month" + (months == 1 ? "" : "s") + " written to the store"};
    } catch (const std::exception& e) {
      return {false, e.what()};
    }
  }

  // the market's 5-minute bars: the day's (the orders and the candidates), or a
  // backfill of the shares given; a backfill cut by IB Gateway's restart asked again (months kept skipped), 4 rounds
  Done fetchIntraday(const std::string& m, int nDays, const std::vector<std::string>& given) {
    std::set<std::string>& mine = given.empty() ? barsRunning : backfilling;  // the day's, or a backfill
    for (;;) {
      if (claim(mine, m)) break;
      if (given.empty()) return {false, "waiting: another market's bars fetching"};
      rec::sleepFor(30);
    }
    struct Release {
      Bridge* b;
      std::set<std::string>& set;
      std::string m;
      ~Release() { b->release(set, m); }
    } released{this, mine, m};
    try {
      std::vector<std::string> list = given;
      if (given.empty()) {
        std::set<std::string> seen;
        const auto add = [&](const std::string& t) {
          if (seen.insert(t).second) list.push_back(t);
        };
        const ojson bk = orders(m);
        std::vector<std::string> day;
        for (const char* k : {"orders", "candidates"})
          if (bk.contains(k) && bk[k].is_array())
            for (const auto& o : bk[k])
              if (o.is_object() && o.contains("ticker")) day.push_back(o["ticker"].get<std::string>());
        const std::size_t lines = std::stoul(env("INTRADAY_LINES", "40"));
        std::set<std::string> d0;
        for (const auto& t : day)
          if (d0.size() < lines && d0.insert(t).second) add(t);
      }
      rec::pause().clearIfFree();
      auto r = rec::intraday(m, list, nDays, !given.empty(), [](const std::string& s) { err(s); });
      for (int round = 1; !given.empty() && round < 4; ++round) {
        const auto p = r.last.find("none for ");
        if (p == std::string::npos || std::stoi(r.last.substr(p + 9)) < 5) break;
        for (int i = 0; i < 60 && !gatewayPortOpen(); ++i) rec::sleepFor(30);
        rec::sleepFor(180);  // logged in again
        err(m + " backfill: " + r.last + "; asked again (round " + std::to_string(round + 1) + ")");
        r = rec::intraday(m, list, nDays, !given.empty(), [](const std::string& s) { err(s); });
      }
      return {r.code == 0, r.last};
    } catch (const std::exception& e) {
      return {false, "5-minute bars: " + std::string(e.what())};
    }
  }

  // the shares' headlines of the last `days` days at IBKR (`whole`: all of them again); one fetch a market at a time
  Done fetchLong(const std::string& m, const std::vector<std::string>& list) {
    for (int i = 0; !claimBars(m); ++i) {
      if (i >= 240) return {false, "waiting: another market's bars fetching"};
      rec::sleepFor(30);
    }
    struct Release {
      Bridge* b;
      std::string m;
      ~Release() { b->releaseBars(m); }
    } released{this, m};
    try {
      rec::pause().clearIfFree();
      const auto r = rec::longDaily(m, list, rec::unfinished(m, today(m), floor<seconds>(clockNow())));
      return {r.code == 0, r.last};
    } catch (const std::exception& e) {
      return {false, m + " long daily bars: " + e.what()};
    }
  }

  Done fetchNews(const std::string& m, int days, bool whole, const std::vector<std::string>& list) {
    if (!claim(newsing, m)) return {false, "waiting: the market's news fetching already"};
    struct Release {
      Bridge* b;
      std::string m;
      ~Release() { b->release(b->newsing, m); }
    } released{this, m};
    try {
      rec::pause().clearIfFree();
      const auto r = rec::news(m, list, days, whole, [](const std::string& x) { err(x); });
      return {r.code == 0, r.last};
    } catch (const std::exception& e) {
      return {false, m + " news: " + e.what()};
    }
  }

  // the market's quoted spreads (IBKR's BID_ASK 5-minute bars) over its last `sessions` sessions: the shares given, the
  // whole pool (the market's data), or else the day's (its orders and candidates); one fetch a market at a time
  Done fetchSpreads(const std::string& m, int sessions, std::vector<std::string> list, bool wholePool) {
    for (int i = 0; !claim(spreading, m); ++i) {
      if (i >= 240) return {false, "waiting: the market's spreads fetching already"};
      rec::sleepFor(30);
    }
    struct Release {
      Bridge* b;
      std::string m;
      ~Release() { b->release(b->spreading, m); }
    } released{this, m};
    try {
      if (list.empty()) {
        const ojson bk = orders(m);
        std::set<std::string> seen;
        for (const char* k : wholePool ? std::vector<const char*>{"pool"} : std::vector<const char*>{"orders", "candidates"})
          if (bk.contains(k) && bk[k].is_array())
            for (const auto& o : bk[k]) {
              const std::string t = o.is_string() ? o.get<std::string>() : o.is_object() && o.contains("ticker") ? o["ticker"].get<std::string>() : "";
              if (!t.empty() && seen.insert(t).second) list.push_back(t);
            }
      }
      if (list.empty()) return {true, m + " spreads: no shares to measure"};
      rec::pause().clearIfFree();
      const auto r = rec::spreads(m, list, sessions, [](const std::string& x) { err(x); });
      return {r.code == 0, r.last};
    } catch (const std::exception& e) {
      return {false, m + " spreads: " + e.what()};
    }
  }

  // --- the background reads: the endpoints answer at once from the latest snapshot
  // A market's IBKR state still moving: a weekday in its zone, its day not yet reported (the report comes after the
  // close's auction). Then the desk's reads are live, from IBKR each time; once over, read once more and kept.
  // (INDEX's goes on until the index trade's step after New York's close)
  bool live(const std::string& m) const {
    return sch::weekday(m, floor<seconds>(clockNow())) <= 5 && (!isDone(m, "report") || (m == dip::kMarket && bridge::calendar::session("US", today("US")) && !isDone(m, "dip-close")));
  }
  bool anyLive() const {
    for (const auto& m : automatic)
      if (marketOpen().count(m) && live(m)) return true;
    return false;
  }
  // The read now: started (or joined, when one runs), awaited up to `seconds` (the caller's answer within its time;
  // a read held back longer still lands in the cache, for the next ask).
  void readNow(const std::string& name, std::function<void()> fn, double seconds) {
    readOnce(name, std::move(fn));
    for (int i = 0; i < seconds * 10; ++i) {
      {
        std::lock_guard<std::mutex> l(m_);
        if (!reading.count(name)) return;
      }
      std::this_thread::sleep_for(milliseconds(100));
    }
  }
  void readOnce(const std::string& name, std::function<void()> fn) {
    {
      std::lock_guard<std::mutex> l(m_);
      if (!reading.insert(name).second) return;
    }
    std::thread([this, name, fn] {
      try {
        fn();
      } catch (const std::exception& e) {
        err("background read " + name + ": " + e.what());
      }
      std::lock_guard<std::mutex> l(m_);
      reading.erase(name);
    }).detach();
  }
  // A share's last year of sessions from the store's daily bars, read once a day.
  std::vector<chance::Session> sessionsOf(const std::string& m, const std::string& code) {
    const std::string id = m + " " + code, day = today(m);
    {
      std::lock_guard<std::mutex> l(m_);
      if (const auto it = pasts.find(id); it != pasts.end() && it->second.first == day) return it->second.second;
    }
    const std::string dir = "ibkr/" + m + "/daily";
    const auto names = store::list(dir);
    std::vector<std::string> months;
    for (std::size_t k = names.size() > 13 ? names.size() - 13 : 0; k < names.size(); ++k) months.push_back(store::get(dir + "/" + names[k]).value_or(""));
    const auto past = chance::sessions(months, code);
    std::lock_guard<std::mutex> l(m_);
    return (pasts[id] = {day, past}).second;
  }
  void readTrades(const std::string& m) {
    auto t = modelTickers(m);
    for (const auto& s : holdSymbols(m)) t.push_back(s);
    std::string list;
    for (const auto& x : t) list += (list.empty() ? "" : ",") + x;
    ojson got;
    const Done d = step([&]() -> Done {
      const std::string day = today(m);
      got = isolated(m + " trades", kJobSeconds, [&] {
        auto ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), rec::clientId(m) + 6, 2);
        // the held rows: the multi-day book's, and the index trade's, the world fund's or the night trades'
        const ojson index = m == dip::kMarket ? stateOf(dipState()) : ojson::object();
        ojson other = nights::Nights::desk(stateOf(nightState(m)), m);
        other.update(m == fund::kMarket ? fund::Fund::desk(stateOf(fundState())) : dip::Dip::desk(index));
        ojson s = steps::state(*ib, m, list, day, stateOf(holdState(m)), other);
        if (index.contains("test")) s["index"] = index;
        ib->close();
        return s;
      });
      return {true, ""};
    });
    const bool over = !live(m);
    if (d.ok && !got.is_null()) {
      const auto next = bridge::calendar::upcoming(m, today(m), 1);
      chance::add(got, !next.empty() && clockNow() >= next[0].opens && clockNow() < next[0].closes, [&](const std::string& code) { return sessionsOf(m, code); });
    }
    std::lock_guard<std::mutex> l(m_);
    if (!d.ok || got.is_null()) tradesNote[m] = d.summary.empty() ? "no answer from IBKR" : d.summary;
    else {
      trades[m] = {steady_clock::now(), got}, tradesNote.erase(m);
      if (over) finalReads.insert("trades-" + m);
      else finalReads.erase("trades-" + m);
    }
  }
  void readPortfolio() {
    const bool over = !anyLive();
    ojson out;
    const Done d = step([&]() -> Done {
      out = isolated("portfolio", kJobSeconds, [] {
      auto ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), rec::clientId("UK") + 8, 2);
      ojson rows = ojson::array();
      for (const auto& h : ib->portfolio()) {
        if (h.qty == 0) continue;
        rows.push_back({{"symbol", h.share.symbol}, {"exchange", h.share.primaryExchange.empty() ? h.share.exchange : h.share.primaryExchange},
                        {"currency", h.share.currency}, {"qty", h.qty}, {"price", h.marketPrice}, {"avgCost", h.avgCost}, {"value", h.qty * h.marketPrice},
                        {"unrealized", h.unrealizedPnl}});
      }
      const auto values = ib->accountValues();
      risk::note(historyDir(), values);
      ojson acct = ojson::object();
      for (const auto& [k, v] : values) acct[k] = v;
      ib->close();
      return ojson{{"positions", rows}, {"account", acct}, {"tiles", steps::accountTiles(values)}};
      });
      return {true, ""};
    });
    std::lock_guard<std::mutex> l(m_);
    if (!d.ok || out.is_null()) portfolioNote = d.summary.empty() ? "no answer from IBKR" : d.summary;
    else {
      portfolio = std::make_pair(steady_clock::now(), out), portfolioNote.clear();
      if (over) finalReads.insert("portfolio");
      else finalReads.erase("portfolio");
    }
  }
  void readIbdiag() {
    rec::pause().hold();
    ojson d;
    try {
      d = rec::diag(automatic.empty() ? "UK" : automatic[0]);
    } catch (const std::exception& e) {
      d = {{"api", false}, {"error", e.what()}};
    }
    rec::pause().release();
    std::lock_guard<std::mutex> l(m_);
    ibdiag = std::make_pair(steady_clock::now(), d);
  }

  // --- IB Gateway: its port, and its restart through IBC
  static bool gatewayPortOpen() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(uint16_t(std::stoi(env("IB_PORT", "4002"))));
    ::inet_pton(AF_INET, env("IB_HOST", "127.0.0.1").c_str(), &a.sin_addr);
    const bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    ::close(fd);
    return ok;
  }
  std::string restartGateway() { return "IBC: " + ibc("RESTART"); }

  // --- the jobs: one at a time a market and step, in the background
  void job(const std::string& m, const std::string& stepName, std::function<Done()> fn, bool doneOnOk) {
    const std::string k = m + " " + stepName;
    {
      std::lock_guard<std::mutex> l(m_);
      if (!running.insert(k).second) return;
      auto& a = attempts[k + " " + today(m)];
      a.count++, a.last = floor<seconds>(clockNow());
    }
    std::thread([this, m, stepName, fn, doneOnOk, k] {
      Done d{false, ""};
      try {
        d = fn();
      } catch (const std::exception& e) {
        d = {false, e.what()};
      }
      dayLog(m, stepName, d.lines);
      if (d.ok && doneOnOk) markDone(m, stepName);
      // a step that gave way to another market's fetch (tried again later) is not an outcome: not on the desk
      // the data's steps (bars, 5-minute bars, spreads) are no trading outcome: on the desk's Activity only when failed
      if (stepName != "hold-protect" && !(stepName.starts_with("dip-") && d.ok && !d.active) && d.summary.rfind("waiting", 0) != 0) log(m, stepName, d.ok, d.summary, d.active && !dataStep(stepName));
      err(m + " " + stepName + ": " + (d.ok ? "" : "FAILED ") + d.summary);
      std::lock_guard<std::mutex> l(m_);
      running.erase(k);
    }).detach();
  }

  sch::World world(const std::string& m) {
    sch::World w;
    w.now = floor<seconds>(clockNow());
    const std::string d = today(m);
    for (const char* s : {"leftovers", "place", "close", "flat", "report", "bars", "intraday", "hold-place", "hold-close", "hold-near", "dip-close", "fund", "night-plan", "night-buy", "night-sell", "night-check", "night-open"})
      if (isDone(m, s)) w.done.insert(s);
    w.automatic = std::find(automatic.begin(), automatic.end(), m) != automatic.end();
    w.fund = m == fund::kMarket;
    if ((w.night = w.automatic && m != dip::kMarket)) w.nightSince = nights::Nights::since(stateOf(nightState(m)));
    w.holdBook = w.automatic && liveIsHold(m);
    w.session = bridge::calendar::session(m, d), w.closesAt = bridge::calendar::earlyClose(m, d);
    if (const std::string ny = today("US"); w.automatic && m == dip::kMarket && bridge::calendar::session("US", ny)) {
      w.dip = true, w.dipHeld = stateOf(dipState()).contains("held");
      w.dipLast = bridge::calendar::weekLast("US", ny) == ny, w.dipCloses = bridge::calendar::earlyClose("US", ny);
    }
    {
      std::lock_guard<std::mutex> l(m_);
    }
    w.weekends = !env("AUTO_WEEKENDS", "").empty();
    w.barsDaily = env("BARS_DAILY", "1") != "0", w.intradayOn = env("INTRADAY", "1") != "0", w.barsSaturday = env("AUTO_BARS", "06:00");
    std::lock_guard<std::mutex> l(m_);
    w.buysOn = buys;
    w.gatewayUp = gateway.ok.value_or(true);
    w.barsRunning = !barsRunning.empty();
    for (const auto& r : running) {
      if (r.rfind(m + " ", 0) == 0) w.running.insert(r.substr(m.size() + 1));
      const std::string s = r.substr(r.find(' ') + 1);
      if (s == "leftovers" || s == "place" || s == "close" || s == "flat" || s == "report" || s == "hold-place" || s == "hold-close" || s == "hold-near" || s == "hold-record" ||
          s.starts_with("dip-") || s.starts_with("night-"))
        w.stepsPending = true;
    }
    if (!trading() && rec::pause().on()) w.stepsPending = true;  // the trading bridge's step holding IBKR (BRIDGE_SHARED)
    for (const auto& [k, a] : attempts) {
      const auto p1 = k.find(' '), p2 = k.rfind(' ');
      if (k.substr(0, p1) == m && k.substr(p2 + 1) == d) w.attempts[k.substr(p1 + 1, p2 - p1 - 1)] = a;
    }
    return w;
  }

  void tick(const std::string& m) {
    for (const auto& s : sch::due(m, world(m))) {
      if (dataStep(s) ? !fetches() : !trading()) continue;  // the other bridge's step
      if (s == "bars") job(m, s, [this, m] {
        const Done d = fetchBars(m, true);
        if (!d.ok && d.summary.find("162:") != std::string::npos) markDone(m, "bars");  // IBKR refusing the data: not asked again today
        return d;
      }, true);
      else if (s == "intraday") job(m, s, [this, m] {
        // the day's 5-minute bars, then (once they are in) the day's shares' quoted spreads, the last two sessions (a
        // failure only said); another market's fetch running: neither now, the step tried again later
        const Done d = fetchIntraday(m, 1, {});
        // IBKR gives this account no 5-minute data for the market (no permission, 162): not asked again today
        if (!d.ok && d.summary.find("message:No market") != std::string::npos)
          return Done{true, m + " 5-minute bars: IBKR gives this account no 5-minute data for the market (no market data permission); not asked again today"};
        if (!d.ok) return d;
        const Done q = fetchSpreads(m, 2, {}, false);
        return Done{true, d.summary + "; " + (q.ok ? "" : "FAILED ") + q.summary};
      }, true);
      else if (s == "leftovers") job(m, s, [this, m] { return sellLeftovers(m); }, true);
      else if (s == "place") job(m, s, [this, m] { return place(m); }, false);
      else if (s == "close") job(m, s, [this, m] { return closeMarket(m); }, true);
      else if (s == "hold-place") job(m, s, [this, m] { return placeHolds(m); }, true);
      else if (s == "hold-close") job(m, s, [this, m] { return holdsAction(m, "close"); }, true);
      else if (s == "hold-near") job(m, s, [this, m] { return nearClose(m); }, true);
      else if (s == "hold-record") job(m, s, [this, m] {
        const Done d = holdsAction(m, "record");
        if (d.ok) markDone(m, "hold-close");
        return d;
      }, false);
      else if (s == "hold-protect") job(m, s, [this, m] { return protectHolds(m); }, false);
      else if (s == "flat") job(m, s, [this, m] { return flatCheck(m); }, false);
      else if (s == "report") job(m, s, [this, m] { return report(m); }, true);
      else if (s == "fund") job(m, s, [this] { return fundLook(); }, true);
      else if (s.starts_with("night-")) job(m, s, [this, m, s] { return nightAction(m, s == "night-check" ? "sell" : s.substr(6)); }, true);
      else if (s.starts_with("dip-")) job(m, s, [this, s] { return dipAction(s.substr(4)); }, s == "dip-close");
    }
  }

  // --- the loops
  void scheduler() {
    std::error_code ec;
    fs::create_directories(cache, ec);
    for (;;) {
      std::set<std::string> markets(automatic.begin(), automatic.end());
      for (const auto& m : markets) {
        if (!marketOpen().count(m)) continue;
        try {
          tick(m);
        } catch (const std::exception& e) {
          err("scheduler " + m + ": " + e.what());
        }
      }
      beat("scheduler");
      rec::sleepFor(30);
    }
  }
  void watchdog() {
    for (;;) {
      const std::string why = rec::ping();
      const bool ok = why.empty(), hung = !ok && gatewayPortOpen();
      bool restart = false;
      std::string what;
      {
        std::lock_guard<std::mutex> l(m_);
        gateway.ok = ok, gateway.checked = stamp();
        gateway.fails = hung ? gateway.fails + 1 : 0;
        gateway.closed = !ok && !hung ? gateway.closed + 1 : 0;
        const int most = barsRunning.empty() && backfilling.empty() && !rec::pause().fetchingElsewhere() ? 3 : 6;  // a bars fetch slows the gateway's answers
        if (gateway.fails >= most || gateway.closed >= 10) {
          restart = true;
          what = gateway.closed >= 10 ? "IB Gateway's port closed for " + std::to_string(gateway.closed) + " minutes" : "IB Gateway did not answer " + std::to_string(most) + " times";
          gateway.closed = 0, gateway.fails = 0;
        }
      }
      if (restart) {
        const std::string note = restartGateway();
        {
          std::lock_guard<std::mutex> l(m_);
          gateway.restarts++, gateway.restarted = stamp(), gateway.note = note;
        }
        log("IB", "gateway restart", note.find("OK") != std::string::npos, what + ": " + note);
        err(what + ": " + note);
        beat("watchdog");
        rec::sleepFor(240);
        continue;
      }
      beat("watchdog");
      rec::sleepFor(60);
    }
  }
  void refresher() {
    for (;;) {
      readBooks(), readBuys(), readRisk();  // the pauses known before the switch first lets anything buy
      for (const auto& m : automatic) {
        try {
          const auto now = floor<seconds>(clockNow());
          const auto& t = sch::times().at(m);
          if (sch::weekday(m, now) < 6 && now >= sch::at(m, t.place, now, -30) && now < sch::at(m, t.close, now, 30)) {
            bool due;
            {
              std::lock_guard<std::mutex> l(m_);
              due = !trades.count(m) || ago(trades[m].first) >= 55;
            }
            if (due) readOnce("trades-" + m, [this, m] { readTrades(m); });
          }
        } catch (const std::exception& e) {
          err("refresher " + m + ": " + e.what());
        }
      }
      bool diagDue;
      {
        std::lock_guard<std::mutex> l(m_);
        diagDue = !ibdiag || ago(ibdiag->first) >= (ibdiag->second.value("api", false) ? 300 : 60);
      }
      if (diagDue) readOnce("diag", [this] { readIbdiag(); });
      beat("refresher");
      rec::sleepFor(20);
    }
  }
  // a loop that must never stop: anything it throws logged, started again 10 seconds later
  void daemon(const std::string& name, std::function<void()> fn) {
    std::thread([name, fn] {
      for (;;) {
        try {
          fn();
          err(name + " ended; started again in 10 seconds");
        } catch (const std::exception& e) {
          err(name + " failed (" + e.what() + "); started again in 10 seconds");
        }
        rec::sleepFor(10);
      }
    }).detach();
  }
  // the loops late by more than their limit (seconds since their last turn)
  std::map<std::string, long long> late() {
    std::lock_guard<std::mutex> l(m_);
    std::map<std::string, long long> out;
    for (const auto& [loop, limit] : std::map<std::string, long long>{{"scheduler", 300}, {"watchdog", 600}, {"refresher", 300}}) {
      if (automatic.empty() && loop != "refresher") continue;
      if (!trading() && loop != "scheduler") continue;  // the data bridge turns only its scheduler
      const auto it = beats.find(loop);
      const long long a = it == beats.end() ? ago(startedAt) : ago(it->second);
      if (a > limit) out[loop] = a;
    }
    return out;
  }

  void start() {
    loadActions();
    if (trading()) {  // the state in the store: the trading bridge's (the data bridge reads the same history folder)
      restored = mirror.restore();
      err("state: " + restored);
      mirror.start(restored);
    }
    if (!automatic.empty()) {
      if (trading()) seedDone();
      daemon("scheduler", [this] { scheduler(); });
      if (trading()) daemon("watchdog", [this] { watchdog(); });
    }
    if (trading()) daemon("refresher", [this] { refresher(); });
  }

  // --- GET /status, GET /diag
  ojson status() {
    ojson out{{"bridge", true}, {"version", version}, {"started", started}, {"gateway", gatewayPortOpen()}, {"port", std::stoi(env("IB_PORT", "4002"))},
              {"capital", book::capital()}, {"keyed", !key.empty()}, {"implementation", "c++"}};
    ojson autos = ojson::object();
    for (const auto& m : automatic) {
      const auto& t = sch::times().at(m);
      ojson td = ojson::object();
      for (const char* s : {"leftovers", "place", "close", "flat", "report", "hold-place", "hold-close"}) td[s] = isDone(m, s);
      autos[m] = {{"place", t.place}, {"close", t.close}, {"report", t.report}, {"zone", marketOpen().at(m).zone}, {"today", td}};
    }
    out["auto"] = autos;
    std::lock_guard<std::mutex> l(m_);
    out["gatewayApi"] = {{"ok", gateway.ok ? ojson(*gateway.ok) : ojson()}, {"fails", gateway.fails}, {"checked", gateway.checked}, {"restarts", gateway.restarts},
                         {"restarted", gateway.restarted}, {"note", gateway.note}};
    // its own last actions and (the trading bridge) the data bridge's, newest first
    std::vector<ojson> all;
    for (const auto& a : last) all.push_back(actionJson(a));
    if (role == "trade") try {
        for (const auto& a : ojson::parse(std::ifstream(actionsFile("data"))))
          if (a.is_object()) all.push_back(a);
      } catch (...) {
      }
    std::stable_sort(all.begin(), all.end(), [](const ojson& a, const ojson& b) { return a.value("at", "") > b.value("at", ""); });
    ojson ls = ojson::array();
    for (std::size_t i = 0; i < all.size() && i < 15; ++i) ls.push_back(all[i]);
    out["last"] = ls;
    ojson busy = ojson::array();  // the steps running now ("<MARKET> <step>"): an update of the bridge waits for none
    for (const auto& r : running) busy.push_back(r);
    out["busy"] = busy;
    return out;
  }
  ojson diag() {
    ojson out = ojson::array();
    const auto add = [&](const std::string& check, ojson ok, const std::string& detail) { out.push_back({{"check", check}, {"ok", ok}, {"detail", detail}}); };
    std::string autos;
    for (const auto& m : automatic) autos += (autos.empty() ? "" : ",") + m;
    add("Bridge", true, "version " + version + " (C++, IBKR's C++ client), running since " + started + "; automatic: " + (autos.empty() ? "off" : autos) +
                            "; capital " + g(book::capital()) + " a trade");
    const auto lt = late();
    std::string lts;
    for (const auto& [k, v] : lt) lts += (lts.empty() ? "" : ", ") + k + " " + std::to_string(v) + " s";
    add("Bridge loops", lt.empty(), lt.empty() ? "the scheduler, the watchdog and the background reads turning" : "late: " + lts);
    add("State in the store", mirror.ok() ? ojson(*mirror.ok()) : ojson(), "svr-net/eod " + std::string(Mirror::PATH) + ": " + mirror.note() + "; at start: " + restored);
    add("Store", store::lastStale().empty() ? ojson(true) : ojson(), store::lastStale().empty() ? "every read from the clone, fetched when older than 30 s"
                                                                                                  : "last read from the clone's copy: " + store::lastStale());
    add("EOD_TOKEN", !store::token().empty(), store::token().empty() ? "not set" : "set");
    for (const auto& m : automatic.empty() ? std::vector<std::string>{"UK"} : automatic) {
      try {
        const ojson bk = orders(m);
        const std::string old = stale(bk, m);
        add(m + " orders", old.empty() ? ojson(true) : ojson(), "after the close of " + bk.value("asOf", "?") + ": " +
                                                                       std::to_string(bk.value("orders", ojson::array()).size()) + " orders" + (old.empty() ? "" : " (" + old + ")"));
      } catch (const std::exception& e) {
        add(m + " orders", false, e.what());
      }
    }
    add("IB Gateway port", gatewayPortOpen(), env("IB_HOST", "127.0.0.1") + ":" + env("IB_PORT", "4002"));
    std::optional<std::pair<steady_clock::time_point, ojson>> d;
    Gateway gw;
    std::deque<Action> ls;
    {
      std::lock_guard<std::mutex> l(m_);
      d = ibdiag, gw = gateway, ls = last;
    }
    if (!d) {
      add("IB Gateway API", ojson(), "being checked in the background: ask again in a minute");
    } else if (!d->second.value("api", false)) {
      add("IB Gateway API", false, d->second.value("error", "no answer"));
    } else {
      const ojson& x = d->second;
      add("IB Gateway API", true, std::string("logged in, ") + (x.value("paper", false) ? "paper" : "LIVE") + " account; IBKR time " +
                                      (x.contains("serverTime") && x["serverTime"].is_string() ? x["serverTime"].get<std::string>() : "?") + " (checked " +
                                      std::to_string(ago(d->first)) + " s ago)");
      add("Historical data", x.value("historyBars", 0) > 0, std::to_string(x.value("historyBars", 0)) + " daily bars for " + x.value("probe", "?"));
      std::string none;
      std::set<std::string> books;
      for (const auto& m : automatic) {
        for (const auto& s : holdSymbols(m)) books.insert(s);
        books.merge(symbolsIn(nightState(m), {"held"}));
      }
      if (stateOf(dipState()).contains("held")) books.insert(dip::index().symbol);
      if (stateOf(fundState()).contains("held")) books.insert(risk::kFund);
      for (const auto& p : x.value("positions", ojson::array()))
        if (p.value("qty", 0.0) < 0 || !books.count(p.value("symbol", ""))) none += (none.empty() ? "" : ", ") + p.value("symbol", "") + (p.value("qty", 0.0) < 0 ? " (SOLD SHORT)" : "");
      std::string foreign;
      for (const auto& o : x.value("openOrders", ojson::array()))
        if (o.value("ref", "").rfind("ofm-", 0) != 0) foreign += (foreign.empty() ? "" : ", ") + o.value("action", "") + " " + o.value("symbol", "");
      add("Account watch", none.empty() && foreign.empty(), none.empty() && foreign.empty() ? "nothing unexpected at IBKR"
                                                                                            : (none.empty() ? "" : "in no book: " + none + "; ") + (foreign.empty() ? "" : "orders the bridge did not place: " + foreign));
    }
    add("IB Gateway watchdog", gw.ok ? ojson(*gw.ok) : ojson(), (gw.ok ? (*gw.ok ? "API answers" : "API does not answer") : "not checked yet") +
                                                                 std::string(" (checked ") + gw.checked + "); restarts " + std::to_string(gw.restarts) +
                                                                 (gw.restarted.empty() ? "" : ", last " + gw.restarted + ": " + gw.note));
    {
      std::lock_guard<std::mutex> l(m_);
      add("Automatic buying", buys ? ojson(true) : ojson(), buysNote);
      add("Risk limits", riskNote.empty(), riskNote.empty() ? "new buys within them" : "no new buys: " + riskNote);
      std::string pausedNow;
      for (const auto& [m, why] : booksPaused) pausedNow += (pausedNow.empty() ? "" : "; ") + m + ": " + why;
      add("Share books' loss budget", pausedNow.empty(), pausedNow.empty() ? "every market within it" : "no new shares in " + pausedNow);
    }
    for (const auto& m : automatic) {
      std::string parts;
      for (const char* s : {"leftovers", "place", "hold-place", "close", "hold-close", "flat", "report", "bars", "intraday"})
        parts += (parts.empty() ? "" : ", ") + std::string(s) + " " + (isDone(m, s) ? "done" : "-");
      add(m + " today", ojson(), parts);
    }
    bool failed = false;
    std::string lasts;
    for (const auto& a : ls) {
      failed = failed || !a.ok;
      lasts += (lasts.empty() ? "" : "; ") + a.when + " " + a.market + " " + a.action + ": " + (a.ok ? "ok" : "FAILED") + " " + a.summary;
    }
    add("Last automatic actions", failed ? ojson() : ojson(true), lasts.empty() ? "none yet" : lasts);
    return out;
  }
  static std::string sharesOf(const std::string& ticker, const std::string& market) { return ibSymbol(ticker, market); }

  // --- the endpoints
  http::Response handle(const http::Request& r) {
    const auto reply = [](int code, const ojson& j) { return http::Response{code, j.dump()}; };
    if (r.method == "GET" && r.path == "/live") {
      const auto lt = late();
      return lt.empty() ? reply(200, {{"live", true}}) : reply(503, {{"live", false}});
    }
    if (r.method == "GET" && r.path == "/status") return reply(200, status());
    if (!key.empty() && (!r.headers.count("x-bridge-key") || r.headers.at("x-bridge-key") != key)) return reply(401, {{"error", "the bridge's key is needed"}});
    {  // each bridge its own endpoints (BRIDGE_ROLE)
      const bool data = r.path == "/bars" || r.path == "/intraday" || r.path == "/spreads" || r.path == "/news";
      if (data && !fetches()) return reply(409, {{"error", "bars, 5-minute bars, spreads and news go to the data bridge (data.sock)"}});
      if (!data && !trading() && r.path != "/version") return reply(404, {{"error", "the data bridge serves bars, 5-minute bars, spreads and news only"}});
    }
    if (r.method == "GET") {
      if (r.path == "/version") return reply(200, {{"bridge", "c++"}, {"version", version}, {"api", "IBKR's C++ client"}});
      if (r.path == "/diag") return reply(200, {{"checks", diag()}});
      if (r.path == "/history") return reply(200, {{"days", book::history()}});
      if (r.path == "/portfolio") {
        // live while any market trades (from IBKR each time); once all are over, the last read kept
        bool kept;
        {
          std::lock_guard<std::mutex> l(m_);
          kept = portfolio && finalReads.count("portfolio");
        }
        if (anyLive() || !kept) readNow("portfolio", [this] { readPortfolio(); }, kLiveReadSeconds);
        std::optional<std::pair<steady_clock::time_point, ojson>> hit;
        std::string note;
        {
          std::lock_guard<std::mutex> l(m_);
          hit = portfolio, note = portfolioNote;
        }
        if (!hit) return reply(202, {{"error", note.empty() ? "being read from IBKR: ask again in a minute" : note}, {"positions", ojson::array()}});
        ojson out = hit->second;
        out["age"] = ago(hit->first), out["note"] = note;
        return reply(200, out);
      }
      if (r.path == "/trades") {
        const std::string m = r.query.count("market") ? listOf(r.query.at("market")).at(0) : "";
        if (!marketOpen().count(m)) return reply(400, {{"error", "market must be UK, EU, US, APAC or INDEX"}});
        // live while the market's day goes on (from IBKR each time); once it is reported, the last read kept
        bool kept;
        {
          std::lock_guard<std::mutex> l(m_);
          kept = trades.count(m) && finalReads.count("trades-" + m);
        }
        if (live(m) || !kept) readNow("trades-" + m, [this, m] { readTrades(m); }, kLiveReadSeconds);
        std::optional<std::pair<steady_clock::time_point, ojson>> hit;
        std::string note;
        {
          std::lock_guard<std::mutex> l(m_);
          if (trades.count(m)) hit = trades[m];
          note = tradesNote.count(m) ? tradesNote[m] : "";
        }
        if (!hit) return reply(202, {{"error", note.empty() ? "being read from IBKR: ask again in a minute" : note}, {"shares", ojson::array()}});
        ojson out = hit->second;
        out["age"] = ago(hit->first), out["note"] = note;
        const Buys on = marketBuys(m);
        out["buys"] = on == Buys::near ? ojson("near") : ojson(on == Buys::all);
        if (std::lock_guard<std::mutex> l(m_); !riskNote.empty()) out["stopped"] = riskNote;
        else if (booksPaused.count(m)) out["paused"] = booksPaused[m];
        {
          std::lock_guard<std::mutex> l(m_);
          out["checks"] = checksLog.count(m) ? checksLog[m] : ojson();  // the market's checks today (count, last, interval)
        }
        // the market's next sessions (bridge/calendar.hpp), today's first while it holds one: the page's clock, fresh on a
        // day without a session too (the day's read above is then an earlier session's)
        out["sessions"] = ojson::array();
        for (const auto& s : bridge::calendar::upcoming(m, today(m), 5))
          out["sessions"].push_back({{"day", s.day}, {"opens", std::format("{:%FT%TZ}", s.opens)}, {"closes", std::format("{:%FT%TZ}", s.closes)}});
        return reply(200, out);
      }
      return reply(404, {{"error", "not found"}});
    }
    if (r.method != "POST") return reply(404, {{"error", "not found"}});
    ojson body;
    try {
      body = r.body.empty() ? ojson::object() : ojson::parse(r.body);
    } catch (...) {
      return reply(400, {{"error", "bad JSON"}});
    }
    if (r.path == "/ibc") {
      std::string cmd = body.value("command", "");
      for (auto& c : cmd) c = char(std::toupper((unsigned char)c));
      if (cmd != "RESTART" && cmd != "RECONNECTACCOUNT" && cmd != "RECONNECTDATA") return reply(400, {{"error", "command must be RESTART, RECONNECTACCOUNT or RECONNECTDATA"}});
      const std::string a = ibc(cmd);
      const bool ok = a.rfind("OK", 0) == 0;
      log("-", "ibc " + cmd, ok, "IBC: " + a);
      return reply(ok ? 200 : 502, {{"ok", ok}, {"log", "IBC: " + a}});
    }
    if (r.path == "/flatten") {
      std::vector<std::string> syms;
      for (const auto& s : body.value("symbols", ojson::array()))
        if (s.is_string() && !s.get<std::string>().empty()) syms.push_back(s.get<std::string>());
      if (syms.empty()) return reply(400, {{"error", "send {\"symbols\": [...]}: the shares to sell"}});
      try {
        auto ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), 95, 2);
        const auto lines = flatten(*ib, syms, std::format("{:%F}", floor<days>(clockNow())));
        ib->close();
        std::string all;
        for (const auto& l : lines) all += (all.empty() ? "" : "; ") + l;
        log("-", "flatten", true, all);
        return reply(200, {{"ok", true}, {"log", all}});
      } catch (const std::exception& e) {
        return reply(500, {{"ok", false}, {"log", std::string("flatten: ") + e.what()}});
      }
    }
    if (r.path == "/restart") {
      const std::string note = restartGateway();
      log("-", "gateway restart", note.find("OK") != std::string::npos, note);
      return reply(200, {{"ok", note.find("OK") != std::string::npos}, {"log", note}});
    }
    const std::string m = body.contains("market") && body["market"].is_string() ? listOf(body["market"].get<std::string>()).at(0) : "";
    if (!marketOpen().count(m)) return reply(400, {{"error", "market must be UK, EU, US, APAC or INDEX"}});
    if (r.path == "/place") {
      if (body.value("dryRun", false)) {
        try {
          const ojson bk = orders(m);
          std::string log;
          int n = 0;
          for (const auto& o : bk.value("orders", ojson::array())) {
            if (!o.is_object()) continue;
            ++n;
            log += "  " + o.value("ticker", "?") + ": buy " + (o.contains("quantity") ? o["quantity"].dump() : "?") + " at " +
                   (o.contains("limit") && o["limit"].is_number() ? g(o["limit"].get<double>()) : "?") + (o.value("entry", "") == "open" ? " (as it goes in only)" : "") + "\n";
          }
          log += m + " dry run: " + std::to_string(n) + " orders of the " + (bk.value("book", "") == "hold" ? "multi-day book" : "book") + " from " +
                 bk.value("asOf", "?") + "; nothing sent to IBKR";
          return reply(200, {{"ok", true}, {"log", log}});
        } catch (const std::exception& e) {
          return reply(502, {{"error", std::string("orders not available: ") + e.what()}});
        }
      }
      if (!liveIsHold(m)) return reply(409, {{"ok", false}, {"log", m + ": the orders are not a multi-day book: the bridge places only multi-day books"}});
      if (isRunning(m, "hold-place")) return reply(409, {{"ok", false}, {"log", m + ": the book is being placed already"}});
      markDone(m, "place");
      job(m, "hold-place", [this, m] { return placeHolds(m); }, true);
      return reply(202, {{"ok", true}, {"log", m + ": placing the multi-day book again (a minute or two; buys already working are kept)"}});
    }
    if (r.path == "/bars") {
      // the pool's daily bars now: {"markets": [...]} one after another (each waits its turn), a month back for a share
      // whose history the store has whole ("daily": true), else every share's whole history again (rec::kWhole). Shares
      // named ("tickers"): these alone, from their first day at IBKR, into the store's long/<MARKET>
      std::vector<std::string> named;
      if (body.contains("tickers") && body["tickers"].is_array())
        for (const auto& t : body["tickers"])
          if (t.is_string() && !t.get<std::string>().empty()) named.push_back(t.get<std::string>());
      if (!named.empty()) {
        std::thread([this, m, named] {
          const Done d = fetchLong(m, named);
          log(m, "long", d.ok, d.summary, false);
        }).detach();
        return reply(202, {{"ok", true}, {"log", m + ": fetching the daily bars of " + std::to_string(named.size()) + " shares from their first day at IBKR"}});
      }
      std::vector<std::string> ms;
      if (body.contains("markets") && body["markets"].is_array())
        for (const auto& x : body["markets"])
          if (x.is_string() && std::find(book::MARKETS.begin(), book::MARKETS.end(), x.get<std::string>()) != book::MARKETS.end()) ms.push_back(x.get<std::string>());
      if (ms.empty()) ms.push_back(m);
      const bool daily = body.value("daily", false);
      std::thread([this, ms, daily] {
        for (const auto& mk : ms) {
          Done d{false, ""};
          for (int i = 0; i < 240; ++i) {
            d = fetchBars(mk, daily);
            if (d.summary.rfind("waiting", 0) != 0) break;
            rec::sleepFor(30);
          }
          log(mk, "bars", d.ok, d.summary);  // not marked done: the day's own fetch after the report still runs
        }
      }).detach();
      std::string names;
      for (const auto& x : ms) names += (names.empty() ? "" : ",") + x;
      return reply(202, {{"ok", true}, {"log", names + ": fetching the pools' daily bars from IBKR, one market after another (" + std::string(daily ? "a month back, a share's whole history once" : "every share's whole history, 10 years at most") + ")"}});
    }
    if (r.path == "/intraday") {
      const int nDays = body.contains("days") && body["days"].is_number() ? std::max(1, std::min(800, body["days"].get<int>())) : 60;
      std::vector<std::string> given;
      if (body.contains("tickers") && body["tickers"].is_array())
        for (const auto& t : body["tickers"])
          if (t.is_string() && !t.get<std::string>().empty()) given.push_back(t.get<std::string>());
      std::thread([this, m, nDays, given] {
        const Done d = fetchIntraday(m, nDays, given);
        log(m, "intraday", d.ok, d.summary, false);
      }).detach();
      return reply(202, {{"ok", true}, {"log", m + ": fetching " + std::to_string(nDays) + " sessions of 5-minute bars from IBKR in the background (" +
                                                   std::to_string(given.size()) + " shares)"}});
    }
    if (r.path == "/ibkr-check") {
      // the market's IBKR check now: the account, the data type IBKR gives (1 real time, 3 delayed), the quote, the
      // daily and the quote history of one liquid share
      rec::pause().hold();
      ojson d;
      try {
        d = rec::diag(m);
      } catch (const std::exception& e) {
        d = {{"api", false}, {"error", e.what()}};
      }
      rec::pause().release();
      return reply(200, d);
    }
    if (r.path == "/news") {  // {"days": calendar days back (3650), "tickers": [...], "whole": all of them again, not only those since the store's newest}
      const int nDays = body.contains("days") && body["days"].is_number() ? std::max(1, std::min(3650, body["days"].get<int>())) : 3650;
      std::vector<std::string> given;
      if (body.contains("tickers") && body["tickers"].is_array())
        for (const auto& t : body["tickers"])
          if (t.is_string() && !t.get<std::string>().empty()) given.push_back(t.get<std::string>());
      const bool whole = body.contains("whole") && body["whole"].is_boolean() && body["whole"].get<bool>();
      std::thread([this, m, nDays, whole, given] {
        const Done d = fetchNews(m, nDays, whole, given);
        log(m, "news", d.ok, d.summary, false);
      }).detach();
      return reply(202, {{"ok", true}, {"log", m + ": fetching " + std::to_string(nDays) + " days of news from IBKR in the background (" + std::to_string(given.size()) + " shares)"}});
    }
    if (r.path == "/spreads") {
      // the quoted spreads now: {"days": sessions (20), "pool": true for the market's whole pool (else the day's shares),
      // "tickers": [...] these shares}
      const int nDays = body.contains("days") && body["days"].is_number() ? std::max(1, std::min(60, body["days"].get<int>())) : 20;
      const bool pool = body.value("pool", false);
      std::vector<std::string> given;
      if (body.contains("tickers") && body["tickers"].is_array())
        for (const auto& t : body["tickers"])
          if (t.is_string() && !t.get<std::string>().empty()) given.push_back(t.get<std::string>());
      std::thread([this, m, nDays, given, pool] {
        const Done d = fetchSpreads(m, nDays, given, pool);
        log(m, "spreads", d.ok, d.summary, false);
      }).detach();
      return reply(202, {{"ok", true}, {"log", m + ": fetching " + std::to_string(nDays) + " sessions of quoted spreads from IBKR in the background (" +
                                                   (given.empty() ? std::string(pool ? "the whole pool" : "the day's shares") : std::to_string(given.size()) + " shares") + ")"}});
    }
    if (r.path == "/test-order") {
      const ojson t = testOrder(m);
      const bool ok = t.value("accepted", false);
      std::string msgs;
      for (const auto& x : t.value("messages", ojson::array())) msgs += (msgs.empty() ? "" : " | ") + x.get<std::string>();
      const std::string summary = ok ? "test order accepted by IBKR (" + t.value("probe", "?") + ", cancelled: " + t.value("cancelled", ojson()).dump() + ")"
                                     : "test order refused: " + t.value("fate", "") + " [IBKR: " + (msgs.empty() ? t.value("error", "") : msgs) + "]";
      log(m, "test-order", ok, summary);
      return reply(200, {{"ok", ok}, {"result", t}, {"log", summary}});
    }
    if (r.path == "/report" || r.path == "/liquidate" || r.path == "/close") {
      const Done d = r.path == "/report" ? report(m) : r.path == "/liquidate" ? holdsAction(m, "liquidate") : closeMarket(m);
      if (r.path == "/liquidate") {
        const Done t = m == dip::kMarket ? dipAction("sell") : nightAction(m, "now");
        return reply(d.ok && t.ok ? 200 : 500, {{"ok", d.ok && t.ok}, {"log", d.summary + "; " + t.summary}});
      }
      return reply(d.ok ? 200 : 500, {{"ok", d.ok}, {"log", d.summary}});
    }
    return reply(404, {{"error", "not found"}});
  }
};

}  // namespace

// the time zones beside the program (bridge/zoneinfo.hpp)
namespace __gnu_cxx {
const char* zoneinfo_dir_override() { return bridge::zoneinfoDir(); }
}  // namespace __gnu_cxx

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  crashReport();
  // every market's zone, or no start: the day's steps are times in them (a bridge that cannot read them would trade
  // at the wrong times, or not at all)
  for (const auto& [m, o] : marketOpen()) try {
      sch::zoneOf(m);
    } catch (const std::exception& e) {
      err(std::string("the time zones cannot be read (") + bridge::zoneinfoDir() + "/tzdata.zi): " + e.what());
      return 1;
    }
  static Bridge b;
  if (argc > 1) b.role = argv[1];
  if (!b.role.empty() && b.role != "trade" && b.role != "data") {
    err("the role must be trade or data (or none: both): " + b.role);
    return 2;
  }
  b.start();
  const std::string socket = env("BRIDGE_SOCKET", (b.history / (b.role == "data" ? "data.sock" : "bridge.sock")).string());
  try {
    http::Server server(socket, [](const http::Request& r) { return b.handle(r); });
    err("listening on " + server.path() + " (version " + b.version + (b.role.empty() ? "" : ", the " + b.role + " bridge") + ")");
    server.run();
  } catch (const std::exception& e) {
    err(e.what());
    return 1;
  }
  return 0;
}
