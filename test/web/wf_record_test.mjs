// 1.2.45 «Одна запись»: группировка записей, сетка времени, имп/с, разрыв, растяжение 3 строк, >256 строк порциями.
// Блоки WFH-MATH и WFR-MATH из web/waterfall.html; данные — test/web/fixtures/wf1245_records.json (wf_seg_dump по 13 файлам платы).
// Usage: node test/web/wf_record_test.mjs [путь к странице]
import { readFileSync } from "node:fs";
const page = readFileSync(process.argv[2] || "web/waterfall.html", "utf8");
const fx = JSON.parse(readFileSync(new URL("./fixtures/wf1245_records.json", import.meta.url), "utf8"));
let failed = 0;
function ok(name, cond) { if (cond) console.log("ok   " + name); else { console.log("FAIL " + name); failed++; } }
const h = page.match(/\/\*WFH-MATH-BEGIN[\s\S]*?WFH-MATH-END\*\//), r = page.match(/\/\*WFR-MATH-BEGIN[\s\S]*?WFR-MATH-END\*\//);
ok("блоки WFH-MATH и WFR-MATH найдены", !!(h && r));
if (!h || !r) { console.log("FAILED: " + failed); process.exit(1); }
const M = new Function(h[0] + "\n" + r[0] + "; return {wfrGroup,wfrStart,wfrGridNew,wfrSlot,wfrAdd,wfrView,wfrTicks,wfrRange,wfrLoadSeg,wfrRowAt,wfBright,wfBrightInv,wfrMerge,wfrEvery,wfrMissing,wfrSame,wfrIsLive};")();
const segs = fx.segments, rowsOf = (idx) => fx.rows[idx] || [];
function grid(rec) { const G = M.wfrGridNew(rec); for (const e of rec.segs) for (const x of rowsOf(e.idx)) M.wfrAdd(G, x[0], x[1], new Float64Array([x[4]])); return G; }

// 1. Записи по реальному списку сегментов
const recs = M.wfrGroup(segs), ids = recs.map(x => x.segs.map(e => e.idx).join(","));
ok(`записей 3 (получено ${recs.length}: ${ids.join(" | ")})`, recs.length === 3);
ok("запись 1: seg 3305, шаг 600 с, 11 строк", ids[0] === "3305" && recs[0].step === 600 && recs[0].rows === 11);
ok("запись 2: seg 3306…3314 (две сессии, разрыв 912 с <= 2*600+120), 59 строк", ids[1] === "3306,3307,3308,3309,3310,3311,3312,3313,3314" && recs[1].rows === 59 && recs[1].sessions === 2);
ok("запись 3: seg 3315, 3316, шаг 5 с, 1078 строк", ids[2] === "3315,3316" && recs[2].step === 5 && recs[2].rows === 1078);
ok("ни одна запись не смешивает шаги", recs.every(x => x.segs.every(e => e.step === x.step)));
ok("пустой сегмент 3304 не входит ни в одну запись", recs.every(x => x.segs.every(e => e.rows > 0)));
ok("разрыв 1375 с (> 2*600+120) между 3305 и 3306 — новая запись", recs[0].t_last === 1797456993 && recs[1].t_first === 1797458368);
const syn = M.wfrGroup([{idx:1,rows:3,step:5,session:7,t_first:105,t_last:115,finalized:true},{idx:2,rows:2,step:10,session:7,t_first:125,t_last:135,finalized:true},{idx:3,rows:2,step:10,session:7,t_first:5000,t_last:5010,finalized:true},{idx:4,rows:0,step:0,session:0,t_first:0,t_last:0,finalized:false}]);
ok("смена шага в той же сессии — новая запись; та же сессия — та же запись при любом разрыве", syn.length === 2 && syn[0].step === 5 && syn[1].segs.length === 2);
ok("пустой открытый сегмент — текущая запись «идёт»", syn[1].running === true && syn[0].running === false);

// 2. Время и имп/с: запись 5 с (все 1078 строк), подробный вид (m = 1)
const R3 = recs[2], G3 = grid(R3), V3 = M.wfrView(G3, 1e9, false), all3 = R3.segs.flatMap(e => rowsOf(e.idx));
const n3 = G3.cnt.reduce((a, b) => a + b, 0);
ok(`5 с: все 1078 строк в сетке (сумма ${n3})`, n3 === 1078 && all3.length === 1078);
let tBad = 0, cBad = 0;
for (const x of all3) {
  const s = M.wfrSlot(G3, x[0]), te = V3.ts[s], mid = x[0] - x[1] / 2;
  if (!(mid > te - G3.span && mid <= te)) tBad++;
  if (G3.cnt[s] === 1) { const cps = V3.rows[s][0] / G3.step, ref = x[4] / x[1]; if (Math.abs(cps - ref) > 1e-3 * ref) cBad++; }
}
ok(`5 с: середина каждой строки внутри своей строки экрана (ошибок ${tBad})`, tBad === 0);
ok(`5 с: имп/с строки = отсчёты / длительность из файла (ошибок ${cBad})`, cBad === 0);
const mean = (V, G) => { const a = V.rows.filter(Boolean).map(x => x[0] / G.step); return a.reduce((p, q) => p + q, 0) / a.length; };
const mean3 = mean(V3, G3), G1 = grid(recs[0]), V1 = M.wfrView(G1, 1e9, false), mean1 = mean(V1, G1);
ok(`600 с и 5 с дают одну скорость: ${mean1.toFixed(1)} и ${mean3.toFixed(1)} имп/с (разница < 5 %)`, Math.abs(mean1 - mean3) < 0.05 * mean3 && mean3 > 150 && mean3 < 180);
ok("начало записи 1 = конец первой строки − 600 с, строка экрана 0 кончается концом первой строки", M.wfrStart(recs[0]) === 1797450393 && V1.ts[0] === 1797450993);
const Gc = M.wfrGridNew({t_first: 100, t_last: 200, step: 5});
M.wfrAdd(Gc, 100, 78, [780]);
ok("строка-перенос 78 с после перезагрузки: 780 отсчётов -> 10 имп/с", Math.abs(M.wfrView(Gc, 1e9, false).rows[0][0] / 5 - 10) < 1e-6);
const Ga = M.wfrGridNew({t_first: 10, t_last: 40, step: 10});
M.wfrAdd(Ga, 10, 10, [100]); M.wfrAdd(Ga, 40, 10, [300]);
const Va = M.wfrView(Ga, 2, true);
ok("усреднение по строкам, а не по ячейкам: [100, пусто] -> 100, [пусто, 300] -> 300", Va.m === 2 && Va.rows[0][0] === 100 && Va.rows[1][0] === 300);

// 3. Разрыв виден: запись 2
const G2 = grid(recs[1]), V2 = M.wfrView(G2, 520, true), nulls2 = V2.rows.map((a, i) => a ? -1 : i).filter(i => i >= 0), gi = nulls2[0];
ok(`запись 2: разрыв — пустая строка экрана (пустых ${nulls2.length}, m=${V2.m})`, V2.m === 1 && nulls2.length >= 1);
ok("разрыв стоит между 3307 (конец 1797463768) и 3308 (конец 1797464680)", gi > 0 && V2.ts[gi - 1] >= 1797463768 && V2.ts[gi] < 1797464680 && V2.ts[gi + 1] >= 1797464680);

// 4. Мало строк: текущая запись из 3 строк растянута на всё окно
const R7 = M.wfrGroup(segs.filter(e => e.idx === 3307).map(e => Object.assign({}, e, {finalized: false})))[0], G7 = grid(R7), V7 = M.wfrView(G7, 520, true);
ok(`3 строки: 3 строки экрана без разрывов, запись идёт (${V7.rows.length})`, V7.rows.length === 3 && V7.rows.every(Boolean) && R7.running);
const band = [0, 0, 0]; let dark = 0;
for (let y = 0; y < 520; y++) { const li = M.wfrRowAt(y, 2, 0, 3, 520); if (li >= 0 && li < 3) band[li]++; else dark++; }
ok(`3 строки растянуты на 520 px: полосы ${band.join("/")}, тёмных ${dark}`, dark === 0 && band.every(b => b >= 173 && b <= 174));
ok("новейшая строка вверху (y=0 -> строка 2, y=519 -> строка 0)", M.wfrRowAt(0, 2, 0, 3, 520) === 2 && M.wfrRowAt(519, 2, 0, 3, 520) === 0);
ok("много строк (600 > 520): 1 строка = 1 px, как раньше", M.wfrRowAt(100, 599, 40, 600, 520) === 599 - 100 - 40);
const rg = M.wfrRange(V7.ts, G7.span, 2, 0, 3, 520), tk = M.wfrTicks(rg.tTop, rg.tBot, 520, 28);
ok("видимый интервал 3 строк = вся запись (начало первой … конец последней)", rg.tBot === M.wfrStart(R7) && rg.tTop === R7.t_last);
ok(`шкала времени: шаг ${tk[0] && tk[0].st} с, тики кратны шагу и лежат в окне`, tk.length >= 3 && tk.every(k => k.t % k.st === 0 && k.y >= 0 && k.y <= 520) && tk[0].st * 520 / (rg.tTop - rg.tBot) >= 28);

// 5. Больше 256 строк: усреднение имп/с без пропуска строк и чтение порциями
const VF = M.wfrView(G3, 520, true);
ok(`1078 строк, окно 520: m=${VF.m}, строк экрана ${VF.rows.length}`, VF.m === Math.ceil(G3.sum.length / 520) && VF.m >= 2 && VF.rows.length <= 520);
let aBad = 0, used = 0;
for (let j = 0; j < VF.rows.length; j++) {
  const mem = all3.filter(x => Math.floor(M.wfrSlot(G3, x[0]) / VF.m) === j); used += mem.length;
  if (!mem.length) { if (VF.rows[j]) aBad++; continue; }
  const ref = mem.reduce((a, x) => a + x[4] * G3.step / x[1], 0) / mem.length;
  if (!VF.rows[j] || Math.abs(VF.rows[j][0] - ref) > 1e-3 * ref) aBad++;
}
ok(`усреднение: строка экрана = среднее её строк (ошибок ${aBad}), учтены все ${used} строк`, aBad === 0 && used === 1078);
function aswh(a) {
  const rs = 18, b = new ArrayBuffer(12 + a.length * rs), dv = new DataView(b);
  [65, 83, 87, 72].forEach((c, i) => dv.setUint8(i, c)); dv.setUint32(4, 1, true); dv.setUint32(8, 256, true);
  a.forEach((x, i) => { const o = 12 + i * rs; dv.setUint32(o, x[0], true); dv.setUint32(o + 4, x[1], true); dv.setUint32(o + 8, x[2], true); dv.setUint32(o + 12, x[3], true); dv.setUint16(o + 16, Math.min(65535, x[4]), true); });
  return b;
}
const urls = []; let got = [];
let lim = Infinity;   // строк в файле на момент запроса (дочитывание растущего сегмента)
const fetchAb = async (u) => { urls.push(u); const q = new URL(u, "http://x"), idx = +q.searchParams.get("seg"), skip = +q.searchParams.get("skip"), n = +q.searchParams.get("rows"), ev = +(q.searchParams.get("every") || 1), all = rowsOf(idx).slice(0, lim), a = []; for (let p = skip; p < all.length && a.length < n; p += ev) a.push(all[p]); return aswh(a); };
const n15 = await M.wfrLoadSeg(fetchAb, 3315, 0, (a) => { got = got.concat(a); });
ok(`seg 3315 (721 строка) порциями: ${urls.length} запроса, прочитано ${n15}`, n15 === 721 && urls.length === 3 && /skip=0&rows=256$/.test(urls[0]) && /skip=256&/.test(urls[1]) && /skip=512&/.test(urls[2]));
ok("порции: время, длительность и seq строк совпадают с файлом", got.length === 721 && got.every((x, i) => x.end === rowsOf(3315)[i][0] && x.seq === rowsOf(3315)[i][3] && x.dur === 5));
urls.length = 0; got = [];
const tail = await M.wfrLoadSeg(fetchAb, 3316, 300, (a) => { got = got.concat(a); });
ok(`дочитывание новых строк (skip=300): ${tail} = 357 − 300, один запрос`, tail === 57 && urls.length === 1 && got[0].seq === rowsOf(3316)[300][3]);

// 6. Цветовая шкала: подписи обратны яркости
let inv = 0;
for (const mode of ["log", "lin"]) for (const t of [0, 0.25, 0.5, 0.75, 1]) { const v = M.wfBrightInv(t, 1.3, 7.5, mode); if (Math.abs(M.wfBright(v, 1.3, 7.5, mode) - t) > 1e-9) inv++; }
ok(`цветовая шкала: число у доли t даёт ту же яркость (ошибок ${inv})`, inv === 0);
ok("цветовая шкала: верх = норма (lin, контраст 1)", Math.abs(M.wfBrightInv(1, 1, 42, "lin") - 42) < 1e-12);

// 8. Разбор 1.2.45 (F1, F5–F9)
const S = (o) => Object.assign({rows: 3, step: 5, session: 7, t_first: 105, t_last: 115, finalized: true, bytes: 0}, o);
const f1 = M.wfrGroup([S({idx: 1}), S({idx: 2, rows: 1, step: 0, t_first: 120, t_last: 120, finalized: false})]);
ok("F1: сегмент с шагом 0 той же сессии продолжает запись (не «legacy», живое обновление не замирает)", f1.length === 1 && !f1[0].legacy && f1[0].segs.length === 2 && f1[0].running === true);
const f1b = M.wfrGroup([S({idx: 1}), S({idx: 2, rows: 1, step: 0, session: 8, t_first: 120, t_last: 120})]);
ok("F1: шаг 0 другой сессии — только для скачивания", f1b.length === 2 && f1b[1].legacy === true);
const one = M.wfrGroup([S({idx: 1})])[0], two = M.wfrGroup([S({idx: 1}), S({idx: 2, t_first: 120, t_last: 130})])[0];
ok("F1/F5: запись, к которой присоединился сегмент или у которой кольцо стёрло первый сегмент, — та же (wfrSame)", M.wfrSame(one, two) && M.wfrSame({segs: [{idx: 1}, {idx: 2}, {idx: 3}]}, {segs: [{idx: 2}, {idx: 3}, {idx: 4}]}) && !M.wfrSame({segs: [{idx: 1}]}, {segs: [{idx: 2}]}));
const f9 = M.wfrGroup([S({idx: 1, t_first: 1000, t_last: 1100}), S({idx: 2, session: 8, t_first: 900, t_last: 990})]);
const f9s = M.wfrGroup([S({idx: 1, t_first: 1000, t_last: 1100}), S({idx: 2, t_first: 500, t_last: 590})]);
ok("F9: время назад больше шага — новая запись (и в другой, и в той же сессии)", f9.length === 2 && f9s.length === 2);
const f9j = M.wfrGroup([S({idx: 1, t_first: 1000, t_last: 1100}), S({idx: 2, t_first: 1104, t_last: 1200})]);
ok("F9: дрожание конца в пределах шага — та же запись", f9j.length === 1);
const nt = M.wfrGroup([S({idx: 1, rows: 700, t_first: 0, t_last: 0}), S({idx: 2, rows: 700, t_first: 0, t_last: 0})]);
ok("F8: сегменты без времени одной сессии — одна запись «без времени»", nt.length === 1 && nt[0].notime === true && nt[0].rows === 1400);
const Gn = M.wfrGridNew(nt[0]); for (let i = 0; i < 1400; i++) M.wfrAdd(Gn, 0, 5, new Float64Array([10]));
const cn = Gn.cnt.reduce((a, b) => a + b, 0), filled = Gn.cnt.filter(c => c > 0).length;
ok(`F8: 1400 строк без времени — по номеру строки: в сетке ${cn}, ячеек ${filled}, потеряно ${Gn.lost}`, cn === 1400 && filled === 700 && Gn.lost === 0 && M.wfrStart(nt[0]) === 0);
const late = M.wfrGroup([S({idx: 1, rows: 5, t_first: 0, t_last: 0}), S({idx: 2, rows: 700, t_first: 1797490000, t_last: 1797493500})]);
ok("F8: время появилось в следующем сегменте той же сессии — отдельная запись, ячейка не 27 суток", late.length === 2 && late[1].notime === false && M.wfrGridNew(late[1]).k === 1);
const Gl = M.wfrGridNew(late[1]); M.wfrAdd(Gl, 0, 5, new Float64Array([1]));
ok("F8: строка без времени в записи со временем не ставится, но считается (lost)", Gl.lost === 1 && Gl.sum.length === 0);
const yr = M.wfrGroup([S({idx: 1, rows: 1, t_first: 1000, t_last: 1000, finalized: false})])[0], Gy = M.wfrGridNew(yr);
for (let i = 1; i <= 5000; i++) M.wfrAdd(Gy, 1000 + 5 * i, 5, new Float64Array([5]));
const cy = Gy.cnt.reduce((a, b) => a + b, 0);
ok(`F7: 5000 строк после открытия молодой записи — ячеек ${Gy.sum.length} <= ${2 * Gy.cap}, строк в сетке ${cy}`, Gy.sum.length <= 2 * Gy.cap && cy === 5000 && Gy.k > 1);
const Vy = M.wfrView(Gy, 1e9, false), badY = Vy.rows.filter(x => x && Math.abs(x[0] / Gy.step - 1) > 1e-6).length;
ok(`F7: после слияния ячеек имп/с сохраняется (ошибок ${badY})`, badY === 0);
ok("F5: прореживание: 20000 строк -> каждая 10-я (не больше 2048), 1000 строк -> все", M.wfrEvery(20000) === 10 && M.wfrEvery(1000) === 1 && Math.ceil(20000 / M.wfrEvery(20000)) <= 2048);
urls.length = 0; got = [];
const ev5 = await M.wfrLoadSeg(fetchAb, 3315, 0, (a) => { got = got.concat(a); }, 5);
ok(`F5: seg 3315 каждая 5-я строка: прочитано ${ev5} = ceil(721/5), позиции 0, 5, 10…`, ev5 === 145 && /&every=5$/.test(urls[0]) && got.every((x, i) => x.seq === rowsOf(3315)[5 * i][3]));
urls.length = 0; got = []; lim = 200;
const p1 = await M.wfrLoadSeg(fetchAb, 3316, 0, (a) => { got = got.concat(a); }, 3), pos1 = p1 * 3;
lim = Infinity;
const p2 = await M.wfrLoadSeg(fetchAb, 3316, pos1, (a) => { got = got.concat(a); }, 3);
ok(`F5: дочитывание с позиции ${pos1} продолжает ряд каждой 3-й строки без пропусков и повторов (${p1} + ${p2})`, p1 === 67 && p1 + p2 === Math.ceil(357 / 3) && got.every((x, i) => x.seq === rowsOf(3316)[3 * i][3]));
const mr = {segs: [{idx: 1, rows: 10, finalized: true}, {idx: 2, rows: 5, finalized: true}, {idx: 3, rows: 9, finalized: false}]};
ok("F6: непрочитанные строки завершённых сегментов считаются (открытый не в счёт)", M.wfrMissing(mr, {1: 4, 2: 5, 3: 0}) === 6 && M.wfrMissing(mr, {1: 12, 2: 5}) === 0);
ok("страница: недочитанная запись дочитывается повтором (не чаще раза в 10 с) и помечена в списке", /if\(k===segListKey&&recOpen&&!recBusy&&Date\.now\(\)>recRetryAt&&\(recErr\|\|wfrMissing\(recOpen,recLoaded\)>0\)\)/.test(page) && /note\.push\(tfmt\("rec\.partial",miss\)/.test(page));
ok("страница: позиция чтения сегмента учитывает прореживание", /recLoaded\[e\.idx\]=have\+n\*recEvery;/.test(page) && /recEvery=wfrEvery\(r\.rows\);/.test(page));
// 7. Страница использует эти функции
ok("страница: список записей — wfrGroup, строки записи — порциями wfrLoadSeg", /recList=wfrGroup\(a\);/.test(page) && /wfrLoadSeg\(recFetchAb,e\.idx,have,recAddRows,recEvery\)/.test(page));
ok("страница: в режиме записи WS-строки не дописываются в экран", /if\(!recView\)pushRow\(u16\);/.test(page));
ok("страница: дочитывается только открытая текущая запись (прошлая не прыгает)", /if\(recBusy\|\|!recOpen\|\|!wfrSame\(r,recOpen\)\)return;/.test(page));
ok("страница: paintHeat, drawCursor, mousemove и оверлей — одна формула wfrRowAt", (page.match(/wfrRowAt\(/g) || []).length >= 6);
// 9. Список записей — ниже среза спектра, карточками
const iSlc = page.indexOf('<canvas id="slc"'), iList = page.indexOf('<div id="segList"'), iOfl = page.indexOf('id="oflCard"'), iWf = page.indexOf('<canvas id="wf"');
ok(`страница: список записей ниже водопада и среза спектра, выше выгрузки (wf ${iWf}, срез ${iSlc}, список ${iList}, выгрузка ${iOfl})`, iWf > 0 && iSlc > iWf && iList > iSlc && iOfl > iList && page.split('id="segList"').length === 2);
ok("страница: записи — таблица (rec-table, строка rec-row, бейдж состояния, выбранная подсвечена), числа вправо", /recEl\("table","rec-table"\)/.test(page) && /recEl\("tr","rec-row"\+\(on\?" on":""\)\)/.test(page) && /"badge "\+\(r\.running\?"run":"done"\)/.test(page) && /\.rec-table \.num\{ text-align:right;/.test(page) && !/"rec-card"/.test(page));
ok("страница: «файлы» раскрываются вложенными строками таблицы со «скачать»", /if\(recFilesOpen\[k\]\)r\.segs\.forEach\(function\(e\)\{/.test(page) && /recEl\("tr","rec-file"\+\(on\?" on":""\)\)/.test(page) && /recEl\("button","btn xs",t\("seglist\.dl"\)\)/.test(page));
const L = [{segs: [{idx: 1}]}, {segs: [{idx: 2}]}, {segs: [{idx: 3}], legacy: true}];
ok("«к текущей записи»: видна, только когда показана не последняя запись", M.wfrIsLive(L.slice(0, 2), L[1]) === true && M.wfrIsLive(L.slice(0, 2), L[0]) === false && M.wfrIsLive(L.slice(0, 2), null) === true && M.wfrIsLive(L, L[0]) === true);
ok("страница: кнопка «к текущей записи» скрыта по wfrIsLive и открывает последнюю запись с дочиткой (recFollow)", /bl\.hidden=wfrIsLive\(recList,recOpen\)/.test(page) && /getElementById\("bRecLive"\)\.onclick=function\(\)\{var cur=recList\.length\?recList\[recList\.length-1\]:null;if\(cur&&!cur\.legacy\)\{recFollow=true;recOpenRec\(cur\);\}\};/.test(page) && /id="bRecLive" hidden/.test(page));
ok("страница: у показанной записи вместо «открыть» — «показана»", /if\(on\)act\.appendChild\(recEl\("span","badge on",t\("rec\.shown"\)\)\);else\{/.test(page));
const iRow = page.indexOf('<div id="wf-row">'), iTax = page.indexOf('<canvas id="tax"'), iWrap = page.indexOf('<div id="wrap-wf">');
const dta = (page.match(/function drawTimeAxis\(\)\{[\s\S]*?\n\}/) || [""])[0];
ok(`страница: шкала времени — отдельная колонка #tax слева от картинки, подписи не на водопаде (ряд ${iRow}, колонка ${iTax}, картинка ${iWrap})`, iRow > 0 && iTax > iRow && iWrap > iTax && dta.length > 0 && /getElementById\("tax"\)/.test(dta) && !/\bg\.|curx\.|fillRect/.test(dta) && /\n drawTimeAxis\(\);/.test(page) && !/drawTimeAxis\(g/.test(page));
ok("страница: размер в КБ/МБ, дата кратко", /function recSize\(b\)/.test(page) && /function recShortDate\(s\)/.test(page) && /"rec\.mb":"МБ"/.test(page) && /"rec\.mb":"MB"/.test(page));
ok("страница: таблица записей на всю ширину панели (у #recPanel снят max-width справок, таблица width:100%, прокрутка — в .rec-wrap)", /#recPanel \.help\{ max-width:none; \}/.test(page) && /\.rec-table\{ width:100%;/.test(page) && /\.rec-wrap\{ overflow-x:auto;/.test(page));
if (failed) { console.log("FAILED: " + failed); process.exit(1); }
console.log("ALL PASSED");
