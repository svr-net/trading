// The bridge's state kept in the private store too (svr-net/eod: bridge/state.json), so the NAS folder is disposable:
// the Java bridge's Mirror. The order history (history.jsonl), each multi-day book's positions and stops
// (holds-<MARKET>.json), the buying switch (buys-on), the model checks (model-*) and the step marks of the last 7 days
// (state/). Uploaded within a minute of any change; at start an empty history folder is restored from it. A reset
// archives the folder and writes an empty state, so a reset is never undone by a restore. A failed restore holds every
// upload (the state here would be younger than the store's copy and would overwrite it).
#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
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

  explicit Mirror(std::filesystem::path d = book::historyDir()) : dir(std::move(d)), on(env("STATE_MIRROR", "1") != "0") {}

  void changed() { dirty = true; }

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
    if (f == "history.jsonl" || f == "buys-on") return true;
    if (f.find('/') == std::string::npos && ((f.rfind("holds-", 0) == 0 && f.size() > 5 && f.compare(f.size() - 5, 5, ".json") == 0) || f.rfind("model-", 0) == 0))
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
  std::string reset() {
    namespace fs = std::filesystem;
    int n = 0;
    fs::path archive;
    {
      std::lock_guard<std::mutex> l(lock);
      const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
      archive = dir / std::format("archive-{:%Y%m%d-%H%M%S}", now);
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
    return "archived " + std::to_string(n) + " entries in " + fs::relative(archive, dir).generic_string() + "; " + s;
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
      }
    }).detach();
  }

 private:
  std::mutex noteM_;
  std::string note_ = "not uploaded yet";
  std::optional<bool> ok_;
  void setNote(std::optional<bool> ok, const std::string& n) {
    std::lock_guard<std::mutex> l(noteM_);
    ok_ = ok;
    note_ = n;
  }
  static std::string stamp() { return std::format("{:%Y-%m-%d %H:%M} UTC", std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now())); }
  static std::string isoNow() { return std::format("{:%Y-%m-%dT%H:%M:%S}Z", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())); }
};

}  // namespace bridge
