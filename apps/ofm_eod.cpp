// ofm_eod: the store tools, in C++. The store is the clone of the private svr-net/eod at data/eoddata (EOD_STORE), kept
// and pushed through libgit2; the scans read IBKR's bars from it (ibkr/<MARKET>/daily) and the series kept there.
//
//   ofm_eod sync     [--dir data/eoddata] [--url https://github.com/svr-net/eod.git]   the clone up to date (libgit2)
//   ofm_eod push     [--dir data/eoddata] --message M                                   the run's new data committed and pushed
//   ofm_eod series   --symbols EX:CODE,... [--out data/futures.csv]                     series from the store (the exchange rates)
//   ofm_eod market   --list tools/eoddata/index.txt --out data/stocks.csv [--years 9] [--inverse]
//                    a market of named series from the store, each from the first of its exchanges with bars (INDEX, FOREX)
//   ofm_eod aim      [tools/eoddata/aim.txt] [--cache data/eoddata/lists/aim.txt] [--refresh]
//                    the AIM shares (no stamp duty) from stockanalysis.com, once a day (kept in the store)
#include <zlib.h>

#include <iostream>
#include <map>
#include <regex>
#include <set>

#include "eod/common.hpp"
#include "eod/git.hpp"
#include "eod/http.hpp"
#include "eod/store.hpp"

using namespace eod;
using store::Bar;
using store::Bars;

namespace {

[[noreturn]] void die(const std::string& why, int code = 2) {
  std::cerr << "ofm_eod: " << why << "\n";
  std::exit(code);
}


// ------------------------------------------------------------------ sync, push (libgit2)

int cmdSync(const std::vector<std::string>& a) {
  const std::string dir = opt(a, "dir", "data/eoddata"), url = opt(a, "url", "https://github.com/svr-net/eod.git");
  std::cout << "EOD store: " << git::sync(dir, url) << "\n";
  return 0;
}

int cmdPush(const std::vector<std::string>& a) {
  const std::string dir = opt(a, "dir", "data/eoddata"), msg = opt(a, "message", "data " + today());
  std::cout << "EOD store: " << git::push(dir, msg) << "\n";
  return 0;
}

// ------------------------------------------------------------------ series (was fetch_series.mjs), market (was series_list.py)

struct SeriesOut {
  std::map<std::string, std::size_t> counts;  // EX:CODE -> bars
  std::vector<std::string> rows;              // CSV rows without the header
};

SeriesOut fetchSeries(const std::vector<std::string>& symbols) {
  SeriesOut out;
  const std::string stamp = today();
  for (const auto& s : symbols) {
    const auto k = s.find(':');
    const std::string ex = s.substr(0, k), code = s.substr(k + 1);
    (void)ex, (void)code;
    const Bars bars = store::load("series", s);
    char line[160];
    std::snprintf(line, sizeof line, "%-14s %6zu bars  %s .. %s", s.c_str(), bars.size(), bars.empty() ? "-" : bars.begin()->first.c_str(), bars.empty() ? "-" : bars.rbegin()->first.c_str());
    std::cout << line << "\n";
    out.counts[s] = bars.size();
    for (const auto& [d, b] : bars)
      out.rows.push_back(d + "," + s + "," + shortest(b.o) + "," + shortest(b.h) + "," + shortest(b.l) + "," + shortest(b.c) + "," + shortest(b.v));
  }
  return out;
}

int cmdSeries(const std::vector<std::string>& a) {
  const std::vector<std::string> symbols = [&] {
    std::vector<std::string> v;
    for (auto& s : split(opt(a, "symbols"), ','))
      if (!s.empty()) v.push_back(s);
    return v;
  }();
  const SeriesOut r = fetchSeries(symbols);
  std::string csv = "date,ticker,open,high,low,close,volume\n";
  for (const auto& row : r.rows) csv += row + "\n";
  const std::string out = opt(a, "out", "data/futures.csv");
  writeFile(out, csv);
  std::cout << "wrote " << out << ": " << r.rows.size() << " bars\n";
  return 0;
}

int cmdMarket(const std::vector<std::string>& a) {
  const std::string list = opt(a, "list"), out = opt(a, "out");
  if (list.empty() || out.empty()) die("market: --list and --out");
  std::vector<std::pair<std::string, std::vector<std::string>>> todo;  // code, its exchanges in order
  std::istringstream in(readFile(list));
  for (std::string line; std::getline(in, line);) {
    line = line.substr(0, line.find('#'));
    std::istringstream w(line);
    std::string code, ex;
    if (!(w >> code)) continue;
    w >> ex;
    todo.push_back({code, split(ex.empty() ? "AMEX" : ex, ',')});
  }
  std::size_t passes = 0;
  for (const auto& t : todo) passes = std::max(passes, t.second.size());
  std::map<std::string, std::string> found;  // code -> EX:CODE
  std::vector<std::string> rows;
  for (std::size_t k = 0; k < passes; ++k) {  // each pass: the codes not found yet, on their next exchange
    std::vector<std::string> ask;
    std::map<std::string, std::string> codeOf;
    for (const auto& [code, exs] : todo)
      if (!found.count(code) && k < exs.size()) ask.push_back(exs[k] + ":" + code), codeOf[exs[k] + ":" + code] = code;
    if (ask.empty()) continue;
    const SeriesOut r = fetchSeries(ask);
    for (const auto& [s, n] : r.counts)
      if (n > 0) found[codeOf[s]] = s;
    for (const auto& row : r.rows) {
      const auto p = split(row, ',');
      if (p.size() > 1 && r.counts.count(p[1]) && r.counts.at(p[1]) > 0) rows.push_back(row);
    }
  }
  std::vector<std::string> missing;
  for (const auto& t : todo)
    if (!found.count(t.first)) missing.push_back(t.first);
  if (flag(a, "inverse")) {  // each series' inverse beside it (CODE-: 1/price, its high from the low)
    std::vector<std::string> inv;
    for (const auto& row : rows) {
      const auto p = split(row, ',');
      if (p.size() < 7) continue;
      const double o = std::atof(p[2].c_str()), h = std::atof(p[3].c_str()), l = std::atof(p[4].c_str()), c = std::atof(p[5].c_str());
      if (std::min({o, h, l, c}) > 0) {
        char b[256];
        std::snprintf(b, sizeof b, "%s,%s-,%.8g,%.8g,%.8g,%.8g,%s", p[0].c_str(), p[1].c_str(), 1 / o, 1 / l, 1 / h, 1 / c, p[6].c_str());
        inv.push_back(b);
      }
    }
    rows.insert(rows.end(), inv.begin(), inv.end());
  }
  std::string csv = "date,ticker,open,high,low,close,volume\n";
  for (const auto& r : rows) csv += r + "\n";
  writeFile(out, csv);
  std::string miss;
  for (const auto& m : missing) miss += (miss.empty() ? "" : ", ") + m;
  std::cout << fs::path(list).filename().string() << ": " << found.size() << " of " << todo.size() << " series" << (missing.empty() ? "" : " (not in the store: " + miss + ")")
            << (flag(a, "inverse") ? ", each with its inverse" : "") << "; " << rows.size() << " rows in " << out << "\n";
  return 0;
}

int cmdAim(const std::vector<std::string>& a) {
  const std::string out = a.size() > 1 && a[1].rfind("--", 0) != 0 ? a[1] : "tools/eoddata/aim.txt";
  // Incremental: the list downloaded once a day and kept in the store (--cache, lists/aim.txt beside lists/aim.fetched);
  // a later run that day reads the kept copy.
  const std::string cache = opt(a, "cache");
  std::string when, kept;
  if (!cache.empty() && !flag(a, "refresh") && tryRead(cache + ".fetched", when) && when.substr(0, 10) == today() && tryRead(cache, kept) && !kept.empty()) {
    writeFile(out, kept);
    std::cout << "AIM list: today's from the store (nothing downloaded)\n";
    return 0;
  }
  std::set<std::string> tickers;
  const std::regex link("/quote/aim/([A-Za-z0-9.]+)/");
  for (int page = 1; page <= 5; ++page) {
    const Response r = get("https://stockanalysis.com/list/london-stock-exchange-aim/" + (page > 1 ? "?page=" + std::to_string(page) : std::string()));
    if (r.status != 200) break;
    const std::size_t before = tickers.size();
    for (std::sregex_iterator it(r.body.begin(), r.body.end(), link), end; it != end; ++it) tickers.insert((*it)[1]);
    if (tickers.size() == before) break;
  }
  std::vector<std::string> old;
  std::string text;
  if (tryRead(out, text)) {
    std::istringstream in(text);
    for (std::string w; in >> w;) old.push_back(w);
  }
  if (double(tickers.size()) < std::max(300.0, 0.8 * double(old.size()))) {  // far shorter: the page changed; the last kept
    if (!cache.empty() && tryRead(cache, kept) && !kept.empty()) writeFile(out, kept);  // the store's last good list
    std::cout << "AIM list: " << tickers.size() << " tickers found, kept the last (" << old.size() << ")\n";
  } else {
    std::string s;
    for (const auto& t : tickers) s += t + "\n";
    writeFile(out, s);
    if (!cache.empty()) writeFile(cache, s), writeFile(cache + ".fetched", today() + "\n");
    std::cout << "AIM list: " << tickers.size() << " tickers (was " << old.size() << ")\n";
  }
  return 0;
}

// ------------------------------------------------------------------ symbols, snapshot (were symbols.mjs, snapshot.mjs)

// latest: the newest day EODData has quotes for, over the given exchanges (one /Quote/List call each): the scan's
// cached bars (markets/<MARKET>/, the workflow) are reused only when they already reach it. Prints the day (empty
// when no exchange answered).
}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> a(argv + 1, argv + argc);
  if (a.empty()) die("usage: ofm_eod sync|push|series|market|aim [options] (see the source's head)");
  const std::string cmd = a[0];
  try {
    if (cmd == "sync") return cmdSync(a);
    if (cmd == "push") return cmdPush(a);
    if (cmd == "series") return cmdSeries(a);
    if (cmd == "market") return cmdMarket(a);
    if (cmd == "aim") return cmdAim(a);
  } catch (const std::exception& e) {
    die(cmd + ": " + e.what(), 1);
  }
  die("unknown command " + cmd);
}
