// The account's risk limits (config/risk.json, written beside the history by the gateway workflow every round) and the
// one check every order passes before it leaves for IBKR (Ib::place): whichever book, market or endpoint sends it. A buy
// passes only when the account is IBKR's paper account, its loss is within the limits and the buy leaves no share, and
// everything together, over its part of the account; what cannot be read refuses it. A sale always passes, but never for
// more than is held.
#pragma once

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "bridge/broker.hpp"
#include "bridge/csv.hpp"
#include "bridge/holds.hpp"

namespace bridge::risk {

inline const std::string kSays = "risk limits: ";  // how a refusal's message begins (said)

// Each a part of the account's value (its net liquidation).
struct Limits {
  bool stop = false;       // the kill switch: no new buys anywhere
  double dayLoss = 0.01;   // lost since the day's start: no new buys for the rest of the day
  double drawdown = 0.08;  // under the account's highest value: no new buys until `resumed` is set again
  double perShare = 0.05;  // the most in one share
  double perIndex = 0.5;   // the most in the index CFD, at its full exposure
  double perFund = 0.3;    // the most in the world fund (bridge/fund.hpp)
  double invested = 1;     // the most in everything together, the CFD at its full exposure: nothing bought on margin
  std::string resumed;     // set by hand to a new date: the day's start and the highest value counted afresh from now
  std::string wrong;       // the file cannot be used: no new buys
};
// The world fund: iShares Core MSCI World, in London, in pence. Its own limit is this one listing's alone.
inline const std::string kFund = "SWDA";
inline bool isFund(const Share& s) { return s.symbol == kFund && s.currency == "GBP" && s.secType == "STK"; }

inline Limits limits(const std::filesystem::path& file) {
  Limits l;
  if (!std::filesystem::exists(file)) return l;
  const std::map<std::string, double*> parts{{"dayLoss", &l.dayLoss}, {"drawdown", &l.drawdown}, {"perShare", &l.perShare}, {"perIndex", &l.perIndex}, {"perFund", &l.perFund}, {"invested", &l.invested}};
  try {
    const ojson j = ojson::parse(std::ifstream(file));
    for (const auto& [k, v] : j.items()) {
      if (const auto p = parts.find(k); p != parts.end()) {
        if (!v.is_number() || !(v.get<double>() > 0) || v.get<double>() > 1) throw std::runtime_error(k + " must be over 0 and at most 1");
        *p->second = v.get<double>();
      } else if (k == "stop") l.stop = v.get<bool>();
      else if (k == "resumed") l.resumed = v.get<std::string>();
      else if (k != "note") throw std::runtime_error("\"" + k + "\" is no limit");  // a limit misspelt would not hold
    }
  } catch (const std::exception& e) {
    l.wrong = std::string("config/risk.json cannot be used (") + e.what() + ")";
  }
  return l;
}

// One order at a time from the check to its sending, whichever of the bridge's processes sends it.
class Lock {
 public:
  explicit Lock(const std::filesystem::path& dir) : fd_(::open((dir / "risk.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600)) {
    if (fd_ >= 0 && ::flock(fd_, LOCK_EX) == 0) return;
    if (fd_ >= 0) ::close(fd_);
    throw std::runtime_error("the risk limits' lock cannot be taken in " + dir.string());
  }
  ~Lock() {
    ::flock(fd_, LOCK_UN);  // a step's process started meanwhile holds the same file: closing alone would leave it locked
    ::close(fd_);
  }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;

 private:
  int fd_;
};

// The account's day turns at 17:00 in New York, after its close and before Sydney opens.
inline std::string dayOf(std::chrono::sys_seconds now) {
  using namespace std::chrono;
  return std::format("{:%F}", floor<days>(locate_zone("America/New_York")->to_local(now) + hours(7)));
}

// What is kept of the account's value (risk-state.json): the day and its start, the last, the highest, and what it
// stopped. Null: the file is there but cannot be read.
inline ojson kept(const std::filesystem::path& dir) {
  if (!std::filesystem::exists(dir / "risk-state.json")) return ojson::object();
  const ojson s = ojson::parse(std::ifstream(dir / "risk-state.json"), nullptr, false);
  return s.is_object() ? s : ojson();
}
// Why no new buys are made now, on the limits and the values read so far ("": they are).
inline std::string closed(const Limits& l, const ojson& s, const std::string& day) {
  const auto pct = [](double x) { return g(std::round(1000 * x) / 10) + "%"; };
  if (!l.wrong.empty()) return l.wrong;
  if (l.stop) return "stopped by hand (\"stop\" in config/risk.json)";
  if (s.is_null()) return "the account's record (risk-state.json) cannot be read: set \"resumed\" in config/risk.json to today to start it again";
  if (l.resumed != str(s, "resumed")) return "";  // counted afresh at the next read
  if (has(s, "halted")) return "the account fell " + pct(l.drawdown) + " under its highest value (" + str(s, "halted") + "): set \"resumed\" in config/risk.json to go on";
  if (isTrue(s, "low")) return "the account is " + pct(l.drawdown) + " or more under its highest value";
  if (str(s, "stopped") == day) return "the account lost " + pct(l.dayLoss) + " since the day's start: none until 17:00 in New York";
  return "";
}
inline std::string closed(const std::filesystem::path& dir) { return closed(limits(dir / "risk.json"), kept(dir), dayOf(clock()())); }

// The account's value read now, kept; why no new buys are made after it. The caller holds the Lock.
inline std::string keep(const std::filesystem::path& dir, const Limits& l, double value) {
  const std::string day = dayOf(clock()());
  ojson s = kept(dir);
  if (s.is_null() && l.resumed != day) return closed(l, s, day);
  if (s.is_null() || str(s, "resumed") != l.resumed) s = {{"resumed", l.resumed}};
  if (str(s, "day") != day) s["day"] = day, s["start"] = has(s, "last") ? num(s, "last") : value;  // from the last value before it
  s["last"] = value;
  s["peak"] = has(s, "peak") ? std::max(num(s, "peak"), value) : value;
  // the stop that lasts takes two reads in a row: one odd value from IBKR stops the buys only while it lasts
  const bool low = value <= num(s, "peak") * (1 - l.drawdown);
  if (low && isTrue(s, "low") && !has(s, "halted")) s["halted"] = day;
  s["low"] = low;
  if (value <= num(s, "start") * (1 - l.dayLoss)) s["stopped"] = day;
  csv::writeAtomic(dir / "risk-state.json", s.dump());
  return closed(l, s, day);
}

// IBKR's account values: the account's value and its currency, and what a currency is worth in it (NaN: not given).
struct Account {
  std::map<std::string, std::string> values;
  double value = NAN;
  std::string currency;
  explicit Account(std::map<std::string, std::string> v) : values(std::move(v)) {
    const std::string key = "NetLiquidation:";
    for (const auto& [k, x] : values)
      if (k.starts_with(key) && k != key + "BASE") currency = k.substr(key.size()), value = parsed(x);
  }
  double rate(const std::string& cur) const {
    if (cur == currency) return 1;
    const auto i = values.find("$LEDGER-ExchangeRate:" + cur);
    return i == values.end() ? NAN : parsed(i->second);
  }
  static double parsed(const std::string& x) {
    char* end = nullptr;
    const double v = std::strtod(x.c_str(), &end);
    return end == x.c_str() || !(v > 0) || !std::isfinite(v) ? NAN : v;
  }
};
// The account's values as the desk's read has them, kept.
inline void note(const std::filesystem::path& dir, const std::map<std::string, std::string>& values) {
  const Account a(values);
  if (std::isnan(a.value)) return;
  const Lock lock(dir);
  keep(dir, limits(dir / "risk.json"), a.value);
  if (ojson s = kept(dir); s.is_object()) {  // what each currency is worth in the account's, for the share books' results
    for (const auto& [k, v] : values)
      if (const std::string key = "$LEDGER-ExchangeRate:"; k.starts_with(key) && k != key + "BASE")
        if (const double r = a.rate(k.substr(key.size())); !std::isnan(r)) s["rates"][k.substr(key.size())] = r;
    s["rates"][a.currency] = 1;
    csv::writeAtomic(dir / "risk-state.json", s.dump());
  }
}

// What `qty` of the share costs in the account's currency, at the limit or the price now (NaN: not known).
inline double cost(Broker& ib, const Account& a, const Share& s, double qty, double limit) {
  double price = limit;
  if (!(price > 0)) {
    const auto quotes = ib.quotes({s});
    for (const char* k : {"ask", "last", "bid", "close"})
      if (!(price > 0) && !quotes.empty() && quotes[0].count(k)) price = quotes[0].at(k);
    if (!(price > 0)) price = ib.referenceClose(s);
  }
  return qty * price * a.rate(s.currency) / (s.currency == "GBP" && s.secType != "CFD" ? 100 : 1);  // London's prices are in pence
}

// What the account holds and waits to buy, in its currency: of the one contract, and of everything together (a CFD at its
// full exposure; NaN: not known).
struct Exposure {
  double one = 0, all = 0;
};
inline Exposure exposure(Broker& ib, const Account& a, const std::vector<Holding>& held, int conId) {
  Exposure e;
  const auto add = [&](int id, double v) { e.all += v, e.one += id == conId ? v : 0; };
  for (const Holding& h : held)
    add(h.share.conId, std::fabs(h.share.secType != "CFD" && h.value != 0 ? h.value : h.qty * h.marketPrice) * a.rate(h.share.currency));
  for (const Ord& w : ib.openOrders())
    if (w.action == "BUY" && !w.dead() && w.status != "Filled" && w.qty > w.filled) add(w.share.conId, cost(ib, a, w.share, w.qty - w.filled, w.limit));
  return e;
}

// Why this buy may not go to IBKR ("": it may).
inline std::string refusedBuy(Broker& ib, const Share& s, const NewOrder& o, const Limits& l, const std::filesystem::path& dir) {
  const auto held = ib.portfolio();
  double own = 0;
  std::string shorts;
  for (const Holding& h : held) {
    if (h.share.conId == s.conId) own += h.qty;
    if (h.qty < 0) shorts += (shorts.empty() ? "" : ", ") + h.share.symbol;
  }
  if (own < 0 && o.qty <= -own) return "";  // a share sold short bought back
  const Account a(ib.accountValues());
  if (std::isnan(a.value)) return "IBKR did not give the account's value: not bought";
  if (const std::string why = keep(dir, l, a.value); !why.empty()) return "no new buys: " + why;
  if (!shorts.empty()) return "no new buys while IBKR lists " + shorts + " as sold short (/flatten buys it back)";
  const Exposure now = exposure(ib, a, held, s.conId);
  const double more = cost(ib, a, s, o.qty, o.limit), one = now.one + more, all = now.all + more;
  if (std::isnan(all)) return "what it costs in " + a.currency + " is not known (no price or no exchange rate from IBKR): not bought";
  const auto over = [&](double x, double most, const std::string& in) {
    return x <= most * a.value * (1 + 1e-9) ? std::string() : std::format("it would put {:.1f}% of the account in {}, over the {}% allowed", 100 * x / a.value, in, g(100 * most));
  };
  const std::string why = over(one, s.secType == "CFD" ? l.perIndex : isFund(s) ? l.perFund : l.perShare, s.symbol);
  return why.empty() ? over(all, l.invested, "all positions together") : why;
}

// Why this sale may not go to IBKR ("": it may): more than is held, less what is being sold at market already, would
// leave the account short.
inline std::string refusedSale(Broker& ib, const Share& s, const NewOrder& o) {
  try {
    double held = heldNow(ib, s.conId);
    for (int k = 0; k < 6 && held + 1e-9 < o.qty; ++k) ib.sleep(0.5), held = heldNow(ib, s.conId);  // a buy that filled just now
    for (const Ord& w : ib.openOrders())
      if (w.share.conId == s.conId && w.action == "SELL" && w.type == "MKT" && !w.dead() && w.status != "Filled") held -= std::max(0.0, w.qty - w.filled);
    return held + 1e-9 >= o.qty ? "" : "a sale of " + g(o.qty) + " " + s.symbol + " with " + g(std::max(0.0, held)) + " held and not being sold already would leave the account short: not sent";
  } catch (const std::exception&) {
    return "";  // IBKR did not answer: a way out is never closed on that
  }
}

// Why the order may not go to IBKR ("": it may). The caller holds the Lock until it is sent.
inline std::string refused(Broker& ib, const Share& s, const NewOrder& o, const std::filesystem::path& dir) {
  const auto accounts = ib.accounts();
  if (accounts.size() != 1) return "the connection trades " + std::to_string(accounts.size()) + " accounts, not one: no order sent";
  if (!accounts[0].starts_with("D")) return "not a paper account: no order sent";  // trading real money is a change of its own
  if (o.parentId != 0) return "";  // the take-profit and stop of a buy that passed
  if (o.action != "BUY") return refusedSale(ib, s, o);
  const Limits l = limits(dir / "risk.json");
  try {
    return refusedBuy(ib, s, o, l, dir);
  } catch (const std::exception& e) {
    return std::string("the account cannot be checked (") + e.what() + "): not bought";
  }
}

}  // namespace bridge::risk
