// The engine's model interface (apps/ofm_strategy): the day's market as a View that ends at the day's close (a read
// of any later day throws, so nothing can look ahead), and the model that lists the day's candidates for the neural
// nested Monte Carlo. There are no injectable strategies: the engine has one model.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "strategy/backend.hpp"

namespace strat {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// A day "yyyy-mm-dd" as the number yyyymmdd: what a day's random draws are keyed by (its date, not its place in the
// data, so a share's futures are the same however far back the data starts: the 5-minute checks read only the years
// they use)
inline int dayNum(const std::string& day) {
  return day.size() >= 10 ? std::atoi(day.substr(0, 4).c_str()) * 10000 + std::atoi(day.substr(5, 2).c_str()) * 100 + std::atoi(day.substr(8, 2).c_str()) : 0;
}

// The market as known after the close of day t: every read of a later day throws.
struct Data {
  std::size_t T = 0, N = 0;
  std::vector<std::string> days, tickers;
  std::vector<double> O, H, L, C, V;  // the bars (NaN: no bar), row-major [day * N + share]
  std::vector<double> LF;             // the day's low before its high (1), after it (0), unknown (NaN): its real path
  // What a buy placed in session t trades on: the session from the minute the buys go in (scan/opening.hpp: 5 minutes
  // after the open), its open the price then, and the value its first 5-minute bar trades. Learnt, simulated and
  // backtested from there: at the opening print too little trades to fill an order (UK, 26 Dec: its gain at the print,
  // +2.47% a buy, was +0.77% 5 minutes later). O NaN: that session's 5-minute bars not known (not bought, not learnt
  // from); no entries at all (a market without 5-minute bars): the whole session from its open.
  struct Entry {
    double O = kNaN, H = kNaN, L = kNaN, V = kNaN, first = kNaN;
    bool highFirst = false;
    // whether anything traded as a buy went in (first: that bar's traded value; NaN: not known, taken as traded): where
    // nothing did, its price is only the last one before, and no order fills at it
    bool traded() const { return first != 0; }
  };
  std::vector<Entry> entry;
  std::size_t entryFrom = 0;          // the first session whose entries most shares have
  Entry entryAt(std::size_t t, std::size_t i) const {
    const std::size_t x = t * N + i;
    return entry.empty() ? Entry{O[x], H[x], L[x], V[x], kNaN, highFirst(t, i)} : entry[x];
  }
  // a day whose high came before its low (its 5-minute bars say so): a stop and a take-profit both reached, the
  // take-profit first
  bool highFirst(std::size_t t, std::size_t i) const { return !LF.empty() && LF[t * N + i] == 0.0; }
  std::vector<double> Cf;             // the close carried forward over a few missing bars (the signals' price)
  std::vector<double> ret;            // the day's log return of Cf (NaN before a share's first bar)
  std::vector<double> sigma;          // the daily volatility: 60 sessions of ret
  std::vector<double> value;          // the median traded value of the last 20 bars (the market's currency)
  std::vector<double> mkt;            // the day's mean return of the tradable shares
  std::vector<double> lead;           // the lead market's move from the close of t to the next open (empty: no lead)
  std::vector<double> leadBeta;       // the open's gap on that move, learnt on the sessions before (leadRefs)
  std::vector<double> ref;            // the price the next session's orders are set from (empty: Cf, the close)
  // The next session's orders' reference: the close, or with a lead the open its move implies (leadRefs)
  double refAt(std::size_t x) const { return ref.empty() ? Cf[x] : ref[x]; }
  std::vector<std::size_t> first;     // each share's first bar
  // The last session of a share's exchange (its ticker's prefix, ASX:BHP) at or before day t: a market of several
  // exchanges has days only some of them trade (Sydney's holidays, Singapore open), and after such a day the closed
  // one's shares are as at their last session, still there to buy at the next.
  std::vector<std::uint32_t> venue;    // each share's exchange
  std::vector<std::uint32_t> session;  // [day * exchanges + exchange] (sessions())
  std::size_t sessionAt(std::size_t t, std::size_t i) const { return session[t * (session.size() / T) + venue[i]]; }
};

class View {
 public:
  View(const Data& d, std::size_t t, const char* tradable, const Backend& b) : d_(d), t_(t), in_(tradable), b_(b) {}
  // The chosen back end's parallel loop over [0, n), for a strategy's own per-share work (write only index i's output).
  void parallel(std::size_t n, const std::function<void(std::size_t, std::size_t)>& f) const { b_.parallelFor(n, f); }
  std::size_t t() const { return t_; }
  std::size_t N() const { return d_.N; }
  const std::string& ticker(std::size_t i) const { return d_.tickers[i]; }
  const std::string& day(std::size_t s) const { return d_.days[check(s)]; }
  bool tradable(std::size_t i) const { return in_[i] != 0; }             // in the day's universe
  bool bar(std::size_t s, std::size_t i) const { return std::isfinite(d_.C[at(s, i)]); }  // a real bar on day s
  double close(std::size_t s, std::size_t i) const { return d_.Cf[at(s, i)]; }
  double open(std::size_t s, std::size_t i) const { return d_.O[at(s, i)]; }
  double high(std::size_t s, std::size_t i) const { return d_.H[at(s, i)]; }    // NaN: no bar
  double low(std::size_t s, std::size_t i) const { return d_.L[at(s, i)]; }     // NaN: no bar
  double volume(std::size_t s, std::size_t i) const { return d_.V[at(s, i)]; }  // NaN: no bar (0: no volumes)
  double ret(std::size_t s, std::size_t i) const { return d_.ret[at(s, i)]; }
  double sigma(std::size_t s, std::size_t i) const { return d_.sigma[at(s, i)]; }
  double value(std::size_t s, std::size_t i) const { return d_.value[at(s, i)]; }
  double market(std::size_t s) const { return d_.mkt[check(s)]; }
  std::size_t first(std::size_t i) const { return d_.first[i]; }
  // The return of the carried-forward close from day a to day b (a < b <= t), NaN when either is missing.
  double change(std::size_t a, std::size_t b, std::size_t i) const {
    const double x = close(a, i), y = close(b, i);
    return x > 0 && y > 0 ? y / x - 1 : kNaN;
  }

 private:
  std::size_t check(std::size_t s) const {
    if (s > t_) throw std::logic_error("look-ahead: a strategy read a day after the close it decides on");
    return s;
  }
  std::size_t at(std::size_t s, std::size_t i) const { return check(s) * d_.N + i; }
  const Data& d_;
  std::size_t t_;
  const char* in_;
  const Backend& b_;
};

using Params = std::map<std::string, double>;

class Strategy {
 public:
  virtual ~Strategy() = default;
  virtual std::string about() const = 0;  // one line: what it does and where the evidence is
  // Its parameters and their defaults. The engine reads: warmup (sessions of history a share needs).
  virtual Params defaults() const = 0;
  // The day's score of every share (higher: more wanted); NaN where it is not wanted at all. Only the
  // tradable shares with a finite score are considered; the book holds the `slots` highest.
  virtual void score(const View& v, const Params& p, std::vector<double>& out) const = 0;
  // Why share i scores as it does, in a sentence (the page's pop-up).
  virtual std::string reason(const View& v, const Params& p, std::size_t i) const = 0;
};

}  // namespace strat
