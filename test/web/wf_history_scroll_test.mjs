// Release gate 1.2.44 P2-1/P2-2: flash history after reboot keeps the row indices >= 0 and the slider can scroll into it; the server does not subtract the RAM ring a second time.
// Usage: node test/web/wf_history_scroll_test.mjs [web/waterfall.html] [main/web_waterfall.c]
import { readFileSync } from "node:fs";
const page = readFileSync(process.argv[2] || "web/waterfall.html", "utf8");
const csrc = readFileSync(process.argv[3] || "main/web_waterfall.c", "utf8");
let failed = 0;
const ok = (name, c) => { console.log((c ? "OK   " : "FAIL ") + name); if (!c) failed++; };

// ── Extract WFH-MATH helper block ──────────────────────────────────────────
const blk = page.match(/\/\*WFH-MATH-BEGIN[\s\S]*?WFH-MATH-END\*\//);
if (!blk) { console.log("FAIL WFH-MATH block not found"); process.exit(1); }
const M = new Function(blk[0] + "; return {wfhWin,wfhSliderBottom,wfhPrepend,wfhRowNo,wfhLiveSec};")();
ok("wfhWin is a function", typeof M.wfhWin === "function");
ok("wfhSliderBottom is a function", typeof M.wfhSliderBottom === "function");
ok("wfhPrepend is a function", typeof M.wfhPrepend === "function");

// ── Extract backfillHistory source ──────────────────────────────────────────
const bfm = page.match(/async function backfillHistory\(want\)\{[\s\S]*?\n\}\r?\n(?=function connectWS)/);
if (!bfm) { console.log("FAIL backfillHistory not found"); process.exit(1); }
const src = bfm[0];
ok("backfillHistory source extracted", src.includes("async function backfillHistory"));

// ── Sandbox context ─────────────────────────────────────────────────────────
const ctx = {
  window: {},
  fetch: null,
  csrfToken: "x",
  loadCsrf: async () => {},
  CH: 4,
  rows: [],
  rowTs: [],
  rowDur: [],
  rowIv: [],
  recView: false,
  baseIndex: 0,
  idxShift: 0,
  viewBottom: -1,
  lg: () => {},
  t: (k) => k,
  tfmt: (k) => k,
  scheduleDraw: () => {},
  DataView,
  Uint16Array,
  Math,
  String,
  lastUrl: "",
  wfhPrepend: M.wfhPrepend   // page global used by backfillHistory
};

// ── aswh(n, ch) helper ──────────────────────────────────────────────────────
function aswh(n, ch) {
  const recSize = 16 + 2 * ch;
  const buf = new ArrayBuffer(12 + n * recSize);
  const dv = new DataView(buf);
  dv.setUint8(0, 0x41); // 'A'
  dv.setUint8(1, 0x53); // 'S'
  dv.setUint8(2, 0x57); // 'W'
  dv.setUint8(3, 0x48); // 'H'
  dv.setUint32(4, ch, true);
  dv.setUint32(8, n, true);
  for (let i = 0; i < n; i++) {
    const off = 12 + i * recSize;
    dv.setUint32(off + 0, 1000 + i, true); // end-time
    dv.setUint32(off + 4, 60, true);        // duration
    // bytes off+8 .. off+15 stay zero
    for (let c = 0; c < ch; c++) {
      dv.setUint16(off + 16 + 2 * c, 7, true);
    }
  }
  return buf;
}

// ── Mock fetch (plain async function, no `this`) ────────────────────────────
const mockFetch = async function (url, opts) {
  ctx.lastUrl = url;
  const n = Number(new URL(url, "http://h").searchParams.get("rows"));
  return { ok: true, arrayBuffer: async () => aswh(n, ctx.CH) };
};
ctx.window.heavyFetch = mockFetch;
ctx.fetch = mockFetch;

// ── Compile backfillHistory inside with(ctx) sandbox ────────────────────────
const mk = new Function("ctx", "with(ctx){ " + "return (" + src.replace(/^async function backfillHistory/, "async function") + "); }");
const fn = mk(ctx);
ok("backfillHistory compiles in sandbox", typeof fn === "function");

// ── Scenario helper ─────────────────────────────────────────────────────────
async function scenario(first, nr) {
  ctx.rows = Array.from({ length: nr }, () => new Uint16Array(4));
  ctx.rowTs = new Array(nr).fill(0);
  ctx.rowDur = new Array(nr).fill(0);
  ctx.baseIndex = first;
  ctx.idxShift = 0;
  ctx.viewBottom = -1;
  ctx.CH = 4;
  ctx.lastUrl = "";
  if (256 - nr > 0) {
    await fn(256 - nr);
  }
  const n = ctx.rows.length;
  const last = ctx.baseIndex + n - 1;
  let good = 0;
  for (let v = 1; v <= 96; v++) {
    const b = M.wfhSliderBottom(v, last, ctx.baseIndex, n, 160);
    if (b >= 0 && b === last - v) good++;
  }
  return { n, base: ctx.baseIndex, good, url: ctx.lastUrl };
}

// ── Check 1: no reboot ──────────────────────────────────────────────────────
let r = await scenario(100, 256);
ok(`scenario(100,256): n===256 (got ${r.n})`, r.n === 256);
ok(`scenario(100,256): good===96 (got ${r.good})`, r.good === 96);

// ── Check 2: ring empty after reboot ────────────────────────────────────────
r = await scenario(0, 0);
ok(`scenario(0,0): n===256 (got ${r.n})`, r.n === 256);
ok(`scenario(0,0): base>=0 (got ${r.base})`, r.base >= 0);
ok(`scenario(0,0): good===96 (got ${r.good})`, r.good === 96);
ok(`scenario(0,0): url contains rows=256 (got ${r.url})`, r.url.includes("rows=256"));

// ── Check 3: ring 20 + 236 from flash ───────────────────────────────────────
r = await scenario(0, 20);
ok(`scenario(0,20): n===256 (got ${r.n})`, r.n === 256);
ok(`scenario(0,20): base>=0 (got ${r.base})`, r.base >= 0);
ok(`scenario(0,20): good===96 (got ${r.good})`, r.good === 96);
ok(`scenario(0,20): url contains rows=236 (got ${r.url})`, r.url.includes("rows=236"));

// ── Check 4: ring 120 + 136 from flash ──────────────────────────────────────
r = await scenario(5, 120);
ok(`scenario(5,120): n===256 (got ${r.n})`, r.n === 256);
ok(`scenario(5,120): base>=0 (got ${r.base})`, r.base >= 0);
ok(`scenario(5,120): good===96 (got ${r.good})`, r.good === 96);
ok(`scenario(5,120): url contains rows=136 (got ${r.url})`, r.url.includes("rows=136"));

// ── Check 5: shift keeps a scrolled view on the same row ────────────────────
{
  ctx.rows = Array.from({ length: 120 }, () => new Uint16Array(4));
  ctx.rowTs = new Array(120).fill(0);
  ctx.rowDur = new Array(120).fill(0);
  ctx.baseIndex = 5;
  ctx.viewBottom = 5 + 120 - 1 - 10;
  ctx.CH = 4;
  ctx.lastUrl = "";
  const keep = ctx.rows[ctx.viewBottom - ctx.baseIndex];
  await fn(136);
  ok(`shift(5,120→136): viewBottom>=0 (got ${ctx.viewBottom})`, ctx.viewBottom >= 0);
  ok(`shift(5,120→136): row preserved at viewBottom`, ctx.rows[ctx.viewBottom - ctx.baseIndex] === keep);
}

// ── Check 5b (F2): live-row number and time survive the history prepend ───
{
  const T0 = 1700000000, IV = 600;
  const rowT = (r) => { const li = ctx.rows.indexOf(r), g = ctx.baseIndex + li; return { no: M.wfhRowNo(g, ctx.idxShift), t: M.wfhLiveSec(g, ctx.idxShift, T0, IV) }; };
  for (const [first, nr] of [[0, 1], [40, 40], [5, 120]]) {
    ctx.rows = Array.from({ length: nr }, () => new Uint16Array(4));
    ctx.rowTs = new Array(nr).fill(0); ctx.rowDur = new Array(nr).fill(0);
    ctx.baseIndex = first; ctx.idxShift = 0; ctx.viewBottom = -1; ctx.CH = 4;
    const live = ctx.rows[0], before = rowT(live);
    await fn(256 - nr);
    const after = rowT(live);
    ok(`F2(${first},${nr}): live row number ${before.no} kept (got ${after.no})`, after.no === first && before.no === first);
    ok(`F2(${first},${nr}): live row time kept (shift ${after.t - before.t} s)`, after.t === T0 + first * IV && before.t === after.t);
    ok(`F2(${first},${nr}): elapsed form kept`, M.wfhLiveSec(ctx.baseIndex + ctx.rows.indexOf(live), ctx.idxShift, 0, IV) === first * IV);
  }
  ok("F2: readout uses wfhLiveSec with idxShift", /wfhLiveSec\(gIdx,idxShift,startedAt,intervalSec\)/.test(page) && /wfhLiveSec\(gIdx,idxShift,0,intervalSec\)/.test(page));
  ok("F2: HUD and slice numbers use wfhRowNo", /#"\+wfhRowNo\(gIdx,idxShift\)/.test(page) && (page.match(/wfhRowNo\(baseIndex\+li\w*,idxShift\)/g) || []).length === 4);
  ok("F2: clearRows resets idxShift", /function clearRows\(\)\{[^}]*idxShift=0/.test(page));
}

// ── Check 6: wfhPrepend pure helper ─────────────────────────────────────────
{
  const a = M.wfhPrepend(10, 4);
  const b = M.wfhPrepend(3, 10);
  ok(`wfhPrepend(10,4)=={b:6,shift:0} (got ${JSON.stringify(a)})`, JSON.stringify(a) === JSON.stringify({ b: 6, shift: 0 }));
  ok(`wfhPrepend(3,10)=={b:0,shift:7} (got ${JSON.stringify(b)})`, JSON.stringify(b) === JSON.stringify({ b: 0, shift: 7 }));
}

// ── Check 7: wfhSliderBottom clamping ───────────────────────────────────────
{
  const lo = M.wfhSliderBottom(0, 255, 0, 256, 160);
  const hi = M.wfhSliderBottom(200, 255, 0, 256, 160);
  ok(`wfhSliderBottom(0,255,0,256,160)===-1 (got ${lo})`, lo === -1);
  ok(`wfhSliderBottom(200,255,0,256,160)===159 (got ${hi})`, hi === 159);
}

// ── Check 8: P2-1 server C source ───────────────────────────────────────────
{
  const hMatch = csrc.match(/static esp_err_t h_history\([\s\S]*?\n\}/);
  const htext = hMatch ? hMatch[0] : "";
  ok("h_history function found in C source (len>0)", htext.length > 0);
  ok("h_history: no 'want -= s.ring_count'", !/want\s*-=\s*s\.ring_count/.test(htext));
  ok("h_history: no 'ring_count >= want'", !/ring_count\s*>=\s*want/.test(htext));
}

// ── Summary ─────────────────────────────────────────────────────────────────
if (failed) { console.log("FAILED: " + failed); process.exit(1); }
console.log("ALL OK");
