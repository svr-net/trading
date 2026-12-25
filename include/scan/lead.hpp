// A lead market's move each session: the mean of its shares' moves from their last close (each under 20%; a session of
// fewer than 30 shares none), as a log. Asia-Pacific's lead is the US: its session after Sydney's close moves the next
// ASX open, and the engine sets the market's orders from the open that move implies (strat::leadRefs, --lead). The
// scan's (ofm_scan lead, from the store's daily bars) and the bridge's (APAC's place step, from its own US daily bars)
// are this one function: the move the bridge sets the orders from is the one the engine learnt on.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace lead {

using Bar = std::tuple<std::string, std::string, double>;  // date (yyyy-mm-dd), ticker, close

// A daily-bars table's bars (its first row the header, with date, ticker and close), appended to out.
inline void bars(const std::vector<std::vector<std::string>>& rows, std::vector<Bar>& out) {
  if (rows.empty()) return;
  const auto& h = rows[0];
  const auto col = [&](const char* n) { return std::size_t(std::find(h.begin(), h.end(), n) - h.begin()); };
  const std::size_t cd = col("date"), ct = col("ticker"), cc = col("close"), w = std::max({cd, ct, cc});
  if (w >= h.size()) return;
  for (std::size_t r = 1; r < rows.size(); ++r)
    if (rows[r].size() > w && rows[r][cd].size() >= 10)
      if (const double c = std::atof(rows[r][cc].c_str()); c > 0) out.emplace_back(rows[r][cd].substr(0, 10), rows[r][ct], c);
}

// Each session's move (a bar twice counted once).
inline std::map<std::string, double> moves(std::vector<Bar> b) {
  std::sort(b.begin(), b.end());
  b.erase(std::unique(b.begin(), b.end(), [](const Bar& x, const Bar& y) { return std::get<0>(x) == std::get<0>(y) && std::get<1>(x) == std::get<1>(y); }), b.end());
  std::map<std::string, double> last;                   // each share's last close
  std::map<std::string, std::pair<double, int>> moved;  // each session's moves: their sum, their number
  for (const auto& [day, tk, c] : b) {
    if (const auto it = last.find(tk); it != last.end())
      if (const double r = c / it->second - 1; std::fabs(r) < 0.2) moved[day].first += r, ++moved[day].second;
    last[tk] = c;
  }
  std::map<std::string, double> out;
  for (const auto& [day, m] : moved)
    if (m.second >= 30) out[day] = std::log1p(m.first / m.second);
  return out;
}

}  // namespace lead
