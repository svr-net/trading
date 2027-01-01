# Daily Trades

One model, no strategy, for the UK, Europe, the US, Asia-Pacific and Xetra index ETFs (INDEX, which trades the Nasdaq-100 instead: below),
run every evening by a C++ engine. A page shows the next session's orders and the model's
backtest, and a bridge beside IB Gateway on GitHub Actions places the orders at Interactive Brokers.

## The engine (`apps/ofm_strategy`)

- **Candidates:** at every close, every share with a year of IBKR daily bars that trades at least 100,000 a day
  (`minvalue`: an order has to be able to fill).
- **The funnel:** every close scans the whole market in three steps, cheapest first. A share whose round trip costs more
  than it usually moves over the days a trade may be held drops out: no trade in it can pay. The behaviour (below) then
  forecasts the most any trade in each share left could make after its costs, from the share's traits and its round trip
  alone, and those it cannot see paying drop out. Only the candidates left, the most promising first, have their trades
  learnt and simulated; they are also the first the 5-minute checks search. No step has a setting of its own.
- **The book:** each candidate's own trade is learnt first (below); the nested Monte Carlo (`include/strategy/montecarlo.hpp`)
  then simulates those trades, for the candidates whose trade pays after its costs, over the next `hold` sessions from
  every run of real days in the last 750, each once: nothing is drawn at random (the ECGA conditional variance encoder, `ecga.hpp`, shapes their drift and spread): each bought
  at its limit, sold at its take-profit, its stop or the last close, after its round trip. The book is the 5 with the
  most expected log growth together, less 0.1 times their expected shortfall (`mcesl`).
- **A lead market (`lead` in `config/markets.json`):** Asia-Pacific opens after the US session that followed its own
  close, and its open moves with it (the ASX's open about 0.48 times the US shares' mean move). APAC's orders are set
  from the open that move implies: each trade's limit and bracket learnt from the close times exp(β × the move), β the
  open's gap on the move over the 250 sessions before (walk-forward, `strat::leadRefs`); the bridge sets the book the
  same way at its placing, from the US session's daily bars (`include/scan/lead.hpp`, the scan's and the bridge's
  move alike). On the last year it cut APAC's backtest loss from −7.9% to −0.3% a year at 2,048 a trade.
- **The price a buy is learnt at:** the one 5 minutes after its opening auction (`Data::Entry`, `opening::entryMinute`:
  London 08:05, New York 09:35, Paris and Amsterdam 09:05, Sydney 10:15), from the 5-minute store, never the opening
  print: too little trades at it to fill an order, and most of the UK's gain was in it (+2.47% a buy at the print,
  +0.77% 5 minutes later). A session without 5-minute bars is neither bought nor learnt from, so the learning starts
  where a market's bars do. A market with none (INDEX: IBKR gives no 5-minute bars of Xetra's funds) is still on the
  day's open.
- **Each trade's buy and bracket:** its buy limit (as it goes in 5 minutes after the open, or all day), take-profit and stop are learnt
  on its own share's last 250 sessions, replayed after the trade's round-trip costs; the all-day order is the engine's
  choice per share where its own history pays.
- **Each order's expected return:** what the behaviour (`neural.hpp`) forecasts its trade makes after its costs,
  calibrated on the behaviour's own record: every candidate's trade forecast before its outcome against what it made
  (`ca + cb` × the forecast, `cb` 0 to 1). An order is placed only when that pays, and the list is ranked by it. A
  share's own replayed days forecast alone ran the wrong way: in APAC's 14 years their best fifth of orders made
  −0.11% each after costs, the worst +0.02%, the best of a share's days being the most volatile shares' luck. Every
  run reports its orders' forecasts against what they made (`its forecasts:`).
- **Each market learns its own settings:** `live.params` in `config/markets.json` is where a market started and `live.learn`
  each setting's range: the longest a trade may be held (at most the 5 sessions allowed), the order size its trades are learnt
  at, the share of a round trip the simulation charges, the loss it may risk, the groups its shares are sorted into, and how
  far back it learns. Every scan runs the settings in use and, for three of them in turn, a step either way (half and double),
  chooses walk-forward, each day the one whose year before was best, and starts the next night from the choice (`settings` in
  the published book). Only the chosen one is replayed through its 5-minute checks. The record starts at its first choice (60
  days in); it leans to the good side, as the settings in use were themselves chosen on much of the same year. What a fill
  costs and how much of one is had (`stopslip`, `entrypart`, `minvalue`) are never learnt: the backtest would only flatter
  itself with them.
- **Held at most `hold` sessions and never past the week's last close, each trade its own period:** learnt with its buy and bracket (from 1 session,
  scored per session held); the bracket is fixed at the buy and, held overnight, always has a stop; it works at IBKR from the
  fill (good till cancelled, kept working by the bridge's checks); the trade sells at the take-profit, the stop, or the
  close of its last session.
- **The 5-minute rescan:** every 5 minutes through the session the bridge runs the same engine again
  (`ofm_strategy --rescan`, `include/bridge/rescan.hpp`) on the evening's data and network, its last day the session so
  far (each candidate's 5-minute bars made one daily bar), its candidates the book's shares (its positions, today's
  orders not bought and its watchlist) and about 40 more of the market's shares in turn (the evening's candidates
  first, then the rest: the US's 618 every hour or so), their bars asked side by side. Each trade is learnt from the
  check's time of day: every candidate's past sessions split after as many 5-minute bars as today has (the price then,
  the rest of the session its first held one; `--split`, from the 5-minute store), so a buy is learnt as bought now
  and works during the session (fills as IBKR and the replay give them: whole when the next bar opens at or under
  its limit). Every market's checks look for new buys. Its answer is the book now: a position it keeps gets its newly learnt
  bracket (its take-profit never under the price paid and its costs), one it drops is sold, a share it holds that
  is not bought yet is bought at its new limit with its bracket while a slot is free. The evening scan leaves everything
  it needs in the store (`learn-cache/<MARKET>/rescan`).
- **The near-close buy (`include/scan/near.hpp`; the markets with `"near"` in `config/markets.json`):** 8 boosted-tree
  models, taught on every market's daily bars since 2018 (each share-day bought at its close and sold at the week's last),
  rank the market's shares on their prices about 20 minutes before; the bridge (`Holds::nearClose`) buys the best one
  about 10 minutes before the close with a quarter, a half or all of the market's money (as its test paid the surest), less in a share wilder than 4% a
  session so that each risks about as much, under a learnt stop, and sells it at the week's last close at the latest. Each evening tests it again on the
  5-minute bars (`near-close:` in the scan), every day judged by models taught on the weeks before; it buys only while
  that test makes money after costs, those IBKR charged the market's last order (`lastCharge`) included.
  A market with `"near": {"under": FUND}` buys only while that index fund ended the session before under its average of
  the last 200 (`underAverage`): on daily bars from 2020 the US buys made 0.5 to 0.9% each then and nothing on the other
  days (29 December 2026). `config/buys.json` set to `"near"` keeps a market's other buys off.
- **The account's risk limits (`config/risk.json`, `include/bridge/risk.hpp`):** one check before any order leaves for IBKR:
  a kill switch, the day's loss, the fall from the highest value, the most in one share, no margin, never sold short, a
  paper account only ([docs/ibkr.md](docs/ibkr.md), 2e1).
- **The share books' loss budget (`fund/books.synaptic`, `include/bridge/books.hpp`):** a market whose shares lost 0.5% of the
  account after fees in 90 days buys no new ones until the loss is that old; all of them together pause at 1%.
- **The index trade (`include/bridge/dip.hpp`, INDEX's):** IBKR gives this account no 5-minute prices of Xetra's funds, so
  INDEX trades the Nasdaq-100 through an index CFD (IBUST100), some 42% of the account: bought just after New York's close when QQQ ended the day
  in the lowest part of its range, sold after its first close over the last session's high or by the week's last close,
  with a stop at IBKR that rises with the price at every 5-minute check. How weak a close and how far the stop are learnt
  each day on IBKR's 10 years of QQQ's daily bars; its test (on the page) gives each year the settings learnt on the
  years before. Its state is `dip.json` beside the history. The evidence for it, and the 37 other rules tried beside it:
  [docs/edges.md](docs/edges.md).
- **The night trades (`include/scan/night.hpp`, `include/bridge/night.hpp`; the markets with `"night"` in `config/markets.json`: its
  `exchanges`, all without, and `cfd` where IBKR's CFDs on the shares cost less than the shares):** each evening every share is read as 20 words (its nights' and days' moves, how often it is up at
  night, its place among the others), and what the next night makes is learnt for the market and for each share itself,
  both weighed as they have earned. Every share that should gain after its costs, and the behaviour templates' that should
  (`bars/templates.synaptic`), is bought on the paper account, the best five a market at most and an order each, 10 minutes
  before the next session's close and sold in the opening auction after it, never over a weekend. An order is at most a
  fifth of what the share's auctions trade. The test buys by the least promise learnt on the trades before; `pays` says
  whether all of it and its trades on real 5-minute prices make money, and only then does it count for the market's share of
  the account's money. Nothing is bought while IBKR does not take opening-auction
  orders or would charge more than the test counts, or after the auction missed two in a row. The evidence: [docs/edges.md](docs/edges.md).
- **The world fund (`fund/`, `include/bridge/fund.hpp`):** a quarter of the account in one fund of the developed world's
  shares, held past Friday: the market's return beside the index trade. Its rules are in Synaptic, asked by the bridge and
  by their replay alike ([docs/ibkr.md](docs/ibkr.md), 2e3). Switched off since 30 December 2026.
- **Backtest:** walk-forward, after IBKR's costs (the commission plan the account's fills show, stamp duty on non-AIM UK shares, taxes, fees).
- **Actors and kernels:** each share's learner is an actor of its own (its scratch, its days, read only): every
  share learns its trades on every day it is tradable at once, before the day loop, through the back end; the
  learner's grid sums are one fused, branch-free sweep. In the replay's 5-minute checks the learners are virtual
  actors: a share at a minute of the day keeps its window's sums in a file, and the next session's check at that minute
  adds only the sessions since, with the same numbers (`OFM_ACTORS`; the window starts with its calendar quarter). A
  check reads each share's last 1000 sessions: the Monte Carlo's futures are the last 750 sessions' own.
  The scan replays the split's year (each setting's last 250 sessions; on 10 years every session with 5-minute bars
  was 790 in the UK, past the scan's 300 minutes) and keeps its checks' learning a session a file
  (`OFM_CHECKS_CACHE`, in GitHub's Actions cache from night to night: derived, the US's about 90 MB a setting).
  The scan runs its engines (one per book size, then the final sizes) as actors of their own, at once as the memory
  allows, the CPU's threads shared out among them (`OFM_THREADS`).
- **Back ends (`backends/*.cpp`):** `serial` (one thread) and `threads` (the default) give identical results.
- **No look-ahead by construction:** the model sees the market through a `View` that ends at the close it decides on.

The engine's command:

```
ofm_strategy --csv stocks.csv --costs UK [--param name=value] [--backend threads]
             [--capital 5000] [--slots 5] [--stamp-free aim.txt] [--venues tools/venues.txt]
             [--json page.json] [--orders orders.json] [--trace orders.trace]
ofm_strategy --list
```

Checks (CI, and the tools image before every scan): `tools/check/strategy_check.sh` runs the live model on a generated
market: a run without the last 120 days makes the same orders on every day both have; every back end gives the same
results; the final orders are sorted by expected return, with their costs, each with a stop.

## Data

Everything is stored and cached in the private repository `svr-net/eod` (`EOD_TOKEN`), but the replays' check learning
(above): IBKR's daily bars (each share's whole history at IBKR, 10 years at most, fetched once by the bridge,
its first day kept in `ibkr/<MARKET>/first.csv`, then a month back a day; a share whose month back disagrees with the
kept days, a split, fetched whole again) and 5-minute bars, the series, the orders, the bridge's state and the scans'
learn cache (each trade's learnt buy and bracket, a learnt setting a folder and a month a file, `tradelv-*/yyyy-mm.bin`,
so a night rewrites only its own month's; each market's trades, `behaviour.bin`, which every market's behaviour learns
from too; the checks' inputs, their daily bars a month a file).
Each run brings its clone up to date and pushes what it added through libgit2 (`apps/ofm_eod`: `sync`, `series`, `aim`,
`push`).
Prices are never published, only results.

## Schedule

`.github/workflows/uk-portfolio.yml` runs on weekday evenings. It updates the data, runs each market's model
(`apps/ofm_scan run`, which also sizes the book and splits the account's money over the markets by each one's own daily
results, its near-close and night tests' among them: at least `account.paper_floor` each, more only on an edge still gaining, at most `account.market_cap`),
publishes the results to the page (`ofm_scan track`, `index`), writes the orders to the private store for the
bridge and emails the report (`ofm_scan mail`).

## Native tools (Docker, Alpine)

The engine, the loaders and the scan are C++ only. `docker/native/Dockerfile` builds them on Alpine in cached
layers (the toolchain once; a code change rebuilds only the sources' layer) and makes the runtime image
`ofm-tools` only when the model's checks and the scan's (`ofm_scan test`) pass. The workflows build it with
GitHub's layer cache (`.github/actions/ofm-tools`) and run each tool in it with `tools/ofm.sh`.

Locally: `docker buildx build -f docker/native/Dockerfile --target tools -t ofm-tools --load .`, then
`sh tools/ofm.sh ofm_scan test`.

## The bridge (`apps/ofm_bridge`)

The bridge (C++, on IBKR's C++ client) runs with IB Gateway in one container on GitHub Actions (`.github/workflows/bridge-gateway.yml`, the image
from `bridge-image.yml`). It places each market's book at IBKR: buys 5 minutes after the open, and each
morning sells at the open what the strategy dropped (the orders file's `updates`). A position with no exit
level (`exitAbove: null`) is held until the strategy drops it. See [docs/ibkr.md](docs/ibkr.md).

Its parts run apart, so a change or a failure in one leaves the others working:
- **Two bridges in the container:** the trading bridge (the steps, the 5-minute checks, the desk; `bridge.sock`) and the
  data bridge (daily and 5-minute bars, spreads, backfills, news; `data.sock`), each with its own IBKR connections and restart
  loop; a step's hold on IBKR passes between them through a shared folder.
- **Updates without a new login:** each round the gateway run swaps a newer bridge image into the running container
  once no step is running; only the bridges restart (seconds), IB Gateway stays logged in.
- **The live check:** every hour of the trading week `.github/workflows/live.yml` reads the desk's files (`ofm_scan live`,
  `include/scan/live.hpp`) and fails when an open market's 5-minute checks stop or search no new share and, once a day,
  when a market's real trades of the last 14 days (5 or more) lost money after their commissions; a trade the paper
  account filled outside its day's range is counted apart. The page shows the search's fault too.
- **Requests, not runs:** bars, spreads, backfills, news, a placing, a sale or a test are requests (the IBKR request workflow,
  `.github/workflows/ibkr-request.yml`) left in svr-net/eod `bridge/requests/`; the gateway run takes them within a
  minute, or one is started for them, and their answers are kept in `bridge/requests-done/`.

## The week's rules (`week/`)

Shares held for a week at most, in [Synaptic](https://github.com/svr-net/synaptic): the rules, and a replay of them over the
stored prices that says in which market they may have money (today: none). Nothing runs them on the account.
See [docs/week.md](docs/week.md).

## The news (`news/`)

IBKR's headlines read by [Synaptic](https://github.com/svr-net/synaptic)'s own reader of English and judged on the stored prices: `news/run.sh EOD INTRADAY OUT`,
with `SYNAPTIC` set to the folder it is built or installed in. `news/grammar.synaptic` learns by itself how such headlines are built, and what followed each of its phrases. Nothing trades on either. See [docs/edges.md](docs/edges.md).

## The bars' grammar (`bars/`) and the index studies (`index/`)

[Synaptic](https://github.com/svr-net/synaptic) on the price feeds themselves. `bars/grammar.synaptic` turns the daily and 5-minute open, high, low, close and volume into words, finds the phrases they make and asks whether they pay (they do not);
`bars/templates.synaptic` draws the charts that come back, learns what the night after each made, and names the shares that behave like them now: every scan runs it for the page and the night trades (`templates night APAC EOD OUT ASX`);
`index/study.synaptic` and `index/months.synaptic` ask what more the index trade could do. Nothing trades on them. See [docs/edges.md](docs/edges.md).

## The trading desk (`web/`)

The page is the trading desk alone (`web/index.html`): the IBKR account, each market's session and day, the next
session's trades, the positions held under their bracket and the history. Its data is the bridge's records in svr-net/eod, published with the
page by the Pages workflow (the EOD_TOKEN secret) after each round of the bridge, so it needs no key. The page is
public: anyone with its address sees the account's totals in money, which shares are held and each one's move in per cent,
never its account number, a price paid or a quantity (`tools/public.mjs`). No price series are published (the data licence). *Weekly rules* shows the replay of `week/`
(`web/data/week.json`).

Research only, not investment advice.
