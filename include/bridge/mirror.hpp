// The bridge's state kept in the private store too (svr-net/eod: bridge/state.json), so the history folder is
// disposable. The order history (history.jsonl), each multi-day book's positions and stops
// (holds-<MARKET>.json), the buying switch (buys-on, buys-off-markets), the model checks (model-*) and the step marks of
// the last 7 days with each market's day log of its steps' lines (state/). Uploaded within a minute of any change; at start an empty history folder is restored from
// it. A reset archives the state in the store (bridge/archive/<time>.json) and the folder, then writes an empty state:
// never undone by a restore, nothing lost. A failed restore holds every upload (the state here would be younger than
// the store's copy and would overwrite it). All data goes to svr-net/eod: the data files that are not the state (the
// shadow checks' days) go to their own store paths (file, uploadFiles); the history folder is only a working copy.
#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/book.hpp"
#include "bridge/holds.hpp"
#include "bridge/store.hpp"

namespace bridge {

class Mirror {
 public:
  static constexpr const char* PATH = "bridge/state.json";
  std::filesystem::path dir;
  bool on;
  std::atomic<bool> dirty{false}, held{false};
  std::mutex lock;

  explicit Mirror(std::filesystem::path d = historyDir()) : dir(std::move(d)), on(env("STATE_MIRROR", "1") != "0") {}

  void changed() { dirty = true; }

  // A data file here changed: into the store at `storePath` (within STORE_FILE_EVERY seconds, 900; at once when `now`).
  void file(const std::filesystem::path& here, const std::string& storePath, bool now) {
    std::lock_guard<std::mutex> l(filesM_);
    files_[storePath] = here;
    waiting_.insert(storePath);
    if (now) sent_.erase(storePath);
  }

  // Uploads the waiting data files (all when `all`, else those not uploaded within the interval). `put`: the store's
  // write (the checks' stand-in; else GitHub when the mirror is on).
  void uploadFiles(bool all, const std::function<void(const std::string&, const std::string&)>& put = {}) {
    if (!put && (!on || store::token().empty())) return;
    if (held) return;
    const long every = std::stol(env("STORE_FILE_EVERY", "900"));
    std::vector<std::pair<std::string, std::filesystem::path>> due;
    {
      std::lock_guard<std::mutex> l(filesM_);
      const auto now = std::chrono::steady_clock::now();
      for (const auto& sp : waiting_) {
        const auto at = sent_.find(sp);
        if (!all && at != sent_.end() && now - at->second < std::chrono::seconds(every)) continue;
        due.emplace_back(sp, files_[sp]);
      }
      for (const auto& d : due) waiting_.erase(d.first);
    }
    for (const auto& [sp, here] : due) {
      try {
        const std::string data = csv::slurp(here.string());
        if (put) put(sp, data);
        else store::put(sp, data, "bridge " + sp);
        std::lock_guard<std::mutex> l(filesM_);
        sent_[sp] = std::chrono::steady_clock::now();
        filesNote_ = sp + " uploaded " + stamp();
      } catch (const std::exception& e) {
        std::lock_guard<std::mutex> l(filesM_);
        waiting_.insert(sp);
        filesNote_ = sp + " upload failed (" + e.what() + "): tried again in a minute";
        std::cerr << "bridge: store file: " << filesNote_ << std::endl;
      }
    }
  }
  std::string filesNote() {
    std::lock_guard<std::mutex> l(filesM_);
    return filesNote_;
  }
  std::size_t filesWaiting() {
    std::lock_guard<std::mutex> l(filesM_);
    return waiting_.size();
  }

  std::string note() {
    std::lock_guard<std::mutex> l(noteM_);
    return note_;
  }
  // true uploaded, false failed, none: not tried yet
  std::optional<bool> ok() {
    std::lock_guard<std::mutex> l(noteM_);
    return ok_;
  }

  // Whether a file (its path relative to the folder) is part of the state.
  static bool kept(const std::string& rel, const std::string& today = std::format("{:%F}", std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()))) {
    std::string f = rel;
    std::replace(f.begin(), f.end(), '\\', '/');
    if (f == "history.jsonl" || f == "fills.json" || f == "buys-on" || f == "buys-off-markets") return true;
    // each book's state (the multi-day book's holds-, weekly momentum's momentum-, the last half-hour's late-<MARKET>.json;
    // 21 Dec: momentum's and the last half-hour's were not kept, lost at every run's start) and the models
    const bool json = f.size() > 5 && f.compare(f.size() - 5, 5, ".json") == 0;
    if (f.find('/') == std::string::npos && ((json && (f.rfind("holds-", 0) == 0 || f.rfind("momentum-", 0) == 0 || f.rfind("late-", 0) == 0)) || f.rfind("model-", 0) == 0))
      return true;
    if (f.rfind("state/", 0) == 0) {
      std::vector<std::string> p;
      std::size_t a = 0;
      for (std::size_t b; (b = f.find('/', a)) != std::string::npos; a = b + 1) p.push_back(f.substr(a, b - a));
      p.push_back(f.substr(a));
      if (p.size() != 3) return false;
      try {
        return parseDay(p[1]) >= parseDay(minusDays(today, 7));
      } catch (...) {
        return false;
      }
    }
    return false;
  }

  // The state as one JSON document: {version, at, bridge, files: {relative path: content}}.
  std::string snapshot() {
    namespace fs = std::filesystem;
    ojson files = ojson::object();
    if (fs::is_directory(dir)) {
      std::vector<fs::path> all;
      for (auto it = fs::recursive_directory_iterator(dir); it != fs::recursive_directory_iterator(); ++it) {
        if (it.depth() >= 2) it.disable_recursion_pending();  // three levels, as Files.walk(DIR, 3)
        if (it->is_regular_file()) all.push_back(it->path());
      }
      std::sort(all.begin(), all.end());
      for (const auto& p : all) {
        const std::string rel = fs::relative(p, dir).generic_string();
        if (kept(rel)) files[rel] = csv::slurp(p.string());
      }
    }
    ojson doc{{"version", 1}, {"at", isoNow()}, {"bridge", env("BRIDGE_VERSION", "unknown")}, {"files", files}};
    return doc.dump();
  }

  // Uploads the state when it changed since the last upload; a failure keeps it to upload again.
  void upload() {
    if (!on || store::token().empty() || !dirty || held) return;
    std::lock_guard<std::mutex> l(lock);
    dirty = false;
    try {
      const std::string s = snapshot();
      store::put(PATH, s, "bridge state " + stamp());
      setNote(true, "uploaded " + stamp() + " (" + std::to_string(s.size() / 1024) + " kB)");
    } catch (const std::exception& e) {
      dirty = true;
      setNote(false, std::string("upload failed (") + e.what() + "): tried again in a minute");
      std::cerr << "bridge: state mirror: " << note() << std::endl;
    }
  }

  bool emptyHere() {
    namespace fs = std::filesystem;
    if (fs::exists(dir / "history.jsonl") || fs::is_directory(dir / "state")) return false;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
      if (e.path().filename().string().rfind("holds-", 0) == 0) return false;
    return true;
  }

  // At start: an empty history folder is restored from the store's copy (never over files already here).
  std::string restore() {
    if (!on || store::token().empty()) return "off";
    if (!emptyHere()) return "the history folder has the state: kept";
    try {
      const auto body = store::get(PATH);
      if (!body) return "no copy in the store yet";
      return apply(*body);
    } catch (const std::exception& e) {
      return std::string("not restored: ") + e.what();
    }
  }

  // Writes a snapshot's files here (only the kept kinds, never outside the folder).
  std::string apply(const std::string& snapshot) {
    namespace fs = std::filesystem;
    const ojson doc = ojson::parse(snapshot);
    if (!doc.contains("files") || !doc["files"].is_object() || doc["files"].empty()) return "the store's copy is empty (a reset): nothing restored";
    int n = 0;
    for (const auto& [k, v] : doc["files"].items()) {
      const fs::path rel = fs::path(k).lexically_normal();
      if (rel.is_absolute() || rel.empty() || *rel.begin() == ".." || !kept(rel.generic_string())) continue;
      const fs::path out = dir / rel;
      fs::create_directories(out.parent_path());
      std::ofstream f(out, std::ios::binary | std::ios::trunc);
      f << (v.is_string() ? v.get<std::string>() : v.dump());
      ++n;
    }
    const auto at = doc.contains("at") ? (doc["at"].is_string() ? doc["at"].get<std::string>() : doc["at"].dump()) : "null";
    return "restored " + std::to_string(n) + " files from the store's copy of " + at;
  }

  // Archives the state here (into archive-<time>/; IBKR's bars stay) and empties the store's copy.
  // `put`: the store's write (the checks' stand-in; else GitHub when the mirror is on).
  std::string reset(const std::function<void(const std::string&, const std::string&)>& put = {}) {
    namespace fs = std::filesystem;
    int n = 0;
    fs::path archive;
    std::string kept;
    {
      std::lock_guard<std::mutex> l(lock);
      const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
      const std::string at = std::format("{:%Y%m%d-%H%M%S}", now);
      archive = dir / ("archive-" + at);
      // the state being reset, kept in the store first: a reset loses nothing (refused when it cannot be kept)
      if (put || (on && !store::token().empty())) {
        const std::string path = "bridge/archive/" + at + ".json";
        try {
          if (put) put(path, snapshot());
          else store::put(path, snapshot(), "bridge state archived at a reset " + at);
        } catch (const std::exception& e) {
          throw std::runtime_error(std::string("reset refused: the state could not be archived in the store first (") + e.what() + ")");
        }
        kept = "the state archived in the store (" + path + "); ";
      }
      fs::create_directories(archive);
      std::vector<fs::path> move;
      for (const auto& e : fs::directory_iterator(dir)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("archive-", 0) == 0 || name.rfind("ibkr-", 0) == 0 || e.path() == archive) continue;
        move.push_back(e.path());
      }
      for (const auto& p : move) fs::rename(p, archive / p.filename()), ++n;
      held = false;  // a reset is meant to replace the store's copy
      dirty = true;
    }
    upload();
    const std::string s = !on || store::token().empty() ? "no copy in the store (mirror off or no EOD_TOKEN)"
                          : ok().value_or(false) && !dirty ? "the store's copy is now empty (" + note() + ")"
                                                           : "the store's copy NOT emptied yet (" + note() + ")";
    return kept + "archived " + std::to_string(n) + " entries in " + fs::relative(archive, dir).generic_string() + "; " + s;
  }

  // After the restore: uploads every minute (held when the restore failed).
  void start(const std::string& restored) {
    held = restored.rfind("not restored", 0) == 0;
    if (held) setNote(std::nullopt, "uploads held: the store's copy was not restored at start (" + restored + "); restart the bridge when GitHub answers");
    else dirty = true;  // the state as found at start, uploaded within a minute
    std::thread([this] {
      for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        upload();
        uploadFiles(false);
      }
    }).detach();
  }

 private:
  std::mutex noteM_;
  std::string note_ = "not uploaded yet";
  std::optional<bool> ok_;
  std::mutex filesM_;
  std::map<std::string, std::filesystem::path> files_;
  std::map<std::string, std::chrono::steady_clock::time_point> sent_;
  std::set<std::string> waiting_;
  std::string filesNote_;
  void setNote(std::optional<bool> ok, const std::string& n) {
    std::lock_guard<std::mutex> l(noteM_);
    ok_ = ok;
    note_ = n;
  }
  static std::string stamp() { return std::format("{:%Y-%m-%d %H:%M} UTC", std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now())); }
  static std::string isoNow() { return std::format("{:%Y-%m-%dT%H:%M:%S}Z", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())); }
};

}  // namespace bridge
