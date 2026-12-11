#!/usr/bin/env python3
"""Mutation testing of host-pure C headers (Linux/WSL + gcc)."""
import sys, os, json, shutil, subprocess, tempfile


def main():
    if len(sys.argv) != 2:
        sys.stderr.write("Usage: python3 mutate_aswf.py <mutations.json>\n")
        sys.exit(1)

    with open(sys.argv[1]) as f:
        mutations = json.load(f)

    # Resolve absolute paths relative to tests/host/
    script_dir = os.path.dirname(os.path.abspath(__file__))
    main_dir = os.path.normpath(os.path.join(script_dir, "..", "..", "main"))
    shproto_dir = os.path.normpath(os.path.join(script_dir, "..", "..", "components", "shproto", "include"))

    bad = 0

    def compile_test(tmpdir, test_file):
        """Compile test_file in tmpdir; return (success, stderr_text)."""
        out_bin = os.path.join(tmpdir, "t")
        cmd = ["gcc", "-std=c11", "-Wall", "-Wextra", "-O2",
               f"-I{tmpdir}", f"-I{main_dir}", f"-I{shproto_dir}",
               "-o", out_bin, os.path.join(tmpdir, test_file), "-lm"]
        r = subprocess.run(cmd, capture_output=True, text=True)
        return (r.returncode == 0, r.stderr)

    def run_binary(tmpdir):
        """Run compiled binary with 60 s timeout; return (returncode, stdout)."""
        out_bin = os.path.join(tmpdir, "t")
        try:
            r = subprocess.run([out_bin], capture_output=True, text=True, timeout=60)
            return r.returncode, r.stdout
        except subprocess.TimeoutExpired:
            return 124, ""

    def collect_fails(stdout):
        """Return set of names from 'FAIL <name> ...' lines."""
        names = set()
        for line in stdout.splitlines():
            if line.startswith("FAIL "):
                tokens = line.split()
                if len(tokens) >= 2:
                    names.add(tokens[1])
        return names

    # --- Baselines (one per distinct test) ---
    baselined = set()
    for m in mutations:
        test = m["test"]
        if test in baselined:
            continue
        baselined.add(test)

        tmpdir = tempfile.mkdtemp()
        try:
            # Copy test source into tmpdir
            shutil.copy2(os.path.join(script_dir, test), os.path.join(tmpdir, test))
            ok, _ = compile_test(tmpdir, test)
            if not ok:
                print(f"== baseline {test}: BAD")
                bad += 1
                continue
            rc, stdout = run_binary(tmpdir)
            if rc == 0 and "FAIL " not in stdout:
                print(f"== baseline {test}: OK")
            else:
                print(f"== baseline {test}: BAD")
                bad += 1
        except OSError:
            print(f"== baseline {test}: BAD")
            bad += 1
        finally:
            shutil.rmtree(tmpdir, ignore_errors=True)

    # --- Mutations ---
    for m in mutations:
        name = m["name"]
        header = m["header"]
        test = m["test"]
        old = m["old"]
        new = m["new"]
        expect = m["expect"]

        tmpdir = tempfile.mkdtemp()
        try:
            # Read original header and mutate first occurrence of old -> new
            src_header = os.path.join(main_dir, header)
            with open(src_header, "r") as fh:
                content = fh.read()

            if old not in content:
                print(f"== {name}: NOT APPLIED")
                bad += 1
                continue

            # all headers next to each other: quoted includes must see the mutated one
            for h in os.listdir(main_dir):
                if h.endswith(".h"):
                    shutil.copy2(os.path.join(main_dir, h), os.path.join(tmpdir, h))

            idx = content.index(old)
            mutated = content[:idx] + new + content[idx + len(old):]
            with open(os.path.join(tmpdir, header), "w") as fh:
                fh.write(mutated)

            # Copy test source so #include "x.h" resolves to mutated header first
            shutil.copy2(os.path.join(script_dir, test), os.path.join(tmpdir, test))

            # Compile
            ok, stderr = compile_test(tmpdir, test)
            if not ok:
                print(f"== {name}: BUILD FAILED")
                for line in stderr.strip().splitlines()[:5]:
                    print(f"  {line}")
                bad += 1
                continue

            # Run and collect failing test names
            _, stdout = run_binary(tmpdir)
            fail_names = collect_fails(stdout)
            expected = {expect}

            red_str = " ".join(sorted(fail_names))
            if fail_names == expected:
                print(f"== {name}: red=[{red_str}] need=[{expect}] OK")
            else:
                print(f"== {name}: red=[{red_str}] need=[{expect}] BAD")
                bad += 1
        except OSError:
            print(f"== {name}: NOT APPLIED")
            bad += 1
        finally:
            shutil.rmtree(tmpdir, ignore_errors=True)

    print(f"mutants: {len(mutations)}, bad: {bad}")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
