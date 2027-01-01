// ofm_strategy: the daily scan's engine: one model, no strategy and no filter, on injectable compute back ends
// (backends/*.cpp), with fused kernels (include/strategy/kernels.hpp).
//
//   ofm_strategy --csv stocks.csv --costs UK [--param name=value ...] [--backend threads]
//                [--capital 5000] [--slots 5] [--stamp-free aim.txt] [--venues tools/venues.txt] [--override ibkr.csv]
//                [--pricing fixed|tiered] [--json page.json] [--orders orders.json] [--trace orders.trace]
//   ofm_strategy ... --rescan tickers.txt --net net.bin --orders orders.json
//                                            the 5-minute rescan: the same model on the same data, its last day the
//                                            session so far (the bridge's 5-minute bars), deciding only that day for
//                                            these tickers, with the evening's network (--net: saved by the evening's run)
//   ofm_strategy ... --books DIR             every evening's book of the backtest as the bridge would have had it
//                                            (DIR/<date>.json, the orders file's form) and its network (<date>.net):
//                                            the replay's (ofm_replay)
//   ofm_strategy --list                      the back ends built in
//   ofm_strategy --synthetic out.csv [--seed n]   a generated market for the checks
//
// What it does:
//   universe  every share with what the model needs: a real bar, a year of history and a volatility. No filter on
//             price, value or anything else.
//   model     at every reset, every tradable share's next session simulated by the nested Monte Carlo from blocks of
//             real days, shaped by the ECGA conditional variance encoder learnt walk-forward; the book is the `slots`
//             shares with the most expected log growth together on the same futures less mcesl times its expected
//             shortfall (the tail priced), each trade's buy and bracket learnt on the same futures, after costs.
//   book      `slots` positions (--slots, or X_NPICK), each 1/slots of the capital, bought and sold the same day
//             (intraday) under their bracket; a buy under its limit at the open, else (all day) at the limit.
//   backtest  walk-forward, day by day, on the days known then only, AFTER THE BROKER'S COSTS (netrec, default on):
//             each filled trade pays its round trip (IBKR's commission both ways, by --pricing, scaled to the order with its
//             minimum, the US sale fees, stamp duty or the exchange's tax), so the record, the scan's choice of the
//             number of trades and its split of the money are after costs; the simulation charges each order's
//             round trip too (mccost: the part of it, default all; each market learns its own). The scan replays
//             the trades on their real 5-minute bars (include/scan/intraday.hpp).
//   orders    the next session's, in order of expected return after their own costs; one its costs make a loss is
//             not placed.
// Outputs: --json the page's report (no prices: the data licence), --orders the bridge's book (with prices; the
// private store only), X_TRADELOG every order of the backtest and its .days the daily results (the budget's
// split), --trace each day's orders (the look-ahead check: a run on fewer days must give the same lines).
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <filesystem>
#include <unistd.h>

#include "strategy/backend.hpp"
#include "strategy/costs.hpp"
#include "strategy/kernels.hpp"
#include "strategy/groups.hpp"
#include "strategy/montecarlo.hpp"
#include "strategy/neural.hpp"
#include "strategy/strategy.hpp"

using strat::kNaN;

namespace {

struct Options {
  std::string csv, market = "UK", backend, stampFree, venues, jsonOut, ordersOut, traceOut, synthetic, spreads;
  std::string rescan, net;  // --rescan FILE: the 5-minute rescan of these tickers only; --net FILE: the network's weights
  // --split FILE: the rescan learnt from the check's minute (from now): each candidate's past sessions split there, a line
  // "ticker,date,price,high,low,highfirst,after" (the price at the minute, the high and low after it, all over the
  // session's close; highfirst 1 when the high after it came first; after: the session's volume after it, a fraction)
  std::string split;
  std::string books;        // --books DIR: every evening's book of the backtest, DIR/<date>.json (the replay's)
  std::string lead;         // --lead FILE: the lead market's move each of its sessions, "date,move" (ofm_scan lead)
  std::map<std::string, double> params;
  double capital = 5000, advShare = 0.01, minOrder = 500;
  double money = 0;  // --money: the market's money for the book: its number of orders learnt each evening, each at most --capital (0: --slots)
  std::string levels, levelsFor;  // --levels FILE: the desk shares' learnt bracket each day; --levels-for A,B: more of them
  std::size_t slots = 5, roll = 5;
  bool tiered = false, list = false;
  unsigned seed = 7;
};

[[noreturn]] void usage(const char* why) {
  std::fprintf(stderr, "ofm_strategy: %s\nusage: ofm_strategy --csv stocks.csv --costs UK [--param k=v] [--backend NAME] [--json f] [--orders f]\n", why);
  std::exit(2);
}

Options parse(int argc, char** argv) {
  Options o;
  if (const char* k = std::getenv("X_NPICK")) o.slots = std::size_t(std::max(1, std::atoi(k)));
  for (int k = 1; k < argc; ++k) {
    const std::string a = argv[k];
    const auto next = [&]() -> std::string {
      if (k + 1 >= argc) usage(("no value after " + a).c_str());
      return argv[++k];
    };
    if (a == "--csv") o.csv = next();
    else if (a == "--costs") o.market = next();
    else if (a == "--backend") o.backend = next();
    else if (a == "--param") {
      const std::string v = next();
      const auto e = v.find('=');
      if (e == std::string::npos) usage("--param takes name=value");
      o.params[v.substr(0, e)] = std::atof(v.c_str() + e + 1);
    } else if (a == "--capital") o.capital = std::atof(next().c_str());
    else if (a == "--money") o.money = std::atof(next().c_str());
    else if (a == "--levels") o.levels = next();
    else if (a == "--levels-for") o.levelsFor = next();
    else if (a == "--slots") o.slots = std::size_t(std::max(1, std::atoi(next().c_str())));
    else if (a == "--stamp-free") o.stampFree = next();
    else if (a == "--venues") o.venues = next();
    else if (a == "--spreads") o.spreads = next();
    else if (a == "--pricing") o.tiered = next() == "tiered";
    else if (a == "--adv-share") o.advShare = std::atof(next().c_str());
    else if (a == "--roll") o.roll = std::size_t(std::atoi(next().c_str()));
    else if (a == "--json") o.jsonOut = next();
    else if (a == "--orders") o.ordersOut = next();
    else if (a == "--trace") o.traceOut = next();
    else if (a == "--rescan") o.rescan = next();
    else if (a == "--split") o.split = next();
    else if (a == "--net") o.net = next();
    else if (a == "--books") o.books = next();
    else if (a == "--lead") o.lead = next();
    else if (a == "--synthetic") o.synthetic = next();
    else if (a == "--seed") o.seed = unsigned(std::atoi(next().c_str()));
    else if (a == "--list") o.list = true;
    else usage(("unknown argument " + a).c_str());
  }
  return o;
}

// ---------------------------------------------------------------------------------------------------------
// The data: date,ticker,open,high,low,close,volume (a header naming the columns, any order).

// lf: the day's low before its high (1), after it (0), unknown (NaN); v5: the value its opening 5-minute bar traded
struct Bar { std::uint32_t d, i; double o, h, l, c, v, lf; strat::Data::Entry entry; };

struct Raw {
  std::vector<std::string> days, tickers;
  std::vector<Bar> bars;
};

std::string slurp(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) usage(("cannot read " + path).c_str());
  std::ostringstream s;
  s << in.rdbuf();
  return s.str();
}

// Every row of a CSV of bars, in the file's order; days and tickers in the order first seen (sorted after). b: the
// back end the rows are parsed on (the text cut at line ends into chunks, each parsed with its own names, then
// merged in order: the same bars as one thread's); null: one thread.
Raw readBars(const std::string& path, const strat::Backend* b = nullptr) {
  std::string text = slurp(path);
  text.push_back('\n');
  int col[14] = {0, 1, 2, 3, 4, 5, 6, -1, -1, -1, -1, -1, -1, -1};
  std::size_t body = 0;
  {  // the header: which column is which
    const std::size_t e = text.find('\n');
    std::string h = text.substr(0, e);
    if (!h.empty() && h.back() == '\r') h.pop_back();
    std::vector<std::string> names;
    for (std::size_t a = 0;;) {
      const std::size_t c = h.find(',', a);
      names.push_back(h.substr(a, c == std::string::npos ? std::string::npos : c - a));
      if (c == std::string::npos) break;
      a = c + 1;
    }
    // lowfirst (optional): which of the day's low and high came first, from its 5-minute bars (the scan's)
    // entry... (optional): the session from the minute the buys go in (strat::Data::Entry), the scan's
    const char* want[14] = {"date", "ticker", "open", "high", "low", "close", "volume", "lowfirst", "entry", "entryhigh", "entrylow", "entryvolume", "entryfirst", "entryvalue"};
    for (int k = 0; k < 14; ++k)
      for (std::size_t j = 0; j < names.size(); ++j)
        if (names[j] == want[k]) col[k] = int(j);
    body = e + 1;
  }
  // The chunks: about 8 a thread, each ending at a line's end.
  const std::size_t parts = b ? 64 : 1, len = text.size() - body;
  std::vector<std::size_t> cut{body};
  for (std::size_t q = 1; q < parts; ++q) {
    std::size_t at = body + len * q / parts;
    at = text.find('\n', std::max(at, cut.back()));
    if (at == std::string::npos || at + 1 >= text.size()) break;
    if (at + 1 > cut.back()) cut.push_back(at + 1);
  }
  cut.push_back(text.size());
  struct Part {
    std::vector<std::string> days, tickers;
    std::vector<Bar> bars;
  };
  std::vector<Part> part(cut.size() - 1);
  const auto num = [](const char* a, const char* e) {  // the same value strtod gives (both rounded exactly); 0 if none
    while (a < e && (*a == ' ' || *a == '+')) ++a;
    double x = 0;
    const auto r = std::from_chars(a, e, x);
    return r.ec == std::errc() ? x : 0.0;
  };
  const auto parse = [&](std::size_t x, std::size_t y) {
    for (std::size_t q = x; q < y; ++q) {
      Part& out = part[q];
      std::unordered_map<std::string, std::uint32_t> dIx, tIx;
      const char* p = text.data() + cut[q];
      const char* const stop = text.data() + cut[q + 1];
      const char* f[16];
      const char* fe[16];
      while (p < stop) {
        const char* e = static_cast<const char*>(std::memchr(p, '\n', std::size_t(stop - p)));
        if (!e) e = stop;
        const char* le = e > p && e[-1] == '\r' ? e - 1 : e;
        std::size_t nf = 0;
        f[0] = p;
        for (const char* c = p; c < le && nf < 15; ++c)
          if (*c == ',') fe[nf] = c, f[++nf] = c + 1;
        fe[nf++] = le;
        p = e + 1;
        if (nf < 7 || std::max({col[0], col[1], col[2], col[3], col[4], col[5], col[6]}) >= int(nf)) continue;
        const std::string day(f[col[0]], std::min<std::size_t>(10, std::size_t(fe[col[0]] - f[col[0]])));
        const std::string tk(f[col[1]], std::size_t(fe[col[1]] - f[col[1]]));
        auto di = dIx.emplace(day, std::uint32_t(out.days.size()));
        if (di.second) out.days.push_back(day);
        auto ti = tIx.emplace(tk, std::uint32_t(out.tickers.size()));
        if (ti.second) out.tickers.push_back(tk);
        const auto opt = [&](int k) { return col[k] >= 0 && col[k] < int(nf) && fe[col[k]] > f[col[k]] ? num(f[col[k]], fe[col[k]]) : kNaN; };
        Bar bar{di.first->second, ti.first->second, num(f[col[2]], fe[col[2]]), num(f[col[3]], fe[col[3]]), num(f[col[4]], fe[col[4]]),
                num(f[col[5]], fe[col[5]]), num(f[col[6]], fe[col[6]]), opt(7), {opt(8), opt(9), opt(10), opt(11), opt(13), opt(12) == 0.0}};
        if (bar.o > 0 && bar.h > 0 && bar.l > 0 && bar.c > 0 && bar.h >= bar.l) out.bars.push_back(bar);
      }
    }
  };
  if (b) b->parallelFor(part.size(), parse);
  else parse(0, part.size());
  // Merged in the file's order: each chunk's names mapped to the whole file's.
  Raw r;
  std::unordered_map<std::string, std::uint32_t> dIx, tIx;
  std::size_t total = 0;
  for (const auto& pt : part) total += pt.bars.size();
  r.bars.reserve(total);
  for (const auto& pt : part) {
    std::vector<std::uint32_t> dm(pt.days.size()), tm(pt.tickers.size());
    for (std::size_t k = 0; k < pt.days.size(); ++k) {
      auto it = dIx.emplace(pt.days[k], std::uint32_t(r.days.size()));
      if (it.second) r.days.push_back(pt.days[k]);
      dm[k] = it.first->second;
    }
    for (std::size_t k = 0; k < pt.tickers.size(); ++k) {
      auto it = tIx.emplace(pt.tickers[k], std::uint32_t(r.tickers.size()));
      if (it.second) r.tickers.push_back(pt.tickers[k]);
      tm[k] = it.first->second;
    }
    for (Bar bar : pt.bars) bar.d = dm[bar.d], bar.i = tm[bar.i], r.bars.push_back(bar);
  }
  return r;
}

void toPanel(const Raw& r, strat::Data& d) {
  std::vector<std::uint32_t> dOrd(r.days.size()), tOrd(r.tickers.size());
  for (std::uint32_t k = 0; k < dOrd.size(); ++k) dOrd[k] = k;
  for (std::uint32_t k = 0; k < tOrd.size(); ++k) tOrd[k] = k;
  std::sort(dOrd.begin(), dOrd.end(), [&](auto a, auto b) { return r.days[a] < r.days[b]; });
  std::sort(tOrd.begin(), tOrd.end(), [&](auto a, auto b) { return r.tickers[a] < r.tickers[b]; });
  std::vector<std::uint32_t> dAt(dOrd.size()), tAt(tOrd.size());
  for (std::uint32_t k = 0; k < dOrd.size(); ++k) dAt[dOrd[k]] = k, d.days.push_back(r.days[dOrd[k]]);
  for (std::uint32_t k = 0; k < tOrd.size(); ++k) tAt[tOrd[k]] = k, d.tickers.push_back(r.tickers[tOrd[k]]);
  d.T = d.days.size(), d.N = d.tickers.size();
  const std::size_t n = d.T * d.N;
  d.O.assign(n, kNaN), d.H.assign(n, kNaN), d.L.assign(n, kNaN), d.C.assign(n, kNaN), d.V.assign(n, kNaN), d.LF.assign(n, kNaN);
  if (std::any_of(r.bars.begin(), r.bars.end(), [](const Bar& b) { return b.entry.O > 0; })) d.entry.assign(n, {});
  for (const auto& b : r.bars) {
    const std::size_t k = std::size_t(dAt[b.d]) * d.N + tAt[b.i];
    d.O[k] = b.o, d.H[k] = b.h, d.L[k] = b.l, d.C[k] = b.c, d.V[k] = b.v, d.LF[k] = b.lf;
    if (!d.entry.empty()) d.entry[k] = b.entry;
  }
  // the first session most shares traded have their entries: before it nothing can be bought (nor learnt)
  for (; !d.entry.empty() && d.entryFrom < d.T; ++d.entryFrom) {
    std::size_t bars = 0, known = 0;
    for (std::size_t k = d.entryFrom * d.N; k < (d.entryFrom + 1) * d.N; ++k) bars += d.C[k] > 0, known += d.entry[k].O > 0;
    if (known > 0 && 2 * known >= bars) break;
  }
}

// A stretch of a share's bars quoted in another unit (pence and pounds: a jump of about 100 times in a day,
// which no share makes) put in the unit of its latest bar.
std::size_t repairUnits(strat::Data& d) {
  std::size_t fixed = 0;
  for (std::size_t i = 0; i < d.N; ++i) {
    double scale = 1.0, next = kNaN;
    for (std::size_t t = d.T; t-- > 0;) {
      const std::size_t k = t * d.N + i;
      if (!(d.C[k] > 0)) continue;
      if (std::isfinite(next)) {
        const double q = d.C[k] * scale / next;
        if (q > 50 && q < 200) scale /= 100;
        else if (q < 0.02 && q > 0.005) scale *= 100;
      }
      if (scale != 1.0) {
        d.O[k] *= scale, d.H[k] *= scale, d.L[k] *= scale, d.C[k] *= scale, ++fixed;
        if (!d.entry.empty()) d.entry[k].O *= scale, d.entry[k].H *= scale, d.entry[k].L *= scale;
      }
      next = d.C[k];
    }
  }
  return fixed;
}

// Bad prices rolled forward: a bar whose low or high is impossible for its open and close (the low under half of
// the lower, the high over twice the higher, or the low above the high) is dropped: the share has no bar that day,
// and its last real close carries over it (the strategies' signals, the book's marks; no trade on it). Judged on the
// day's own bar only: nothing later decides it (no look-ahead).
std::size_t rollOutliers(strat::Data& d) {
  std::size_t n = 0;
  const auto drop = [&](std::size_t k) {
    d.O[k] = d.H[k] = d.L[k] = d.C[k] = d.V[k] = kNaN, ++n;
    if (!d.entry.empty()) d.entry[k] = {};
  };
  for (std::size_t i = 0; i < d.N; ++i) {
    for (std::size_t t = 0; t < d.T; ++t) {
      const std::size_t k = t * d.N + i;
      if (!(d.C[k] > 0)) continue;
      const double o = d.O[k], h = d.H[k], l = d.L[k], c = d.C[k], lo = std::min(o, c), hi = std::max(o, c);
      if (!(l > 0 && h > 0 && o > 0) || l > h || l < 0.5 * lo || h > 2.0 * hi) drop(k);
    }
  }
  return n;
}

// A generated market for the checks: random walks with persistent drifts, volumes, and a few gaps.
void writeSynthetic(const std::string& path, unsigned seed) {
  std::mt19937_64 g(seed);
  std::normal_distribution<double> z(0, 1);
  std::uniform_real_distribution<double> u(0, 1);
  std::ofstream f(path);
  f << "date,ticker,open,high,low,close,volume\n";
  const int N = 80, T = 1400;  // long enough for the longest warm-up (a year and the 200-day averages)
  std::vector<double> c(N, 100), mu(N, 0);
  for (int t = 0; t < T; ++t) {
    const std::time_t at = 1546819200 + std::time_t(86400) * (t / 5 * 7 + t % 5);  // Monday to Friday, from 7 Jan 2019
    char day[16];
    std::strftime(day, sizeof day, "%Y-%m-%d", std::gmtime(&at));
    const double mk = 0.008 * z(g);
    for (int i = 0; i < N; ++i) {
      if (t % 63 == 0) mu[i] = 0.0008 * z(g);
      const double o = c[i] * std::exp(0.004 * z(g)), cl = o * std::exp(mu[i] + mk + 0.015 * z(g));
      if (u(g) < 0.02 && t > 0) {  // a missing bar
        c[i] = cl;
        continue;
      }
      char b[160];
      std::snprintf(b, sizeof b, "%s,S%02d,%.4f,%.4f,%.4f,%.4f,%d\n", day, i, o, std::max(o, cl) * 1.005, std::min(o, cl) * 0.995, cl, int(50000 * std::exp(0.6 * z(g))));  // lognormal volumes: heavy-tailed, as traded volumes are (the volume strategies need their shocks)
      f << b;
      c[i] = cl;
    }
  }
}

// ---------------------------------------------------------------------------------------------------------

// ---------------------------------------------------------------------------------------------------------

struct Row {  // an order of the backtest
  std::size_t t = 0, i = 0, rank = 0;  // decided after the close of t; its place on the list
  // expected: its expected return after its costs, its chance to fill in (the decision's: expectedNet)
  double limit = 0, expected = 0, entry = kNaN, exit = kNaN, ret = 0;
  double take = kNaN, stop = kNaN, close = kNaN, sigma = kNaN;  // the trade's bracket as decided (X_TRADELOG: the intraday study)
  std::size_t hold = 1;  // the sessions it may be held under its bracket (hold)
  bool dayEntry = false;
  // tradebracket: the probabilities on the day it was decided: the replay's (the share's last sessions under this
  // bracket, every day, the signal or not) and, learnt on the strategy's own earlier orders (its signals), the
  // calibrated chance of a fill, of a gain over the costs once filled, and the signal's own chance of that gain
  double cost = 0, pfB = kNaN, pgB = kNaN, sigPct = kNaN, sigZ = kNaN, sigRun = kNaN, sigDist = kNaN, pFill = kNaN, pGain = kNaN, pSig = kNaN;
  // its forecasts on the day: the trade's own (its learnt expected return before costs, out of sample, its chance to
  // fill in: a day it would not have filled counting nothing) and the simulation's (the mean of its futures, after mccost)
  double fcTrade = kNaN, fcSim = kNaN;
  bool filled = false, closed = false, stopped = false;
  std::size_t since = 0, days = 0;
  double trip = 0;   // netrec: its round trip at the broker, charged in the record (as a part of the slot)
  double w = 0;      // its part of the money, as the evening it was decided
  double frac = 1;   // netrec: the part of the slot its order fills (at most advShare of the share's traded value)
};

struct Learnt {  // the strategy's past trades' holding, known on the day
  double days = 0, nDays = 0;
  void add(const Row& r) { days += double(r.days), nDays += 1; }
  double holdDays(double fallback) const { return nDays > 0 ? days / nDays : fallback; }
};

// A logistic regression (ridge 1e-2, Newton's method): the chance of y given x (x's first column the constant).
std::vector<double> fitLogit(const std::vector<std::vector<double>>& X, const std::vector<double>& y) {
  const std::size_t m = X.empty() ? 0 : X[0].size();
  std::vector<double> w(m, 0.0);
  for (int it = 0; it < 25 && m; ++it) {
    std::vector<double> g(m, 0.0), H(m * m, 0.0);
    for (std::size_t r = 0; r < X.size(); ++r) {
      double z = 0;
      for (std::size_t a = 0; a < m; ++a) z += w[a] * X[r][a];
      const double p = 1 / (1 + std::exp(-z)), v = std::max(1e-9, p * (1 - p));
      for (std::size_t a = 0; a < m; ++a) {
        g[a] += (y[r] - p) * X[r][a];
        for (std::size_t b = 0; b < m; ++b) H[a * m + b] += v * X[r][a] * X[r][b];
      }
    }
    for (std::size_t a = 0; a < m; ++a) g[a] -= 1e-2 * w[a], H[a * m + a] += 1e-2;
    // solve H dw = g (Gauss-Jordan, m <= 4)
    std::vector<double> A(H), b(g);
    for (std::size_t c = 0; c < m; ++c) {
      std::size_t piv = c;
      for (std::size_t r = c + 1; r < m; ++r) if (std::fabs(A[r * m + c]) > std::fabs(A[piv * m + c])) piv = r;
      for (std::size_t k = 0; k < m; ++k) std::swap(A[c * m + k], A[piv * m + k]);
      std::swap(b[c], b[piv]);
      const double dg = A[c * m + c];
      if (std::fabs(dg) < 1e-12) return w;
      for (std::size_t r = 0; r < m; ++r) {
        if (r == c) continue;
        const double f = A[r * m + c] / dg;
        for (std::size_t k = 0; k < m; ++k) A[r * m + k] -= f * A[c * m + k];
        b[r] -= f * b[c];
      }
    }
    double step = 0;
    for (std::size_t a = 0; a < m; ++a) { const double dw = b[a] / A[a * m + a]; w[a] += dw; step = std::max(step, std::fabs(dw)); }
    if (step < 1e-7) break;
  }
  return w;
}
double logitOf(double p) { p = std::min(1 - 1e-4, std::max(1e-4, p)); return std::log(p / (1 - p)); }
double sigmoidOf(const std::vector<double>& w, const std::vector<double>& x) {
  double z = 0;
  for (std::size_t a = 0; a < w.size() && a < x.size(); ++a) z += w[a] * x[a];
  return 1 / (1 + std::exp(-z));
}

// FNV-1a, 64 bits: the learn cache's fingerprints
std::uint64_t fnv(std::uint64_t h, const void* p, std::size_t n) {
  const auto* b = static_cast<const unsigned char*>(p);
  for (std::size_t k = 0; k < n; ++k) h = (h ^ b[k]) * 1099511628211ull;
  return h;
}

std::string jnum(double x, const char* f = "%.6g") {
  if (!std::isfinite(x)) return "null";
  char b[64];
  std::snprintf(b, sizeof b, f, x);
  return b;
}

std::string jstr(const std::string& s) {
  std::string o = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += c;
    else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
    else o += c;
  }
  return o + "\"";
}

// The model: no strategy and no filter. Every tradable share is a candidate (listed by its median traded value, an
// order only: every one is simulated), and the neural nested Monte Carlo chooses the book (mc, mcnn, mcselect: each
// share's next session simulated from blocks of real days shaped by the ECGA encoder learnt walk-forward;
// the book with the most expected log growth less mcesl times its expected shortfall), each trade's bracket learnt
// on the same simulated futures, after costs.
class Model : public strat::Strategy {
 public:
  std::string about() const override { return "no strategy, no filter: every share's next session simulated by the neural nested Monte Carlo, the book and its brackets chosen on it, the tail priced"; }
  strat::Params defaults() const override {
    return {{"warmup", 260}, {"mcesl", 0.1}};
  }
  void score(const strat::View& v, const strat::Params&, std::vector<double>& out) const override {
    const std::size_t t = v.t();
    out.assign(v.N(), strat::kNaN);
    for (std::size_t i = 0; i < v.N(); ++i) {
      const double val = v.value(t, i);
      if (v.tradable(i) && std::isfinite(val) && val > 0) out[i] = std::log(val);
    }
  }
  std::string reason(const strat::View& v, const strat::Params&, std::size_t i) const override {
    (void)v, (void)i;
    return "chosen by the neural nested Monte Carlo on its simulated next session, after its costs and its tail";
  }
};

}  // namespace

int main(int argc, char** argv) {
  const Options o = parse(argc, argv);
  if (o.list) {
    std::printf("back ends:\n");
    for (const auto& [name, f] : strat::backends()) std::printf("  %-10s %s\n", name.c_str(), f()->about().c_str());
    return 0;
  }
  if (!o.synthetic.empty()) {
    writeSynthetic(o.synthetic, o.seed);
    return 0;
  }
  if (o.csv.empty()) usage("no --csv");
  const std::unique_ptr<strat::Strategy> strategy = std::make_unique<Model>();  // no strategy: the market itself
  const std::string backendName = o.backend.empty() ? "threads" : o.backend;
  const auto bf = strat::backends().find(backendName);
  if (bf == strat::backends().end()) usage(("no back end '" + backendName + "' (see --list)").c_str());
  const auto backend = bf->second();
  strat::Params P = strategy->defaults();
  // The nested Monte Carlo (include/strategy/montecarlo.hpp) with the ECGA conditional variance encoder
  // (include/strategy/ecga.hpp, trained in include/strategy/neural.hpp): after every close each candidate's next `hold`
  // sessions simulated on every run of `hold` real days in the mcwindow sessions before (each share's own mean move taken out and the market's put in), each share's futures shaped (a drift and a volatility scale on
  // its drawn days) by what the encoder learnt walk-forward. The book: the k candidates with the most expected log
  // growth together less mcesl times their expected shortfall (the mean of their worst 2.5% of futures): the tail
  // priced (mcChoose). Each candidate's slot is the trade that would be placed: its learnt buy limit, take-profit and
  // stop, held up to `hold` sessions, after mccost times its round trip (1: all of it, so a share that costs more to
  // trade is not chosen for its wider futures alone; 0: none, the futures alone); only the candidates whose learnt
  // trade gains are simulated. The final orders pay their whole costs: an order they make a loss is dropped (the final
  // list's, the backtest's).
  P.emplace("mcwindow", 750.0), P.emplace("mcesl", 0.0), P.emplace("mccost", 1.0);
  // mcnnstep: the network learns every that many sessions (0: at the resets only): each day's realised bars become
  // known after its close, and with 1 the network takes them in the same evening (new samples every session, a pass
  // over the newest), not up to a month later at the next reset.
  P.emplace("mcnnstep", 0.0), P.emplace("mcnndrift", 0.0);
  // stopslip: a stop sells that many daily volatilities under its level (or the open, through a gap), as a stop order
  // at the broker fills in a falling market: every stop costs it, so the brackets are learnt against fills that
  // happen, not at their exact level. 0: at the level.
  P.emplace("stopslip", 0.0);
  // stopmax: the furthest a trade's stop may be learnt under the close, in its daily volatilities (0: any of the grid);
  // every trade has a stop
  P.emplace("stopmax", 0.0);
  // downside: 1 scores each trade's bracket by its record (its mean less its error, a session held) over its downside
  // deviation (the root mean square of its losing days, after costs, on the share's own replayed days: a deep loss
  // weighs as its square, so a wide stop is chosen only where the share's days pay for its worst losses); 0: by its
  // record alone
  P.emplace("downside", 0.0);
  // recovery: 1 learns each trade's bracket and ranks the orders by its recovery period: the sessions of its own
  // expected gain (its log return after costs less its error, a session held) that win back one stop-out (the stop's
  // log loss under the buy, its slip included): among the brackets that gain, the shortest; the orders shortest first
  P.emplace("recovery", 0.0);
  // sure: a share is bought only while its expected return after its costs is over this many of its own standard errors
  // (the behaviour's forecast's, on its record in this market), and never before that record exists; 0: over 0 alone
  P.emplace("sure", 0.0);
  // staleopen: 1 leaves out a day whose open is exactly the previous close (no known open: not bought, nor learnt
  // from). tradewindow: the sessions each trade's buy and bracket are learnt on.
  P.emplace("staleopen", 0.0), P.emplace("tradewindow", 250.0);
  // halflife: each trade's buy and bracket learnt with the recent sessions weighing most: a replayed day's result
  // weighs exp(-ln 2 * age / halflife) (its age in sessions from the decision; a day halflife sessions back half as
  // much as the last); 0: every day of the tradewindow the same.
  P.emplace("halflife", 0.0);
  // minvalue: a share is a candidate only when its median daily traded value (the market's currency, the last 20
  // sessions) is at least this: an order has to be able to fill (a share that barely trades fills only a sliver of its
  // slot, its costs still paid). Not a filter of the model's: whether the trade can be done at all.
  P.emplace("minvalue", 0.0);
  // hold: the sessions each trade is held at most under its bracket (fixed when it is bought and working at IBKR until
  // it sells; the bridge checks it every 5 minutes), sold at the close of its last session if neither level was
  // reached. 1: sold the day it is bought.
  P.emplace("hold", 1.0);
  // groups: 1 groups each decision's candidates by how their returns move together (k-medoids on 1 - their
  // correlation over the volatility's window, as many groups as the book has slots) and places one order per group,
  // its representative: the Monte Carlo's choice within it; the rest of each group goes to the watchlist
  P.emplace("groups", 0.0);
  // entrypart: the most of its first 5-minute bar an order buys as it goes in (1: all of it); an order as large as the
  // whole bar would set the price itself, not trade at it
  P.emplace("entrypart", 1.0);
  // learnsize: the order size every trade is learnt at, in the market's money (what a take-profit's session must trade,
  // its entry's part); 0: the slot's amount to its power of two, so the learning moved with the scan's slot count (the
  // UK, 17 Dec: learnt at 2,048 it replayed +15.3% a year at 20% of the opening bar, at 4,096 +8.9%; sized to each
  // share's own auction, +4.5% to +8.3%, and its orders capped there +4.7%)
  P.emplace("learnsize", 0.0);
  // mcgrow: the number of orders learnt by the simulation (orders added while each raises the book's value), not k
  P.emplace("mcgrow", 0.0);
  for (const auto& [k, v] : o.params)
    if (const auto p = P.find(k); p != P.end()) p->second = v;
    else if (o.rescan.empty()) usage(("the strategy has no parameter " + k).c_str());
    else std::fprintf(stderr, "rescan: the last scan's setting %s, since dropped, left out\n", k.c_str());  // the live checks go on until the next scan

  const std::string& M = o.market;
  const bool uk = M == "UK";
  const double unit = uk ? 100.0 : 1.0;  // London's prices in pence
  // No filters: every share with the data the model needs (real bars, a year of history, a volatility) and the trading
  // an order needs (minvalue) is in.
  const double minValue = P["minvalue"];

  strat::Data d;
  const auto now = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
  const double ld0 = now();
  Raw raw = readBars(o.csv, backend.get());
  const double ld1 = now();
  toPanel(raw, d);
  raw = Raw();
  const double ld2 = now();
  std::string note;
  const std::size_t units = repairUnits(d);
  const std::size_t outliers = rollOutliers(d);
  if (std::getenv("X_PROFILE")) std::fprintf(stderr, "profile: reading %.2fs, the panel %.2fs, repairs %.2fs\n", ld1 - ld0, ld2 - ld1, now() - ld2);
  const std::size_t T = d.T, N = d.N, k = o.slots;
  // Every trade is bought in the session after its decision under its bracket (a take-profit and a stop), sold at
  // either or at the close of its last session; the book is decided again after every close.
  std::size_t nTakes = 0, nStopsDay = 0;
  const std::size_t warm = std::size_t(P["warmup"]);
  if (T < warm + 30) usage("too few days for the strategy's warm-up");

  strat::PrepareSpec ps;
  ps.roll = o.roll, ps.unit = unit;
  strat::UniverseSpec us;
  us.minValue = minValue, us.warmup = warm;
  std::vector<char> in, seen;  // tradable; seen (the model learns from it)
  strat::prepare(d, ps, us, in, seen, *backend);
  // a share whose one share costs more than an order's amount cannot be bought at all (the bridge buys whole shares):
  // not a candidate that day, so its slot goes to the next (the backtest buys none of it either)
  std::size_t nPricey = 0;
  if (o.capital > 0)
    for (std::size_t x = 0; x < in.size(); ++x)
      if (in[x] && d.Cf[x] / unit > o.capital) in[x] = 0, ++nPricey;

  // the rescan: only the given tickers are candidates, on the last day only (the rest of the market stays the model's
  // input: its futures, its network's features)
  // A line "TICKER n" is a share held, with n sessions it may still be held (today's included): not a buy, but a
  // position judged by holding it from now (below, the orders' writer).
  const bool rescan = !o.rescan.empty();
  std::map<std::string, std::size_t> heldLeft;
  if (rescan) {
    std::set<std::string> uni;
    std::istringstream us_(slurp(o.rescan));
    for (std::string l; std::getline(us_, l);) {
      std::istringstream ls(l);
      std::string tk;
      long long left = 0;
      if (!(ls >> tk)) continue;
      if (ls >> left && left > 0) heldLeft[tk] = std::size_t(left);
      else uni.insert(tk);
    }
    for (std::size_t i = 0; i < N; ++i)
      if (!uni.count(d.tickers[i]) || !(d.C[(T - 1) * N + i] > 0)) in[(T - 1) * N + i] = 0;  // not given, or not trading today
  }
  // --lead: the lead market's move from each close to the next open (a rescan's last day is a session still going on)
  if (!o.lead.empty()) {
    std::map<std::string, double> moves;
    std::istringstream lf(slurp(o.lead));
    for (std::string l; std::getline(lf, l);)
      if (const auto c = l.find(','); c == 10 && std::isdigit(static_cast<unsigned char>(l[0]))) moves[l.substr(0, 10)] = std::atof(l.c_str() + 11);
    d.lead = strat::leadMoves(moves, d.days, rescan);
    strat::leadRefs(d, 250);
    std::size_t n = 0;
    for (const double b : d.leadBeta) n += b != 0;
    std::printf("strategy:   lead: %zu sessions' moves; the market's open moved %.3f times the lead's move (its last 250 sessions), learnt walk-forward on %zu days: each day's orders set from the open the lead's move implies\n",
                moves.size(), d.leadBeta.empty() ? 0.0 : d.leadBeta.back(), n);
  }
  // --split: the rescan's day learnt from the check's minute. Each candidate's past sessions as they stood then: the
  // price at the minute, the high and low after it (in the session's own prices: over its close, times the engine's),
  // which came first, and the part of the session's volume after it. None: the evening's frame (the close before).
  struct Split {
    double price = kNaN;       // the price then
    strat::Data::Entry bar;    // and the session after it
  };
  std::vector<Split> splitV;
  std::vector<char> splitHas;  // the shares with any session split (the others learnt in the evening's frame)
  if (rescan && !o.split.empty()) {
    std::unordered_map<std::string, std::size_t> ti, di;
    for (std::size_t i = 0; i < N; ++i) ti[d.tickers[i]] = i;
    for (std::size_t q = 0; q < T; ++q) di[d.days[q]] = q;
    splitV.assign(T * N, {});
    splitHas.assign(N, 0);
    const std::string text = slurp(o.split);
    std::size_t nSplit = 0;
    for (std::string_view rest = text, l; !rest.empty(); rest.remove_prefix(std::min(rest.size(), l.size() + 1))) {
      l = rest.substr(0, rest.find('\n'));
      std::array<std::string_view, 8> c;
      std::string_view r = l;
      for (auto& x : c) x = r.substr(0, r.find(',')), r.remove_prefix(std::min(r.size(), x.size() + 1));
      const auto num = [&](std::size_t col) {
        double v = 0;
        std::from_chars(c[col].data(), c[col].data() + c[col].size(), v);
        return v;
      };
      const auto i = ti.find(std::string(c[0])), q = di.find(std::string(c[1]));
      if (i == ti.end() || q == di.end() || q->second + 1 >= T) continue;  // today's: its after is not known yet
      const double base = d.C[q->second * N + i->second], p = num(2), h = num(3), lw = num(4), f = num(6), no = num(7);
      if (!(base > 0 && p > 0 && h >= lw && lw > 0 && f > 0 && f <= 1 && no >= lw && no <= h)) continue;
      splitV[q->second * N + i->second] = {p * base, {no * base, h * base, lw * base, d.V[q->second * N + i->second] * f, kNaN, c[5] == "1"}};
      splitHas[i->second] = 1;
      ++nSplit;
    }
    std::printf("strategy: the rescan learnt from the check's minute: %zu past sessions of the candidates split there\n", nSplit);
  }

  const Costs costs = Costs::read(M, o.tiered, o.stampFree, o.spreads, o.venues);
  if (!o.spreads.empty())
    std::printf("strategy: the quoted spreads of %zu shares measured at IBKR (the others at their median, %.3f%%), in every round trip\n", costs.spread.size(), 100 * costs.spreadOther);

  // ------------------------------------------------------------------ the walk-forward backtest, before costs
  // after the warm-up, counted from the first session with entries: the trades are learnt on `tradewindow` of them
  const std::size_t start = std::min(T - 1, d.entryFrom + warm);
  const double stopSlip = P["stopslip"];
  const auto slipAt = [&](std::size_t u, std::size_t i) {  // stopslip: the fraction of a stop's level it sells at
    if (!(stopSlip > 0)) return 1.0;
    const double sg = d.sigma[(u > 0 ? u - 1 : 0) * N + i];
    return 1 - stopSlip * (std::isfinite(sg) ? sg : 0.02);
  };
  std::vector<double> tradeStops;  // every trade's stop under its price paid (the report's spread)
  // Each trade's own buy limit, take-profit and stop, learnt from its own share's last `tradewindow` sessions to the
  // decision's close: each of those days replayed as bought at its open (or at the limit during the day), its levels
  // set from the day before's close in that share's daily volatility then (the trade's own volatility, day by day),
  // held `hold` sessions under them, after the trade's round trip; the choice whose replayed trades have the best
  // mean log return less its standard error, per session held, is the trade's (re-learnt at every decision).
  // take, stop, expected, buy limit, works all day; the choice (mode, limit, bracket; mode -1: none); its holding period
  std::function<std::array<double, 9>(std::size_t, std::size_t)> tradeLv;
  const auto takeOf = [&](std::size_t t, std::size_t i) { return tradeLv(t, i)[0]; };
  const auto stopOf = [&](std::size_t t, std::size_t i) { return tradeLv(t, i)[1]; };
  std::size_t nTakeThin = 0;
  // The value traded at or over a take-profit at tk on day u (the day's volume spread evenly over its range): its
  // limit fills only when that covers the order (a high made by a single small trade does not); no volumes: any.
  const auto valueOverBar = [&](double H, double Lw, double V, double tk) {
    if (!(H >= tk)) return 0.0;
    if (!(V > 0)) return 1e300;
    return H > Lw ? V * (H - tk) / (H - Lw) * tk / unit : 0.0;
  };
  const auto valueOver = [&](std::size_t u, std::size_t i, double tk) { return valueOverBar(d.H[u * N + i], d.L[u * N + i], d.V[u * N + i], tk); };
  // Its mirror for a buy: the value traded under a buy's limit at lim on day u (the day's volume spread evenly over its
  // range). A limit buy during the day fills only when that covers the order, as a take-profit does: a low that only
  // touches the limit trades nothing under it (the order rests behind the queue there, and the touches it misses are the
  // days the price turned at once, the best of them: counted as fills, the UK's paper account, 8-16 Dec, bought more
  // often than the model said and lost where the backtest gained). No volumes: any trade under it.
  const auto valueUnderBar = [&](double H, double Lw, double V, double lim) {
    if (!(Lw < lim)) return 0.0;
    if (!(V > 0)) return 1e300;
    return H > Lw ? V * (std::min(H, lim) - Lw) / (H - Lw) * lim / unit : V * lim / unit;
  };
  // The grids, in the trade's daily volatilities: the buy's limit from the close (and whether it works through the
  // day after the auction); the take-profit over the buy's limit and the stop under it (0: none), the bracket measured
  // from the price the order is placed at, so every buy risks its own stop's distance (measured from the close, a deep
  // limit paired with a stop just under it risked next to nothing on paper and won the recovery period's ranking).
  const std::array<double, 10> tE{-1.5, -1.0, -0.75, -0.5, -0.25, 0.0, 0.25, 0.5, 1.0, 3.0};
  const std::array<double, 8> tA{0.0, 0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0};
  const std::array<double, 11> tB{0.0, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0, 4.0, 5.0, 6.0, 8.0};
  // a position held already: its stop at most 5 daily volatilities under the price now (the user's choice, 22 Dec: the
  // grid's widest, 8, put GMAB's stop 23% under its price, protection only from a crash)
  constexpr double kHeldStopMax = 5.0;
  const std::size_t tradeW = std::max<std::size_t>(20, std::size_t(P["tradewindow"]));
  // hold: the sessions a trade may be held at most; each trade learns its own holding period, 1 to hold sessions (1:
  // sold at the close of the day it is bought) and never past its week's last close, with its buy and bracket
  const std::size_t holdN = std::max<std::size_t>(1, std::size_t(P["hold"]));
  const bool holding = holdN > 1;  // a trade may be held over the night
  std::vector<std::size_t> tradeHs;  // the holding periods learnt for the trades placed (the report)
  std::unordered_map<std::size_t, std::array<double, 9>> tradeMemo;
  std::vector<double> tradeAs, tradeBs, tradeEs;  // the multiples learnt for the trades placed (the report)
  std::size_t tradeDayEntries = 0;
  // The order size the trades are learnt at (what a take-profit's session must trade to fill it, the auction's part):
  // the order's size to its power of two. Learning moves with it only where a share's trading is about that size, and
  // the learn cache, keyed by it, holds over the account's daily moves (keyed by the exact size, every scan learnt every
  // trade again: 0 read back from the cache in every market, 15 Dec, 70,000 to 154,000 trades a scan).
  const double learnCap = P["learnsize"] > 0 ? P["learnsize"] : o.capital > 0 ? std::exp2(std::floor(std::log2(o.capital))) : o.capital;
  // OFM_LEARN_CACHE (a folder): each trade's learnt buy and bracket kept from earlier runs, under the fingerprint of
  // everything it is learnt from (the share's bars and volatility over its window, every
  // parameter, the order size): an evening's scan learns only its new day, the rest
  // read back (the same numbers: any change in the bars or the settings is another fingerprint, learnt again). One
  // file per configuration (the run's settings), written whole at the end (a temporary file renamed).
  const char* lcDir = std::getenv("OFM_LEARN_CACHE");
  const bool lcOn = lcDir && *lcDir;
  std::uint64_t lcGlobal = 1469598103934665603ull;
  std::unordered_map<std::uint64_t, std::array<double, 9>> lcOld, lcNew;
  // the file's entries in its own order: saved in it, the evening's new ones after them, so a day's file differs from
  // the day before only by what that day added (and the days that left the window): the store keeps only what is new,
  // not the whole file again in another order (the map's, before: 5.5 MB in the UK, 44 MB in the US, every scan)
  // Kept a month a file (lcPath/yyyy-mm.bin, by the day each trade is learnt for): a night rewrites only its own
  // month's file, every month before stays byte for byte, so the store (svr-net/eod) keeps 10 years of it without a file
  // past GitHub's 100 MB and adds only the new month's learning each night.
  std::vector<std::uint64_t> lcOrder;
  std::unordered_map<std::uint64_t, int> lcMon;  // each entry used this run: its trade's month (yyyymm)
  std::vector<int> dayMon(T);
  for (std::size_t t = 0; t < T; ++t) dayMon[t] = std::atoi(d.days[t].substr(0, 4).c_str()) * 100 + std::atoi(d.days[t].substr(5, 2).c_str());
  // the sessions left in the week a trade decided on day t is bought in, the buy's own included (a rescan buys on its
  // last day, the evening on the next); past the data's last week, its weekdays
  std::vector<std::size_t> weekLeft(T);
  {
    std::vector<long> no(T);  // days since Monday 29 Dec 1969
    for (std::size_t t = 0; t < T; ++t) {
      std::tm x{};
      x.tm_year = dayMon[t] / 100 - 1900, x.tm_mon = dayMon[t] % 100 - 1, x.tm_mday = std::atoi(d.days[t].substr(8, 2).c_str());
      no[t] = long(timegm(&x) / 86400) + 3;
    }
    for (std::size_t t = 0; t < T; ++t) {
      const std::size_t b = rescan ? t : t + 1;
      const long day = b < T ? no[b] : no[t] + (no[t] % 7 < 4 ? 1 : 7 - no[t] % 7);
      std::size_t u = b;
      while (u < T && no[u] / 7 == day / 7) ++u;
      weekLeft[t] = u < T ? u - b : std::size_t(std::max(1L, 5 - day % 7));
    }
  }
  std::string lcPath, checksPath;
  std::size_t lcHits = 0, lcMiss = 0;
  if (lcOn) {
    const std::string ver = "tradelv-19";  // 12: the bracket from the buy's limit; 13: auction fills at most the opening bar; 14: learnt before costs; 16: at the order size's power of two; 17: a buy during the day fills only on the value traded under its limit; 18: bought on the session's entry, not its opening print; 19: a share's days summed once
    lcGlobal = fnv(lcGlobal, ver.data(), ver.size());
    for (const auto& [pk, pv] : P)
      // learnsize: in learnCap, below; mccost: the simulation's books only, not the trades learnt here
      if (!(pk == "entrypart" && pv == 1) && pk != "learnsize" && pk != "mccost" && pk != "sure")
        lcGlobal = fnv(fnv(lcGlobal, pk.data(), pk.size()), &pv, sizeof pv);  // at their defaults: the caches before them
    lcGlobal = fnv(fnv(lcGlobal, &learnCap, sizeof learnCap), &unit, sizeof unit);
    if (rescan) lcGlobal = fnv(lcGlobal, "check-2", 7);  // 2: a window from its quarter's start
    char hx[32];
    std::snprintf(hx, sizeof hx, "%016llx", static_cast<unsigned long long>(lcGlobal));
    lcPath = std::string(lcDir) + "/tradelv-" + hx;
    // a 5-minute check reads none of it: it learns only the session so far, a day the cache cannot hold (the UK's
    // check: its 7 trades learnt, 0 read back), and loading the cache's 68,000 entries took most of the check's time.
    // Its own learning is kept a session a file instead (OFM_CHECKS_CACHE, a folder: the scan's replays keep it from
    // night to night): the next night's replays of the session learn the same trades again, each from its minute, so
    // with it a night learns only its new session's checks (the scan's replays: their whole year's, every night, before)
    if (const char* cc = std::getenv("OFM_CHECKS_CACHE"); rescan && cc && *cc) checksPath = std::string(cc) + "/" + hx + "/" + d.days[T - 1] + ".bin";
    std::vector<std::string> files;  // a check's session file; the evening's month files in their months' order
    std::error_code ec;
    if (rescan) files.push_back(checksPath);
    else
      for (const auto& e : std::filesystem::directory_iterator(lcPath, ec))
        if (e.path().extension() == ".bin") files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
    if (!rescan && files.empty()) files.push_back(lcPath + ".bin");  // the one file of before (read once, then the scan lets it go)
    for (const auto& path : files)
      if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        std::uint64_t ck;
        std::array<double, 9> cv;
        while (std::fread(&ck, sizeof ck, 1, f) == 1 && std::fread(cv.data(), sizeof(double), 9, f) == 9)
          if (lcOld.emplace(ck, cv).second) lcOrder.push_back(ck);
        std::fclose(f);
      }
  }
  // The fingerprint of everything a day's learning reads: its bar, its real path's order, its entry and, with a lead, the
  // reference its move set.
  const auto entryPrint = [](std::uint64_t h, const strat::Data::Entry& e) {
    const double v[6] = {e.O, e.H, e.L, e.V, e.first, e.highFirst ? 1.0 : 0.0};
    return fnv(h, v, sizeof v);
  };
  const auto dayPrint = [&](std::uint64_t h, std::size_t x) {
    const double v[8] = {d.O[x], d.H[x], d.L[x], d.C[x], d.Cf[x], d.V[x], d.sigma[x], d.LF.empty() ? kNaN : d.LF[x]};
    h = fnv(h, v, sizeof v);
    if (!d.entry.empty()) h = entryPrint(h, d.entry[x]);
    return d.ref.empty() ? h : fnv(h, &d.ref[x], sizeof(double));
  };
  const auto sessionPrint = [&](std::uint64_t h, std::size_t x) {  // and as split at the check's minute
    h = dayPrint(h, x);
    return splitV.empty() ? h : entryPrint(fnv(h, &splitV[x].price, sizeof(double)), splitV[x].bar);
  };
  // The first session a trade decided after t is learnt on: `tradewindow` back; a check's, the first of that session's
  // calendar quarter, so its window's start holds from session to session and its actors with it.
  const auto windowFrom = [&](std::size_t t) {
    std::size_t q = t + 1 - tradeW;
    const auto quarter = [&](std::size_t u) { return dayMon[u] / 100 * 4 + (dayMon[u] % 100 - 1) / 3; };
    while (rescan && q > 1 && quarter(q - 1) == quarter(q)) --q;
    return q;
  };
  const auto lcKey = [&](std::size_t t, std::size_t i) {
    std::uint64_t h = lcGlobal;
    const std::size_t q0 = t + 1 > tradeW + 2 ? (rescan ? windowFrom(t) - 1 : t - tradeW - 2) : 0;
    for (std::size_t q = q0; q <= t; ++q) h = rescan ? sessionPrint(h, q * N + i) : dayPrint(h, q * N + i);
    h = fnv(h, d.days[q0].data(), 4);
    h = fnv(fnv(h, d.days[t].data(), d.days[t].size()), &weekLeft[t], sizeof weekLeft[t]);
    return fnv(h, &tradeW, sizeof tradeW);
  };
  // The part of an order that fills as it goes in: at most `entrypart` of what its first 5-minute bar trades (the
  // replay's rule, ofm_replay); unknown (a market without 5-minute bars): whole.
  const double entryShare = std::clamp(P["entrypart"], 1e-6, 1.0);
  const auto entryPart = [&](const strat::Data::Entry& e, double amount) {
    return std::isfinite(e.first) && amount > 0 ? std::min(1.0, entryShare * e.first / unit / amount) : 1.0;
  };
  // A session's entry as a buy trades on it; O NaN: not bought (its 5-minute bars unknown; without any, staleopen's day
  // whose open is exactly the close before: no known open).
  const bool staleOpen = P["staleopen"] > 0;
  const auto buyBar = [&](std::size_t q, std::size_t i) {
    auto e = d.entryAt(q, i);
    if (d.entry.empty() && staleOpen && e.O == d.C[(q - 1) * N + i]) e.O = kNaN;
    return e;
  };
  // A share's learner is an actor of its own: its scratch (the grid's sums, kept from one decision to the next) and
  // the share's own days, read only; it writes nothing another share reads, so every share learns at once (below,
  // before the day loop) and the numbers are the same as one after another.
  struct LvScratch {
    std::vector<double> sm, s2, sd, fc, nh, nw, nw2;
    std::vector<double> sn;  // downside: the squares of the losing days' results, summed
    // the replay's fused kernel (holdVec): the sessions after the buy, read once a replayed day; each take-profit's
    // outcome on them, once a take-profit
    struct Next {
      double O, H, L, C, slip;
      bool ok, highFirst;
    };
    std::vector<Next> next;
    std::vector<char> tkOpen, tkHit;
    // Each replayed day's results, worked out once and kept while the window holds the day: every later decision learns
    // on the same ones. A row a day, each limit's brackets by holding period: bought as the order goes in (b), later at
    // its limit (l); the result y and the sessions its slot was taken n.
    struct Day {
      std::size_t key = 0;  // the share-day a row holds (0: none)
      bool traded = false;
      double part = 0;  // of the order, filled as it goes in
      std::array<bool, 16> atOnce{}, later{};
    };
    std::vector<Day> days;
    std::vector<double> yb, yl;
    std::vector<float> nb, nl;
  };

  const double halfLife = P["halflife"];

  const double stopMax = P["stopmax"];
  const bool downside = P["downside"] > 0, recovery = P["recovery"] > 0;
  // The learners as virtual actors in the replay's 5-minute checks (OFM_ACTORS, the replay's folder). A check learns each
  // trade on about a year of the share's sessions as they stood at the check's minute; from one session to the next only
  // the last few of them change. An actor (a share at a minute) keeps its window's sums over every session whose holding
  // periods are over in a file: the next session's check at that minute activates it and adds only the sessions since.
  // The same sums added in the same order, so the same numbers. Written again every kActorStep sessions.
  constexpr std::size_t kActorStep = 5;
  const char* actorsDir = rescan && lcOn ? std::getenv("OFM_ACTORS") : nullptr;
  std::error_code noSpace;
  const bool actorsKept = actorsDir && *actorsDir && std::filesystem::space(actorsDir, noSpace).available > (2ull << 30) && !noSpace;
  std::atomic<std::size_t> actorsRead{0}, actorsWritten{0};
  struct ActorAt {
    std::size_t upto = 0;     // the last session in its sums (0: none)
    std::uint64_t print = 0;  // the sessions in them, as read
  };
  // the state's arrays, in turn (each its exact size: a file of other sizes is not this actor's)
  const auto actorArrays = [](LvScratch& w) { return std::array<std::vector<double>*, 8>{&w.sm, &w.s2, &w.sd, &w.sn, &w.fc, &w.nh, &w.nw, &w.nw2}; };
  const auto actorLoad = [&](const std::string& path, std::size_t q1, std::size_t last, const auto& printTo, LvScratch& w) {
    ActorAt a;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return a;
    char day[10];
    std::uint64_t print = 0;
    if (std::fread(day, 1, 10, f) == 10 && std::fread(&print, sizeof print, 1, f) == 1) {
      const auto u = std::size_t(std::lower_bound(d.days.begin(), d.days.end(), std::string(day, 10)) - d.days.begin());
      if (u >= q1 && u <= last && d.days[u] == std::string(day, 10) && printTo(u) == print) {
        a = {u, print};
        for (auto* v : actorArrays(w))
          if (std::fread(v->data(), sizeof(double), v->size(), f) != v->size()) a = {};
        if (std::fgetc(f) != EOF) a = {};
        if (!a.upto)
          for (auto* v : actorArrays(w)) std::fill(v->begin(), v->end(), 0.0);
      }
    }
    std::fclose(f);
    return a;
  };
  const auto actorSave = [&](const std::string& path, std::size_t upto, std::uint64_t print, LvScratch& w) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    bool ok = std::fwrite(d.days[upto].data(), 1, 10, f) == 10 && std::fwrite(&print, sizeof print, 1, f) == 1;
    for (auto* v : actorArrays(w)) ok = ok && std::fwrite(v->data(), sizeof(double), v->size(), f) == v->size();
    if (std::fclose(f) != 0 || !ok) std::remove(path.c_str());
  };
  // holdFrom > 0: a position already held, judged from now: in it at each replayed session's start (its open, the
  // whole of it), its bracket from there, held at most holdFrom sessions; its buying cost is paid already and its
  // selling cost is paid whether it is sold now or later, so its expected return from now is the rescan's whole case
  // for holding it (out[3]: the price now, the bracket's base)
  const auto learnLv = [&](std::size_t t, std::size_t i, LvScratch& w, std::size_t holdFrom = 0) -> std::array<double, 9> {
    std::array<double, 9> out{0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 0.0, 0.0, 1.0};
    const double c0 = d.refAt(t * N + i), s0 = d.sigma[t * N + i];
    // each filled day's result before costs: the costs come only at the last step, once the orders are final (the
    // final list's, the backtest's alike: an order they make a loss is dropped there)
    if (!(c0 > 0 && std::isfinite(s0) && s0 > 0) || t < tradeW + 1) return out;
    const std::size_t nA = tA.size(), nB = tB.size(), nX = nA * nB, nEn = tE.size(), nH = holdN, nXH = nX * nH;
    // the rescan's day with --split: learnt from the check's minute, each past session bought from its price then (now,
    // or at a limit from it), its rest of the session the trade's first; today's rest unknown, the last session known
    // is yesterday's
    const bool splitOn = !splitV.empty() && t + 1 == T && splitHas[i];  // a share without 5-minute history: the evening's
    const std::size_t tEnd = splitOn ? t - 1 : t, known = splitOn ? tEnd : T - 1;
    // the grid's sums, one per (mode, limit, holding period, take, stop), each over the replayed days in turn; the days
    // filled, one per (mode, limit, holding period): the same for every bracket. y: a day's results, q: their squares.
    // Two folds, the days alternating between them (fold f at f * G): the trade chosen on all of them, its expected
    // return measured out of sample: each fold's choice on the other fold's days (the best of hundreds of choices on the
    // days it was chosen on is mostly their luck: in the UK, 13 Dec, +0.36% a day expected, about nothing delivered).
    const std::size_t G = 2 * nEn * nXH, GF = 2 * nEn * nH;
    auto &sm = w.sm, &s2 = w.s2, &sd = w.sd, &fc = w.fc;
    sm.assign(2 * G, 0.0), s2.assign(2 * G, 0.0), sd.assign(2 * G, 0.0), fc.assign(2 * GF, 0.0);
    auto& sn = w.sn;
    sn.assign(2 * G, 0.0);
    static_assert(tE.size() <= 16);
    if (w.days.empty()) {  // a check replays each day once: one row
      w.days.resize(rescan ? 1 : tradeW);
      for (auto* v : {&w.yb, &w.yl}) v->resize(w.days.size() * nEn * nXH);
      for (auto* v : {&w.nb, &w.nl}) v->resize(w.days.size() * nEn * nXH);
    }
    auto& nh = w.nh;  // the replayed days each holding period has (its last session at most t), each fold's
    auto &nw = w.nw, &nw2 = w.nw2;  // their weights' sum and sum of squares (halflife: the recent days weigh most)
    nh.assign(2 * nH, 0.0), nw.assign(2 * nH, 0.0), nw2.assign(2 * nH, 0.0);
    // Every (take, stop) bought on day q at E (late: during the day, under the open), held 1 to holdN sessions under
    // the bracket fixed at its buy (y: the holding periods one after another, each the result once sold): a later
    // session's open through the stop sells at the open (with the stop's slip), its open over the take-profit at the
    // open; else the stop first where a day reached both, unless its real path (lowfirst) says the high came first, then the take-profit (when the value
    // traded over it covers the order); the last session's close otherwise. Each period on its own sessions alone, so a
    // day's results are the same for every decision after; a decision at t reads only the periods whose last session is
    // at most t (no later data).
    // lim: the buy's limit, the bracket's base (its take-profit and stop measured from the price the order is placed at)
    // bar, C: the session the trade is bought in, from its entry (with --split: from the check's minute), and its close
    // The fused kernel: what does not depend on the bracket once a call (the sessions after the buy, their slip and
    // order of high and low), what depends on the take-profit alone once a take-profit (its level, its fill on the buy's
    // day and on each session after: a division each), and the log of each exit once while the brackets in turn exit at
    // the same price (most do: no bracket reached is the close). Each number computed exactly as bracket by bracket,
    // so the same results, bit for bit.
    const auto holdVec = [&](std::size_t q, const strat::Data::Entry& bar, double C, double lim, double s, double E, bool late, double* y, float* held) {
      const double O = bar.O, H = bar.H, Lw = bar.L, sl0 = slipAt(q, i);
      const std::size_t nJ = std::min(nH - 1, known - q);  // the sessions after the buy
      auto& nx = w.next;
      nx.resize(nJ);
      for (std::size_t u = 0; u < nJ; ++u) {
        const std::size_t j = q + 1 + u;
        auto& b = nx[u];
        b.O = d.O[j * N + i], b.H = d.H[j * N + i], b.L = d.L[j * N + i], b.C = d.Cf[j * N + i];
        b.ok = b.O > 0 && b.H > 0 && b.L > 0 && b.C > 0;
        if (b.ok) b.slip = slipAt(j, i), b.highFirst = d.highFirst(j, i);
      }
      auto &tkO = w.tkOpen, &tkF = w.tkHit;
      tkO.resize(nJ), tkF.resize(nJ);
      double lastV = std::numeric_limits<double>::quiet_NaN(), lastR = 0;
      for (std::size_t a = 0; a < nA; ++a) {
        const double tk = tA[a] > 0 ? lim * (1 + tA[a] * s) : 0.0;
        const bool tH = tk > 0 && (late ? tk > E && C >= tk : O >= tk || (H >= tk && valueOverBar(H, Lw, bar.V, tk) >= learnCap));
        for (std::size_t u = 0; u < nJ; ++u) {
          const auto& b = nx[u];
          tkO[u] = b.ok && tk > 0 && b.O >= tk;
          tkF[u] = b.ok && tk > 0 && b.H >= tk && valueOverBar(b.H, b.L, d.V[(q + 1 + u) * N + i], tk) >= learnCap;
        }
        for (std::size_t b = 0; b < nB; ++b) {
          const double sl = tB[b] > 0 && tB[b] * s < 1 ? lim * (1 - tB[b] * s) : 0.0;
          const bool stopped = sl > 0 && Lw <= sl && !(tH && !late && (O >= tk || bar.highFirst));  // the real path's order
          double X = stopped ? std::min(sl, E) * sl0 : tH ? std::max(tk, E) : C, mark = C;
          bool open = !stopped && !tH;
          std::size_t j = q;
          for (std::size_t h = 0; h < nH; ++h) {
            const std::size_t last = q + h;
            if (last > known) break;
            while (open && j < last) {
              ++j;
              const std::size_t u = j - q - 1;
              const auto& nb = nx[u];
              if (!nb.ok) continue;
              if (sl > 0 && nb.O <= sl) X = nb.O * nb.slip, open = false;
              else if (tkO[u]) X = nb.O, open = false;
              else if (sl > 0 && nb.L <= sl && !(tkF[u] && nb.highFirst)) X = sl * nb.slip, open = false;
              else if (tkF[u]) X = tk, open = false;
              else mark = nb.C;
            }
            const double v = (open ? mark : X) / E;
            if (!(v == lastV)) lastV = v, lastR = std::log(std::max(1e-6, v));
            const double r = lastR;
            y[h * nX + a * nB + b] = r;
            held[h * nX + a * nB + b] = float(j - q + 1);  // the sessions its slot was taken
          }
        }
      }
    };
    // a replayed day's row
    const auto dayOf = [&](std::size_t q) -> std::size_t {
      const std::size_t row = q % w.days.size(), key = ((q * N + i) * (nH + 1) + holdFrom) * 2 + splitOn + 1;
      auto& D = w.days[row];
      if (D.key == key) return row;
      D = {}, D.key = key;
      const double s = d.sigma[(q - 1) * N + i], C = d.Cf[q * N + i];
      // the session bought in, and the price the buy's limit is set from: from its entry, set from the close before (the
      // evening's), or from the check's minute, set from the price then (the rescan's, --split)
      const auto day = splitOn ? splitV[q * N + i].bar : buyBar(q, i);
      const double c = splitOn ? splitV[q * N + i].price : d.refAt((q - 1) * N + i);
      if (!(d.Cf[(q - 1) * N + i] > 0 && std::isfinite(s) && s > 0 && day.O > 0 && day.H > 0 && day.L > 0 && C > 0)) return row;
      D.traded = true;
      const std::size_t at = row * nEn * nXH;
      if (holdFrom) {  // held from the session's start (or the check's minute): no buy, the whole position, its bracket from then
        D.part = 1, D.atOnce[0] = true;
        holdVec(q, day, C, day.O, s, day.O, false, &w.yb[at], &w.nb[at]);
        return row;
      }
      D.part = entryPart(day, learnCap);  // the part that fills as it goes in
      for (std::size_t e = 0; e < nEn; ++e) {
        const double lim = c * (1 + tE[e] * s);
        // all day: the order (or the part its entry left) fills at its limit only on the value traded under it; from
        // the check's minute: bought at the next bar's open when its limit is at or over it, else at its limit later (as
        // IBKR and the replay fill it: learnt as bought at the price then, a check's buys at it lost, filled on the falls
        // and missing the rises)
        D.atOnce[e] = day.O <= lim;
        D.later[e] = day.L < lim && valueUnderBar(day.H, day.L, day.V, lim) >= (D.atOnce[e] ? 1 - D.part : 1.0) * learnCap && (!D.atOnce[e] || D.part < 1);
        if (D.atOnce[e]) holdVec(q, day, C, lim, s, day.O, false, &w.yb[at + e * nXH], &w.nb[at + e * nXH]);  // bought as it goes in, its part
        if (D.later[e]) holdVec(q, day, C, lim, s, lim, true, &w.yl[at + e * nXH], &w.nl[at + e * nXH]);  // all day: (the rest) at its limit
      }
      return row;
    };
    // the actor: its sums read back, and written again kActorStep sessions on
    const std::size_t from = windowFrom(t);
    std::size_t q1 = from;
    const std::size_t qBase = tEnd - holdN;  // the last session whose holding periods all end before today
    std::string actorPath;
    const auto printTo = [&](std::size_t u) {
      std::uint64_t h = fnv(fnv(lcGlobal, d.tickers[i].data(), d.tickers[i].size()), &holdFrom, sizeof holdFrom);
      for (std::size_t q = from; q <= u; ++q) h = sessionPrint(h, q * N + i);
      return h;
    };
    if (actorsKept && qBase >= from + 20) {
      char hx[40];
      std::snprintf(hx, sizeof hx, "/%016llx.bin", static_cast<unsigned long long>(printTo(from + 20)));  // the share's window at this minute
      actorPath = actorsDir + std::string(hx);
      if (const auto a = actorLoad(actorPath, from, qBase, printTo, w); a.upto) {
        ++actorsRead, q1 = a.upto + 1;
        if (qBase - a.upto < kActorStep) actorPath.clear();
      }
    }
    for (std::size_t q = q1; q <= tEnd; ++q) {
      if (q == qBase + 1 && !actorPath.empty()) actorSave(actorPath, qBase, printTo(qBase), w), actorPath.clear(), ++actorsWritten;
      const std::size_t row = dayOf(q), at0 = row * nEn * nXH;
      const auto& D = w.days[row];
      if (!D.traded) continue;
      // the day's weight (a check's from its window's start, so an actor's sums hold from session to session: every
      // statistic below is a ratio of them)
      const double wq = halfLife > 0 ? std::exp(0.6931471805599453 * (rescan ? double(q - from) : -double(t - q)) / halfLife) : 1.0;
      const std::size_t fold = (rescan ? q - from : q) % 2, fo = fold * G, ff = fold * GF;  // the day's fold
      // the day into one (mode, limit)'s sums: each holding period whose last session is known, its brackets in one
      // contiguous sweep (the fused kernel: no branch or division inside, so it vectorises)
      // f: the part of the order this day filled (its result counts for that part; the rest of the slot earns nothing)
      const auto add = [&](std::size_t off, const double* y, const float* held, double f) {
        const double wf = wq * f;
        for (std::size_t h = 0; h < nH && q + h <= tEnd; ++h) {
          double* __restrict m1 = &sm[fo + off + h * nX];
          double* __restrict m2 = &s2[fo + off + h * nX];
          double* __restrict md_ = &sd[fo + off + h * nX];
          double* __restrict mn = &sn[fo + off + h * nX];
          const double* __restrict ya = y + h * nX;
          const float* __restrict ha = held + h * nX;
          for (std::size_t x = 0; x < nX; ++x) {
            const double yq = ya[x] * ya[x];
            m1[x] += wf * ya[x], m2[x] += wf * yq, md_[x] += wf * double(ha[x]), mn[x] += wf * (ya[x] < 0 ? yq : 0.0);
          }
          fc[ff + off / nX + h] += wf;
        }
      };
      // bought as it goes in: into mode 0; (the rest) later at its limit: into mode 1, which takes mode 0's in at the
      // end; not bought: the day (or the order's unfilled part) counts as nothing
      for (std::size_t e = 0; e < nEn; ++e) {
        const std::size_t at = at0 + e * nXH;
        if (D.atOnce[e]) add(e * nXH, &w.yb[at], &w.nb[at], D.part);
        if (D.later[e]) add((nEn + e) * nXH, &w.yl[at], &w.nl[at], D.atOnce[e] ? 1 - D.part : 1.0);
      }
      for (std::size_t h = 0; h < nH; ++h)
        if (q + h <= tEnd) nh[fold * nH + h] += 1, nw[fold * nH + h] += wq, nw2[fold * nH + h] += wq * wq;
    }
    const auto takeIn = [](std::vector<double>& v, std::size_t half) {  // each fold's mode 0 into its mode 1
      for (std::size_t f = 0; f < 2; ++f)
        for (std::size_t x = 0; x < half; ++x) v[(2 * f + 1) * half + x] += v[2 * f * half + x];
    };
    for (auto* v : {&sm, &s2, &sd, &sn}) takeIn(*v, G / 2);
    takeIn(fc, GF / 2);
    // a choice's sums: fold 0, fold 1, or both (f 2)
    const auto at = [&](const std::vector<double>& v, std::size_t x, std::size_t f) { return f < 2 ? v[f * G + x] : v[x] + v[G + x]; };
    const auto atH = [&](const std::vector<double>& v, std::size_t h, std::size_t f) { return f < 2 ? v[f * nH + h] : v[h] + v[nH + h]; };
    if (atH(nh, 0, 2) < 20) return out;
    // a choice's score on fold f's days (f 2: all), -1e300 where it is no choice there
    bool protect = false;  // a position no bracket of is expected to gain: the bracket that costs it least
    const auto scoreOf = [&](std::size_t kq, std::size_t f) -> double {
      const std::size_t hq = kq % nXH / nX, bq = kq % nX % nB;
      if (hq >= (holdFrom ? holdFrom : weekLeft[t]) || (holdFrom && kq / nXH != 0)) return -1e300;  // to the week's last close; a position: held from now, its sessions left
      // never without a stop, held over the night or not (a position is protected from its fill: without one a trade
      // lost up to 27% overnight in the UK's backtest, and on 8 Dec MOON, bought for the day without one, fell 17% in
      // its first hour), and at most stopmax daily volatilities under the buy's limit
      if (!(tB[bq] > 0 && tB[bq] * s0 < 1)) return -1e300;
      if ((stopMax > 0 && tB[bq] > stopMax) || (holdFrom && tB[bq] > kHeldStopMax)) return -1e300;
      if (atH(nh, hq, f) < (f < 2 ? 10 : 20)) return -1e300;
      // the weighted days: their mean over the weights, its error over the effective number of days (equal weights:
      // the plain mean and the days' count)
      const double n = atH(nw, hq, f), n2 = atH(nw2, hq, f), nEff = n2 > 0 ? n * n / n2 : 0.0;
      // the record per session its slot is taken (a trade held 5 sessions against 5 trades of one): a filled
      // trade's sessions on average, 1 when it never filled
      const double nf = f < 2 ? fc[f * GF + kq / nX] : fc[kq / nX] + fc[GF + kq / nX];
      const double per = nf > 0 ? std::max(1.0, at(sd, kq, f) / nf) : 1.0;
      const double m = at(sm, kq, f) / n, v = std::max(0.0, at(s2, kq, f) / n - m * m);
      double sc = (m - std::sqrt(v / nEff)) / per;
      if (protect) return sc;
      if (recovery) {  // the recovery period, shortest best (a bracket that gains only)
        if (!(sc > 0)) return -1e300;
        const double loss = -std::log((1 - tB[bq] * s0) * (1 - stopSlip * s0));  // the stop's distance under the buy's limit
        return -(loss / sc);
      }
      if (downside) {  // the record over the downside deviation (only a record that gains is a choice)
        if (!(sc > 0)) return -1e300;
        sc /= std::sqrt(std::max(at(sn, kq, f) / n, 1e-12));
      }
      return sc;
    };
    double best = -1e300, bestF[2] = {-1e300, -1e300};
    std::size_t bk = 0, bkF[2] = {0, 0};
    const auto choose = [&] {
      for (std::size_t kq = 0; kq < G; ++kq) {
        if (const double sc = scoreOf(kq, 2); sc > best) best = sc, bk = kq;
        for (std::size_t f = 0; f < 2; ++f)
          if (const double sc = scoreOf(kq, f); sc > bestF[f]) bestF[f] = sc, bkF[f] = kq;
      }
    };
    choose();
    // A position always has a learnt bracket: with none expected to gain it was left on a guess (the other positions'
    // stop distance, no take-profit) just when it needed protecting: ANF on 52 of its 64 checks on 28 Dec.
    if (holdFrom && best == -1e300) protect = true, choose();
    if (best == -1e300) return out;  // no choice allowed (none with a stop): no trade
    // the expected return out of sample: each fold's choice on the other fold's days (one fold without a choice: none)
    double oos = 0, ow = 0;
    for (std::size_t f = 0; f < 2; ++f) {
      if (bestF[f] == -1e300) continue;
      const std::size_t g = 1 - f, hq = bkF[f] % nXH / nX;
      const double n = atH(nw, hq, g);
      if (n > 0) oos += at(sm, bkF[f], g), ow += n;
    }
    const std::size_t md = bk / nXH / nEn, e = bk / nXH % nEn, hz = bk % nXH / nX, kx = bk % nX, a = kx / nB, b = kx % nB;
    out[3] = holdFrom ? c0 : c0 * (1 + tE[e] * s0);  // the buy's limit (a position: the price now), the bracket's base
    out[0] = tA[a] > 0 ? out[3] * (1 + tA[a] * s0) : 0.0;
    out[1] = tB[b] > 0 && tB[b] * s0 < 1 ? out[3] * (1 - tB[b] * s0) : 0.0;
    out[2] = ow > 0 && !protect ? std::expm1(oos / ow) : 0.0;  // its expected return, out of sample (no estimate, or no gain: none)
    out[4] = md == 1 || splitOn ? 1.0 : 0.0;  // works during the day (from the check's minute: either mode)
    out[5] = double(md), out[6] = double(e), out[7] = double(kx), out[8] = double(hz + 1);
    return out;
  };
  // X_PROFILE: each stage's wall time, to stderr (the work's own clock; never in the results)
  struct Prof {
    double learn = 0, feat = 0, train = 0, sample = 0, select = 0, check = 0;
  } prof;
  const auto clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
  // A share-day's learnt trade: read back from the learn cache, or learnt; kept for the run.
  LvScratch lvOwn;
  struct LvGot {
    std::size_t t = 0;
    std::uint64_t key = 0;
    std::array<double, 9> v{};
    bool read = false;
  };
  const auto lvOf = [&](std::size_t t, std::size_t i, LvScratch& w) {
    LvGot x;
    x.t = t;
    if (lcOn) {
      x.key = lcKey(t, i);
      if (const auto it = lcOld.find(x.key); it != lcOld.end()) return x.v = it->second, x.read = true, x;
    }
    return x.v = learnLv(t, i, w), x;
  };
  const auto lvKeep = [&](const LvGot& x, std::size_t i) {
    if (lcOn) lcNew[x.key] = x.v, lcMon[x.key] = dayMon[x.t], ++(x.read ? lcHits : lcMiss);
    return tradeMemo[x.t * N + i] = x.v;
  };
  tradeLv = [&](std::size_t t, std::size_t i) -> std::array<double, 9> {
    const auto it = tradeMemo.find(t * N + i);
    return it != tradeMemo.end() ? it->second : lvKeep(lvOf(t, i, lvOwn), i);
  };
  // the trade's learnt holding period (sessions; 1: sold the day it is bought)
  const auto holdOf = [&](std::size_t t, std::size_t i) -> std::size_t { return tradeLv(t, i)[5] >= 0 ? std::size_t(tradeLv(t, i)[8]) : 1; };
  // The chosen buy and bracket's probabilities on the same replayed days (cost: the order's round trip, applied only
  // here, at the end): {days, filled, as it goes in, take-profit, stop, gain, gain over the cost, the summed return
  // of the filled days}, on the trade's first session. Each event weighed by its chance (a day that reached both
  // levels: the stop).
  const auto tradeProbs = [&](std::size_t t, std::size_t i, double cost) {
    std::array<double, 9> r{};
    const auto lv = tradeLv(t, i);
    if (!(lv[5] >= 0)) return r;
    const std::size_t md = std::size_t(lv[5]), e = std::size_t(lv[6]), kx = std::size_t(lv[7]);
    const std::size_t nB = tB.size(), a = kx / nB, b = kx % nB;
    for (std::size_t q = t + 1 - tradeW; q <= t; ++q) {
      const double c = d.refAt((q - 1) * N + i), s = d.sigma[(q - 1) * N + i];
      const auto bar = buyBar(q, i);
      const double O = bar.O, H = bar.H, Lw = bar.L, C = d.Cf[q * N + i];
      if (!(c > 0 && std::isfinite(s) && s > 0 && O > 0 && H > 0 && Lw > 0 && C > 0)) continue;
      r[0] += 1;
      const double lim = c * (1 + tE[e] * s);
      double E;
      bool late;
      if (O <= lim) E = O, late = false;
      else if (md == 1 && Lw < lim && valueUnderBar(H, Lw, bar.V, lim) >= learnCap) E = lim, late = true;
      else continue;  // not bought that day
      const double tk = tA[a] > 0 ? lim * (1 + tA[a] * s) : 0.0, sl = tB[b] > 0 && tB[b] * s < 1 ? lim * (1 - tB[b] * s) : 0.0;
      const bool tH = tk > 0 && (late ? tk > E && C >= tk : O >= tk || (H >= tk && valueOverBar(H, Lw, bar.V, tk) >= learnCap));
      const bool stopped = sl > 0 && Lw <= sl && !(tH && !late && (O >= tk || bar.highFirst));
      const double fw = late ? 1.0 : entryPart(bar, learnCap);  // the part of the order filled
      r[1] += fw, r[2] += late ? 0.0 : fw;
      const auto add = [&](double w, double ret, bool isTake, bool isStop) {
        r[3] += isTake ? w : 0.0, r[4] += isStop ? w : 0.0;
        r[5] += ret > 0 ? w : 0.0, r[6] += ret > cost ? w : 0.0, r[7] += w * ret;
      };
      if (stopped) add(fw, std::min(sl, E) * slipAt(q, i) / E - 1, false, true);
      else if (tH) add(fw, std::max(tk, E) / E - 1, true, false);
      else add(fw, C / E - 1, false, false);
    }
    return r;
  };
  // The signal's probabilities, learnt on the strategy's own earlier orders (the days its signal fired, not every
  // day): a fill from the replay's fill chance; a gain over the costs once filled from the replay's chance of it and
  // the signal's strength (its place among the day's scored shares); the signal's own chance of that gain from its
  // strength alone. Refit every 21 sessions on the orders decided before (none of the day's own); until 200 orders
  // (60 filled) the replay's chances stand.
  std::vector<double> wFill, wGain;  // the market's own: each share's replayed chances on its history, calibrated
  std::size_t calibAt = 0;
  bool calibOk = false;
  const auto calibFit = [&](std::size_t t, const std::vector<Row>& rs) {
    std::vector<std::vector<double>> Xf, Xg;
    std::vector<double> yf, yg;
    for (const auto& r : rs) {
      if (r.t >= t || !std::isfinite(r.pfB) || !std::isfinite(r.pgB)) continue;
      if (r.filled && !r.closed) continue;
      Xf.push_back({1.0, logitOf(r.pfB)}), yf.push_back(r.filled ? 1.0 : 0.0);
      if (r.filled) Xg.push_back({1.0, logitOf(r.pgB)}), yg.push_back(r.ret > r.cost ? 1.0 : 0.0);
    }
    calibAt = t;
    if (Xf.size() < 200 || Xg.size() < 60) return;
    wFill = fitLogit(Xf, yf), wGain = fitLogit(Xg, yg), calibOk = true;
  };
  // how stretched the share is when the signal fires: its last 5 sessions' move and its distance from its 20-session
  // mean, both in its daily volatilities (capped at 6), for the trade log's analysis (not in the chances: in the
  // backtests to Nov 2026 they made the chance of a gain no better, though EU's breakouts gained more the more stretched)
  const auto stretchOf = [&](std::size_t t, std::size_t i) -> std::pair<double, double> {
    const double c = d.Cf[t * N + i], s = d.sigma[t * N + i];
    if (t < 20 || !(c > 0) || !std::isfinite(s) || !(s > 0)) return {kNaN, kNaN};
    const double c5 = d.Cf[(t - 5) * N + i];
    double m = 0, n = 0;
    for (std::size_t q = t - 19; q <= t; ++q) if (d.Cf[q * N + i] > 0) m += d.Cf[q * N + i], n += 1;
    if (!(c5 > 0) || n < 15) return {kNaN, kNaN};
    const auto cap = [](double x) { return std::max(-6.0, std::min(6.0, x)); };
    return {cap((c / c5 - 1) / (s * std::sqrt(5.0))), cap((c / (m / n) - 1) / s)};
  };
  const auto calibrate = [&](Row& r) {  // the row's chances from the latest fit (the replay's own until there is one)
    if (!std::isfinite(r.pfB) || !std::isfinite(r.pgB)) return;
    if (!calibOk) { r.pFill = r.pfB, r.pGain = r.pgB, r.pSig = kNaN; return; }
    r.pFill = sigmoidOf(wFill, {1.0, logitOf(r.pfB)});
    r.pGain = sigmoidOf(wGain, {1.0, logitOf(r.pgB)});
    r.pSig = kNaN;
  };
  const auto dayOutcome = [&](std::size_t u, std::size_t i, double E, double tk, double sl, double value) {
    const auto bar = buyBar(u, i);
    const double O = bar.O, Lw = bar.L, C = d.Cf[u * N + i] > 0 ? d.Cf[u * N + i] : E;
    // a buy during the day (at a limit under the open): its take-profit counted only when the day closed at or over it
    // (the day's high may have come before the buy); a stop under the buy reached after it (the price came down
    // through the buy first)
    const bool late = O > 0 && E < O - 1e-12;
    const bool sH = sl > 0 && Lw > 0 && Lw <= sl;
    bool tH = tk > 0 && (late ? tk > E && C >= tk : bar.H >= tk);
    if (tH && valueOverBar(bar.H, Lw, bar.V, tk) < value && !(O >= tk)) { tH = false; ++nTakeThin; }
    const bool stopped = sH && !(tH && (O >= tk || (!late && bar.highFirst)));
    const double X = stopped ? std::min(sl, E) * slipAt(u, i) : tH ? std::max(tk, E) : C;
    return X / E - 1;
  };
  std::size_t nStale = 0;
  // --money: the book's number of orders learnt each evening, so an order's amount: the money over it, at most --capital
  // (without --money: --capital)
  std::vector<std::size_t> countAt(T, 0);
  const auto amountAt = [&](std::size_t t) { return o.money > 0 && countAt[t] ? std::min(o.money / double(countAt[t]), o.capital) : o.capital; };
  // A share's round trip at the broker for an order of `each` at day t, as a fraction of the order. The choice and the
  // behaviour know it for the largest order (o.capital); a smaller one the money is split into pays more (the
  // minimum commission), counted where the number of orders is chosen and on the final orders.
  const auto tripOf = [&](std::size_t t, std::size_t i, double each) {
    const double v = d.value[t * N + i], c = d.Cf[t * N + i];
    const double amount = !(std::isfinite(v) && v > 0) ? each : std::min(each, o.advShare * v);
    return c > 0 ? costs.roundTrip(amount, d.tickers[i], c / unit) : 0.0;
  };
  // The trade a candidate would be placed with after t's close (its learnt buy, take-profit, stop), as the simulation
  // trades it: its levels as fractions of t's close, the stop's slip, its round trip at the broker (the simulation's
  // books: mccost of it; the behaviour's trades: all of it).
  const double mcCost = std::max(0.0, P["mccost"]);
  const auto orderOf = [&](std::size_t t, std::size_t i, double costPart, double each) {
    strat::McOrder od;
    const auto lv = tradeLv(t, i);
    const double c0 = d.refAt(t * N + i);  // the levels as fractions of the price they were set from (mcSlot's)
    if (!(c0 > 0)) return od;
    od.lim = lv[3] / c0, od.take = lv[0] / c0, od.stop = lv[1] / c0, od.slip = slipAt(t + 1, i), od.allDay = lv[4] > 0;
    od.hold = lv[5] >= 0 ? std::size_t(lv[8]) : 1;
    od.amount = learnCap, od.unit = unit;  // its limits fill only on the value traded beyond them, at the learnt order size
    od.cost = costPart * tripOf(t, i, each);
    return od;
  };
  strat::McSpec mc;
  mc.horizon = holdN, mc.window = std::max<std::size_t>(60, std::size_t(P["mcwindow"]));
  // A candidate's trade at day t (the learner's samples and the behaviour's forecasts): its order, its round trip, its
  // share's daily volatility, and its features in those volatilities (bounded): its learnt edge before costs, how far
  // under the close its buy limit is, its bracket's width (0 without both levels), its round trip.
  const auto tradeOf = [&](std::size_t t, std::size_t i) {
    strat::NnTrade x;
    const auto lv = tradeLv(t, i);
    const double s = d.sigma[t * N + i];
    x.ord = orderOf(t, i, 1.0, o.capital), x.vol = std::isfinite(s) && s > 0 ? s : 0.02;
    x.tf[0] = std::clamp(lv[2] / x.vol, -2.0, 2.0);
    x.tf[1] = std::clamp((1 - x.ord.lim) / x.vol, -2.0, 4.0);
    x.tf[2] = x.ord.take > 0 && x.ord.stop > 0 ? std::clamp((x.ord.take - x.ord.stop) / x.vol, 0.0, 8.0) : 0.0;
    x.tf[3] = std::clamp(x.ord.cost / x.vol, 0.0, 2.0);
    return x;
  };
  // The part of a slot a trade really fills: its order is at most advShare of the share's traded value (a share that
  // barely trades takes a small order), so its result and its costs count for that part of the slot only (netrec).
  const auto fracOf = [&](std::size_t t, std::size_t i) {
    const double v = d.value[t * N + i], each = amountAt(t);
    return !(std::isfinite(v) && v > 0) || !(each > 0) ? 1.0 : std::min(1.0, o.advShare * v / each);
  };
  std::size_t mcChosen = 0, mcFromTop = 0;  // the simulation's picks, and how many of them the strategy's own top k held too
  strat::DiffNet net;
  std::vector<strat::NnSample> nnSamples;
  if (lcOn && !rescan) {  // the other markets' trades (their learn caches beside this one's): the behaviour learns from them too
    namespace fs = std::filesystem;
    fs::path own = fs::path(lcDir).lexically_normal();
    if (own.filename().empty()) own = own.parent_path();
    std::vector<fs::path> dirs;
    std::error_code ec;
    for (fs::directory_iterator it(own.parent_path().empty() ? fs::path(".") : own.parent_path(), ec), end; !ec && it != end; it.increment(ec))
      if (it->is_directory() && it->path().filename() != own.filename() && fs::exists(it->path() / "behaviour.bin")) dirs.push_back(it->path());
    std::sort(dirs.begin(), dirs.end());  // the markets in their names' order: the same sums everywhere
    std::vector<strat::NnSample> others;
    std::string from;
    for (const auto& p : dirs) {
      const auto got = strat::nnLoadTrades((p / "behaviour.bin").string(), d.days);
      if (got.empty()) continue;
      from += (from.empty() ? "" : ", ") + p.filename().string() + " " + std::to_string(got.size());
      others.insert(others.end(), got.begin(), got.end());
    }
    if (!others.empty())
      std::printf("strategy: the behaviour learns from the other markets' trades too (each from this market's first day after its outcome's): %s\n", from.c_str());
    net.pool(std::move(others));
  }
  std::size_t nnFirstTrained = 0;  // the first reset the network had learnt at (its held-out check starts there)
  std::vector<double> nnF;
  std::vector<char> nnOk;
  std::size_t nnAt = SIZE_MAX;
  std::vector<std::vector<strat::McShape>> resetSc;  // each reset's shapes (for its check on the real future)
  std::vector<Row> rows;
  // hold: the trades held over the night under the bracket fixed at their buy (tradebracket with hold)
  struct Carry {
    std::size_t row;
    double tk, sl, mark;
    std::size_t left;  // its sessions still to come (the last: sold at its close)
  };
  std::map<std::size_t, Carry> carry;
  std::vector<std::size_t> target;
  std::vector<double> score, daily;
  // the signal's strength: its score's distance from the day's scored shares' mean, in their standard deviations
  // (capped at 4)
  std::size_t zAt = std::size_t(-1);
  double zMu = 0, zSd = 1;
  const auto sigZof = [&](std::size_t t, std::size_t i) {
    if (i >= score.size() || !std::isfinite(score[i])) return kNaN;
    if (zAt != t) {
      double n = 0, s1 = 0, s2 = 0;
      for (double v : score) if (std::isfinite(v)) n += 1, s1 += v, s2 += v * v;
      zMu = n > 0 ? s1 / n : 0, zSd = n > 1 ? std::sqrt(std::max(1e-18, s2 / n - zMu * zMu)) : 1, zAt = t;
    }
    const double z = (score[i] - zMu) / zSd;
    return std::max(-4.0, std::min(4.0, z));
  };
  std::vector<std::string> dailyDays;
  Learnt learnt;
  FILE* trace = o.traceOut.empty() ? nullptr : std::fopen(o.traceOut.c_str(), "w");
  std::size_t of = 0;  // the day's tradable shares with a score
  std::size_t decided = start;  // the last rebalance: the target's day
  std::vector<std::pair<std::size_t, std::vector<std::size_t>>> resets;  // each rebalance: its day and its list (the Monte Carlo's resets)

  // Viable: its round trip costs less than the share usually moves over the longest a trade may be held (the mean size
  // of a normal move of its daily volatility over so many sessions): over it no trade in it can be expected to pay,
  // whichever way it goes. What pays among the rest is the behaviour's to learn: each trade's round trip is one of its
  // traits.
  const double usualMove = std::sqrt(2 * double(holdN) / 3.14159265358979323846);
  const auto viable = [&](std::size_t t, std::size_t i, double each) { return tripOf(t, i, each) < usualMove * d.sigma[t * N + i]; };
  // The network's inputs at day t: the share's own and the market's.
  const auto features = [&](std::size_t t) {
    if (nnAt == t) return;
    const double c0 = clock();
    strat::nnFeatures(d, t, &seen[t * N], nnF, nnOk, backend.get()), nnAt = t;
    const double c1 = clock();
    prof.feat += c1 - c0;
  };
  // The funnel at day t, before any trade is learnt: the whole market; its viable shares; of them those the behaviour could
  // forecast a paying trade in (from their traits and their round trip alone). They are the candidates, the most promising
  // first (by traded value until the behaviour has a record): only their trades are learnt and simulated.
  std::size_t funnel[3] = {};  // the share-days at each step
  const auto candidates = [&](std::size_t t) {
    strategy->score(strat::View(d, t, &in[t * N], *backend), P, score);
    const bool judged = net.judges();
    if (judged) features(t);
    std::vector<std::pair<double, std::size_t>> c;
    for (std::size_t i = 0; i < N; ++i) {
      if (!in[t * N + i] || !std::isfinite(score[i])) continue;
      ++funnel[0];
      if (!viable(t, i, o.capital)) continue;
      ++funnel[1];
      const double promise = !judged ? score[i] : nnOk[i] ? net.promiseOf(&nnF[i * strat::kNF], std::clamp(tripOf(t, i, o.capital) / d.sigma[t * N + i], 0.0, 2.0)) : 0.0;
      if (judged && !(promise > 0)) continue;
      ++funnel[2];
      c.emplace_back(promise, i);
    }
    std::sort(c.begin(), c.end(), [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
    return c;
  };
  // The encoder's shapes for a list of shares at day t (its features then, and each share's futures' spread D for the
  // drift; the plain Monte Carlo without it).
  const auto scalesFor = [&](std::size_t t, const std::vector<std::size_t>& list, std::vector<strat::McShape>& sc) {
    sc.assign(list.size(), strat::McShape{});
    if (!net.trained) return;
    features(t);
    float S[strat::kNP];
    for (std::size_t j = 0; j < list.size(); ++j)
      if (nnOk[list[j]] && strat::nnPaths(d, t, list[j], mc, S)) sc[j] = net.shapeOf(&nnF[list[j] * strat::kNF], strat::nnSpread(S));
  };
  // The network learns at t (once a day at most): from every sample whose outcome is known by t's close, then the
  // day's own samples kept (their outcome known only later).
  std::size_t learntAt = SIZE_MAX;
  // Resets more often than mcnnstep (a daily strategy): the network learns adaptively, from what is observable at the
  // reset. It trains when mcnnstep sessions have passed since it last did, or sooner when its error on the outcomes
  // realised since then (their CRPS, known by t's close) is worse than the plain Monte Carlo's by more than mcnndrift
  // (it has drifted); otherwise the last training stands. New samples are taken every mcnnstep sessions. Resets no
  // more often than mcnnstep: every reset trains, as before.
  const std::size_t nnStep = std::size_t(std::max(0.0, P["mcnnstep"]));
  const bool nnAdaptive = nnStep > 1;
  const std::size_t nnEvery = nnAdaptive ? nnStep : 1;
  std::size_t lastTrain = SIZE_MAX, nnTrainings = 0, nnDrifted = 0, nnSkipped = 0, gateResets = 0, gateOn = 0;
  const auto trainNow = [&](std::size_t t) {
    if (!nnAdaptive || lastTrain == SIZE_MAX || !net.trained || t >= lastTrain + nnStep) return true;
    double a = 0, b = 0, n = 0;
    const auto [na, nb] = net.score(nnSamples, lastTrain + 1, t);
    for (const auto& x : nnSamples) n += x.ready > lastTrain && x.ready <= t;
    a = na, b = nb;
    if (n >= 200 && a > b * (1 + P["mcnndrift"])) return ++nnDrifted, true;
    return ++nnSkipped, false;
  };
  const auto learn = [&](std::size_t t, int epochs) {
    if (learntAt == t || rescan) return;  // the rescan shapes with the evening's network
    learntAt = t;
    const double c0 = clock();
    if (trainNow(t)) {
      net.train(nnSamples, t, 40000, epochs, backend.get());
      lastTrain = t, ++nnTrainings;
    }
    prof.train += clock() - c0;
    if (net.trained && !nnFirstTrained) nnFirstTrained = t;
    // New samples only every nnEvery sessions: a day's samples overlap the last
    // day's almost wholly, and taken daily they crowd the window with the last months (UK: CRPS +2.8%, 17 Nov).
    if (t % nnEvery != start % nnEvery) return;
    features(t);
    const double c1 = clock();
    {  // each seen share's sample in parallel, then kept in the shares' order; a candidate's with its learnt trade, and
       // the behaviour's forecast for it at t (its outcome unknown then: the check's)
      std::vector<strat::NnSample> got(N);
      std::vector<char> has(N, 0), cand(N, 0);
      std::vector<strat::NnTrade> tr(N);
      for (std::size_t i = 0; i < N; ++i)
        if (nnOk[i] && in[t * N + i] && viable(t, i, o.capital) && tradeLv(t, i)[2] > 0) cand[i] = 1, tr[i] = tradeOf(t, i);
      backend->parallelFor(N, [&](std::size_t a, std::size_t e) {
        for (std::size_t i = a; i < e; ++i) has[i] = nnOk[i] && strat::nnSample(d, t, i, &nnF[i * strat::kNF], mc, got[i], cand[i] ? &tr[i] : nullptr);
      });
      for (std::size_t i = 0; i < N; ++i)
        if (has[i]) {
          if (cand[i] && net.gated()) got[i].gate = float(net.gateOf(&nnF[i * strat::kNF], tr[i].tf));
          nnSamples.push_back(got[i]);
        }
    }
    prof.sample += clock() - c1;
  };
  // The candidates' trades at t, each share's to the day before the behaviour's next sample in one go (it stays a
  // candidate more often than not, and each further day costs a fraction of the first): each an actor of its own, all at
  // once across the threads.
  const auto learnTrades = [&](std::size_t t, std::vector<std::size_t> list) {
    const double c0 = clock();
    list.erase(std::remove_if(list.begin(), list.end(), [&](std::size_t i) { return tradeMemo.count(t * N + i) > 0; }), list.end());
    std::vector<std::vector<LvGot>> got(list.size());
    std::size_t end = t + 1;
    while (end < T && end % nnEvery != start % nnEvery) ++end;
    backend->parallelFor(list.size(), [&](std::size_t a, std::size_t e) {
      thread_local LvScratch w;
      for (std::size_t j = a; j < e; ++j)
        for (std::size_t u = t; u < end; ++u)
          if (u == t || in[u * N + list[j]]) got[j].push_back(lvOf(u, list[j], w));
    });
    for (std::size_t j = 0; j < list.size(); ++j)
      for (const auto& x : got[j]) lvKeep(x, list[j]);
    prof.learn += clock() - c0;
  };
  // the day's forecasts (decide's): each candidate's mean over the simulation's futures; each ranked share's
  // trade by the behaviour, calibrated on its record (after its costs, its chance to fill in)
  std::vector<double> simMean(N, kNaN), behMean(N, kNaN), behErr(N, kNaN);
  // An order's expected return after its costs (the decision's: it is placed only over 0, the list ranked by it): the
  // behaviour's calibrated forecast, else (before it has a record) its own learnt trade's less its round trip at its
  // chance to fill. Its own trade alone forecast against the outcomes: in APAC's 14 years (2985 orders) its best fifth
  // made -0.11% after their costs, its worst +0.02%: the best of a share's replayed days were the most volatile
  // shares' luck.
  const auto expectedNet = [&](std::size_t t, std::size_t i, double cost, double fill) {
    const double f = std::isfinite(fill) ? fill : 1.0;
    return std::isfinite(behMean[i]) ? behMean[i] - f * (cost - tripOf(t, i, o.capital)) : tradeLv(t, i)[2] - f * cost;
  };
  // Whether an order pays: its expected return over 0, and over `sure` of its standard errors (none known: not sure).
  const double sure = P["sure"];
  std::size_t unsure = 0;  // the candidates it turned away
  const auto pays = [&](std::size_t i, double net_) { return net_ > 0 && (!(sure > 0) || net_ > sure * behErr[i]); };
  std::vector<std::pair<double, std::size_t>> dayList;  // the decided day's candidates
  const auto decide = [&](std::size_t t) {
    learn(t, 2);
    const auto c = dayList = candidates(t);
    of = c.size(), decided = t;
    target.clear();
    std::vector<std::size_t> list;
    for (const auto& [_, i] : c) list.push_back(i);
    learnTrades(t, list);
    std::vector<strat::McShape> sc;
    // the candidates whose learnt trade gains (before costs) and, while the behaviour's record in this market shows it
    // keeps the better trades, whose like trades made money after their costs; each with its order
    std::vector<std::size_t> cand;
    std::vector<strat::McOrder> ords;
    const bool gated = net.filters();
    gateResets += net.gated(), gateOn += gated;
    if (net.gated()) features(t);
    std::fill(simMean.begin(), simMean.end(), kNaN), std::fill(behMean.begin(), behMean.end(), kNaN), std::fill(behErr.begin(), behErr.end(), kNaN);
    for (const auto& [sc_, i] : c) {
      double g = kNaN;
      if (net.gated() && nnOk[i]) {
        const auto x = tradeOf(t, i);
        g = net.gateOf(&nnF[i * strat::kNF], x.tf), behMean[i] = net.expectedOf(&nnF[i * strat::kNF], x.tf) * x.vol;
        if (std::isfinite(behMean[i])) behErr[i] = net.errorOf(&nnF[i * strat::kNF], x.tf) * x.vol;
      }
      if (!(tradeLv(t, i)[2] > 0 && (!gated || g > 0))) continue;
      if (sure > 0 && !pays(i, behMean[i])) ++unsure;
      else cand.push_back(i), ords.push_back(orderOf(t, i, mcCost, o.capital));
    }
    if (!cand.empty()) {  // the simulation chooses: every candidate's trade on the same futures
      strat::McReset rr;
      scalesFor(t, cand, sc);
      const double cs = clock();
      strat::mcRun(d, t, cand, ords, k, mc, *backend, rr, sc);
      prof.select += clock() - cs;
      const std::size_t paths = rr.book.size();
      for (std::size_t j = 0; j < cand.size(); ++j) {
        double m = 0;
        for (std::size_t p = 0; p < paths; ++p) m += rr.share[j * paths + p];
        simMean[cand[j]] = m / double(paths);
      }
      std::vector<std::size_t> simBook;
      {
        std::vector<int> group;
        if (P["groups"] > 0) {  // the candidates' returns over the volatility's window, aligned by day
          const std::size_t w = ps.volWindow, t0 = t + 1 > w ? t + 1 - w : 0;
          std::vector<std::vector<double>> rets(cand.size());
          for (std::size_t q = 0; q < cand.size(); ++q)
            for (std::size_t u = t0; u <= t; ++u) rets[q].push_back(d.ret[u * N + cand[q]]);
          // groups 1: as many as the book has slots; 2: as many as the data say the candidates are distinct
          // 3: the raw returns (the market's move in); 4: alike on average (average linkage)
          group = P["groups"] >= 2 ? strat::groupsAlike(rets, P["groups"] != 3, P["groups"] == 4) : strat::groupsOf(rets, std::min(k, cand.size()));
        }
        if (o.money > 0) {  // the number of orders learnt with the book: the money split evenly over them, none over o.capital
          const auto sizeOf = [&](std::size_t j, std::size_t m) {  // an order at m: its part of its slot, its dearer round trip
            const std::size_t i = cand[j];
            const double slot = o.money / double(m), each = std::min(slot, o.capital), price = d.Cf[t * N + i] / unit, v = d.value[t * N + i];
            const double amount = std::isfinite(v) && v > 0 ? std::min(each, o.advShare * v) : each;  // at most what it trades
            if (!(amount >= price && amount >= o.minOrder) || !viable(t, i, each)) return strat::McSize{};
            return strat::McSize{amount / slot, tripOf(t, i, each) - tripOf(t, i, o.capital)};
          };
          const auto mcc = strat::mcChooseCount(rr, cand.size(), paths, P["mcesl"], group, sizeOf);
          // the list in the simulation's order (its futures after each order's round trip), every group's representative:
          // the final step keeps the first count of them that pay after their costs
          for (std::size_t q : mcc.order) simBook.push_back(cand[q]);
          countAt[t] = mcc.count;
        } else {  // greedy: the first k are the book (mcgrow: as many as raise its value)
          const auto ch = strat::mcChoose(rr, cand.size(), paths, k, P["mcesl"], group, P["mcgrow"] > 0);
          for (std::size_t q : ch) simBook.push_back(cand[q]);
        }
      }
      for (std::size_t i : simBook) {
        const auto at = std::find_if(c.begin(), c.end(), [&](const auto& x) { return x.second == i; });
        mcFromTop += at != c.end() && std::size_t(at - c.begin()) < k;
      }
      mcChosen += simBook.size();
      target = simBook;
    }
    resets.emplace_back(t, target);
    scalesFor(t, target, sc);
    resetSc.push_back(sc);
  };
  // ------------------------------------------------------------------ a session's orders
  // The book the evening of day L publishes (the bridge's orders file): the target's orders with their Monte Carlo
  // outlook, after costs, those that pay, ranked; the watchlist after them. The same for tonight's orders and, with
  // --books, every evening of the backtest (the replay's books, ofm_replay).
  struct Order { std::size_t i, rank; double close, limit, value, gross, fill, cost = 0, net = 0; double p5 = kNaN, p95 = kNaN, pLoss = kNaN; std::array<double, 9> pr{}; double cFill = kNaN, cGain = kNaN, cSig = kNaN; };
  struct Book {
    std::vector<Order> orders, final, watch;
    double mcNext[5] = {kNaN, kNaN, kNaN, kNaN, kNaN};  // the book's Monte Carlo: mean, 5%, 50%, 95%, chance of a loss
  };
  const auto bookAt = [&](std::size_t L, bool refit) {
    Book bk;
    auto &orders = bk.orders, &final = bk.final, &watch = bk.watch;
    double* mcNext = bk.mcNext;
    if (refit) calibFit(L, rows);  // the signal's chances on every order decided before the last close
    for (std::size_t rank = 0; rank < target.size(); ++rank) {
      const std::size_t i = target[rank];
      Order x{i, rank, d.Cf[L * N + i], 0, 0, 0, 0, 0, 0};
      x.limit = tradeLv(L, i)[3];
      x.value = std::min(amountAt(L), o.advShare * d.value[L * N + i]);
      if (!(x.value >= o.minOrder)) continue;
      orders.push_back(x);
    }
    // The Monte Carlo from the last close (a reset on today's real market): each order's expected return over the
    // horizon (its trade's mean over the paths, after its round trip), its 5% and 95%, its chance of a loss; and the
    // book's.
    if (!target.empty()) {
      std::vector<strat::McOrder> ords;
      for (std::size_t i : target) ords.push_back(orderOf(L, i, mcCost, amountAt(L)));
      strat::McReset rr;
      std::vector<strat::McShape> sc;
      scalesFor(L, target, sc);
      strat::mcRun(d, L, target, ords, k, mc, *backend, rr, sc);
      const std::size_t paths = rr.book.size();
      for (auto& x : orders) {
        const std::size_t j = std::size_t(std::find(target.begin(), target.end(), x.i) - target.begin());
        std::vector<double> v(rr.share.begin() + long(j * paths), rr.share.begin() + long((j + 1) * paths));
        double m = 0, loss = 0;
        for (std::size_t p = 0; p < paths; ++p) m += v[p], loss += v[p] < 0;
        x.gross = m / double(paths), x.pLoss = loss / double(paths);
        std::sort(v.begin(), v.end());
        x.p5 = strat::mcQuantileSorted(v, 0.05), x.p95 = strat::mcQuantileSorted(v, 0.95);
      }
      double m = 0, loss = 0;
      for (double b : rr.book) m += b, loss += b < 0;
      mcNext[0] = m / double(paths), mcNext[1] = strat::mcQuantile(rr.book, 0.05), mcNext[2] = strat::mcQuantile(rr.book, 0.5),
      mcNext[3] = strat::mcQuantile(rr.book, 0.95), mcNext[4] = loss / double(paths);
    }
    // The list in order of expected return before costs, highest first.
    std::stable_sort(orders.begin(), orders.end(), [](const Order& a, const Order& b) { return a.gross > b.gross; });
    // Then, at the end, the broker's costs: off each order's expected return; an order they make a loss is dropped.
    for (auto x : orders) {
      x.cost = costs.roundTrip(x.value, d.tickers[x.i], x.close / unit);
      // the trade's own expected result after its costs, its learnt buy and bracket on the share's replayed days (a day
      // it would not have filled counting nothing: the chance it fills included): the rule the backtest buys by; its
      // fill: the share of those days its buy filled; before costs: the round trip added back on the filled ones
      x.pr = tradeProbs(L, x.i, x.cost);
      x.fill = x.pr[0] > 0 ? x.pr[1] / x.pr[0] : kNaN;
      x.gross = tradeLv(L, x.i)[2];  // its expected return before costs (learnt so)
      x.net = expectedNet(L, x.i, x.cost, x.fill);
      {
        Row q;  // its chances calibrated on the strategy's earlier signals (refit on every order decided before)
        q.pfB = x.pr[0] > 0 ? x.pr[1] / x.pr[0] : kNaN, q.pgB = x.pr[1] > 0 ? x.pr[6] / x.pr[1] : kNaN;
        q.sigPct = of > 1 ? double(x.rank) / double(of - 1) : 0.0;
        q.sigZ = sigZof(L, x.i);
        std::tie(q.sigRun, q.sigDist) = stretchOf(L, x.i);
        calibrate(q);
        x.cFill = q.pFill, x.cGain = q.pGain, x.cSig = q.pSig;
      }
      if (pays(x.i, x.net) && (!(o.money > 0) || final.size() < countAt[L])) final.push_back(x);  // --money: the first count that pay
      else if (pays(x.i, x.net)) watch.push_back(x);  // paying, after the count: the 5-minute checks' to buy while money is free
    }
    // The orders ranked by their expected return after costs (its chance to fill included): the backtests (Nov 2026)
    // found the likeliest gains the smaller ones, so the chances are shown with each order but do not order them.
    // recovery: an order's recovery period, the sessions of its expected gain that win back its stop-out; the orders
    // shortest first (else by the expected return)
    const auto recoveryOf = [&](const Order& x) {
      const double st = stopOf(L, x.i), s0 = d.sigma[L * N + x.i], g = std::log1p(x.net) / double(std::max<std::size_t>(1, holdOf(L, x.i)));
      if (!(st > 0 && x.limit > 0 && g > 0)) return 1e300;
      return -std::log(st * (1 - stopSlip * (std::isfinite(s0) ? s0 : 0.0)) / x.limit) / g;
    };
    const auto byRank = [&](const Order& a, const Order& b) { return recovery ? recoveryOf(a) < recoveryOf(b) : a.net > b.net; };
    std::stable_sort(final.begin(), final.end(), byRank);
    const std::set<std::size_t> inTarget(target.begin(), target.end());
    for (std::size_t r = 0; r < dayList.size(); ++r) {
      const std::size_t i = dayList[r].second;
      if (inTarget.count(i)) continue;
      Order x{i, r, d.Cf[L * N + i], 0, 0, 0, 0, 0, 0};
      x.limit = tradeLv(L, i)[3];
      x.value = std::min(amountAt(L), o.advShare * d.value[L * N + i]);
      if (!(x.value >= o.minOrder) || !(x.limit > 0) || (amountAt(L) > 0 && x.limit / unit > amountAt(L)) || !viable(L, i, amountAt(L))) continue;
      x.cost = costs.roundTrip(x.value, d.tickers[i], x.close / unit);
      x.pr = tradeProbs(L, i, x.cost);
      x.fill = x.pr[0] > 0 ? x.pr[1] / x.pr[0] : kNaN;
      x.gross = tradeLv(L, i)[2];
      x.net = expectedNet(L, i, x.cost, x.fill);
      if (pays(i, x.net)) watch.push_back(x);
    }
    std::stable_sort(watch.begin(), watch.end(), byRank);
    return bk;
  };
  // The book written as the bridge's orders file (prices: the private store only).
  const auto writeBook = [&](const Book& bk, std::size_t L, const std::string& path) {
    std::ofstream f(path);
    const double holdDays = double(mc.horizon);
    f << "{\"model\":\"strategy\",\"strategy\":" << jstr("model") << ",\"asOf\":" << jstr(d.days[L]) << ",\"slots\":" << (o.money > 0 ? countAt[L] : P["mcgrow"] > 0 ? std::max(k, target.size()) : k) << ",\"book\":\"hold\",\"days\":" << holdN;
    // with a lead: its learnt beta and the move the orders were set from (the bridge sets them from the move since the
    // book's close: exp(beta (move - used)))
    if (!d.ref.empty()) f << ",\"lead\":{\"beta\":" << jnum(d.leadBeta[L]) << ",\"after\":" << jstr(d.days[L]) << ",\"used\":" << jnum(d.lead[L]) << "}";
    f << ",\"orders\":[";
    const auto writeOrder = [&](std::size_t q, const Order& x) {
      const double ifFilled = std::isfinite(x.fill) && x.fill > 0 ? x.net / x.fill : x.net;  // its return once bought
      f << (q ? "," : "") << "{\"ticker\":" << jstr(d.tickers[x.i]) << ",\"close\":" << jnum(x.close) << ",\"entry\":\"open\",\"entryDay\":" << (tradeLv(L, x.i)[4] > 0 ? "true" : "false") << ",\"open\":true,\"limit\":" << jnum(x.limit)
        << ",\"bracketTake\":" << (takeOf(L, x.i) > 0 ? jnum(takeOf(L, x.i)) : "null") << ",\"bracketStop\":" << (stopOf(L, x.i) > 0 ? jnum(stopOf(L, x.i)) : "null")
        << ",\"exitAbove\":null,\"days\":" << holdOf(L, x.i) << ",\"holdDays\":" << jnum(holdDays) << ",\"expected\":" << jnum(x.net)
        << ",\"ifFilled\":" << jnum(ifFilled) << ",\"gross\":" << jnum(x.gross) << ",\"fill\":" << jnum(std::isfinite(x.fill) ? x.fill : 0.0) << ",\"capital\":" << jnum(x.value, "%.2f")
        << ",\"maxCapital\":" << jnum(std::min(o.advShare * d.value[L * N + x.i], o.money > 0 ? o.capital : INFINITY), "%.2f") << ",\"cost\":" << jnum(x.cost)
        << ",\"costAmount\":" << jnum(x.cost * x.value, "%.4g") << ",\"stampFree\":" << (costs.stampFree.count(d.tickers[x.i]) ? "true" : "false") << ",\"rank\":" << x.rank + 1
        << ",\"sigma\":" << jnum(d.sigma[L * N + x.i]) << "}";
    };
    for (std::size_t q = 0; q < bk.final.size(); ++q) writeOrder(q, bk.final[q]);
    // The rescan's positions: each held on while holding it from now is expected to gain (judged on its bracket learnt
    // from the price now, over the sessions it has left); one that is not is left out, and the bridge sells it. A share
    // kept keeps the bracket it was bought with (none written): the bracket re-learnt from the price now sat closer to
    // it, twice the stop-outs in the UK's year replayed (161 against 120) for the same return within noise.
    std::vector<std::pair<std::size_t, std::array<double, 9>>> heldLv;  // each position's bracket learnt from now
    if (rescan) {
      std::size_t q = bk.final.size();
      LvScratch hw;
      for (std::size_t i = 0; i < N; ++i) {
        const auto h = heldLeft.find(d.tickers[i]);
        if (h == heldLeft.end()) continue;
        const auto lv = learnLv(L, i, hw, h->second);
        heldLv.push_back({i, lv});
        if (!(lv[5] >= 0 && lv[2] > 0 && lv[1] > 0)) continue;
        f << (q++ ? "," : "") << "{\"ticker\":" << jstr(d.tickers[i]) << ",\"held\":true,\"close\":" << jnum(d.Cf[L * N + i]) << ",\"bracketTake\":null,\"bracketStop\":null"
          << ",\"days\":" << std::size_t(lv[8]) << ",\"expected\":" << jnum(lv[2]) << ",\"sigma\":" << jnum(d.sigma[L * N + i]) << "}";
      }
    }
    // The watchlist: the ranked shares after the target, each with its own learnt trade (its buy limit, bracket and
    // holding, as an order's), only those expected to gain after their round trip, best first. Not placed at the open:
    // the bridge's 5-minute checks buy one once its price comes down to its limit while a slot of the book is free.
    f << "],\"watch\":[";
    {
      for (std::size_t q = 0; q < bk.watch.size(); ++q) writeOrder(q, bk.watch[q]);
    }
    f << "]";
    // The rescan's levels: every position's take-profit and stop learnt from the price now over the sessions it has left,
    // held on or not: the one
    // expected to gain most, else the one that costs it least. A position with too few days to learn from gets the
    // median learnt stop distance of the others (in its own sigmas), or with none the widest a position may have
    // (kHeldStopMax): every position has a stop.
    if (rescan) {
      std::vector<double> sds;
      for (const auto& [i, lv] : heldLv)
        if (lv[5] >= 0 && lv[1] > 0) sds.push_back((1 - lv[1] / d.Cf[L * N + i]) / d.sigma[L * N + i]);
      std::sort(sds.begin(), sds.end());
      const double sdStop = sds.empty() ? kHeldStopMax : sds[sds.size() / 2];
      f << ",\"levels\":[";
      std::size_t q = 0;
      for (const auto& [i, lv] : heldLv) {
        const double c0 = d.Cf[L * N + i], s0 = d.sigma[L * N + i];
        if (!(c0 > 0 && std::isfinite(s0) && s0 > 0)) continue;
        const bool has = lv[5] >= 0, stopLearnt = has && lv[1] > 0;
        const double stop = stopLearnt ? lv[1] : sdStop * s0 < 1 ? c0 * (1 - sdStop * s0) : 0.0;
        f << (q++ ? "," : "") << "{\"ticker\":" << jstr(d.tickers[i]) << ",\"close\":" << jnum(c0) << ",\"sigma\":" << jnum(s0) << ",\"take\":" << (has && lv[0] > 0 ? jnum(lv[0]) : "null")
          << ",\"stop\":" << (stop > 0 ? jnum(stop) : "null") << ",\"stopLearnt\":" << (stopLearnt ? "true" : "false")
          << ",\"days\":" << (has ? std::size_t(lv[8]) : heldLeft.at(d.tickers[i])) << ",\"expected\":" << (has ? jnum(lv[2]) : "null") << "}";
      }
      f << "]";
    }
    f << ",\"technical\":null";
    // The day's candidates, the most promising first: the 5-minute checks search them before the rest of the market.
    f << ",\"candidates\":[";
    {
      for (std::size_t r = 0; r < dayList.size(); ++r) {
        const std::size_t i = dayList[r].second;
        f << (r ? "," : "") << "{\"ticker\":" << jstr(d.tickers[i]) << ",\"rank\":" << r + 1 << ",\"score\":" << jnum(dayList[r].first) << ",\"close\":" << jnum(d.Cf[L * N + i]) << "}";
      }
    }
    f << "]}\n";
  };
  if (rescan && !o.net.empty()) net.load(o.net);
  if (!o.books.empty()) std::filesystem::create_directories(o.books);
  // The model learns through the warm-up's days too (walk-forward: each day only what was known by its close), so it
  // trades from the first day on what the data's first year taught it, not from nothing.
  const std::size_t first = std::max(strat::kNnFirst, d.entryFrom);
  if (!rescan) {  // the actors: every share learns its viable trades on the days the behaviour samples, each in turn on
                  // its own replayed days (worked out once), all shares at once across the threads
    const double c0 = clock();
    std::vector<std::vector<LvGot>> got(N);
    backend->parallelFor(N, [&](std::size_t a, std::size_t e) {
      thread_local LvScratch w;
      for (std::size_t i = a; i < e; ++i)
        for (std::size_t t = first; t < T; ++t)
          if (t % nnEvery == start % nnEvery && in[t * N + i] && viable(t, i, o.capital)) got[i].push_back(lvOf(t, i, w));
    });
    for (std::size_t i = 0; i < N; ++i)
      for (const auto& x : got[i]) lvKeep(x, i);
    prof.learn += clock() - c0;
  }
  for (std::size_t t = first; t < start && !rescan; ++t) learn(t, 2);
  for (std::size_t t = start; t + 1 < T && !rescan; ++t) {
    decide(t);
    // the evening's book as the bridge would have had it (the calibration's refits left to the backtest's own days)
    if (!o.books.empty()) {  // and its network (the replay's rescans shape with that evening's, as the bridge's do)
      writeBook(bookAt(t, false), t, o.books + "/" + d.days[t] + ".json");
      net.save(o.books + "/" + d.days[t] + ".net");
    }
    const std::size_t u = t + 1;
    double day = 0, dayCost = 0;  // dayCost: the day's round trips (netrec: every trade's; else the buy-backs' only)
    std::vector<std::size_t> done;
    // hold: the trades held from earlier sessions under the bracket fixed at their buy, through day u: an open through
    // the stop sells at the open (its slip), an open over the take-profit at the open; else the stop first, then the
    // take-profit (the value traded over it covering the order); the close of its last session otherwise
    for (auto it = carry.begin(); it != carry.end();) {
      const std::size_t i = it->first;
      Carry& c = it->second;
      Row& r = rows[c.row];
      const double Oj = d.O[u * N + i], Hj = d.H[u * N + i], Lj = d.L[u * N + i], Cj = d.Cf[u * N + i], sj = slipAt(u, i);
      double X = 0;
      bool out = false, hit = false;
      if (Oj > 0 && Hj > 0 && Lj > 0 && Cj > 0) {
        if (c.sl > 0 && Oj <= c.sl) X = Oj * sj, out = hit = true;
        else if (c.tk > 0 && Oj >= c.tk) X = Oj, out = true;
        else if (c.sl > 0 && Lj <= c.sl && !(c.tk > 0 && Hj >= c.tk && valueOver(u, i, c.tk) >= o.capital && d.highFirst(u, i))) X = c.sl * sj, out = hit = true;
        else if (c.tk > 0 && Hj >= c.tk && valueOver(u, i, c.tk) >= o.capital) X = c.tk, out = true;
      }
      if (!out && c.left <= 1) X = Cj > 0 ? Cj : c.mark, out = true;
      if (out) {
        day += (X / c.mark - 1) * r.frac * r.w;
        r.exit = X, r.ret = X / r.entry - 1, r.closed = true, r.stopped = hit, r.days = u - r.since;
        if (hit) ++nStopsDay;
        else if (c.tk > 0 && X >= c.tk) ++nTakes;
        done.push_back(c.row);
        it = carry.erase(it);
        continue;
      }
      if (Cj > 0) day += (Cj / c.mark - 1) * r.frac * r.w, c.mark = Cj;
      --c.left, ++it;
    }
    // the book's orders: each its part of the money (1/k; --money: its amount at the evening's learnt count), into the money the
    // held ones leave (mcgrow: every order the simulation chose, the held ones aside)
    const double wNew = o.money > 0 ? (countAt[t] ? amountAt(t) / o.money : 0.0) : 1.0 / double(k);
    double free = P["mcgrow"] > 0 ? double(target.size()) * wNew : 1.0;
    if (!(P["mcgrow"] > 0))
      for (const auto& [ci, cc] : carry) free -= rows[cc.row].w;
    std::size_t kept = 0;  // --money: the list's orders kept (paying after their costs), at most the evening's count
    for (std::size_t rank = 0; rank < target.size() && wNew > 0 && free >= wNew - 1e-9 && (!(o.money > 0) || kept < countAt[t]); ++rank) {
      const std::size_t i = target[rank];
      if (carry.count(i)) continue;
      Row r;
      r.t = t, r.i = i, r.rank = rank, r.w = wNew;
      r.limit = tradeLv(t, i)[3], r.fcTrade = tradeLv(t, i)[2], r.fcSim = simMean[i];
      const bool dayEntry = tradeLv(t, i)[4] > 0;
      r.take = takeOf(t, i), r.stop = stopOf(t, i), r.close = d.Cf[t * N + i], r.sigma = d.sigma[t * N + i], r.dayEntry = dayEntry;
      {  // the order's chances as known on the day; its costs (only here, the order final: at its amount), and, as the final
         // list's, an order they make a loss dropped
        const double v = d.value[t * N + i];
        r.cost = costs.roundTrip(std::isfinite(v) && v > 0 ? std::min(amountAt(t), o.advShare * v) : amountAt(t), d.tickers[i], d.Cf[t * N + i] / unit);
        const auto pr = tradeProbs(t, i, r.cost);
        r.pfB = pr[0] > 0 ? pr[1] / pr[0] : kNaN, r.pgB = pr[1] > 0 ? pr[6] / pr[1] : kNaN;
        r.expected = expectedNet(t, i, r.cost, r.pfB);
        if (!pays(i, r.expected)) continue;
        ++kept;
        r.sigPct = of > 1 ? double(rank) / double(of - 1) : 0.0;
        r.sigZ = sigZof(t, i);
        std::tie(r.sigRun, r.sigDist) = stretchOf(t, i);
        if (t >= calibAt + 21) calibFit(t, rows);
        calibrate(r);
      }
      if (trace) std::fprintf(trace, "%s,%s,%.6g,%.8g,%zu\n", d.days[t].c_str(), d.tickers[i].c_str(), r.limit / d.Cf[t * N + i] - 1, r.expected, rank);
      const auto bar = buyBar(u, i);
      const double O = bar.O, C = d.Cf[u * N + i], Lo = bar.L;
      // bought at the entry's price under the limit; entryday: else at the limit once the rest of the day reaches it, only on
      // the value traded under it, at the order's size, as its take-profit
      nStale += d.O[u * N + i] > 0 && !(O > 0);
      const double E = !(O > 0) ? 0.0 : O <= r.limit && bar.traded() ? O : dayEntry && Lo > 0 && Lo < r.limit && valueUnderBar(bar.H, Lo, bar.V, r.limit) >= o.capital ? r.limit : 0.0;
      if (E > 0 && E < O) ++tradeDayEntries;
      if (E > 0) {
        r.filled = true, r.entry = E, r.since = u;
        r.frac = fracOf(t, i);
        if (E == O) r.frac = std::min(r.frac, entryPart(bar, amountAt(t) > 0 ? amountAt(t) : learnCap));  // as it goes in: at most what that bar traded
        r.trip = tripOf(t, i, amountAt(t)) * r.frac;
        free -= wNew;
        {  // under its bracket, fixed from the decision's close when the order is made (the very prices the bridge places):
          // sold at the first level touched, else at the close of its last session. A day that touched both counts the stop
          // (a daily bar does not say which came first). A stop the open is already through sells at the open (its slip).
          const double Hi = bar.H;
          const double tk = takeOf(t, i), sl = stopOf(t, i);
          if (sl > 0) tradeStops.push_back(100 * (1 - sl / E));
          if (d.sigma[t * N + i] > 0) {
            const double c0 = d.refAt(t * N + i), s0 = d.sigma[t * N + i];
            tradeAs.push_back(tk > 0 ? (tk / c0 - 1) / s0 : 0.0), tradeBs.push_back(sl > 0 ? (1 - sl / c0) / s0 : 0.0);
            tradeEs.push_back((r.limit / c0 - 1) / s0);
          }
          const double ret = dayOutcome(u, i, E, tk, sl, o.capital);
          if (sl > 0 && Lo > 0 && Lo <= sl) ++nStopsDay;
          else if (tk > 0 && Hi >= tk) ++nTakes;
          // hold: neither level reached on its first day and a longer holding period learnt: held overnight under its
          // bracket (its round trip paid now: the record after costs)
          const std::size_t hz = holdOf(t, i);
          r.hold = hz;
          tradeHs.push_back(hz);
          const bool late = E < O - 1e-12;
          const bool tHit = tk > 0 && (late ? tk > E && C >= tk : O >= tk || (Hi >= tk && valueOverBar(Hi, Lo, bar.V, tk) >= o.capital));
          const bool sHit = sl > 0 && Lo > 0 && Lo <= sl;
          if (hz > 1 && !tHit && !sHit && C > 0) {
            day += (C / E - 1) * r.frac * r.w, dayCost += r.trip * r.w;
            carry[i] = Carry{rows.size(), tk, sl, C, hz - 1};
          } else {
            day += ret * r.frac * r.w, dayCost += r.trip * r.w;
            r.exit = E * (1 + ret), r.ret = ret, r.closed = true, r.days = 0;
            done.push_back(rows.size());
          }
        }
      }
      rows.push_back(r);
    }
    daily.push_back(day - dayCost);
    dailyDays.push_back(d.days[u]);
    for (std::size_t x : done) learnt.add(rows[x]);
  }
  decide(T - 1);  // the next session's target
  if (!rescan && !o.net.empty()) net.save(o.net);  // the evening's network, for the session's rescans
  if (trace) std::fclose(trace);

  // ------------------------------------------------------------------ the backtest's record
  double w = 0, s1 = 0, s2 = 0, peak = 0, dd = 0;
  for (double x : daily) {
    w += std::log1p(x), s1 += x, s2 += x * x;
    peak = std::max(peak, w), dd = std::max(dd, 1 - std::exp(w - peak));
  }
  const double nD = double(daily.size()), mean = nD ? s1 / nD : 0, sd = nD ? std::sqrt(std::max(0.0, s2 / nD - mean * mean)) : 0;
  const double annual = nD ? std::expm1(w * 252.0 / nD) : 0, sharpe = sd > 0 ? mean / sd * std::sqrt(252.0) : 0;
  double nFilled = 0, sumTrade = 0, nWin = 0;
  for (const auto& r : rows)
    if (r.filled) nFilled += 1, sumTrade += r.ret, nWin += r.ret > 0;

  // tradebracket: the probabilities against what happened, on the orders decided once the signal's chances were
  // learnt (each from a fit on earlier orders only): the Brier score of the final chance (a fill times a gain over
  // the costs) from the replay alone and calibrated on the signals, and the orders in fifths of the calibrated chance
  // (its mean, the share that did gain over the costs, the mean return after costs per order).
  std::string probJson = "null";
  {
    std::vector<std::array<double, 4>> pc;  // calibrated final, replay final, outcome, net return
    double nFl = 0, bGr = 0, bGc = 0, bS = 0;
    for (const auto& r : rows) {
      if (!std::isfinite(r.pSig) || (r.filled && !r.closed)) continue;
      const double y = r.filled && r.ret > r.cost ? 1.0 : 0.0;
      pc.push_back({r.pFill * r.pGain, r.pfB * r.pgB, y, r.filled ? r.ret - r.cost : 0.0});
      if (r.filled) nFl += 1, bGr += (r.pgB - y) * (r.pgB - y), bGc += (r.pGain - y) * (r.pGain - y), bS += (r.pSig - y) * (r.pSig - y);
    }
    if (pc.size() >= 50) {
      double br = 0, bc = 0, base = 0;
      for (const auto& x : pc) bc += (x[0] - x[2]) * (x[0] - x[2]), br += (x[1] - x[2]) * (x[1] - x[2]), base += x[2];
      const double n = double(pc.size());
      base /= n;
      std::sort(pc.begin(), pc.end(), [](const auto& a, const auto& b) { return a[0] < b[0]; });
      std::printf("strategy: the probabilities against the outcome, %zu orders decided after the signal's chances were learnt (%.1f%% gained over their costs):\n"
                  "strategy:   final chance (fill x gain over costs): Brier %.4f from the replay alone, %.4f calibrated on the signals (%.4f always the base rate)\n"
                  "strategy:   once filled (%.0f): Brier %.4f the replay's chance of a gain, %.4f calibrated with the signal, %.4f the signal alone\n",
                  pc.size(), 100 * base, br / n, bc / n, base * (1 - base), nFl, nFl ? bGr / nFl : 0.0, nFl ? bGc / nFl : 0.0, nFl ? bS / nFl : 0.0);
      probJson = "{\"orders\":" + std::to_string(pc.size()) + ",\"baseRate\":" + jnum(base) + ",\"brierReplay\":" + jnum(br / n) + ",\"brierCalibrated\":" + jnum(bc / n) +
                 ",\"brierBase\":" + jnum(base * (1 - base)) + ",\"filled\":" + jnum(nFl) + ",\"brierGainReplay\":" + jnum(nFl ? bGr / nFl : kNaN) + ",\"brierGainCalibrated\":" + jnum(nFl ? bGc / nFl : kNaN) +
                 ",\"brierSignal\":" + jnum(nFl ? bS / nFl : kNaN) + ",\"fifths\":[";
      for (int q = 0; q < 5; ++q) {
        const std::size_t a0 = pc.size() * std::size_t(q) / 5, e0 = pc.size() * std::size_t(q + 1) / 5;
        double mp = 0, my = 0, mr = 0;
        for (std::size_t j = a0; j < e0; ++j) mp += pc[j][0], my += pc[j][2], mr += pc[j][3];
        const double m = double(std::max<std::size_t>(1, e0 - a0));
        std::printf("strategy:   fifth %d: chance %.1f%%, gained %.1f%%, %+.3f%% an order after costs (%zu orders)\n", q + 1, 100 * mp / m, 100 * my / m, 100 * mr / m, e0 - a0);
        probJson += std::string(q ? "," : "") + "{\"chance\":" + jnum(mp / m) + ",\"gained\":" + jnum(my / m) + ",\"perOrder\":" + jnum(mr / m) + ",\"orders\":" + std::to_string(e0 - a0) + "}";
      }
      probJson += "]}";
    }
  }

  const std::string techJson = "null";  // no technical signals: the market itself

  if (const char* tl = std::getenv("X_TRADELOG")) {
    std::ofstream f(tl);
    f << "date,ticker,rank,limit,expected,filled,entry,exit,days,ret,take,stop,close,sigma,dayentry,cost,p_fill_replay,p_gain_replay,signal_pct,signal_z,run5,dist20,forecast_trade,forecast_sim,p_fill,p_gain,p_signal,hold\n";
    for (const auto& r : rows) {
      f << d.days[r.t + 1] << ',' << d.tickers[r.i] << ',' << r.rank << ',' << jnum(r.limit) << ',' << jnum(r.expected) << ',' << (r.filled ? 1 : 0) << ','
        << jnum(r.entry) << ',' << jnum(r.exit) << ',' << r.days << ',' << jnum(r.filled ? r.ret : 0.0)
        << ',' << jnum(r.take) << ',' << jnum(r.stop) << ',' << jnum(r.close) << ',' << jnum(r.sigma) << ',' << (r.dayEntry ? 1 : 0)
        << ',' << jnum(r.cost) << ',' << jnum(r.pfB) << ',' << jnum(r.pgB) << ',' << jnum(r.sigPct) << ',' << jnum(r.sigZ) << ',' << jnum(r.sigRun) << ',' << jnum(r.sigDist) << ',' << jnum(r.fcTrade) << ',' << jnum(r.fcSim) << ',' << jnum(r.pFill) << ',' << jnum(r.pGain) << ',' << jnum(r.pSig) << ',' << r.hold;
      f << '\n';
    }
    std::ofstream g(std::string(tl) + ".days");
    g << "date,ret\n";
    for (std::size_t x = 0; x < daily.size(); ++x) g << dailyDays[x] << ',' << jnum(daily[x], "%.8g") << '\n';
  }

  const double cCheck = clock();
  // ------------------------------------------------------------------ the nested Monte Carlo
  // The resets on the real market: at each rebalance with a full horizon after it, the simulated futures of the book
  // and the real one through the same simulator.
  double mcCover = 0, mcPit = 0, mcSim = 0, mcReal = 0, mcSxy = 0, mcSxx = 0, mcSyy = 0, mcN = 0;
  {
    strat::McReset rr;
    for (std::size_t x = 0; x < resets.size(); ++x) {
      const std::size_t t0 = resets[x].first;
      const auto& list = resets[x].second;
      if (t0 + mc.horizon >= T || list.empty()) continue;
      std::vector<strat::McOrder> ords;
      for (std::size_t i : list) ords.push_back(orderOf(t0, i, mcCost, amountAt(t0)));
      strat::mcRun(d, t0, list, ords, k, mc, *backend, rr, resetSc[x]);
      const double real = strat::mcReal(d, t0, list, ords, k, mc);
      double below = 0, m = 0;
      for (double b : rr.book) below += b < real ? 1.0 : b == real ? 0.5 : 0.0, m += b;
      m /= double(rr.book.size());
      const double p5 = strat::mcQuantile(rr.book, 0.05), p95 = strat::mcQuantile(rr.book, 0.95);
      mcCover += real >= p5 && real <= p95, mcPit += below / double(rr.book.size()), mcSim += m, mcReal += real, mcN += 1;
      mcSxy += m * real, mcSxx += m * m, mcSyy += real * real;
    }
  }
  const double mcCorr = mcN > 2 ? (mcSxy / mcN - mcSim / mcN * mcReal / mcN) /
                                       std::sqrt(std::max(1e-30, (mcSxx / mcN - (mcSim / mcN) * (mcSim / mcN)) * (mcSyy / mcN - (mcReal / mcN) * (mcReal / mcN))))
                                 : kNaN;

  const std::size_t L = T - 1;
  const Book B = bookAt(L, true);
  const auto finalP = [](const Order& x) { return std::isfinite(x.cFill) && std::isfinite(x.cGain) ? x.cFill * x.cGain : 0.0; };  // the report
  const auto &orders = B.orders, &final = B.final;
  const double* mcNext = B.mcNext;
  prof.check = clock() - cCheck;
  if (std::getenv("X_PROFILE"))
    std::fprintf(stderr, "profile: the share actors' learning %.2fs, features %.2fs, network training %.2fs, samples %.2fs, selection %.2fs, the check and orders %.2fs\n",
                 prof.learn, prof.feat, prof.train, prof.sample, prof.select, prof.check);
  const double holdDays = double(mc.horizon);
  // ------------------------------------------------------------------ report (the evening's run; the rescan writes its orders only)
  if (!rescan) {
  // ------------------------------------------------------------------ report
  const std::string cur = uk ? "GBP" : M == "US" ? "USD" : M == "APAC" ? "AUD" : "EUR";
  std::printf("strategy: %s (%s) on %s, back end %s; %zu shares, %s .. %s%s%s\n", "model", strategy->about().c_str(), M.c_str(), backend->about().c_str(), N,
              d.days.front().c_str(), d.days.back().c_str(), note.empty() ? "" : "; ", note.c_str());
  if (units) std::printf("strategy: %zu bars put in their share's latest price unit (pence and pounds)\n", units);
  if (outliers) std::printf("strategy: %zu bad bars dropped (an impossible low or high for the day), the last real close rolled over them\n", outliers);
  std::printf("strategy: the account (%s .. %s, %zu slots of %s %.0f): %+.1f%% a year, Sharpe %.2f, max drawdown %.1f%%, after costs\n",
              dailyDays.empty() ? "-" : dailyDays.front().c_str(), dailyDays.empty() ? "-" : dailyDays.back().c_str(), k, cur.c_str(), o.capital, 100 * annual, sharpe, 100 * dd);
  std::printf("strategy:   %zu orders, %.0f bought (%.0f%%); a trade on average %+.2f%% before costs, %.0f%% gained, held %.1f sessions\n", rows.size(), nFilled,
              rows.empty() ? 0.0 : 100 * nFilled / double(rows.size()), nFilled ? 100 * sumTrade / nFilled : 0.0, nFilled ? 100 * nWin / nFilled : 0.0, learnt.holdDays(1.0));
  {  // the forecasts' accuracy: each order's expected return after its costs (as decided) against what it made after them
     // (0 unfilled), on average and by the forecast's fifths, lowest to highest (the top fifth against the bottom in its
     // standard errors: a forecast that knows the better orders from the worse shows it here)
    std::vector<std::pair<double, double>> fy;
    for (const auto& r : rows)
      if (!r.filled || r.closed) fy.emplace_back(r.expected, r.filled ? r.ret - r.cost : 0.0);
    if (fy.size() >= 50) {
      std::sort(fy.begin(), fy.end());
      double mf = 0, my = 0, q[5][3] = {};
      for (std::size_t j = 0; j < fy.size(); ++j) {
        const std::size_t b = std::min<std::size_t>(4, 5 * j / fy.size());
        mf += fy[j].first, my += fy[j].second, q[b][0] += 1, q[b][1] += fy[j].second, q[b][2] += fy[j].second * fy[j].second;
      }
      mf /= double(fy.size()), my /= double(fy.size());
      const auto m = [&](int b) { return q[b][1] / q[b][0]; };
      const auto v = [&](int b) { return std::max(0.0, q[b][2] / q[b][0] - m(b) * m(b)) / q[b][0]; };
      const double se = std::sqrt(v(0) + v(4));
      const auto& bh = net.behaviour();
      std::printf("strategy:   its forecasts: %zu orders forecast %+.3f%% each after their costs, made %+.3f%%; by the forecast's fifths, lowest to highest, "
                  "they made %+.3f%% %+.3f%% %+.3f%% %+.3f%% %+.3f%% (the top against the bottom t %.1f); the forecast the behaviour's, calibrated on "
                  "its record: what its trades made, in their volatilities, %+.3f + %.2f x its forecast%s\n",
                  fy.size(), 100 * mf, 100 * my, 100 * m(0), 100 * m(1), 100 * m(2), 100 * m(3), 100 * m(4), se > 0 ? (m(4) - m(0)) / se : 0.0, bh.ca, bh.cb,
                  bh.calibrated ? "" : " (no record yet: its own learnt trade's less its round trip)");
    }
  }
  const auto bracketSpread = [](std::vector<double> v) {  // the median and the 10-90% range
    std::sort(v.begin(), v.end());
    const auto at = [&](double q) { return jnum(v[std::size_t(q * double(v.size() - 1))], "%.2f"); };
    return "median " + at(0.5) + " (10-90%: " + at(0.1) + " to " + at(0.9) + ")";
  };
  if (staleOpen)
    std::printf("strategy:   orders not bought for want of a known price as they went in: %zu\n", nStale);
  std::printf("strategy:   the funnel: %zu share-days of the whole market, %zu viable, %zu candidates whose trades were learnt and simulated\n", funnel[0], funnel[1], funnel[2]);
  std::printf("strategy:   share-days left out as one share costs more than an order: %zu\n", nPricey);
  std::printf("strategy:   take-profits not counted for want of volume over them (the value traded over the level under the order's): %zu\n", nTakeThin);
  std::printf("strategy:   each trade's own buy and bracket, learnt from its share's last %zu sessions in its own daily volatility (buy limit, at its entry or all day, take-profit and stop as one choice): buy limit %s vol from the close, %zu bought during the day at it; take-profit %s vol over the close, stop %s vol under (0: none); the stop under the price paid (%%) %s\n",
                tradeW, tradeEs.empty() ? "none" : bracketSpread(tradeEs).c_str(), tradeDayEntries, tradeAs.empty() ? "none" : bracketSpread(tradeAs).c_str(), tradeBs.empty() ? "none" : bracketSpread(tradeBs).c_str(), tradeStops.empty() ? "none" : bracketSpread(tradeStops).c_str());
  if (holding)
  {
    std::map<std::size_t, std::size_t> byH;
    for (std::size_t h : tradeHs) ++byH[h];
    std::string learntH;
    for (const auto& [h, n] : byH) learntH += (learntH.empty() ? "" : ", ") + std::to_string(h) + (h == 1 ? " session " : " sessions ") + std::to_string(n);
    std::printf("strategy:   held up to %zu sessions under its bracket (fixed at its buy, working at IBKR: %zu at the take-profit, %zu at the stop-loss, the rest at the close of its last session); each trade's holding period learnt: %s\n",
                holdN, nTakes, nStopsDay, learntH.empty() ? "none" : learntH.c_str());
  }
  else
    std::printf("strategy:   intraday: every share bought as the session's buys go in and sold the same day (%s); nothing held overnight\n",
                (std::to_string(nTakes) + " at the take-profit, " + std::to_string(nStopsDay) + " at the stop-loss, the rest in the closing auction").c_str());
  {
    std::printf("strategy: nested Monte Carlo: %.0f resets on the real market, every run of %zu real days in the %zu before as a future (up to %zu); "
                "the real book fell in the simulated 5-95%% band %.0f%% of the time (90%% if honest), at percentile %.0f on average (50 if honest); "
                "the simulated mean %+.2f%% a period against the real %+.2f%% (correlation %.2f)\n",
                mcN, mc.horizon, mc.window, mc.window + 2 - mc.horizon, mcN ? 100 * mcCover / mcN : 0.0, mcN ? 100 * mcPit / mcN : 0.0, mcN ? 100 * mcSim / mcN : 0.0,
                mcN ? 100 * mcReal / mcN : 0.0, mcCorr);
    {
      const auto [a, b] = net.score(nnSamples, nnFirstTrained, T);
      std::printf("strategy: the ECGA conditional variance encoder on the Monte Carlo (each share's futures' drift and spread): trained on %zu days%s on %zu "
                  "share-days (walk-forward); its futures' CRPS %.4f against the plain Monte Carlo's %.4f (lower is better: %+.1f%%)\n",
                  net.trained, nnStep ? (" (every " + std::to_string(nnStep) + " session" + (nnStep > 1 ? "s" : "") + ", the day's bars taken in)").c_str() : " (the resets)",
                  nnSamples.size(), a, b, b > 0 ? 100 * (a / b - 1) : 0.0);
      if (net.trained) {  // its state, and its 1-jets on the last day along each share's intraday move (its last day's
                          // return and its move from the open: the fast ranks 7 and 10, as one unit direction)
        const auto st = net.state();
        features(L);
        double v[strat::kNF] = {};
        v[6] = v[9] = std::sqrt(0.5);
        std::vector<double> dm, ds, mm, ss;
        double tangent = 0;
        float S[strat::kNP];
        for (std::size_t i = 0; i < N; ++i) {
          if (!nnOk[i] || !strat::nnPaths(d, L, i, mc, S)) continue;
          const double D = strat::nnSpread(S);
          const auto j = net.jetOf(&nnF[i * strat::kNF], v);
          dm.push_back(std::fabs(j.dm) * D), ds.push_back(j.dls), mm.push_back(j.m * D), ss.push_back(std::exp(j.ls));
          tangent = std::max(tangent, std::fabs(j.tangent));
        }
        const auto q = [](std::vector<double> x, double p) {
          if (x.empty()) return 0.0;
          std::sort(x.begin(), x.end());
          return x[std::size_t(p * double(x.size() - 1))];
        };
        std::printf("strategy:   the encoder: curvature kappa %.3g (bounds %.3g-%.3g), conformal factors %.3g (grade 1: the drift) and %.3g (grade 2: the "
                    "spread), gauge %+.3f, weights %.3g (dispersion) and %.3g (gauge); each reset's points on the sphere %.3f apart (mean squared "
                    "chordal, band %.2g-%.2g, its loss %.2g); exact by construction: the frame's orthonormality residual %.1e, no grade-3 or grade-4 "
                    "part, |Y| = 1; on the last day, %zu shares: their drift over the horizon %+.2f%% to %+.2f%% (5%% and 95%%), their scale %.2f to "
                    "%.2f; the 1-jet along the intraday move: the drift moves %.3f%% (median, per unit) and the log scale %+.3f to %+.3f, tangent "
                    "residual %.1e\n",
                    st.kappa, strat::ecga::kLo, strat::ecga::kHi, st.alpha1, st.alpha2, st.gauge, st.lambdaDisp, st.lambdaGauge, st.disp,
                    strat::ecga::kTauLo * strat::ecga::kTauLo, strat::ecga::kTauHi * strat::ecga::kTauHi, st.band, st.ortho, mm.size(),
                    100 * q(mm, 0.05), 100 * q(mm, 0.95), q(ss, 0.05), q(ss, 0.95), 100 * q(dm, 0.5), q(ds, 0.05), q(ds, 0.95), tangent);
      }
      {  // the behaviour's gate on the candidates' trades that followed (its forecasts made before their outcomes): what
         // the ones it kept made after their costs against the ones it dropped
        const strat::NnGateRecord r(nnSamples, T);
        const auto &gn = r.n, &gs = r.s, &gb = r.b, &gw = r.w;
        std::printf("strategy:   its behaviour (what the trades that made money after their costs had in common), on the candidates' trades that followed: the "
                    "%.0f it kept (%.0f bought) made %+.3f%% each after their costs (%+.3f%% a bought one), the %.0f it dropped (%.0f bought) %+.3f%% (%+.3f%%) "
                    "(difference t %.1f); it filtered the candidates at %zu of the %zu resets it had forecast at (only while its record here, each forecast "
                    "made before its outcome, had kept the better trades by t %.0f or more), %s now (t %.1f)\n",
                    gn[1], gb[1], 100 * r.mean(1), gb[1] ? 100 * gs[1] / gb[1] : 0.0, gn[0], gb[0], 100 * r.mean(0), gb[0] ? 100 * gs[0] / gb[0] : 0.0, r.t(),
                    gateOn, gateResets, strat::NnProfile::kProve, net.filters() ? "filtering" : "not filtering", net.behaviour().proof);
        if (sure > 0)
          std::printf("strategy:   the buy rule: %zu candidates turned away, their expected return after costs not over %.3g of its standard errors\n", unsure, sure);
        const auto pc = [](double part, double whole) { return whole > 0 ? 100 * part / whole : 0.0; };
        std::printf("strategy:   its buy signals against the trades that made money after their costs (its forecasts made before their "
                    "outcomes): of the %.0f bought, %.0f made money; it had signalled %.0f%% of those, and %.0f%% of all bought; %.0f%% of the "
                    "signalled ones made money, %.0f%% of the others\n",
                    gb[0] + gb[1], gw[0] + gw[1], pc(gw[1], gw[0] + gw[1]), pc(gb[1], gb[0] + gb[1]), pc(gw[1], gb[1]), pc(gw[0], gb[0]));
        if (net.gated())
          std::printf("strategy:   its behaviour at the last reset (learnt on %zu of this market's trades and %zu of the other markets') against "
                      "what happened (each trait's fifths: this market's known trades' result after their costs against its lowest fifth, observed / "
                      "learnt, in daily volatilities): %s\n",
                      net.behaviour().nOwn, net.behaviour().nOther, net.behaviour().compare(nnSamples, T).c_str());
      }
      if (nnAdaptive)
        std::printf("strategy:   adaptive learning (resets every session, mcnnstep %zu): trained at %zu resets (%zu early, its error on the outcomes realised since had drifted), the last training kept at %zu\n",
                    nnStep, nnTrainings, nnDrifted, nnSkipped);
    }
    std::printf("strategy: the book chosen by the simulation at every reset: of every candidate, the %zu with the most expected log growth together on "
                  "the same futures (the days drawn from the %zu sessions before, each share's own trend taken out); %.0f%% of its picks were in the strategy's own top %zu\n",
                  k, mc.window, mcChosen ? 100.0 * double(mcFromTop) / double(mcChosen) : 0.0, k);
    if (std::isfinite(mcNext[0]))
      std::printf("strategy: the book over the next %zu sessions (from the last close): mean %+.2f%%, 5%% %+.2f%%, median %+.2f%%, 95%% %+.2f%%, a loss on %.0f%% of the futures\n",
                  mc.horizon, 100 * mcNext[0], 100 * mcNext[1], 100 * mcNext[2], 100 * mcNext[3], 100 * mcNext[4]);
  }
  std::printf("strategy: next session (after the close of %s; the list from the rebalance after the close of %s): %zu on the list, %zu after costs\n", d.days[L].c_str(),
              d.days[decided].c_str(), orders.size(), final.size());
  {
    std::printf("strategy: the orders ranked by their expected return after costs, each with its chances, P(net gain) = P(fill) x P(gain over the costs | fill), calibrated on the strategy's earlier orders:\n");
    for (const auto& x : final) {
      const auto& r = x.pr;
      const double fl = r[1] > 0 ? r[1] : 1;
      std::printf("strategy:   %-12s P(net gain) %4.1f%% = P(fill) %5.1f%% (as it goes in %5.1f%%) x P(net gain | fill) %5.1f%%; | fill: take-profit %5.1f%%, stop %5.1f%%, gain %5.1f%%, mean %+.2f%%; %0.f days\n",
                  d.tickers[x.i].c_str(), 100 * finalP(x), r[0] > 0 ? 100 * r[1] / r[0] : 0.0, 100 * r[2] / fl, 100 * r[6] / fl, 100 * r[3] / fl, 100 * r[4] / fl,
                  100 * r[5] / fl, 100 * r[7] / fl, r[0]);
    }
  }
  for (const auto& x : orders) {  // as the final step decided: its learnt expected return, its round trip when it fills
    const double cost = costs.roundTrip(x.value, d.tickers[x.i], x.close / unit), fill = tradeProbs(L, x.i, cost)[0] > 0 ? tradeProbs(L, x.i, cost)[1] / tradeProbs(L, x.i, cost)[0] : 1.0;
    const double gross = tradeLv(L, x.i)[2], after = gross - fill * cost;
    const bool kept = std::any_of(final.begin(), final.end(), [&](const Order& f) { return f.i == x.i; });
    std::printf("strategy:   %-12s rank %zu: expected %+.2f%% before costs, costs %.2f%% x fill %.0f%%: %+.2f%% after%s\n", d.tickers[x.i].c_str(), x.rank + 1, 100 * gross, 100 * cost,
                100 * fill, 100 * after, kept ? "" : after > 0 ? " (after the count)" : " (dropped)");
  }

  const strat::View last(d, decided, &in[decided * N], *backend);  // the target's day: its ranks and reasons
  if (!o.jsonOut.empty()) {
    std::ofstream f(o.jsonOut);
    std::size_t stocks = 0;
    for (std::size_t i = 0; i < N; ++i) stocks += in[L * N + i] != 0;
    f << "{\"model\":\"strategy\",\"strategy\":" << jstr("model") << ",\"about\":" << jstr(strategy->about()) << ",\"backend\":" << jstr(backendName)
      << ",\"asOf\":" << jstr(d.days[L]) << ",\"decided\":" << jstr(d.days[decided]) << ",\"stocks\":" << stocks << ",\"book\":\"hold\",\"slots\":" << (o.money > 0 ? countAt[L] : P["mcgrow"] > 0 ? std::max(k, target.size()) : k) << ",\"days\":" << holdN
      << ",\"costs\":{\"broker\":\"IBKR\",\"market\":" << jstr(M) << ",\"net\":true,\"atEnd\":true,\"capital\":" << jnum(o.capital) << ",\"stamp\":" << (uk ? "0.005" : "0")
      << ",\"stampFree\":" << costs.stampFree.size() << ",\"venues\":" << (costs.venue.empty() ? "false" : "true") << "}";
    f << ",\"params\":{";  // every parameter the model ran with (the page's parameters panel)
    {
      std::size_t q = 0;
      for (const auto& [pk, pv] : P) f << (q++ ? "," : "") << jstr(pk) << ":" << jnum(pv);
    }
    f << "}";
    f << ",\"backtest\":{\"from\":" << jstr(dailyDays.empty() ? "" : dailyDays.front()) << ",\"to\":" << jstr(dailyDays.empty() ? "" : dailyDays.back())
      << ",\"annualReturn\":" << jnum(annual) << ",\"sharpe\":" << jnum(sharpe) << ",\"maxDrawdown\":" << jnum(dd) << ",\"orders\":" << rows.size()
      << ",\"trades\":" << nFilled << ",\"avgTrade\":" << jnum(nFilled ? sumTrade / nFilled : 0.0) << ",\"winRate\":" << jnum(nFilled ? nWin / nFilled : 0.0)
      << ",\"holdDays\":" << jnum(holdDays);
    f << ",\"mc\":{\"resets\":" << mcN << ",\"horizon\":" << mc.horizon << ",\"window\":" << mc.window
        << ",\"coverage\":" << jnum(mcN ? mcCover / mcN : kNaN) << ",\"pit\":" << jnum(mcN ? mcPit / mcN : kNaN) << ",\"simMean\":" << jnum(mcN ? mcSim / mcN : kNaN)
        << ",\"realMean\":" << jnum(mcN ? mcReal / mcN : kNaN) << ",\"corr\":" << jnum(mcCorr) << ",\"next\":{\"mean\":" << jnum(mcNext[0]) << ",\"p5\":" << jnum(mcNext[1])
        << ",\"p50\":" << jnum(mcNext[2]) << ",\"p95\":" << jnum(mcNext[3]) << ",\"pLoss\":" << jnum(mcNext[4]) << "}";
    f << "}";
    f << ",\"probCheck\":" << probJson << ",\"technical\":" << techJson;
    f << "}";  // the backtest
    f << ",\"orders\":[";
    for (std::size_t q = 0; q < final.size(); ++q) {
      const auto& x = final[q];
      const double ifFilled = std::isfinite(x.fill) && x.fill > 0 ? x.net / x.fill : x.net;  // its return once bought
      f << (q ? "," : "") << "{\"ticker\":" << jstr(d.tickers[x.i]) << ",\"rank\":" << x.rank + 1 << ",\"of\":" << of << ",\"entry\":\"open\",\"entryDay\":" << (tradeLv(L, x.i)[4] > 0 ? "true" : "false") << ",\"limit\":" << jnum(x.limit / x.close - 1)
        << ",\"days\":" << holdOf(L, x.i) << ",\"holdDays\":" << jnum(holdDays)
        // the bracket as fractions of the last close (the page publishes no prices)
        << ",\"takeRel\":" << (takeOf(L, x.i) > 0 ? jnum(takeOf(L, x.i) / d.Cf[L * N + x.i] - 1) : "null")
        << ",\"stopRel\":" << (stopOf(L, x.i) > 0 ? jnum(stopOf(L, x.i) / d.Cf[L * N + x.i] - 1) : "null")
        // the bracket from the buy's limit: what the trade risks and aims for once bought
        << ",\"takeBuy\":" << (takeOf(L, x.i) > 0 && x.limit > 0 ? jnum(takeOf(L, x.i) / x.limit - 1) : "null")
        << ",\"stopBuy\":" << (stopOf(L, x.i) > 0 && x.limit > 0 ? jnum(stopOf(L, x.i) / x.limit - 1) : "null")
        << ",\"probs\":" << (x.pr[1] > 0 ? "{\"days\":" + jnum(x.pr[0]) + ",\"fill\":" + jnum(x.cFill) + ",\"auction\":" + jnum(x.pr[2] / x.pr[1]) + ",\"take\":" + jnum(x.pr[3] / x.pr[1]) + ",\"stop\":" + jnum(x.pr[4] / x.pr[1]) + ",\"gain\":" + jnum(x.pr[5] / x.pr[1]) + ",\"netGain\":" + jnum(x.cGain) + ",\"meanIfFilled\":" + jnum(x.pr[7] / x.pr[1]) + ",\"fillReplay\":" + jnum(x.pr[1] / x.pr[0]) + ",\"netGainReplay\":" + jnum(x.pr[6] / x.pr[1]) + ",\"signal\":" + jnum(x.cSig) + ",\"final\":" + jnum(x.cFill * x.cGain) + "}" : std::string("null"))
        << ",\"gross\":" << jnum(x.gross)
        << ",\"cost\":" << jnum(x.cost) << ",\"ifFilled\":" << jnum(ifFilled) << ",\"fill\":" << jnum(x.fill) << ",\"expected\":" << jnum(x.net)
        << ",\"amount\":" << jnum(x.value, "%.0f") << ",\"sigma\":" << jnum(d.sigma[L * N + x.i]);
      {  // its learnt trade in its own daily volatilities: the buy limit from the close, the take-profit over it, the stop under it
        const auto lv = tradeLv(L, x.i);
        const double c0 = d.Cf[L * N + x.i], s0 = d.sigma[L * N + x.i];
        const bool ok = c0 > 0 && std::isfinite(s0) && s0 > 0;
        f << ",\"learnt\":{\"limitSd\":" << (ok ? jnum((lv[3] / c0 - 1) / s0) : "null") << ",\"takeSd\":" << (ok && lv[0] > 0 ? jnum((lv[0] / c0 - 1) / s0) : "null")
          << ",\"stopSd\":" << (ok && lv[1] > 0 ? jnum((1 - lv[1] / c0) / s0) : "null") << ",\"allDay\":" << (lv[4] > 0 ? "true" : "false")
          << ",\"stopSlip\":" << (ok ? jnum(stopSlip * s0) : "null") << ",\"window\":" << tradeW << "}";
      }
      f
        << ",\"score\":" << jnum(score[x.i]) << ",\"reason\":" << jstr(strategy->reason(last, P, x.i));
      f << ",\"mc\":{\"p5\":" << jnum(x.p5) << ",\"p95\":" << jnum(x.p95) << ",\"pLoss\":" << jnum(x.pLoss) << ",\"horizon\":" << mc.horizon << "}";
      f << "}";
    }
    f << "],\"recent\":[";
    for (std::size_t x = daily.size() > 20 ? daily.size() - 20 : 0, q = 0; x < daily.size(); ++x, ++q)
      f << (q ? "," : "") << "{\"date\":" << jstr(dailyDays[x]) << ",\"day\":" << jnum(daily[x]) << "}";
    f << "]";
    // The account's growth (log scale) for the page's chart: at most 800 points.
    if (!daily.empty()) {
      std::vector<double> lw(1, 0.0);
      for (double x : daily) lw.push_back(lw.back() + std::log1p(x));
      const double lo = *std::min_element(lw.begin(), lw.end()), hi = std::max(*std::max_element(lw.begin(), lw.end()), lo + 1e-9);
      const std::size_t step = std::max<std::size_t>(1, lw.size() / 800);
      f << ",\"chart\":{\"series\":[{\"name\":" << jstr("model") << ",\"final\":" << jstr(jnum(std::exp(lw.back()), "%.2f") + "×") << ",\"y\":[";
      for (std::size_t x = 0, q = 0; x < lw.size(); x += step, ++q) f << (q ? "," : "") << jnum((lw[x] - lo) / (hi - lo), "%.4f");
      f << "]}],\"ticks\":[";
      std::size_t q = 0;
      for (double m : {0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0, 5.0, 10.0, 20.0, 50.0, 100.0})
        if (std::log(m) >= lo && std::log(m) <= hi) f << (q++ ? "," : "") << "{\"label\":" << jstr(jnum(m, "%g") + "×") << ",\"y\":" << jnum((std::log(m) - lo) / (hi - lo), "%.4f") << "}";
      f << "],\"years\":[";
      q = 0;
      for (std::size_t x = 0; x < dailyDays.size(); ++x)
        if (x == 0 || dailyDays[x].substr(0, 4) != dailyDays[x - 1].substr(0, 4))
          f << (q++ ? "," : "") << "{\"label\":" << jstr(dailyDays[x].substr(0, 4)) << ",\"x\":" << jnum(double(x) / double(std::max<std::size_t>(1, dailyDays.size() - 1)), "%.4f") << "}";
      f << "]}";
    }
    f << "}\n";
  }
  }
  // the learn cache: every trade learnt or read this run, for the next (a rescan leaves it as the evening wrote it; a
  // run that learnt and read nothing leaves it too: its empty file over the budget run's wiped the UK's, 18 Dec) (a
  // temporary file renamed: whole or not at all). A check's: its session's file with what it learnt added, the session's
  // other checks' entries all kept (each check learns its own minute's trades).
  const std::string& lcOut = rescan ? checksPath : lcPath;
  if (lcOn && !lcOut.empty() && (rescan ? lcMiss > 0 : lcHits + lcMiss > 0)) {
    const auto write = [&](const std::string& path, const std::vector<std::uint64_t>& cks) {
      std::filesystem::create_directories(std::filesystem::path(path).parent_path());
      const std::string tmp = path + ".tmp" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
      std::FILE* f = std::fopen(tmp.c_str(), "wb");
      if (!f) return;
      bool ok = true;
      for (const std::uint64_t ck : cks) {
        const auto& cv = lcNew.count(ck) ? lcNew.at(ck) : lcOld.at(ck);
        ok = ok && std::fwrite(&ck, sizeof ck, 1, f) == 1 && std::fwrite(cv.data(), sizeof(double), 9, f) == 9;
      }
      ok = std::fclose(f) == 0 && ok;
      if (ok) std::filesystem::rename(tmp, path);
      else std::filesystem::remove(tmp);
    };
    // the entries kept, in the file's order; then the ones this run added, in the keys' order (the same file for the
    // same run); every run writes them (the scan deletes a cache file its run did not write: a configuration, or a
    // month, not run). A check's: its session's one file, all its entries; the evening's: a file a month, the entries
    // it used (a month's file the same as the night before's unless the month learnt something new)
    std::vector<std::uint64_t> added;
    for (const auto& kv : lcNew)
      if (!lcOld.count(kv.first)) added.push_back(kv.first);
    std::sort(added.begin(), added.end());
    std::map<int, std::vector<std::uint64_t>> byMonth;
    for (const std::uint64_t ck : lcOrder)
      if (rescan || lcNew.count(ck)) byMonth[rescan ? 0 : lcMon.at(ck)].push_back(ck);
    for (const std::uint64_t ck : added) byMonth[rescan ? 0 : lcMon.at(ck)].push_back(ck);
    for (const auto& [m, cks] : byMonth) {
      char name[32];
      std::snprintf(name, sizeof name, "/%04d-%02d.bin", m / 100, m % 100);
      write(rescan ? lcOut : lcOut + name, cks);
    }
    std::printf("strategy: the per-trade learning: %zu read back from the learn cache, %zu learnt (%s)\n", lcHits, lcMiss, lcOut.c_str());
  }
  if (lcOn && !rescan) {  // this market's trades for the other markets' behaviour (a temporary file renamed: whole or not at all)
    std::filesystem::create_directories(lcDir);
    const std::string bp = std::string(lcDir) + "/behaviour.bin", tmp = bp + ".tmp" + std::to_string(::getpid());
    if (strat::nnSaveTrades(tmp, nnSamples, d.days)) std::filesystem::rename(tmp, bp);
    else std::filesystem::remove(tmp);
  }
  if (rescan && lcOn)
    std::printf("strategy: the check's per-trade learning: %zu read back from the learn cache, %zu learnt; its learners' actors: %zu read back, %zu written\n", lcHits, lcMiss,
                std::size_t(actorsRead), std::size_t(actorsWritten));
  if (!o.ordersOut.empty()) {
    writeBook(B, L, o.ordersOut);
    std::printf("strategy: the watchlist: %zu shares after the target expected to gain after their costs\n", B.watch.size());
  }
  if (!o.levels.empty()) {  // the desk's shares (the book's orders, the watchlist, --levels-for: those held), each day's learnt
    // bracket over its last 90 sessions: the buy limit, the take-profit and the stop as moves from that day's close (no
    // prices: the page's charts), empty where the share was not traded that day
    std::set<std::size_t> shares;
    for (const auto* l : {&B.final, &B.watch})
      for (const auto& x : *l) shares.insert(x.i);
    const auto codeOf = [](std::string x) { return x.substr(x.find_last_of(':') == std::string::npos ? 0 : x.find_last_of(':') + 1); };
    std::set<std::string> extra;
    std::stringstream ss(o.levelsFor);
    for (std::string x; std::getline(ss, x, ',');)
      if (!x.empty()) extra.insert(codeOf(x));
    for (std::size_t i = 0; i < N; ++i)
      if (extra.count(codeOf(d.tickers[i]))) shares.insert(i);
    std::ofstream f(o.levels);
    f << "{";
    std::size_t q = 0;
    for (std::size_t i : shares) {
      f << (q++ ? "," : "") << jstr(d.tickers[i]) << ":[";
      std::size_t r = 0;
      for (std::size_t t = L + 1 > 90 ? L + 1 - 90 : 0; t <= L; ++t) {
        const double c = d.Cf[t * N + i];
        if (!in[t * N + i] || !(c > 0)) continue;
        const auto lv = tradeLv(t, i);
        const auto rel = [&](double x) { return x > 0 ? jnum(x / c - 1, "%.5f") : std::string("null"); };
        f << (r++ ? "," : "") << "[" << jstr(d.days[t]) << "," << rel(lv[3]) << "," << rel(lv[0]) << "," << rel(lv[1]) << "]";
      }
      f << "]";
    }
    f << "}\n";
    std::printf("strategy: the desk's learnt brackets: %zu shares, their last 90 sessions\n", shares.size());
  }
  return 0;
}
