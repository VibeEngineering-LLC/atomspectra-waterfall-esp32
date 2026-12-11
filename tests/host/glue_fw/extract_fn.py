#!/usr/bin/env python3
"""extract_fn.py <src.c> <name> ... : prints the verbatim text of C functions (definition from the
line containing 'name(' that is not a declaration, up to the first line that is exactly '}')."""
import re, sys

src = open(sys.argv[1], encoding="utf-8").read().split("\n")
for name in sys.argv[2:]:
    pat = re.compile(r"^[A-Za-z_][^;]*\b" + re.escape(name) + r"\s*\(")
    start = next((i for i, l in enumerate(src) if pat.match(l) and not l.rstrip().endswith(";")), None)
    if start is None:
        sys.exit("function not found: " + name)
    end = next(i for i in range(start, len(src)) if src[i] == "}")
    print("\n".join(src[start:end + 1]) + "\n")
