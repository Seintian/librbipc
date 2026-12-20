#!/usr/bin/env python3
import json
import os
import glob

def main():
    cwd = os.getcwd()
    cc = os.environ.get("CC", "gcc")
    cstd = os.environ.get("CSTD", "-std=c23")
    march = os.environ.get("MARCH", "native")
    arch_flag = f"-march={march}" if march else ""
    base_flags = (
        f"{cstd} -Wall -Wextra -Wpedantic -Werror -O3 {arch_flag} -fPIC "
        "-Iinclude -Isrc -Isrc/abi -Isrc/core -Isrc/memory -Isrc/sync -Isrc/io "
        "-Isrc/ipc -Isrc/audit -Isrc/platform -Isrc/platform/cstd "
        "-Isrc/platform/arch -Isrc/platform/hw -pthread -D_GNU_SOURCE"
    )
    entries = []

    # Source objects (supports 1- and 2-level nested layer directories)
    src_files = sorted(
        set(glob.glob("src/*/*.c") + glob.glob("src/*/*/*.c"))
    )
    for s in src_files:
        rel = s[4:-2]  # strip 'src/' and '.c'
        o = f"build/{rel}.o"
        cmd = f"{cc} {base_flags} -c {s} -o {o}"
        entries.append({
            "directory": cwd,
            "command": cmd,
            "file": os.path.abspath(s)
        })

    # Test executables. Mirror the Makefile test-link rule (UNITY + framework
    # include paths and the UNITY_SUPPORT_64 define) so clangd resolves
    # rbipc_test.h and unity.h for every test translation unit.
    for t in sorted(glob.glob("tests/*/*.c")):
        rel = t[6:-2]  # strip 'tests/' and '.c'
        b = f"bin/{rel}"
        cmd = (
            f"{cc} {base_flags} -DUNITY_SUPPORT_64 "
            "-Itests/vendor/unity -Itests/framework "
            f"{t} -Llib -lrbipc -pthread -lm -o {b}"
        )
        entries.append({
            "directory": cwd,
            "command": cmd,
            "file": os.path.abspath(t)
        })

    # Benchmark executables
    # Multi-source benchmarks (main file + subdirectory sources, see Makefile)
    multi_src = {
        "bench_architecture_suite": "architecture",
        "bench_competitors": "competitors",
        "bench_idle_strategies": "idle",
        "bench_suite": "suite",
        "bench_deep_dive": "deep_dive",
    }
    for b_src in sorted(glob.glob("benchmarks/*.c")):
        base = os.path.basename(b_src)[:-2]
        b = f"bin/{base}"
        inc = ""
        sources = [b_src]
        if base in multi_src:
            subdir = multi_src[base]
            inc = f" -Ibenchmarks/{subdir}"
            sources += sorted(glob.glob(f"benchmarks/{subdir}/*.c"))
        cmd = f"{cc} {base_flags}{inc} {' '.join(sources)} -Llib -lrbipc -pthread -lm -o {b}"
        entries.append({
            "directory": cwd,
            "command": cmd,
            "file": os.path.abspath(b_src)
        })
        # Also emit a per-source entry for each subdirectory benchmark source so
        # clangd/indexers can resolve them individually.
        if base in multi_src:
            subdir = multi_src[base]
            for sub_src in sorted(glob.glob(f"benchmarks/{subdir}/*.c")):
                sub_cmd = f"{cc} {base_flags} -Ibenchmarks/{subdir} -c {sub_src} -o /dev/null"
                entries.append({
                    "directory": cwd,
                    "command": sub_cmd,
                    "file": os.path.abspath(sub_src)
                })

    # Vendored Unity test framework (built separately by the Makefile with
    # -O2 and its own defines; see the $(UNITY_OBJ) rule). Emit an explicit
    # entry so clangd does not have to infer flags for tests/vendor/unity.
    unity_src = "tests/vendor/unity/unity.c"
    if os.path.exists(unity_src):
        cmd = (
            f"{cc} {cstd} -O2 {arch_flag} -fPIC -DUNITY_SUPPORT_64 "
            "-DUNITY_INCLUDE_DOUBLE -Itests/vendor/unity "
            f"-c {unity_src} -o build/tests/vendor/unity/unity.o"
        )
        entries.append({
            "directory": cwd,
            "command": cmd,
            "file": os.path.abspath(unity_src)
        })

    # Tool executables
    for t_src in sorted(glob.glob("tools/*.c")):
        b = f"bin/{os.path.basename(t_src)[:-2]}"
        cmd = f"{cc} {base_flags} {t_src} -Llib -lrbipc -pthread -lm -o {b}"
        entries.append({
            "directory": cwd,
            "command": cmd,
            "file": os.path.abspath(t_src)
        })

    with open("compile_commands.json", "w", encoding="utf-8") as f:
        json.dump(entries, f, indent=2)

if __name__ == "__main__":
    main()
