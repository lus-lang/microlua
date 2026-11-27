/* Cross-module implementation helpers; not an embedding API. */
#ifndef MLUA_INTERNAL_H
#define MLUA_INTERNAL_H

#include "MLuaThread.h"
#include "MLuaTable.h"
#include "MLuaCode.h"

/* Called after switching out of a dying coroutine and transferring results. */
void MLuaThreadReleaseContext(MLuaThread *th);

/* Grow the RUNNING context's stack `part` to hold at least `needed` slots
 * (frames for MLUA_STACK_FRAMES). On failure L->ErrorMsg is "out of
 * memory" or NULL (past the per-part maximum: the caller names its own
 * overflow -- see STACK_FAIL_MSG). May move the stack: bumps MoveEpoch. */
#define STACK_FAIL_MSG(L, overflow) ((L)->ErrorMsg ? (L)->ErrorMsg : (overflow))
#define MLUA_STACK_EVAL 0 /* the value stack: locals and operands */
#define MLUA_STACK_ARGS 2
#define MLUA_STACK_FRAMES 3
Bool MLuaGrowStack(MLuaState *L, int part, Size needed);

/* Try extending an owned raw allocation at the constrained heap's tail.
 * Never collects or moves it; FALSE leaves the allocation unchanged.
 * The caller must initialize the added payload before the next safepoint. */
Bool MLuaAllocGrowTail(MLuaState *L, void *payload, Size size);
/* Release a RAW buffer's bytes past `used` in place (no copy, no transient
 * peak): at the heap top they are reclaimed immediately, elsewhere they
 * become a dead filler the next collection reclaims. Constrained heaps
 * only; a no-op in vector mode or when nothing would be released. */
void MLuaAllocShrinkTail(MLuaState *L, void *payload, Size used);

/* Only identity keys can disappear without affecting next(t, recreatedKey).
 * Strings and boxed integers remain strong even in deleted entries. */
static inline Bool MLuaTableWeakDeadKey(MLuaValue key) {
  if (IsPtr(key)) {
    U8 type = MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(key));
    return type != OBJTYPE_STRING && type != OBJTYPE_INT;
  }
  return FALSE;
}

/* Vector-mode gray-list link slot in the allocator block prefix. */
MLuaGCHeader **MLuaVectorGraySlot(MLuaGCHeader *obj);

/* Reserve hash capacity for `extra` more entries (one rebuild at most). */
Bool MLuaTableReserve(MLuaState *L, MLuaValue tbl, Size extra);

/* All marks must be final and all object headers still intact. */
void MLuaTableSweepDeadKeys(MLuaTableHeader *th);

#if MLUA_ENABLE_LINEINFO
/* Decode the next line-map entry. *pc and *line are running totals (start
 * both at 0): entries are delta-coded. Bytecode input is validated by
 * MLuaUndump before a map reaches this trusted decoder. */
Bool MLuaReadLineMap(MLuaProto *p, Size *offset, Size *pc, Size *line);

#if MLUA_INT_MOD_MAGIC
/* C-truncated a % d by a cached magic multiplier (MLuaVM.c); d != 0 and
 * not (MLUA_INT_MIN, -1) */
I32 MLuaIntModMagic(MLuaState *L, I32 a, I32 d);
#endif
#endif

#endif
