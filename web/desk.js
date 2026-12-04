// The trading desk: the IBKR account, each market's session and day, and the next session's trades. Its data is the
// bridge's records in svr-net/eod (bridge/cloud/: the account, each market's day, the runs and the history), published
// with the page (store/, eod.js): no key in the browser. The next session's trades and their chances come from the
// page's published results (data/<market>.json, no prices); the positions held under their bracket from the bridge's state.
import { eodJson, eodLines, runs, ago, pill } from './eod.js?v=4';
const $ = (id) => document.getElementById(id);
const MARKETS = ['UK', 'EU', 'US', 'APAC', 'INDEX'];
// Each market's regular session in its own time zone (the bridge trades the opening and the closing auction).
const SESSIONS = {
  UK: ['Europe/London', '08:00', '16:30', 'London'],
  EU: ['Europe/Paris', '09:00', '17:30', 'Amsterdam · Xetra'],
  US: ['America/New_York', '09:30', '16:00', 'New York'],
  APAC: ['Australia/Sydney', '10:00', '16:00', 'Sydney · Singapore'],
  INDEX: ['Europe/Berlin', '09:00', '17:30', 'Xetra ETFs'],
};
const stored = (k, d = '') => { try { return localStorage.getItem(k) || d; } catch { return d; } };
const store = (k, v) => { try { localStorage.setItem(k, v); } catch { /* not kept */ } };
const marketDay = (m) => new Intl.DateTimeFormat('en-CA', { timeZone: SESSIONS[m][0] }).format(new Date());

const state = { market: stored('deskMarket', 'UK'), runs: null, portfolio: null, watch: null, trades: {}, next: {}, holds: {}, charts: {}, chart: null };
if (!MARKETS.includes(state.market)) state.market = 'UK';

// ---- small helpers
const el = (tag, text, cls) => { const e = document.createElement(tag); if (text != null) e.textContent = text; if (cls) e.className = cls; return e; };
const num = (x, d = 2) => (x == null || Number.isNaN(+x) ? '–' : (+x).toLocaleString('en-GB', { minimumFractionDigits: d, maximumFractionDigits: d }));
const pct = (x, d = 1) => (x == null ? '–' : `${x >= 0 ? '+' : ''}${(100 * x).toFixed(d)}%`);
const signed = (x, d = 2) => (x == null ? '–' : `${x >= 0 ? '+' : ''}${num(x, d)}`);
const tone = (x) => (x > 0 ? 'pos' : x < 0 ? 'neg' : '');
function table(t, head, rows, empty) {
  t.replaceChildren();
  const th = t.createTHead().insertRow();
  for (const [h, c] of head) th.append(el('th', h, c || ''));
  const tb = t.createTBody();
  if (!rows.length) { const r = tb.insertRow(); const c = r.insertCell(); c.colSpan = head.length; c.className = 'muted'; c.textContent = empty; return; }
  for (const row of rows) {
    const r = tb.insertRow();
    for (const [v, c, onClick] of row) {
      const td = r.insertCell();
      if (v instanceof Node) td.append(v); else td.textContent = v;
      if (c) td.className = c;
      if (onClick) { td.classList.add('link'); td.addEventListener('click', onClick); }
    }
  }
}
function log(text, ok) {
  const li = el('li', `${new Date().toLocaleTimeString('en-GB')}  ${text}`, ok === true ? 'ok' : ok === false ? 'bad' : '');
  $('log').prepend(li);
}

// ---- the markets' clocks
function session(m, now = new Date()) {
  const [zone, open, close] = SESSIONS[m];
  const parts = Object.fromEntries(new Intl.DateTimeFormat('en-GB', { timeZone: zone, weekday: 'short', hour: '2-digit', minute: '2-digit', hourCycle: 'h23' })
    .formatToParts(now).map((p) => [p.type, p.value]));
  const mins = (+parts.hour) * 60 + (+parts.minute);
  const at = (s) => { const [h, mi] = s.split(':').map(Number); return h * 60 + mi; };
  const weekday = !['Sat', 'Sun'].includes(parts.weekday);
  const o = at(open), c = at(close);
  const isOpen = weekday && mins >= o && mins < c;
  const span = (x) => (x >= 60 ? `${Math.floor(x / 60)} h ${x % 60} min` : `${x} min`);
  const note = isOpen ? `closes in ${span(c - mins)}` : weekday && mins < o ? `opens in ${span(o - mins)}` : 'opens next trading day';
  return { time: `${parts.hour}:${parts.minute}`, isOpen, note };
}
function dayOf(m) {
  const t = state.trades[m];
  const rows = t && Array.isArray(t.shares) ? t.shares : [];
  let pnl = 0, cur = '', bought = 0, held = 0;
  for (const r of rows) { pnl += (r.pnl || 0) + (r.open || 0); cur = cur || r.currency || ''; if (r.bought > 0) bought += 1; if (r.held > 0) held += 1; }
  const n = (state.next[m]?.orders || []).length;
  return { pnl, cur, bought, held, n, known: Boolean(t) };
}
function renderMarkets() {
  const box = $('markets');
  if (!box.children.length) {
    for (const m of MARKETS) {
      const b = el('button', null, 'mkt');
      b.type = 'button';
      b.dataset.m = m;
      b.addEventListener('click', () => { state.market = m; store('deskMarket', m); renderMarkets(); renderMarket(); refreshTrades(m); });
      box.append(b);
    }
  }
  for (const b of box.children) {
    const m = b.dataset.m, s = session(m), d = dayOf(m);
    b.setAttribute('aria-pressed', String(m === state.market));
    b.replaceChildren(
      Object.assign(el('div', null, 'row'), {}),
      el('div', SESSIONS[m][3], 'clock'),
      Object.assign(el('div', null, 'row'), {}),
      el('div', d.known ? `${d.bought} bought today · ${d.held} held · ${d.n} next` : `${d.n} next session`, 'day'),
    );
    b.children[0].append(el('span', m, 'name'), el('span', s.time, 'clock'));
    b.children[2].append(el('span', s.isOpen ? 'open' : 'closed', `sess ${s.isOpen ? 'open' : 'closed'}`), el('span', d.known && (d.bought || d.held) ? `${signed(d.pnl)} ${d.cur}` : s.note, `pnl ${tone(d.pnl)}`));
    b.title = s.note;
  }
}

// ---- the account
function renderAccount() {
  const box = $('account');
  box.replaceChildren();
  const acct = state.portfolio?.account || {};
  // the profits are IBKR's ledger totals in the base currency ($LEDGER-UnrealizedPnL:BASE); the others in the account's currency
  const pick = (k) => (/PnL/.test(k) && Object.entries(acct).find(([key]) => key === `$LEDGER-${k}:BASE`))
    || Object.entries(acct).find(([key]) => key.startsWith(`${k}:`) && !key.endsWith(':BASE')) || Object.entries(acct).find(([key]) => key === k || key.startsWith(`${k}:`));
  const tiles = [['NetLiquidation', 'Net liquidation'], ['TotalCashValue', 'Cash'], ['GrossPositionValue', 'In positions'], ['UnrealizedPnL', 'Open profit'], ['RealizedPnL', 'Realised today'], ['BuyingPower', 'Buying power']];
  for (const [k, label] of tiles) {
    const hit = pick(k);
    const t = el('div', null, 'tile');
    const v = hit ? +hit[1] : null;
    const cur = hit && hit[0].includes(':') ? hit[0].split(':')[1] : '';
    const base = Object.keys(acct).find((key) => key.startsWith('NetLiquidation:') && !key.endsWith(':BASE'))?.split(':')[1] || '';
    t.append(el('span', label, 'k'), el('span', hit ? num(v) : '–', `v ${/PnL/.test(k) ? tone(v) : ''}`), el('span', cur === 'BASE' ? base : cur, 's'));
    box.append(t);
  }
}
function renderPositions() {
  const p = state.portfolio;
  const rows = (p?.positions || []).slice().sort((a, b) => (b.unrealized || 0) - (a.unrealized || 0));
  table($('positions'), [['Share'], ['Exch.'], ['Shares', 'num'], ['Avg cost', 'num'], ['Price', 'num'], ['Value', 'num'], ['Open P&L', 'num']],
    rows.map((r) => {
      const cost = r.avgCost * r.qty, ret = cost ? r.unrealized / Math.abs(cost) : null;
      return [[r.symbol, '', () => openChart(marketOfPosition(r), r.symbol, null)], [r.exchange || ''], [num(r.qty, 0), 'num'], [num(r.avgCost, 3), 'num'], [num(r.price, 3), 'num'],
        [`${num(r.value)} ${r.currency}`, 'num'], [`${signed(r.unrealized)} (${pct(ret)})`, `num ${tone(r.unrealized)}`]];
    }), p ? 'No positions: everything is in cash.' : 'Reading the account…');
  $('pos-note').textContent = p ? `${rows.length} position${rows.length === 1 ? '' : 's'} in all markets${p.age != null && !Number.isNaN(p.age) ? ` · read ${p.age < 120 ? `${p.age} s` : `${Math.round(p.age / 60)} min`} ago` : ''}` : '';
}
function renderAlerts() {
  const w = state.watch, box = $('alerts');
  const items = w && Array.isArray(w.items) ? w.items : [];
  box.hidden = !(w && w.ok === false && items.length);
  box.replaceChildren(el('b', 'Unexpected at Interactive Brokers'), ...items.map((x) => el('div', x)));
}
function renderConn() {
  pill($('conn'), state.runs, state.runsWhy);
  if (state.usage) $('conn').title = `GitHub Actions: ${state.usage.minutes} minutes since ${state.usage.since} (the IBKR gateway's runs; free for a public repository)`;
}

// ---- the selected market: today and the next session
function renderMarket() {
  const m = state.market;
  $('mkt-title').textContent = `${m} · ${SESSIONS[m][3]}`;
  // the market's last run
  const lastRun = (state.runs || []).find((r) => r.market === m);
  $('mkt-note').textContent = lastRun ? `last run: ${lastRun.step} ${ago(lastRun.at)}${lastRun.ok ? '' : ' (failed)'}` : '';
  const t = state.trades[m];
  table($('today'), [['Share'], ['State'], ['Bought', 'num'], ['Sold', 'num'], ['Held', 'num'], ['P&L', 'num']],
    (t?.shares || []).map((r) => {
      const pnl = (r.pnl || 0) + (r.open || 0);
      return [[r.ticker, '', () => openChart([m], r.ticker, null)], [r.state || ''], [r.bought ? `${num(r.bought, 0)} @ ${num(r.buy, 3)}` : '–', 'num'],
        [r.sold ? `${num(r.sold, 0)} @ ${num(r.sell, 3)}` : '–', 'num'], [r.held ? num(r.held, 0) : '–', 'num'], [r.bought || r.held ? `${signed(pnl)} ${r.currency || ''}` : '–', `num ${tone(pnl)}`]];
    }), t ? (t.error || 'Nothing traded today.') : 'Reading today…');
  const nx = state.next[m];
  $('next-note').textContent = nx ? `After the close of ${nx.asOf || '?'}, ranked by the expected return after costs; P(net gain) is each order's chance, calibrated on the model's earlier orders. Once bought, its take-profit and stop work at IBKR until one sells it or the close of its last session does.` : 'Loading…';
  renderHeld();
  const bar = (p) => { const s = el('span', null, 'prob'); const b = el('span', null, 'bar'); const i = el('i'); i.style.width = `${Math.round(100 * (p || 0))}%`; b.append(i); s.append(b, el('span', p == null ? '–' : `${Math.round(100 * p)}%`)); return s; };
  table($('next'), [['Share'], ['Buy', 'num'], ['Take-profit', 'num'], ['Stop-loss', 'num'], ['Held up to', 'num'], ['P(net gain)'], ['Expected', 'num']],
    (nx?.orders || []).map((o) => [[o.ticker, '', () => openChart([m], o.ticker, o)],
      [`${o.limit == null ? 'open' : pct(o.limit, 1)} ${o.entryDay ? 'all day' : 'auction'}`, 'num'], [o.takeRel == null ? 'none' : pct(o.takeRel, 1), 'num pos'],
      [o.stopRel == null ? 'none' : pct(o.stopRel, 1), 'num neg'], [o.days > 1 ? `${o.days} sessions` : 'the day', 'num'], [bar(o.probs?.final)], [pct(o.expected, 2), `num ${tone(o.expected)}`]]),
    nx ? 'No trade for the next session: none expected to gain after its costs.' : 'Loading…');
}

// ---- the selected market's positions held under their bracket (the bridge's hold book, holds-<M>.json in
// bridge/state.json): bought, its take-profit and stop working at IBKR (the 5-minute checks keep them), sold by one of
// them or at the close of its last session
function renderHeld() {
  const m = state.market, hb = state.holds[m];
  const held = Object.fromEntries((state.portfolio?.positions || []).map((p) => [p.symbol.replace(' ', '.'), p]));
  const rows = Object.entries(hb?.positions || {}).map(([t, p]) => {
    const h = held[t], px = h ? h.price : null, ret = px && p.entry ? px / p.entry - 1 : null;
    const days = p.days || 1, closes = p.closes || 0;
    const lv = px ? { takeRel: p.bracketTake ? p.bracketTake / px - 1 : null, stopRel: p.bracketStop ? p.bracketStop / px - 1 : null } : null;
    return [[t, '', () => openChart([m], t, lv)], [num(p.qty, 0), 'num'], [p.since || '', ''], [num(p.entry, 3), 'num'], [px == null ? '–' : num(px, 3), 'num'],
      [p.bracketTake ? num(p.bracketTake, 3) : '–', 'num pos'], [p.bracketStop ? num(p.bracketStop, 3) : '–', 'num neg'],
      [`${Math.min(closes + 1, days)} of ${days}`, 'num'], [h ? `${signed(h.unrealized)} (${pct(ret)})` : '–', `num ${h ? tone(h.unrealized) : ''}`]];
  });
  table($('held'), [['Share'], ['Shares', 'num'], ['Bought'], ['Paid', 'num'], ['Price', 'num'], ['Take-profit', 'num'], ['Stop', 'num'], ['Session', 'num'], ['Open P&L', 'num']],
    rows, hb ? 'Nothing held over the night in this market.' : 'No held positions read yet.');
  $('held-note').textContent = rows.length ? 'Each sells at its take-profit, its stop, or the close of its last session; the bridge checks every 5 minutes that both orders are working.' : '';
}

async function refreshHolds() {
  try {
    const st = await eodJson('bridge/state.json');
    for (const m of MARKETS) {
      const f = st?.files?.[`holds-${m}.json`];
      state.holds[m] = f ? JSON.parse(f) : null;
    }
  } catch { /* kept as it was */ }
  renderHeld();
}
// ---- the chart: a desk share's last 90 daily bars as moves from its last close (store/charts/<MARKET>.json: the
// page publishes no prices), its order's or position's levels on it the same way
function marketOfPosition(p) {
  if (p.currency === 'GBP') return ['UK'];
  if (p.currency === 'USD') return ['US'];
  if (p.currency === 'AUD' || p.currency === 'SGD') return ['APAC'];
  return ['EU', 'INDEX'];
}
async function chartsOf(m) {
  if (!(m in state.charts)) { try { state.charts[m] = (await eodJson(`charts/${m}.json`)) || {}; } catch { state.charts[m] = {}; } }
  return state.charts[m];
}
// ---- the parameters of the selected share, beside its chart: its trade as the model learnt it (the next session's
// order, from the page's data/<market>.json) or as it is held (the bridge's hold book), the 5-minute rule the scan
// learnt for the market, and every parameter the model ran with there (no prices: levels as moves from the close)
const PARAMS = {
  hold: 'Held at most (sessions)', minvalue: 'Least traded value a day', mcesl: 'Tail penalty (expected shortfall)', stopslip: 'Stop slip (daily volatilities)',
  tradewindow: 'Learnt on (sessions)', staleopen: 'Days without a known open left out', mcpaths: 'Simulated futures', mcwindow: 'Futures drawn from (sessions)',
  mcblock: 'Block of real days', mcnnstep: 'Network learns every (sessions)', mcnndrift: 'Network relearns when worse by', mcseed: 'Random seed', warmup: 'History needed (sessions)',
};
const code = (x) => x.split(':').pop().replace(' ', '.');
function renderParams(markets, ticker) {
  const m = markets.find((x) => (state.next[x]?.orders || []).some((o) => code(o.ticker) === code(ticker)) || state.holds[x]?.positions?.[code(ticker)]) || markets[0];
  const nx = state.next[m] || {}, o = (nx.orders || []).find((x) => code(x.ticker) === code(ticker)), h = state.holds[m]?.positions?.[code(ticker)];
  const sd = (v) => (v == null ? '' : ` (${num(v, 2)} σ)`);
  const rows = [];
  const add = (k, v) => rows.push([[k], [v, 'num']]);
  if (o) {
    const L = o.learnt || {};
    add('Rank', `${o.rank} of ${o.of}`);
    add('Buy limit from the close', `${pct(o.limit, 2)}${sd(L.limitSd)}`);
    add('Buy works', o.entryDay ? 'the opening auction, then all day' : 'the opening auction only');
    add('Take-profit', o.takeRel == null ? 'none' : `${pct(o.takeRel, 2)}${sd(L.takeSd)}`);
    add('Stop', o.stopRel == null ? 'none' : `${pct(o.stopRel, 2)}${L.stopSd == null ? '' : ` (${num(-L.stopSd, 2)} σ)`}`);
    if (L.stopSlip != null) add('Stop sells under its level by', pct(L.stopSlip, 2));
    add('Held at most', o.days > 1 ? `${o.days} sessions` : 'the day');
    add('Daily volatility', pct(o.sigma, 2));
    add('Chance the buy fills', pct(o.fill, 0));
    add('Expected after costs', pct(o.expected, 2));
    add('Once bought, after costs', pct(o.ifFilled, 2));
    add('Round trip at IBKR', pct(o.cost, 2));
    if (o.probs) {
      add('Take-profit reached (once bought)', pct(o.probs.take, 0));
      add('Stop reached (once bought)', pct(o.probs.stop, 0));
      add('Chance of a net gain', pct(o.probs.final, 0));
    }
    if (o.mc) {
      add(`Simulated over ${o.mc.horizon} sessions, 5% to 95%`, `${pct(o.mc.p5, 2)} to ${pct(o.mc.p95, 2)}`);
      add('Simulated chance of a loss', pct(o.mc.pLoss, 0));
    }
    if (L.window) add('Learnt on its last', `${L.window} sessions`);
  }
  if (h) {
    add('Held since', h.since || '–');
    add('Paid', num(h.entry, 3));
    add('Session', `${Math.min((h.closes || 0) + 1, h.days || 1)} of ${h.days || 1}`);
    add('Take-profit at IBKR', h.bracketTake ? num(h.bracketTake, 3) : 'none');
    add('Stop at IBKR', h.bracketStop ? num(h.bracketStop, 3) : 'none');
  }
  const r = nx.intraday;
  if (r && (o || h)) {
    const parts = [];
    if (r.cut > 0) parts.push(`sold ${num(r.cut, 1)} σ under the buy`);
    if (r.takeCap > 0) parts.push(`take-profit at most +${num(r.takeCap, 1)} σ`);
    if (r.be > 0) parts.push(`stop to the buy from +${num(r.be, 1)} σ`);
    if (r.trailAt > 0) parts.push(`stop trailed ${num(r.trail, 1)} σ from +${num(r.trailAt, 1)} σ`);
    add('The checks\' rule (first session)', parts.length ? parts.join('; ') : 'the fixed bracket');
    add('Checks', 'every 5 minutes at its normal volatility, 2 to 15 as it changes');
  }
  table($('params-trade'), [['Parameter'], ['Value', 'num']], rows, 'Not on the next session\'s list and not held: no trade parameters.');
  const P = nx.params || {};
  table($('params-model'), [['Parameter'], ['Value', 'num']],
    Object.keys(P).sort((a, b) => (PARAMS[a] ? 0 : 1) - (PARAMS[b] ? 0 : 1) || a.localeCompare(b)).map((k) => [[PARAMS[k] || k], [String(P[k]), 'num']]),
    'This market\'s data does not carry the model\'s parameters yet (the next scan writes them).');
  $('params-note').textContent = `${m}${nx.asOf ? ` · decided after the close of ${nx.asOf}` : ''}: levels as moves from the last close, σ the share's daily volatility (no prices published)`;
}
async function openChart(markets, ticker, levels) {
  $('chart-card').hidden = false;
  $('chart-title').textContent = ticker;
  $('chart-note').textContent = 'Loading…';
  renderParams(markets, ticker);
  for (const m of markets) {
    const all = await chartsOf(m);
    const key = Object.keys(all).find((k) => k === ticker || code(k) === code(ticker));
    if (!key) continue;
    state.chart = { bars: all[key].map(([d, o, h, l, c]) => ({ d, o, h, l, c })), levels, ticker, m };
    drawChart();
    $('chart-note').textContent = `${m} · ${state.chart.bars.length} daily bars from IBKR, as moves from the last close (no prices published)${levels ? ' · the levels the same way' : ''}`;
    $('chart-card').scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    return;
  }
  state.chart = null;
  $('chart-note').textContent = 'No chart: the page publishes the bars of the shares on the desk, and this one has none yet.';
}
function drawChart() {
  const c = $('chart'), ch = state.chart;
  if (!ch || $('chart-card').hidden) return;
  const css = getComputedStyle(document.documentElement);
  const col = (v, d) => css.getPropertyValue(v).trim() || d;
  const dpr = window.devicePixelRatio || 1, W = c.clientWidth, H = 320;
  c.width = W * dpr, c.height = H * dpr;
  const g = c.getContext('2d');
  g.scale(dpr, dpr);
  g.clearRect(0, 0, W, H);
  const bars = ch.bars, lv = ch.levels || {};
  const levels = [];
  if (lv.limit != null) levels.push(['buy', lv.limit, col('--accent', '#1f5f8b')]);
  if (lv.takeRel != null) levels.push(['take-profit', lv.takeRel, col('--good', '#1d7a4f')]);
  if (lv.stopRel != null) levels.push(['stop', lv.stopRel, col('--bad', '#b3362f')]);
  let lo = Math.min(...bars.map((b) => b.l), ...levels.map((x) => x[1])), hi = Math.max(...bars.map((b) => b.h), ...levels.map((x) => x[1]));
  const pad = (hi - lo) * 0.06 || 0.01; lo -= pad; hi += pad;
  const L = 8, R = 64, T = 8, B = 22, w = (W - L - R) / bars.length;
  const y = (p) => T + (H - T - B) * (1 - (p - lo) / (hi - lo));
  g.font = '11px "IBM Plex Mono", monospace';
  g.fillStyle = col('--muted', '#5a6575');
  g.strokeStyle = col('--rule', '#d8dde5');
  for (let k = 0; k <= 4; k++) {
    const p = lo + (hi - lo) * k / 4, yy = y(p);
    g.beginPath(); g.moveTo(L, yy); g.lineTo(W - R, yy); g.stroke();
    g.fillText(pct(p, 1), W - R + 6, yy + 4);
  }
  bars.forEach((b, k) => {
    const x = L + k * w + w / 2, up = b.c >= b.o;
    g.strokeStyle = g.fillStyle = up ? col('--good', '#1d7a4f') : col('--bad', '#b3362f');
    g.beginPath(); g.moveTo(x, y(b.h)); g.lineTo(x, y(b.l)); g.stroke();
    const top = y(Math.max(b.o, b.c)), bot = y(Math.min(b.o, b.c));
    g.fillRect(x - Math.max(1, w * 0.35), top, Math.max(2, w * 0.7), Math.max(1, bot - top));
  });
  g.fillStyle = col('--muted', '#5a6575');
  g.fillText(bars[0]?.d || '', L, H - 6);
  g.fillText(bars[bars.length - 1]?.d || '', W - R - 70, H - 6);
  for (const [name, p, c2] of levels) {
    g.strokeStyle = g.fillStyle = c2; g.setLineDash([5, 4]);
    g.beginPath(); g.moveTo(L, y(p)); g.lineTo(W - R, y(p)); g.stroke(); g.setLineDash([]);
    g.fillText(name, L + 4, y(p) - 4);
  }
}
$('chart-close').addEventListener('click', () => { $('chart-card').hidden = true; });
window.addEventListener('resize', drawChart);

// ---- the sections: Today and History (the menu)
function menuOpen(on) { $('menu-list').hidden = !on; $('menu-toggle').setAttribute('aria-expanded', on ? 'true' : 'false'); }
function showView(v) {
  if (!['today', 'history'].includes(v)) v = 'today';
  $('v-today').hidden = v !== 'today';
  $('v-history').hidden = v !== 'history';
  $('menu-current').textContent = v === 'today' ? 'Today' : 'History';
  for (const b of document.querySelectorAll('.views button[data-view]')) b.toggleAttribute('aria-current', b.dataset.view === v);
  store('deskView', v);
  if (location.hash !== `#${v}`) history.replaceState(null, '', `#${v}`);
  menuOpen(false);
  if (v === 'history') refreshHistory();
}
for (const b of document.querySelectorAll('.views button[data-view]')) b.addEventListener('click', () => showView(b.dataset.view));
$('menu-toggle').addEventListener('click', (e) => { e.stopPropagation(); menuOpen($('menu-list').hidden); });
document.addEventListener('click', (e) => { if (!e.target.closest('.menu')) menuOpen(false); });
document.addEventListener('keydown', (e) => { if (e.key === 'Escape') menuOpen(false); });

// ---- history: each day's orders and trades in the selected market, against the model (GET /history)
let histData = null;
function renderHistoryMarkets() {
  const box = $('hist-markets');
  box.replaceChildren(...MARKETS.map((m) => {
    const b = el('button', m); b.type = 'button'; b.setAttribute('role', 'tab'); b.setAttribute('aria-selected', String(m === state.market));
    b.addEventListener('click', () => { state.market = m; store('deskMarket', m); renderHistoryMarkets(); renderHistory(); renderMarkets(); renderMarket(); });
    return b;
  }));
}
async function refreshHistory() {
  renderHistoryMarkets();
  try { histData = await readHistory(); } catch (e) { $('hist-summary').textContent = `History not available: ${e.message}`; return; }
  renderHistory();
}
// The history by day and market, newest first: the bridge's on GitHub Actions (bridge/cloud/history.jsonl) after the
// bridge's state (bridge/state.json), a newer record of the same kind replacing an older one.
async function readHistory() {
  const lines = [];
  const nas = await eodJson('bridge/state.json').catch(() => null);
  const old = nas?.files?.['history.jsonl'];
  if (old) for (const l of old.split('\n')) { try { if (l.trim()) lines.push(JSON.parse(l)); } catch { /* skipped */ } }
  lines.push(...await eodLines('bridge/cloud/history.jsonl'));
  const days = new Map();
  for (const r of lines) {
    if (!r.date || !r.market) continue;
    const k = `${r.date} ${r.market}`;
    if (!days.has(k)) days.set(k, { date: r.date, market: r.market, orders: [], trades: [], model: [] });
    const d = days.get(k);
    if (r.kind === 'placed') d.orders = r.orders || [];
    else if (r.kind === 'result') d.trades = r.trades || [];
    else if (r.kind === 'model') d.model = r.trades || [];
  }
  return { days: [...days.values()].sort((a, b) => (a.date === b.date ? (a.market < b.market ? 1 : -1) : a.date < b.date ? 1 : -1)) };
}
function renderHistory() {
  const box = $('hist-days');
  box.replaceChildren();
  if (!histData) return;
  const m = state.market;
  const ratio = (a, b) => { const r = a / b; const s = [1, 0.01, 100].reduce((p, x) => (Math.abs(Math.log(r / x)) < Math.abs(Math.log(r / p)) ? x : p), 1); return r / s; };
  const perDay = {};
  let n = 0, wins = 0, placed = 0;
  const total = {};
  for (const d of (histData.days || []).filter((x) => x.market === m && x.date)) {
    const day = (perDay[d.date] = perDay[d.date] || { rows: [], orders: 0, bought: 0, pnl: {} });
    day.orders += d.orders.length; placed += d.orders.length;
    const traded = Object.fromEntries(d.trades.map((t) => [code(t.ticker), t]));
    const model = Object.fromEntries((d.model || []).map((t) => [code(t.ticker), t]));
    const reported = d.trades.length > 0 || (d.model || []).length > 0;
    for (const name of new Set([...d.orders.map((o) => code(o.ticker)), ...Object.keys(traded)])) {
      const t = traded[name], mo = model[name], filled = t && t.bought > 0;
      if (filled) { n += 1; if (t.ret > 0) wins += 1; day.bought += 1; day.pnl[t.currency] = (day.pnl[t.currency] || 0) + t.pnl; total[t.currency] = (total[t.currency] || 0) + t.pnl; }
      const gap = filled && mo && mo.filled > 0 ? ratio(t.buy, mo.entry) - 1 : null;
      const modelSays = mo ? (mo.filled > 0 ? pct(mo.ret, 2) : 'no buy') : '';
      const yours = filled && t.ret != null ? pct(t.ret, 2) : filled ? 'open' : reported ? 'no buy' : 'waiting';
      day.rows.push([[name], [`${yours}${modelSays ? ` (model ${modelSays})` : ''}`, `num ${filled && t.ret != null ? tone(t.ret) : ''}`],
        [gap == null ? '' : pct(gap, 2), `num ${gap == null ? '' : gap <= 0 ? 'pos' : 'neg'}`],
        [filled ? `${signed(t.pnl)} (fees ${num(t.commission)})` : '', `num ${filled ? tone(t.pnl) : ''}`]]);
    }
  }
  const dates = Object.keys(perDay).filter((x) => perDay[x].orders > 0 || perDay[x].bought > 0).sort().reverse();
  const money = (o) => Object.entries(o).map(([c, v]) => `${signed(v)} ${c}`).join(', ');
  $('hist-summary').textContent = dates.length ? `${dates.length} trading days · ${placed} orders · ${n} bought · ${n ? Math.round(100 * wins / n) : 0}% of them gained · total ${money(total) || '0'}` : 'Nothing yet: each trading day with an order appears here once it is over.';
  for (const date of dates) {
    const day = perDay[date], tot = Object.values(day.pnl).reduce((a, b) => a + b, 0);
    const f = el('details'), s = el('summary');
    s.append(el('span', new Date(`${date}T12:00:00Z`).toLocaleDateString('en-GB', { weekday: 'short', day: 'numeric', month: 'short' }), 'when'),
      el('span', `${day.orders} order${day.orders === 1 ? '' : 's'} · ${day.bought} bought`, 'cnt'), el('span', money(day.pnl) || '–', `money ${tone(tot)}`));
    const wrap = el('div', null, 'table-scroll'), t = el('table');
    wrap.append(t);
    table(t, [['Share'], ['Return (model)', 'num'], ['Paid vs model', 'num'], ['Profit (fees)', 'num']], day.rows, '');
    f.append(s, wrap);
    box.append(f);
  }
}

// ---- the reads
// The bridge's runs (bridge/cloud/runs.json): the connection pill, each market's last run and the Activity list.
let shownRuns = '';
async function refreshRuns() {
  try { state.usage = await eodJson('bridge/cloud/usage.json'); } catch { state.usage = null; }
  try { state.runs = await runs(); state.runsWhy = ''; } catch (e) { state.runs = null; state.runsWhy = /fetch|network/i.test(e.message) ? 'the page could not be reached' : e.message; log(`the desk's data not read: ${e.message}`, false); }
  renderConn(); renderMarket();
  const newest = state.runs?.[0]?.at || '';
  if (newest && newest !== shownRuns) {
    for (const r of state.runs.slice(0, 15).reverse()) if (!shownRuns || r.at > shownRuns) log(`${new Date(r.at).toLocaleString('en-GB')} · ${r.step}${r.market ? ` ${r.market}` : ''}: ${r.summary}`, r.ok);
    shownRuns = newest;
  }
}
async function refreshAccount() {
  try {
    const a = await eodJson('bridge/cloud/account.json');
    state.portfolio = a ? { account: a.account || {}, positions: a.positions || [], age: Math.round((Date.now() - Date.parse(a.at)) / 1000) } : { account: {}, positions: [] };
  } catch (e) { $('pos-note').textContent = `Account not read: ${e.message}`; }
  renderAccount(); renderPositions(); renderAlerts(); renderHeld();
}
async function refreshTrades(m) {
  try {
    const s = await eodJson(`bridge/cloud/${m}/state.json`);
    state.trades[m] = s && s.date === marketDay(m) ? s : { shares: [], error: s ? `Nothing read for today yet (last: ${s.date}).` : 'Nothing read for this market yet.' };
  } catch (e) { state.trades[m] = { error: e.message, shares: [] }; }
  renderMarkets(); if (m === state.market) renderMarket();
}
async function refreshNext() {
  await Promise.all(MARKETS.map(async (m) => {
    try { state.next[m] = await fetch(`data/${m.toLowerCase()}.json`, { cache: 'no-cache' }).then((r) => r.json()); } catch { state.next[m] = { orders: [] }; }
  }));
  renderMarkets(); renderMarket();
}
function refreshAll() {
  refreshRuns(); refreshAccount(); refreshNext(); refreshHolds();
  for (const m of MARKETS) refreshTrades(m);
}

renderMarkets(); renderMarket(); renderAccount(); renderPositions();
showView(location.hash.slice(1) || stored('deskView', 'today'));
refreshAll();
setInterval(() => { if (!document.hidden) renderMarkets(); }, 15000);
setInterval(() => { if (!document.hidden) { refreshRuns(); refreshAccount(); refreshHolds(); } }, 60000);
setInterval(() => { if (!document.hidden) for (const m of MARKETS) refreshTrades(m); }, 60000);
setInterval(() => { if (!document.hidden) { refreshNext(); } }, 10 * 60000);
