// The private store (svr-net/eod) through GitHub's contents API with EOD_TOKEN: the Java bridge's Store, on libcurl.
// Reads go through a disk cache (ORDERS_DIR/store/<path>, GitHub's ETag beside it): an unchanged file is a 304 and the
// cached copy is used; when GitHub does not answer, the last good copy (stale, and said so); a 404 removes the copy.
// IBKR's daily bars are kept one file a month (ibkr/MARKET/daily/yyyy-mm.csv) so an upload stays small (23-28 Nov).
#pragma once

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "bridge/csv.hpp"

namespace bridge::store {

namespace fs = std::filesystem;

// An HTTP error from GitHub: its code, with GitHub's reason when it gave one.
struct Http : std::runtime_error {
  int code;
  Http(int c, const std::string& why = "") : std::runtime_error("HTTP Error " + std::to_string(c) + (why.empty() ? "" : ": " + why)), code(c) {}
};

// A store read: the bytes (none: not in the store) and whether they are the cached copy GitHub could not refresh.
struct Read {
  std::optional<std::string> body;
  bool stale = false;
  std::string note;
};

inline std::string token() { return env("EOD_TOKEN", env("EOD_READ_TOKEN")); }
// STORE_API: another API root (the checks' stand-in GitHub).
inline const std::string API = env("STORE_API", "https://api.github.com");
inline const std::string BASE = API + "/repos/svr-net/eod/contents/";
inline std::string cacheRoot() { return env("ORDERS_DIR", "/tmp/ofm-orders"); }
inline std::string& lastStale() {
  static std::string s;
  return s;
}

// --- HTTP
struct Response {
  long code = 0;
  std::string body, etag, error;  // error: the transfer failed (no answer)
};

inline Response request(const std::string& method, const std::string& url, const std::string& accept, int seconds, const std::string& etag = "",
                        const std::string* send = nullptr) {
  static std::once_flag once;
  std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
  Response r;
  CURL* c = curl_easy_init();
  if (!c) return r.error = "curl_easy_init", r;
  curl_slist* h = nullptr;
  h = curl_slist_append(h, ("Authorization: Bearer " + token()).c_str());
  h = curl_slist_append(h, ("Accept: " + accept).c_str());
  h = curl_slist_append(h, "Cache-Control: no-cache");
  if (!etag.empty()) h = curl_slist_append(h, ("If-None-Match: " + etag).c_str());
  if (send) h = curl_slist_append(h, "Content-Type: application/json");
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "ofm-bridge");
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, long(seconds));
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method.c_str());
  if (send) {
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, send->data());
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(send->size()));
  }
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](char* p, size_t s, size_t n, void* u) {
    static_cast<std::string*>(u)->append(p, s * n);
    return s * n;
  });
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, +[](char* p, size_t s, size_t n, void* u) {
    std::string l(p, s * n);
    if (l.size() > 5 && (l.compare(0, 5, "ETag:") == 0 || l.compare(0, 5, "etag:") == 0)) {
      l = l.substr(5);
      l.erase(0, l.find_first_not_of(" \t"));
      l.erase(l.find_last_not_of(" \t\r\n") + 1);
      *static_cast<std::string*>(u) = l;
    }
    return s * n;
  });
  curl_easy_setopt(c, CURLOPT_HEADERDATA, &r.etag);
  const CURLcode e = curl_easy_perform(c);
  if (e != CURLE_OK) r.error = curl_easy_strerror(e);
  else curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.code);
  curl_slist_free_all(h);
  curl_easy_cleanup(c);
  return r;
}

// GitHub's reason with an error (its JSON "message", a few words).
inline std::string why(const Response& r) {
  std::string s = r.body;
  try {
    const auto j = nlohmann::json::parse(r.body);
    if (j.contains("message")) s = j["message"].get<std::string>();
  } catch (...) {
  }
  return s.size() > 120 ? s.substr(0, 120) : s;
}

inline std::string base64(const std::string& in) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  o.reserve((in.size() + 2) / 3 * 4);
  std::size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const unsigned v = (unsigned char)in[i] << 16 | (unsigned char)in[i + 1] << 8 | (unsigned char)in[i + 2];
    o += t[v >> 18], o += t[v >> 12 & 63], o += t[v >> 6 & 63], o += t[v & 63];
  }
  if (i + 1 == in.size()) {
    const unsigned v = (unsigned char)in[i] << 16;
    o += t[v >> 18], o += t[v >> 12 & 63], o += "==";
  } else if (i + 2 == in.size()) {
    const unsigned v = (unsigned char)in[i] << 16 | (unsigned char)in[i + 1] << 8;
    o += t[v >> 18], o += t[v >> 12 & 63], o += t[v >> 6 & 63], o += '=';
  }
  return o;
}

// --- the disk cache
inline fs::path cacheFile(std::string path) {
  for (std::size_t p; (p = path.find("..")) != std::string::npos;) path.replace(p, 2, "_");
  return fs::path(cacheRoot()) / "store" / path;
}
inline std::string fileText(const fs::path& p) { return csv::slurp(p.string()); }
inline void writeAtomic(const fs::path& p, const std::string& data) {
  fs::create_directories(p.parent_path());
  const fs::path tmp = p.string() + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << data;
  }
  fs::rename(tmp, p);
}

inline std::mutex& lockOf(const std::string& path) {
  static std::mutex m;
  static std::map<std::string, std::unique_ptr<std::mutex>> locks;
  std::lock_guard<std::mutex> l(m);
  auto& x = locks[path];
  if (!x) x = std::make_unique<std::mutex>();
  return *x;
}

inline Read staleRead(const std::string& path, const fs::path& file, const std::string& why) {
  const auto now = std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now());
  lastStale() = path + ": " + why + " at " + std::format("{:%Y-%m-%d %H:%M} UTC", now);
  std::cerr << "bridge: store " << path << ": " << why << "; the cached copy is used" << std::endl;
  return {fileText(file), true, why};
}

// One file of the store through the disk cache.
inline Read read(const std::string& path) {
  const fs::path file = cacheFile(path), tag = file.string() + ".etag";
  std::lock_guard<std::mutex> l(lockOf(path));
  const bool have = fs::exists(file);
  std::string etag;
  if (have && fs::exists(tag)) {
    etag = fileText(tag);
    etag.erase(etag.find_last_not_of(" \t\r\n") + 1);
  }
  const Response r = request("GET", BASE + path, "application/vnd.github.raw", 60, etag);
  if (!r.error.empty()) {
    if (have) return staleRead(path, file, "GitHub not reachable (" + r.error + ")");
    throw std::runtime_error("store " + path + ": " + r.error);
  }
  if (r.code == 304 && have) return {fileText(file), false, ""};
  if (r.code == 404) {
    fs::remove(file), fs::remove(tag);
    return {};
  }
  if (r.code == 401 || r.code == 403) throw Http(int(r.code));  // the token: never hidden behind a cached copy
  if (r.code != 200) {
    if (have) return staleRead(path, file, "GitHub answered " + std::to_string(r.code));
    throw Http(int(r.code));
  }
  writeAtomic(file, r.body);
  if (!r.etag.empty()) writeAtomic(tag, r.etag);
  else fs::remove(tag);
  return {r.body, false, ""};
}

inline std::optional<std::string> get(const std::string& path) { return read(path).body; }

// Writes one file: up to 10 minutes for a large one; a timeout, a conflict, a 5xx or a 401 tried again with the newest sha.
inline void put(const std::string& path, const std::string& data, const std::string& message,
                const std::function<void(int)>& wait = [](int s) { std::this_thread::sleep_for(std::chrono::seconds(s)); }) {
  const std::string content = base64(data);
  std::string last;
  for (int attempt = 0; attempt < 3; ++attempt) {
    try {
      const Response g = request("GET", BASE + path, "application/vnd.github+json", 60);
      if (!g.error.empty()) throw std::runtime_error(g.error);
      std::string sha;
      if (g.code == 200) {
        const auto j = nlohmann::json::parse(g.body);
        if (j.contains("sha") && j["sha"].is_string()) sha = j["sha"];
      } else if (g.code != 404) {
        throw Http(int(g.code), why(g));
      }
      nlohmann::ordered_json body{{"message", message}, {"content", content}};
      if (!sha.empty()) body["sha"] = sha;
      const std::string send = body.dump();
      const Response p = request("PUT", BASE + path, "application/vnd.github+json", std::max<int>(60, 60 + int(content.size() / 25000)), "", &send);
      if (!p.error.empty()) throw std::runtime_error(p.error);
      if (p.code == 200 || p.code == 201) return;
      throw Http(int(p.code), why(p));
    } catch (const Http& e) {
      if (!(e.code == 401 || e.code == 409 || e.code == 422 || e.code >= 500) || attempt == 2) throw;
      last = e.what();
    } catch (const nlohmann::json::exception&) {
      throw;
    } catch (const std::runtime_error& e) {
      if (attempt == 2) throw;
      last = e.what();
    }
    wait(10 * (attempt + 1));
  }
  throw std::runtime_error(last);
}

// Whether the token reads svr-net/eod and may write it.
inline bool canPush() {
  const Response r = request("GET", API + "/repos/svr-net/eod", "application/vnd.github+json", 15);
  if (!r.error.empty()) throw std::runtime_error(r.error);
  if (r.code != 200) throw Http(int(r.code));
  const auto j = nlohmann::json::parse(r.body);
  return j.contains("permissions") && j["permissions"].value("push", false);
}

// The names in a store folder, sorted (empty when it is not there).
inline std::vector<std::string> list(const std::string& dir) {
  const Response r = request("GET", BASE + dir, "application/vnd.github+json", 60);
  if (!r.error.empty()) throw std::runtime_error(r.error);
  if (r.code == 404) return {};
  if (r.code != 200) throw Http(int(r.code), why(r));
  std::vector<std::string> out;
  const auto j = nlohmann::json::parse(r.body);
  if (j.is_array())
    for (const auto& x : j)
      if (x.is_object() && x.contains("name") && x["name"].is_string()) out.push_back(x["name"]);
  std::sort(out.begin(), out.end());
  return out;
}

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

// IBKR's daily bars of a market to the store, one file a month; only the months whose rows changed are written.
inline int putDailyByMonth(const std::string& market, const std::vector<Row>& rows, const std::string& message) {
  int wrote = 0;
  for (const auto& [month, data] : byMonth(rows)) {
    const std::string path = "ibkr/" + market + "/daily/" + month + ".csv";
    const auto was = get(path);
    if (was && *was == data) continue;
    put(path, data, message + " " + month);
    ++wrote;
  }
  return wrote;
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
