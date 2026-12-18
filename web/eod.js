// The desk's data: the bridge's records in svr-net/eod, published with the page under store/ (the Pages workflow
// copies them with the repository's EOD_TOKEN secret, after every round of the bridge that wrote them), read here
// without any key. No prices among them (the data licence).
const STORE = new URL('store/', import.meta.url);
const why = (r) => new Error(`the desk's data answered ${r.status}`);

// One file of the published store as text (null: not there).
export async function eod(path) {
  const r = await fetch(new URL(path, STORE), { cache: 'no-store' });
  if (r.status === 404) return null;
  if (!r.ok) throw why(r);
  return r.text();
}
export const eodJson = async (path) => { const t = await eod(path); return t == null ? null : JSON.parse(t); };

// The bridge's runs, newest first (bridge/cloud/runs.json); null when not read.
export const runs = async () => (await eodJson('bridge/cloud/runs.json')) || [];
export const ago = (iso) => {
  const s = Math.max(0, Math.round((Date.now() - Date.parse(iso)) / 1000));
  return s < 90 ? `${s} s ago` : s < 5400 ? `${Math.round(s / 60)} min ago` : s < 129600 ? `${Math.round(s / 3600)} h ago` : `${Math.round(s / 86400)} days ago`;
};
// A run as words: a data step (the bridge downloading bars or spreads from IBKR, no trading) says so.
const DATA_STEPS = { intraday: '5-minute bars', bars: 'daily bars', spreads: 'quoted spreads' };
// A data step that got nothing only because IBKR refuses this account the data (Frankfurt's 5-minute bars): no failure
// of the bridge's, nothing downloaded either.
const refusedAll = (r) => r.ok && DATA_STEPS[r.step] && /^\S+ [^:;]+: 0 of \d+ shares/.test(r.summary || '') && /; refused by IBKR for \d+/.test(r.summary || '');
export const stepText = (r) => (DATA_STEPS[r.step]
  ? refusedAll(r) ? `got no${r.market ? ` ${r.market}` : ''} ${DATA_STEPS[r.step]}: IBKR refuses them`
    : `${r.ok ? 'downloaded' : 'failed to download'}${r.market ? ` ${r.market}` : ''} ${DATA_STEPS[r.step]}`
  : `${r.ok ? 'ran' : 'failed'} ${r.step}${r.market ? ` ${r.market}` : ''}`);
// The pill: the bridge's last run; none listed, when the bridge last wrote the desk (seen: the account's time).
export function pill(c, list, why2 = '', seen = '') {
  if (list == null) { c.dataset.state = 'bad'; c.textContent = `the desk's data not read${why2 ? `: ${why2}` : ''}`; return; }
  const last = list[0];
  if (!last && seen) {
    const fresh = Date.now() - Date.parse(seen) < 30 * 60000;
    c.dataset.state = fresh ? 'ok' : 'unknown';
    c.textContent = `bridge ${fresh ? 'up' : 'last seen'} · the desk written ${ago(seen)}`;
    return;
  }
  c.dataset.state = !last || refusedAll(last) ? 'unknown' : last.ok ? 'ok' : 'bad';
  c.textContent = last ? `bridge ${stepText(last)} · ${ago(last.at)}` : 'the bridge has not run yet';
}
