#pragma once
// The GUI, embedded so the binary is self-contained. Stat tiles + watchlist +
// positions + event log, polling /state.json once a second. Neutral ink for
// text; status green/red only for P&L and always paired with a +/− sign and
// arrow so state is never color-alone. Light & dark from the same structure.
namespace se {

inline const char* DASHBOARD_HTML = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>stock-engine</title>
<style>
  :root {
    --bg:#f6f7f9; --surface:#ffffff; --ink:#1a1d21; --ink-2:#5c6470;
    --ink-3:#8a919c; --line:#e3e6ea; --good:#0a7d33; --bad:#b42318;
    --accent:#3b5bdb; --mono:ui-monospace,SFMono-Regular,Menlo,monospace;
  }
  @media (prefers-color-scheme: dark) {
    :root { --bg:#101215; --surface:#191c20; --ink:#e8eaed; --ink-2:#a8b0ba;
            --ink-3:#6f7883; --line:#2a2f36; --good:#4ade80; --bad:#f87171;
            --accent:#748ffc; }
  }
  * { box-sizing:border-box; margin:0; }
  body { background:var(--bg); color:var(--ink);
         font:14px/1.45 -apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif;
         padding:20px; max-width:1100px; margin:0 auto; }
  h1 { font-size:16px; font-weight:600; display:flex; align-items:center; gap:10px; }
  h1 .mode { font-size:11px; font-weight:700; letter-spacing:.06em; color:var(--accent);
             border:1px solid currentColor; border-radius:4px; padding:1px 7px; }
  .meta { color:var(--ink-3); font-size:12px; margin:4px 0 16px; }
  .tiles { display:grid; grid-template-columns:repeat(auto-fit,minmax(150px,1fr));
           gap:10px; margin-bottom:18px; }
  .tile { background:var(--surface); border:1px solid var(--line); border-radius:8px;
          padding:12px 14px; }
  .tile .k { font-size:11px; letter-spacing:.05em; text-transform:uppercase;
             color:var(--ink-3); }
  .tile .v { font-size:22px; font-weight:600; font-variant-numeric:tabular-nums;
             margin-top:2px; }
  h2 { font-size:12px; letter-spacing:.05em; text-transform:uppercase;
       color:var(--ink-2); margin:18px 0 8px; }
  .card { background:var(--surface); border:1px solid var(--line); border-radius:8px;
          overflow-x:auto; }
  table { width:100%; border-collapse:collapse; font-variant-numeric:tabular-nums; }
  th { text-align:left; font-size:11px; letter-spacing:.04em; text-transform:uppercase;
       color:var(--ink-3); font-weight:500; padding:8px 14px;
       border-bottom:1px solid var(--line); }
  td { padding:7px 14px; border-bottom:1px solid var(--line); }
  tr:last-child td { border-bottom:none; }
  td.num, th.num { text-align:right; }
  .up   { color:var(--good); }
  .down { color:var(--bad); }
  .dim  { color:var(--ink-3); }
  .log { font-family:var(--mono); font-size:12px; padding:10px 14px;
         max-height:320px; overflow-y:auto; white-space:pre-wrap; }
  .log div { padding:1px 0; }
  .empty { color:var(--ink-3); padding:14px; }
</style></head><body>
<h1>stock-engine <span class="mode" id="mode">–</span></h1>
<div class="meta" id="meta">connecting…</div>

<div class="tiles">
  <div class="tile"><div class="k">Paper cash</div><div class="v" id="cash">–</div></div>
  <div class="tile"><div class="k">Realized P&amp;L</div><div class="v" id="realized">–</div></div>
  <div class="tile"><div class="k">Signals</div><div class="v" id="signals">–</div></div>
  <div class="tile"><div class="k">Orders</div><div class="v" id="orders">–</div></div>
</div>

<h2>Watchlist</h2>
<div class="card"><table id="watch">
  <thead><tr><th>Symbol</th><th class="num">LTP</th><th class="num">z (recent)</th>
  <th class="num">Age</th></tr></thead><tbody></tbody></table>
  <div class="empty" id="watch-empty">no ticks yet</div></div>

<h2>Open positions</h2>
<div class="card"><table id="pos">
  <thead><tr><th>Symbol</th><th class="num">Qty</th><th class="num">Entry</th>
  <th class="num">LTP</th><th class="num">Target exit</th>
  <th class="num">Net P&amp;L now</th></tr></thead><tbody></tbody></table>
  <div class="empty" id="pos-empty">flat</div></div>

<h2>Event log</h2>
<div class="card"><div class="log" id="log"></div></div>

<script>
const fmt = (v, d=2) => Number(v).toLocaleString('en-IN',
                        { minimumFractionDigits:d, maximumFractionDigits:d });
const pnlCell = v => {
  const cls = v > 0 ? 'up' : v < 0 ? 'down' : 'dim';
  const arrow = v > 0 ? '▲' : v < 0 ? '▼' : '–';
  const sign  = v > 0 ? '+' : '';
  return `<span class="${cls}">${arrow} ${sign}${fmt(v)}</span>`;
};
async function refresh() {
  try {
    const s = await (await fetch('/state.json')).json();
    document.getElementById('mode').textContent = s.mode;
    document.getElementById('meta').textContent =
      `feed: ${s.feed} · news scorer: ${s.scorer} · ${new Date().toLocaleTimeString()}`;
    document.getElementById('cash').textContent = '₹' + fmt(s.cash);
    document.getElementById('realized').innerHTML = pnlCell(s.realized);
    document.getElementById('signals').textContent = s.signals;
    document.getElementById('orders').textContent  = s.orders;

    const wb = document.querySelector('#watch tbody');
    wb.innerHTML = s.watchlist.map(w => {
      const age = Math.max(0, (s.now_ns - w.ts_ns) / 1e9);
      return `<tr><td>${w.symbol}</td><td class="num">${fmt(w.ltp)}</td>
        <td class="num">${fmt(w.z)}</td>
        <td class="num dim">${age < 90 ? fmt(age,0) + 's' : '>90s'}</td></tr>`;
    }).join('');
    document.getElementById('watch-empty').style.display =
      s.watchlist.length ? 'none' : 'block';

    const pb = document.querySelector('#pos tbody');
    pb.innerHTML = s.positions.map(p =>
      `<tr><td>${p.symbol}</td><td class="num">${p.qty}</td>
       <td class="num">${fmt(p.entry)}</td><td class="num">${fmt(p.ltp)}</td>
       <td class="num">${fmt(p.target)}</td>
       <td class="num">${pnlCell(p.net_now)}</td></tr>`).join('');
    document.getElementById('pos-empty').style.display =
      s.positions.length ? 'none' : 'block';

    document.getElementById('log').innerHTML =
      s.events.map(e => `<div>${e.replace(/</g,'&lt;')}</div>`).join('');
  } catch (e) {
    document.getElementById('meta').textContent = 'engine unreachable — retrying…';
  }
}
refresh(); setInterval(refresh, 1000);
</script></body></html>
)HTML";

} // namespace se
