// Browser test of the trading desk (web/index.html) in headless Chromium against scripted data: node web/tests/desk.mjs
// The desk's data is published with the page (store/: the bridge's records from svr-net/eod), read without a key: the
// connection pill from the bridge's runs, the account's tiles and positions, a market's Today, the PSAR book and its
// plan, the history (the bridge's state copy and its records), an old day, and the data not reachable.
// No page errors, no key asked for, and no request leaves for anywhere but this server.
// Environment: PLAYWRIGHT_MODULE (path to playwright's index.mjs), CHROMIUM_PATH.
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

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
  'bridge/cloud/runs.json': JSON.stringify([{ at: now, step: 'hold place', market: 'UK', ok: true, summary: 'UK multi-day book (place): 2 held', lines: [] }]),
  'bridge/cloud/account.json': JSON.stringify({ at: now, account: { 'NetLiquidation:GBP': '10234.5', 'TotalCashValue:GBP': '6000', '$LEDGER-UnrealizedPnL:BASE': '15.25', '$LEDGER-UnrealizedPnL:EUR': '3' },
    positions: [{ symbol: 'AAA', exchange: 'LSE', currency: 'GBP', qty: 10, avgCost: 349.5, price: 351, value: 3510, unrealized: 15 }] }),
  'bridge/cloud/UK/state.json': JSON.stringify({ market: 'UK', date: today, shares: [{ ticker: 'AAA', currency: 'GBP', state: 'bought, held', bought: 10, buy: 349.5, sold: 0, held: 10, pnl: 0, open: 15 }] }),
  'bridge/state.json': JSON.stringify({ files: { 'history.jsonl': `${JSON.stringify({ kind: 'result', date: '2026-11-20', market: 'UK', trades: [{ ticker: 'BBB', bought: 5, buy: 120, ret: 0.02, pnl: 12, currency: 'GBP', commission: 3 }] })}\n`,
    'holds-UKP.json': JSON.stringify({ day: today, positions: { AAA: { qty: 10, bought: today, stop: 344.5, step: 0.001, off: -0.5 } }, pending: { CCC: { qty: 40, bought: today, stop: 78, step: 0.002, off: 0 } }, sold: { DDD: today } }),
    'holds-UK.json': JSON.stringify({ positions: { AAA: { conId: 1, qty: 10, entry: 349.5, since: '2026-12-02', closes: 1, days: 2, bracketTake: 372.1, bracketStop: 302.4 } } }) } }),
  'psar/UK.json': JSON.stringify({ market: 'UK', day: '2026-12-01', slots: 5, capital: 5000, steps: [0.02, 0.01, 0.005, 0.002, 0.001, 0.0005], periods: [4, 1, 0, 4, 5, 3, 3, 4, 5, 2, 3, 3], shares: { AAA: {}, CCC: {} } }),
  'charts/UK.json': JSON.stringify({ AAA: [['2026-11-27', -0.02, -0.01, -0.03, -0.015], ['2026-11-30', -0.015, 0.005, -0.02, -0.01], ['2026-12-01', -0.01, 0.01, -0.012, 0.0]] }),
  'bridge/cloud/history.jsonl': `${JSON.stringify({ kind: 'result', date: '2026-11-27', market: 'UK', trades: [{ ticker: 'AAA', bought: 10, buy: 349.5, ret: -0.01, pnl: -35, currency: 'GBP', commission: 3 }] })}\n`,
};
const outside = [];

const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const ctx = await browser.newContext({ viewport: { width: 1300, height: 1000 } });
await ctx.addInitScript(() => { try { localStorage.setItem('deskMarket', 'UK'); } catch { /* none */ } });
// the page's store/ (what the Pages workflow publishes) from `files`; everything else of this server as it is
await ctx.route('**/*', async (route) => {
  const u = new URL(route.request().url());
  if (u.origin === base && u.pathname.startsWith('/store/')) {
    const p = u.pathname.slice('/store/'.length);
    return p in files ? route.fulfill({ status: 200, contentType: 'text/plain', body: files[p] }) : route.fulfill({ status: 404, body: '' });
  }
  if (u.origin === base) return route.continue();
  if (u.hostname === 'fonts.googleapis.com' || u.hostname === 'fonts.gstatic.com') return route.fulfill({ status: 200, body: '' });
  outside.push(u.href);
  return route.abort();
});

let failed = 0;
const page = await ctx.newPage();
const errors = [];
page.on('pageerror', (e) => errors.push(e.message));
page.on('dialog', (d) => d.accept());
const step = async (name, fn) => { try { await fn(); console.log(`ok   ${name}`); } catch (e) { failed++; console.log(`FAIL ${name}: ${e.message}`); } };
await page.goto(`${base}/#today`);

await step('the pill: the bridge\'s last run', async () => {
  await page.waitForFunction(() => /bridge ran hold place UK/.test(document.getElementById('conn').textContent), null, { timeout: 15000 });
});
await step('the account and positions from bridge/cloud/account.json', async () => {
  await page.waitForFunction(() => /10,234\.50/.test(document.getElementById('account').textContent) && /15\.25GBP/.test(document.getElementById('account').textContent.replace(/\s/g, '')) && /AAA/.test(document.getElementById('positions').textContent), null, { timeout: 15000 });
});
await step('Today from bridge/cloud/UK/state.json', async () => {
  await page.waitForFunction(() => /bought, held/.test(document.getElementById('today').textContent), null, { timeout: 15000 });
});
await step('the PSAR book: its positions, stops and buys, the day\'s stop sales, the plan\'s periods', async () => {
  await page.waitForFunction(() => { const t = document.getElementById('psar').textContent, p = document.getElementById('psar-plan').textContent;
    return /AAA.*held.*344\.500.*-0\.5 σ/.test(t) && /CCC.*buying/.test(t) && /DDD/.test(document.getElementById('psar-sold').textContent) && /0\.02 \(Wilder\)/.test(p) && /2 shares followed/.test(document.getElementById('psar-plan-note').textContent); }, null, { timeout: 15000 });
});
await step('held under their bracket: bought, the take-profit and stop working, its second session', async () => {
  await page.waitForFunction(() => { const t = document.getElementById('held').textContent;
    return /AAA/.test(t) && /372\.100/.test(t) && /302\.400/.test(t) && /2 of 2/.test(t) && /\+15\.00/.test(t); }, null, { timeout: 15000 });
});
await step("a chart: a held share's bars as moves from its last close, its take-profit and stop on it", async () => {
  await page.click('#held tbody td.link');
  await page.waitForFunction(() => /3 daily bars from IBKR, as moves from the last close \(no prices published\) · the levels the same way/.test(document.getElementById('chart-note').textContent), null, { timeout: 15000 });
  await page.click('#chart-close');
});
await step('the next session: how long each order may be held', async () => {
  await page.waitForFunction(() => /Held up to/.test(document.getElementById('next').textContent), null, { timeout: 15000 });
});
await step('the PSAR book in a market it does not trade (EU), and back', async () => {
  await page.click('#markets button[data-m="EU"]');
  await page.waitForFunction(() => /trades the UK and the US/.test(document.getElementById('psar').textContent) && /not traded in EU/.test(document.getElementById('psar-note').textContent), null, { timeout: 10000 });
  await page.click('#markets button[data-m="US"]');
  await page.waitForFunction(() => /No PSAR state yet|Nothing held/.test(document.getElementById('psar').textContent) && /No plan yet/.test(document.getElementById('psar-plan-note').textContent), null, { timeout: 10000 });
  await page.click('#markets button[data-m="UK"]');
  await page.waitForFunction(() => /AAA/.test(document.getElementById('psar').textContent), null, { timeout: 10000 });
});
await step('the history: the bridge\'s state and its records', async () => {
  await page.click('#menu-toggle');
  await page.click('.views button[data-view="history"]');
  await page.waitForFunction(() => document.querySelectorAll('#hist-days details').length === 2 && /2 trading days/.test(document.getElementById('hist-summary').textContent), null, { timeout: 15000 }).catch(async (e) => { throw new Error(`${e.message.split('\n')[0]}: ${await page.$eval('#hist-summary', (x) => x.textContent)}`); });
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
  files['bridge/cloud/EU/state.json'] = JSON.stringify({ market: 'EU', date: '2026-11-20', shares: [{ ticker: 'OLD', state: 'bought, held', bought: 1, buy: 1, held: 1 }] });
  const p3 = await ctx.newPage();
  p3.on('pageerror', (e) => errors.push(e.message));
  await p3.goto(`${base}/#today`);
  await p3.click('#markets button[data-m="EU"]');
  await p3.waitForFunction(() => /Nothing read for today yet \(last: 2026-11-20\)/.test(document.getElementById('today').textContent) && !/OLD/.test(document.getElementById('today').textContent), null, { timeout: 15000 });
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
