import json, struct, sys, tempfile, io, contextlib, os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.stdout.reconfigure(encoding="utf-8")

import aswf_drift, aswf_temp_drift, aswf_centroid_plot, aswf_k40_bimodal, aswf_fix_stride

CH = 8192
STRIDE = 16426


def make(path, rows, baseline, trailer, declared=STRIDE):
    hdr = {"format": "ASWF", "version": 6, "channels": CH, "row_stride": declared}
    if baseline:
        hdr["baseline"] = {"channels": CH, "dtype": "uint32"}
    text = json.dumps(hdr, separators=(",", ":")).encode().ljust(4096)
    data = b"ASWF" + struct.pack("<I", 4096) + text
    if baseline:
        data += b"\x07" * (CH * 4)
    for i in range(rows):
        row = struct.pack("<H", 1000 + i) + bytes(STRIDE - 2)
        data += row
    if trailer:
        data += b"ASWT" + bytes(60)
    with open(path, "wb") as f:
        f.write(data)


LOADERS = [
    ("drift", aswf_drift.load),
    ("temp_drift", aswf_temp_drift.load_aswf),
    ("centroid_plot", aswf_centroid_plot.load_aswf),
    ("k40_bimodal", aswf_k40_bimodal.load_aswf),
]


def main():
    failures = []

    def check(name, fn):
        try:
            fn()
            print(f"OK {name}")
        except Exception as e:
            print(f"FAIL {name}: {e}")
            failures.append(name)

    with tempfile.TemporaryDirectory() as tmp:
        # --- 1. loader tests ---
        for name, load in LOADERS:
            def _t(_load=load, _name=name):
                seg = os.path.join(tmp, "segment.aswf")
                make(seg, rows=3, baseline=True, trailer=True)
                hdr, rows = _load(seg)
                assert len(rows) == 3, f"expected 3 rows, got {len(rows)}"
                ch0 = [r[0] for r in rows]
                assert ch0 == [1000, 1001, 1002], f"channel-0 mismatch: {ch0}"
            check("loader_baseline_" + name, _t)

        # --- 2. fix_stride_trailer_ok ---
        def t_trailer_ok():
            path = os.path.join(tmp, "export.aswf")
            make(path, rows=3, baseline=False, trailer=True)
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                aswf_fix_stride.fix(path)
            out = buf.getvalue()
            needle = "correct_stride=16426 rows=3 rem=0"
            assert needle in out, f"missing {needle!r} in output: {out!r}"
        check("fix_stride_trailer_ok", t_trailer_ok)

        # --- 3. fix_stride_baseline ---
        def t_baseline():
            path = os.path.join(tmp, "seg2.aswf")
            make(path, rows=3, baseline=True, trailer=False)
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                aswf_fix_stride.fix(path)
            out = buf.getvalue()
            needle = "correct_stride=16426 rows=3 rem=0"
            assert needle in out, f"missing {needle!r} in output: {out!r}"
        check("fix_stride_baseline", t_baseline)

        # --- 4. fix_stride_repairs ---
        def t_repairs():
            bad = os.path.join(tmp, "bad.aswf")
            fixed = os.path.join(tmp, "fixed.aswf")
            make(bad, rows=3, baseline=False, trailer=False, declared=16422)
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                aswf_fix_stride.fix(bad, fixed)
            with open(fixed, "rb") as f:
                data = f.read()
            hdr = json.loads(data[8:8 + 4096].decode())
            assert hdr["row_stride"] == 16426, f"row_stride={hdr['row_stride']}, expected 16426"
            orig_size = os.path.getsize(bad)
            assert len(data) == orig_size, f"size {len(data)} != original {orig_size}"
        check("fix_stride_repairs", t_repairs)

    if failures:
        sys.exit(1)
    print("ALL OK")


main()
