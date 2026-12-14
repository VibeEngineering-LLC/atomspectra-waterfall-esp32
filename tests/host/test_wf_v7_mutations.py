"""Compile production C and require each controlled defect to fail at runtime."""
import argparse
import os
from pathlib import Path
import subprocess

HOST = Path(__file__).resolve().parent
MAIN = HOST.parent.parent / "main"
CASES = {
    "rotation": ("wf_v7_store.c", "return w->count &&",
                 "return 0 && w->count &&"),
    "reboot": ("wf_v7_read.h", "end:\n    s->stopped",
               "end:\n    s->completed = true;\n    s->stopped"),
    "mixed": ("wf_v7_read.h", 'memcmp(b, "ASW7", 4)',
              'memcmp(b, "ASWF", 4)'),
    "space": ("wf_v7_store.c", "used - duplicated_open_bytes : 0",
              "used : 0"),
    "sync": ("wf_v7_store.c", "if (w->sync(w->f, w->sync_context) != 0)",
             "if (0 && w->sync(w->f, w->sync_context) != 0)"),
}


def compile_fixture(folder):
    output = folder / "test_wf_v7_segments"
    selected_store = folder / "wf_v7_store.c"
    if not selected_store.exists():
        selected_store = MAIN / "wf_v7_store.c"
    subprocess.run([
        os.environ.get("CC", "gcc"), "-std=c99", "-O2", "-Wall", "-Wextra",
        "-Werror", "-Wframe-larger-than=3584",
        "-I", str(folder), "-I", str(MAIN), "-I", str(MAIN / "vendor/aswf7"),
        str(HOST / "test_wf_v7_segments.c"), str(selected_store),
        str(MAIN / "wf_v7_sdk.c"), "-o", str(output)
    ], check=True)
    return output


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("work", type=Path, help="new directory for fixtures and binaries")
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    base = work / "base"
    base.mkdir()
    fixture = compile_fixture(base)
    for case, (file, old, new) in CASES.items():
        subprocess.run([str(fixture), case], cwd=base, check=True)
        folder = work / case
        folder.mkdir()
        original = (MAIN / file).read_text(encoding="utf-8")
        assert original.count(old) == 1, file
        (folder / file).write_text(original.replace(old, new), encoding="utf-8")
        broken = compile_fixture(folder)
        run = subprocess.run([str(broken), case], cwd=folder, capture_output=True, text=True)
        assert run.returncode == 1 and "FAIL " in run.stderr, (case, run.returncode, run.stderr)
        print(f"PASS {case}: baseline succeeded and runtime control failed")


if __name__ == "__main__":
    main()
