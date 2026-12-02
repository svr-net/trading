// ofm_intraday: the 5-minute engine. No strategy and no filter: at every 5-minute check, every share's state, the real
// paths that followed similar states before (a nested simulation whose inner paths are the market's own), every exit
// valued on them after the trade's costs, and the decision: buy (a slot free), move an open trade's exit, or nothing.
// An exit is a take-profit and a stop (multiples of the share's daily volatility from the price, or none) and the most
// sessions held (1, 2, 3, 5, 10, 20 or 60; sold at that session's close when neither level is reached first): a trade
// is not sold at the day's close unless its exit says so. Walk-forward: an outcome joins the library only after the
// close of its holding period's last session.
//
//   ofm_intraday --market UK --daily stocks.csv --bars DIR[,DIR] [--slots 5] [--capital 6000] [--warmup 60]
//                [--shrink 300] [--move 0.001] [--slip 10] [--stamp-free aim.txt] [--json out.json] [--trades trades.csv]
//
// The backtests (2 Dec 2026, UK, 295 days, after costs, each order at most a fifth of the share's usual 5-minute
// traded value): with the exits moved at the checks (--move 0.001) -17.1% a year (906 trades, 90% sold by their stop:
// the stop, raised from each check's price, is reached by the next wiggle); exits kept from the buy (--move 1) -2.9% to
// -10% (shrink 100 to 1000, about 140 trades). Same-day only (sold at the close), before this: UK -3.2%, US -1.8%.
// Earlier figures (+29% to +54% for UK) counted LSE traded values in pence as pounds.
//
// State at a check (after a bar's close, acting at the next bar's open): the time of day (6 parts of the session),
// the move since the day's open and over the last 30 minutes, both in the share's daily volatility (60 sessions of
// daily closes, up to the day before), and the bar's traded value against the share's usual (the median of its
// earlier bars). Each state is a cell; the library holds, for each cell and exit, what the real paths after the states
// in it made from the next bar's open: the rest of that session bar by bar, later sessions by their daily bars, each
// bar along its likely path (an up bar open, low, high, close; a down bar open, high, low, close), a stop selling at
// its level less the slip (at the bar's open when it gaps through).
//
// An exit's value: its shrunk mean (as if --shrink more cases made 0) less the trade's round trip (IBKR's commissions,
// taxes and fees at the order's amount, and the spread: slip basis points a side), for the part of the slot the order
// fills (at most a fifth of the share's usual 5-minute traded value). Buy: the best positive value among the shares
// with a free slot, highest first; a share is not bought again the day it sold. Protection, at every check of an open
// trade: the best exit from its current price, taken when it is worth --move more than the trade's own exit valued from
// there (its prices' and remaining sessions' nearest grid points); the stop only ever raised.
#include <algorithm>
#include <array>
#include <climits>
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
const std::vector<double> LEVELS{0.5, 1.0, 1.5, 2.0, 3.0, 5.0, 0.0};  // sigma multiples, ascending; 0: none
constexpr std::size_t NL = 7, NB = NL * NL;                       // brackets: take x stop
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

// The exits: a take-profit and a stop (each a multiple of the daily volatility from the entry, or none) and the most
// sessions the trade is held (sold at the last one's close when neither is reached first).
const std::vector<double> HOLD{1, 2, 3, 5, 10, 20, 60};
constexpr std::size_t NH = 7, NC = NB * NH;  // exits: bracket x holding period (combo = h * NB + bracket)

struct Lib {  // per cell and exit: the count and the sum of the outcomes
  std::vector<double> n, s;
  Lib() : n(NCELL * NC, 0), s(NCELL * NC, 0) {}
  // a cell's exit: its shrunk mean; NaN with fewer than 30 cases
  double mean(std::size_t cell, std::size_t c) const {
    const std::size_t q = cell * NC + c;
    return n[q] < 30 ? kNaN : s[q] / (n[q] + gShrink);
  }
};

std::size_t bucket(double x, const std::vector<double>& edges) {
  std::size_t b = 0;
  for (double e : edges) b += x > e;
  return b;
}

// A share's sessions in order, each with its bars and its daily bar (open, high, low, close from them).
struct Seq {
  std::vector<const Day*> day;
  std::vector<std::string> date;
  std::vector<Bar> daily;
};

// The outcome of every exit for a buy at the open of bar k of session d: the rest of that session walked bar by bar,
// the next sessions by their daily bars, each along its likely path (an up bar open, low, high, close; a down bar
// open, high, low, close; a bar's open reached from the last close, so a gap fills at the open), a stop selling at its
// level less the slip. out[combo]: the return; NaN when the holding period runs past the data.
void outcomes(const Seq& q, std::size_t d, std::size_t k, double sigma, double slip, std::array<double, NC>& out) {
  out.fill(kNaN);
  const auto& bars = q.day[d]->bars;
  if (k >= bars.size()) return;
  const double E = bars[k].o;
  if (!(E > 0) || !(sigma > 0)) return;
  constexpr std::size_t NLV = NL - 1;  // the real levels (the last is none)
  double tk[NLV], sl[NLV];
  for (std::size_t a = 0; a < NLV; ++a) tk[a] = E * (1 + LEVELS[a] * sigma), sl[a] = E * (1 - LEVELS[a] * sigma);
  long tStep[NLV], sStep[NLV];
  double tPx[NLV], sPx[NLV];
  for (std::size_t a = 0; a < NLV; ++a) tStep[a] = sStep[a] = -1;
  std::size_t ta = 0, sb = 0;
  long step = 0;
  const std::size_t last = std::min(q.day.size(), d + std::size_t(HOLD.back()));
  std::vector<long> endStep(last - d);
  std::vector<double> endPx(last - d);
  const auto visit = [&](double from, double to) {
    while (ta < NLV && to >= tk[ta]) tStep[ta] = step, tPx[ta] = std::max(from, tk[ta]), ++ta;
    while (sb < NLV && to <= sl[sb]) sStep[sb] = step, sPx[sb] = std::min(from, sl[sb]) * (1 - slip * sigma), ++sb;
    ++step;
  };
  double prev = E;
  for (std::size_t j = k; j < bars.size(); ++j) {
    const Bar& x = bars[j];
    const double pts[4] = {x.o, x.c >= x.o ? x.l : x.h, x.c >= x.o ? x.h : x.l, x.c};
    for (int p = 0; p < 4; ++p) visit(p == 0 ? prev : pts[p - 1], pts[p]);
    prev = x.c;
  }
  endStep[0] = step, endPx[0] = prev;
  for (std::size_t e = d + 1; e < last; ++e) {
    const Bar& x = q.daily[e];
    const double pts[4] = {x.o, x.c >= x.o ? x.l : x.h, x.c >= x.o ? x.h : x.l, x.c};
    if (ta < NLV || sb < NLV)
      for (int p = 0; p < 4; ++p) visit(p == 0 ? prev : pts[p - 1], pts[p]);
    prev = x.c;
    endStep[e - d] = step, endPx[e - d] = prev;
  }
  for (std::size_t h = 0; h < NH; ++h) {
    const std::size_t e = std::size_t(HOLD[h]) - 1;
    if (d + e >= q.day.size() || e >= endStep.size()) continue;
    const long stopAt = endStep[e];
    for (std::size_t a = 0; a < NL; ++a)
      for (std::size_t b = 0; b < NL; ++b) {
        const long t = a < NLV && tStep[a] >= 0 && tStep[a] < stopAt ? tStep[a] : LONG_MAX;
        const long s = b < NLV && sStep[b] >= 0 && sStep[b] < stopAt ? sStep[b] : LONG_MAX;
        out[h * NB + a * NL + b] = s < t ? sPx[b] / E - 1 : t < s ? tPx[a] / E - 1 : endPx[e] / E - 1;
      }
  }
}

struct Pos {
  std::size_t share = SIZE_MAX;  // SIZE_MAX: closed
  double entry = 0, frac = 1, cost = 0, mark = 0;
  std::size_t combo = NC - 1;
  double take = 0, stop = 0;  // the exit's prices (0: none), set at the fill and moved by the 5-minute protection
  std::size_t lastDay = 0;    // the share's last session held (its index in the share's sessions)
  std::string bought;         // the day and time bought; "pending" until the buy fills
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
  std::vector<Seq> seq(shares.size());
  std::vector<std::map<std::string, std::size_t>> at(shares.size());  // date -> session index
  for (std::size_t si = 0; si < shares.size(); ++si)
    for (const auto& [d, day] : shares[si].days) {
      at[si][d] = seq[si].day.size();
      seq[si].day.push_back(&day), seq[si].date.push_back(d);
      Bar x = day.bars.front();
      for (const auto& b : day.bars) x.h = std::max(x.h, b.h), x.l = std::min(x.l, b.l);
      x.c = day.bars.back().c;
      seq[si].daily.push_back(x);
    }
  std::map<std::string, std::size_t> dayIx;
  for (std::size_t q = 0; q < days.size(); ++q) dayIx[days[q]] = q;
  // outcomes wait until known: an exit's outcome joins the library after its last session's close
  constexpr std::size_t RING = 128;
  struct Wait { long day = -1; std::vector<float> n, s; };
  std::vector<Wait> ring(RING);
  Lib lib;
  std::vector<Pos> open;  // the open trades (closed ones reused)
  std::vector<double> daily;
  std::ofstream tl;
  if (!tradesOut.empty()) tl.open(tradesOut), tl << "date,ticker,bought,sold,why,entry,exit,frac,ret,cost,take,stop,hold\n";
  std::size_t nTrades = 0, nWin = 0, nRebr = 0;
  double sumRet = 0;
  for (std::size_t di = 0; di < days.size(); ++di) {
    const std::string& D = days[di];
    // the day's shares, their session index, volatility and usual value known this morning
    struct Live { std::size_t s, d; const Day* day; double sigma, usual; };
    std::vector<Live> lv;
    std::map<std::size_t, std::size_t> lvOf;  // share -> lv index
    for (std::size_t si = 0; si < shares.size(); ++si) {
      const auto dit = at[si].find(D);
      const auto sg = shares[si].sigma.find(D);
      const auto uv = shares[si].usualValue.find(D);
      if (dit == at[si].end() || sg == shares[si].sigma.end() || uv == shares[si].usualValue.end()) continue;
      lvOf[si] = lv.size();
      lv.push_back({si, dit->second, seq[si].day[dit->second], sg->second, uv->second});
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
    const auto levels = [&](std::size_t combo, double px, double sig, double& take, double& stop) {
      const std::size_t b = combo % NB, a = b / NL, c = b % NL;
      take = LEVELS[a] > 0 ? px * (1 + LEVELS[a] * sig) : 0, stop = LEVELS[c] > 0 ? px * (1 - LEVELS[c] * sig) : 0;
    };
    double dayRet = 0;
    if (di >= warmup && !lv.empty()) {
      int tMin = 24 * 60, tMax = 0;
      for (const auto& x : lv) tMin = std::min(tMin, x.day->bars.front().t), tMax = std::max(tMax, x.day->bars.back().t);
      std::vector<std::size_t> cursor(lv.size(), 0);  // each share's next bar not yet finished
      std::map<std::size_t, std::size_t> heldOf;     // share -> its open trade
      for (std::size_t p = 0; p < open.size(); ++p) if (open[p].share != SIZE_MAX) heldOf[open[p].share] = p;
      std::set<std::size_t> soldToday;  // not bought again the day it sold (one round trip a day at most)
      const auto sell = [&](std::size_t p, double px, const std::string& why) {
        Pos& q = open[p];
        const double r = px / q.entry - 1;
        dayRet += ((px / q.mark - 1) - q.cost) * q.frac / double(slots);
        ++nTrades, nWin += r - q.cost > 0, sumRet += r - q.cost;
        const std::size_t si = q.share;
        if (tl) tl << q.bought << ',' << shares[si].ticker << ',' << q.bought << ',' << D << ',' << why << ',' << q.entry << ',' << px << ',' << q.frac << ',' << r
                   << ',' << q.cost << ',' << q.take << ',' << q.stop << ',' << HOLD[q.combo / NB] << '\n';
        soldToday.insert(si), heldOf.erase(si);
        q.share = SIZE_MAX;
      };
      for (int T = tMin + 5; T <= tMax; T += 5) {
        std::vector<std::pair<double, std::size_t>> want;  // value, lv index
        for (std::size_t x = 0; x < lv.size(); ++x) {
          const auto& bars = lv[x].day->bars;
          const double sig = lv[x].sigma;
          // the bars finished by T: an open trade's buy filled, its take-profit or stop reached
          while (cursor[x] < bars.size() && bars[cursor[x]].t + 5 <= T) {
            const std::size_t k = cursor[x]++;
            const auto h = heldOf.find(lv[x].s);
            if (h == heldOf.end()) continue;
            Pos& q = open[h->second];
            if (q.bought == "pending") {  // bought at this bar's open
              q.entry = q.mark = bars[k].o;
              q.bought = D + " " + std::to_string(bars[k].t / 60) + ":" + (bars[k].t % 60 < 10 ? "0" : "") + std::to_string(bars[k].t % 60);
              levels(q.combo, q.entry, sig, q.take, q.stop);
              q.lastDay = lv[x].d + std::size_t(HOLD[q.combo / NB]) - 1;
            }
            const Bar& br = bars[k];
            const double pts[4] = {br.o, br.c >= br.o ? br.l : br.h, br.c >= br.o ? br.h : br.l, br.c};
            for (int p = 0; p < 4; ++p) {
              const double from = p == 0 ? (k == 0 ? q.mark : br.o) : pts[p - 1];
              if (q.stop > 0 && pts[p] <= q.stop) { sell(h->second, std::min(from, q.stop) * (1 - slipStop * sig), "stop"); break; }
              if (q.take > 0 && pts[p] >= q.take) { sell(h->second, std::max(from, q.take), "take"); break; }
            }
          }
          if (cursor[x] == 0 || cursor[x] >= bars.size()) continue;  // no bar yet; the session's last bar: nothing to act at
          const std::size_t k = cursor[x] - 1;
          const long cell = cellAt(lv[x], k);
          if (cell < 0) continue;
          const double px = bars[k].c;
          double best = -1e300;
          std::size_t bestC = NC - 1;
          for (std::size_t c = 0; c < NC; ++c) {
            if (!brackets && c % NB != NB - 1) continue;
            const double v = lib.mean(std::size_t(cell), c);
            if (std::isfinite(v) && v > best) best = v, bestC = c;
          }
          if (best == -1e300) continue;
          const auto h = heldOf.find(lv[x].s);
          if (h != heldOf.end()) {
            Pos& q = open[h->second];
            if (q.bought == "pending") continue;
            // protection: the best exit from the current price, taken when clearly better than the trade's own valued
            // from here (its prices' and remaining sessions' nearest grid points); the stop only ever raised
            const auto nearest = [&](double lvl) {
              std::size_t u = NL - 1;
              double d = lvl > LEVELS[NL - 2] * 2 ? 0 : 1e300;
              for (std::size_t g = 0; g + 1 < NL; ++g) if (std::fabs(LEVELS[g] - lvl) < d) d = std::fabs(LEVELS[g] - lvl), u = g;
              return u;
            };
            const double left = double(q.lastDay - lv[x].d + 1);
            std::size_t hn = 0;
            for (std::size_t g = 1; g < NH; ++g) if (std::fabs(HOLD[g] - left) < std::fabs(HOLD[hn] - left)) hn = g;
            const double lt = q.take > 0 ? (q.take / px - 1) / sig : 1e9, ls = q.stop > 0 ? (1 - q.stop / px) / sig : 1e9;
            const double cur = lib.mean(std::size_t(cell), hn * NB + nearest(lt) * NL + nearest(ls));
            if (std::isfinite(cur) && best < cur + moveBy) continue;
            double nt, ns;
            levels(bestC, px, sig, nt, ns);
            ns = ns > 0 ? std::max(q.stop, ns) : q.stop;
            q.take = nt, q.stop = ns, q.combo = bestC, q.lastDay = lv[x].d + std::size_t(HOLD[bestC / NB]) - 1, ++nRebr;
          } else if (!soldToday.count(lv[x].s)) {
            const double frac = std::min(1.0, 0.2 * lv[x].usual / capital);
            const double cost = roundTrip(market, capital * frac, px, shares[lv[x].s].stampFree, slipBp);
            if (best - cost > 0) want.emplace_back(best - cost, x);
          }
        }
        // buys: the best values first, while slots are free
        std::sort(want.rbegin(), want.rend());
        for (const auto& [v, x] : want) {
          if (heldOf.size() >= slots) break;
          const std::size_t k = cursor[x] - 1;
          Pos q;
          q.share = lv[x].s, q.frac = std::min(1.0, 0.2 * lv[x].usual / capital);
          q.cost = roundTrip(market, capital * q.frac, lv[x].day->bars[k].c, shares[lv[x].s].stampFree, slipBp);
          q.bought = "pending";
          const long cell = cellAt(lv[x], k);
          double best = -1e300;
          for (std::size_t c = 0; c < NC; ++c) {
            if (!brackets && c % NB != NB - 1) continue;
            const double w = lib.mean(std::size_t(cell), c);
            if (std::isfinite(w) && w > best) best = w, q.combo = c;
          }
          std::size_t p = 0;
          while (p < open.size() && open[p].share != SIZE_MAX) ++p;
          if (p == open.size()) open.push_back(q); else open[p] = q;
          heldOf[q.share] = p;
        }
      }
      // the close: a buy not filled ends; a trade at its last session sells at the close; the rest marked at the close
      for (std::size_t p = 0; p < open.size(); ++p) {
        Pos& q = open[p];
        if (q.share == SIZE_MAX || !lvOf.count(q.share)) continue;
        const Live& x = lv[lvOf[q.share]];
        if (q.bought == "pending") { heldOf.erase(q.share), q.share = SIZE_MAX; continue; }
        const double c = x.day->bars.back().c;
        if (x.d >= q.lastDay) { sell(p, c, "held"); continue; }
        dayRet += (c / q.mark - 1) * q.frac / double(slots), q.mark = c;
      }
      daily.push_back(dayRet);
    }
    // the day's states with each exit's outcome, waiting until known (after the holding period's last session)
    for (const auto& x : lv) {
      const auto& bars = x.day->bars;
      std::array<double, NC> out;
      for (std::size_t k = 0; k + 1 < bars.size(); ++k) {
        const long cell = cellAt(x, k);
        if (cell < 0) continue;
        outcomes(seq[x.s], x.d, k + 1, x.sigma, slipStop, out);
        for (std::size_t h = 0; h < NH; ++h) {
          const std::size_t e = x.d + std::size_t(HOLD[h]) - 1;
          if (e >= seq[x.s].day.size()) continue;
          const long rel = long(dayIx[seq[x.s].date[e]]);
          if (rel - long(di) >= long(RING)) continue;
          Wait& w = ring[std::size_t(rel) % RING];
          if (w.day != rel) w.day = rel, w.n.assign(NCELL * NC, 0), w.s.assign(NCELL * NC, 0);
          for (std::size_t b = 0; b < NB; ++b) {
            const std::size_t c = h * NB + b;
            if (std::isfinite(out[c])) w.n[std::size_t(cell) * NC + c] += 1, w.s[std::size_t(cell) * NC + c] += float(out[c]);
          }
        }
      }
    }
    Wait& w = ring[di % RING];
    if (w.day == long(di)) {
      for (std::size_t q = 0; q < NCELL * NC; ++q) lib.n[q] += w.n[q], lib.s[q] += w.s[q];
      w.day = -1, w.n.clear(), w.s.clear(), w.n.shrink_to_fit(), w.s.shrink_to_fit();
    }
  }
  // the record
  double w = 0, s1 = 0, s2 = 0, peak = 0, dd = 0;
  for (double x : daily) w += std::log1p(std::max(-0.99, x)), s1 += x, s2 += x * x, peak = std::max(peak, w), dd = std::max(dd, 1 - std::exp(w - peak));
  const double n = double(daily.size()), mean = n ? s1 / n : 0, sd = n ? std::sqrt(std::max(0.0, s2 / n - mean * mean)) : 0;
  const double annual = n ? std::expm1(w * 252.0 / n) : 0, sharpe = sd > 0 ? mean / sd * std::sqrt(252.0) : 0;
  std::printf("intraday: %zu trading days after a %zu-day warm-up, %zu slots of %.0f: %+.1f%% a year, Sharpe %.2f, max drawdown %.1f%%, after costs\n", daily.size(), warmup,
              slots, capital, 100 * annual, sharpe, 100 * dd);
  std::printf("intraday: %zu trades (%.1f a day), %.0f%% gained after costs, %+.3f%% a trade after costs; %zu exit moves\n", nTrades,
              n ? double(nTrades) / n : 0.0, nTrades ? 100.0 * double(nWin) / double(nTrades) : 0.0, nTrades ? 100 * sumRet / double(nTrades) : 0.0, nRebr);
  if (!jsonOut.empty()) {
    nlohmann::ordered_json j{{"market", market}, {"days", daily.size()}, {"annual", annual}, {"sharpe", sharpe}, {"maxDrawdown", dd}, {"trades", nTrades}};
    std::ofstream(jsonOut) << j.dump(1);
  }
  return 0;
}
