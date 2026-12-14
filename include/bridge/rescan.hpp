// The engine's 5-minute rescan from the bridge: the evening scan's final run again (ofm_strategy --rescan), on the same
// data and arguments (the store's learn-cache/<MARKET>/rescan, written by ofm_scan: args.json, the files it names,
// net.bin), its learn cache (learn-cache/<MARKET>/*.bin), and its last day the session so far: each candidate's 5-minute
// bars made one daily bar (the open, the high and low so far, the last close; which of the low and the high came
// first).
#pragma once

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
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
  fs::create_directories(dir / "lc");
  for (const auto& n : store::list("learn-cache/" + market))
    if (n.size() > 4 && n.compare(n.size() - 4, 4, ".bin") == 0)
      if (const auto body = store::get("learn-cache/" + market + "/" + n)) std::ofstream(dir / "lc" / n, std::ios::binary) << *body;
  std::ofstream(dir / "ready") << day;
  return dir;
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
  {  // the evening's bars of the shares checked (only theirs: the whole market's two years read at every check took most
     // of its time) and the session so far
    std::ifstream in(dir / *(csv + 1));
    std::string header;
    std::getline(in, header);
    std::vector<std::string> cols;
    std::istringstream hs(header);
    for (std::string c; std::getline(hs, c, ',');) cols.push_back(c);
    const std::size_t tcol = std::size_t(std::find(cols.begin(), cols.end(), "ticker") - cols.begin());
    std::ofstream out(dir / "now.csv");
    out << header << "\n";
    for (std::string line; std::getline(in, line);) {
      std::size_t a = 0;
      for (std::size_t k = 0; k < tcol && a != std::string::npos; ++k)
        if ((a = line.find(',', a)) != std::string::npos) ++a;
      if (a == std::string::npos) continue;
      const std::size_t z = line.find(',', a);
      if (bars.count(line.substr(a, z == std::string::npos ? std::string::npos : z - a))) out << line << "\n";
    }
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
  while (waitpid(pid, &status, WNOHANG) == 0) {
    if (std::chrono::steady_clock::now() > until) {
      kill(pid, SIGKILL), waitpid(pid, &status, 0);
      return nullptr;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || !fs::exists(dir / "now.json")) return nullptr;
  try {
    return nlohmann::ordered_json::parse(std::ifstream(dir / "now.json"));
  } catch (...) {
    return nullptr;
  }
}

}  // namespace bridge::rescan
