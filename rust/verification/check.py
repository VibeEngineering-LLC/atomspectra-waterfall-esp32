"""Verify actual Rust function bodies and require rejection of five mutants."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys

if not __debug__:
    sys.exit("Run without Python optimization so that proof checks are active")
from generate import source, root

verus = shutil.which(os.environ.get("VERUS", "verus"))
if not verus:
    sys.exit("Set VERUS or put verus on PATH")
out = Path(os.environ.get("CARGO_TARGET_DIR", root / "target")) / "verification"
out.mkdir(parents=True, exist_ok=True)


def check(name, text, negative=False):
    file = out / (name + ".rs")
    file.write_text(text, encoding="utf8")
    result = subprocess.run([verus, str(file.resolve()), "--multiple-errors", "8",
                             "--triggers-mode", "silent"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=180)
    log = result.stdout.decode("utf8", "replace")
    summary = re.search(r"verification results:: (\d+) verified, (\d+) errors", log)
    if not summary or int(summary[1]) == 0 or (
        (result.returncode != 0) != negative or (int(summary[2]) > 0) != negative
    ):
        sys.stderr.buffer.write(result.stdout)
        sys.exit(f"{name}: unexpected verifier result")
    print(name, "REJECTED" if negative else "PASS", summary[0])


check("balanced", source)
for name, old, new in [
    ("lost", "base[i] = shown[i];", "base[i] = 0;"),
    ("duplicate", "let fold = force || drops(base, shown, dev);", "let fold = true;"),
    ("legacy", "n += (shown[i] - base[i]) as u64;", "n += shown[i] as u64;"),
    ("pair", "if clamp(bs) != bc || clamp(ss) != sc", "if clamp(bs) != bc"),
    ("failure", "else if retried { 3 } else { 2 }", "else if retried { 0 } else { 2 }"),
]:
    if source.count(old) != 1:
        sys.exit(f"{name}: expected exactly one mutation site")
    check(name, source.replace(old, new), negative=True)
