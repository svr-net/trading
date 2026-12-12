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
#include "strategy/backend.hpp"
#ifdef OFM_WEBGPU
#include "events/gpu.hpp"
#endif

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

// The second stage: what a decision's best bracket then did (after costs) against what was predicted for it, a
// line through its known pairs (each market and holding period its own): the choice of the best of many brackets
// favours the ones predicted too high, and this says by how much.
struct Calib {
  double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
  void add(double x, double y) { n += 1, sx += x, sy += y, sxx += x * x, sxy += x * y; }
  double at(double x) const {
    if (n < 200) return -1;  // too few pairs yet: no trade
    const double mx = sx / n, my = sy / n, vx = sxx / n - mx * mx;
    const double b = vx > 0 ? (sxy / n - mx * my) / vx : 0.0;
    return my + b * (x - mx);
  }
};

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
  // The model is a pool of learners, each weighted by how well it predicted the outcomes it has seen (out of sample:
  // each prediction made before its outcome was known): the linear learners (above) and networks of each size,
  // learning rate and weight decay (--model linear: the linear only; nn: the networks only; pool: all, the default).
  // A learner's weight is its evidence: exp(-(its squared errors - the best's) / 2 s^2), the errors' sums over the
  // decisions known, the recent ones counting most (each session's sums kept at half-life --halflife sessions), s^2
  // the best learner's mean squared error. So the pool learns which learner, and which of the network's settings, the
  // data bear out; a learner the data do not bear out weighs nothing.
  const std::string model = arg("model", "pool");
  const bool useLinear = model != "nn", useNets = model != "linear";
  std::map<std::string, std::size_t> marketIx;
  for (const auto& m : markets) marketIx.emplace(m, marketIx.size());
  const std::size_t batch = std::max(1, std::atoi(arg("batch", "256").c_str()));
  const double poolHalfLife = std::atof(arg("halflife", "250").c_str());
  // the networks' kernels run on a back end (--backend: "threads", every CPU thread; "serial", one)
  const auto& reg = strat::backends();
  const auto bf = reg.find(arg("backend", "threads"));
  if (bf == reg.end()) die("no back end " + arg("backend", "threads"));
  const std::unique_ptr<strat::Backend> be = bf->second();
  const auto par = [&](std::size_t n, const std::function<void(std::size_t, std::size_t)>& f) { be->parallelFor(n, f); };
  const std::size_t chunks = std::max(1u, std::thread::hardware_concurrency());
  // --gpu: the networks' kernels on the GPU (WebGPU; a build with OFM_WEBGPU), the same start and the same steps
  const bool useGpu = std::find(a.begin(), a.end(), "--gpu") != a.end();
#ifndef OFM_WEBGPU
  if (useGpu) die("--gpu: this build has no WebGPU (CMake -DOFM_WEBGPU=ON)");
#endif
  struct Net {
    std::string name;
    Mlp mlp;
#ifdef OFM_WEBGPU
    std::unique_ptr<GpuMlp> gpu;
#endif
  };
  std::vector<Net> nets;
  if (useNets)
    for (std::size_t h : {std::size_t(8), std::size_t(32)})
      for (float lr : {3e-4f, 1e-3f})
        for (float dc : {0.0f, 1e-3f}) {
          Net n{"network " + std::to_string(h) + " lr " + std::to_string(lr).substr(0, 6) + " decay " + std::to_string(dc).substr(0, 5),
                Mlp(kFeatures + markets.size(), h, 2 * kActions, unsigned(nets.size() + 1))
#ifdef OFM_WEBGPU
                    ,
                {}
#endif
          };
          n.mlp.lr = lr, n.mlp.decay = dc;
#ifdef OFM_WEBGPU
          if (useGpu) n.gpu = std::make_unique<GpuMlp>(n.mlp);
#endif
          nets.push_back(std::move(n));
        }
  const auto fwd = [&](Net& n, const float* in, std::size_t rows, float* Y) {
#ifdef OFM_WEBGPU
    if (n.gpu) return n.gpu->forward(in, rows, Y, par);
#endif
    n.mlp.forward(in, rows, Y, par);
  };
  const auto trn = [&](Net& n, const float* in, std::size_t rows, const auto& lossGrad) {
#ifdef OFM_WEBGPU
    if (n.gpu) return n.gpu->train(in, rows, lossGrad, par, chunks);
#endif
    n.mlp.train(in, rows, lossGrad, par, chunks);
  };
  const std::size_t nLearners = (useLinear ? 1 : 0) + nets.size(), firstNet = useLinear ? 1 : 0;
  std::vector<std::string> learnerName;
  if (useLinear) learnerName.push_back("linear");
  for (const auto& n : nets) learnerName.push_back(n.name);
  std::vector<double> sse(nLearners, 0.0), weightSum(nLearners, 0.0);  // each learner's discounted squared errors; its weight over the days
  double nKnown = 0, weightDays = 0;
  std::vector<double> poolW(nLearners, 1.0 / double(nLearners));
  const auto reweigh = [&] {  // the learners' weights from their evidence so far
    if (nKnown < 1000) return;  // too little known yet: equal weights
    const double best = *std::min_element(sse.begin(), sse.end()), s2 = std::max(1e-12, best / nKnown);
    double z = 0;
    for (std::size_t j = 0; j < nLearners; ++j) z += poolW[j] = std::exp(-(sse[j] - best) / (2 * s2));
    for (double& x : poolW) x /= z;
  };
  // a decision's row: its features and its market
  const auto rowOf = [&](const X& x, const std::string& m, float* out) {
    for (std::size_t k = 0; k < kFeatures; ++k) out[k] = float(x[k]);
    for (std::size_t k = 0; k < markets.size(); ++k) out[kFeatures + k] = marketIx.at(m) == k ? 1.0f : 0.0f;
  };
  // every bracket's prediction for a decision (the linear learners'): its expected result (in sigma) and its
  // take-profit's chance
  const auto predictAll = [&](const X& x, std::size_t i, std::array<double, kActions>& pr, std::array<double, kActions>& pp) {
    const std::string& m = shares[i].market;
    for (std::size_t k = 0; k < kActions; ++k) {
      pr[k] = (pool ? gR[k].predict(x) : 0.0) + mR[m][k].predict(x) + base[i][k].value(kBase);
      pp[k] = std::clamp((pool ? gP[k].predict(x) : 0.0) + mP[m][k].predict(x), 0.0, 1.0);
    }
  };
  // each share's history: closes and the volume at each bar of the day
  std::vector<std::vector<double>> closes(shares.size());
  std::vector<std::vector<std::vector<double>>> vols(shares.size());
  std::map<std::string, Stats> acct, half1, half2;
  std::map<std::string, std::size_t> trades;
  std::map<std::string, double> sumNet;
  std::map<std::size_t, std::size_t> heldFor;  // the trades by their bracket's holding period
  // calibration: the predicted net result (deciles, from the evaluation) against the realised; the take-profit's chance
  std::vector<std::pair<double, double>> calR;
  std::vector<std::pair<double, double>> calP, calC;
  const std::string mid = [&] {
    std::vector<std::string> ev;
    for (const auto& d : allDays)
      if (d >= from) ev.push_back(d);
    return ev.empty() ? from : ev[ev.size() / 2];
  }();
  const std::vector<std::string> dayList(allDays.begin(), allDays.end());
  std::map<std::string, std::size_t> gOf;
  for (std::size_t g = 0; g < dayList.size(); ++g) gOf[dayList[g]] = g;
  // a decision's samples, kept until every bracket's holding period is over (its outcome then learnt: no later data)
  struct Sample {
    std::size_t i, j;
    int minute;
    X x;
    std::array<Outcome, kActions> out;
    std::array<std::size_t, kActions> ready;  // the session after whose close the bracket's outcome is known
    double sigma;
    std::size_t best = 0;  // its best bracket after costs, as predicted, and that prediction
    double pred = 0, cost = 0;
    std::array<double, kActions> pp;  // each bracket's take-profit chance, as predicted
    std::vector<std::array<float, kActions>> lp;  // each learner's expected result for each bracket (in sigma), as predicted
  };
  std::map<std::string, std::array<Calib, kHolds.size()>> calib;
  std::vector<Sample> pending;
  struct Position {
    std::size_t g;  // the session it is sold in, its minute
    int minute;
    std::size_t i;
  };
  std::map<std::string, std::vector<Position>> open;
  std::map<std::size_t, std::map<std::string, double>> pnlAt;  // each session's results sold in it, a market's slots
  for (std::size_t g = 0; g < dayList.size(); ++g) {
    const std::string& day = dayList[g];
    const bool eval = day >= from;
    // the day's contexts and the market's move at each minute
    struct Live {
      std::size_t i;
      const Session* s;
      Context c;
      std::vector<double> volAt;
      std::vector<const Session*> ahead;  // its session today and the ones after it (the longest holding period)
      std::vector<std::size_t> gs;        // their places among the sessions
    };
    std::vector<Live> live;
    std::map<std::string, std::map<int, std::pair<double, double>>> mkt;  // market -> minute -> (sum, n) of the move since the open in sigma
    for (std::size_t i = 0; i < shares.size(); ++i) {
      const auto it = shares[i].days.find(day);
      if (it == shares[i].days.end()) continue;
      auto& cl = closes[i];
      if (cl.size() < 21) continue;
      double s1 = 0, s2 = 0;
      for (std::size_t k = cl.size() - 20; k < cl.size(); ++k) {
        const double r = std::log(cl[k] / cl[k - 1]);
        s1 += r, s2 += r * r;
      }
      const double sigma = std::sqrt(std::max(0.0, s2 / 20 - (s1 / 20) * (s1 / 20)));
      if (!(sigma > 0.002)) continue;
      Live L{i, &it->second, {}, {}, {}, {}};
      L.c.sigma = sigma, L.c.prevClose = cl.back(), L.c.prevMove = std::log(cl.back() / cl[cl.size() - 2]) / sigma;
      L.c.move5 = std::log(cl.back() / cl[cl.size() - 6]) / sigma, L.c.move20 = std::log(cl.back() / cl[cl.size() - 21]) / sigma;
      const auto& vh = vols[i];
      L.volAt.assign(it->second.size(), 0.0);
      for (std::size_t j = 0; j < it->second.size(); ++j) {
        double v = 0, n = 0;
        for (std::size_t k = vh.size() > 20 ? vh.size() - 20 : 0; k < vh.size(); ++k)
          if (j < vh[k].size()) v += vh[k][j], n += 1;
        L.volAt[j] = n ? v / n : 0.0;
      }
      for (auto n = it; n != shares[i].days.end() && L.ahead.size() <= kHolds.back(); ++n) L.ahead.push_back(&n->second), L.gs.push_back(gOf[n->first]);
      live.push_back(std::move(L));
    }
    for (auto& L : live) {
      L.c.volAt = &L.volAt;
      for (const auto& b : *L.s) {
        auto& x = mkt[shares[L.i].market][b.minute];
        x.first += std::log(b.c / (*L.s)[0].o) / L.c.sigma, x.second += 1;
      }
    }
    // the day's decisions: every share, every step-th bar with a next bar to buy at
    std::vector<Sample> smp;
    for (const auto& L : live) {
      const Session& s = *L.s;
      for (std::size_t j = step - 1; j + 2 < s.size(); j += step) {
        const auto& mm = mkt[shares[L.i].market][s[j].minute];
        Sample q{L.i, j, s[j].minute, features(s, j, L.c, mm.second > 0 ? mm.first / mm.second : 0.0), {}, {}, L.c.sigma, 0, 0, 0, {}, {}};
        for (std::size_t k = 0; k < kActions; ++k) {
          q.out[k] = outcomeOf(L.ahead, j + 1, L.c.sigma, k);
          q.ready[k] = holdOf(k) < L.ahead.size() ? L.gs[std::min(holdOf(k), L.ahead.size() - 1)] : dayList.size();  // not over within the data: never learnt
          q.out[k].session = L.gs[q.out[k].session];  // its session's place among all
        }
        const Share& sh = shares[L.i];
        q.cost = roundTrip(sh, capital, spreadOther.count(sh.market) ? spreadOther[sh.market] : 0.002);
        smp.push_back(q);
      }
    }
    {  // the day's predictions: each network's forward kernel over all the day's decisions at once, the linear
       // learners', and the pool's: each learner's weighted
      std::vector<float> Xb(smp.size() * (kFeatures + markets.size()));
      for (std::size_t r = 0; r < smp.size(); ++r) rowOf(smp[r].x, shares[smp[r].i].market, Xb.data() + r * (kFeatures + markets.size()));
      std::vector<std::vector<float>> Yn(nets.size());
      for (std::size_t j = 0; j < nets.size(); ++j) Yn[j].resize(smp.size() * 2 * kActions), fwd(nets[j], Xb.data(), smp.size(), Yn[j].data());
      for (std::size_t r = 0; r < smp.size(); ++r) {
        Sample& q = smp[r];
        q.lp.assign(nLearners, {});
        std::array<double, kActions> pr{}, pp{};
        if (useLinear) {
          std::array<double, kActions> lr, lq;
          predictAll(q.x, q.i, lr, lq);
          for (std::size_t k = 0; k < kActions; ++k) q.lp[0][k] = float(lr[k]), pr[k] += poolW[0] * lr[k], pp[k] += poolW[0] * lq[k];
        }
        for (std::size_t j = 0; j < nets.size(); ++j)
          for (std::size_t k = 0; k < kActions; ++k) {
            const float y = Yn[j][r * 2 * kActions + k], t = Yn[j][r * 2 * kActions + kActions + k];
            q.lp[firstNet + j][k] = y, pr[k] += poolW[firstNet + j] * y, pp[k] += poolW[firstNet + j] / (1 + std::exp(-double(t)));
          }
        q.pred = -1e9;
        for (std::size_t k = 0; k < kActions; ++k)
          if (pr[k] * q.sigma - q.cost > q.pred) q.pred = pr[k] * q.sigma - q.cost, q.best = k;
        q.pp = pp;
      }
      for (std::size_t j = 0; j < nLearners; ++j) weightSum[j] += poolW[j];
      weightDays += 1;
    }
    // the day traded: each market's free slots, the best bracket after costs first, decision by decision in time
    if (eval) {
      std::stable_sort(smp.begin(), smp.end(), [](const Sample& x, const Sample& y) { return x.minute < y.minute; });
      for (std::size_t a0 = 0; a0 < smp.size();) {
        const int minute = smp[a0].minute;
        std::size_t a1 = a0;
        while (a1 < smp.size() && smp[a1].minute == minute) ++a1;
        std::vector<std::tuple<double, std::size_t, std::size_t>> cand;  // net expected, sample, bracket
        for (std::size_t q = a0; q < a1; ++q) {
          const Share& sh = shares[smp[q].i];
          for (std::size_t k = 0; k < kActions; ++k)
            calP.push_back({smp[q].pp[k], smp[q].out[k].take ? 1.0 : 0.0});
          const std::size_t bk = smp[q].best;
          const double best = calib[sh.market][bk / kBrackets].at(smp[q].pred);  // the prediction as such predictions then did
          calR.push_back({smp[q].pred, std::expm1(smp[q].out[bk].r) - smp[q].cost});
          calC.push_back({best, std::expm1(smp[q].out[bk].r) - smp[q].cost});
          if (best > 0) cand.emplace_back(best, q, bk);
        }
        std::sort(cand.begin(), cand.end(), [](const auto& x, const auto& y) { return std::get<0>(x) > std::get<0>(y); });
        for (const auto& [e, q, k] : cand) {
          const Share& sh = shares[smp[q].i];
          auto& pos = open[sh.market];
          pos.erase(std::remove_if(pos.begin(), pos.end(), [&](const Position& p) { return p.g < g || (p.g == g && p.minute <= minute); }), pos.end());
          if (pos.size() >= slots || std::any_of(pos.begin(), pos.end(), [&](const Position& p) { return p.i == smp[q].i; })) continue;
          const Outcome& o = smp[q].out[k];
          if (o.session >= dayList.size()) continue;
          const double got = std::expm1(o.r) - roundTrip(sh, capital, spreadOther.count(sh.market) ? spreadOther[sh.market] : 0.002);
          pnlAt[o.session][sh.market] += got / double(slots);
          const Session& sx = shares[smp[q].i].days.at(dayList[o.session]);
          pos.push_back({o.session, sx[o.exit].minute + 5, smp[q].i});
          ++trades[sh.market], sumNet[sh.market] += got, ++heldFor[holdOf(k)];
        }
        a0 = a1;
      }
      for (const auto& m : markets) {
        const double x = pnlAt.count(g) && pnlAt[g].count(m) ? pnlAt[g][m] : 0.0;
        acct[m].add(x), (day < mid ? half1 : half2)[m].add(x);
      }
    }
    pending.insert(pending.end(), std::make_move_iterator(smp.begin()), std::make_move_iterator(smp.end()));
    // the sessions closed: each bracket whose holding period is over learnt (the shared learner, the market's on what
    // it missed, the share's baseline); a decision dropped once all its brackets are
    std::vector<Sample> keep;
    for (auto& q : pending) {
      const std::string& m = shares[q.i].market;
      bool left = false;
      if (q.ready[q.best] == g) calib[m][q.best / kBrackets].add(q.pred, std::expm1(q.out[q.best].r) - q.cost);
      for (std::size_t k = 0; k < kActions; ++k) {
        if (q.ready[k] != g) {
          left = left || q.ready[k] > g;
          continue;
        }
        const double yk = std::clamp(q.out[k].r / q.sigma, -5.0, 5.0);  // each learner's error on it, as it predicted it then
        for (std::size_t j = 0; j < nLearners; ++j) sse[j] += (q.lp[j][k] - yk) * (q.lp[j][k] - yk);
        nKnown += 1;
        if (!useLinear) continue;
        const double y = q.out[k].r / q.sigma, t = q.out[k].take ? 1.0 : 0.0;  // in sigma, like the features
        double gr = 0, gp = 0;
        if (pool) gr = gR[k].predict(q.x), gp = gP[k].predict(q.x), gR[k].update(q.x, y), gP[k].update(q.x, t);
        const double mr = mR[m][k].predict(q.x);
        mR[m][k].update(q.x, y - gr), mP[m][k].update(q.x, t - gp);
        base[q.i][k].add(y - gr - mr);
      }
      if (left) keep.push_back(q);
    }
    for (Net& net : nets) {  // the network: the brackets known today, in mini-batches (the others masked), the baselines on what it missed
      std::vector<const Sample*> due;
      for (const auto& q : pending)
        if (std::any_of(q.ready.begin(), q.ready.end(), [&](std::size_t r) { return r == g; })) due.push_back(&q);
      for (std::size_t b0 = 0; b0 < due.size(); b0 += batch) {
        const std::size_t n = std::min(batch, due.size() - b0);
        std::vector<float> Xb(n * net.mlp.nIn);
        for (std::size_t r = 0; r < n; ++r) rowOf(due[b0 + r]->x, shares[due[b0 + r]->i].market, Xb.data() + r * net.mlp.nIn);
        trn(net, Xb.data(), n,
                  [&](std::size_t r, const float* y, float* dy) {
                    const Sample& q = *due[b0 + r];
                    for (std::size_t k = 0; k < kActions; ++k) {
                      if (q.ready[k] != g) {
                        dy[k] = dy[kActions + k] = 0.0f;
                        continue;
                      }
                      const float t = float(std::clamp(q.out[k].r / q.sigma, -5.0, 5.0));
                      dy[k] = std::clamp(y[k] - t, -1.0f, 1.0f);  // Huber: a far outcome pulls no harder than one sigma
                      dy[kActions + k] = 1 / (1 + std::exp(-y[kActions + k])) - (q.out[k].take ? 1.0f : 0.0f);
                    }
                  });
      }
    }
    pending = std::move(keep);
    {  // the evidence's sums, the older sessions fading, and the weights for tomorrow
      const double keepFrac = poolHalfLife > 0 ? std::exp(-0.6931471805599453 / poolHalfLife) : 1.0;
      for (double& x : sse) x *= keepFrac;
      nKnown *= keepFrac;
      reweigh();
    }
    for (std::size_t i = 0; i < shares.size(); ++i)  // every share's history, its session's close and volumes
      if (const auto it = shares[i].days.find(day); it != shares[i].days.end()) {
        closes[i].push_back(it->second.back().c);
        std::vector<double> v;
        for (const auto& b : it->second) v.push_back(b.v);
        vols[i].push_back(std::move(v));
      }
  }
  std::printf("ofm_events: %s; %s, every %zu bars, %zu slots of %.0f a market, brackets %zu (take-profit and stop of 0.25, 0.5, 1 daily volatility; held to the close or 1, 2, 4 sessions more), %s, from %s (learning from %s)\n",
              model == "pool" ? "a pool of the linear learners and 8 networks, weighted by their evidence" : model.c_str(), pool ? "pooled across the markets" : "each market on its own", step, slots, capital, kActions, forget < 1 ? "the recent days most" : "every day alike", from.c_str(),
              trainFrom.c_str());
  for (const auto& m : markets)
    std::printf("ofm_events: %s: %s | halves %s | %s; %zu trades, %+.3f%% a trade after costs\n", m.c_str(), acct[m].str().c_str(), half1[m].str().c_str(), half2[m].str().c_str(),
                trades[m], trades[m] ? 100 * sumNet[m] / double(trades[m]) : 0.0);
  {
    std::string h;
    for (const auto& [k, n] : heldFor) h += (h.empty() ? "" : ", ") + std::to_string(k) + (k == 0 ? " (the day)" : "") + ": " + std::to_string(n);
    std::printf("ofm_events: the trades by the sessions held after the one bought in: %s\n", h.c_str());
  }
  {  // the pool's learners: each one's weight on average over the sessions and at the end
    std::printf("ofm_events: the learners' weights (on average over the sessions | at the end):");
    for (std::size_t j = 0; j < nLearners; ++j)
      std::printf(" %s %.2f|%.2f;", learnerName[j].c_str(), weightDays > 0 ? weightSum[j] / weightDays : 0.0, poolW[j]);
    std::printf("\n");
  }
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
  tenths(calC, "the same, calibrated (the second stage)", 100);
  tenths(calP, "the take-profit's chance", 1);
  return 0;
}
