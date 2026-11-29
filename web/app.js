// The page: the latest scan of each market, published by the scheduled workflow (results only, no
// prices): the next open's trades and the model's walk-forward backtest. Rendering only; every
// number comes from the strategy engine (apps/ofm_strategy), the chart laid out there too.
const $ = (id) => document.getElementById(id);
const pct = (x, d = 1) => (x == null ? '–' : `${x >= 0 ? '+' : ''}${(100 * x).toFixed(d)}%`);
const SERIES = [['daily trades', '--daybook']];

function cell(tag, text, cls) {
  const c = document.createElement(tag);
  if (cls) c.className = cls;
  c.textContent = text;
  return c;
}
function table(el, head, rows) {
  el.replaceChildren();
  const thead = el.createTHead().insertRow();
  head.forEach(([t, cls]) => thead.append(cell('th', t, cls)));
  const body = el.createTBody();
  rows.forEach((r) => {
    const tr = body.insertRow();
    if (r.gap) { tr.className = 'gap'; const td = cell('td', r.gap); td.colSpan = head.length; tr.append(td); return; }
    r.forEach((c) => tr.append(cell('td', c[0], c[1])));
  });
}
const signed = (x, d = 2) => [pct(x, d), `num ${x >= 0 ? 'pos' : 'neg'}`];

let shown = null;
// The costs the backtest charges (r.costs, from the model's --costs), or none.
const costs = (r) => {
  const c = r.costs;
  if (!c) return 'no fees or costs';
  if (c.net === false && r.model === 'strategy') return `the backtest before any cost; each order's expected return after its own ${c.broker} costs, applied at the end (commission and ${c.market === 'UK' ? 'stamp duty' : c.market === 'US' ? "the regulators' fees" : c.market === 'FOREX' ? "IBKR's FX commission" : c.market === 'APAC' ? "its exchange's fees" : "its exchange's taxes"})`;
  if (c.net === false && r.model === 'uk') return `the backtest before costs; each order's expected return after its own ${c.broker} costs (commission and ${c.market === 'UK' ? 'stamp duty' : c.market === 'US' ? "the regulators' fees" : c.market === 'FOREX' ? "IBKR's FX commission" : c.market === 'APAC' ? "its exchange's fees" : "its exchange's taxes"}; the auctions cross no spread)`;
  if (c.net === false) return `before costs (gross; ${c.broker} costs not deducted${c.venues ? '' : `, ${{ UK: '£', US: '$', APAC: 'A$', EU: '€', INDEX: '€', FOREX: '$' }[c.market] || ''}${c.capital.toLocaleString('en-GB')} a trade`})`;
  if (c.venues) return `after ${c.broker} costs and each exchange's transaction taxes (${c.market === 'EU' ? `€${c.capital.toLocaleString('en-GB')} a trade${r.exchanges && !r.exchanges.includes('OSL') ? '' : ', its value in NOK in Oslo'}` : `${c.capital.toLocaleString('en-GB')} a trade in its currency`})`;
  const cur = { UK: '£', US: '$', APAC: 'A$', EU: '€', INDEX: '€', FOREX: '$' }[c.market] || '';
  return `after ${c.broker} costs (${cur}${c.capital.toLocaleString('en-GB')} a trade${c.stamp ? `, ${(100 * c.stamp).toFixed(1)}% stamp duty on buying${c.stampFree ? ', none on AIM shares' : ''}` : ''})`;
};

// The exchanges scanned (r.exchanges, written by the daily run), in words.
const EXCHANGE = { LSE: 'London Stock Exchange', NYSE: 'NYSE', NASDAQ: 'NASDAQ', PAR: 'Paris', AMS: 'Amsterdam', BRU: 'Brussels', LIS: 'Lisbon', MSE: 'Madrid', FRA: 'Frankfurt', OSL: 'Oslo', ASX: 'Australia (ASX)', SGX: 'Singapore (SGX)' };
const places = (r, source) => {
  const ex = r.exchanges;
  if (source === 'INDEX') return 'UCITS index ETFs on Xetra, in euros (world, regional, country and sector indices)';
  if (source === 'FOREX') return 'Currency pairs (each with its inverse)';
  if (!ex?.length) return { UK: 'London Stock Exchange', US: 'New York (NYSE and NASDAQ)', EU: 'Europe', APAC: 'Australia (ASX) and Singapore (SGX)' }[source] || source;
  const names = ex.map((e) => EXCHANGE[e] || e);
  return names.length === 1 ? names[0] : `${names.slice(0, -1).join(', ')} and ${names[names.length - 1]}`;
};

// The markets traded automatically: as remembered in this browser (the NAS bridge's AUTO_MARKETS, when it last
// answered); UK and EU otherwise.
const LIVE_KEY = 'trading.live';
let live = new Set(['UK', 'EU']);
try { const v = JSON.parse(localStorage.getItem(LIVE_KEY)); if (Array.isArray(v) && v.length) live = new Set(v); } catch { /* none kept */ }
const SIZE = (c) => (c ? `${{ UK: '£', US: '$', EU: '€', INDEX: '€', FOREX: '$' }[c.market] || ''}${c.capital.toLocaleString('en-GB')}${c.venues ? ' (each exchange\'s currency)' : ''}` : '');

// The broker's state (data/broker.json, from the bridge monitor on GitHub; results only): a warning above the
// plan when IBKR refuses the bridge's orders, or when the account does not hold what the model's book holds.
let brokerState = null;
const brokerLoad = () => (brokerState ||= fetch('data/broker.json', { cache: 'no-cache' }).then((x) => (x.ok ? x.json() : null)).catch(() => null));
const when = (t) => {
  const d = new Date(/^\d{4}-\d\d-\d\d$/.test(t) ? `${t}T12:00:00Z` : t);
  if (Number.isNaN(+d)) return t;
  const day = d.toLocaleDateString('en-GB', { weekday: 'short', day: 'numeric', month: 'short', timeZone: 'UTC' });
  return /^\d{4}-\d\d-\d\d$/.test(t) ? day : `${day} ${d.toISOString().slice(11, 16)} UTC`;
};
function brokerNote(r, source, isLive) {
  const el = $('broker-note');
  el.hidden = true, el.innerHTML = '';
  if (!isLive || source === 'FOREX') return;
  brokerLoad().then((b) => {
    if (!b || shown !== r) return;
    const m = b.markets?.[source] || {};
    const held = m.held, model = r.model === 'strategy' ? (r.modelHeld ?? r.held) : null;  // the model's own book (held: what the account is taken to hold)
    const reset = r.modelHeld != null && r.held != null && r.held < r.modelHeld;  // the orders already treat the missing ones as new buys (config/account.json)
    const holds = held != null && model != null ? ` The account holds ${held} of the model's ${model} position${model === 1 ? '' : 's'}${held < model ? (reset ? ': the orders treat the others as not held, each bought once it beats its costs' : ': the book shown below is the model\'s, not what is held') : ''}.` : '';
    if (b.accepts === false) {
      const f = b.refusal || {};
      el.innerHTML = `<strong>IBKR is refusing the bridge's orders</strong> (error ${f.code || 2139}: ${f.reason || 'paper trading not acknowledged'})`
        + `${f.since ? ` since ${when(f.since)}` : ''}: nothing here is being placed.${holds} To fix it: ${f.fix || 'log in to the paper account and accept the paper-trading notice, then restart IB Gateway'}.`
        + ` <span class="muted">Checked ${when(b.checked)}${f.last ? `; last refused: ${f.last}` : ''}.</span>`;
      el.hidden = false;
    }
  });
}

// The plan in plain words, the orders, and the backtest (folded away).
// The technical screen (apps/ofm_strategy, backtest.technical): every share's classic buy and sell signals at the last
// close, before any filter, each signal's record since (walk-forward, the next session's open to close) and the shares
// with the best and the worst chance of an up session: indicative points to look into, the strategy's picks or not.
function techScreen(r) {
  const t = r.backtest?.technical, box = $('tech');
  box.hidden = !t;
  if (!t) return;
  const p0 = (x) => (x == null ? '–' : `${(100 * x).toFixed(1)}%`);
  $('tech-note').textContent = `At the close of ${t.asOf}: each share's chance of an up session (open to close) from its signals, as each signal has done since on every share. The market's own: ${p0(t.events?.[0]?.marketUp)}.`;
  const rows = [...(t.screen?.buy || []).map((x) => ['better', x]), ...(t.screen?.sell || []).map((x) => ['worse', x])];
  table($('tech-screen'), [['Share and its signals'], ['P(up)', 'num'], ['vs market', 'num']],
    rows.length ? rows.map(([k, x]) => [[x.ticker.split(':').pop()], [p0(x.pUp), 'num'], [k, `num ${k === 'better' ? 'pos' : 'neg'}`]]) : [{ gap: 'No tradable share with a signal that sets it apart.' }]);
  // each share's signals on a line of their own under it (a phone has no room for a column of them)
  [...$('tech-screen').tBodies[0].rows].forEach((tr, j) => {
    const x = rows[j]?.[1];
    if (!x) return;
    const sm = document.createElement('small');
    sm.className = 'muted tech-events', sm.textContent = x.events;
    tr.cells[0].append(document.createElement('br'), sm);
  });
  table($('tech-events'), [['Signal'], ['As', ''], ['Days', 'num'], ['P(up)', 'num'], ['Market', 'num opt'], ['Mean move', 'num']],
    (t.events || []).map((e) => [[e.name], [e.kind], [String(e.days), 'num'], [p0(e.pUp), `num ${e.pUp > e.marketUp ? 'pos' : 'neg'}`], [p0(e.marketUp), 'num opt'],
      [`${e.meanSigma >= 0 ? '+' : ''}${(e.meanSigma ?? 0).toFixed(3)} σ ± ${(e.se ?? 0).toFixed(3)}`, `num ${e.meanSigma > 2 * e.se ? 'pos' : e.meanSigma < -2 * e.se ? 'neg' : ''}`]]));
}

function render(r, source) {
  shown = r;
  techScreen(r);
  const where = places(r, source);
  const n = r.orders.length, c = r.costs;
  const isLive = live.has(source);
  const day = new Date(`${r.asOf}T12:00:00Z`).toLocaleDateString('en-GB', { weekday: 'long', day: 'numeric', month: 'long' });
  const unfunded = isLive && r.budget && !(r.budget.total > 0);  // the account gives this market no money today: nothing is placed
  // The book the orders build on (apps/ofm_strategy "held": the model's positions the account holds, all of them
  // without --account; "modelHeld": the model's own), of "slots".
  const full = r.model === 'strategy' && r.held != null && r.slots > 0 && r.held >= r.slots;
  brokerNote(r, source, isLive);
  $('summary').className = `summary ${isLive && !unfunded ? 'live' : 'research'}`;
  if (source === 'FOREX') {  // research only: modelled, never traded
    $('summary').className = 'summary research';
  }
  $('summary').innerHTML = source === 'FOREX'
    ? `<strong>Research only: currency pairs are modelled, never traded.</strong>${n ? ` The ${n} order${n === 1 ? '' : 's'} below ${n === 1 ? 'is' : 'are'} what the model would place (a pair ending in “-” is its inverse: selling the pair).` : ''}`
    : unfunded
    ? `<strong>No orders placed for the next trading day:</strong> this market's share of the account is 0 today (its record over the last year is not reliably positive)${n ? `; the ${n} order${n === 1 ? '' : 's'} below ${n === 1 ? 'is' : 'are'} what the model would place` : ''}.`
    : isLive
    ? `<strong>${n ? `${n} order${n === 1 ? '' : 's'}, ${SIZE(c)} each` : full ? 'No new orders' : 'No orders'}</strong> for the next trading day${full ? `: the model's book holds all ${r.slots} of its slots until a stop frees one or the next rebalance` : ', placed automatically before the open'}; `
      + (r.model === 'strategy' ? `each held until the strategy drops it (${r.strategy}: rebalanced every ${r.rebalance} sessions).`
        : r.book === 'hold' ? `each held until its first close at its exit level, at most ${r.days} days.` : 'anything bought is sold by the close.')
    : (r.backtest?.sharpe ?? 0) < 1
      ? `<strong>Research only: not traded.</strong> ${c?.net === false ? 'Before costs' : 'After costs'} the model shows no reliable edge here${n ? '; the orders below are what it would place' : ''}.`
      : `<strong>Not traded automatically:</strong> the bridge does not trade this market (AUTO_MARKETS)${n ? '; the orders below are what it would place' : ''}.`;
  const buys = r.orders.reduce((a, o) => a + (o.fill ?? 0), 0);  // the orders' chances added up: the buys to expect
  $('asof').textContent = `${where} · ${r.stocks} most traded shares · after the close of ${day} · ${costs(r)}`
    + (r.orders.some((o) => o.fill != null) ? ` · about ${buys.toFixed(1)} of these orders expected to buy` : '');
  const levels = r.orders.some((o) => o.stop != null || o.take != null);  // without: every trade sold at the close
  const stopOnly = r.model === 'strategy';  // the strategy engine's book: a stop (PSAR), never a target
  const holds = r.orders.some((o) => o.days != null);  // a multi-day book: sold at the first close at its exit level, else on its last day
  const atOpen = r.orders.length > 0 && r.orders.every((o) => o.entry === 'open');  // bought in the opening auction only: the column is the most it pays
  const head = [['Share'], [atOpen ? 'Buy at open' : 'Buy at', 'num']];
  if (levels) head.push(['Stop', 'num']);
  if (levels && !stopOnly) head.push(['Target', 'num']);
  if (holds) head.push(['Sell at', 'num']);
  // A buy-back after a stop: a fraction (the way from the stop back up to the price paid; the day books) or
  // true (the multi-day books: bought again once its SAR turns up, while the strategy still wants it).
  const rebuys = r.orders.some((o) => o.rebuy === true || o.rebuy > 0);
  if (rebuys) head.push(['Buy-back', 'num']);
  const chances = r.orders.some((o) => o.fill != null);  // each order's chance to buy (the share's own days so far)
  if (chances) head.push(['Chance to buy', 'num opt']);
  const ifs = r.orders.some((o) => o.ifFilled != null);  // the gain if it buys; expected = the chance to buy times it
  const costed = r.orders.some((o) => o.cost != null);  // the UK model: each order's own costs, already off its expected return
  if (costed) head.push(['Costs', 'num opt']);
  if (ifs) head.push(['If it buys', 'num opt']);
  // The market's state (mcregime): its turbulence expected over the holding period, 0% calm .. 100% turbulent.
  const states = r.orders.some((o) => o.state?.ahead != null);
  if (states) head.push(['Market', 'num opt']);
  head.push(['Expected', 'num']);
  // tradebracket: each order's probabilities: its own replayed days, calibrated on the strategy's earlier signals (learnt
  // on its past orders only); P(net gain) = P(fill) x P(gain over costs | fill, the signal); P(signal): the signal's own
  // chance of a gain over the costs once filled, from its strength alone
  const probs = r.orders.some((o) => o.probs);
  if (probs) head.push(['P(net gain)', 'num'], ['P(fill)', 'num opt'], ['P(signal)', 'num opt'], ['P(TP · SL | fill)', 'num opt']);
  table($('plan'), head,
    n ? r.orders.map((o) => {
      const row = [[o.ticker], [o.limit == null ? 'open' : o.entry === 'open' ? (atOpen ? `≤ ${pct(o.limit, 1)}` : `open, ≤ ${pct(o.limit, 1)}`) : pct(o.limit, 1), 'num']];
      // The stop from the price bought at: fixed, trailing under the day's high, or to the price paid once up `breakeven`.
      const how = o.stopMode === 'trail' ? ' trailing' : o.stopMode === 'breakeven' && o.breakeven != null ? `, to 0 once ${pct(o.breakeven, 1)}` : '';
      if (levels) row.push([o.stop == null ? 'none' : pct(o.stop, 1) + (o.stopKind === 'psar' ? ' PSAR' : how), o.stop == null ? 'num' : 'num neg']);
      if (levels && !stopOnly) row.push([o.take == null ? 'none' : pct(o.take, 1), o.take == null ? 'num' : 'num pos']);
      if (holds) row.push(o.intraday ? [sameDaySale(o), 'num'] : o.exitAbove == null ? ['when dropped', 'num'] : [`${pct(o.exitAbove, 2)}, ≤ ${o.days} d`, 'num pos']);  // short enough for a phone: the notes say what it means
      // The buy-back's price from the buy price: rebuy of the way from the stop back up to it.
      if (rebuys) row.push(o.rebuy === true ? (o.rebuyTrail && o.rebuyStop != null ? [`${pct(o.rebuyStop, 1).slice(1)} off the low`, 'num'] : o.rebuyAt != null ? [`${o.rebuyStop != null ? '≥' : '>'} ${pct(o.rebuyAt, 1)}`, 'num'] : ['SAR turns up', 'num']) : o.rebuy > 0 && o.stop != null ? [pct(o.stop * (1 - o.rebuy), 1), 'num neg'] : ['none', 'num']);
      if (chances) row.push([o.fill == null ? '–' : `${Math.round(100 * o.fill)}%`, 'num opt']);
      if (costed) row.push(o.cost == null ? ['–', 'num opt'] : [pct(-o.cost, 2), 'num neg opt']);
      if (ifs) row.push(o.ifFilled == null ? ['–', 'num opt'] : [signed(o.ifFilled, 2)[0], `${signed(o.ifFilled, 2)[1]} opt`]);
      if (states) row.push(o.state?.ahead == null ? ['–', 'num opt'] : [`${Math.round(100 * o.state.ahead)}% turbulent`, 'num opt']);
      row.push(signed(o.expected, Math.abs(o.expected) < 0.0005 ? 3 : 2));  // the order's: the chance to buy times the gain if it buys
      if (probs) {
        const pr = o.probs, p0 = (x) => (x == null ? '–' : `${Math.round(100 * x)}%`);
        row.push(pr ? [p0(pr.final), 'num'] : ['–', 'num'], pr ? [`${p0(pr.fill)}${pr.auction != null && pr.auction < 1 ? ` (${p0(pr.auction)} auction)` : ''}`, 'num opt'] : ['–', 'num opt'],
          pr ? [p0(pr.signal), 'num opt'] : ['–', 'num opt'], pr ? [`${p0(pr.take)} · ${p0(pr.stop)}`, 'num opt'] : ['–', 'num opt']);
      }
      return row;
    }) : [{ gap: full ? `No new orders: every one of the model's ${r.slots} slots is held, and no other share is expected to gain${c?.net === false && !c?.atEnd ? '' : ' after its costs'}.`
      : r.model === 'strategy' && r.held > 0 ? `No new orders: the model holds ${r.held} of its ${r.slots} slots; no other share is expected to gain${c?.net === false && !c?.atEnd ? '' : ' after its costs'}, so the rest stays in cash.`
      : `No orders: none is expected to gain${c?.net === false && !c?.atEnd ? '' : ' after its costs'}, so the money stays in cash.` }]);
  // Each share opens its chart (daily bars from IBKR through the bridge: never published).
  if (n) [...$('plan').tBodies[0].rows].forEach((tr, k) => {
    const o = r.orders[k], td = tr.cells[0];
    if (!o || !td) return;
    td.classList.add('sym'), td.tabIndex = 0, td.setAttribute('role', 'button'), td.title = `${o.ticker}: chart`;
    td.addEventListener('click', () => openChart(o, source));
    td.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); openChart(o, source); } });
  });
  // The notes under the orders: the research model's (in the page), or the UK model's.
  const hint = $('planhint');
  const taxes = c?.market === 'UK' ? 'stamp duty (none on AIM shares)'
    : c?.market === 'US' ? "the regulators' fees on the sale (no tax on buying)"
    : c?.market === 'FOREX' ? "IBKR's FX commission (0.2 basis points, at least USD 2 an order)"
    : c?.market === 'APAC' ? "its exchange's fees (no tax on buying in Sydney or Singapore)"
    : "its exchange's taxes on a share held (the French FTT 0.4% and the Spanish 0.2% on buying, the Portuguese 0.3%, the Belgian TOB 0.35% each side; none in Amsterdam or Frankfurt)"
  if (hint) {
    hint.dataset.base ??= hint.innerHTML;
    hint.innerHTML = r.model === 'strategy'
      ? `<b>${esc(r.strategy)}</b>: ${esc(r.about || '')}. The list was made at the rebalance after the close of ${r.decided}; the book holds ${r.slots} positions. `
        + (r.orders.some((o) => o.intraday)
          ? '<b>Buy at open</b>: in the opening auction only, paying at most this far above the last close; an order that does not buy there lapses. '
            + '<b>Sell at</b>: the same day, nothing held overnight: <b>TP</b> a take-profit limit this far above the last close and <b>SL</b> a stop-loss this far under it, '
            + 'placed at IBKR with the buy and working once it fills, one cancelling the other; whatever is left is sold in the closing auction (<i>close</i>). '
          : '<b>Buy at open</b>: in the opening auction only, paying at most this far above the last close; an order that does not buy there is tried again the next morning. '
            + '<b>Sell at</b>: <i>when dropped</i>, at the open of the morning after the strategy leaves it out of its list. ')
        + (r.orders.some((o) => o.stopKind === 'psar') ? '<b>Stop</b>: a Parabolic SAR stop at IBKR (good till cancelled), from the lows before the buy and rising each day with the price; after a stop the share is bought back once its SAR turns up again, while the strategy still wants it. ' : '')
        + (r.orders.some((o) => o.stopKind === 'psar-vol') ? '<b>Stop</b>: a Parabolic SAR stop at IBKR (good till cancelled), starting this far under the price paid (a multiple of the share\'s daily volatility) and rising with the price. ' : '')
        + (r.orders.some((o) => o.rebuyTrail) ? '<b>Buy-back</b>: attached to the stop at IBKR, working only once the stop has sold: a trailing buy order that follows the price down and buys this far off the lowest price after the stop, so it buys at the turn, under the price the stop sold at once the share fell further, while the strategy still wants it. '
          : r.orders.some((o) => o.rebuyStop != null) ? '<b>Buy-back</b>: attached to the stop at IBKR, working only once the stop has sold: a buy stop this far over the price the stop sold at. ' : '')
        + `<b>Costs</b>: the order's own commission and ${taxes}, applied only at the end, to this list: they choose nothing and change no order's place. `
        + '<b>If it buys</b>: what the strategy\'s past trades at the same rank made before costs, less these costs. <b>Expected</b>: that times the chance to buy. <span id="odds"></span>'
      : r.model === 'uk' && r.book === 'hold'
      ? '<b>Buy at open</b>: in the opening auction only, paying at most this far above the last close; an order that does not buy there is cancelled, so it never buys a dip later. '
        + `<b>Sell at</b>: in the closing auction of the first day the share closes this far above the price paid, else at the close of day ${r.days} (≤ ${r.days} d): held as few days as it needs`
        + (r.orders.some((o) => o.holdDays) ? `, about ${(r.orders.reduce((a, o) => a + (o.holdDays || 0), 0) / r.orders.length).toFixed(1)} days on average. ` : '. ')
        + 'Each morning a share held is looked at again: one the model no longer wants is sold at the open. '
        + `<b>Costs</b>: the order's own commission and ${taxes}, already taken off; it trades in the auctions, so it pays no spread. `
        + '<b>If it buys</b>: what similar past trades made before costs, less these costs. <b>Expected</b>: that times the chance to buy. <span id="odds"></span>'
      : r.model === 'uk'
      ? '<b>Buy at</b>: in the opening auction only, at most this far above the last close; an order that does not buy there is cancelled, so it never buys a dip later in the day. '
        + '<b>Stop</b>: from the price bought at; <i>trailing</i> follows the day\'s high at that distance; <i>to 0 once +x%</i> moves to the price paid once the share is up that much. '
        + '<b>Target</b>: sold if it rises that far. Whatever is still held is sold at the close, so nothing is held overnight. '
        + `<b>Costs</b>: the order's own commission and ${taxes}, already taken off; it trades in the auctions, so it pays no spread. `
        + '<b>If it buys</b>: what similar past orders made before costs, less these costs. <b>Expected</b>: that times the chance to buy. <span id="odds"></span>'
      : hint.dataset.base;
  }
  const B = r.backtest;
  // The same trades in the expected gain's terms: per trade that bought, from its buy price.
  const perTrade = B.trades ? `
    <div class="tile"><span class="k">Per trade that bought</span><span class="v">${pct(B.avgTrade, 2)}</span><span class="s">average from the buy price · ${Math.round(100 * B.trades / B.orders)}% of orders bought · ${Math.round(100 * B.winRate)}% of trades gained</span></div>` : '';
  // The nested Monte Carlo (apps/ofm_strategy mc=1): the book's next period over the simulated futures, and how
  // honest the simulation has been: how often the real period fell in its 5-95% band at the resets on the real market.
  const MC = B.mc, mcTile = MC?.next ? `
    <div class="tile"><span class="k">Next ${MC.horizon} sessions, ${MC.paths} simulated futures</span><span class="v">${pct(MC.next.p50, 1)}</span><span class="s">median · 90% between ${pct(MC.next.p5, 1)} and ${pct(MC.next.p95, 1)} · a loss in ${Math.round(100 * MC.next.pLoss)}% · before costs. Honesty: the real period fell in the 5–95% band ${Math.round(100 * MC.coverage)}% of ${MC.resets} times (90% if honest)</span></div>` : '';
  // The strategy's own edge: the gap to the opposite picks on the same list (the rest is the list's hindsight: its
  // shares are today's, so those that collapsed or were delisted are missing).
  const opp = B.opposite, edgeTile = opp ? `
    <div class="tile"><span class="k">The strategy's own edge</span><span class="v">${pct(B.annualReturn - opp.annualReturn)}</span><span class="s">a year: the backtest less what the opposite picks made on the same shares (${pct(opp.annualReturn)} a year). That part is the share list's hindsight: today's shares, without those that failed. Expect nearer the edge than the backtest.</span></div>` : '';
  // The same strategy on synthetic markets (apps/ofm_strategy --resample-runs): alternative histories drawn from the real
  // one's days in its hidden states, so the backtest is not one lucky path; and both records after the buy-backs' own round trips.
  const RS = B.resampled, net = B.afterRebuyCosts, rsTile = RS?.markets ? `
    <div class="tile"><span class="k">On ${RS.markets} synthetic markets</span><span class="v">${pct(RS.annualReturn)}</span><span class="s">a year on average · Sharpe ${RS.sharpe != null ? RS.sharpe.toFixed(2) : '–'}${RS.sharpeMin != null && RS.sharpeMax != null ? ` (from ${RS.sharpeMin.toFixed(2)} to ${RS.sharpeMax.toFixed(2)})` : ''} · worst fall ${pct(RS.maxDrawdown, 0).slice(1)}${RS.afterRebuyCosts?.sharpe != null ? ` · after the buy-backs' costs Sharpe ${RS.afterRebuyCosts.sharpe.toFixed(2)}` : ''}. Each is the real history redrawn in ${RS.block}-day blocks of real days, calm and turbulent spells as they came</span></div>` : '';
  const netTile = net?.sharpe != null && B.rebuys ? `
    <div class="tile"><span class="k">After the buy-backs' own costs</span><span class="v">${pct(net.annualReturn)}</span><span class="s">a year · Sharpe ${net.sharpe.toFixed(2)} · ${B.rebuys} buy-backs, ${B.stops} stops in the backtest</span></div>` : '';
  // What the stops learnt: each share's volatility band and buy-back distance at each reset (10%, median, 90%).
  const LN = B.learnt, x = (v) => `${v.toFixed(v < 10 ? 1 : 0)}×`, learntTile = LN && (LN.band || LN.rebuy) ? `
    <div class="tile"><span class="k">Stops learnt</span><span class="v">${LN.band ? x(LN.band[2]) : '–'}</span><span class="s">the median stop band, in daily volatilities (10–90%: ${LN.band ? `${x(LN.band[0])}–${x(LN.band[4])}` : '–'})${LN.rebuy ? ` · buy-back ${pct(LN.rebuy[2], 2).slice(1)} over the stop (10–90%: ${pct(LN.rebuy[0], 2).slice(1)}–${pct(LN.rebuy[4], 2).slice(1)})` : ''} · ${LN.fine ? 'any value' : 'from a few values'}${LN.tripCosts ? ', each buy-back paying its round trip' : ''}${LN.rebuyTrail ? ', the buy-back trailing the lowest price after the stop' : ''}</span></div>` : '';
  // The market's state now (regime.hpp): how turbulent it is, and the trades' record by turbulence.
  const RG = B.mc?.regime, rgTile = RG?.today ? `
    <div class="tile"><span class="k">The market now (${RG.states} states)</span><span class="v">${Math.round(100 * RG.today.ahead)}% turbulent</span><span class="s">ahead · now ${Math.round(100 * RG.today.turbulence)}% · its volatility ${pct(RG.today.marketVol, 0).slice(1)} a year${(RG.byTurbulence || []).length ? ' · past trades by turbulence: ' + RG.byTurbulence.map((b) => `${pct(b.avgTrade, 2)}`).join(', ') + ' (calm to turbulent)' : ''}</span></div>` : '';
  $('verdict').innerHTML = `
    <div class="tile"><span class="k">Simulated, ${B.from} – ${B.to}</span><span class="v">${pct(B.annualReturn)}</span><span class="s">a year · Sharpe ${B.sharpe.toFixed(2)} · worst fall ${pct(B.maxDrawdown, 0).slice(1)} · before costs, on today's shares (see the edge)</span></div>${rsTile}${netTile}${edgeTile}${perTrade}${learntTile}${rgTile}${mcTile}`;
  $('odds').textContent = B.trades
    ? `In the backtest ${Math.round(100 * B.trades / B.orders)}% of orders bought (the rest stayed in cash), their average was ${pct(B.avgTrade, 2)} and ${Math.round(100 * B.winRate)}% of them gained.`
    : '';
  table($('recent'), [['Day'], ['Simulated result', 'num']],
    r.recent.slice().reverse().map((d) => [[d.date], signed(d.day)]));
  drawChart(r);
}

// The chart as laid out by the model (r.chart: heights and positions as shares of the chart).
function drawChart(r) {
  const css = getComputedStyle(document.documentElement);
  const color = Object.fromEntries(SERIES.map(([name, c]) => [name, css.getPropertyValue(c).trim()]));
  const canvas = $('chart'), legend = $('legend'), C = r.chart;
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth, h = canvas.clientHeight;
  canvas.width = w * dpr, canvas.height = h * dpr;
  const ctx = canvas.getContext('2d');
  ctx.scale(dpr, dpr);
  ctx.clearRect(0, 0, w, h);
  if (!C) { legend.innerHTML = ''; return; }
  const pad = { l: 46, r: 10, t: 10, b: 24 };
  const X = (x) => pad.l + x * (w - pad.l - pad.r);
  const Y = (y) => pad.t + (1 - y) * (h - pad.t - pad.b);
  ctx.font = '11px "IBM Plex Mono", monospace';
  ctx.fillStyle = css.getPropertyValue('--muted').trim();
  ctx.strokeStyle = css.getPropertyValue('--rule').trim();
  ctx.lineWidth = 1;
  C.ticks.forEach((t) => {
    ctx.beginPath(); ctx.moveTo(pad.l, Y(t.y)); ctx.lineTo(w - pad.r, Y(t.y)); ctx.stroke();
    ctx.fillText(t.label, 4, Y(t.y) + 4);
  });
  let lastX = -Infinity;
  C.years.forEach((yr) => { if (X(yr.x) - lastX >= 60) { ctx.fillText(yr.label, X(yr.x) - 12, h - 6); lastX = X(yr.x); } });
  // The book's growth: the strategy engine names its one series after the strategy (an older scan: 'daily trades',
  // and the market beside it, not drawn).
  const series = C.series.filter((s) => color[s.name] || C.series.length === 1);
  for (const s of series) color[s.name] ||= color['daily trades'];
  // Stretches with no trade (the line flat for 15 points or more, about 30 sessions): shaded and named, so they
  // do not read as missing data. At the start the model is still learning (its first fit and calibration); later
  // it stood aside because its out-of-sample record showed no edge (14 Nov: the US, mid-2023 to early 2024).
  const flat = [];
  if (series[0]) {
    const y = series[0].y;
    let a = 0;
    for (let i = 1; i <= y.length; i++) {
      if (i < y.length && y[i] === y[i - 1]) continue;
      if (i - 1 - a >= 15) flat.push([a, i - 1]);
      a = i;
    }
    const n = y.length - 1 || 1;
    ctx.save();
    flat.forEach(([a0, b0]) => {
      const x0 = X(a0 / n), x1 = X(b0 / n);
      ctx.globalAlpha = 0.12;
      ctx.fillStyle = css.getPropertyValue('--muted').trim();
      ctx.fillRect(x0, pad.t, x1 - x0, h - pad.t - pad.b);
      ctx.globalAlpha = 1;
      const label = a0 === 0 ? 'learning' : 'no trades';
      if (x1 - x0 >= ctx.measureText(label).width + 6) ctx.fillText(label, (x0 + x1) / 2 - ctx.measureText(label).width / 2, pad.t + 12);
    });
    ctx.restore();
  }
  series.forEach((s) => {
    ctx.strokeStyle = color[s.name] || ctx.strokeStyle;
    ctx.lineWidth = 2;
    ctx.beginPath();
    s.y.forEach((y, i) => (i ? ctx.lineTo(X(i / (s.y.length - 1)), Y(y)) : ctx.moveTo(X(0), Y(y))));
    ctx.stroke();
  });
  legend.innerHTML = series.map((s) => `<span><i style="background:${color[s.name]}"></i>${s.name} ${s.final}</span>`).join('')
    + (flat.length ? '<span class="flat-key">shaded: no trades (the model stood aside: no edge in its record)</span>' : '');
}
window.addEventListener('resize', () => { if (shown) drawChart(shown); if (chartShown) drawRange(); });
// A share's chart (Orders: tap a share): its daily bars from IBKR through the bridge (prices are never
// published here: the data licence), with Bollinger bands (20 days, 2 standard deviations), the Parabolic SAR
// (Wilder: 0.02 a step, at most 0.2), the volume, and the order's buy cap and exit level.
let chartShown = null;
const esc = (t) => String(t).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
// The pop-up's top: the order's facts, why the strategy holds it (apps/ofm_strategy: the strategy's own reason,
// from the rebalance that made the list), and its expected return: before costs, what the strategy's past trades
// at the same place on the list made; its costs, applied at the end; and that times its chance to buy.
// An intraday order's sale (intraday: 1): its take-profit and stop-loss from the last close, its same-day buy-back
// after the stop (BB), else the closing auction.
function sameDaySale(o) {
  const parts = [];
  if (o.takeRel != null) parts.push(`TP ${pct(o.takeRel, 1)}`);
  if (o.stopRel != null) parts.push(`SL ${pct(o.stopRel, 1)}`);
  if (o.rebuyRel != null) parts.push(`BB ${pct(o.rebuyRel, 1)}`);
  return (parts.length ? parts.join(' · ') + ' · ' : '') + 'close';
}
function chartWhy(o) {
  const facts = [
    ['Expected after costs', signed(o.expected, 2)[0]], ['Chance to buy', o.fill != null ? `${Math.round(100 * o.fill)}%` : '–'],
    ['Buy cap', o.limit != null ? `≤ ${pct(o.limit, 1)}` : '–'], ['Sell', o.intraday ? sameDaySale(o) : o.exitAbove != null ? `${pct(o.exitAbove, 2)}, ≤ ${o.days} d` : 'when dropped'],
    ['Daily move', o.sigma ? pct(o.sigma, 1).slice(1) : '–'], ['Rank', o.rank ? `${o.rank} of ${o.of}` : '–'],
  ];
  if (o.stop != null) facts.splice(4, 0, ['Stop', `${pct(o.stop, 1)}${o.stopKind === 'psar' ? ' (PSAR)' : ''}`]);
  if (o.mc) facts.push(['Chance of a loss', `${Math.round(100 * o.mc.pLoss)}%`], ['Chance of a stop', `${Math.round(100 * o.mc.pStop)}%`]);
  // The market's state (continuous, 0% calm .. 100% turbulent): today's, and expected over the holding period; the
  // market's and the share's yearly volatility expected in it.
  if (o.state?.turbulence != null) facts.push(['Market turbulence', `${Math.round(100 * o.state.turbulence)}% now, ${Math.round(100 * o.state.ahead)}% ahead`]);
  if (o.state?.marketVol != null) facts.push(['Market volatility', `${pct(o.state.marketVol, 0).replace('+', '')} a year`]);
  if (o.state?.shareVol != null) facts.push(['Its volatility', `${pct(o.state.shareVol, 0).replace('+', '')} a year`]);
  const money = o.gross == null ? ''
    : `<p class="split">Expected before costs <b>${pct(o.gross, 2)}</b>: ${o.mc ? `the mean over the simulated futures of the next ${o.mc.horizon} sessions (90% of them between ${pct(o.mc.p5, 1)} and ${pct(o.mc.p95, 1)}), its stop and buy-back included` : `what the strategy's past trades at rank ${o.rank} made, held about ${Math.round(o.holdDays || 0)} sessions`}. `
      + `Its costs, <b>${pct(o.cost, 2)}</b>, come off at the end: <b>${pct(o.ifFilled, 2)}</b> if it buys${o.fill != null ? `, ${signed(o.expected, 2)[0]} with its ${Math.round(100 * o.fill)}% chance to buy` : ''}.`
      + `${o.held ? " The strategy's book holds it already: the bridge buys it only if the account does not." : ''}</p>`
      + (o.stopKind === 'psar' ? `<p class="split"><b>Stop</b>: a Parabolic SAR stop at IBKR, now ${pct(-o.stop, 1).slice(1)} under the last close; it starts under the lows before the buy and rises each day with the price. ${o.rebuy ? 'After a stop the share is bought back once its SAR turns up again, while the strategy still wants it.' : 'After a stop it is not bought back.'}</p>` : '');
  $('chart-dialog-why').innerHTML = `<div class="facts">${facts.map(([k, v]) => `<div><span>${k}</span><b>${v}</b></div>`).join('')}</div>`
    + (o.reason ? `<strong>Why it is on the list</strong><p class="split">${esc(o.reason)}</p>` : '') + money;
}
function openChart(o, source) {
  const dlg = $('chart-dialog');
  $('chart-dialog-title').textContent = o.ticker;
  $('chart-dialog-profile').textContent = '', $('chart-dialog-name').textContent = '', $('chart-dialog-about').hidden = true;
  chartWhy(o);
  $('chart-dialog-note').textContent = 'Loading its daily bars from your bridge…';
  $('ohlc-legend').innerHTML = '';
  chartShown = null;
  const cv = $('ohlc');
  cv.getContext('2d').clearRect(0, 0, cv.width, cv.height);
  if (typeof dlg.showModal === 'function') dlg.showModal(); else dlg.setAttribute('open', '');
  if (source === 'FOREX') { $('chart-dialog-note').textContent = 'Currency pairs are research only: the bridge keeps no bars for them.'; return; }
  bridge(`/chart?market=${encodeURIComponent(source)}&ticker=${encodeURIComponent(o.ticker)}&days=520`)
    .then((j) => {
      if (!j.bars?.length) throw new Error(j.error || 'no bars');
      $('chart-dialog-note').textContent = `${j.bars.length} daily bars to ${j.bars[j.bars.length - 1].d}${source === 'UK' ? ' (pence)' : ''}`;
      // IBKR's bars can switch between pence and pounds for a while (a GBX/GBP quote): such a stretch drawn at
      // a hundredth of the price leaves the chart empty. Each bar put in the units of the latest (the order's).
      const ref = j.bars[j.bars.length - 1].c;
      let rescaled = 0;
      if (ref > 0) j.bars = j.bars.map((b) => {
        const r = b.c / ref, k = r > 30 && r < 300 ? 0.01 : r < 1 / 30 && r > 1 / 300 ? 100 : 1;
        if (k === 1) return b;
        rescaled += 1;
        return { ...b, o: b.o * k, h: b.h * k, l: b.l * k, c: b.c * k };
      });
      if (rescaled) $('chart-dialog-note').textContent += ` · ${rescaled} bar${rescaled === 1 ? '' : 's'} quoted in ${ref < j.bars[0].c ? 'pounds' : 'pence'} by IBKR put in the same units`;
      const pf = j.profile || {};
      $('chart-dialog-name').textContent = pf.name || '';
      const cur = { UK: '£', US: '$', APAC: 'A$' }[source] || '€';
      const big = (v) => (v >= 1e12 ? `${(v / 1e12).toFixed(1)}tn` : v >= 1e9 ? `${(v / 1e9).toFixed(1)}bn` : v >= 1e6 ? `${(v / 1e6).toFixed(0)}m` : `${Math.round(v)}`);
      $('chart-dialog-profile').textContent = [pf.exchange, pf.sector, pf.industry, pf.marketCap ? `market value ${cur}${big(pf.marketCap)}` : '',
        pf.pe ? `P/E ${pf.pe.toFixed(1)}` : '', pf.dividendYield ? `dividend ${(pf.dividendYield > 1 ? pf.dividendYield : 100 * pf.dividendYield).toFixed(1)}%` : ''].filter(Boolean).join(' · ');
      if (pf.description) $('chart-dialog-about').textContent = pf.description, $('chart-dialog-about').hidden = false;
      chartShown = [j.bars, o];
      drawRange();
    })
    .catch((e) => {
      $('chart-dialog-note').textContent = /key|401|Failed to fetch|NetworkError|Load failed/i.test(String(e.message))
        ? 'Connect your bridge under Broker (its address and key) to see this chart: the prices come from your IBKR account.'
        : `No chart: ${e.message}.`;
    });
}
// The chart's range (3M, 6M, 1Y, 2Y: the last that many sessions of the bars the bridge sent), kept in this browser.
let chartRange = null;
function drawRange() {
  chartRange ??= Number(stored('chartRange', '252')) || 252;  // read once, on the first chart (stored is defined later in this file)
  const buttons = [...document.querySelectorAll('#chart-range button')], len = chartShown ? chartShown[0].length : Infinity;
  // A range longer than the bars the bridge has would draw the same bars as a shorter one: the first range that
  // shows them all stays, the longer ones are off (and the chosen range, if longer, falls back to it).
  const all = buttons.find((b) => Number(b.dataset.n) >= len);
  for (const b of buttons) {
    const n = Number(b.dataset.n), off = all ? n > Number(all.dataset.n) : false;
    b.disabled = off;
    b.title = off ? `Only ${len} sessions of bars for this share` : '';
  }
  const shown = all && chartRange > Number(all.dataset.n) ? Number(all.dataset.n) : chartRange;
  for (const b of buttons) b.setAttribute('aria-pressed', String(Number(b.dataset.n) === shown));
  if (!chartShown) return;
  const [bars, o] = chartShown;
  drawOHLC(bars, o, shown);  // all the bars (the indicators need the ones before), the last `shown` drawn
  $('chart-range-note').textContent = len < shown ? `all ${len} sessions the bridge has` : `the last ${Math.min(shown, len)} of ${len} sessions`;
}
for (const b of document.querySelectorAll('#chart-range button')) b.addEventListener('click', () => { chartRange = Number(b.dataset.n); store('chartRange', String(chartRange)); drawRange(); });
$('chart-dialog-close').addEventListener('click', () => { const d = $('chart-dialog'); if (d.close) d.close(); else d.removeAttribute('open'); chartShown = null; });
$('chart-dialog').addEventListener('click', (e) => { if (e.target === e.currentTarget && e.currentTarget.close) { e.currentTarget.close(); chartShown = null; } });  // a tap outside
function indicators(bars) {
  const n = bars.length, bb = new Array(n).fill(null), sar = new Array(n).fill(null);
  for (let i = 19; i < n; i++) {  // Bollinger: 20 closes, 2 standard deviations
    let s = 0, s2 = 0;
    for (let k = i - 19; k <= i; k++) s += bars[k].c, s2 += bars[k].c * bars[k].c;
    const m = s / 20, sd = Math.sqrt(Math.max(0, s2 / 20 - m * m));
    bb[i] = { m, up: m + 2 * sd, lo: m - 2 * sd };
  }
  if (n >= 3) {  // Parabolic SAR (Wilder 1978), both ways
    let up = bars[1].c >= bars[0].c, af = 0.02;
    let ep = up ? Math.max(bars[0].h, bars[1].h) : Math.min(bars[0].l, bars[1].l);
    let s = up ? Math.min(bars[0].l, bars[1].l) : Math.max(bars[0].h, bars[1].h);
    sar[1] = { v: s, up };
    for (let i = 2; i < n; i++) {
      s += af * (ep - s);
      const b = bars[i];
      if (up) {
        s = Math.min(s, bars[i - 1].l, bars[i - 2].l);
        if (b.l < s) { up = false; s = ep; ep = b.l; af = 0.02; } else if (b.h > ep) { ep = b.h; af = Math.min(0.2, af + 0.02); }
      } else {
        s = Math.max(s, bars[i - 1].h, bars[i - 2].h);
        if (b.h > s) { up = true; s = ep; ep = b.h; af = 0.02; } else if (b.l < ep) { ep = b.l; af = Math.min(0.2, af + 0.02); }
      }
      sar[i] = { v: s, up };
    }
  }
  return { bb, sar };
}
function drawOHLC(bars, o, n) {
  const css = getComputedStyle(document.documentElement), col = (v) => css.getPropertyValue(v).trim();
  const canvas = $('ohlc'), dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth, h = canvas.clientHeight;
  canvas.width = w * dpr, canvas.height = h * dpr;
  const ctx = canvas.getContext('2d');
  ctx.scale(dpr, dpr);
  ctx.clearRect(0, 0, w, h);
  const { bb, sar } = indicators(bars);
  const show = Math.min(bars.length, n || (w < 500 ? 60 : 90)), from = bars.length - show;
  const last = bars[bars.length - 1].c;
  const cap = o.limit != null && o.limit < 1 ? last * (1 + o.limit) : null;  // the order's limit, from the last close
  const exit = o.exitAbove != null ? last * (1 + o.exitAbove) : null;
  const stopAt = o.stop != null ? last * (1 + o.stop) : null;  // the order's stop (the PSAR's level), from the last close
  let lo = Infinity, hi = -Infinity, vmax = 0;
  for (let i = from; i < bars.length; i++) {
    const b = bars[i];
    lo = Math.min(lo, b.l, bb[i]?.lo ?? Infinity, sar[i]?.v ?? Infinity), hi = Math.max(hi, b.h, bb[i]?.up ?? -Infinity, sar[i]?.v ?? -Infinity), vmax = Math.max(vmax, b.v);
  }
  for (const x of [cap, exit, stopAt]) if (x != null) lo = Math.min(lo, x), hi = Math.max(hi, x);
  const pad = { l: 8, r: 54, t: 8, b: 20 }, volH = (h - pad.t - pad.b) * 0.2, priceH = h - pad.t - pad.b - volH - 6;
  const span = hi - lo || 1;
  const Y = (p) => pad.t + (hi - p) / span * priceH, step = (w - pad.l - pad.r) / show, X = (i) => pad.l + (i - from + 0.5) * step;
  ctx.font = '11px "IBM Plex Mono", monospace';
  ctx.strokeStyle = col('--rule'), ctx.fillStyle = col('--muted'), ctx.lineWidth = 1;
  for (let k = 0; k <= 4; k++) {  // the price grid, its labels on the right
    const p = lo + span * k / 4, y = Y(p);
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
    ctx.fillText(p >= 100 ? p.toFixed(0) : p.toFixed(2), w - pad.r + 4, y + 4);
  }
  let lastMonth = '';
  const quarters = show > 140;  // a long range: a label a quarter (the year at January), else every month
  for (let i = from; i < bars.length; i++) {  // the months along the bottom
    const mth = bars[i].d.slice(0, 7), m = Number(mth.slice(5));
    if (mth !== lastMonth) {
      if (lastMonth && (!quarters || (m - 1) % 3 === 0)) {
        const t = quarters && m === 1 ? mth.slice(0, 4) : new Date(`${bars[i].d}T12:00:00Z`).toLocaleDateString('en-GB', { month: 'short' });
        ctx.fillText(t, X(i) - 10, h - 5);
      }
      lastMonth = mth;
    }
  }
  const band = (key, dash) => {  // a Bollinger line
    ctx.beginPath(); ctx.setLineDash(dash); ctx.strokeStyle = col('--accent'); ctx.lineWidth = 1.2;
    let on = false;
    for (let i = from; i < bars.length; i++) { if (!bb[i]) continue; const y = Y(bb[i][key]); if (on) ctx.lineTo(X(i), y); else ctx.moveTo(X(i), y), on = true; }
    ctx.stroke(); ctx.setLineDash([]);
  };
  ctx.globalAlpha = 0.08; ctx.fillStyle = col('--accent'); ctx.beginPath();  // the band between them, shaded
  let started = false;
  for (let i = from; i < bars.length; i++) if (bb[i]) { if (started) ctx.lineTo(X(i), Y(bb[i].up)); else ctx.moveTo(X(i), Y(bb[i].up)), started = true; }
  for (let i = bars.length - 1; i >= from; i--) if (bb[i]) ctx.lineTo(X(i), Y(bb[i].lo));
  ctx.fill(); ctx.globalAlpha = 1;
  band('up', []), band('lo', []), band('m', [4, 3]);
  const vTop = pad.t + priceH + 6;
  const thin = step < 2.5;  // too many sessions for candles: the close as a line
  if (thin) {
    ctx.strokeStyle = col('--ink'); ctx.lineWidth = 1.2; ctx.beginPath();
    for (let i = from; i < bars.length; i++) { if (i === from) ctx.moveTo(X(i), Y(bars[i].c)); else ctx.lineTo(X(i), Y(bars[i].c)); }
    ctx.stroke();
  }
  for (let i = from; i < bars.length; i++) {  // the candles and the volume
    const b = bars[i], x = X(i), upDay = b.c >= b.o, c = upDay ? col('--good') : col('--bad');
    ctx.strokeStyle = c; ctx.fillStyle = c; ctx.lineWidth = 1;
    const bw = Math.max(1, step * 0.6);
    if (!thin) {
      ctx.beginPath(); ctx.moveTo(x, Y(b.h)); ctx.lineTo(x, Y(b.l)); ctx.stroke();
      const y0 = Y(Math.max(b.o, b.c)), y1 = Y(Math.min(b.o, b.c));
      ctx.fillRect(x - bw / 2, y0, bw, Math.max(1, y1 - y0));
    }
    if (vmax > 0) { ctx.globalAlpha = 0.45; ctx.fillRect(x - bw / 2, vTop + volH * (1 - b.v / vmax), bw, volH * b.v / vmax); ctx.globalAlpha = 1; }
  }
  ctx.fillStyle = col('--hedged');  // the PSAR's dots
  for (let i = from; i < bars.length; i++) if (sar[i]) { ctx.beginPath(); ctx.arc(X(i), Y(sar[i].v), thin ? 1 : Math.max(1.5, Math.min(2.5, step * 0.18)), 0, 2 * Math.PI); ctx.fill(); }
  const level = (p, c, label, left) => {  // the order's levels, dashed, labelled at either end (they are often close)
    if (p == null) return;
    ctx.setLineDash([6, 4]); ctx.strokeStyle = c; ctx.lineWidth = 1.5;
    ctx.beginPath(); ctx.moveTo(pad.l, Y(p)); ctx.lineTo(w - pad.r, Y(p)); ctx.stroke(); ctx.setLineDash([]);
    ctx.fillStyle = c; ctx.fillText(label, left ? pad.l + 4 : w - pad.r - ctx.measureText(label).width - 4, Y(p) - 4);
  };
  level(cap, col('--ink'), 'buy cap', true);
  level(exit, col('--good'), 'exit', false);
  level(stopAt, col('--bad'), 'stop', false);
  const legendKey = (c, t) => `<span><i style="background:${c}"></i>${t}</span>`;
  $('ohlc-legend').innerHTML = legendKey(col('--accent'), 'Bollinger 20, 2') + legendKey(col('--hedged'), 'PSAR') + (cap != null ? legendKey(col('--ink'), 'buy cap') : '')
    + (exit != null ? legendKey(col('--good'), 'exit') : '') + (stopAt != null ? legendKey(col('--bad'), 'stop') : '');
}
// The sections, one at a time (the menu; #orders, #results, ... in the address, remembered).
const VIEWS = ['orders', 'backtest', 'about'];
function showView(v) {
  // the account, its trading and its history are the trading desk's (desk.html)
  if (['portfolio', 'broker', 'results'].includes(v)) { location.href = `desk.html#${v === 'results' ? 'history' : 'today'}`; return; }
  if (v === 'lab') { location.href = `lab.html?market=${market}`; return; }  // the Lab is its own page
  if (!VIEWS.includes(v)) v = 'orders';
  // The market buttons only where a section shows one market: in the header for the market's sections, beside the
  // account's orders (its positions are every market's), none for About.
  const sw = document.querySelector('.market-switch');
  if (sw) {
    $('header-market-slot').after(sw);
    sw.hidden = v === 'about';
  }
  const item = document.querySelector(`.views button[data-view="${v}"] b`);
  if (item) $('menu-current').textContent = item.textContent;
  menuOpen(false);
  for (const w of VIEWS) $(`view-${w}`).hidden = w !== v;
  for (const b of document.querySelectorAll('.views button')) b.toggleAttribute('aria-current', b.dataset.view === v);
  try { localStorage.setItem('view', v); } catch { /* no storage */ }
  if (location.hash !== `#${v}`) history.replaceState(null, '', `${location.pathname}${location.search}#${v}`);
  if (v === 'backtest' && shown) drawChart(shown);  // a hidden canvas has no width
}
for (const b of document.querySelectorAll('.views button')) b.addEventListener('click', () => showView(b.dataset.view));
// The section menu: opened by its button, closed by a choice, a click elsewhere or Escape.
function menuOpen(on) {
  $('menu-list').hidden = !on;
  $('menu-toggle').setAttribute('aria-expanded', on ? 'true' : 'false');
}
$('menu-toggle').addEventListener('click', (e) => { e.stopPropagation(); menuOpen($('menu-list').hidden); });
document.addEventListener('click', (e) => { if (!e.target.closest('.menu')) menuOpen(false); });
document.addEventListener('keydown', (e) => { if (e.key === 'Escape') menuOpen(false); });
document.addEventListener('click', (e) => { const a = e.target.closest('[data-go]'); if (a) { e.preventDefault(); showView(a.dataset.go); } });

const MARKETS = { uk: 'UK', eu: 'EU', us: 'US', apac: 'APAC', index: 'INDEX', forex: 'FOREX' };
let market = 'uk';
try { market = new URLSearchParams(location.search).get('market') || localStorage.getItem('market') || 'uk'; } catch { /* no storage */ }
if (!MARKETS[market]) market = 'uk';
function showMarket(m) {
  market = m;
  try { localStorage.setItem('market', m); } catch { /* no storage */ }
  for (const b of document.querySelectorAll('.market-switch button')) b.setAttribute('aria-selected', String(b.dataset.market === m));
  const name = MARKETS[m];
  $('asof').textContent = `Loading the latest ${name} scan…`;
  $('plan').innerHTML = '', $('verdict').innerHTML = '', $('recent').innerHTML = '', $('legend').innerHTML = '';
  $('broker-note').hidden = true;
  fetch(`data/${m}.json`, { cache: 'no-cache' })
    .then((res) => (res.ok ? res.json() : Promise.reject(new Error(`HTTP ${res.status}`))))
    .then((r) => { if (market === m) render(r, name); })
    .catch(() => { if (market === m) $('asof').textContent = `No ${name} scan has been published yet; it appears after the next scheduled run.`; });
  sideBySide(m);
}
// The market's strategy (data/strategies.json, from config/markets.json): its backtest and its record since
// tracking began.
function sideBySide(m) {
  const el = $('sidebyside');
  el.replaceChildren();
  const get = (f) => fetch(`data/${f}`, { cache: 'no-cache' }).then((res) => (res.ok ? res.json() : null)).catch(() => null);
  get('strategies.json').then(async (idx) => {
    const list = idx?.markets?.[m] || [];
    if (!list.length) { table(el, [['Strategy']], [{ gap: 'no strategy published yet' }]); return; }
    const liveTrack = m === 'uk' ? 'track.json' : `track-${m}.json`;
    const rows = await Promise.all(list.map(async (s) => {
      const live = s.role === 'live';
      const [r, t] = await Promise.all([get(live ? `${m}.json` : `${m}-${s.name}.json`), get(live ? liveTrack : `track-${m}-${s.name}.json`)]);
      return { s, r, t };
    }));
    const since = rows.map((x) => x.t?.days?.[0]?.date).filter(Boolean).sort().pop();  // the days all have
    const record = (t) => {
      const d = (t?.days || []).filter((x) => !since || x.date >= since).map((x) => x.day ?? 0);
      return d.length ? [d.reduce((w, x) => w * (1 + x), 1) - 1, d.length] : [null, 0];
    };
    if (market !== m) return;
    // The backtest (before costs) as the strategy engine reports it: a year's return, the Sharpe ratio, the worst
    // fall, the average trade and how long it was held; the book; and the tracked days.
    table(el, [['Strategy'], ['Backtest a year', 'num'], ['Sharpe', 'num'], ['Worst fall', 'num'], ['Per trade', 'num opt'], ['Held', 'num opt'], ['Book', 'num'], ['Tracked', 'num']],
      rows.map(({ s, r, t }) => {
        const B = r?.backtest || {};
        const [rec, n] = record(t);
        const bu = r?.budget;
        return [[`${s.strategy || s.name}${s.role === 'live' ? ' (live)' : ''}`], r ? signed(B.annualReturn, 1) : ['–', 'num'], [B.sharpe != null ? B.sharpe.toFixed(2) : '–', 'num'],
          [B.maxDrawdown != null ? pct(B.maxDrawdown, 0).slice(1) : '–', 'num'], B.avgTrade != null ? [signed(B.avgTrade, 2)[0], `${signed(B.avgTrade, 2)[1]} opt`] : ['–', 'num opt'],
          [B.holdDays ? `${Math.round(B.holdDays)} d` : '–', 'num opt'], [bu?.trades ? `${bu.trades} × ${Math.round(bu.amount).toLocaleString('en-GB')}` : r?.slots ? `${r.slots}` : '–', 'num'],
          n ? [`${pct(rec, 2)} over ${n} day${n === 1 ? '' : 's'}`, `num ${rec >= 0 ? 'pos' : 'neg'}`] : ['from the first day with orders', 'num']];
      }));
  });
}
for (const b of document.querySelectorAll('.market-switch button')) b.addEventListener('click', () => showMarket(b.dataset.market));
showMarket(market);

let firstView = location.hash.slice(1);
try { firstView = firstView || localStorage.getItem('view') || 'orders'; } catch { /* no storage */ }
if (['portfolio', 'broker', 'results'].includes(firstView) && !location.hash) firstView = 'orders';  // a remembered old section
showView(firstView);
