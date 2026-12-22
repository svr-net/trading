// The quoted spreads the bridge measures at IBKR: the store's spreads/<MARKET>/<yyyy-mm>.csv (date,ticker,open,day,
// bars), each share's median day spread (the whole spread, a fraction of the price) over every file, and the median of
// those for a share without one. The engine's round trips and the last half-hour's limits (scan/late.hpp) pay them.
#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace spreads {

struct Spreads {
  std::map<std::string, double> of;  // ticker (the store's: AAPL, BRK.B) -> its median day spread
  double other = 0;                  // the median of those: a share without its own (0: none measured)
  double at(const std::string& ticker, double fallback) const {
    const auto it = of.find(ticker);
    return it != of.end() ? it->second : other > 0 ? other : fallback;
  }
};

inline Spreads read(const std::filesystem::path& dir) {
  std::map<std::string, std::vector<double>> got;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    std::ifstream f(e.path());
    std::string l;
    std::getline(f, l);
    while (std::getline(f, l)) {
      const auto c1 = l.find(','), c2 = l.find(',', c1 + 1), c3 = l.find(',', c2 + 1), c4 = l.find(',', c3 + 1);
      if (c3 == std::string::npos) continue;
      const double v = std::atof(l.substr(c3 + 1, c4 == std::string::npos ? std::string::npos : c4 - c3 - 1).c_str());
      if (v > 0) got[l.substr(c1 + 1, c2 - c1 - 1)].push_back(v);
    }
  }
  Spreads s;
  std::vector<double> all;
  for (auto& [t, v] : got) {
    std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
    s.of[t] = v[v.size() / 2], all.push_back(v[v.size() / 2]);
  }
  if (!all.empty()) {
    std::nth_element(all.begin(), all.begin() + long(all.size() / 2), all.end());
    s.other = all[all.size() / 2];
  }
  return s;
}

}  // namespace spreads
