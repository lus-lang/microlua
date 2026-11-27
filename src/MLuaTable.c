/*
 * MicroLua - MLuaTable.c
 * Bifurcated table implementation
 */

#include "MLuaTable.h"
#include "MLuaGC.h"
#include "MLuaInternal.h"
#include "MLuaString.h"

/* ========================================================================== */
/* Hash Utilities                                                             */
/* ========================================================================== */

/* Hash-part capacities are powers of two by construction (stored as a
 * log2), so every probe uses `hash & (cap - 1)` - the eZ80 has no divider,
 * and even hosted CPUs pay 20+ cycles for the integer modulo this replaces. */

/* Word mixing for integer/pointer keys: Knuth multiplicative by default,
 * a multiply-free xor-shift under MLUA_HASH_SHIFT_XOR (see MLuaConfig.h). */
#if MLUA_HASH_SHIFT_XOR
static U32 HashWord(U32 w) {
  w ^= w >> 16;
  w ^= (w << 7);
  w ^= w >> 9;
  return w;
}
#else
/* Multiplicative hashing is a bijection on the low bits the probe mask
 * keeps, so dense integer ranges never collide. */
static U32 HashWord(U32 w) { return w * 2654435761U; }
#endif

/* Fold a value word to 32 bits for hashing */
#if MLUA_PTR_SIZE == 8
#define FoldWord(v) ((U32)(v) ^ (U32)((v) >> 32))
#else
#define FoldWord(v) ((U32)(v))
#endif

static U32 HashValue(MLuaValue key) {
  if (IsPtr(key)) {
    MLuaGCHeader *gch = (MLuaGCHeader *)GetPtr(key);
    U8 type = MLUA_OBJTYPE(gch);
    if (type == OBJTYPE_STRING) {
      return MLUA_STRHEADER(gch)->Hash; /* precomputed at interning */
    }
#if MLUA_PTR_SIZE != 8
    if (type == OBJTYPE_INT) {
      /* by value: KeyEqual matches distinct boxes of one integer */
      return HashWord((U32)MLUA_INTBOX(gch)->Value);
    }
#endif
    /* Identity-hashed object: drop the alignment bits that are zero in
     * every address, or only one slot in MLUA_ALIGNMENT would be used. */
    return HashWord((U32)((UPtr)gch >> 3));
  }
  /* Immediates (inline ints, short strings, booleans, NaN-boxed floats)
   * are canonical, so their bits are their identity. Short strings never
   * exist as heap strings, so they need no content hash. */
  return HashWord(FoldWord(key) >> TAG_BITS); /* tag bits are constant */
}

/* ========================================================================== */
/* Table Creation                                                             */
/* ========================================================================== */

MLuaValue MLuaTableNew(MLuaState *L) { return MLuaTableNewSized(L, 0, 0); }

/* Entries a hash part of 2^log slots holds before it must grow. Linear
 * probing over at most 8 slots stays cheap even when full (every probe loop
 * is bounded by the capacity), so small parts fill completely - a two-field
 * record costs two nodes, not four. Larger parts keep a 75% load factor. */
static Size NodeFits(U32 log) {
  Size cap = (Size)1 << log;
  return cap <= 8 ? cap : cap - (cap >> 2);
}

/* Smallest log2 capacity that holds `entries` entries; FALSE if too big */
static Bool NodeLogFor(Size entries, U32 *out) {
  U32 log = 0;
  while (NodeFits(log) < entries) {
    if (++log > MLUA_TABLE_MAX_NODE_LOG) {
      return FALSE;
    }
  }
  *out = log;
  return TRUE;
}

/* Allocate and install an empty hash part of 2^log slots. The table's
 * previous part, if any, must already have been read out by the caller. */
static MLuaTableNode *HashAlloc(MLuaState *L, MLuaTableHeader *th, U32 log) {
  Size cap = (Size)1 << log;
  Size i;
  MLuaTableNode *nodes =
      (MLuaTableNode *)MLuaAllocNC(L, cap * sizeof(MLuaTableNode));
  if (!nodes) {
    return NULL;
  }
  for (i = 0; i < cap; i++) {
    nodes[i].Key = MLUA_NIL;
    nodes[i].Value = MLUA_NIL;
  }
  MLuaTableSetNodes(th, nodes, log);
  return nodes;
}

/* Allocate a generic array buffer for at least `slots` values, copying the
 * first `keep` from `old` and nil-filling the rest of the buffer's REAL
 * capacity (alignment can round it up by a slot on 32-bit targets: the GC
 * scans whatever the span says, so every slot must be initialized). */
static MLuaValue *ArrayAlloc(MLuaState *L, Size slots, const MLuaValue *old,
                             Size keep) {
  Size bytes, cap, i;
  MLuaValue *array;
  if (!MLuaSizeMul(slots, sizeof(MLuaValue), &bytes)) {
    return NULL;
  }
  array = (MLuaValue *)MLuaAllocNC(L, bytes);
  if (!array) {
    return NULL;
  }
  MLUA_GCSETFLAG(MLUA_OBJHEADER(array), GCFLAG_FRESH);
  cap = MLuaTableBufferBytes(array) / sizeof(MLuaValue);
  for (i = 0; i < keep; i++) {
    array[i] = old[i];
  }
  for (; i < cap; i++) {
    array[i] = MLUA_NIL;
  }
  return array;
}

MLuaValue MLuaTableNewSized(MLuaState *L, Size arrayHint, Size hashHint) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;

  gch = MLuaAllocObjectNC(L, OBJTYPE_TABLE, sizeof(MLuaTableHeader));
  if (!gch) {
    L->ErrorMsg = MLUA_E(4, "out of memory"); /* nil + ErrorMsg: callers raise */
    return MLUA_NIL;
  }
  th = MLUA_TABLEHEADER(gch);
  th->Forward = MLUA_NIL;
  th->Array = NULL;
  th->Nodes = NULL;
  th->ArrayLen = 0;
  th->NodeState = 0;

  /* Hints are best-effort: a failed pre-allocation leaves a valid table
   * that grows on demand. */
  if (arrayHint > 0 && arrayHint <= MLUA_GC_MAX_SPAN / sizeof(MLuaValue)) {
    th->Array = ArrayAlloc(L, arrayHint, NULL, 0);
  }
  if (hashHint > 0) {
    U32 log;
    if (NodeLogFor(hashHint, &log)) {
      (void)HashAlloc(L, th, log);
    }
  }
  return MakePtr(gch);
}

/* ========================================================================== */
/* Array Part Operations                                                      */
/* ========================================================================== */

static Bool IsPositiveInt(MLuaValue key, Size *index) {
  I32 i;

  /* Use the full integer value (inline or boxed) so a large positive key is
   * treated identically on every target: MicroLua rejects array holes by
   * design, so t[huge] is a runtime error on both the tagging and NaN-boxing
   * paths, never silently a hash-part key on one and an error on the other. */
  if (!IsInt(key)) {
    return FALSE;
  }

  i = MLuaGetIntVal(key);
  if (i > 0) {
    *index = (Size)i;
    return TRUE;
  }

  return FALSE;
}

/* Grow the generic array part to at least newSize slots. A buffer at the
 * constrained heap's tail extends in place; otherwise the live prefix is
 * copied (slots at or beyond ArrayLen are nil by invariant). */
static Bool ArrayGrow(MLuaState *L, MLuaTableHeader *th, Size newSize) {
  MLuaValue *array = th->Array;
  Size oldCap = MLuaTableArrayCap(th);
  Size bytes;

  if (newSize > MLUA_GC_MAX_SPAN / sizeof(MLuaValue)) {
    L->ErrorMsg = MLUA_E(42, "table overflow");
    return FALSE;
  }
  bytes = newSize * sizeof(MLuaValue);
  if (array && MLuaAllocGrowTail(L, array, bytes)) {
    Size cap = MLuaTableArrayCap(th), i;
    for (i = oldCap; i < cap; i++) {
      array[i] = MLUA_NIL;
    }
    return TRUE;
  }
  array = ArrayAlloc(L, newSize, array, th->ArrayLen);
  if (!array) {
    L->ErrorMsg = MLUA_E(4, "out of memory");
    return FALSE;
  }
  th->Array = array;
  return TRUE;
}

#if MLUA_TABLE_NUM_ARRAYS
/* ========================================================================== */
/* Typed (raw MLUA_FLOAT) Array Part                                          */
/* ========================================================================== */
/*
 * A NUM-kind array stores raw floats in an external buffer; the table's
 * ArrayLen stays 0 so every generic array fast path (which gates on
 * `index <= ArrayLen`) falls through to the kind-aware routes here without
 * any change to its own code. The real length lives in the buffer.
 */

typedef struct {
  U32 Len;          /* element count (the # of the array part) */
  MLUA_FLOAT Data[]; /* raw elements */
} MLuaTableNumArray;

static MLuaTableNumArray *TypedArray(MLuaTableHeader *th) {
  return (MLuaTableNumArray *)MLuaTableArrayData(th);
}

static Size TypedLen(MLuaTableHeader *th) {
  return (Size)TypedArray(th)->Len;
}

/* Element capacity of the typed buffer, from its span */
static Size TypedCap(MLuaTableHeader *th) {
  return (MLuaTableBufferBytes(th->Array) - sizeof(MLuaTableNumArray)) /
         sizeof(MLUA_FLOAT);
}

/* Heap float box (never an int): the only value a NUM array stores as-is */
static Bool IsHeapNumber(MLuaValue v) {
  return IsPtr(v) &&
         MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(v)) == OBJTYPE_NUMBER;
}

static MLUA_FLOAT HeapNumberValue(MLuaValue v) {
  return MLUA_NUMBER((MLuaGCHeader *)GetPtr(v))->Value;
}

/* Materialize element `index` (1-based, must be in range) as a value.
 * Canonicalizing: integral floats come back as plain ints (allocation-free);
 * others box. On OOM returns nil with L->ErrorMsg set. */
static MLuaValue TypedArrayGet(MLuaState *L, MLuaTableHeader *th,
                               Size index) {
  return MLuaMakeNumber(L, (double)TypedArray(th)->Data[index - 1]);
}

static Bool TypedArrayGrow(MLuaState *L, MLuaTableHeader *th, Size newSize) {
  MLuaTableNumArray *oldBuf = TypedArray(th);
  MLuaTableNumArray *newBuf;
  Size i;
  Size dataBytes;
  Size totalBytes;

  if (newSize > MLUA_GC_MAX_SPAN / sizeof(MLUA_FLOAT) ||
      !MLuaSizeMul(newSize, sizeof(MLUA_FLOAT), &dataBytes) ||
      !MLuaSizeAdd(sizeof(MLuaTableNumArray), dataBytes, &totalBytes)) {
    return FALSE;
  }
  if (MLuaAllocGrowTail(L, oldBuf, totalBytes)) {
    return TRUE;
  }
  newBuf = (MLuaTableNumArray *)MLuaAllocNC(L, totalBytes);
  if (!newBuf) {
    return FALSE;
  }
  MLUA_GCSETFLAG(MLUA_OBJHEADER(newBuf), GCFLAG_FRESH);
  newBuf->Len = oldBuf->Len;
  for (i = 0; i < (Size)oldBuf->Len; i++) {
    newBuf->Data[i] = oldBuf->Data[i];
  }
  th->Array = (MLuaValue *)newBuf;
  return TRUE;
}

/* One-way in-place demotion NUM -> LOCKED generic slots. Boxes every element
 * first, installs atomically after; on OOM the table is untouched. */
static Bool TypedArrayDemote(MLuaState *L, MLuaTableHeader *th) {
  MLuaTableNumArray *buf = TypedArray(th);
  Size len = (Size)buf->Len;
  Size cap = TypedCap(th);
  MLuaValue *newArray;
  Size i;

  if (cap < len) {
    cap = len; /* defensive; capacity always covers the length */
  }
  /* Nil-filled to the buffer's real capacity; the boxing loop overwrites
   * the live prefix. */
  newArray = ArrayAlloc(L, cap, NULL, 0);
  if (!newArray) {
    return FALSE;
  }
  for (i = 0; i < len; i++) {
    /* Allocations never collect (GCPending only), so buf cannot move
     * while this loop boxes its elements. */
    newArray[i] = MLuaMakeNumber(L, (double)buf->Data[i]);
    if (IsNil(newArray[i]) && L->ErrorMsg) {
      return FALSE; /* abandoned newArray is unreachable garbage */
    }
  }
  th->Array = newArray;
  th->ArrayLen = (U32)len;
  MLuaTableSetArrayKind(th, MLUA_TABLE_ARRAY_LOCKED);
  return TRUE;
}

/* Can `v` live in a NUM array without changing observable value? Heap
 * floats always; integers only when MLUA_FLOAT holds them exactly. */
static Bool TypedArrayAccepts(MLuaValue v, MLUA_FLOAT *out) {
  if (IsHeapNumber(v)) {
    *out = HeapNumberValue(v);
    return TRUE;
  }
  if (IsInt(v)) {
    I32 i = MLuaGetIntVal(v);
    MLUA_FLOAT f = (MLUA_FLOAT)i;
    if ((I32)f == i) {
      *out = f;
      return TRUE;
    }
  }
  return FALSE;
}

static Bool ArraySet(MLuaState *L, MLuaTableHeader *th, Size index,
                     MLuaValue value);

/* Store into a NUM array; demotes (then stores generically) when the value
 * doesn't fit the representation. Mirrors ArraySet's contract, including
 * the hole error message. */
static Bool TypedArraySet(MLuaState *L, MLuaTableHeader *th, Size index,
                          MLuaValue value) {
  MLuaTableNumArray *buf = TypedArray(th);
  Size len = (Size)buf->Len;
  MLUA_FLOAT f;

  if (index > len + 1) {
    if (IsNil(value)) {
      return TRUE; /* no-op delete of an absent element */
    }
    L->ErrorMsg = MLUA_E(43, "attempt to create a hole in a table array");
    return FALSE;
  }

  if (IsNil(value)) {
    if (index == len && len > 0) {
      buf->Len--; /* deleting the tail shrinks, like the generic part */
      return TRUE;
    }
    if (index == len + 1) {
      return TRUE; /* deleting the absent one-past-end element */
    }
    /* Interior nil: generic arrays represent that; this one cannot. */
    if (!TypedArrayDemote(L, th)) {
      return FALSE;
    }
    return ArraySet(L, th, index, value);
  }

  if (!TypedArrayAccepts(value, &f)) {
    if (!TypedArrayDemote(L, th)) {
      return FALSE;
    }
    return ArraySet(L, th, index, value);
  }

  if (index == len + 1) {
    /* Append; grow with the generic policy (x2 below 1024, then x1.5 -
     * see ArraySet for why flat growth is quadratic) */
    if (index > TypedCap(th)) {
      Size newSize = TypedCap(th) ? TypedCap(th)
                                  : (Size)MLUA_TABLE_INITIAL_ARRAY_SIZE;
      while (newSize < index) {
        newSize = (newSize >= 1024) ? newSize + (newSize >> 1) : newSize * 2;
      }
      if (!TypedArrayGrow(L, th, newSize)) {
        return FALSE;
      }
      buf = TypedArray(th);
    }
    buf->Data[index - 1] = f;
    buf->Len = (U32)index;
    return TRUE;
  }

  buf->Data[index - 1] = f;
  return TRUE;
}

/* First array store of a heap float into a virgin array part: adopt the
 * typed representation. Any pre-sized generic hint buffer is abandoned to
 * the collector. Returns FALSE (leaving the table generic) on OOM. */
static Bool TypedArrayPromote(MLuaState *L, MLuaTableHeader *th,
                              MLuaValue value) {
  MLuaTableNumArray *buf;
  Size dataBytes;
  Size totalBytes;

  if (!MLuaSizeMul(MLUA_TABLE_INITIAL_ARRAY_SIZE, sizeof(MLUA_FLOAT),
                   &dataBytes) ||
      !MLuaSizeAdd(sizeof(MLuaTableNumArray), dataBytes, &totalBytes)) {
    return FALSE;
  }
  buf = (MLuaTableNumArray *)MLuaAllocNC(L, totalBytes);
  if (!buf) {
    return FALSE;
  }
  MLUA_GCSETFLAG(MLUA_OBJHEADER(buf), GCFLAG_FRESH);
  buf->Len = 1;
  buf->Data[0] = HeapNumberValue(value);
  th->Array = (MLuaValue *)buf;
  th->ArrayLen = 0; /* stays 0 for NUM: generic fast paths must miss */
  MLuaTableSetArrayKind(th, MLUA_TABLE_ARRAY_NUM);
  return TRUE;
}
Bool MLuaTableNumGetFast(MLuaState *L, MLuaTableHeader *th, I32 i,
                         MLuaValue *out) {
  MLuaTableNumArray *buf = TypedArray(th);
  MLuaValue v;
  if (i < 1 || (U32)i > buf->Len) {
    return FALSE;
  }
  v = MLuaMakeNumber(L, (double)buf->Data[i - 1]);
  if (IsNil(v)) {
    return FALSE; /* OOM: the generic route re-attempts and raises */
  }
  *out = v;
  return TRUE;
}

Bool MLuaTableNumSetFast(MLuaTableHeader *th, I32 i, MLuaValue val) {
  MLuaTableNumArray *buf = TypedArray(th);
  MLUA_FLOAT f;
  if (i < 1 || (U32)i > buf->Len) {
    return FALSE;
  }
  if (!TypedArrayAccepts(val, &f)) {
    return FALSE; /* generic route demotes */
  }
  buf->Data[i - 1] = f;
  return TRUE;
}
#endif /* MLUA_TABLE_NUM_ARRAYS */

static MLuaValue ArrayGet(MLuaTableHeader *th, Size index) {
  MLuaValue *array;
  if (index == 0 || index > th->ArrayLen) {
    return MLUA_NIL;
  }
  array = MLuaTableArrayData(th);
  return array[index - 1]; /* Lua indices are 1-based */
}

static Bool ArraySet(MLuaState *L, MLuaTableHeader *th, Size index,
                     MLuaValue value) {
  Size cap;

  /* Check for holes - can only set if index == len + 1 or index <= len */
  if (index > th->ArrayLen + 1) {
    /* This would create a hole - not allowed */
    return FALSE;
  }

  if (index > th->ArrayLen) {
    /* Appending (or a no-op nil store just past the end) */
    if (IsNil(value)) {
      return TRUE;
    }
    cap = MLuaTableArrayCap(th);
    if (index > cap) {
      Size newSize = cap ? cap : MLUA_TABLE_INITIAL_ARRAY_SIZE;
      while (newSize < index) {
        /* Geometric growth: x2 while small, x1.5 from 1024 slots (the old
         * flat +256 made large appends quadratic; x1.5 bounds the slack at
         * 50%, gentler on tiny heaps than x2, and the collector trims what
         * a settled array never uses). */
        newSize += newSize >= 1024 ? newSize >> 1 : newSize;
      }
      if (!ArrayGrow(L, th, newSize)) {
        return FALSE;
      }
    }
    th->Array[index - 1] = value;
    th->ArrayLen = (U32)index;
    return TRUE;
  }

  th->Array[index - 1] = value;
  /* Deleting the last element shrinks the length; interior nils stay */
  if (IsNil(value) && index == th->ArrayLen) {
    th->ArrayLen--;
  }
  return TRUE;
}

/* ========================================================================== */
/* Hash Part Operations                                                       */
/* ========================================================================== */

/* Rebuild the hash part sized for its live entries plus `extra` more,
 * dropping deleted nodes. Also the repair path for compaction-stale tables:
 * every entry is re-slotted by its current HashValue. */
static Bool HashRebuild(MLuaState *L, MLuaTableHeader *th, Size extra) {
  MLuaTableNode *oldNodes = th->Nodes;
  Size oldCap = MLuaTableNodeCap(th);
  Size live = 0;
  Size newCap;
  Size i;
  U32 log;
  MLuaTableNode *newNodes;

  for (i = 0; i < oldCap; i++) {
    if (!IsNil(oldNodes[i].Key) && !IsNil(oldNodes[i].Value)) {
      live++;
    }
  }
  if (!NodeLogFor(live + extra, &log)) {
    L->ErrorMsg = MLUA_E(42, "table overflow");
    return FALSE;
  }
  /* Allocations never collect, so oldNodes stays valid across this one */
  newNodes = HashAlloc(L, th, log); /* installs only on success */
  if (!newNodes) {
    L->ErrorMsg = MLUA_E(4, "out of memory");
    return FALSE;
  }
  newCap = (Size)1 << log;
  for (i = 0; i < oldCap; i++) {
    if (!IsNil(oldNodes[i].Key) && !IsNil(oldNodes[i].Value)) {
      Size idx = HashValue(oldNodes[i].Key) & (newCap - 1);
      while (!IsNil(newNodes[idx].Key)) {
        idx = (idx + 1) & (newCap - 1);
      }
      newNodes[idx] = oldNodes[i];
      MLuaTableIncNodeCount(th);
    }
  }
  MLUA_GCCLEARFLAG(MLuaTableGCHeader(th), GCFLAG_HASHSTALE);
  return TRUE;
}

/* Find the node for key, live OR dead (a dead node has its Key preserved and
 * Value nil - see HashSet's delete path). Callers read Value, so a dead node
 * behaves as a miss; HashSet uses the returned dead node to resurrect in
 * place. Probing stops only at {nil,nil}; a collected identity key leaves
 * {nil,false}, so the probe chain remains intact across deletion and GC.
 *
 * A table flagged GCFLAG_HASHSTALE had pointer-hashed keys moved by the
 * compactor, so slot positions no longer match HashValue order; until a
 * rebuild clears the flag (HashRefresh), lookups fall back to scanning every
 * slot, which is hash-order-independent and therefore always correct. */
/* Raw key equality (keys are never nil, so a nil slot never matches).
 * Values are canonical: equal strings are one interned object, integers
 * are inline whenever they fit, so identical bits decide everything except
 * two distinct boxes of one wide integer on the tagging path. */
#if MLUA_PTR_SIZE == 8
#define KeyEqual(a, b) ((a) == (b))
#else
static inline Bool KeyEqual(MLuaValue a, MLuaValue b) {
  return a == b || (IsBoxedInt(a) && IsBoxedInt(b) &&
                    MLuaGetIntVal(a) == MLuaGetIntVal(b));
}
#endif

static MLuaTableNode *HashFind(MLuaTableHeader *th, MLuaValue key) {
  MLuaTableNode *nodes = th->Nodes;
  Size cap = MLuaTableNodeCap(th);
  Size mask, idx, i;

  if (cap == 0) {
    return NULL;
  }

  if (MLuaTableGCHeader(th)->Info & GCFLAG_HASHSTALE) {
    for (i = 0; i < cap; i++) {
      if (KeyEqual(nodes[i].Key, key)) {
        return &nodes[i];
      }
    }
    return NULL;
  }

  mask = cap - 1;
  idx = HashValue(key) & mask;
  for (i = 0; i < cap; i++) {
    MLuaTableNode *node = &nodes[idx];
    if (KeyEqual(node->Key, key)) {
      return node;
    }
    if (IsNil(node->Key) && IsNil(node->Value)) {
      return NULL; /* truly empty slot ends the chain */
    }
    idx = (idx + 1) & mask;
  }
  return NULL;
}

/* Rebuild a stale table's hash order (see HashFind). HashRebuild re-slots every
 * live entry by its current HashValue and clears the flag; on OOM the flag
 * stays set and lookups keep using the linear fallback, so staleness is a
 * performance state, never a correctness one. */
static void HashRefresh(MLuaState *L, MLuaTableHeader *th) {
  if (MLuaTableGCHeader(th)->Info & GCFLAG_HASHSTALE) {
    (void)HashRebuild(L, th, 0);
  }
}

static Bool HashSet(MLuaState *L, MLuaTableHeader *th, MLuaValue key,
                    MLuaValue value) {
  Size cap, mask, idx;
  MLuaTableNode *nodes;
  MLuaTableNode *existing;

  /* Repair compaction-stale hash order first: the insert probe below places
   * the new key by its current HashValue, which only lines up with lookups
   * once the surviving entries are re-slotted too. */
  HashRefresh(L, th);

  /* Find existing node (live or dead - HashFind matches on Key) */
  existing = HashFind(th, key);
  if (existing) {
    /* Deleting keeps the Key in place as a dead node ({Key, Value=nil}):
     * nilling the Key would terminate probe chains early and orphan every
     * later same-chain entry. Dead nodes stay in NodeCount (they still
     * lengthen chains, so they must keep driving the grow trigger) and are
     * dropped wholesale when the part is rebuilt. Assigning a value to a
     * dead node resurrects it in place. */
    existing->Value = value;
    return TRUE;
  }

  /* Don't insert nil values */
  if (IsNil(value)) {
    return TRUE;
  }

  cap = MLuaTableNodeCap(th);
  if (cap == 0 ||
      MLuaTableNodeCount(th) >=
          NodeFits(((th->NodeState & MLUA_TABLE_NODE_LOG_MASK) >>
                    MLUA_TABLE_NODE_LOG_SHIFT) - 1)) {
    if (!HashRebuild(L, th, 1)) {
      return FALSE;
    }
    cap = MLuaTableNodeCap(th);
  }

  /* Insert. HashFind above proved the key absent (it probed the whole
   * chain, dead nodes included), so the first free or dead slot on the probe
   * path is taken; reusing a dead or collected-key node keeps NodeCount
   * unchanged (the slot was already occupied). */
  nodes = th->Nodes;
  mask = cap - 1;
  idx = HashValue(key) & mask;
  while (!IsNil(nodes[idx].Key) && !IsNil(nodes[idx].Value)) {
    idx = (idx + 1) & mask;
  }
  if (IsNil(nodes[idx].Key) && IsNil(nodes[idx].Value)) {
    MLuaTableIncNodeCount(th);
  }
  nodes[idx].Key = key;
  nodes[idx].Value = value;
  return TRUE;
}

/* Make room for `extra` more hash entries in one rebuild (bulk inserts such
 * as library registration), instead of doubling through every size. */
Bool MLuaTableReserve(MLuaState *L, MLuaValue tbl, Size extra) {
  MLuaTableHeader *th;
  Size cap;
  if (!IsTable(tbl)) {
    return FALSE;
  }
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
  cap = MLuaTableNodeCap(th);
  if (cap != 0 &&
      MLuaTableNodeCount(th) + extra <=
          NodeFits(((th->NodeState & MLUA_TABLE_NODE_LOG_MASK) >>
                    MLUA_TABLE_NODE_LOG_SHIFT) - 1)) {
    return TRUE;
  }
  return HashRebuild(L, th, extra);
}

/* ========================================================================== */
/* Public Table API                                                           */
/* ========================================================================== */

MLuaValue MLuaTableRawGet(MLuaState *L, MLuaValue tbl, MLuaValue key) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;
  Size index;
  MLuaTableNode *node;

  if (!IsTable(tbl)) {
    return MLUA_NIL;
  }

  gch = (MLuaGCHeader *)GetPtr(tbl);
  th = MLUA_TABLEHEADER(gch);

  /* Check array part first */
  if (IsPositiveInt(key, &index)) {
#if MLUA_TABLE_NUM_ARRAYS
    /* Kind dispatch must precede ArrayGet: a typed table's ArrayLen is 0,
     * so an in-range read would otherwise miss here and wrongly continue
     * into the hash part / Forward chain. */
    if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
      if (index <= TypedLen(th)) {
        return TypedArrayGet(L, th, index); /* nil+ErrorMsg on OOM */
      }
    } else
#endif
    {
      MLuaValue v = ArrayGet(th, index);
      if (!IsNil(v)) {
        return v;
      }
    }
  }

  /* Check hash part (repairing compaction-stale hash order when possible;
   * an OOM leaves the flag set and HashFind scans linearly instead) */
  HashRefresh(L, th);
  node = HashFind(th, key);
  if (node) {
    return node->Value;
  }

  return MLUA_NIL;
}

MLuaValue MLuaTableGet(MLuaState *L, MLuaValue tbl, MLuaValue key) {
  MLuaValue current = tbl;
  int depth = 0;
  const int MAX_DEPTH = 100; /* Prevent infinite loops */

  while (!IsNil(current) && depth < MAX_DEPTH) {
    MLuaValue v = MLuaTableRawGet(L, current, key);
    if (!IsNil(v)) {
      return v;
    }
#if MLUA_TABLE_NUM_ARRAYS
    /* A nil from a typed-element materialization failure is an error, not
     * an absent key: it must not fall through to the Forward chain. */
    if (L->ErrorMsg) {
      return MLUA_NIL;
    }
#endif

    /* Follow forward chain */
    current = MLuaTableGetForward(current);
    depth++;
  }

  return MLUA_NIL;
}

/* String-keyed (field/global) accessors: a name constant can never be a
 * positive integer, so these skip the array-part probe and go straight to
 * the hash chain. Get keeps full Forward-chain semantics, including the
 * dead-node miss falling through to the forward table; set writes the
 * table directly (assignments never delegate). The hot path under
 * GETGLOBAL_K/SETGLOBAL_K. */
MLuaValue MLuaTableGetField(MLuaState *L, MLuaValue tbl, MLuaValue key) {
  MLuaValue current = tbl;
  int depth = 0;
  const int MAX_DEPTH = 100;

  while (IsTable(current) && depth < MAX_DEPTH) {
    MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(current));
    MLuaTableNode *node;
    HashRefresh(L, th);
    node = HashFind(th, key);
    if (node && !IsNil(node->Value)) {
      return node->Value;
    }
    current = th->Forward;
    depth++;
  }
  return MLUA_NIL;
}

/*
 * Writes into a GUARDED table (MLuaSealLibraries): a sealed library table
 * takes none, the globals table none to a name sealed with it. Guarded
 * library tables never have an array part (only such tables are sealed),
 * so the VM's direct array-slot stores, which need ArrayLen >= 1, cannot
 * reach one.
 */
static Bool WriteAllowed(MLuaState *L, MLuaValue tbl, MLuaTableHeader *th,
                         MLuaValue key) {
  if (!(th->NodeState & MLUA_TABLE_GUARDED)) {
    return TRUE;
  }
  if (tbl == L->Globals) {
    if (IsNil(key) || IsNil(MLuaTableRawGet(L, L->SealedNames, key))) {
      return TRUE;
    }
    L->ErrorMsg = MLUA_E(44, "attempt to assign to a sealed global");
    return FALSE;
  }
  L->ErrorMsg = MLUA_E(45, "attempt to modify a sealed library");
  return FALSE;
}

Bool MLuaTableGuard(MLuaState *L, MLuaValue tbl, MLuaValue key) {
  return !IsTable(tbl) ||
         WriteAllowed(L, tbl, MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl)),
                      key);
}

Bool MLuaTableSetField(MLuaState *L, MLuaValue tbl, MLuaValue key,
                       MLuaValue value) {
  MLuaTableHeader *th;
  if (!IsTable(tbl) || IsNil(key)) {
    return FALSE;
  }
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
  if (!WriteAllowed(L, tbl, th, key)) {
    return FALSE;
  }
  return HashSet(L, th, key, value);
}

Bool MLuaTableSet(MLuaState *L, MLuaValue tbl, MLuaValue key, MLuaValue value) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;
  Size index;

  if (!IsTable(tbl) || IsNil(key)) {
    return FALSE;
  }

  gch = (MLuaGCHeader *)GetPtr(tbl);
  th = MLUA_TABLEHEADER(gch);
  if (!WriteAllowed(L, tbl, th, key)) {
    return FALSE;
  }

  /* Positive integer keys belong to the contiguous array part. */
  if (IsPositiveInt(key, &index)) {
#if MLUA_TABLE_NUM_ARRAYS
    {
      U32 kind = MLuaTableArrayKind(th);
      if (kind == MLUA_TABLE_ARRAY_NUM) {
        return TypedArraySet(L, th, index, value);
      }
      /* A virgin array part whose first store is a heap float adopts the
       * typed representation. Int-first arrays never promote (they are
       * already unboxed in generic slots); a failed promotion allocation
       * just falls through to a generic store. */
      if (kind == MLUA_TABLE_ARRAY_ANY && index == 1 && th->ArrayLen == 0 &&
          IsHeapNumber(value) && TypedArrayPromote(L, th, value)) {
        return TRUE;
      }
    }
#endif
    if (index <= th->ArrayLen + 1) {
      return ArraySet(L, th, index, value);
    }
    /*
     * index > len + 1: storing a value here would leave a gap in the array
     * part, and holes are a runtime error by design (README / SPEC.BROAD).
     * Assigning nil is just a no-op delete of an absent element, so it must
     * succeed -- but it must NOT fall through to the hash part. Falling
     * through is exactly the bug this guards against: a sparse integer write
     * silently masquerading as a successful store in the hash.
     */
    if (IsNil(value)) {
      return TRUE;
    }
    L->ErrorMsg = MLUA_E(43, "attempt to create a hole in a table array");
    return FALSE;
  }

  /* All other keys (strings, non-positive integers, ...) go to the hash. */
  return HashSet(L, th, key, value);
}

Size MLuaTableLen(MLuaValue tbl) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;

  if (!IsTable(tbl)) {
    return 0;
  }

  gch = (MLuaGCHeader *)GetPtr(tbl);
  th = MLUA_TABLEHEADER(gch);
#if MLUA_TABLE_NUM_ARRAYS
  if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
    return TypedLen(th);
  }
#endif
  return th->ArrayLen;
}

/* Positional insert/remove over the array part: one grow/append through
 * the normal store path (so capacity, length bookkeeping, and typed-array
 * promotion/demotion rules all apply), then a raw MemMove of the slots -
 * replacing the per-element boxed-key get/set loops table.insert/remove
 * used, which cost a full generic table dispatch per shifted element.
 * pos is 1-based and must satisfy 1 <= pos <= len(+1 for insert); callers
 * validate. Returns FALSE on store failure (OOM / hole error). */
Bool MLuaTableArrayInsert(MLuaState *L, MLuaValue tbl, Size pos,
                          MLuaValue value) {
  MLuaTableHeader *th;
  Size len;

  if (!IsTable(tbl)) {
    return FALSE;
  }
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
  len = MLuaTableLen(tbl);

  /* Append through the normal path: handles growth and, for NUM arrays,
   * acceptance/demotion. The appended value is the final element; the
   * shift below rotates it into place. */
  if (!MLuaTableSet(L, tbl, MakeInt((I32)(len + 1)), value)) {
    return FALSE;
  }
  if (pos == len + 1) {
    return TRUE;
  }

#if MLUA_TABLE_NUM_ARRAYS
  if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
    MLuaTableNumArray *buf = TypedArray(th);
    MLUA_FLOAT f = buf->Data[len]; /* the just-appended value */
    MemMove(&buf->Data[pos], &buf->Data[pos - 1],
            (len + 1 - pos) * sizeof(MLUA_FLOAT));
    buf->Data[pos - 1] = f;
    return TRUE;
  }
#endif
  {
    MLuaValue *a = MLuaTableArrayData(th);
    MemMove(&a[pos], &a[pos - 1], (len + 1 - pos) * sizeof(MLuaValue));
    a[pos - 1] = value;
  }
  return TRUE;
}

Bool MLuaTableArrayRemove(MLuaState *L, MLuaValue tbl, Size pos,
                          MLuaValue *removed) {
  MLuaTableHeader *th;
  Size len;

  if (!IsTable(tbl)) {
    return FALSE;
  }
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
  if (!WriteAllowed(L, tbl, th, MLUA_NIL)) {
    return FALSE;
  }
  len = MLuaTableLen(tbl);
  if (len == 0 || pos < 1 || pos > len) {
    return FALSE;
  }

  *removed = MLuaTableGet(L, tbl, MakeInt((I32)pos));

#if MLUA_TABLE_NUM_ARRAYS
  if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
    MLuaTableNumArray *buf = TypedArray(th);
    MemMove(&buf->Data[pos - 1], &buf->Data[pos],
            (len - pos) * sizeof(MLUA_FLOAT));
    buf->Len--;
    return TRUE;
  }
#endif
  {
    MLuaValue *a = MLuaTableArrayData(th);
    MemMove(&a[pos - 1], &a[pos], (len - pos) * sizeof(MLuaValue));
    a[len - 1] = MLUA_NIL;
    th->ArrayLen--;
  }
  return TRUE;
}

Bool MLuaTableAppend(MLuaState *L, MLuaValue tbl, MLuaValue value) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;
  Size newIndex;

  if (!IsTable(tbl)) {
    return FALSE;
  }

  gch = (MLuaGCHeader *)GetPtr(tbl);
  th = MLUA_TABLEHEADER(gch);
  if (!WriteAllowed(L, tbl, th, MLUA_NIL)) {
    return FALSE;
  }
#if MLUA_TABLE_NUM_ARRAYS
  if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
    return TypedArraySet(L, th, TypedLen(th) + 1, value);
  }
  if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_ANY && th->ArrayLen == 0 &&
      IsHeapNumber(value) && TypedArrayPromote(L, th, value)) {
    return TRUE;
  }
#endif
  newIndex = th->ArrayLen + 1;

  return ArraySet(L, th, newIndex, value);
}

void MLuaTableSetForward(MLuaValue tbl, MLuaValue forward) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;

  if (!IsTable(tbl)) {
    return;
  }

  gch = (MLuaGCHeader *)GetPtr(tbl);
  th = MLUA_TABLEHEADER(gch);
  th->Forward = forward;
}

MLuaValue MLuaTableGetForward(MLuaValue tbl) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;

  if (!IsTable(tbl)) {
    return MLUA_NIL;
  }

  gch = (MLuaGCHeader *)GetPtr(tbl);
  th = MLUA_TABLEHEADER(gch);
  return th->Forward;
}

MLuaValue MLuaTableNext(MLuaState *L, MLuaValue tbl, MLuaValue key,
                        MLuaValue *value) {
  MLuaTableHeader *th;
  Size i;
  Size arrayLen;
  Size arrayStart = 0;
  Size hashStart = 0;
  MLuaValue *array;
  MLuaTableNode *nodes;

#if !MLUA_TABLE_NUM_ARRAYS
  UNUSED(L);
#endif
  if (!IsTable(tbl)) {
    return MLUA_NIL;
  }
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
  array = MLuaTableArrayData(th);
  arrayLen = MLuaTableLen(tbl);
  nodes = MLuaTableNodeData(th);

  /* Resume at the previous key rather than scanning the entire prefix on
   * every next(): a full array traversal must be O(n), not O(n^2).
   * HashFind includes deleted keys and uses a linear fallback for stale
   * pointer hashes. Do not refresh here: rehashing changes iteration order. */
  if (!IsNil(key)) {
    Size index;
    if (IsPositiveInt(key, &index) && index <= arrayLen) {
      arrayStart = index;
    } else {
      MLuaTableNode *node = HashFind(th, key);
      if (!node) {
        return MLUA_NIL; /* Preserve unknown-continuation-key behavior. */
      }
      arrayStart = arrayLen;
      hashStart = (Size)(node - nodes) + 1;
    }
  }

#if MLUA_TABLE_NUM_ARRAYS
  if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
    if (arrayStart < arrayLen) {
      MLuaValue v = TypedArrayGet(L, th, arrayStart + 1);
      if (IsNil(v)) {
        return MLUA_NIL; /* OOM: ErrorMsg set, caller distinguishes */
      }
      *value = v;
      return MakeInt((I32)(arrayStart + 1));
    }
  } else
#endif
  {
    for (i = arrayStart; i < arrayLen; i++) {
      if (!IsNil(array[i])) {
        *value = array[i];
        return MakeInt((I32)(i + 1));
      }
    }
  }

  /* Deleted entries can locate the continuation but are never yielded. */
  for (i = hashStart; i < MLuaTableNodeCap(th); i++) {
    MLuaTableNode *node = &nodes[i];
    if (!IsNil(node->Key) && !IsNil(node->Value)) {
      *value = node->Value;
      return node->Key;
    }
  }
  return MLUA_NIL;
}

/* ========================================================================== */
/* Safe Table API (SPEC.ERRORS.md compliant)                                  */
/* ========================================================================== */

#include "MLuaConvert.h" /* For MLuaTypeName */
#include "MLuaError.h"

MLuaStatus MLuaTableGetSafe(MLuaState *L, MLuaValue tbl, MLuaValue key,
                            MLuaValue *out) {
  /* Type check: must be a table */
  if (!IsTable(tbl)) {
    L->ErrorMsg = IsNil(tbl) ? MLUA_E(47, "attempt to index a nil value")
                             : MLUA_E(48, "attempt to index a non-table value");
    return MLUA_ERR_RUNTIME;
  }

  /* Fast path: inline-int key hitting a live array slot -- the common
   * shape of indexed reads. A nil slot must take the generic route (it
   * consults the hash part and then the Forward chain); boxed-int keys
   * (32-bit) do too. */
  if (IsInlineInt(key)) {
    I32 i = GetInt(key);
    MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
    if (i >= 1 && (U32)i <= th->ArrayLen) {
      MLuaValue v = MLuaTableArrayData(th)[i - 1];
      if (!IsNil(v)) {
        *out = v;
        return MLUA_OK;
      }
    }
  }

  /* Fast path: a string key (t.field, t.method) present in the hash part
   * -- one probe, no generic dispatch. Misses (absent or dead keys, which
   * consult the Forward chain) and compaction-stale tables take the
   * generic route. Measured 23% on field-heavy code; a per-site/per-key
   * inline cache in front of this probe measured SLOWER (the probe is
   * already one hash load and one compare). */
  if (IsAnyString(key)) {
    MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
    if (th->Nodes && !(MLuaTableGCHeader(th)->Info & GCFLAG_HASHSTALE)) {
      MLuaTableNode *node = HashFind(th, key);
      if (node && !IsNil(node->Value)) {
        *out = node->Value;
        return MLUA_OK;
      }
    }
  }

#if MLUA_TABLE_NUM_ARRAYS
  L->ErrorMsg = NULL;
  *out = MLuaTableGet(L, tbl, key);
  if (IsNil(*out) && L->ErrorMsg) {
    return MLUA_ERR_RUNTIME; /* typed-element materialization failed */
  }
#else
  *out = MLuaTableGet(L, tbl, key);
#endif
  return MLUA_OK;
}

MLuaStatus MLuaTableSetSafe(MLuaState *L, MLuaValue tbl, MLuaValue key,
                            MLuaValue value) {
  /* Type check: must be a table */
  if (!IsTable(tbl)) {
    L->ErrorMsg = IsNil(tbl) ? MLUA_E(47, "attempt to index a nil value")
                             : MLUA_E(48, "attempt to index a non-table value");
    return MLUA_ERR_RUNTIME;
  }

  /* Fast path: non-nil store to an existing array slot. Appends, nil
   * stores (length bookkeeping), growth, and holes take the generic
   * route. */
  if (IsInlineInt(key) && !IsNil(value)) {
    I32 i = GetInt(key);
    MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
    if (i >= 1 && (U32)i <= th->ArrayLen) {
      MLuaTableArrayData(th)[i - 1] = value;
      return MLUA_OK;
    }
    /* ... and an append within capacity (t[#t + 1] = v, row building).
     * Only past the first element: the first store of a virgin array
     * decides typed-NUM promotion in MLuaTableSet. Sealed (guarded)
     * tables have no array part, so they never get here. Lives here, not
     * in RunVM: every fast path inlined into the dispatch loop shifts its
     * register allocation (an inlined copy cost `loop` 9%). */
    if (i >= 2 && (U32)i == th->ArrayLen + 1 &&
        (Size)i <= MLuaTableArrayCap(th)) {
      MLuaTableArrayData(th)[i - 1] = value;
      th->ArrayLen = (U32)i;
      return MLUA_OK;
    }
  }

  /* Fast path: overwrite a live string-keyed entry in place (the store
   * half of the field fast path above). New keys, deletions (nil),
   * guarded and compaction-stale tables take the generic route. */
  if (IsAnyString(key) && !IsNil(value)) {
    MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
    if (th->Nodes && !(th->NodeState & MLUA_TABLE_GUARDED) &&
        !(MLuaTableGCHeader(th)->Info & GCFLAG_HASHSTALE)) {
      MLuaTableNode *node = HashFind(th, key);
      if (node && !IsNil(node->Value)) {
        node->Value = value;
        return MLUA_OK;
      }
    }
  }

  L->ErrorMsg = NULL;
  if (!MLuaTableSet(L, tbl, key, value)) {
    /* MLuaTableSet sets a specific message for the hole case; fall back to a
       generic one for other failures (e.g. allocation failure). */
    if (!L->ErrorMsg) {
      L->ErrorMsg = MLUA_E(46, "table operation failed");
    }
    return MLUA_ERR_RUNTIME;
  }

  return MLUA_OK;
}
