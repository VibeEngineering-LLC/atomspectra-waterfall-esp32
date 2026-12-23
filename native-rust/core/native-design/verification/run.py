"""Verify the channel functions and their single-frame model with Verus."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess

HERE = Path(__file__).resolve().parent
# Bind both the proof input and the manually reviewed call sites. Git may use CRLF.
INPUTS = {
    "lib.rs": "2cdb96b16615f2bbadad5cb34a6e0f2317884f8502e6bbeee79e7ba50787493a",
    "ownership/lib.rs": "a1f17d1a39404ac0a31eaf3500874482cbcf87eb986d2f0abafbab401ba6fd48",
    "ownership/channels.rs": "35a07a4571d5515da663d8be4f2f795c9b14c3e7f6e33daf28949aba99b5cd2f",
}


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def digest(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def read_inputs():
    sources = {}
    for name, expected in INPUTS.items():
        source = (HERE.parent / name).read_bytes().replace(b"\r\n", b"\n").decode("utf-8")
        require(digest(source) == expected, f"Changed input: {name}")
        sources[name] = source
    sources["model.rs"] = (HERE / "model.rs").read_text(encoding="utf-8")
    return sources


def once(text, before, after):
    require(text.count(before) == 1, f"Expected one occurrence: {before}")
    return text.replace(before, after)


def body(text, name):
    header = f"fn {name}("
    require(text.count(header) == 1, header)
    return text.split(header)[1].split("\n{\n", 1)[1].split("\n}", 1)[0].splitlines()


def generate(sources):
    original = sources["ownership/channels.rs"]
    code = once(original, "use super::Reject;", "")
    for name in ("validate", "merge"):
        code = once(code, f"pub(super) fn {name}", f"fn {name}")
    code = once(code, "pub fn row", "fn row")
    code = code.replace("//@", "").replace("/*@", "").replace("@*/", "")
    reject, = re.findall(r"pub enum Reject \{[^{}]*\}", sources["ownership/lib.rs"])
    check = "\n".join(("use vstd::prelude::*;", "verus! {", reject, code,
                       sources["model.rs"], "}", "fn main() {}", ""))
    for name in ("validate", "row", "merge"):
        lines = body(original, name)
        expected = [s.replace("//@", "", 1) if s.lstrip().startswith("//@") else s
                    for s in lines]
        require(expected == body(check, name), f"Changed body: {name}")
        executable = "\n".join(s for s in lines if not s.lstrip().startswith("//@"))
        print("body", name, digest(executable))
    return check


def verify(verus, work, name, code):
    path = work / f"{name}.rs"
    path.write_bytes(code.encode("utf-8"))
    cmd = [verus, path.name, "--multiple-errors", "8", "--triggers-mode", "silent"]
    result = subprocess.run(cmd, cwd=work, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=90, check=False)
    require(path.read_bytes() == code.encode("utf-8"), f"Changed file: {path.name}")
    log = result.stdout.decode("utf-8", errors="replace")
    print(path.name, digest(code), "exit", result.returncode)
    print(log)
    return result.returncode, log


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="new directory for generated Rust files")
    parser.add_argument("--verus", default="verus", help="command name or absolute path")
    args = parser.parse_args()
    sources = read_inputs()
    check = generate(sources)
    args.work.mkdir()
    status, log = verify(args.verus, args.work, "check", check)
    require(status == 0 and "verification results:: 11 verified, 0 errors" in log,
            "Positive verification failed")

    # Transpose only channels 0 and 1. All other destinations stay unchanged.
    mutation = once(check, "delta[i] = value;",
                    "delta[if i < 2 && bins.len() >= 2 { 1 - i } else { i }] = value;")
    status, log = verify(args.verus, args.work, "swap", mutation)
    invariant = "forall |j:int| 0<=j<i ==> delta@[j]==inc(fresh,previous@[j],bins@[j]),"
    line, = [i for i, s in enumerate(mutation.splitlines(), 1) if s.strip() == invariant]
    require(status == 1 and "verification results:: 10 verified, 1 errors" in log
            and "error: invariant not satisfied at end of loop body" in log
            and f"--> swap.rs:{line}:" in log and invariant in log,
            "Expected a channel-index invariant failure")
    require(read_inputs() == sources, "Sources changed during verification")
    print("PASS: original verified, swap rejected by the per-channel invariant")


if __name__ == "__main__":
    main()
