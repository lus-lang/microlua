# MicroLua port configuration

Every knob below is `#ifndef`-guarded, so a port sets it by defining it before
the core sees `MLuaConfig.h`. Select a port with a Meson option — `-Dport=`
`generic64` | `generic32` | `cortex-m` | `riscv32` | `ti84ce` (built-in presets
in this directory), or `-Dport_header=path/to/board.h` — or define
`MLUA_PORT_HEADER` directly. A port header is a plain C header of `#define`s.

## Representation and types

| Knob | Default | What it does |
|---|---|---|
| `MLUA_PORT_HEADER` | *(unset)* | Header `#include`d first by `MLuaConfig.h`; where a board sets its knobs. |
| `MLUA_PTR_SIZE` | `8` if `__LP64__`/`_WIN64` else `4` | Value **representation selector**, not a byte size: `8` → 64-bit NaN-boxing, else → 3-bit alignment tagging (heap floats, boxed integers). |
| `MLUA_ALIGNMENT` | `8` | Heap-object alignment. Must be ≥ 8 on the tagging path (the low 3 bits are the tag). |
| `MLUA_GC_HEADER_ALIGN` | `MLUA_ALIGNMENT` | Alignment of the per-object GC header (two 32-bit words: heap-offset GC link plus packed flags/span, 8 bytes on every target). Object addresses/spans always align to `MLUA_ALIGNMENT`; one object spans at most 2^24 alignment units (128 MiB at 8) and a constrained heap at most 4 GiB. |
| `MLUA_ALIGNAS(n)` | `__attribute__((aligned(n)))` (GCC/Clang) | Alignment attribute for static arenas and the GC header. |
| `MLUA_HAVE_WIDTH_TYPES` | *(unset)* | Define it and typedef `U8`..`I64` yourself if the compiler lacks the `__UINT32_TYPE__` family. |
| `MLUA_USE_STDINT` | *(unset)* | Fallback: derive `U8`..`I32` from the freestanding `<stdint.h>` instead of compiler width macros. |
| `MLUA_FLOAT` | `double` | The float subtype (tagging path's heap number and conversions). Set to `float` for a single-precision runtime. |
| `MLUA_FLOAT_BITS` | `64` | Bit width of `MLUA_FLOAT`. `< 64` enables binary64↔`MLUA_FLOAT` conversion at the bytecode boundary (numbers are always binary64 on disk). Only `32` is implemented. |
| `MLUA_ENABLE_COMPILER` | `1` | `0` drops the lexer/parser; the runtime then loads bytecode only. Wired from Meson `-Dcompiler`. |
| `MLUA_ENABLE_DUMP` | `1` | `0` drops the bytecode serializer (`MLuaDumpFunction`, `string.dump`) for ports with no way to store or transmit dumped chunks. Loading bytecode (`MLuaUndump`) is unaffected. |
| `MLUA_ENABLE_PACK` | `1` | `0` drops `string.pack`/`packsize`/`unpack` (the binary format engine) for ports with no byte-oriented I/O to speak of; worth several KB of image on small targets. |
| `MLUA_VM_COMPUTED_GOTO` | `0` | `1` dispatches through a GNU-C label table (one indirect jump per instruction, no bounds check). Needs GCC/Clang; costs ~1–2 KB of table + dispatch tails, so size-constrained ports should measure before opting in. |
| `MLUA_MEM_WORDWISE` | `1` on GCC/Clang, else `0` | Word-at-a-time bodies in `MemCpy`/`MemMove`/`MemSet` (pointer-width blocks when src/dst are co-aligned). Big on string/GC-heavy hosts; opt out where the native word is narrower than `UPtr` (the eZ80 pays ~0.2–0.4 KB of image for slower code). |
| `MLUA_PORT_MEMFUNCS` | `0` | `1` suppresses the portable `MemCpy`/`MemMove`/`MemSet` definitions so the port links its own (e.g. an eZ80 `LDIR` implementation) — same pattern as the `Math*` hooks. |
| `MLUA_PARSE_FUSE_LOCALS` | `1` | Parse-time fusion of adjacent local reads (`GETLOCAL2`) and `x = x + expr` accumulator stores (`ADD_SET`). Emission-only; ~640 B of parser code. The TI-84 CE turns emission off. |
| `MLUA_VM_FUSED_LOCALS_OPS` | `1` | Compiles the `GETLOCAL2`/`ADD_SET` handlers (~530 B in the dispatch loop). With `0`, `MLuaUndump` rejects chunks containing those opcodes deterministically at load — recompile them with `MLUA_PARSE_FUSE_LOCALS=0`. |
| `MLUA_VM_PEEK_FUSION` | `1` | Dynamic superinstructions: `LOADINT k` executes a following int `+ - * %` or compare-branch against the immediate; numeric-for steps assign the loop variable directly; returns absorb the caller's `ADJUST`. Bytecode and semantics unchanged; ~600 bytes of dispatch-loop code on arm64. `0` compiles the peeks out for image size. |
| `MLUA_VM_INT_DIVMOD_FASTPATH` | `1` | Inline int-int fast path in the `%`/`/` VM handlers (ADD/SUB/MUL always have one). ~10–15% on modulo-heavy loops for a couple hundred bytes inside the dispatch loop; identical semantics off (same `MLuaArith` slow path). The TI-84 CE opts out for image headroom. |
| `MLUA_PROFILE_OPS` | `0` | `1` counts every dispatched opcode; `MLuaDumpOpProfile` reports the counts through the output callback. Diagnostic builds only. |

## Arenas and GC (default constrained state)

| Knob | Default | What it does |
|---|---|---|
| `MLUA_DEFAULT_STACK_SIZE` | `4096` | Operand share of each thread's value stack (locals and operands share ONE buffer; its maximum is `STACK_SIZE + LOCALS_SIZE` slots). Every stack is a heap buffer that starts small and doubles on demand, so the maxima cost nothing until a program runs that deep. |
| `MLUA_DEFAULT_LOCALS_SIZE` | `MLUA_DEFAULT_STACK_SIZE` | Locals share of the value stack (see above). |
| `MLUA_DEFAULT_ARGS_SIZE` | `1024` | Maximum call-argument window slots. |
| `MLUA_DEFAULT_FRAMES_SIZE` | `1000` | Maximum call-frame depth (Lua-to-Lua calls never recurse in C). |
| `MLUA_MAIN_EVAL_SIZE` / `_LOCALS_SIZE` / `_ARGS_SIZE` / `_FRAMES_SIZE` | `32` / `32` / `16` / `8` | Main thread's initial capacities (the value stack starts at EVAL + LOCALS slots). |
| `MLUA_THREAD_EVAL_SIZE` / `_LOCALS_SIZE` / `_ARGS_SIZE` / `_FRAMES_SIZE` | `16` / `16` / `8` / `4` | Each coroutine's initial capacities (value stack: EVAL + LOCALS slots; a parked coroutine costs a few hundred bytes). |
| `MLUA_THREAD_EVAL_MAX` / `_LOCALS_MAX` / `_ARGS_MAX` / `_FRAMES_MAX` | the `MLUA_DEFAULT_*` maxima | Coroutine stack maxima. |
| `MLUA_MAX_CCALLS` | `200` (`MLUA_DEFAULT_FRAMES_SIZE` if smaller; `40` under AddressSanitizer) | Nesting bound for C-boundary calls (pcall, library callbacks, coroutine resumes), each of which nests the interpreter on the native stack. Exceeding it raises `C stack overflow`. Lower it on targets with a small C stack. |
| `MLUA_DEFAULT_GC_THRESHOLD_PERCENT` | `75` | Heap-fill percent that triggers a collection. |
| `MLUA_GC_HEADROOM_DIV` | `4` | Headroom-proportional pacing: the per-cycle garbage allowance is at least free-heap/DIV on top of the live-growth percentage. Collapses accumulator-loop collection counts in roomy heaps; degenerates to the classic formula in tight ones. `0` compiles the term out (the TI-84 CE keeps its exact historical pacing). |
| `MLUA_PARSE_MAX_DEPTH` | `256` | Parser recursion bound (C-stack depth, roughly one `ParseExpr` frame per level). Lower it on targets with a small C stack. |
| `MLUA_UNDUMP_MAX_DEPTH` | `MLUA_PARSE_MAX_DEPTH` | Maximum nested prototype depth accepted by the bytecode loader. The TI-84 CE inherits its parser limit of 32. |
| `MLUA_PATTERN_MAX_DEPTH` | `MLUA_PARSE_MAX_DEPTH` | Native recursion bound for one Lua-pattern match attempt. Exhaustion raises `pattern too complex`. |
| `MLUA_PATTERN_MAX_STEPS` | `1000000` | Whole-operation Lua-pattern work budget, shared across backtracking and candidate start positions. The TI-84 CE uses 50,000. |
| `MLUA_STACKTRACE_BUF_SIZE` | `2048` | Static BSS buffer the runtime-error stack trace is built into. Writes are clamped and the result is always NUL-terminated, so smaller buffers just truncate deep traces (one frame line runs ~20–40 bytes). |
| `MLUA_STRING_TABLE_INITIAL_SIZE` | `64` | Initial intern-table capacity in slots (one `MLuaValue` each); also the floor the post-GC shrink pass rehashes down to. Power of two. |
| `MLUA_ENABLE_LINEINFO` | `1` | `0` drops the per-function PC→line map: protos lose the map fields (~80 B minimum per function), errors report no line number, traces print `?`. The bytecode format is unchanged (the section is written empty and skipped on load). |
| `MLUA_LINE_T` | `U32` | Bounds source lines and PCs and stores `LineDefined` (at most 32 bits: the map's deltas are 32-bit wrapping zigzag). Map pairs are delta-coded varints, the same bytes in RAM and in bytecode. Emit saturates at the type's max, keeping the map prefix for oversized functions; the loader rejects maps past it. |
| `MLUA_ENABLE_VERIFIER` | `1` | `0` drops the bytecode verifier (~6 KB): chunks are TRUSTED and malformed bytecode is undefined behavior. Only for firmware whose chunks come from the same toolchain (integrity-checked by the embedder); the container format is still validated. Requires `MLUA_ENABLE_COMPILER 0` (the compiler uses the verifier's stack-depth pass). |
| `MLUA_ERROR_CODES` | `0` | `1` compiles every core error message (`MLUA_E(code, "text")`, table in `src/MLuaErrors.h`) as `"E<code>"`: ~4.2 KB less library on arm64. Error values and REPL output read `E<code>` unless the embedder installs `MLuaSetErrorText` (the REPL does). Messages raised from Lua are unaffected. `tools/check_error_codes.py` (guard suite) keeps sites and table in step. The internal C tests compare message text and are not run in this mode. |
| `MLUA_FAST_MATH` | `0` | LOSSY: `math.sqrt`/`exp`/`log` become binary32 bit-trick approximations (`src/library/MLuaFastMath.h`; relative error <= 5e-6 / 3e-6 / 2e-7, pinned by TestCore) for cores whose float math is software. Exact results such as `sqrt(81) == 9` are no longer guaranteed, so `test_math` does not hold under it. Slower than a hardware FPU. Unmeasured on the CE. |
| `MLUA_INT_MOD_POW2` | auto | Integer `%` by a power of two masks instead of dividing (C-truncated result unchanged). On by default only where there is no hardware divider (`__ez80__`, ARM without `__ARM_FEATURE_IDIV`, RISC-V without `__riscv_div`; the ti84ce preset sets it): with a divider the extra test costs ~12% on a `%`-bound loop (arm64). |
| `MLUA_INT_MOD_MAGIC` | `0` | Integer `%` by other divisors through a per-state cached multiplier (Lemire/Kaser/Kurz "fastmod": two 32x32->64 multiplies, one 64-bit division per new divisor). Exact (TestVM sweeps random and edge pairs). Off everywhere: it cannot beat a hardware divider, and on divider-less cores the multiplies are library calls too -- measure on the target first. |
| `MLUA_LEX_CLASS_TABLE` | `1` | Lexer character classes from a 128-byte table instead of range compares (~4% compile throughput on the host; keyword lookup is a perfect hash regardless). `0` keeps the compares. |
| `MLUA_GC_HEADROOM_MAX_PERCENT` | `100` | Caps the headroom pacing term (`MLUA_GC_HEADROOM_DIV`) at this percentage of live bytes (at least `MLUA_GC_HEADROOM_MIN`), so a roomy arena grows to at most ~2x live before collecting (Lua's default pause) instead of toward the arena size. Keeps every bench workload below Lua 5.5's exact peak (`tests/memory_promise.py`). `0` removes the cap: string churn runs ~1.5x faster but peaks near a quarter of the arena. |
| `MLUA_GC_HEADROOM_MIN` | `MLUA_GC_GROWTH_FLOOR` | Smallest capped headroom allowance. Raising it amortizes per-collection fixed cost for tiny live sets but lifts small programs' peaks (32 KB put `listops` above Lua). |
| `MLUA_PROTO_PACK_LIMIT` | `4096` | Largest compiled function (code + constants + descriptors + line map, bytes) repacked into a single heap object at the end of compilation. The repack copies once, so this bounds that transient on small heaps; larger functions keep separate, trimmed buffers. Loaded bytecode is always packed. |
| `MLUA_IDX_T` | `U32` on 64-bit, else `Size` | Type of call-frame fields (saved PC, arena bases, arg count) and prototype counters. The emitter rejects functions whose bytecode would exceed `MLUA_IDX_MAX` ("function too large"), the loader rejects oversized section counts, and static asserts keep the arena sizes in range. `U16` shrinks every frame and prototype on small ports. |
| `MLUA_TABLE_NUM_ARRAYS` | `0` | `1` (32-bit tagging path only; forced off under NaN-boxing) stores a float-seeded table array part as raw `MLUA_FLOAT` elements instead of value slots pointing at heap boxes — a several-fold cut in retained bytes per element. Reads materialize values through the canonical number constructor (integral values return as plain integers, matching dump/undump canonicalization; non-integral reads allocate, so two reads of one slot are distinct box identities). Unrepresentable stores demote the array to generic slots once, in place. A memory-capacity lever, not a speed one. |

## Numeric limits and math backend (in `MLuaCore.h` / `MLuaValue.h`)

| Knob | Default | What it does |
|---|---|---|
| `MLUA_INT_MAX` / `MLUA_INT_MIN` | I32 range | Integer subtype bounds (integers are 32-bit on every target). |
| `MLUA_INLINE_INT_MAX` / `MLUA_INLINE_INT_MIN` | I32 (NaN-box) / ±2²⁸ (tagging) | Largest value stored inline before spilling to an `OBJTYPE_INT` box. |
| `MLUA_MAXINTEGER` / `MLUA_MININTEGER` | I32 range | `math.maxinteger` / `math.mininteger`. |
| `MLUA_PI` | `3.14159265358979323846` | `math.pi`. |
| `MathSin`, `MathCos`, `MathPow`, … | `__builtin_*`, following `MLUA_FLOAT_BITS` | Math backend. Binary32 runtimes default to the `f`-suffixed builtins (`__builtin_sinf`, …); each hook can still be overridden individually. |

## Worked example — 24-bit `int` / 32-bit `double` / narrow pointer

For a target where `int` is 24-bit, `double` is 32-bit, and pointers fit in 32
bits (e.g. an eZ80-class device — `ti84ce.h` is the real preset for one), the
port header is small — the width-correct types handle the odd `int`, and the
tagging path stores the pointer in a 32-bit value word:

```c
#ifndef MLUA_PORT_EZ80_H
#define MLUA_PORT_EZ80_H

#define MLUA_PTR_SIZE 4      /* tagging representation (32-bit value word) */
#define MLUA_FLOAT float     /* native double is only 32-bit */
#define MLUA_FLOAT_BITS 32   /* narrow the canonical binary64 bytecode on load */

/* Shrink the arenas to fit tight RAM. */
#define MLUA_DEFAULT_STACK_SIZE 128
#define MLUA_DEFAULT_ARGS_SIZE 32
#define MLUA_DEFAULT_FRAMES_SIZE 32

/* Math backend: nothing to do - MLUA_FLOAT_BITS == 32 makes the defaults
 * resolve to the f-suffixed builtins (__builtin_sinf, ...). */

#endif
```

With the width types derived from the compiler (`U32` = `__UINT32_TYPE__`),
nothing else in the core needs touching. Compile-time asserts reject a header
that is internally inconsistent (e.g. NaN-boxing requested on a 32-bit word).

## Verifying a port

Configure a build-dir per target and run `meson test`; the validation matrix is:

```sh
meson setup builddir                                        # host, NaN-boxing
meson setup build-g32   -Dport=generic32                    # tagging representation
meson setup build-m32   --cross-file cross/x86-multilib.ini # true 32-bit word
meson setup build-f32   -Dport=generic32 \
    -Dc_args="-DMLUA_FLOAT=float -DMLUA_FLOAT_BITS=32"       # single precision
meson test -C <dir>                                         # (float: --suite bytecode)
```

Narrow-config knobs get their own full-suite runs (a knob nobody tests rots);
note the multilib cross file's `-m32` must be repeated when overriding `c_args`:

```sh
meson setup build-g32-line16 -Dport=generic32 -Dc_args=-DMLUA_LINE_T=U16
meson setup build-line0      -Dc_args=-DMLUA_ENABLE_LINEINFO=0
meson setup build-m32-hdr    --cross-file cross/x86-multilib.ini \
    -Dc_args="-m32 -DMLUA_GC_HEADER_ALIGN=4" -Dc_link_args=-m32  # packed header
```

The `guard` suite additionally compiles the core under `avr-gcc` (16-bit `int`,
32-bit `double`), a 32-bit `riscv` toolchain, and `ez80-clang` (24-bit `int`
and pointers, with the `ti84ce.h` preset) when present, and links a minimal
freestanding embedder. The full interpreter suite is not expected to
pass under `-DMLUA_FLOAT=float`, since some tests assume binary64 range.
