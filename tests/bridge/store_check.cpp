// IBKR's daily bars in the store by month (bridge::store::byMonth, join): split and put
// back together, the same file byte for byte; the CSV read back.
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <thread>

#include "bridge/isolate.hpp"
#include "bridge/rescan.hpp"
#include "bridge/store.hpp"
#include "eod/stand_in.hpp"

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
  check(csv::parse("a,\"b \"\"q\"\"\"\r\nc,d\n\nlast") == std::vector<Row>{{"a", "b \"q\""}, {"c", "d"}, {"last"}}, "CSV quotes, line ends");
  std::remove(f.c_str());
  std::cout << "store by month: the bars split by month and put back together are the same file byte for byte (a quoted ticker too); OK\n";

  // the store itself, through libgit2, on a stand-in remote (EOD_URL, EOD_CLONE as the gateway workflow sets them)
  namespace si = eod::stand_in;
  git_libgit2_init();
  const auto w = std::filesystem::temp_directory_path() / "bridge-store-git-check";
  std::filesystem::remove_all(w);
  si::seed(w.string());
  const std::string origin = (w / "origin.git").string();
  setenv("EOD_URL", ("file://" + origin).c_str(), 1);
  setenv("EOD_CLONE", (w / "kept" / "eod.git").string().c_str(), 1);
  check(store::get("orders/UK.json").value_or("") == "{\"a\":1}\n" && !store::get("nope.json") && std::filesystem::exists(w / "kept" / "eod.git"),
        "read through the clone (made in its folder)");
  check(store::list("intraday/LSE/AAA") == std::vector<std::string>{"2026-11.json"} && store::list("nope").empty(), "listed");
  store::putAll({{"intraday/LSE/BBB/2026-01.json", "b1"}, {"intraday/LSE/BBB/2026-02.json", "b2"}, {"orders/UK.json", std::nullopt}}, "two months, one removed");
  auto [files, commits] = si::tip(origin);
  check(commits == 2 && files["intraday/LSE/BBB/2026-02.json"] == "b2" && !files.count("orders/UK.json"), "two months and a removal in one commit");
  si::commit(origin, {{"other.json", "x"}}, "another job");
  std::vector<Row> daily{{"date", "ticker", "close"}, {"2026-11-30", "AAA", "1"}, {"2026-12-01", "AAA", "2"}};
  check(store::putDailyByMonth("UK", daily) == 2, "daily bars: two months written");
  auto [f2, n2] = si::tip(origin);
  check(n2 == 4 && f2.count("other.json") && f2.count("ibkr/UK/daily/2026-12.csv") && store::getDaily("UK") == store::join({store::byMonth(daily).begin()->second, store::byMonth(daily).rbegin()->second}),
        "another job's push first: written on top of it, both kept; the months read back whole");
  const std::string was = store::version("ibkr/UK"), other = store::version("intraday");
  daily.push_back({"2026-12-02", "AAA", "3"});
  check(store::putDailyByMonth("UK", daily) == 1 && si::tip(origin).second == 5, "a new day: only its month written again, one commit");
  check(!was.empty() && store::version("ibkr/UK") != was && store::version("intraday") == other && store::version("nope").empty(), "a folder's version changes with its files only");
  // the day's scan for the 5-minute checks: a newer one in the store replaces the one kept, whoever left it (29 Dec: the
  // copy an earlier bridge had marked with its day stayed until the evening)
  const auto scan = [&](const char* capital) { store::put("learn-cache/UK/rescan/args.json", std::string(R"(["--csv","csv","--capital",")") + capital + "\"]", "a scan"); };
  const auto kept = [&] { return csv::slurp((rescan::prepared("UK", "2026-12-03") / "args.json").string()); };
  setenv("RESCAN_DIR", (w / "rescan").c_str(), 1), setenv("EOD_FRESH", "0", 1);
  const auto left = w / "rescan" / "UK" / "2026-12-03";
  std::filesystem::create_directories(left);
  std::ofstream(left / "args.json") << "old", std::ofstream(left / "ready") << "2026-12-03";
  scan("1");
  const std::string first = kept();
  std::ofstream(left / "now.json") << "a check's";
  const bool same = kept() == first && std::filesystem::exists(left / "now.json");
  scan("2");
  check(first.find("\"1\"") != std::string::npos && same && kept().find("\"2\"") != std::string::npos, "the newest scan taken, an unchanged one kept: " + first + kept());
  std::ofstream(left / "ready") << rescan::kReplay;
  scan("3");
  check(kept().find("\"2\"") != std::string::npos, "a replay's own folder left as it is");
  // a check in its own process reads the store while the other markets' do in the bridge's: never left waiting on a lock
  // of theirs (29 Dec: the UK's stopped after 10 minutes, every market's store writes waiting on it)
  std::atomic<bool> over{false};
  std::vector<std::thread> others;
  for (int k = 0; k < 3; ++k)
    others.emplace_back([&] {
      while (!over) store::get("other.json");
    });
  std::string hung;
  try {
    for (int k = 0; k < 100; ++k)
      check(isolated("a check", 5, [] { return nlohmann::ordered_json(store::get("other.json").value_or("")); }) == "x", "the store read in a check's own process");
  } catch (const std::exception& e) {
    hung = e.what();
  }
  over = true;
  for (auto& t : others) t.join();
  check(hung.empty(), hung);
  std::filesystem::remove_all(w);
  std::cout << "store through libgit2: read, listed; two months and a removal in one commit; another push first kept; daily bars by month (only the months changed); the newest scan for the checks; read in a check's own process beside the other markets'; OK\n";
}
