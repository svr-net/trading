# Trading the model's orders with Interactive Brokers

Research only, not investment advice. Start with the paper account, and stay there until its
fills have been compared with the backtest for a few weeks (above all the UK opening-auction fills,
which the UK backtest depends on).

## 1. Open the account

1. Apply at interactivebrokers.co.uk (a UK resident is served by Interactive Brokers (U.K.)
   Limited). Choose an **individual** account. Have a passport or driving licence, a proof of
   address (bank statement or utility bill under 3 months old) and your National Insurance number.
2. **Cash or margin.** A *cash* account is enough: every trade is bought and sold the same day
   with one unit each, and nothing is borrowed. (A *margin* account under USD 25,000 is limited by
   the US pattern-day-trader rule to 3 day trades in 5 days on US shares.)
3. **Trading permissions:** stocks in the **United Kingdom** and the **United States**.
4. **Tax form:** the **W-8BEN** (non-US person), offered during the application, so US dividends
   are taxed at the treaty rate.
5. **Market data** (Settings, Market Data Subscriptions): live prices are not needed to place the
   orders, but the script checks each order's price against IBKR's last close, which works with
   the free delayed data. Optional: *UK LSE Equities* and *US Securities Snapshot and Futures
   Value Bundle* for live quotes.
6. **Paper account:** created with the live one (Settings, Paper Trading Account); it has its own
   username and starts with simulated money.
7. **Costs to expect** (the backtest assumes none): IBKR's commission on each order, and UK
   stamp duty of 0.5% on buying UK shares (not on AIM shares).

## 2. The bridge: IB Gateway on GitHub Actions

The orders are placed through **IB Gateway**, logged in by IBC, with the broker bridge beside it in one container
(`ghcr.io/svr-net/trading-ibkr`, `docker/ibkr/Dockerfile.ibkr`). IB Gateway is the one Java program; the bridge is
C++ (`apps/ofm_bridge`): IBKR's C++ client, the automatic day (`include/bridge/schedule.hpp`), the multi-day book
(its brackets kept working every 5 minutes), IBKR's bars into the store, svr-net/eod
through libgit2 (`include/eod/git.hpp`: a bare clone kept between runs), IBC's command server, and its endpoints on a
Unix socket beside its history (`bridge.sock`, mode 600: no network port; the workflow calls it with
`sudo curl --unix-socket`). GitHub builds the image on every change to the bridge, only when its checks pass
(the hold book on a stand-in IBKR, the schedule over whole days, the recordings, the store on a stand-in remote, and the
bridge end to end: `bridge-image.yml`). The IBKR gateway workflow
(`bridge-gateway.yml`) runs it on weekdays through the trading window (London 06:45 to 22:00) with the paper login
(secrets `TWS_USERID`, `TWS_PASSWORD`) and `EOD_TOKEN`; the bridge's state and the desk's files go to svr-net/eod.
A paper account logs in without two-factor approval.

## 2e. Automatic trading

The bridge trades by itself on weekdays (`AUTO_MARKETS`, the repository variable: `UK`, `EU`, `US`, `APAC`, `INDEX`,
comma separated, or none). Every market's orders are a **multi-day book** (`"book": "hold"`, the
strategy engine `apps/ofm_strategy`): positions held over the days with a stop at IBKR. Every 30
seconds the bridge does whichever of the day's steps is due and not yet done:

- **leftovers** (from 30 minutes before the placing): the model's shares still held from an earlier
  day, outside the book, sold at the open unless a sale is already waiting; only shares the model's
  own orders placed in the last 10 days count, nothing else in the account is touched;
- **hold-place** (5 minutes after the open: UK 08:05 London, `AUTO_<MARKET>_PLACE`; retried every 5 minutes, at most 3 times):
  the book's updates (each position kept with its new stop, or sold at the open) and its buys for the
  shares not held, good only for the bar they go in; orders not from the last session's close (the
  last weekday before the day) buy nothing; `config/buys.json` turns the buying off;
- **hold-protect** (every 5 minutes through the session): a buy-back filled after a stop becomes a
  position with its own stop and buy-back at once;
- **close** and **hold-close** (UK 16:20, `AUTO_<MARKET>_CLOSE`; retried): the day's own orders
  closed, and the book's positions sold at market on their last day (before that, with an exit
  level, offered at it by a day limit). No closing-auction order: sent to the exchange, IBKR refused
  every one (387); through smart routing they were taken but never filled (LSE, 17-18 Dec);
- **flat** (30 minutes after the close): none of the model's shares held outside the book, or the
  step fails;
- **report** (UK 16:45, `AUTO_<MARKET>_REPORT`): the day's fills into the history.

Done steps are marked in `history/state`, so a restart or an update in the middle of the day catches
up rather than losing or repeating a step. A watchdog asks IB Gateway every minute for its clock and
one contract; when the port is open but the API has been silent for 3 minutes, the bridge restarts IB
Gateway through IBC's command server. A refusal by IBKR of the orders themselves (2139: paper trading
not acknowledged) restarts it too, at most every 20 minutes. `/status` and the diagnostics show
today's steps, the watchdog and the last actions; `docker logs trading-ibkr` shows every one.

## 2e1. The account's risk limits

Every order, whichever step or request asks for it, passes one check before it leaves for IBKR (`bridge/risk.hpp`, in
`Ib::place`). The limits are in `config/risk.json`, read from `main` every minute (a change needs no new image):

| | | |
|---|---|---|
| `stop` | `false` | the kill switch: `true` stops the new buys in every market |
| `dayLoss` | 1% | lost since 17:00 in New York: no new buys until the next 17:00 |
| `drawdown` | 8% | under the account's highest value, on two reads in a row: no new buys until a person sets `resumed` to the day's date |
| `perShare` | 5% | the most in one share, what is held and what is still being bought included; the scan judges and sizes every order within it |
| `perIndex` | 50% | the most in the index CFD, at its full exposure |
| `perFund` | 30% | the most in the world fund (2e3); not in the file unless it is changed |
| `invested` | 100% | the most in everything together: nothing on margin |

- They stop **new buys** only. What is held keeps its stop and is sold as planned; nothing is sold because a limit is
  reached (`/flatten` and `/liquidate` do that by hand).
- A **sale** passes unless it is for more than is held: the account is never sold short by the bridge. While IBKR lists a
  short position no new buys are made; `/flatten` buys it back.
- What cannot be read refuses the buy: the account's value, a price, an exchange rate, `config/risk.json` with a mistake
  in it, more than one account.
- Only a **paper** account is traded. Real money needs a change of the code, reviewed as one.
- The highest value and the day's start are kept in `risk-state.json`, in the private store with the rest of the state.
  After money is taken out of the account, set `resumed` to the day's date: the values are counted afresh.
- The page says why the buys are stopped; the account's watch lists it with a position sold short.

**The share books' loss budget** (`fund/books.synaptic`, read by `include/bridge/books.hpp`). A market keeps buying shares until
what it sold in the last 90 days lost 0.5% of the account after fees; then that market alone pauses, and buys again by itself
when the loss is 90 days old. All the markets' shares together pause at 1%. The results are IBKR's own, from the history's
reports, counted from 31 December 2026 (or from `resumed`, when it is later). What is held is sold as planned; the index trade
and the world fund go on. The page says which market pauses and why.

It is there because the share books are the account's largest known cost. Replayed on their real trades of December 2026, it
would have paused the UK on the 8th and taken off over a third of the month's loss.

**The index trade asked for before it is needed.** It buys some 20 times a year, minutes after New York's close: an order IBKR refuses then is a trade lost,
or one held without its stop. So its plan step (every three hours until the close) also asks whether the buy and its stop would be taken: the risk
limits as for a real order, then IBKR's own check (a "what if" order, which is never placed). The step fails and says why when either would be refused
or IBKR gives no price. Its stop is in whole points, which fit any price step.

What the public page shows of the account is in `tools/public.mjs`: the account's totals, the shares and how far each
moved, never the account number, a price paid or a quantity.

## 2e2. State and data in the private store

The container is disposable. The bridge keeps its state in svr-net/eod (`bridge/state.json`): the order history,
each multi-day book's positions and stops (`holds-<MARKET>.json`), the world fund's (`fund.json`), the buying switch's last value, the recorded model
checks and the step marks of the last 7 days. It is uploaded within a minute of any change (and when the container
stops); a container started on an empty history folder restores it from there. `POST /reset {"confirm": "reset"}`
archives the records (into `history/archive-<time>/`; IBKR's bars stay) and empties the store's copy, so a reset is
never undone by a restore. `STATE_MIRROR=0` turns the mirror off. Every read from the store (the orders, the store's
bars and profiles for the charts, the shadow books) goes through a disk cache with GitHub's ETags: an unchanged file
is a 304, and when GitHub does not answer the last good copy is used (diagnostics: *State in the store*, *Store cache*).

## 2e3. The world fund

One index fund of the developed world's shares (iShares Core MSCI World, `SWDA` in London) is kept at a quarter of the
account's value, beside the index trade and the share books. It is the market's return, not an edge: it falls when the
markets fall. It is held past Friday and has no stop, unlike every share.

- **The rules** are written once, in Synaptic (`fund/rules.synaptic`): under 20% of the account it is bought up to 25%, over
  30% sold back to 25%, between them left alone. One order a day at most, a limit at most 0.5% past the quote, only the
  account's own money. When something cannot be read (the account's value, a price in pence, what is held) nothing is done.
  A case left out does not compile.
- **The bridge** (`include/bridge/fund.hpp`) links them as a C library, asks them once on each of London's sessions from
  10:00 (`fund`, every 10 minutes until done, 6 times at most) and places what they say. Its limit is in round tens of pence,
  which London always takes. The order then passes the account's
  limits like any other. An order that does not fill in 20 seconds is taken back.
- **The switch** is `"FUND": true` in `config/buys.json`, off since 30 December 2026 (the fund sold). Anything else buys none of it; a fund over 30% is still sold back.
  To sell all of it, take the switch out first, then `/flatten` with `SWDA`.
- Its orders are `ofm-UKF-<day>`, in no share book's record. Its state is `fund.json`, beside the history.
- **The replay** (`fund/replay.synaptic`) asks the same rules over the stored prices, with the index trade's own trades beside
  them (svr-net/eod: `store/LSE/SWDA.json`, `research/index-trades.csv`). Since 2019: +7.3% a year, worst fall 8.8%; the
  fund's quarter alone +3.6%, 6.3%. On the way the account stood 8% under its highest value twice (October 2022, April 2025),
  where `drawdown` stops the new buys until a person looks; it never stood 10% under.

```bash
synaptic run fund/check.synaptic
```

```bash
synaptic build fund/replay.synaptic -o replay && ./replay ../eod
```

## 2f. History of orders and fills

The bridge keeps a history (`history/history.jsonl`, mirrored in svr-net/eod):
the orders each time they are placed, and after each close (automatically at 16:45 London for the
UK, 16:10 New York for the US, or with *Record results*) the day's fills from IBKR: what was bought
and sold, at what prices, the return, IBKR's realised profit and loss after its commissions, and the
commissions. *Your broker* shows it as a table with the days, the fill rate, the share of winning
trades and the total. It is shown only where the bridge answers (your own devices); nothing of it is
published. IB Gateway lists only the fills since midnight London, inside APAC's session from October to
April: each one is noted as it is seen (`history/fills.json`) and counts until its market's day ends.

## 2g. Opening auctions and IBKR's daily bars (research)

The bridge also collects data for improving the model; it places nothing.

- **Opening auctions**: each weekday (UK 07:52 London, US 09:24 New York) it records the opening
  auction of the day's 60 highest ranked candidates: the indicative price, volume and imbalance every
  15 seconds until the open, then the open. Kept in `history/auction` and in the private store as
  `auction/<MARKET>/<date>.json`. `AUCTION=0` turns it off.
- **Daily bars**: on Saturdays (06:00) it fetches IBKR's own daily bars for the model's pool (two
  years; IBKR allows 60 requests in 10 minutes, so about 75 minutes for the UK) into
  `ibkr/<MARKET>/daily.csv` in the private store, to check the opens the model learns from. Start it
  by hand with `sudo curl --unix-socket history/bridge.sock -X POST -H "X-Bridge-Key: <key>" -d '{"market":"UK"}' http://bridge/bars` on the runner.

- **A share's or fund's whole daily history** (the IBKR request workflow, `bars` with `symbols`, e.g. `NASDAQ:QQQ`): from its first day at
  IBKR, ten years a request, into `long/<MARKET>/<symbol>.csv` in the private store, whole or not at all, today's day only once its session is over. The engine never learns on it: it
  is there to test a rule on years no learning has seen.
- **The index CFDs' 5-minute bars** (`CFD:<symbol>` in `config/intraday-backfill.json`, under INDEX): what the index trade
  buys and seven others, their whole day, three years, into `svr-net/eod-intraday` (`CFD/<symbol>`): a rule is tested on the
  prices it would trade at, not on a fund's closes. IBKR's data for them is free, but has to be switched on once (Client
  Portal, Market Data Subscriptions, Index CFDs); until then its answer may be refused.

- **News**: the headlines IBKR gives by its API, from every provider the account may read (Briefing.com's analyst actions
  and market columns and Dow Jones' newsletters are free), as far back as IBKR has them, on request (the IBKR request
  workflow, `news`, with `symbols` or the market's whole list) into `news/<MARKET>/<share>.csv` in the private store
  (IBKR's "start" is where the newest is taken from, back in time: the bridge walks back from now, 300 a request):
  time (as IBKR gives it), provider, id, headline. A share asked again gets those since its newest; one asked by name gets
  all of the `days` again beside them. **Every Saturday at 10:23 UTC the US list is asked by itself**: Dow Jones' wires go back about
  six months, and what is not kept in time is gone. A page IBKR does not answer is asked three times; when a share's new
  headlines still cannot be joined to the store's, none of them are kept and the next fetch begins at the same place, so no hole
  is left unseen. `news/US.json` is the record of the last whole fetch; the next Saturday's run looks at it and fails (GitHub
  writes to the owner) when it is over 8 days old, left a share short or had too few answers. Nothing trades on them; they are
  to test whether what analysts and companies say pays where prices alone did not ([edges.md](edges.md)), read into facts
  by [Synaptic](https://github.com/svr-net/synaptic)'s reader (who upgrades what, who raises or lowers its guidance, what is denied).

The first two need the exchange's real-time data on the account (for the UK: the LSE level 1 subscription,
a few pounds a month; a paper account shares the live account's subscriptions). Without it the
auction samples stay empty and the bars are refused.

## 2h. Before the first live day: settings the model assumes

- **The commission plan, as the fills show it.** IBKR has two plans, and the tests count the one it really charges, read
  from the account's newest fills that tell them apart (`bridge::pricing`, in each market's state as `pricing`; none known:
  the dearer one). Until 30 December 2026 the tests counted tiered prices, thought to be the account's since 18 December,
  while every order after it was still charged the fixed ones. A change of plan is counted from its first fill on.
  | An order | Fixed | Tiered |
  |---|---|---|
  | London | 0.1%, at least GBP 4 | 0.05%, at least GBP 1, and about GBP 0.16 of fees |
  | Amsterdam, Frankfurt | 0.1%, at least EUR 4 | 0.05%, at least EUR 1.25, and about 0.01% of fees |
  | New York | USD 0.005 a share, at least 1 | USD 0.0035 a share, at least 0.35, and USD 0.0005 a share of fees |

  Oslo, ASX and SGX keep the rates in `tools/venues.txt`. The plan is the account holder's to change, in IBKR's Client Portal.
- **The index trade's fee** is asked of IBKR with its advance check (a what-if order, nothing placed): twice that and
  0.02% of spread is a round trip, and the rule is learnt again with it when it is over the 0.04% it counts.
- **The orders as the backtest trades them:** each buy good only for the bar it goes in, its stop
  a good-till-cancelled stop sell at the Parabolic SAR level, moved each morning; its buy-back coupled
  to the stop (a buy stop over the level the stop sold at); sold at market before the close on its
  last day, or when the strategy drops it.
- **Price units:** before placing, each order's price is checked against IBKR's close (its daily
  bars with the exchange's data, else its free delayed quote); an order whose units cannot be
  confirmed is skipped, never sent.

- **The day's paths (research):** from the auction's time to 20 minutes after the close, the bridge
  records the day's candidates' prices every 30 seconds from IBKR's free delayed data and writes them
  to the private store (`paths/<MARKET>/<date>.csv`; `PATHS=0` turns it off). Daily bars cannot tell
  whether a day's high came before or after its low; these paths settle, on the market's own shares,
  whether buying back after a stop pays (`build/ofm_paths paths/UK/*.csv`).

## 3. Each trading day

The daily job writes each market's orders into the private store after its close; the bridge places
them before the next open. On the page, *Your broker* shows them with their quantities, **Check (dry
run)** lists what the book would place (nothing is sent), **Place orders** places the book again
(buys already working are kept), **Close at the close** and **Record results** run those steps now,
and *Today at IBKR* shows every order and holding. Every order carries the reference
`ofm-<market>H-<date>` (its stop `ofm-<market>S-...`), so the bridge never touches anything else in
the account.

## 4. Before going live

- Run the paper account for at least a few weeks and keep the fills: compare each day's entries,
  exits and results with the page's backtest assumptions (fills at the open price, at the limit,
  the stop, the take-profit and the close).
- Then start live with a small `CAPITAL`, and raise it only if the live fills still match.
