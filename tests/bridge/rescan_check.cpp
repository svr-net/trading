// The engine's 5-minute rescan from the bridge (bridge::rescan::run), against a stand-in engine: the session so far
// added to the evening's bars as one row of the engine's columns, the engine run in the day's folder with the evening's
// arguments, its network and learn cache, its learners' actors kept in the session's folder; the evening's bars read once
// and kept (read again when the file changes), the shares' lines in the file's order; its orders read back; nothing
// when it fails or takes too long.
#include <sys/stat.h>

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
  std::ofstream(day / "ready") << "2026-12-09";
  std::ofstream(day / "args.json") << R"(["--csv","stocks.csv","--costs","UK","--capital","5000","--slots","3"])";
  std::ofstream(day / "stocks.csv") << "date,ticker,open,high,low,close,volume,lowfirst\n2026-12-08,AAA,99,101,98,100,5000,0\n";
  const auto stand = [&](const std::string& body) {
    std::ofstream(engine) << "#!/bin/sh\n" << body << "\n";
    ::chmod(engine.c_str(), 0755);
  };
  stand(R"(echo "$@" > args.txt; echo "$OFM_LEARN_CACHE" > lc.txt; echo "$OFM_ACTORS" > actors.txt; cp now.csv seen.csv; cp now.txt seen.txt
echo '{"asOf":"2026-12-09","orders":[{"ticker":"AAA","limit":100.5}]}' > now.json)");
  const bridge::rescan::Bars bars{{"AAA", {{100, 101, 99, 100.5}, {100.5, 102, 100, 101.5}}}};
  const auto out = bridge::rescan::run("UK", "2026-12-09", bars);
  expect(out.is_object() && out["orders"].size() == 1 && out["orders"][0]["ticker"] == "AAA", "the engine's orders read back");
  const std::string seen = slurp(day / "seen.csv");
  expect(seen.find("2026-12-08,AAA,99,101,98,100,5000,0\n") != std::string::npos &&
             seen.find("2026-12-09,AAA,100,102,99,101.5,0,1\n") != std::string::npos,
         "the session so far one row: its open, high and low so far, last close, the low first: " + seen);
  const std::string args = slurp(day / "args.txt");
  expect(args.find("--csv now.csv --costs UK --capital 5000 --slots 3 --rescan now.txt --net net.bin --orders now.json") != std::string::npos &&
             slurp(day / "seen.txt") == "AAA\n" && slurp(day / "lc.txt") == (day / "lc").string() + "\n",
         "the evening's arguments, the candidates, the network and the learn cache: " + args);
  expect(slurp(day / "actors.txt") == (day / "actors").string() + "\n" && fs::is_directory(day / "actors"), "the learners' actors kept in the session's folder");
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
  stand("exit 3");
  expect(bridge::rescan::run("UK", "2026-12-09", bars).is_null(), "the engine failed: no answer");
  stand("sleep 5");
  expect(bridge::rescan::run("UK", "2026-12-09", bars, {}, 1).is_null(), "the engine too slow: stopped, no answer");
  fs::remove_all(root);
  return bad ? 1 : 0;
}
