// eod_git's checks (apps/eod_git: the bridge's store through libgit2), on a stand-in remote made here (a bare
// repository with a few files on main, served as file://): a clone made at the first read; reads and listings; a
// missing file (exit 3); several files written and one removed in one commit; the same files again: no commit;
// another push first: the write made again on top of it, both kept; parallel writers and readers sharing the clone:
// every write kept; the remote gone: the clone's copy read, said stale (exit 10); a write naming a missing file refused.
//   eod_git_check EOD_GIT_BINARY [OFM_EOD]  the checks (with OFM_EOD: the nightly scan's sync and push too)
//   eod_git_check --seed DIR                only the stand-in remote at DIR/origin.git (tests/bridge/e2e.sh uses it)
#include <git2.h>

#include <sys/wait.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "eod/stand_in.hpp"

namespace fs = std::filesystem;

using namespace eod::stand_in;

namespace {

int bad = 0;
void expect(bool ok, const std::string& what) {
  std::printf("%s: %s\n", what.c_str(), ok ? "OK" : "FAILED");
  bad += !ok;
}
struct Out {
  int code;
  std::string out;
};
// A command's exit code and output, its input a file of its own (writers and readers run at once below); a shell that
// cannot start: -1 and why.
Out run(const std::string& cmd, const std::string& input = "") {
  static std::atomic<int> count{0};
  const std::string in = fs::temp_directory_path() / ("eodgit-in-" + std::to_string(count++));
  std::ofstream(in) << input;
  FILE* p = popen((cmd + " < " + in + " 2>/dev/null").c_str(), "r");
  if (!p) {
    std::perror("eod_git_check: popen");
    return {-1, ""};
  }
  std::string out;
  char buf[4096];
  for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) out.append(buf, n);
  const int st = pclose(p);
  fs::remove(in);
  return {WEXITSTATUS(st), out};
}

}  // namespace

int main(int argc, char** argv) {
  git_libgit2_init();
  if (argc == 3 && std::string(argv[1]) == "--seed") {
    seed(argv[2]);
    return 0;
  }
  if (argc < 2) { std::cerr << "usage: eod_git_check EOD_GIT_BINARY | --seed DIR\n"; return 2; }
  const std::string bin = argv[1];
  {
    // the store's clones are shallow (svr-net/eod's newest commit): libgit2 before 1.9 cannot push from one ("object
    // not found", every write refused; the local stand-in here is a full clone, so only the version says it)
    int maj = 0, min = 0, rev = 0;
    git_libgit2_version(&maj, &min, &rev);
    expect(maj > 1 || (maj == 1 && min >= 9), "libgit2 " + std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(rev) + ": pushes from a shallow clone (1.9 or later)");
  }
  const fs::path w = fs::temp_directory_path() / "eod-git-check";
  fs::remove_all(w);
  seed(w.string());
  const std::string origin = (w / "origin.git").string(), clone = (w / "clone").string();
  const std::string E = bin + " --dir " + clone + " --url file://" + origin;

  Out a = run(E + " get orders/UK.json");
  expect(a.code == 0 && a.out == "{\"a\":1}\n" && fs::exists(clone), "the clone made at the first read, a file read from it");
  expect(run(E + " get nope.json").code == 3, "a file not in the store: exit 3");
  expect(run(E + " ls intraday/LSE/AAA").out == "2026-11.json\n" && run(E + " ls nope").out.empty(), "a folder listed; a missing one empty");

  std::ofstream(w / "f1") << "new\n";
  std::ofstream(w / "f2") << "m2\n";
  const std::string man = "intraday/LSE/AAA/2026-12.json\t" + (w / "f1").string() + "\nintraday/LSE/BBB/2026-12.json\t" + (w / "f2").string() + "\norders/UK.json\t-\n";
  Out p = run(E + " put --message two", man);
  auto [files, commits] = tip(origin);
  expect(p.code == 0 && commits == 2 && files.count("intraday/LSE/AAA/2026-12.json") && files["intraday/LSE/BBB/2026-12.json"] == "m2\n" && !files.count("orders/UK.json") &&
             files.count("intraday/LSE/AAA/2026-11.json"),
         "two files written and one removed in one commit, the rest kept");
  Out same = run(E + " put --message again", man);
  expect(same.out == "unchanged\n" && tip(origin).second == 2, "the same files again: no commit");

  commit(origin, {{"other.txt", "someone else\n"}}, "another push");
  std::ofstream(w / "f3") << "v3\n";
  Out after = run(E + " put --message after", "orders/US.json\t" + (w / "f3").string() + "\n");
  auto [f2, n2] = tip(origin);
  expect(after.code == 0 && n2 == 4 && f2.count("other.txt") && f2["orders/US.json"] == "v3\n", "another push first: the write made again on top of it, both kept");

  std::vector<std::thread> ts;
  std::vector<int> codes(12, -1);
  for (int k = 0; k < 4; ++k) {
    std::ofstream(w / ("p" + std::to_string(k))) << "p" << k << "\n";
    ts.emplace_back([&, k] { codes[std::size_t(k)] = run(E + " put --message par" + std::to_string(k), "par/" + std::to_string(k) + "\t" + (w / ("p" + std::to_string(k))).string() + "\n").code; });
  }
  for (int k = 4; k < 12; ++k) ts.emplace_back([&, k] { codes[std::size_t(k)] = run(E + " --fresh 0 get orders/US.json").code; });
  for (auto& t : ts) t.join();
  auto [f3, n3] = tip(origin);
  bool allOk = true;
  for (int c : codes) allOk = allOk && c == 0;
  expect(allOk && n3 == 8 && f3.count("par/0") && f3.count("par/1") && f3.count("par/2") && f3.count("par/3"), "four writers and eight readers at once on one clone: every write kept");

  fs::rename(origin, w / "away.git");
  Out st = run(E + " --fresh 0 get orders/US.json");
  fs::rename(w / "away.git", origin);
  expect(st.code == 10 && st.out == "v3\n", "the remote gone: the clone's copy read, said stale (exit 10)");
  expect(run(E + " --fresh 0 get orders/US.json").code == 0, "the remote back: read fresh again");
  // what a write must not do: a manifest naming a file that is not there: refused, nothing committed
  {
    const int before = tip(origin).second;
    Out bad1 = run(E + " put --message broken", "orders/X.json\t" + (w / "no-such-file").string() + "\n");
    expect(bad1.code == 1 && tip(origin).second == before, "a write naming a missing file: refused, nothing committed");
    expect(run(E + " get intraday/LSE").code == 3, "a folder read as a file: not there (exit 3)");
  }
  // the nightly scan's store (ofm_eod sync and push, include/eod/git.hpp's working copy): synced, changed (a file new,
  // one changed, one removed), pushed as one commit; another push first: made again on top of it, both kept
  if (argc > 2) {
    const std::string ofm = argv[2], wc = (w / "wc").string();
    Out sy = run(ofm + " sync --dir " + wc + " --url file://" + origin);
    bool synced = sy.code == 0 && fs::exists(fs::path(wc) / "orders/US.json");
    std::ofstream(fs::path(wc) / "orders/US.json") << "changed\n";
    std::ofstream(fs::path(wc) / "orders/EU.json") << "new\n";
    fs::remove(fs::path(wc) / "other.txt");
    const int before = tip(origin).second;
    Out pu = run(ofm + " push --dir " + wc + " --message nightly");
    auto [g, n] = tip(origin);
    expect(synced && pu.code == 0 && n == before + 1 && g["orders/US.json"] == "changed\n" && g["orders/EU.json"] == "new\n" && !g.count("other.txt"),
           "ofm_eod: synced, a file new, one changed, one removed: pushed as one commit");
    commit(origin, {{"from/another.json", "x\n"}}, "another job");
    std::ofstream(fs::path(wc) / "orders/APAC.json") << "apac\n";
    Out pu2 = run(ofm + " push --dir " + wc + " --message nightly2");
    auto [g2, n2] = tip(origin);
    expect(pu2.code == 0 && n2 == n + 2 && g2.count("from/another.json") && g2["orders/APAC.json"] == "apac\n" && g2["orders/EU.json"] == "new\n",
           "ofm_eod: another job's push first: this one made again on top of it, both kept");
    Out again = run(ofm + " sync --dir " + wc + " --url file://" + origin);
    expect(again.code == 0 && fs::exists(fs::path(wc) / "from/another.json"), "ofm_eod: synced again, the other job's file here");
    // a file of the store a folder now (the checks' bars, once one file, a month a file), then a file again
    fs::remove(fs::path(wc) / "orders/US.json");
    fs::create_directories(fs::path(wc) / "orders/US.json");
    std::ofstream(fs::path(wc) / "orders/US.json/2026-12.csv") << "month\n";
    commit(origin, {{"from/third.json", "y\n"}}, "a third job");
    Out folder = run(ofm + " push --dir " + wc + " --message folder");
    auto g3 = tip(origin).first;
    fs::remove_all(fs::path(wc) / "orders/US.json");
    std::ofstream(fs::path(wc) / "orders/US.json") << "file\n";
    Out file = run(ofm + " push --dir " + wc + " --message file");
    auto g4 = tip(origin).first;
    expect(folder.code == 0 && g3["orders/US.json/2026-12.csv"] == "month\n" && !g3.count("orders/US.json") && g3.count("from/third.json") && file.code == 0 && g4["orders/US.json"] == "file\n" &&
               !g4.count("orders/US.json/2026-12.csv"),
           "ofm_eod: a file made a folder, another job first, and a folder made a file: pushed as they are");
  }
  fs::remove_all(w);
  git_libgit2_shutdown();
  return bad ? 1 : 0;
}
