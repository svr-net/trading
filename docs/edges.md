# What makes money, and what does not

Tested on 30 December 2026 for shares held five sessions at most and sold by the week's end. Each rule was written down
before its result was seen, made on 2017-2021, and given one look at 2022-2026. **Those years are now used: a new rule needs weeks after
December 2026.** 38 rules in all, so a t of 2 means little: with 38 tries, luck alone gives one or two.

"Over like shares" is over the US shares that swing as much, in the same sessions. A round trip in US shares costs about 0.12% (0.17% in the
account test), 0.06 to 0.08% through the two auctions.

## Shares: nothing earns its costs

| Rule | 2017-2021 | 2022-2026 | |
|---|---|---|---|
| bought after strong results, held to the week's end | +0.01 to +0.07% (t under 1) | not looked at | fails |
| bought the day before results, held through them | +0.18% (t 2.5) | not looked at | fails: under the bar of t 3 |
| a hard week's fall (2.5 usual ones, over its industry), **no news** | +0.50% (t 3.0) | +0.18% (t 1.5) | fails after costs |
| the same fall **with** news | +0.06% | +0.10% | fails |
| held at night only, the 20 best by past nights | +0.04% (t 1.7) | -0.01% | fails |
| held at night only, the day's 20 biggest falls | +0.01% (t 1.0) | +0.01% (t 0.7) | fails |
| held in the day only | -0.03% | not looked at | fails |

The no-news rebound is the one to remember. As an average it passed the first years, but a large part of it came in the crash of 2020, when far more
shares had fallen than an account has places. In an account of 20 places it made 0.16% a trade in those years (t 0.4) and nothing beyond the market in
either half.

## The market: paid at night, after a weak day

- US shares made 0.083% on a weekday night and 0.008% in a day in 2017-2021, 0.040% a night since. It is the market's, not some shares'.
- Held every night, the index pays for its costs only: after them +6.8% then -1.2% a year (S&P 500), +9.9% then +1.2% (Nasdaq-100).
- After a **weak day** (under half a usual day's move) it holds in both halves: a night in the Nasdaq-100 made +0.14% then +0.08% after costs.
- On the S&P 500 since 1975, the session after a weak day against the others:

| | After a weak day | After the others |
|---|---|---|
| 1975-1996 | -0.02% | +0.09% |
| 1997-2016 | +0.12% (t 2.8) | -0.01% |
| 2017-2026 | +0.16% (t 2.3) | +0.02% |

So it is real for the last 30 years, small, and was the other way round before. As a rule with its costs it made +0.07% a trade in 1997-2016 (t 1.0), which
is short of the bar set for it.

## The index trade (`include/bridge/dip.hpp`)

It is this effect, and the engine's only trade with evidence behind it: +0.45% a trade after costs, 163 trades since 2019, t 2.7, each year's rule learnt on the
years before. With one CFD (some 42% of the account) that is +3.9% a year, worst fall 7.4%. Buying only when the VIX is high, which
helps the plain S&P rule in both halves (+0.13% and +0.17% a trade against nothing when calm), took this one from +3.9% to +1.3%. It is left as it is.

## The rest of the money

The index trade holds something on about one session in six, so most of the account is cash most of the time. A plain world fund beside it, since 2019
(on London's sessions, in pounds):

| | A year | Worst fall | Return per unit of risk |
|---|---|---|---|
| the index trade alone | +3.8% | -7.4% | 0.93 |
| with a world fund for a quarter of the account | +7.3% | -8.6% | 1.19 |
| with a world fund for half of it | +10.6% | -12.9% | 1.14 |
| the world fund alone, all of it | +13.0% | -25.6% | 0.88 |

With the rule the bridge trades (bought under 20%, sold over 30%, its fees in; `fund/`) the quarter gives the same: +7.3% a year, worst
fall 8.8%.

The two moved together 0.17. These were strong years: the S&P 500 fell 57% in 2007-2009, and a fund for half the account would have taken some 28% with it.

## A neural network

One more try, on the only effect found: a small network in Conforma (`net/net.conforma`: 8 inputs, 12 in the middle, five of them averaged),
taught each year on the years before it, forecast the S&P 500's next session from its closes since 1975. Bought when the forecast was over the costs (0.04%):

| After costs, a session | 1990-2008 | 2009-2026 |
|---|---|---|
| when the network says so | -0.027% (t -1.1) | +0.030% (t 0.9) |
| after a weak day, no network | +0.028% (t 0.6) | +0.057% (t 1.0) |
| after a weak day the network would skip | +0.017% (t 0.4) | +0.065% (t 1.2) |

It can learn (`./net-run check`: a pattern planted in noise is found again), but it finds nothing here that pays: as a filter it would skip most of the weak days, the better ones since 2009. (The plain rule here buys after any fall of a
usual day; the index trade is choosier.) The share model has one too (`neural.hpp`: how wide a share's next days may spread).

## What the numbers leave out

The share lists hold companies still listed, which flatters every share rule. Results dates miss foreign companies and six large banks. The
index trade is bought at the close here; bought at the next open, about half of its gain goes. Data: `research/` in svr-net/eod.
