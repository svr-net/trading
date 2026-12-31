// What the share books may lose, once (books.hpp asks it): a market's shares are bought until what it sold in the last kDays
// days lost too much of the account after fees; then that market alone pauses, and buys again when the loss is that old. All
// the share books together have a limit of their own. What is held is sold as planned, and the index trade and the world fund
// go on.
#pragma once

#include <cmath>
#include <string>

#include "bridge/fund_rules.hpp"

namespace bridge::books {

inline constexpr int kDays = 90;
// Of the account's value, after every fee: one market's shares, and all the markets' together.
inline constexpr double kOne = 0.005, kAll = 0.01;

inline std::string lost(double made, double worth, double most) {
  return "lost " + fund::fixed(-100 * made / worth, 1) + "% of the account in " + std::to_string(kDays) + " days (" + fund::fixed(100 * most, 1) + "% at most)";
}

// Why a market buys no new shares now ("": it buys). `market`, `together`: made (a loss under 0) by the shares it and every
// market sold in the last kDays days, in the account's currency. Not a number fails every comparison, so each is asked for
// what it must be: what is not known buys nothing.
inline std::string whyPaused(double market, double together, double worth) {
  if (!(worth > 0)) return "the account's value is not known";
  if (!(std::abs(market) >= 0) || !(std::abs(together) >= 0)) return "what its shares made is not known";
  if (market <= -kOne * worth) return "its shares " + lost(market, worth, kOne);
  if (together <= -kAll * worth) return "the markets' shares together " + lost(together, worth, kAll);
  return "";
}

}  // namespace bridge::books
