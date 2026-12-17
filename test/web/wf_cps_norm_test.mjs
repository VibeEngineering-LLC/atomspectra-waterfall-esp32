// 1.2.45: waterfall brightness and "norm" in counts/s (rows of 5 s and 600 s look the same for the same cps spectrum).
// Usage: node test/web/wf_cps_norm_test.mjs [web/waterfall.html]
import { readFileSync } from "node:fs";

const path = process.argv[2] || "web/waterfall.html";
const src = readFileSync(path, "utf8");

// --- Extraction ---
const mMatch = src.match(/\/\*WFH-MATH-BEGIN[\s\S]*?WFH-MATH-END\*\//);
let M;
if (!mMatch) {
  console.log("FAIL WFH-MATH block not found");
  process.exit(1);
}
try {
  M = new Function(mMatch[0] + "; return {wfRowSec,wfBright,wfNormFmt,WF_LOGK,WF_NORM_MIN,wfrRowAt};")();
} catch (e) {
  console.log("FAIL WFH-MATH block evaluation: " + e.message);
  process.exit(1);
}

const paintM = src.match(/function paintHeat\(ctx,w,h,bottom\)\{[\s\S]*?\n\}/);
if (!paintM) { console.log("FAIL paintHeat not found"); process.exit(1); }
const rowSecM = src.match(/function rowSec\(li\)\{[^\n]*\}/);
if (!rowSecM) { console.log("FAIL rowSec not found"); process.exit(1); }
const rowMaxM = src.match(/function rowMax\(r\)\{[^\n]*\}/);
if (!rowMaxM) { console.log("FAIL rowMax not found"); process.exit(1); }
const drawM = src.match(/function draw\(\)\{[\s\S]*?\n\}/);
if (!drawM) { console.log("FAIL draw not found"); process.exit(1); }

const paintSrc = paintM[0];
const rowSecSrc = rowSecM[0];
const rowMaxSrc = rowMaxM[0];
const drawSrc = drawM[0];

// --- Sandbox ---
const CH = 16;

function makeEnv(rows, rowDur, rowIv, intervalSec, scaleMode, normMax) {
  if (normMax === undefined) normMax = 30;
  const env = {
    rows, rowDur, rowIv, intervalSec, scaleMode,
    baseIndex: 0, chLo: 0, chHi: CH,
    gain: 40, normMax,
    wfRowSec: M.wfRowSec, wfBright: M.wfBright, wfrRowAt: M.wfrRowAt,
    Math,
    cmap: (t) => [0, Math.round(t * 1e6), 0]   // paintHeat writes col[i]|0: t kept to 1e-6
  };
  const f = new Function("env", "with(env){" + rowSecSrc + "\n" + rowMaxSrc + "\n" + paintSrc + "\n return {paintHeat, rowSec, rowMax};}");
  const painter = f(env);
  env.painter = painter;
  return { painter, env, CH };
}

function paint(env, w, h, bottom) {
  const ctx = {
    createImageData(w, h) { return { data: new Float64Array(w * h * 4) }; },
    putImageData(img) { this.img = img; }
  };
  env.painter.paintHeat(ctx, w, h, bottom);
  const data = ctx.img.data;
  const out = [];
  for (let y = 0; y < h; y++) {
    const row = [];
    for (let x = 0; x < w; x++) row.push(data[(y * w + x) * 4 + 1] / 1e6);
    out.push(row);
  }
  return out;
}

// --- Data ---
const S = Array.from({ length: CH }, (_, c) => ((c % 5) * 2 + (c === 9 ? 200 : 1)) / 5);
function counts(sec) {
  return Uint16Array.from(S, v => Math.round(v * sec));
}

// --- Checks ---
let failures = 0;
function ok(name, cond) {
  if (cond) { console.log("OK   " + name); }
  else { console.log("FAIL " + name); failures++; }
}

for (const mode of ["log", "lin"]) {
  // 1
  {
    const rows = [counts(600), counts(5)];
    const { env } = makeEnv(rows, [600, 0], [0, 5], 5, mode, 30);
    const px = paint(env, 16, 2, 1);
    let allClose = true;
    for (let x = 0; x < 16; x++) { if (Math.abs(px[1][x] - px[0][x]) >= 1e-9) { allClose = false; break; } }
    ok(mode + ": 600-s flash row == 5-s ring row", allClose);
  }
  // 2
  {
    const rows = [counts(600), counts(5)];
    const { env } = makeEnv(rows, [600, 0], [0, 5], 600, mode, 30);
    const px = paint(env, 16, 2, 1);
    let allClose = true;
    for (let x = 0; x < 16; x++) { if (Math.abs(px[1][x] - px[0][x]) >= 1e-9) { allClose = false; break; } }
    ok(mode + ": ring row keeps its arrival interval after the header changed", allClose);
  }
  // 3
  {
    const rows = [counts(600), counts(5)];
    const { env } = makeEnv(rows, [0, 0], [0, 5], 600, mode, 30);
    const px = paint(env, 16, 2, 1);
    let allClose = true;
    for (let x = 0; x < 16; x++) { if (Math.abs(px[1][x] - px[0][x]) >= 1e-9) { allClose = false; break; } }
    ok(mode + ": flash row with duration 0 uses the header interval", allClose);
  }
  // 4
  {
    const base = counts(5);
    const doubled = Uint16Array.from(base, v => v * 2);
    const rows = [base, doubled];
    const { env } = makeEnv(rows, [0, 0], [5, 5], 5, mode, 30);
    const px = paint(env, 16, 2, 1);
    ok(mode + ": brightness grows with cps", px[0][9] > px[1][9]);
  }
  // 5
  {
    const rows = [counts(600), counts(5)];
    const { env } = makeEnv(rows, [600, 0], [0, 5], 5, mode, 30);
    const px = paint(env, 16, 2, 1);
    const unnormalized = M.wfBright(counts(600)[9], 1, 30, mode);
    ok(mode + ": not normalised by counts", Math.abs(px[1][9] - unnormalized) > 1e-6);
  }
}

// 6
{
  const { env } = makeEnv([counts(5)], [600], [5], 5, "log", 30);
  ok("rowSec: flash duration wins", env.painter.rowSec(0) === 600);
}
// 7
{
  const { env } = makeEnv([counts(5)], [0], [5], 600, "log", 30);
  ok("rowSec: arrival interval for ring rows", env.painter.rowSec(0) === 5);
}
// 8
{
  const { env } = makeEnv([counts(5)], [0], [0], 60, "log", 30);
  ok("rowSec: header interval fallback", env.painter.rowSec(0) === 60);
}
// 9
{
  const { env } = makeEnv([counts(5)], [0], [0], 0, "log", 30);
  ok("rowSec: never zero", env.painter.rowSec(0) === 1);
}
// 10
{
  const rows = [counts(600), counts(5)];
  const { env } = makeEnv(rows, [600, 0], [0, 5], 5, "log", 30);
  const a = env.painter.rowMax(rows[0]) / env.painter.rowSec(0);
  const b = env.painter.rowMax(rows[1]) / env.painter.rowSec(1);
  ok("norm peak equal in cps", Math.abs(a - b) < 1e-9);
}
// 11
{
  ok("draw normalises by rowSec", drawSrc.includes("rowMax(rows[li])/rowSec(li)"));
}
// 12
{
  ok("draw floor is WF_NORM_MIN", drawSrc.includes("if(normMax<WF_NORM_MIN)normMax=WF_NORM_MIN;"));
}
// 13
{
  ok("log curve of a 5-s row unchanged", Math.abs(M.wfBright(2, 1, 6, "log") - Math.log1p(10) / Math.log1p(30)) < 1e-12);
}
// 14
{
  ok("norm format", M.wfNormFmt(123.4) === "123" && M.wfNormFmt(0.456) === "0.46");
}

// --- Summary ---
if (failures === 0) {
  console.log("ALL PASSED");
} else {
  console.log(failures + " CHECK(S) FAILED");
  process.exit(1);
}
