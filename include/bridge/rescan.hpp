// The engine's 5-minute rescan from the bridge: the evening scan's final run again (ofm_strategy --rescan), on the same
// data and arguments (the store's learn-cache/<MARKET>/rescan, written by ofm_scan: args.json, the files it names,
// net.bin), and its last day the session so far: each candidate's 5-minute bars made one daily bar (the open, the high
// and low so far, the last close; which of the low and the high came first). A check learns only the session so far,
// so the learn cache's files are not copied (the engine reads none of them in a check: their fingerprint is its
// settings'); its learners are virtual actors whose state is kept in the session's folder (actors/: OFM_ACTORS), so
// each check after the session's first adds only the sessions the day so far can change.
#pragma once

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/store.hpp"

extern char** environ;

namespace bridge::rescan {

namespace fs = std::filesystem;
using Bars = std::map<std::string, std::vector<std::array<double, 4>>>;

inline std::string engine() { return env("OFM_ENGINE", "/app/bridge/ofm_strategy"); }

// A store folder copied to `to`, sub-folders too; false when it is not in the store.
inline bool copyOut(const std::string& from, const fs::path& to) {
  const auto names = store::list(from);
  if (names.empty()) return false;
  fs::create_directories(to);
  for (const auto& n : names) {
    if (const auto body = store::get(from + "/" + n)) {
      std::ofstream(to / n, std::ios::binary) << *body;
    } else {
      copyOut(from + "/" + n, to / n);
    }
  }
  return true;
}

// The day's working folder for the market (the store's copy taken at its first rescan of the day); empty: the store has
// no rescan for it.
inline fs::path prepared(const std::string& market, const std::string& day) {
  const fs::path dir = fs::path(env("RESCAN_DIR", "/tmp/ofm-rescan")) / market / day;
  if (fs::exists(dir / "ready")) return dir;
  fs::remove_all(dir);
  if (!copyOut("learn-cache/" + market + "/rescan", dir)) return {};
  fs::create_directories(dir / "lc");  // the engine's learn cache: none read in a check (its settings' fingerprint only)
  std::ofstream(dir / "ready") << day;
  return dir;
}

// The evening's bars, each share's lines with their places in the file (read once a session, then kept: the market's
// whole two years read at every check took most of the bridge's side of it); a few files kept, the oldest dropped.
struct Evening {
  fs::file_time_type at;
  std::uintmax_t size = 0;
  std::string header;
  std::vector<std::string> cols;
  std::map<std::string, std::vector<std::pair<std::size_t, std::string>>> rows;  // ticker: (its place, its line)
};
inline std::shared_ptr<const Evening> evening(const fs::path& file) {
  static std::mutex mu;
  static std::vector<std::pair<fs::path, std::shared_ptr<const Evening>>> kept;
  std::error_code e1, e2;
  const auto at = fs::last_write_time(file, e1);
  const auto size = fs::file_size(file, e2);
  if (e1 || e2) return nullptr;
  std::lock_guard<std::mutex> lock(mu);
  for (const auto& [f, ev] : kept)
    if (f == file && ev->at == at && ev->size == size) return ev;
  auto ev = std::make_shared<Evening>();
  ev->at = at, ev->size = size;
  std::ifstream in(file);
  std::getline(in, ev->header);
  std::istringstream hs(ev->header);
  for (std::string c; std::getline(hs, c, ',');) ev->cols.push_back(c);
  const std::size_t tcol = std::size_t(std::find(ev->cols.begin(), ev->cols.end(), "ticker") - ev->cols.begin());
  std::size_t place = 0;
  for (std::string line; std::getline(in, line); ++place) {
    std::size_t a = 0;
    for (std::size_t k = 0; k < tcol && a != std::string::npos; ++k)
      if ((a = line.find(',', a)) != std::string::npos) ++a;
    if (a == std::string::npos) continue;
    const std::size_t z = line.find(',', a);
    ev->rows[line.substr(a, z == std::string::npos ? std::string::npos : z - a)].emplace_back(place, std::move(line));
  }
  std::erase_if(kept, [&](const auto& k) { return k.first == file; });
  kept.emplace_back(file, ev);
  if (kept.size() > 4) kept.erase(kept.begin());
  return ev;
}

// The session so far as a row of the engine's CSV, its columns as the header names them.
inline std::string row(const std::vector<std::string>& cols, const std::string& day, const std::string& ticker, const std::vector<std::array<double, 4>>& b) {
  double hi = b[0][1], lo = b[0][2];
  std::size_t hiAt = 0, loAt = 0;
  for (std::size_t k = 0; k < b.size(); ++k) {
    if (b[k][1] > hi) hi = b[k][1], hiAt = k;
    if (b[k][2] < lo) lo = b[k][2], loAt = k;
  }
  std::string out;
  for (std::size_t k = 0; k < cols.size(); ++k) {
    const std::string& c = cols[k];
    std::string v;
    if (c == "date") v = day;
    else if (c == "ticker") v = ticker;
    else if (c == "open") v = std::format("{}", b[0][0]);
    else if (c == "high") v = std::format("{}", hi);
    else if (c == "low") v = std::format("{}", lo);
    else if (c == "close") v = std::format("{}", b.back()[3]);
    else if (c == "volume") v = "0";
    else if (c == "lowfirst") v = loAt < hiAt ? "1" : hiAt < loAt ? "0" : "";
    out += (k ? "," : "") + v;
  }
  return out + "\n";
}

// The rescan's orders (the engine's orders file), or null: no rescan in the store, or the engine failed or took longer
// than `seconds`.
// held: the shares held, each with the sessions it may still be held (today's included): judged by holding them from
// now, not as buys (a line "TICKER n" of the engine's --rescan list).
inline nlohmann::ordered_json run(const std::string& market, const std::string& day, const Bars& bars, const std::map<std::string, long long>& held = {}, int seconds = 120) {
  const fs::path dir = prepared(market, day);
  if (dir.empty() || bars.empty()) return nullptr;
  std::vector<std::string> args = nlohmann::json::parse(std::ifstream(dir / "args.json")).get<std::vector<std::string>>();
  const auto csv = std::find(args.begin(), args.end(), "--csv");
  if (csv == args.end() || csv + 1 == args.end()) return nullptr;
  {  // the evening's bars of the shares checked (only theirs, in the file's order) and the session so far
    const auto ev = evening(dir / *(csv + 1));
    if (!ev) return nullptr;
    const auto& cols = ev->cols;
    std::vector<const std::pair<std::size_t, std::string>*> lines;
    for (const auto& [tk, b] : bars)
      if (const auto r = ev->rows.find(tk); r != ev->rows.end())
        for (const auto& x : r->second) lines.push_back(&x);
    std::sort(lines.begin(), lines.end(), [](const auto* x, const auto* y) { return x->first < y->first; });
    std::ofstream out(dir / "now.csv");
    out << ev->header << "\n";
    for (const auto* x : lines) out << x->second << "\n";
    std::ofstream uni(dir / "now.txt");
    for (const auto& [tk, b] : bars)
      if (!b.empty()) {
        out << row(cols, day, tk, b), uni << tk;
        if (const auto h = held.find(tk); h != held.end() && h->second > 0) uni << " " << h->second;
        uni << "\n";
      }
    *(csv + 1) = "now.csv";
  }
  fs::remove(dir / "now.json");
  std::vector<std::string> cmd{engine()};
  cmd.insert(cmd.end(), args.begin(), args.end());
  cmd.insert(cmd.end(), {"--rescan", "now.txt", "--net", "net.bin", "--orders", "now.json"});
  std::vector<char*> argv;
  for (auto& a : cmd) argv.push_back(a.data());
  argv.push_back(nullptr);
  std::vector<std::string> envs;
  for (char** e = environ; *e; ++e) envs.emplace_back(*e);
  envs.push_back("OFM_LEARN_CACHE=" + (dir / "lc").string());
  fs::create_directories(dir / "actors");
  envs.push_back("OFM_ACTORS=" + (dir / "actors").string());  // the learners' state, kept for the session's later checks
  std::vector<char*> envp;
  for (auto& e : envs) envp.push_back(e.data());
  envp.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addchdir_np(&fa, dir.c_str());
  posix_spawn_file_actions_addopen(&fa, 1, (dir / "now.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
  pid_t pid = 0;
  const int rc = posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), envp.data());
  posix_spawn_file_actions_destroy(&fa);
  if (rc != 0) return nullptr;
  int status = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  auto nap = std::chrono::microseconds(250);  // short at first (a check takes milliseconds now), longer while it runs
  while (waitpid(pid, &status, WNOHANG) == 0) {
    if (std::chrono::steady_clock::now() > until) {
      kill(pid, SIGKILL), waitpid(pid, &status, 0);
      return nullptr;
    }
    std::this_thread::sleep_for(nap);
    nap = std::min(nap * 2, std::chrono::microseconds(50000));
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || !fs::exists(dir / "now.json")) return nullptr;
  try {
    return nlohmann::ordered_json::parse(std::ifstream(dir / "now.json"));
  } catch (...) {
    return nullptr;
  }
}

}  // namespace bridge::rescan
