/*
 * MicroLua - MLuaAlloc.h
 * Bump-pointer heap allocator
 */

#ifndef MLUA_ALLOC_H
#define MLUA_ALLOC_H

#include "MLuaCore.h"
#include "MLuaValue.h"

/* ========================================================================== */
/* Heap State                                                                 */
/* ========================================================================== */

/* MLuaState and MLuaGCRef forward typedefs come from MLuaValue.h (above). */

/* Allocator function types for vector-state mode */
typedef void *(*MLuaAllocFunc)(MLuaState *L, void *ctx, Size size);
typedef void (*MLuaFreeFunc)(MLuaState *L, void *ctx, void *ptr);

/*
 * Initialize with a constrained memory buffer (fixed heap).
 * The caller provides the memory; MicroLua manages it.
 *
 * @param memory  Pointer to contiguous memory block
 * @param size    Size of the memory block in bytes
 * @return        Pointer to initialized state, or NULL on failure
 */
MLuaState *MLuaNewConstrainedState(void *memory, Size size);

/*
 * Initialize with custom allocator functions (vector-state mode).
 * Uses provided allocator for all memory operations.
 *
 * @param ctx       User context passed to allocator functions
 * @param allocFn   Function to allocate memory; returned pointers must be
 *                  aligned to MLUA_ALIGNMENT (ordinary malloc satisfies this)
 * @param freeFn    Function to free memory
 * @return          Pointer to initialized state, or NULL on failure
 */
MLuaState *MLuaNewVectorState(void *ctx, MLuaAllocFunc allocFn,
                              MLuaFreeFunc freeFn);

/* Destroy a runtime state. Constrained states remain caller-owned. Vector
 * states release every allocation when a free function was supplied; with a
 * NULL free function the allocator continues to own its backing arena. */
void MLuaFreeState(MLuaState *L);

/*
 * Legacy alias for constrained state initialization.
 */
#define MLuaStateInit(mem, sz) MLuaNewConstrainedState((mem), (sz))

/*
 * Get amount of memory currently in use.
 */
Size MLuaMemoryUsed(MLuaState *L);

/*
 * Get peak live heap usage since state creation.
 */
Size MLuaMemoryPeak(MLuaState *L);

/*
 * Get amount of free memory remaining.
 */
Size MLuaMemoryFree(MLuaState *L);

/*
 * Get total heap size.
 */
Size MLuaMemoryTotal(MLuaState *L);

#define MLUA_MEMORY_TYPE_SLOTS 16

typedef struct {
  Size HeapUsed;
  Size HeapPeak;
  Size HeapTotal;
  Size HeapBaseline;
  Size AllocCount;
  Size AllocRequestedBytes;
  Size AllocAlignedBytes;
  Size ObjectCount[MLUA_MEMORY_TYPE_SLOTS];
  Size ObjectBytes[MLUA_MEMORY_TYPE_SLOTS];
  Size ExecReservedBytes;
  Size StringTableBytes;
  Size LightFuncBytes;
  Size StringPayloadBytes;
  Size TableArrayBytes;
  Size TableHashBytes;
  Size TableInlineArrayBytes;
  Size TableInlineHashBytes;
  Size TableExternalArrayBytes;
  Size TableExternalHashBytes;
  Size TableInlineArrayCount;
  Size TableInlineHashCount;
  Size ProtoCodeBytes;
  Size ProtoConstantsBytes;
  Size ProtoProtosBytes;
  Size ProtoUpvaluesBytes;
  Size ProtoLineMapBytes;
} MLuaMemoryStats;

/*
 * Collect a diagnostic memory snapshot. Object counts and bytes describe the
 * currently live heap. Allocation counters are non-zero only in builds
 * compiled with MLUA_MEMORY_DIAGNOSTICS.
 */
void MLuaGetMemoryStats(MLuaState *L, MLuaMemoryStats *out);

/* ========================================================================== */
/* Allocation Interface                                                       */
/* ========================================================================== */

/*
 * Allocate memory from the heap (bump-pointer allocation).
 * Returns 8-byte aligned pointer, or NULL if out of memory.
 * May trigger garbage collection if needed.
 *
 * @param L     Runtime state
 * @param size  Number of bytes to allocate
 * @return      Aligned pointer to allocated memory, or NULL
 */
void *MLuaAlloc(MLuaState *L, Size size);

/*
 * MLuaAlloc without the zero fill. For payloads the caller fully
 * initializes before anything can read them (string bytes, grown buffers
 * that copy-then-fill): skipping the MemSet removes an O(size) pass per
 * allocation. Contract: the caller must overwrite every byte the GC or any
 * reader can reach; only the alignment padding tail may stay garbage (the
 * heap walk reads headers, never padding).
 */
void *MLuaAllocNC(MLuaState *L, Size size);

/* Short-lived internal workspace can checkpoint and rewind the constrained
 * bump heap.  Vector mode supplies the equivalent once its block tracker is
 * active.  No live allocation may be made between the checkpoint and rewind. */
Size MLuaAllocCheckpoint(MLuaState *L);
void MLuaAllocRewind(MLuaState *L, Size checkpoint);

/* Release one short-lived raw allocation immediately in vector mode. */
void MLuaAllocRelease(MLuaState *L, void *payload);

/*
 * Allocate a GC-managed object with header.
 * The returned pointer points to the header, not the data.
 *
 * @param L         Runtime state
 * @param objType   OBJTYPE_* constant
 * @param dataSize  Size of object data (excluding header)
 * @return          Pointer to MLuaGCHeader, or NULL
 */
MLuaGCHeader *MLuaAllocObject(MLuaState *L, U8 objType, Size dataSize);

/*
 * MLuaAllocObject without the payload zero fill (the header is still fully
 * written). Same caller contract as MLuaAllocNC.
 */
MLuaGCHeader *MLuaAllocObjectNC(MLuaState *L, U8 objType, Size dataSize);

/*
 * Get header from object data pointer.
 */
#define MLUA_OBJHEADER(data)                                                   \
  ((MLuaGCHeader *)((U8 *)(data) - sizeof(MLuaGCHeader)))

/*
 * Get object size (including header).
 */
Size MLuaObjectSize(MLuaGCHeader *header);

/*
 * Offset of the first GC object in a constrained heap (after the state
 * struct and the carved-out execution arrays). The GC heap walk starts here.
 */
Size MLuaFirstObjOffset(MLuaState *L);

/*
 * Compute the next collection threshold from current live/retained usage.
 */
Size MLuaNextGCThreshold(MLuaState *L, Size used);

/* Vector-mode sweep hook used by the non-moving collector. */
void MLuaVectorSweep(MLuaState *L);

/* ========================================================================== */
/* Call Frames & Execution Contexts                                           */
/* ========================================================================== */

/*
 * One Lua call frame. The VM dispatch loop is frame-iterative: Lua-to-Lua
 * calls push frames instead of recursing in C, which is what allows a
 * coroutine to suspend at arbitrary depth and resume later.
 *
 * PC is stored as a byte OFFSET into the proto's code (never a pointer) and
 * Func as a GC-managed value, so suspended frames survive heap compaction.
 */
typedef struct MLuaFrame {
  MLuaValue Func;     /* The Lua closure being executed */
  MLuaIdx PC;         /* Saved bytecode offset: resume point / return point */
  MLuaIdx LocalsBase; /* This frame's base in the Locals array */
  MLuaIdx EvalBase;   /* EvalStack height at entry; results land here */
  MLuaIdx ArgsBase;   /* This frame's argument window start in Args */
  MLuaIdx ArgsCount;  /* Argument count (drives OP_VARARG / MLuaGetArg) */
} MLuaFrame;

/* Frame fields must be able to index every arena slot and code offset; the
 * emitter and loader enforce the code bound, these enforce the arenas'. */
MLUA_STATIC_ASSERT(MLUA_DEFAULT_STACK_SIZE <= MLUA_IDX_MAX &&
                       MLUA_DEFAULT_ARGS_SIZE <= MLUA_IDX_MAX &&
                       MLUA_DEFAULT_FRAMES_SIZE <= MLUA_IDX_MAX &&
                       MLUA_THREAD_EVAL_SIZE <= MLUA_IDX_MAX &&
                       MLUA_THREAD_LOCALS_SIZE <= MLUA_IDX_MAX &&
                       MLUA_THREAD_ARGS_SIZE <= MLUA_IDX_MAX &&
                       MLUA_THREAD_FRAMES_SIZE <= MLUA_IDX_MAX,
                   "arena sizes must fit MLuaIdx (MLUA_IDX_T too narrow)");

/*
 * A full execution context: everything that distinguishes one thread of
 * execution from another. The main thread's context lives in
 * MLuaState.MainCtx while a coroutine runs; each coroutine owns one.
 */
typedef struct MLuaExecCtx {
  MLuaValue *EvalStack;
  Size EvalStackSize;
  Size EvalTop;

  MLuaValue *Locals;
  Size LocalsSize;
  Size LocalsBase;
  Size LocalsTop;

  MLuaValue *Args;
  Size ArgsSize;
  Size ArgsBase;
  Size ArgsTop;
  Size ArgsCount;

  MLuaFrame *Frames;
  Size FrameCap;
  Size FrameTop;

  struct MLuaUpvalue *OpenUpvalues;
} MLuaExecCtx;

/* ========================================================================== */
/* MLuaState Structure                                                        */
/* ========================================================================== */
/*
 * The runtime state structure. Allocated at the start of the heap.
 */

struct MLuaState {
  /* Memory Management */
  U8 *HeapBase;  /* Constrained base; vector allocation-list head */
  Size HeapSize; /* Constrained capacity; vector retained native bytes */
  Size HeapTop;  /* Constrained bump offset; vector live native bytes */
  Size HeapPeak; /* Highest HeapTop reached since state creation */
  Size CarveEnd; /* End/size of the carved region (state struct + main's
                  * exec arrays) = offset of the first heap OBJECT.
                  * Fixed at creation: the GC heap walks must not derive
                  * it from the Eval/Locals/Args/Frames sizes in L, which
                  * a running coroutine's LoadCtx swaps out. */
#ifdef MLUA_MEMORY_DIAGNOSTICS
  Size AllocCount;
  Size AllocRequestedBytes;
  Size AllocAlignedBytes;
#endif

  /* Custom Allocator (vector mode) */
  void *AllocCtx;          /* User context for allocator */
  MLuaAllocFunc AllocFunc; /* Custom allocator (NULL = constrained) */
  MLuaFreeFunc FreeFunc;   /* Custom free function */

  /* GC State */
  U8 GCPhase;                  /* Current GC phase */
  U8 GCEnabled;                /* Is GC enabled? */
  Bool GCPending;              /* Threshold crossed: collect at the next VM
                                  safepoint (allocations never move objects
                                  out from under running C code) */
  Size GCThreshold;            /* Trigger GC when HeapTop exceeds this */
  MLuaGCHeader *GCGrayHead;    /* Gray list head during the mark phase,
                                  threaded through header Forward fields */
  struct MLuaGCRef *GCRefHead; /* Head of C-side GCRef list */
  U32 GCCycleCount;            /* Completed collections; lets callers detect
                                  that a GC ran across a call boundary */

  /* Expression/Operand Stack */
  MLuaValue *EvalStack; /* Evaluation stack base */
  Size EvalStackSize;   /* Evaluation stack capacity */
  Size EvalTop;         /* Current evaluation stack top index */

  /* Locals Array (per-frame local variables) */
  MLuaValue *Locals; /* Locals array base */
  Size LocalsSize;   /* Locals array capacity */
  Size LocalsBase;   /* Current frame's base index in Locals */
  Size LocalsTop;    /* First free slot above the current frame; new frames
                        (including C-boundary calls like pcall/require) start
                        here, and the GC marks Locals[0..LocalsTop) */

  /* Arguments Array: stacked per-frame windows. The current frame's window
     is [ArgsBase, ArgsBase+ArgsCount); ArgsTop is the first free slot. */
  MLuaValue *Args; /* Arguments array base */
  Size ArgsSize;   /* Arguments array capacity */
  Size ArgsBase;   /* Current frame's window start */
  Size ArgsTop;    /* First free slot above all live windows */
  Size ArgsCount;  /* Current frame's argument count */

  /* Number of values the most recent call (OP_CALL/OP_CALLM/OP_VARARG-all)
     left on the EvalStack. Consumed by OP_ADJUST, OP_CALLM, OP_APPENDM and
     OP_GLOOP_STEP. */
  Size LastCallResults;

  /* Call Frames (frame-iterative dispatch; also drives stack traces) */
  MLuaFrame *Frames; /* Frame array (fixed allocation at state init) */
  Size FrameCap;     /* Capacity */
  Size FrameTop;     /* Current depth */

  /* C-boundary bookkeeping */
  Size CCallDepth; /* Nested MLuaCall entries (yield-across-C detection) */
  Bool YieldFlag;  /* Set by MLuaThreadYield; consumed by the dispatch loop */
  Bool InCCall;    /* Inside a light C function (selects GetTop semantics) */

  /* Upvalues */
  struct MLuaUpvalue *OpenUpvalues; /* List of open upvalues */

  /* String Table (for interning) */
  MLuaValue *StringTable; /* Array of string values */
  Size StringTableCap;    /* Table capacity */
  Size StringTableCount;  /* Number of entries */

  /* Globals */
  MLuaValue Registry; /* Registry table */
  MLuaValue Globals;  /* Global environment (_G) */

  /* Light C Functions */
  void **LightFuncs;   /* Array of registered C function pointers */
  Size LightFuncCount; /* Number of registered light functions */
  Size LightFuncCap;   /* Capacity of light function array */

  /* I/O Callbacks */
  void (*OutputFunc)(MLuaState *, int kind, const char *msg, Size len);
  MLuaValue (*RequireFunc)(MLuaState *, const char *modname);

  /* Coroutine Tracking */
  struct MLuaThread *CurrentThread; /* Running coroutine, NULL for main */
  MLuaExecCtx MainCtx; /* Main thread's saved context while a coroutine runs.
                          Only meaningful when CurrentThread != NULL. */

  /* Error Handling */
  void (*Panic)(MLuaState *); /* Panic handler */
  const char *ErrorMsg;       /* Last error message */
  Size ErrorLine;             /* Line number of last error (0 if unknown) */
  const char *StackTrace;     /* Stacktrace string (set on error) */
};

/* Output kinds for OutputFunc */
#define MLUA_OUTPUT_PRINT 0  /* User print() */
#define MLUA_OUTPUT_ERROR 1  /* Error messages */
#define MLUA_OUTPUT_SYSTEM 2 /* System messages */

/* ========================================================================== */
/* GC Reference API                                                           */
/* ========================================================================== */

/*
 * Push a GC reference onto the reflist.
 * The reference keeps the value alive and is updated if the GC moves it.
 *
 * @param L    Runtime state
 * @param ref  Caller-allocated GCRef structure
 * @param val  Value to track
 */
void MLuaPushGCRef(MLuaState *L, MLuaGCRef *ref, MLuaValue val);

/*
 * Pop a GC reference from the reflist.
 *
 * @param L    Runtime state
 * @param ref  The same GCRef passed to MLuaPushGCRef
 */
void MLuaPopGCRef(MLuaState *L, MLuaGCRef *ref);

#endif /* MLUA_ALLOC_H */
