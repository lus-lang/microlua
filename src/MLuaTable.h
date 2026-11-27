/*
 * MicroLua - MLuaTable.h
 * Bifurcated table structure (array + hash parts)
 */

#ifndef MLUA_TABLE_H
#define MLUA_TABLE_H

#include "MLuaAlloc.h"
#include "MLuaCore.h"
#include "MLuaValue.h"

/* ========================================================================== */
/* Table Structure                                                            */
/* ========================================================================== */
/*
 * Tables have two parts:
 * 1. Array part: contiguous array for integer keys 1..n (no holes allowed)
 * 2. Hash part: hash table for all other keys
 *
 * Tables can have a "forward" table for prototype delegation.
 * If a key is not found in this table, the lookup continues in forward.
 */

/* Hash table node. Empty = {nil,nil}; deleted = {key,nil}. After GC,
 * an unreachable identity key becomes {nil,false}, keeping the probe chain
 * occupied without retaining the key. Such nodes are never exposed to Lua. */
typedef struct {
  MLuaValue Key;
  MLuaValue Value;
} MLuaTableNode;

/*
 * NodeState packs the hash part's bookkeeping into one word:
 *   bits 0-23  node count (occupied slots, deleted entries included)
 *   bits 24-28 log2(hash capacity) + 1, 0 = no hash part
 *   bits 29-30 array-part kind (see below)
 *   bit  31    GUARDED: writes are checked (MLuaSealLibraries): a sealed
 *              library table refuses every write; the globals table
 *              refuses writes to the names sealed with it
 * A hash part never exceeds MLUA_GC_MAX_SPAN, i.e. 2^23 nodes on 64-bit
 * targets, so the count field always fits.
 */
#define MLUA_TABLE_NODE_COUNT_MASK 0x00FFFFFFU
#define MLUA_TABLE_NODE_LOG_SHIFT 24
#define MLUA_TABLE_NODE_LOG_MASK ((U32)0x1F << MLUA_TABLE_NODE_LOG_SHIFT)
#define MLUA_TABLE_MAX_NODE_LOG 23
#define MLUA_TABLE_ARRAY_KIND_SHIFT 29
/* (U32)3, not 3U: on targets whose unsigned int is narrower than 32 bits
 * (e.g. 24-bit int), shifting the plain literal by 29 is undefined. */
#define MLUA_TABLE_ARRAY_KIND_MASK ((U32)3 << MLUA_TABLE_ARRAY_KIND_SHIFT)
#define MLUA_TABLE_GUARDED ((U32)1 << 31)

/*
 * Array-part representation kind.
 * ANY: generic MLuaValue slots; a fresh table that may still promote.
 * NUM: raw MLUA_FLOAT elements (32-bit tagging path only, behind
 *      MLUA_TABLE_NUM_ARRAYS); ArrayLen stays 0 so every generic fast path
 *      falls through to the kind-aware slow path by construction.
 * LOCKED: generic slots after a demotion; never promotes again.
 */
#define MLUA_TABLE_ARRAY_ANY 0U
#define MLUA_TABLE_ARRAY_NUM 1U
#define MLUA_TABLE_ARRAY_LOCKED 2U

/*
 * Table header (follows GC header): 32 bytes on 64-bit, 20 on 32-bit, so an
 * empty table spans 40 / 32 bytes. Both parts live in owned RAW buffers
 * (NULL when absent); their capacities are not stored but derived from the
 * buffers' GC spans (array) or the packed log2 (hash). Every slot of an
 * array buffer is initialized, and slots at or beyond ArrayLen are always
 * nil: the collector scans and trims arrays by ArrayLen alone.
 */
typedef struct {
  MLuaValue Forward;     /* Forward table for failed lookups */
  MLuaValue *Array;      /* Array part (NUM kind: an MLuaTableNumArray) */
  MLuaTableNode *Nodes;  /* Hash part, power-of-two slot count */
  U32 ArrayLen;          /* Actual length (# operator) */
  U32 NodeState;         /* Packed count / capacity / kind (see above) */
} MLuaTableHeader;

/* Get table header from GC header */
#define MLUA_TABLEHEADER(gch) ((MLuaTableHeader *)MLUA_OBJDATA(gch))

/* Get GC header back from a table header (inverse of MLUA_TABLEHEADER) */
/* FALSE (with L->ErrorMsg) when tbl is GUARDED against writing key */
Bool MLuaTableGuard(MLuaState *L, MLuaValue tbl, MLuaValue key);

static inline MLuaGCHeader *MLuaTableGCHeader(MLuaTableHeader *th) {
  return (MLuaGCHeader *)((U8 *)th - sizeof(MLuaGCHeader));
}

/* Initial sizes */
#define MLUA_TABLE_INITIAL_ARRAY_SIZE 4

static inline U32 MLuaTableArrayKind(const MLuaTableHeader *th) {
  return (th->NodeState & MLUA_TABLE_ARRAY_KIND_MASK) >>
         MLUA_TABLE_ARRAY_KIND_SHIFT;
}

static inline void MLuaTableSetArrayKind(MLuaTableHeader *th, U32 kind) {
  th->NodeState = (th->NodeState & ~MLUA_TABLE_ARRAY_KIND_MASK) |
                  (kind << MLUA_TABLE_ARRAY_KIND_SHIFT);
}

static inline Size MLuaTableNodeCount(const MLuaTableHeader *th) {
  return (Size)(th->NodeState & MLUA_TABLE_NODE_COUNT_MASK);
}

static inline void MLuaTableSetNodeCount(MLuaTableHeader *th, Size count) {
  th->NodeState = (th->NodeState & ~MLUA_TABLE_NODE_COUNT_MASK) |
                  ((U32)count & MLUA_TABLE_NODE_COUNT_MASK);
}

static inline void MLuaTableIncNodeCount(MLuaTableHeader *th) {
  th->NodeState++; /* count is the low field; never overflows its mask */
}

/* Hash capacity in slots (0 when there is no hash part) */
static inline Size MLuaTableNodeCap(const MLuaTableHeader *th) {
  U32 log = (th->NodeState & MLUA_TABLE_NODE_LOG_MASK) >>
            MLUA_TABLE_NODE_LOG_SHIFT;
  return log ? (Size)1 << (log - 1) : 0;
}

/* Install a hash buffer of 2^log slots with a zero count */
static inline void MLuaTableSetNodes(MLuaTableHeader *th, MLuaTableNode *nodes,
                                     U32 log) {
  th->Nodes = nodes;
  th->NodeState =
      (th->NodeState & (MLUA_TABLE_ARRAY_KIND_MASK | MLUA_TABLE_GUARDED)) |
      ((log + 1) << MLUA_TABLE_NODE_LOG_SHIFT);
}

static inline MLuaValue *MLuaTableArrayData(MLuaTableHeader *th) {
  return th->Array;
}

static inline const MLuaValue *MLuaTableArrayDataConst(const MLuaTableHeader *th) {
  return th->Array;
}

static inline MLuaTableNode *MLuaTableNodeData(MLuaTableHeader *th) {
  return th->Nodes;
}

static inline const MLuaTableNode *
MLuaTableNodeDataConst(const MLuaTableHeader *th) {
  return th->Nodes;
}

/* Byte capacity of an owned part buffer (its span minus the header) */
static inline Size MLuaTableBufferBytes(const void *buf) {
  return buf ? MLUA_OBJSPAN(MLUA_OBJHEADER(buf)) - sizeof(MLuaGCHeader) : 0;
}

/* Generic array capacity in slots. Typed (NUM) arrays have their own
 * element-sized capacity (see MLuaTable.c). */
static inline Size MLuaTableArrayCap(const MLuaTableHeader *th) {
  return MLuaTableBufferBytes(th->Array) / sizeof(MLuaValue);
}

/* ========================================================================== */
/* Table API                                                                  */
/* ========================================================================== */

/*
 * Create a new empty table.
 */
MLuaValue MLuaTableNew(MLuaState *L);

/*
 * Create a table with pre-allocated sizes.
 */
MLuaValue MLuaTableNewSized(MLuaState *L, Size arrayHint, Size hashHint);

/* String-keyed fast paths (no array probe; get follows Forward). The key
 * must not be a positive-integer value - name constants qualify. */
MLuaValue MLuaTableGetField(MLuaState *L, MLuaValue tbl, MLuaValue key);
Bool MLuaTableSetField(MLuaState *L, MLuaValue tbl, MLuaValue key,
                       MLuaValue value);

/*
 * Get a value from a table.
 * Follows forward chain if key not found.
 *
 * @param L     Runtime state
 * @param tbl   Table value
 * @param key   Key to look up
 * @return      Value or MLUA_NIL if not found
 */
MLuaValue MLuaTableGet(MLuaState *L, MLuaValue tbl, MLuaValue key);

/*
 * Set a value in a table.
 * Returns FALSE on error (e.g., memory allocation failed, hole in array).
 *
 * @param L     Runtime state
 * @param tbl   Table value
 * @param key   Key to set
 * @param value Value to set (MLUA_NIL to delete)
 * @return      TRUE on success
 */
Bool MLuaTableSet(MLuaState *L, MLuaValue tbl, MLuaValue key, MLuaValue value);

/* Positional insert/remove with raw array-part shifting (table.insert /
 * table.remove backends). Callers validate pos; FALSE = store failure. */
Bool MLuaTableArrayInsert(MLuaState *L, MLuaValue tbl, Size pos,
                          MLuaValue value);
Bool MLuaTableArrayRemove(MLuaState *L, MLuaValue tbl, Size pos,
                          MLuaValue *removed);

/*
 * Get the length of the array part (# operator).
 */
Size MLuaTableLen(MLuaValue tbl);

/*
 * Append a value to the array part (t[#t + 1] = v).
 */
Bool MLuaTableAppend(MLuaState *L, MLuaValue tbl, MLuaValue value);

/*
 * Set the forward (prototype) table.
 */
void MLuaTableSetForward(MLuaValue tbl, MLuaValue forward);

/*
 * Get the forward (prototype) table.
 */
MLuaValue MLuaTableGetForward(MLuaValue tbl);

/*
 * Get raw value without following forward chain. Reading a typed (NUM)
 * array element materializes a number value, which may allocate; on
 * allocation failure returns MLUA_NIL with L->ErrorMsg set.
 */
MLuaValue MLuaTableRawGet(MLuaState *L, MLuaValue tbl, MLuaValue key);

/*
 * Iterate over table (for pairs()).
 * Returns next key after 'key', or MLUA_NIL if done.
 * Sets *value to the value for the returned key. Typed (NUM) array
 * elements materialize on read; on allocation failure returns MLUA_NIL
 * with L->ErrorMsg set (callers must distinguish that from end-of-table).
 *
 * @param L     Runtime state
 * @param tbl   Table value
 * @param key   Current key (MLUA_NIL to start)
 * @param value Pointer to receive value
 * @return      Next key or MLUA_NIL
 */
MLuaValue MLuaTableNext(MLuaState *L, MLuaValue tbl, MLuaValue key,
                        MLuaValue *value);

#if MLUA_TABLE_NUM_ARRAYS
/*
 * Typed-array fast-path helpers for the VM's fused indexing opcodes: an
 * in-range read (materializes; FALSE on out-of-range or OOM - the generic
 * route then reports the error) and an in-place overwrite of an existing
 * slot with a representable value (appends/demotions return FALSE and take
 * the generic route). Callers must have checked the array kind is NUM.
 */
Bool MLuaTableNumGetFast(MLuaState *L, MLuaTableHeader *th, I32 i,
                         MLuaValue *out);
Bool MLuaTableNumSetFast(MLuaTableHeader *th, I32 i, MLuaValue val);
#endif

/* ========================================================================== */
/* Safe Table API (SPEC.ERRORS.md compliant)                                  */
/* ========================================================================== */

/* Note: MLuaStatus defined in MLuaCore.h (already included above) */

/*
 * Safe get - validates that tbl is a table before accessing.
 * Returns MLUA_ERR_RUNTIME if tbl is not a table.
 */
MLuaStatus MLuaTableGetSafe(MLuaState *L, MLuaValue tbl, MLuaValue key,
                            MLuaValue *out);

/*
 * Safe set - validates that tbl is a table before setting.
 * Returns MLUA_ERR_RUNTIME if tbl is not a table.
 */
MLuaStatus MLuaTableSetSafe(MLuaState *L, MLuaValue tbl, MLuaValue key,
                            MLuaValue value);

#endif /* MLUA_TABLE_H */
