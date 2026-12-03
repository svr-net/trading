// ofm_bridge: the broker bridge beside IB Gateway, in C++ on IBKR's
// C++ client. Every market's automatic day, the live PSAR book, IBKR's bars into the store, and the endpoints the
// gateway workflow calls. Its parts (each checked on its own: tests/bridge, tests/psar, tests/eod):
//   bridge/schedule.hpp    which steps start now (a pure function of the time, the day's marks, what runs)
//   bridge/holds.hpp       the multi-day book (placed, protected every 5 minutes, closed), flatten
//   bridge/steps.hpp       the leftovers, the close, the day's report, today's trades
//   bridge/recordings.hpp  the daily bars, the 5-minute backfill (IBKR's pacing), the IBKR check, the watchdog's ping
//   bridge/psar_venue.hpp  the PSAR session on IBKR (include/intraday/session.hpp: the engine's fused kernels)
//   bridge/store.hpp       svr-net/eod through libgit2 (a bare clone; a write one commit)
//   bridge/mirror.hpp      the bridge's state into the store (restored at the start)
//   bridge/http.hpp        the endpoints (HTTP on a Unix socket beside the history: no network port)
// Loops: the scheduler (30 s), the watchdog (60 s: IB Gateway restarted through IBC when its API stays silent), the
// background reads (20 s: today's trades, the account, the IBKR check). A loop's failure is logged and it starts again.
// GET /live answers 503 when a loop is late (the container then restarts the bridge).
//
// Environment: AUTO_MARKETS (automatic markets), PSAR (the PSAR book's markets, UK,US), BRIDGE_KEY (the endpoints' key),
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
#include "bridge/holds.hpp"
#include "bridge/http.hpp"
#include "bridge/mirror.hpp"
#include "bridge/psar_venue.hpp"
#include "bridge/recordings.hpp"
#include "bridge/schedule.hpp"
#include "bridge/services.hpp"
#include "bridge/steps.hpp"
#include "bridge/store.hpp"
#include "bridge/zoneinfo.hpp"
#include "intraday/live.hpp"
#include "intraday/session.hpp"
#include "strategy/backend.hpp"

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
};

// --- the bridge's state ------------------------------------------------------------------------------------------
struct Action {
  std::string when, market, action;
  bool ok;
  std::string summary;
};

class Bridge {
 public:
  const std::vector<std::string> automatic = listOf(env("AUTO_MARKETS", ""));
  const std::vector<std::string> psarMarkets = listOf(env("PSAR", "UK,US"));
  const std::string key = env("BRIDGE_KEY", ""), version = env("BRIDGE_VERSION", "unknown");
  const fs::path history = book::historyDir(), cache = book::cacheDir();
  const std::string started = stamp();
  const steady_clock::time_point startedAt = steady_clock::now();
  Mirror mirror;
  std::string restored = "not started";
  std::unique_ptr<strat::Backend> backend = strat::backends().at("threads")();

  // the day's done marks: files (history/state/<day>/<MARKET>-<step>), kept with the state in the store
  fs::path mark(const std::string& m, const std::string& step) const { return history / "state" / sch::day(m, floor<seconds>(clockNow())) / (m + "-" + step); }
  bool isDone(const std::string& m, const std::string& step) const { return fs::exists(mark(m, step)); }
  void markDone(const std::string& m, const std::string& step) {
    std::error_code ec;
    fs::create_directories(mark(m, step).parent_path(), ec);
    std::ofstream(mark(m, step)).flush();
    mirror.changed();
  }

  std::mutex m_;  // the maps below
  std::map<std::string, sch::Attempt> attempts;  // "<MARKET> <step> <day>"
  std::set<std::string> running;                // "<MARKET> <step>"
  std::set<std::string> barsRunning;            // markets fetching the day's bars (the schedule's bars and intraday)
  std::set<std::string> backfilling;            // a market's 5-minute backfill (one at a time; never holds back the day's)
  std::deque<Action> last;
  std::map<std::string, steady_clock::time_point> beats;
  std::map<std::string, std::pair<steady_clock::time_point, ojson>> trades;
  std::map<std::string, std::string> tradesNote;
  std::optional<std::pair<steady_clock::time_point, ojson>> portfolio, ibdiag;
  std::string portfolioNote;
  std::set<std::string> reading;
  std::map<std::string, std::pair<std::string, bool>> liveHold;  // market -> (day, is a hold book)
  std::map<std::string, std::string> planDay;                    // market -> the day its PSAR plan was read
  struct Gateway {
    std::optional<bool> ok;
    int fails = 0, closed = 0, restarts = 0;
    std::string checked, restarted, note;
  } gateway;
  bool buys = true;
  std::set<std::string> buysOff;
  std::string buysNote = "on (config/buys.json not read yet)";

  void log(const std::string& market, const std::string& action, bool ok, const std::string& summary) {
    std::lock_guard<std::mutex> l(m_);
    last.push_front({stamp(market), market, action, ok, summary});
    while (last.size() > 10) last.pop_back();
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
  std::set<std::string> holdSymbols(const std::string& m) const {
    std::set<std::string> out;
    try {
      const ojson st = ojson::parse(std::ifstream(holdState(m)));
      if (st.contains("positions") && st["positions"].is_object())
        for (const auto& [k, v] : st["positions"].items()) out.insert(k);
    } catch (...) {
    }
    return out;
  }
  // the shares the model placed in this market lately (the leftovers step's only shares; never the book's)
  std::vector<std::string> modelTickers(const std::string& m) const {
    const std::string since = std::format("{:%F}", floor<days>(clockNow()) - days(10));
    std::set<std::string> out;
    for (const auto& r : historyLines()) {
      if (r.value("kind", "") != "placed" || r.value("market", "") != m || r.value("date", "") < since) continue;
      if (r.contains("orders") && r["orders"].is_array())
        for (const auto& o : r["orders"])
          if (o.is_object() && o.contains("ticker")) out.insert(o["ticker"].get<std::string>());
    }
    const auto keep = holdSymbols(m);
    std::vector<std::string> v;
    for (const auto& t : out)
      if (!keep.count(t.substr(t.rfind(':') == std::string::npos ? 0 : t.rfind(':') + 1))) v.push_back(t);
    return v;
  }

  // --- the orders file, and whether it is from the last session
  ojson orders(const std::string& m) const { return book::orders(m); }
  static std::string lastSession(const std::string& day) {
    auto d = parseDay(day) - days(1);
    while (std::chrono::weekday{d}.iso_encoding() >= 6) d -= days(1);
    return std::format("{:%F}", d);
  }
  std::string stale(const ojson& bk, const std::string& m) const {
    const std::string asOf = bk.value("asOf", "");
    if (asOf.empty()) return "orders with no date";
    return asOf < lastSession(today(m)) ? "orders from " + asOf + ", not from the last session (" + lastSession(today(m)) + ")" : "";
  }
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
      std::set<std::string> off;
      if (j.contains("markets") && j["markets"].is_object())
        for (const auto& [k, v] : j["markets"].items())
          if (v.is_boolean() && !v.get<bool>()) off.insert(k);
      std::lock_guard<std::mutex> l(m_);
      buys = !(j.contains("buys") && j["buys"].is_boolean() && !j["buys"].get<bool>());
      buysOff = off;
      std::string o;
      for (const auto& x : off) o += (o.empty() ? "" : ", ") + x;
      buysNote = std::string(buys ? "on" : "off") + (off.empty() ? "" : ", no new buys in " + o) + " (config/buys.json, read " + stamp() + ")";
    } catch (...) {
    }
  }
  bool marketBuys(const std::string& m) {
    std::lock_guard<std::mutex> l(m_);
    return !buysOff.count(m);
  }

  // --- a step: the bars fetches paused while it runs (they slow the gateway's other answers)
  template <class F>
  Done step(F f) {
    rec::Pause& p = rec::pause();
    p.hold();
    bool fetching;
    {
      std::lock_guard<std::mutex> l(m_);
      fetching = !barsRunning.empty() || !backfilling.empty();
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
    auto ib = Ib::connect(rec::clientId(m) + 7);
    Holds h(*ib, m, action, holdState(m), 1000.0, today(m));
    std::string lastLine;
    try {
      lastLine = h.run(bk);
    } catch (...) {
      mirror.changed();
      throw;
    }
    mirror.changed();
    ib->close();
    return {0, h.lines(), lastLine};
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
        return {true, "a multi-day book (" + std::to_string(n) + " orders, held up to " + g(bk.value("days", 5.0)) + " days): placed by hold-place"};
      }
      return {false, "not a multi-day book (\"book\": \"hold\"): the bridge places only multi-day books"};
    } catch (const std::exception& e) {
      return {false, e.what()};
    }
  }
  Done placeHolds(const std::string& m) {
    return step([&]() -> Done {
      ojson bk = orders(m);
      const std::string old = stale(bk, m);
      if (!marketBuys(m) || !old.empty()) bk["orders"] = ojson::array();  // no new buys: its book's updates only
      const auto r = holds(m, "place", bk);
      return {r.code == 0, old.empty() ? r.last : old + ": no new buys; " + r.last};
    });
  }
  Done protectHolds(const std::string& m) {
    const Done d = step([&]() -> Done {
      const auto r = holds(m, "protect", ojson());
      std::string acted;
      for (const auto& x : r.lines)
        if (x.find("bought back") != std::string::npos || x.find("NO STOP") != std::string::npos || x.find("partly filled") != std::string::npos ||
            x.find("sigma") != std::string::npos)
          acted += (acted.empty() ? "" : "; ") + x;
      return {r.code == 0, acted.empty() ? "" : acted};
    });
    if (!d.ok || !d.summary.empty()) log(m, "hold-protect", d.ok, d.summary);
    return d;
  }
  Done holdsAction(const std::string& m, const std::string& action) {
    return step([&]() -> Done {
      const auto r = holds(m, action, ojson());
      return {r.code == 0, r.last};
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
    if (t.empty()) return {true, "none placed lately"};
    const auto r = leftovers(m, t, false);
    return {r.code == 0, r.last};
  }
  Done flatCheck(const std::string& m) {
    const auto t = modelTickers(m);
    if (t.empty()) {
      markDone(m, "flat");
      return {true, "none placed lately"};
    }
    const auto r = leftovers(m, t, true);
    if ((r.code == 0 || r.code == 1) && r.last.find("held") != std::string::npos) markDone(m, "flat");
    return {r.code == 0, r.last + (r.code == 1 ? ": sold at the next open" : "")};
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
    const auto t = modelTickers(m);
    if (!t.empty()) {
      const auto r2 = leftovers(m, t, false);
      const auto i = r2.last.find(':');
      if (r2.last.find("held from earlier days") != std::string::npos && i != std::string::npos && r2.last.substr(i + 1).find("0 held") != 1) lastLine += "; " + r2.last;
      code = code != 0 ? code : r2.code;
    }
    return {code == 0, lastLine};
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
    return {true, std::to_string(rec.value("trades", ojson::array()).size()) + " shares traded"};
  }

  // --- IBKR's bars into the store: the day's fetches one at a time across the markets, a backfill one at a time
  // beside them (it can run for hours: the day's bars, which the evening's orders need, are never held back by it; all
  // share IBKR's pacing, rec::pace)
  bool claim(std::set<std::string>& fetching, const std::string& m) {
    std::lock_guard<std::mutex> l(m_);
    if (!fetching.empty()) return false;
    fetching.insert(m);
    return true;
  }
  void release(std::set<std::string>& fetching, const std::string& m) {
    std::lock_guard<std::mutex> l(m_);
    fetching.erase(m);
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
        if (const auto k = store::getDaily(m); k && k->size() > 100) store::writeAtomic(kept, *k);
      const bool have = fs::exists(kept) && fs::file_size(kept) > 100;
      rec::pause().clearIfFree();
      std::vector<Row> fresh;
      // a month back for the pool's shares the kept file has a year of; two years for the others (a share new to the
      // pool: its history, not only its last month)
      const ojson book = orders(m);
      ojson shortPool = ojson::array(), longPool = ojson::array();
      {
        std::map<std::string, int> days;
        if (have)
          for (const auto& row : csv::read(kept.string()))
            if (row.size() > 1) ++days[row[1]];
        std::vector<std::string> pool;
        if (book.contains("pool") && book["pool"].is_array())
          for (const auto& x : book["pool"])
            if (x.is_string()) pool.push_back(x.get<std::string>());
        for (const auto& t : pool) (daily && have && days[t] >= 250 ? shortPool : longPool).push_back(t);
      }
      rec::Result r{0, ""};
      for (const auto& [part, span] : {std::pair<const ojson*, const char*>{&shortPool, "1 M"}, {&longPool, "2 Y"}}) {
        if (part->empty() && !(part == &shortPool && longPool.empty())) continue;
        ojson b2 = book;
        if (!part->empty()) b2["pool"] = *part;
        std::vector<Row> got;
        const auto r2 = rec::bars(m, b2, part->empty() ? (daily && have ? "1 M" : "2 Y") : span, got);
        if (r2.code != 0) return {false, r2.last.empty() ? "failed" : r2.last};
        if (fresh.empty()) fresh = got;
        else fresh.insert(fresh.end(), got.begin() + (got.empty() ? 0 : 1), got.end());
        r.last += (r.last.empty() ? "" : "; ") + r2.last + (part->empty() ? "" : std::string(" (") + span + ")");
      }
      if (fresh.size() < 2) return {false, r.last + ": no bars from IBKR; the kept file unchanged"};
      // the market's day not over yet (before its report): today's bars are partial (IBKR's bar so far), not kept; the
      // fetch after the report brings the day's own
      std::size_t partial = 0;
      if (floor<seconds>(clockNow()) < sch::at(m, sch::times().at(m).report, floor<seconds>(clockNow()))) {
        const std::string d = today(m);
        std::vector<Row> keep{fresh[0]};
        for (std::size_t i = 1; i < fresh.size(); ++i)
          if (fresh[i][0].substr(0, 10) == d) ++partial;
          else keep.push_back(fresh[i]);
        fresh = keep;
      }
      const auto all = rec::mergeDaily(have ? csv::read(kept.string()) : std::vector<Row>{}, fresh);
      csv::write(kept.string() + ".tmp", all);
      fs::rename(kept.string() + ".tmp", kept);
      std::set<std::string> shares;
      for (std::size_t i = 1; i < all.size(); ++i) shares.insert(all[i][1]);
      const int months = store::putDailyByMonth(m, all, m + " daily bars from IBKR " + today(m));
      return {true, r.last + (partial ? "; " + std::to_string(partial) + " of today's bars left out (the day not over)" : "") + "; " +
                        std::to_string(all.size() - 1) + " rows kept, " + std::to_string(shares.size()) + " shares, the latest " +
                        all.back()[0].substr(0, 10) + "; " + std::to_string(months) + " month" + (months == 1 ? "" : "s") + " written to the store"};
    } catch (const std::exception& e) {
      return {false, e.what()};
    }
  }

  // the PSAR plan (psar/<MARKET>.json in the store, the evening scan's), read once a day into the cache
  fs::path psarPlan(const std::string& m) {
    const fs::path f = cache / ("psar-" + m + ".json");
    const std::string d = today(m);
    bool fresh;
    {
      std::lock_guard<std::mutex> l(m_);
      fresh = planDay[m] == d;
    }
    if (!fresh || !fs::exists(f)) {
      if (const auto b = store::get("psar/" + m + ".json"); b && !b->empty()) {
        store::writeAtomic(f, *b);
        std::lock_guard<std::mutex> l(m_);
        planDay[m] = d;
      }
    }
    return f;
  }
  std::vector<std::string> psarShares(const std::string& m) {
    try {
      const fs::path f = psarPlan(m);
      if (!fs::exists(f)) return {};
      std::vector<std::string> out;
      const ojson j = ojson::parse(std::ifstream(f));
      if (j.contains("shares") && j["shares"].is_object())
        for (const auto& [k, v] : j["shares"].items()) out.push_back(k);
      return out;
    } catch (const std::exception& e) {
      err("psar plan " + m + ": " + e.what());
      return {};
    }
  }

  // the market's 5-minute bars: the day's (the PSAR plan's shares, the orders, candidates and technical screen), or a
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
        if (std::find(psarMarkets.begin(), psarMarkets.end(), m) != psarMarkets.end())
          for (const auto& t : psarShares(m)) add(t);
        const ojson bk = orders(m);
        std::vector<std::string> day;
        for (const char* k : {"orders", "candidates"})
          if (bk.contains(k) && bk[k].is_array())
            for (const auto& o : bk[k])
              if (o.is_object() && o.contains("ticker")) day.push_back(o["ticker"].get<std::string>());
        if (bk.contains("technical") && bk["technical"].contains("screen"))
          for (const char* k : {"buy", "sell"})
            if (bk["technical"]["screen"].contains(k))
              for (const auto& o : bk["technical"]["screen"][k])
                if (o.is_object() && o.contains("ticker")) day.push_back(o["ticker"].get<std::string>());
        const std::size_t lines = std::stoul(env("INTRADAY_LINES", "40"));
        std::set<std::string> d0;
        for (const auto& t : day)
          if (d0.size() < lines && d0.insert(t).second) add(t);
      }
      rec::pause().clearIfFree();
      auto r = rec::intraday(m, list, nDays, [](const std::string& s) { err(s); });
      for (int round = 1; !given.empty() && round < 4; ++round) {
        const auto p = r.last.find("none for ");
        if (p == std::string::npos || std::stoi(r.last.substr(p + 9)) < 5) break;
        for (int i = 0; i < 60 && !gatewayPortOpen(); ++i) rec::sleepFor(30);
        rec::sleepFor(180);  // logged in again
        err(m + " backfill: " + r.last + "; asked again (round " + std::to_string(round + 1) + ")");
        r = rec::intraday(m, list, nDays, [](const std::string& s) { err(s); });
      }
      return {r.code == 0, r.last};
    } catch (const std::exception& e) {
      return {false, "5-minute bars: " + std::string(e.what())};
    }
  }

  // --- the live PSAR book: a session a market, in-process (the engine's kernels on the back end's threads)
  std::map<std::string, std::shared_ptr<std::atomic<bool>>> psarRunning;
  bool psarActive(const std::string& m) {
    std::lock_guard<std::mutex> l(m_);
    const auto it = psarRunning.find(m);
    return it != psarRunning.end() && it->second->load();
  }
  void startPsar(const std::string& m) {
    const fs::path plan = psarPlan(m);
    if (!fs::exists(plan)) {
      err("psar " + m + ": no plan in the store yet");
      return;
    }
    auto flag = std::make_shared<std::atomic<bool>>(true);
    {
      std::lock_guard<std::mutex> l(m_);
      psarRunning[m] = flag;
    }
    std::thread([this, m, plan, flag] {
      try {
        const auto now = floor<seconds>(clockNow());
        const auto& ses = sch::psarSessions().at(m);
        psar::SessionOptions o;
        o.open = sch::at(m, ses.first, now).time_since_epoch().count(), o.until = sch::at(m, ses.second, now, 10).time_since_epoch().count();
        o.statePath = (history / ("holds-" + m + "P.json")).string();
        const auto& ms = book::MARKETS;
        IbVenue venue(m, today(m), 300 + int(std::find(ms.begin(), ms.end(), m) - ms.begin()));
        venue.onSay = [this, m](const std::string& l) {
          err(l);
          if (l.find("bought") != std::string::npos || l.find("sold") != std::string::npos || l.find("NO STOP") != std::string::npos ||
              l.find("did not fill") != std::string::npos || l.find("not placed") != std::string::npos || l.find("qualified") != std::string::npos ||
              l.find("session over") != std::string::npos)
            log(m, "psar", l.find("NO STOP") == std::string::npos && l.find("not placed") == std::string::npos, l);
          mirror.changed();
        };
        psar::Book bk(psar::planOf(ojson::parse(std::ifstream(plan))), today(m));
        if (fs::exists(o.statePath)) bk.restore(ojson::parse(std::ifstream(o.statePath)));
        const int code = psar::runSession(venue, bk, o, *backend);
        venue.close();
        if (code != 0) log(m, "psar", false, m + " PSAR: the session ended (" + std::to_string(code) + ")");
      } catch (const std::exception& e) {
        log(m, "psar", false, m + " PSAR: " + e.what());
      }
      mirror.changed();
      *flag = false;
    }).detach();
  }

  // --- the background reads: the endpoints answer at once from the latest snapshot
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
  void readTrades(const std::string& m) {
    auto t = modelTickers(m);
    for (const auto& s : holdSymbols(m)) t.push_back(s);
    std::string list;
    for (const auto& x : t) list += (list.empty() ? "" : ",") + x;
    ojson got;
    const Done d = step([&]() -> Done {
      auto ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), rec::clientId(m) + 6, 2);
      got = steps::state(*ib, m, list, book::capital(), today(m));
      ib->close();
      return {true, ""};
    });
    std::lock_guard<std::mutex> l(m_);
    if (!d.ok || got.is_null()) tradesNote[m] = d.summary.empty() ? "no answer from IBKR" : d.summary;
    else trades[m] = {steady_clock::now(), got}, tradesNote.erase(m);
  }
  void readPortfolio() {
    ojson out;
    const Done d = step([&]() -> Done {
      auto ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), rec::clientId("UK") + 8, 2);
      ojson rows = ojson::array();
      for (const auto& h : ib->portfolio()) {
        if (h.qty == 0) continue;
        rows.push_back({{"symbol", h.share.symbol}, {"exchange", h.share.primaryExchange.empty() ? h.share.exchange : h.share.primaryExchange},
                        {"currency", h.share.currency}, {"qty", h.qty}, {"price", h.marketPrice}, {"avgCost", h.avgCost}, {"value", h.qty * h.marketPrice},
                        {"unrealized", h.unrealizedPnl}});
      }
      ojson acct = ojson::object();
      for (const auto& [k, v] : ib->accountValues()) acct[k] = v;
      out = {{"positions", rows}, {"account", acct}};
      ib->close();
      return {true, ""};
    });
    std::lock_guard<std::mutex> l(m_);
    if (!d.ok || out.is_null()) portfolioNote = d.summary.empty() ? "no answer from IBKR" : d.summary;
    else portfolio = std::make_pair(steady_clock::now(), out), portfolioNote.clear();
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
      if (d.ok && doneOnOk) markDone(m, stepName);
      if (stepName != "hold-protect") log(m, stepName, d.ok, d.summary);
      err(m + " " + stepName + ": " + (d.ok ? "" : "FAILED ") + d.summary);
      std::lock_guard<std::mutex> l(m_);
      running.erase(k);
    }).detach();
  }

  sch::World world(const std::string& m) {
    sch::World w;
    w.now = floor<seconds>(clockNow());
    const std::string d = today(m);
    for (const char* s : {"leftovers", "place", "close", "flat", "report", "bars", "intraday", "hold-place", "hold-close"})
      if (isDone(m, s)) w.done.insert(s);
    w.automatic = std::find(automatic.begin(), automatic.end(), m) != automatic.end();
    w.psar = std::find(psarMarkets.begin(), psarMarkets.end(), m) != psarMarkets.end() && !automatic.empty();
    w.holdBook = w.automatic && liveIsHold(m);
    w.psarRunning = psarActive(m);
    w.weekends = !env("AUTO_WEEKENDS", "").empty();
    w.barsDaily = env("BARS_DAILY", "1") != "0", w.intradayOn = env("INTRADAY", "1") != "0", w.barsSaturday = env("AUTO_BARS", "06:00");
    std::lock_guard<std::mutex> l(m_);
    w.buysOn = buys;
    w.gatewayUp = gateway.ok.value_or(true);
    w.barsRunning = !barsRunning.empty();
    for (const auto& r : running) {
      if (r.rfind(m + " ", 0) == 0) w.running.insert(r.substr(m.size() + 1));
      const std::string s = r.substr(r.find(' ') + 1);
      if (s == "leftovers" || s == "place" || s == "close" || s == "flat" || s == "report" || s == "hold-place" || s == "hold-close" || s == "hold-record")
        w.stepsPending = true;
    }
    for (const auto& [k, a] : attempts) {
      const auto p1 = k.find(' '), p2 = k.rfind(' ');
      if (k.substr(0, p1) == m && k.substr(p2 + 1) == d) w.attempts[k.substr(p1 + 1, p2 - p1 - 1)] = a;
    }
    return w;
  }

  void tick(const std::string& m) {
    for (const auto& s : sch::due(m, world(m))) {
      if (s == "bars") job(m, s, [this, m] {
        const Done d = fetchBars(m, true);
        if (!d.ok && d.summary.find("162:") != std::string::npos) markDone(m, "bars");  // IBKR refusing the data: not asked again today
        return d;
      }, true);
      else if (s == "intraday") job(m, s, [this, m] { return fetchIntraday(m, 1, {}); }, true);
      else if (s == "leftovers") job(m, s, [this, m] { return sellLeftovers(m); }, true);
      else if (s == "place") job(m, s, [this, m] { return place(m); }, false);
      else if (s == "close") job(m, s, [this, m] { return closeMarket(m); }, true);
      else if (s == "hold-place") job(m, s, [this, m] { return placeHolds(m); }, true);
      else if (s == "hold-close") job(m, s, [this, m] { return holdsAction(m, "close"); }, true);
      else if (s == "hold-record") job(m, s, [this, m] {
        const Done d = holdsAction(m, "record");
        if (d.ok) markDone(m, "hold-close");
        return d;
      }, false);
      else if (s == "hold-protect") job(m, s, [this, m] { return protectHolds(m); }, false);
      else if (s == "flat") job(m, s, [this, m] { return flatCheck(m); }, false);
      else if (s == "report") job(m, s, [this, m] { return report(m); }, true);
      else if (s == "psar") {
        {
          std::lock_guard<std::mutex> l(m_);
          auto& a = attempts[m + " psar " + today(m)];
          a.count++, a.last = floor<seconds>(clockNow());
        }
        startPsar(m);
      }
    }
  }

  // --- the loops
  void scheduler() {
    std::error_code ec;
    fs::create_directories(cache, ec);
    for (;;) {
      std::set<std::string> markets(automatic.begin(), automatic.end());
      if (!automatic.empty()) markets.insert(psarMarkets.begin(), psarMarkets.end());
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
        const int most = barsRunning.empty() && backfilling.empty() ? 3 : 6;  // a bars fetch slows the gateway's answers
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
      readBuys();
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
      const auto it = beats.find(loop);
      const long long a = it == beats.end() ? ago(startedAt) : ago(it->second);
      if (a > limit) out[loop] = a;
    }
    return out;
  }

  void start() {
    restored = mirror.restore();
    err("state: " + restored);
    mirror.start(restored);
    if (!automatic.empty()) {
      seedDone();
      daemon("scheduler", [this] { scheduler(); });
      daemon("watchdog", [this] { watchdog(); });
    }
    daemon("refresher", [this] { refresher(); });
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
    ojson ls = ojson::array();
    for (const auto& a : last) ls.push_back({{"when", a.when}, {"market", a.market}, {"action", a.action}, {"ok", a.ok}, {"summary", a.summary}});
    out["last"] = ls;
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
      for (const auto& m : automatic)
        for (const auto& s : holdSymbols(m)) books.insert(s);
      for (const auto& m : psarMarkets) {
        try {
          const ojson st = ojson::parse(std::ifstream(history / ("holds-" + m + "P.json")));
          for (const auto& [k, v] : st.value("positions", ojson::object()).items()) books.insert(sharesOf(k, m));
        } catch (...) {
        }
      }
      for (const auto& p : x.value("positions", ojson::array()))
        if (!books.count(p.value("symbol", ""))) none += (none.empty() ? "" : ", ") + p.value("symbol", "");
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
    }
    for (const auto& m : automatic) {
      std::string parts;
      for (const char* s : {"leftovers", "place", "hold-place", "close", "hold-close", "flat", "report", "bars", "intraday"})
        parts += (parts.empty() ? "" : ", ") + std::string(s) + " " + (isDone(m, s) ? "done" : "-");
      add(m + " today", ojson(), parts + (psarActive(m) ? "; PSAR session running" : ""));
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
    if (r.method == "GET") {
      if (r.path == "/version") return reply(200, {{"bridge", "c++"}, {"version", version}, {"api", "IBKR's C++ client"}});
      if (r.path == "/diag") return reply(200, {{"checks", diag()}});
      if (r.path == "/history") return reply(200, {{"days", book::history()}});
      if (r.path == "/portfolio") {
        std::optional<std::pair<steady_clock::time_point, ojson>> hit;
        std::string note;
        {
          std::lock_guard<std::mutex> l(m_);
          hit = portfolio, note = portfolioNote;
        }
        if (!hit || ago(hit->first) >= 55) readOnce("portfolio", [this] { readPortfolio(); });
        if (!hit) return reply(202, {{"error", note.empty() ? "being read from IBKR: ask again in a minute" : note}, {"positions", ojson::array()}});
        ojson out = hit->second;
        out["age"] = ago(hit->first), out["note"] = note;
        return reply(200, out);
      }
      if (r.path == "/trades") {
        const std::string m = r.query.count("market") ? listOf(r.query.at("market")).at(0) : "";
        if (!marketOpen().count(m)) return reply(400, {{"error", "market must be UK, EU, US, APAC or INDEX"}});
        std::optional<std::pair<steady_clock::time_point, ojson>> hit;
        std::string note;
        {
          std::lock_guard<std::mutex> l(m_);
          if (trades.count(m)) hit = trades[m];
          note = tradesNote.count(m) ? tradesNote[m] : "";
        }
        if (!hit || ago(hit->first) >= 55) readOnce("trades-" + m, [this, m] { readTrades(m); });
        if (!hit) return reply(202, {{"error", note.empty() ? "being read from IBKR: ask again in a minute" : note}, {"shares", ojson::array()}});
        ojson out = hit->second;
        out["age"] = ago(hit->first), out["note"] = note;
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
                   (o.contains("limit") && o["limit"].is_number() ? g(o["limit"].get<double>()) : "?") + (o.value("entry", "") == "open" ? " (the opening auction only)" : "") + "\n";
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
      // the store has ("daily": true), else two years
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
      return reply(202, {{"ok", true}, {"log", names + ": fetching the pools' daily bars from IBKR, one market after another (" + std::string(daily ? "a month back" : "two years") + ")"}});
    }
    if (r.path == "/intraday") {
      const int nDays = body.contains("days") && body["days"].is_number() ? std::max(1, std::min(800, body["days"].get<int>())) : 60;
      std::vector<std::string> given;
      if (body.contains("tickers") && body["tickers"].is_array())
        for (const auto& t : body["tickers"])
          if (t.is_string() && !t.get<std::string>().empty()) given.push_back(t.get<std::string>());
      std::thread([this, m, nDays, given] {
        const Done d = fetchIntraday(m, nDays, given);
        log(m, "intraday", d.ok, d.summary);
      }).detach();
      return reply(202, {{"ok", true}, {"log", m + ": fetching " + std::to_string(nDays) + " sessions of 5-minute bars from IBKR in the background (" +
                                                   std::to_string(given.size()) + " shares)"}});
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

int main() {
  std::signal(SIGPIPE, SIG_IGN);
  // every market's zone, or no start: the day's steps are times in them (a bridge that cannot read them would trade
  // at the wrong times, or not at all)
  for (const auto& [m, o] : marketOpen()) try {
      sch::zoneOf(m);
    } catch (const std::exception& e) {
      err(std::string("the time zones cannot be read (") + bridge::zoneinfoDir() + "/tzdata.zi): " + e.what());
      return 1;
    }
  static Bridge b;
  b.start();
  const std::string socket = env("BRIDGE_SOCKET", (b.history / "bridge.sock").string());
  try {
    http::Server server(socket, [](const http::Request& r) { return b.handle(r); });
    err("listening on " + server.path() + " (version " + b.version + ")");
    server.run();
  } catch (const std::exception& e) {
    err(e.what());
    return 1;
  }
  return 0;
}
