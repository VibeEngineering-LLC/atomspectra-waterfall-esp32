#!/bin/sh
# 1.2.45: mutation acceptance (#SA-3) of wf_record_test.mjs on a COPY of web/waterfall.html (repo unchanged).
# Run from the repo root: sh test/web/mutate_wf_record.sh. Expect: good fails=0; every mutant fails>=1.
T=${TMPDIR:-/tmp}/rec_mut.html
f() { echo "$1 fails=$(node test/web/wf_record_test.mjs "$T" | grep -c '^FAIL')"; }
m() { sed "$2" web/waterfall.html > "$T"; if cmp -s "$T" web/waterfall.html; then echo "$1: SED NOOP"; return 1; fi; f "$1"; }
echo "good fails=$(node test/web/wf_record_test.mjs web/waterfall.html | grep -c '^FAIL')"
m "R1_no_gap_threshold" 's#(e.t_first-cur.t_last)<=2\*e.step+WFR_JOIN_S#true#'
m "R2_no_step_check" 's#cur.step===e.step&&#true\&\&#'
m "R3_slot_by_end" 's#Math.floor((end-G.step/2-G.t0)/G.span)#Math.floor((end-G.t0)/G.span)#'
m "R4_counts_not_cps" 's#var f=G.step/(dur>0?dur:G.step),#var f=1,#'
m "R5_avg_first_only" 's#acc\[i\]+=a\[i\]#acc[i]=a[i]#'
m "R6_avg_by_cells" 's#acc\[q\]/=c;#acc[q]/=m;#'
m "R7_no_stretch" 's#if(n>0&&n<h){var r=#if(false){var r=#'
m "R8_gap_as_zero" 's#rows.push(acc);ts.push#rows.push(acc||new Float32Array(1));ts.push#'
m "R9_ws_into_record" 's#if(!recView)pushRow(u16);#pushRow(u16);#'
m "R10_tail_any_record" 's#if(recBusy||!recOpen||recKey(r)!==recKey(recOpen))return;#if(recBusy||!recOpen)return;#'
m "R11_one_portion" 's#if(r.length<256)break;}#break;}#'
m "R12_cbar_inverse" 's#/(gfac\*WF_LOGK):t\*norm/gfac#/gfac:t*norm/gfac#'
m "R13_ticks_dense" 's#if(WFR_TSTEPS\[i\]\*h/d>=minPx)#if(true)#'
m "R14_empty_open_not_running" 's#if(!e.finalized\&\&cur)cur.running=true;continue;#continue;#'
rm -f "$T"
