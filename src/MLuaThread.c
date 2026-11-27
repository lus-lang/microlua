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
#include "MLuaInternal.h"
#include "MLuaString.h"
#include "MLuaVM.h"

/* ========================================================================== */
/* Context Save/Load                                                          */
/* ========================================================================== */

static void SaveCtx(MLuaState *L, MLuaExecCtx *c) {
  c->EvalStack = L->EvalStack;
  c->EvalStackSize = (MLuaIdx)L->EvalStackSize;
  c->EvalTop = (MLuaIdx)L->EvalTop;

  c->LocalsBase = (MLuaIdx)L->LocalsBase;

  c->Args = L->Args;
  c->ArgsSize = (MLuaIdx)L->ArgsSize;
  c->ArgsBase = (MLuaIdx)L->ArgsBase;
  c->ArgsTop = (MLuaIdx)L->ArgsTop;
  c->ArgsCount = (MLuaIdx)L->ArgsCount;

  c->Frames = L->Frames;
  c->FrameCap = (MLuaIdx)L->FrameCap;
  c->FrameTop = (MLuaIdx)L->FrameTop;

  c->OpenUpvalues = L->OpenUpvalues;
}

static void LoadCtx(MLuaState *L, const MLuaExecCtx *c) {
  L->EvalStack = c->EvalStack;
  L->EvalStackSize = c->EvalStackSize;
  L->EvalTop = c->EvalTop;

  L->LocalsBase = c->LocalsBase;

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

/* ========================================================================== */
/* Growable Execution Stacks                                                  */
/* ========================================================================== */
/*
 * Every context starts with small stacks (MLUA_MAIN_*_SIZE for the main
 * thread, MLUA_THREAD_*_SIZE for coroutines) and doubles whichever one
 * overflows, up to MLUA_DEFAULT_*_SIZE / MLUA_THREAD_*_MAX. Only the
 * RUNNING context grows (its buffers are the ones installed in L), and
 * only from the overflow checks of frame pushes, C-call argument windows
 * and MLuaPush -- points where a GC could equally have moved the same
 * buffers, so every raw-pointer cache downstream already re-derives from L
 * (MoveEpoch tells the C-call return path to do so). The old buffer is
 * simply abandoned to the collector; a buffer at the constrained heap's
 * tail extends in place instead.
 */
static Bool GrowBuffer(MLuaState *L, void **buf, Size *size, Size elem,
                       Size needed, Size max, Bool values) {
  Size newSize = *size ? *size : 1;
  Size bytes, i;
  U8 *nb;

  if (needed > max) {
    L->ErrorMsg = NULL; /* a genuine limit: the caller names the overflow */
    return FALSE;
  }
  while (newSize < needed) {
    newSize *= 2;
  }
  if (newSize > max) {
    newSize = max;
  }
  bytes = newSize * elem;
  if (MLuaAllocGrowTail(L, *buf, bytes)) {
    nb = (U8 *)*buf;
  } else {
    nb = (U8 *)MLuaAllocNC(L, bytes);
    if (!nb) {
      L->ErrorMsg = MLUA_E(4, "out of memory");
      return FALSE;
    }
    MemCpy(nb, *buf, *size * elem);
  }
  if (values) {
    for (i = *size; i < newSize; i++) {
      ((MLuaValue *)nb)[i] = MLUA_NIL;
    }
  }
  *buf = nb;
  *size = newSize;
  L->MoveEpoch++;
  return TRUE;
}

/* Open upvalues alias a value stack: after it moved, rebase every open
 * Location that pointed into the old buffer */
static void RebaseOpen(MLuaUpvalue *uv, MLuaValue *old, Size oldSize,
                       MLuaValue *now) {
  if (now == old) {
    return;
  }
  for (; uv != NULL; uv = uv->U.Next) {
    if (uv->Location >= old && uv->Location < old + oldSize) {
      uv->Location = now + (uv->Location - old);
    }
  }
}

Bool MLuaGrowStack(MLuaState *L, int part, Size needed) {
  Bool co = L->CurrentThread != NULL;
  switch (part) {
  case MLUA_STACK_EVAL: {
    MLuaValue *old = L->EvalStack;
    Size oldSize = L->EvalStackSize;
    if (!GrowBuffer(L, (void **)&L->EvalStack, &L->EvalStackSize,
                    sizeof(MLuaValue), needed,
                    co ? MLUA_THREAD_STACK_SLOTS_MAX : MLUA_STACK_SLOTS_MAX,
                    TRUE)) {
      return FALSE;
    }
    RebaseOpen(L->OpenUpvalues, old, oldSize, L->EvalStack);
    return TRUE;
  }
  case MLUA_STACK_ARGS:
    return GrowBuffer(L, (void **)&L->Args, &L->ArgsSize, sizeof(MLuaValue),
                      needed, co ? MLUA_THREAD_ARGS_MAX : MLUA_DEFAULT_ARGS_SIZE,
                      TRUE);
  default:
    return GrowBuffer(L, (void **)&L->Frames, &L->FrameCap, sizeof(MLuaFrame),
                      needed,
                      co ? MLUA_THREAD_FRAMES_MAX : MLUA_DEFAULT_FRAMES_SIZE,
                      FALSE);
  }
}

/* Grow a PARKED context's value stack -- a suspended coroutine's or main's
 * while a coroutine runs (never the running one: its live registers are in
 * L). Its own open upvalues follow the move. */
static Bool CtxReserveEval(MLuaState *L, MLuaExecCtx *c, Size need) {
  void *buf;
  Size size;
  if (need <= c->EvalStackSize) {
    return TRUE;
  }
  buf = c->EvalStack;
  size = c->EvalStackSize;
  if (!GrowBuffer(L, &buf, &size, sizeof(MLuaValue), need,
                  c == &L->MainCtx ? MLUA_STACK_SLOTS_MAX
                                   : MLUA_THREAD_STACK_SLOTS_MAX,
                  TRUE)) {
    return FALSE;
  }
  RebaseOpen(c->OpenUpvalues, c->EvalStack, c->EvalStackSize,
             (MLuaValue *)buf);
  c->EvalStack = (MLuaValue *)buf;
  c->EvalStackSize = (MLuaIdx)size;
  return TRUE;
}

/* The context that describes the CURRENT thread of execution */
static MLuaExecCtx *OwnerCtx(MLuaState *L) {
  return L->CurrentThread ? &L->CurrentThread->Ctx : &L->MainCtx;
}

void MLuaThreadReleaseContext(MLuaThread *th) {
  /* A failed result transfer may terminate a suspended frame, so do not
   * assume RunVM already closed every upvalue. Escaped closures keep the
   * closed values alive after the execution buffers become unreachable. */
  while (th->Ctx.OpenUpvalues) {
    MLuaUpvalue *uv = th->Ctx.OpenUpvalues;
    th->Ctx.OpenUpvalues = uv->U.Next;
    MLuaUpvalueClose(uv);
  }
  MemSet(&th->Ctx, 0, sizeof(th->Ctx));
  th->Resumer = NULL;
  th->XferBase = 0;
  th->XferCount = 0;
}

/* ========================================================================== */
/* Thread Creation                                                            */
/* ========================================================================== */

MLuaValue MLuaThreadNew(MLuaState *L, MLuaValue func) {
  MLuaGCHeader *gch;
  MLuaThread *th;
  MLuaValue *eval;
  MLuaValue *args;
  MLuaFrame *frames;
  Size evalBytes;
  Size argsBytes;
  Size frameBytes;
  Size i;

  /* Validate that func is a function */
  if (!IsFunction(func) && !IsLightFunc(func)) {
    return MLUA_NIL;
  }

  /* Allocations do not collect. These owned raw buffers move only at VM
   * safepoints, where the collector remaps the thread's context pointers,
   * and when the running coroutine grows them (MLuaGrowStack). */
  evalBytes = MLUA_THREAD_STACK_SLOTS * sizeof(MLuaValue);
  argsBytes = MLUA_THREAD_ARGS_SIZE * sizeof(MLuaValue);
  frameBytes = MLUA_THREAD_FRAMES_SIZE * sizeof(MLuaFrame);
  eval = (MLuaValue *)MLuaAllocNC(L, evalBytes);
  args = (MLuaValue *)MLuaAllocNC(L, argsBytes);
  frames = (MLuaFrame *)MLuaAllocNC(L, frameBytes); /* read up to FrameTop */
  if (!eval || !args || !frames) {
    return MLUA_NIL;
  }

  gch = MLuaAllocObject(L, OBJTYPE_THREAD, sizeof(MLuaThread));
  if (!gch) {
    return MLUA_NIL;
  }

  th = MLUA_THREAD(gch);

  th->Ctx.EvalStack = eval;
  th->Ctx.EvalStackSize = MLUA_THREAD_STACK_SLOTS;
  th->Ctx.Args = args;
  th->Ctx.ArgsSize = MLUA_THREAD_ARGS_SIZE;
  th->Ctx.Frames = frames;
  th->Ctx.FrameCap = MLUA_THREAD_FRAMES_SIZE;

  for (i = 0; i < MLUA_THREAD_STACK_SLOTS; i++) {
    eval[i] = MLUA_NIL;
  }
  for (i = 0; i < MLUA_THREAD_ARGS_SIZE; i++) {
    args[i] = MLUA_NIL;
  }

  /* Not started: the function waits at EvalStack[0], FrameTop == 0 */
  th->Ctx.EvalStack[0] = func;
  th->Ctx.EvalTop = 1;
  th->Ctx.LocalsBase = 0;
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
  th->ResumeWant = MLUA_WANT_ALL;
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
    L->ErrorMsg = MLUA_E(49, "null coroutine result count");
    return MLUA_ERRRUN;
  }
  *nres = 0;

  if (nargs < 0) {
    L->ErrorMsg = MLUA_E(50, "negative coroutine argument count");
    return MLUA_ERRRUN;
  }
  if (nargs > 0 && !argv) {
    L->ErrorMsg = MLUA_E(51, "null coroutine argument vector");
    return MLUA_ERRRUN;
  }

  if (!MLuaIsThread(thread)) {
    L->ErrorMsg = MLUA_E(52, "cannot resume non-thread");
    return MLUA_ERRRUN;
  }

  gch = (MLuaGCHeader *)GetPtr(thread);
  th = MLUA_THREAD(gch);

  if (th->Status == THREAD_DEAD) {
    L->ErrorMsg = MLUA_E(53, "cannot resume dead coroutine");
    return MLUA_ERRRUN;
  }
  if (th->Status != THREAD_SUSPENDED) {
    L->ErrorMsg = MLUA_E(54, "cannot resume non-suspended coroutine");
    return MLUA_ERRRUN;
  }
  /* Resuming nests a RunVM on the native stack: refuse before switching,
   * so the coroutine stays suspended and resumable */
  if (L->CCallDepth + 1 >= MLUA_MAX_CCALLS) {
    L->ErrorMsg = MLUA_E(55, "C stack overflow");
    return MLUA_ERRRUN;
  }

  inputCount = (Size)nargs;
  {
    /* Room for the resume arguments on the target's (parked) stack */
    Size need;
    if (th->Ctx.EvalTop > th->Ctx.EvalStackSize ||
        !MLuaSizeAdd(th->Ctx.FrameTop == 0 ? 1 : th->Ctx.EvalTop,
                     th->Ctx.FrameTop == 0 || inputCount ? inputCount : 1,
                     &need) ||
        !CtxReserveEval(L, &th->Ctx, need)) {
      L->ErrorMsg = MLUA_E(56, "coroutine argument stack overflow");
      return MLUA_ERRRUN;
    }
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

    {
      Size start = L->EvalTop;
      if (nargs == 0) {
        L->EvalStack[L->EvalTop++] = MLUA_NIL; /* >=1-result convention */
        L->LastCallResults = 1;
      } else {
        for (i = 0; i < inputCount; i++) {
          L->EvalStack[start + i] = argv[i];
        }
        L->EvalTop = start + inputCount;
        L->LastCallResults = inputCount;
      }
      /* The yield ran inside a CALL0/CALL1: its result count is fixed
       * (there is no ADJUST after it to do this) */
      if (th->ResumeWant != MLUA_WANT_ALL) {
        L->EvalTop = start + th->ResumeWant;
        L->LastCallResults = th->ResumeWant;
      }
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
    const char *msg = L->ErrorMsg ? L->ErrorMsg : MLUA_E(62, "error");
    th->ErrorValue = MLuaErrorString(L, msg);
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
    L->ErrorMsg = MLUA_E(57, "invalid coroutine yield window");
    transferCount = 0;
  }

  resumerCtx = prev ? &prev->Ctx : &L->MainCtx;
  if ((status == MLUA_OK || status == MLUA_YIELD) &&
      (resumerCtx->EvalTop > resumerCtx->EvalStackSize ||
       (transferCount > resumerCtx->EvalStackSize - resumerCtx->EvalTop &&
        !CtxReserveEval(L, resumerCtx,
                        resumerCtx->EvalTop + transferCount)))) {
    status = MLUA_ERRRUN;
    L->ErrorMsg = MLUA_E(58, "coroutine result stack overflow");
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
    MLuaThreadReleaseContext(th);
    return MLUA_OK;
  }

  /* Error, including failure to transfer yielded results to the resumer. */
  th->Status = THREAD_DEAD;
  MLuaThreadReleaseContext(th);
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
    L->ErrorMsg = MLUA_E(59, "invalid coroutine yield result count");
    return MLUA_ERRRUN;
  }

  if (!th) {
    L->ErrorMsg = MLUA_E(60, "attempt to yield from outside a coroutine");
    return MLUA_ERRRUN;
  }

  if (L->CCallDepth != th->BaseCCalls) {
    L->ErrorMsg = MLUA_E(61, "attempt to yield across a C-call boundary");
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
