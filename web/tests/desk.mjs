// Browser test of the trading desk (web/index.html) in headless Chromium against scripted data: node web/tests/desk.mjs
// The scripted data is the bridge's whole records; the page is given what tools/public.mjs publishes of them, and nothing of
// the account's size may be in it.
// The desk's data is published with the page (store/: the bridge's records from svr-net/eod), read without a key: the
// connection pill from the bridge's runs, the positions, a market's Today, the positions held under
// their bracket, the history (as the C++ tools publish it), an old day, and the data not reachable.
// No page errors, no key asked for, and no request leaves for anywhere but this server.
// Environment: PLAYWRIGHT_MODULE (path to playwright's index.mjs), CHROMIUM_PATH.
import http from 'node:http';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import * as shown from '../../tools/public.mjs';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || 'playwright');
const types = { '.html': 'text/html', '.js': 'text/javascript', '.css': 'text/css', '.json': 'application/json' };
const server = http.createServer((req, res) => {
  const url = decodeURIComponent(new URL(req.url, 'http://x').pathname);
  const file = path.join(root, url === '/' ? 'index.html' : url);
  if (!file.startsWith(root) || !fs.existsSync(file) || fs.statSync(file).isDirectory()) { res.writeHead(404); res.end(); return; }
  res.writeHead(200, { 'content-type': types[path.extname(file)] || 'application/octet-stream' });
  fs.createReadStream(file).pipe(res);
});
await new Promise((r) => server.listen(0, '127.0.0.1', r));
const base = `http://127.0.0.1:${server.address().port}`;

const today = new Intl.DateTimeFormat('en-CA', { timeZone: 'Europe/London' }).format(new Date());
const now = new Date().toISOString();
const files = {
  'bridge/cloud/runs.json': JSON.stringify([{ at: now, step: 'hold place', market: 'UK', ok: true, summary: 'UK multi-day book (place): 2 held', lines: [], active: true },
    { at: new Date(Date.now() - 60000).toISOString(), step: 'close', market: 'INDEX', ok: true, summary: 'INDEX close: nothing held', active: false },
    { at: new Date(Date.now() - 120000).toISOString(), step: 'intraday', market: 'EU', ok: true, summary: 'EU 5-minute bars: 15 of 68 shares', active: true }]),
  // as the bridge gives them: the account's tiles, each market's day at a glance and its held rows worked out in C++
  'bridge/cloud/account.json': JSON.stringify({ at: now, account: { 'NetLiquidation:GBP': '10234.5' },
    tiles: [{ label: 'Net liquidation', value: 10234.5, currency: 'GBP', profit: false }, { label: 'Cash', value: 6000, currency: 'GBP', profit: false },
      { label: 'Position profit', value: 15.25, currency: 'GBP', profit: true }, { label: 'Realised today', value: -8.4, currency: 'GBP', profit: true }],
    positions: [{ symbol: 'AAA', exchange: 'LSE', currency: 'GBP', qty: 10, avgCost: 349.5, price: 351, value: 3510, unrealized: 15 }] }),
  'bridge/cloud/INDEX/state.json': JSON.stringify({ market: 'INDEX', date: today, shares: [], held: [], buys: 'near',
    index: { fund: 'QQQ', index: 'IBUST100', weak: 0.1, stop: 4, day: { date: '2026-12-29', at: 0.62 }, test: { bought: 163, won: 109, after: 0.0045, from: '2019-01-07' } } }),
  // an earlier day's states: the switch and what IBKR charges still hold
  'bridge/cloud/US/state.json': JSON.stringify({ market: 'US', date: '2026-12-10', shares: [], held: [], buys: 'near' }),
  'bridge/cloud/EU/state.json': JSON.stringify({ market: 'EU', date: '2026-12-10', shares: [], held: [], charge: 4 }),
  'bridge/cloud/UK/state.json': JSON.stringify({ market: 'UK', date: today, checks: { day: today, count: 42, last: now, ok: true, every: 5, searched: 412, fault: '' },
    sessions: [{ day: today, opens: new Date(Date.now() - 3600e3).toISOString(), closes: new Date(Date.now() + 7200e3).toISOString() }],
    shares: [{ ticker: 'AAA', currency: 'GBP', state: 'bought, held', bought: 10, buy: 349.5, sold: 0, held: 10, pnl: 0, open: 15 }],
    day: { pnl: 15, currency: 'GBP', bought: 1, held: 1 },
    held: [{ ticker: 'AAA', qty: 10, since: '2026-12-02', entry: 349.5, price: 351, take: 372.1, stop: 302.4, takeRel: 0.0601, stopRel: -0.1385, session: '2 of 2', open: 15, ret: 0.0043, p: 0.29, status: 'stop and take-profit working', protected: true }] }),
  // each daily bar with its day's learnt bracket (the buy, the take-profit, the stop: the scan's), the first day without
  'charts/UK.json': JSON.stringify({ AAA: [...Array.from({ length: 26 }, (_, i) => [`2026-11-${String(i + 1).padStart(2, '0')}`, 0, 0.01, -0.01, 0]), ['2026-11-27', -0.02, -0.01, -0.03, -0.015], ['2026-11-30', -0.015, 0.005, -0.02, -0.01, -0.02, 0.01, -0.04], ['2026-12-01', -0.01, 0.01, -0.012, 0.0, -0.01, 0.02, -0.03]] }),
  'charts5/UK.json': JSON.stringify({ AAA: [['12-07 16:20', -0.002, 0.001, -0.003, -0.001, -0.004, 0.012, -0.02], ['12-07 16:25', -0.001, 0.0, -0.002, 0.0, -0.004, 0.012, -0.02]] }),
  // the history as the C++ tools publish it (ofm_scan desk, from the bridge's records: BBB's day in its state copy, AAA's in
  // bridge/cloud/history.jsonl)
  'desk/history.json': JSON.stringify({ UK: { days: [
    { date: '2026-11-27', orders: 0, bought: 1, pnl: { GBP: -35 }, net: -35, rows: [{ share: 'AAA', state: 'closed', ret: -0.01, pnl: -35, commission: 3, currency: 'GBP' }] },
    { date: '2026-11-20', orders: 0, bought: 1, pnl: { GBP: 12 }, net: 12, rows: [{ share: 'BBB', state: 'closed', ret: 0.02, pnl: 12, commission: 3, currency: 'GBP' }] }],
  orders: 0, bought: 2, gained: 0.5, total: { GBP: -23 } } }),
};
// the scan's market files (data/<market>.json), every market's its own (a real file of the repository's would make the
// tests hang on the scans' latest books): the US with no money, the EU's money placing two of its three orders at the
// open (the third waits for money)
const order = (ticker, placed, capital) => ({ ticker, limit: -0.01, takeBuy: 0.02, stopBuy: -0.02, days: 1, probs: { final: 0.2 }, expected: 0.003, placed, capital });
const data = {
  // the week's rules (week/replay.synaptic's file): one market passes, one does not
  '/data/week.json': JSON.stringify({ from: '2026-07-01', lastWeek: '2026-12-21', places: 20, stop: 0, markets: [
    { market: 'US', cost: 0.0012, seen: { weeks: 444, made: 0.0051, own: 0.0031, ownT: 2.4, fall: -0.285 }, kept: { weeks: 25, made: 0.0021, own: 0.001, ownT: 0.2, fall: -0.37 }, why: '' },
    { market: 'UK', cost: 0.0115, seen: { weeks: 442, made: -0.0098, own: -0.0106, ownT: -19, fall: -0.99 }, kept: { weeks: 25, made: -0.0158, own: -0.0164, ownT: -6, fall: -0.33 }, why: 'it lost' }] }),
  // (its orders kept apart; the newest split gives it a share of nothing, 2.4e-129 as a split's weights come: none, not
  // its kept orders at 0 each, 18 Dec)
  '/data/us.json': JSON.stringify({ asOf: '2026-12-11', near: { order: 5000, commission: 1, bought: 90, after: 0.008, under: { fund: 'FRA:SXR8', now: false } }, budget: { total: 0, trades: 10, amount: 0, share: 0, full: 10000, currency: 'USD' }, orders: [], unfunded: [order('UUU', true, 0), order('VVV', true, 0)] }),
  // the UK's next session: a placed order (the page's tests do not hang on the day's real orders, which can be none)
  '/data/uk.json': JSON.stringify({ asOf: '2026-12-11', budget: { total: 20000, trades: 2, amount: 10000, share: 0.5, currency: 'GBP' },
    orders: [{ ...order('AAA', true, 10000), rank: 1, of: 40, sigma: 0.02, fill: 0.3, ifFilled: 0.01, cost: 0.002, probs: { final: 0.2, take: 0.3, stop: 0.2 } }] }),
  '/data/eu.json': JSON.stringify({ asOf: '2026-12-11', templates: { bought: 420, won: 223, after: 0.0013, luck: { bought: 0, won: 0, after: 0 }, least: 0.0005, best: { ticker: 'AMS:EEE', promise: -0.0012 }, templates: [], next: [] }, near: { order: 1190, commission: 1.37, bought: 280, after: 0.0032 }, budget: { total: 100, trades: 2, amount: 50, share: 0.35, currency: 'EUR' },
    orders: [order('EEA', true, 60), order('EEB', false, 50), order('EEC', true, 30)] }),
  // APAC's own scan gave it no money (its orders kept apart), the newest split (its own, the only one) 20%: placed
  '/data/apac.json': JSON.stringify({ asOf: '2026-12-11', night: { bought: 784, won: 398, after: 0.004, real: { bought: 171, after: 0.007 }, pays: true, picks: [{ ticker: 'ASX:NNN', promise: 0.005, why: 'often up at night' }, { ticker: 'ASX:MMM', promise: 0.004, why: '' }], last: [{ bought: '2026-12-08', sold: '2026-12-09', ticker: 'ASX:OOO', after: -0.0123 }, { bought: '2026-12-09', sold: '2026-12-10', ticker: 'ASX:NNN', after: 0.0344 }] },
    templates: { bought: 3929, won: 1850, after: 0.0031, luck: { bought: 146, won: 29, after: -0.0048 }, least: 0.001, best: { ticker: 'ASX:NNN', promise: 0.0014 }, templates: [{ kind: 'chart', shape: [1, 0.6, 0.1], seen: 23117, over: 0.0006 }, { kind: 'nights', shape: [0.5, 0.4, 0.2], seen: 39940, over: -0.0017 }],
      next: [{ ticker: 'ASX:NNN', promise: 0.0014, chart: [0.9, 0.5, 0.2], like: [1, 0.6, 0.1], nights: [0.5, 0.8, 1], nightsLike: [0.5, 0.7, 0.9] }] }, budget: { total: 0, trades: 2, amount: 0, share: 0, full: 10000, currency: 'AUD', at: '2026-12-13T22:00:00Z', split: { APAC: 0.2, UK: 0.5, US: 2.4e-129 } },
    orders: [], unfunded: [order('PPP', true, 3000), order('QQQ', true, 3000)] }),
  // INDEX: its own book too, so no real file of the repository's (the scans' own newer split) takes part
  '/data/index.json': JSON.stringify({ asOf: '2026-12-11', budget: { total: 0, trades: 0, amount: 0, share: 0, currency: 'EUR' }, orders: [] }),
};
// a file of the store as the page gets it (the pages workflow: tools/public.mjs)
const risk = { day: today, start: 10132.17, last: 10234.5, peak: 10500, low: false }, start = { day: '2026-11-29', value: 10500, currency: 'GBP' };
const published = (p, files) => {
  const how = p === 'bridge/cloud/account.json' ? (a) => shown.account(a, risk, start) : p === 'bridge/cloud/runs.json' ? shown.runs : p === 'desk/history.json' ? shown.history : p.endsWith('/state.json') ? shown.state : null;
  return how ? JSON.stringify(how(JSON.parse(files[p]))) : files[p];
};
const outside = [];

const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const ctx = await browser.newContext({ viewport: { width: 1300, height: 1000 } });
await ctx.addInitScript(() => { try { localStorage.setItem('deskMarket', 'UK'); } catch { /* none */ } });
// the page's store/ (what the Pages workflow publishes) from `files`; everything else of this server as it is
const serve = (files, data) => async (route) => {
  const u = new URL(route.request().url());
  if (u.origin === base && u.pathname.startsWith('/store/')) {
    const p = u.pathname.slice('/store/'.length);
    return p in files ? route.fulfill({ status: 200, contentType: 'text/plain', body: published(p, files) }) : route.fulfill({ status: 404, body: '' });
  }
  if (u.origin === base && u.pathname in data) return route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify(shown.book(JSON.parse(data[u.pathname]))) });
  if (u.origin === base) return route.continue();
  if (u.hostname === 'fonts.googleapis.com' || u.hostname === 'fonts.gstatic.com') return route.fulfill({ status: 200, body: '' });
  outside.push(u.href);
  return route.abort();
};
await ctx.route('**/*', serve(files, data));

let failed = 0;
const page = await ctx.newPage();
const errors = [];
page.on('pageerror', (e) => errors.push(e.message));
page.on('dialog', (d) => d.accept());
const step = async (name, fn) => { try { await fn(); console.log(`ok   ${name}`); } catch (e) { failed++; console.log(`FAIL ${name}: ${e.message}`); } };
await step('of the account\'s money only its totals published: no account number, price, quantity, share\'s profit or fee', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'desk-'));
  const put = (f, text) => { fs.mkdirSync(path.dirname(path.join(dir, f)), { recursive: true }); fs.writeFileSync(path.join(dir, f), text); };
  for (const [f, text] of Object.entries(files)) put(`store/${f}`, text);
  for (const [f, text] of Object.entries(data)) put(f.slice(1), text);
  put('store/bridge/cloud/account.json', JSON.stringify({ ...JSON.parse(files['bridge/cloud/account.json']), account: { AccountCode: 'DU7654321', 'NetLiquidation:GBP': '10234.5' }, later: 10234.5 }));
  put('store/bridge/cloud/history.jsonl', '{"pnl":7777}');
  put('store/bridge/risk-state.json', JSON.stringify(risk));
  put('store/bridge/start.json', JSON.stringify(start));
  put('store/bridge/cloud/UK/extra.json', '{"qty":7777}');
  put('store/bridge/cloud/runs.json', JSON.stringify([{ at: now, step: 'hold close', market: 'UK', ok: true, summary: 'UK multi-day book (close): 2 held: BRK.B: sell 990 at 7777.5, 3IN: stop at 93.25 (6.5% under)', lines: ['7777'] }]));
  put('data/budget-uk.json', JSON.stringify({ market: 'UK', share: 0.05, total: 7777, amount: 7777, record: { '2026-12-11': 0.01 } }));
  shown.site(dir);
  const left = fs.readdirSync(dir, { recursive: true }).filter((f) => f.endsWith('.json') || f.endsWith('.jsonl')).map((f) => [f, fs.readFileSync(path.join(dir, f), 'utf8')]);
  for (const [f, whole] of left) {
    if (f.includes('charts')) continue;  // moves already
    let text = whole;
    if (f.endsWith('account.json')) {
      const { money, ...rest } = JSON.parse(whole);
      if (JSON.stringify(money) !== '{"currency":"GBP","worth":10234.5,"cash":6000,"unsold":15.25,"sold":-8.4}') throw new Error(`the totals: ${JSON.stringify(money)}`);
      text = JSON.stringify(rest);
    }
    const hit = /DU\d|10234|10132|10500|7777|349\.5|372\.1|302\.4|93\.25|\b990\b/.exec(text) ||
      (f.startsWith('store') ? /"(?:account|tiles|qty|value|price|avgCost|unrealized|entry|pnl|open|fees|commission|net|charge|lines|later|take|total)":/ : /"(?:capital|maxCapital|total|amount|full)":(?!1\b(?!\.)|0\b)|"(?:order|commission)":/).exec(text);
    if (hit) throw new Error(`${f}: ${hit[0]}`);
  }
  if (left.some(([f]) => /jsonl|extra|risk|start/.test(f))) throw new Error('a file not named is published');
  const said = JSON.parse(left.find(([f]) => f.endsWith('runs.json'))[1])[0].summary;
  if (said !== 'UK multi-day book (close): 2 held: BRK.B: sell # at #, 3IN: stop at # (6.5% under)') throw new Error(said);
  if (JSON.parse(left.find(([f]) => f.endsWith('budget-uk.json'))[1]).record['2026-12-11'] !== 0.01) throw new Error('the record the other scans read is gone');
  fs.rmSync(dir, { recursive: true });
});
await page.goto(`${base}/#today`);

await step('the account\'s tiles: its totals in money, under each its part in per cent; no bridge status', async () => {
  await page.waitForFunction(() => /bridge ran hold place UK/.test(document.getElementById('conn').textContent) && document.getElementById('conn').offsetHeight === 0 && !document.querySelector('header .pill') &&
    [...document.querySelectorAll('#account .tile')].map((t) => t.textContent).join(' | ') === 'Net liquidation£10,234.50+1.01% today-2.53% since 29 Nov | Cash£6,000.00 | Position profit+£15.25+0.15% of account | Realised today-£8.40-0.08% of account', null, { timeout: 15000 });
  if (shown.profit({ tiles: [] }, risk, start) !== null || shown.money({ tiles: [] }) !== null || shown.profit({ tiles: [{ label: 'Net liquidation', value: 100 }] }, null, null).today !== null) throw new Error('a tile without its numbers');
});
await step('a failed run of the bridge is said above the tiles', async () => {
  const saved = files['bridge/cloud/runs.json'];
  files['bridge/cloud/runs.json'] = JSON.stringify([{ at: now, step: 'hold place', market: 'UK', ok: false, summary: 'no connection', active: true }]);
  const p7 = await ctx.newPage();
  p7.on('pageerror', (e) => errors.push(e.message));
  await p7.goto(base);
  await p7.waitForFunction(() => /bridge failed hold place UK/.test(document.getElementById('conn').textContent) && document.getElementById('conn').offsetHeight > 0 && document.querySelector('#account .tile'), null, { timeout: 15000 });
  await p7.close();
  files['bridge/cloud/runs.json'] = saved;
});
await step('Activity: only what had an outcome (an action with nothing to do not listed)', async () => {
  await page.waitForFunction(() => /hold place UK: UK multi-day book/.test(document.getElementById('log').textContent), null, { timeout: 15000 });
  if (/nothing held/.test(await page.textContent('#log'))) throw new Error('an inactive action listed');
});
await step('Activity: a data step says it downloaded bars, not that it traded', async () => {
  await page.waitForFunction(() => /downloaded EU 5-minute bars: EU 5-minute bars: 15 of 68 shares/.test(document.getElementById('log').textContent), null, { timeout: 15000 });
});
await step('the next session as the bridge has it: no orders without money, the money placing what fits, the rest waiting', async () => {
  await page.waitForFunction(() => { const us = document.querySelector('#markets button[data-m="US"]').textContent, eu = document.querySelector('#markets button[data-m="EU"]').textContent;
    return /0 next/.test(us) && !/waiting/.test(us) && /2 next · 1 waiting/.test(eu); }, null, { timeout: 15000 });
  // a market sized on the newest split: its kept orders placed at its share of the whole (20% of it: 10% each)
  await page.waitForFunction(() => /4 next/.test(document.querySelector('#markets button[data-m="APAC"]').textContent) && !/waiting/.test(document.querySelector('#markets button[data-m="APAC"]').textContent), null, { timeout: 15000 });
  await page.click('#markets button[data-m="APAC"]');
  await page.waitForFunction(() => { const t = document.getElementById('next').textContent, n = document.getElementById('next-note').textContent; return /PPP/.test(t) && /QQQ/.test(t) && /· 10\.0% of the money traded/.test(t) && /The market's money \(20\.0% of the money traded\)/.test(n) && /NNN.*bought 10 minutes before the close, sold at the next open · often up at night/.test(t) && /bought on the paper account\. Its test: 784 trades, 398 won, .0\.40% each/.test(n); }, null, { timeout: 10000 });
  await page.waitForFunction(() => /ASX:NNN.3\.44%9 Dec 202610 Dec 2026overnightASX:OOO.1\.23%8 Dec 20269 Dec 2026overnight/.test(document.getElementById('tests-rows').textContent) && !document.getElementById('tests').hidden, null, { timeout: 10000 });
  // what winning shares looked like, and the one that looks so now: its two shapes, each over the one it is the closest to
  await page.waitForFunction(() => { const t = document.getElementById('templates'), drawn = (q) => t.querySelectorAll(q).length; return !t.hidden && /over \+0\.10% now.*\+0\.31% a trade after costs over 3,929 trades.*-0\.48% over 146/.test(t.textContent) && /\+0\.06% a nightseen 23,117 times/.test(t.textContent) && /ASX:NNN\+0\.14%/.test(document.getElementById('like').textContent) && /trades enough for it at the close and the open/.test(document.getElementById('like-note').textContent) && drawn('figure svg path') === 2 && drawn('#like svg path') === 4; }, null, { timeout: 10000 });
  // a market where no share promises enough: said, with the best there is
  await page.click('#markets button[data-m="EU"]');
  await page.waitForFunction(() => document.getElementById('like').textContent === 'None now. The best, AMS:EEE, is expected to make -0.12%.' && /luck alone: no trade/.test(document.getElementById('templates-note').textContent), null, { timeout: 10000 });
  await page.click('#markets button[data-m="US"]');
  await page.waitForFunction(() => /No orders: no money for this market/.test(document.getElementById('next').textContent) && /only buys near the close.*no buys while its index fund \(SXR8\) is over its 200-day average.*90 trades/.test(document.getElementById('next-note').textContent) && document.getElementById('templates').hidden, null, { timeout: 10000 });
  await page.click('#markets button[data-m="INDEX"]');
  await page.waitForFunction(() => /an index CFD \(IBUST100\).*lowest 10% of its range.*ended at 62% of its range.*since 2019.*163 trades, 109 won, .0\.45% each/.test(document.getElementById('next-note').textContent) && /Decided once New York has closed/.test(document.getElementById('next').textContent) &&
    document.querySelector('#markets button[data-m="INDEX"]').title === document.querySelector('#markets button[data-m="US"]').title, null, { timeout: 10000 });
  files['bridge/cloud/INDEX/state.json'] = JSON.stringify({ market: 'INDEX', date: today, shares: [], held: [], buys: false });
  await page.waitForFunction(() => /New buys are switched off/.test(document.getElementById('next-note').textContent), null, { timeout: 90000 });
  await page.click('#markets button[data-m="EU"]');
  await page.waitForFunction(() => { const t = document.getElementById('next').textContent;
    return /placed near the open · 21\.0% of the money traded/.test(t) && /waiting for money/.test(t) && /the 1 waiting are bought only as money frees up.*one more share a day.*while it still pays at what IBKR charges.*280 trades, .0\.32% each/.test(document.getElementById('next-note').textContent); }, null, { timeout: 10000 });
  await page.click('#markets button[data-m="UK"]');
});
await step('the positions from bridge/cloud/account.json: each share and its move, no money', async () => {
  await page.waitForFunction(() => { const t = document.getElementById('positions').textContent; return /AAA/.test(t) && /\+0\.43%/.test(t) && !/349|GBP/.test(t) ; }, null, { timeout: 15000 });
});
await step('Today from bridge/cloud/UK/state.json', async () => {
  await page.waitForFunction(() => /bought, held/.test(document.getElementById('today-rows').textContent), null, { timeout: 15000 });
});
await step("the markets' clocks from the bridge's calendar (its sessions): the UK open, closing in 2 hours", async () => {
  await page.waitForFunction(() => { const b = document.querySelector('#markets button[data-m="UK"]');
    return b && /^closes in (1 h 59 min|2 h 0 min)$/.test(b.title) && b.querySelector('.sess')?.textContent === 'open'; }, null, { timeout: 15000 });
});
await step('Today: a share bought today and held under its bracket in one row: the take-profit and stop working, its second session', async () => {
  await page.waitForFunction(() => { const t = document.getElementById('today-rows'), r = [...t.querySelectorAll('tbody tr')].filter((x) => /AAA/.test(x.textContent));
    return r.length === 1 && /^bought, held/.test(r[0].nextElementSibling?.querySelector('td.under')?.textContent) && ![...t.querySelectorAll('th')].some((x) => x.textContent === 'State') && /\+6\.0%/.test(r[0].textContent) && /-13\.9%/.test(r[0].textContent) && /2 of 2/.test(r[0].textContent)
      && /\+0\.43%/.test(r[0].textContent) && !document.getElementById('held') && /checks every 5 minutes/.test(document.getElementById('today-note').textContent); }, null, { timeout: 15000 });
});
await step("a chart: a held share's bars as moves from its last close, its take-profit and stop on it, daily and 5-minute", async () => {
  await page.click('#today-rows tbody td.link');
  await page.waitForFunction(() => /29 daily bars from IBKR, as moves from the last close \(no prices published\) · the bracket as bands \(each session's learnt one, stepping at every 5-minute check that moved it\): buy to take-profit green, stop to buy red, the buy dashed · the bracket working, from the buy \(2026-12-02\)/.test(document.getElementById('chart-note').textContent), null, { timeout: 15000 });
  await page.waitForFunction(() => { const t = document.getElementById('params-trade').textContent;
    return !/Paid/.test(t) && /Session.*2 of 2/.test(t) && /Stop at IBKR, from now.*-13\.9%/.test(t); }, null, { timeout: 15000 });
  await page.click('#chart-period button[data-p="5min"]');
  await page.waitForFunction(() => /2 5-minute bars from IBKR, the last 3 sessions, as moves from the last close \(no prices published\) · the bracket as bands \(each session's learnt one, stepping at every 5-minute check that moved it\): buy to take-profit green, stop to buy red/.test(document.getElementById('chart-note').textContent), null, { timeout: 15000 });
  await page.click('#chart-period button[data-p="daily"]');
  await page.waitForFunction(() => /29 daily bars from IBKR/.test(document.getElementById('chart-note').textContent), null, { timeout: 15000 });
  await page.click('#chart-close');
});
await step('the chart in focus: a bar by the arrow keys and by touch, its numbers below it; Escape closes it', async () => {
  await page.click('#today-rows tbody td.link');
  const bar = (d) => page.waitForFunction((x) => document.activeElement.id === 'chart' && document.getElementById('chart-bar').textContent.startsWith(x), d, { timeout: 10000 });
  await bar('2026-12-01 · open -1.0% · high +1.0% · low -1.2% · close +0.0%');
  await page.keyboard.press('ArrowLeft');
  await bar('2026-11-30');
  await page.click('#chart', { position: { x: 12, y: 100 } });
  await bar('2026-11-01');
  await page.keyboard.press('Escape');
  if (!await page.evaluate(() => document.getElementById('chart-card').hidden)) throw new Error('still open');
});
await step('the chart zoomed: half the bars round the one in focus, the arrow keys move it along, and all of them back', async () => {
  await page.click('#today-rows tbody td.link');
  const bar = (d) => page.waitForFunction((x) => document.getElementById('chart-bar').textContent.startsWith(x), d, { timeout: 10000 });
  await bar('2026-12-01');
  const first = async (d) => { await page.click('#chart', { position: { x: 12, y: 100 } }); await bar(d); };
  await page.click('#chart-zoom button[aria-label="Zoom in"]');
  await first('2026-11-15');  // half of the 29
  await page.keyboard.press('ArrowLeft');
  await bar('2026-11-14');
  await page.keyboard.press('0');
  await first('2026-11-01');
  await page.click('#chart-close');
});
await step('the next session: every market\'s orders in one list, each with its market and when it is bought', async () => {
  await page.waitForFunction(() => { const tr = [...document.querySelectorAll('#orders tbody tr')].map((r) => [...r.cells].map((c) => c.textContent).join('|')), rows = tr.filter((_, i) => i % 2 === 0).map((r, i) => `${r}|${tr[2 * i + 1]}`);
    return rows.some((r) => /^ASX:NNN\|.*\|\+0\.500%\|APAC · sold at the next open$/.test(r)) && rows.some((r) => /^EEA\|.*\|EU · sold /.test(r)) && !rows.some((r) => /^(UUU|EEB)\|/.test(r)) && document.getElementById('orders-note').textContent.startsWith(`${rows.length} orders in all markets`); }, null, { timeout: 10000 });
});
await step('the next session: how long each order may be held', async () => {
  await page.waitForFunction(() => /Held up to/.test(document.getElementById('next').textContent), null, { timeout: 15000 });
});
await step("an order's parameters beside its chart: its learnt trade and the model's", async () => {
  await page.click('#next tbody td.link');
  await page.waitForFunction(() => { const t = document.getElementById('params-trade').textContent, m = document.getElementById('params-model').textContent;
    return /Buy limit from the close/.test(t) && /Take-profit/.test(t) && /Chance the buy fills/.test(t) && /Expected after costs/.test(t) && (/Held at most/.test(m) || /does not carry/.test(m)); }, null, { timeout: 15000 });
  await page.click('#chart-close');
});
await step('another market (EU): nothing held there, and back', async () => {
  await page.click('#markets button[data-m="EU"]');
  await page.waitForFunction(() => /Nothing traded or held in this market today|Nothing read/.test(document.getElementById('today-rows').textContent), null, { timeout: 10000 });
  await page.click('#markets button[data-m="UK"]');
  await page.waitForFunction(() => /AAA/.test(document.getElementById('today-rows').textContent), null, { timeout: 10000 });
});
await step('colours: only the page\'s blue, green and red and their tints; no heading over an empty table', async () => {
  await page.click('#markets button[data-m="EU"]');
  await page.waitForFunction(() => /^Nothing (?:traded|read)/.test(document.getElementById('today-rows').textContent) && !document.querySelector('#today-rows th'), null, { timeout: 10000 });
  await page.click('#markets button[data-m="UK"]');
  await page.waitForFunction(() => document.querySelector('#today-rows th'), null, { timeout: 10000 });
  await page.waitForTimeout(300);  // the border's fade
  const other = await page.evaluate(() => {
    const css = getComputedStyle(document.documentElement), rgb = (v) => { const h = css.getPropertyValue(v).trim(); return [1, 3, 5].map((i) => parseInt(h.slice(i, i + 2), 16)).join(', '); };
    const own = ['--accent', '--accent-soft', '--good', '--good-soft', '--bad', '--bad-soft', '--lead', '--lead-muted'].map((v) => `rgb(${rgb(v)})`);
    return [...document.querySelectorAll('body, body *')].flatMap((x) => { const c = getComputedStyle(x);
      return [c.color, c.backgroundColor, c.borderTopColor].filter((v) => { const n = v.match(/[\d.]+/g).map(Number); return n[3] !== 0 && Math.max(...n.slice(0, 3)) - Math.min(...n.slice(0, 3)) > 34 && !own.includes(v); }).map((v) => `${x.tagName}.${x.className}: ${v}`); });
  });
  if (other.length) throw new Error(other.slice(0, 3).join('; '));
});
await step('alive: a held share\'s last sessions as a line, an open market\'s session filling up, a changed total counting to its new value', async () => {
  await page.waitForFunction(() => /^AAA, last 3 sessions: \+0\.1%$/.test(document.querySelector('#positions .spark')?.getAttribute('aria-label')), null, { timeout: 10000 });
  const gone = await page.evaluate(() => ['UK', 'US'].map((m) => parseInt(document.querySelector(`#markets [data-m="${m}"] .gone i`).style.width, 10)));
  if (gone[0] < 30 || gone[0] > 40 || gone[1] !== 0) throw new Error(`the sessions gone: ${gone}`);
  const saved = files['bridge/cloud/account.json'], p8 = await ctx.newPage(), value = () => p8.textContent('#account .tile:first-child .v');
  p8.on('pageerror', (e) => errors.push(e.message));
  await p8.clock.install();
  await p8.goto(base);
  await p8.waitForSelector('#account .tile');
  if (await value() !== '£10,234.50') throw new Error(`at first ${await value()}`);
  const a = JSON.parse(saved);
  a.tiles[0].value = 10334.5;
  files['bridge/cloud/account.json'] = JSON.stringify({ ...a, at: new Date(Date.now() + 1000).toISOString() });
  await p8.clock.runFor(61000);
  await p8.waitForSelector('#account .tile:first-child .moved-up', { timeout: 10000 });
  await p8.clock.runFor(1500);
  if (await value() !== '£10,334.50') throw new Error(`then ${await value()}`);
  await p8.close();
  files['bridge/cloud/account.json'] = saved;
});
await step('a share under its heading (the cell to tap padded as the others)', async () => {
  const left = await page.evaluate(() => ['th', 'td'].map((c) => getComputedStyle(document.querySelector(`#positions ${c}`)).paddingLeft));
  if (left[0] !== left[1] || left[0] === '0px') throw new Error(`the heading ${left[0]}, the share ${left[1]}`);
});
await step('positions first, before the market tiles, each with its market, session, bracket and protection status', async () => {
  await page.waitForFunction(() => {
    const pos = document.getElementById('positions'), mk = document.getElementById('markets');
    const heads = [...pos.querySelectorAll('th')].map((x) => x.textContent);
    const under = pos.querySelector('tbody tr:nth-child(2) td.under');
    return !heads.includes('Status') && under?.textContent === 'stop and take-profit working' && under.colSpan === heads.length && heads.includes('Market') && heads.includes('Session') && (pos.compareDocumentPosition(mk) & Node.DOCUMENT_POSITION_FOLLOWING);
  }, null, { timeout: 10000 });
});
await step("a market's share buying paused by its loss budget: said in that market", async () => {
  const saved = files['bridge/cloud/UK/state.json'];
  files['bridge/cloud/UK/state.json'] = JSON.stringify({ ...JSON.parse(saved), buys: false, paused: 'its shares lost 0.6% of the account in 90 days (0.5% at most)' });
  const p7 = await ctx.newPage();
  p7.on('pageerror', (e) => errors.push(e.message));
  await p7.goto(base);
  await p7.waitForFunction(() => /^No new shares in this market for now: its shares lost 0\.6% of the account/.test(document.getElementById('next-note').textContent), null, { timeout: 10000 });
  await p7.close();
  files['bridge/cloud/UK/state.json'] = saved;
});
await step('a market that buys nothing: its card says why, and when it next can', async () => {
  // its own data and pages, so no other page reads them
  const mine = { ...files }, plans = { ...data }, own = await browser.newContext({ viewport: { width: 1300, height: 1000 } }), plan = (m, x = {}) => { plans[`/data/${m}.json`] = JSON.stringify({ asOf: '2026-12-30', budget: { total: 100, trades: 1, amount: 100, share: 0.05, currency: 'GBP' }, orders: [], ...x }); };
  const day = (d, o, c) => ({ day: d, opens: `${d}T${o}:00Z`, closes: `${d}T${c}:00Z` });
  const uk = [day('2026-12-31', '08:00', '12:30'), day('2027-01-04', '08:00', '16:30'), day('2027-01-05', '08:00', '16:30')];
  const us = [day('2026-12-30', '14:30', '21:00'), day('2026-12-31', '14:30', '21:00'), day('2027-01-04', '14:30', '21:00'), day('2027-01-05', '14:30', '21:00')];
  const put = (m, x) => { mine[`bridge/cloud/${m}/state.json`] = JSON.stringify({ market: m, date: '2026-12-31', shares: [], held: [], sessions: m === 'US' ? us : uk, ...x }); };
  const near = { bought: 65, after: 0.003, under: { fund: 'FRA:SXR8', now: false } }, index = { fund: 'QQQ', index: 'IBUST100', weak: 0.1, stop: 4, day: { date: '2026-12-30', at: 0.34 }, test: { bought: 163, won: 109, after: 0.0045, from: '2019-01-07' } };
  put('UK', { buys: true }), put('EU', { buys: true }), put('US', { buys: 'near' }), put('APAC', { buys: false }), put('INDEX', { buys: 'near', index });
  plan('uk'), plan('eu', { orders: [order('EEA', true, 60)] }), plan('us', { near }), plan('apac'), plan('index');
  mine['bridge/cloud/account.json'] = JSON.stringify({ ...JSON.parse(files['bridge/cloud/account.json']), positions: [] });
  await own.route('**/*', serve(mine, plans));
  // a browser that puts a comma after the weekday ('Mon, 4 Jan'), as some versions do
  await own.addInitScript(() => { const f = Intl.DateTimeFormat.prototype, get = Object.getOwnPropertyDescriptor(f, 'format').get; Object.defineProperty(f, 'format', { configurable: true, get() { const g = get.call(this); return (d) => g(d).replace(/^([A-Z][a-z]{2}),? (?=\d)/, '$1, '); } }); });
  const cards = async (at) => {
    const p = await own.newPage();
    p.on('pageerror', (e) => errors.push(e.message));
    await p.clock.setFixedTime(new Date(at));
    await p.goto(base);
    await p.waitForFunction(() => document.querySelectorAll('.mkt .why').length >= 3 && /everything is in cash/.test(document.getElementById('positions').textContent), null, { timeout: 10000 });
    await p.waitForLoadState('networkidle');
    const said = await p.evaluate(() => Object.fromEntries([...document.querySelectorAll('.mkt')].map((x) => [x.dataset.m, [x.querySelector('.why'), x.querySelector('.when')].map((e) => e?.textContent || '').join(' ')]).concat([['all', document.getElementById('positions').textContent]])));
    await p.close();
    return said;
  };
  const is = (said, want) => { for (const [m, w] of Object.entries(want)) if (!(w instanceof RegExp ? w.test(said[m]) : said[m] === w)) throw new Error(`${m}: ${said[m]}`); };
  const none = 'No share is expected to gain more than its costs. Next chance: ';
  try {
    // the week's last session (Friday a holiday), London shut and New York open: the index trade rests; an order waiting says enough
    is(await cards('2026-12-31T17:00:00Z'), { UK: `${none}Mon 4 Jan, from the open`, EU: ' ', APAC: 'New buys are switched off here. ', INDEX: "Nothing is bought on the week's last session. Next chance: Mon 4 Jan, after the close",
      US: 'Buys only while the S&P 500 is below its 200-day average. It last closed above it. Next chance: once the S&P 500 closes below it', all: /The next chance to buy: Mon 4 Jan\.$/ });
    // the next session, no state of the day read yet; in the UK's last half hour the checks search no more; no money, a rule that pays nothing
    plan('eu', { budget: { total: 0, trades: 1, amount: 0, currency: 'EUR' } }), plan('us', { near: { ...near, after: -0.001 } });
    is(await cards('2027-01-04T11:00:00Z'), { UK: `${none}today, searched every 5 minutes`, EU: 'Its shares get no money while their record is weak. ', US: 'Its rule makes no money in its test, so nothing is bought. ',
      INDEX: 'Buys only when the Nasdaq-100 closes in the lowest 10% of its day. The last close was at 34%. Next chance: today, after the close', all: /The next chance to buy: today\.$/ });
    plan('us', { near: { ...near, under: { ...near.under, now: true } } }), put('EU', { buys: true, paused: 'its shares lost 0.6% of the account' });
    is(await cards('2027-01-04T16:10:00Z'), { UK: `${none}Tue 5 Jan, from the open`, EU: 'Paused by the loss budget. ', US: 'Buys one share a day at most, near the close, if it should pay its costs. Next chance: today, near the close' });
    // a stop on every market's buys; a share held says enough
    for (const m of ['UK', 'US', 'INDEX']) put(m, { buys: true, stopped: 'the account lost 1% since the day\'s start' });
    put('EU', { buys: true, held: [{ ticker: 'EEA', since: '2026-12-30', ret: 0.01 }] });
    is(await cards('2026-12-31T17:00:00Z'), { UK: "No new buys in any market: the account lost 1% since the day's start. ", EU: ' ', all: 'No positions: everything is in cash.' });
  } finally { await own.close(); }
});
await step('the world fund among the positions: its book, why it has no stop, no session', async () => {
  const saved = [files['bridge/cloud/account.json'], files['bridge/cloud/UK/state.json']], acct = JSON.parse(saved[0]), uk = JSON.parse(saved[1]);
  acct.positions.push({ symbol: 'SWDA', exchange: 'LSEETF', currency: 'GBP', qty: 124, avgCost: 100, price: 101, value: 12524, unrealized: 124 });
  uk.held.push({ ticker: 'SWDA', qty: 124, since: '2026-12-02', entry: 100, price: 101, take: null, stop: null, takeRel: null, stopRel: null, session: null, open: 124, ret: 0.01, status: 'the world fund: kept at a quarter of the account, past Friday', protected: true });
  files['bridge/cloud/account.json'] = JSON.stringify(acct), files['bridge/cloud/UK/state.json'] = JSON.stringify(uk);
  const p6 = await ctx.newPage();
  p6.on('pageerror', (e) => errors.push(e.message));
  await p6.goto(base);
  await p6.waitForFunction(() => {
    const t = document.getElementById('positions'), row = [...t.querySelectorAll('tbody tr')].find((r) => /SWDA/.test(r.textContent)), under = row?.nextElementSibling?.querySelector('td.under');
    return /\+1\.0/.test(row?.textContent) && /UK/.test(row.textContent) && /^the world fund: kept at a quarter/.test(under?.textContent) && !under.classList.contains('neg') && !/124|12524/.test(t.textContent);
  }, null, { timeout: 10000 });
  await p6.close();
  [files['bridge/cloud/account.json'], files['bridge/cloud/UK/state.json']] = saved;
});
await step('the market section as wide as the tiles above it', async () => {
  const w = await page.evaluate(() => [document.getElementById('mkt-title').closest('section').getBoundingClientRect().width, document.getElementById('markets').getBoundingClientRect().width]);
  if (Math.abs(w[0] - w[1]) > 2) throw new Error(`market ${w[0]} vs tiles ${w[1]}`);
});
await step("the account's risk limits stopping the buys: said in every market", async () => {
  const saved = files['bridge/cloud/UK/state.json'];
  files['bridge/cloud/UK/state.json'] = JSON.stringify({ ...JSON.parse(saved), buys: false, stopped: 'the account lost 1% since the day\'s start: none until 17:00 in New York' });
  const p4 = await ctx.newPage();
  p4.on('pageerror', (e) => errors.push(e.message));
  await p4.goto(base);
  await p4.waitForFunction(() => /^No new buys in any market: the account lost 1% since the day's start/.test(document.getElementById('next-note').textContent), null, { timeout: 10000 });
  await p4.close();
  files['bridge/cloud/UK/state.json'] = saved;
});
await step('the 5-minute checks: their count today and the last one', async () => {
  await page.click('#markets button[data-m="UK"]');
  await page.waitForFunction(() => /^checked .* ago$/.test(document.getElementById('mkt-note').textContent) && /checks: 42 today, the last .*, 412 new shares searched$/.test(document.getElementById('mkt-note').title) && !document.getElementById('mkt-note').classList.contains('neg'), null, { timeout: 10000 });
});
await step('the pill with no run listed: the last 5-minute check (a check with nothing to do is no run)', async () => {
  const saved = files['bridge/cloud/runs.json'];
  files['bridge/cloud/runs.json'] = '[]';
  const p4 = await ctx.newPage();
  p4.on('pageerror', (e) => errors.push(e.message));
  await p4.goto(base);
  await p4.waitForFunction(() => /bridge ran check UK · /.test(document.getElementById('conn').textContent), null, { timeout: 10000 });
  await p4.close();
  files['bridge/cloud/runs.json'] = saved;
});
await step('the pill: a data step IBKR refused whole (Frankfurt\'s 5-minute bars) is no failure, and no download', async () => {
  const saved = files['bridge/cloud/runs.json'];
  files['bridge/cloud/runs.json'] = JSON.stringify([{ at: new Date().toISOString(), step: 'intraday', market: 'INDEX', ok: true, active: false,
    summary: 'INDEX 5-minute bars: 0 of 25 shares (1 sessions), 0 already whole in the store, 0 month files kept, 25 requests of up to 60 sessions; refused by IBKR for 25 {162: The required data=25}' }]);
  const p4 = await ctx.newPage();
  p4.on('pageerror', (e) => errors.push(e.message));
  await p4.goto(base);
  await p4.waitForFunction(() => { const c = document.getElementById('conn');
    return /bridge got no INDEX 5-minute bars: IBKR refuses them · /.test(c.textContent) && c.dataset.state === 'unknown'; }, null, { timeout: 10000 });
  await p4.close();
  files['bridge/cloud/runs.json'] = saved;
});
await step('the pill with no run and no check: the bridge up, from when it last wrote the desk', async () => {
  const saved = [files['bridge/cloud/runs.json'], files['bridge/cloud/UK/state.json']];
  files['bridge/cloud/runs.json'] = '[]';
  const uk = JSON.parse(saved[1]);
  delete uk.checks;
  files['bridge/cloud/UK/state.json'] = JSON.stringify(uk);
  const p4 = await ctx.newPage();
  p4.on('pageerror', (e) => errors.push(e.message));
  await p4.goto(base);
  await p4.waitForFunction(() => /bridge up · the desk written/.test(document.getElementById('conn').textContent), null, { timeout: 10000 });
  await p4.close();
  [files['bridge/cloud/runs.json'], files['bridge/cloud/UK/state.json']] = saved;
});
await step('the history, as the C++ tools publish it', async () => {
  await page.click('#menu-toggle');
  await page.click('.views button[data-view="history"]');
  await page.waitForFunction(() => document.querySelectorAll('#hist-days details').length === 2 && /2 trading days/.test(document.getElementById('hist-summary').textContent) && /-1\.00% a trade/.test(document.getElementById('hist-days').textContent) && !/GBP/.test(document.getElementById('v-history').textContent), null, { timeout: 15000 }).catch(async (e) => { throw new Error(`${e.message.split('\n')[0]}: ${await page.$eval('#hist-summary', (x) => x.textContent)}`); });
});
await step("the week's rules: each market's test and its verdict, from the replay's file; the address opens it", async () => {
  await page.click('#menu-toggle');
  await page.click('.views button[data-view="week"]');
  await page.waitForFunction(() => { const r = [...document.querySelectorAll('#week-rows tbody tr')].map((x) => x.textContent), says = document.getElementById('week-verdict').textContent;
    return r.length === 4 && r[0] === 'US0.12%+0.51%+0.31%+0.21%+0.10%-37%' && r[1] === 'the rules may trade here' && r[3] === 'no money for the rules here: it lost' && says === 'The rules pass in US.' &&
      document.getElementById('v-today').hidden && document.getElementById('v-history').hidden && location.hash === '#week' && /week of 21 Dec 2026/.test(document.getElementById('week-note').textContent); }, null, { timeout: 15000 });
  const kept = data['/data/week.json'], w = JSON.parse(kept);
  w.markets[0].why = 'it lost';
  data['/data/week.json'] = JSON.stringify(w);
  const p6 = await ctx.newPage();
  p6.on('pageerror', (e) => errors.push(e.message));
  await p6.goto(`${base}/#week`);
  await p6.waitForFunction(() => !document.getElementById('v-week').hidden && /pass in no market/.test(document.getElementById('week-verdict').textContent), null, { timeout: 15000 });
  await p6.close();
  data['/data/week.json'] = kept;
});
await step("the menu opens the explainer (how.html): its diagrams drawn, and its own menu back to the desk's Today", async () => {
  const p5 = await ctx.newPage();
  p5.on('pageerror', (e) => errors.push(e.message));
  await p5.goto(base);
  await p5.click('#menu-toggle');
  await p5.click('.views a:has-text("How it works")');
  await p5.waitForURL((u) => u.pathname.endsWith('/how.html'), { timeout: 10000 });
  if (!/How it works/.test(await p5.textContent('h1'))) throw new Error('the explainer has no title');
  if (!(await p5.$$eval('#day-svg rect', (r) => r.length))) throw new Error("the weekday diagram is not drawn");
  await p5.click('#menu-toggle');
  await p5.click('.views a:has-text("Today")');
  await p5.waitForSelector('#positions td', { timeout: 15000 });
  await p5.waitForTimeout(300);
  if (await p5.evaluate(() => scrollY)) throw new Error('the desk opens scrolled past its profit');
  await p5.close();
});
await step('no key asked for: no Data screen, no token in the menu', async () => {
  if (await page.$('#settings, #settings-open, #set-token')) throw new Error('a key is still asked for');
});
await step('the old address desk.html leads to the desk', async () => {
  const p2 = await ctx.newPage();
  await p2.goto(`${base}/desk.html`);
  await p2.waitForURL((u) => !u.pathname.endsWith('desk.html'), { timeout: 10000 });
  await p2.close();
});
await step("a market whose day is an old one: Today says so, not the old day's trades", async () => {
  files['bridge/cloud/EU/state.json'] = JSON.stringify({ market: 'EU', date: '2026-11-20', shares: [{ ticker: 'OLD', state: 'bought, held', bought: 1, buy: 1, held: 1 }],
    sessions: [{ day: 'next', opens: new Date(Date.now() + 3 * 864e5).toISOString(), closes: new Date(Date.now() + 3 * 864e5 + 30600e3).toISOString() }] });
  const p3 = await ctx.newPage();
  p3.on('pageerror', (e) => errors.push(e.message));
  await p3.goto(`${base}/#today`);
  await p3.click('#markets button[data-m="EU"]');
  await p3.waitForFunction(() => /Nothing read for today yet \(last: 2026-11-20\)/.test(document.getElementById('today-rows').textContent) && !/OLD/.test(document.getElementById('today-rows').textContent), null, { timeout: 15000 });
  // the calendar's sessions kept from the old day's read (a holiday's): closed, opening in 3 days
  await p3.waitForFunction(() => { const b = document.querySelector('#markets button[data-m="EU"]');
    return b && /^opens [A-Z][a-z]{2},? \d{1,2} [A-Z][a-z]{2}$/.test(b.title) && b.querySelector('.sess')?.textContent === 'closed'; }, null, { timeout: 15000 });
  await p3.close();
});
await step("the desk's data not reachable: the pill says so", async () => {
  const c2 = await browser.newContext();
  await c2.route('**/*', async (route) => {
    const u = new URL(route.request().url());
    if (u.origin === base && u.pathname.startsWith('/store/')) return route.fulfill({ status: 503, body: '' });
    if (u.origin === base) return route.continue();
    return route.fulfill({ status: 200, body: '' });
  });
  const p4 = await c2.newPage();
  p4.on('pageerror', (e) => errors.push(e.message));
  await p4.goto(`${base}/#today`);
  await p4.waitForFunction(() => /data not read: the desk's data answered 503/.test(document.getElementById('conn').textContent), null, { timeout: 15000 });
  await c2.close();
});
await step('no page errors, nothing sent elsewhere', async () => {
  if (errors.length) throw new Error(errors.join(' | '));
  if (outside.length) throw new Error(`requests elsewhere: ${outside.join(', ')}`);
});
await browser.close();
server.close();
process.exit(failed ? 1 : 0);
