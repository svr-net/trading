// The C++ bridge's IBKR connection without IB Gateway: execution times as hh:mm UTC, and a gateway that is not there
// refused at once (no hang); with a stand-in gateway (the API's handshake and an order id, no bars), bars it does not
// answer waited for once in 5 minutes, and a connection closed joins each of its threads once (8 Dec 2026: IBKR's reader thread joined three times on each close, the bridge's crashes;
// pthread_join counted through the linker's --wrap).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bridge/ib.hpp"

static std::mutex joinsM;
static std::map<pthread_t, int> joins;
static int joinedAgain = 0;
extern "C" int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
extern "C" int __real_pthread_join(pthread_t, void**);
extern "C" int __wrap_pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*f)(void*), void* p) {
  const int r = __real_pthread_create(t, a, f, p);
  std::lock_guard<std::mutex> l(joinsM);
  joins[*t] = 0;
  return r;
}
extern "C" int __wrap_pthread_join(pthread_t t, void** r) {
  {
    std::lock_guard<std::mutex> l(joinsM);
    if (++joins[t] > 1) return ++joinedAgain, 0;  // joined before: not again (undefined)
  }
  return __real_pthread_join(t, r);
}

// A stand-in gateway on `port`: per connection, the server's version and time, then an order id and the account. What it
// is sent after that is kept in `heard`.
static void standIn(int port, int connections, std::string account = "DU0", std::string* heard = nullptr) {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  const int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(uint16_t(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(s, (sockaddr*)&a, sizeof a) != 0 || listen(s, 8) != 0) return;
  const auto msg = [](std::initializer_list<const char*> f) {
    std::string b;
    for (const char* x : f) b += std::string(x) + '\0';
    const uint32_t n = htonl(uint32_t(b.size()));
    return std::string((const char*)&n, 4) + b;
  };
  for (int k = 0; k < connections; ++k) {
    const int c = accept(s, nullptr, nullptr);
    if (c < 0) break;
    char buf[4096];
    (void)!read(c, buf, sizeof buf);  // API\0 and the client's versions
    const std::string hello = msg({"176", "20261208 15:00:00 GMT"});
    (void)!write(c, hello.data(), hello.size());
    (void)!read(c, buf, sizeof buf);  // startApi
    const std::string ready = msg({"9", "1", "1"}) + msg({"15", "1", account.c_str()});
    (void)!write(c, ready.data(), ready.size());
    for (ssize_t n; (n = read(c, buf, sizeof buf)) > 0;)
      if (heard) heard->append(buf, std::size_t(n));
    ::close(c);
  }
  ::close(s);
}

static int failed = 0;
static void check(bool ok, const std::string& why) {
  if (!ok) std::cerr << "FAILED: " << why << "\n", failed = 1;
}

int main() {
  using bridge::Ib;
  check(Ib::hhmmUtc("20261123 16:35:02 Europe/London") == "16:35", Ib::hhmmUtc("20261123 16:35:02 Europe/London"));
  check(Ib::hhmmUtc("20260715 09:05:00 Europe/Berlin") == "07:05", Ib::hhmmUtc("20260715 09:05:00 Europe/Berlin"));
  check(Ib::hhmmUtc("20261124 10:00:00 US/Eastern") == "15:00", Ib::hhmmUtc("20261124 10:00:00 US/Eastern"));
  check(Ib::hhmmUtc("20261123-14:30:00") == "14:30", Ib::hhmmUtc("20261123-14:30:00"));
  check(Ib::hhmmUtc("") == "", "empty");
  std::cout << "hhmmUtc: IBKR's execution times as hh:mm UTC; OK\n";
  {  // the delayed bars of a market's first minutes: the session before's, never today's
    const auto bar = [](const char* t, double c) { return bridge::Bar{t, c, c, c, c, 1}; };
    std::vector<bridge::Bar> all{bar("20261224 12:55:00 US/Eastern", 1), bar("20261228 15:50:00 US/Eastern", 2), bar("20261228 15:55:00 US/Eastern", 3)};
    const auto stale = Ib::dayBars(all, "2026-12-29");
    check(stale.bars.empty() && stale.prevClose == 3, "yesterday's bars taken as today's");
    all.push_back(bar("20261229 09:30:00 US/Eastern", 4)), all.push_back(bar("20261229 09:35:00 US/Eastern", 5));
    const auto now = Ib::dayBars(all, "2026-12-29");
    check(now.bars.size() == 1 && now.bars[0][3] == 4 && now.prevClose == 3 && Ib::dayBars({}, "2026-12-29").bars.empty(), "today's finished bars, the close before them");
    std::cout << "dayBars: today's finished bars alone, none while IBKR's newest are yesterday's; OK\n";
  }
  const auto t0 = std::chrono::steady_clock::now();
  bool refused = false;
  try {
    Ib::connect("127.0.0.1", 1, 99, 1);
  } catch (const std::exception& e) {
    refused = true;
  }
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  check(refused && s < 10, "no gateway: refused in " + std::to_string(s) + " s");
  std::cout << "connect: no gateway refused at once; OK\n";
  std::thread gw([] { standIn(4779, 4); });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  int opened = 0;
  for (int k = 0; k < 3; ++k) try {
      auto ib = Ib::connect("127.0.0.1", 4779, 5, 1);
      ++opened;
      ib->sleep(0.05);
      ib->close();
    } catch (const std::exception& e) {
      check(false, std::string("the stand-in gateway: ") + e.what());
    }
  {  // a gateway that does not answer bars requests: one request waits its time, the rest of those 5 minutes not asked
    auto ib = Ib::connect("127.0.0.1", 4779, 6, 1);
    // all within one 5 minutes (the bars kept per 5 minutes): started with time enough left in them
    const long long into = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() % 300;
    if (into > 240) std::this_thread::sleep_for(std::chrono::seconds(301 - into));
    const auto a0 = std::chrono::steady_clock::now();
    const auto b1 = ib->todayBars(bridge::Share{101, "AAA", "SMART", "LSE", "GBP"}, 5, "2026-12-29");
    const double first = std::chrono::duration<double>(std::chrono::steady_clock::now() - a0).count();
    const auto a1 = std::chrono::steady_clock::now();
    const auto b2 = ib->todayBars(bridge::Share{102, "BBB", "SMART", "LSE", "GBP"}, 5, "2026-12-29");
    const auto b3 = ib->todayBars(bridge::Share{103, "CCC", "SMART", "LSE", "GBP"}, 5, "2026-12-29");
    const double rest = std::chrono::duration<double>(std::chrono::steady_clock::now() - a1).count();
    check(b1.empty() && b2.empty() && b3.empty() && first >= 29 && rest < 2,
          "unanswered bars: the first waited " + std::to_string(first) + " s, the next two " + std::to_string(rest) + " s");
    std::cout << "todayBars: bars unanswered by IBKR: one request's wait (" << int(first) << " s), the others not asked in those 5 minutes (" << rest << " s); "
              << (first >= 29 && rest < 2 ? "OK" : "FAILED") << "\n";
    ib->close();
  }
  {  // an account that is not a paper one: no order leaves, nor its stop, whoever asks (Ib::place, bridge/risk.hpp)
    const auto dir = std::filesystem::temp_directory_path() / ("ofm-ib-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    setenv("HISTORY_DIR", dir.c_str(), 1);
    std::string heard;
    std::thread real([&heard] { standIn(4780, 1, "U0", &heard); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    auto ib = Ib::connect("127.0.0.1", 4780, 7, 1);
    const bridge::Share share{101, "AAA", "SMART", "LSE", "GBP"};
    bridge::NewOrder buy = bridge::NewOrder::of("BUY", "LMT", 1, 1, 0, "ofm-UK-check", "DAY"), stop = bridge::NewOrder::of("SELL", "STP", 1, 0, 1, "ofm-UK-check", "DAY");
    const int id = ib->place(share, buy);
    stop.parentId = id;
    const auto f = ib->fate(id, 1), g = ib->fate(ib->place(share, stop), 1);
    ib->sleep(0.2);
    ib->close();
    real.join();
    const bool ok = f.fate == "dead" && f.messages == std::vector<std::string>{"risk limits: not a paper account: no order sent"} && g.fate == "dead" && heard.find("ofm-UK-check") == std::string::npos;
    check(ok, "an order on an account that is not a paper one: " + f.fate + (f.messages.empty() ? "" : " " + f.messages[0]) + ", its stop " + g.fate);
    std::cout << "place: refused by the risk limits, nothing sent to IBKR, its stop neither; " << (ok ? "OK" : "FAILED") << "\n";
    std::filesystem::remove_all(dir);
  }
  gw.join();
  check(opened == 3 && joinedAgain == 0, std::to_string(joinedAgain) + " threads joined again in " + std::to_string(opened) + " connections closed");
  std::cout << "close: each connection's threads joined once (" << opened << " connections); " << (opened == 3 && joinedAgain == 0 ? "OK" : "FAILED") << "\n";
  return failed;
}
