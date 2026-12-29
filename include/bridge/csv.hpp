// CSV as Python's csv module reads and writes it (quotes where needed, rows ended by CRLF).
#pragma once

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace bridge {

using Row = std::vector<std::string>;

// An environment variable, or the fallback when it is not set or empty.
inline std::string env(const char* name, const std::string& fallback = "") {
  const char* v = std::getenv(name);
  return v && *v ? std::string(v) : fallback;
}
// The bridge's own folder (its state and history, mirrored to the store).
inline std::string historyDir() { return env("HISTORY_DIR", env("ORDERS_DIR", "/tmp/ofm-orders")); }

namespace csv {

// One cell, quoted when it holds a comma or a quote (Recordings.csv).
inline std::string cell(const std::string& s) {
  if (s.find(',') == std::string::npos && s.find('"') == std::string::npos) return s;
  std::string q = "\"";
  for (char c : s) q += c == '"' ? std::string("\"\"") : std::string(1, c);
  return q + "\"";
}

// One row without its line end, quoted where needed.
inline std::string line(const Row& r) {
  std::string b;
  for (std::size_t i = 0; i < r.size(); ++i) b += (i ? "," : "") + cell(r[i]);
  return b;
}

// Rows from CSV text (quoted cells, CRLF, LF or CR line ends; blank lines skipped).
inline std::vector<Row> parse(const std::string& t) {
  std::vector<Row> rows;
  Row row;
  std::string c;
  bool quoted = false, any = false;
  for (std::size_t i = 0; i < t.size(); ++i) {
    const char ch = t[i];
    any = true;
    if (quoted) {
      if (ch == '"') {
        if (i + 1 < t.size() && t[i + 1] == '"') c += '"', ++i;
        else quoted = false;
      } else c += ch;
    } else if (ch == '"') {
      quoted = true;
    } else if (ch == ',') {
      row.push_back(c), c.clear();
    } else if (ch == '\n' || ch == '\r') {
      if (ch == '\r' && i + 1 < t.size() && t[i + 1] == '\n') ++i;
      row.push_back(c), c.clear();
      if (!(row.size() == 1 && row[0].empty())) rows.push_back(row);
      row.clear();
      any = false;
    } else c += ch;
  }
  if (any) row.push_back(c), rows.push_back(row);
  return rows;
}

inline std::string text(const std::vector<Row>& rows) {
  std::string o;
  for (const auto& r : rows) o += line(r) + "\r\n";
  return o;
}

inline std::string slurp(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot read " + path);
  std::ostringstream s;
  s << f.rdbuf();
  return s.str();
}

// The file replaced whole: written beside it under a name of its own (two steps can write the same file), then renamed.
inline void writeAtomic(const std::filesystem::path& p, const std::string& data) {
  std::filesystem::create_directories(p.parent_path());
  const std::filesystem::path tmp = std::format("{}.{:08x}.tmp", p.string(), std::random_device{}());
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << data;
    f.close();
    if (!f) throw std::runtime_error("cannot write " + tmp.string() + " (the folder's owner or the disk)");
  }
  std::filesystem::rename(tmp, p);
}

inline std::vector<Row> read(const std::string& path) { return parse(slurp(path)); }

inline void write(const std::string& path, const std::vector<Row>& rows) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) throw std::runtime_error("cannot write " + path);
  f << text(rows);
}

}  // namespace csv
}  // namespace bridge
