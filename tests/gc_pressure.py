#!/usr/bin/env python3
"""GC pressure regressions: workloads in constrained heaps that only pass
when collections keep being scheduled near the top of the heap.

Regression guarded: MLuaNextGCThreshold used to return HeapSize once live
data crossed the growth clamp (~57% of the heap). From then on no collection
was ever requested early, so the allocation that eventually hit the heap
wall failed its operation - with the heap full of collectable garbage.
The threshold now stays an allocation reserve below the wall.

Exit codes follow meson's convention: 0 = pass, 1 = fail.
"""

import subprocess
import sys

import _wrap


def run_lua(mlua, source, limit, timeout=30):
    return subprocess.run(
        [*mlua, "--memory-limit", str(limit), "-e", source],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
        check=False,
    )


def require(name, result, expected):
    if result.returncode != 0:
        sys.stderr.write(f"{name}: exited {result.returncode}\n")
        sys.stderr.write(result.stderr)
        return 1
    if result.stdout.strip() != expected:
        sys.stderr.write(f"{name}: expected {expected!r}, "
                         f"got {result.stdout!r}\n")
        return 1
    return 0


def main():
    if len(sys.argv) < 2:
        sys.stderr.write("usage: gc_pressure.py <mlua>\n")
        return 1
    mlua = _wrap.mlua_cmd(sys.argv[1])
    failed = 0

    # Live data above the old saturation point (20 DISTINCT ~2 KB strings;
    # identical ones would be interned into a single object), then churn of
    # heap-allocated temporaries. Only survives if collections keep firing
    # once live data sits above ~57% of the heap.
    churn_above_saturation = (
        "local keep = {} "
        "for i = 1, 20 do keep[i] = string.rep('x', 2000) .. i end "
        "local n = 0 "
        "for i = 1, 2000 do "
        "  local d = 'yyyyyyyyyy' .. i "
        "  n = n + #d "
        "end "
        "print('done', #keep, #keep[20], n)"
    )
    failed += require(
        "churn_above_saturation",
        run_lua(mlua, churn_above_saturation, 65536),
        "done\t20\t2002\t26893",
    )

    # A workload whose live set genuinely exceeds the heap must fail with a
    # raised "out of memory" error. Regression guarded: allocation failures
    # inside string creation / concat returned a bare nil sentinel without
    # ErrorMsg, which sailed past VM_CHECK_NIL as an ordinary value --
    # t[#t+1] = <failed concat> became a silent no-op delete and the script
    # printed success with elements missing.
    oom_overcommit = (
        "local keep = {} "
        # The payload alone exceeds 64 KiB on both 32-bit and 64-bit builds;
        # 25 entries fit on true 32-bit targets because their table/value
        # metadata is smaller.
        "for i = 1, 40 do keep[i] = string.rep('x', 2000) .. i end "
        "print('done', #keep)"
    )
    result = run_lua(mlua, oom_overcommit, 65536)
    if result.returncode == 0:
        sys.stderr.write(
            f"oom_overcommit: expected an error exit, got success with "
            f"stdout {result.stdout!r}\n")
        failed += 1
    elif "out of memory" not in result.stderr:
        sys.stderr.write(
            f"oom_overcommit: expected 'out of memory' in stderr, got "
            f"{result.stderr!r}\n")
        failed += 1

    # The same contract for table allocations. Regression guarded: a failed
    # OP_NEWTABLE pushed a bare nil, the constructor's OP_APPEND ignored the
    # failed store into it, and `keep[i] = nil` became a no-op -- an element
    # silently vanished (surfacing later, if at all, as a bogus "hole"
    # error). Failed global stores were dropped the same way.
    for name, src in (
        ("oom_constructor",
         "local keep = {} "
         "for i = 1, 4000 do keep[i] = {i, i} end "
         "print('done', #keep)"),
        ("oom_global_store",
         "for i = 1, 8000 do load('g' .. i .. ' = ' .. i)() end "
         "print('done', g8000)"),
    ):
        result = run_lua(mlua, src, 65536)
        if result.returncode == 0:
            sys.stderr.write(f"{name}: expected an error exit, got success "
                             f"with stdout {result.stdout!r}\n")
            failed += 1
        elif "out of memory" not in result.stderr:
            sys.stderr.write(f"{name}: expected 'out of memory' in stderr, "
                             f"got {result.stderr!r}\n")
            failed += 1

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
