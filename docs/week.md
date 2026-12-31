# The week's rules

Shares only, in every market; a check every five minutes; held five sessions at most; everything sold at the week's last
close. They are written once, in [Synaptic](https://github.com/svr-net/synaptic) (`week/rules.synaptic`), as functions that
read no file and no clock, so that whatever trades them asks the same functions the replay did. **Nothing trades them now**:
the replay says no.

| File | What it is |
|---|---|
| `week/rules.synaptic` | the choice, a check of a share (wait, buy, hold, sell), the costs, and whether the rule may have money |
| `week/weeks.synaptic` | the stored prices, and the weeks replayed on them |
| `week/replay.synaptic` | the program: each market's result and its verdict |
| `week/check.synaptic` | its checks, on made-up prices |

```
synaptic build week/replay.synaptic -o replay
./replay ../eod ../eod-intraday            # every market, about ten seconds
./replay ../eod ../eod-intraday 2026-07-01 0 US,UK,EU,APAC web/data/week.json   # and the desk page's file (Weekly rules)
```

## The rule replayed

Each week the 20 shares that were the past year's winners (without its last month) and fell the most in the last five
sessions, bought at the check five minutes after the week's first open, sold at the one five minutes before its last close.

## When a rule may have money

A rule that buys lively shares makes money in a rising market whatever it picks. So each trade is set against the shares of
its market that swing as much, over the same week. In each market a rule needs all of:

- two years of weeks or more, in which it beat those shares by more than its costs, at 2 errors or more;
- 20 weeks or more kept aside while it was made, looked at once, with a gain after costs, and over those shares too.

## What it says (30 December 2026)

After costs, a week; kept aside: July to December 2026.

| Market | A round trip | To June 2026 | Its own part | Kept aside | Its own part |
|---|---|---|---|---|---|
| US | 0.12% | +0.51% (t 2.6) | +0.06% (t 0.6) | -0.91% | -0.10% |
| UK | 1.15% | -0.98% | -1.06% | -1.58% | -1.64% |
| Europe | 0.32% | -0.10% | -0.25% | -1.11% | -1.03% |
| Asia-Pacific | 0.33% | +0.02% | -0.17% | -0.46% | -0.39% |

No market passes. The US gain to June was the market's, not the rule's, and it went when the market turned. A stop at 1.5 or
3 usual days' moves does not change the verdict.

Tried before it on the same prices, since 2017, each over shares that swing as much: the day's losers and winners, the
week's and the month's losers, winners on heavy volume, shares near their year's high, quiet and lively shares, gaps, the
overnight against the day's part; and on the 5-minute bars two models of 20 signals learnt walk-forward. Outside the US
none earned its costs. In the US the past year's and half-year's winners did, by about 0.2% a week before and after 2023,
which is what a list of survivors gives them (below); the week's losers on calm volume did until 2022 (0.16%) and hardly
since (0.01%).

## What the numbers leave out

- The share lists hold companies that are still listed. In the US with those that failed (`research/` in svr-net/eod, Kenneth
  French's data library), a year's winners among large shares made about 0.04% a week over their like since 2017, not the 0.36%
  the lists show. So the results above are, if anything, too good.
- 5-minute bars begin in September 2023 (Australia: 2025); the weeks before, and shares without them, go from the first
  open to the last close.
- Spreads are the usual ones measured in December 2026; each currency's own return, without the exchange rate.
- The months kept aside have now been seen. The next rule needs weeks after December 2026, or it is judged on what it was
  made on.
