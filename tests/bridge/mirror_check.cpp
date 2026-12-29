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
  check(Mirror::kept("history.jsonl", today) && Mirror::kept("fills.json", today) && Mirror::kept("buys-on", today) && Mirror::kept("buys-off-markets", today) && Mirror::kept("holds-UK.json", today) && Mirror::kept("momentum-US.json", today) && Mirror::kept("model-UK-2026-11-27", today), "kept kinds");
  check(Mirror::kept("state/2026-11-22/UK-open", today) && Mirror::kept("state/2026-11-22/US-log", today) && !Mirror::kept("state/2026-11-21/US-log", today) && !Mirror::kept("state/2026-11-21/UK-open", today) && !Mirror::kept("state/x/UK", today), "state marks and the markets' day logs of 7 days");
  check(!Mirror::kept("ibkr-UK.csv", today) && !Mirror::kept("sub/holds-UK.json", today) && !Mirror::kept("momentum-US.csv", today) && !Mirror::kept("UK.json", today), "not the state");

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

  // all data goes to the store: a data file (a shadow day) uploaded at once, then not again within the interval, and at the end
  std::map<std::string, std::string> stored;
  const auto save = [&](const std::string& p, const std::string& d) { stored[p] = d; };
  const std::string sp = "shadow-checks/UK/2026-11-27.jsonl";
  put(root / "a/shadow/UK/2026-11-27.jsonl", "{\"n\":1}\n");
  a.file(root / "a/shadow/UK/2026-11-27.jsonl", sp, false);
  a.uploadFiles(false, save);
  check(stored[sp] == "{\"n\":1}\n" && a.filesWaiting() == 0, "the shadow day uploaded");
  std::ofstream(root / "a/shadow/UK/2026-11-27.jsonl", std::ios::app) << "{\"n\":2}\n";
  a.file(root / "a/shadow/UK/2026-11-27.jsonl", sp, false);
  a.uploadFiles(false, save);
  check(stored[sp].size() == 8 && a.filesWaiting() == 1, "not again within the interval");
  a.uploadFiles(true, save);
  check(stored[sp] == "{\"n\":1}\n{\"n\":2}\n" && a.filesWaiting() == 0, "all at the end");

  // a reset: the state archived in the store first, then the folder
  const std::string reset = a.reset(save);
  std::string archived;
  for (const auto& [k, v] : stored)
    if (k.rfind("bridge/archive/", 0) == 0) archived = v;
  check(reset.rfind("the state archived in the store (bridge/archive/", 0) == 0 && reset.find("archived 4 entries in archive-") != std::string::npos &&
            bridge::ojson::parse(archived)["files"].size() == 3 && fs::exists(root / "a/ibkr-UK.csv") && a.emptyHere(),
        reset);
  const auto refuse = [](const std::string&, const std::string&) { throw std::runtime_error("GitHub answered 503"); };
  put(root / "a/history.jsonl", "{}\n");
  bool refused = false;
  try {
    a.reset(refuse);
  } catch (const std::exception& e) {
    refused = std::string(e.what()).rfind("reset refused", 0) == 0;
  }
  check(refused && fs::exists(root / "a/history.jsonl"), "a reset whose archive fails is refused and moves nothing");

  put(root / "UK.json", "{\"orders\":[{\"ticker\":\"AAA\",\"limit\":350.0},{\"ticker\":\"BBB\",\"limit\":120.0,\"capital\":1000},{\"ticker\":\"Z\",\"limit\":0}]}");
  ::setenv("ORDERS_FILE_UK", (root / "UK.json").c_str(), 1);
  ::setenv("CAPITAL", "5000", 1);
  const auto o = bridge::book::orders("UK");
  check(o["orders"][0]["quantity"] == 1428 && o["orders"][1]["quantity"] == 833 && o["orders"][2]["quantity"] == 0 && o["market"] == "UK" && o["capital"] == 5000.0, o.dump());
  const auto dated = nlohmann::ordered_json::parse(R"({"asOf":"2026-12-24"})");  // London closed on 25 and 28 December
  check(bridge::book::stale(dated, "UK", "2026-12-29").empty() && !bridge::book::stale(dated, "US", "2026-12-29").empty() &&
            !bridge::book::stale(dated, "UK", "2026-12-30").empty(), "orders of the exchange's own last session are the day's");
  // the markets' shares over the whole: each book's money and amounts scaled so that together they are the whole
  const auto bk = nlohmann::ordered_json::parse(R"({"budget":{"total":20000,"amount":4000,"share":0.5},"orders":[{"capital":4000}],"watch":[{"capital":3000}]})");
  const auto sc = bridge::book::withinAccount(bk, 1.25), same = bridge::book::withinAccount(bk, 0.9);
  check(sc["budget"]["total"] == 16000.0 && sc["budget"]["share"] == 0.4 && sc["orders"][0]["capital"] == 3200.0 && sc["watch"][0]["capital"] == 2400.0 && same == bk,
        "the markets' shares over the whole scaled to it, at or under it the book as it is");
  // every market on the newest scan's split: its own scan gave it 0.5, the newest split 0.25 (or 0.6 of a whole 1.2)
  const auto down = bridge::book::withinAccount(bk, 0.9, "UK", {{"UK", 0.25}, {"EU", 0.75}});
  const auto over = bridge::book::withinAccount(bk, 0.9, "UK", {{"UK", 0.6}, {"EU", 0.6}});
  const auto none = bridge::book::withinAccount(bk, 0.9, "UK", {{"EU", 1.0}});
  check(down["budget"]["total"] == 10000.0 && down["orders"][0]["capital"] == 2000.0 && over["budget"]["share"] == 0.5 && over == bridge::book::withinAccount(bk, 0.9, "UK", {{"UK", 0.5}, {"EU", 0.5}}) &&
            none["orders"].empty() && none["watch"].empty() && none["budget"]["total"] == 0.0,
        "every market sized to the newest split: scaled to its share there, a whole over 1 scaled to it, none: no buys");
  // with the whole account's money (full): the money the newest split's share of it, each order its part (at most its
  // cap); a book its own scan gave nothing places its kept orders when the newest split funds it
  const auto fb = nlohmann::ordered_json::parse(R"({"budget":{"total":0,"trades":2,"amount":0,"share":0,"full":40000},"orders":[],"unfunded":[{"ticker":"A","capital":5000},{"ticker":"B","capital":5000,"maxCapital":3000}]})");
  const auto funded = bridge::book::withinAccount(fb, 0.9, "UK", {{"UK", 0.25}, {"EU", 0.5}});
  const auto unfunded = bridge::book::withinAccount(fb, 0.9, "UK", {{"EU", 1.0}});
  check(funded["orders"].size() == 2 && funded["budget"]["total"] == 10000.0 && funded["orders"][0]["capital"] == 5000.0 && funded["orders"][1]["capital"] == 3000.0 &&
            unfunded["orders"].empty() && unfunded["budget"]["total"] == 0.0,
        "on the newest split with the whole account's money: funded, the kept orders placed at their part; not funded, none");
  // a share of nothing as a split's weights come (US 2.4e-129, 18 Dec: its kept orders placed at 0 each, watched): none
  const auto tiny = bridge::book::withinAccount(fb, 0.9, "UK", {{"UK", 2.4e-129}, {"EU", 0.5}});
  const auto tinyOwn = bridge::book::withinAccount(bk, 0.9, "UK", {{"UK", 4e-13}, {"EU", 0.5}});
  check(tiny["orders"].empty() && tiny["watch"].empty() && tiny["budget"]["total"] == 0.0 && tinyOwn["orders"].empty() && tinyOwn["budget"]["total"] == 0.0,
        "a share under the split's floor (1e-6) is none: no orders, no money");
  put(root / "UK.json", R"({"budget":{"share":0.5,"at":"2026-12-13T20:00:00Z","split":{"UK":0.5,"EU":0.5}}})");
  put(root / "EU.json", R"({"budget":{"share":0.3,"at":"2026-12-13T21:00:00Z","split":{"UK":0.7,"EU":0.3}}})");
  ::setenv("ORDERS_FILE_EU", (root / "EU.json").c_str(), 1);
  for (const char* m : {"ORDERS_FILE_US", "ORDERS_FILE_APAC", "ORDERS_FILE_INDEX"}) ::setenv(m, (root / "none.json").c_str(), 1);
  const auto ls = bridge::book::latestSplit();
  check(ls.size() == 2 && ls.at("UK") == 0.7 && ls.at("EU") == 0.3, "the newest scan's split read from the books");
  // a book beside a market's own: its money its own share of the newest split; none there, none
  put(root / "UK.json", R"({"budget":{"share":0.05,"full":40000,"at":"2026-12-26T22:00:00Z","split":{"UK":0.05,"UK-momentum":0.1}}})");
  put(root / "UK-momentum.json", R"({"names":5,"money":25000})");
  ::setenv("ORDERS_FILE_UK-momentum", (root / "UK-momentum.json").c_str(), 1);
  const double given = bridge::book::beside("UK", "momentum")["money"];
  put(root / "UK.json", R"({"budget":{"share":0.05,"full":40000,"at":"2026-12-26T23:00:00Z","split":{"UK":0.05}}})");
  check(given == 4000.0 && bridge::book::beside("UK", "momentum")["money"] == 0.0, "a book beside a market's: its money its share of the newest split");
  for (const char* m : {"ORDERS_FILE_EU", "ORDERS_FILE_US", "ORDERS_FILE_APAC", "ORDERS_FILE_INDEX", "ORDERS_FILE_UK-momentum"}) ::unsetenv(m);
  fs::remove_all(root);
  std::cout << "mirror: the state's files, a snapshot restored only inside the folder, data files into the store, a reset archived in the store first; book: history by day and market, share counts, the markets together never over the account; OK\n";
}
