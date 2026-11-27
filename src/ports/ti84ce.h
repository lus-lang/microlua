/*
 * TI-84 Plus CE (eZ80) MicroLua port preset.
 *
 * eZ80 as seen by ez80-clang: 24-bit int and pointers, 32-bit long,
 * double == float == IEEE binary32 (soft float), no alignment requirements.
 * The width-correct core types absorb the 24-bit int; the tagging path
 * stores 24-bit pointers in a 32-bit value word losslessly.
 */

#ifndef MLUA_PORT_TI84CE_H
#define MLUA_PORT_TI84CE_H

#define MLUA_PTR_SIZE 4  /* tagging representation (32-bit value word) */
#define MLUA_ALIGNMENT 8 /* allocator-enforced; frees low 3 bits for tags */

/* The eZ80 has no alignment requirements: byte-align the (8-byte) GC
 * header so no padding is ever inserted after it. Object addresses stay
 * 8-aligned via MLUA_ALIGNMENT; only the payload offset is affected. */
#define MLUA_GC_HEADER_ALIGN 1

/* Native double is binary32; narrow canonical binary64 bytecode on load. */
#define MLUA_FLOAT float
#define MLUA_FLOAT_BITS 32

/* Stack maxima (main thread) and initial coroutine capacities, sized for a
 * Lua heap of a few tens of KB inside ~60 KB of RAM. Every stack is a heap
 * buffer that grows on demand up to these maxima. */
#define MLUA_DEFAULT_STACK_SIZE 128
#define MLUA_DEFAULT_ARGS_SIZE 32
#define MLUA_DEFAULT_FRAMES_SIZE 48
#define MLUA_THREAD_EVAL_SIZE 32
#define MLUA_THREAD_LOCALS_SIZE 32
#define MLUA_THREAD_ARGS_SIZE 16
#define MLUA_THREAD_FRAMES_SIZE 12
#define MLUA_DEFAULT_GC_THRESHOLD_PERCENT 60

/* The OS grants ~4 KB of C stack; bound parser recursion well inside it. */
#define MLUA_PARSE_MAX_DEPTH 32

/* Backtracking is ordinary code input too: keep both its C-stack depth and
 * total search work suitable for the calculator's watchdog-scale runtime. */
#define MLUA_PATTERN_MAX_STEPS 50000U

/* ~12 trace lines fit the 10-line home screen; the frame cap is 48, so deep
 * traces truncate rather than reserving 2 KB of scarce BSS. */
#define MLUA_STACKTRACE_BUF_SIZE 512

/* Bound source lines and PCs to 16 bits: calculator sources are short, and
 * functions exceeding 64 KB of code cannot fit RAM. In-memory line-map
 * pairs use varints; LineDefined still uses this type directly. */
#define MLUA_LINE_T U16

/* MLUA_IDX_T deliberately stays at the default (Size) here. U16 would take
 * frames from 24 to 14 bytes (~480 B of arena), but measured on ez80-clang
 * it GROWS the image by ~430 B - 16-bit fields need masking against the
 * eZ80's 24-bit native word - including +52 B inside the RunVM hot loop.
 * Image bytes are scarcer than heap bytes on this device. */

/* No way to store or send a dumped chunk from the calculator, and the full
 * build only barely fits user RAM - drop the bytecode serializer. */
#define MLUA_ENABLE_DUMP 0

/* Same footprint reasoning for the string.pack format engine: the
 * calculator has no byte-oriented I/O to pack for. */
#define MLUA_ENABLE_PACK 0

/* Dropping the pack engine bought the image room for computed-goto
 * dispatch, which is worth more per byte here: the eZ80 pays heavily for
 * the switch's bounds check + jump on every instruction. */
#define MLUA_VM_COMPUTED_GOTO 1

/* Word-wise Mem* stays off: UPtr is 32-bit but the eZ80 ALU is 24-bit, so
 * the word loads/stores lower to slower multi-byte sequences while adding
 * ~0.2-0.4 KB of image. The byte loops (or a future LDIR implementation
 * via MLUA_PORT_MEMFUNCS) are the right shape for this machine. */
#define MLUA_MEM_WORDWISE 0

/* Keep the classic live-growth-only GC pacing: with a few tens of KB of
 * heap the headroom term would only widen transient peaks that this
 * device cannot afford, for collections that are already cheap at this
 * scale. Revisit with CEmu timings if bench_str ever shows GC dominance. */
#define MLUA_GC_HEADROOM_DIV 0

/* The %-and-/ inline fast path costs ~264 B inside RunVM on eZ80 -- too
 * dear at ~350 B of launch headroom, and DIV/MOD are library calls here
 * anyway so the win is only MLuaArith's dispatch overhead. Revisit with
 * CEmu bench_int timings if headroom ever frees up. */
#define MLUA_VM_INT_DIVMOD_FASTPATH 0
/* no hardware divider: % by a power of two masks instead (MLuaI32Mod) */
#define MLUA_INT_MOD_POW2 1

/* Locals-fusion EMISSION off: ~640 B of parser code for fused output
 * that on-calc-typed sources rarely amortize. The GETLOCAL2/ADD_SET
 * HANDLERS stay compiled (v7 contract: PC-compiled fused chunks run
 * on-calc); at ~530 B of RunVM the repl image still launches -- verified
 * via the checked-in Cesium autotest at 140,529 B. Note the plain
 * autotest.json (direct Asm( launch) needs an OS <= 5.4 ROM; on 5.5+
 * the OS refuses Asm( at ANY size, which is not a ceiling signal. */
#define MLUA_PARSE_FUSE_LOCALS 0

/* MLUA_TABLE_NUM_ARRAYS is NOT set here: the typed-array code measures
 * ~2.8 KB of eZ80 image, which fits the runner target (its makefile opts
 * in) but would leave the full repl build under 1.3 KB of launch headroom.
 * A heap of a few tens of KB cannot afford a 16-byte box per stored float,
 * so the runner - where large precompiled workloads actually run - takes
 * the trade; the repl keeps the image bytes. */

/* The on-calc compiler drops parse-time integer constant folding: it costs
 * ~1 KB of eZ80 image and calculator-typed sources rarely contain foldable
 * constant expressions. Compare-branch fusion stays ON - loops dominate
 * calculator workloads and the fused opcodes win at run time. Bytecode
 * compiled on-calc stays valid v6 either way. (The runner has no compiler,
 * so this knob costs it nothing.) */
#define MLUA_PARSE_FOLD_INT 0

/* Floats are binary32 (~7 digits): nothing on this port can produce an
 * integer needing more than 32 bits of formatting, and 64-bit divide is
 * an eZ80 library call. Emit digits through 32-bit arithmetic. */
#define MLUA_FORMAT_INT64 0

/* Math backend: the MLuaCore.h defaults follow MLUA_FLOAT_BITS, so this
 * port automatically gets the f-suffixed builtins (sinf, powf, ...). */

#endif /* MLUA_PORT_TI84CE_H */
