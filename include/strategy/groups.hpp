// The candidates' groups: shares whose returns move together, learnt each decision from their own returns (no sector
// list). k-medoids on the correlation distance 1 - rho over the window's returns both shares have, as many groups as
// the book has slots, so the book holds one order per group (its representative: the Monte Carlo's choice within it).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace strat {

// rets[c]: candidate c's returns over the window, aligned by day (NaN: no return that day). Its group, 0..k-1.
inline std::vector<int> groupsOf(const std::vector<std::vector<double>>& rets, std::size_t k) {
  const std::size_t n = rets.size();
  std::vector<int> g(n, 0);
  if (n == 0 || k <= 1) return g;
  if (k >= n) {
    for (std::size_t c = 0; c < n; ++c) g[c] = int(c);
    return g;
  }
  std::vector<double> dist(n * n, 1.0);  // 1 - rho; 1 (unrelated) where too few common days
  for (std::size_t a = 0; a < n; ++a) {
    dist[a * n + a] = 0;
    for (std::size_t b = a + 1; b < n; ++b) {
      double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0, m = 0;
      for (std::size_t t = 0; t < rets[a].size() && t < rets[b].size(); ++t) {
        const double x = rets[a][t], y = rets[b][t];
        if (!std::isfinite(x) || !std::isfinite(y)) continue;
        sa += x, sb += y, saa += x * x, sbb += y * y, sab += x * y, m += 1;
      }
      if (m < 20) continue;
      const double va = saa / m - (sa / m) * (sa / m), vb = sbb / m - (sb / m) * (sb / m);
      if (!(va > 0 && vb > 0)) continue;
      const double rho = (sab / m - (sa / m) * (sb / m)) / std::sqrt(va * vb);
      dist[a * n + b] = dist[b * n + a] = 1 - std::clamp(rho, -1.0, 1.0);
    }
  }
  // the first medoid the most central; each next the farthest from those chosen (deterministic)
  std::vector<std::size_t> med;
  {
    std::size_t best = 0;
    double bestS = std::numeric_limits<double>::max();
    for (std::size_t a = 0; a < n; ++a) {
      double s = 0;
      for (std::size_t b = 0; b < n; ++b) s += dist[a * n + b];
      if (s < bestS) bestS = s, best = a;
    }
    med.push_back(best);
  }
  while (med.size() < k) {
    std::size_t far = 0;
    double farD = -1;
    for (std::size_t a = 0; a < n; ++a) {
      double d = std::numeric_limits<double>::max();
      for (std::size_t m : med) d = std::min(d, dist[a * n + m]);
      if (d > farD) farD = d, far = a;
    }
    med.push_back(far);
  }
  for (int it = 0; it < 20; ++it) {
    for (std::size_t a = 0; a < n; ++a) {
      std::size_t bg = 0;
      for (std::size_t q = 1; q < k; ++q)
        if (dist[a * n + med[q]] < dist[a * n + med[bg]]) bg = q;
      g[a] = int(bg);
    }
    bool moved = false;
    for (std::size_t q = 0; q < k; ++q) {  // each group's medoid: the member nearest the others
      std::size_t best = med[q];
      double bestS = std::numeric_limits<double>::max();
      for (std::size_t a = 0; a < n; ++a) {
        if (g[a] != int(q)) continue;
        double s = 0;
        for (std::size_t b = 0; b < n; ++b)
          if (g[b] == int(q)) s += dist[a * n + b];
        if (s < bestS) bestS = s, best = a;
      }
      moved = moved || best != med[q], med[q] = best;
    }
    if (!moved) break;
  }
  return g;
}

// The candidates' groups from the data alone: two candidates are alike when their returns, the day's move common to
// all the candidates taken out, are correlated beyond chance (over 2 standard errors, 2 / sqrt(days)); a group holds
// only candidates alike pairwise (complete linkage: no chain of looser links), so the number of groups, and of
// orders, is as many as the day's candidates are distinct. Its group, 0..groups-1.
// common: take the day's common move out first (false: the raw returns, so the shares that move with the market
// fall together); average: a group's members alike on average (average linkage) instead of every pair alike.
inline std::vector<int> groupsAlike(const std::vector<std::vector<double>>& rets, bool common = true, bool average = false) {
  const std::size_t n = rets.size();
  std::vector<int> g(n);
  for (std::size_t c = 0; c < n; ++c) g[c] = int(c);
  if (n < 2) return g;
  const std::size_t T = rets[0].size();
  const bool common_ = common;
  std::vector<double> commonMove(T, 0.0), cnt(T, 0.0);
  for (const auto& r : rets)
    for (std::size_t t = 0; t < T && t < r.size(); ++t)
      if (std::isfinite(r[t])) commonMove[t] += r[t], cnt[t] += 1;
  for (std::size_t t = 0; t < T; ++t) commonMove[t] = common_ && cnt[t] > 0 ? commonMove[t] / cnt[t] : 0.0;
  std::vector<double> rho(n * n, 0.0), bar(n * n, 1.0);  // the residuals' correlation, its bar (2 / sqrt(days))
  for (std::size_t a = 0; a < n; ++a)
    for (std::size_t b = a + 1; b < n; ++b) {
      double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0, m = 0;
      for (std::size_t t = 0; t < T && t < rets[a].size() && t < rets[b].size(); ++t) {
        if (!std::isfinite(rets[a][t]) || !std::isfinite(rets[b][t])) continue;
        const double x = rets[a][t] - commonMove[t], y = rets[b][t] - commonMove[t];
        sa += x, sb += y, saa += x * x, sbb += y * y, sab += x * y, m += 1;
      }
      if (m < 20) continue;
      const double va = saa / m - (sa / m) * (sa / m), vb = sbb / m - (sb / m) * (sb / m);
      if (!(va > 0 && vb > 0)) continue;
      rho[a * n + b] = rho[b * n + a] = (sab / m - (sa / m) * (sb / m)) / std::sqrt(va * vb);
      bar[a * n + b] = bar[b * n + a] = 2 / std::sqrt(m);
    }
  // complete linkage: merge the two groups whose least alike pair is the most alike, while that pair is over its bar
  std::vector<std::vector<std::size_t>> groups(n);
  for (std::size_t c = 0; c < n; ++c) groups[c] = {c};
  for (;;) {
    double best = 0;
    std::size_t ga = 0, gb = 0;
    bool any = false;
    for (std::size_t x = 0; x < groups.size(); ++x)
      for (std::size_t y = x + 1; y < groups.size(); ++y) {
        double least = std::numeric_limits<double>::max(), sum = 0;
        bool alike = true;
        for (std::size_t a : groups[x])
          for (std::size_t b : groups[y]) {
            const double z = rho[a * n + b] - bar[a * n + b];  // how far over its bar
            alike = alike && z > 0, least = std::min(least, z), sum += z;
          }
        if (average) least = sum / double(groups[x].size() * groups[y].size()), alike = least > 0;
        if (alike && (!any || least > best)) best = least, ga = x, gb = y, any = true;
      }
    if (!any) break;
    groups[ga].insert(groups[ga].end(), groups[gb].begin(), groups[gb].end());
    groups.erase(groups.begin() + long(gb));
  }
  for (std::size_t q = 0; q < groups.size(); ++q)
    for (std::size_t c : groups[q]) g[c] = int(q);
  return g;
}

}  // namespace strat
