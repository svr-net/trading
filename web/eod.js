// The private store svr-net/eod read from this browser with your GitHub token (kept in this browser only, never in the
// page): the bridge's data (bridge/cloud/, shadow-checks/) and IBKR's daily bars (ibkr/MARKET/daily/yyyy-mm.csv).
// Shared by the desk, the Lab and the research page. The bridge itself runs on GitHub Actions (Bridge (cloud),
// svr-net/trading): dispatch() starts one of its steps.
const GH = 'https://api.github.com/repos/';
const stored = (k, d = '') => { try { return localStorage.getItem(k) || d; } catch { return d; } };
export const token = () => stored('eodToken');
export const setToken = (t) => { try { localStorage.setItem('eodToken', t); } catch { /* not kept */ } };
const headers = (raw) => ({ Authorization: `Bearer ${token()}`, Accept: raw ? 'application/vnd.github.raw' : 'application/vnd.github+json', 'X-GitHub-Api-Version': '2022-11-28' });
const why = (r) => new Error(r.status === 401 ? 'the GitHub token is not accepted (expired or mistyped)' : r.status === 403 || r.status === 404 ? 'the token has no access to svr-net/eod (Contents: read)' : `GitHub answered ${r.status}`);

// One file of svr-net/eod as text (null: not there).
export async function eod(path) {
  const r = await fetch(`${GH}svr-net/eod/contents/${path}`, { headers: headers(true), cache: 'no-store' });
  if (r.status === 404) return null;
  if (!r.ok) throw why(r);
  return r.text();
}
export const eodJson = async (path) => { const t = await eod(path); return t == null ? null : JSON.parse(t); };
export const eodLines = async (path) => ((await eod(path)) || '').split('\n').filter((l) => l.trim())
  .map((l) => { try { return JSON.parse(l); } catch { return null; } }).filter(Boolean);
// The names in a folder of svr-net/eod, sorted (empty: not there).
export async function eodList(dir) {
  const r = await fetch(`${GH}svr-net/eod/contents/${dir}`, { headers: headers(false), cache: 'no-store' });
  if (r.status === 404) return [];
  if (!r.ok) throw why(r);
  return (await r.json()).map((x) => x.name).sort();
}

// A market's IBKR daily bars as one CSV (its months put together, the header once): the Lab's input; the last
// `months` only when given. Null when there are none.
export async function dailyCsv(market, months = 0) {
  let names = (await eodList(`ibkr/${market}/daily`)).filter((n) => n.endsWith('.csv'));
  if (months) names = names.slice(-months);
  const parts = await Promise.all(names.map((n) => eod(`ibkr/${market}/daily/${n}`)));
  let out = '';
  for (const t of parts) {
    if (!t) continue;
    const nl = t.indexOf('\n');
    out += out === '' || nl < 0 ? t : t.slice(nl + 1);
  }
  return out || null;
}

// Starts a step of the bridge on GitHub Actions (svr-net/trading, Bridge (cloud)).
export async function dispatch(step, market, tickers = '') {
  const r = await fetch(`${GH}svr-net/trading/actions/workflows/bridge-cloud.yml/dispatches`, {
    method: 'POST', headers: { ...headers(false), 'Content-Type': 'application/json' },
    body: JSON.stringify({ ref: 'main', inputs: { step, market, tickers } }),
  });
  if (r.status !== 204) throw new Error(r.status === 403 || r.status === 404 ? 'the GitHub token may not start workflows in svr-net/trading (Actions: read and write)' : `GitHub answered ${r.status}`);
}

// The bridge's runs, newest first (bridge/cloud/runs.json); null when not read.
export const runs = async () => (await eodJson('bridge/cloud/runs.json')) || [];
export const ago = (iso) => {
  const s = Math.max(0, Math.round((Date.now() - Date.parse(iso)) / 1000));
  return s < 90 ? `${s} s ago` : s < 5400 ? `${Math.round(s / 60)} min ago` : s < 129600 ? `${Math.round(s / 3600)} h ago` : `${Math.round(s / 86400)} days ago`;
};
// The pill: the bridge's last run.
export function pill(c, list, why = '') {
  if (!token()) { c.dataset.state = 'bad'; c.textContent = 'Set your GitHub token'; return; }
  if (list == null) { c.dataset.state = 'bad'; c.textContent = `svr-net/eod not read${why ? `: ${why}` : ''}`; return; }
  const last = list[0];
  c.dataset.state = !last ? 'unknown' : last.ok ? 'ok' : 'bad';
  c.textContent = last ? `bridge ${last.ok ? 'ran' : 'failed'} ${last.step}${last.market ? ` ${last.market}` : ''} · ${ago(last.at)}` : 'the bridge has not run yet';
}

// What GitHub says about a key: whose it is, and whether it reads svr-net/eod (for the desk's Test).
export async function testToken(t) {
  const h = { Authorization: `Bearer ${t}`, Accept: 'application/vnd.github+json' };
  const shown = t ? `${t.slice(0, 11)}…${t.slice(-4)} (${t.length} characters)` : 'no key';
  if (!t) return `${shown}: paste the key first`;
  if (!/^(github_pat_|ghp_)/.test(t)) return `${shown}: this is not a GitHub key (they start github_pat_ or ghp_); a saved password may have been filled in`;
  let who;
  try {
    const u = await fetch(`${GH.replace('repos/', '')}user`, { headers: h, cache: 'no-store' });
    if (u.status === 401) return `${shown}: GitHub does not accept this key (mistyped, cut short, expired or deleted)`;
    who = u.ok ? (await u.json()).login : `GitHub answered ${u.status}`;
  } catch { return `${shown}: GitHub could not be reached`; }
  const r = await fetch(`${GH}svr-net/eod/contents/bridge/cloud/runs.json`, { headers: h, cache: 'no-store' });
  if (r.ok) return `${shown}: OK, ${who}'s key reads svr-net/eod`;
  return `${shown}: ${who}'s key is valid but cannot read svr-net/eod (GitHub answered ${r.status}): give it Repository access to eod with Contents: read`;
}
