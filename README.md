# Daily Trades

One model, no strategy and no filter, for the UK, Europe, the US, Asia-Pacific, Xetra index ETFs (INDEX) and currencies
(FOREX, research only), run every evening by a C++ engine. A page shows the next session's orders and the model's
backtest, and a bridge beside IB Gateway on GitHub Actions places the orders at Interactive Brokers.

## The engine (`apps/ofm_strategy`)

- **The model:** at every close, every share with a year of real bars is a candidate. The nested Monte Carlo
  simulates each share's next session from blocks of real days, shaped by a differential neural network learnt
  walk-forward (`include/strategy/montecarlo.hpp`, `neural.hpp`). The book is the shares with the most expected log
  growth together on the same futures, less 0.5 times its expected shortfall (the tail priced). Each trade's buy and
  bracket (take-profit and stop) are learnt on the same futures. Everything is after the broker's costs.
- **Back ends (`backends/*.cpp`):** they decide how the fused kernels and the per-share loops run. `serial` uses one
  thread and is the WebAssembly build's back end; `threads` uses every CPU thread and is the default. All back ends
  give identical results, and the checks enforce that.
- **Fused kernels (`include/strategy/kernels.hpp`):** one sweep per share computes the carried-forward close, the log
  return, the 60-session volatility, the 20-bar median traded value and the first bar.
- **No look-ahead by construction:** the model only sees the market through a `View` that ends at the close it decides
  on. Reading a later day throws.
- **Trading is intraday:** bought in the opening auction or at its limit during the day, sold the same day at the
  take-profit, the stop or the closing auction.
- **Backtest:** walk-forward and after the broker's costs (IBKR's tiered commission, taxes, fees). The scan also
  replays every trade on its real 5-minute bars (`include/scan/intraday.hpp`); a market whose trades lose there places
  nothing.

The engine's command:

```
ofm_strategy --csv stocks.csv --costs UK [--param name=value] [--backend threads]
             [--capital 5000] [--slots 5] [--stamp-free aim.txt] [--venues tools/venues.txt] [--override ibkr.csv]
             [--json page.json] [--orders orders.json] [--trace orders.trace]
ofm_strategy --list
```

Checks (CI, and every scan before it publishes): `tools/check/strategy_check.sh` runs the model on a generated market.
It confirms that:
- a run without the last 120 days makes the same orders on every day both runs have;
- every back end gives the same results;
- the final orders are sorted by expected return, with their costs.

`tools/check/wasm_same.mjs` checks that the WebAssembly build gives the native results.

## The nested Monte Carlo and its neural overlay

Every market's book is chosen by the nested Monte Carlo (`include/strategy/montecarlo.hpp`, `neural.hpp`):

- **Resets on the real market:** at every rebalance the simulation restarts from the real daily bars up to that
  close. 500 futures of 21 sessions are built from blocks of 5 whole real days drawn from the 750 sessions before,
  so the days the whole market moved together are kept.
- **Differential neural network:** for every share at every reset, it shapes those futures with a daily drift and a
  volatility scale, learnt from point-in-time features. It is trained walk-forward, only on resets whose outcome was
  known by then, by the CRPS of the simulated futures against the real return, with exact gradients through the
  paths. It learns every week (`mcnnstep=5`) from the bars realised since, its training cases still taken at the
  resets: learning only at the monthly resets left it up to a month behind; taking a day's cases every day crowded
  its window with the last months (both tested walk-forward, 17 Nov).
- **Every strategy injected:** the seven daily strategies (RSI(2), internal bar strength, daily reversal, volume
  reversal, the high-volume premium, the turn of the month and the breakout) each score every share at every reset. Their
  ranks are inputs to the network, so it learns which strategy to trust for which share, in which market.
- **The choice:** each strategy proposes its best 2 a slot, and the simulation keeps the k with the highest expected
  return. The same futures give each order's expected return, its 5-95% band and its chance of a loss. The real
  future after every reset is checked against the simulated ones (the calibration).
- **Costs:** every trade pays its round trip at IBKR in the backtest (tiered commission both ways, scaled to the
  order with its minimum; taxes and fees), so the record, the number of trades and the split of the money are after
  costs; each final order also carries its own costs.

## Data

Everything is stored and cached in the private repository `svr-net/eod` (`EOD_TOKEN`): IBKR's daily and 5-minute
bars (fetched by the bridge), the series, the orders, the bridge's state and the scans' learn cache. Each run brings its
clone up to date and pushes what it added through libgit2 (`apps/ofm_eod`: `sync`, `series`, `market`, `aim`, `push`).
Prices are never published, only results.

## Schedule

`.github/workflows/uk-portfolio.yml` runs on weekday evenings. It updates the data, runs each market's strategy
(`apps/ofm_scan run`, which also sizes the book and splits the account's money over the markets),
publishes the results to the page (`ofm_scan track`, `index`), writes the orders to the private store for the
bridge and emails the report (`ofm_scan mail`).

## Native tools (Docker, Alpine)

The engine, the loaders and the scan are C++ only. `docker/native/Dockerfile` builds them on Alpine in cached
layers (the toolchain once; a code change rebuilds only the sources' layer) and makes the runtime image
`ofm-tools` only when every strategy's checks and the scan's (`ofm_scan test`) pass. The workflows build it with
GitHub's layer cache (`.github/actions/ofm-tools`) and run each tool in it with `tools/ofm.sh`.

Locally: `docker buildx build -f docker/native/Dockerfile --target tools -t ofm-tools --load .`, then
`sh tools/ofm.sh ofm_scan test`.

## The bridge (`tools/ibkr`)

The bridge runs with IB Gateway in one container on GitHub Actions (`.github/workflows/bridge-gateway.yml`, the image
from `bridge-image.yml`). It places each market's book at IBKR: buys in the opening auction, and each
morning sells at the open what the strategy dropped (the orders file's `updates`). A position with no exit
level (`exitAbove: null`) is held until the strategy drops it. See [docs/ibkr.md](docs/ibkr.md).

## The Lab (WebAssembly)

`docker/wasm/Dockerfile` builds the engine with every strategy and the serial back end to WebAssembly, in
cached layers. The pinned Emscripten toolchain is built once; the engine's sources are the only layer a
strategy change rebuilds. It is built with `-O3 -flto -msimd128`. The page's **Lab** runs it in a Web Worker on
the bars from the bridge (the prices stay on the device), with a choice of strategy.

Locally: `docker buildx build -f docker/wasm/Dockerfile --target out --output type=local,dest=web/lab .`

Research only, not investment advice.
