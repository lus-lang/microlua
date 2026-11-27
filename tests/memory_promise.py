#!/usr/bin/env python3
"""memory_promise.py - MicroLua must peak below Lua 5.5 on every benchmark.

Runs each bench and benchmarks-game workload under the default (roomy)
heap with --dump and compares the exact heap high-water against Lua 5.5.1's
exact allocator peak for the same script (lua_peak_runner, recorded
2026-11-25 on macOS arm64; re-measure with bench/benchmarksgame/bench.py's
runner when a workload changes). Guards GC pacing: an uncapped headroom
term once let these peak at ~4 MB where Lua stays at 120-1,200 KB.

Usage: memory_promise.py <mlua> <repo root>
"""

import os
import re
import subprocess
import sys

# Lua 5.5.1 exact peak (bytes), lua_peak_runner allocator high-water
LUA_PEAK = {
    "bench/workloads/fib.lua": 21706,
    "bench/workloads/listops.lua": 35713,
    "bench/workloads/loop.lua": 19105,
    "bench/workloads/mathlib.lua": 21207,
    "bench/workloads/matrix.lua": 6516621,
    "bench/workloads/objects.lua": 44922,
    "bench/workloads/sieve.lua": 7097118,
    "bench/workloads/sort.lua": 1789094,
    "bench/workloads/strbuild.lua": 172900,
    "bench/workloads/strjoin.lua": 350964,
    "bench/workloads/strscan.lua": 120025,
    "bench/workloads/tableconcat.lua": 2458509,
    "bench/benchmarksgame/workloads/binarytrees.lua": 1248931,
    "bench/benchmarksgame/workloads/knucleotide.lua": 78709,
    "bench/benchmarksgame/workloads/revcomp.lua": 118065,
    "bench/benchmarksgame/workloads/spectralnorm.lua": 26421,
}
PEAK_RE = re.compile(r"Heap Peak:\s+(\d+) bytes")


def main():
    mlua, root = sys.argv[1], sys.argv[2]
    failed = 0
    for rel, lua_peak in sorted(LUA_PEAK.items()):
        out = subprocess.run([mlua, "--dump", os.path.join(root, rel)],
                             capture_output=True, text=True)
        m = PEAK_RE.search(out.stdout + out.stderr)
        if out.returncode != 0 or not m:
            print("FAIL %-48s did not run (rc=%d)" % (rel, out.returncode))
            failed += 1
            continue
        peak = int(m.group(1))
        ok = peak < lua_peak
        failed += 0 if ok else 1
        print("%s %-48s mlua %9d  lua %9d  (%.2fx)"
              % ("ok  " if ok else "FAIL", rel, peak, lua_peak,
                 peak / lua_peak))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
