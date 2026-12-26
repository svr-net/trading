// The engine's 5-minute rescan from the bridge: the evening scan's final run again (ofm_strategy --rescan), on the same
// data and arguments (the store's learn-cache/<MARKET>/rescan, written by ofm_scan: args.json, the files it names,
// net.bin; the evening's bars a month a file, put together here), and its last day the session so far: each candidate's 5-minute bars made one daily bar (the open, the high
// and low so far, the last close; which of the low and the high came first). Each trade is learnt from the check's
// minute (the engine's --split, below): its share's past sessions bought at their price after as many bars as today
// has, their rest its first held session. A check learns only the session so far,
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
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "scan/months.hpp"
#include "scan/opening.hpp"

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

// The day's working folder for the market (the store's copy taken at its first rescan of the day; the evening's bars,
// kept a month a file in the store, put together again); empty: the store has no rescan for it.
inline fs::path prepared(const std::string& market, const std::string& day) {
  const fs::path dir = fs::path(env("RESCAN_DIR", "/tmp/ofm-rescan")) / market / day;
  if (fs::exists(dir / "ready")) return dir;
  fs::remove_all(dir);
  if (!copyOut("learn-cache/" + market + "/rescan", dir)) return {};
  {
    const auto args = nlohmann::json::parse(std::ifstream(dir / "args.json")).get<std::vector<std::string>>();
    if (const auto csv = std::find(args.begin(), args.end(), "--csv"); csv != args.end() && csv + 1 != args.end() && fs::is_directory(dir / *(csv + 1)))
      months::join(dir / *(csv + 1));
  }
  fs::create_directories(dir / "lc");  // the engine's learn cache: none read in a check (its settings' fingerprint only)
  std::ofstream(dir / "ready") << day;
  return dir;
}

// The evening's bars, each share's lines with their places in the file (read once a session, then kept: the market's
// whole history read at every check took most of the bridge's side of it); a few files kept, the oldest dropped.
struct Evening {
  fs::file_time_type at;
  std::uintmax_t size = 0;
  std::string header;
  std::vector<std::string> cols;
  std::map<std::string, std::vector<std::pair<std::size_t, std::string>>> rows;  // ticker: (its place, its line)
};
// A share's lines dated before `day` (a share's lines are in the dates' order): the evening's file holds no others; the
// replay's (ofm_replay: one file for all its sessions) the later sessions' too.
inline std::span<const std::pair<std::size_t, std::string>> before(const std::vector<std::pair<std::size_t, std::string>>& lines, const std::string& day) {
  const auto end = std::partition_point(lines.begin(), lines.end(), [&](const auto& x) { return x.second.compare(0, day.size(), day) < 0; });
  return {lines.data(), std::size_t(end - lines.begin())};
}
inline std::shared_ptr<const Evening> evening(const fs::path& link) {
  static std::mutex mu;
  static std::vector<std::pair<fs::path, std::shared_ptr<const Evening>>> kept;
  std::error_code e0, e1, e2;
  const fs::path file = fs::canonical(link, e0);  // the file itself: the replay's sessions share one
  if (e0) return nullptr;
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

// The market's shares the rescan can judge (the evening's file), each with its last close there: the shares a check
// may discover beyond the day's plans (their price scale at IBKR from that close). None: no rescan for the day, or a
// book that buys in the opening auction only (dayentry 0: its checks buy nothing, so discover nothing).
inline std::map<std::string, double> universe(const std::string& market, const std::string& day) {
  const fs::path dir = prepared(market, day);
  if (dir.empty()) return {};
  const auto args = nlohmann::json::parse(std::ifstream(dir / "args.json")).get<std::vector<std::string>>();
  if (std::find(args.begin(), args.end(), "dayentry=0") != args.end()) return {};  // a book that buys in the opening auction only
  const auto csv = std::find(args.begin(), args.end(), "--csv");
  const auto ev = csv == args.end() || csv + 1 == args.end() ? nullptr : evening(dir / *(csv + 1));
  if (!ev) return {};
  const std::size_t ccol = std::size_t(std::find(ev->cols.begin(), ev->cols.end(), "close") - ev->cols.begin());
  std::map<std::string, double> out;
  for (const auto& [tk, all] : ev->rows) {
    const auto lines = before(all, day);
    if (lines.empty()) continue;
    std::istringstream line(lines.back().second);
    std::string cell;
    for (std::size_t k = 0; k <= ccol && std::getline(line, cell, ','); ++k) {}
    try {
      if (const double c = std::stod(cell); c > 0) out[tk] = c;
    } catch (...) {
    }
  }
  return out;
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

// --- a check learns from its minute (the engine's --split) ---------------------------------------------------------
// Each trade and each position held is learnt from the check's time of day: every candidate's past sessions bought
// from their price after as many 5-minute bars as today has, their rest of the session the trade's first (a check that
// learnt from the session so far as a finished day learnt tomorrow's trade and placed it today: its buys lost after
// costs in the UK's replayed year). The 5-minute history: the replay's own clone (OFM_INTRADAY) in place, else the
// store's month files of the learning window, copied to the session's folder once a session (the store's layout).
inline constexpr int kSplitMonths = 14;  // the learning window (250 sessions) and its holding periods, in months

// The month of `day` (yyyy-mm-dd) and the n-1 before it, newest first ("yyyy-mm").
inline std::vector<std::string> monthsTo(const std::string& day, int n) {
  int y = std::stoi(day.substr(0, 4)), m = std::stoi(day.substr(5, 2));
  std::vector<std::string> out;
  for (int k = 0; k < n; ++k) {
    out.push_back(std::format("{:04}-{:02}", y, m));
    if (--m == 0) m = 12, --y;
  }
  return out;
}
inline fs::path intradayRoot(const fs::path& dir) {
  const std::string r = env("OFM_INTRADAY", "");
  return r.empty() ? dir / "intraday" : fs::path(r);
}
// The share's month files copied from the 5-minute store to the session's folder, once a session (a mark: copied,
// or the store has none).
inline void copyBars(const fs::path& root, const std::string& market, const std::string& ticker, const std::string& day) {
  if (!env("OFM_INTRADAY", "").empty()) return;
  std::string name = ticker;
  std::replace_if(name.begin(), name.end(), [](char ch) { return ch == ':' || ch == ' ' || ch == '/'; }, '_');
  const fs::path mark = root / ".copied" / name;
  if (fs::exists(mark)) return;
  fs::create_directories(mark.parent_path());
  const std::string sym = opening::symbolFolder(ticker);
  for (const auto& ex : opening::exchangesOf(market, ticker)) {
    bool any = false;
    for (const auto& mo : monthsTo(day, kSplitMonths))
      if (const auto body = store::getBars(ex + "/" + sym + "/" + mo + ".json")) {
        fs::create_directories(root / ex / sym);
        std::ofstream(root / ex / sym / (mo + ".json"), std::ios::binary) << *body;
        any = true;
      }
    if (any) break;
  }
  std::ofstream(mark) << day;
}
// Each share's 5-minute bars by day, kept for the process (the replay reads its year once, its simulated broker the
// same copy; a check reads its own shares' only: it runs in its own process)
inline std::shared_ptr<const opening::Days> daysOf(const fs::path& root, const std::string& market, const std::string& ticker) {
  static std::mutex mu;
  static std::map<std::string, std::shared_ptr<const opening::Days>> kept;
  const std::string key = root.string() + "|" + ticker;
  std::lock_guard<std::mutex> lock(mu);
  if (const auto it = kept.find(key); it != kept.end()) return it->second;
  const std::string folder = opening::folderOf(root.string(), market, ticker);
  auto days = std::make_shared<const opening::Days>(folder.empty() ? opening::Days{} : opening::loadBars(folder));
  kept[key] = days;
  return days;
}
// The engine's --split: for each share checked, each of its past sessions in the learning window (before `day`) split
// after its first n bars: the price then, the high and low after it (each over the session's close), which came first
// after it (1: the high), the part of the session's volume after it, and the next bar's open (the first price an order
// placed then trades at: a buy limit at or over it fills there at once, else only on the dips under it).
inline void writeSplit(const fs::path& file, const fs::path& root, const std::string& market, const std::string& day, std::size_t n, const Bars& bars) {
  std::ofstream out(file);
  const std::string from = monthsTo(day, kSplitMonths).back() + "-01";
  for (const auto& [tk, today] : bars) {
    if (today.empty()) continue;
    for (const auto& [date, v] : *daysOf(root, market, tk)) {
      if (date >= day || date < from || v.size() <= n) continue;
      const int cut = v.front().minute + 5 * int(n);
      double p = 0, hi = 0, lo = 1e300, before = 0, after = 0;
      std::size_t first = v.size(), hiAt = 0, loAt = 0;
      for (std::size_t k = 0; k < v.size(); ++k) {
        if (v[k].minute < cut) {
          p = v[k].c, before += v[k].v;
          continue;
        }
        if (first == v.size()) first = k;
        if (v[k].h > hi) hi = v[k].h, hiAt = k;
        if (v[k].l < lo) lo = v[k].l, loAt = k;
        after += v[k].v;
      }
      const double c = v.back().c;
      if (!(p > 0 && c > 0) || first == 0 || first == v.size()) continue;
      const double f = before + after > 0 ? after / (before + after) : double(v.size() - first) / double(v.size());
      out << tk << ',' << date << ',' << std::format("{}", p / c) << ',' << std::format("{}", hi / c) << ',' << std::format("{}", lo / c) << ','
          << (hiAt < loAt ? "1" : loAt < hiAt ? "0" : "") << ',' << std::format("{}", f) << ',' << std::format("{}", v[first].o / c) << '\n';
    }
  }
}

// The rescan's orders (the engine's orders file), or null: no rescan in the store, or the engine failed or took longer
// than `seconds`.
// held: the shares held, each with the sessions it may still be held (today's included): judged by holding them from
// now, not as buys (a line "TICKER n" of the engine's --rescan list).
// A check reads each share's last 1000 sessions: the engine's longest look back is the Monte Carlo's 750, and its
// draws are keyed by date, so its orders are the same as from the whole history (the US's discovery checks on 10
// years, 25 Dec: the same orders from 2016's start as from mid-2023's; 5.1 s a check on 2016's, 2.8 s on 2023's)
inline constexpr std::size_t kCheckSessions = 1000;

inline nlohmann::ordered_json run(const std::string& market, const std::string& day, const Bars& bars, const std::map<std::string, long long>& held = {}, int seconds = 120) {
  const fs::path dir = prepared(market, day);
  if (dir.empty() || bars.empty()) return nullptr;
  std::vector<std::string> args = nlohmann::json::parse(std::ifstream(dir / "args.json")).get<std::vector<std::string>>();
  const auto csv = std::find(args.begin(), args.end(), "--csv");
  if (csv == args.end() || csv + 1 == args.end()) return nullptr;
  {  // the evening's bars of the shares checked (only theirs, each its last kCheckSessions, in the file's order) and the session so far
    const auto ev = evening(dir / *(csv + 1));
    if (!ev) return nullptr;
    const auto& cols = ev->cols;
    std::vector<const std::pair<std::size_t, std::string>*> lines;
    for (const auto& [tk, b] : bars)
      if (const auto r = ev->rows.find(tk); r != ev->rows.end())
        if (const auto h = before(r->second, day); !h.empty())
          for (const auto& x : h.subspan(h.size() > kCheckSessions ? h.size() - kCheckSessions : 0)) lines.push_back(&x);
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
  {  // learnt from the check's minute: the past sessions split after as many bars as today has
    std::size_t n = 0;
    for (const auto& [tk, b] : bars) n = std::max(n, b.size());
    const fs::path root = intradayRoot(dir);
    for (const auto& [tk, b] : bars)
      if (!b.empty()) try {
          copyBars(root, market, tk, day);
        } catch (const std::exception& e) {  // its history not there: the share learnt in the evening's frame
          std::cerr << "bridge: 5-minute history of " << tk << ": " << e.what() << std::endl;
        }
    writeSplit(dir / "split.csv", root, market, day, n, bars);
    args.insert(args.end(), {"--split", "split.csv"});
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
