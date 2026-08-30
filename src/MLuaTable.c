/*
 * MicroLua - MLuaTable.c
 * Bifurcated table implementation
 */

#include "MLuaTable.h"
#include "MLuaGC.h"
#include "MLuaString.h"

/* ========================================================================== */
/* Hash Utilities                                                             */
/* ========================================================================== */

/* Hash-part capacities are powers of two by construction (inline cap 1,
 * initial 4, growth doubles from the live count), so every probe uses
 * `hash & (cap - 1)` - the eZ80 has no divider, and even hosted CPUs pay
 * 20+ cycles for the integer modulo this replaces. */
MLUA_STATIC_ASSERT((MLUA_TABLE_INITIAL_HASH_SIZE &
                    (MLUA_TABLE_INITIAL_HASH_SIZE - 1)) == 0,
                   "hash capacity must stay a power of two");
MLUA_STATIC_ASSERT((MLUA_TABLE_INLINE_HASH_CAP &
                    (MLUA_TABLE_INLINE_HASH_CAP - 1)) == 0,
                   "inline hash capacity must stay a power of two");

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
static U32 HashWord(U32 w) { return w * 2654435761U; }
#endif

static U32 HashValue(MLuaValue key) {
  if (IsInt(key)) {
    /* Simple integer hash (by value, so a boxed int hashes like its I32) */
    I32 i = MLuaGetIntVal(key);
    return HashWord((U32)i);
  }

  if (IsShortStr(key)) {
    /* Hash the short string bytes */
    char buf[MLUA_SHORTSTR_MAX];
    Size len = MLuaShortStrLen(key);
    const char *s = MLuaStringData(key);
    Size i;
    for (i = 0; i < len; i++) {
      buf[i] = s[i];
    }
    return MLuaStringHash(buf, len);
  }

  if (IsString(key)) {
    /* Use precomputed hash from string header */
    MLuaGCHeader *gch = (MLuaGCHeader *)GetPtr(key);
    MLuaStringHeader *sh = MLUA_STRHEADER(gch);
    return sh->Hash;
  }

  if (IsPtr(key)) {
    /* Hash pointer value */
    return HashWord((U32)key);
  }

  /* For other types, use raw value */
  return (U32)(key & 0xFFFFFFFF);
}

/* ========================================================================== */
/* Table Creation                                                             */
/* ========================================================================== */

MLuaValue MLuaTableNew(MLuaState *L) { return MLuaTableNewSized(L, 0, 0); }

MLuaValue MLuaTableNewSized(MLuaState *L, Size arrayHint, Size hashHint) {
  MLuaGCHeader *gch;
  MLuaTableHeader *th;
  Size i;

  /* Allocate table object */
  gch = MLuaAllocObject(L, OBJTYPE_TABLE, sizeof(MLuaTableHeader));
  if (!gch) {
    return MLUA_NIL;
  }

  th = MLUA_TABLEHEADER(gch);
  th->ArraySize = 0;
  th->ArrayLen = 0;
  th->NodeCapacity = 0;
  th->Forward = MLUA_NIL;
  th->NodeState = 0;
  for (i = 0; i < MLUA_TABLE_INLINE_ARRAY_CAP; i++) {
    th->InlineArray[i] = MLUA_NIL;
  }
  for (i = 0; i < MLUA_TABLE_INLINE_HASH_CAP; i++) {
    th->InlineNodes[i].Key = MLUA_NIL;
    th->InlineNodes[i].Value = MLUA_NIL;
  }

  /* Pre-allocate array part if hint given */
  if (arrayHint > 0) {
    if (arrayHint <= MLUA_TABLE_INLINE_ARRAY_CAP) {
      MLuaTableSetArrayInline(th, TRUE);
      th->ArraySize = (U32)MLUA_TABLE_INLINE_ARRAY_CAP;
      for (i = 0; i < MLUA_TABLE_INLINE_ARRAY_CAP; i++) {
        th->InlineArray[i] = MLUA_NIL;
      }
    } else {
      Size arrayBytes;
      if (arrayHint > (Size)0xFFFFFFFFU) {
        return MakePtr(gch);
      }
      if (!MLuaSizeMul(arrayHint, sizeof(MLuaValue), &arrayBytes)) {
        return MakePtr(gch);
      }
      MLuaValue *array = (MLuaValue *)MLuaAllocNC(L, arrayBytes);
      if (array) {
        MLuaTableSetArrayData(th, array);
        th->ArraySize = (U32)arrayHint;
        for (i = 0; i < arrayHint; i++) {
          array[i] = MLUA_NIL;
        }
      }
    }
  }

  /* Pre-allocate hash part if hint given. The capacity must be a power of
   * two (probes mask with cap-1), so round any external hint up. */
  if (hashHint > 0) {
    if (hashHint > MLUA_TABLE_INLINE_HASH_CAP) {
      Size pow2 = MLUA_TABLE_INITIAL_HASH_SIZE;
      while (pow2 < hashHint && pow2 <= ((Size)MLUA_TABLE_NODE_COUNT_MASK / 2)) {
        pow2 *= 2;
      }
      hashHint = pow2;
    }
    if (hashHint <= MLUA_TABLE_INLINE_HASH_CAP) {
      MLuaTableSetHashInline(th, TRUE);
      th->NodeCapacity = (U32)MLUA_TABLE_INLINE_HASH_CAP;
      for (i = 0; i < MLUA_TABLE_INLINE_HASH_CAP; i++) {
        th->InlineNodes[i].Key = MLUA_NIL;
        th->InlineNodes[i].Value = MLUA_NIL;
      }
    } else {
      Size hashBytes;
      if (hashHint > (Size)0xFFFFFFFFU) {
        return MakePtr(gch);
      }
      if (!MLuaSizeMul(hashHint, sizeof(MLuaTableNode), &hashBytes)) {
        return MakePtr(gch);
      }
      MLuaTableNode *nodes = (MLuaTableNode *)MLuaAllocNC(L, hashBytes);
      if (nodes) {
        MLuaTableSetNodeData(th, nodes);
        th->NodeCapacity = (U32)hashHint;
        for (i = 0; i < hashHint; i++) {
          nodes[i].Key = MLUA_NIL;
          nodes[i].Value = MLUA_NIL;
        }
      }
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

static Bool ArrayGrow(MLuaState *L, MLuaTableHeader *th, Size newSize) {
  Size oldSize = th->ArraySize;
  MLuaValue *oldArray = MLuaTableArrayData(th);
  Size newBytes;
  MLuaValue *newArray;
  Size i;

  if (newSize > (Size)0xFFFFFFFFU) {
    return FALSE;
  }
  if (!MLuaSizeMul(newSize, sizeof(MLuaValue), &newBytes)) {
    return FALSE;
  }

  newArray = (MLuaValue *)MLuaAllocNC(L, newBytes);
  if (!newArray) {
    return FALSE;
  }

  /* Copy existing elements */
  for (i = 0; i < oldSize; i++) {
    newArray[i] = oldArray[i];
  }

  /* Initialize new elements to nil */
  for (i = oldSize; i < newSize; i++) {
    newArray[i] = MLUA_NIL;
  }

  MLuaTableSetArrayData(th, newArray);
  th->ArraySize = (U32)newSize;
  MLuaTableSetArrayInline(th, FALSE);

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

  if (newSize > (Size)0xFFFFFFFFU ||
      !MLuaSizeMul(newSize, sizeof(MLUA_FLOAT), &dataBytes) ||
      !MLuaSizeAdd(sizeof(MLuaTableNumArray), dataBytes, &totalBytes)) {
    return FALSE;
  }
  newBuf = (MLuaTableNumArray *)MLuaAllocNC(L, totalBytes);
  if (!newBuf) {
    return FALSE;
  }
  newBuf->Len = oldBuf->Len;
  for (i = 0; i < (Size)oldBuf->Len; i++) {
    newBuf->Data[i] = oldBuf->Data[i];
  }
  MLuaTableSetArrayData(th, (MLuaValue *)newBuf);
  th->ArraySize = (U32)newSize;
  return TRUE;
}

/* One-way in-place demotion NUM -> LOCKED generic slots. Boxes every element
 * first, installs atomically after; on OOM the table is untouched. */
static Bool TypedArrayDemote(MLuaState *L, MLuaTableHeader *th) {
  MLuaTableNumArray *buf = TypedArray(th);
  Size len = (Size)buf->Len;
  Size cap = th->ArraySize;
  Size bytes;
  MLuaValue *newArray;
  Size i;

  if (cap < len) {
    cap = len; /* defensive; capacity always covers the length */
  }
  if (!MLuaSizeMul(cap, sizeof(MLuaValue), &bytes)) {
    return FALSE;
  }
  newArray = (MLuaValue *)MLuaAllocNC(L, bytes);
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
  for (i = len; i < cap; i++) {
    newArray[i] = MLUA_NIL;
  }
  MLuaTableSetArrayData(th, newArray);
  th->ArraySize = (U32)cap;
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
    L->ErrorMsg = "attempt to create a hole in a table array";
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
    if (index > th->ArraySize) {
      Size newSize = th->ArraySize ? th->ArraySize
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
  buf->Len = 1;
  buf->Data[0] = HeapNumberValue(value);
  MLuaTableSetArrayData(th, (MLuaValue *)buf);
  th->ArraySize = (U32)MLUA_TABLE_INITIAL_ARRAY_SIZE;
  th->ArrayLen = 0; /* stays 0 for NUM: generic fast paths must miss */
  MLuaTableSetArrayInline(th, FALSE);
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
  /* Check for holes - can only set if index == len + 1 or index <= len */
  if (index > th->ArrayLen + 1) {
    /* This would create a hole - not allowed */
    return FALSE;
  }

  /* Grow array if needed */
  if (index > th->ArraySize) {
    Size newSize = th->ArraySize;
    if (newSize == 0) {
      if (index <= MLUA_TABLE_INLINE_ARRAY_CAP) {
        Size i;
        MLuaTableSetArrayInline(th, TRUE);
        th->ArraySize = (U32)MLUA_TABLE_INLINE_ARRAY_CAP;
        for (i = 0; i < MLUA_TABLE_INLINE_ARRAY_CAP; i++) {
          th->InlineArray[i] = MLUA_NIL;
        }
        newSize = th->ArraySize;
      } else {
        newSize = MLUA_TABLE_INITIAL_ARRAY_SIZE;
      }
    }
    while (newSize < index) {
      if (newSize >= 1024) {
        /* Grow geometrically (x1.5): the old flat +256 made large appends
         * quadratic - filling n slots reallocated n/256 times and copied
         * O(n^2/512) values (a 500k-element fill did ~1950 reallocations
         * and constant GC on the abandoned buffers). x1.5 keeps worst-case
         * overshoot at 50% of the array, gentler on tiny heaps than x2. */
        newSize += newSize >> 1;
      } else {
        newSize *= 2;
      }
    }
    if (index > th->ArraySize && !ArrayGrow(L, th, newSize)) {
      return FALSE;
    }
  }

  MLuaTableArrayData(th)[index - 1] = value;

  /* Update length */
  if (IsNil(value)) {
    /* Deleting - shrink length if at end */
    if (index == th->ArrayLen) {
      th->ArrayLen--;
    }
  } else {
    if (index > th->ArrayLen) {
      th->ArrayLen = index;
    }
  }

  return TRUE;
}

/* ========================================================================== */
/* Hash Part Operations                                                       */
/* ========================================================================== */

static Bool HashGrow(MLuaState *L, MLuaTableHeader *th) {
  Size oldCap = th->NodeCapacity;
  MLuaTableNode *oldNodes = MLuaTableNodeData(th);
  MLuaTableNode inlineCopy[MLUA_TABLE_INLINE_HASH_CAP];
  Bool oldInline = MLuaTableHashIsInline(th);
  Size live;
  Size newCap;
  Size newBytes;
  Size i;

  if (oldInline) {
    for (i = 0; i < oldCap; i++) {
      inlineCopy[i] = oldNodes[i];
    }
    oldNodes = inlineCopy;
  }

  /* Size the new table from the LIVE entry count, not the occupied count:
   * NodeCount includes dead nodes (deletions), which the rebuild below
   * drops. A delete-heavy table therefore rebuilds at the same or a smaller
   * capacity instead of doubling forever. live*2+1 keeps the rebuilt table
   * at most half full, so the insert that triggered the grow always fits. */
  live = 0;
  for (i = 0; i < oldCap; i++) {
    if (oldNodes && !IsNil(oldNodes[i].Key) && !IsNil(oldNodes[i].Value)) {
      live++;
    }
  }

  /* The node count lives in NodeState's low bits; capacity (and therefore
   * count) must stay within that mask. */
  if (live > ((Size)MLUA_TABLE_NODE_COUNT_MASK / 2)) {
    return FALSE;
  }
  newCap = MLUA_TABLE_INITIAL_HASH_SIZE;
  {
    Size wanted;
    if (!MLuaSizeMul(live, 2, &wanted) ||
        !MLuaSizeAdd(wanted, 1, &wanted)) {
      return FALSE;
    }
    while (newCap < wanted) {
      if (!MLuaSizeMul(newCap, 2, &newCap)) {
        return FALSE;
      }
    }
  }
  if (!MLuaSizeMul(newCap, sizeof(MLuaTableNode), &newBytes)) {
    return FALSE;
  }

  MLuaTableNode *newNodes = (MLuaTableNode *)MLuaAllocNC(L, newBytes);
  if (!newNodes) {
    return FALSE;
  }
  MLuaTableSetNodeData(th, newNodes);

  th->NodeCapacity = (U32)newCap;
  MLuaTableSetNodeCount(th, 0);
  MLuaTableSetHashInline(th, FALSE);

  /* Initialize new nodes */
  for (i = 0; i < newCap; i++) {
    newNodes[i].Key = MLUA_NIL;
    newNodes[i].Value = MLUA_NIL;
  }

  /* Reinsert old nodes (live only - dead nodes are dropped here) */
  for (i = 0; i < oldCap; i++) {
    if (oldNodes && !IsNil(oldNodes[i].Key) && !IsNil(oldNodes[i].Value)) {
      U32 hash = HashValue(oldNodes[i].Key);
      Size slot = hash & (newCap - 1);
      Size j;

      for (j = 0; j < newCap; j++) {
        Size idx = (slot + j) & (newCap - 1);
        if (IsNil(newNodes[idx].Key)) {
          newNodes[idx] = oldNodes[i];
          MLuaTableIncNodeCount(th);
          break;
        }
      }
    }
  }

  /* Every entry was just re-slotted by its current HashValue, so any
   * compaction-induced staleness is repaired as a side effect. */
  MLuaTableGCHeader(th)->Flags &= (U8)~GCFLAG_HASHSTALE;

  return TRUE;
}

/* Find the node for key, live OR dead (a dead node has its Key preserved and
 * Value nil - see HashSet's delete path). Callers read Value, so a dead node
 * behaves as a miss; HashSet uses the returned dead node to resurrect in
 * place. Probing stops only at a truly-empty slot (Key nil), which dead
 * nodes never are - that is what keeps probe chains intact across deletes.
 *
 * A table flagged GCFLAG_HASHSTALE had pointer-hashed keys moved by the
 * compactor, so slot positions no longer match HashValue order; until a
 * rebuild clears the flag (HashRefresh), lookups fall back to scanning every
 * slot, which is hash-order-independent and therefore always correct. */
static MLuaTableNode *HashFind(MLuaTableHeader *th, MLuaValue key) {
  MLuaTableNode *nodes;
  U32 hash;
  Size slot;
  Size i;

  if (th->NodeCapacity == 0) {
    return NULL;
  }

  nodes = MLuaTableNodeData(th);

  if (MLuaTableGCHeader(th)->Flags & GCFLAG_HASHSTALE) {
    for (i = 0; i < th->NodeCapacity; i++) {
      if (!IsNil(nodes[i].Key) && MLuaRawEqual(nodes[i].Key, key)) {
        return &nodes[i];
      }
    }
    return NULL;
  }

  hash = HashValue(key);
  slot = hash & (th->NodeCapacity - 1);

  for (i = 0; i < th->NodeCapacity; i++) {
    Size idx = (slot + i) & (th->NodeCapacity - 1);
    MLuaTableNode *node = &nodes[idx];

    if (IsNil(node->Key)) {
      /* Empty slot - key not found */
      return NULL;
    }

    if (MLuaRawEqual(node->Key, key)) {
      return node;
    }
  }

  return NULL;
}

/* Rebuild a stale table's hash order (see HashFind). HashGrow re-slots every
 * live entry by its current HashValue and clears the flag; on OOM the flag
 * stays set and lookups keep using the linear fallback, so staleness is a
 * performance state, never a correctness one. */
static void HashRefresh(MLuaState *L, MLuaTableHeader *th) {
  if (MLuaTableGCHeader(th)->Flags & GCFLAG_HASHSTALE) {
    (void)HashGrow(L, th);
  }
}

static Bool HashSet(MLuaState *L, MLuaTableHeader *th, MLuaValue key,
                    MLuaValue value) {
  U32 hash;
  Size slot;
  Size i;
  Size threshold;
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
     * dropped wholesale when HashGrow rebuilds. Assigning a value to a dead
     * node resurrects it in place. */
    existing->Value = value;
    return TRUE;
  }

  /* Don't insert nil values */
  if (IsNil(value)) {
    return TRUE;
  }

  /* Check if resize needed */
  if (th->NodeCapacity == 0) {
    MLuaTableSetHashInline(th, TRUE);
    th->NodeCapacity = (U32)MLUA_TABLE_INLINE_HASH_CAP;
    for (i = 0; i < MLUA_TABLE_INLINE_HASH_CAP; i++) {
      th->InlineNodes[i].Key = MLUA_NIL;
      th->InlineNodes[i].Value = MLUA_NIL;
    }
  }
  threshold = (th->NodeCapacity * MLUA_TABLE_LOAD_FACTOR) / 100;
  if (MLuaTableNodeCount(th) >= th->NodeCapacity ||
      (!MLuaTableHashIsInline(th) &&
       MLuaTableNodeCount(th) >= threshold)) {
    if (!HashGrow(L, th)) {
      return FALSE;
    }
  }

  /* Insert new node. HashFind above proved the key absent (it probed the
   * whole chain, dead nodes included), so the first dead node on the probe
   * path can be reused without another absence check; reuse keeps NodeCount
   * unchanged (the slot was already occupied). */
  nodes = MLuaTableNodeData(th);
  hash = HashValue(key);
  slot = hash & (th->NodeCapacity - 1);

  for (i = 0; i < th->NodeCapacity; i++) {
    Size idx = (slot + i) & (th->NodeCapacity - 1);
    if (IsNil(nodes[idx].Key)) {
      nodes[idx].Key = key;
      nodes[idx].Value = value;
      MLuaTableIncNodeCount(th);
      return TRUE;
    }
    if (IsNil(nodes[idx].Value)) {
      nodes[idx].Key = key;
      nodes[idx].Value = value;
      return TRUE;
    }
  }

  return FALSE; /* Should never happen with proper resizing */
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

Bool MLuaTableSetField(MLuaState *L, MLuaValue tbl, MLuaValue key,
                       MLuaValue value) {
  if (!IsTable(tbl) || IsNil(key)) {
    return FALSE;
  }
  return HashSet(L, MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl)), key,
                 value);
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
    L->ErrorMsg = "attempt to create a hole in a table array";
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
  MLuaGCHeader *gch;
  MLuaTableHeader *th;
  Size i;
  Bool foundCurrent;
  MLuaValue *array;
  MLuaTableNode *nodes;

  UNUSED(L);
  if (!IsTable(tbl)) {
    return MLUA_NIL;
  }

  gch = (MLuaGCHeader *)GetPtr(tbl);
  th = MLUA_TABLEHEADER(gch);

  foundCurrent = IsNil(key); /* Start from beginning if key is nil */
  array = MLuaTableArrayData(th);

#if MLUA_TABLE_NUM_ARRAYS
  /* Typed array part: materialize elements as we pass them. The generic
   * array loop below is a no-op for NUM tables (ArrayLen is 0). */
  if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
    Size len = TypedLen(th);
    for (i = 0; i < len; i++) {
      if (foundCurrent) {
        MLuaValue v = TypedArrayGet(L, th, i + 1);
        if (IsNil(v)) {
          return MLUA_NIL; /* OOM: ErrorMsg set, caller distinguishes */
        }
        *value = v;
        return MakeInt((I32)(i + 1));
      }
      if (IsInt(key) && MLuaGetIntVal(key) == (I32)(i + 1)) {
        foundCurrent = TRUE;
      }
    }
  }
#endif

  /* First iterate array part */
  for (i = 0; i < th->ArrayLen; i++) {
    MLuaValue arrKey = MakeInt((I32)(i + 1));

    if (foundCurrent) {
      if (!IsNil(array[i])) {
        *value = array[i];
        return arrKey;
      }
    } else if (IsInt(key) && MLuaGetIntVal(key) == (I32)(i + 1)) {
      foundCurrent = TRUE;
    }
  }

  /* Then iterate hash part. Dead nodes (Value nil, deleted) are never
   * yielded, but their preserved Key still matches the resume scan - so
   * deleting the current key during a pairs() traversal keeps iterating
   * from the right position instead of ending early. */
  nodes = MLuaTableNodeData(th);
  for (i = 0; i < th->NodeCapacity; i++) {
    MLuaTableNode *node = &nodes[i];

    if (IsNil(node->Key)) {
      continue;
    }

    if (foundCurrent) {
      if (!IsNil(node->Value)) {
        *value = node->Value;
        return node->Key;
      }
    } else if (MLuaRawEqual(node->Key, key)) {
      foundCurrent = TRUE;
    }
  }

  return MLUA_NIL; /* End of table */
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
    L->ErrorMsg = IsNil(tbl) ? "attempt to index a nil value"
                             : "attempt to index a non-table value";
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
    L->ErrorMsg = IsNil(tbl) ? "attempt to index a nil value"
                             : "attempt to index a non-table value";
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
  }

  L->ErrorMsg = NULL;
  if (!MLuaTableSet(L, tbl, key, value)) {
    /* MLuaTableSet sets a specific message for the hole case; fall back to a
       generic one for other failures (e.g. allocation failure). */
    if (!L->ErrorMsg) {
      L->ErrorMsg = "table operation failed";
    }
    return MLUA_ERR_RUNTIME;
  }

  return MLUA_OK;
}
