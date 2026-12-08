// A job in a process of its own (bridge::isolated): its answer back; its own failure as an exception; a crash or a
// hang an exception in the caller, which carries on (8 Dec 2026: the trading bridge's crash took every market's
// 5-minute checks with it).
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include "bridge/isolate.hpp"

static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}
static std::string failure(const std::function<nlohmann::ordered_json()>& f, double seconds = 10) {
  try {
    bridge::isolated("job", seconds, f);
  } catch (const std::exception& e) {
    return e.what();
  }
  return "";
}

int main() {
  bridge::crashReport();
  const auto v = bridge::isolated("job", 10, [] { return nlohmann::ordered_json{{"lines", {"a", "b"}}, {"n", 3}}; });
  expect(v["n"] == 3 && v["lines"].size() == 2, "the job's answer comes back");
  std::string big(1 << 20, 'x');
  expect(bridge::isolated("job", 10, [&] { return nlohmann::ordered_json(big); }) == big, "a large answer comes back whole");
  expect(failure([]() -> nlohmann::ordered_json { throw std::runtime_error("no answer from IBKR"); }) == "no answer from IBKR",
         "the job's own failure is the caller's exception, its message kept");
  const std::string crash = failure([]() -> nlohmann::ordered_json {
    std::raise(SIGSEGV);
    return {};
  });
  expect(crash.find("job: crashed") == 0 && crash.find("carries on") != std::string::npos, "a crash is the caller's exception (" + crash + ")");
  const auto t0 = std::chrono::steady_clock::now();
  const std::string hang = failure(
      []() -> nlohmann::ordered_json {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        return {};
      },
      1);
  const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  expect(hang.find("no answer within 1 seconds") != std::string::npos && took < 5, "a hung job is stopped at its deadline");
  int x = 1;
  bridge::isolated("job", 10, [&] {
    x = 2;  // the child's copy
    return nlohmann::ordered_json();
  });
  expect(x == 1, "the job's memory is its own");
  expect(bridge::isolated("job", 10, [] { return nlohmann::ordered_json("again"); }) == "again", "the caller carries on after a crash");
  std::cout << (bad ? "isolate_check: FAILED\n" : "isolate_check: all OK\n");
  return bad ? 1 : 0;
}
