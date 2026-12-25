// The private store (svr-net/eod) for the C++ bridge, through libgit2 (include/eod/git.hpp's Bare: a bare clone at
// EOD_CLONE, the one apps/eod_git and the gateway workflow share), never file by file through GitHub's API: reads from
// the clone (fetched first when older than EOD_FRESH seconds; GitHub not answering: the clone's copy, said stale), a
// write one commit of any number of files, pushed. IBKR's daily bars are kept one file a month
// (ibkr/MARKET/daily/yyyy-mm.csv); the 5-minute bars in a store of their own (svr-net/eod-intraday).
#pragma once

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "bridge/csv.hpp"
#include "eod/git.hpp"

namespace bridge::store {

namespace fs = std::filesystem;

// A store failure (GitHub refusing the token, no clone): its reason.
struct Http : std::runtime_error {
  int code;
  Http(int c, const std::string& why = "") : std::runtime_error("HTTP Error " + std::to_string(c) + (why.empty() ? "" : ": " + why)), code(c) {}
};

// A store read: the bytes (none: not in the store) and whether they are the clone's copy GitHub could not refresh.
struct Read {
  std::optional<std::string> body;
  bool stale = false;
  std::string note;
};

inline std::string token() { return env("EOD_TOKEN", env("EOD_READ_TOKEN")); }
inline std::string cacheRoot() { return env("ORDERS_DIR", "/tmp/ofm-orders"); }
inline std::string& lastStale() {
  static std::string s;
  return s;
}

inline void writeAtomic(const fs::path& p, const std::string& data) {
  fs::create_directories(p.parent_path());
  const fs::path tmp = p.string() + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << data;
    f.close();
    if (!f) throw std::runtime_error("cannot write " + tmp.string() + " (the folder's owner or the disk)");
  }
  fs::rename(tmp, p);
}


// The store's clone (EOD_CLONE, else the cache's eod.git; EOD_URL: another remote, the checks' stand-in).
inline eod::git::Bare& clone() {
  static eod::git::Bare b(env("EOD_CLONE", (fs::path(cacheRoot()) / "eod.git").string()), env("EOD_URL", "https://github.com/svr-net/eod.git"),
                          std::stoll(env("EOD_FRESH", "30")));
  return b;
}

// The 5-minute bars' own store (svr-net/eod-intraday: <EXCHANGE>/<SYMBOL>/<yyyy-mm>.json), apart from the rest so a
// scan fetches only its market's exchanges: its clone INTRADAY_CLONE (else the cache's eod-intraday.git), INTRADAY_URL
// another remote (the checks' stand-in).
inline eod::git::Bare& barsClone() {
  static eod::git::Bare b(env("INTRADAY_CLONE", (fs::path(cacheRoot()) / "eod-intraday.git").string()),
                          env("INTRADAY_URL", "https://github.com/svr-net/eod-intraday.git"), std::stoll(env("EOD_FRESH", "30")));
  return b;
}
// One file of the 5-minute bars' store (none: not there).
inline std::optional<std::string> getBars(const std::string& path) {
  const auto g = barsClone().get(path);
  if (!g.stale.empty()) std::cerr << "bridge: 5-minute store " << path << ": " << g.stale << "; the clone's copy is used" << std::endl;
  return g.body;
}
// Several files of the 5-minute bars' store in one commit, pushed.
inline void putBars(const std::vector<std::pair<std::string, std::optional<std::string>>>& files, const std::string& message) { barsClone().put(files, message); }

// One file of the store.
inline Read read(const std::string& path) {
  const auto g = clone().get(path);
  if (!g.stale.empty()) {
    const auto now = std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now());
    lastStale() = path + ": " + g.stale + " at " + std::format("{:%Y-%m-%d %H:%M} UTC", now);
    std::cerr << "bridge: store " << path << ": " << g.stale << "; the clone's copy is used" << std::endl;
  }
  return {g.body, !g.stale.empty(), g.stale};
}

inline std::optional<std::string> get(const std::string& path) { return read(path).body; }

// Several files in one commit (none: removed), pushed.
inline void putAll(const std::vector<std::pair<std::string, std::optional<std::string>>>& files, const std::string& message) { clone().put(files, message); }

// One file, one commit.
inline void put(const std::string& path, const std::string& data, const std::string& message) { putAll({{path, data}}, message); }

// The names in a store folder, sorted (empty when it is not there).
inline std::vector<std::string> list(const std::string& dir) { return clone().list(dir); }

// The rows (the header first) split by month (yyyy-mm, the date's first 7 characters): each month's file, the header first.
inline std::map<std::string, std::string> byMonth(const std::vector<Row>& rows) {
  std::map<std::string, std::string> out;
  if (rows.size() < 2) return out;
  const std::string head = csv::line(rows[0]) + "\r\n";
  for (std::size_t i = 1; i < rows.size(); ++i) {
    const Row& r = rows[i];
    if (r.empty() || r[0].size() < 7) continue;
    auto [it, fresh] = out.try_emplace(r[0].substr(0, 7), head);
    it->second += csv::line(r) + "\r\n";
  }
  return out;
}

// Month files back into one CSV: the first whole, the others without their header line (none: no files).
inline std::optional<std::string> join(const std::vector<std::optional<std::string>>& months) {
  std::string out;
  bool first = true;
  for (const auto& b : months) {
    if (!b) continue;
    const std::size_t nl = b->find('\n');
    out += first || nl == std::string::npos ? *b : b->substr(nl + 1);
    first = false;
  }
  if (out.empty()) return std::nullopt;
  return out;
}

// IBKR's daily bars of a market to the store, one file a month, and `extra` files with them; only the files whose bytes
// changed are written, in one commit. The months written.
inline int putDailyByMonth(const std::string& market, const std::vector<Row>& rows, const std::string& message = "daily bars from IBKR",
                           const std::vector<std::pair<std::string, std::string>>& extra = {}) {
  std::vector<std::pair<std::string, std::optional<std::string>>> files;
  for (const auto& [month, data] : byMonth(rows)) {
    const std::string path = "ibkr/" + market + "/daily/" + month + ".csv";
    const auto was = get(path);
    if (was && *was == data) continue;
    files.emplace_back(path, data);
  }
  const int months = int(files.size());
  for (const auto& [path, data] : extra)
    if (const auto was = get(path); !was || *was != data) files.emplace_back(path, data);
  if (!files.empty()) putAll(files, message);
  return months;
}

// A market's IBKR daily bars from the store as one CSV: its months put together, else the older single file.
inline std::optional<std::string> getDaily(const std::string& market) {
  const auto names = list("ibkr/" + market + "/daily");
  if (names.empty()) return get("ibkr/" + market + "/daily.csv");
  std::vector<std::optional<std::string>> months;
  for (const auto& n : names)
    if (n.size() > 4 && n.compare(n.size() - 4, 4, ".csv") == 0) months.push_back(get("ibkr/" + market + "/daily/" + n));
  return join(months);
}

}  // namespace bridge::store
