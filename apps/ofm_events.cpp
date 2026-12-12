// ofm_events: the pooled event model (include/events/events.hpp) learnt and traded walk-forward on the 5-minute
// store, every share of every market given at once.
//
//   ofm_events --intraday ROOT --market UK=LSE --market EU=AMS [--from 2023-01-01] [--train-from 2021-01-01]
//              [--step 3] [--capital 5000] [--slots 10] [--stamp-free aim.txt] [--spreads UK=spreads/UK ...]
//              [--pool 1] [--forget 1]
//
// Each session, at every `step`-th bar, every share's every bracket is predicted (its expected log result before
// costs, the chance its take-profit comes first) by what was learnt from the sessions before; a market's free slots
// take the shares whose best bracket pays most after its round trip (bought at the next bar's open, sold at its
// take-profit, its stop or the session's close). Then the session's outcomes are learnt. Reported from --from: each
// market's account after costs (a year, Sharpe, by halves), and how well the predictions came true (calibration).
// --pool 0: each market learnt on its own (no learner shared across markets), to compare.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "events/events.hpp"

namespace fs = std::filesystem;
using namespace events;

namespace {

[[noreturn]] void die(const std::string& why) {
  std::cerr << "ofm_events: " << why << "\n";
  std::exit(2);
}

struct Share {
  std::string market, ticker;
  std::map<std::string, Session> days;
  double spread = -1;  // its measured quoted spread (a fraction), -1: not measured
  bool stampFree = false;
};

// A market's round trip as a share of the order's value (IBKR's fixed pricing; the UK's stamp duty on buying, the
// spread crossed once).
double roundTrip(const Share& s, double value, double spreadOther) {
  const double commission = std::max(3.0, 0.0005 * value);
  const double tax = s.market == "UK" && !s.stampFree ? 0.005 : 0.0;
  return 2 * commission / value + tax + (s.spread >= 0 ? s.spread : spreadOther);
}

// The measured spreads (spreads/<MARKET>/*.csv: date,ticker,open,day,bars): each share's median day.
std::map<std::string, double> spreadsOf(const fs::path& dir) {
  std::map<std::string, std::vector<double>> by;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    std::ifstream in(e.path());
    std::string l;
    std::getline(in, l);
    while (std::getline(in, l)) {
      std::stringstream ss(l);
      std::string d, t, o, day;
      std::getline(ss, d, ','), std::getline(ss, t, ','), std::getline(ss, o, ','), std::getline(ss, day, ',');
      const double v = std::atof(day.c_str());
      if (v > 0) by[t.substr(t.find(':') == std::string::npos ? 0 : t.find(':') + 1)].push_back(v);
    }
  }
  std::map<std::string, double> out;
  for (auto& [t, v] : by) std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end()), out[t] = v[v.size() / 2];
  return out;
}

struct Stats {
  double s = 0, s2 = 0, lg = 0, n = 0;
  void add(double x) { s += x, s2 += x * x, lg += std::log1p(x), n += 1; }
  std::string str() const {
    const double m = n ? s / n : 0, sd = n ? std::sqrt(std::max(0.0, s2 / n - m * m)) : 0;
    char b[96];
    std::snprintf(b, sizeof b, "%+.1f%% a year, Sharpe %.2f", n ? 100 * std::expm1(lg * 252 / n) : 0.0, sd > 0 ? m / sd * std::sqrt(252.0) : 0.0);
    return b;
  }
};

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> a(argv + 1, argv + argc);
  const auto arg = [&](const std::string& k, const std::string& d = "") {
    for (std::size_t i = 0; i + 1 < a.size(); ++i)
      if (a[i] == "--" + k) return a[i + 1];
    return d;
  };
  const auto args = [&](const std::string& k) {
    std::vector<std::string> v;
    for (std::size_t i = 0; i + 1 < a.size(); ++i)
      if (a[i] == "--" + k) v.push_back(a[i + 1]);
    return v;
  };
  const std::string root = arg("intraday"), from = arg("from", "2023-01-01"), trainFrom = arg("train-from", "2021-01-01");
  const std::size_t step = std::max(1, std::atoi(arg("step", "3").c_str())), slots = std::max(1, std::atoi(arg("slots", "10").c_str()));
  const double capital = std::atof(arg("capital", "5000").c_str()), forget = std::atof(arg("forget", "1").c_str());
  const bool pool = arg("pool", "1") != "0";
  if (root.empty() || args("market").empty()) die("usage: ofm_events --intraday ROOT --market UK=LSE [--market EU=AMS] ...");
  std::set<std::string> stampFree;
  if (const std::string sf = arg("stamp-free"); !sf.empty()) {
    std::ifstream in(sf);
    for (std::string l; std::getline(in, l);)
      if (!l.empty()) stampFree.insert(l.substr(l.find(':') == std::string::npos ? 0 : l.find(':') + 1));
  }
  std::map<std::string, std::map<std::string, double>> spreads;
  std::map<std::string, double> spreadOther;
  for (const auto& x : args("spreads")) {
    const auto e = x.find('=');
    spreads[x.substr(0, e)] = spreadsOf(x.substr(e + 1));
    std::vector<double> v;
    for (const auto& [t, sp] : spreads[x.substr(0, e)]) v.push_back(sp);
    if (!v.empty()) std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end()), spreadOther[x.substr(0, e)] = v[v.size() / 2];
  }
  // every share's bars, the markets' exchanges' folders, loaded across the threads
  std::vector<Share> shares;
  std::vector<std::string> markets;
  for (const auto& x : args("market")) {
    const auto e = x.find('=');
    const std::string m = x.substr(0, e);
    markets.push_back(m);
    std::stringstream ex(x.substr(e + 1));
    for (std::string folder; std::getline(ex, folder, ',');)
      for (const auto& d : fs::directory_iterator(fs::path(root) / folder))
        if (d.is_directory()) shares.push_back({m, d.path().filename().string(), {}, -1, false});
  }
  {
    std::vector<std::thread> th;
    const std::size_t nt = std::max(1u, std::thread::hardware_concurrency());
    std::map<std::string, std::string> folderOf;
    for (const auto& x : args("market")) folderOf[x.substr(0, x.find('='))] = x.substr(x.find('=') + 1);
    for (std::size_t t = 0; t < nt; ++t)
      th.emplace_back([&, t] {
        for (std::size_t i = t; i < shares.size(); i += nt) {
          std::stringstream ex(folderOf[shares[i].market]);
          for (std::string folder; std::getline(ex, folder, ',');)
            if (fs::is_directory(fs::path(root) / folder / shares[i].ticker)) {
              auto d = loadBars(fs::path(root) / folder / shares[i].ticker);
              for (auto it = d.begin(); it != d.end();) it = it->first < trainFrom || it->second.size() < 20 ? d.erase(it) : std::next(it);
              shares[i].days = std::move(d);
            }
        }
      });
    for (auto& x : th) x.join();
  }
  for (auto& s : shares) {
    if (spreads.count(s.market) && spreads[s.market].count(s.ticker)) s.spread = spreads[s.market][s.ticker];
    s.stampFree = stampFree.count(s.ticker) > 0;
  }
  std::set<std::string> allDays;
  for (const auto& s : shares)
    for (const auto& [d, b] : s.days) allDays.insert(d);
  std::fprintf(stderr, "ofm_events: %zu shares, %zu sessions (%s .. %s)\n", shares.size(), allDays.size(), allDays.empty() ? "" : allDays.begin()->c_str(),
               allDays.empty() ? "" : allDays.rbegin()->c_str());
  // the learners: per bracket the expected result and the take-profit's chance, shared by all (pool) and each market's
  // own on what the shared one missed; each share's baseline on what both missed
  std::vector<Rls> gR(kActions, Rls(10.0, forget)), gP(kActions, Rls(10.0, forget));
  std::map<std::string, std::vector<Rls>> mR, mP;
  for (const auto& m : markets) mR[m] = std::vector<Rls>(kActions, Rls(pool ? 1.0 : 10.0, forget)), mP[m] = mR[m];
  std::vector<std::array<Baseline, kActions>> base(shares.size());
  constexpr double kBase = 200;
  // each share's history: closes and the volume at each bar of the day
  std::vector<std::vector<double>> closes(shares.size());
  std::vector<std::vector<std::vector<double>>> vols(shares.size());
  std::map<std::string, Stats> acct, half1, half2;
  std::map<std::string, std::size_t> trades;
  std::map<std::string, double> sumNet;
  // calibration: the predicted net result (deciles, from the evaluation) against the realised; the take-profit's chance
  std::vector<std::pair<double, double>> calR;
  std::vector<std::pair<double, double>> calP;
  const std::string mid = [&] {
    std::vector<std::string> ev;
    for (const auto& d : allDays)
      if (d >= from) ev.push_back(d);
    return ev.empty() ? from : ev[ev.size() / 2];
  }();
  for (const auto& day : allDays) {
    const bool eval = day >= from;
    // the day's contexts and the market's move at each minute
    struct Live {
      std::size_t i;
      const Session* s;
      Context c;
      std::vector<double> volAt;
    };
    std::vector<Live> live;
    std::map<std::string, std::map<int, std::pair<double, double>>> mkt;  // market -> minute -> (sum, n) of the move since the open in sigma
    for (std::size_t i = 0; i < shares.size(); ++i) {
      const auto it = shares[i].days.find(day);
      if (it == shares[i].days.end()) continue;
      auto& cl = closes[i];
      if (cl.size() >= 21) {
        double s = 0, s2 = 0;
        for (std::size_t k = cl.size() - 20; k < cl.size(); ++k) {
          const double r = std::log(cl[k] / cl[k - 1]);
          s += r, s2 += r * r;
        }
        const double sigma = std::sqrt(std::max(0.0, s2 / 20 - (s / 20) * (s / 20)));
        if (sigma > 0.002) {
          Live L{i, &it->second, {}, {}};
          L.c.sigma = sigma, L.c.prevClose = cl.back(), L.c.prevMove = std::log(cl.back() / cl[cl.size() - 2]) / sigma;
          const auto& vh = vols[i];
          const std::size_t nb = it->second.size();
          L.volAt.assign(nb, 0.0);
          for (std::size_t j = 0; j < nb; ++j) {
            double v = 0, n = 0;
            for (std::size_t k = vh.size() > 20 ? vh.size() - 20 : 0; k < vh.size(); ++k)
              if (j < vh[k].size()) v += vh[k][j], n += 1;
            L.volAt[j] = n ? v / n : 0.0;
          }
          live.push_back(std::move(L));
        }
      }
    }
    for (auto& L : live) {
      L.c.volAt = &L.volAt;
      const Session& s = *L.s;
      for (const auto& b : s) {
        auto& x = mkt[shares[L.i].market][b.minute];
        x.first += std::log(b.c / s[0].o) / L.c.sigma, x.second += 1;
      }
    }
    // the day's samples: every share, every step-th bar with a next bar to buy at
    struct Sample {
      std::size_t li, j;
      X x;
      std::array<double, kActions> pr, pp;
      std::array<Outcome, kActions> out;
    };
    std::vector<Sample> smp;
    for (std::size_t li = 0; li < live.size(); ++li) {
      const Session& s = *live[li].s;
      const std::size_t i = live[li].i;
      for (std::size_t j = step - 1; j + 2 < s.size(); j += step) {
        const auto& mm = mkt[shares[i].market][s[j].minute];
        Sample q{li, j, features(s, j, live[li].c, mm.second > 0 ? mm.first / mm.second : 0.0), {}, {}, {}};
        for (std::size_t k = 0; k < kActions; ++k) {
          const double g = gR[k].predict(q.x), gp = gP[k].predict(q.x);
          q.pr[k] = (pool ? g : 0.0) + mR[shares[i].market][k].predict(q.x) + base[i][k].value(kBase);
          q.pp[k] = std::clamp((pool ? gp : 0.0) + mP[shares[i].market][k].predict(q.x), 0.0, 1.0);
          q.out[k] = outcomeOf(s, j + 1, live[li].c.sigma, k);
          q.out[k].r /= live[li].c.sigma;  // learnt in sigma, like the features
        }
        smp.push_back(q);
      }
    }
    // the day traded: each market's free slots, the best bracket after costs first, decision by decision in time
    if (eval) {
      std::map<std::string, double> pnl;
      std::map<std::string, std::vector<int>> busyTill;  // each slot's exit minute
      std::map<std::string, std::set<std::size_t>> held;  // the shares with a position today (one at a time)
      std::stable_sort(smp.begin(), smp.end(), [&](const Sample& x, const Sample& y) { return (*live[x.li].s)[x.j].minute < (*live[y.li].s)[y.j].minute; });
      for (std::size_t a0 = 0; a0 < smp.size();) {
        const int minute = (*live[smp[a0].li].s)[smp[a0].j].minute;
        std::size_t a1 = a0;
        while (a1 < smp.size() && (*live[smp[a1].li].s)[smp[a1].j].minute == minute) ++a1;
        std::vector<std::tuple<double, std::size_t, std::size_t>> cand;  // net expected, sample, bracket
        for (std::size_t q = a0; q < a1; ++q) {
          const Share& sh = shares[live[smp[q].li].i];
          const double cost = roundTrip(sh, capital, spreadOther.count(sh.market) ? spreadOther[sh.market] : 0.002);
          double best = -1e9;
          std::size_t bk = 0;
          for (std::size_t k = 0; k < kActions; ++k)
            if (smp[q].pr[k] * live[smp[q].li].c.sigma - cost > best) best = smp[q].pr[k] * live[smp[q].li].c.sigma - cost, bk = k;
          calR.push_back({best, smp[q].out[bk].r * live[smp[q].li].c.sigma - cost});
          for (std::size_t k = 0; k < kActions; ++k) calP.push_back({smp[q].pp[k], smp[q].out[k].take ? 1.0 : 0.0});
          if (best > 0) cand.emplace_back(best, q, bk);
        }
        std::sort(cand.begin(), cand.end(), [](const auto& x, const auto& y) { return std::get<0>(x) > std::get<0>(y); });
        for (const auto& [e, q, k] : cand) {
          const Share& sh = shares[live[smp[q].li].i];
          auto& busy = busyTill[sh.market];
          busy.erase(std::remove_if(busy.begin(), busy.end(), [&](int t) { return t <= minute; }), busy.end());
          if (busy.size() >= slots || held[sh.market].count(smp[q].li)) continue;
          const Outcome& o = smp[q].out[k];
          const double cost = roundTrip(sh, capital, spreadOther.count(sh.market) ? spreadOther[sh.market] : 0.002);
          const double net = std::expm1(o.r * live[smp[q].li].c.sigma) - cost;
          pnl[sh.market] += net / double(slots);
          busy.push_back((*live[smp[q].li].s)[o.exit].minute + 5);
          held[sh.market].insert(smp[q].li);
          ++trades[sh.market], sumNet[sh.market] += net;
        }
        a0 = a1;
      }
      for (const auto& m : markets) acct[m].add(pnl[m]), (day < mid ? half1 : half2)[m].add(pnl[m]);
    }
    // the session closed: its outcomes learnt (the shared learner, the market's on what it missed, the share's baseline)
    for (const auto& q : smp) {
      const std::size_t i = live[q.li].i;
      const std::string& m = shares[i].market;
      for (std::size_t k = 0; k < kActions; ++k) {
        const double y = q.out[k].r, t = q.out[k].take ? 1.0 : 0.0;
        double g = 0, gp = 0;
        if (pool) g = gR[k].predict(q.x), gp = gP[k].predict(q.x), gR[k].update(q.x, y), gP[k].update(q.x, t);
        const double mr = mR[m][k].predict(q.x);
        mR[m][k].update(q.x, y - g), mP[m][k].update(q.x, t - gp);
        base[i][k].add(y - g - mr);
      }
    }
    for (std::size_t i = 0; i < shares.size(); ++i)  // every share's history, its session's close and volumes
      if (const auto it = shares[i].days.find(day); it != shares[i].days.end()) {
        closes[i].push_back(it->second.back().c);
        std::vector<double> v;
        for (const auto& b : it->second) v.push_back(b.v);
        vols[i].push_back(std::move(v));
      }
  }
  std::printf("ofm_events: %s, every %zu bars, %zu slots of %.0f a market, brackets %zu (take-profit and stop of 0.25, 0.5, 1 daily volatility), %s, from %s (learning from %s)\n",
              pool ? "pooled across the markets" : "each market on its own", step, slots, capital, kActions, forget < 1 ? "the recent days most" : "every day alike", from.c_str(),
              trainFrom.c_str());
  for (const auto& m : markets)
    std::printf("ofm_events: %s: %s | halves %s | %s; %zu trades, %+.3f%% a trade after costs\n", m.c_str(), acct[m].str().c_str(), half1[m].str().c_str(), half2[m].str().c_str(),
                trades[m], trades[m] ? 100 * sumNet[m] / double(trades[m]) : 0.0);
  // calibration: the predicted net result in tenths against the realised; the take-profit's chance in tenths
  const auto tenths = [](std::vector<std::pair<double, double>> v, const char* what, double scale) {
    if (v.size() < 100) return;
    std::sort(v.begin(), v.end());
    std::printf("ofm_events: %s, in tenths of the prediction (predicted -> realised):", what);
    for (std::size_t q = 0; q < 10; ++q) {
      double p = 0, r = 0;
      const std::size_t a0 = v.size() * q / 10, a1 = v.size() * (q + 1) / 10;
      for (std::size_t k = a0; k < a1; ++k) p += v[k].first, r += v[k].second;
      std::printf(" %.3g->%.3g", scale * p / double(a1 - a0), scale * r / double(a1 - a0));
    }
    std::printf("\n");
  };
  tenths(calR, "every decision's best bracket, its result after costs (%)", 100);
  tenths(calP, "the take-profit's chance", 1);
  return 0;
}
