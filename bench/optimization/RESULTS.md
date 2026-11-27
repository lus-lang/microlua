# Sealed libraries, error codes and magic numbers: pass 7 — 2026-11-25

Baseline: pass 6's tree (same session, same machine; this machine measures
the unchanged pass-6 binary at 1.35x Lua 5.5 today, vs 1.12x when pass 6 was
recorded, so only same-run ratios below are comparable). Host: macOS arm64,
`--buildtype=release`. All 40 bench, memory and smoke scripts print the
same output as pass 6, unsealed and `--seal`.

| change | measurement | result |
|---|---|---|
| Sealed libraries + 9 intrinsics (`--seal`) | `mathlib` (new workload) | 2.32x -> **0.84x** Lua 5.5 (final build, capped GC pacing) |
| | suite geomean (12 workloads, final build) | 1.46x unsealed -> 1.38x sealed |
| | `math.abs`/`string.byte` micro (3M calls) | 0.19 s -> 0.07 s (locals-cached: 0.10 s) |
| Int tag = all ones (one AND for "both ints") | loop / sieve / fib / sort / mathlib | -4.7% / -4.2% / -5.4% / -5.7% / -8.6% |
| String-key field fast path (get + set) | `objects` (new workload) | -21% (cache in front of it: only -15%) |
| Keyword perfect hash (`0x4895D`) | compile throughput | 40 -> 50 MB/s (+23%) |
| Lexer class table | compile throughput | +4% |
| `MLUA_ERROR_CODES=1` | release `__cstring` | 6,893 -> 2,774 B (-4.2 KB) |
| Bytecode v9 line deltas from LineDefined | 35-file corpus | 68,283 -> 67,783 B |
| `-s` strip (+ shared identical bodies) | 35-file corpus | 60,381 B (-11%) |
| `MLUA_INT_MOD_POW2` on arm64 | `%`-bound loop | +12% (slower: kept off where a divider exists) |
| `MLUA_INT_MOD_MAGIC`, `MLUA_FAST_MATH` | exactness / error bounds | exact over random + edge pairs; <= 4.8e-6 / 1.6e-7 / 5.7e-8 rel. (sqrt/exp/log) |

Regression found after the first report and fixed: the combined tree was
5.4% slower on `listops` and 3.4% on `matrix` than pass 6. Bisecting showed
no single change at fault: under `-Oz` the machine outliner re-picked which
hot-handler sequences became OUTLINED_FUNCTION calls whenever RunVM
changed (removing the intrinsic call fixed listops and slowed loop 5%;
adding an inlined array fast path to SETTABLE_POP fixed matrix and slowed
loop 9%). `MLuaVM.c` is now built with `-mno-outline` (+1.1 KB) and the
append fast path lives in `MLuaTableSetSafe`. Final unsealed A/B vs pass 6
(best of 11): fib 0.862, listops 0.886, loop 0.956, mathlib 0.826, matrix
0.874, objects 0.773, sieve 0.946, sort 0.932, strbuild 0.985, strjoin
0.990, strscan 0.975, tableconcat 0.967.

Memory promise restored (after the user flagged the benchmarks-game table):
the uncapped headroom pacing (pass 4) let string churn peak at ~4 MB under
the 16 MB host arena, above Lua 5.5's exact peak on 6 of 16 workloads. With
the headroom term capped at 100% of live, all 16 peak at 0.23-0.95x Lua
(exact allocator peaks, `tests/memory_promise.py`). Cost, same-run vs
uncapped: strbuild/strjoin/strscan +50-55%, binarytrees +29%, matrix +10%,
others within noise; geomean 1.46x Lua 5.5 (sealed 1.38x).

Not done: top-of-stack caching (whole-VM rewrite, see AGENTS.md), per-site
inline caches (measured slower than the direct probe), token-follow syntax
checks (errors are the cold path). Unverified: CE image size and speed of
the divider-free/fast-math paths (no CE/M0 hardware or toolchain here).

# Bytecode, call and prototype pass 6 — 2026-11-24

Baseline: pass 5's tree (below) and, for formats, HEAD `7dfcc4d` (bytecode
v7). Host: macOS arm64, Apple clang, `--buildtype=release` (`-Oz`). The 41
bench, memory, optimization, benchmarks-game and smoke scripts print
identical stdout to HEAD; bench workloads also match Lua 5.5 when run from
v8 bytecode in the compiler-free build.

## What the data said before any change

- In a v7 `.mlu`, instructions were 27% of the bytes: the source name was
  repeated per function (15%), line maps were two fixed U32s per entry
  (15%), 4-byte counts/lengths (15%), and strings were duplicated across
  functions. Files were 1.15x the size of their own source and larger than
  stripped `luac` output on all 10 bench workloads.
- 97% of instruction operands were below 16; only 72 of 256 opcode values
  were used (entropy bound 17.0 KB vs 37.6 KB of code).
- MicroLua executes 1.0-1.9x Lua 5.5's instruction count (counted with a
  `debug.sethook` count hook vs the opcode profiler): the gap is per-
  instruction and per-call cost, not dispatch count.

## Results

| Measure | Before | After |
|---|---:|---:|
| `.mlu` bytes, 32-script corpus (same sources) | 144,795 (v7) | 62,488 (0.432x) |
| fib / loop / sort `.mlu` vs `luac -s` | 224 / 186 / 349 vs 178 / 139 / 256 | 87 / 85 / 170 |
| Heap retained, corpus compiled from source | 377,048 (HEAD) | 148,912 |
| Heap retained, corpus loaded from bytecode | 269,392 (HEAD) | 150,528 |
| ... loaded with `MLuaLoadBytecodeInPlace` | — | 126,088 |
| Fresh state after a collection | 5,880 | 5,808 |
| Suspended coroutine | 649 | 632 |
| Bench geomean vs Lua 5.5 (same-run A/B) | 1.136x | 1.117x |
| fib vs Lua 5.5 (same run) | 2.52x | 2.37x |
| Min-heap geomean, 31 workloads | 1 | 0.999 |
| arm64 `-Oz` text | 94,180 | 98,790 |
| Bytecode-only lib, `MLUA_ENABLE_VERIFIER=0` | 78,366 | 72,178 |

Step by step (file sizes on the original 32-script corpus, v7 = 1.0):
container v8 0.556x -> + short forms 0.441x -> + CALL0/CALL1 fusion. Short
forms alone A/B'd at 0.994x speed (noise); the unified stack plus
CALL0/CALL1 plus dropping the per-call Args mirrors is the ~2% overall / 6%
fib gain. Packing and trimming are where the compiled-code RAM went
(258 KB -> 174 KB -> 149 KB for the corpus).

## Researched, not implemented (with the reason)

- **Accumulator ISA** (V8-Ignition style: one accumulator register plus a
  1-byte register operand -- fits the 1-2 byte rule, unlike Lua's 3-operand
  form). The biggest remaining per-instruction lever for fib/sieve/matrix,
  but a full parser-codegen + VM + verifier rewrite, and it needs the same
  every-safepoint audit as the rejected EvalTop register caching.
- **Inline caches for GETFIELD_K** (remember the hash slot per site): none
  of the bench workloads has a hot constant-key field access to measure.
- **Tail-call handler dispatch** (`musttail`/`preserve_none`, ~10-15% in
  CPython 3.14): RunVM would become ~100 functions; support on the CE's
  ez80-clang and the IRIX gcc 4.7 is unverified, so it needs those
  toolchains first.
- **Per-target assembly cores** (LuaJIT-style) and **CE spare RAM** (the
  free half of VRAM in 8bpp mode, OS scratch areas as a second heap block):
  no CE/IRIX toolchain or hardware on this host to verify either.
- **16-bit relative dispatch table**: saves ~1 KB on 64-bit hosts only (the
  embedded targets already have 3-4 byte table entries).

# Footprint and speed pass 5 — 2026-11-24

Baseline: the working tree as left by the 2026-09-04 pass below (uncommitted on
top of `7dfcc4d`). Host: macOS arm64, Apple clang, Meson release (`-Oz
-ffreestanding -fno-builtin` core). Memory columns use memory-diagnostics
builds of both trees; timings use clean `--buildtype=release` builds,
interleaved runs, medians. Every bench, memory, optimization, benchmarks-game
and smoke script (45) prints identical stdout on both trees.

## Retained bytes per object (64-bit, after a collection, roots kept)

| Shape (1,000 each) | Before | After | Lua 5.5 |
|---|---:|---:|---:|
| empty table | 92,384 | 48,240 | 57,588 |
| `{x=i, y=i}` | 172,384 | 88,240 | 105,268 |
| `{i, i, i, i}` | 156,384 | 88,240 | 97,268 |
| 5-field record | 236,384 | 184,240 | — |
| 14-byte strings | 84,640 | 72,496 | 78,881 |
| closures (1 upvalue) | 92,792 | 56,584 | 89,268 |
| suspended coroutines | 2,348,912 | 648,704 | 1,113,332 |

A fresh state with the standard libraries retains **5,880 B** after a
collection (was 13,760): the main thread's stacks are now small growable heap
buffers instead of 6.6 KB of carved worst-case arenas, and library tables and
the light-function registry are sized exactly.

## Smallest successful heap (`--memory-limit`, 256 B resolution)

Geomean **0.76x**. The limit is a coarse observation, not a proof of an
absolute minimum (GC scheduling changes with the limit).

| Workload | Before | After | After/before |
|---|---:|---:|---:|
| fib | 20,224 | 12,800 | 0.63 |
| listops | 37,888 | 25,600 | 0.68 |
| loop | 19,712 | 12,544 | 0.64 |
| matrix | 4,390,400 | 3,977,728 | 0.91 |
| sieve | 5,396,736 | 5,388,544 | 1.00 |
| sort | 1,078,784 | 1,070,592 | 0.99 |
| strbuild | 150,016 | 133,632 | 0.89 |
| strjoin | 261,632 | 253,440 | 0.97 |
| strscan | 118,016 | 88,320 | 0.75 |
| tableconcat | 717,312 | 604,416 | 0.84 |
| binarytrees | 26,880 | 16,640 | 0.62 |
| closures | 62,464 | 38,656 | 0.62 |
| globals_modules | 54,016 | 45,312 | 0.84 |
| knucleotide | 24,320 | 15,872 | 0.65 |
| local_lifetime_builder | 38,144 | 27,904 | 0.73 |
| many_numbers | 28,160 | 19,968 | 0.71 |
| many_short_strings | 28,416 | 15,872 | 0.56 |
| many_tables | 58,624 | 58,112 | 0.99 |
| nested_tables | 120,576 | 99,840 | 0.83 |
| parser_codegen | 20,480 | 13,056 | 0.64 |
| retained_array_growth | 155,904 | 147,712 | 0.95 |
| retained_dead_coroutines | 36,608 | 22,016 | 0.60 |
| retained_deleted_keys | 97,792 | 61,184 | 0.63 |
| retained_interleaved_growth | 203,264 | 215,296 | 1.06 |
| retained_prototypes | 28,416 | 18,432 | 0.65 |
| revcomp | 50,432 | 39,424 | 0.78 |
| spectralnorm | 24,064 | 16,640 | 0.69 |
| temp_allocations | 20,736 | 13,312 | 0.64 |
| compiler_churn | 20,224 | 14,080 | 0.70 |
| pairs_array | 57,600 | 50,176 | 0.87 |
| pairs_hash | 212,736 | 204,544 | 0.96 |

`retained_interleaved_growth` (two arrays growing alternately, so neither can
extend in place at the heap tail) reaches the same final capacities; the 6%
is collection timing at that limit.

## Time (after/before, clean release builds)

fib 0.76, loop 0.71, matrix 0.87, sort 0.90, listops 0.91, binarytrees 0.93,
sieve 0.96, pairs_hash 0.96, strscan 0.99, tableconcat 0.99, strjoin 0.99,
strbuild 0.98, compiler_churn 1.01 — geomean **0.92**. Against Lua 5.5.1 the
`bench/bench.py` geomean is **1.11x** (time wins 5/10, heap wins 8/10; see
`bench/RESULTS.md`).

## Code size

arm64 `-Oz` `__text` of `mlua`: 87,768 -> 90,924 B (+3.6%). Removed: table
inline-storage paths, the unused C-closure type, a stored closure upvalue
count. Added: stack growth, GC trimming and the upvalue rebase pass, OOM
raising, peek fusion (~0.6 KB; `MLUA_VM_PEEK_FUSION=0` drops it). The
TI-84 CE image was not re-measured (no CE toolchain on the measuring host).

# Embedded optimization pass — 2026-09-04

This pass reduces constrained-heap peaks and retained memory without adding
public APIs or changing bytecode version 7. The cost is a small increase in
machine code. Host measurements meet the agreed 10% per-workload slowdown
limit; calculator image-size and execution acceptance remain unverified.

Baseline: `7dfcc4d2b6a10accb2238d6ac7a6077407ce14f6`. Both host builds use
Meson release settings, including `-Oz -ffreestanding -fno-builtin` for the
core, on macOS arm64 with Apple clang 21.0.0. Numbers below compare that
revision with this working-tree implementation. [results.json](results.json)
contains the measurements, including initialization and compilation peaks.

## Implemented changes

- `next` resumes array traversal from its integer index and hash traversal
  from the current node. It neither allocates nor rehashes to advance an
  iterator. Array traversal is linear; ordinary hash traversal uses expected
  constant-time continuation lookup. Compaction-stale pointer hashes retain
  the existing linear lookup fallback to preserve traversal order.
- Dead and explicitly closed coroutines relinquish their four execution
  buffers after results transfer and upvalue closure. Errors and escaped
  closures remain available. Failed result transfer also closes suspended
  upvalues before releasing storage. Collection reclaims the buffers in both
  constrained and vector modes; successful completion need not collect immediately.
- An owned raw buffer at the constrained heap tail can grow in place. Table
  arrays, including typed numeric arrays, use this path; interleaved
  allocations retain the existing replacement-buffer fallback. Growth does
  not collect or move objects and leaves the buffer unchanged on failure.
- Deleted identity keys no longer root otherwise-unreachable object graphs.
  After marking, unreachable keys become internal `{nil,false}` tombstones,
  keeping hash probe chains intact. Rooted deleted keys remain usable for
  iteration. Strings and boxed integers stay strong because equivalent
  value keys can be recreated for `next` continuation.
- In-memory line maps use absolute unsigned varint PC/line pairs. The loader
  preflights the fixed-width serialized section and measures its retained
  prefix before allocating one exact encoded buffer. Source compilation grows
  a compact buffer directly; it does not allocate a second full map to trim
  the first. Duplicate PCs, decreasing source lines, saturation, and disabled
  line information retain their behavior. `MLuaProto.LineMapSize` is now a
  byte count; this is an internal representation change.
- Memory snapshots taken inside a coroutine now report the original main
  arena reservation. Lexer lookahead uses project `MemCpy` explicitly to
  remove an actual compiler-generated libc `memcpy` dependency on MIPS.

## Memory and runtime measurements

Bytes are native runtime accounting, not RSS. Peaks use a 16 MiB constrained
heap; retained usage is sampled after explicit collection with workload roots
kept global. The successful heap limit is a coarse search at 1 KiB resolution,
not a proof of an absolute minimum: changing the limit changes GC scheduling.

| Workload | Peak before → after | Retained before → after | Successful limit before → after |
|---|---:|---:|---:|
| Sequential array growth | 425,472 → 157,536 | 153,840 → 153,840 | 249,856 → 156,672 |
| Retained dead coroutines | 206,688 → 206,464 | 198,960 → 30,000 | 201,728 → 36,864 |
| Deleted object keys | 159,592 → 101,656 | 89,968 → 17,968 | 98,304 → 98,304 |
| Interleaved array growth | 366,984 → 366,872 | 138,464 → 138,464 | 203,776 → 203,776 |
| Retained compiled prototypes | 70,608 → 43,616 | 37,520 → 23,184 | 43,008 → 28,672 |

The sequential-growth peak falls 63%; retained coroutine memory falls 85%;
deleted-key retention falls 80%; retained prototype memory falls 38%.
Deleted-key creation still requires the same minimum heap, and dead coroutine
buffers remain in the high-limit heap until a collection. Initialization stays
at 16,328 bytes, including the unchanged 7,680-byte main execution reservation.

Timings are medians of 15 interleaved process runs, including startup. All timed
and memory workloads passed exact stdout comparisons. The eight new workloads
also match Lua 5.5 stdout; timing ratios here are **after/before MicroLua**.

| Workload | Before ms | After ms | After/before |
|---|---:|---:|---:|
| fib | 201.00 | 201.67 | 1.003 |
| listops | 23.50 | 23.45 | 0.998 |
| loop | 70.63 | 70.41 | 0.997 |
| matrix | 19.71 | 19.36 | 0.983 |
| sieve | 22.43 | 20.19 | 0.900 |
| sort | 18.86 | 18.52 | 0.982 |
| strbuild | 7.66 | 7.71 | 1.007 |
| strjoin | 15.78 | 15.79 | 1.001 |
| strscan | 8.41 | 8.58 | 1.021 |
| tableconcat | 5.54 | 5.40 | 0.974 |
| compiler churn | 7.99 | 7.87 | 0.986 |
| array pairs | 51.91 | 4.15 | 0.080 |
| hash pairs | 182.74 | 4.79 | 0.026 |

Most small differences are timing noise. The iteration workloads improve
about 12.5x and 38.2x. An array traversal scaling check at 1,000/2,000/4,000/8,000
entries measured 6.47/16.01/52.82/194.83 ms before and 3.11/3.54/4.20/5.37 ms
after (seven runs per median, twelve traversals, using `pairs_array.lua` with the
entry count substituted). Startup increasingly dominates the new version.

Additional vector-state runs of temporary allocations, binary trees, closures,
and deleted keys showed after/before ratios of 0.978, 0.927, 0.939, and 0.990
(nine runs per median, malloc/free callbacks, exact stdout). These short runs show no
observed regression; they are not a general vector-allocator performance claim.

| Host artifact | Before bytes | After bytes | Change |
|---|---:|---:|---:|
| Source-enabled CLI file | 158,936 | 159,192 | +256 |
| Source-enabled machine code | 86,448 | 87,768 | +1,320 (1.53%) |
| Source-enabled static archive | 185,112 | 187,496 | +2,384 |
| Bytecode-only CLI file | 124,584 | 124,840 | +256 |
| Bytecode-only machine code | 64,436 | 65,692 | +1,256 (1.95%) |
| Bytecode-only static archive | 144,560 | 146,880 | +2,320 |

Data/BSS are unchanged; CLI BSS is 16,779,428 bytes, mostly its fixed heap.
Archive and file sizes include format/symbol overhead; they are not ROM-image
sizes. This is a RAM/performance win with a code-size cost, not an image-size
reduction. CE linker maps and emulator runs are needed to assess that trade
on the calculator.

## Larger redesign decisions

**Compressed maps: adopted.** The isolated prototype passed the host suite
and reduced the retained-prototype workload by 38% without measurable compiler
churn slowdown. The final version shares the decoding helper and preserves
the serialized format. Further delta compression was not needed for this win.

**Smaller uniform tables: rejected.** A working variant reduced inline array
capacity from three to one, taking a host table from 80 to 64 bytes. It raised
`many_tables` execution usage from 67,240 to 80,456 bytes and `nested_tables`
from 129,456 to 174,576 bytes because small arrays needed external buffers.
Its interpreter table and GC tests passed; its internal test requiring three
inline entries failed, as expected for that layout. No test was weakened and
the variant is not in the runtime. A future shape-specific representation
must retain the three-array-plus-one-hash small-table case without imposing
its storage cost on every other shape.

**Packed prototype sections: no adoption.** The layout/codec probe on the
48 prototypes in `test_base.lua` found 2,432 bytes of idealized header/alignment
savings from packing exact sections. That is about 6.3% of the pre-compression
live heap, or 7.4% after map compression, before paying for an owning packed
buffer, offsets, and loader changes. It does not clear the chosen 10% total
memory threshold on that case. This is a layout estimate, not a completed
packed loader or a performance measurement.

**Shared frame storage: separate implementation boundary.** The current host
reserves 576 value slots plus 64 48-byte frames (7,680 bytes). Merely merging
arenas while preserving their simultaneous capacities saves no storage.
Actual savings require lifetime overlap or dynamic growth, with corresponding
changes to C callback arguments, varargs, upvalue locations, yields, and error
unwind. Fixed-arity calls already avoid the redundant Args copy. No
semantics-complete frame-window prototype or new 25% call-throughput win was
established in this pass; no partial VM implementation was introduced.

## Validation and reproduction

Final suites: debug 47 passed; release 48; ASan/UBSan 47; generic32 47;
line-info-disabled 47; knob variant 46; true 32-bit big-endian MIPS debug 45;
bytecode-only release 10. Expected toolchain skips remain. Focused narrow
16-bit line/index tests passed 6/6; GC trace/poisoned diagnostics passed 5/5.

MIPS release with typed numeric arrays passed 45 tests and failed one guard,
with six skips. The original revision failed that same guard on twelve
symbols. The lexer change removes `memcpy`; the remaining eleven are GCC
arithmetic/conversion helpers and `_gp_disp`. The guard was not relaxed.
Host release libc-free checks pass. Thus MIPS release is **not** reported as
a completely green matrix. Exact IRIX and TI-84 toolchain/emulator acceptance
remain unverified.

All ten standard workloads produce byte-identical serialized chunks before
and after; old and new bytecode-only runtimes execute both versions with
matching stdout. Tests cover line-map varint boundaries, duplicate PCs,
decreasing lines, full-width values, compaction, and both serialization endian
orders, in addition to existing error-location and loader regressions.

Build a baseline checkout and the candidate with identical configuration,
including the Meson `mlua_memory_runner_smoke` target, then run:

```sh
python3 bench/optimization/run.py --before /path/to/baseline/build \
  --after /path/to/candidate/build --runs 15 --out /tmp/comparison.json
cc -Isrc bench/optimization/prototype_probe.c builddir-release/libmicrolua.a \
  -lm -o builddir-release/prototype_probe
builddir-release/prototype_probe tests/interpreter/test_base.lua
```

Use matching port/configuration defines when compiling the probe. The probe
reports current layouts, validates codec round trips, and estimates packed
section savings; it does not implement a second runtime.
