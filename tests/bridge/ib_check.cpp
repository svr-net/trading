// The C++ bridge's IBKR connection without IB Gateway: execution times as hh:mm UTC, and a gateway that is not there
// refused at once (no hang).
#include <chrono>
#include <iostream>

#include "bridge/ib.hpp"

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
  return failed;
}
