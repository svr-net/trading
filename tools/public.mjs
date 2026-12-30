// What this public repository and its page may show of the account: which shares, how far each moved, in per cent, and the
// account's own totals in money for the page's header (`money`). Never how much of a share: no account number, no price
// paid, no quantity, no share's value or profit in money. The whole records stay in the
// private store (svr-net/eod, bridge/cloud/). Every file is made of the fields named here: one the bridge writes anew
// is not shown until it is named.
//   node tools/public.mjs site SITE           the page's folder, before it is published: its store/bridge/, its
//                                             store/desk/history.json and its data/*.json; any other file of the
//                                             bridge's is deleted
//   node tools/public.mjs report DIR          a scan's report folder, before it is kept with the run
//   node tools/public.mjs book|budget < in > out   a scan's book, its budget record, before they are committed
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const pick = (o, keys) => Object.fromEntries(keys.filter((k) => o?.[k] !== undefined).map((k) => [k, o[k]]));
const ratio = (a, b) => (a > 0 && b > 0 ? Math.round((a / b - 1) * 1e6) / 1e6 : null);
// The numbers of a line of the bridge's (quantities, prices, IBKR's codes) hidden; its counts and per cents stay.
const masked = (s) => (typeof s === 'string' ? s.replace(/(?<![A-Za-z0-9.,])\d+(?:[.,]\d+)*(?![\d.,]*\d|[A-Za-z%]| held|-minute| orders| days| sessions| closes| new shares)/g, '#') : s);

// The account's profit as parts of its value, to a hundredth of a per cent: today (`risk`: the bridge's risk-state.json, the
// day's start at 17:00 in New York and the highest value), on what is held, on what was sold today, under the highest, since
// the first day recorded (`start`: svr-net/eod's desk/start.json), and how much of it is in shares.
export function profit(a, risk, start) {
  const of = (label) => (a.tiles || []).find((t) => t.label === label)?.value, worth = of('Net liquidation');
  if (!(worth > 0)) return null;
  const cut = (x) => (Number.isFinite(x) ? Math.round(x * 1e4) / 1e4 : null);
  const part = (x) => (typeof x === 'number' ? cut(x / worth) : null), over = (x) => (x > 0 ? cut(worth / x - 1) : null);
  return { today: over(risk?.start), unsold: part(of('Position profit')), sold: part(of('Realised today')), under: over(risk?.peak), invested: part(of('In positions')),
    ...(start?.value > 0 ? { since: { day: start.day, ret: over(start.value) } } : {}) };
}
// The account's totals in its own currency, for the page's header: whole pounds, its profits to the penny. IBKR's other
// values, the day's start and the highest one are not published.
const TOTALS = { worth: ['Net liquidation', 0], cash: ['Cash', 0], invested: ['In positions', 0], unsold: ['Position profit', 2], sold: ['Realised today', 2], power: ['Buying power', 0] };
export function money(a) {
  const of = (label) => (a.tiles || []).find((t) => t.label === label), worth = of('Net liquidation');
  if (!(worth?.value > 0) || !worth.currency) return null;
  const out = { currency: worth.currency };
  for (const [k, [label, d]] of Object.entries(TOTALS)) {
    const t = of(label);
    if (typeof t?.value === 'number' && t.currency === worth.currency) out[k] = Number(t.value.toFixed(d));
  }
  return out;
}
export const account = (a, risk, start) => ({
  at: a.at,
  money: money(a),
  profit: profit(a, risk, start),
  positions: (a.positions || []).map((p) => {
    const paid = Math.abs((p.avgCost || 0) * (p.qty || 0));
    return { ...pick(p, ['symbol', 'exchange', 'currency']), ret: paid ? Math.round((p.unrealized || 0) / paid * 1e6) / 1e6 : null };
  }),
});
export const state = (s) => ({
  ...pick(s, ['market', 'date', 'at', 'age', 'buys', 'stopped', 'sessions']),
  ...(s.note ? { note: masked(s.note) } : {}),
  ...(s.error ? { error: masked(s.error) } : {}),
  ...(s.checks ? { checks: { ...pick(s.checks, ['day', 'count', 'last', 'ok', 'every', 'searched']), acted: masked(s.checks.acted), fault: masked(s.checks.fault) } } : {}),
  ...(s.day ? { day: pick(s.day, ['bought', 'held']) } : {}),
  ...(s.index ? { index: { ...pick(s.index, ['fund', 'index', 'weak', 'stop']), day: pick(s.index.day, ['date', 'at']), test: pick(s.index.test, ['bought', 'won', 'after', 'from']) } } : {}),
  shares: (s.shares || []).map((r) => ({ ...pick(r, ['ticker', 'currency', 'state', 'soldBy']), ret: ratio(r.sell || r.price, r.buy) })),
  held: (s.held || []).map((h) => ({ ...pick(h, ['ticker', 'since', 'session', 'takeRel', 'stopRel', 'ret', 'p', 'protected', 'exit']), status: masked(h.status) })),
});
// (a data step counts the shares it downloaded: whole)
export const runs = (list) => (Array.isArray(list) ? list : []).map((r) => ({
  ...pick(r, ['at', 'step', 'market', 'ok', 'active']), summary: ['bars', 'intraday', 'spreads'].includes(r.step) ? r.summary : masked(r.summary),
}));
export const history = (h) => Object.fromEntries(Object.entries(h || {}).map(([m, v]) => [m, {
  ...pick(v, ['orders', 'bought', 'gained']),
  days: (v.days || []).map((d) => {
    const rows = (d.rows || []).map((r) => pick(r, ['share', 'state', 'ret', 'model', 'gap'])), rets = rows.map((r) => r.ret).filter((x) => typeof x === 'number');
    return { ...pick(d, ['date', 'orders', 'bought']), ret: rets.length ? rets.reduce((a, x) => a + x, 0) / rets.length : null, rows };
  }),
}]));
// A scan's book with its money as a part of the account's (`full`, 1); the parts are config/markets.json's, public already.
export function book(b) {
  const g = b.budget, whole = g?.full > 0 ? g.full : g?.share > 0 && g?.total > 0 ? g.total / g.share : 0;
  const part = (x) => (typeof x === 'number' && whole ? x / whole : undefined);
  const own = (o) => { const { capital, maxCapital, ...rest } = o; return { ...rest, ...(part(capital) !== undefined ? { capital: part(capital) } : {}), ...(part(maxCapital) > 0 ? { maxCapital: part(maxCapital) } : {}) }; };
  const out = { ...b };
  if (g) out.budget = { ...g, total: part(g.total) ?? 0, amount: part(g.amount) ?? 0, ...(g.full > 0 ? { full: 1 } : {}) };
  for (const k of ['orders', 'unfunded']) if (Array.isArray(b[k])) out[k] = b[k].map(own);
  if (b.costs) { const { capital, ...rest } = b.costs; out.costs = rest; }
  if (b.near) { const { order, commission, ...rest } = b.near; out.near = rest; }
  return out;
}
export const budget = (b) => { const { total, amount, ...rest } = b; return rest; };

const read = (f) => JSON.parse(fs.readFileSync(f, 'utf8'));
const write = (f, v) => fs.writeFileSync(f, JSON.stringify(v));
const all = (dir) => (fs.existsSync(dir) ? fs.readdirSync(dir, { recursive: true, withFileTypes: true }).filter((e) => e.isFile()).map((e) => path.join(e.parentPath ?? e.path, e.name)) : []);
export function site(dir) {
  const cloud = path.join(dir, 'store', 'bridge');
  // the account's own values the profit is worked out from: read here, then deleted with every file not named below
  const [risk, start] = ['risk-state.json', 'start.json'].map((f) => { try { return read(path.join(cloud, f)); } catch { return null; } });
  for (const f of all(cloud)) {
    const name = path.relative(cloud, f).split(path.sep).join('/');
    const how = name === 'cloud/account.json' ? (a) => account(a, risk, start) : name === 'cloud/runs.json' ? runs : name === 'cloud/usage.json' ? (u) => pick(u, ['at', 'since', 'minutes']) : /^cloud\/[A-Z]+\/state\.json$/.test(name) ? state : null;
    if (how) write(f, how(read(f)));
    else fs.rmSync(f), console.log(`not published: ${name}`);
  }
  const past = path.join(dir, 'store', 'desk', 'history.json');
  if (fs.existsSync(past)) write(past, history(read(past)));
  books(path.join(dir, 'data'));
}
const noBudget = (x) => (Array.isArray(x) ? x.map(noBudget) : x && typeof x === 'object' ? Object.fromEntries(Object.entries(x).filter(([k]) => k !== 'budget').map(([k, v]) => [k, noBudget(v)])) : x);
function books(dir) {
  for (const f of all(dir)) {
    const name = path.basename(f);
    if (/^(?:budget)(?:-[a-z]+)?\.json$/.test(name)) write(f, budget(read(f)));
    else if (/^(?:uk|eu|us|apac|index|forex|ofm)\.json$/.test(name)) write(f, book(read(f)));
    else if (name === 'strategies.json') write(f, noBudget(read(f)));
    else if (name === 'near.json' && fs.statSync(f).size) write(f, book({ near: read(f) }).near);
  }
}

if (process.argv[1] && fs.realpathSync(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const [what, dir] = process.argv.slice(2);
  if (what === 'site' && dir) site(dir);
  else if (what === 'report' && dir) books(dir);
  else if (what === 'book' || what === 'budget') process.stdout.write(JSON.stringify((what === 'book' ? book : budget)(read(0))));
  else { console.error('public.mjs: site SITE, report DIR, book or budget'); process.exit(2); }
}
