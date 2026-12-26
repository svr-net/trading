// The engine's 5-minute rescan from the bridge (bridge::rescan::run), against a stand-in engine: the session so far
// added to the evening's bars as one row of the engine's columns, the engine run in the day's folder with the evening's
// arguments, its network and learn cache, its learners' actors kept in the session's folder; the evening's bars read once
// and kept (read again when the file changes), the shares' lines in the file's order; its orders read back; nothing
// when it fails or takes too long; through a link to one file of later sessions too (the replay's), only the lines before the
// session. Each check learnt from its minute: the shares' past sessions split after as many
// 5-minute bars as today has (the engine's --split), never today's or a later session.
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "bridge/rescan.hpp"

namespace fs = std::filesystem;
static int bad = 0;
static void expect(bool ok, const std::string& what) {
  std::cout << what << ": " << (ok ? "OK" : "FAILED") << "\n";
  bad += !ok;
}
static std::string slurp(const fs::path& p) {
  std::stringstream s;
  s << std::ifstream(p).rdbuf();
  return s.str();
}

int main() {
  const fs::path root = fs::temp_directory_path() / ("rescan-check-" + std::to_string(::getpid()));
  const fs::path day = root / "UK" / "2026-12-09", engine = root / "engine.sh";
  fs::create_directories(day);
  setenv("RESCAN_DIR", root.c_str(), 1), setenv("OFM_ENGINE", engine.c_str(), 1);
  const fs::path bars5 = root / "intraday";  // the 5-minute history: AAA's two sessions before, and today's (never read)
  fs::create_directories(bars5 / "LSE" / "AAA");
  std::ofstream(bars5 / "LSE" / "AAA" / "2026-12.json")
      << R"({"days":{"2026-12-07":[["08:00",101,99,100,100,10],["08:05",102,100,101,100,10],["08:10",104,95,98,101,20],["08:15",99,96,100,98,40]],)"
         R"("2026-12-08":[["08:00",101,99,100,100,0],["08:05",101,99,100,100,0]],"2026-12-09":[["08:00",101,99,100,100,5],["08:05",101,99,100,100,5],["08:10",101,99,100,100,5]]}})";
  setenv("OFM_INTRADAY", bars5.c_str(), 1);
  std::ofstream(day / "ready") << "2026-12-09";
  std::ofstream(day / "args.json") << R"(["--csv","stocks.csv","--costs","UK","--capital","5000","--slots","3"])";
  // the evening's bars through a link to one file holding a later session too (the replay's, for all its sessions):
  // only the lines before the check's session read
  std::ofstream(root / "all.csv") << "date,ticker,open,high,low,close,volume,lowfirst\n2026-12-08,AAA,99,101,98,100,5000,0\n2026-12-10,AAA,1,1,1,1,1,0\n";
  fs::create_symlink(root / "all.csv", day / "stocks.csv");
  // the shares a check may discover: the evening's, each with its last close; none for a book buying in the opening
  // auction only (dayentry 0)
  expect(bridge::rescan::universe("UK", "2026-12-09") == std::map<std::string, double>{{"AAA", 100.0}}, "the market's shares to discover, with their last close");
  std::ofstream(day / "args.json") << R"(["--csv","stocks.csv","--costs","UK","--param","dayentry=0","--capital","5000","--slots","3"])";
  expect(bridge::rescan::universe("UK", "2026-12-09").empty(), "none to discover for a book buying in the opening auction only");
  std::ofstream(day / "args.json") << R"(["--csv","stocks.csv","--costs","UK","--capital","5000","--slots","3"])";
  const auto stand = [&](const std::string& body) {
    std::ofstream(engine) << "#!/bin/sh\n" << body << "\n";
    ::chmod(engine.c_str(), 0755);
  };
  stand(R"(echo "$@" > args.txt; echo "$OFM_LEARN_CACHE" > lc.txt; echo "$OFM_ACTORS" > actors.txt; cp now.csv seen.csv; cp now.txt seen.txt; cp split.csv seen-split.csv
echo '{"asOf":"2026-12-09","orders":[{"ticker":"AAA","limit":100.5}]}' > now.json)");
  const bridge::rescan::Bars bars{{"AAA", {{100, 101, 99, 100.5}, {100.5, 102, 100, 101.5}}}};
  const auto out = bridge::rescan::run("UK", "2026-12-09", bars);
  expect(out.is_object() && out["orders"].size() == 1 && out["orders"][0]["ticker"] == "AAA", "the engine's orders read back");
  const std::string seen = slurp(day / "seen.csv");
  expect(seen.find("2026-12-08,AAA,99,101,98,100,5000,0\n") != std::string::npos &&
             seen.find("2026-12-09,AAA,100,102,99,101.5,0,1\n") != std::string::npos && seen.find("2026-12-10") == std::string::npos,
         "the session so far one row: its open, high and low so far, last close, the low first: " + seen);
  const std::string args = slurp(day / "args.txt");
  expect(args.find("--csv now.csv --costs UK --capital 5000 --slots 3 --split split.csv --rescan now.txt --net net.bin --orders now.json") != std::string::npos &&
             slurp(day / "seen.txt") == "AAA\n" && slurp(day / "lc.txt") == (day / "lc").string() + "\n",
         "the evening's arguments, the candidates, the network and the learn cache: " + args);
  expect(slurp(day / "actors.txt") == (day / "actors").string() + "\n" && fs::is_directory(day / "actors"), "the learners' actors kept in the session's folder");
  // two bars today: 7 Dec split after its second (08:10 on): the price then 101 over the close 100, the high after 104,
  // the low 95 (the high first in the same bar: unknown), 60 of its 80 traded after, the next bar opening at 101; 8 Dec has
  // nothing after its second bar; today's (9 Dec) never read
  expect(slurp(day / "seen-split.csv") == std::format("AAA,2026-12-07,{},{},{},,{},{}\n", 101.0 / 100, 104.0 / 100, 95.0 / 100, 0.75, 101.0 / 100),
         "the past sessions split after as many bars as today has: " + slurp(day / "seen-split.csv"));
  {  // a share held: its line with the sessions it may still be held, so the engine judges it as a position
    stand(R"(cp now.txt seen.txt; echo '{"orders":[]}' > now.json)");
    const bridge::rescan::Bars two{{"AAA", {{100, 101, 99, 100.5}}}, {"BBB", {{50, 51, 49, 50.5}}}};
    bridge::rescan::run("UK", "2026-12-09", two, {{"BBB", 2}});
    expect(slurp(day / "seen.txt") == "AAA\nBBB 2\n", "a held share listed with its sessions left: " + slurp(day / "seen.txt"));
  }
  {  // the evening's file changed: read again; the shares' lines in its order (by day, then as the file has them)
    std::ofstream(day / "stocks.csv") << "date,ticker,open,high,low,close,volume,lowfirst\n2026-12-07,BBB,49,50,48,49.5,100,0\n2026-12-07,CCC,9,9,9,9,1,0\n"
                                         "2026-12-08,AAA,99,101,98,100,5000,0\n2026-12-08,BBB,50,51,49,50,200,1\n";
    stand(R"(cp now.csv seen.csv; echo '{"orders":[]}' > now.json)");
    const bridge::rescan::Bars two{{"AAA", {{100, 101, 99, 100.5}}}, {"BBB", {{50, 51, 49, 50.5}}}};
    bridge::rescan::run("UK", "2026-12-09", two);
    const std::string want = "date,ticker,open,high,low,close,volume,lowfirst\n2026-12-07,BBB,49,50,48,49.5,100,0\n2026-12-08,AAA,99,101,98,100,5000,0\n"
                             "2026-12-08,BBB,50,51,49,50,200,1\n2026-12-09,AAA,100,101,99,100.5,0,\n2026-12-09,BBB,50,51,49,50.5,0,\n";
    expect(slurp(day / "seen.csv") == want, "the evening's file read again once changed, the shares' lines in its order: " + slurp(day / "seen.csv"));
  }
  {  // a long history: each share's last kCheckSessions sessions only, then the session so far
    const auto dayOf = [](int k) { return std::format("{:%F}", std::chrono::sys_days{std::chrono::year{2022} / 1 / 1} + std::chrono::days{k}); };
    std::ofstream csv(day / "stocks.csv");
    csv << "date,ticker,open,high,low,close,volume,lowfirst\n";
    for (int k = 0; k < int(bridge::rescan::kCheckSessions) + 2; ++k) csv << dayOf(k) << ",AAA,99,101,98,100,5000,0\n";
    csv.close();
    stand(R"(cp now.csv seen.csv; echo '{"orders":[]}' > now.json)");
    bridge::rescan::run("UK", "2026-12-09", {{"AAA", {{100, 101, 99, 100.5}}}});
    const std::string got = slurp(day / "seen.csv");
    expect(std::count(got.begin(), got.end(), '\n') == long(bridge::rescan::kCheckSessions) + 2 && got.find(dayOf(1) + ",") == std::string::npos &&
               got.find("\n" + dayOf(2) + ",AAA") != std::string::npos && got.find("\n2026-12-09,AAA") != std::string::npos,
           "the last " + std::to_string(bridge::rescan::kCheckSessions) + " sessions and today's only");
  }
  stand("exit 3");
  expect(bridge::rescan::run("UK", "2026-12-09", bars).is_null(), "the engine failed: no answer");
  stand("sleep 5");
  expect(bridge::rescan::run("UK", "2026-12-09", bars, {}, 1).is_null(), "the engine too slow: stopped, no answer");
  fs::remove_all(root);
  return bad ? 1 : 0;
}
