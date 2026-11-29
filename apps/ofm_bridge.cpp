// The bridge with no NAS: the day's order steps on IBKR's Web API (OAuth 1.0a keys from the environment: GitHub
// secrets), run by GitHub Actions (.github/workflows/bridge-cloud.yml). Everything it records goes to svr-net/eod
// (EOD_TOKEN). The workflow logs are public: only counts and outcomes are printed, never the account, its positions or
// prices.
//   ofm_bridge check                         the keys, the session and the account answer (no order)
//   ofm_bridge leftovers MARKET TICKERS      the model's shares from earlier days sold at the next price (--check: listed)
//   ofm_bridge close MARKET                  today's orders cancelled, what they bought sold in the closing auction
//   ofm_bridge report MARKET                 today's fills by share, to the store (bridge/cloud/MARKET/DATE-report.json)
//   ofm_bridge state MARKET TICKERS          the desk's Today, to the store (bridge/cloud/MARKET/state.json)
#include <chrono>
#include <cstdio>
#include <format>
#include <iostream>
#include <string>
#include <vector>

#include "bridge/steps.hpp"
#include "bridge/store.hpp"
#include "bridge/webapi.hpp"

namespace {

std::string today(const std::string& market) {
  using namespace std::chrono;
  const auto& z = bridge::marketOpen().at(market).zone;
  return std::format("{:%F}", floor<days>(zoned_time(locate_zone(z), system_clock::now()).get_local_time()));
}

int usage() {
  std::cerr << "usage: ofm_bridge check | leftovers MARKET TICKERS [--check] | close MARKET | report MARKET | state MARKET TICKERS\n";
  return 2;
}

void save(const std::string& path, const std::string& data, const std::string& message) {
  if (bridge::store::token().empty()) {
    std::cout << "  (no EOD_TOKEN: " << path << " not written)\n";
    return;
  }
  bridge::store::put(path, data, message);
  std::cout << "  written to svr-net/eod " << path << "\n";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string cmd = argv[1];
  const std::vector<std::string> a(argv + 2, argv + argc);
  try {
    const auto keys = bridge::webapi::keysFromEnv();
    auto ib = bridge::WebApi::connect(keys);
    std::cout << "IBKR Web API: session open (account " << (ib->account().size() > 4 ? ib->account().substr(0, 2) + "…" : "?") << ")\n";
    if (cmd == "check") {
      const auto pos = ib->positions();
      const auto open = ib->openOrders();
      const auto fills = ib->fills();
      std::cout << "check: " << pos.size() << " positions, " << open.size() << " open orders, " << fills.size() << " fills today; OK\n";
      return 0;
    }
    if (a.empty() || !bridge::marketOpen().count(a[0])) return usage();
    const std::string market = a[0], day = today(market);
    if (cmd == "leftovers") {
      if (a.size() < 2) return usage();
      const bool only = a.size() > 2 && a[2] == "--check";
      const auto r = bridge::steps::leftovers(*ib, market, a[1], only, day);
      std::cout << r.last << "\n";
      return r.code;
    }
    if (cmd == "close") {
      const auto r = bridge::steps::close(*ib, market, day);
      std::cout << r.last << "\n";
      return r.code;
    }
    if (cmd == "report") {
      const auto r = bridge::steps::report(*ib, market, day);
      std::cout << market << " report: " << (r.contains("trades") ? r["trades"].size() : 0) << " shares traded today\n";
      save("bridge/cloud/" + market + "/" + day + "-report.json", r.dump(1), "bridge " + market + " report " + day);
      return 0;
    }
    if (cmd == "state") {
      if (a.size() < 2) return usage();
      const auto s = bridge::steps::state(*ib, market, a[1], std::stod(bridge::env("CAPITAL", "5000")), day);
      std::cout << market << " state: " << (s.contains("shares") ? s["shares"].size() : 0) << " shares\n";
      save("bridge/cloud/" + market + "/state.json", s.dump(1), "bridge " + market + " state " + day);
      return 0;
    }
    return usage();
  } catch (const std::exception& e) {
    std::cerr << "ofm_bridge " << cmd << ": " << e.what() << "\n";
    return 1;
  }
}
