#!/bin/bash
# Each controlled defect in main/wf_v7_meta.h must turn test_wf_v7_meta / verify_wf_v7_meta red.
# Usage (repo root, gcc + python3): REF=<aswf root with sdk/python and tests/ckpa.py> bash tests/host/mutate_wf_v7_meta.sh <new empty dir>
set -u
W=$1; mkdir "$W" || exit 2; ROOT=$(pwd)
run() { # $1 = dir with wf_v7_meta.h override (or empty)
  local d=$W/$2; mkdir -p "$d"; (cd "$d" &&
  gcc -std=gnu99 -O2 -Wall -Wextra -Werror ${1:+-I "$1"} -I "$ROOT/main" -I "$ROOT/main/vendor/aswf7" \
    "$ROOT/tests/host/test_wf_v7_meta.c" "$ROOT/main/wf_v7_store.c" "$ROOT/main/wf_v7_sdk.c" -lm -o t &&
  ./t >log 2>&1 && PYTHONDONTWRITEBYTECODE=1 PYTHONPATH="$REF/sdk/python:$REF/tests" \
    python3 "$ROOT/tests/host/verify_wf_v7_meta.py" . >>log 2>&1)
}
run "" base || { echo "BASE FAIL"; cat "$W/base/log"; exit 1; }; echo "PASS base"
rc=0
for m in 's/if (serial != NULL \&\& serial\[0\]/if (0 \&\& serial != NULL \&\& serial[0]/' \
         's/"%\.17g"/"%.15g"/' \
         's/if (calibration != NULL \&\& calib_n >= 1/if (0 \&\& calibration != NULL \&\& calib_n >= 1/' \
         's/} else if (c < 0x20) {/} else if (c < 0x01) {/'; do
  i=$((${i:-0}+1)); mkdir -p "$W/m$i"; sed "$m" "$ROOT/main/wf_v7_meta.h" > "$W/m$i/wf_v7_meta.h"
  cmp -s "$ROOT/main/wf_v7_meta.h" "$W/m$i/wf_v7_meta.h" && { echo "MUTATION $i DID NOT APPLY"; rc=1; continue; }
  if run "$W/m$i" "r$i"; then echo "SURVIVED $i: $m"; rc=1; else echo "KILLED $i: $(grep -m1 'FAIL' "$W/r$i/log")"; fi
done
exit $rc
