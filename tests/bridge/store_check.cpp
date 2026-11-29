// IBKR's daily bars in the store by month (bridge::store::byMonth, join), as the Java bridge's StoreCheck: split and put
// back together, the same file byte for byte; the CSV read back; the upload's base64.
#include <cstdio>
#include <filesystem>
#include <iostream>

#include "bridge/store.hpp"

static void check(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAILED: " << why << "\n";
    std::exit(1);
  }
}

int main() {
  using namespace bridge;
  std::vector<Row> rows{{"date", "ticker", "open", "high", "low", "close", "volume"}};
  for (const char* d : {"2026-09-29", "2026-09-30", "2026-10-01", "2026-10-30", "2026-11-02", "2026-11-27"})
    for (const char* t : {"AAA", "B,B", "CCC"}) rows.push_back({d, t, "1.5", "2.0", "1.0", "1.75", "1000.0"});
  const auto f = (std::filesystem::temp_directory_path() / "bridge-store-check.csv").string();
  csv::write(f, rows);
  const std::string whole = csv::slurp(f);
  const auto m = store::byMonth(rows);
  check(m.size() == 3 && m.count("2026-09") && m.count("2026-10") && m.count("2026-11"), "months");
  for (const auto& [k, b] : m) check(b.rfind("date,ticker,", 0) == 0, "each month starts with the header");
  std::vector<std::optional<std::string>> months;
  for (const auto& [k, b] : m) months.push_back(b);
  const auto back = store::join(months);
  check(back && *back == whole, "joined:\n" + back.value_or("") + "\nwhole:\n" + whole);
  check(csv::read(f).size() == rows.size() && csv::read(f)[1][1] == "AAA" && csv::read(f)[2][1] == "B,B", "rows read back");
  check(store::byMonth({rows[0]}).empty() && !store::join({}), "empty input");
  check(store::base64("") == "" && store::base64("f") == "Zg==" && store::base64("fo") == "Zm8=" && store::base64("foobar") == "Zm9vYmFy", "base64");
  check(csv::parse("a,\"b \"\"q\"\"\"\r\nc,d\n\nlast") == std::vector<Row>{{"a", "b \"q\""}, {"c", "d"}, {"last"}}, "CSV quotes, line ends");
  std::remove(f.c_str());
  std::cout << "store by month: the bars split by month and put back together are the same file byte for byte (a quoted ticker too); OK\n";
}
