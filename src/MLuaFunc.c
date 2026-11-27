/*
 * MicroLua - MLuaFunc.c
 * Function closures and upvalues
 */

#include "MLuaFunc.h"
#include "MLuaGC.h"

/* ========================================================================== */
/* Closure Creation                                                           */
/* ========================================================================== */

MLuaClosure *MLuaClosureNew(MLuaState *L, MLuaProto *proto,
                            Size numUpvalues) {
  MLuaGCHeader *header;
  MLuaClosure *cl;
  Size n, i;

  if (!proto || numUpvalues > 255 || proto->UpvaluesSize > 255) {
    return NULL;
  }
  n = proto->UpvaluesSize;
  header = MLuaAllocObjectNC(L, OBJTYPE_FUNCTION,
                             sizeof(MLuaClosure) - sizeof(MLuaGCHeader) +
                                 n * sizeof(MLuaUpvalue *));
  if (!header) {
    return NULL;
  }
  cl = MLUA_CLOSURE(header);
  cl->Proto = proto;
  for (i = 0; i < n; i++) {
    MLUA_CLOSURE_UPVALS(cl)[i] = NULL;
  }
  return cl;
}

/* ========================================================================== */
/* Upvalue Management                                                         */
/* ========================================================================== */

MLuaUpvalue *MLuaUpvalueNew(MLuaState *L, MLuaValue *slot) {
  MLuaGCHeader *header = MLuaAllocObject(
      L, OBJTYPE_UPVALUE, sizeof(MLuaUpvalue) - sizeof(MLuaGCHeader));
  MLuaUpvalue *uv;

  if (!header) {
    return NULL;
  }

  MLUA_GCSETFLAG(header, GCFLAG_UVOPEN);
  uv = MLUA_UPVALUE(header);
  uv->Location = slot;
  uv->U.Next = NULL;

  return uv;
}

void MLuaUpvalueClose(MLuaUpvalue *uv) {
  if (!uv)
    return;

  /* Copy value from stack to internal storage */
  uv->U.Closed = *uv->Location;
  /* Point to internal storage. The collector reads open/closed from the
   * flag, never from the pointer: a rebased open Location can coincide
   * with some upvalue's pre-move &Closed. */
  uv->Location = &uv->U.Closed;
  MLUA_GCCLEARFLAG(&uv->Header, GCFLAG_UVOPEN);
}

/*
 * Open upvalue list is stored per-state, sorted by stack slot address
 * (highest addresses first for efficient closing).
 */

MLuaUpvalue *MLuaFindUpvalue(MLuaState *L, MLuaValue *slot) {
  MLuaUpvalue *uv;
  MLuaUpvalue *prev = NULL;
  MLuaUpvalue *newUv;

  /* Search for existing upvalue pointing to this slot */
  for (uv = L->OpenUpvalues; uv != NULL; uv = uv->U.Next) {
    if (uv->Location == slot) {
      /* Found existing upvalue for this slot */
      return uv;
    }
    /* List is sorted by slot address (highest first) */
    if (uv->Location < slot) {
      break; /* Insert point found */
    }
    prev = uv;
  }

  /* Create new upvalue */
  newUv = MLuaUpvalueNew(L, slot);
  if (!newUv) {
    return NULL;
  }

  /* Insert into list at correct position */
  newUv->U.Next = uv;
  if (prev) {
    prev->U.Next = newUv;
  } else {
    L->OpenUpvalues = newUv;
  }

  return newUv;
}

void MLuaCloseUpvalues(MLuaState *L, MLuaValue *level) {
  /*
   * Close all open upvalues that point to stack slots at or above 'level'.
   * Since list is sorted by slot address (highest first), we can stop
   * when we hit a slot below level.
   */
  while (L->OpenUpvalues != NULL && L->OpenUpvalues->Location >= level) {
    MLuaUpvalue *uv = L->OpenUpvalues;
    L->OpenUpvalues = uv->U.Next;
    MLuaUpvalueClose(uv);
  }
}
