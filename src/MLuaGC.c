/*
 * MicroLua - MLuaGC.c
 * Mark-Compact Garbage Collector Implementation
 */

#include "MLuaGC.h"
#include "MLuaInternal.h"
#include "MLuaAlloc.h"
#include "MLuaFunc.h"
#include "MLuaString.h"
#include "MLuaTable.h"
#include "MLuaThread.h"

/* GCRef functions moved to MLuaAlloc.c */

/*
 * Optional GC phase tracing for debugging (debug builds link libc).
 * Enable with -DMLUA_GC_TRACE.
 */
#ifdef MLUA_GC_TRACE
#include <stdio.h>
#define GC_TRACE(...) fprintf(stderr, __VA_ARGS__)
#else
#define GC_TRACE(...) ((void)0)
#endif

#ifdef MLUA_GC_TRACE
/* Debug: walk the heap verifying header sanity; report the first bad one */
int MLuaGCVerifyHeap(MLuaState *L, const char *where) {
  U8 *scan = L->HeapBase + MLuaFirstObjOffset(L);
  U8 *heapEnd = L->HeapBase + L->HeapTop;
  while (scan < heapEnd) {
    MLuaGCHeader *obj = (MLuaGCHeader *)scan;
    Size objSize = MLUA_OBJSPAN(obj);
    U8 type = MLUA_OBJTYPE(obj);
    if (objSize == 0 || objSize > L->HeapSize || type == 0 || type > 0x0A) {
      fprintf(stderr,
              "[gc] HEAP CORRUPT at %s: off=%lu flags=0x%02x size=%lu\n",
              where, (unsigned long)(scan - L->HeapBase), MLUA_GCFLAGS(obj),
              (unsigned long)objSize);
      return 0;
    }
    scan += objSize;
  }
  return 1;
}
#endif

/* ========================================================================== */
/* GC Control                                                                 */
/* ========================================================================== */

void MLuaGCEnable(MLuaState *L, Bool enable) { L->GCEnabled = enable; }

Bool MLuaGCIsEnabled(MLuaState *L) { return L->GCEnabled; }

void MLuaGCSetThreshold(MLuaState *L, Size thresholdBytes) {
  L->GCThreshold = thresholdBytes;
}

/* ========================================================================== */
/* Mark Phase                                                                 */
/* ========================================================================== */

Bool MLuaGCIsMarked(MLuaGCHeader *obj) {
  return (obj->Info & GCFLAG_MARKED) != 0;
}

#define IsMarked(obj) (((obj)->Info & GCFLAG_MARKED) != 0)

static void SetMarked(MLuaGCHeader *obj) { MLUA_GCSETFLAG(obj, GCFLAG_MARKED); }

static void ClearMarked(MLuaGCHeader *obj) {
  MLUA_GCCLEARFLAG(obj, GCFLAG_MARKED);
}

/* Heap offset <-> header (constrained heaps only; offset 0 = none) */
#define HEAP_OFFSET(L, obj) ((U32)((U8 *)(obj) - (L)->HeapBase))
#define HEAP_OBJ(L, off) ((MLuaGCHeader *)((L)->HeapBase + (off)))

/* Gray list threading: constrained heaps link through the header's Link
 * word (as a heap offset); vector blocks carry their own link slot. */
static void GrayPush(MLuaState *L, MLuaGCHeader *obj) {
  if (L->AllocFunc) {
    *MLuaVectorGraySlot(obj) = L->GCGrayHead;
  } else {
    obj->Link = L->GCGrayHead ? HEAP_OFFSET(L, L->GCGrayHead) : 0;
  }
  L->GCGrayHead = obj;
}

static MLuaGCHeader *GrayPop(MLuaState *L) {
  MLuaGCHeader *obj = L->GCGrayHead;
  if (L->AllocFunc) {
    MLuaGCHeader **slot = MLuaVectorGraySlot(obj);
    L->GCGrayHead = *slot;
    *slot = NULL;
  } else {
    L->GCGrayHead = obj->Link ? HEAP_OBJ(L, obj->Link) : NULL;
    obj->Link = 0;
  }
  return obj;
}

/*
 * Mark a raw (OBJTYPE_RAW) buffer live via its owner. Raw buffers carry no
 * references; an unmarked raw buffer at collection time is garbage (its
 * owner died, or it was transient scratch — safepoint collection guarantees
 * no C operation is mid-flight holding it).
 */
static void MarkRaw(MLuaState *L, void *buffer) {
  if (buffer) {
    MLuaGCMarkObject(L, MLUA_OBJHEADER(buffer));
  }
}

/*
 * Return the unused tail of an owned, growable raw buffer to the heap
 * (constrained heaps; runs during marking, before addresses are computed).
 * `used` is the byte count the owner still needs. The cut-off tail becomes
 * an unmarked RAW filler that compaction reclaims like any garbage; every
 * span is an MLUA_ALIGNMENT multiple and a header is 8 bytes, so any
 * nonzero tail can hold one.
 *
 * A buffer that grew since the previous collection (GCFLAG_FRESH) keeps
 * its slack for one more cycle: an array still being filled would
 * otherwise be trimmed and regrown -- a full copy -- at every collection.
 * Small slack (under 1/8 of what is used, or under one alignment unit) is
 * not worth a future regrowth either.
 */
static void TrimRaw(MLuaState *L, void *buffer, Size used) {
  MLuaGCHeader *h;
  Size span, keep, cut;
  if (!buffer || L->AllocFunc) {
    return;
  }
  h = MLUA_OBJHEADER(buffer);
  if (h->Info & GCFLAG_FRESH) {
    MLUA_GCCLEARFLAG(h, GCFLAG_FRESH);
    return;
  }
  if (h->Info & (GCFLAG_MARKED | GCFLAG_PINNED | GCFLAG_ROM)) {
    return;
  }
  span = MLUA_OBJSPAN(h);
  keep = ALIGN_UP(sizeof(MLuaGCHeader) + used, MLUA_ALIGNMENT);
  if (keep >= span) {
    return;
  }
  cut = span - keep;
  if (cut < MLUA_ALIGNMENT || cut < (used >> 3)) {
    return;
  }
  MLuaGCSetSpan(h, keep);
  {
    MLuaGCHeader *filler = (MLuaGCHeader *)((U8 *)h + keep);
    filler->Info = MLUA_GCINFO(OBJTYPE_RAW, cut);
    filler->Link = 0;
  }
}

/*
 * Marking is ITERATIVE: MLuaGCMarkObject only sets the mark bit and, for
 * container types, threads the object onto a gray list through the header's
 * Link word (dead storage until the compute-addresses phase rewrites it). DrainGrayList pops and scans until empty. Zero auxiliary memory and
 * bounded C stack, so arbitrarily deep object graphs cannot overflow the
 * (possibly tiny) native stack mid-collection.
 */
void MLuaGCMarkObject(MLuaState *L, MLuaGCHeader *obj) {
  if (!obj || (obj->Info & (GCFLAG_MARKED | GCFLAG_ROM))) {
    return; /* Already marked, null, or ROM (outside the GC) */
  }

  SetMarked(obj);

  switch (MLUA_OBJTYPE(obj)) {
  case OBJTYPE_TABLE:
  case OBJTYPE_FUNCTION:
  case OBJTYPE_PROTO:
  case OBJTYPE_UPVALUE:
  case OBJTYPE_THREAD:
    /* Containers wait on the gray list until DrainGrayList scans them */
    GrayPush(L, obj);
    break;
  default:
    /* STRING/USERDATA/NUMBER/RAW/INT carry no references: marked is done */
    break;
  }
}

/* Scan one gray (marked, unscanned) container's children */
static void ScanGrayObject(MLuaState *L, MLuaGCHeader *obj) {
  switch (MLUA_OBJTYPE(obj)) {
  case OBJTYPE_TABLE: {
    /* Mark table keys and values */
    MLuaTableHeader *th = MLUA_TABLEHEADER(obj);
    MLuaTableNode *nodes = th->Nodes;
    Size nodeCap = MLuaTableNodeCap(th);
    Size i;
    /* The array/node buffers are owned raw allocations */
#if MLUA_TABLE_NUM_ARRAYS
    if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
      /* Raw floats, never values: scanning their bits as tagged pointers
       * would chase garbage. Only the buffer itself is live. */
      TrimRaw(L, th->Array,
              sizeof(U32) + (Size)*(U32 *)th->Array * sizeof(MLUA_FLOAT));
      MarkRaw(L, th->Array);
    } else
#endif
    if (th->Array) {
      MLuaValue *array = th->Array;
      Size len = th->ArrayLen;
      if (len == 0 && !L->AllocFunc &&
          !(MLUA_OBJHEADER(array)->Info & GCFLAG_FRESH)) {
        /* A settled, empty array part: drop the buffer entirely */
        th->Array = NULL;
      } else {
        TrimRaw(L, array, len * sizeof(MLuaValue));
        MarkRaw(L, array);
        /* Slots at or beyond ArrayLen are nil by invariant */
        for (i = 0; i < len; i++) {
          MLuaGCMark(L, array[i]);
        }
      }
    }
    if (nodes) {
      MarkRaw(L, nodes);
    }
    /* Mark hash part */
    for (i = 0; i < nodeCap; i++) {
      if (!IsNil(nodes[i].Key) &&
          (!IsNil(nodes[i].Value) || !MLuaTableWeakDeadKey(nodes[i].Key))) {
        MLuaGCMark(L, nodes[i].Key);
        MLuaGCMark(L, nodes[i].Value);
      }
    }
    /* Mark forward table */
    MLuaGCMark(L, th->Forward);
    break;
  }
  case OBJTYPE_FUNCTION: {
    /* Mark closure's upvalues and prototype */
    MLuaClosure *cl = MLUA_CLOSURE(obj);
    Size i;
    /* Mark the prototype (a GC object in its own right) */
    if (cl->Proto) {
      MLuaGCMarkObject(L, MLUA_OBJHEADER(cl->Proto));
    }
    /* Mark upvalues */
    for (i = 0; i < cl->Proto->UpvaluesSize; i++) {
      MLuaUpvalue *uv = MLUA_CLOSURE_UPVALS(cl)[i];
      if (uv) {
        MLuaGCMarkObject(L, &uv->Header);
      }
    }
    break;
  }
  case OBJTYPE_PROTO: {
    /* Mark the prototype's GC references (source name, constants, nested
     * prototypes) and its owned raw buffers (code, pools, debug info). */
    MLuaProto *proto = (MLuaProto *)MLUA_OBJDATA(obj);
    Size i;
    if (!(obj->Info & GCFLAG_PACKED)) { /* packed parts live inside obj */
      MarkRaw(L, proto->Code);
      MarkRaw(L, proto->Constants);
      MarkRaw(L, proto->Protos);
      MarkRaw(L, proto->Upvalues);
#if MLUA_ENABLE_LINEINFO
      MarkRaw(L, proto->LineMap);
#endif
    }
    MLuaGCMark(L, proto->Source);
    for (i = 0; i < proto->ConstantsSize; i++) {
      MLuaGCMark(L, proto->Constants[i]);
    }
    for (i = 0; i < proto->ProtosSize; i++) {
      if (proto->Protos[i]) {
        MLuaGCMarkObject(L, MLUA_OBJHEADER(proto->Protos[i]));
      }
    }
    break;
  }
  case OBJTYPE_UPVALUE: {
    /* Mark upvalue contents */
    MLuaUpvalue *uv = MLUA_UPVALUE(obj);
    if (uv->Location) {
      MLuaGCMark(L, *uv->Location);
    }
    break;
  }
  case OBJTYPE_THREAD: {
    /* Mark the thread's full suspended context */
    MLuaThread *th = MLUA_THREAD(obj);
    Size i;
    L->GCSawThread = TRUE;
    if (th == L->CurrentThread) {
      /* The RUNNING thread's context lives in L's registers (marked as
       * roots); its Ctx snapshot here is stale — possibly holding buffer
       * pointers from before an earlier compaction. Don't touch it. */
      break;
    }
    /* The context buffers are owned raw allocations */
    MarkRaw(L, th->Ctx.EvalStack);
    MarkRaw(L, th->Ctx.Args);
    MarkRaw(L, th->Ctx.Frames);
    for (i = 0; i < th->Ctx.EvalTop; i++) { /* locals and operands */
      MLuaGCMark(L, th->Ctx.EvalStack[i]);
    }
    for (i = 0; i < th->Ctx.ArgsTop; i++) {
      MLuaGCMark(L, th->Ctx.Args[i]);
    }
    for (i = 0; i < th->Ctx.FrameTop; i++) {
      MLuaGCMark(L, th->Ctx.Frames[i].Func);
    }
    MLuaGCMark(L, th->ErrorValue);
    /* Mark open upvalues belonging to this thread */
    {
      MLuaUpvalue *uv = th->Ctx.OpenUpvalues;
      while (uv) {
        MLuaGCMarkObject(L, &uv->Header);
        uv = uv->U.Next;
      }
    }
    break;
  }
  default:
    /* Leaf types never reach the gray list */
    break;
  }
}

/* Pop and scan gray objects until none remain. Threading runs through the
 * Link word, which the compute-addresses phase rewrites afterwards for
 * every marked object, so no cleanup is owed beyond list hygiene. */
static void DrainGrayList(MLuaState *L) {
  while (L->GCGrayHead) {
    ScanGrayObject(L, GrayPop(L));
  }
}

void MLuaGCMark(MLuaState *L, MLuaValue value) {
  MLuaGCHeader *obj;

  /* Only heap pointers need marking */
  if (!IsPtr(value) || value == 0) {
    return;
  }

  obj = (MLuaGCHeader *)GetPtr(value);
  MLuaGCMarkObject(L, obj);
}

static void MarkRoots(MLuaState *L) {
  Size i;
  MLuaGCRef *ref;
  MLuaUpvalue *uv;

  /* Mark the value stack: every live frame's locals and operands, the
   * current frame's included, lie below EvalTop */
  for (i = 0; i < L->EvalTop; i++) {
    MLuaGCMark(L, L->EvalStack[i]);
  }

  /* Mark the open-upvalue list: the upvalue objects themselves are roots
   * while open (closures referencing them are found transitively, but an
   * upvalue between FindUpvalue and closure attachment must survive too) */
  for (uv = L->OpenUpvalues; uv != NULL; uv = uv->U.Next) {
    MLuaGCMarkObject(L, &uv->Header);
  }

  /* Mark Args values: every live window, not just the current frame's */
  for (i = 0; i < L->ArgsTop; i++) {
    MLuaGCMark(L, L->Args[i]);
  }

  /* Mark live call frames' functions */
  for (i = 0; i < L->FrameTop; i++) {
    MLuaGCMark(L, L->Frames[i].Func);
  }

  /* When a coroutine is running, the main thread's context is parked in
   * MainCtx and the resume chain is only reachable through it: mark both.
   * The THREAD scan case skips the running thread (its Ctx snapshot is
   * stale), so without the MarkRaw calls below a collection at a safepoint
   * INSIDE a running coroutine would free the buffers it executes on. */
  /* The running context's stacks (main's, or the running coroutine's) are
   * heap raws installed in L's registers; nothing else marks them. */
  MarkRaw(L, L->EvalStack);
  MarkRaw(L, L->Args);
  MarkRaw(L, L->Frames);
  if (L->CurrentThread) {
    struct MLuaThread *t;
    MarkRaw(L, L->MainCtx.EvalStack);
    MarkRaw(L, L->MainCtx.Args);
    MarkRaw(L, L->MainCtx.Frames);
    for (i = 0; i < L->MainCtx.EvalTop; i++) {
      MLuaGCMark(L, L->MainCtx.EvalStack[i]);
    }
    for (i = 0; i < L->MainCtx.ArgsTop; i++) {
      MLuaGCMark(L, L->MainCtx.Args[i]);
    }
    for (i = 0; i < L->MainCtx.FrameTop; i++) {
      MLuaGCMark(L, L->MainCtx.Frames[i].Func);
    }
    for (uv = L->MainCtx.OpenUpvalues; uv != NULL; uv = uv->U.Next) {
      MLuaGCMarkObject(L, &uv->Header);
    }
    for (t = L->CurrentThread; t != NULL; t = t->Resumer) {
      MLuaGCMarkObject(L, MLUA_OBJHEADER(t));
    }
  }

  /* Mark registry and globals */
  MLuaGCMark(L, L->Registry);
  MLuaGCMark(L, L->Globals);
  MLuaGCMark(L, L->SealedNames);

  /* The string intern table is WEAK: it never keeps a string alive by
   * itself. Unreachable strings are tombstoned during the update phase so
   * the open-addressing probe chains stay intact. The table's backing
   * ARRAY is state-owned, though, as is the light-function registry. */
  MarkRaw(L, L->StringTable);
  MarkRaw(L, L->LightFuncs);

  /* Mark all GCRefs from C code */
  for (ref = L->GCRefHead; ref != NULL; ref = ref->Next) {
    MLuaGCMark(L, ref->Value);
  }
}

static void SweepWeakStringEntries(MLuaState *L) {
  Size i;
  if (!L->StringTable) {
    return;
  }
  for (i = 0; i < L->StringTableCap; i++) {
    MLuaValue value = L->StringTable[i];
    if (IsPtr(value)) {
      MLuaGCHeader *obj = (MLuaGCHeader *)GetPtr(value);
      if (!(obj->Info & (GCFLAG_ROM | GCFLAG_MARKED))) {
        L->StringTable[i] = MLUA_FALSE;
      }
    }
  }
}

/* ========================================================================== */
/* Compute Addresses Phase                                                    */
/* ========================================================================== */

/*
 * Forwarding addresses live in the header's dedicated Link word
 * (Lisp-2's "extra field"), so computing addresses never clobbers object
 * data that the update phase still needs (upvalue Locations, closure
 * Protos, table headers, ...).
 *
 * Explicitly pinned objects never move and act as sliding barriers.
 * Ordinary RAW payloads are movable and reclaimed when their owners die.
 */

#define FORWARD_PTR(obj) ((void *)(L->HeapBase + (obj)->Link))
#define SET_FORWARD(obj, addr) ((obj)->Link = HEAP_OFFSET(L, (addr)))

static Bool IsPinned(MLuaGCHeader *obj) {
  return (obj->Info & GCFLAG_PINNED) != 0;
}

/*
 * Dead runs: the first object of every maximal run of garbage gets the heap
 * offset of the next live object (or of HeapTop) in its Link word -- dead
 * storage by now, the gray list is drained -- so the update and compact
 * walks cross the whole run in one step (NextAfterDead) instead of visiting
 * each dead object. Churn leaves thousands of dead temporaries per cycle
 * between a few hundred live objects; spans are untouched, so a walk by
 * span (MLuaGCVerifyHeap) still works.
 */
static U8 *NextAfterDead(MLuaState *L, MLuaGCHeader *dead, Size objSize) {
  U8 *next = L->HeapBase + dead->Link;
  return next > (U8 *)dead ? next : (U8 *)dead + objSize;
}

static Size ComputeAddresses(MLuaState *L) {
  U8 *scan;
  U8 *freePtr;
  U8 *heapEnd;
  MLuaGCHeader *obj;
  MLuaGCHeader *deadRun = NULL;
  Size objSize;
  Size firstObjOffset = MLuaFirstObjOffset(L);

  scan = L->HeapBase + firstObjOffset;
  freePtr = scan;
  heapEnd = L->HeapBase + L->HeapTop;

  while (scan < heapEnd) {
    obj = (MLuaGCHeader *)scan;
    objSize = MLuaObjectSize(obj);

    if (objSize == 0) {
      break; /* Corrupted or end of objects */
    }

    if (MLuaGCIsMarked(obj)) {
      if (deadRun) {
        SET_FORWARD(deadRun, scan); /* the run's skip target */
        deadRun = NULL;
      }
      if (IsPinned(obj)) {
        /* Live pin: stays in place; later objects slide to just past it */
        SET_FORWARD(obj, scan);
        freePtr = scan + objSize;
      } else {
        /* Store forwarding pointer */
        SET_FORWARD(obj, freePtr);
        freePtr += objSize;
      }
    } else if (!deadRun) {
      /* Unmarked objects — including DEAD pins (raw buffers whose owner
       * died, or transient scratch) — are garbage and slide away. */
      deadRun = obj;
    }

    scan += objSize;
  }
  if (deadRun) {
    SET_FORWARD(deadRun, heapEnd);
  }

  /* Return new heap top */
  return (Size)(freePtr - L->HeapBase);
}

/* ========================================================================== */
/* Update References Phase                                                    */
/* ========================================================================== */

/* Live pins carry their own offset as forwarding address (ComputeAddresses),
 * so only ROM objects -- outside the heap -- need a special case. */
static MLuaValue UpdateValue(MLuaState *L, MLuaValue value) {
  MLuaGCHeader *obj;
  U32 info;

  if (!IsPtr(value) || value == 0) {
    return value; /* Not a heap pointer */
  }
  obj = (MLuaGCHeader *)GetPtr(value);
  info = obj->Info;
  if (info & GCFLAG_ROM) {
    return value; /* ROM objects don't move */
  }
  if (!(info & GCFLAG_MARKED)) {
    return MLUA_NIL; /* Object is garbage, return nil */
  }
  return MakePtr(FORWARD_PTR(obj));
}

/* Update a raw pointer to a GC header (not wrapped in MLuaValue) */
static void *UpdatePtr(MLuaState *L, void *ptr) {
  MLuaGCHeader *obj = (MLuaGCHeader *)ptr;
  U32 info;

  if (!ptr) {
    return NULL;
  }
  info = obj->Info;
  if (info & GCFLAG_ROM) {
    return ptr; /* ROM objects don't move */
  }
  if (!(info & GCFLAG_MARKED)) {
    return NULL; /* Object is garbage */
  }
  return FORWARD_PTR(obj);
}

/* Update a pointer to object DATA (header-prefixed), e.g. MLuaProto* */
static void *UpdateDataPtr(MLuaState *L, void *dataPtr) {
  MLuaGCHeader *newHdr;

  if (!dataPtr) {
    return NULL;
  }

  newHdr = (MLuaGCHeader *)UpdatePtr(L, MLUA_OBJHEADER(dataPtr));
  return newHdr ? MLUA_OBJDATA(newHdr) : NULL;
}

/*
 * Open upvalues alias a thread's value stack (locals live on it), which
 * moves like any raw buffer. Rebase their Location pointers in a pass of their own, after
 * forwarding addresses are known but BEFORE UpdateReferences rewrites any
 * link: the upvalue chains (uv->U.Next, L->OpenUpvalues, Ctx.OpenUpvalues)
 * are still the pre-move pointers here, so walking them reads live objects.
 * (Walking them during the update pass instead reads chains that are half
 * remapped to not-yet-populated destinations.)
 */
static void RebaseUpvalueChain(MLuaState *L, MLuaUpvalue *uv,
                               MLuaValue *oldLocals, Size size) {
  MLuaValue *newLocals = (MLuaValue *)UpdateDataPtr(L, oldLocals);
  if (!newLocals || newLocals == oldLocals) {
    return;
  }
  for (; uv != NULL; uv = uv->U.Next) {
    if (uv->Location >= oldLocals && uv->Location < oldLocals + size) {
      uv->Location = newLocals + (uv->Location - oldLocals);
    }
  }
}

static void RebaseOpenUpvalues(MLuaState *L) {
  U8 *scan, *heapEnd;
  RebaseUpvalueChain(L, L->OpenUpvalues, L->EvalStack, L->EvalStackSize);
  if (L->CurrentThread) {
    RebaseUpvalueChain(L, L->MainCtx.OpenUpvalues, L->MainCtx.EvalStack,
                       L->MainCtx.EvalStackSize);
  }
  if (!L->GCSawThread) {
    return; /* no parked coroutine was marked: skip the heap walk */
  }
  scan = L->HeapBase + MLuaFirstObjOffset(L);
  heapEnd = L->HeapBase + L->HeapTop;
  while (scan < heapEnd) {
    MLuaGCHeader *obj = (MLuaGCHeader *)scan;
    Size objSize = MLUA_OBJSPAN(obj);
    if (objSize == 0) {
      break;
    }
    if ((obj->Info & GCFLAG_MARKED) && MLUA_OBJTYPE(obj) == OBJTYPE_THREAD) {
      MLuaThread *th = MLUA_THREAD(obj);
      if (th != L->CurrentThread && th->Ctx.EvalStack) {
        RebaseUpvalueChain(L, th->Ctx.OpenUpvalues, th->Ctx.EvalStack,
                           th->Ctx.EvalStackSize);
      }
    }
    scan += objSize;
  }
}

static void UpdateReferences(MLuaState *L) {
  Size i;
  MLuaGCRef *ref;

  /* Update EvalStack values */
  for (i = 0; i < L->EvalTop; i++) {
#ifdef MLUA_GC_TRACE
    if (IsPtr(L->EvalStack[i]) &&
        !MLuaGCIsMarked((MLuaGCHeader *)GetPtr(L->EvalStack[i]))) {
      GC_TRACE("[gc] !! EvalStack[%lu] unmarked (type 0x%x)\n",
               (unsigned long)i,
               MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(L->EvalStack[i])));
    }
#endif
    L->EvalStack[i] = UpdateValue(L, L->EvalStack[i]);
  }

  /* Re-link the open-upvalue list head (upvalue objects may move) */
  L->OpenUpvalues = (struct MLuaUpvalue *)UpdatePtr(L, L->OpenUpvalues);

  /* Update every live Args window, not only the current frame's window. */
  for (i = 0; i < L->ArgsTop; i++) {
    L->Args[i] = UpdateValue(L, L->Args[i]);
  }

  /* Update registry and globals */
  L->Registry = UpdateValue(L, L->Registry);
  L->Globals = UpdateValue(L, L->Globals);
  L->SealedNames = UpdateValue(L, L->SealedNames);

  /* Update string table entries (weak: dead strings become tombstones).
   * MLUA_FALSE keeps the linear-probe chain walkable — lookups skip
   * non-pointer slots — and resize drops tombstones when rehashing. */
  if (L->StringTable) {
    for (i = 0; i < L->StringTableCap; i++) {
      MLuaValue v = L->StringTable[i];
      if (!IsNil(v) && IsPtr(v)) {
        MLuaValue updated = UpdateValue(L, v);
        L->StringTable[i] = IsNil(updated) ? MLUA_FALSE : updated;
      }
    }
  }

  /* Update GCRefs */
  for (ref = L->GCRefHead; ref != NULL; ref = ref->Next) {
    ref->Value = UpdateValue(L, ref->Value);
  }

  /* Update references inside objects */
  {
    U8 *scan;
    U8 *heapEnd;
    Size firstObjOffset = MLuaFirstObjOffset(L);
    scan = L->HeapBase + firstObjOffset;
    heapEnd = L->HeapBase + L->HeapTop;

    while (scan < heapEnd) {
      MLuaGCHeader *obj = (MLuaGCHeader *)scan;
      Size objSize = MLuaObjectSize(obj);
      U8 objType;

      if (objSize == 0) {
        break;
      }

      if (!MLuaGCIsMarked(obj)) {
        scan = NextAfterDead(L, obj, objSize);
        continue;
      }

      objType = MLUA_OBJTYPE(obj);

      switch (objType) {
      case OBJTYPE_TABLE: {
        MLuaTableHeader *th = MLUA_TABLEHEADER(obj);
        MLuaValue *array = th->Array;
        MLuaTableNode *nodes = th->Nodes;
        Size nodeCap = MLuaTableNodeCap(th);
        Size i;
        /* Contents are updated through the OLD buffer (they move with it);
         * the buffer pointers are then remapped to the new locations. Typed
         * (NUM) arrays hold raw floats: nothing inside to update, but the
         * buffer pointer remap below still applies. */
#if MLUA_TABLE_NUM_ARRAYS
        if (MLuaTableArrayKind(th) != MLUA_TABLE_ARRAY_NUM)
#endif
        {
          for (i = 0; i < th->ArrayLen; i++) {
            array[i] = UpdateValue(L, array[i]);
          }
        }
        MLuaTableSweepDeadKeys(th);
        for (i = 0; i < nodeCap; i++) {
          MLuaValue oldKey = nodes[i].Key;
          nodes[i].Key = UpdateValue(L, oldKey);
          nodes[i].Value = UpdateValue(L, nodes[i].Value);
          /* A key that hashes by ADDRESS (tables, closures, threads, heap
           * floats - anything but content-hashed strings and value-hashed
           * int boxes) lands in a slot chosen from its pre-move address;
           * once the compactor relocates it, lookups probe the wrong chain.
           * Flag the table so it re-slots (or scans linearly) on next use.
           * Classify via the OLD pointer: it is still intact during this
           * phase, whereas the new value points at the post-compact address
           * whose memory is not populated yet. */
          if (nodes[i].Key != oldKey && IsPtr(oldKey)) {
            U8 keyType = MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(oldKey));
            if (keyType != OBJTYPE_STRING && keyType != OBJTYPE_INT) {
              MLUA_GCSETFLAG(obj, GCFLAG_HASHSTALE);
            }
          }
        }
        th->Forward = UpdateValue(L, th->Forward);
        th->Array = (MLuaValue *)UpdateDataPtr(L, array);
        th->Nodes = (MLuaTableNode *)UpdateDataPtr(L, nodes);
        break;
      }
      case OBJTYPE_FUNCTION: {
        MLuaClosure *cl = MLUA_CLOSURE(obj);
        Size i;
        /* Read the count through the OLD proto (still intact this phase) */
        Size n = cl->Proto->UpvaluesSize;
        cl->Proto = (MLuaProto *)UpdateDataPtr(L, cl->Proto);
        for (i = 0; i < n; i++) {
          MLuaUpvalue **uvPtr = &MLUA_CLOSURE_UPVALS(cl)[i];
          if (*uvPtr) {
            *uvPtr = (MLuaUpvalue *)UpdatePtr(L, *uvPtr);
          }
        }
        break;
      }
      case OBJTYPE_PROTO: {
        MLuaProto *proto = (MLuaProto *)MLUA_OBJDATA(obj);
        Size i;
        proto->Source = UpdateValue(L, proto->Source);
        for (i = 0; i < proto->ConstantsSize; i++) {
          proto->Constants[i] = UpdateValue(L, proto->Constants[i]);
        }
        for (i = 0; i < proto->ProtosSize; i++) {
          proto->Protos[i] = (MLuaProto *)UpdateDataPtr(L, proto->Protos[i]);
        }
        /* Remap the owned raw buffers (movable; the VM re-derives pc from
         * Code at every safepoint/frame reload) */
        if (obj->Info & GCFLAG_PACKED) {
          /* Interior parts move with the object by the same delta; a
           * part outside it (execute-in-place code / line map in an
           * immutable image) stays where it is */
          IPtr delta = (IPtr)((U8 *)FORWARD_PTR(obj) - (U8 *)obj);
          U8 *lo = (U8 *)obj, *hi = (U8 *)obj + MLUA_OBJSPAN(obj);
#define MLUA_REBASE_PART(ptr, type)                                            \
  if ((U8 *)(ptr) >= lo && (U8 *)(ptr) < hi) {                                 \
    ptr = (type)(void *)((U8 *)(ptr) + delta);                                 \
  }
          MLUA_REBASE_PART(proto->Code, U8 *);
          MLUA_REBASE_PART(proto->Constants, MLuaValue *);
          MLUA_REBASE_PART(proto->Protos, MLuaProto **);
          MLUA_REBASE_PART(proto->Upvalues, MLuaUpvalDesc *);
#if MLUA_ENABLE_LINEINFO
          MLUA_REBASE_PART(proto->LineMap, U8 *);
#endif
#undef MLUA_REBASE_PART
        } else {
          proto->Code = (U8 *)UpdateDataPtr(L, proto->Code);
          proto->Constants = (MLuaValue *)UpdateDataPtr(L, proto->Constants);
          proto->Protos = (MLuaProto **)UpdateDataPtr(L, proto->Protos);
          proto->Upvalues =
              (MLuaUpvalDesc *)UpdateDataPtr(L, proto->Upvalues);
#if MLUA_ENABLE_LINEINFO
          proto->LineMap = UpdateDataPtr(L, proto->LineMap);
#endif
        }
        break;
      }
      case OBJTYPE_UPVALUE: {
        MLuaUpvalue *uv = MLUA_UPVALUE(obj);
        if (!(obj->Info & GCFLAG_UVOPEN)) {
          /* Closed upvalue: update the value AND recompute the
           * self-pointer against the object's post-move address */
          MLuaUpvalue *newUv = (MLuaUpvalue *)FORWARD_PTR(obj);
          uv->U.Closed = UpdateValue(L, uv->U.Closed);
          uv->Location = &newUv->U.Closed;
        } else {
          /* Open upvalues' Location points into a value stack: main's
           * never moves, and coroutines' were rebased by
           * RebaseOpenUpvalues. The Next chain may move, though. */
          uv->U.Next = (MLuaUpvalue *)UpdatePtr(L, uv->U.Next);
        }
        break;
      }
      case OBJTYPE_THREAD: {
        MLuaThread *th = MLUA_THREAD(obj);
        Size i;

        if (th == L->CurrentThread) {
          /* The RUNNING thread's buffers are L's live arrays: its contents
           * and pointers are handled at the root level (its Ctx snapshot is
           * stale and gets overwritten by SaveCtx on suspend). Updating it
           * here too would double-update values — unsafe mid-cycle. */
          th->Resumer = (struct MLuaThread *)UpdateDataPtr(L, th->Resumer);
          break;
        }

        /* Contents are updated through the OLD buffers (they move with
         * their buffer); pointers are remapped afterwards. */
        for (i = 0; i < th->Ctx.EvalTop; i++) {
          th->Ctx.EvalStack[i] = UpdateValue(L, th->Ctx.EvalStack[i]);
        }
        for (i = 0; i < th->Ctx.ArgsTop; i++) {
          th->Ctx.Args[i] = UpdateValue(L, th->Ctx.Args[i]);
        }
        for (i = 0; i < th->Ctx.FrameTop; i++) {
          th->Ctx.Frames[i].Func = UpdateValue(L, th->Ctx.Frames[i].Func);
        }
        th->ErrorValue = UpdateValue(L, th->ErrorValue);

        /* Open upvalues into this buffer were rebased before any link was
         * rewritten (RebaseOpenUpvalues). */
        th->Ctx.EvalStack = (MLuaValue *)UpdateDataPtr(L, th->Ctx.EvalStack);
        th->Ctx.Args = (MLuaValue *)UpdateDataPtr(L, th->Ctx.Args);
        th->Ctx.Frames = (MLuaFrame *)UpdateDataPtr(L, th->Ctx.Frames);
        th->Ctx.OpenUpvalues =
            (struct MLuaUpvalue *)UpdatePtr(L, th->Ctx.OpenUpvalues);
        th->Resumer = (struct MLuaThread *)UpdateDataPtr(L, th->Resumer);
        break;
      }
      default:
        break;
      }

      scan += objSize;
    }
  }

  /* State-owned raw buffers move like everything else: remap their roots */
  L->StringTable = (MLuaValue *)UpdateDataPtr(L, L->StringTable);
  L->LightFuncs = (void **)UpdateDataPtr(L, L->LightFuncs);

  /* Live execution registers and saved contexts */
  for (i = 0; i < L->FrameTop; i++) {
    L->Frames[i].Func = UpdateValue(L, L->Frames[i].Func);
  }
  if (L->CurrentThread) {
    /* Main's context is parked: update its contents through the old
     * buffers, then remap the buffers themselves. */
    for (i = 0; i < L->MainCtx.EvalTop; i++) {
      L->MainCtx.EvalStack[i] = UpdateValue(L, L->MainCtx.EvalStack[i]);
    }
    for (i = 0; i < L->MainCtx.ArgsTop; i++) {
      L->MainCtx.Args[i] = UpdateValue(L, L->MainCtx.Args[i]);
    }
    for (i = 0; i < L->MainCtx.FrameTop; i++) {
      L->MainCtx.Frames[i].Func = UpdateValue(L, L->MainCtx.Frames[i].Func);
    }
    L->MainCtx.OpenUpvalues =
        (struct MLuaUpvalue *)UpdatePtr(L, L->MainCtx.OpenUpvalues);
    L->MainCtx.EvalStack = (MLuaValue *)UpdateDataPtr(L, L->MainCtx.EvalStack);
    L->MainCtx.Args = (MLuaValue *)UpdateDataPtr(L, L->MainCtx.Args);
    L->MainCtx.Frames = (MLuaFrame *)UpdateDataPtr(L, L->MainCtx.Frames);
    L->CurrentThread =
        (struct MLuaThread *)UpdateDataPtr(L, L->CurrentThread);
  }

  /* The running context's stack buffers move like any raw (open upvalue
   * Locations into them were rebased before this pass) */
  L->EvalStack = (MLuaValue *)UpdateDataPtr(L, L->EvalStack);
  L->Args = (MLuaValue *)UpdateDataPtr(L, L->Args);
  L->Frames = (MLuaFrame *)UpdateDataPtr(L, L->Frames);
}

/* ========================================================================== */
/* Compact Phase                                                              */
/* ========================================================================== */

static void Compact(MLuaState *L, Size newHeapTop) {
  U8 *scan;
  U8 *heapEnd;
  MLuaGCHeader *obj;
  Size objSize;
  U8 *newAddr;
  Size firstObjOffset = MLuaFirstObjOffset(L);

  /*
   * The compacted heap must stay WALKABLE: every byte below HeapTop belongs
   * to some header-prefixed span. Sliding stops short of live pins, which
   * would leave unwritten gap bytes the next walk misreads as headers — so
   * each gap is plugged: with a filler RAW header (unmarked, unpinned: it
   * reads as garbage and heals away next cycle), or, when the gap is
   * smaller than a header, by extending the previously placed object's
   * span. A sub-header gap always has a predecessor: with nothing placed
   * yet the gap consists of whole dead objects (each >= header size).
   */
  U8 *lastEnd = L->HeapBase + firstObjOffset;
  MLuaGCHeader *lastPlaced = NULL;

  scan = L->HeapBase + firstObjOffset;
  heapEnd = L->HeapBase + L->HeapTop;

  while (scan < heapEnd) {
    obj = (MLuaGCHeader *)scan;
    objSize = MLuaObjectSize(obj);

    if (objSize == 0) {
      break;
    }

    if (!MLuaGCIsMarked(obj)) {
      /* Garbage (dead pins included): jump the whole dead run. Safe while
       * sliding: every placement so far ends at or below scan, so the run
       * header still holds its skip target */
      scan = NextAfterDead(L, obj, objSize);
      continue;
    }

    if (IsPinned(obj)) {
      if (MLuaGCIsMarked(obj)) {
        /* Live pin: plug the gap between the last placement and it */
        Size gap = (Size)(scan - lastEnd);
        if (gap >= sizeof(MLuaGCHeader)) {
          MLuaGCHeader *filler = (MLuaGCHeader *)lastEnd;
          /* unpinned+unmarked => garbage */
          filler->Info = MLUA_GCINFO(OBJTYPE_RAW, gap);
          filler->Link = 0;
        } else if (gap > 0 && lastPlaced) {
          MLuaGCSetSpan(lastPlaced, MLUA_OBJSPAN(lastPlaced) + gap);
        }
        ClearMarked(obj);
        lastEnd = scan + objSize;
        lastPlaced = obj;
      }
      /* Dead pin: abandoned; later placements slide over it */
    } else if (MLuaGCIsMarked(obj)) {
      newAddr = FORWARD_PTR(obj);

      if (newAddr != (void *)scan) {
        /* Move the object */
        MemMove(newAddr, scan, objSize);
      }

      /* Clear mark bit on the moved object */
      ClearMarked((MLuaGCHeader *)newAddr);
      lastEnd = (U8 *)newAddr + objSize;
      lastPlaced = (MLuaGCHeader *)newAddr;
    }

    scan += objSize;
  }

  /* Update heap top */
  L->HeapTop = newHeapTop;
}

/* ========================================================================== */
/* Full Collection                                                            */
/* ========================================================================== */

void MLuaTableSweepDeadKeys(MLuaTableHeader *th) {
  MLuaTableNode *nodes = MLuaTableNodeData(th);
  Size cap = MLuaTableNodeCap(th);
  Size i;
  for (i = 0; i < cap; i++) {
    MLuaValue key = nodes[i].Key;
    if (IsNil(nodes[i].Value) && MLuaTableWeakDeadKey(key) &&
        !(((MLuaGCHeader *)GetPtr(key))->Info & (GCFLAG_MARKED | GCFLAG_ROM))) {
      /* Keep the probe chain occupied without retaining a dangling pointer.
       * A nil key with a non-nil value cannot be a language table entry. */
      nodes[i].Key = MLUA_NIL;
      nodes[i].Value = MLUA_FALSE;
    }
  }
}

void MLuaGCCollect(MLuaState *L) {
  Size newHeapTop;

  if (!L) {
    return;
  }

  /* Vector mode shares the graph mark but does not move objects. Weak string
   * entries are tombstoned before dead blocks are returned to the allocator. */
  L->MoveEpoch++;
  L->GCSawThread = FALSE;
  if (L->AllocFunc) {
    L->GCCycleCount++;
    L->GCPhase = GC_PHASE_MARK;
    MarkRoots(L);
    DrainGrayList(L);
    SweepWeakStringEntries(L);
    L->GCPhase = GC_PHASE_COMPACT;
    MLuaVectorSweep(L);
    L->GCPhase = GC_PHASE_IDLE;
    (void)MLuaStringTableShrink(L);
    L->GCThreshold = MLuaNextGCThreshold(L, L->HeapTop);
    L->GCPending = FALSE;
    return;
  }

  L->GCCycleCount++;

  L->GCPhase = GC_PHASE_MARK;

GC_TRACE("[gc] mark (top=%lu)\n", (unsigned long)L->HeapTop);
#ifdef MLUA_GC_TRACE
  MLuaGCVerifyHeap(L, "mark-start");
#endif

  /* Phase 1: Mark all reachable objects. Roots go gray; the drain scans
   * the graph iteratively (any pre-collection stray marks drain too). */
  MarkRoots(L);
  DrainGrayList(L);

  L->GCPhase = GC_PHASE_COMPUTE;
GC_TRACE("[gc] compute%s\n", "");

  /* Phase 2: Compute new addresses */
  newHeapTop = ComputeAddresses(L);

  L->GCPhase = GC_PHASE_UPDATE;
GC_TRACE("[gc] update (newtop=%lu)\n", (unsigned long)newHeapTop);
#ifdef MLUA_GC_TRACE
  MLuaGCVerifyHeap(L, "after-compute");
#endif

  /* Phase 3: Update all references (open upvalue Locations first) */
  RebaseOpenUpvalues(L);
  UpdateReferences(L);

  L->GCPhase = GC_PHASE_COMPACT;
GC_TRACE("[gc] compact%s\n", "");
#ifdef MLUA_GC_TRACE
  MLuaGCVerifyHeap(L, "after-update");
#endif

  /* Phase 4: Move objects */
  Compact(L, newHeapTop);

  L->GCPhase = GC_PHASE_IDLE;
GC_TRACE("[gc] done (top=%lu)\n", (unsigned long)L->HeapTop);
#ifdef MLUA_GC_TRACE
  MLuaGCVerifyHeap(L, "collect-end");
#endif

  /* A weak string table can be mostly tombstones after update/compact;
   * install a smaller backing array when so. The abandoned old array is
   * ordinary unreachable garbage: leaving it for the next allocation-driven
   * cycle costs a bounded, table-sized sliver of heap for a while, whereas
   * recursing into a second full collection here doubled the worst-case GC
   * pause (mark + three heap walks, twice) just to reclaim that one buffer. */
  (void)MLuaStringTableShrink(L);

  /* Update GC threshold based on live growth, not total heap capacity. */
  L->GCThreshold = MLuaNextGCThreshold(L, L->HeapTop);
  L->GCPending = FALSE;
}

Bool MLuaGCStep(MLuaState *L) {
  /* For now, just do a full collection */
  MLuaGCCollect(L);
  return TRUE;
}
