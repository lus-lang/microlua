/*
 * MicroLua - MLuaThread.c
 * Coroutine implementation
 *
 * Each coroutine owns a complete execution context (MLuaExecCtx). Resuming
 * saves the resumer's context (main's into L->MainCtx, a parent coroutine's
 * into its own thread object), loads the target's context into L, and runs
 * the frame machine. Yielding sets L->YieldFlag; the dispatch loop saves
 * the resume point and returns MLUA_YIELD up to MLuaThreadResume, which
 * swaps the contexts back and hands the yielded values to the resumer.
 */

#include "MLuaThread.h"
#include "MLuaFunc.h"
#include "MLuaGC.h"
#include "MLuaString.h"
#include "MLuaVM.h"

/* ========================================================================== */
/* Context Save/Load                                                          */
/* ========================================================================== */

static void SaveCtx(MLuaState *L, MLuaExecCtx *c) {
  c->EvalStack = L->EvalStack;
  c->EvalStackSize = L->EvalStackSize;
  c->EvalTop = L->EvalTop;

  c->Locals = L->Locals;
  c->LocalsSize = L->LocalsSize;
  c->LocalsBase = L->LocalsBase;
  c->LocalsTop = L->LocalsTop;

  c->Args = L->Args;
  c->ArgsSize = L->ArgsSize;
  c->ArgsBase = L->ArgsBase;
  c->ArgsTop = L->ArgsTop;
  c->ArgsCount = L->ArgsCount;

  c->Frames = L->Frames;
  c->FrameCap = L->FrameCap;
  c->FrameTop = L->FrameTop;

  c->OpenUpvalues = L->OpenUpvalues;
}

static void LoadCtx(MLuaState *L, const MLuaExecCtx *c) {
  L->EvalStack = c->EvalStack;
  L->EvalStackSize = c->EvalStackSize;
  L->EvalTop = c->EvalTop;

  L->Locals = c->Locals;
  L->LocalsSize = c->LocalsSize;
  L->LocalsBase = c->LocalsBase;
  L->LocalsTop = c->LocalsTop;

  L->Args = c->Args;
  L->ArgsSize = c->ArgsSize;
  L->ArgsBase = c->ArgsBase;
  L->ArgsTop = c->ArgsTop;
  L->ArgsCount = c->ArgsCount;

  L->Frames = c->Frames;
  L->FrameCap = c->FrameCap;
  L->FrameTop = c->FrameTop;

  L->OpenUpvalues = c->OpenUpvalues;
}

/* The context that describes the CURRENT thread of execution */
static MLuaExecCtx *OwnerCtx(MLuaState *L) {
  return L->CurrentThread ? &L->CurrentThread->Ctx : &L->MainCtx;
}

/* ========================================================================== */
/* Thread Creation                                                            */
/* ========================================================================== */

MLuaValue MLuaThreadNew(MLuaState *L, MLuaValue func) {
  MLuaGCHeader *gch;
  MLuaThread *th;
  MLuaValue *eval;
  MLuaValue *locals;
  MLuaValue *args;
  MLuaFrame *frames;
  Size evalBytes;
  Size localsBytes;
  Size argsBytes;
  Size frameBytes;
  Size i;

  /* Validate that func is a function */
  if (!IsFunction(func) && !IsLightFunc(func)) {
    return MLUA_NIL;
  }

  /* Allocate the context buffers FIRST (raw heap allocations that never
   * move), keeping the thread object allocation last so 'func' need not
   * survive an allocation while unanchored — pre-Phase-3 the GC cannot
   * relocate, and post-Phase-3 these are pinned RAW objects. */
  if (!MLuaSizeMul(MLUA_THREAD_EVAL_SIZE, sizeof(MLuaValue), &evalBytes) ||
      !MLuaSizeMul(MLUA_THREAD_LOCALS_SIZE, sizeof(MLuaValue), &localsBytes) ||
      !MLuaSizeMul(MLUA_THREAD_ARGS_SIZE, sizeof(MLuaValue), &argsBytes) ||
      !MLuaSizeMul(MLUA_THREAD_FRAMES_SIZE, sizeof(MLuaFrame), &frameBytes)) {
    return MLUA_NIL;
  }
  eval = (MLuaValue *)MLuaAlloc(L, evalBytes);
  locals = (MLuaValue *)MLuaAlloc(L, localsBytes);
  args = (MLuaValue *)MLuaAlloc(L, argsBytes);
  frames = (MLuaFrame *)MLuaAlloc(L, frameBytes);
  if (!eval || !locals || !args || !frames) {
    return MLUA_NIL;
  }

  gch = MLuaAllocObject(L, OBJTYPE_THREAD, sizeof(MLuaThread));
  if (!gch) {
    return MLUA_NIL;
  }

  th = MLUA_THREAD(gch);

  th->Ctx.EvalStack = eval;
  th->Ctx.EvalStackSize = MLUA_THREAD_EVAL_SIZE;
  th->Ctx.Locals = locals;
  th->Ctx.LocalsSize = MLUA_THREAD_LOCALS_SIZE;
  th->Ctx.Args = args;
  th->Ctx.ArgsSize = MLUA_THREAD_ARGS_SIZE;
  th->Ctx.Frames = frames;
  th->Ctx.FrameCap = MLUA_THREAD_FRAMES_SIZE;

  for (i = 0; i < MLUA_THREAD_EVAL_SIZE; i++) {
    eval[i] = MLUA_NIL;
  }
  for (i = 0; i < MLUA_THREAD_LOCALS_SIZE; i++) {
    locals[i] = MLUA_NIL;
  }
  for (i = 0; i < MLUA_THREAD_ARGS_SIZE; i++) {
    args[i] = MLUA_NIL;
  }

  /* Not started: the function waits at EvalStack[0], FrameTop == 0 */
  th->Ctx.EvalStack[0] = func;
  th->Ctx.EvalTop = 1;
  th->Ctx.LocalsBase = 0;
  th->Ctx.LocalsTop = 0;
  th->Ctx.ArgsBase = 0;
  th->Ctx.ArgsTop = 0;
  th->Ctx.ArgsCount = 0;
  th->Ctx.FrameTop = 0;
  th->Ctx.OpenUpvalues = NULL;

  th->Status = THREAD_SUSPENDED;
  th->Resumer = NULL;
  th->BaseCCalls = 0;
  th->XferBase = 0;
  th->XferCount = 0;
  th->ErrorValue = MLUA_NIL;

  return MakePtr(gch);
}

/* ========================================================================== */
/* Thread Resume                                                              */
/* ========================================================================== */

int MLuaThreadResume(MLuaState *L, MLuaValue thread, const MLuaValue *argv,
                     int nargs, Size *nres) {
  MLuaGCHeader *gch;
  MLuaThread *th;
  MLuaThread *prev;
  MLuaStatus status;
  Size inputCount;
  Size transferCount;
  Size savedLastCallResults;
  MLuaExecCtx *resumerCtx;
  Size i;

  if (!nres) {
    L->ErrorMsg = "null coroutine result count";
    return MLUA_ERRRUN;
  }
  *nres = 0;

  if (nargs < 0) {
    L->ErrorMsg = "negative coroutine argument count";
    return MLUA_ERRRUN;
  }
  if (nargs > 0 && !argv) {
    L->ErrorMsg = "null coroutine argument vector";
    return MLUA_ERRRUN;
  }

  if (!MLuaIsThread(thread)) {
    L->ErrorMsg = "cannot resume non-thread";
    return MLUA_ERRRUN;
  }

  gch = (MLuaGCHeader *)GetPtr(thread);
  th = MLUA_THREAD(gch);

  if (th->Status == THREAD_DEAD) {
    L->ErrorMsg = "cannot resume dead coroutine";
    return MLUA_ERRRUN;
  }
  if (th->Status != THREAD_SUSPENDED) {
    L->ErrorMsg = "cannot resume non-suspended coroutine";
    return MLUA_ERRRUN;
  }

  inputCount = (Size)nargs;
  if (th->Ctx.EvalTop > th->Ctx.EvalStackSize ||
      (th->Ctx.FrameTop == 0
           ? (inputCount > th->Ctx.EvalStackSize - 1)
           : ((inputCount == 0 ? 1 : inputCount) >
              th->Ctx.EvalStackSize - th->Ctx.EvalTop))) {
    L->ErrorMsg = "coroutine argument stack overflow";
    return MLUA_ERRRUN;
  }

  savedLastCallResults = L->LastCallResults;

  /* Save the resumer's context and switch over */
  SaveCtx(L, OwnerCtx(L));

  prev = L->CurrentThread;
  th->Resumer = prev;
  if (prev) {
    prev->Status = THREAD_NORMAL;
  }
  L->CurrentThread = th;
  th->Status = THREAD_RUNNING;

  LoadCtx(L, &th->Ctx);

  if (th->Ctx.FrameTop == 0) {
    /* First resume: the function sits at EvalStack[0]; arguments follow */
    for (i = 0; i < inputCount; i++) {
      L->EvalStack[1 + i] = argv[i];
    }
    L->EvalTop = 1 + inputCount;

    /* MLuaCall increments CCallDepth itself; the body runs at depth+1 */
    th->BaseCCalls = L->CCallDepth + 1;
    status = MLuaCall(L, nargs, -1);
  } else {
    /* Resuming after a yield: release the yield-args window reserved at
     * suspension, then push the resume arguments as the pending yield
     * call's results. */
    L->ArgsTop = th->XferBase;

    if (nargs == 0) {
      L->EvalStack[L->EvalTop++] = MLUA_NIL; /* >=1-result convention */
      L->LastCallResults = 1;
    } else {
      Size start = L->EvalTop;
      for (i = 0; i < inputCount; i++) {
        L->EvalStack[start + i] = argv[i];
      }
      L->EvalTop = start + inputCount;
      L->LastCallResults = inputCount;
    }

    /* Re-entering the suspended frames is a C boundary too */
    L->CCallDepth++;
    th->BaseCCalls = L->CCallDepth;
    status = MLuaRunSuspended(L);
    L->CCallDepth--;
  }

  /* A collection at a safepoint inside the coroutine may have MOVED the
   * thread objects: the GC updates L->CurrentThread and every Resumer
   * link, but not these C locals. Re-derive both before touching them --
   * writing through the stale th would update a dead copy (Status stuck
   * RUNNING, Ctx snapshot lost) while the live object goes untouched. */
  th = L->CurrentThread;
  prev = th->Resumer;

  if (status != MLUA_OK && status != MLUA_YIELD) {
    const char *msg = L->ErrorMsg ? L->ErrorMsg : "error";
    th->ErrorValue = MLuaStringNew(L, msg, StrLen(msg));
  }

  /* Capture the thread's final state, switch back to the resumer */
  SaveCtx(L, &th->Ctx);

  transferCount = status == MLUA_YIELD
                      ? th->XferCount
                      : (status == MLUA_OK ? th->Ctx.EvalTop : 0);
  if ((status == MLUA_YIELD &&
       (th->XferBase > th->Ctx.ArgsSize ||
        transferCount > th->Ctx.ArgsSize - th->XferBase))) {
    status = MLUA_ERRRUN;
    L->ErrorMsg = "invalid coroutine yield window";
    transferCount = 0;
  }

  resumerCtx = prev ? &prev->Ctx : &L->MainCtx;
  if ((status == MLUA_OK || status == MLUA_YIELD) &&
      (resumerCtx->EvalTop > resumerCtx->EvalStackSize ||
       transferCount > resumerCtx->EvalStackSize - resumerCtx->EvalTop)) {
    status = MLUA_ERRRUN;
    L->ErrorMsg = "coroutine result stack overflow";
    transferCount = 0;
  }

  L->CurrentThread = prev;
  if (prev) {
    prev->Status = THREAD_RUNNING;
  }
  LoadCtx(L, OwnerCtx(L));

  if (status == MLUA_YIELD) {
    th->Status = THREAD_SUSPENDED;

    /* Hand the yielded values (the yield call's arguments) to the resumer */
    for (i = 0; i < transferCount; i++) {
      L->EvalStack[L->EvalTop + i] = th->Ctx.Args[th->XferBase + i];
    }
    L->EvalTop += transferCount;
    L->LastCallResults = transferCount;
    *nres = transferCount;
    return MLUA_YIELD;
  }

  if (status == MLUA_OK) {
    /* Finished: frame 0's EvalBase is 0, so the return values are exactly
     * EvalStack[0..EvalTop) of the thread's context. */
    th->Status = THREAD_DEAD;
    for (i = 0; i < transferCount; i++) {
      L->EvalStack[L->EvalTop + i] = th->Ctx.EvalStack[i];
    }
    L->EvalTop += transferCount;
    L->LastCallResults = transferCount;
    *nres = transferCount;
    th->Ctx.EvalTop = 0;
    return MLUA_OK;
  }

  /* Error: the thread dies; its frames were already unwound by RunVM */
  th->Status = THREAD_DEAD;
  L->LastCallResults = savedLastCallResults;
  if (IsNil(th->ErrorValue)) {
    th->ErrorValue = MLuaStringNew(L, "error", 5);
  }
  return status;
}

/* ========================================================================== */
/* Thread Yield                                                               */
/* ========================================================================== */

int MLuaThreadYield(MLuaState *L, int nresults) {
  MLuaThread *th = L->CurrentThread;

  if (nresults < 0 || (Size)nresults > L->ArgsCount) {
    L->ErrorMsg = "invalid coroutine yield result count";
    return MLUA_ERRRUN;
  }

  if (!th) {
    L->ErrorMsg = "attempt to yield from outside a coroutine";
    return MLUA_ERRRUN;
  }

  if (L->CCallDepth != th->BaseCCalls) {
    L->ErrorMsg = "attempt to yield across a C-call boundary";
    return MLUA_ERRRUN;
  }

  /* The yield values are exactly this C call's arguments: hand the window
   * over to the resumer (the dispatch loop keeps it reserved). */
  th->XferBase = L->ArgsBase;
  th->XferCount = (Size)nresults;

  L->YieldFlag = TRUE;
  return MLUA_OK;
}

/* ========================================================================== */
/* Thread Status                                                              */
/* ========================================================================== */

MLuaThreadStatus MLuaThreadGetStatus(MLuaValue thread) {
  MLuaGCHeader *gch;
  MLuaThread *th;

  if (!MLuaIsThread(thread)) {
    return THREAD_DEAD;
  }

  gch = (MLuaGCHeader *)GetPtr(thread);
  th = MLUA_THREAD(gch);

  return th->Status;
}

/* ========================================================================== */
/* Type Check                                                                 */
/* ========================================================================== */

Bool MLuaIsThread(MLuaValue val) {
  MLuaGCHeader *gch;

  if (!IsPtr(val) || IsNil(val)) {
    return FALSE;
  }

  gch = (MLuaGCHeader *)GetPtr(val);
  return MLUA_OBJTYPE(gch) == OBJTYPE_THREAD;
}
