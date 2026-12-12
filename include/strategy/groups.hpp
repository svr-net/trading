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

}  // namespace strat
