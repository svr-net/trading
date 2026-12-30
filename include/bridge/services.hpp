// The bridge's two small services: IBKR's answer to an order without
// trading (one share far below the market, cancelled at once), and IBC's command server (IB Gateway restarted or its
// sessions reconnected by IBC itself).
#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <regex>
#include <string>

#include "bridge/dip.hpp"
#include "bridge/holds.hpp"
#include "bridge/ib.hpp"
#include "bridge/recordings.hpp"

namespace bridge {

// The test order: the market's probe share (VOD, AAPL, BHP, AIR; INDEX: its index CFD) bought 1 at half its last close (on its price
// ticks), a day limit; live or filled: accepted (then cancelled); refused: IBKR's reason (2139: paper trading not
// acknowledged). Numbers in IBKR's messages masked (#).
inline ojson testOrder(const std::string& market) {
  ojson out{{"market", market}, {"at", std::format("{:%Y-%m-%d %H:%M} UTC", std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now()))}};
  std::unique_ptr<Ib> ib;
  try {
    ib = Ib::connect(env("IB_HOST", "127.0.0.1"), std::stoi(env("IB_PORT", "4002")), rec::clientId(market) + 5, 1);
  } catch (const std::exception& e) {
    out["api"] = false, out["error"] = e.what();
    return out;
  }
  out["api"] = true;
  const Share ask = market == dip::kMarket ? dip::index() : shareOf(rec::probes().at(market), market);  // INDEX trades the index CFD
  const std::string probe = ask.symbol;
  out["probe"] = probe;
  const Share q = ib->qualify(ask);
  const auto masked = [&] {
    ojson m = ojson::array();
    static const std::regex num("\\d+\\.\\d+");
    for (const auto& n : ib->notes()) m.push_back(std::regex_replace(n, num, "#").substr(0, 160));
    return m;
  };
  if (!q.valid()) {
    out["error"] = probe + ": not found at IBKR", out["messages"] = masked();
    return out;
  }
  double close = ib->referenceClose(q);
  if (!(close > 0)) {
    out["error"] = "no IBKR price for the probe share", out["messages"] = masked();
    return out;
  }
  const Ticks tk = ib->ticks(q);
  const double target = 0.5 * close, tick = tk.at(target);
  const double limit = roundTo(target, tick, "down");
  out["tick"] = tick;
  const int id = ib->place(q, NewOrder::of("BUY", "LMT", 1, limit, 0, "ofm-TEST", "DAY"));
  const Fate f = ib->fate(id, 15);
  ojson cancelled;
  if (f.fate == "live") {
    ib->cancel(id);
    cancelled = ib->fate(id, 10).fate == "dead";
  }
  ojson msgs = masked();
  for (const auto& m : f.messages) msgs.push_back(m);
  bool refused = false;
  for (const auto& m : msgs) {
    const std::string s = m.get<std::string>();
    refused = refused || s.find("2139") != std::string::npos || s.find("paper-trading has not been acknowledged") != std::string::npos ||
              s.find("paper trading has not been acknowledged") != std::string::npos;
  }
  out["fate"] = f.fate, out["accepted"] = f.fate == "live" || f.fate == "filled", out["refused2139"] = refused, out["cancelled"] = cancelled, out["messages"] = msgs;
  ib->close();
  return out;
}

// IBC's command server (127.0.0.1:IBC_COMMAND_PORT, 7462): one command a connection (RESTART, RECONNECTACCOUNT,
// RECONNECTDATA), IBC's answer back ("OK ..." or "ERROR ...").
inline std::string ibc(const std::string& command) {
  const int port = std::stoi(env("IBC_COMMAND_PORT", "7462"));
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET, a.sin_port = htons(uint16_t(port));
  ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  timeval tv{30, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    ::close(fd);
    return "ERROR IBC's command server does not answer on 127.0.0.1:" + std::to_string(port);
  }
  const std::string line = command + "\n";
  ::send(fd, line.data(), line.size(), MSG_NOSIGNAL);
  std::string answer, buf;
  char c[512];
  for (ssize_t n; (n = ::recv(fd, c, sizeof c, 0)) > 0;) {
    buf.append(c, std::size_t(n));
    std::size_t nl;
    bool end = false;
    while ((nl = buf.find('\n')) != std::string::npos) {
      std::string l = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      while (!l.empty() && std::isspace((unsigned char)l.back())) l.pop_back();
      while (!l.empty() && std::isspace((unsigned char)l.front())) l.erase(l.begin());
      if (l.empty()) continue;
      answer += (answer.empty() ? "" : " ") + l;
      if (l.rfind("OK", 0) == 0 || l.rfind("ERROR", 0) == 0) end = true;
    }
    if (end) break;
  }
  ::close(fd);
  return answer.empty() ? "ERROR no answer" : answer;
}

}  // namespace bridge
