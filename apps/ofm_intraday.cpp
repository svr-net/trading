// ofm_intraday: the 5-minute engine. No strategy and no filter. A share's 5-minute bars are one continuous series of
// points (the close and the night are just a longer step: the next point opens with the gap). At every point, each
// share's state, and the decision learnt from the real series before it:
//   held:     the bracket until the next point (a take-profit and a stop, multiples of the share's current 5-minute
//             volatility from the last price, or none), or sold at the next point's open;
//   not held: bought at the next point's open (a slot free), with its first bracket, when worth its round trip.
// The value of each choice counts what the later points can still do (value iteration over the states: a bracket's
// value is its outcome to the next point plus, when not reached, the value of the state it leads to), so a trade is
// held for as long as holding is worth more than selling: minutes or days, no fixed period.
//
//   ofm_intraday --market UK --bars DIR[,DIR] [--slots 5] [--capital 6000] [--warmup 60] [--shrink 300]
//                [--horizon 100] [--refit 5] [--slip 10] [--stamp-free aim.txt] [--json out.json] [--trades out.csv]
//
// The backtests (2 Dec 2026, after costs, walk-forward, each order at most a fifth of the share's mean 5-minute traded
// value): UK (89 shares, 297 days) -8.8% a year with --shrink 300 (421 trades, held 19 points on average, +0.08% a trade
// before costs against a 0.32% round trip, 414 ended by their stop); with --shrink 1000 or more no buy is worth its
// round trip. US (537 shares, 941 days) -0.9% (88 trades) with --shrink 300; none with 1000.
//
// State at a point (after a bar's close): the moves over the last 1, 6, 24 and 96 points, each in the share's current
// 5-minute volatility (times the square root of the points), and that volatility against its longer average. The
// volatility: an average of each bar's squared log range (Parkinson) and squared gap from the last close, the short one
// with a half-life of 24 points, the long one of 500. Each state is a cell.
//
// What the library holds, per cell (walk-forward: a point's step joins it after the day of its next point closes):
//   each bracket from the close: the next bar walked along its likely path (an up bar open, low, high, close; a down
//   bar open, high, low, close; its open reached from the last close, so a gap fills at the open), a stop selling at
//   its level less the slip; reached: its return; not: the return to the next close and the next state;
//   each bracket for a buy at the next open: the same from that open;
//   a sale at the next open: its return from the close.
// Values (refit every --refit days, --horizon points of look-ahead): Q(cell, bracket) = (the sum of the returns + the
// sum of the next states' values) / (cases + --shrink), NaN under 30 cases; V(cell) = the best of the sale and the
// brackets. The sale's cost is the same whenever it comes, so the values carry no costs; a buy must be worth its round
// trip (IBKR's commissions, taxes and fees at the order's amount, and the spread: --slip basis points a side), for the
// part of the slot the order fills (at most a fifth of the share's mean 5-minute traded value). A share is not bought
// again the day it sold.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
const std::vector<double> LEVELS{0.5, 1.0, 1.5, 2.0, 3.0, 0.0};  // multiples of the 5-minute volatility; 0: none
constexpr std::size_t NL = 6, NB = NL * NL;                       // brackets: take x stop
const std::vector<double> E1{-1, 0, 1}, E6{-1, 0, 1}, E24{-1, 0, 1}, E96{-0.7, 0.7}, EV{0.8, 1.25};
constexpr std::size_t NCELL = 4 * 4 * 4 * 3 * 3;

[[noreturn]] void die(const std::string& w) {
  std::cerr << "ofm_intraday: " << w << "\n";
  std::exit(2);
}

struct Bar {
  double o = 0, h = 0, l = 0, c = 0, v = 0;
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
  if (!(amount > 0)) return std::numeric_limits<double>::infinity();
  const double sh = price > 0 ? std::max(1.0, std::floor(amount / price)) : 1.0;
  double side = 0, extra = 0;
  if (m == "UK") side = std::max(1.0, 0.0005 * amount) + std::max(0.10, 0.000045 * amount) + 0.06, extra = stampFree ? 0 : 0.005 * amount;
  else if (m == "US") side = std::max(0.35, 0.0035 * sh) + 0.0005 * sh, extra = 0.0000278 * amount + std::min(8.30, 0.000166 * sh);
  else side = std::max(1.25, 0.0005 * amount) + 0.0001 * amount;
  return (2 * side + extra) / amount + 2 * slipBp / 1e4;
}

std::size_t bucket(double x, const std::vector<double>& edges) {
  std::size_t b = 0;
  for (double e : edges) b += x > e;
  return b;
}

// A share: its bars as one series, each bar's day (an index into the days), state cell and volatility.
struct Share {
  std::string ticker;
  bool stampFree = true;
  std::vector<Bar> bars;
  std::vector<long> cell;
  std::vector<double> sigma;
  std::map<std::size_t, std::pair<std::size_t, std::size_t>> span;  // day -> its bars [from, to)
  std::map<std::size_t, double> usual;                                // day -> mean 5-minute traded value before it
};

// The next bar under a bracket (take, stop prices; 0: none): its exit price, or NaN when neither is reached. `from`
// is where the bar's open is reached from (the last close, or the open itself for a buy at it).
double walk(const Bar& x, double from, double take, double stop, double slipPx) {
  const double pts[4] = {x.o, x.c >= x.o ? x.l : x.h, x.c >= x.o ? x.h : x.l, x.c};
  for (int p = 0; p < 4; ++p) {
    const double a = p == 0 ? from : pts[p - 1], b = pts[p];
    if (stop > 0 && b <= stop) return std::min(a, stop) - slipPx;
    if (take > 0 && b >= take) return std::max(a, take);
  }
  return kNaN;
}

void levels(std::size_t b, double px, double sig, double& take, double& stop) {
  const std::size_t a = b / NL, c = b % NL;
  take = LEVELS[a] > 0 ? px * (1 + LEVELS[a] * sig) : 0, stop = LEVELS[c] > 0 ? px * (1 - LEVELS[c] * sig) : 0;
}

// The library, for holding (brackets from the close) and for buying (brackets from the next open), per cell and
// bracket: cases, the sum of the returns, and the next states of the cases not reached.
struct Table {
  std::vector<float> n, s, next;  // next: (cell * NB + b) * NCELL + cell'
  Table() : n(NCELL * NB, 0), s(NCELL * NB, 0), next(NCELL * NB * NCELL, 0) {}
};

struct Pos {
  std::size_t share = SIZE_MAX;  // SIZE_MAX: none
  double entry = 0, frac = 1, cost = 0, mark = 0, take = 0, stop = 0;
  std::size_t bracket = NB - 1, points = 0;
  bool buying = false, selling = false;  // at the next bar's open
  std::string bought;
};

}  // namespace

int main(int argc, char** argv) {
  std::string market = "UK", barsDirs, stampPath, jsonOut, tradesOut;
  std::size_t slots = 5, warmup = 60, horizon = 100, refit = 5;
  double capital = 6000, slipBp = 10, slipStop = 0.1, shrink = 300;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto next = [&]() -> std::string { if (i + 1 >= argc) die("missing value for " + a); return argv[++i]; };
    if (a == "--market") market = next();
    else if (a == "--bars") barsDirs = next();
    else if (a == "--slots") slots = std::size_t(std::atoi(next().c_str()));
    else if (a == "--capital") capital = std::atof(next().c_str());
    else if (a == "--warmup") warmup = std::size_t(std::atoi(next().c_str()));
    else if (a == "--horizon") horizon = std::size_t(std::atoi(next().c_str()));
    else if (a == "--refit") refit = std::size_t(std::max(1, std::atoi(next().c_str())));
    else if (a == "--slip") slipBp = std::atof(next().c_str());
    else if (a == "--shrink") shrink = std::atof(next().c_str());
    else if (a == "--stamp-free") stampPath = next();
    else if (a == "--json") jsonOut = next();
    else if (a == "--trades") tradesOut = next();
    else die("unknown argument " + a);
  }
  if (barsDirs.empty()) die("usage: ofm_intraday --market UK --bars DIR[,DIR] (see the source's head)");
  std::set<std::string> stampFree;
  if (!stampPath.empty()) {
    std::ifstream in(stampPath);
    for (std::string l; std::getline(in, l);) if (!l.empty()) stampFree.insert(split(l, ',')[0]);
  }
  const double money = market == "UK" ? 0.01 : 1.0;  // LSE prices are in pence

  // the bars: every share's days, then one series per share
  std::map<std::string, std::map<std::string, std::vector<Bar>>> raw;  // symbol -> date -> bars
  std::set<std::string> allDays;
  for (const auto& dir : split(barsDirs, ',')) {
    if (!fs::exists(dir)) continue;
    for (const auto& sd : fs::directory_iterator(dir)) {
      if (!sd.is_directory()) continue;
      const std::string sym = sd.path().filename().string();
      if (raw.count(sym)) continue;
      for (const auto& f : fs::directory_iterator(sd.path())) {
        std::ifstream in(f.path());
        nlohmann::json j;
        try { in >> j; } catch (...) { continue; }
        if (!j.contains("days")) continue;
        for (auto it = j["days"].begin(); it != j["days"].end(); ++it) {
          std::vector<std::pair<std::string, Bar>> rows;
          for (const auto& x : it.value()) {
            if (!x.is_array() || x.size() < 4) continue;
            Bar b;
            b.h = x[1].get<double>(), b.l = x[2].get<double>(), b.c = x[3].get<double>();
            b.o = x.size() > 4 && x[4].is_number() && x[4].get<double>() > 0 ? x[4].get<double>() : kNaN;
            b.v = x.size() > 5 && x[5].is_number() ? x[5].get<double>() : 0;
            rows.push_back({x[0].get<std::string>(), b});
          }
          std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
          std::vector<Bar> bars;
          double prev = kNaN;
          for (auto& [t, b] : rows) {
            if (!std::isfinite(b.o)) b.o = std::isfinite(prev) ? prev : b.c;
            prev = b.c;
            if (!(b.h > 0 && b.l > 0 && b.c > 0 && b.o > 0)) continue;
            b.h = std::max({b.h, b.o, b.c}), b.l = std::min({b.l, b.o, b.c});
            bars.push_back(b);
          }
          if (bars.size() >= 2) raw[sym][it.key()] = std::move(bars), allDays.insert(it.key());
        }
      }
    }
  }
  if (raw.empty()) die("no 5-minute bars");
  const std::vector<std::string> days(allDays.begin(), allDays.end());
  std::map<std::string, std::size_t> dayIx;
  for (std::size_t q = 0; q < days.size(); ++q) dayIx[days[q]] = q;
  std::vector<Share> shares;
  for (auto& [sym, ds] : raw) {
    Share s;
    s.ticker = sym, s.stampFree = market != "UK" || stampFree.count(sym);
    std::vector<double> vals;
    for (auto& [d, bars] : ds) {
      const std::size_t di = dayIx[d];
      if (!vals.empty()) {
        double t = 0;
        for (double v : vals) t += v;
        s.usual[di] = t / double(vals.size());
      }
      // a gap of more than half (a split, a data error): the series starts again
      if (!s.bars.empty() && std::fabs(std::log(bars.front().o / s.bars.back().c)) > 0.5) s.bars.clear(), s.span.clear();
      s.span[di] = {s.bars.size(), s.bars.size() + bars.size()};
      for (const auto& b : bars) s.bars.push_back(b), vals.push_back(b.v * b.c * money);
      if (vals.size() > 4000) vals.erase(vals.begin(), vals.begin() + long(vals.size() - 4000));
    }
    // the volatility and the state at each point (only what is known at its close)
    const std::size_t n = s.bars.size();
    s.sigma.assign(n, kNaN), s.cell.assign(n, -1);
    const double aS = 1 - std::pow(0.5, 1.0 / 24), aL = 1 - std::pow(0.5, 1.0 / 500), k4 = 1 / (4 * std::log(2.0));
    double vs = 0, vl = 0;
    for (std::size_t j = 0; j < n; ++j) {
      const Bar& b = s.bars[j];
      const double g = j > 0 ? std::log(b.o / s.bars[j - 1].c) : 0, r = std::log(b.h / b.l);
      const double v = g * g + k4 * r * r;
      vs = j == 0 ? v : vs + aS * (v - vs), vl = j == 0 ? v : vl + aL * (v - vl);
      s.sigma[j] = std::max(std::sqrt(std::max(vs, 0.0)), 1e-4);
      if (j < 100) continue;
      const auto mv = [&](std::size_t k) { return std::log(b.c / s.bars[j - k].c) / (s.sigma[j] * std::sqrt(double(k))); };
      const double reg = std::sqrt(std::max(vs, 1e-12) / std::max(vl, 1e-12));
      s.cell[j] = long((((bucket(mv(1), E1) * 4 + bucket(mv(6), E6)) * 4 + bucket(mv(24), E24)) * 3 + bucket(mv(96), E96)) * 3 + bucket(reg, EV));
    }
    if (n > 200) shares.push_back(std::move(s));
  }
  std::fprintf(stdout, "intraday: %s, %zu shares, %zu days (%s .. %s)\n", market.c_str(), shares.size(), days.size(), days.front().c_str(), days.back().c_str());

  Table hold, buy;
  std::vector<float> gn(NCELL, 0), gs(NCELL, 0);  // the sale at the next open
  std::vector<double> V(NCELL, 0), Q(NCELL * NB, kNaN), QB(NCELL * NB, kNaN), VS(NCELL, 0);
  // a point's step (j -> j + 1) into the library
  const auto learn = [&](const Share& s, std::size_t j) {
    const long c0 = s.cell[j], c1 = s.cell[j + 1];
    if (c0 < 0 || c1 < 0) return;
    const Bar &a = s.bars[j], &x = s.bars[j + 1];
    const double sg = s.sigma[j];
    gn[std::size_t(c0)] += 1, gs[std::size_t(c0)] += float(x.o / a.c - 1);
    for (std::size_t b = 0; b < NB; ++b)
      for (int t = 0; t < 2; ++t) {
        Table& T = t == 0 ? hold : buy;
        const double P = t == 0 ? a.c : x.o;
        double tk, sl;
        levels(b, P, sg, tk, sl);
        const double out = walk(x, P, tk, sl, slipStop * sg * P);
        const std::size_t q = std::size_t(c0) * NB + b;
        T.n[q] += 1;
        if (std::isfinite(out)) T.s[q] += float(out / P - 1);
        else T.s[q] += float(x.c / P - 1), T.next[q * NCELL + std::size_t(c1)] += 1;
      }
  };
  // the values: value iteration over the states (the next states kept sparse)
  const auto fit = [&]() {
    std::vector<std::vector<std::pair<std::uint32_t, float>>> rows(NCELL * NB), rowsB(NCELL * NB);
    for (std::size_t q = 0; q < NCELL * NB; ++q)
      for (std::size_t c = 0; c < NCELL; ++c) {
        if (hold.next[q * NCELL + c] > 0) rows[q].push_back({std::uint32_t(c), hold.next[q * NCELL + c]});
        if (buy.next[q * NCELL + c] > 0) rowsB[q].push_back({std::uint32_t(c), buy.next[q * NCELL + c]});
      }
    for (std::size_t c = 0; c < NCELL; ++c) VS[c] = gn[c] >= 30 ? gs[c] / (gn[c] + shrink) : 0;
    V = VS;
    for (std::size_t it = 0; it < horizon; ++it) {
      std::vector<double> W = VS;
      for (std::size_t q = 0; q < NCELL * NB; ++q) {
        if (hold.n[q] < 30) { Q[q] = kNaN; continue; }
        double t = hold.s[q];
        for (const auto& [c, k] : rows[q]) t += k * V[c];
        Q[q] = t / (hold.n[q] + shrink);
        W[q / NB] = std::max(W[q / NB], Q[q]);
      }
      V.swap(W);
    }
    for (std::size_t q = 0; q < NCELL * NB; ++q) {
      if (buy.n[q] < 30) { QB[q] = kNaN; continue; }
      double t = buy.s[q];
      for (const auto& [c, k] : rowsB[q]) t += k * V[c];
      QB[q] = t / (buy.n[q] + shrink);
    }
  };

  std::vector<Pos> open;
  std::vector<double> daily;
  std::ofstream tl;
  if (!tradesOut.empty()) tl.open(tradesOut), tl << "ticker,bought,sold,why,entry,exit,frac,ret,cost,points\n";
  std::size_t nTrades = 0, nWin = 0, nMoves = 0;
  double sumRet = 0, sumPoints = 0;
  for (std::size_t di = 0; di < days.size(); ++di) {
    const bool trading = di >= warmup;
    if (trading && (di - warmup) % refit == 0) fit();
    double dayRet = 0;
    std::set<std::size_t> soldToday;
    std::map<std::size_t, std::size_t> heldOf;
    for (std::size_t p = 0; p < open.size(); ++p) if (open[p].share != SIZE_MAX) heldOf[open[p].share] = p;
    const auto sell = [&](std::size_t p, double px, const std::string& why) {
      Pos& q = open[p];
      const double r = px / q.entry - 1;
      dayRet += ((px / q.mark - 1) - q.cost) * q.frac / double(slots);
      ++nTrades, nWin += r - q.cost > 0, sumRet += r - q.cost, sumPoints += double(q.points);
      if (tl) tl << shares[q.share].ticker << ',' << q.bought << ',' << days[di] << ',' << why << ',' << q.entry << ',' << px << ',' << q.frac << ',' << r << ',' << q.cost << ',' << q.points << '\n';
      soldToday.insert(q.share), heldOf.erase(q.share);
      q.share = SIZE_MAX;
    };
    // the day's points in time order: each share's k-th bar of the day together
    std::size_t most = 0;
    for (const auto& s : shares) {
      const auto it = s.span.find(di);
      if (it != s.span.end()) most = std::max(most, it->second.second - it->second.first);
    }
    for (std::size_t k = 0; k < most && trading; ++k) {
      std::vector<std::pair<double, std::size_t>> want;  // value, share
      for (std::size_t si = 0; si < shares.size(); ++si) {
        const Share& s = shares[si];
        const auto sp = s.span.find(di);
        if (sp == s.span.end() || sp->second.first + k >= sp->second.second) continue;
        const std::size_t j = sp->second.first + k;  // this point's bar
        const Bar& x = s.bars[j];
        const auto h = heldOf.find(si);
        if (h != heldOf.end() && j > 0) {  // the bar acts on the open trade
          Pos& q = open[h->second];
          ++q.points;
          const double P = q.buying ? x.o : s.bars[j - 1].c;
          if (q.selling) {
            sell(h->second, x.o, "sold");
            continue;
          }
          if (q.buying) q.buying = false, q.entry = q.mark = x.o, q.bought = days[di], levels(q.bracket, x.o, s.sigma[j - 1], q.take, q.stop);
          const double out = walk(x, P, q.take, q.stop, slipStop * s.sigma[j - 1] * P);
          if (std::isfinite(out)) {
            sell(h->second, out, out >= P ? "take" : "stop");
            continue;
          }
        }
        const long c = s.cell[j];
        if (c < 0 || j + 1 >= s.bars.size()) continue;
        const auto h2 = heldOf.find(si);
        if (h2 != heldOf.end()) {  // held: the next bracket, or sold at the next open
          Pos& q = open[h2->second];
          double best = -1e300;
          std::size_t bb = NB - 1;
          for (std::size_t b = 0; b < NB; ++b) {
            const double v = Q[std::size_t(c) * NB + b];
            if (std::isfinite(v) && v > best) best = v, bb = b;
          }
          if (best == -1e300 || VS[std::size_t(c)] > best) {
            q.selling = true;
            continue;
          }
          nMoves += bb != q.bracket;
          q.bracket = bb;
          levels(bb, x.c, s.sigma[j], q.take, q.stop);
        } else if (!soldToday.count(si) && s.usual.count(di)) {
          double best = -1e300;
          for (std::size_t b = 0; b < NB; ++b) {
            const double v = QB[std::size_t(c) * NB + b];
            if (std::isfinite(v)) best = std::max(best, v);
          }
          const double frac = std::min(1.0, 0.2 * s.usual.at(di) / capital);
          const double cost = roundTrip(market, capital * frac, x.c, s.stampFree, slipBp);
          if (best - cost > 0) want.emplace_back(best - cost, si);
        }
      }
      std::sort(want.rbegin(), want.rend());
      for (const auto& [v, si] : want) {
        if (heldOf.size() >= slots) break;
        const Share& s = shares[si];
        const std::size_t j = s.span.at(di).first + k;
        Pos q;
        q.share = si, q.buying = true, q.frac = std::min(1.0, 0.2 * s.usual.at(di) / capital);
        q.cost = roundTrip(market, capital * q.frac, s.bars[j].c, s.stampFree, slipBp);
        double best = -1e300;
        for (std::size_t b = 0; b < NB; ++b) {
          const double w = QB[std::size_t(s.cell[j]) * NB + b];
          if (std::isfinite(w) && w > best) best = w, q.bracket = b;
        }
        std::size_t p = 0;
        while (p < open.size() && open[p].share != SIZE_MAX) ++p;
        if (p == open.size()) open.push_back(q); else open[p] = q;
        heldOf[si] = p;
      }
    }
    // the day's end: open trades marked at their last close
    for (auto& q : open) {
      if (q.share == SIZE_MAX || q.buying) continue;
      const auto sp = shares[q.share].span.find(di);
      if (sp == shares[q.share].span.end()) continue;
      const double c = shares[q.share].bars[sp->second.second - 1].c;
      dayRet += (c / q.mark - 1) * q.frac / double(slots), q.mark = c;
    }
    if (trading) daily.push_back(dayRet);
    // the day's steps into the library (each step whose next point is today's)
    for (std::size_t si = 0; si < shares.size(); ++si) {
      const auto sp = shares[si].span.find(di);
      if (sp == shares[si].span.end()) continue;
      for (std::size_t j = std::max<std::size_t>(sp->second.first, 1); j < sp->second.second; ++j) learn(shares[si], j - 1);
    }
  }
  double w = 0, s1 = 0, s2 = 0, peak = 0, dd = 0;
  for (double x : daily) w += std::log1p(std::max(-0.99, x)), s1 += x, s2 += x * x, peak = std::max(peak, w), dd = std::max(dd, 1 - std::exp(w - peak));
  const double n = double(daily.size()), mean = n ? s1 / n : 0, sd = n ? std::sqrt(std::max(0.0, s2 / n - mean * mean)) : 0;
  const double annual = n ? std::expm1(w * 252.0 / n) : 0, sharpe = sd > 0 ? mean / sd * std::sqrt(252.0) : 0;
  std::printf("intraday: %zu trading days after a %zu-day warm-up, %zu slots of %.0f: %+.1f%% a year, Sharpe %.2f, max drawdown %.1f%%, after costs\n", daily.size(), warmup,
              slots, capital, 100 * annual, sharpe, 100 * dd);
  std::printf("intraday: %zu trades (%.1f a day, held %.0f points on average), %.0f%% gained after costs, %+.3f%% a trade after costs; %zu bracket changes\n", nTrades,
              n ? double(nTrades) / n : 0.0, nTrades ? sumPoints / double(nTrades) : 0.0, nTrades ? 100.0 * double(nWin) / double(nTrades) : 0.0,
              nTrades ? 100 * sumRet / double(nTrades) : 0.0, nMoves);
  if (!jsonOut.empty()) {
    nlohmann::ordered_json j{{"market", market}, {"days", daily.size()}, {"annual", annual}, {"sharpe", sharpe}, {"maxDrawdown", dd}, {"trades", nTrades}};
    std::ofstream(jsonOut) << j.dump(1);
  }
  return 0;
}
