#!/usr/bin/env python3
"""Aggregate gcov line coverage across all translation units (union per file)."""

from collections import defaultdict
import glob
import os


def main() -> None:
    # Map canonical source/header basename -> {line_no: max_exec_count}
    # Using `gcov -l` preserves per-TU header files (`tu.c##header.h.gcov`) so
    # inline header lines covered in ANY translation unit are accurately merged.
    file_lines: dict[str, dict[int, int]] = defaultdict(dict)

    gcov_files = sorted(
        set(glob.glob("*.gcov") + glob.glob("**/*.gcov", recursive=True))
    )
    for g in gcov_files:
        basename = os.path.basename(g).replace(".gcov", "")
        if "##" in basename:
            basename = basename.split("##")[-1]
        if "#" in basename:
            basename = basename.split("#")[-1]
        if not ("rbipc" in basename and not basename.startswith("test_")):
            continue

        with open(g, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                parts = line.split(":", 2)
                if len(parts) < 3:
                    continue
                count_str = parts[0].strip()
                if (
                    count_str == "-"
                    or count_str.startswith("function")
                    or count_str.startswith("branch")
                ):
                    continue
                try:
                    line_no = int(parts[1].strip())
                except ValueError:
                    continue
                if line_no <= 0:
                    continue
                hits = 0 if count_str.startswith("#") or count_str.startswith("=") else int(count_str.rstrip("*"))
                prev = file_lines[basename].get(line_no, 0)
                if hits > prev or line_no not in file_lines[basename]:
                    file_lines[basename][line_no] = max(prev, hits)

    print("=" * 80)
    print(
        f"{'Source File':<30} | {'Executable Lines':<16} | {'Covered Lines':<14} | {'Coverage %':<10}"
    )
    print("=" * 80)

    total_lines = 0
    total_exec = 0

    for basename in sorted(file_lines):
        lines_map = file_lines[basename]
        code_lines = len(lines_map)
        exec_lines = sum(1 for c in lines_map.values() if c > 0)
        pct = (exec_lines / code_lines * 100.0) if code_lines > 0 else 100.0
        print(
            f"{basename:<30} | {code_lines:<16} | {exec_lines:<14} | {pct:>8.2f}%"
        )
        total_lines += code_lines
        total_exec += exec_lines

    print("=" * 80)
    tot_pct = (total_exec / total_lines * 100.0) if total_lines > 0 else 0.0
    print(
        f"{'TOTAL LINE COVERAGE':<30} | {total_lines:<16} | {total_exec:<14} | {tot_pct:>8.2f}%"
    )
    print("=" * 80)


if __name__ == "__main__":
    main()
