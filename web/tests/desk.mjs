// Browser test of the trading desk (web/desk.html) in headless Chromium against a scripted GitHub API: node web/tests/desk.mjs
// The desk's data is in svr-net/eod, read with the token kept in the browser: the connection pill from the bridge's
// runs, the account's tiles and positions, a market's Today, its 5-minute checks, the history (the NAS bridge's state
// copy and the cloud bridge's records), a chart from the monthly bars, a button starting the bridge's workflow, and the
// Lab's bars.
// No page errors, and no request leaves for anywhere but this server and api.github.com (stubbed here).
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
const month = today.slice(0, 7);
const files = {
  'bridge/cloud/runs.json': JSON.stringify([{ at: now, step: 'hold place', market: 'UK', ok: true, summary: 'UK multi-day book (place): 2 held', lines: [] }]),
  'bridge/cloud/account.json': JSON.stringify({ at: now, account: { 'NetLiquidation:GBP': '10234.5', 'TotalCashValue:GBP': '6000', '$LEDGER-UnrealizedPnL:BASE': '15.25', '$LEDGER-UnrealizedPnL:EUR': '3' },
    positions: [{ symbol: 'AAA', exchange: 'LSE', currency: 'GBP', qty: 10, avgCost: 349.5, price: 351, value: 3510, unrealized: 15 }] }),
  'bridge/cloud/UK/state.json': JSON.stringify({ market: 'UK', date: today, shares: [{ ticker: 'AAA', currency: 'GBP', state: 'bought, held', bought: 10, buy: 349.5, sold: 0, held: 10, pnl: 0, open: 15 }] }),
  [`shadow-checks/UK/${today}.jsonl`]: `${JSON.stringify({ ticker: 'AAA', time: '10:05', status: 'bought', moveSigma: 0.4, action: 'hold', policy: 'learnt 2026-11-20' })}\n`,
  'bridge/state.json': JSON.stringify({ files: { 'history.jsonl': `${JSON.stringify({ kind: 'result', date: '2026-11-20', market: 'UK', trades: [{ ticker: 'BBB', bought: 5, buy: 120, ret: 0.02, pnl: 12, currency: 'GBP', commission: 3 }] })}\n` } }),
  'bridge/cloud/history.jsonl': `${JSON.stringify({ kind: 'result', date: '2026-11-27', market: 'UK', trades: [{ ticker: 'AAA', bought: 10, buy: 349.5, ret: -0.01, pnl: -35, currency: 'GBP', commission: 3 }] })}\n`,
  [`ibkr/UK/daily/${month}.csv`]: 'date,ticker,open,high,low,close,volume\r\n' + [1, 2, 3, 4, 5].map((d) => `${month}-0${d},AAA,${340 + d},${345 + d},${338 + d},${342 + d},1000`).join('\r\n') + '\r\n',
};
const dispatched = [];
const outside = [];

const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const ctx = await browser.newContext({ viewport: { width: 1300, height: 1000 } });
await ctx.addInitScript(() => { try { localStorage.setItem('eodToken', 'test-token'); localStorage.setItem('deskMarket', 'UK'); } catch { /* none */ } });
await ctx.route('**/*', async (route) => {
  const u = new URL(route.request().url());
  if (u.origin === base) return route.continue();
  if (u.hostname === 'fonts.googleapis.com' || u.hostname === 'fonts.gstatic.com') return route.fulfill({ status: 200, body: '' });
  if (u.hostname !== 'api.github.com') { outside.push(u.href); return route.abort(); }
  const auth = route.request().headers().authorization;
  if (auth !== 'Bearer test-token' && auth !== 'Bearer github_pat_test0000') return route.fulfill({ status: 401, body: '{}' });
  if (u.pathname === '/repos/svr-net/trading/actions/workflows/bridge-cloud.yml/dispatches') {
    dispatched.push(JSON.parse(route.request().postData()));
    return route.fulfill({ status: 204, body: '' });
  }
  if (u.pathname === '/user') return route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({ login: 'tester' }) });
  const p = u.pathname.replace('/repos/svr-net/eod/contents/', '');
  if (p === 'ibkr/UK/daily') return route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify([{ name: `${month}.csv` }]) });
  if (p in files) return route.fulfill({ status: 200, contentType: 'text/plain', body: files[p] });
  return route.fulfill({ status: 404, body: '{"message":"Not Found"}' });
});

let failed = 0;
const page = await ctx.newPage();
const errors = [];
page.on('pageerror', (e) => errors.push(e.message));
page.on('dialog', (d) => d.accept());
const step = async (name, fn) => { try { await fn(); console.log(`ok   ${name}`); } catch (e) { failed++; console.log(`FAIL ${name}: ${e.message}`); } };
await page.goto(`${base}/desk.html#today`);

await step('the pill: the bridge\'s last run', async () => {
  await page.waitForFunction(() => /bridge ran hold place UK/.test(document.getElementById('conn').textContent), null, { timeout: 15000 });
});
await step('the account and positions from bridge/cloud/account.json', async () => {
  await page.waitForFunction(() => /10,234\.50/.test(document.getElementById('account').textContent) && /15\.25GBP/.test(document.getElementById('account').textContent.replace(/\s/g, '')) && /AAA/.test(document.getElementById('positions').textContent), null, { timeout: 15000 });
});
await step('Today from bridge/cloud/UK/state.json', async () => {
  await page.waitForFunction(() => /bought, held/.test(document.getElementById('today').textContent), null, { timeout: 15000 });
});
await step('the 5-minute checks from shadow-checks/', async () => {
  await page.waitForFunction(() => /10:05/.test(document.getElementById('shadow').textContent) && /learnt policy/.test(document.getElementById('shadow-note').textContent), null, { timeout: 15000 });
});
await step('a chart from the monthly bars', async () => {
  await page.click('#positions tbody td.link');
  await page.waitForFunction(() => /5 daily bars from IBKR/.test(document.getElementById('chart-note').textContent), null, { timeout: 15000 });
});
await step('a button starts the bridge\'s workflow', async () => {
  await page.click('button[data-act="report"]');
  await page.waitForFunction(() => /started on GitHub Actions/.test(document.getElementById('log').textContent), null, { timeout: 15000 });
  const d = dispatched[0];
  if (!d || d.ref !== 'main' || d.inputs.step !== 'report' || d.inputs.market !== 'UK') throw new Error(JSON.stringify(dispatched));
});
await step('the history: the NAS bridge\'s and the cloud bridge\'s days', async () => {
  await page.click('#menu-toggle');
  await page.click('.views button[data-view="history"]');
  await page.waitForFunction(() => document.querySelectorAll('#hist-days details').length === 2 && /2 trading days/.test(document.getElementById('hist-summary').textContent), null, { timeout: 15000 }).catch(async (e) => { throw new Error(`${e.message.split('\n')[0]}: ${await page.$eval('#hist-summary', (x) => x.textContent)}`); });
});
await step("the Data screen's Test: a good key, a refused key, a password", async () => {
  await page.click('#menu-toggle'); await page.click('#settings-open');
  await page.fill('#set-token', 'github_pat_test0000'); await page.click('#set-test');
  await page.waitForFunction(() => /OK, tester's key reads svr-net\/eod/.test(document.getElementById('set-result').textContent), null, { timeout: 10000 });
  await page.fill('#set-token', 'github_pat_wrong0000'); await page.click('#set-test');
  await page.waitForFunction(() => /does not accept this key/.test(document.getElementById('set-result').textContent), null, { timeout: 10000 });
  await page.fill('#set-token', 'my-password'); await page.click('#set-test');
  await page.waitForFunction(() => /not a GitHub key/.test(document.getElementById('set-result').textContent), null, { timeout: 10000 });
  await page.keyboard.press('Escape');
});
await step('the Lab takes its bars from svr-net/eod', async () => {
  await page.goto(`${base}/lab.html?market=uk`);
  await page.waitForFunction(() => /bridge ran/.test(document.getElementById('conn').textContent), null, { timeout: 15000 });
  await page.click('#run');
  await page.waitForFunction(() => /Running on|Done in|The engine stopped/.test(document.getElementById('status').textContent), null, { timeout: 15000 });
});
await step('no page errors, nothing sent elsewhere', async () => {
  if (errors.length) throw new Error(errors.join(' | '));
  if (outside.length) throw new Error(`requests elsewhere: ${outside.join(', ')}`);
});
await browser.close();
server.close();
process.exit(failed ? 1 : 0);
