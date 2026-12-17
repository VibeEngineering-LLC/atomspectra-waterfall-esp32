#!/bin/sh
# 1.2.45: mutation acceptance (#SA-3) of wf_cps_norm_test.mjs on a COPY of web/waterfall.html (repo unchanged).
# Run from the repo root: sh test/web/mutate_cps_norm.sh. Expect: good fails=0; every mutant fails>=1.
T=${TMPDIR:-/tmp}/cps_mut.html
f() { echo "$1 fails=$(node test/web/wf_cps_norm_test.mjs "$T" | grep -c '^FAIL')"; }
m() { sed "$2" web/waterfall.html > "$T"; if cmp -s "$T" web/waterfall.html; then echo "$1: SED NOOP"; return 1; fi; f "$1"; }
echo "good fails=$(node test/web/wf_cps_norm_test.mjs web/waterfall.html | grep -c '^FAIL')"
m "N1_paint_counts" 's|var t=wfBright(v/rs,|var t=wfBright(v,|'
m "N2_flash_dur_ignored" 's|return dur>0?dur:(iv>0|return false?dur:(iv>0|'
m "N3_arrival_iv_ignored" 's|(iv>0?iv:(fb>0?fb:1))|(false?iv:(fb>0?fb:1))|'
m "N4_draw_norm_counts" 's|var rm=rowMax(rows\[li\])/rowSec(li);|var rm=rowMax(rows[li]);|'
m "N5_floor_one_count" 's|if(normMax<WF_NORM_MIN)normMax=WF_NORM_MIN;|if(normMax<1)normMax=1;|'
m "N6_log_curve_k1" 's|var WF_LOGK=5,|var WF_LOGK=1,|'
m "N7_zero_sec" 's|(fb>0?fb:1))|(fb>0?fb:0))|'
rm -f "$T"
