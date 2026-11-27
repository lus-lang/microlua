# MicroLua — Development Guide

MicroLua (`mlua`) is a tiny, freestanding Lua runtime in C99: NaN-boxed values
on 64-bit, alignment-tagged values with boxed full-width integers on 32-bit, a
1–2 byte stack-machine ISA, single-pass Pratt parser→bytecode, and a Lisp-2
mark-compact GC.
`README.md` is the product spec.

## Build & run

```sh
meson setup builddir                                   # debug: libc allowed, MLUA_DEBUG output
meson setup builddir-release --buildtype=release       # freestanding: -ffreestanding -fno-builtin
meson setup build-bytecode -Dcompiler=false            # bytecode-only: no lexer/parser
ninja -C builddir
./builddir/mlua script.lua                             # run a script
./builddir/mlua -o script.mlu script.lua               # compile source to bytecode
./builddir/mlua -s -o script.mlu script.lua            # ... stripped (no debug info)
./builddir/mlua --seal script.lua                      # sealed libraries (bound + intrinsics)
./build-bytecode/mlua script.mlu                       # run precompiled bytecode
./builddir/mlua                                        # interactive REPL
```

- Port/build knobs live in `src/MLuaConfig.h`. Use Meson `-Dport=generic64`,
  `generic32`, `cortex-m`, `riscv32`, `ti84ce`, or `irix-mips` for built-in presets, or
  `-Dport_header=path/to/header.h` to supply one board-specific header. That
  header may override pointer size, alignment, default stack/frame sizes, GC
  threshold, fixed-width type source, native float subtype/width, math hooks,
  `MLUA_PARSE_MAX_DEPTH`, `MLUA_ENABLE_COMPILER`, and `MLUA_ENABLE_DUMP`.
- `platform/ti84ce/` is a complete board port (TI-84 Plus CE, eZ80: 24-bit
  `int`/pointers, binary32 `double`), built with the external CE C toolchain
  makefiles — not meson. Its `repl/` target is close to the calculator's RAM
  ceiling; watch image size when adding core code. CE-side tests run via
  CEmu's autotester (see `platform/ti84ce/README.md`); the `canary_ez80`
  guard test compiles every core TU with `ez80-clang` when CEdev is
  installed.
- `platform/irix/` is a complete OS port (SGI IRIX 6.5, big-endian MIPS
  n32; preset `src/ports/irix_mips.h`). Compilation is cross (a from-source
  gcc 4.7.4 in Docker) but the final link MUST use the native SGI ld on the
  box — GNU ld output does not run on IRIX (see `platform/irix/README.md`).
  The `canary_irix` guard test compiles every core TU when the cross gcc is
  on PATH; `cross/mips-be-qemu.ini` (or `tools/mips_be_docker.sh` on macOS)
  runs the full suite big-endian under qemu without the hardware.
- Source compilation is controlled by Meson `-Dcompiler=true|false`. When false,
  `libmicrolua.a` must not contain `MLuaLex`/`MLuaParse` symbols and callers must
  use `MLuaLoadBytecode` / `MLuaDoBytecode` or `MLuaLoadBuffer` / `MLuaDoBuffer`
  with a bytecode buffer. `-o`, `-e`, the REPL, `load`, and `loadfile` are
  compiler-enabled workflows only.
- MicroLua bytecode (v9, layout documented at the top of `src/MLuaDump.c`) is
  target-independent: varint counts/lengths/indices, a per-chunk string pool,
  every proto record's section sizes first (the loader allocates one packed
  prototype up front), and code and line maps stored in their in-memory
  encoding (line deltas start from the proto's LineDefined). Header flag bits:
  `MLUA_BC_FLAG_PROTOREFS` (child records prefixed by a share reference --
  identical bodies are stored once, used when it pays, typically stripped
  dumps) and `MLUA_BC_FLAG_SEALED` (sealed-library constants/intrinsics: the
  chunk loads only into a sealed state). `mlua -s` / `string.dump(f, true)`
  strip debug info. The header's endianness byte only orders float constants, which
  are canonical IEEE-754 binary64 narrowed/widened at the boundary when
  `MLUA_FLOAT_BITS` is 32. Unsupported headers and malformed fields
  (over-long varints, bad indices, line maps past `MLUA_LINE_MAX`) must be
  rejected deterministically by `MLuaUndump`. The CE fixtures are rebuilt with
  `platform/ti84ce/tools/make_appvar.py` (no `convbin` needed).
- The static library (`libmicrolua.a`) must stay libc-free; only the REPL
  (`src/MLuaRepl.c`) and optional extensions may use libc. The only acceptable
  undefined symbols are libm functions (sin/cos/pow/...) from `__builtin_*`
  lowering — embedded toolchains provide those — plus the project's own
  Mem*/StrLen (defined in MLuaCore.o). This is **enforced automatically** by
  `tools/check_libc_free.py` (a source-include scan + an `nm` symbol scan),
  wired into meson as the `guard` suite: `libc_free_includes` runs in every
  build, `libc_free_symbols` runs in the freestanding (non-debug) build. Run it
  by hand with `python3 tools/check_libc_free.py builddir-release/libmicrolua.a`.
- The interactive REPL evaluates **one line = one chunk**: locals do not persist across
  lines. Multi-line snippets must be run from a file or written on a single line.

## Tests

```sh
meson test -C builddir            # EVERYTHING: internal C tests + interpreter suites
meson test -C builddir --suite interpreter   # just the Lua suites
meson test -C builddir --suite smoke         # standalone smoke scripts
cd tests/interpreter && ../../builddir/mlua test_base.lua  # one suite by hand
```

- Interpreter suites end with `assert(test.run())`, so failures exit non-zero;
  `require("_base")` resolves relative to the **cwd** (meson sets the workdir).
- Prefer **interpreter tests** (`tests/interpreter/test_*.lua`, harness in `_base.lua`:
  `describe`/`it`/`expect`) over internal C tests; use C tests only for what Lua can't
  reach (GC compaction details, C API edge cases). `tests/internal/TestCoro.c` runs
  Lua workloads in small heaps to force real collections — extend it for GC work.
- The `guard` suite enforces the libc-free invariant (see Build & run). The symbol
  scan only registers in the freestanding build, so run `meson test -C builddir-release`
  to exercise it fully.
- Smoke scripts live in `tests/smoke/` and are intentionally plain Lua programs:
  Meson only checks that they execute successfully. Use interpreter harness tests
  for assertions and semantic coverage.

## Benchmarks

`python3 bench/bench.py` compares MicroLua against reference **Lua 5.5** on the same
workloads (`bench/workloads/*.lua`), reporting execution time, native heap, and binary
size into `bench/RESULTS.md`. It auto-detects a local `lua5.5`/`lua` (verified `5.5` via
`-v`) and **skips cleanly** if none is found. It is a standalone tool, NOT part of
`meson test`. Notes:

- Workloads must produce **byte-identical stdout** on both runtimes (the harness's
  correctness gate); keep them integer-only with every intermediate `< 2^31` (MicroLua
  ints are 32-bit and **wrap** on overflow), and avoid `^`/float printing, `%` on
  negatives (C-truncated here vs Lua floored), and recursion deeper than ~1000 frames.
- Memory is native, not RSS (mlua reserves a fixed 16 MB `HeapBuffer`): Lua peak via a
  `debug` count-hook, MicroLua via a `--memory-limit` min-heap search.
- `--quick` (3 runs, no min-heap) for fast iteration; `--runs N` otherwise.

## Debugging

- Crashes/hangs: use **`debug.py [--timeout N] [exe [args...]]`** (an LLDB wrapper that
  interrupts after a timeout and prints a backtrace). Do **not** invoke LLDB directly,
  and do not "simplify" a failing test to pinpoint a crash — debug the real thing and
  work until it is fully fixed.
- GC issues: compile with `-DMLUA_GC_TRACE` for per-phase traces +
  `MLuaGCVerifyHeap()`; `tests/internal/SmallHeapRunner.c` runs any script in a small
  constrained heap (`small_heap_runner script.lua [heapKB]`) so collections actually
  fire.
- The interactive REPL is line-per-chunk; multi-line repros must go in a file.

## Hard rules (non-negotiable)

1. **Every ISA instruction is 1 or 2 bytes.** A 2-byte instruction is opcode + one `u8`
   operand (≤255). Anything larger must be **pushed on the operand stack** by prior
   instructions. Never create a 3+ byte instruction.
2. **No "simplified"/placeholder implementations.** Implement features fully, in order,
   even when the first item is the most complex. If something is genuinely large, create
   a task/plan boundary — don't land a stub.
3. **Never alter existing tests to mask a bug.** Fixes must not change existing language
   behavior.
4. **Every functional change needs test coverage** — find the covering test or add one
   (interpreter tests preferred).
5. **MicroLua is not vanilla Lua.** We care about language semantics within a tiny
   footprint, not fidelity to the PUC-Rio implementation. Don't assume standard Lua
   internals exist or should exist here.

## Architecture map

| File(s) | Role |
|---|---|
| `src/MLuaCore.c/.h` | Freestanding libc replacements (MemCpy/StrLen/…), math builtins |
| `src/MLuaConfig.h`, `src/ports/` | Central port/build configuration and default embedded presets |
| `src/MLuaValue.c/.h` | Value representation: NaN-boxing (64-bit) / alignment tags plus boxed integers and heap floats (32-bit); GC headers |
| `src/MLuaAlloc.c/.h` | `MLuaState`, bump-pointer heap, constrained/vector state creation, `MLuaGCRef` |
| `src/MLuaGC.c/.h` | Lisp-2 mark-compact GC: mark → compute addresses → update refs → compact |
| `src/MLuaLex.c/.h` | Pull lexer, UTF-8-aware, zero-copy tokens |
| `src/MLuaParse.c` | Single-pass Pratt parser; emits bytecode directly (no AST); jump backpatching |
| `src/MLuaCode.c/.h` | Opcode definitions (1–2 bytes), emission helpers, `MLuaProto`, `MLuaFuncState` |
| `src/MLuaDump.c/.h`, `src/MLuaUndump.c/.h` | Portable bytecode serialization/deserialization |
| `src/MLuaVM.c/.h` | Dispatch loop, calls/frames, stack ops, embedding API (`MLuaSetOutput`/`MLuaSetRequirer`) |
| `src/MLuaFunc.c/.h` | Closures, upvalues (open/closed lifecycle), light C functions |
| `src/MLuaThread.c/.h` | Coroutines |
| `src/MLuaString.c/.h` | Interned strings (FNV-1a hash table; pointer equality = value equality) |
| `src/MLuaUTF8.c/.h` | UTF-8/WTF-8 validate/decode/encode, codepoint offsets |
| `src/MLuaConvert.c/.h` | number↔string conversion without libc |
| `src/MLuaTable.c/.h` | Tables: array part (no holes — runtime error) + hash part + `Forward` delegation |
| `src/library/` | Stdlib: Base, Math, String (incl. pattern engine), Table, Coro |
| `src/MLuaRepl.c` | REPL/CLI; provides output + requirer callbacks; the only libc user |

## Invariants that bite

- **The GC moves objects — but only at safepoints.** Allocations never collect; they
  set `GCPending`, and the dispatch loop collects between instructions (reloading
  frame registers afterwards). C library code therefore never sees objects move
  mid-operation. C code that holds `MLuaValue`s across a call back into Lua
  (`MLuaCall`/`MLuaPCall`) must re-read them from its Args window afterwards or hold
  them via `MLuaGCRef` — a collection may have happened inside.
- Between compute-addresses and compaction, a DEAD object's `Link` is not a
  forwarding address: the first object of every dead run holds the heap
  offset of the next live object (`NextAfterDead`), and the update and
  compact walks jump runs through it. Walk dead objects by span, never by
  `Link`, anywhere else.
- **Every heap allocation is header-prefixed** (`OBJTYPE_RAW` for `MLuaAlloc`
  payloads) and MOVABLE. If you add a struct that owns a raw buffer, you must (1)
  mark it in `MLuaGCMarkObject` and (2) remap the pointer in `UpdateReferences` —
  see the TABLE/PROTO/THREAD cases in `MLuaGC.c`. The header is two `U32`s on every
  target (`Link`: gray link / forwarding address as a HEAP OFFSET; `Info`: flags
  plus span in alignment units) — read it only through `MLUA_OBJTYPE`,
  `MLUA_OBJSPAN`, `MLUA_GCFLAGS`, `MLUA_GCSETFLAG`/`CLEARFLAG`.
- **Every execution stack is a growable heap buffer** — the main thread's too (no
  carved arenas). Each thread has ONE value stack holding locals and operands:
  a Lua frame is `[function][locals][operands]` (`LocalsBase` = first local,
  the function at `LocalsBase - 1`), so a call's arguments become the callee's
  locals in place and the return path moves results down to the function slot.
  Everything live lies below `EvalTop` (all the GC marks). Value stack, Args
  and Frames start small and grow in `MLuaGrowStack` at overflow checks;
  growth MOVES the buffer and bumps `L->MoveEpoch` (as does every collection).
  Never hold a raw pointer into a stack across anything that can push, call,
  or collect — RunVM's cached `locals` pointer is re-derived after every grow
  site (ADJUST padding, VARARG, C calls); open upvalues into a moved value
  stack are rebased by `MLuaGrowStack`/`CtxReserveEval` and by the GC's
  `RebaseOpenUpvalues` pre-pass (which must run before any link is remapped).
- `L->ArgsBase`/`ArgsCount` describe a C function's argument window only; a
  Lua frame's own vararg window lives in its frame (OP_VARARG reads it there).
  A frame's `Want` (CALL0/CALL1: 0 or 1, else `MLUA_WANT_ALL`) is applied by
  its return; a tail call inherits it, and a yield inside such a call records
  it in `th->ResumeWant` so resume normalizes the resume values.
- The compiler emits long-form instructions only; `MLuaRelaxCode` then rewrites
  each finished function into 1-byte short forms (`MLUA_SOP_*`), fuses
  `CALL n; ADJUST 0|1` into `CALL0`/`CALL1`, and fixes every jump, the line map
  and every code-position constant (marked with `MLuaMarkPosConstant`; such
  constants are never shared by `MLuaAddConstant`). Anything that walks code
  must decode through `MLuaDecodeInstr` / `MLuaOpSize` (short families also sit
  in gaps below `OP_COUNT`). Constant indices past 255 load as
  `LOADINT hi; LOADKX lo` — always emit K-operands through `EmitKOp`.
- Prototypes are PACKED (`GCFLAG_PACKED`): one heap object holds the struct,
  constants, child pointers, code, upvalue descriptors and line map; the GC
  rebases only part pointers that lie inside the object, so an
  execute-in-place prototype's code/line map (`MLuaLoadBytecodeInPlace`) stay
  in the caller's immutable image. Compiled functions over
  `MLUA_PROTO_PACK_LIMIT` bytes keep separate (exact-size, trimmed) buffers.
- Sealed libraries (`MLuaSealLibraries`, CLI `--seal`): `L->SealedNames`
  (a GC root) maps every global defined at seal time to its value; library
  tables and the globals table carry `MLUA_TABLE_GUARDED` (NodeState bit 31,
  preserved by `MLuaTableSetNodes`), checked by every table write funnel
  (`WriteAllowed`) and `table.forward`. Only array-less tables are sealed,
  so the VM's direct array-slot stores never reach one. The parser binds
  sealed names at compile time ONLY through `EmitGetVar(..., TRUE)` from
  `ParsePrefix`; `PendingLib` (a library awaiting `.field`) is resolved by
  the very next `ParseSuffixForAssign`. `OP_INTRINSIC` replaces a `CALL`
  in place when `EmitAdjust(1)` pins it to one value; its handler must equal
  the library function for every operand it accepts and otherwise performs
  the real CALL1 (so behaviour is the library's by construction). The
  verifier accepts it only in sealed states.
- Error messages raised by the core are written `MLUA_E(code, "text")`
  (table `src/MLuaErrors.h`; new messages take the next free code, and the
  guard test `tools/check_error_codes.py` checks every site). Raised
  messages must reach Lua or the console through `MLuaErrorString` /
  `MLuaErrorText`, which decode `MLUA_ERROR_CODES` builds. Messages pushed
  as VALUES with explicit lengths (`MLuaStringNew(L, "...", 15)`) stay text.
- Upvalue open/closed state lives in the header flag `GCFLAG_UVOPEN`, never in
  `Location == &Closed` (a rebased open Location can alias a pre-move `&Closed`);
  `Next` and `Closed` share storage.
- Table parts are always external RAW buffers (`th->Array`, `th->Nodes`, NULL when
  absent); array capacity is derived from the buffer span, hash capacity from a
  packed log2. **Array slots at or beyond `ArrayLen` are always nil** — the GC
  scans and trims arrays by `ArrayLen` alone (`TrimRaw`; buffers that grew since
  the last collection carry `GCFLAG_FRESH` and are exempt for one cycle).
- Allocation failures must RAISE: a nil result from a constructor comes with
  `L->ErrorMsg` ("out of memory") and the VM fails the instruction. Silently
  ignoring a failed store/constructor loses data (fixed bugs: NEWTABLE/APPEND/
  SETGLOBAL used to drop elements under memory pressure).
- Saved PCs are byte OFFSETS, functions are GC values; `RELOAD_FRAME` re-derives
  raw pointers. Never store a raw `MLuaProto*`/code pointer across a safepoint.
- Strings are interned (equal contents ⇒ same value) and the intern table is WEAK
  with `MLUA_FALSE` tombstones. Never mutate string bytes in place.
- `MLuaStringData` on short strings (`MLUA_SHORTSTR_MAX`: 5 bytes on 64-bit,
  3 bytes on 32-bit) returns one of 4 rotating static buffers — a pointer is
  valid until the 4th subsequent call.
- No metatables anywhere — table delegation goes through the table's `Forward` field
  (`table.forward`). `rawget`/`rawset`/`rawequal`/`setmetatable` must not be added.
- All C functions are **light**: no upvalues, registered via `MLuaRegisterCFunc` /
  `MLuaRegisterLib`. (This is why `coroutine.wrap` is intentionally absent.)
- C functions receive arguments via `MLuaGetArg(L, i)` (0-based) /
  `MLuaGetStack(L, i)` (1-based), push results with `MLuaPush`, and return the
  result count (or -1 with `L->ErrorMsg` set for errors).
- Table arrays reject holes: writing beyond `len+1` is a runtime error by design.
- `print`/`require` only exist when the embedder installs callbacks
  (`MLuaSetOutput`/`MLuaSetRequirer`); io/os/dofile/loadfile live in the optional
  libc extension (`src/extensions/MLuaStdLib.c`) — the REPL provides all of it.

## Deliberately NOT done (rejected with reasons — don't "fix" these)

- Keyword lookup / `FindLocal` are linear scans: at ≤23 keywords and typical
  local counts, a hash or binary search costs more code than it saves time.
- `MLuaGCStep` performs a full collection: incremental GC isn't promised by the
  README and the safepoint full-collect is simple and bounded by tiny heaps.
- Pattern matching is byte-based (UTF-8-safe but classes/positions are bytes):
  codepoint-aware classes need Unicode tables that don't fit the footprint.
- `upper`/`lower` are ASCII-only: same reason.
- `return f(g())` / `return f(...)` (CALLM-form tails) are NOT tail calls; only
  plain `OP_CALL` returns are flipped to `OP_TAILCALL`. Correctness is identical,
  only frame reuse differs, and the flip-time check stays trivially safe.
- Parser-level caching of repeated global reads (`string.byte` in a loop):
  `_G` is mutable and a single-pass parser cannot prove safety. The user-side
  idiom is `local byte = string.byte`.
- Skipping the intern-table dedup for concat results: breaks the
  pointer-equality-is-value-equality string invariant. The concat path already
  hashes incrementally and reuses the dedup probe's insert slot.
- Cross-TU error-string deduplication (a central `extern const char` message
  table): measured on the linked CE image, LTO already merges identical
  literals across TUs and every message appears exactly once — the "×15 out
  of memory" grep counts are within-TU repeats every compiler merges. A dedup
  header would churn ~200 call sites for zero bytes.
- `MLUA_IDX_T U16` on the ti84ce port: 16-bit frame/proto fields save ~480 B
  of arena RAM but GROW the eZ80 image ~430 B (masking against the 24-bit
  native word, +52 B of it inside the RunVM hot loop). The knob exists for
  targets with cheap 16-bit loads; the measurement lives in `ports/ti84ce.h`.
- EvalTop register caching in RunVM: attempted-and-dropped per its pre-agreed
  criterion in the 2026-07 perf pass — after the locals/constants pointer
  caching and the compare fast paths landed, the projected gain fell under
  the 3% bar while the sync-point audit (every helper call, safepoint, yield,
  and error unwind) remained the riskiest change on the table.
- `MLUA_INT_BITS 16` (narrower runtime integer): collides with the portable
  bytecode format's fixed 32-bit integer constants (`BC_INT_SIZE 4`); a
  16-bit-int port could not load ordinary chunks deterministically.
- Whole-subsystem fences for UTF-8 / coroutine core / pattern engine
  (`MLUA_ENABLE_UTF8`-style): deferred, not refused — UTF-8 handling is woven
  through the lexer and string internals, and the per-library knobs already
  let a port drop the entire string library (patterns and format included),
  which captures most of the image win without invasive fencing. A dedicated
  pass with its own build matrix is the right vehicle. The same applies to an
  integer-only (float-free) build, the single biggest lever for a 6502-class
  port.
- Copying shrink-to-fit of proto buffers: the copy's transient peak (old and
  new buffer both live) is exactly wrong for the CE repl's 48 KB on-calc
  compiles. (Pass 6 trims IN PLACE instead -- `MLuaAllocShrinkTail` splits
  the slack off as a dead filler, no copy -- and repacks a finished function
  into one object only below `MLUA_PROTO_PACK_LIMIT`, which bounds that one
  copy; a port with a tiny heap can lower the limit.)
- Freestanding decimal float parsing is a final-ulp off on some literals
  (e.g. `0.25` parses one ulp high, so `0.5 + 0.25 ~= 0.75`): known,
  pre-existing divergence from reference Lua; an exact strtod needs big-int
  machinery that doesn't fit the footprint. Tests use exact binary fractions
  (`1/4`) instead of decimal literals where it matters.

- Per-site / per-constant inline caches for field access (pass 7): measured
  SLOWER than what replaced them. A string-key fast path in
  `MLuaTableGetSafe`/`SetSafe` (one `HashFind`, no generic dispatch) is 23%
  on field-heavy code (`bench/workloads/objects.lua`); a 32-entry cache in
  front of that probe cost 10% of it back -- the probe is already one hash
  load and one compare.
- Top-of-stack register caching (pass 7): deferred, not refused. It touches
  every one of the ~100 handlers (~144 stack accesses) and every slow path
  that reads the stack, the EvalTop-caching audit below at larger scale; it
  needs its own pass with a pre-agreed bar.
- A token-follow bitmap / "impossible sequence" syntax checks in the parser:
  errors are the cold path, the Pratt parser already reports them at the
  same token, and arithmetic token invariants cannot express nesting.
- Coarser line info: the map is already one entry per statement.
- Direct callee-register entry at OP_CALL (skipping RELOAD_FRAME's
  re-derivation): measured 2% on `fib`, under pass 4's 10%-per-row bar.
  fib's remaining ~2.3x is PushFrame/PopFrame bookkeeping vs Lua's register
  windows; a frame-window redesign is EvalTop-class risk and stays out.
- A MOD_SET sibling of ADD_SET (for `x = (x + y) % k` tails, the matrix
  fold): projects ~8% on one row for another opcode + always-compiled
  handler and more eZ80 bytes; below the bar.
- Per-instruction GC safepoint trimming (back-edge/call-only checks): the
  every-instruction check is a documented load-bearing invariant and every
  allocation site would need a fresh audit; not attempted. (The peek
  fusions of `MLUA_VM_PEEK_FUSION` run two instructions per dispatch, so they
  skip the one safepoint between the pair; none of their fused paths allocates
  except the numeric-for step's 32-bit int boxing, which merely defers a pending
  collection by one instruction.)

## Status (2026-11-25, pass 7: sealed libraries, error codes, magic numbers)

MEMORY PROMISE (fixed late in the pass): MicroLua must peak below Lua 5.5.
The pass-4 headroom pacing allowed (free heap)/4 of garbage per cycle, so
under the host's 16 MB arena string-churn programs peaked at ~4 MB where Lua
5.5's exact allocator peak is 120-1,250 KB (strbuild/strjoin/strscan/
binarytrees; objects and listops were also slightly above). The allowance is
now capped at `MLUA_GC_HEADROOM_MAX_PERCENT` (100) of live bytes -- the heap
grows to at most ~2x live, Lua's own default pause -- and every bench and
benchmarks-game workload peaks at 0.23-0.95x Lua's exact peak
(`tests/memory_promise.py`, suite `memory`). `bench/bench.py` now takes Lua's
peak from the exact allocator runner (the count-hook sample understated
Lua). Cost: string churn runs ~1.5x slower than uncapped (strjoin/strbuild/
strscan ~2.1x Lua, binarytrees +17%); geomean 1.46x Lua 5.5 unsealed, 1.38x
sealed. Each collection walks the heap four times and slides the live big
string down every cycle; the lever for winning that back without raising the
peak is a non-moving large-object space -- measured and NOT done: it would
recover only the compaction share (~half of strjoin's loss, ~a third of
strscan/strbuild's), needs free-list reuse whose fragmentation pushes the
peak up (strbuild already sits at 0.95x Lua), and the project's priority is
explicit: speed may suffer, memory stays below Lua. Do not raise
`MLUA_GC_HEADROOM_MAX_PERCENT` (or uncap pacing) for speed. Dead-run
skipping in compaction (`NextAfterDead`) is the part that landed: 3-5% on
binarytrees and small-object churn.

Measured on the host in same-run A/B against the start of the pass (this
machine runs the whole suite slower today: the unchanged pass-6 binary
measures 1.35x Lua 5.5 here vs 1.12x when pass 6 was recorded).
- Sealed libraries (`--seal`): `bench/workloads/mathlib.lua` 2.32x -> 0.84x
  Lua 5.5 (faster than Lua); suite geomean 1.46x unsealed -> 1.38x sealed
  (final build with capped GC pacing). Every interpreter
  suite also runs sealed (`interp_sealed_*`) with identical results.
- Int tag renumbered to all-ones (NaN type 15, 32-bit tag 7) so "both ints"
  is one AND: 3-9% on loop/sieve/fib/sort/mathlib.
- String-key field fast path: 21-23% on `objects.lua`, neutral elsewhere.
- Keyword perfect hash (magic 0x4895D, one multiply, <= 1 compare) +
  table-driven character classes: compile throughput +23% / +4%.
- `MLUA_ERROR_CODES`: release library cstrings 6.9 KB -> 2.8 KB (-4.2 KB).
- `src/MLuaVM.c` is built with `-mno-outline` (meson, own static library
  merged into libmicrolua.a): under `-Oz` the machine outliner moved shared
  instruction runs of hot handlers into OUTLINED_FUNCTION calls, and which
  ones changed with every edit to RunVM -- the first version of this pass
  measured listops +5% / matrix +3% slower than pass 6 for that reason
  alone. +1.1 KB VM object; final same-run A/B vs pass 6, unsealed: every
  workload faster (fib -14%, listops -11%, matrix -13%, objects -23%,
  mathlib -17%, loop -4%, the string ones -1-3%).
- Integer appends within capacity take a fast path in `MLuaTableSetSafe`
  (it was only in RunVM's SETTABLE_LL, so `t[i][j] = v` missed it). Keep
  such fast paths OUT of RunVM: inlining another copy into a handler
  shifted RunVM's register allocation and cost `loop` 9%.
- Bytecode v9: line deltas relative to LineDefined (-0.7%); stripped
  dumps (`-s`) -11% on the corpus and share identical function bodies.
- `MLUA_INT_MOD_POW2` (auto-on without a hardware divider), opt-in
  `MLUA_INT_MOD_MAGIC` (fastmod) and `MLUA_FAST_MATH` (lossy, bounded) --
  their target speed is unmeasured (no CE/M0 hardware here); on arm64 the
  pow2 test costs 12%, hence off by default there.
Pre-existing bug fixed: integral float constants (`2.0`) loaded from
bytecode as integers (test_string "dump keeps integral float constants").
The CE fixtures were regenerated as v9 (checksums verified on the host with
a `timer` shim). NOT verified: CE image size/CEmu, IRIX.

## Status (2026-11-24, pass 6: bytecode v8 -57%, compiled-code RAM -60%, 1.12x Lua 5.5)

Measured on the host against the start of the pass (pass 5's tree) and HEAD
(v7). Bytecode files: the 32-script corpus (bench workloads, interpreter and
smoke tests) is 0.432x its v7 size -- every bench workload's `.mlu` is now
~35-50% SMALLER than Lua 5.5's *stripped* `luac -s` output, with line info
kept. Retained heap for that whole corpus compiled from source: 377,048 B
(HEAD) -> 148,912 B (-60%); loaded from bytecode: 269,392 -> 150,528 B, and
126,088 B with `MLuaLoadBytecodeInPlace` (-53%). Startup heap 5,808 B, a
coroutine 632 B. Speed: bench geomean 1.12x Lua 5.5 (calls ~6% cheaper than
pass 5: fib 2.52x -> 2.37x in the same run); min-heap geomean over the 31
workloads unchanged (0.999x pass 5; its search is non-monotonic -- e.g.
knucleotide succeeds at 15.6 KB, below pass 5, yet fails in a window above).
arm64 `-Oz` text +4.6 KB (+4.9%; relaxation/packing in MLuaCode.c +3.3 KB);
a bytecode-only build with `MLUA_ENABLE_VERIFIER=0` is 6.2 KB smaller.

What changed: bytecode v8 (varint container, per-chunk string pool, section
sizes first, delta line maps identical in RAM and on disk); 1-byte short forms
for 12 instruction families + `CALL0`/`CALL1` (statement/expression calls fused
with their ADJUST, the frame's `Want` applied on return) via the post-compile
`MLuaRelaxCode` pass; one heap object per prototype (packed) and in-place
trimming of finished functions' buffers (`MLuaAllocShrinkTail`); execute in
place (`MLuaLoadBytecodeInPlace`); one value stack per thread (locals +
operands: zero-copy argument passing, no separate Locals buffer); the
opcode-profile name table (was read out of bounds) names short forms;
`make_appvar.py` replaces `convbin` for the CE fixtures (regenerated, ~half
size; their checksums verified on the host except MANDEL, which needs the CE
graphics library).

Pre-existing bug fixed (pinned by test_base "functions with more than 256
constants" and TestBytecode `RejectUnanchoredFarConstants`): every constant
index was cast to `U8`, so a function with more than 256 constants silently
loaded the WRONG constants (and a failed constant allocation became index
255). They now load through `LOADINT hi; LOADKX lo` (up to 32,768 per
function); loop/long-jump position constants still need an index below 256
and report "too many constants in function" otherwise.

Measured and NOT done this pass (see the research notes in
`bench/optimization/RESULTS.md`): an accumulator-register ISA rewrite (the
largest remaining speed lever, a parser/VM/verifier rewrite, overlaps the
EvalTop-caching rejection below); per-site inline caches for GETFIELD_K (the
benchmarks have no hot field access to show a gain); tail-call (`musttail`)
handler dispatch (compiler support unknown on the CE/IRIX toolchains);
hand-written per-target assembly cores and the CE's spare VRAM/OS-scratch
heap (no CE/IRIX toolchain or hardware here to verify); a 16-bit relative
dispatch table (saves ~1 KB on 64-bit hosts only). NOT verified: the CE image
size and CEmu autotests -- the repl gained ~4.6 KB of code and was near its
ceiling; re-measure with `tools/map_size.py` (the runner can drop the
verifier) -- and the IRIX/MIPS big-endian canaries.

## Status (2026-11-24, footprint pass 5: init heap -57%, min-heap -24%, 1.11x Lua 5.5)

Host measurements against the preceding working tree (clean `--buildtype=release`
builds, interleaved runs): a fresh state retains 5,880 B after a collection (was
13,760); the successful-heap-limit geomean over the 31 bench/memory/optimization
workloads fell 24% (most small programs 0.56–0.70x); retained cost per object:
empty table 92 -> 48 B, `{x=,y=}` 172 -> 88, 4-element array 156 -> 88, closure
93 -> 57, coroutine 2,349 -> 649 (Lua 5.5: 58/105/97/89/1,113). Speed geomean
0.92x of before (fib 0.76, loop 0.71, matrix 0.87, sort 0.90); vs Lua 5.5 the
bench geomean is 1.11x (was 1.41x measured at the start of the pass). arm64 `-Oz`
text +3.2 KB (+3.6%; `MLUA_VM_PEEK_FUSION=0` saves ~0.6 KB). Bytecode format
unchanged (v7).

What changed: 8-byte GC header (offset-based Lisp-2 forwarding; vector mode keeps
its gray link in the block prefix); tables without inline storage (40 B empty) with
derived capacities and full small hash parts (<= 8 slots fill completely);
GC-time trimming of settled array slack; growable main and coroutine stacks (much
higher default maxima: 4096/1024/1000 — limits, not reservations); `U32`
frame/proto counters on 64-bit; closure upvalue count taken from the proto; upvalue
`Next`/`Closed` union; exact-size library tables and light-function registry;
immediate hashing of short strings (no FNV per lookup); runtime peek fusion
(`LOADINT`+int op/compare-branch, numeric-for variable assignment,
return+`ADJUST`); inlined hot frame reload; `table.sort` int fast path.

Pre-existing bugs found and fixed (all pinned by tests): open upvalues of a running
coroutine were rebased through half-remapped chains during GC (corrupted upvalues
by heap timing) — `GC_OpenUpvaluesFollowMovingCoroutineLocals`; OOM in
NEWTABLE/APPEND/APPENDM/SETGLOBAL silently lost data (`done 546` instead of an
error) — `gc_pressure.py oom_constructor/oom_global_store`; numeric `for` loops
ending at the int limits never terminated — `test_operators` immediate-operand
suite; nested coroutine resumes could overflow the native stack (now `C stack
overflow`, `MLUA_MAX_CCALLS`); `coroutine.create` reported OOM as "function
expected"; `VARARG`/`ADJUST` pushed without a capacity check.

NOT verified in this pass (no toolchains on the host): the TI-84 CE image size /
CEmu autotests and the IRIX/MIPS big-endian canaries. The CE repl is near its RAM
ceiling — re-measure with `tools/map_size.py`; `MLUA_VM_PEEK_FUSION=0` is the
cheapest lever if it no longer fits. Known pre-existing divergence left as-is:
numeric `for` with non-integer bounds/steps truncates them through the integer
path (`for i = 1, 2.5` runs zero times).

## Status (2026-07-03, perf pass 4 landed: geomean 3.24x -> 1.37x vs Lua 5.5)

All build-variant suites are green: debug, freestanding release, generic32,
bytecode-only, true 32-bit (`cross/x86-multilib.ini`), the knob variants
(folding/fusion off, shift-xor hashing, 32-bit formatting, byte-wise Mem*,
locals-fusion + handlers off). The bytecode format gained GETLOCAL2 and
ADD_SET (parser-fused local pair reads / accumulator stores); older `.mlu`
chunks must be recompiled, and the CE SMOKE.8xv + benchmark fixtures were
regenerated. A port may compile the fused handlers out
(MLUA_VM_FUSED_LOCALS_OPS=0); MLuaUndump then rejects fused chunks
deterministically at load (tests/fused_ops_fence.py pins this).

Host bench (bench/bench.py vs Lua 5.5, -Oz build, algorithmic wins only):
geomean 1.37x from 3.24x. Wins: tableconcat 0.61x, sort 0.82x, strbuild
0.91x; near-parity: strjoin 1.07x, strscan 1.14x, loop 1.99x. Still above
2x: fib 2.33x (call-frame machinery), sieve 2.38x / matrix 2.12x (dispatch
density); the measured-and-rejected next steps are documented above. The
pass ladder: word-wise Mem* (3.23->2.01), no-clear alloc (->1.91),
headroom GC pacing (->1.46, min-heap column unchanged), int %-/ fast path
+ append arm (->1.42), fused-locals superinstructions (->1.37).

Four correctness bugs were found by the pass's new stress tests and fixed
with pinned regressions, all pre-existing: (1) the intern table could hand
out UN-INTERNED strings under transient OOM -- ('k'..i) ~= ('k'..i) --
via a shrink-path occupancy miscount plus a resize-failure bail
(GC_InternSurvivesResizeOOM); (2) a GC at a safepoint inside a RUNNING
coroutine wiped the heap: MLuaFirstObjOffset derived the carve boundary
from context-switched register sizes (now a creation-time constant,
MLuaState.CarveEnd); (3) the same window also collected the running
coroutine's own exec buffers (MarkRoots now roots them) and
MLuaThreadResume wrote thread state through raw pointers moved by the GC
(GC_CollectInsideRunningCoroutine); (4) INT_MIN % -1 trapped on x86 in
MLuaArith (now answers 0; test_operators pins the family). Debug builds
poison no-clear allocations with 0xAB so zero-fill reliance fails loudly.

CE images: repl 140,529 B (~137.2 KB), runner 108,497 B (~106 KB); both
launch and pass the checked-in Cesium autotests in CEmu. NOTE: the plain
autotest.json (direct Asm( launch) requires an OS <= 5.4 ROM -- OS 5.5+
refuses Asm( at any size, which is NOT a size-ceiling signal. All four CE
benchmarks re-verified in CEmu with exact checksums and land FASTER than
the previous recordings: bench_int 16.0s (was 19.9), bench_list 18.8s
(19.8), bench_str 5.2s (6.8), mandel compute 39.8s (52.7) + draw 1.3s
(1.7); platform/ti84ce/README.md carries the new table. The TI-BASIC
column was re-run the same day on the same ROM and came back identical
(161/121+5/20/11 s, checksums exact) -- the comparison baseline is stable. The CEmu wrapper
lives in platform/ti84ce/tools/ (runbench.py + *_run.json + fixtures/).
CE size/perf regressions are checked with `tools/map_size.py` against
.baselines-pass4/*.map.

The SGI IRIX 6.5 port (2026-07-07, `-Dport=irix-mips`, `platform/irix/`) is
verified on Indigo2 hardware (R4400, big-endian mips3/n32): full interpreter
+ smoke sweep, cross-endian bytecode both directions. Big-endian coverage
runs without the hardware via `cross/mips-be-qemu.ini`.
