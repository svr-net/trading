// The state mirror and the book (bridge::Mirror, bridge::book) without GitHub: which files are the state, a snapshot
// applied to an empty folder gives the same files (never outside it), a reset archives the folder; the history by day
// and market, newest first; each order's share count at the trade's amount (UK limits in pence).
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "bridge/mirror.hpp"

namespace fs = std::filesystem;
static void check(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAILED: " << why << "\n";
    std::exit(1);
  }
}
static void put(const fs::path& p, const std::string& s) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << s;
}

int main() {
  using bridge::Mirror;
  const std::string today = "2026-11-29";
  check(Mirror::kept("history.jsonl", today) && Mirror::kept("buys-on", today) && Mirror::kept("holds-UK.json", today) && Mirror::kept("model-UK-2026-11-27", today), "kept kinds");
  check(Mirror::kept("state/2026-11-22/UK-open", today) && !Mirror::kept("state/2026-11-21/UK-open", today) && !Mirror::kept("state/x/UK", today), "state marks of 7 days");
  check(!Mirror::kept("ibkr-UK.csv", today) && !Mirror::kept("sub/holds-UK.json", today) && !Mirror::kept("UK.json", today), "not the state");

  ::setenv("STATE_MIRROR", "0", 1);  // no uploads
  const fs::path root = fs::temp_directory_path() / "bridge-mirror-check";
  fs::remove_all(root);
  const auto day = std::format("{:%F}", std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()));
  put(root / "a/history.jsonl",
      "{\"date\":\"2026-11-26\",\"market\":\"UK\",\"kind\":\"placed\",\"orders\":[1]}\n"
      "not json\n"
      "{\"date\":\"2026-11-27\",\"market\":\"EU\",\"kind\":\"result\",\"trades\":[2]}\n"
      "{\"date\":\"2026-11-27\",\"market\":\"UK\",\"kind\":\"model\",\"trades\":[3]}\n"
      "{\"date\":\"2026-11-26\",\"market\":\"UK\",\"kind\":\"result\",\"trades\":[4]}\n");
  put(root / "a/holds-UK.json", "{\"positions\":[]}");
  put(root / ("a/state/" + day + "/UK-open"), "done");
  put(root / "a/ibkr-UK.csv", "bars");
  Mirror a(root / "a");
  const std::string snap = a.snapshot();
  const auto doc = bridge::ojson::parse(snap);
  check(doc["files"].size() == 3 && doc["files"].contains("holds-UK.json") && !doc["files"].contains("ibkr-UK.csv"), snap);
  Mirror b(root / "b");
  check(b.emptyHere(), "b empty");
  auto evil = doc;
  evil["files"]["../outside"] = "x";
  evil["files"]["/abs/history.jsonl"] = "x";
  const std::string r = b.apply(evil.dump());
  check(r.rfind("restored 3 files", 0) == 0 && !fs::exists(root / "outside") && !b.emptyHere(), r);
  check(bridge::csv::slurp((root / "b/history.jsonl").string()) == bridge::csv::slurp((root / "a/history.jsonl").string()), "same history");
  check(b.apply("{\"files\":{}}").find("nothing restored") != std::string::npos, "an empty copy restores nothing");

  const auto h = bridge::book::history((root / "a").string());
  check(h.size() == 3 && h[0]["date"] == "2026-11-27" && h[0]["market"] == "UK" && h[1]["market"] == "EU" && h[2]["orders"] == bridge::ojson::array({1}) &&
            h[2]["trades"] == bridge::ojson::array({4}) && h[0]["model"] == bridge::ojson::array({3}),
        h.dump());

  const std::string reset = a.reset();
  check(reset.rfind("archived 3 entries in archive-", 0) == 0 && fs::exists(root / "a/ibkr-UK.csv") && a.emptyHere(), reset);

  put(root / "UK.json", "{\"orders\":[{\"ticker\":\"AAA\",\"limit\":350.0},{\"ticker\":\"BBB\",\"limit\":120.0,\"capital\":1000},{\"ticker\":\"Z\",\"limit\":0}]}");
  ::setenv("ORDERS_FILE_UK", (root / "UK.json").c_str(), 1);
  ::setenv("CAPITAL", "5000", 1);
  const auto o = bridge::book::orders("UK");
  check(o["orders"][0]["quantity"] == 1428 && o["orders"][1]["quantity"] == 833 && o["orders"][2]["quantity"] == 0 && o["market"] == "UK" && o["capital"] == 5000.0, o.dump());
  fs::remove_all(root);
  std::cout << "mirror: the state's files, a snapshot restored only inside the folder, a reset archived; book: history by day and market, share counts; OK\n";
}
