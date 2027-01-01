// The trading desk: the IBKR account, each market's session and day, and the next session's trades. Its data is the
// bridge's records in svr-net/eod (bridge/cloud/: the account, each market's day, the runs and the history), published
// with the page (store/, eod.js): no key in the browser. The next session's trades and their chances come from the
// page's published results (data/<market>.json, no prices); the positions held under their bracket from the bridge's state.
import { eodJson, runs, ago, pill, stepText } from './eod.js?v=7';
const $ = (id) => document.getElementById(id);
const MARKETS = ['UK', 'EU', 'US', 'APAC', 'INDEX'];
// Each market's regular session in its own time zone (the bridge trades the opening and the closing auction).
// each market's clock and its exchanges (its sessions, holidays and early closes: the bridge's calendar, below)
const SESSIONS = {
  UK: ['Europe/London', 'London'],
  EU: ['Europe/Paris', 'Amsterdam · Xetra'],
  US: ['America/New_York', 'New York'],
  APAC: ['Australia/Sydney', 'Sydney · Singapore'],
  INDEX: ['Europe/Berlin', 'Nasdaq-100', 'US'],  // (it trades on New York's sessions)
};
const stored = (k, d = '') => { try { return localStorage.getItem(k) || d; } catch { return d; } };
const store = (k, v) => { try { localStorage.setItem(k, v); } catch { /* not kept */ } };
const marketDay = (m) => new Intl.DateTimeFormat('en-CA', { timeZone: SESSIONS[m][0] }).format(new Date());

const state = { market: stored('deskMarket', 'UK'), runs: null, portfolio: null, watch: null, trades: {}, sessions: {}, next: {}, charts: {}, chart: null };
if (!MARKETS.includes(state.market)) state.market = 'UK';

// ---- small helpers
const el = (tag, text, cls) => { const e = document.createElement(tag); if (text != null) e.textContent = text; if (cls) e.className = cls; return e; };
const num = (x, d = 2) => (x == null || Number.isNaN(+x) ? '–' : (+x).toLocaleString('en-GB', { minimumFractionDigits: d, maximumFractionDigits: d }));
const pct = (x, d = 1) => (x == null ? '–' : `${x >= 0 ? '+' : ''}${(100 * x).toFixed(d)}%`);
const prob = (x) => (x == null ? '–' : `${Math.round(100 * x)}%`);  // a chance (no sign)
const chip = (x) => (typeof x === 'number' ? el('span', move(x, 2), `chip ${tone(x)}`) : move(x, 2));  // a gain or a loss, on its tint
const tone = (x) => (x > 0 ? 'pos' : x < 0 ? 'neg' : '');
// A cell of class `under` (a status in words) is no column: a line of its own below its row.
function table(t, head, rows, empty) {
  t.replaceChildren();
  if (!rows.length) { const c = t.createTBody().insertRow().insertCell(); c.className = 'none'; c.textContent = empty; return; }  // no heading over nothing
  const th = t.createTHead().insertRow();
  for (const [h, c] of head) th.append(el('th', h, c || ''));
  const tb = t.createTBody();
  for (const row of rows) {
    const r = tb.insertRow();
    for (const [v, c, onClick] of row) {
      const under = c?.startsWith('under'), td = (under ? tb.insertRow() : r).insertCell();
      if (under) td.colSpan = head.length;
      td.append(under ? el('span', v) : v);
      if (c) td.className = c;
      if (onClick) { td.classList.add('link'); td.tabIndex = 0; td.addEventListener('click', onClick); td.addEventListener('keydown', (e) => { if (e.key === 'Enter') onClick(); }); }
    }
  }
}
function log(text, ok) {
  const li = el('li', `${new Date().toLocaleTimeString('en-GB')}  ${text}`, ok === true ? 'ok' : ok === false ? 'bad' : '');
  $('log').prepend(li);
}

// a day in words, 'Mon 4 Jan' in every browser (some put a comma after the weekday)
const dayName = (d, zone = 'UTC') => new Intl.DateTimeFormat('en-GB', { timeZone: zone, weekday: 'short', day: 'numeric', month: 'short' }).format(d).replace(',', '');
// ---- the markets' clocks: the market's own time, and its session from the bridge's calendar (bridge/calendar.hpp; its
// /trades sessions, each its open and its close in UTC, an early close's): open now, or when it opens next
function session(m, now = new Date()) {
  const at = SESSIONS[m][2] || m, zone = SESSIONS[at][0];
  const time = new Intl.DateTimeFormat('en-GB', { timeZone: zone, hour: '2-digit', minute: '2-digit', hourCycle: 'h23' }).format(now);
  const s = (state.sessions[at] || []).find((x) => new Date(x.closes) > now);
  if (!s) return { time, isOpen: false, note: 'its sessions not read yet' };
  const opens = new Date(s.opens), closes = new Date(s.closes);
  const span = (ms) => { const x = Math.ceil(ms / 60000); return x >= 60 ? `${Math.floor(x / 60)} h ${x % 60} min` : `${x} min`; };
  if (now >= opens) return { time, isOpen: true, note: `closes in ${span(closes - now)}`, gone: (now - opens) / (closes - opens) };
  return { time, isOpen: false, note: opens - now < 864e5 ? `opens in ${span(opens - now)}` : `opens ${dayName(opens, zone)}` };
}
// The next session's orders as the bridge has them: none when the market has no money; each placed 5 minutes after the open while
// the market's money lasts (in rank order, no margin) or waiting for money to free up (the scan marks which).
// the newest split of the account's money (each scan makes it again at publishing, on every market's newest record;
// the bridge sizes every market on the newest one, and so does the page)
function newestSplit() {
  let best = null;
  for (const nx of Object.values(state.next)) { const b = nx?.budget; if (b?.split && b.at && (!best || b.at > best.at)) best = b; }
  return best;
}
// a market's next session as the bridge places it: on the newest split when its book carries the whole account's
// money (its money that share of it, each order its part; its kept orders when its own scan gave it none)
function nextOf(m) {
  const nx = state.next[m];
  if (!nx) return null;
  const sp = newestSplit();
  if (sp && nx.budget?.full > 0) {
    // a share under 1e-6 is none (the bridge's rule: a split's weights never reach 0 exactly)
    const whole = Math.max(1, Object.values(sp.split).reduce((a, v) => a + Math.max(0, v), 0)), raw = Math.max(0, sp.split[m] || 0) / whole, share = raw >= 1e-6 ? raw : 0;
    const total = share * nx.budget.full, trades = Math.max(1, nx.budget.trades || 1), amount = total / trades;
    const list = share > 0 ? ((nx.orders || []).length ? nx.orders : nx.unfunded || []) : [];
    let used = 0;
    const orders = list.map((o) => { const c = o.maxCapital > 0 ? Math.min(amount, o.maxCapital) : amount, placed = used + c <= total * (1 + 1e-9); if (placed) used += c; return { ...o, capital: c, placed }; });
    return { ...nx, budget: { ...nx.budget, total, amount, share }, money: total > 0, orders, placed: orders.filter((o) => o.placed).length, waiting: orders.filter((o) => !o.placed).length };
  }
  const money = nx.budget ? nx.budget.total > 0 : true;
  const orders = money ? (nx.orders || []) : [];
  return { ...nx, money, orders, placed: orders.filter((o) => o.placed !== false).length, waiting: orders.filter((o) => o.placed === false).length };
}
// A market's sessions still to close, and whether one is its week's last: nothing is bought near that one's close.
const week = (day) => Math.floor((Date.parse(day) / 864e5 + 3) / 7);  // Monday to Sunday
const sessionsLeft = (m, now = new Date()) => (state.sessions[SESSIONS[m][2] || m] || []).filter((s) => new Date(s.closes) > now);
const endsWeek = (left, s) => { const n = left[left.indexOf(s) + 1]; return n ? week(n.day) !== week(s.day) : new Date(s.day).getUTCDay() === 5; };
// The night trades the evening's scan has for the next session: bridge/night.hpp buys them near its close.
function nightsOf(m) {
  const left = sessionsLeft(m);
  return state.trades[m]?.buys === false || (left[0] && endsWeek(left, left[0])) ? [] : state.next[m]?.night?.picks || [];
}
// the market's day at a glance, as the bridge worked it out (its /trades: day; the counts alone)
const placesDay = (m) => ![false, 'near'].includes(state.trades[m]?.buys);  // else its day's orders are not placed
function dayOf(m) {
  const t = state.trades[m], d = t?.day || {}, nx = nextOf(m), placed = placesDay(m);
  return { bought: d.bought || 0, held: d.held || 0, n: (placed ? nx?.placed || 0 : 0) + nightsOf(m).length, w: placed ? nx?.waiting || 0 : 0, known: Boolean(t?.day) };
}
// Why a market that bought nothing, holds nothing and has no order waiting does not buy, and when it next can: { why, when, at }
// (`at` a day to sort by, none when it hangs on the market and not on a day). From the bridge's state and the evening's plan.
function idle(m, now = new Date()) {
  const t = state.trades[m], nx = nextOf(m), d = dayOf(m), at = SESSIONS[m][2] || m;
  if (!t || (t.error && !t.last) || d.bought || d.held || d.n || t.kept || (t.held || []).length) return null;
  if (t.buys === false) return { why: 'New buys are switched off here.', when: '' };
  if (t.stopped) return { why: `No new buys in any market: ${t.stopped}.`, when: '' };
  const left = sessionsLeft(m, now), open = left[0] && new Date(left[0].opens) <= now;
  const on = (s, how) => (s ? { when: `${s.day === marketDay(at) ? 'today' : dayName(new Date(s.day))}, ${how}`, at: s.day } : { when: '' });
  const evening = left.find((s) => !endsWeek(left, s)), ix = t.index, resting = open && endsWeek(left, left[0]);
  if (ix?.test) {
    if (!ix.weak) return { why: 'No rule makes money in its test, so nothing is bought.', when: '' };
    return { why: resting ? 'Nothing is bought on the week\'s last session.' : `Buys only when the Nasdaq-100 closes in the lowest ${prob(ix.weak)} of its day.${ix.day?.at != null ? ` The last close was at ${prob(ix.day.at)}.` : ''}`, ...on(evening, 'after the close') };
  }
  if (t.paused) return { why: 'Paused by the loss budget.', when: '' };
  if (!nx) return null;
  const near = nx.near?.after > 0 ? nx.near : null, fund = near?.under?.fund.endsWith(':SXR8') ? 'the S&P 500' : 'its index fund';
  if (t.buys === 'near') {
    if (!near) return { why: 'Its rule makes no money in its test, so nothing is bought.', when: '' };
    if (near.under && !near.under.now) return { why: `Buys only while ${fund} is below its 200-day average. It last closed above it.`, when: `once ${fund} closes below it` };
    return { why: resting ? 'Nothing is bought on the week\'s last session.' : 'Buys one share a day at most, near the close, if it should pay its costs.', ...on(evening, 'near the close') };
  }
  if (!nx.money) return { why: 'Its shares get no money while their record is weak.', when: '' };
  // the 5-minute checks search the whole market while it is open (holds.hpp), until 30 minutes before its close
  const search = left.find((s) => new Date(s.closes) - now > 30 * 60e3);
  return { why: 'No share is expected to gain more than its costs.', ...(search && new Date(search.opens) <= now ? { when: 'today, searched every 5 minutes', at: search.day } : on(search, 'from the open')) };
}
function renderMarkets() {
  renderOrders();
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
      el('div', SESSIONS[m][1], 'clock'),
      Object.assign(el('div', null, 'row'), {}),
      Object.assign(el('div', null, 'gone'), { ariaHidden: 'true' }),
      el('div', null, 'day'),
    );
    const bar = el('i');
    bar.style.width = `${Math.round(100 * (s.gone || 0))}%`;
    b.children[3].append(bar);
    [...(d.known ? [[d.bought, 'bought today'], [d.held, 'held']] : []), [d.n, 'next'], ...(d.w ? [[d.w, 'waiting']] : [])].forEach(([n, says], i) => b.children[4].append(i ? ' · ' : '', el(n ? 'b' : 'span', String(n)), ` ${says}`));
    const why = idle(m);
    if (why) b.append(el('div', why.why, 'why'));
    if (why?.when) { const w = el('div', null, 'when'); w.append('Next chance: ', el('b', why.when)); b.append(w); }
    b.children[0].append(el('span', m, 'name'), el('span', s.time, 'clock'));
    b.children[2].append(el('span', s.isOpen ? 'open' : 'closed', `sess ${s.isOpen ? 'open' : 'closed'}`), el('span', s.note, 'pnl'));
    b.title = s.note;
  }
}

// ---- the account: its positions, each share's move alone (tools/public.mjs: no money, price or quantity is published)
// a position's row in its market's books (the bridge's held rows: the multi-day book's since, session, bracket and
// protection; the index trade's, how it leaves), and its market
function heldOfPosition(r) {
  for (const m of marketOfPosition(r)) {
    const h = (heldOf(m) || []).find((x) => code(x.ticker) === code(r.symbol));
    if (h) return [m, h];
  }
  return [marketOfPosition(r)[0], null];
}
const move = (x, d = 1) => (x == null ? '–' : pct(x, d));
// the account's tiles: IBKR's totals (tools/public.mjs: money), under each what it is of the account in per cent (profit)
// A number that changed since it was last shown counts to its new value, its tint fading (none of it where motion is unwanted).
const shownAt = {};
function settle(node, key, to, say) {
  const from = shownAt[key];
  shownAt[key] = to;
  node.textContent = say(to);
  if (from == null || from === to || document.hidden || matchMedia('(prefers-reduced-motion: reduce)').matches) return;
  node.classList.add(to > from ? 'moved-up' : 'moved-down');
  const start = performance.now(), step = (now) => {
    const t = Math.min(1, (now - start) / 700);
    node.textContent = say(t < 1 ? from + (to - from) * (1 - (1 - t) ** 3) : to);
    if (t < 1) requestAnimationFrame(step);
  };
  requestAnimationFrame(step);
}
function renderAccount() {
  const m = state.portfolio?.money, g = state.portfolio?.profit || {}, day = (d) => new Date(`${d}T12:00:00Z`).toLocaleDateString('en-GB', { timeZone: 'UTC', day: 'numeric', month: 'short' });
  const part = (x, says) => (typeof x === 'number' ? `${x ? pct(x, 2) : '0.00%'} ${says}` : ''), of = (x) => part(x, 'of account');
  const say = (x, sign) => new Intl.NumberFormat('en-GB', { style: 'currency', currency: m.currency, signDisplay: sign && x ? 'always' : 'auto' }).format(x || 0);
  const tiles = !m ? [] : [['Net liquidation', m.worth, false, part(g.today, 'today'), g.since ? part(g.since.ret, `since ${day(g.since.day)}`) : ''], ['Cash', m.cash],
    ['In positions', m.invested, false, typeof g.invested === 'number' ? `${(100 * g.invested).toFixed(1)}% of account` : ''], ['Position profit', m.unsold, true, of(g.unsold)],
    ['Realised today', m.sold, true, of(g.sold)], ['Buying power', m.power]];
  $('account').replaceChildren(...tiles.filter((x) => typeof x[1] === 'number').map(([k, v, profit, ...under]) => {
    const t = el('div', null, 'tile');
    const value = el('span', '', `v ${profit && v ? tone(v) : ''}`);
    settle(value, k, v, (x) => say(x, profit));
    t.append(el('span', k, 'k'), value, ...under.filter(Boolean).map((x) => el('span', x, 's')));
    return t;
  }));
}
// A held share's last 3 sessions as a little line (charts5/<MARKET>.json, moves only), read again every half hour.
const littles = {};
function little(m, symbol) {
  const l = littles[m] ||= {};
  if (!(Date.now() - l.at < 30 * 60000)) {
    l.at = Date.now();
    eodJson(`charts5/${m}.json`).then((all) => { l.all = all || {}; renderPositions(); }).catch(() => {});
  }
  const key = Object.keys(l.all || {}).find((k) => code(k) === code(symbol)), all = (l.all?.[key] || []).map((b) => b[4]).filter(Number.isFinite);
  const every = Math.max(1, Math.round(all.length / 60)), closes = all.filter((_, i) => i === 0 || (all.length - 1 - i) % every === 0);  // some 60 points: a line, not a scribble
  if (closes.length < 2) return '–';
  // each point as a move from the first
  const v = closes.map((c) => (1 + c) / (1 + closes[0]) - 1), lo = Math.min(...v, 0), hi = Math.max(...v, 0), W = 132, H = 30;
  const x = (i) => (i / (v.length - 1)) * (W - 5), y = (p) => 3 + (H - 6) * (1 - (p - lo) / (hi - lo || 1)), last = v[v.length - 1];
  const line = lineOf(v, x, y);
  return drawing(`${symbol}, last 3 sessions: ${pct(last, 1)}`, W, H, [
    ['path', { class: 'zero', d: `M0 ${y(0).toFixed(1)}H${W}` }],
    ['path', { class: 'under', d: `${line}L${x(v.length - 1).toFixed(1)} ${y(0).toFixed(1)}L0 ${y(0).toFixed(1)}Z` }],
    ['path', { d: line }],
    ['circle', { cx: x(v.length - 1).toFixed(1), cy: y(last).toFixed(1), r: 3.5 }]]);
}
// A small drawing (an svg of W by H) of its parts, and the path through a list's points.
const lineOf = (v, x, y) => v.map((p, i) => `${i ? 'L' : 'M'}${x(i).toFixed(1)} ${y(p).toFixed(1)}`).join('');
function drawing(label, W, H, parts) {
  const make = (tag, at) => { const n = document.createElementNS('http://www.w3.org/2000/svg', tag); for (const k in at) n.setAttribute(k, at[k]); return n; };
  const svg = make('svg', { viewBox: `0 0 ${W} ${H}`, class: 'spark', role: 'img', 'aria-label': label });
  svg.append(...parts.map(([tag, at]) => make(tag, at)));
  return svg;
}
// A shape of the behaviour templates' (each point from 0 to 1), over the one it is the closest to, dashed.
function shape(label, v, like) {
  const W = 132, H = 56, path = (p) => lineOf(p, (i) => 2 + (i / (p.length - 1)) * (W - 4), (q) => 3 + (H - 6) * (1 - q));
  return drawing(label, W, H, [...(like ? [['path', { class: 'like', d: path(like) }]] : []), ['path', { d: path(v) }]]);
}
// the first day a market can buy again, said where nothing is held
function soonest() {
  const next = MARKETS.map((m) => idle(m)).filter((x) => x?.at).sort((a, b) => (a.at < b.at ? -1 : a.at > b.at ? 1 : 0))[0];
  return next ? ` The next chance to buy: ${next.when.split(',')[0]}.` : '';
}
function renderPositions() {
  const p = state.portfolio;
  const rows = (p?.positions || []).slice().sort((a, b) => (b.ret || 0) - (a.ret || 0));
  table($('positions'), [['Share'], ['Since bought', 'num'], ['Last 3 sessions'], ['Market'], ['Since'], ['Session', 'num'], ['Stop (from now)', 'num'], ['Take-profit (from now)', 'num'], ['Chance of a net gain', 'num']],
    rows.map((r) => {
      const [m, h] = heldOfPosition(r);
      return [[r.symbol, '', () => openChart([m], r.symbol, h ? { takeRel: h.takeRel, stopRel: h.stopRel } : null)], [chip(r.ret), 'num'], [little(m, r.symbol), 'little'], [m], [h?.since || '–'], [h?.session || '–', 'num'],
        [move(h?.stopRel), 'num'], [move(h?.takeRel), 'num'], [prob(h?.p), 'num'], [h ? h.status : 'not in a book', `under ${h && !h.protected ? 'neg' : ''}`]];
    }), p ? `No positions: everything is in cash.${soonest()}` : 'Reading the account…');
  $('pos-note').textContent = p ? `${rows.length} position${rows.length === 1 ? '' : 's'} in all markets${p.age != null && !Number.isNaN(p.age) ? ` · read ${p.age < 120 ? `${p.age} s` : `${Math.round(p.age / 60)} min`} ago` : ''}` : '';
}
// Every market's orders for its next session in one list, the first to be bought first (each market's own table has the rest).
function renderOrders() {
  const at = (ms) => `${dayName(new Date(ms), Intl.DateTimeFormat().resolvedOptions().timeZone)}, ${new Date(ms).toLocaleTimeString('en-GB', { hour: '2-digit', minute: '2-digit' })}`;
  const list = MARKETS.flatMap((m) => {
    const s = sessionsLeft(m)[0], opens = Date.parse(s?.opens) + 5 * 60e3, closes = Date.parse(s?.closes) - 10 * 60e3;
    const day = placesDay(m) ? (nextOf(m)?.orders || []).filter((o) => o.placed !== false) : [];
    return [...day.map((o) => ({ m, t: o.ticker, when: opens, sold: o.days > 1 ? `within ${o.days} sessions` : 'by the close', expected: o.expected, levels: o })),
      ...nightsOf(m).map((p) => ({ m, t: p.ticker, when: closes, sold: 'at the next open', expected: p.promise }))];
  }).sort((a, b) => a.when - b.when || b.expected - a.expected);
  table($('orders'), [['Share'], ['Bought (your time)'], ['After costs', 'num']],
    list.map((o) => [[o.t, '', () => openChart([o.m], o.t, o.levels)], [o.when ? at(o.when) : '–'], [pct(o.expected, 3), `num ${tone(o.expected)}`], [`${o.m} · sold ${o.sold}`, 'under']]),
    Object.keys(state.next).length ? 'No orders for the next session in any market.' : 'Reading the orders…');
  $('orders-note').textContent = list.length ? `${list.length} order${list.length === 1 ? '' : 's'} in all markets, on paper · expected profit after costs` : '';
}
function renderAlerts() {
  const w = state.watch, box = $('alerts');
  const items = w && Array.isArray(w.items) ? w.items : [];
  box.hidden = !(w && w.ok === false && items.length);
  box.replaceChildren(el('b', 'Unexpected at Interactive Brokers'), ...items.map((x) => el('div', x)));
}
// The newest 5-minute check across the markets (each market's checks today), as a run: the pill shows it when it is
// newer than the bridge's last action (a check with nothing to do is not an action).
function lastCheck() {
  let best = null;
  for (const m of MARKETS) {
    const ck = state.trades[m]?.checks;
    if (ck?.last && (!best || ck.last > best.at)) best = { at: ck.last, market: m, step: 'check', ok: ck.ok !== false && !ck.fault, summary: ck.fault || ck.acted || 'OK' };
  }
  return best;
}
function renderConn() {
  const ck = lastCheck();
  const list = state.runs && ck && (!state.runs[0] || ck.at > state.runs[0].at) ? [ck, ...state.runs] : state.runs;
  pill($('conn'), list, state.runsWhy, state.portfolio?.at || '');
  $('conn').hidden = $('conn').dataset.state !== 'bad';  // only a failure is said
  if (state.usage) $('conn').title = `GitHub Actions: ${state.usage.minutes} minutes since ${state.usage.since} (the IBKR gateway's runs; free for a public repository)`;
}

// ---- the selected market: today and the next session
function renderMarket() {
  const m = state.market;
  $('mkt-title').textContent = `${m} · ${SESSIONS[m][1]}`;
  // the market's last run
  const lastRun = (state.runs || []).find((r) => r.market === m);
  const t = state.trades[m];
  // the 5-minute checks today (the bridge's count, the last one and its interval)
  const ck = t?.checks;
  const checks = ck && ck.count ? `checks: ${ck.count} today, the last ${ago(ck.last)}${ck.ok === false ? ' (failed)' : ''}, ${ck.searched || 0} new shares searched${ck.fault ? `. FAULT: ${ck.fault}` : ''}` : '';
  $('mkt-note').classList.toggle('neg', !!ck?.fault);
  $('mkt-note').textContent = ck?.fault || ck?.ok === false ? checks : ck?.count ? `checked ${ago(ck.last)}` : '';  // a fault whole; else when, and the rest on hover
  $('mkt-note').title = [lastRun ? `last: ${stepText(lastRun)} ${ago(lastRun.at)}` : '', checks].filter(Boolean).join(' · ');
  renderToday();
  const nx = nextOf(m), money = (x) => `${num(100 * x, 1)}% of the money traded`;
  const off = t?.buys === false, only = t?.buys === 'near';  // config/buys.json, as the bridge reads it: none; near the close alone
  $('next-note').textContent = t?.stopped ? `No new buys in any market: ${t.stopped}. What is held keeps its stop and its sale.` : t?.paused ? `No new shares in this market for now: ${t.paused}. What it holds keeps its stop and its sale.` : off ? 'New buys are switched off in this market. What it holds keeps its stop and its sale.' : only ? 'This market only buys near the close.' : !nx ? 'Loading…' : !nx.money ? `After the close of ${nx.asOf || '?'}: no money for this market, so no orders (its record, the bridge's own code on the 5-minute bars, is not positive).` : !nx.orders.length ? `After the close of ${nx.asOf || '?'}.`
    : `After the close of ${nx.asOf || '?'}, ranked by the expected return after costs; P(net gain) is each order's chance, calibrated on the model's earlier orders. ${nx.budget ? `The market's money (${money(nx.budget.total)}) places them in this order 5 minutes after the open as far as it goes, no margin; ${nx.waiting ? `the ${nx.waiting} waiting are bought only as money frees up (a position sold, an order that cannot fill)` : 'all of them fit'}. ` : ''}Once bought, its take-profit and stop work at IBKR until one sells it or the close of its last session does.`;
  const ix = t?.index;  // the index trade (INDEX's: the bridge's dip.json)
  if (ix?.test && !off) $('next-note').textContent = `INDEX trades the Nasdaq-100 through an index CFD (${ix.index}): ${ix.weak ? `bought just after New York's close when the day ends in the lowest ${prob(ix.weak)} of its range, with a stop that rises with the price, sold after a close over the last day's high or by the week's last close` : 'nothing bought while no rule makes money'}. The day of ${ix.day.date} ended at ${prob(ix.day.at)} of its range. Its test since ${ix.test.from.slice(0, 4)}, each year on settings learnt before it: ${ix.test.bought} trades, ${ix.test.won} won, ${pct(ix.test.after, 2)} each after costs.`;
  const near = state.next[m]?.near;
  if (near?.bought && !off) {
    $('next-note').textContent += ` Near the close: ${near.under && !near.under.now ? `no buys while its index fund (${near.under.fund.split(':').pop()}) is over its 200-day average. Under it, one share a day` : "one more share a day, the best on the prices then, with a stop, sold by the week's last close, while it still pays at what IBKR charges"}. Its test: ${near.bought} trades, ${pct(near.after, 2)} each after costs.`;
  }
  const night = state.next[m]?.night;
  if (night?.bought && !off) $('next-note').textContent += ` Over a night: shares that tend to rise while the market is shut, bought 10 minutes before the close and sold in the next opening auction. Every share that should gain after its costs is bought on the paper account. Its test${night.pays ? '' : ' loses money on real prices, so these are practice'}: ${night.bought} trades, ${night.won} won, ${pct(night.after, 2)} each after costs; ${night.real.bought} of them on real 5-minute prices, ${pct(night.real.after, 2)} each.`;
  const bar = (p) => { const s = el('span', null, 'prob'); const b = el('span', null, 'bar'); const i = el('i'); i.style.width = `${Math.round(100 * (p || 0))}%`; b.append(i); s.append(b, el('span', p == null ? '–' : `${Math.round(100 * p)}%`)); return s; };
  table($('next'), [['Share'], ['Buy (from the close)', 'num'], ['Take-profit (from the buy)', 'num'], ['Stop-loss (from the buy)', 'num'], ['Held up to', 'num'], ['P(net gain)'], ['Expected', 'num']],
    (ix?.test ? [] : nx?.orders || []).map((o) => [[o.ticker, '', () => openChart([m], o.ticker, o)], [off || only ? 'not placed: buys are off' : o.placed === false ? 'waiting for money' : `placed near the open${o.capital ? ` · ${money(o.capital)}` : ''}`, 'under'],
      [`${o.limit == null ? 'open' : pct(o.limit, 1)} ${o.entryDay ? 'all day' : 'near the open'}`, 'num'], [(o.takeBuy ?? o.takeRel) == null ? 'none' : pct(o.takeBuy ?? o.takeRel, 1), 'num'],
      [(o.stopBuy ?? o.stopRel) == null ? 'none' : pct(o.stopBuy ?? o.stopRel, 1), 'num'], [o.days > 1 ? `${o.days} sessions` : 'the day', 'num'], [bar(o.probs?.final)], [pct(o.expected, 2), `num ${tone(o.expected)}`]])
      .concat(nightsOf(m).map((p) => [[p.ticker, '', () => openChart([m], p.ticker)], [`bought 10 minutes before the close, sold at the next open · ${p.why}`, 'under'], ['at market', 'num'], ['none', 'num'], ['none', 'num'], ['one night', 'num'], ['–'], [pct(p.promise, 3), `num ${tone(p.promise)}`]])),
    ix?.test ? 'Decided once New York has closed.' : !nx ? 'Loading…' : !nx.money ? 'No orders: no money for this market.' : 'No trade for the next session: none expected to gain after its costs.');
  renderTemplates(m);
  renderTests(m);
}

// ---- what winning shares looked like, and the shares that look so now (the scan's data/<market>.json: bars/templates.synaptic)
function renderTemplates(m) {
  const t = state.next[m]?.templates, said = { chart: 'Last 20 sessions', nights: 'Nights only, a year' }, count = (n) => n.toLocaleString('en-GB');
  $('templates').hidden = !t?.least;
  if (!t?.least) return;
  $('templates-note').textContent = `The shapes that keep coming back, and what the next night made after each (bought near the close, sold at the next open) over the average share, before costs. The most promising shares (over ${pct(t.least, 2)} now), five a night at most and each year on what the years before it taught, made ${pct(t.after, 2)} a trade after costs over ${count(t.bought)} trades. Given another share's nights, which is luck alone: ${t.luck.bought ? `${pct(t.luck.after, 2)} over ${count(t.luck.bought)}` : 'no trade'}.`;
  $('shapes').replaceChildren(...t.templates.map((x) => {
    const f = el('figure'), c = el('figcaption', said[x.kind]);
    c.append(el('b', `${pct(x.over, 2)} a night`, tone(x.over)), el('span', `seen ${count(x.seen)} times`));
    f.append(shape(`${said[x.kind]}: ${pct(x.over, 2)} a night`, x.shape), c);
    return f;
  }));
  $('like-note').textContent = 'Every share expected to gain after its costs. Each joins the next session\'s orders above where it still gains at our order\'s size and trades enough for it at the close and the open. The solid line is the share, the dashed one the shape it is closest to.';
  table($('like'), [['Share'], ['Expected', 'num'], [said.chart], [said.nights]],
    t.next.map((x) => [[x.ticker], [pct(x.promise, 2), `num ${tone(x.promise)}`], [shape(`${x.ticker}, ${said.chart}`, x.chart, x.like), 'little'], [shape(`${x.ticker}, ${said.nights}`, x.nights, x.nightsLike), 'little']]), t.best ? `None now. The best, ${t.best.ticker}, is expected to make ${pct(t.best.promise, 2)}.` : 'None now.');
}

// ---- the latest trades of the market's own tests, newest first: its night trades' and near-close buys' (the scan's
// data/<market>.json), the index trade's (the bridge's dip.json)
function renderTests(m) {
  const { night, near } = state.next[m] || {}, day = (d) => new Date(d).toLocaleDateString('en-GB', { timeZone: 'UTC', day: 'numeric', month: 'short', year: 'numeric' });
  const rows = [[night, night?.pays ? 'overnight' : 'overnight (its test loses)'], [near, 'near the close'], [state.trades[m]?.index?.test, 'after a weak close']]
    .flatMap(([test, how]) => (test?.last || []).map((x) => ({ ...x, how }))).sort((a, b) => b.bought.localeCompare(a.bought) || b.after - a.after).slice(0, 20);
  $('tests').hidden = !rows.length;
  table($('tests-rows'), [['Share'], ['After costs', 'num'], ['Bought'], ['Sold'], ['How']], rows.map((x) => [[x.ticker], [chip(x.after), 'num'], [day(x.bought)], [day(x.sold)], [x.how]]), '');
}

// ---- the selected market's day: today's trades and the positions held under their bracket, one row a share (the
// bridge's /trades: shares and held, each row worked out there): what it bought and sold today, what it holds, its
// take-profit and stop working at IBKR (the 5-minute checks keep them), its session and P&L
const heldOf = (m) => state.trades[m]?.held;
function renderToday() {
  const m = state.market, t = state.trades[m], held = heldOf(m) || [];
  const by = new Map();
  for (const r of t?.shares || []) by.set(code(r.ticker), { s: r });
  for (const h of held) by.set(code(h.ticker), { ...(by.get(code(h.ticker)) || {}), h });
  const rows = [...by.values()].map(({ s, h }) => {
    const ticker = (s || h).ticker, ret = h?.ret ?? s?.ret;
    return [[ticker, '', () => openChart([m], ticker, h ? { takeRel: h.takeRel, stopRel: h.stopRel, since: h.since } : null)],
      [s?.state || `held since ${h.since}`, 'under'], [move(h?.takeRel), 'num'], [move(h?.stopRel), 'num'], [prob(h?.p), 'num'], [h?.session || '–', 'num'], [chip(ret), 'num']];
  });
  table($('today-rows'), [['Share'], ['Take-profit (from now)', 'num'], ['Stop (from now)', 'num'], ['Chance of a net gain', 'num'], ['Session', 'num'], ['Since bought', 'num']],
    rows, t ? (t.error || 'Nothing traded or held in this market today.') : 'Reading today…');
  $('today-note').textContent = held.length ? 'A held position sells at its take-profit, its stop, or the close of its last session; the bridge checks every 5 minutes that both orders are working. Its chance of a net gain: how often it would have paid all its costs from its price now, over every run of its real sessions in the last year.' : '';
}

// ---- the chart: a desk share's last 90 daily bars as moves from its last close (store/charts/<MARKET>.json: the
// page publishes no prices), its order's or position's levels on it the same way
function marketOfPosition(p) {
  if (p.currency === 'GBP') return ['UK'];
  if (p.currency === 'USD') return ['US'];
  if (p.currency === 'AUD' || p.currency === 'SGD') return ['APAC'];
  return ['EU', 'INDEX'];
}
// the chart's periods: the last 90 daily bars (charts/), the last 3 sessions of 5-minute bars (charts5/)
const PERIODS = { daily: ['charts', 'daily bars from IBKR'], '5min': ['charts5', '5-minute bars from IBKR, the last 3 sessions'] };
state.period = PERIODS[stored('deskPeriod')] ? stored('deskPeriod') : 'daily';
async function chartsOf(m) {
  const k = `${state.period}:${m}`;
  if (!(k in state.charts)) { try { state.charts[k] = (await eodJson(`${PERIODS[state.period][0]}/${m}.json`)) || {}; } catch { state.charts[k] = {}; } }
  return state.charts[k];
}
// ---- the parameters of the selected share, beside its chart: its trade as the model learnt it (the next session's
// order, from the page's data/<market>.json) or as it is held (the bridge's hold book), the 5-minute rule the scan
// learnt for the market, and every parameter the model ran with there (no prices: levels as moves from the close)
const PARAMS = {
  hold: 'Held at most (sessions)', minvalue: 'Least traded value a day', mcesl: 'Tail penalty (expected shortfall)', stopslip: 'Stop slip (daily volatilities)',
  tradewindow: 'Learnt on (sessions)', staleopen: 'Days without a known open left out', mcwindow: 'Futures: every run of real days in the last (sessions)',
  mcnnstep: 'Network learns every (sessions)', mcnndrift: 'Network relearns when worse by', warmup: 'History needed (sessions)',
  learnsize: 'Trades learnt at an order of (learnt; 0: the slot\'s)',
  entrypart: 'A buy fills at most (part of its first 5-minute bar)',
};
const code = (x) => x.split(':').pop().replace(' ', '.');
function renderParams(markets, ticker) {
  const heldRow = (x) => (heldOf(x) || []).find((p) => code(p.ticker) === code(ticker));
  const m = markets.find((x) => (nextOf(x)?.orders || []).some((o) => code(o.ticker) === code(ticker)) || heldRow(x)) || markets[0];
  const nx = nextOf(m) || {}, o = (nx.orders || []).find((x) => code(x.ticker) === code(ticker)), h = heldRow(m);
  const sd = (v) => (v == null ? '' : ` (${num(v, 2)} σ)`);
  const rows = [];
  const add = (k, v) => rows.push([[k], [v, 'num']]);
  if (o) {
    const L = o.learnt || {};
    add('Rank', `${o.rank} of ${o.of}`);
    add('Buy limit from the close', `${pct(o.limit, 2)}${sd(L.limitSd)}`);
    add('Buy works', o.entryDay ? '5 minutes after the open, then all day' : '5 minutes after the open only');
    add('Take-profit (from the buy)', (o.takeBuy ?? o.takeRel) == null ? 'none' : `${pct(o.takeBuy ?? o.takeRel, 2)}${sd(L.takeSd)}`);
    add('Stop (from the buy)', (o.stopBuy ?? o.stopRel) == null ? 'none' : `${pct(o.stopBuy ?? o.stopRel, 2)}${L.stopSd == null ? '' : ` (${num(-L.stopSd, 2)} σ)`}`);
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
    add('Session', h.session);
    add('Take-profit at IBKR, from now', h.takeRel == null ? 'none' : pct(h.takeRel, 1));
    add('Stop at IBKR, from now', h.stopRel == null ? 'none' : pct(h.stopRel, 1));
  }
  if (o || h) add('Checks', 'every 5 minutes: the model run again on the session so far (its buys, brackets and sales)');
  table($('params-trade'), [['Parameter'], ['Value', 'num']], rows, 'Not on the next session\'s list and not held: no trade parameters.');
  const P = nx.params || {};
  table($('params-model'), [['Parameter'], ['Value', 'num']],
    Object.keys(P).sort((a, b) => (PARAMS[a] ? 0 : 1) - (PARAMS[b] ? 0 : 1) || a.localeCompare(b)).map((k) => [[PARAMS[k] || k], [String(P[k]), 'num']]),
    'This market\'s data does not carry the model\'s parameters yet (the next scan writes them).');
  $('params-note').textContent = `${m}${nx.asOf ? ` · decided after the close of ${nx.asOf}` : ''}: the buy as a move from the last close, its take-profit and stop from the buy, σ the share's daily volatility (no prices published)`;
}
async function openChart(markets, ticker, levels) {
  state.open = [markets, ticker, levels];
  for (const b of $('chart-period').children) b.setAttribute('aria-selected', String(b.dataset.p === state.period));
  $('chart-card').hidden = false;
  $('chart-title').textContent = ticker;
  $('chart-note').textContent = 'Loading…';
  renderParams(markets, ticker);
  for (const m of markets) {
    const all = await chartsOf(m);
    const key = Object.keys(all).find((k) => k === ticker || code(k) === code(ticker));
    if (!key) continue;
    const bars = all[key].map(([d, o, h, l, c, by, tk, sl]) => ({ d, o, h, l, c, by, tk, sl }));
    state.chart = { bars, levels, ticker, m, at: bars.length - 1 };
    viewBars(0, bars.length);
    if (!$('chart-period').contains(document.activeElement)) $('chart').focus({ preventScroll: true });
    const bands = state.chart.bars.some((b) => b.tk != null || b.sl != null);
    $('chart-note').textContent = `${m} · ${state.chart.bars.length} ${PERIODS[state.period][1]}, as moves from the last close (no prices published)${bands ? ' · the bracket as bands (each session\'s learnt one, stepping at every 5-minute check that moved it): buy to take-profit green, stop to buy red, the buy dashed' : ''}${levels ? ` · the bracket working, from ${levels.since ? `the buy (${levels.since})` : 'the next session'}` : ''}`;
    $('chart-card').scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    return;
  }
  state.chart = null;
  $('chart-bar').textContent = '';
  $('chart').getContext('2d').clearRect(0, 0, $('chart').width, $('chart').height);
  $('chart-note').textContent = state.period === '5min' ? 'No 5-minute bars for this share in the store yet (they come in after each market\'s report).' : 'No chart: the page publishes the bars of the shares on the desk, and this one has none yet.';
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
  const bars = ch.bars.slice(ch.from, ch.from + ch.n), lv = ch.levels || {};  // the bars in view
  // the bracket from the buy: a position's from the session it was bought; an order's, or one bought after the last bar,
  // on the next session (a slot after it)
  const day = (x) => (x.length >= 10 ? x.slice(5, 10) : x.slice(0, 5));  // MM-DD of a daily or a 5-minute bar
  const bought = lv.since ? ch.bars.findIndex((b) => day(b.d) >= day(lv.since)) : -1;
  const from = Math.max(0, (bought < 0 ? ch.bars.length : bought) - ch.from), slot = from === bars.length && bought < 0;
  const shown = from < bars.length || slot, levels = [];
  if (shown && lv.limit != null) levels.push(['buy', lv.limit, col('--accent', '#2f5bea')]);
  if (shown && lv.takeRel != null) levels.push(['take-profit', lv.takeRel, col('--good', '#0b7a54')]);
  if (shown && lv.stopRel != null) levels.push(['stop', lv.stopRel, col('--bad', '#c2342b')]);
  const fin = (v) => v != null && Number.isFinite(v);
  const bandVals = bars.flatMap((b) => [b.tk, b.sl, b.by].filter(fin));
  let lo = Math.min(...bars.map((b) => b.l), ...levels.map((x) => x[1]), ...bandVals), hi = Math.max(...bars.map((b) => b.h), ...levels.map((x) => x[1]), ...bandVals);
  const pad = (hi - lo) * 0.06 || 0.01; lo -= pad; hi += pad;
  const L = 8, R = 64, T = 8, B = 22, w = (W - L - R) / (bars.length + (slot && levels.length ? 1 : 0));
  const y = (p) => T + (H - T - B) * (1 - (p - lo) / (hi - lo));
  ch.barAt = (x) => ch.from + (x - L) / w;
  g.font = '12px "Geist", system-ui, sans-serif';
  g.fillStyle = col('--muted', '#5d6678');
  g.strokeStyle = col('--rule', '#e6e9ef');
  for (let k = 0; k <= 4; k++) {
    const p = lo + (hi - lo) * k / 4, yy = y(p);
    g.beginPath(); g.moveTo(L, yy); g.lineTo(W - R, yy); g.stroke();
    g.fillText(pct(p, 1), W - R + 6, yy + 4);
  }
  // each bar's bracket (the one learnt for its session), like Bollinger bands under the bars, the same on the daily and
  // the 5-minute chart: from the buy up to the take-profit dimmed green, from the stop up to the buy dimmed red (no buy
  // that session: stop to take-profit dimmed blue), each edge a faint line, the buy dashed; a bar without a level breaks
  // its band. Each level holds over its bar, so the bands step from one session's bracket to the next.
  const good = col('--good', '#0b7a54'), bad = col('--bad', '#c2342b'), accent = col('--accent', '#2f5bea'), ink = col('--ink', '#131824');
  const xl = (k) => L + k * w, xr = (k) => L + (k + 1) * w;
  const runsOf = (ok) => {
    const rs = [];
    bars.forEach((b, k) => { if (ok(b)) { if (rs.length && rs[rs.length - 1].end === k - 1) rs[rs.length - 1].end = k; else rs.push({ start: k, end: k }); } });
    return rs;
  };
  const area = (top, bot, color, ok) => {
    for (const r of runsOf((b) => fin(b[top]) && fin(b[bot]) && ok(b))) {
      g.globalAlpha = 0.12; g.fillStyle = color; g.beginPath();
      for (let k = r.start; k <= r.end; k++) g.lineTo(xl(k), y(bars[k][top])), g.lineTo(xr(k), y(bars[k][top]));
      for (let k = r.end; k >= r.start; k--) g.lineTo(xr(k), y(bars[k][bot])), g.lineTo(xl(k), y(bars[k][bot]));
      g.closePath(); g.fill(); g.globalAlpha = 1;
    }
  };
  const edge = (key, color, dash) => {
    g.strokeStyle = color; g.globalAlpha = 0.6; g.setLineDash(dash);
    for (const r of runsOf((b) => fin(b[key]))) {
      g.beginPath(); g.moveTo(xl(r.start), y(bars[r.start][key]));
      for (let k = r.start; k <= r.end; k++) g.lineTo(xl(k), y(bars[k][key])), g.lineTo(xr(k), y(bars[k][key]));
      g.stroke();
    }
    g.setLineDash([]); g.globalAlpha = 1;
  };
  area('tk', 'by', good, () => true), area('by', 'sl', bad, () => true), area('tk', 'sl', accent, (b) => !fin(b.by));
  edge('tk', good, []), edge('sl', bad, []), edge('by', accent, [3, 3]);
  bars.forEach((b, k) => {
    const x = L + k * w + w / 2, up = b.c >= b.o;
    g.strokeStyle = g.fillStyle = up ? good : bad;
    g.beginPath(); g.moveTo(x, y(b.h)); g.lineTo(x, y(b.l)); g.stroke();
    const top = y(Math.max(b.o, b.c)), bot = y(Math.min(b.o, b.c));
    g.fillRect(x - Math.min(10, Math.max(1, w * 0.35)), top, Math.min(20, Math.max(2, w * 0.7)), Math.max(1, bot - top));
  });
  g.fillStyle = col('--muted', '#5d6678');
  g.fillText(bars[0]?.d || '', L, H - 6);
  g.fillText(bars[bars.length - 1]?.d || '', W - R - 70, H - 6);
  // the bracket working, from the buy to now, in the same bands: buy to take-profit dimmed green, stop to buy dimmed
  // red (no buy level: stop to take-profit dimmed blue), each level a line over it
  const x0 = L + from * w, x1 = W - R;
  const slab = (a, b, color) => { if (shown && a != null && b != null) { g.globalAlpha = 0.12; g.fillStyle = color; g.fillRect(x0, y(a), x1 - x0, y(b) - y(a)); g.globalAlpha = 1; } };
  if (lv.limit != null) slab(lv.takeRel, lv.limit, good), slab(lv.limit, lv.stopRel, bad);
  else slab(lv.takeRel, lv.stopRel, accent);
  for (const [name, p, c2] of levels) {
    g.strokeStyle = g.fillStyle = c2; g.setLineDash([5, 4]);
    g.beginPath(); g.moveTo(x0, y(p)); g.lineTo(x1, y(p)); g.stroke(); g.setLineDash([]);
    const wide = g.measureText(name).width, xn = Math.max(L, x0 - wide - 6);
    g.fillStyle = col('--surface', '#ffffff'); g.globalAlpha = 0.85; g.fillRect(xn - 3, y(p) - 8, wide + 6, 16); g.globalAlpha = 1;  // readable over the bars
    g.fillStyle = c2; g.fillText(name, xn, y(p) + 4);
  }
  const at = L + (ch.at - ch.from + 0.5) * w;  // the bar in focus
  g.strokeStyle = ink; g.setLineDash([2, 3]);
  g.beginPath(); g.moveTo(at, T); g.lineTo(at, H - B); g.stroke(); g.setLineDash([]);
}
// The chart's view: n bars from one of them on, the bar in focus one of these.
const within = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
function viewBars(from, n) {
  const ch = state.chart, all = ch.bars.length;
  ch.n = within(Math.round(n), Math.min(10, all), all);
  ch.from = within(Math.round(from), 0, all - ch.n);
  focusBar(within(ch.at, ch.from, ch.from + ch.n - 1));
}
// k times the bars in view, the one in focus kept where it is
function zoom(k) {
  const ch = state.chart;
  if (ch) { const n = within(ch.n * k, Math.min(10, ch.bars.length), ch.bars.length); viewBars(ch.at - (ch.at - ch.from) * n / ch.n, n); }
}
// The chart's focus: one bar, by a finger, the mouse or the arrow keys (the view follows), its line on the chart and its
// numbers below it.
function focusBar(k) {
  const ch = state.chart;
  if (!ch) return;
  ch.at = within(k, 0, ch.bars.length - 1);
  ch.from = within(ch.from, ch.at - ch.n + 1, ch.at);
  drawChart();
  const b = ch.bars[ch.at], said = [['open', b.o], ['high', b.h], ['low', b.l], ['close', b.c], ['buy', b.by], ['take-profit', b.tk], ['stop', b.sl]];
  $('chart-bar').textContent = [b.d, ...said.filter(([, v]) => v != null).map(([n, v]) => `${n} ${pct(v, 1)}`)].join(' · ');
}
const closeChart = () => { $('chart-card').hidden = true; };
const point = (x) => { const ch = state.chart; if (ch) focusBar(within(Math.floor(ch.barAt(x)), ch.from, ch.from + ch.n - 1)); };
let pinch = null;  // the bars under two fingers: they stay under them, apart or along
const fingers = (e) => { const x = $('chart').getBoundingClientRect().left; return [...e.touches].map((t) => t.clientX - x).sort((a, b) => a - b); };
for (const e of ['pointerdown', 'pointermove']) $('chart').addEventListener(e, (x) => { if (!pinch) point(x.offsetX); });
$('chart').addEventListener('touchstart', (e) => { if (e.touches.length === 2 && state.chart) { e.preventDefault(); pinch = fingers(e).map(state.chart.barAt); } }, { passive: false });
$('chart').addEventListener('touchmove', (e) => {
  if (!pinch || e.touches.length !== 2) return;
  e.preventDefault();
  const [a, b] = fingers(e), w = Math.max(1, b - a) / Math.max(0.5, pinch[1] - pinch[0]);
  viewBars(pinch[0] - (a - 8) / w, ($('chart').clientWidth - 72) / w);
}, { passive: false });
for (const e of ['touchend', 'touchcancel']) $('chart').addEventListener(e, (x) => { if (!x.touches.length) pinch = null; });
$('chart').addEventListener('wheel', (e) => { if (e.ctrlKey) { e.preventDefault(); point(e.offsetX); zoom(Math.exp(within(e.deltaY, -50, 50) / 100)); } }, { passive: false });
for (const b of $('chart-zoom').children) b.addEventListener('click', () => zoom(Number(b.dataset.z)));
$('chart').addEventListener('keydown', (e) => {
  if (e.key === 'Escape') return closeChart();
  const k = { '+': 0.5, '=': 0.5, '-': 2, 0: Infinity }[e.key];
  if (k && !e.ctrlKey && !e.metaKey) return zoom(k);
  const n = state.chart?.bars.length, to = { ArrowLeft: state.chart?.at - 1, ArrowRight: state.chart?.at + 1, Home: 0, End: n - 1 }[e.key];
  if (n && to != null) { e.preventDefault(); focusBar(to); }
});
$('chart-close').addEventListener('click', closeChart);
for (const b of $('chart-period').children) b.addEventListener('click', () => { state.period = b.dataset.p; store('deskPeriod', state.period); if (state.open) openChart(...state.open); });
window.addEventListener('resize', drawChart);

// ---- the sections (the menu)
function menuOpen(on) { $('menu-list').hidden = !on; $('menu-toggle').setAttribute('aria-expanded', on ? 'true' : 'false'); }
const VIEWS = { today: 'Today', history: 'History', week: 'Weekly rules' };
function showView(v) {
  if (!VIEWS[v]) v = 'today';
  for (const k in VIEWS) $(`v-${k}`).hidden = v !== k;
  $('menu-current').textContent = VIEWS[v];
  for (const b of document.querySelectorAll('.views button[data-view]')) b.toggleAttribute('aria-current', b.dataset.view === v);
  store('deskView', v);
  if (location.hash !== `#${v}`) history.replaceState(null, '', `#${v}`);
  menuOpen(false);
  if (v === 'history') refreshHistory();
  if (v === 'week') refreshWeek();
}
for (const b of document.querySelectorAll('.views button[data-view]')) b.addEventListener('click', () => showView(b.dataset.view));
$('menu-toggle').addEventListener('click', (e) => { e.stopPropagation(); menuOpen($('menu-list').hidden); });
document.addEventListener('click', (e) => { if (!e.target.closest('.menu')) menuOpen(false); });
document.addEventListener('keydown', (e) => { if (e.key === 'Escape') menuOpen(false); });

// ---- the week's rules on past prices (data/week.json, written by week/replay.synaptic; docs/week.md)
async function refreshWeek() {
  let w;
  try { const r = await fetch('data/week.json', { cache: 'no-cache' }); if (!r.ok) throw new Error(`answered ${r.status}`); w = await r.json(); } catch (e) { $('week-verdict').textContent = `The test is not available: ${e.message}`; return; }
  const day = (d, o) => new Date(`${d}T12:00:00Z`).toLocaleDateString('en-GB', { timeZone: 'UTC', ...o }), from = day(w.from, { month: 'short', year: 'numeric' });
  const passed = w.markets.filter((m) => !m.why).map((m) => m.market);
  $('week-note').textContent = `past prices to the week of ${day(w.lastWeek, { day: 'numeric', month: 'short', year: 'numeric' })}`;
  $('week-verdict').textContent = passed.length ? `The rules pass in ${passed.join(', ')}.` : 'The rules pass in no market, so they get no money.';
  const cells = (s) => [[pct(s.made, 2), `num ${tone(s.made)}`], [pct(s.own, 2), `num ${tone(s.own)}`]];
  table($('week-rows'), [['Market'], ['Cost of a trade', 'num'], [`A week, before ${from}`, 'num'], ['From the picks', 'num'], [`A week, kept aside from ${from}`, 'num'], ['From the picks', 'num'], ['Worst fall', 'num']],
    w.markets.map((m) => [[m.market], [`${(100 * m.cost).toFixed(2)}%`, 'num'], ...cells(m.seen), ...cells(m.kept), [pct(Math.min(m.seen.fall, m.kept.fall), 0), 'num'],
      [m.why ? `no money for the rules here: ${m.why}` : 'the rules may trade here', 'under']]), 'No market tested.');
}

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
// The history, ready to show (store/desk/history.json: the bridge's records merged by day and market by the C++
// tools when the page is published); the page only formats it.
const readHistory = async () => (await eodJson('desk/history.json')) || {};
function renderHistory() {
  const box = $('hist-days');
  box.replaceChildren();
  if (!histData) return;
  const h = histData[state.market] || { days: [], orders: 0, bought: 0, gained: 0 };
  const ret = (r) => (r.state === 'closed' ? pct(r.ret, 2) : r.state === 'open' ? 'open' : r.state);
  const model = (r) => (r.model == null ? '' : ` (model ${typeof r.model === 'number' ? pct(r.model, 2) : r.model})`);
  $('hist-summary').textContent = h.days.length ? `${h.days.length} trading days · ${h.orders} orders · ${h.bought} bought · ${Math.round(100 * h.gained)}% of them gained` : 'Nothing yet: each trading day with an order appears here once it is over.';
  for (const day of h.days) {
    const f = el('details'), s = el('summary');
    s.append(el('span', new Date(`${day.date}T12:00:00Z`).toLocaleDateString('en-GB', { weekday: 'short', day: 'numeric', month: 'short' }), 'when'),
      el('span', `${day.orders} order${day.orders === 1 ? '' : 's'} · ${day.bought} bought`, 'cnt'), el('span', day.ret == null ? '–' : `${pct(day.ret, 2)} a trade`, `money ${tone(day.ret)}`));
    const wrap = el('div', null, 'table-scroll'), t = el('table');
    wrap.append(t);
    table(t, [['Share'], ['Return (model)', 'num'], ['Paid vs model', 'num']], day.rows.map((r) => [[r.share],
      [`${ret(r)}${model(r)}`, `num ${r.state === 'closed' ? tone(r.ret) : ''}`],
      [r.gap == null ? '' : pct(r.gap, 2), `num ${r.gap == null ? '' : r.gap <= 0 ? 'pos' : 'neg'}`]]), '');
    f.append(s, wrap);
    box.append(f);
  }
}

// ---- the reads
// Each section is drawn again only when its own data changed (the files come every minute; most are as they were).
const seen = {};
const changed = (key, v) => { const t = JSON.stringify(v); if (seen[key] === t) return false; seen[key] = t; return true; };
// The bridge's runs (bridge/cloud/runs.json): the connection pill, each market's last run and the Activity list.
let shownRuns = '';
async function refreshRuns() {
  try { state.usage = await eodJson('bridge/cloud/usage.json'); } catch { state.usage = null; }
  try { state.runs = await runs(); state.runsWhy = ''; } catch (e) { state.runs = null; state.runsWhy = /fetch|network/i.test(e.message) ? 'the page could not be reached' : e.message; log(`the desk's data not read: ${e.message}`, false); }
  renderConn();  // its "ago" moves on its own
  if (!changed('runs', state.runs)) return;
  renderMarket();
  const newest = state.runs?.[0]?.at || '';
  if (newest && newest !== shownRuns) {
    // Activity: only what had an outcome (orders placed, a trade, a stop set) or failed, as the bridge marks it
    for (const r of state.runs.slice(0, 15).reverse()) if ((!shownRuns || r.at > shownRuns) && r.active !== false) log(`${new Date(r.at).toLocaleString('en-GB')} · ${stepText(r)}: ${r.summary}`, r.ok);
    shownRuns = newest;
  }
}
async function refreshAccount() {
  try {
    const a = await eodJson('bridge/cloud/account.json');
    if (!changed('account', a)) {  // as it was: only its read's age moves on
      if (state.portfolio?.at) { state.portfolio.age = Math.round((Date.now() - Date.parse(state.portfolio.at)) / 1000); renderPositions(); }
      renderConn(); return;
    }
    state.portfolio = a ? { money: a.money, profit: a.profit, positions: a.positions || [], at: a.at, age: Math.round((Date.now() - Date.parse(a.at)) / 1000) } : { positions: [] };
  } catch (e) { $('pos-note').textContent = `Account not read: ${e.message}`; }
  renderAccount(); renderPositions(); renderAlerts(); renderConn();
}
async function refreshTrades(m) {
  try {
    const s = await eodJson(`bridge/cloud/${m}/state.json`);
    if (!changed(`trades-${m}`, s)) { renderConn(); return; }
    const was = state.trades[m]?.checks?.last;
    if (s?.sessions) state.sessions[m] = s.sessions;  // the calendar's, fresh whatever day the read is
    state.trades[m] = s && s.date === marketDay(m) ? s : { last: s?.date, buys: s?.buys, stopped: s?.stopped, paused: s?.paused, index: s?.index, kept: (s?.held || []).length, shares: [], error: s ? `Nothing read for today yet (last: ${s.date}).` : 'Nothing read for this market yet.' };
    const ck = state.trades[m].checks;
    if (was && ck?.last && ck.last > was && (ck.acted || ck.ok === false)) log(`${new Date(ck.last).toLocaleString('en-GB')} · 5-minute check ${m}: ${ck.ok === false ? 'FAILED' : ck.acted || 'OK'} (${ck.count} today)`, ck.ok !== false);
  } catch (e) { state.trades[m] = { error: e.message, shares: [] }; }
  renderMarkets(); renderPositions(); renderConn(); if (m === state.market) renderMarket();
}
async function refreshNext() {
  await Promise.all(MARKETS.map(async (m) => {
    try { state.next[m] = await fetch(`data/${m.toLowerCase()}.json`, { cache: 'no-cache' }).then((r) => r.json()); } catch { state.next[m] = { orders: [] }; }
  }));
  renderMarkets(); renderPositions(); renderMarket();
}
function refreshAll() {
  refreshRuns(); refreshAccount(); refreshNext();
  for (const m of MARKETS) refreshTrades(m);
}

renderMarkets(); renderMarket(); renderPositions();
showView(location.hash.slice(1) || stored('deskView', 'today'));
refreshAll();
setInterval(() => { if (!document.hidden) renderMarkets(); }, 15000);
setInterval(() => { if (!document.hidden) { refreshRuns(); refreshAccount(); } }, 60000);
setInterval(() => { if (!document.hidden) for (const m of MARKETS) refreshTrades(m); }, 60000);
setInterval(() => { if (!document.hidden) { refreshNext(); } }, 10 * 60000);
