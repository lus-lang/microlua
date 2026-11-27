/*
 * MicroLua - MLuaFunc.h
 * Function closures and upvalues
 */

#ifndef MLUA_FUNC_H
#define MLUA_FUNC_H

#include "MLuaAlloc.h"
#include "MLuaCode.h"
#include "MLuaCore.h"
#include "MLuaValue.h"

/* ========================================================================== */
/* Upvalue                                                                    */
/* ========================================================================== */

/*
 * Upvalue structure - represents a closed-over variable.
 * When open (header flag GCFLAG_UVOPEN): Location points to a stack slot
 * and Next links the owning context's open list, sorted by slot address.
 * When closed: Location points to Closed, which holds the value. The two
 * states never need Next and Closed at once, so they share storage.
 */
typedef struct MLuaUpvalue MLuaUpvalue;
struct MLuaUpvalue {
  MLuaGCHeader Header; /* GC header (type = OBJTYPE_UPVALUE) */
  MLuaValue *Location; /* Pointer to value (stack slot or &Closed) */
  union {
    MLuaUpvalue *Next; /* Open: next open upvalue */
    MLuaValue Closed;  /* Closed: the value itself */
  } U;
};


/* Get upvalue from GC header */
#define MLUA_UPVALUE(gch) ((MLuaUpvalue *)(gch))

/* ========================================================================== */
/* Closure (Lua Function)                                                     */
/* ========================================================================== */

/*
 * Lua closure - a function prototype with captured upvalues.
 * The upvalue array follows the struct in memory; its length is the
 * prototype's UpvaluesSize (not duplicated here).
 */
typedef struct MLuaClosure MLuaClosure;
struct MLuaClosure {
  MLuaGCHeader Header; /* GC header (type = OBJTYPE_FUNCTION) */
  MLuaProto *Proto;    /* Function prototype */
  /* MLuaUpvalue* Upvalues[Proto->UpvaluesSize] follows in memory */
};

/* Get closure from GC header */
#define MLUA_CLOSURE(gch) ((MLuaClosure *)(gch))

/* Get upvalue array for closure */
#define MLUA_CLOSURE_UPVALS(cl)                                                \
  ((MLuaUpvalue **)((U8 *)(cl) + sizeof(MLuaClosure)))

/* ========================================================================== */
/* C Function                                                                 */
/* ========================================================================== */

/* C function signature: takes state, returns number of results. C functions
 * are always light (registered by index, no upvalues). */
typedef int (*MLuaCFunction)(MLuaState *L);

/* (Call frames are MLuaFrame in MLuaAlloc.h — the VM is frame-iterative.) */

/* ========================================================================== */
/* Closure API                                                                */
/* ========================================================================== */

/*
 * Create a new Lua closure from a prototype with proto->UpvaluesSize NULL
 * upvalue slots. numUpvalues is validated (at most 255) for API
 * compatibility; the prototype decides the slot count.
 */
MLuaClosure *MLuaClosureNew(MLuaState *L, MLuaProto *proto,
                            Size numUpvalues);

/*
 * Create a new open upvalue pointing to a stack slot.
 */
MLuaUpvalue *MLuaUpvalueNew(MLuaState *L, MLuaValue *slot);

/*
 * Close an upvalue - copy value from stack to internal storage.
 */
void MLuaUpvalueClose(MLuaUpvalue *uv);

/*
 * Find an existing open upvalue for a stack slot, or create one.
 */
MLuaUpvalue *MLuaFindUpvalue(MLuaState *L, MLuaValue *slot);

/*
 * Close all upvalues at or above the given stack level.
 */
void MLuaCloseUpvalues(MLuaState *L, MLuaValue *level);

#endif /* MLUA_FUNC_H */
