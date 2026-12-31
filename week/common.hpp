// What the replays share (week/, fund/, news/): files, lines and numbers, days, and work spread over the processors.
#pragma once

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace common {

inline std::string read(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) throw std::runtime_error("cannot read " + p.string());
  std::string s(std::filesystem::file_size(p), 0);
  f.read(s.data(), static_cast<std::streamsize>(s.size()));
  s.resize(static_cast<std::size_t>(f.gcount()));
  return s;
}
inline void write(const std::filesystem::path& p, const std::string& s) {
  std::ofstream f(p, std::ios::binary);
  f << s;
  if (!f.flush()) throw std::runtime_error("cannot write " + p.string());
}
// A folder's files that end so, in the order of their names.
inline std::vector<std::filesystem::path> files(const std::filesystem::path& dir, const std::string& end) {
  std::vector<std::filesystem::path> r;
  for (const auto& e : std::filesystem::directory_iterator(dir))
    if (e.path().filename().string().ends_with(end)) r.push_back(e.path());
  std::sort(r.begin(), r.end());
  return r;
}

inline std::vector<std::string_view> split(std::string_view s, char at) {
  std::vector<std::string_view> r;
  for (std::size_t i = 0;;) {
    const std::size_t j = s.find(at, i);
    r.push_back(s.substr(i, j == s.npos ? s.npos : j - i));
    if (j == s.npos) return r;
    i = j + 1;
  }
}
// Its lines, without their ends; none after the last end.
inline std::vector<std::string_view> lines(std::string_view s) {
  auto r = split(s, '\n');
  if (r.back().empty()) r.pop_back();
  for (auto& l : r)
    if (l.ends_with('\r')) l.remove_suffix(1);
  return r;
}
inline std::string trim(std::string_view s) {
  const auto a = s.find_first_not_of(" \t\r\n");
  return a == s.npos ? "" : std::string(s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1));
}
inline std::string lower(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  return s;
}
inline std::string replaced(std::string s, std::string_view a, std::string_view b) {
  for (std::size_t i = 0; (i = s.find(a, i)) != s.npos; i += b.size()) s.replace(i, a.size(), b);
  return s;
}
// The whole text as a number, or none.
template <class T = double>
std::optional<T> number(std::string_view s) {
  T x{};
  const auto [end, wrong] = std::from_chars(s.data(), s.data() + s.size(), x);
  if (wrong != std::errc() || end != s.data() + s.size() || s.empty()) return std::nullopt;
  return x;
}

inline std::string fixed(double x, int places) {
  char b[64];
  std::snprintf(b, sizeof b, "%.*f", places, x);
  return std::string_view(b).find_first_of("123456789n") == std::string_view::npos && b[0] == '-' ? b + 1 : b;  // no "-0.0"
}
inline std::string percent(double x, int places = 2) { return (x >= 0 ? "+" : "") + fixed(100 * x, places) + "%"; }
inline std::string left(std::string s, std::size_t n) { return s.size() < n ? s + std::string(n - s.size(), ' ') : s; }
inline std::string right(const std::string& s, std::size_t n) { return s.size() < n ? std::string(n - s.size(), ' ') + s : s; }

// ---- days since 1970
inline int dayOf(int y, int m, int d) {
  using namespace std::chrono;
  return static_cast<int>(sys_days{year{y} / m / d}.time_since_epoch().count());
}
inline int dayOf(std::string_view s) {
  const auto p = split(s, '-');
  const auto part = [&](std::size_t i) {
    const auto x = i < p.size() ? number<int>(p[i]) : std::nullopt;
    if (!x) throw std::runtime_error("not a day: " + std::string(s));
    return *x;
  };
  return dayOf(part(0), part(1), part(2));
}
inline std::chrono::year_month_day dateOf(int day) { return std::chrono::sys_days{std::chrono::days{day}}; }
inline std::string iso(int day) {
  const auto d = dateOf(day);
  char b[32];
  std::snprintf(b, sizeof b, "%04d-%02u-%02u", static_cast<int>(d.year()), static_cast<unsigned>(d.month()), static_cast<unsigned>(d.day()));
  return b;
}
inline int weekday(int day) { return (day + 3) % 7; }  // Monday 0
inline int weekOf(int day) { return (day + 3) / 7; }

// ---- f(0) .. f(n - 1), four at a time where there are more than `few`; an error of theirs is thrown here
template <class F>
auto each(std::size_t n, F f, std::size_t few = 64) {
  std::vector<std::decay_t<decltype(f(std::size_t{0}))>> r(n);
  const std::size_t step = n > 256 ? 16 : 1;
  std::atomic<std::size_t> next{0};
  std::exception_ptr wrong[4];
  const auto work = [&](int t) {
    try {
      for (std::size_t i; (i = next.fetch_add(step)) < n;)
        for (std::size_t k = i; k < std::min(n, i + step); ++k) r[k] = f(k);
    } catch (...) {
      wrong[t] = std::current_exception();
    }
  };
  {
    std::vector<std::jthread> ts;
    for (int t = 1; t < 4 && n > few; ++t) ts.emplace_back(work, t);
    work(0);
  }
  for (const auto& w : wrong)
    if (w) std::rethrow_exception(w);
  return r;
}

// ---- the checks' own: stops at the first mistake
inline void expect(bool ok, const std::string& what) {
  if (!ok) throw std::runtime_error("FAILED: " + what);
}
template <class F>
int run(F f) {
  try {
    return f();
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}

}  // namespace common
