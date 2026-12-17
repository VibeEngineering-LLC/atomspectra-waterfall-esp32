#!/bin/sh
# 1.2.45: mutation acceptance (#SA-3) of wf_record_test.mjs on a COPY of web/waterfall.html (repo unchanged).
# Run from the repo root: sh test/web/mutate_wf_record.sh. Expect: good fails=0; every mutant fails>=1.
T=${TMPDIR:-/tmp}/rec_mut.html
f() { echo "$1 fails=$(node test/web/wf_record_test.mjs "$T" | grep -c '^FAIL')"; }
m() { sed "$2" web/waterfall.html > "$T"; if cmp -s "$T" web/waterfall.html; then echo "$1: SED NOOP"; return 1; fi; f "$1"; }
echo "good fails=$(node test/web/wf_record_test.mjs web/waterfall.html | grep -c '^FAIL')"
m "R1_no_gap_threshold" 's#g<=2\*st+WFR_JOIN_S#true#'
m "R2_no_step_check" 's#cur.step===st&&#true\&\&#'
m "R3_slot_by_end" 's#Math.floor((end-G.step/2-G.t0)/G.span)#Math.floor((end-G.t0)/G.span)#'
m "R4_counts_not_cps" 's#var f=G.step/(dur>0?dur:G.step),#var f=1,#'
m "R5_avg_first_only" 's#acc\[i\]+=a\[i\]#acc[i]=a[i]#'
m "R6_avg_by_cells" 's#acc\[q\]/=c;#acc[q]/=m;#'
m "R7_no_stretch" 's#if(n>0&&n<h){var r=#if(false){var r=#'
m "R8_gap_as_zero" 's#rows.push(acc);ts.push#rows.push(acc||new Float32Array(1));ts.push#'
m "R9_ws_into_record" 's#if(!recView)pushRow(u16);#pushRow(u16);#'
m "R10_tail_any_record" 's#if(recBusy||!recOpen||!wfrSame(r,recOpen))return;#if(recBusy||!recOpen)return;#'
m "R11_one_portion" 's#if(r.length<256)break;}#break;}#'
m "R12_cbar_inverse" 's#/(gfac\*WF_LOGK):t\*norm/gfac#/gfac:t*norm/gfac#'
m "R13_ticks_dense" 's#if(WFR_TSTEPS\[i\]\*h/d>=minPx)#if(true)#'
m "R14_empty_open_not_running" 's#if(!e.finalized\&\&cur)cur.running=true;continue;#continue;#'
m "R15_step0_legacy" 's#var st=e.step>0?e.step:(e.step===0\&\&cur\&\&e.session===cur.lastSession?cur.step:0);#var st=e.step>0?e.step:0;#'
m "R16_no_back_check" 's#g>=-st\&\&##'
m "R17_notime_joins_timed" 's#cur.notime===nt\&\&##'
m "R18_no_merge" 's#while(s>=2\*G.cap){wfrMerge(G);s=wfrSlot(G,end);}##'
m "R19_no_every" 's#var ev=every>1?every:1,#var ev=1,#'
m "R20_every_unbounded" 's#return Math.max(1,Math.ceil((rows||0)/(max||WFR_LOAD_MAX)));#return 1;#'
m "R21_missing_zero" 's#if(e.finalized\&\&e.rows>p)m+=e.rows-p;#;#'
m "R22_same_by_first" 's#for(var j=0;j<b.segs.length;j++)if(a.segs\[i\].idx===b.segs\[j\].idx)return true;#if(i===0\&\&a.segs[0].idx===b.segs[0].idx)return true;#'
m "R23_notime_by_end" 's#if(G.notime){end=G.t0+(G.n+1)\*G.step;G.n+=every>1?every:1;}##'
m "R24_no_retry" 's#if(k===segListKey\&\&recOpen#if(false\&\&recOpen#'
m "R25_pos_ignores_every" 's#recLoaded\[e.idx\]=have+n\*recEvery;#recLoaded[e.idx]=have+n;#'
m "R26_list_above_waterfall" 's|<!-- 1.2.45: «Записи на флеше» — отдельной панелью ниже среза спектра (#recPanel) -->|<div id="segList"></div>|;s|^<div id="segList">&mdash;</div></details>$|<div>\&mdash;</div></details>|'
m "R27_no_highlight" 's|"rec-row"+(on?" on":"")|"rec-row"|'
m "R28_live_always_hidden" 's#return !open||!cur||cur.legacy||wfrSame(cur,open);#return true;#'
m "R29_open_button_on_shown" 's#if(on)act.appendChild(recEl("span","badge on",t("rec.shown")));else{#{#'
m "R30_live_no_follow" 's#if(cur\&\&!cur.legacy){recFollow=true;recOpenRec(cur);}#if(cur\&\&!cur.legacy){recOpenRec(cur);}#'
m "R31_tax_inside_image" 's|<canvas id="tax" width="60" height="520" aria-hidden="true"></canvas>||;s|<div id="wrap-wf">|<div id="wrap-wf"><canvas id="tax" width="60" height="520" aria-hidden="true"></canvas>|'
m "R32_tax_on_cur" 's|var tc=document.getElementById("tax");|var tc=document.getElementById("cur");|'
m "R33_labels_on_image" 's|taxx.fillText(s,W-8,y);|curx.fillText(s,10,y);|'
m "R34_files_not_nested" 's|if(recFilesOpen\[k\])r.segs.forEach|if(false)r.segs.forEach|'
m "R35_numbers_left" 's|.rec-table .num{ text-align:right;|.rec-table .num{ text-align:left;|'
m "R36_table_narrow" 's|^#recPanel .help{ max-width:none; }.*$||'
rm -f "$T"
