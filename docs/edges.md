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

On the contract's own prices (IBKR's 5-minute bars of the Nasdaq-100 CFD, December 2023 to December 2026, nights included, the stop
checked on every bar), the same 36 trades made what they made on the fund's closes, so the backtest's prices can be had:

| Bought | A trade after costs |
|---|---|
| 16:20 New York, as the bridge does | +0.37% (the fund's closes: +0.37%) |
| the same, 0.02% worse each way | +0.33% |
| 18:05 | +0.31% |
| 3:00 the next morning | +0.07% |
| 9:35 the next morning | +0.01% |

It pays for the first night, so an order missed after the close is not worth making good the next day. By year: +6.3% in all in 2024, -3.5% in 2025,
+9.4% in 2026. Too few trades to prove the edge by themselves (t 1.1).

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

## Four more ideas on the index, and two that forecast nothing

Written down first, each with one definition from the paper that named it, on the US market's daily returns since 1926. To pass: better than the
other sessions with t 2 in 1997-2016, and more than its costs in both 1997-2016 and 2017-2026.

| Held only | 1927-1974 | 1975-1996 | 1997-2016 | 2017-2026 | |
|---|---|---|---|---|---|
| over the turn of the month (4 sessions), a trade after costs | +0.56% | +0.51% | +0.20% (t over the others 1.0) | +0.22% (0.4) | fails |
| the session before a holiday | +0.30% | +0.12% | +0.09% (1.2) | +0.11% (1.3) | fails |
| the day the Fed announces | | | +0.29% (3.2) | -0.07% (-0.5) | fails |

- **Only while the market is over its average of 10 month ends:** a worst fall of 45% instead of 84% in 1927-1974 and 26% instead of 55% since 2000, but
  in 1975-1999 the same fall (32%, 33%) for 13.1% a year instead of 17.4%. Fails the bar it was given (no worse in any of the three).
- **A cash fund for the idle money:** not worth it on this account. IBKR already pays interest on the paper account's pounds, at the overnight rate less half
  a per cent over the first 8,000; a fund at the overnight rate would add about 0.15% of the account a year. On a real account under 100,000 dollars IBKR
  pays less, so ask again then.
- **What the share books cost:** their real trades of December 2026 lost over 1% of the account in the month, nearly all in two weeks and most of it in the UK,
  where a round trip cost 0.78% in fees and stamp duty. At that pace they would take all that the rest makes. So they have a loss budget now (docs/ibkr.md, 2e1).

The whole account as it runs, 2019-2026, with IBKR's fees as charged and its interest on the cash, the share books left out:

| | A year | Worst fall |
|---|---|---|
| the fund at a quarter, the index trade as tested | +8.9% | -8.7% |
| the index trade half as good as tested | +7.0% | -10.5% |
| the index trade making nothing | +4.9% | -11.9% |

Strong years for shares, again: with a quarter in the US market and the rest in bills, 2000-2026 gave +3.8% a year with a worst fall of 16%.

## Inside one day, and the index trade in more places

Written down first, as before. The 5-minute bars of 802 US shares, September 2023 to December 2026, in two halves (July 2025 between them). A round trip in shares
0.12%, in the index 0.03%. A trade after costs, by day:

| | First half | Second half | |
|---|---|---|---|
| the opening range of the 20 shares most in play, a stop at 10% of their usual range | -0.28% | -0.29% | fails; +0.00% twice if the bar of the buy never touches the stop |
| the same shares simply bought at 9:35 | -0.05% | -0.13% | fails |
| the day's 20 biggest falls, held over the last half hour | -0.12% | -0.10% | fails: about nothing before costs |
| the index out of its usual range for the time of day, both ways | +0.07% (t 1.2) | +0.03% (t 0.5) | fails |
| the index's last half hour, by its first | -0.03% | -0.03% | fails |

The index of these tests is made of the 60 most traded Nasdaq shares: the store holds no 5-minute bars of an index. **Trading more often within the day makes this
engine lose faster.**

The index trade's own rule, unchanged, where it was not found (2019-2026): 11 US sectors, small and middle companies all together +0.28% a trade after costs
by week, t 4.2; S&P 500 +0.34% (t 2.1), Dow +0.15% (t 1.1). They are the same market in the same weeks, so this is no new proof, but the effect is not the
Nasdaq's alone. Buying the S&P 500 or the Dow on days the Nasdaq gives no buy added 47 trades of +0.14% (t 0.8), -0.07% each since 2023: fails, not built.

**The other markets.** The same rule, unchanged, on every index outside the US in the store, 2019-2026, a trade after costs:

| | IBKR's prices of its Frankfurt fund, or the index's own | |
|---|---|---|
| Germany (DAX) | -0.17% (t -0.8) | the future +0.47%, but +0.04% bought at the next open |
| Euro 50 | -0.20% (t -1.0) | |
| Europe 600 | no rule makes money | |
| UK (the FTSE future) | +0.09% (t 1.3) | -0.02% since 2023 |
| Japan (a fund in Frankfurt) | -0.02% (t -0.3) | |
| Australia | +0.12% (t 1.2) | since 2023 |
| Hong Kong | +0.09% (t 0.5) | since 2023 |
| Taiwan | +0.32% (t 1.7) | since 2023 |

**A trap to remember:** on the store's other price source (`store/series/FRA_*`) Germany, Europe and Japan make +0.3% to +0.4% a trade, t 3 to 4. Its closes are 0.4% to 0.5% under IBKR's on
the days the rule buys: the profit is the difference between the two sources. A European result counts on IBKR's prices only.

**A second look a day at the Nasdaq-100, at Frankfurt's close,** passed its bar: with New York's +5.2% a year against +4.0%, the added trades +0.47% (t 2.4) on IBKR's prices of the Frankfurt fund.
Then it broke: on US 5-minute prices at the minute it could be bought (22 trades since December 2023) it made +0.05% at once and -0.11% after 20 minutes. Not built. Two London funds of US indices, bought at the
next open, made nothing either (+0.04%, -0.06%).

**On the contracts themselves.** IBKR's 5-minute bars of eight index CFDs (December 2023 to December 2026), the signal and the trade both on the contract, the fixed rule (the lowest 10%,
4 daily volatilities, bought and sold 20 minutes after the close): Germany -0.04% a trade, Euro 50 -0.25%, UK -0.00%, Japan -0.04%, Australia -0.16%, Hong Kong +0.45% (t 1.5, nothing since
mid-2025); the six together +0.05% by week (t 0.4). The S&P 500 +0.20%, the Nasdaq-100 +0.23%. That closes the question with prices that could be had: outside the US it earns nothing.

**One more night.** As the index trade earns in its first night, the Nasdaq-100 held for a night after any weak day (under -0.5 usual ones, nothing held, no weekend): +0.09% a night
to November 2023 (166, t 1.2), then -0.10% on the contract (88, t -1.2). Fails; the account does worse with it.

**56 rules tried.** How often the account as it runs would have been up, over every start since 2019, the share books left out:

| After | 1 month | 3 months | 6 months | 12 months |
|---|---|---|---|---|
| the index trade as tested | 72% | 81% | 84% | 95% |
| half as good, and world shares 6 points a year weaker | 66% | 74% | 72% | 84% |
| making nothing, and world shares 6 points weaker | 62% | 67% | 66% | 75% |

The middle month of the second row made +0.6% of the account, and one month in 20 lost 2.8% or more.

## A neural network

(The programs of this section and the next two were in `net/`, and are in the history up to 31 December 2026: nothing used them.)

One more try, on the only effect found: a small network (8 inputs, 12 in the middle, five of them averaged),
taught each year on the years before it, forecast the S&P 500's next session from its closes since 1975. Bought when the forecast was over the costs (0.04%):

| After costs, a session | 1990-2008 | 2009-2026 |
|---|---|---|
| when the network says so | -0.027% (t -1.1) | +0.030% (t 0.9) |
| after a weak day, no network | +0.028% (t 0.6) | +0.057% (t 1.0) |
| after a weak day the network would skip | +0.017% (t 0.4) | +0.065% (t 1.2) |

It can learn (a pattern planted in noise is found again), but it finds nothing here that pays: as a filter it would skip most of the weak days, the better ones since 2009. (The plain rule here buys after any fall of a
usual day; the index trade is choosier.) The share model has one too (`neural.hpp`: how wide a share's next days may spread).

## Days like today

The same question asked of a Synaptic space: every session is a point, placed by the network's 8 inputs, and each
session asks for the 100 most like it among those of earlier years (`nearest`). What followed them is the forecast:

| After costs, a session | 1990-2008 | 2009-2026 |
|---|---|---|
| every session | -0.020% (t -1.2) | +0.006% (t 0.3) |
| when the days nearest say so | -0.010% (t -0.4) | +0.006% (t 0.2) |
| after a weak day they agree with | +0.261% (t 1.8, 60 sessions) | +0.087% (t 0.6, 154) |

It fails: no better than every session. It can find a pattern (one planted in noise). Prices alone have now been asked
in enough ways; the next question needs something new to ask it of, which is what companies and analysts say (IBKR's news, `docs/ibkr.md` 2g).

## Prices read as text

What a language model does with words, done with prices: a session is one of 10 words (how far the share moved, in its own usual moves, and whether much more of it traded than usual), the last
five are a sentence, and the forecast is what followed the same sentence before, the longer sentences leaning on the shorter. Learnt on the sessions before each year only.

| After costs | First half | Second half |
|---|---|---|
| 618 US shares, 1.3 million sentences: the 20 best forecasts a week, over like shares | +0.02% a week (t 0.3), from 2018 | +0.00% (t 0.0), from June 2022 |
| the S&P 500's next session, when the text says to buy | -0.011% (t -0.5), 1990-2008 | -0.020% (t -0.8), 2009-2026 |
| every session, beside it | -0.014% | +0.012% |

It fails. In shares it reads something, about +0.13% a week in both halves, which is what a round trip costs. It can learn (a planted pattern of two words is found, none where none is): turning
the numbers into words adds nothing to them, and throws some away. Words help where something new is said, which is the next section.

## The bars' own grammar

That test was told what a sentence is, and read closes and volumes alone. `bars/grammar.synaptic` reads the whole bar, daily and 5-minute, and finds the phrases itself. A bar's open, high, low, close and volume make one word of 180: a gap
before it, how far it moved, where in its range it closed, a wide range, a heavy volume, all against the 20 like bars before it. Two neighbours that take fewer bits said as one become a new word, again and again, up to 8 bars. The
grammar and what followed each phrase are learnt in the first half of the sessions, and judged in the second. Written down before a result was seen (31 December 2026); to pass: t 2.5 by week after costs, and over 0 in both parts of the second half.

| Feed | words | phrases found (in shuffled bars) | the best forecasts, before costs | after costs | |
|---|---|---|---|---|---|
| daily bars, 618 US shares since 2017: bought at the next open, sold at the week's end | 1.45 million | 1 (0) | +0.012% a trade over like shares (t 0.1) | -0.108% (t -2.4) | fails |
| their 5-minute bars as half hours since August 2023: bought 5 minutes later, sold at the close | 5.18 million | 144 (0) | +0.004% (t 0.3) | no forecast was over the cost of 0.12% | fails |
| 5-minute bars of IBKR's 8 index CFDs as half hours since October 2023, day and night: sold 2 hours later | 0.25 million | 3 (0) | +0.004% (t 1.2) | -0.072%, 27 trades (t -1.4) | fails |

- **Days hold next to no grammar:** one phrase in 727,000 days. Half hours hold some, busy bars that follow busy ones first of all ("falls hard, closing low, wide, heavy", twice running), but it saves 0.6% of the bits, and it speaks of how much prices move more than of where they go: the order of what
  followed the phrases in the first half is not the order in the second (0.10 for days, 0.02 for half hours, 0.24 for the indices, where 1 is the same and 0 none).
- **The program can learn:** a phrase planted in made-up bars is found, and what it pays with it; shuffled bars give none.
- Its first run counted a pair's saving by a formula that was too kind and made 294 phrases of the days (283 when shuffled). Counted exactly, as was written down, it is 1. The result was the same: -0.124% a trade then.

## The news, asked: nothing

`news/` asks what companies and analysts say, in Synaptic from end to end: IBKR's headlines (svr-net/eod `news/US`) are read by
[Synaptic](https://github.com/svr-net/synaptic)'s own reader of English (`std:reading`, svr-net/meaning's until its release 14.0.0); six stems decide (upgraded, downgraded, guidance raised or lowered, guided above or below
consensus; what is denied or only possible counts for nothing); bought 5 or 30 minutes later, sold at the week's last close, against shares that swing as much. All four rules were written down before a price after a headline was looked at:

1. good news bought, as above;
2. a fall of over 2.5 usual weeks with **no** headline and no filing at all, bought back (`news/quiet.synaptic`), at the close it is seen at, 20 a week at most. The same fall without a results filing made +0.18% a trade in 2022-2026, too little for its costs; a real "nobody said anything" may be sharper;
3. a price target raised by 10% or more, bought as in 1. the reader says that an analyst firm spoke, a small rule takes the figures; the old target is the one the headline gives, or the same firm's last on the share. Smaller
   raises and cuts stand beside it: do bigger changes move a share more?
4. a comment on every share, every week (`news/comment.synaptic`): "MU fell hard against shares like it on heavy trading, near its low of the year; nobody said why." The forecast is what followed the same comment
   before. The comments are written by rule, from what was known then: whoever comments on the past by hand knows how it went on.

The sources begin at different times: Briefing.com's analyst lines in January 2025, Dow Jones' wires in July 2026. "Nobody" means less before the wires, so rule 2 is shown before and since them, and the comments
learn from Briefing's headlines alone, with all of them beside it. Settled before a price after any headline was looked at.

To pass: t 3 over like shares in the first half of the headlines' time, and over the costs in the second. A rehearsal on real prices with 20,000 made-up headlines at random times read 13,286 of 13,294
as they were meant (the other eight are repeats left out), and lost what the costs are (-0.11% to -0.24% a trade over like shares), as it should: the test does not flatter.

The comments on behaviour alone, without the news, can be judged already, and fail: 252,571 of them, the 20 best forecasts a week over like shares after costs -0.13% (t -1.3) from 2019 and -0.18% (t -1.5) from 2023.
What followed them is the old reversal, before costs: rose hard -0.19% in the week after (8,926 times), rose -0.11%, fell +0.07%, fell near its low of the year +0.15%. Less than a round trip costs.

A rehearsal of the targets with 24,000 made-up headlines found all 14,292 changes, and lost the costs, like the other.

A headline In Title Case Or CAPITALS looks like names from end to end, so the trade's own words ("upgraded", "guidance", "to") are put in small letters before it is read (`plain` in `news/rules.synaptic`). That was
settled on made-up headlines, before a real one was in. `read show WORDS FILE` tells how any headline is read.

**The answer (31 December 2026).** The whole US list is in: 616 of 618 shares, 194,000 headlines, of which 178,198 are left once the same words on the same day count once. The reader is not what fails: of
Briefing's lines that say so in plain words it read 2,754 of 2,755 upgrades and all 2,388 downgrades right. No rule passes, and none was changed after a headline was seen
("over like shares" is after costs here too):

| rule | first half, over like shares | second half, after costs | second half, over like shares | |
|---|---|---|---|---|
| 1. good news, bought 5 minutes after | -0.09% (t -0.8), 1,366 trades | +0.20% | +0.09% (t 0.6), 1,390 trades | fails |
| 1. the same, 30 minutes after | -0.14% (t -1.4) | +0.16% | +0.04% (t 0.3) | fails |
| 2. hard falls nobody spoke of | +0.11% (t 0.2), 113 trades | -0.37% | -0.08% (t -0.1), 118 trades | 36 and 24 weeks: too few to judge |
| 3. target up 10% or more, 5 minutes after | +0.31% (t 0.8), 816 trades | -0.34% | -0.19% (t -1.1), 917 trades | second half 20 weeks: too few to judge |
| 3. the same, 30 minutes after | +0.20% (t 0.5) | -0.29% | -0.13% (t -0.8) | too few to judge |
| 4. the comments, Briefing's headlines | +0.17% (t 0.4) | -0.25% | -0.12% (t -0.6) | 22 and 23 weeks: too few to judge |
| 4. the comments, every headline | -0.19% (t -0.6) | -0.53% | -0.30% (t -1.1) | 24 and 24 weeks: too few to judge |

- **An upgrade is in the price five minutes later**: 2,600 of them made -0.03% over like shares after costs (t -0.4). Raised guidance made +0.66%, on 156 trades in 27 weeks (t 0.9): that can be luck, and it was not a rule of its own.
- **Bigger changes of a target do not move a share more afterwards**: up 10% or more, up less, down less and down 10% or more all lie within t 1.1 of nothing.
- **Bad news does not pay a seller either**: a buyer lost 0.16% to like shares in what was left of the week (t -1.4), most of it the round trip's cost, which a seller pays as well.
- "Too few to judge" is not "nearly": in none of the three is the second half above its costs.

One slip in the first run: a single Dow Jones line from July 2025 made the script date the wires' beginning a year early. It moved only the two lines that show rule 2 before and since the wires, not a trade of it;
`news/run.sh` now asks for a day with 100 lines (6 July 2026).

The wires reach back six months, and are kept every Saturday since ([ibkr.md](ibkr.md)). With another year of them rules 2, 3 and 4 can be judged as they stand.

The first fetch left a hole, found after these results: NVDA's wires from July to early October 2026. It was filled the same day (2,137 lines) and all four tests run again, unchanged: no verdict changed, no figure above by more than
0.01 points (one more trade in rule 1), so the table stands as first run. The fetch now asks again and keeps no part that would hide a hole.

## The trading grammar, learnt: it reads, it does not pay

The rules above are told what an upgrade is. `news/grammar.synaptic` is told nothing: Synaptic can now find the grammar of lines nobody has described (`std:igl`), the one that says them in the fewest bits. For each source it
learns that from the first half of its weeks alone. The share's own name is marked first, and words that always go together are made one.

What it found (31 December 2026):

| source | headlines | forms | later lines they read |
|---|---|---|---|
| Briefing's analysts | 9,786 | 11 | 100% |
| Briefing's commentary | 1,977 | 8 | 98.3% |
| Dow Jones, three wires | 169,775 | 105, 116, 167 | 96.6% to 97.7% |
| Dow Jones, the fourth | 676 | none: ordinary prose | |

In an analyst's line it found the places by itself: who speaks, what they did, the share, the grade, the target. It tells the same upgrades and downgrades as the hand-written reader in 5,127 of 5,142 lines, and never the opposite.
Many forms of the wires hold little but open places: a long line fits them because it is long, not because it is understood.

**Does it pay?** The test was written down before a price was looked at. A phrase is one or two of the grammar's own words said in one line, by 100 lines or more. Bought 5 minutes later and sold at the week's last close, like
rule 1; what made t 2 over like shares in the first half is bought in the second, all together.

| source | phrases tried | chosen in the first half | second half, over like shares | |
|---|---|---|---|---|
| Briefing's analysts, 103 weeks | 184 | 1: coverage begun with Buy, +0.70% (t 2.1), 326 trades | +0.31% (t 1.1), 327 trades | fails: can be luck |
| Briefing's commentary, 157 weeks | 6 | none | | fails |
| Dow Jones, 26 to 29 weeks | | | | too few weeks to judge |

Luck alone would choose about four of 184. The phrases' order in the first half says nothing of their order in the second (-0.17, where 1 is the same and 0 is none). The same program finds a pattern planted in made-up
headlines and chooses next to nothing from noise. These are the headlines rules 1 and 3 were judged on, so a pass would have earned a trial on paper only.

One thing was changed on the way, also before a price was looked at: whole sentences were to be judged, but they name the firm too, and only two of them were said 100 times. `news/run.sh` learns the grammar anew from all that is
stored, so the wires can be judged once they have 80 weeks. 63 rules tried.

## Paid for carrying a risk: no longer

Not a forecast this time but an insurer's premium: the VIX future is usually dearer than the VIX and slides down to it. The rule is the one a paper published (Simon and Campasano, "The VIX Futures Basis",
2012, on 2006 to 2011), its own numbers and nothing tuned: the nearest future with 10 sessions or more left is sold when it stands over the VIX by more than 0.10 a session, for five
sessions at most, here never over a weekend. On Cboe's settlement prices (`research/vix-futures.csv.gz` in svr-net/eod), after 0.10 points a round trip:

| | Trades | Points a trade | Worst fall, points |
|---|---|---|---|
| 2007-2013, mostly the paper's own years | 142 | +0.37 (t 2.7) | 8 |
| **2014-2026, after it** | 300 | **-0.00 (t -0.0)** | 19 |
| 2014-2019, 2020-2026 | 133, 167 | +0.03, -0.03 | |
| 2014-2026, sold a session later | 264 | -0.01 (t -0.1) | 11 |

It fails, and shows why a published rule is judged on the years after its paper: what everybody can read has been paid away. 62 rules tried.

## How big the index trade may be

No forecast in it: its 163 trades, drawn again in blocks of 10, against the account's own stop of new buys at 8% under its highest value.

| Size, of the account | A year as tested | Worst fall | The stop hit within a year, as tested | with half the edge |
|---|---|---|---|---|
| **one CFD, 42% (as it runs)** | +3.9% | -7.4% | 1% | 2% |
| 63% | +5.8% | -11.0% | 10% | 16% |
| two, 84% | +7.7% | -14.4% | 18% | 29% |
| three, 126% | +11.5% | -21.1% | 51% | 63% |

That 42% it stays, in as many CFDs as the account is worth it (two at GBP 100,000). More would sooner stop the engine than make it rich, and the edge is only half proven: next.

## The index trade before the engine found it

The rule was found on 2017-2026, so those years flatter it. IBKR has the fund's days since March 1999 (`bars` with `symbols`, [ibkr.md](ibkr.md)): 18 years the engine never saw. The test was written down before a price came: over 0 with
t 2 and over 0 in both halves, in the form it runs in and learnt again each year on the years before; one of the two alone, and it is counted at half. After costs of 0.04% and the financing:

| 1999-2016 | Nasdaq-100 | S&P 500 | US smaller companies | US middle-sized | Dow |
|---|---|---|---|---|---|
| **as it runs** (lowest 10%, stop at 4 days' swing) | +0.35% a trade, t 2.3 | +0.31%, t 2.9 | +0.33%, t 2.5 | +0.34%, t 3.2 | +0.19%, t 1.7 |
| learnt again each year | +0.24%, t 1.6 | +0.22%, t 2.3 | +0.35%, t 3.3 | +0.35%, t 3.4 | +0.12%, t 1.3 |

- **Not luck, but smaller than its test.** All ten are over 0. On the Nasdaq, the judge, the form it runs in passes (+0.24% a trade to 2007, +0.49% from 2008) and the learnt one does not. So it is **counted at half**: about +0.23% a trade, some
  2% of the account a year at one CFD, not the +3.9% of 2019-2026.
- **It can lose for years.** One CFD in the crash of 2000-2002: 15.6% down as it runs, 25.1% learnt. That is over the account's own stop of new buys at 8%. As it runs, 3 of the 18 years lost, 2000 the most (-7.8%).
- **The rule is as it was.** Learnt on all 27 years it still buys the lowest 10%, each year since 2013.
- The old files hold misprints (the Dow fund at 100,000 one day) and the small companies' fund its split of 2005 as a fall of half. Mended by one rule for all five, fixed before its result: a day's high or low over 5% beyond its open and
  close, and over 3 times as far as the five funds' median that day, is put back to them. Unmended, the Nasdaq says the same (t 2.4 and 1.7).

## More from the index trade, and two month-end effects

Five rules, each written down before its result (31 December 2026), all in Synaptic: `index/study.synaptic` on IBKR's long histories, `index/months.synaptic` on the S&P 500 and the Treasury's yields since 1975.

- **The S&P 500 when the Nasdaq is silent,** by the same rule: 176 more trades since 1999 made +0.05% each (t 0.3), and -0.42% in 2008-2016. Fails. It adds trades, not profit.
- **A forecast in place of the threshold,** learnt again each January from eight facts of the close on five US funds: over twice the trades at +0.18% each after costs (t 1.8 in 2003-2014, 1.9 in 2015-2026) and a worst fall of 13 to 15%. The rule as it runs
  made +0.50% and +0.46% (t 3.3, 3.1) with 5 to 7% in the same years. Fails. The rule stays.
- **Funds that must rebalance** ([Harvey, Mazzoleni and Melone](https://www.nber.org/papers/w33554)): when shares have outrun bonds in a month, 60/40 funds sell shares in its last days. As they trade it, it made 7.7% a year before costs in their years
  (t 3.1 beyond the market's own). As this account could, in the S&P alone, bought only and flat over weekends, it made 1.1% a year of the account beyond the market to March 2023 (t 2.5, the bar was 3) and nothing since. Fails.
- **Treasuries over a month's last three sessions** ([Hartley and Schwarz](https://rodneywhitecenter.wharton.upenn.edu/wp-content/uploads/2019/12/17-19.Schwarz.pdf)), over the bill:

| | 1990-2018, their years | 2019-2026 | after a London fund's 0.15% |
|---|---|---|---|
| 20 years | +0.33% a month (t 5.4) | +0.17% (t 1.5) | +0.02% |
| 10 years | +0.21% (t 5.0) | +0.18% (t 2.5) | +0.03% |

  The 20-year was the one judged: fails. The 10-year is still there before costs, but a London fund's costs take it.
- **The 10-year by a cheaper way,** a New York fund (IEF, 7 to 10 years) as a CFD, at IBKR's own closes: +0.17% a month before costs in 2019-2026, as the yields say, and +0.12% after them (96 months, t 1.7; the bar was 2). It is fading: +0.20% to 2022,
  +0.04% since. IBKR's prices of it begin in August 2017, so the years before 2019 could not be judged. Fails. Shorter and longer Treasuries beside it (SHY, IEI, TLT) do no better: t -0.4, 1.8 and 0.9.

## The winning trades, looked at backwards

What did the trades that made money look like before they were bought, and do trades that look like them make money again? Asked in Synaptic on 1 January 2027: every past trade lies
in a space at the place its traits give it, and a new one is forecast by what the 50 or 200 past trades nearest to it made, all of them over before its quarter. Each share on each day is a trade (bought at the next open, sold at the week's last
close), with 15 traits: its moves over a day to a year, its gap, its volume, its swing, the market's own moves.

| The five best forecasts a day (200 nearest), a trade after costs | First half | Second half, from 2022 (APAC) or 2023 |
|---|---|---|
| US, 1,236,656 trades, 0.12% a round trip | -0.05% (t -0.3) | +0.03% (t 0.2) |
| UK, 216,390, 1.15% | -1.31% (t -12.3) | -1.03% (t -14.0) |
| EU, 122,319, 0.32% | -0.47% (t -5.3) | -0.17% (t -2.2) |
| APAC, 425,610, 0.33% | -0.32% (t -3.8) | -0.38% (t -4.4) |

- **The winners looked like the losers.** Each day's best tenth against its worst tenth, before they were bought, in a trait's usual spread over the rest, first half then second:

  | | US best / worst | UK | EU | APAC |
  |---|---|---|---|---|
  | how much it swings | +0.43 / +0.45, +0.53 / +0.54 | +0.31 / +0.37, +0.37 / +0.35 | +0.26 / +0.29, +0.45 / +0.41 | +0.48 / +0.56, +0.64 / +0.67 |
  | its volume against usual | +0.10 / +0.11, +0.10 / +0.12 | +0.06 / +0.08, +0.05 / +0.10 | +0.08 / +0.12, +0.07 / +0.08 | +0.05 / +0.09, +0.06 / +0.07 |

  No other trait was over 0.15 in either. A share that swings more wins more and loses more.
- **It can find a pattern:** one planted in made-up trades was found and made +1.58% a trade; with none planted it lost its costs.
- **Measured against the day's other shares,** in each share's own swings, it does no better: the US made +0.22% (t 1.5) in the second half but +0.03% in the first, and the other way round with 50 nearest. APAC's forecasts agreed with what followed up to 2022
  (t 5.7) and not since (t -0.3).
- **The engine's own 55,061 candidates** (`behaviour.bin`): asked of every market's trades, those it would keep lost after their costs in all five markets; asked of a market's own, it kept none that gained.

Fails for shares. On the **index trade** it does see something. Of the closes in the lowest 10% on the five US funds, those like past ones that paid made +0.47% a trade (2003-2014) and +0.37% (2015-2026), the others +0.03% and 0.00% (100 nearest; a day's
five funds move together, so the t of each half is nearer 2 than 3). But it adds no profit to the trade as it runs:

| The Nasdaq's trade, a year of the account after costs | 2003-2014 | 2015-2026 |
|---|---|---|
| as it runs (lowest 10%) | +3.8%, worst fall 5% | +3.4%, worst fall 7% |
| any close in the day's lower half that the past speaks for (a forecast over 0, the best of the first half) | +4.1%, 7% | +2.2%, 7% |
| the best forecast of the weak ones among Nasdaq, S&P 500, Dow and small companies | +5.0%, 8% | +3.3%, 5% |

The bar was more a year in both halves and a worst fall at most a quarter deeper. Fails, the last one narrowly. The rule stays.

## The UK's weeks as a trade grammar: it recognises, it does not pay

Asked on 1 January 2027 of every pair of weeks since 2016 (475 shares): how did the next week's winners behave the week before, and do those who behave like that win again? A share's week is a sentence of 13 words
(its quarter, month and week, its group, where it closed, its nights, its volume, its last day, its swing, the market), each the third of that week's shares it falls in. A template is up to three words with one of
three ways to buy and four to sell, all sold by Friday: 101,556 of them were met 100 times or more. They are learnt from the quarters before, each believed as far as its own evidence goes, and traded in the next, five shares a week, a share
counting for every template near it. In Synaptic; nothing trades on it.

| After the costs of a CFD (a share also pays 0.5% of stamp duty) | a trade | the same with the weeks' results shuffled |
|---|---|---|
| filled where the day's low or high got there | +0.43% (t 2.5), 1,538 trades; exact matches only: +0.37% | +0.03% (t 0.1) |
| filled only when the price went a whole spread further | +0.24% (t 1.6) | |
| the same picks on 5-minute prices since October 2023, filled where £5,000 traded | -0.38% to -0.57%; random shares -0.82% to -0.85% | |
| taught on those 5-minute results themselves, judged since October 2024 | -0.27% (t -1.3) | -0.28% (t -0.9) |
| US, EU, APAC, daily prices, a whole spread further | +0.17% (t 0.8), +0.14% (0.7), -0.06% (-0.4) | US +0.16% (t 0.9) |

- **The daily test's gain was fills nobody would have got.** A day's low or high can be one small trade; a waiting buy in a little-traded share counted on it. The best of twelve distinct templates that gained on daily prices: "it closed the week low, it
  swings as most do, it is much traded; bought once it is half a swing over, sold on Friday", +0.11% on 5-minute prices (1,221 trades, t 0.6); ten of the twelve lost.
- **The week before says which shares will move, not which way.** Jumpy, cheap to trade, rising volume: 77% and 86% of 30 picks a week offered a trade of over 2% after costs in hindsight, against 47% and 55% of all shares. Held from
  the first morning to Friday they made what the others made.
- Judge a waiting order on 5-minute prices, never on a day's low.

## The nights as a trade grammar: in Australia it pays

Asked on 1 January 2027, after the weeks above: which behaviour repeats, and can be traded without a lucky fill? The same grammar, read every evening instead of once a week, with words for the nights and the days apart: 20 words a share (the
nights' and the days' moves over a month and a quarter, how often it is up at night, and the weekly words), templates of up to three, learnt from the quarters before and traded in the next. Five ways that need no waiting order were
taught side by side (open to close, one to three sessions, the night). One stood out in every market: **a share whose nights rose for a quarter while its days fell goes on doing so.** The trade: read on one evening, bought 10 minutes before the
next session's end, sold in the opening auction of the morning after; never over a weekend. IBKR's daily close is the last trade before the closing auction, so the buy pays half the spread; the opening auction has none.

| After commission and half the spread, a trade | 2019-2026, daily prices | on 5-minute prices, orders that fit |
|---|---|---|
| Australia, promised at least 0.1%, shares trading A$300,000 a day | **+0.39%, 3,824 trades (t 6.8), every year up** | **+0.52%, 346 since May 2025 (t 2.8); 2026 alone +0.19% (t 1.0)** |
| Australia, all it picked (five a night), shares trading A$1m | +0.14%, 5,729 (t 3.0), seven of eight years up | +0.24%, 823 (t 2.0) |
| UK, the same | +0.01%, 3,458 (t 0.3) | -0.02%, 658 since October 2023 |
| EU, the same | +0.12%, 1,794 (t 2.4) | +0.03%, 503 since September 2023 |
| Australia with each evening's results shuffled | it buys nothing | |

- **What it promises is what it makes** (Australia, A$1m a day): under 0.1% made +0.02%, 0.1-0.2% made +0.17%, 0.2-0.4% made +0.25%, over 0.4% made +0.97%.
- **The opening auction is the trade.** Sold at the bid 5 to 10 minutes after the open, the same nights lose 0.17% in Australia and 0.19% in the UK. An order fits when the share's usual first 5 minutes trade five times as much (A$10,000 here,
  0.16% of commission both ways).
- Without auctions' sizes and spreads every market looks far better (+0.22% to +0.83% a trade): most of that is small shares whose auctions trade next to nothing.
- The day side (sold at the open, bought back before the end) pays its costs nowhere, and teaching all markets together does not help.
- Not known yet: whether IBKR takes opening-auction orders for these shares (its [limits of a paper account](https://www.interactivebrokers.com/support/faq/content/limitations-paper-trading-account-35807733) name auction orders). The list holds only shares still listed, the 0.1% was chosen after seeing the results, and 2026 was weaker.

### Share by share

Asked next: does each share have a behaviour of its own? What a night makes was learnt twice, of all the market's shares and of each share's own departure from them, and the two weighed as each has earned so far; templates of one and two words, and the
same five ways. Only the nights repeat, in every market. Each market at its own costs for an order the account can place:

| Nights, a trade after costs | on daily prices | on 5-minute prices, orders that fit | sold 5 to 10 minutes after the open |
|---|---|---|---|
| **Australia** | **+0.21%, 7,154 (t 5.9)** | **+0.68%, 248 promised 0.1% or more (t 3.0)** | |
| EU, as CFDs (0.11% a round trip) | +0.20%, 2,475 (t 4.1) | +0.11%, 621, all Amsterdam's (t 1.6); each year since 2024 up | -0.04% |
| US (0.06%) | +0.12%, 7,493 (t 3.0) | +0.04%, 2,489 (t 0.5); 2026 -0.12% | -0.06% |
| UK, as CFDs (0.115%) | +0.08%, 6,644 (t 2.5) | -0.07%, 1,238 (t -1.2) | -0.23% |
| INDEX, 25 funds (0.28%) | none: the best nights after a fall make 0.1 to 0.16% before costs since 2022 | | |

- **Shares whose own nights repeat** (promised 0.1% or more, 20 nights or more): Australia 21 shares, 19 made money, 15 in both halves of their history (SRL, EOS, PNR, HLO, GL1); EU 19, 14 and 8 (THEON, ENR, NXFIL, CMBT, FER); UK 30, 22 and 12
  (YCA, JDW, FRES, BPT); US 30, 19 and 8 (MRVL, MDB, HIMS).
- In Australia each share's own voice adds to the market's (+0.20% without it) and is worth little alone (+0.04%).
- **The EU is the nearest to paying, not there.** As shares, at the 0.1% and EUR 4 a side IBKR really charges, the same nights lose 0.06%; as CFDs they pay, by too little to be sure of.
- With each share's nights shuffled Australia makes nothing, the US and the EU still half of theirs: there it is a few shares that rose by night all along, not a behaviour that says when.
- Buying the day, two or three sessions or the week, and selling any of them short, pays in no market (every t under 1.5 after costs).

Built from it: Australia's nights (`include/scan/night.hpp`, `include/bridge/night.hpp`), on both voices. Its own test at the account's order size: 784 nights, 51% won, +0.38% each, seven of eight years up (2021 -0.09%); 3,240 and +0.32% with five orders a night.

**Every market's, built on 1 January 2027.** The same learner and the same trade, at the account's order size in each market (one a night), the buy at the price ten minutes before the close wherever the 5-minute bars have it, and CFDs at 0.05% a side, EUR or GBP 3 at least, and a night's financing. Judged by both columns:

| A trade after costs | the whole test | on 5-minute prices, orders that fit | |
|---|---|---|---|
| **Australia** | +0.41%, 784, 50% won | +0.71%, 171 | pays |
| EU, as CFDs | +0.20%, 343, 53% won | +0.08%, 91 | pays; too few to be sure of |
| UK, as CFDs | +0.24%, 452, 48% won | -0.40%, 62 | loses |
| US | +0.05%, 961, 52% won | -0.38%, 217 | loses |

The paper account buys them in all four markets since 2 January 2027, as its owner asked: every share that should gain after its costs, these and the templates' below, the best five a market. Its own fills then say which promises hold, the small ones too.

### The winning behaviour, drawn as templates

`bars/templates.synaptic` (1 January 2027), after Jiang, Kelly and Xiu, [(Re-)Imag(in)ing Price Trends](https://economics.yale.edu/sites/default/files/2023-11/The%20Journal%20of%20Finance%20-%202023%20-%20JIANG%20-%20Re%25E2%2580%2590%20Imag%20in%20ing%20Price%20Trends_0.pdf): a chart stretched between its own
low and high says more than its prices do. 64 templates are the 20-session charts that come back, 24 the ways a share's own nights went over a week to a year. What the night after each made is learnt again every year on the years before, and a share is a
candidate while its templates promise more than its costs, by the least that the years before say surely pays (their average trade less two errors, 0.05% or more). Five a night at most; "by luck": every share given another's nights.

| A trade after costs | the templates | by luck | under the night book's own rules | on 5-minute prices |
|---|---|---|---|---|
| **Australia** | **+0.53%, 1,457 (t 6.7)** | -0.57%, 80 | +0.33%, 1,399 | +0.81%, 152 |
| EU, as CFDs | +0.13%, 420 (t 1.4) | +0.71%, 37 | +0.03%, 386 | -0.03%, 72 |
| UK, as CFDs | -0.17%, 105 (t -0.7) | -2.24%, 4 | +0.19%, 385 | -0.30%, 34 |
| US | +0.09%, 2,048 (t 1.4) | +0.07%, 488 | | |

- **What wins is the same in every market**: nights that rose over every span from a week to a year, and a chart that fell from its top to its bottom in 20 sessions. What loses: nights that fell, and the steady riser at its high.
- **It finds what the night book had already found.** With both voices heard, the charts' counts for nothing in Australia by 2026 and for 0.16 of 1 in the EU (0.43 in the UK, whose nights still lose on 5-minute prices); the book's own trades did as well where the charts disagreed (+0.46% against +0.27% in
  Australia). So the book stays as it is. Where both promise more than the costs Australia's nights made +0.55% (471, t 3.9), on 5-minute prices +1.01% (91); it buys those already.
- **Only the most promising.** Every share that promised more than its costs bought, Australia made +0.31% on 3,929 (t 7.4), the EU +0.15% on 723, the UK +0.04% on 234, the US +0.07% on 6,783. In Australia the promise tells: over 0.2% the nights made +0.79% on 839, and money in 9 of 10 years. The US
  nights that promised as much made +2.8% on 72, all but 3 of them in 2020: no rule. The night book learns its own least promise already, by the surest record; by the average trade less two errors Australia's made more each (+0.89% on 5-minute prices for +0.52%) and less in all (+80% of its money for +135%), and lost in 2026:
  it stays.
- **More shares do not help.** Taught by every listed share, 1,224 in Australia and Singapore for 519, the book makes +0.24% a trade for +0.30%; the EU +0.20% for +0.24%; the UK +0.25% for +0.19%, on too few 5-minute prices to tell.
- **A week is too short for the charts to pay.** Over 11,000 shares, bought on Monday and sold on Friday, the favourite tenth beats the average share by 0.2% to 0.25% a week, and only among shares that trade under 1 million a day, which cost 0.5% to 1.6%.

### At GBP 100,000, and chosen on the day

The fees have a least amount, so a larger account pays less of them. The same test with twice the account (5% of it an order, one a night):

| A trade after costs | the whole test | on 5-minute prices |
|---|---|---|
| **Australia** | +0.35%, 1,238 (t 5.0) | +0.44%, 240 |
| EU, as CFDs | +0.20%, 575 (t 2.6) | +0.20%, 186 |
| UK, as CFDs | +0.34%, 724 (t 3.5) | +0.81%, 19: too few |
| US | +0.10%, 1,251 (t 1.2) | -0.09%, 405 |

Tried for the UK and the US, which lose at today's size: the share chosen on the day it is bought, from what its 5-minute bars showed half an hour before the close, not the evening before.

- **US: no.** It looked like a cure (three a night +0.14% on 5-minute prices, 1,410, t 1.9), but with each day's words dealt to other shares it makes +0.12% (1,367, t 2.0): nights that rose for every share, not a choice. At USD 2,900 an order it loses 0.05%, and 2026 made nothing at any size.
- **UK: not shown.** +0.10% to +0.50% by order size on 61 to 120 trades (t 1.5 at most), and at GBP 4,600 an order 2026 lost.
- **Australia: a little better.** +0.46% (1,451, t 6.7), on 5-minute prices +0.53% (294).

## What the numbers leave out

The share lists hold companies still listed, which flatters every share rule. Results dates miss foreign companies and six large banks. The
index trade is bought at the close here; bought at the next open, about half of its gain goes. Data: `research/` in svr-net/eod.
