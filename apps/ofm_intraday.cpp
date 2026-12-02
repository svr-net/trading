// ofm_intraday: the intraday engine. No strategy and no filter: at every 5-minute check, every share's state, the real
// rest-of-day paths that followed similar states before (a nested simulation whose inner paths are the market's own),
// every bracket valued on them after the trade's costs, and the decision: buy (a slot free), re-bracket
// or sell an open trade, or nothing. Walk-forward: a day's decisions use only the days before it.
//
//   ofm_intraday --market UK --daily stocks.csv --bars DIR[,DIR] [--slots 5] [--capital 6000] [--warmup 60]
//                [--shrink 300] [--move 0.001] [--slip 10] [--stamp-free aim.txt] [--json out.json] [--trades trades.csv]
//
// The backtests (2 Dec 2026, after costs, no filter), with each order no more than a fifth of the share's usual
// 5-minute traded value: UK -3.2% a year (420 trades on 17 shares: +0.19% a trade before costs, 0.43% of round trip,
// a fifth of a slot filled on average), US -1.8% (93 trades: +0.09% before costs, 0.22% round trip). Earlier figures
// (+29% to +54% for UK) counted LSE traded values in pence as pounds: thin shares filled 100 times too large.
// A share is bought at most once a day, at the first check where it is worth its round trip (the time of day is part
// of the state, so when to buy is learnt with the rest). Tried and worse out of sample (with the pence error, so to be
// tried again): waiting when buying 5 to 30 minutes later had made more; a buy needing 1.5 or 2 round trips; selling
// early at a check; the bracket moved at every check without the --move threshold; only the stop moved.
//
// State at a check (after a bar's close, acting at the next bar's open): the time of day (6 parts of the session),
// the move since the day's open and over the last 30 minutes, both in the share's daily volatility (60 sessions of
// daily closes, up to the day before), and the bar's traded value against the share's usual (the median of its
// earlier bars). Each state is a cell; the cells' library holds, for each bracket (a take-profit and a stop, each a
// multiple of the daily volatility from the entry, or none), what the real paths after the states in it made from the
// next bar's open to the close: each bar walked along its likely path (an up bar open, low, high, close; a down bar
// open, high, low, close), a stop selling at its level less the slip (at the bar's open when it gaps through), the
// rest sold at the day's last bar. The library grows after each day's close with that day's states.
//
// A bracket's value: its shrunk mean (as if --shrink more cases made 0) less the trade's round trip (IBKR's
// commissions, taxes and fees at the order's amount, and the spread: slip basis points a side), for the part of the
// slot the order fills (at most a fifth of the share's usual 5-minute traded value). Buy: the best positive value
// among the shares with a free slot, highest first. Protection, at every check of an open trade: the best bracket from
// its current price, taken when it is worth --move more than the trade's own bracket valued from there (its prices'
// nearest levels); the take-profit set from it, the stop only ever raised. Everything still held sells at the close.
#include <algorithm>
#include <array>
#include <limits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
const std::vector<double> LEVELS{0.5, 1.0, 1.5, 2.0, 3.0, 0.0};  // sigma multiples; 0: none
constexpr std::size_t NL = 6, NB = NL * NL;                       // brackets: take x stop
constexpr std::size_t NT = 6, NZ = 8, NM = 5, NV = 3, NCELL = NT * NZ * NM * NV;
double gShrink = 300;  // --shrink

[[noreturn]] void die(const std::string& w) {
  std::cerr << "ofm_intraday: " << w << "\n";
  std::exit(2);
}

struct Bar {
  int t = 0;  // minutes since midnight
  double o = 0, h = 0, l = 0, c = 0, v = 0;
};
struct Day {
  std::vector<Bar> bars;
};
struct Share {
  std::string ticker;
  std::map<std::string, Day> days;           // date -> its bars
  std::map<std::string, double> sigma;       // date -> daily volatility known that morning
  std::map<std::string, double> usualValue;  // date -> median 5-minute traded value of earlier days
  bool stampFree = true;
};

std::vector<std::string> split(const std::string& s, char c) {
  std::vector<std::string> v;
  std::string x;
  std::istringstream in(s);
  while (std::getline(in, x, c)) v.push_back(x);
  return v;
}

// The round trip as a share of the amount, a side's spread included.
double roundTrip(const std::string& m, double amount, double price, bool stampFree, double slipBp) {
  if (!(amount > 0)) return 0;
  const double sh = price > 0 ? std::max(1.0, std::floor(amount / price)) : 1.0;
  double side = 0, extra = 0;
  if (m == "UK") side = std::max(1.0, 0.0005 * amount) + std::max(0.10, 0.000045 * amount) + 0.06, extra = stampFree ? 0 : 0.005 * amount;
  else if (m == "US") side = std::max(0.35, 0.0035 * sh) + 0.0005 * sh, extra = 0.0000278 * amount + std::min(8.30, 0.000166 * sh);
  else side = std::max(1.25, 0.0005 * amount) + 0.0001 * amount;
  return (2 * side + extra) / amount + 2 * slipBp / 1e4;
}

struct Lib {  // per cell and bracket: the count and the sum of the outcomes
  std::vector<double> n, s;
  Lib() : n(NCELL * NB, 0), s(NCELL * NB, 0) {}
  void add(std::size_t cell, std::size_t b, double r) { n[cell * NB + b] += 1, s[cell * NB + b] += r; }
  // a cell's bracket: its shrunk mean; NaN with fewer than 30 cases
  double mean(std::size_t cell, std::size_t b) const {
    const std::size_t q = cell * NB + b;
    return n[q] < 30 ? kNaN : s[q] / (n[q] + gShrink);
  }
};

std::size_t bucket(double x, const std::vector<double>& edges) {
  std::size_t b = 0;
  for (double e : edges) b += x > e;
  return b;
}

// The outcome of every bracket from the open of bar k on (entry at bar k's open), each bar along its likely path.
// out[b]: the return; NaN when the bar does not exist.
void outcomes(const std::vector<Bar>& bars, std::size_t k, double sigma, double slip, std::array<double, NB>& out) {
  out.fill(kNaN);
  if (k >= bars.size()) return;
  const double E = bars[k].o;
  if (!(E > 0)) return;
  const double last = bars.back().c;
  for (std::size_t a = 0; a < NL; ++a)
    for (std::size_t b = 0; b < NL; ++b) {
      const double tk = LEVELS[a] > 0 ? E * (1 + LEVELS[a] * sigma) : 0, sl = LEVELS[b] > 0 ? E * (1 - LEVELS[b] * sigma) : 0;
      double r = last / E - 1;
      for (std::size_t j = k; j < bars.size(); ++j) {
        const Bar& x = bars[j];
        const double pts[4] = {x.o, x.c >= x.o ? x.l : x.h, x.c >= x.o ? x.h : x.l, x.c};
        bool done = false;
        for (int p = 0; p < 4 && !done; ++p) {
          const double from = p == 0 ? (j == k ? E : x.o) : pts[p - 1], to = pts[p];
          if (sl > 0 && to <= sl) r = std::min(from, sl) * (1 - slip * sigma) / E - 1, done = true;
          else if (tk > 0 && to >= tk) r = std::max(from, tk) / E - 1, done = true;
        }
        if (done) break;
      }
      out[a * NL + b] = r;
    }
}

struct Pos {
  std::size_t share = 0;
  double entry = 0, frac = 1, cost = 0;
  std::size_t bracket = NB - 1;  // none, none
  double take = 0, stop = 0;     // the bracket's prices (0: none), set at the fill and moved by the 5-minute protection
  std::string bought;
};

}  // namespace

int main(int argc, char** argv) {
  std::string market = "UK", dailyPath, barsDirs, stampPath, jsonOut, tradesOut;
  std::size_t slots = 5, warmup = 60;
  double capital = 6000, slipBp = 10, slipStop = 0.1;
  bool brackets = true;
  double moveBy = 0.001;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto next = [&]() -> std::string { if (i + 1 >= argc) die("missing value for " + a); return argv[++i]; };
    if (a == "--market") market = next();
    else if (a == "--daily") dailyPath = next();
    else if (a == "--bars") barsDirs = next();
    else if (a == "--slots") slots = std::size_t(std::atoi(next().c_str()));
    else if (a == "--capital") capital = std::atof(next().c_str());
    else if (a == "--warmup") warmup = std::size_t(std::atoi(next().c_str()));
    else if (a == "--slip") slipBp = std::atof(next().c_str());
    else if (a == "--stamp-free") stampPath = next();
    else if (a == "--json") jsonOut = next();
    else if (a == "--trades") tradesOut = next();
    else if (a == "--move") moveBy = std::atof(next().c_str());  // a bracket moves when the new one is worth this much more (a return)
    else if (a == "--brackets") brackets = next() != "0";  // 0: no bracket, held to the close (or cut)
    else if (a == "--shrink") gShrink = std::atof(next().c_str());   // a cell's mean shrunk as if this many more cases made 0
    else die("unknown argument " + a);
  }
  if (dailyPath.empty() || barsDirs.empty()) die("usage: ofm_intraday --market UK --daily stocks.csv --bars DIR[,DIR] (see the source's head)");

  // the daily closes: each share's volatility known on each morning (60 sessions of log returns to the day before)
  std::map<std::string, std::vector<std::pair<std::string, double>>> closes;
  {
    std::ifstream in(dailyPath);
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      const auto p = split(l, ',');
      if (p.size() >= 6 && std::atof(p[5].c_str()) > 0) closes[p[1]].push_back({p[0], std::atof(p[5].c_str())});
    }
  }
  std::set<std::string> stampFree;
  if (!stampPath.empty()) {
    std::ifstream in(stampPath);
    for (std::string l; std::getline(in, l);) if (!l.empty()) stampFree.insert(split(l, ',')[0]);
  }
  std::vector<Share> shares;
  std::set<std::string> allDays;
  for (auto& [tk, cs] : closes) {
    std::sort(cs.begin(), cs.end());
    const auto c = tk.find(':');
    const std::string sym = c == std::string::npos ? tk : tk.substr(c + 1);
    Share s;
    s.ticker = tk, s.stampFree = market != "UK" || stampFree.count(tk);
    for (const auto& dir : split(barsDirs, ',')) {
      const fs::path d = fs::path(dir) / sym;
      if (!fs::exists(d)) continue;
      for (const auto& f : fs::directory_iterator(d)) {
        std::ifstream in(f.path());
        nlohmann::json j;
        try { in >> j; } catch (...) { continue; }
        if (!j.contains("days")) continue;
        for (auto it = j["days"].begin(); it != j["days"].end(); ++it) {
          Day day;
          double prev = kNaN;
          std::vector<std::pair<std::string, Bar>> rows;
          for (const auto& x : it.value()) {
            if (!x.is_array() || x.size() < 4) continue;
            Bar b;
            const std::string t = x[0].get<std::string>();
            b.t = std::atoi(t.substr(0, 2).c_str()) * 60 + std::atoi(t.substr(3, 2).c_str());
            b.h = x[1].get<double>(), b.l = x[2].get<double>(), b.c = x[3].get<double>();
            b.o = x.size() > 4 && x[4].is_number() && x[4].get<double>() > 0 ? x[4].get<double>() : kNaN;
            b.v = x.size() > 5 && x[5].is_number() ? x[5].get<double>() : kNaN;
            rows.push_back({t, b});
          }
          std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
          for (auto& [t, b] : rows) {
            if (!std::isfinite(b.o)) b.o = std::isfinite(prev) ? prev : b.c;
            prev = b.c;
            if (b.h > 0 && b.l > 0 && b.c > 0 && b.o > 0) day.bars.push_back(b);
          }
          if (day.bars.size() >= 2) s.days[it.key()] = std::move(day), allDays.insert(it.key());
        }
      }
      if (!s.days.empty()) break;
    }
    if (s.days.empty()) continue;
    // the volatility known each morning
    for (std::size_t q = 61; q < cs.size(); ++q) {
      double m = 0, m2 = 0;
      for (std::size_t r = q - 60; r < q; ++r) {
        const double x = std::log(cs[r].second / cs[r - 1].second);
        m += x, m2 += x * x;
      }
      m /= 60, m2 /= 60;
      s.sigma[cs[q].first] = std::sqrt(std::max(1e-10, m2 - m * m));
    }
    shares.push_back(std::move(s));
  }
  if (shares.empty()) die("no share has both daily bars and 5-minute bars");
  const std::vector<std::string> days(allDays.begin(), allDays.end());
  std::fprintf(stdout, "intraday: %s, %zu shares with 5-minute bars, %zu days (%s .. %s)\n", market.c_str(), shares.size(), days.size(), days.front().c_str(), days.back().c_str());

  // each share's usual 5-minute traded value: the median over its earlier days' bars (a running list, by day), in the
  // account's money (LSE prices are in pence)
  const double money = market == "UK" ? 0.01 : 1.0;
  for (auto& s : shares) {
    std::vector<double> vals;
    for (auto& [d, day] : s.days) {
      if (!vals.empty()) {
        std::vector<double> v = vals;
        std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
        s.usualValue[d] = v[v.size() / 2];
      }
      for (const auto& b : day.bars) if (std::isfinite(b.v) && b.v > 0) vals.push_back(b.v * b.c * money);
      if (vals.size() > 4000) vals.erase(vals.begin(), vals.begin() + long(vals.size() - 4000));
    }
  }

  const std::vector<double> zE{-2, -1, -0.5, 0, 0.5, 1, 2}, mE{-1, -0.3, 0.3, 1}, vE{0.5, 2};
  Lib lib;
  std::vector<Pos> open;
  std::vector<double> daily;
  std::vector<std::string> dailyDays;
  std::ofstream tl;
  if (!tradesOut.empty()) tl.open(tradesOut), tl << "date,ticker,bought,sold,entry,exit,frac,ret,cost,bracket\n";
  std::size_t nTrades = 0, nWin = 0, nRebr = 0;
  double sumRet = 0;
  for (std::size_t di = 0; di < days.size(); ++di) {
    const std::string& D = days[di];
    // the day's shares in it, their volatility and usual value known this morning
    struct Live { std::size_t s; const Day* day; double sigma, usual; };
    std::vector<Live> lv;
    for (std::size_t si = 0; si < shares.size(); ++si) {
      const auto dit = shares[si].days.find(D);
      const auto sg = shares[si].sigma.find(D);
      const auto uv = shares[si].usualValue.find(D);
      if (dit == shares[si].days.end() || sg == shares[si].sigma.end() || uv == shares[si].usualValue.end()) continue;
      lv.push_back({si, &dit->second, sg->second, uv->second});
    }
    const auto cellAt = [&](const Live& x, std::size_t k) -> long {
      const Day& day = *x.day;
      const Bar& b = day.bars[k];
      const int t0 = day.bars.front().t, t1 = day.bars.back().t;
      if (t1 <= t0 || !(x.sigma > 0)) return -1;
      const std::size_t tb = std::min<std::size_t>(NT - 1, std::size_t(double(b.t - t0) / double(t1 - t0 + 5) * NT));
      const double z = (b.c / day.bars.front().o - 1) / x.sigma;
      std::size_t j = k;
      while (j > 0 && day.bars[j].t > b.t - 30) --j;
      const double m = (b.c / day.bars[j].c - 1) / x.sigma;
      const double vr = std::isfinite(b.v) && x.usual > 0 ? b.v * b.c * money / x.usual : 1.0;
      return long(((tb * NZ + bucket(z, zE)) * NM + bucket(m, mE)) * NV + bucket(vr, vE));
    };
    // the day's decisions (after the warm-up): every 5-minute mark of the session, the shares' last finished bar
    double dayRet = 0;
    if (di >= warmup && !lv.empty()) {
      int tMin = 24 * 60, tMax = 0;
      for (const auto& x : lv) tMin = std::min(tMin, x.day->bars.front().t), tMax = std::max(tMax, x.day->bars.back().t);
      open.clear();
      std::vector<std::size_t> cursor(lv.size(), 0);  // each share's next bar not yet finished
      std::map<std::size_t, std::size_t> heldIx;       // lv index -> open position index
      const auto sell = [&](std::size_t p, double px, const std::string& why) {
        Pos& q = open[p];
        const double r = px / q.entry - 1;
        dayRet += (r - q.cost) * q.frac / double(slots);
        ++nTrades, nWin += r - q.cost > 0, sumRet += r - q.cost;
        if (tl) tl << D << ',' << shares[q.share].ticker << ',' << q.bought << ',' << why << ',' << q.entry << ',' << px << ',' << q.frac << ',' << r << ',' << q.cost << ',' << q.bracket << '\n';
        q.share = SIZE_MAX;
      };
      for (int T = tMin + 5; T <= tMax; T += 5) {
        // the bars finished by T: walk each share's bars, executing pending brackets of open trades
        std::vector<std::pair<double, std::size_t>> want;  // value, lv index
        for (std::size_t x = 0; x < lv.size(); ++x) {
          const auto& bars = lv[x].day->bars;
          while (cursor[x] < bars.size() && bars[cursor[x]].t + 5 <= T) {
            const std::size_t k = cursor[x]++;
            const auto h = heldIx.find(x);
            if (h == heldIx.end() || open[h->second].share == SIZE_MAX) continue;
            Pos& q = open[h->second];
            if (q.bought == "pending") {  // bought at this bar's open
              q.entry = bars[k].o, q.bought = std::to_string(bars[k].t / 60) + ":" + (bars[k].t % 60 < 10 ? "0" : "") + std::to_string(bars[k].t % 60);
              const std::size_t a = q.bracket / NL, bb = q.bracket % NL;
              q.take = LEVELS[a] > 0 ? q.entry * (1 + LEVELS[a] * lv[x].sigma) : 0, q.stop = LEVELS[bb] > 0 ? q.entry * (1 - LEVELS[bb] * lv[x].sigma) : 0;
            }
            const double tk = q.take, sl = q.stop;
            const Bar& br = bars[k];
            const double pts[4] = {br.o, br.c >= br.o ? br.l : br.h, br.c >= br.o ? br.h : br.l, br.c};
            for (int p = 1; p < 4; ++p) {
              if (sl > 0 && pts[p] <= sl) { sell(h->second, std::min(pts[p - 1], sl) * (1 - slipStop * lv[x].sigma), "stop"); break; }
              if (tk > 0 && pts[p] >= tk) { sell(h->second, std::max(pts[p - 1], tk), "take"); break; }
            }
          }
          if (cursor[x] == 0 || T > tMax - 30) continue;  // no bar yet; no new decision in the last 30 minutes
          const std::size_t k = cursor[x] - 1;
          const long cell = cellAt(lv[x], k);
          if (cell < 0) continue;
          const double px = bars[k].c;
          const double usual = lv[x].usual, frac = std::min(1.0, 0.2 * usual / capital);
          const double cost = roundTrip(market, capital * frac, px, shares[lv[x].s].stampFree, slipBp);
          // the best bracket from here
          double best = -1e300;
          std::size_t bestB = NB - 1;
          for (std::size_t b = brackets ? 0 : NB - 1; b < NB; ++b) {
            const double v = lib.mean(std::size_t(cell), b);
            if (std::isfinite(v) && v > best) best = v, bestB = b;
          }
          const auto h = heldIx.find(x);
          if (h != heldIx.end() && open[h->second].share != SIZE_MAX && open[h->second].bought != "pending") {
            Pos& q = open[h->second];
            if (best == -1e300) continue;
            // protection: the best bracket from the current price; the stop only raised, the take-profit set from it
            const std::size_t a = bestB / NL, bb = bestB % NL;
            const double sig = lv[x].sigma;
            // the current bracket's value from here: the grid's nearest levels to its prices (beyond the grid: none)
            const auto nearest = [&](double lvl) {
              std::size_t u = NL - 1;
              double d = lvl > LEVELS[NL - 2] * 2 ? 0 : 1e300;
              for (std::size_t g = 0; g + 1 < NL; ++g) if (std::fabs(LEVELS[g] - lvl) < d) d = std::fabs(LEVELS[g] - lvl), u = g;
              return u;
            };
            const double lt = q.take > 0 ? (q.take / px - 1) / sig : 1e9, ls = q.stop > 0 ? (1 - q.stop / px) / sig : 1e9;
            const double cur = lib.mean(std::size_t(cell), nearest(lt) * NL + nearest(ls));
            if (std::isfinite(cur) && best < cur + moveBy) continue;  // not clearly better: kept
            const double nt = LEVELS[a] > 0 ? px * (1 + LEVELS[a] * sig) : 0, ns = LEVELS[bb] > 0 ? std::max(q.stop, px * (1 - LEVELS[bb] * sig)) : q.stop;
            if (nt != q.take || ns != q.stop) q.take = nt, q.stop = ns, q.bracket = bestB, ++nRebr;
          } else if (h == heldIx.end() && best - cost > 0 && k + 1 < bars.size()) {
            want.emplace_back(best - cost, x);
          }
        }
        // buys: the best values first, while slots are free
        std::size_t used = 0;
        for (const auto& [ix, p] : heldIx) used += open[p].share != SIZE_MAX;
        std::sort(want.rbegin(), want.rend());
        for (const auto& [v, x] : want) {
          if (used >= slots) break;
          const auto& bars = lv[x].day->bars;
          const std::size_t k = cursor[x] - 1;
          Pos q;
          q.share = lv[x].s, q.frac = std::min(1.0, 0.2 * lv[x].usual / capital);
          q.cost = roundTrip(market, capital * q.frac, bars[k].c, shares[lv[x].s].stampFree, slipBp);
          q.bought = "pending";
          const long cell = cellAt(lv[x], k);
          double best = -1e300;
          for (std::size_t b = brackets ? 0 : NB - 1; b < NB; ++b) {
            const double w = lib.mean(std::size_t(cell), b);
            if (std::isfinite(w) && w > best) best = w, q.bracket = b;
          }
          heldIx[x] = open.size();
          open.push_back(q);
          ++used;
        }
      }
      // the close: what is still held sells at its last bar
      for (const auto& [x, p] : heldIx)
        if (open[p].share != SIZE_MAX) {
          if (open[p].bought == "pending") { open[p].share = SIZE_MAX; continue; }
          sell(p, lv[x].day->bars.back().c, "close");
        }
      daily.push_back(dayRet), dailyDays.push_back(D);
    }
    // the day's states into the library (after the close: known for the days after)
    for (const auto& x : lv) {
      const auto& bars = x.day->bars;
      for (std::size_t k = 0; k + 1 < bars.size(); ++k) {
        const long cell = cellAt(x, k);
        if (cell < 0) continue;
        std::array<double, NB> out;
        outcomes(bars, k + 1, x.sigma, slipStop, out);
        for (std::size_t b = 0; b < NB; ++b) if (std::isfinite(out[b])) lib.add(std::size_t(cell), b, out[b]);
      }
    }
  }
  // the record
  double w = 0, s1 = 0, s2 = 0, peak = 0, dd = 0;
  for (double x : daily) w += std::log1p(std::max(-0.99, x)), s1 += x, s2 += x * x, peak = std::max(peak, w), dd = std::max(dd, 1 - std::exp(w - peak));
  const double n = double(daily.size()), mean = n ? s1 / n : 0, sd = n ? std::sqrt(std::max(0.0, s2 / n - mean * mean)) : 0;
  const double annual = n ? std::expm1(w * 252.0 / n) : 0, sharpe = sd > 0 ? mean / sd * std::sqrt(252.0) : 0;
  std::printf("intraday: %zu trading days after a %zu-day warm-up, %zu slots of %.0f: %+.1f%% a year, Sharpe %.2f, max drawdown %.1f%%, after costs\n", daily.size(), warmup,
              slots, capital, 100 * annual, sharpe, 100 * dd);
  std::printf("intraday: %zu trades (%.1f a day), %.0f%% gained after costs, %+.3f%% a trade after costs; %zu bracket moves\n", nTrades,
              n ? double(nTrades) / n : 0.0, nTrades ? 100.0 * double(nWin) / double(nTrades) : 0.0, nTrades ? 100 * sumRet / double(nTrades) : 0.0, nRebr);
  if (!jsonOut.empty()) {
    nlohmann::ordered_json j{{"market", market}, {"days", daily.size()}, {"annual", annual}, {"sharpe", sharpe}, {"maxDrawdown", dd}, {"trades", nTrades}};
    std::ofstream(jsonOut) << j.dump(1);
  }
  return 0;
}
