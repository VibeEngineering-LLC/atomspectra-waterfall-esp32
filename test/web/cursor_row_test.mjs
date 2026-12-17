// 1.2.32 (pass3B #3): drawCursor и mousemove обязаны переводить y в строку одной формулой с растяжением visRows().
// Usage: node test/web/cursor_row_test.mjs [путь к waterfall.html]. Мутант: test/web/mutate_cursor_row.sh
import { readFileSync } from "node:fs";
const page = readFileSync(process.argv[2] || "web/waterfall.html", "utf8");
let failed = 0;
function ok(name, c) { console.log((c ? "OK   " : "FAIL ") + name); if (!c) failed++; }
// 1.2.33 (#AWF-UI-1): формула вынесена в wfhRowAt (блок WFH-MATH), visRows() = wfhVisRows(rows.length,WFHd); mousemove и drawCursor вызывают её одинаково
const vr = page.match(/\/\*WFH-MATH-BEGIN[\s\S]*?WFH-MATH-END\*\//);
const dc = page.match(/function drawCursor\(\)\{[\s\S]*?\n\}/);
// 1.2.45 («Одна запись», оператор): строк меньше высоты окна -> растяжение на всю высоту (wfrRowAt), иначе 1 строка = 1 px (wfhRowAt)
const mm = page.match(/var li=wfrRowAt\(y,bottom,baseIndex,rows\.length,WFHd\);[^\n]*\n var inWf/);
ok("блок WFH-MATH, drawCursor и вызов wfrRowAt в mousemove найдены", !!(vr && dc && mm));
const m = dc && dc[0].match(/var li=([^;]+);/);
ok("drawCursor: li считается через wfrRowAt (та же формула, что mousemove)", !!(m && m[1] === "wfrRowAt(y,bottom,baseIndex,rows.length,WFHd)"));
const ph = page.match(/function paintHeat\([^)]*\)\{[\s\S]*?\n\}/);
ok("paintHeat (заливка): та же формула с высотой h своего холста", !!ph && /var li=wfrRowAt\(y,bottom,baseIndex,rows\.length,h\);/.test(ph[0]));
ok("оверлей: курсор и readout — wfrRowAt(fy*ovH,…,ovH)", (page.match(/wfrRowAt\(fy\*ovH,bottom,baseIndex,rows\.length,ovH\)/g) || []).length === 2 && /scrollAcc\+=frac\*ovH;/.test(page));
if (vr && m) {
  const f = new Function("bottom", "baseIndex", "y", "rows", "WFHd", vr[0] + "; return " + m[1] + ";");
  const R = (n) => ({ length: n });
  ok("256 строк в окне 520: растяжение, y=200 -> строка 255-floor(200*256/520)=157", f(255, 0, 200, R(256), 520) === 157);
  ok("256 строк в окне 520: y=519 -> строка 0 (тёмного поля нет)", f(255, 0, 519, R(256), 520) === 0);
  ok("600 строк в окне 520: (bottom-y)-baseIndex, 1:1", f(599, 40, 100, R(600), 520) === 599 - 100 - 40);
}
if (failed) { console.log("FAILED: " + failed); process.exit(1); }
console.log("ALL OK");
