/*
 * MicroLua - TestCoro.c
 * Coroutine C-API tests and GC-under-memory-pressure stress tests.
 *
 * These tests run real Lua workloads in small constrained heaps so that the
 * mark-compact collector actually fires (the safepoint design collects at
 * instruction boundaries), exercising relocation of closures, upvalues,
 * protos, tables, strings and suspended coroutine contexts.
 */

#include "MLuaAlloc.h"
#include "MLuaCore.h"
#include "MLuaGC.h"
#include "MLuaString.h"
#include "MLuaThread.h"
#include "MLuaVM.h"
#include <stdio.h>
#include <string.h>

static int TestsPassed = 0;
static int TestsFailed = 0;

#define TEST(name) static void Test_##name(void)
#define RUN_TEST(name)                                                         \
  do {                                                                         \
    printf("  Testing %s... ", #name);                                         \
    Test_##name();                                                             \
    printf("OK\n");                                                            \
    TestsPassed++;                                                             \
  } while (0)

#define ASSERT(expr)                                                           \
  do {                                                                         \
    if (!(expr)) {                                                             \
      printf("FAILED\n    Assertion failed: %s\n", #expr);                     \
      TestsFailed++;                                                           \
      return;                                                                  \
    }                                                                          \
  } while (0)

#define ASSERT_EQ(a, b) ASSERT((a) == (b))
#define ASSERT_NE(a, b) ASSERT((a) != (b))

#define TEST_HEAP_SIZE (96 * 1024)
static U8 TestHeap[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

static MLuaState *NewState(void) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  if (L) {
    MLuaOpenLibs(L);
  }
  return L;
}

/* Compare a Lua string value against a C string */
static Bool StrIs(MLuaValue v, const char *expect) {
  const char *s = MLuaStringData(v);
  Size len = MLuaStringLen(v);
  return s && len == StrLen(expect) && MemCmp(s, expect, len) == 0;
}

/* Run a script and require a global named 'result' to equal an int */
static Bool RunAndCheckInt(MLuaState *L, const char *src, I32 expected) {
  MLuaStatus st = MLuaDoString(L, src, StrLen(src), "test");
  MLuaValue v;
  if (st != MLUA_OK) {
    printf("(script error: %s) ", L->ErrorMsg ? L->ErrorMsg : "?");
    return FALSE;
  }
  v = MLuaGetGlobal(L, "result");
  if (!IsInt(v)) {
    printf("(result not an int) ");
    return FALSE;
  }
  if (GetInt(v) != expected) {
    printf("(result=%d expected=%d) ", (int)GetInt(v), (int)expected);
    return FALSE;
  }
  return TRUE;
}

/* ========================================================================== */
/* Coroutine C API                                                            */
/* ========================================================================== */

TEST(Coro_YieldOutsideCoroutine) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  /* Yield with no coroutine running must fail, not crash */
  ASSERT_EQ(MLuaThreadYield(L, 0), MLUA_ERRRUN);
  ASSERT_NE(L->ErrorMsg, NULL);
}

TEST(Coro_ResumeNonThread) {
  MLuaState *L = NewState();
  Size nres = 0;
  ASSERT_NE(L, NULL);

  ASSERT_EQ(MLuaThreadResume(L, MakeInt(42), NULL, 0, &nres), MLUA_ERRRUN);
  ASSERT_EQ(nres, 0);
}

TEST(Coro_InvalidNativeCounts) {
  MLuaState *L = NewState();
  const char *src = "co = coroutine.create(function() return 1 end)";
  Size nres = 99;
  MLuaValue co;
  Size top;
  ASSERT_NE(L, NULL);
  ASSERT_EQ(MLuaDoString(L, src, StrLen(src), "t"), MLUA_OK);
  co = MLuaGetGlobal(L, "co");
  top = L->EvalTop;
  ASSERT_EQ(MLuaThreadResume(L, co, NULL, -1, &nres), MLUA_ERRRUN);
  ASSERT_EQ(nres, 0);
  ASSERT_EQ(L->EvalTop, top);
  ASSERT_EQ(MLuaThreadResume(L, co, NULL, 1, &nres), MLUA_ERRRUN);
  ASSERT_EQ(nres, 0);
  ASSERT_EQ(L->EvalTop, top);
  ASSERT_EQ(MLuaThreadResume(L, co, NULL, 0, NULL), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, top);
}

/* Fill the main eval stack to its configured maximum (it grows on demand,
 * so "no room" means the limit, not the current capacity). Returns the
 * previous top for restoring. */
static Size FillEvalToMax(MLuaState *L) {
  Size top = L->EvalTop;
  while (L->EvalTop < MLUA_STACK_SLOTS_MAX) {
    MLuaPush(L, MLUA_NIL);
  }
  return top;
}

TEST(Coro_ResultCapacityIsAtomic) {
  MLuaState *L = NewState();
  Size nres = 99;
  MLuaValue co;
  Size top;
  Size full;
  Size oldResults;
  const char *src = "co = coroutine.create(function() return 1, 2 end)";
  ASSERT_NE(L, NULL);
  ASSERT_EQ(MLuaDoString(L, src, StrLen(src), "t"), MLUA_OK);
  co = MLuaGetGlobal(L, "co");
  top = FillEvalToMax(L); /* no room for either returned value */
  full = L->EvalTop;
  oldResults = L->LastCallResults;
  ASSERT_EQ(MLuaThreadResume(L, co, NULL, 0, &nres), MLUA_ERRRUN);
  ASSERT_EQ(nres, 0);
  ASSERT_EQ(L->EvalTop, full);
  ASSERT_EQ(L->LastCallResults, oldResults);
  L->EvalTop = top;
}

TEST(Coro_DeadContextReclaimed) {
  MLuaState *L = NewState();
  MLuaMemoryStats before, after;
  MLuaThread *th;
  const char *start =
      "co=coroutine.create(function() "
      "local t={41}; escaped=function() return t[1]+1 end; "
      "coroutine.yield(); return escaped end); "
      "assert(coroutine.resume(co))";
  const char *finish = "assert(coroutine.close(co)); result=escaped()";
  ASSERT_NE(L, NULL);
  ASSERT_EQ(MLuaDoString(L, start, StrLen(start), "retain-coro"), MLUA_OK);
  MLuaGCCollect(L);
  MLuaGetMemoryStats(L, &before);
  ASSERT(RunAndCheckInt(L, finish, 42));
  MLuaGCCollect(L);
  MLuaGetMemoryStats(L, &after);
  th = MLUA_THREAD((MLuaGCHeader *)GetPtr(MLuaGetGlobal(L, "co")));
  ASSERT_EQ(th->Status, THREAD_DEAD);
  ASSERT_EQ(th->Ctx.EvalStack, NULL);
  ASSERT_EQ(th->Ctx.Args, NULL);
  ASSERT_EQ(th->Ctx.Frames, NULL);
  ASSERT(after.HeapUsed < before.HeapUsed);
  ASSERT(RunAndCheckInt(L, "assert(coroutine.close(co)); result=escaped()", 42));
}

TEST(Coro_ResultOverflowClosesUpvalues) {
  MLuaState *L = NewState();
  Size nres, top;
  MLuaValue co;
  const char *src =
      "co=coroutine.create(function() local n=42; "
      "escaped=function() return n end; coroutine.yield(1,2) end)";
  ASSERT_NE(L, NULL);
  ASSERT_EQ(MLuaDoString(L, src, StrLen(src), "overflow-coro"), MLUA_OK);
  co = MLuaGetGlobal(L, "co");
  top = FillEvalToMax(L);
  ASSERT_EQ(MLuaThreadResume(L, co, NULL, 0, &nres), MLUA_ERRRUN);
  L->EvalTop = top;
  MLuaGCCollect(L);
  ASSERT(RunAndCheckInt(L, "result=escaped()", 42));
}

static int SnapshotReserved(MLuaState *L) {
  MLuaMemoryStats stats;
  MLuaGetMemoryStats(L, &stats);
  MLuaPush(L, MLuaMakeInt(L, (I32)stats.ExecReservedBytes));
  return 1;
}

TEST(Coro_MemoryStatsKeepMainReservation) {
  MLuaState *L = NewState();
  MLuaMemoryStats stats;
  ASSERT_NE(L, NULL);
  MLuaRegisterGlobal(L, "snapshot_reserved", SnapshotReserved);
  MLuaGetMemoryStats(L, &stats);
  ASSERT(RunAndCheckInt(L,
      "local co=coroutine.create(function() return snapshot_reserved() end); "
      "local ok,n=coroutine.resume(co); assert(ok); result=n",
      (I32)stats.ExecReservedBytes));
}

TEST(Coro_StatusTransitions) {
  MLuaState *L = NewState();
  const char *src = "co = coroutine.create(function()\n"
                    "  coroutine.yield()\n"
                    "end)\n"
                    "s1 = coroutine.status(co)\n"
                    "coroutine.resume(co)\n"
                    "s2 = coroutine.status(co)\n"
                    "coroutine.resume(co)\n"
                    "s3 = coroutine.status(co)\n";
  ASSERT_NE(L, NULL);

  ASSERT_EQ(MLuaDoString(L, src, StrLen(src), "t"), MLUA_OK);
  ASSERT(StrIs(MLuaGetGlobal(L, "s1"), "suspended"));
  ASSERT(StrIs(MLuaGetGlobal(L, "s2"), "suspended"));
  ASSERT(StrIs(MLuaGetGlobal(L, "s3"), "dead"));
}

TEST(VM_FrameOverflow) {
  MLuaState *L = NewState();
  /* Non-tail recursion must hit the frame cap and ERROR, not crash.
   * (n + recurse(...) prevents the tail-call optimization.) */
  const char *src = "local function recurse(n) return 1 + recurse(n + 1) end\n"
                    "ok, err = pcall(recurse, 1)\n";
  ASSERT_NE(L, NULL);

  ASSERT_EQ(MLuaDoString(L, src, StrLen(src), "t"), MLUA_OK);
  ASSERT_EQ(MLuaGetGlobal(L, "ok"), MLUA_FALSE);
}

/* ========================================================================== */
/* GC Under Memory Pressure                                                   */
/* ========================================================================== */

TEST(GC_StringChurnReclaimed) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  /* Thousands of distinct transient strings would exhaust a 96KB heap many
   * times over; weak interning + compaction must reclaim them. */
  ASSERT(RunAndCheckInt(L,
                        "local n = 0\n"
                        "for i = 1, 3000 do\n"
                        "  local s = 'prefix-' .. i .. '-suffix'\n"
                        "  n = n + string.len(s)\n"
                        "end\n"
                        "result = n\n",
                        /* lengths: 'prefix--suffix' = 14 + digits */
                        14 * 3000 + 9 * 1 + 90 * 2 + 900 * 3 + 2001 * 4));
}

TEST(GC_TableChurnReclaimed) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  ASSERT(RunAndCheckInt(L,
                        "local total = 0\n"
                        "for i = 1, 2000 do\n"
                        "  local t = { i, i + 1, i + 2 }\n"
                        "  total = total + t[1] + t[3]\n"
                        "end\n"
                        "result = total\n",
                        /* sum of (i + i+2) for i=1..2000 */
                        2 * (2000 * 2001 / 2) + 2 * 2000));
}

/* A sealed state through real collections: the sealed-name table is a GC
 * root that moves, and the globals table rehashes as new globals arrive --
 * the write guard must survive both, and the compile-time bound library
 * functions keep working. */
TEST(GC_SealedStateSurvivesCompaction) {
  MLuaState *L = NewState();
  U32 cycles;
  ASSERT_NE(L, NULL);
  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  cycles = L->GCCycleCount;

  {
    const char *src =
                        "local s = 0\n"
                        "for i = 1, 3000 do\n"
                        "  local t = { tostring(i), i }\n"
                        "  _ENV_g = t\n"
                        "  s = s + math.abs(-t[2]) % 7 + string.len(t[1])\n"
                        "end\n"
                        "for i = 1, 200 do\n" /* grow (rehash) the globals */
                        "  load('gx' .. i .. ' = ' .. i)()\n"
                        "end\n"
                        "assert(not pcall(function() math.abs = nil end))\n"
                        "assert(not pcall(function() tostring = nil end))\n"
                        "assert(not pcall(load('string = 1')))\n"
                        "result = s + gx200\n";
    MLuaStatus st = MLuaDoString(L, src, StrLen(src), "sealed-gc");
    ASSERT_EQ(st, MLUA_OK);
  }
  ASSERT(L->GCCycleCount > cycles); /* collections really happened */
  {
    MLuaValue v = MLuaGetGlobal(L, "result");
    I32 expect = 200;
    I32 i;
    for (i = 1; i <= 3000; i++) {
      I32 digits = i >= 1000 ? 4 : i >= 100 ? 3 : i >= 10 ? 2 : 1;
      expect += i % 7 + digits;
    }
    ASSERT(IsInt(v));
    ASSERT_EQ(GetInt(v), expect);
  }
}

TEST(GC_ClosureChurnSurvivesCompaction) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  /* Closures + upvalues created in bulk; a long-lived closure made early
   * must still work after many collections moved it around. */
  ASSERT(RunAndCheckInt(L,
                        "local function mk(v) return function() return v end "
                        "end\n"
                        "local keeper = mk(777)\n"
                        "local sum = 0\n"
                        "for i = 1, 2000 do\n"
                        "  local f = mk(i)\n"
                        "  sum = sum + f()\n"
                        "end\n"
                        "result = keeper() + (sum - sum)\n",
                        777));
}

TEST(GC_ClosedUpvalueSurvivesCompaction) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  /* The counter's upvalue is CLOSED when make() returns; its Location
   * self-pointer must be recomputed every time compaction moves it. */
  ASSERT(RunAndCheckInt(L,
                        "local function make()\n"
                        "  local count = 0\n"
                        "  return function()\n"
                        "    count = count + 1\n"
                        "    return count\n"
                        "  end\n"
                        "end\n"
                        "local counter = make()\n"
                        "for i = 1, 1500 do\n"
                        "  local junk = { 'churn' .. i }\n"
                        "  counter()\n"
                        "end\n"
                        "result = counter()\n",
                        1501));
}

TEST(GC_SuspendedCoroutineSurvivesCompaction) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  /* A coroutine suspended two Lua frames deep, holding locals and a
   * pending vararg count, must survive heavy allocation churn on the
   * main thread (its frames' protos/closures all relocate). */
  ASSERT(RunAndCheckInt(
      L,
      "local co = coroutine.create(function(base, ...)\n"
      "  local stash = 'kept-' .. base\n"
      "  local nv = select('#', ...)\n"
      "  local function inner(x)\n"
      "    coroutine.yield(x)\n"
      "    return nv + x\n"
      "  end\n"
      "  local r = inner(base * 2)\n"
      "  return r + string.len(stash)\n"
      "end)\n"
      "local ok1, y = coroutine.resume(co, 10, 'a', 'b', 'c')\n"
      "local churn = 0\n"
      "for i = 1, 1500 do\n"
      "  local junk = { data = 'x' .. i }\n"
      "  churn = churn + #junk.data\n"
      "end\n"
      "local ok2, fin = coroutine.resume(co)\n"
      /* fin = (3 varargs + 20) + len('kept-10')=7 -> 30 */
      "result = (ok1 and ok2) and (y * 100 + fin) or -1\n",
      20 * 100 + 30));
}

TEST(GC_ExplicitCollectWithGCRef) {
  MLuaState *L = NewState();
  MLuaGCRef ref;
  MLuaValue str;
  ASSERT_NE(L, NULL);

  /* A C-held reference must survive an explicit collection and be
   * remapped if the string moves. */
  str = MLuaStringNew(L, "anchored-string-payload", 23);
  ASSERT(IsPtr(str));
  MLuaPushGCRef(L, &ref, str);

  MLuaGCCollect(L);

  ASSERT(IsPtr(ref.Value));
  ASSERT(StrIs(ref.Value, "anchored-string-payload"));
  MLuaPopGCRef(L, &ref);
}

TEST(GC_HeapShrinksAfterChurn) {
  MLuaState *L = NewState();
  Size before;
  Size after;
  ASSERT_NE(L, NULL);

  const char *churn = "for i = 1, 500 do local t = { 'a' .. i } end\n";
  ASSERT_EQ(MLuaDoString(L, churn, StrLen(churn), "t"), MLUA_OK);

  before = MLuaMemoryUsed(L);
  MLuaGCCollect(L);
  after = MLuaMemoryUsed(L);

  /* Compaction must reclaim a meaningful share of the churned garbage */
  ASSERT(after < before);
}

/*
 * Non-zeroed allocations (MLuaAllocNC / MLuaAllocObjectNC) under real GC
 * pressure: accumulator concat and array growth allocate through the NC
 * paths, the 96 KB heap forces collections mid-loop, and the compactor
 * relocates freshly NC-allocated objects (including their uninitialized
 * padding tails). Exact final contents pin that no byte the runtime reads
 * was left to garbage.
 */
TEST(GC_NoClearAllocSurvivesCompaction) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  /* Accumulator concat: every step allocates the result via the NC path;
   * dead predecessors force repeated compaction in 96 KB. 400 iterations
   * of "xy" -> 800 chars + digits interleaved for content variety. */
  const char *concat = "local s = ''\n"
                       "for i = 1, 400 do s = s .. (i % 10) .. 'y' end\n"
                       "result = #s\n";
  ASSERT(RunAndCheckInt(L, concat, 800));

  /* Array + hash growth through the NC paths, with churn so collections
   * interleave; verify content integrity element by element. */
  const char *tables = "local t = {}\n"
                       "for i = 1, 2000 do t[i] = i * 3 end\n"
                       "local h = {}\n"
                       "for i = 1, 300 do h['k' .. i] = i end\n"
                       "local sum = 0\n"
                       "for i = 1, 2000 do sum = sum + (t[i] - i * 3) end\n"
                       "for i = 1, 300 do sum = sum + (h['k' .. i] - i) end\n"
                       "result = sum\n";
  ASSERT(RunAndCheckInt(L, tables, 0));

  /* string.rep / reverse / upper build through MLuaAllocNC scratch */
  const char *strfns = "local r = string.rep('ab', 200)\n"
                       "local v = string.reverse(r)\n"
                       "local u = string.upper(r)\n"
                       "result = #v + #u + (string.sub(v, 1, 2) == 'ba' and 1 or 0)\n"
                       "         + (string.sub(u, 1, 2) == 'AB' and 1 or 0)\n";
  ASSERT(RunAndCheckInt(L, strfns, 802));
}

/*
 * Pins the intern-table OOM fallback: when the heap is too full of
 * collectable garbage for the intern table to resize (allocations never
 * collect), new strings must still intern into the not-yet-grown table --
 * NEVER escape un-interned. The historical failure returned textually
 * equal strings as distinct values, so `('k'..i) == ('k'..i)` went false
 * and table lookups by rebuilt keys silently missed (seen on generic32 at
 * a 96 KB limit; this workload recreates that pressure).
 */
TEST(GC_InternSurvivesResizeOOM) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  const char *src = "local s = ''\n"
                    "for i = 1, 400 do s = s .. (i % 10) .. 'y' end\n"
                    "local t = {}\n"
                    "for i = 1, 2000 do t[i] = i * 3 end\n"
                    "local h = {}\n"
                    "local badeq, badhit = 0, 0\n"
                    "for i = 1, 300 do\n"
                    "  h['k' .. i] = i\n"
                    "  if ('k' .. i) ~= ('k' .. i) then badeq = badeq + 1 end\n"
                    "  if h['k' .. i] ~= i then badhit = badhit + 1 end\n"
                    "end\n"
                    "for i = 1, 300 do\n"
                    "  if h['k' .. i] ~= i then badhit = badhit + 1 end\n"
                    "end\n"
                    "result = badeq * 1000 + badhit\n";
  ASSERT(RunAndCheckInt(L, src, 0));
}

/*
 * Behavioral pin for headroom-proportional GC pacing: the same accumulator
 * loop must collect at most a handful of times in a roomy 1 MB heap (the
 * headroom term hands out MBs of allowance per cycle) while still
 * collecting -- repeatedly -- in the tight 96 KB heap. Guards against the
 * headroom term silently regressing to per-50KB collections in big heaps,
 * and against it suppressing collections where they are load-bearing.
 */
#define ROOMY_HEAP_SIZE (1024 * 1024)
static U8 RoomyHeap[ROOMY_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

TEST(GC_HeadroomPacing) {
  const char *churn = "local s = ''\n"
                      "for i = 1, 2000 do s = s .. (i % 10) .. 'y' end\n"
                      "result = #s\n";

  {
    MLuaState *L = MLuaStateInit(RoomyHeap, ROOMY_HEAP_SIZE);
    ASSERT_NE(L, NULL);
    MLuaOpenLibs(L);
    ASSERT(RunAndCheckInt(L, churn, 4000));
#if MLUA_GC_HEADROOM_DIV && MLUA_GC_HEADROOM_MAX_PERCENT
    /* ~4 MB of transient allocation through a 1 MB heap: the headroom
     * allowance is capped relative to LIVE bytes, so the heap does not
     * balloon toward the arena size just because it is free (the
     * uncapped allowance peaked at ~250 KB here; live is ~20 KB) */
    ASSERT(L->HeapPeak < 96 * 1024);
#elif MLUA_GC_HEADROOM_DIV
    /* uncapped: the free-space allowance (~250 KB/cycle at DIV=4) bounds
     * collections to ~20 */
    ASSERT(L->GCCycleCount < 50);
#endif
    ASSERT(L->GCCycleCount > 0);
  }

  {
    MLuaState *L = NewState(); /* tight 96 KB heap */
    ASSERT_NE(L, NULL);
    ASSERT(RunAndCheckInt(L, churn, 4000));
    /* Tight heaps must still collect aggressively */
    ASSERT(L->GCCycleCount > 5);
  }
}

/*
 * Collections at safepoints INSIDE a running coroutine. Historically fatal
 * twice over: MLuaFirstObjOffset derived the carve boundary from L's
 * context-switched array sizes (so the heap walk started at a bogus
 * offset, computed no forwarding addresses, and compact wiped the live
 * heap), and MarkRoots never marked the running coroutine's own
 * Eval/Locals/Args/Frames heap buffers (so they were collected out from
 * under the executing VM). Either way the next RELOAD_FRAME dereferenced
 * garbage. The accumulator loop below allocates enough inside the
 * coroutine to force several collections while it is the current thread.
 */
TEST(GC_CollectInsideRunningCoroutine) {
  MLuaState *L = NewState();
  ASSERT_NE(L, NULL);

  const char *src = "local co = coroutine.create(function()\n"
                    "  local s = ''\n"
                    "  for i = 1, 1500 do s = s .. (i % 10) .. 'z' end\n"
                    "  return #s\n"
                    "end)\n"
                    "local ok, len = coroutine.resume(co)\n"
                    "result = (ok and 1 or 0) * len\n";
  ASSERT(RunAndCheckInt(L, src, 3000));
  ASSERT(L->GCCycleCount > 0); /* the loop must actually have collected */
}


/*
 * Open upvalues alias a coroutine's Locals buffer, which compaction moves.
 * The collector used to rebase them while walking upvalue chains it had
 * already half-remapped to post-move addresses (the running coroutine's
 * list head was remapped first; parked threads' chains could be remapped
 * by an earlier upvalue object in the heap walk), reading unpopulated
 * memory: upvalues silently pointed at garbage, depending on GC timing.
 * Sweep a range of heap sizes so collections land at many phases, with
 * both a RUNNING coroutine holding open upvalues and PARKED ones (plus a
 * coroutine deep enough to grow its stacks).
 */
TEST(GC_OpenUpvaluesFollowMovingCoroutineLocals) {
  const char *src =
      "local function worker(base)\n"
      "  local a, b, c = base, base + 1, base + 2\n"
      "  local fa = function() return a end\n"
      "  local fb = function() return b end\n"
      "  local fc = function() return c end\n"
      "  local junk = {}\n"
      "  for i = 1, 600 do\n"
      "    junk[(i - 1) % 40 + 1] = {i, tostring(i)}\n"
      "    if fa() + fb() + fc() ~= 3 * base + 3 then error('corrupt') end\n"
      "    if i % 150 == 0 then coroutine.yield(fa()) end\n"
      "  end\n"
      "  return fa() + fb() + fc()\n"
      "end\n"
      "local function deep(n, base)\n"
      "  local mine = n + base\n"
      "  local get = function() return mine end\n"
      "  if n > 0 then return deep(n - 1, base) + get() - mine end\n"
      "  return worker(base)\n"
      "end\n"
      "local pre = {}\n"
      "for i = 1, 100 do pre[i] = {i} end\n"
      "local cos = {}\n"
      "for k = 1, 4 do cos[k] = coroutine.create(deep) end\n"
      "pre = nil\n"
      "local total, live = 0, 4\n"
      "local first = true\n"
      "while live > 0 do\n"
      "  live = 0\n"
      "  for k = 1, 4 do\n"
      "    if coroutine.status(cos[k]) ~= 'dead' then\n"
      "      local ok, v\n"
      "      if first then ok, v = coroutine.resume(cos[k], 30, k * 10)\n"
      "      else ok, v = coroutine.resume(cos[k]) end\n"
      "      if not ok then error(v) end\n"
      "      if coroutine.status(cos[k]) == 'dead' then total = total + v end\n"
      "      live = live + 1\n"
      "    end\n"
      "  end\n"
      "  first = false\n"
      "end\n"
      "result = total\n";
  Size kb;
  /* sum over k of (3 * 10k + 3) */
  for (kb = 64; kb <= 256; kb += 8) {
    MLuaState *L = MLuaStateInit(RoomyHeap, kb * 1024);
    ASSERT_NE(L, NULL);
    MLuaOpenLibs(L);
    ASSERT(RunAndCheckInt(L, src, 312));
    ASSERT(L->GCCycleCount > 0);
  }
}


/* The same hazard on the MAIN thread, whose stacks are heap buffers that
 * grow and move too: deep recursion grows its locals while every level
 * holds an open upvalue, and garbage churn forces collections that slide
 * the buffer under them. */
TEST(GC_OpenUpvaluesFollowMovingMainLocals) {
  const char *src =
      "local function deep(n)\n"
      "  local mine = n * 3\n"
      "  local get = function() return mine end\n"
      "  local junk = {}\n"
      "  for i = 1, 6 do junk[i] = {i, tostring(n * i)} end\n"
      "  if n > 0 then\n"
      "    local below = deep(n - 1)\n"
      "    if get() ~= n * 3 then error('corrupt at ' .. n) end\n"
      "    mine = mine + 1\n"
      "    return below + get()\n"
      "  end\n"
      "  return get()\n"
      "end\n"
      "result = deep(45)\n";
  Size kb;
  /* sum_{n=1..45} (3n + 1) */
  for (kb = 40; kb <= 200; kb += 8) {
    MLuaState *L = MLuaStateInit(RoomyHeap, kb * 1024);
    ASSERT_NE(L, NULL);
    MLuaOpenLibs(L);
    ASSERT(RunAndCheckInt(L, src, 3150));
    ASSERT(L->GCCycleCount > 0);
  }
}

/* ========================================================================== */
/* Main                                                                       */
/* ========================================================================== */

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);
  printf("TestCoro:\n");

  RUN_TEST(Coro_YieldOutsideCoroutine);
  RUN_TEST(Coro_ResumeNonThread);
  RUN_TEST(Coro_InvalidNativeCounts);
  RUN_TEST(Coro_ResultCapacityIsAtomic);
  RUN_TEST(Coro_DeadContextReclaimed);
  RUN_TEST(Coro_ResultOverflowClosesUpvalues);
  RUN_TEST(Coro_MemoryStatsKeepMainReservation);
  RUN_TEST(Coro_StatusTransitions);
  RUN_TEST(VM_FrameOverflow);
  RUN_TEST(GC_StringChurnReclaimed);
  RUN_TEST(GC_TableChurnReclaimed);
  RUN_TEST(GC_SealedStateSurvivesCompaction);
  RUN_TEST(GC_ClosureChurnSurvivesCompaction);
  RUN_TEST(GC_ClosedUpvalueSurvivesCompaction);
  RUN_TEST(GC_SuspendedCoroutineSurvivesCompaction);
  RUN_TEST(GC_ExplicitCollectWithGCRef);
  RUN_TEST(GC_HeapShrinksAfterChurn);
  RUN_TEST(GC_NoClearAllocSurvivesCompaction);
  RUN_TEST(GC_InternSurvivesResizeOOM);
  RUN_TEST(GC_OpenUpvaluesFollowMovingCoroutineLocals);
  RUN_TEST(GC_OpenUpvaluesFollowMovingMainLocals);
  RUN_TEST(GC_HeadroomPacing);
  RUN_TEST(GC_CollectInsideRunningCoroutine);

  printf("Results: %d passed, %d failed\n", TestsPassed, TestsFailed);
  return TestsFailed > 0 ? 1 : 0;
}
