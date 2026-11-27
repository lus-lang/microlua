/*
 * MicroLua - MLuaAlloc.c
 * Bump-pointer heap allocator implementation
 */

#include "MLuaAlloc.h"
#include "MLuaCode.h"
#include "MLuaGC.h"
#include "MLuaInternal.h"
#include "MLuaString.h"
#include "MLuaTable.h"

/* Vector states keep allocator-owned objects in individually reclaimable
 * blocks.  The prefix is outside the GC object span, so the public object
 * representation and constrained-heap walker stay unchanged. */
typedef struct MLuaVectorBlock {
  struct MLuaVectorBlock *Next;
  U32 Capacity; /* payload bytes; spans never exceed MLUA_GC_MAX_SPAN */
  U32 InUse;
  MLuaGCHeader *Gray; /* mark-phase gray link (constrained heaps use Link) */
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

MLuaGCHeader **MLuaVectorGraySlot(MLuaGCHeader *obj) {
  return &((MLuaVectorBlock *)((U8 *)obj - VECTOR_PREFIX_SIZE))->Gray;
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
  if (L->HeapSize > used) {
    Size room = (L->HeapSize - used) / MLUA_GC_HEADROOM_DIV;
#if MLUA_GC_HEADROOM_MAX_PERCENT
    /* ...but never more garbage than MLUA_GC_HEADROOM_MAX_PERCENT of live
     * bytes: the peak then tracks the program, not the arena size */
    Size cap;
    if (!MLuaSizeMul(used, MLUA_GC_HEADROOM_MAX_PERCENT, &cap)) {
      cap = (Size)-1;
    } else {
      cap /= 100;
    }
    if (cap < MLUA_GC_HEADROOM_MIN) {
      cap = MLUA_GC_HEADROOM_MIN; /* small live sets: amortize fixed cost */
    }
    if (room > cap) {
      room = cap;
    }
#endif
    if (growth < room) {
      growth = room;
    }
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
  L->SealedNames = MLUA_NIL;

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

}

/*
 * The main thread's execution stacks are ordinary owned RAW heap buffers,
 * like a coroutine's: they start at MLUA_MAIN_*_SIZE and grow on demand
 * (MLuaGrowStack) up to MLUA_DEFAULT_*_SIZE, and the collector marks and
 * moves them with everything else. A state therefore costs memory for the
 * stack depth it actually reaches, not for its worst case.
 */
/* Heap bytes the four initial main stacks occupy (a fresh state's fixed
 * overhead beyond the state struct, for the memory statistics). */
static Size StackSpan(MLuaState *L, Size bytes) {
  Size span = ALIGN_UP(sizeof(MLuaGCHeader) + bytes, MLUA_ALIGNMENT);
  return L->AllocFunc ? span + VECTOR_PREFIX_SIZE : span;
}

static Size InitialStacksBytes(MLuaState *L) {
  return StackSpan(L, MLUA_MAIN_STACK_SLOTS * sizeof(MLuaValue)) +
         StackSpan(L, MLUA_MAIN_ARGS_SIZE * sizeof(MLuaValue)) +
         StackSpan(L, MLUA_MAIN_FRAMES_SIZE * sizeof(MLuaFrame));
}

static Bool AllocMainStacks(MLuaState *L) {
  Size i;
  L->EvalStack =
      (MLuaValue *)MLuaAllocNC(L, MLUA_MAIN_STACK_SLOTS * sizeof(MLuaValue));
  L->Args = (MLuaValue *)MLuaAllocNC(L, MLUA_MAIN_ARGS_SIZE * sizeof(MLuaValue));
  L->Frames = (MLuaFrame *)MLuaAllocNC(L, MLUA_MAIN_FRAMES_SIZE * sizeof(MLuaFrame));
  if (!L->EvalStack || !L->Args || !L->Frames) {
    return FALSE;
  }
  L->EvalStackSize = MLUA_MAIN_STACK_SLOTS;
  L->ArgsSize = MLUA_MAIN_ARGS_SIZE;
  L->FrameCap = MLUA_MAIN_FRAMES_SIZE;
  L->EvalTop = 0;
  L->LocalsBase = 0;
  L->ArgsBase = 0;
  L->ArgsTop = 0;
  L->ArgsCount = 0;
  L->FrameTop = 0;
  for (i = 0; i < MLUA_MAIN_STACK_SLOTS; i++) {
    L->EvalStack[i] = MLUA_NIL;
  }
  for (i = 0; i < MLUA_MAIN_ARGS_SIZE; i++) {
    L->Args[i] = MLUA_NIL;
  }
  return TRUE;
}

Size MLuaFirstObjOffset(MLuaState *L) {
  /* The first object follows the state struct; fixed at creation. (It
   * must never be derived from the stack registers, which LoadCtx swaps
   * when a coroutine runs.) */
  return L->CarveEnd;
}

MLuaState *MLuaNewConstrainedState(void *memory, Size size) {
  U8 *base;
  MLuaState *L;
  Size stateSize;
  Size minState;

  if (!memory || size < MLUA_MIN_HEAP_SIZE) {
    return NULL; /* Need at least 4KB */
  }

  base = (U8 *)memory;

  /* Align base to 8 bytes */
  base = (U8 *)ALIGN_UP((UPtr)base, MLUA_ALIGNMENT);
  size = size - (Size)((U8 *)base - (U8 *)memory);
#if MLUA_PTR_SIZE == 8
  /* GC headers address objects by 32-bit heap offsets: use at most 4 GiB
   * (less one alignment unit so every offset fits). */
  if (size > (Size)0xFFFFFFF8U) {
    size = (Size)0xFFFFFFF8U;
  }
#endif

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

  L->CarveEnd = L->HeapTop; /* first heap object starts here, forever */
  L->HeapPeak = L->HeapTop;
#ifdef MLUA_MEMORY_DIAGNOSTICS
  L->AllocCount = 0;
  L->AllocRequestedBytes = L->HeapTop;
  L->AllocAlignedBytes = L->HeapTop;
#endif

  InitStateCommon(L, size);
  if (!AllocMainStacks(L)) {
    return NULL;
  }
  L->GCThreshold = MLuaNextGCThreshold(L, L->HeapTop);

  return L;
}

MLuaState *MLuaNewVectorState(void *ctx, MLuaAllocFunc allocFn,
                              MLuaFreeFunc freeFn) {
  MLuaState *L;

  if (!allocFn) {
    return NULL; /* Must provide allocator */
  }

  /* Allocate state structure using custom allocator */
  L = (MLuaState *)allocFn(NULL, ctx, sizeof(MLuaState));
  if (!L) {
    return NULL;
  }

  MemSet(L, 0, sizeof(MLuaState));

  /* Vector mode: use custom allocator */
  L->HeapBase = NULL; /* allocation-list head */
#ifdef MLUA_MEMORY_DIAGNOSTICS
  L->AllocCount = 0;
  L->AllocRequestedBytes = sizeof(MLuaState);
  L->AllocAlignedBytes = sizeof(MLuaState);
#endif
  L->AllocCtx = ctx;
  L->AllocFunc = allocFn;
  L->FreeFunc = freeFn;
  L->CarveEnd = sizeof(MLuaState);
  L->HeapSize = sizeof(MLuaState);
  L->HeapTop = sizeof(MLuaState);
  L->HeapPeak = sizeof(MLuaState);

  InitStateCommon(L, 0); /* No fixed heap size in vector mode */
  if (!AllocMainStacks(L)) {
    MLuaFreeState(L);
    return NULL;
  }
  L->GCThreshold = MLuaNextGCThreshold(L, L->HeapTop);

  return L;
}

void MLuaFreeState(MLuaState *L) {
  MLuaVectorBlock *block;
  MLuaFreeFunc freeFn;
  void *ctx;

  if (!L || !L->AllocFunc || !L->FreeFunc) {
    return;
  }

  /* Every buffer, the stacks included, is an allocation-list block */
  freeFn = L->FreeFunc;
  ctx = L->AllocCtx;
  block = VectorHead(L);
  while (block) {
    MLuaVectorBlock *next = block->Next;
    freeFn(L, ctx, block);
    block = next;
  }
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
    /* Parts are always external buffers now; the inline counters stay in
     * the public stats struct and report zero. */
    MLuaTableHeader *th = MLUA_TABLEHEADER(obj);
    Size arrayBytes = MLuaTableBufferBytes(th->Array);
    Size hashBytes = MLuaTableNodeCap(th) * sizeof(MLuaTableNode);
    out->TableArrayBytes += arrayBytes;
    out->TableHashBytes += hashBytes;
    out->TableExternalArrayBytes += arrayBytes;
    out->TableExternalHashBytes += hashBytes;
    break;
  }
  case OBJTYPE_PROTO: {
    MLuaProto *proto = MLUA_PROTOHEADER(obj);
    out->ProtoCodeBytes += proto->CodeSize * sizeof(U8);
    out->ProtoConstantsBytes += proto->ConstantsSize * sizeof(MLuaValue);
    out->ProtoProtosBytes += proto->ProtosSize * sizeof(MLuaProto *);
    out->ProtoUpvaluesBytes += proto->UpvaluesSize * sizeof(MLuaUpvalDesc);
#if MLUA_ENABLE_LINEINFO
    out->ProtoLineMapBytes += proto->LineMapSize;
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
  out->HeapBaseline = MLuaFirstObjOffset(L) + InitialStacksBytes(L);
  /* The main thread's current stack capacities (heap RAW buffers, also
   * counted in the object totals). While a coroutine runs, L's registers
   * describe the coroutine, so read main's parked context instead. */
  if (L->CurrentThread) {
    out->ExecReservedBytes =
        (Size)L->MainCtx.EvalStackSize * sizeof(MLuaValue) +
        (Size)L->MainCtx.ArgsSize * sizeof(MLuaValue) +
        (Size)L->MainCtx.FrameCap * sizeof(MLuaFrame);
  } else {
    out->ExecReservedBytes = L->EvalStackSize * sizeof(MLuaValue) +
                             L->ArgsSize * sizeof(MLuaValue) +
                             L->FrameCap * sizeof(MLuaFrame);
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
      block->Capacity = (U32)aligned;
      block->Gray = NULL;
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
   * read, the heap walk steps header to header by span) */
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
      !AlignSize(totalSize, &alignedSize) || alignedSize > MLUA_GC_MAX_SPAN) {
    return NULL;
  }
  header = (MLuaGCHeader *)CoreAlloc(L, totalSize, clear);
  if (!header) {
    return NULL;
  }

  header->Info = MLUA_GCINFO(OBJTYPE_RAW, alignedSize);
  header->Link = 0;

  return MLUA_OBJDATA(header);
}

void *MLuaAlloc(MLuaState *L, Size size) { return AllocRaw(L, size, TRUE); }

void *MLuaAllocNC(MLuaState *L, Size size) {
  return AllocRaw(L, size, FALSE);
}

Bool MLuaAllocGrowTail(MLuaState *L, void *payload, Size size) {
  MLuaGCHeader *header;
  Size total, aligned, extra, newTop, span;
  if (L->AllocFunc || !payload) {
    return FALSE;
  }
  header = MLUA_OBJHEADER(payload);
  span = MLUA_OBJSPAN(header);
  if (MLUA_OBJTYPE(header) != OBJTYPE_RAW ||
      (MLUA_GCFLAGS(header) & (GCFLAG_PINNED | GCFLAG_ROM)) ||
      (U8 *)header + span != L->HeapBase + L->HeapTop ||
      !MLuaSizeAdd(sizeof(*header), size, &total) ||
      !AlignSize(total, &aligned) || aligned > MLUA_GC_MAX_SPAN ||
      aligned < span) {
    return FALSE;
  }
  extra = aligned - span;
  if (!MLuaSizeAdd(L->HeapTop, extra, &newTop) || newTop > L->HeapSize) {
    return FALSE;
  }
#ifdef MLUA_MEMORY_DIAGNOSTICS
  MemSet((U8 *)header + span, 0xAB, extra);
  /* Count only newly reserved bytes, without inventing another object. */
  L->AllocRequestedBytes += extra;
  L->AllocAlignedBytes += extra;
#endif
  MLuaGCSetSpan(header, aligned);
  MLUA_GCSETFLAG(header, GCFLAG_FRESH);
  L->HeapTop = newTop;
  if (newTop > L->HeapPeak) {
    L->HeapPeak = newTop;
  }
  if (L->GCEnabled && newTop > L->GCThreshold) {
    L->GCPending = TRUE;
  }
  return TRUE;
}

void MLuaAllocShrinkTail(MLuaState *L, void *payload, Size used) {
  MLuaGCHeader *header;
  Size span, keep, cut;
  if (L->AllocFunc || !payload) {
    return; /* vector blocks keep their allocations */
  }
  header = MLUA_OBJHEADER(payload);
  if (MLUA_OBJTYPE(header) != OBJTYPE_RAW ||
      (MLUA_GCFLAGS(header) & (GCFLAG_PINNED | GCFLAG_ROM))) {
    return;
  }
  span = MLUA_OBJSPAN(header);
  if (!AlignSize(sizeof(*header) + used, &keep) || keep >= span) {
    return;
  }
  cut = span - keep;
  MLuaGCSetSpan(header, keep);
  if ((U8 *)header + span == L->HeapBase + L->HeapTop) {
    L->HeapTop -= cut; /* the top of the heap: reclaimed at once */
  } else {
    /* A dead RAW filler: the heap stays walkable and the next collection
     * reclaims the bytes (nothing references a filler) */
    MLuaGCHeader *filler = (MLuaGCHeader *)((U8 *)header + keep);
    filler->Info = MLUA_GCINFO(OBJTYPE_RAW, cut);
    filler->Link = 0;
  }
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
  /* Clear weak deleted keys before ANY object is freed or loses its mark. */
  for (block = VectorHead(L); block; block = block->Next) {
    MLuaGCHeader *obj = (MLuaGCHeader *)VectorPayload(block);
    if (block->InUse && MLuaGCIsMarked(obj) && MLUA_OBJTYPE(obj) == OBJTYPE_TABLE) {
      MLuaTableSweepDeadKeys(MLUA_TABLEHEADER(obj));
    }
  }
  block = VectorHead(L);
  while (block) {
    MLuaGCHeader *obj = (MLuaGCHeader *)VectorPayload(block);
    next = block->Next;
    if (block->InUse) {
      if (MLuaGCIsMarked(obj)) {
        MLUA_GCCLEARFLAG(obj, GCFLAG_MARKED);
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
      !AlignSize(totalSize, &alignedSize) || alignedSize > MLUA_GC_MAX_SPAN) {
    return NULL;
  }

  header = (MLuaGCHeader *)CoreAlloc(L, totalSize, clear);
  if (!header) {
    return NULL;
  }

  /* Initialize header with packed type in flags. The span is the full
   * ALIGNED span so the heap walk steps exactly to the next header. */
  header->Info = MLUA_GCINFO(objType & GCFLAG_TYPE_MASK, alignedSize);
  header->Link = 0;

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

Size MLuaObjectSize(MLuaGCHeader *header) { return MLUA_OBJSPAN(header); }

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
