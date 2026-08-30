/*
 * MicroLua - MLuaAlloc.c
 * Bump-pointer heap allocator implementation
 */

#include "MLuaAlloc.h"
#include "MLuaCode.h"
#include "MLuaGC.h"
#include "MLuaString.h"
#include "MLuaTable.h"

/* Vector states keep allocator-owned objects in individually reclaimable
 * blocks.  The prefix is outside the GC object span, so the public object
 * representation and constrained-heap walker stay unchanged. */
typedef struct MLuaVectorBlock {
  struct MLuaVectorBlock *Next;
  Size Capacity;
  Bool InUse;
} MLuaVectorBlock;

#define VECTOR_PREFIX_SIZE ALIGN_UP(sizeof(MLuaVectorBlock), MLUA_ALIGNMENT)

static Bool AlignSize(Size value, Size *out) {
  if (!MLuaSizeAdd(value, MLUA_ALIGNMENT - 1, out)) {
    return FALSE;
  }
  *out &= ~((Size)MLUA_ALIGNMENT - 1);
  return TRUE;
}

static MLuaVectorBlock *VectorHead(MLuaState *L) {
  return (MLuaVectorBlock *)L->HeapBase;
}

static void VectorSetHead(MLuaState *L, MLuaVectorBlock *head) {
  L->HeapBase = (U8 *)head;
}

static void *VectorPayload(MLuaVectorBlock *block) {
  return (U8 *)block + VECTOR_PREFIX_SIZE;
}

static Size VectorBlockBytes(MLuaVectorBlock *block) {
  return VECTOR_PREFIX_SIZE + block->Capacity;
}

/* ========================================================================== */
/* State Initialization                                                       */
/* ========================================================================== */

Size MLuaNextGCThreshold(MLuaState *L, Size used) {
  Size growth;
  Size threshold;
  Size reserve;
  Size ceiling;

  if (!MLuaSizeMul(used, MLUA_DEFAULT_GC_THRESHOLD_PERCENT, &growth)) {
    growth = (Size)-1;
  } else {
    growth /= 100;
  }

  if (growth < MLUA_GC_GROWTH_FLOOR) {
    growth = MLUA_GC_GROWTH_FLOOR;
  }

  /* Vector states have no fixed heap wall. Pace collections from live native
   * bytes and saturate cleanly at the address-space limit. */
  if (L->AllocFunc) {
    if (!MLuaSizeAdd(used, growth, &threshold)) {
      return (Size)-1;
    }
    return threshold;
  }

  /*
   * Keep an allocation reserve below the heap wall. Allocations never
   * collect (safepoint model), so the collection must be REQUESTED while
   * the current instruction's allocations can still succeed from the
   * remaining space; a threshold at HeapSize would only fail the very
   * operation that crossed it, with the heap full of collectable garbage.
   */
  reserve = L->HeapSize / 8;
  if (reserve < MLUA_GC_RESERVE_MIN) {
    reserve = MLUA_GC_RESERVE_MIN;
  }
  if (reserve > MLUA_GC_RESERVE_MAX) {
    reserve = MLUA_GC_RESERVE_MAX;
  }
  ceiling = L->HeapSize - reserve;

#if MLUA_GC_HEADROOM_DIV
  /* Headroom term (see MLuaConfig.h): with lots of free heap, allow more
   * garbage per cycle -- compaction cost scales with live bytes, not
   * garbage, so fewer collections do strictly less total work. Tight
   * heaps take the classic live-growth allowance above unchanged. */
  if (L->HeapSize > used &&
      growth < (L->HeapSize - used) / MLUA_GC_HEADROOM_DIV) {
    growth = (L->HeapSize - used) / MLUA_GC_HEADROOM_DIV;
  }
#endif
  threshold = used + growth;
  if (threshold > ceiling) {
    threshold = ceiling;
  }
  if (threshold <= used) {
    /* Live data already sits above the ceiling: the reserve cannot be
     * kept. Hand out half of whatever room remains before the next
     * collection so consecutive collections amortize geometrically; a
     * fixed small batch here means a full mark-compact every few
     * allocations for as long as the heap stays this full. */
    Size batch = (L->HeapSize - used) / 2;
    if (batch < 256) {
      batch = 256;
    }
    threshold = used + batch;
  }
  return threshold;
}

/* Common initialization logic */
static void InitStateCommon(MLuaState *L, Size heapSize) {
  Size i;
  UNUSED(heapSize);

  /* Initialize GC */
  L->GCEnabled = TRUE;
  L->GCPending = FALSE;
  L->GCThreshold = MLuaNextGCThreshold(L, L->HeapTop);
  L->GCPhase = 0;
  L->GCGrayHead = NULL;

  /* Initialize globals as nil (will be tables later) */
  L->Registry = MLUA_NIL;
  L->Globals = MLUA_NIL;

  /* No light functions registered yet */
  L->LightFuncs = NULL;
  L->LightFuncCount = 0;
  L->LightFuncCap = 0;

  /* No panic handler by default */
  L->Panic = NULL;
  L->ErrorMsg = NULL;

  L->FrameTop = 0;
  L->CCallDepth = 0;
  L->YieldFlag = FALSE;
  L->InCCall = FALSE;
  L->CurrentThread = NULL;
  L->LastCallResults = 0;

  /* GC references list starts empty */
  L->GCRefHead = NULL;

  /* Open upvalues list starts empty */
  L->OpenUpvalues = NULL;

  /* String table initialized on demand */
  L->StringTable = NULL;
  L->StringTableCap = 0;
  L->StringTableCount = 0;

  /* Initialize all three arrays with nil */
  for (i = 0; i < L->EvalStackSize; i++) {
    L->EvalStack[i] = MLUA_NIL;
  }
  for (i = 0; i < L->LocalsSize; i++) {
    L->Locals[i] = MLUA_NIL;
  }
  for (i = 0; i < L->ArgsSize; i++) {
    L->Args[i] = MLUA_NIL;
  }
}

Size MLuaFirstObjOffset(MLuaState *L) {
  /* The carve boundary is fixed at state creation. It must NOT be derived
   * from L->EvalStackSize/LocalsSize/ArgsSize/FrameCap: while a coroutine
   * runs, LoadCtx installs the COROUTINE's (differently sized) buffers in
   * those registers, and a GC inside the coroutine would then walk the
   * heap from a bogus start -- reading garbage "headers", computing no
   * forwarding addresses, and wiping the live heap on compact. */
  return L->CarveEnd;
}

MLuaState *MLuaNewConstrainedState(void *memory, Size size) {
  U8 *base;
  MLuaState *L;
  Size stateSize;
  Size evalBytes, localsBytes, argsBytes, framesBytes;
  Size remaining;
  Size required;
  Size minState;

  if (!memory || size < MLUA_MIN_HEAP_SIZE) {
    return NULL; /* Need at least 4KB */
  }

  base = (U8 *)memory;

  /* Align base to 8 bytes */
  base = (U8 *)ALIGN_UP((UPtr)base, MLUA_ALIGNMENT);
  size = size - (Size)((U8 *)base - (U8 *)memory);

  /* State structure at start of heap */
  if (!AlignSize(sizeof(MLuaState), &stateSize) ||
      !MLuaSizeAdd(stateSize, MLUA_MIN_HEAP_SLACK, &minState) ||
      size < minState) {
    return NULL; /* Not enough space */
  }

  L = (MLuaState *)base;
  MemSet(L, 0, sizeof(MLuaState));

  /* Initialize heap pointers */
  L->HeapBase = base;
  L->HeapSize = size;
  L->HeapTop = stateSize;

  /* Constrained mode: no custom allocator */
  L->AllocCtx = NULL;
  L->AllocFunc = NULL;
  L->FreeFunc = NULL;

  /* Calculate array sizes */
  if (!MLuaSizeMul(MLUA_DEFAULT_STACK_SIZE, sizeof(MLuaValue), &evalBytes) ||
      !AlignSize(evalBytes, &evalBytes) ||
      !MLuaSizeMul(MLUA_DEFAULT_LOCALS_SIZE, sizeof(MLuaValue),
                   &localsBytes) ||
      !AlignSize(localsBytes, &localsBytes) ||
      !MLuaSizeMul(MLUA_DEFAULT_ARGS_SIZE, sizeof(MLuaValue), &argsBytes) ||
      !AlignSize(argsBytes, &argsBytes) ||
      !MLuaSizeMul(MLUA_DEFAULT_FRAMES_SIZE, sizeof(MLuaFrame),
                   &framesBytes) ||
      !AlignSize(framesBytes, &framesBytes)) {
    return NULL;
  }

  remaining = size - L->HeapTop;
  required = 512;
  if (!MLuaSizeAdd(required, evalBytes, &required) ||
      !MLuaSizeAdd(required, localsBytes, &required) ||
      !MLuaSizeAdd(required, argsBytes, &required) ||
      !MLuaSizeAdd(required, framesBytes, &required) || remaining < required) {
    return NULL; /* Not enough space for arrays */
  }

  /* Allocate EvalStack */
  L->EvalStack = (MLuaValue *)(base + L->HeapTop);
  L->EvalStackSize = MLUA_DEFAULT_STACK_SIZE;
  L->EvalTop = 0;
  L->HeapTop += evalBytes;

  /* Allocate Locals */
  L->Locals = (MLuaValue *)(base + L->HeapTop);
  L->LocalsSize = MLUA_DEFAULT_LOCALS_SIZE;
  L->LocalsBase = 0;
  L->LocalsTop = 0;
  L->HeapTop += localsBytes;

  /* Allocate Args */
  L->Args = (MLuaValue *)(base + L->HeapTop);
  L->ArgsSize = MLUA_DEFAULT_ARGS_SIZE;
  L->ArgsBase = 0;
  L->ArgsTop = 0;
  L->ArgsCount = 0;
  L->HeapTop += argsBytes;

  /* Allocate Frames */
  L->Frames = (MLuaFrame *)(base + L->HeapTop);
  L->FrameCap = MLUA_DEFAULT_FRAMES_SIZE;
  L->FrameTop = 0;
  L->HeapTop += framesBytes;
  L->CarveEnd = L->HeapTop; /* first heap object starts here, forever */
  L->HeapPeak = L->HeapTop;
#ifdef MLUA_MEMORY_DIAGNOSTICS
  L->AllocCount = 0;
  L->AllocRequestedBytes = L->HeapTop;
  L->AllocAlignedBytes = L->HeapTop;
#endif

  InitStateCommon(L, size);

  return L;
}

MLuaState *MLuaNewVectorState(void *ctx, MLuaAllocFunc allocFn,
                              MLuaFreeFunc freeFn) {
  MLuaState *L;
  Size evalBytes, localsBytes, argsBytes, framesBytes;
  Size baseline;

  if (!allocFn) {
    return NULL; /* Must provide allocator */
  }

  if (!MLuaSizeMul(MLUA_DEFAULT_STACK_SIZE, sizeof(MLuaValue), &evalBytes) ||
      !MLuaSizeMul(MLUA_DEFAULT_LOCALS_SIZE, sizeof(MLuaValue),
                   &localsBytes) ||
      !MLuaSizeMul(MLUA_DEFAULT_ARGS_SIZE, sizeof(MLuaValue), &argsBytes) ||
      !MLuaSizeMul(MLUA_DEFAULT_FRAMES_SIZE, sizeof(MLuaFrame),
                   &framesBytes)) {
    return NULL;
  }

  /* Allocate state structure using custom allocator */
  L = (MLuaState *)allocFn(NULL, ctx, sizeof(MLuaState));
  if (!L) {
    return NULL;
  }

  MemSet(L, 0, sizeof(MLuaState));

  /* Vector mode: use custom allocator */
  L->HeapBase = NULL; /* allocation-list head */
  L->HeapSize = 0;
  L->HeapTop = 0;
#ifdef MLUA_MEMORY_DIAGNOSTICS
  L->AllocCount = 0;
  L->AllocRequestedBytes = sizeof(MLuaState);
  L->AllocAlignedBytes = sizeof(MLuaState);
#endif
  L->AllocCtx = ctx;
  L->AllocFunc = allocFn;
  L->FreeFunc = freeFn;

  /* Allocate EvalStack */
  L->EvalStack = (MLuaValue *)allocFn(L, ctx, evalBytes);
  if (!L->EvalStack) {
    if (freeFn)
      freeFn(L, ctx, L);
    return NULL;
  }
  L->EvalStackSize = MLUA_DEFAULT_STACK_SIZE;
  L->EvalTop = 0;

  /* Allocate Locals */
  L->Locals = (MLuaValue *)allocFn(L, ctx, localsBytes);
  if (!L->Locals) {
    if (freeFn) {
      freeFn(L, ctx, L->EvalStack);
      freeFn(L, ctx, L);
    }
    return NULL;
  }
  L->LocalsSize = MLUA_DEFAULT_LOCALS_SIZE;
  L->LocalsBase = 0;
  L->LocalsTop = 0;

  /* Allocate Args */
  L->Args = (MLuaValue *)allocFn(L, ctx, argsBytes);
  if (!L->Args) {
    if (freeFn) {
      freeFn(L, ctx, L->Locals);
      freeFn(L, ctx, L->EvalStack);
      freeFn(L, ctx, L);
    }
    return NULL;
  }
  L->ArgsSize = MLUA_DEFAULT_ARGS_SIZE;
  L->ArgsBase = 0;
  L->ArgsTop = 0;
  L->ArgsCount = 0;

  /* Allocate Frames */
  L->Frames = (MLuaFrame *)allocFn(L, ctx, framesBytes);
  if (!L->Frames) {
    if (freeFn) {
      freeFn(L, ctx, L->Args);
      freeFn(L, ctx, L->Locals);
      freeFn(L, ctx, L->EvalStack);
      freeFn(L, ctx, L);
    }
    return NULL;
  }
  L->FrameCap = MLUA_DEFAULT_FRAMES_SIZE;
  L->FrameTop = 0;

  if (!MLuaSizeAdd(sizeof(MLuaState), evalBytes, &baseline) ||
      !MLuaSizeAdd(baseline, localsBytes, &baseline) ||
      !MLuaSizeAdd(baseline, argsBytes, &baseline) ||
      !MLuaSizeAdd(baseline, framesBytes, &baseline)) {
    if (freeFn) {
      freeFn(L, ctx, L->Frames);
      freeFn(L, ctx, L->Args);
      freeFn(L, ctx, L->Locals);
      freeFn(L, ctx, L->EvalStack);
      freeFn(L, ctx, L);
    }
    return NULL;
  }
  L->CarveEnd = baseline;
  L->HeapSize = baseline;
  L->HeapTop = baseline;
  L->HeapPeak = baseline;

  InitStateCommon(L, 0); /* No fixed heap size in vector mode */

  return L;
}

void MLuaFreeState(MLuaState *L) {
  MLuaVectorBlock *block;
  MLuaFreeFunc freeFn;
  void *ctx;
  MLuaValue *eval;
  MLuaValue *locals;
  MLuaValue *args;
  MLuaFrame *frames;

  if (!L || !L->AllocFunc || !L->FreeFunc) {
    return;
  }

  freeFn = L->FreeFunc;
  ctx = L->AllocCtx;
  if (L->CurrentThread) {
    eval = L->MainCtx.EvalStack;
    locals = L->MainCtx.Locals;
    args = L->MainCtx.Args;
    frames = L->MainCtx.Frames;
  } else {
    eval = L->EvalStack;
    locals = L->Locals;
    args = L->Args;
    frames = L->Frames;
  }

  block = VectorHead(L);
  while (block) {
    MLuaVectorBlock *next = block->Next;
    freeFn(L, ctx, block);
    block = next;
  }
  freeFn(L, ctx, frames);
  freeFn(L, ctx, args);
  freeFn(L, ctx, locals);
  freeFn(L, ctx, eval);
  freeFn(L, ctx, L);
}

/* ========================================================================== */
/* Memory Statistics                                                          */
/* ========================================================================== */

Size MLuaMemoryUsed(MLuaState *L) { return L->HeapTop; }

Size MLuaMemoryPeak(MLuaState *L) { return L->HeapPeak; }

Size MLuaMemoryFree(MLuaState *L) {
  if (L->AllocFunc) {
    return (Size)-1; /* Unknown in vector mode */
  }
  return L->HeapSize - L->HeapTop;
}

Size MLuaMemoryTotal(MLuaState *L) { return L->HeapSize; }

static void AddObjectStats(MLuaMemoryStats *out, MLuaGCHeader *obj) {
  Size objSize = MLuaObjectSize(obj);
  U8 objType = MLUA_OBJTYPE(obj);

  if (objType < MLUA_MEMORY_TYPE_SLOTS) {
    out->ObjectCount[objType]++;
    out->ObjectBytes[objType] += objSize;
  }

  switch (objType) {
  case OBJTYPE_STRING: {
    MLuaStringHeader *sh = MLUA_STRHEADER(obj);
    out->StringPayloadBytes += MLuaStrHeaderLen(sh) + 1;
    break;
  }
  case OBJTYPE_TABLE: {
    MLuaTableHeader *th = MLUA_TABLEHEADER(obj);
    Size arrayBytes = th->ArraySize * sizeof(MLuaValue);
    Size hashBytes = th->NodeCapacity * sizeof(MLuaTableNode);
#if MLUA_TABLE_NUM_ARRAYS
    if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
      arrayBytes = sizeof(U32) + th->ArraySize * sizeof(MLUA_FLOAT);
    }
#endif
    out->TableArrayBytes += arrayBytes;
    out->TableHashBytes += hashBytes;
    if (MLuaTableArrayIsInline(th)) {
      out->TableInlineArrayBytes += arrayBytes;
      out->TableInlineArrayCount++;
    } else {
      out->TableExternalArrayBytes += arrayBytes;
    }
    if (MLuaTableHashIsInline(th)) {
      out->TableInlineHashBytes += hashBytes;
      out->TableInlineHashCount++;
    } else {
      out->TableExternalHashBytes += hashBytes;
    }
    break;
  }
  case OBJTYPE_PROTO: {
    MLuaProto *proto = MLUA_PROTOHEADER(obj);
    out->ProtoCodeBytes += proto->CodeSize * sizeof(U8);
    out->ProtoConstantsBytes += proto->ConstantsSize * sizeof(MLuaValue);
    out->ProtoProtosBytes += proto->ProtosSize * sizeof(MLuaProto *);
    out->ProtoUpvaluesBytes += proto->UpvaluesSize * sizeof(MLuaUpvalDesc);
#if MLUA_ENABLE_LINEINFO
    out->ProtoLineMapBytes += proto->LineMapSize * sizeof(proto->LineMap[0]);
#endif
    break;
  }
  default:
    break;
  }
}

void MLuaGetMemoryStats(MLuaState *L, MLuaMemoryStats *out) {
  U8 *scan;
  U8 *heapEnd;
  Size firstObjOffset;

  if (!out) {
    return;
  }
  MemSet(out, 0, sizeof(*out));

  out->HeapUsed = L->HeapTop;
  out->HeapPeak = L->HeapPeak;
  out->HeapTotal = L->HeapSize;
  out->HeapBaseline = MLuaFirstObjOffset(L);
  if (L->AllocFunc) {
    out->ExecReservedBytes =
        MLUA_DEFAULT_STACK_SIZE * sizeof(MLuaValue) +
        MLUA_DEFAULT_LOCALS_SIZE * sizeof(MLuaValue) +
        MLUA_DEFAULT_ARGS_SIZE * sizeof(MLuaValue) +
        MLUA_DEFAULT_FRAMES_SIZE * sizeof(MLuaFrame);
  } else {
    out->ExecReservedBytes =
        ALIGN_UP(L->EvalStackSize * sizeof(MLuaValue), MLUA_ALIGNMENT) +
        ALIGN_UP(L->LocalsSize * sizeof(MLuaValue), MLUA_ALIGNMENT) +
        ALIGN_UP(L->ArgsSize * sizeof(MLuaValue), MLUA_ALIGNMENT) +
        ALIGN_UP(L->FrameCap * sizeof(MLuaFrame), MLUA_ALIGNMENT);
  }
  out->StringTableBytes = L->StringTableCap * sizeof(MLuaValue);
  out->LightFuncBytes = L->LightFuncCap * sizeof(void *);
#ifdef MLUA_MEMORY_DIAGNOSTICS
  out->AllocCount = L->AllocCount;
  out->AllocRequestedBytes = L->AllocRequestedBytes;
  out->AllocAlignedBytes = L->AllocAlignedBytes;
#endif

  if (L->AllocFunc) {
    MLuaVectorBlock *block;
    for (block = VectorHead(L); block; block = block->Next) {
      if (block->InUse) {
        AddObjectStats(out, (MLuaGCHeader *)VectorPayload(block));
      }
    }
    return;
  }

  if (!L->HeapBase) {
    return;
  }

  firstObjOffset = MLuaFirstObjOffset(L);
  scan = L->HeapBase + firstObjOffset;
  heapEnd = L->HeapBase + L->HeapTop;
  while (scan < heapEnd) {
    MLuaGCHeader *obj = (MLuaGCHeader *)scan;
    Size objSize = MLuaObjectSize(obj);

    if (objSize == 0 || objSize > (Size)(heapEnd - scan)) {
      break;
    }
    AddObjectStats(out, obj);

    scan += objSize;
  }
}

/* ========================================================================== */
/* Bump-Pointer Allocation                                                    */
/* ========================================================================== */

/*
 * Core allocation: vector-mode delegates to the custom allocator;
 * constrained mode bump-allocates from the heap. Returns zeroed memory.
 *
 * Every constrained-mode allocation is header-prefixed by the callers
 * below, so the GC's linear heap walk always lands on valid headers.
 */
static void *CoreAlloc(MLuaState *L, Size size, Bool clear) {
  Size aligned;
  Size newTop;
  void *ptr;

  if (size == 0) {
    return NULL;
  }

  /* Vector mode: use custom allocator */
  if (L->AllocFunc) {
    MLuaVectorBlock *block = NULL;
    MLuaVectorBlock *prev = NULL;
    MLuaVectorBlock *scan;
    Size blockBytes;
    Size newHeapSize;
    Size newHeapTop;
    Bool newBlock = FALSE;

    if (!AlignSize(size, &aligned)) {
      return NULL;
    }

    /* A freeFn-less arena cannot return blocks upstream, so reuse a dead
     * block internally. With a real free function dead blocks are removed by
     * the sweep and this loop is normally empty. */
    for (scan = VectorHead(L); scan; prev = scan, scan = scan->Next) {
      if (!scan->InUse && scan->Capacity >= aligned) {
        block = scan;
        break;
      }
    }

    if (block) {
      if (prev) {
        prev->Next = block->Next;
        block->Next = VectorHead(L);
        VectorSetHead(L, block);
      }
    } else {
      if (!MLuaSizeAdd(VECTOR_PREFIX_SIZE, aligned, &blockBytes)) {
        return NULL;
      }
      if (!MLuaSizeAdd(L->HeapSize, blockBytes, &newHeapSize) ||
          !MLuaSizeAdd(L->HeapTop, blockBytes, &newHeapTop)) {
        return NULL;
      }
      block = (MLuaVectorBlock *)L->AllocFunc(L, L->AllocCtx, blockBytes);
      if (!block) {
        return NULL;
      }
      block->Next = VectorHead(L);
      block->Capacity = aligned;
      newBlock = TRUE;
      VectorSetHead(L, block);
      L->HeapSize = newHeapSize;
      L->HeapTop = newHeapTop;
    }

    block->InUse = TRUE;
    blockBytes = VectorBlockBytes(block);
    if (!newBlock) {
      if (!MLuaSizeAdd(L->HeapTop, blockBytes, &newHeapTop)) {
        block->InUse = FALSE;
        return NULL;
      }
      L->HeapTop = newHeapTop;
    }
    if (L->HeapTop > L->HeapPeak) {
      L->HeapPeak = L->HeapTop;
    }
    if (L->GCEnabled && L->HeapTop > L->GCThreshold) {
      L->GCPending = TRUE;
    }
#ifdef MLUA_MEMORY_DIAGNOSTICS
    L->AllocCount++;
    L->AllocRequestedBytes += size;
    L->AllocAlignedBytes += aligned;
#endif
    ptr = VectorPayload(block);
    if (clear) {
      MemSet(ptr, 0, aligned);
    }
#ifdef MLUA_MEMORY_DIAGNOSTICS
    else {
      MemSet(ptr, 0xAB, aligned);
    }
#endif
    return ptr;
  }

  /* Constrained mode: bump-pointer allocation */
  if (!AlignSize(size, &aligned)) {
    return NULL;
  }

  /*
   * Crossing the threshold only REQUESTS a collection: the VM collects at
   * its next safepoint (instruction boundary), where every live pointer is
   * reloadable from the frames. Collecting here would move objects out
   * from under C code mid-operation.
   */
  if (aligned > (Size)-1 - L->HeapTop) {
    return NULL;
  }

  if (L->GCEnabled && L->HeapTop + aligned > L->GCThreshold) {
    L->GCPending = TRUE;
  }

  newTop = L->HeapTop + aligned;
  if (newTop > L->HeapSize) {
    return NULL; /* Out of memory (a pending GC may free space later) */
  }

  ptr = L->HeapBase + L->HeapTop;
  L->HeapTop = newTop;
#ifdef MLUA_MEMORY_DIAGNOSTICS
  L->AllocCount++;
  L->AllocRequestedBytes += size;
  L->AllocAlignedBytes += aligned;
#endif
  if (L->HeapTop > L->HeapPeak) {
    L->HeapPeak = L->HeapTop;
  }

  /* Zero-initialize the allocation (skipped for the NC entry points --
   * their callers overwrite the payload; padding tail bytes are never
   * read, the heap walk steps header to header by CachedSize) */
  if (clear) {
    MemSet(ptr, 0, aligned);
  }
#ifdef MLUA_MEMORY_DIAGNOSTICS
  else {
    /* Poison NC allocations in diagnostic builds: any caller that reads
     * before writing (i.e. silently relied on the zero fill) sees 0xAB
     * garbage and fails its tests deterministically instead of passing
     * by accident on a zeroed heap. */
    MemSet(ptr, 0xAB, aligned);
  }
#endif

  return ptr;
}

static void *AllocRaw(MLuaState *L, Size size, Bool clear) {
  MLuaGCHeader *header;
  Size totalSize;
  Size alignedSize;

  if (size == 0) {
    return NULL;
  }

  /*
   * Raw payloads (code buffers, table storage, thread stacks, parser
   * scratch, ...) get an OBJTYPE_RAW header so the heap walk can step over
   * them. They are MOVABLE: each owner marks its buffers live and remaps
   * its pointers during the update phase (a pinned buffer at the heap top
   * would make compaction useless for a bump allocator). Unmarked raw
   * buffers — transient scratch, dead owners — are reclaimed.
   */
  if (!MLuaSizeAdd(sizeof(MLuaGCHeader), size, &totalSize) ||
      !AlignSize(totalSize, &alignedSize) ||
      alignedSize > (Size)0xFFFFFFFFU) {
    return NULL;
  }
  header = (MLuaGCHeader *)CoreAlloc(L, totalSize, clear);
  if (!header) {
    return NULL;
  }

  header->Flags = (U8)OBJTYPE_RAW;
  header->CachedSize = (U32)alignedSize;
  header->Forward = NULL;

  return MLUA_OBJDATA(header);
}

void *MLuaAlloc(MLuaState *L, Size size) { return AllocRaw(L, size, TRUE); }

void *MLuaAllocNC(MLuaState *L, Size size) {
  return AllocRaw(L, size, FALSE);
}

Size MLuaAllocCheckpoint(MLuaState *L) {
  if (!L || L->AllocFunc) {
    return (Size)-1;
  }
  return L->HeapTop;
}

static void VectorReleaseBlock(MLuaState *L, MLuaVectorBlock *target) {
  MLuaVectorBlock *block = VectorHead(L);
  MLuaVectorBlock *prev = NULL;
  while (block && block != target) {
    prev = block;
    block = block->Next;
  }
  if (!block || !block->InUse) {
    return;
  }

  block->InUse = FALSE;
  L->HeapTop -= VectorBlockBytes(block);
  if (L->FreeFunc) {
    if (prev) {
      prev->Next = block->Next;
    } else {
      VectorSetHead(L, block->Next);
    }
    L->HeapSize -= VectorBlockBytes(block);
    L->FreeFunc(L, L->AllocCtx, block);
  }
}

void MLuaAllocRelease(MLuaState *L, void *payload) {
  MLuaGCHeader *header;
  MLuaVectorBlock *block;
  if (!L || !L->AllocFunc || !payload) {
    return;
  }
  header = MLUA_OBJHEADER(payload);
  block = (MLuaVectorBlock *)((U8 *)header - VECTOR_PREFIX_SIZE);
  VectorReleaseBlock(L, block);
}

void MLuaAllocRewind(MLuaState *L, Size checkpoint) {
  if (!L || L->AllocFunc || checkpoint == (Size)-1) {
    return;
  }
  if (checkpoint >= L->CarveEnd && checkpoint <= L->HeapTop) {
    L->HeapTop = checkpoint;
  }
}

void MLuaVectorSweep(MLuaState *L) {
  MLuaVectorBlock *block;
  MLuaVectorBlock *next;

  if (!L || !L->AllocFunc) {
    return;
  }
  block = VectorHead(L);
  while (block) {
    MLuaGCHeader *obj = (MLuaGCHeader *)VectorPayload(block);
    next = block->Next;
    if (block->InUse) {
      if (MLuaGCIsMarked(obj)) {
        obj->Flags &= (U8)~GCFLAG_MARKED;
        obj->Forward = NULL;
      } else {
        VectorReleaseBlock(L, block);
      }
    }
    block = next;
  }
}

/* ========================================================================== */
/* GC-Managed Object Allocation                                               */
/* ========================================================================== */

static MLuaGCHeader *AllocObject(MLuaState *L, U8 objType, Size dataSize,
                                 Bool clear) {
  Size totalSize;
  Size alignedSize;
  MLuaGCHeader *header;

  /* Calculate total size: header + data */
  if (!MLuaSizeAdd(sizeof(MLuaGCHeader), dataSize, &totalSize) ||
      !AlignSize(totalSize, &alignedSize) ||
      alignedSize > (Size)0xFFFFFFFFU) {
    return NULL;
  }

  header = (MLuaGCHeader *)CoreAlloc(L, totalSize, clear);
  if (!header) {
    return NULL;
  }

  /* Initialize header with packed type in flags. CachedSize is the full
   * ALIGNED span so the heap walk steps exactly to the next header. */
  header->Flags = objType & GCFLAG_TYPE_MASK;
  header->CachedSize = (U32)alignedSize;
  header->Forward = NULL;

  return header;
}

MLuaGCHeader *MLuaAllocObject(MLuaState *L, U8 objType, Size dataSize) {
  return AllocObject(L, objType, dataSize, TRUE);
}

MLuaGCHeader *MLuaAllocObjectNC(MLuaState *L, U8 objType, Size dataSize) {
  return AllocObject(L, objType, dataSize, FALSE);
}

/* ========================================================================== */
/* Object Size Retrieval                                                      */
/* ========================================================================== */

Size MLuaObjectSize(MLuaGCHeader *header) { return header->CachedSize; }

/* ========================================================================== */
/* GC Reference API                                                           */
/* ========================================================================== */

void MLuaPushGCRef(MLuaState *L, MLuaGCRef *ref, MLuaValue val) {
  ref->Value = val;
  ref->Prev = NULL;
  ref->Next = L->GCRefHead;

  if (L->GCRefHead) {
    L->GCRefHead->Prev = ref;
  }

  L->GCRefHead = ref;
}

void MLuaPopGCRef(MLuaState *L, MLuaGCRef *ref) {
  /* Remove from doubly-linked list */
  if (ref->Prev) {
    ref->Prev->Next = ref->Next;
  } else {
    /* This was the head */
    L->GCRefHead = ref->Next;
  }

  if (ref->Next) {
    ref->Next->Prev = ref->Prev;
  }

  ref->Next = NULL;
  ref->Prev = NULL;
  ref->Value = MLUA_NIL;
}
