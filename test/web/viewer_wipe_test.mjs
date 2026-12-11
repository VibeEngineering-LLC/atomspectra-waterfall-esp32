import { readFileSync } from "node:fs";
import vm from "node:vm";
import { crc32 } from "node:zlib";

// путь к HTML
const htmlPath = process.argv[2] || "scripts/waterfall_viewer.html";
const html = readFileSync(htmlPath, "utf8");

// последний <script>...</script>
const lastOpen = html.lastIndexOf("<script>");
const closeIdx = html.indexOf("</script>", lastOpen);
const scriptSrc = html.substring(lastOpen + 8, closeIdx);

// --- тестовые данные ---
const CHANNELS = 8192;
const STRIDE = 16426;
const BASELINE_LEN = 32768;

function makeSeg(segSeq, nRows, seed) {
  // baseline
  const baseline = Buffer.alloc(BASELINE_LEN);
  for (let i = 0; i < BASELINE_LEN; i++) baseline[i] = (i * 3) & 255;

  // строки
  const rows = Buffer.alloc(nRows * STRIDE);
  for (let i = 0; i < rows.length; i++) rows[i] = (i * 7 + seed) & 255;

  const hlen = 4096;
  const headerObj = {
    saved_rows: 0, saved_at: 0, format: "ASWF", version: 6,
    channels: CHANNELS, dtype: "uint16", byte_order: "LE",
    row_stride: STRIDE,
    row_fields: [
      { name: "counts", offset: 0 },
      { name: "duration", offset: 16384 },
      { name: "row_seq", offset: 16410 },
    ],
    baseline: { channels: CHANNELS, dtype: "uint32" },
    seg_seq: segSeq, interval_sec: 5, started_at: 1760000000,
    calibration: [0, 0.37, 0], kind: "segment", rec_session: 777,
    row_seq_first: segSeq * 10,
    baseline_crc32: crc32(baseline),
  };

  // тело без закрывающей "}"
  let body = JSON.stringify(headerObj);
  body = body.slice(0, -1);

  // префикс: "ASWF" + uint32LE(hlen)
  const prefix = Buffer.alloc(8);
  prefix.write("ASWF", 0, "ascii");
  prefix.writeUInt32LE(hlen, 4);

  const hdrCrc = crc32(Buffer.concat([prefix, Buffer.from(body, "utf8")]));
  const text = body + ',"hdr_crc32":' + hdrCrc + "}";

  // паддинг до hlen
  const padded = Buffer.alloc(hlen, 0x20);
  Buffer.from(text, "utf8").copy(padded);

  // трейлер 64 байта
  const trailer = Buffer.alloc(64);
  trailer.write("ASWT", 0, "ascii");
  trailer.writeUInt16LE(1, 4);
  trailer.writeUInt16LE(64, 6);
  trailer.writeUInt32LE(nRows, 8);
  trailer.writeUInt32LE(crc32(trailer.subarray(0, 60)), 60);

  const data = Buffer.concat([prefix, padded, baseline, rows, trailer]);
  return { name: "seg_" + segSeq + ".aswf", data, rowBytes: rows };
}

const segments = [makeSeg(1, 3, 11), makeSeg(2, 2, 99)];

// --- состояния для проверки ---
const deleted = [];
const downloads = [];
const confirmCalls = [];
let confirmAnswer = false;
const blobs = new Map();
let blobCounter = 0;

// --- фейковый DOM-элемент ---
function makeEl() {
  return {
    value: "", checked: false, disabled: false, readOnly: false,
    textContent: "", innerHTML: "", style: {}, files: [],
    width: 0, height: 0,
    classList: { add() {}, remove() {}, toggle() {} },
    addEventListener() {}, removeEventListener() {},
    appendChild() {},
    getContext() { return {}; },
    getBoundingClientRect() { return { left: 0, top: 0 }; },
    click() { if (this.download) downloads.push({ name: this.download, blob: blobs.get(this.href) }); },
  };
}

const elements = new Map();
const documentStub = {
  getElementById(id) {
    if (!elements.has(id)) elements.set(id, makeEl());
    return elements.get(id);
  },
  createElement() { return makeEl(); },
  querySelector() { return null; },
  querySelectorAll() { return []; },
  addEventListener() {},
  body: makeEl(),
};

// --- контекст VM ---
const ctx = vm.createContext({
  document: documentStub,
  location: { protocol: "http:", origin: "", search: "" },
  URL: {
    createObjectURL(blob) { const u = "blob:" + (++blobCounter); blobs.set(u, blob); return u; },
    revokeObjectURL() {},
  },
  Blob, TextEncoder, TextDecoder, URLSearchParams, btoa,
  console,
  setTimeout: () => 0,
  setInterval: () => 0,
  clearInterval: () => {},
  confirm(msg) { confirmCalls.push(msg); return confirmAnswer; },
  fetch(url, opts) {
    if (opts && opts.method === "POST") {
      if (url.includes("/segment/delete")) {
        const m = url.match(/name=([^&]+)/);
        deleted.push(decodeURIComponent(m[1]));
        return { ok: true, json: async () => ({ ok: true }) };
      }
    }
    if (url.includes("/api/waterfall/segments")) {
      const listing = segments.map((s, i) => ({ name: s.name, idx: i, bytes: s.data.length, finalized: true }));
      return { ok: true, json: async () => listing };
    }
    if (url.includes("/api/waterfall/segment?name=")) {
      const name = decodeURIComponent(url.split("name=")[1].split("&")[0]);
      const seg = segments.find(s => s.name === name);
      return { ok: true, arrayBuffer: async () => ctx.__mk(seg.data) };
    }
    if (url.includes("csrf-token")) {
      return { ok: true, json: async () => ({ token: "t" }) };
    }
    throw new Error("unhandled fetch: " + url);
  },
});

// window === ctx
ctx.window = ctx;

// фабрика ArrayBuffer внутри контекста (без передачи typed arrays извне)
ctx.__mk = vm.runInContext(
  "(arr)=>{const u=new Uint8Array(arr.length);for(let i=0;i<arr.length;i++)u[i]=arr[i];return u.buffer;}",
  ctx
);

// запуск скрипта
vm.runInContext(scriptSrc, ctx);

// заглушки refresh / render
vm.runInContext("refresh=function(){};render=function(){};", ctx);

// --- отчёт ---
let failed = 0;
function ok(name, cond) {
  console.log((cond ? "OK   " : "FAIL ") + name);
  if (!cond) failed++;
}

// --- сценарий ---
try {
  // 1. сборка без wipe
  ctx.document.getElementById("wipe").checked = true;
  await ctx.collectFromBoard();
  await ctx.waitTick();
  ok("viewer_no_wipe_before_save", deleted.length === 0 && downloads.length === 0);

  // 2. confirm = false → ничего не удаляется
  confirmAnswer = false;
  let before = deleted.length;
  await ctx.document.getElementById("dl").onclick();
  ok("viewer_no_wipe_without_confirm", deleted.length === before);

  // 3. confirm = true → удаляются оба сегмента
  confirmAnswer = true;
  before = deleted.length;
  downloads.length = 0;
  await ctx.document.getElementById("dl").onclick();
  ok("viewer_wipe_after_confirm", segments.every(s => deleted.includes(s.name)));

  // 4. проверка скачанного .aswf
  const d = downloads.find(x => x.name.endsWith(".aswf"));
  const buf = Buffer.from(await d.blob.arrayBuffer());
  const hlen = buf.readUInt32LE(4);
  const payload = buf.subarray(8 + hlen + BASELINE_LEN);
  const expected = Buffer.concat(segments.map(s => s.rowBytes));
  ok("viewer_rows_byte_exact", payload.equals(expected));

  const hdrText = buf.subarray(8, 8 + hlen).toString("utf8");
  const h = JSON.parse(hdrText.trim());
  const pos = buf.subarray(8, 8 + hlen).indexOf(',"hdr_crc32":');
  ok("viewer_stitched_header",
    h.kind === "stitched" && h.row_stride === STRIDE &&
    h.seg_seq === undefined && h.rec_session === undefined &&
    crc32(buf.subarray(0, 8 + pos)) === h.hdr_crc32
  );

  ok("viewer_baseline_kept",
    buf.subarray(8 + hlen, 8 + hlen + BASELINE_LEN).equals(segments[0].data.subarray(4104, 4104 + BASELINE_LEN))
  );

  // 5. sidecar .segments.jsonl
  const side = downloads.find(x => x.name.endsWith(".segments.jsonl"));
  const lines = (await side.blob.text()).trim().split("\n").map(JSON.parse);
  ok("viewer_sidecar",
    lines.length === 2 &&
    lines[0].confirmed === true && lines[0].hdr_crc_ok === true &&
    lines[1].file_row_index === 3 &&
    typeof lines[0].baseline_b64 === "string" &&
    lines[1].baseline_b64 === undefined
  );
} catch (e) {
  console.error(e);
  process.exit(1);
}

// итог
if (failed) { console.log("FAILED: " + failed); process.exit(1); }
else console.log("ALL OK");
