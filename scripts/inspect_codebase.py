#!/usr/bin/env python3
"""Verify 1-to-1 public ABI parity between headers, version script, and librbipc.so."""

# Lazy annotations: `set[str]`/`dict[str, ...]` generics in signatures must not
# be evaluated at def time so the parity gate also runs on the cluster's
# Python 3.9 (SLURM ladder, scripts/slurm/verify_ladder_job.sh).
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import sys


def get_public_symbols() -> set[str]:
    headers = (
        Path("include/rbipc.h"),
        Path("include/rbipc_ipc.h"),
        Path("include/rbipc_pubsub.h"),
    )
    declared: set[str] = set()
    fn_regex = re.compile(r"\b(rbipc_[a-zA-Z0-9_]+)\s*\(")
    for h in headers:
        content = h.read_text(encoding="utf-8")
        for m in fn_regex.finditer(content):
            fn = m.group(1)
            if not fn.endswith("_t"):
                declared.add(fn)
    return declared


def get_version_script_symbols() -> set[str]:
    sym_file = Path("scripts/librbipc.sym")
    syms: set[str] = set()
    sym_regex = re.compile(r"^\s*(rbipc_[a-zA-Z0-9_]+)\s*;")
    for line in sym_file.read_text(encoding="utf-8").splitlines():
        m = sym_regex.match(line)
        if m:
            syms.add(m.group(1))
    return syms


def get_exported_so_symbols() -> set[str]:
    res = subprocess.run(
        ["nm", "-D", "--defined-only", "lib/librbipc.so"],
        capture_output=True,
        text=True,
        check=True,
    )
    exported: set[str] = set()
    for line in res.stdout.strip().splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in ("T", "D", "B", "R"):
            sym = parts[2].split("@@")[0]
            exported.add(sym)
    return exported


def main() -> None:
    pub = get_public_symbols()
    sym = get_version_script_symbols()
    exp = get_exported_so_symbols()

    print(f"Total Public Header API Identifiers: {len(pub)}")
    print(f"Total Version Script Symbols (scripts/librbipc.sym): {len(sym)}")
    print(f"Total Dynamic Symbols Exported by librbipc.so: {len(exp)}")

    leaked = exp - pub
    print(f"Internal Symbols Leaked: {len(leaked)}")
    for s in sorted(leaked):
        print(f"  - {s}")

    in_headers_not_exported = pub - exp
    print(
        f"Public Header API Identifiers NOT in .so (e.g. static inline): {len(in_headers_not_exported)}"
    )
    for s in sorted(in_headers_not_exported):
        print(f"  - {s}")

    sym_mismatch = (sym - pub) | (pub - sym)
    if sym_mismatch:
        print(f"Version Script Parity Mismatches: {len(sym_mismatch)}")
        for s in sorted(sym_mismatch):
            print(f"  - {s}")

    if leaked or sym_mismatch:
        sys.exit(1)


if __name__ == "__main__":
    main()
