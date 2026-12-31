// What a headline says of the share it is filed under, from the facts svr-net/synaptic reads in it, and when it may be acted
// on. Written down before a headline was read (docs/edges.md): six stems, no list of words to tune. Nothing here reads a
// file, a clock or a price of its own.
#pragma once

#include <initializer_list>

#include "../week/common.hpp"

namespace news {

using common::split;

// One fact: who, whether it is said outright (not denied, nor only held possible), what is done ("raise", or with its
// preposition "raise to"), and to what.
struct Fact {
  std::string subject;
  bool sure;
  std::string kind, object;
};

struct Said {
  enum Of { Nothing, Good, Bad } of = Nothing;
  std::string why;
  bool operator==(const Said&) const = default;
};

inline bool begins(const std::string& words, std::string_view stem) {
  for (const auto w : split(words, ' '))
    if (w.starts_with(stem)) return true;
  return false;
}
inline bool any(const std::string& words, std::initializer_list<const char*> stems) {
  for (const char* s : stems)
    if (begins(words, s)) return true;
  return false;
}

// A company's word on its own future; what it is measured against.
inline bool forward(const std::string& name) { return any(name, {"guidance", "outlook", "forecast"}); }
inline bool measured(const std::string& name) { return any(name, {"consensus", "estimate", "prior"}); }

// One fact by itself.
inline Said told(const Fact& f) {
  if (!f.sure) return {};
  if (begins(f.kind, "upgrad")) return {Said::Good, "upgraded"};
  if (begins(f.kind, "downgrad")) return {Said::Bad, "downgraded"};
  const bool placed = f.kind.find(' ') != f.kind.npos;  // "raise to", "guide above"
  // "Micron raises guidance"; "Micron guidance raised to ..."; not "the target is raised on its guidance"
  if (placed ? forward(f.subject) : forward(f.object)) {
    if (begins(f.kind, "raise")) return {Said::Good, "guidance raised"};
    if (begins(f.kind, "lower")) return {Said::Bad, "guidance lowered"};
  }
  if (begins(f.kind, "guide") && measured(f.object)) {
    if (f.kind.ends_with(" above")) return {Said::Good, "guidance raised"};
    if (f.kind.ends_with(" below")) return {Said::Bad, "guidance lowered"};
  }
  return {};
}

// A headline's facts together: good and bad at once is neither, and so is one filed under many shares (a market column).
inline Said said(const std::vector<Fact>& facts, int shares) {
  if (shares > 3) return {};
  Said good, bad;
  for (const Fact& f : facts) {
    const Said s = told(f);
    if (s.of == Said::Good) good = s;
    if (s.of == Said::Bad) bad = s;
  }
  return good.of && bad.of ? Said{} : good.of ? good : bad;
}

// ---- an analyst's price target
// The figure after "target" (or "tgt", "PT"), and the one it was before, where the headline gives it (0: it does not).
struct Target {
  double now = 0, old = 0;
  bool operator==(const Target&) const = default;
};

// "1,175.50", "$175;", "60.00/Share"
inline std::optional<double> figure(std::string_view w) {
  std::string s = common::replaced(common::replaced(std::string(w.substr(0, w.find('/'))), ",", ""), "$", "");
  while (!s.empty() && (s.back() == '.' || s.back() == ';' || s.back() == ')')) s.pop_back();
  const auto x = common::number(s);
  return x && *x > 0 ? x : std::nullopt;
}

inline std::optional<Target> targetIn(const std::string& headline) {
  const std::string low = common::lower(headline);
  std::vector<std::string_view> ws = split(low, ' ');
  std::erase(ws, "");
  Target t;
  int near = 0;
  for (std::size_t i = 0; i < ws.size(); ++i) {
    if (ws[i].starts_with("target") || ws[i].starts_with("tgt") || ws[i] == "pt") {
      t = {}, near = 8;
      continue;
    }
    if (--near <= 0) continue;
    if (const auto x = figure(ws[i])) {
      if (ws[i - 1] == "from") t.old = *x;
      else if (t.now == 0) t.now = *x;
    }
    if (ws[i].ends_with(';') || ws[i].ends_with('.')) near = 0;
  }
  return t.now == 0 ? std::nullopt : std::optional(t);
}

// What an analyst does to a share, and a name that may be an analyst's: the target raised, the coverage started are not.
inline bool byAnalyst(const Fact& f) { return f.sure && any(f.kind, {"upgrad", "downgrad", "reiterat", "initiat", "maintain", "raise", "lower", "cut"}); }
inline bool aName(const std::string& s) { return !s.empty() && !any(s, {"target", "tgt", "pt", "coverage", "rating"}); }

// The book a change of target goes in ("": none; beyond 60% it is a split or a slip).
inline std::string bookOf(const Target& t) {
  if (t.old <= 0) return "";
  const double change = t.now / t.old - 1;
  if (change == 0 || std::abs(change) > 0.6) return "";
  if (change >= 0.0999) return "up 10% or more";
  if (change <= -0.0999) return "down 10% or more";
  return change > 0 ? "up less" : "down less";
}

// ---- the text a headline is read as
// Only held possible, or asked.
inline bool doubtful(const std::string& headline) {
  if (headline.ends_with('?')) return true;
  const std::string low = common::lower(headline);
  for (const auto w : split(low, ' '))
    for (const char* d : {"may", "might", "could", "would", "should", "can", "if", "whether", "likely"})
      if (w == d) return true;
  return false;
}

// A word whose full stop ends no sentence: "B. Riley", "J.P. Morgan", "Apple Inc. raises".
inline bool shortened(const std::string& w) {
  if (w.size() < 2 || w.back() != '.') return false;
  bool letters = true;
  for (std::size_t i = 0; i < w.size(); ++i) letters = letters && (i % 2 ? w[i] == '.' : w[i] >= 'A' && w[i] <= 'Z');
  for (const char* s : {"Inc.", "Corp.", "Co.", "Cos.", "Ltd.", "Mr.", "Ms.", "Dr.", "St.", "vs."}) letters = letters || w == s;
  return letters;
}

// As synaptic reads it best, nothing said changed: IBKR's marks before it off ("{A:800015:L:en:K:n/a:C:0.97}!Micron raises
// ..."), "won't" as "will not", an abbreviation without its stops, and a rating a name, not what one does ("upgraded to Buy").
inline std::string plain(const std::string& headline) {
  std::string s = common::trim(headline);
  while (s.starts_with('{')) {
    const auto i = s.find('}');
    if (i == s.npos) return "";
    s = common::trim(s.substr(i + 1));
  }
  while (s.starts_with('!') || s.starts_with('*')) s = common::trim(s.substr(1));
  s = common::replaced(common::replaced(s, "$", ""), "\u2019", "'");
  const std::string low = common::lower(s);
  bool analyst = false;
  for (const char* stem : {"upgrad", "downgrad", "initiat", "reiterat", "maintain", "resum", "cut"}) analyst = analyst || begins(low, stem);
  std::string out, before;
  for (const auto v : split(s, ' ')) {
    std::string w(v);
    if (w.empty()) continue;
    if (shortened(w)) std::erase(w, '.');
    std::string l = common::lower(w);
    if (l == "cannot" || l == "can't") w = "can not";
    else if (l == "won't") w = "will not";
    else if (l.ends_with("n't")) w = w.substr(0, w.size() - 3) + " not";
    std::string end;
    while (!w.empty() && (w.back() == ';' || w.back() == ',' || w.back() == '.')) end = w.back() + end, w.pop_back();
    l = common::lower(w);
    if (analyst && (l == "buy" || l == "hold" || l == "sell") && (before == "to" || before == "from" || before == "at" || before == "with" || before == "a" || before == "strong")) w += "-rating";
    before = l;
    out += (out.empty() ? "" : " ") + w + end;
  }
  if (out.empty() || out.ends_with('.') || out.ends_with('?') || out.ends_with('!')) return out;
  return out + ".";
}

// ---- when
// New York's clock: the day (since 1970) and the minute of it. Summer time from March's second Sunday to November's first, 2:00.
struct Clock {
  int day, minute;
};

// The day of the n-th Sunday from the first of a month on.
inline int sunday(int from, int n) { return from + (10 - from % 7) % 7 + 7 * (n - 1); }

inline Clock newYork(long long unix) {
  const int year = static_cast<int>(common::dateOf(static_cast<int>(unix / 86400)).year());
  const long long spring = sunday(common::dayOf(year, 3, 1), 2) * 86400LL + 7 * 3600, autumn = sunday(common::dayOf(year, 11, 1), 1) * 86400LL + 6 * 3600;
  const long long at = unix - (unix >= spring && unix < autumn ? 4 : 5) * 3600;
  return {static_cast<int>(at / 86400), static_cast<int>(at % 86400 / 60)};
}

// The minute of the session to buy at: `wait` minutes after the headline, or after the open for one out of hours (none: the
// session closes before that, so the next one's turn).
inline std::optional<int> buyMinute(int minute, int wait, int opens, int closes) {
  const int at = std::max(minute, opens) + wait;
  return at + 5 >= closes ? std::nullopt : std::optional(at);
}

}  // namespace news
