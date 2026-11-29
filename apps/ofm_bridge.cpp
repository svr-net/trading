// The bridge with no NAS: the day's order steps on IBKR's Web API (OAuth 1.0a keys from the environment: GitHub
// secrets), run by GitHub Actions (.github/workflows/bridge-cloud.yml, started on a schedule or by the desk). All data
// goes to svr-net/eod (EOD_TOKEN), under bridge/cloud/:
//   account.json            the account's values and positions (the desk's tiles and Positions)
//   MARKET/state.json       the day's trades and the model's holdings (the desk's Today)
//   MARKET/DATE-report.json today's fills by share; history.jsonl gets the day's "result" record (the desk's History)
//   holds-MARKET.json       the multi-day book's positions, stops and plans (read before a hold step, written after)
//   runs.json               the last 100 runs: when, which step, its outcome and its lines (the desk's Activity)
// The workflow logs are public: they show the step's outcome only; the lines (shares, prices) go to the store.
//   ofm_bridge check                       the keys, the session and the account answer (no order)
//   ofm_bridge account                     the account's values and positions to the store
//   ofm_bridge state MARKET [TICKERS]      the desk's Today to the store
//   ofm_bridge hold ACTION MARKET          the multi-day book: place, protect, close, liquidate or record
//   ofm_bridge leftovers MARKET [TICKERS] [--check]  the model's shares from earlier days sold at the next price
//   ofm_bridge close MARKET                today's orders cancelled, what they bought sold in the closing auction
//   ofm_bridge report MARKET               today's fills by share to the store and the history
// TICKERS defaults to the model's lately ordered shares (the orders file's, the history's last 10 days), never the
// multi-day book's.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <iostream>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "bridge/holds.hpp"
#include "bridge/steps.hpp"
#include "bridge/store.hpp"
#include "bridge/webapi.hpp"

namespace {

using bridge::ojson;
namespace fs = std::filesystem;
const std::string CLOUD = "bridge/cloud/";

std::string today(const std::string& market) {
  using namespace std::chrono;
  const auto& z = bridge::marketOpen().at(market).zone;
  return std::format("{:%F}", floor<days>(zoned_time(locate_zone(z), system_clock::now()).get_local_time()));
}
std::string nowUtc() { return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())); }

bool storeOn() { return !bridge::store::token().empty(); }
std::optional<std::string> fromStore(const std::string& path) { return storeOn() ? bridge::store::get(path) : std::nullopt; }
void toStore(const std::string& path, const std::string& data, const std::string& message) {
  if (!storeOn()) {
    std::cout << "  (no EOD_TOKEN: " << path << " not written)\n";
    return;
  }
  bridge::store::put(path, data, message);
}

// The multi-day book's held symbols (never sold by the leftovers step).
std::set<std::string> holdSymbols(const std::string& market) {
  std::set<std::string> out;
  try {
    if (const auto b = fromStore(CLOUD + "holds-" + market + ".json")) {
      const ojson j = ojson::parse(*b);
      if (j.contains("positions") && j["positions"].is_object())
        for (const auto& [k, v] : j["positions"].items()) out.insert(k);
    }
  } catch (...) {
  }
  return out;
}

// The model's lately ordered shares: the orders file's and the history's "placed"/"result" records of the last 10 days.
std::string modelTickers(const std::string& market) {
  std::set<std::string> out;
  try {
    if (const auto b = fromStore("orders/" + market + ".json")) {
      const ojson j = ojson::parse(*b);
      if (j.contains("orders"))
        for (const auto& o : j["orders"])
          if (o.contains("ticker")) out.insert(o["ticker"].get<std::string>());
    }
    if (const auto h = fromStore(CLOUD + "history.jsonl")) {
      const std::string since = bridge::minusDays(today(market), 10);
      std::istringstream in(*h);
      for (std::string line; std::getline(in, line);) {
        ojson r;
        try {
          r = ojson::parse(line);
        } catch (...) {
          continue;
        }
        if (r.value("market", "") != market || r.value("date", "") < since) continue;
        for (const char* k : {"orders", "trades"})
          if (r.contains(k) && r[k].is_array())
            for (const auto& o : r[k])
              if (o.contains("ticker")) out.insert(o["ticker"].get<std::string>());
      }
    }
  } catch (...) {
  }
  const auto keep = holdSymbols(market);
  std::string s;
  for (const auto& t : out) {
    const std::string sym = t.substr(t.rfind(':') == std::string::npos ? 0 : t.rfind(':') + 1);
    if (!keep.count(sym)) s += (s.empty() ? "" : ",") + t;
  }
  return s;
}

// A run into bridge/cloud/runs.json (the last 100, newest first).
void logRun(const std::string& step, const std::string& market, bool ok, const std::string& summary, const std::vector<std::string>& lines) {
  if (!storeOn()) return;
  try {
    ojson runs = ojson::array();
    if (const auto b = fromStore(CLOUD + "runs.json")) runs = ojson::parse(*b);
    ojson r{{"at", nowUtc()}, {"step", step}, {"market", market}, {"ok", ok}, {"summary", summary}, {"lines", lines}};
    runs.insert(runs.begin(), r);
    while (runs.size() > 100) runs.erase(runs.end() - 1);
    toStore(CLOUD + "runs.json", runs.dump(1), "bridge run " + step + (market.empty() ? "" : " " + market));
  } catch (const std::exception& e) {
    std::cerr << "  the run log not written: " << e.what() << "\n";
  }
}

// Appends a record to bridge/cloud/history.jsonl (one per market, day and kind: a newer one replaces it).
void addHistory(const ojson& rec) {
  std::string out;
  if (const auto h = fromStore(CLOUD + "history.jsonl")) {
    std::istringstream in(*h);
    for (std::string line; std::getline(in, line);) {
      if (line.empty()) continue;
      try {
        const ojson r = ojson::parse(line);
        if (r.value("market", "") == rec.value("market", "") && r.value("date", "") == rec.value("date", "") && r.value("kind", "") == rec.value("kind", "")) continue;
      } catch (...) {
      }
      out += line + "\n";
    }
  }
  out += rec.dump() + "\n";
  toStore(CLOUD + "history.jsonl", out, "bridge history " + rec["market"].get<std::string>() + " " + rec["date"].get<std::string>());
}

int usage() {
  std::cerr << "usage: ofm_bridge check | account | state MARKET [TICKERS] | hold place|protect|close|liquidate|record MARKET |"
               " leftovers MARKET [TICKERS] [--check] | close MARKET | report MARKET\n";
  return 2;
}

// The public line: the outcome before its details (shares and prices stay in the store).
std::string outline(const std::string& s) { return s.substr(0, s.find(": ")); }

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string cmd = argv[1];
  std::vector<std::string> a(argv + 2, argv + argc);
  std::string market;
  try {
    const auto keys = bridge::webapi::keysFromEnv();
    auto ib = bridge::WebApi::connect(keys);
    std::cout << "IBKR Web API: session open\n";
    if (cmd == "check") {
      const auto pos = ib->positions();
      const auto open = ib->openOrders();
      const auto fills = ib->fills();
      std::cout << "check: " << pos.size() << " positions, " << open.size() << " open orders, " << fills.size() << " fills today; OK\n";
      logRun("check", "", true, "the session and the account answer", {});
      return 0;
    }
    if (cmd == "account") {
      ojson positions = ojson::array();
      for (const auto& h : ib->portfolio())
        positions.push_back({{"symbol", h.share.symbol}, {"exchange", h.share.primaryExchange}, {"currency", h.share.currency}, {"qty", h.qty}, {"avgCost", h.avgCost},
                             {"price", h.marketPrice}, {"value", h.qty * h.marketPrice}, {"unrealized", h.unrealizedPnl}});
      ojson acct = ojson::object();
      for (const auto& [k, v] : ib->accountValues()) acct[k] = v;
      toStore(CLOUD + "account.json", ojson{{"at", nowUtc()}, {"account", acct}, {"positions", positions}}.dump(1), "bridge account");
      std::cout << "account: " << positions.size() << " positions written\n";
      return 0;
    }
    const bool isHold = cmd == "hold";
    std::string action;
    if (isHold) {
      if (a.size() < 2) return usage();
      action = a[0];
      a.erase(a.begin());
      if (action != "place" && action != "protect" && action != "close" && action != "liquidate" && action != "record") return usage();
    }
    if (a.empty() || !bridge::marketOpen().count(a[0])) return usage();
    market = a[0];
    const std::string day = today(market);
    const std::string tickers = a.size() > 1 && a[1] != "--check" && !a[1].empty() ? a[1] : modelTickers(market);

    if (isHold) {
      const fs::path state = fs::temp_directory_path() / ("holds-" + market + ".json");
      fs::remove(state);
      if (const auto b = fromStore(CLOUD + "holds-" + market + ".json")) {
        std::ofstream(state) << *b;
      }
      ojson book = ojson::object();
      if (action == "place") {
        const auto b = fromStore("orders/" + market + ".json");
        if (!b) throw std::runtime_error("no orders/" + market + ".json in the store");
        book = ojson::parse(*b);
        const std::string asOf = book.value("asOf", "");
        if (asOf.empty() || asOf < bridge::minusDays(day, 4)) throw std::runtime_error("orders from " + (asOf.empty() ? "?" : asOf) + " are too old: not placed");
        if (book.value("book", "") != "hold") throw std::runtime_error("not a multi-day book (\"book\": \"hold\"): only multi-day books are placed");
      }
      bridge::Holds h(*ib, market, action, state, std::stod(bridge::env("HOLD_CAPITAL", "1000")), day);
      std::string last;
      bool ok = true;
      try {
        last = h.run(book);
      } catch (const std::exception& e) {
        last = std::string("failed: ") + e.what(), ok = false;
      }
      if (fs::exists(state)) toStore(CLOUD + "holds-" + market + ".json", bridge::csv::slurp(state.string()), "bridge " + market + " multi-day book " + action);
      std::cout << outline(last) << "\n";
      logRun("hold " + action, market, ok, last, h.lines());
      return ok ? 0 : 1;
    }
    if (cmd == "leftovers") {
      const bool only = std::find(a.begin(), a.end(), "--check") != a.end();
      const auto r = bridge::steps::leftovers(*ib, market, tickers, only, day);
      std::cout << outline(r.last) << "\n";
      logRun(only ? "leftovers check" : "leftovers", market, r.code == 0, r.last, r.lines);
      return r.code;
    }
    if (cmd == "close") {
      const auto r = bridge::steps::close(*ib, market, day);
      std::cout << outline(r.last) << "\n";
      logRun("close", market, r.code == 0, r.last, r.lines);
      return r.code;
    }
    if (cmd == "report") {
      const auto r = bridge::steps::report(*ib, market, day);
      const std::size_t n = r.contains("trades") ? r["trades"].size() : 0;
      toStore(CLOUD + market + "/" + day + "-report.json", r.dump(1), "bridge " + market + " report " + day);
      addHistory({{"kind", "result"}, {"date", day}, {"market", market}, {"trades", r.value("trades", ojson::array())}});
      std::cout << market << " report: " << n << " shares traded today\n";
      logRun("report", market, true, market + " report: " + std::to_string(n) + " shares traded today", {});
      return 0;
    }
    if (cmd == "state") {
      const auto s = bridge::steps::state(*ib, market, tickers, std::stod(bridge::env("CAPITAL", "5000")), day);
      toStore(CLOUD + market + "/state.json", s.dump(1), "bridge " + market + " state " + day);
      std::cout << market << " state: " << (s.contains("shares") ? s["shares"].size() : 0) << " shares\n";
      return 0;
    }
    return usage();
  } catch (const std::exception& e) {
    std::cerr << "ofm_bridge " << cmd << ": " << outline(e.what()) << "\n";
    logRun(cmd, market, false, e.what(), {});
    return 1;
  }
}
