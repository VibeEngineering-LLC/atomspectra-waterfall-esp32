import ckpa
import json
import struct
import zlib
import re
import sys
import os
import math


def strict_metadata(raw):
    try:
        text = raw.decode('utf-8')
    except (UnicodeDecodeError, AttributeError) as e:
        raise ckpa.CkpaError(f"metadata UTF-8 decode failed: {e}")

    def _reject_dup(pairs):
        d = {}
        for k, v in pairs:
            if k in d:
                raise ValueError(f"duplicate key in metadata object: {k!r}")
            d[k] = v
        return d

    def _reject_const(s):
        raise ValueError(f"rejected JSON constant: {s}")

    try:
        obj = json.loads(text, object_pairs_hook=_reject_dup, parse_constant=_reject_const)
    except (ValueError, TypeError) as e:
        raise ckpa.CkpaError(f"metadata JSON parse error: {e}")

    if not isinstance(obj, dict):
        raise ckpa.CkpaError("metadata must be a JSON object")

    if "kind" not in obj or obj["kind"] != "segment":
        raise ckpa.CkpaError("metadata kind must be 'segment'")
    if "source" not in obj or obj["source"] != "native":
        raise ckpa.CkpaError("metadata source must be 'native'")
    if "record_id" not in obj or not isinstance(obj["record_id"], str) or not re.fullmatch(r'[0-9a-f]{32}', obj["record_id"]):
        raise ckpa.CkpaError("metadata record_id must be exactly 32 lowercase hex characters")

    allowed = {"kind", "source", "record_id", "serial", "model", "calibration"}
    extra = set(obj.keys()) - allowed
    if extra:
        raise ckpa.CkpaError(f"metadata contains unsupported keys: {sorted(extra)}")

    if "serial" in obj:
        if not isinstance(obj["serial"], str) or len(obj["serial"]) == 0:
            raise ckpa.CkpaError("metadata serial must be a non-empty string")

    if "model" in obj:
        if not isinstance(obj["model"], str) or len(obj["model"]) == 0:
            raise ckpa.CkpaError("metadata model must be a non-empty string")

    if "calibration" in obj:
        cal = obj["calibration"]
        if not isinstance(cal, list):
            raise ckpa.CkpaError("metadata calibration must be a list")
        if not (1 <= len(cal) <= 33):
            raise ckpa.CkpaError("metadata calibration must have 1..33 items")
        for i, v in enumerate(cal):
            if isinstance(v, bool) or not isinstance(v, (int, float)):
                raise ckpa.CkpaError(f"metadata calibration[{i}] must be int or float (not bool)")
            if isinstance(v, float) and not math.isfinite(v):
                raise ckpa.CkpaError(f"metadata calibration[{i}] must be finite")

    return obj


def header(image):
    if len(image) < 32:
        raise ckpa.CkpaError("image too short for header")
    magic, major, minor, J, N, B, z, mask, z2, base_crc, H = struct.unpack_from('<4sHHIHBBIIII', image, 0)
    if magic != b'ASW7':
        raise ckpa.CkpaError(f"bad magic: {magic!r}")
    if major != 7:
        raise ckpa.CkpaError(f"bad major: {major}")
    if minor < 4:
        raise ckpa.CkpaError(f"bad minor: {minor}")
    if B != 0:
        raise ckpa.CkpaError(f"bad B field: {B}")
    if z != 0:
        raise ckpa.CkpaError(f"bad z field: {z}")
    if mask != 31:
        raise ckpa.CkpaError(f"bad mask: {mask}")
    if z2 != 0:
        raise ckpa.CkpaError(f"bad z2 field: {z2}")
    if base_crc != 0:
        raise ckpa.CkpaError(f"bad base_crc: {base_crc}")
    if 32 + J > len(image):
        raise ckpa.CkpaError("image too short for JSON payload")
    computed_crc = zlib.crc32(image[:28] + image[32:32 + J]) & 0xFFFFFFFF
    if computed_crc != H:
        raise ckpa.CkpaError(f"header CRC mismatch: computed {computed_crc:#x}, header {H:#x}")
    channels = N if N != 0 else 65536
    raw = image[32:32 + J]
    return channels, raw


def rows_ok(image, out, channels, first_seq):
    for k, (index, offset, length, session, seq) in enumerate(out.rows):
        if index != k:
            raise ckpa.CkpaError(f"row {k}: index {index} != {k}")
        if session != 42:
            raise ckpa.CkpaError(f"row {k}: session {session} != 42")
        if seq != first_seq + k:
            raise ckpa.CkpaError(f"row {k}: seq {seq} != {first_seq + k}")
        if length != 48 + 2 * channels:
            raise ckpa.CkpaError(f"row {k}: length {length} != {48 + 2 * channels}")
        if image[offset + 40] != 2:
            raise ckpa.CkpaError(f"row {k}: byte at offset+40 is {image[offset + 40]} != 2")
        data = image[offset + 44: offset + 44 + 2 * channels]
        vals = list(struct.unpack(f'<{channels}H', data))
        expected = [(c * 7 + seq) & 0xFFFF for c in range(channels)]
        if vals != expected:
            raise ckpa.CkpaError(f"row {k}: channel data mismatch")


def main():
    if len(sys.argv) != 2:
        print("VERIFY FAIL: usage: verify_wf_v7_meta.py <dir-with-files>")
        sys.exit(1)
    base = sys.argv[1]

    original_metadata = ckpa._metadata

    EXP_CAL = [0.1, 2.9876543210987654, -3.3e-07, 1.0000000000000002e-10, 0.0]
    EXP_SERIAL = 'AS-12"\\\x01\u0416'

    def cal_val_ok(exp, act):
        if exp == 0.0:
            return act == 0.0
        return exp == act and struct.pack('<d', exp) == struct.pack('<d', act)

    cases = [
        ("meta-closed.aswf", 300, True),
        ("meta-torn.aswf", 319, True),
        ("meta-resumed.aswf", 310, True),
        ("meta-legacy.aswf", 260, False),
    ]

    try:
        for name, exp_rows, has_fields in cases:
            path = os.path.join(base, name)
            try:
                with open(path, 'rb') as f:
                    image = f.read()
            except OSError as e:
                print(f"VERIFY FAIL: cannot read {path}: {e}")
                sys.exit(1)

            channels, raw = header(image)

            # --- Unmodified reference ---
            ckpa._metadata = original_metadata
            if has_fields:
                try:
                    ckpa._read(image, True)
                    print(f"VERIFY FAIL: {name}: unmodified reference should have raised CkpaError")
                    sys.exit(1)
                except ckpa.CkpaError as e:
                    if str(e) != "unsupported segment metadata":
                        print(f"VERIFY FAIL: {name}: expected 'unsupported segment metadata', got: {e}")
                        sys.exit(1)
                    print(f"INFO {name}: unmodified reference rejects only the metadata keys")
            else:
                try:
                    out = ckpa._read(image, True)
                except Exception as e:
                    print(f"VERIFY FAIL: {name}: unmodified reference read failed: {e}")
                    sys.exit(1)
                if not out.complete:
                    print(f"VERIFY FAIL: {name}: not complete (unmodified)")
                    sys.exit(1)
                if out.warnings:
                    print(f"VERIFY FAIL: {name}: has warnings (unmodified): {out.warnings}")
                    sys.exit(1)
                if out.count != exp_rows:
                    print(f"VERIFY FAIL: {name}: count {out.count} != {exp_rows} (unmodified)")
                    sys.exit(1)
                rows_ok(image, out, channels, 1000)

            # --- Strict metadata ---
            ckpa._metadata = strict_metadata
            try:
                out = ckpa._read(image, True)
            except Exception as e:
                print(f"VERIFY FAIL: {name}: strict read failed: {e}")
                sys.exit(1)

            if not out.complete:
                print(f"VERIFY FAIL: {name}: not complete (strict)")
                sys.exit(1)
            if out.warnings:
                print(f"VERIFY FAIL: {name}: has warnings (strict): {out.warnings}")
                sys.exit(1)
            if out.count != exp_rows:
                print(f"VERIFY FAIL: {name}: count {out.count} != {exp_rows} (strict)")
                sys.exit(1)
            if len(out.rows) != exp_rows:
                print(f"VERIFY FAIL: {name}: len(rows) {len(out.rows)} != {exp_rows} (strict)")
                sys.exit(1)
            rows_ok(image, out, channels, 1000)

            meta = strict_metadata(raw)

            if has_fields:
                if "serial" not in meta or meta["serial"] != EXP_SERIAL:
                    print(f"VERIFY FAIL: {name}: serial mismatch")
                    sys.exit(1)
                cal = meta["calibration"]
                if len(cal) != 5:
                    print(f"VERIFY FAIL: {name}: calibration length {len(cal)} != 5")
                    sys.exit(1)
                for i in range(5):
                    if not cal_val_ok(EXP_CAL[i], cal[i]):
                        print(f"VERIFY FAIL: {name}: calibration[{i}] mismatch: {cal[i]!r} != {EXP_CAL[i]!r}")
                        sys.exit(1)
                if b'"calibration":[' not in raw:
                    print(f"VERIFY FAIL: {name}: byte pattern '\"calibration\":[' not found in raw JSON")
                    sys.exit(1)
            else:
                if "serial" in meta:
                    print(f"VERIFY FAIL: {name}: legacy should not have serial")
                    sys.exit(1)
                if "calibration" in meta:
                    print(f"VERIFY FAIL: {name}: legacy should not have calibration")
                    sys.exit(1)

            print(f"PASS {name}: rows={exp_rows} complete=True warnings=0")

        print("VERIFY PASS")
        sys.exit(0)
    finally:
        ckpa._metadata = original_metadata


if __name__ == '__main__':
    main()
