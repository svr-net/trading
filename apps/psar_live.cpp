// psar_live: the live PSAR book on IBKR, one market's session (the Java bridge starts it before the open; it ends at
// --until). The session (include/intraday/session.hpp) runs the book (include/intraday/live.hpp, on the engine's own
// fused kernels) against IBKR through IBKR's C++ client (bridge/ib.hpp):
//   one connection all session (connected again if it drops, its streams asked again);
//   the plan's shares qualified at once (every request in flight together), once;
//   the 5-minute bars streamed (IBKR keeping them up to date: no request each check);
//   a buy as a bracket (a market buy with its GTC stop as its child: the stop works the moment it fills), the stops
//   moved in place (their ids kept);
//   the orders' statuses as IBKR sends them.
// Its state (--state, holds-<M>P.json) is written at each change; the Java bridge mirrors it to the store (the desk).
//
//   psar_live --market UK --plan psar-UK.json --state holds-UKP.json --day 2026-12-03 --open EPOCH --until EPOCH
//             [--client 300] [--streams 45] [--backend threads]
#include <chrono>
#include <cmath>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "bridge/psar_venue.hpp"
#include "intraday/session.hpp"
#include "strategy/backend.hpp"

namespace {

bool stopNow = false;

}  // namespace

int main(int argc, char** argv) {
  std::string market, planPath, statePath, day, backendName = "threads";
  psar::SessionOptions opt;
  int client = 300;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto next = [&]() -> std::string { if (i + 1 >= argc) { std::cerr << "missing value for " << a << "\n"; std::exit(2); } return argv[++i]; };
    if (a == "--market") market = next();
    else if (a == "--plan") planPath = next();
    else if (a == "--state") statePath = next();
    else if (a == "--day") day = next();
    else if (a == "--open") opt.open = std::stoll(next());
    else if (a == "--until") opt.until = std::stoll(next());
    else if (a == "--client") client = std::stoi(next());
    else if (a == "--streams") opt.most = std::size_t(std::stoul(next()));
    else if (a == "--backend") backendName = next();
    else { std::cerr << "unknown argument " << a << "\n"; return 2; }
  }
  if (market.empty() || planPath.empty() || statePath.empty() || day.empty() || !opt.until) {
    std::cerr << "usage: psar_live --market M --plan F --state F --day D --open EPOCH --until EPOCH (see the source's head)\n";
    return 2;
  }
  opt.statePath = statePath;
  std::signal(SIGTERM, [](int) { stopNow = true; });
  std::signal(SIGINT, [](int) { stopNow = true; });
  const auto bf = strat::backends().find(backendName);
  if (bf == strat::backends().end()) { std::cerr << "no back end " << backendName << "\n"; return 2; }
  const auto backend = bf->second();
  bridge::IbVenue venue(market, day, client);
  psar::json pj;
  {
    std::ifstream f(planPath);
    if (!f) { venue.say("no plan " + planPath); return 1; }
    f >> pj;
  }
  psar::Book book(psar::planOf(pj), day);
  if (std::filesystem::exists(statePath)) {
    std::ifstream f(statePath);
    psar::json st;
    f >> st;
    book.restore(st);
  }
  const int code = psar::runSession(venue, book, opt, *backend, &stopNow);
  venue.close();
  return code;
}
