#!/usr/bin/env python3
"""Compare two builds with exact output checks and interleaved timings.

Each directory supplies mlua and mlua_memory_runner_smoke, built with the
same configuration. Results are printed as JSON; --out saves an artifact.
Minimum heap is an observed successful limit (1 KiB search resolution), not
a proof of global minimality: GC scheduling need not be monotonic in heap size.
"""
import argparse
import json
import platform
from pathlib import Path
import statistics
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]


def run(cmd):
    p = subprocess.run([str(x) for x in cmd], capture_output=True, timeout=60)
    if p.returncode:
        raise RuntimeError(f"{cmd}: exit {p.returncode}: {p.stderr.decode(errors='replace')}")
    return p


def minimum_heap(exe, workload, expected):
    def succeeds(limit):
        p = subprocess.run([str(exe), "--memory-limit", str(limit), str(workload)],
                           capture_output=True, timeout=60)
        return p.returncode == 0 and p.stdout == expected
    lo, hi = 0, 8192
    while not succeeds(hi):
        lo, hi = hi, hi * 2
        if hi > 16 * 1024 * 1024:
            return None
    while hi - lo > 1024:
        mid = (lo + hi) // 2
        if succeeds(mid):
            hi = mid
        else:
            lo = mid
    return hi


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--before", type=Path, required=True)
    ap.add_argument("--after", type=Path, required=True)
    ap.add_argument("--runs", type=int, default=11)
    ap.add_argument("--out", type=Path)
    args = ap.parse_args()
    if args.runs < 3:
        ap.error("--runs must be at least 3")
    builds = [args.before.resolve(), args.after.resolve()]
    exes = [b / "mlua" for b in builds]
    result = {"builds": [str(b) for b in builds], "runs": args.runs,
              "timing": [], "memory": [], "sizes": []}
    for b in builds:
        result["sizes"].append({
            "exe_bytes": (b / "mlua").stat().st_size,
            "archive_bytes": (b / "libmicrolua.a").stat().st_size,
            "size_output": run(["size", "-m" if platform.system() == "Darwin"
                                else "-A", b / "mlua"]).stdout.decode(),
        })
    workloads = sorted((ROOT / "bench/workloads").glob("*.lua"))
    workloads += sorted(Path(__file__).parent.glob("*.lua"))
    for w in workloads:
        expected = run([exes[0], w]).stdout
        if run([exes[1], w]).stdout != expected:
            raise RuntimeError(f"stdout mismatch: {w}")
        samples = [[], []]
        for iteration in range(args.runs):
            for i in ([0, 1] if iteration % 2 == 0 else [1, 0]):
                start = time.perf_counter()
                p = run([exes[i], w])
                samples[i].append((time.perf_counter() - start) * 1000)
                if p.stdout != expected:
                    raise RuntimeError(f"unstable stdout: {w}")
        medians = [statistics.median(x) for x in samples]
        result["timing"].append({"workload": w.stem, "median_ms": medians,
                                 "after_before": medians[1] / medians[0],
                                 "samples_ms": samples})
    for w in sorted((ROOT / "bench/memory/workloads").glob("*.lua")):
        snapshots, limits, outputs = [], [], []
        for b, exe in zip(builds, exes):
            p = run([b / "mlua_memory_runner_smoke", w])
            outputs.append(p.stdout)
            snapshots.append(json.loads(p.stderr.split(b"__MLUA_MEMORY_JSON__ ")[1]))
            limits.append(minimum_heap(exe, w, p.stdout))
        if outputs[0] != outputs[1]:
            raise RuntimeError(f"memory workload stdout mismatch: {w}")
        result["memory"].append({"workload": w.stem, "snapshots": snapshots,
                                 "successful_heap_limit": limits})
    output = json.dumps(result, indent=2) + "\n"
    if args.out:
        args.out.write_text(output)
    else:
        print(output, end="")


if __name__ == "__main__":
    main()
