/*
 * MicroLua - MLuaConfig.h
 * Central port/build configuration.
 */

#ifndef MLUA_CONFIG_H
#define MLUA_CONFIG_H

#ifdef MLUA_PORT_HEADER
#include MLUA_PORT_HEADER
#endif

#ifndef MLUA_ENABLE_COMPILER
#define MLUA_ENABLE_COMPILER 1
#endif

/* Bytecode serialization (MLuaDumpFunction, string.dump). Ports with no way
 * to store or transmit dumped chunks can set this to 0 to drop the
 * serializer; deserialization (MLuaUndump) is unaffected. */
#ifndef MLUA_ENABLE_DUMP
#define MLUA_ENABLE_DUMP 1
#endif

/* Binary (de)serialization helpers string.pack/packsize/unpack. Ports with
 * no byte-oriented I/O to speak of can set this to 0 to drop the format
 * engine from the image. */
#ifndef MLUA_ENABLE_PACK
#define MLUA_ENABLE_PACK 1
#endif

/* Opcode-frequency profiling: the VM counts every dispatched opcode and
 * MLuaDumpOpProfile reports the nonzero counts through the installed output
 * callback. Diagnostic tooling for interpreter performance work; off by
 * default (the counter adds a memory write to every dispatch). */
#ifndef MLUA_PROFILE_OPS
#define MLUA_PROFILE_OPS 0
#endif

/* C-stack buffer ceiling for print. The format macros remain public for
 * source compatibility with existing port headers, but Lua-visible
 * string.format now measures and builds exact-size output and does not use
 * either limit. */
#ifndef MLUA_PRINT_BUF_SIZE
#define MLUA_PRINT_BUF_SIZE 4096
#endif
#ifndef MLUA_FORMAT_BUF_SIZE
#define MLUA_FORMAT_BUF_SIZE 4096
#endif
#ifndef MLUA_FORMAT_MAX_ARGS
#define MLUA_FORMAT_MAX_ARGS 32
#endif

/* Native-stack and work bounds for code-origin inputs.  The bytecode loader
 * follows the source parser's nesting limit by default so a precompiled chunk
 * cannot consume more C stack than the source form it replaces. */
#ifndef MLUA_PARSE_MAX_DEPTH
#define MLUA_PARSE_MAX_DEPTH 256
#endif
/* Largest finished function (code + constants + descriptors + line map,
 * in bytes) the compiler repacks into a single heap object. Packing copies
 * the parts once, so this bounds that transient copy on small heaps. */
#ifndef MLUA_PROTO_PACK_LIMIT
#define MLUA_PROTO_PACK_LIMIT 4096
#endif

/* MLUA_ENABLE_VERIFIER 0 drops the bytecode verifier (instruction, operand
 * and stack-flow checks, ~5 KB of code): loaded chunks are then TRUSTED and
 * malformed bytecode is undefined behavior -- only for firmware whose
 * chunks come from the same toolchain (integrity-checked by the embedder).
 * The container format is still validated. The compiler uses the verifier
 * to compute stack depths, so this requires MLUA_ENABLE_COMPILER 0. */
#ifndef MLUA_ENABLE_VERIFIER
#define MLUA_ENABLE_VERIFIER 1
#endif
#if !MLUA_ENABLE_VERIFIER && MLUA_ENABLE_COMPILER
#error "MLUA_ENABLE_VERIFIER 0 requires MLUA_ENABLE_COMPILER 0"
#endif

/* MLUA_LEX_CLASS_TABLE 1 classifies source bytes through a 128-byte table
 * (one load) instead of range compares; 0 keeps the compares (smaller). */
#ifndef MLUA_LEX_CLASS_TABLE
#define MLUA_LEX_CLASS_TABLE 1
#endif

#ifndef MLUA_UNDUMP_MAX_DEPTH
#define MLUA_UNDUMP_MAX_DEPTH MLUA_PARSE_MAX_DEPTH
#endif
#ifndef MLUA_PATTERN_MAX_DEPTH
#define MLUA_PATTERN_MAX_DEPTH MLUA_PARSE_MAX_DEPTH
#endif
#ifndef MLUA_PATTERN_MAX_STEPS
#define MLUA_PATTERN_MAX_STEPS 1000000U
#endif

/* Parse-time integer constant folding (60*60*24, -5, ...). Pure emitter
 * feature with exact runtime-identical semantics; the knob exists for
 * ports whose image cannot afford the folding code. */
#ifndef MLUA_PARSE_FOLD_INT
#define MLUA_PARSE_FOLD_INT 1
#endif

/* Parse-time fusion of compare+branch pairs (a < b in if/while/repeat
 * conditions) into the OP_JMPF_* opcodes. The VM handlers are always
 * compiled - any v6 runtime runs any v6 bytecode - so this knob only
 * trades the emitter's code size against fused output on ports whose
 * image cannot afford it. */
#ifndef MLUA_PARSE_FUSE_COMPARE
#define MLUA_PARSE_FUSE_COMPARE 1
#endif

/* Parse-time fusion of adjacent local reads (GETLOCAL2) and accumulator
 * stores (ADD_SET, the ADD;SETLOCAL tail of `x = x + expr`). Cuts 2-3
 * dispatches from the hottest loop shapes. Emission-only knob; whether
 * the HANDLERS exist is MLUA_VM_FUSED_LOCALS_OPS below. */
#ifndef MLUA_PARSE_FUSE_LOCALS
#define MLUA_PARSE_FUSE_LOCALS 1
#endif

/* Compile the GETLOCAL2/ADD_SET handlers themselves. Default on: any v7
 * runtime then runs any v7 chunk. An image-tight port may set 0 to drop
 * the handlers (and usually MLUA_PARSE_FUSE_LOCALS with them); chunks
 * that CONTAIN the fused opcodes are then rejected deterministically at
 * load by MLuaUndump, never at run time. */
#ifndef MLUA_VM_FUSED_LOCALS_OPS
#define MLUA_VM_FUSED_LOCALS_OPS 1
#endif

#ifndef MLUA_PTR_SIZE
#if defined(__LP64__) || defined(_WIN64)
#define MLUA_PTR_SIZE 8
#else
#define MLUA_PTR_SIZE 4
#endif
#endif

/* Computed-goto dispatch (GNU C labels-as-values). Replaces the dispatch
 * switch with a 256-entry label table: one indirect jump per instruction
 * instead of a bounds-checked jump table, typically 10-20% on dispatch-bound
 * code, for ~1-2 KB of label table + duplicated dispatch tails. Default ON
 * for GCC/Clang 64-bit hosts (they have the image room); size-constrained
 * 32-bit ports choose per port header (the TI-84 CE opts in, having traded
 * the pack engine for it). */
#ifndef MLUA_VM_COMPUTED_GOTO
#if (defined(__GNUC__) || defined(__clang__)) && MLUA_PTR_SIZE == 8
#define MLUA_VM_COMPUTED_GOTO 1
#else
#define MLUA_VM_COMPUTED_GOTO 0
#endif
#endif

/* Word-at-a-time bodies in MemCpy/MemMove/MemSet. The byte loops move one
 * byte per iteration, which dominates string/GC-heavy workloads on hosts;
 * the word paths copy pointer-width blocks when source and destination are
 * co-aligned. Needs GNU C for the may_alias word type (all supported
 * toolchains). Ports whose native word is narrower than UPtr should opt
 * out: on the eZ80 (24-bit ALU, 32-bit UPtr) the word ops lower to slower
 * multi-byte sequences and cost ~0.2-0.4 KB of image. */
#ifndef MLUA_MEM_WORDWISE
#if defined(__GNUC__) || defined(__clang__)
#define MLUA_MEM_WORDWISE 1
#else
#define MLUA_MEM_WORDWISE 0
#endif
#endif

/* A port can define MLUA_PORT_MEMFUNCS to 1 and link its own
 * MemCpy/MemMove/MemSet (e.g. an eZ80 LDIR implementation), suppressing the
 * portable definitions in MLuaCore.c -- same pattern as the Math* hooks. */
#ifndef MLUA_PORT_MEMFUNCS
#define MLUA_PORT_MEMFUNCS 0
#endif

/* Inline int-int fast path for the % and / VM handlers (mirrors the one
 * ADD/SUB/MUL always have). Worth ~10-15% on modulo-heavy loops; costs a
 * couple hundred bytes inside the dispatch loop, so image-tight ports can
 * compile it out -- semantics are identical either way (the slow path is
 * the same MLuaArith). */
#ifndef MLUA_VM_INT_DIVMOD_FASTPATH
#define MLUA_VM_INT_DIVMOD_FASTPATH 1
#endif

/* Integer % by a power of two without dividing (MLuaI32Mod). On by default
 * only for cores without a hardware divider; the result is identical. */
#ifndef MLUA_INT_MOD_POW2
#if defined(__ez80__) || defined(__EZ80__) ||                                 \
    (defined(__arm__) && !defined(__ARM_FEATURE_IDIV)) ||                     \
    (defined(__riscv) && !defined(__riscv_div))
#define MLUA_INT_MOD_POW2 1
#else
#define MLUA_INT_MOD_POW2 0
#endif
#endif

/* Integer % by any other divisor without dividing: the remainder comes from
 * two 32x32->64 multiplies by a per-state cached magic number (Lemire,
 * Kaser & Kurz, "Faster Remainder by Direct Computation", 2019); a new
 * divisor costs one 64-bit division to derive its magic. Off by default:
 * with a hardware divider it cannot win, and on divider-less cores the two
 * multiplies are library calls as well -- measure on the target first. */
#ifndef MLUA_INT_MOD_MAGIC
#define MLUA_INT_MOD_MAGIC 0
#endif

/* LOSSY opt-in: math.sqrt/exp/log become bounded approximations
 * (MLuaFastMath.h: relative error <= 5e-6) built from binary32 bit tricks,
 * for cores whose float math is software. Exact results (sqrt(81) == 9)
 * are no longer guaranteed. */
#ifndef MLUA_FAST_MATH
#define MLUA_FAST_MATH 0
#endif

/* MLUA_ERROR_CODES 1 compiles every core error message as a short code
 * ("E<n>", table in MLuaErrors.h) instead of its text: about 4 KB less
 * image. pcall/error values and REPL output read "E<n>" unless the
 * embedder installs MLuaSetErrorText (the REPL does, from MLuaErrors.h).
 * Messages raised from Lua (error("...")) are unaffected. */
#ifndef MLUA_ERROR_CODES
#define MLUA_ERROR_CODES 0
#endif

/* Dynamic superinstructions: a few handlers peek at the opcode that
 * follows and, for the compiler's common pairs, execute it in the same
 * dispatch (LOADINT k + int arithmetic/compare-branch, numeric-for steps
 * that assign the loop variable, returns into ADJUST). Bytecode and
 * semantics are unchanged -- only the dispatch count drops. 0 compiles the
 * peeks out for image size. */
#ifndef MLUA_VM_PEEK_FUSION
#define MLUA_VM_PEEK_FUSION 1
#endif

#ifndef MLUA_ALIGNMENT
#define MLUA_ALIGNMENT 8
#endif

/* Alignment of the per-object GC header (two 32-bit words, 8 bytes on
 * every target; see MLuaValue.h). Object ADDRESSES and spans always align
 * to MLUA_ALIGNMENT -- the tagging path stores its 3 tag bits in the
 * pointer's low bits and needs that. This knob only sets where the payload
 * starts (at sizeof(MLuaGCHeader)): ports with byte-aligned loads may set
 * 1 (the TI-84 CE does); a value above 8 pads the header. */
#ifndef MLUA_GC_HEADER_ALIGN
#define MLUA_GC_HEADER_ALIGN MLUA_ALIGNMENT
#endif

/* Floating-point subtype. Defaults to C `double` (IEEE binary64). A target
 * whose `double` is not 64-bit, or that wants a smaller float, can override
 * MLUA_FLOAT (e.g. `float`) and MLUA_FLOAT_BITS (e.g. 32) in its port header;
 * MLUA_FLOAT_BITS drives the width-agnostic bytecode number conversion. This
 * only affects the 32-bit tagging path's heap number; the 64-bit NaN-boxing
 * path always stores raw binary64. */
#ifndef MLUA_FLOAT
#define MLUA_FLOAT double
#endif
#ifndef MLUA_FLOAT_BITS
#define MLUA_FLOAT_BITS 64
#endif

/* Typed numeric table array parts (32-bit tagging path only; ignored under
 * NaN-boxing, which never heap-allocates numbers). When 1, a table whose
 * FIRST array store is a heap float switches its array part to raw
 * MLUA_FLOAT elements: ~4 bytes retained per element instead of a slot plus
 * a heap box. Reads materialize values through the engine's canonical
 * number constructor (integral values come back as plain integers, exactly
 * as dump/undump already canonicalizes them; non-integral reads allocate a
 * fresh box, so two reads of one slot are distinct box identities - float
 * boxes were already identity-keyed in tables). Storing anything a float
 * cannot hold exactly demotes the array to generic slots, once, in place.
 * A memory-capacity feature for tiny-RAM ports, not a speed feature. */
#ifndef MLUA_TABLE_NUM_ARRAYS
#define MLUA_TABLE_NUM_ARRAYS 0
#endif
#if MLUA_PTR_SIZE == 8
#undef MLUA_TABLE_NUM_ARRAYS
#define MLUA_TABLE_NUM_ARRAYS 0
#endif

/* Maximum stack capacities. Stacks start small (MLUA_MAIN_*_SIZE below)
 * and grow on demand, so these cost nothing until a program actually runs
 * that deep: they are limits, not reservations. */
#ifndef MLUA_DEFAULT_STACK_SIZE
#define MLUA_DEFAULT_STACK_SIZE 4096
#endif

/* Locals arena size, historically welded to the eval-stack size. Separate
 * so RAM-floor ports can shrink one without the other (each slot is one
 * MLuaValue). */
#ifndef MLUA_DEFAULT_LOCALS_SIZE
#define MLUA_DEFAULT_LOCALS_SIZE MLUA_DEFAULT_STACK_SIZE
#endif

/* Smallest heap a state may be created in, and the arena/bookkeeping slack
 * demanded beyond sizeof(MLuaState). The defaults match the historical
 * hard-coded floor; sub-8 KB targets (NES-class WRAM) lower both together
 * with the arena sizes above. */
#ifndef MLUA_MIN_HEAP_SIZE
#define MLUA_MIN_HEAP_SIZE 4096
#endif
#ifndef MLUA_MIN_HEAP_SLACK
#define MLUA_MIN_HEAP_SLACK 2048
#endif

/* GC pacing floors. GROWTH_FLOOR is the smallest allocation budget granted
 * between collections when the heap has room; RESERVE_MIN/MAX clamp the
 * safepoint reserve (see MLuaNextGCThreshold). The defaults assume tens of
 * KB of heap - an 8 KB port lowers GROWTH_FLOOR or every cycle's budget is
 * half its RAM. */
#ifndef MLUA_GC_GROWTH_FLOOR
#define MLUA_GC_GROWTH_FLOOR 4096
#endif
#ifndef MLUA_GC_RESERVE_MIN
#define MLUA_GC_RESERVE_MIN 512
#endif
#ifndef MLUA_GC_RESERVE_MAX
#define MLUA_GC_RESERVE_MAX 8192
#endif

/* Headroom-proportional GC pacing: the garbage allowance per cycle is at
 * least (free heap) / MLUA_GC_HEADROOM_DIV in addition to the live-growth
 * percentage above. In a roomy heap (host default 16 MB) this collapses
 * accumulator loops from thousands of full mark-compacts to a handful --
 * compaction cost scales with LIVE bytes, so letting garbage pile up in
 * space nobody else can use is strictly cheaper. In a tight heap the term
 * degenerates below the live-growth allowance and pacing is bit-identical
 * to the classic formula. 0 disables the term entirely (compiles out;
 * ports with tens-of-KB heaps keep their exact historical pacing). */
#ifndef MLUA_GC_HEADROOM_DIV
#define MLUA_GC_HEADROOM_DIV 4
#endif
/* ...capped at MLUA_GC_HEADROOM_MAX_PERCENT of live bytes, so a roomy arena
 * never lets the heap grow past 2x live (Lua's own default pause) just
 * because the space exists. Uncapped (0), the 16 MB host heap let
 * string-churn programs peak at ~4 MB where Lua 5.5 peaks at 120-340 KB;
 * at 100 every bench and benchmarks-game workload peaks below Lua 5.5's
 * exact allocator peak (tests/memory_promise.py pins it), for 10-30% more
 * time on the string-churn workloads than uncapped. */
#ifndef MLUA_GC_HEADROOM_MAX_PERCENT
#define MLUA_GC_HEADROOM_MAX_PERCENT 100
#endif
#ifndef MLUA_GC_HEADROOM_MIN
#define MLUA_GC_HEADROOM_MIN MLUA_GC_GROWTH_FLOOR
#endif

#ifndef MLUA_DEFAULT_ARGS_SIZE
#define MLUA_DEFAULT_ARGS_SIZE 1024
#endif

/* Lua-to-Lua calls never recurse in C, so frame depth only costs heap */
#ifndef MLUA_DEFAULT_FRAMES_SIZE
#define MLUA_DEFAULT_FRAMES_SIZE 1000
#endif

/* Native recursion bound: nested C-boundary calls (pcall, library
 * callbacks, coroutine resumes) each consume a RunVM C frame, and
 * coroutines are cheap enough on the heap that nesting them could exhaust
 * the native stack first. Ports with small C stacks lower this. */
#ifndef MLUA_MAX_CCALLS
#if defined(__SANITIZE_ADDRESS__)
#define MLUA_ASAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define MLUA_ASAN_BUILD 1
#endif
#endif
#ifdef MLUA_ASAN_BUILD
#define MLUA_MAX_CCALLS 40 /* sanitizer frames are many times larger */
#elif MLUA_DEFAULT_FRAMES_SIZE < 200
/* Small-stack ports: keep the nesting their frame limit always implied */
#define MLUA_MAX_CCALLS MLUA_DEFAULT_FRAMES_SIZE
#else
#define MLUA_MAX_CCALLS 200
#endif
#endif

/* The main thread's stacks start at these capacities and double on demand
 * up to MLUA_DEFAULT_STACK_SIZE (+ _LOCALS_SIZE: one shared value stack,
 * see MLUA_STACK_SLOTS_MAX) / _ARGS_SIZE / _FRAMES_SIZE, which are
 * therefore maxima, not reservations. */
#ifndef MLUA_MAIN_EVAL_SIZE
#define MLUA_MAIN_EVAL_SIZE 32
#endif

#ifndef MLUA_MAIN_LOCALS_SIZE
#define MLUA_MAIN_LOCALS_SIZE 32
#endif

#ifndef MLUA_MAIN_ARGS_SIZE
#define MLUA_MAIN_ARGS_SIZE 16
#endif

#ifndef MLUA_MAIN_FRAMES_SIZE
#define MLUA_MAIN_FRAMES_SIZE 8
#endif

/* Coroutine stacks start at these capacities and double on demand up to
 * the matching MLUA_THREAD_*_MAX (by default the main thread's arenas), so
 * a parked coroutine costs a few hundred bytes while a deep one still gets
 * the main thread's limits. */
#ifndef MLUA_THREAD_EVAL_SIZE
#define MLUA_THREAD_EVAL_SIZE 16
#endif

#ifndef MLUA_THREAD_LOCALS_SIZE
#define MLUA_THREAD_LOCALS_SIZE 16
#endif

#ifndef MLUA_THREAD_ARGS_SIZE
#define MLUA_THREAD_ARGS_SIZE 8
#endif

#ifndef MLUA_THREAD_FRAMES_SIZE
#define MLUA_THREAD_FRAMES_SIZE 4
#endif

#ifndef MLUA_THREAD_EVAL_MAX
#define MLUA_THREAD_EVAL_MAX MLUA_DEFAULT_STACK_SIZE
#endif

#ifndef MLUA_THREAD_LOCALS_MAX
#define MLUA_THREAD_LOCALS_MAX MLUA_DEFAULT_LOCALS_SIZE
#endif

#ifndef MLUA_THREAD_ARGS_MAX
#define MLUA_THREAD_ARGS_MAX MLUA_DEFAULT_ARGS_SIZE
#endif

/* Each thread's locals and operands share ONE value stack: a frame is
 * [function][locals][operands], so a Lua call's arguments already sit in
 * the callee's first local slots (no copy). The EVAL and LOCALS knobs above
 * size the two shares of it; their sums are what is allocated / allowed. */
#define MLUA_STACK_SLOTS_MAX (MLUA_DEFAULT_STACK_SIZE + MLUA_DEFAULT_LOCALS_SIZE)
#define MLUA_MAIN_STACK_SLOTS (MLUA_MAIN_EVAL_SIZE + MLUA_MAIN_LOCALS_SIZE)
#define MLUA_THREAD_STACK_SLOTS                                                \
  (MLUA_THREAD_EVAL_SIZE + MLUA_THREAD_LOCALS_SIZE)
#define MLUA_THREAD_STACK_SLOTS_MAX                                            \
  (MLUA_THREAD_EVAL_MAX + MLUA_THREAD_LOCALS_MAX)

#ifndef MLUA_THREAD_FRAMES_MAX
#define MLUA_THREAD_FRAMES_MAX MLUA_DEFAULT_FRAMES_SIZE
#endif

#ifndef MLUA_DEFAULT_GC_THRESHOLD_PERCENT
#define MLUA_DEFAULT_GC_THRESHOLD_PERCENT 75
#endif

/* Per-library image knobs: each stdlib can be dropped wholesale from the
 * build (source body and registration both compile away). The base
 * library stays unconditional - assert/pcall/tostring/pairs are the
 * language floor. Dropping the string library also drops the pattern
 * engine and string.format; dropping the coroutine LIBRARY removes the
 * Lua-visible API while the core coroutine machinery (MLuaThread) stays
 * for embedders that drive it from C. */
#ifndef MLUA_ENABLE_MATHLIB
#define MLUA_ENABLE_MATHLIB 1
#endif
#ifndef MLUA_ENABLE_STRINGLIB
#define MLUA_ENABLE_STRINGLIB 1
#endif
#ifndef MLUA_ENABLE_TABLELIB
#define MLUA_ENABLE_TABLELIB 1
#endif
#ifndef MLUA_ENABLE_COROLIB
#define MLUA_ENABLE_COROLIB 1
#endif

/* Integer width of the number-FORMATTING digit emitters (MLuaIntToStr and
 * string.format's %d/%u/%x paths). The default I64 renders any integral
 * binary64 exactly; targets whose runtime int is 32-bit and whose float
 * cannot hold more than ~7 digits anyway (binary32 ports, 8/16-bit cores
 * where 64-bit division is a library call) can set 0 to emit through
 * 32-bit arithmetic. Number PARSING (MLuaStrToInt) keeps I64 either way -
 * literal-range decisions need it. */
#ifndef MLUA_FORMAT_INT64
#define MLUA_FORMAT_INT64 1
#endif

/* Multiply-free hashing. The default string hash is FNV-1a (one 32-bit
 * multiply per byte) and table keys mix with a Knuth multiplicative
 * constant - fine wherever 32-bit multiply is a single instruction, a
 * called routine per byte on the eZ80 and any 8/16-bit core. When 1, both
 * switch to shift-xor mixes (PUC Lua's own string hash shape). Hashes are
 * never serialized (the bytecode loader re-interns from bytes), so this
 * changes distribution only, never compatibility. */
#ifndef MLUA_HASH_SHIFT_XOR
#define MLUA_HASH_SHIFT_XOR 0
#endif

/* Static buffer for the stack trace built on runtime errors. The builder
 * clamps every write to the buffer and NUL-terminates, so a smaller buffer
 * just truncates deep traces (one frame line runs ~20-40 bytes). Permanent
 * BSS, so RAM-tight ports may want far less than the default. */
#ifndef MLUA_STACKTRACE_BUF_SIZE
#define MLUA_STACKTRACE_BUF_SIZE 2048
#endif

/* Index/counter type for call frames and function prototypes (MLuaIdx).
 * Frame fields (saved PC, arena bases, argument count) and proto counters
 * (code/constant/upvalue/proto/line-map sizes) are bounded by the arena
 * sizes and by MLUA_IDX_MAX: the emitter rejects functions whose bytecode
 * would outgrow it ("function too large") and the bytecode loader rejects
 * chunks whose section counts exceed it. Ports whose arenas and functions
 * fit 16 bits can set U16 to shrink every frame and prototype. */
#ifndef MLUA_IDX_T
#if MLUA_PTR_SIZE == 8
#define MLUA_IDX_T U32 /* 64-bit hosts: halves every frame/proto counter */
#else
#define MLUA_IDX_T Size
#endif
#endif
#define MLUA_IDX_MAX ((Size)(MLUA_IDX_T)-1)

/* Line-number debug info.
 *
 * MLUA_ENABLE_LINEINFO 0 drops the per-function PC->line map entirely:
 * protos lose the map fields, the parser stops recording lines, and the
 * loader skips the (still present) line-map section of bytecode chunks.
 * Runtime errors then report no line number and stack traces print `?`.
 *
 * MLUA_LINE_T bounds line-map PCs/lines and stores LineDefined (at most
 * U32). Map pairs are delta-coded varints, identical in RAM and in
 * bytecode; emit saturates at MLUA_LINE_MAX, so functions whose code or
 * line numbers outgrow a narrow type keep the map prefix and report the
 * last recorded line beyond it, and the loader rejects maps past it. */
#ifndef MLUA_ENABLE_LINEINFO
#define MLUA_ENABLE_LINEINFO 1
#endif
#ifndef MLUA_LINE_T
/* U32 everywhere: the serialized format is U32, and the line map's 32-bit
 * wrapping zigzag deltas need MLUA_LINE_MAX <= 0xFFFFFFFF */
#define MLUA_LINE_T U32
#endif
#define MLUA_LINE_MAX ((Size)(MLUA_LINE_T)-1)

#ifndef MLUA_ALIGNAS
#if defined(__GNUC__) || defined(__clang__)
#define MLUA_ALIGNAS(n) __attribute__((aligned(n)))
#elif defined(_MSC_VER)
#define MLUA_ALIGNAS(n) __declspec(align(n))
#else
#define MLUA_ALIGNAS(n)
#endif
#endif

#endif /* MLUA_CONFIG_H */
