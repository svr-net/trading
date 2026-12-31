// The world fund's rules, once: the bridge (fund.hpp) and the replay (fund/replay.cpp) ask the same functions, so what was
// tested is what trades. One index fund of the developed world's shares is kept at a quarter of the account's value; it is
// held past Friday, unlike the share books. Nothing here reads a file, a clock or a price of its own.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace bridge::fund {

// Of the account's value: what a purchase or a sale brings it back to; under kLeast it is bought, over kMost sold.
inline constexpr double kPart = 0.25, kLeast = 0.2, kMost = 0.3;
// How far past the quote an order may fill: the quotes are 15 minutes late.
inline constexpr double kPast = 0.005;
// The fund costs over 100 pounds a share: a price under this is not in pence.
inline constexpr double kPence = 2000, kStep = 10;

// The account as IBKR has it now, in pounds. `everything`: all that is held and waiting to be bought, the fund too, an
// index CFD at its full exposure. `ask`, `bid`: the fund's quotes in pence.
struct Seen {
  double worth = 0, everything = 0, fund = 0;
  long long shares = 0;
  double ask = 0, bid = 0;
  bool buying = false, traded = false;
};

// Wait: what IBKR gave decides nothing, so it is asked again soon; Keep: nothing to do today.
struct Move {
  enum What { Wait, Keep, Buy, Sell } what = Wait;
  long long shares = 0;
  std::string why;
};

inline std::string fixed(double x, int places) {
  char b[64];
  std::snprintf(b, sizeof b, "%.*f", places, x);
  return b;
}
inline std::string percent(double x) { return fixed(100 * x, 1) + "%"; }

// The most a purchase pays and the least a sale takes, in pence. In round tens of pence: London refuses a price between its
// steps, and at these prices each of its usual steps (half a penny to ten) goes into ten. From kPence up a round ten always
// lies between the quote and kPast beyond it.
inline double dearest(double ask) { return std::floor(ask * (1 + kPast) / kStep) * kStep; }
inline double cheapest(double bid) { return std::ceil(bid * (1 - kPast) / kStep) * kStep; }

// What cannot be trusted ("": all of it can). Not a number fails every comparison, so each is asked for what it must be.
inline std::string unknown(const Seen& s) {
  if (!(s.worth > 0)) return "the account's value is not known";
  if (!(s.everything >= 0) || !(s.fund >= 0) || s.shares < 0) return "what the account holds is not known";
  if ((s.shares > 0) != (s.fund > 0)) return "the fund's shares and their value do not agree";
  if (!(s.ask > kPence) || !(s.bid > kPence)) return "no price of the fund in pence";
  if (s.bid > s.ask * (1 + kPast)) return "the fund's bid is over its ask";
  return "";
}

// Bought up to its part, as far as the account's own money goes: nothing on margin, and nothing when less than half of
// what is missing fits (a small order costs too much).
inline Move bought(const Seen& s, const std::string& part) {
  const double missing = kPart * s.worth - s.fund, room = s.worth - s.everything;
  if (room < missing / 2) return {Move::Keep, 0, part + " of the account: no room beside the other positions"};
  const auto shares = static_cast<long long>(std::floor(std::min(missing, room) * 100 / dearest(s.ask)));
  if (shares < 1) return {Move::Keep, 0, part + " of the account: a share costs more than is missing"};
  return {Move::Buy, shares, part + " of the account, under " + percent(kLeast)};
}

inline Move sold(const Seen& s, const std::string& part) {
  const double over = s.fund - kPart * s.worth;
  const auto shares = std::min(s.shares, static_cast<long long>(std::floor(over / (s.fund / static_cast<double>(s.shares)))));
  if (shares < 1) return {Move::Keep, 0, part + " of the account: less than a share over"};
  return {Move::Sell, shares, part + " of the account, over " + percent(kMost)};
}

// One look a day, one order a day at most. A sale back to its part does not wait for buying to be on.
inline Move decide(const Seen& s) {
  if (const std::string wrong = unknown(s); !wrong.empty()) return {Move::Wait, 0, wrong};
  const double of = s.fund / s.worth;
  const std::string part = percent(of);
  if (s.traded) return {Move::Keep, 0, part + " of the account: traded today"};
  if (of > kMost) return sold(s, part);
  if (!(of < kLeast)) return {Move::Keep, 0, part + " of the account, as it should be"};
  if (!s.buying) return {Move::Keep, 0, part + " of the account, but buying is off"};
  return bought(s, part);
}

}  // namespace bridge::fund
