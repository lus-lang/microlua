/*
 * MicroLua - TestAlloc.c
 * Tests for MLuaAlloc.c (heap allocator)
 */

#include "MLuaAlloc.h"
#include "MLuaCore.h"
#include "MLuaDump.h"
#include "MLuaGC.h"
#include "MLuaInternal.h"
#include "MLuaString.h"
#include "MLuaVM.h"
#include <stdio.h>
#include <stdlib.h>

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
#define ASSERT_GT(a, b) ASSERT((a) > (b))
#define ASSERT_LT(a, b) ASSERT((a) < (b))

/* Test heap size */
#define TEST_HEAP_SIZE (64 * 1024) /* 64 KB */
static U8 TestHeap[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

typedef struct {
  Size Allocations;
  Size Frees;
  Size Outstanding;
} CountingAllocator;

/* Keep the returned payload MLUA_ALIGNMENT-aligned on true 32-bit targets:
 * a one-word metadata prefix is only four bytes there. */
typedef union {
  Size SizeBytes;
  U64 AlignAndSize;
} CountingHeader;

static void *CountingAlloc(MLuaState *L, void *ctx, Size size) {
  CountingAllocator *counter = (CountingAllocator *)ctx;
  CountingHeader *header;
  (void)L;
  header = (CountingHeader *)malloc(sizeof(*header) + size);
  if (!header) {
    return NULL;
  }
  header->SizeBytes = size;
  counter->Allocations++;
  counter->Outstanding++;
  return header + 1;
}

static void CountingFree(MLuaState *L, void *ctx, void *ptr) {
  CountingAllocator *counter = (CountingAllocator *)ctx;
  CountingHeader *header;
  (void)L;
  if (!ptr) {
    return;
  }
  header = ((CountingHeader *)ptr) - 1;
  counter->Frees++;
  counter->Outstanding--;
  free(header);
}

typedef struct {
  U8 Bytes[64 * 1024];
  Size Top;
  Size Allocations;
} ArenaAllocator;

static void *ArenaAlloc(MLuaState *L, void *ctx, Size size) {
  ArenaAllocator *arena = (ArenaAllocator *)ctx;
  Size start = ALIGN_UP(arena->Top, MLUA_ALIGNMENT);
  (void)L;
  if (size > sizeof(arena->Bytes) - start) {
    return NULL;
  }
  arena->Top = start + size;
  arena->Allocations++;
  return arena->Bytes + start;
}

/* ========================================================================== */
/* State Initialization Tests                                                 */
/* ========================================================================== */

TEST(StateInit_Basic) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);
  ASSERT_GT(MLuaMemoryTotal(L), 0);
  ASSERT_GT(MLuaMemoryFree(L), 0);
  ASSERT_GT(MLuaMemoryUsed(L), 0); /* State + stack is already allocated */
}

TEST(StateInit_TooSmall) {
  U8 tinyHeap[100];
  MLuaState *L = MLuaStateInit(tinyHeap, sizeof(tinyHeap));
  ASSERT_EQ(L, NULL); /* Should fail - too small */
}

TEST(StateInit_NullMemory) {
  MLuaState *L = MLuaStateInit(NULL, TEST_HEAP_SIZE);
  ASSERT_EQ(L, NULL); /* Should fail - null memory */
}

/* Room for a full value stack plus the doubling copies on the way there */
static U8 StackHeap[MLUA_STACK_SLOTS_MAX * sizeof(MLuaValue) * 3]
    MLUA_ALIGNAS(MLUA_ALIGNMENT);

TEST(StateInit_EvalStackInitialized) {
  MLuaState *L = MLuaStateInit(StackHeap, sizeof(StackHeap));
  Size i;
  ASSERT_NE(L, NULL);
  ASSERT_NE(L->EvalStack, NULL);
  ASSERT_EQ(L->EvalTop, 0);
  /* The value stack (locals + operands) starts small and grows on demand
   * up to the configured maximum */
  ASSERT_EQ(L->EvalStackSize, MLUA_MAIN_STACK_SLOTS);
  /* EvalStack should be initialized to nil */
  ASSERT(IsNil(L->EvalStack[0]));
  for (i = 0; i < MLUA_STACK_SLOTS_MAX; i++) {
    MLuaPush(L, MakeInt((I32)i));
    ASSERT_EQ(L->ErrorMsg, NULL);
  }
  ASSERT_EQ(L->EvalStackSize, MLUA_STACK_SLOTS_MAX);
  ASSERT_EQ(GetInt(L->EvalStack[MLUA_STACK_SLOTS_MAX - 1]),
            (I32)(MLUA_STACK_SLOTS_MAX - 1));
  ASSERT_EQ(GetInt(L->EvalStack[0]), 0);
  MLuaPush(L, MLUA_NIL); /* past the maximum: refused */
  ASSERT_NE(L->ErrorMsg, NULL);
  ASSERT_EQ(L->EvalTop, (Size)MLUA_STACK_SLOTS_MAX);
}

/* ========================================================================== */
/* Allocation Tests                                                           */
/* ========================================================================== */

TEST(Alloc_Basic) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  Size usedBefore = MLuaMemoryUsed(L);

  void *ptr = MLuaAlloc(L, 100);
  ASSERT_NE(ptr, NULL);

  Size usedAfter = MLuaMemoryUsed(L);
  ASSERT_GT(usedAfter, usedBefore);
}

TEST(Alloc_Alignment) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  /* Allocate odd sizes, check alignment. Payloads sit at sizeof(MLuaGCHeader)
   * inside an MLUA_ALIGNMENT-aligned object, so their guarantee is
   * MLUA_GC_HEADER_ALIGN (== MLUA_ALIGNMENT unless a port packs the header).
   * Object headers themselves must stay MLUA_ALIGNMENT-aligned. */
  void *p1 = MLuaAlloc(L, 1);
  void *p2 = MLuaAlloc(L, 7);
  void *p3 = MLuaAlloc(L, 13);

  ASSERT(IS_ALIGNED((UPtr)p1, MLUA_GC_HEADER_ALIGN));
  ASSERT(IS_ALIGNED((UPtr)p2, MLUA_GC_HEADER_ALIGN));
  ASSERT(IS_ALIGNED((UPtr)p3, MLUA_GC_HEADER_ALIGN));

  ASSERT(IS_ALIGNED((UPtr)MLUA_OBJHEADER(p1), MLUA_ALIGNMENT));
  ASSERT(IS_ALIGNED((UPtr)MLUA_OBJHEADER(p2), MLUA_ALIGNMENT));
  ASSERT(IS_ALIGNED((UPtr)MLUA_OBJHEADER(p3), MLUA_ALIGNMENT));
}

TEST(Alloc_ZeroSize) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  void *ptr = MLuaAlloc(L, 0);
  ASSERT_EQ(ptr, NULL); /* Zero-size allocation returns NULL */
}

TEST(Alloc_Sequential) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  void *p1 = MLuaAlloc(L, 64);
  void *p2 = MLuaAlloc(L, 64);
  void *p3 = MLuaAlloc(L, 64);

  ASSERT_NE(p1, NULL);
  ASSERT_NE(p2, NULL);
  ASSERT_NE(p3, NULL);

  /* Bump allocator: addresses should be sequential */
  ASSERT((U8 *)p2 > (U8 *)p1);
  ASSERT((U8 *)p3 > (U8 *)p2);
}

/* ========================================================================== */
/* Object Allocation Tests                                                    */
/* ========================================================================== */

TEST(AllocObject_Basic) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaGCHeader *obj = MLuaAllocObject(L, OBJTYPE_STRING, 32);
  ASSERT_NE(obj, NULL);
  ASSERT_EQ(MLUA_OBJTYPE(obj), OBJTYPE_STRING);
  ASSERT_EQ(MLUA_GCFLAGS(obj) & ~GCFLAG_TYPE_MASK, 0); /* No GC flags set */
}

TEST(AllocObject_DataAccess) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaGCHeader *obj = MLuaAllocObject(L, OBJTYPE_USERDATA, 100);
  ASSERT_NE(obj, NULL);

  /* Can write to data area */
  U8 *data = (U8 *)MLUA_OBJDATA(obj);
  data[0] = 0xAB;
  data[99] = 0xCD;
  ASSERT_EQ(data[0], 0xAB);
  ASSERT_EQ(data[99], 0xCD);

  /* Can get header back from data */
  MLuaGCHeader *header = MLUA_OBJHEADER(data);
  ASSERT_EQ(header, obj);
}

TEST(AllocObject_Size) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaGCHeader *obj = MLuaAllocObject(L, OBJTYPE_TABLE, 200);
  ASSERT_NE(obj, NULL);

  Size size = MLuaObjectSize(obj);
  ASSERT_GT(size, 200); /* Should be at least 200 + header */
}

/* ========================================================================== */
/* Memory Statistics Tests                                                    */
/* ========================================================================== */

TEST(MemoryStats) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  Size total = MLuaMemoryTotal(L);
  Size used = MLuaMemoryUsed(L);
  Size free = MLuaMemoryFree(L);

  ASSERT_EQ(used + free, total);

  /* Allocate some memory */
  MLuaAlloc(L, 1000);

  Size newUsed = MLuaMemoryUsed(L);
  Size newFree = MLuaMemoryFree(L);

  ASSERT_GT(newUsed, used);
  ASSERT_LT(newFree, free);
  ASSERT_EQ(newUsed + newFree, total);
}

TEST(CheckedSizeArithmetic) {
  Size out = 0;
  ASSERT(MLuaSizeAdd(12, 30, &out));
  ASSERT_EQ(out, 42);
  ASSERT(!MLuaSizeAdd((Size)-1, 1, &out));
  ASSERT(MLuaSizeMul(6, 7, &out));
  ASSERT_EQ(out, 42);
  ASSERT(!MLuaSizeMul((Size)-1, 2, &out));
}

TEST(Alloc_ShrinkTail) {
  /* In-place release of a RAW buffer's slack: at the heap top the bytes
   * return at once; elsewhere a dead filler keeps the heap walkable and a
   * collection reclaims it while the kept prefix survives intact. */
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  U8 *top, *mid;
  MLuaGCRef rTop, rMid;
  Size before, i;
  ASSERT_NE(L, NULL);
  mid = MLuaAlloc(L, 256);
  top = MLuaAlloc(L, 256);
  ASSERT(mid && top);
  for (i = 0; i < 24; i++) {
    mid[i] = (U8)(i + 1);
    top[i] = (U8)(i + 101);
  }
  before = L->HeapTop;
  MLuaAllocShrinkTail(L, top, 24);
  ASSERT_EQ(MLuaObjectSize(MLUA_OBJHEADER(top)),
            ALIGN_UP(sizeof(MLuaGCHeader) + 24, MLUA_ALIGNMENT));
  ASSERT_EQ(before - L->HeapTop, ALIGN_UP(sizeof(MLuaGCHeader) + 256,
                                          MLUA_ALIGNMENT) -
                                     ALIGN_UP(sizeof(MLuaGCHeader) + 24,
                                              MLUA_ALIGNMENT));
  before = L->HeapTop;
  MLuaAllocShrinkTail(L, mid, 24); /* not at the top: becomes a filler */
  ASSERT_EQ(L->HeapTop, before);
  MLuaAllocShrinkTail(L, mid, 300); /* growing is never a shrink */
  ASSERT_EQ(MLuaObjectSize(MLUA_OBJHEADER(mid)),
            ALIGN_UP(sizeof(MLuaGCHeader) + 24, MLUA_ALIGNMENT));
  MLuaPushGCRef(L, &rMid, MakePtr(MLUA_OBJHEADER(mid)));
  MLuaPushGCRef(L, &rTop, MakePtr(MLUA_OBJHEADER(top)));
  MLuaGCCollect(L);
  ASSERT(L->HeapTop < before); /* the filler was reclaimed */
  mid = (U8 *)GetPtr(rMid.Value) + sizeof(MLuaGCHeader);
  top = (U8 *)GetPtr(rTop.Value) + sizeof(MLuaGCHeader);
  for (i = 0; i < 24; i++) {
    ASSERT_EQ(mid[i], (U8)(i + 1));
    ASSERT_EQ(top[i], (U8)(i + 101));
  }
  MLuaPopGCRef(L, &rTop);
  MLuaPopGCRef(L, &rMid);
}

TEST(Alloc_TailGrowth) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  U8 *p;
  MLuaGCRef root;
  Size top, span, peak, cycle;
  ASSERT_NE(L, NULL);
  ASSERT_NE(MLuaAlloc(L, 80), NULL); /* garbage before the live raw object */
  p = MLuaAlloc(L, 16);
  ASSERT_NE(p, NULL);
  p[0] = 42;
  p[15] = 99;
  top = L->HeapTop;
  span = MLuaObjectSize(MLUA_OBJHEADER(p));
  cycle = L->GCCycleCount;
  L->GCThreshold = top;
  ASSERT(MLuaAllocGrowTail(L, p, 128));
  ASSERT_EQ(L->HeapTop - top,
            MLuaObjectSize(MLUA_OBJHEADER(p)) - span);
  ASSERT_EQ(p[0], 42);
  ASSERT_EQ(p[15], 99);
  ASSERT(L->GCPending);
  ASSERT_EQ(L->GCCycleCount, cycle); /* growth cannot collect */
  top = L->HeapTop;
  peak = L->HeapPeak;
  span = MLuaObjectSize(MLUA_OBJHEADER(p));
  ASSERT(!MLuaAllocGrowTail(L, p, (Size)-1));
  ASSERT(!MLuaAllocGrowTail(L, p, L->HeapSize));
  ASSERT_EQ(L->HeapTop, top);
  ASSERT_EQ(L->HeapPeak, peak);
  ASSERT_EQ(MLuaObjectSize(MLUA_OBJHEADER(p)), span);
  MemSet(p + 16, 0, 112);
  MLuaPushGCRef(L, &root, MakePtr(MLUA_OBJHEADER(p)));
  MLuaGCCollect(L);
  p = MLUA_OBJDATA((MLuaGCHeader *)GetPtr(root.Value));
  ASSERT_EQ(p[0], 42);
  ASSERT_EQ(p[15], 99);
  ASSERT_EQ(MLuaObjectSize(MLUA_OBJHEADER(p)), span);
  ASSERT(MLuaAllocGrowTail(L, p, 256));
  ASSERT_NE(MLuaAlloc(L, 16), NULL); /* p is no longer the tail */
  top = L->HeapTop;
  ASSERT(!MLuaAllocGrowTail(L, p, 512));
  ASSERT_EQ(L->HeapTop, top);
  MLuaPopGCRef(L, &root);
}

TEST(VectorGC_ReclaimsAndFreesState) {
  CountingAllocator counter = {0, 0, 0};
  MLuaState *L =
      MLuaNewVectorState(&counter, CountingAlloc, CountingFree);
  MLuaValue rooted;
  Size baseline;
  Size withGarbage;
  MLuaMemoryStats rootedStats;
  MLuaMemoryStats sweptStats;

  ASSERT_NE(L, NULL);
  baseline = MLuaMemoryUsed(L);
  rooted = MLuaStringNew(L, "reachable-vector-string", 23);
  ASSERT(!IsNil(rooted));
  L->Registry = rooted;
  ASSERT(!IsNil(MLuaStringNew(L, "unreachable-vector-string", 25)));
  withGarbage = MLuaMemoryUsed(L);
  ASSERT_GT(withGarbage, baseline);

  MLuaGCCollect(L);
  ASSERT_EQ(L->Registry, rooted);
  ASSERT_LT(MLuaMemoryUsed(L), withGarbage);
  MLuaGetMemoryStats(L, &rootedStats);
  ASSERT_EQ(rootedStats.HeapUsed, MLuaMemoryUsed(L));
  ASSERT_GT(rootedStats.ObjectCount[OBJTYPE_STRING], 0);

  L->Registry = MLUA_NIL;
  MLuaGCCollect(L);
  MLuaGCCollect(L); /* reclaim a weak-table resize's abandoned buffer */
  ASSERT_LT(MLuaMemoryUsed(L), withGarbage);
  MLuaGetMemoryStats(L, &sweptStats);
  ASSERT_EQ(sweptStats.HeapUsed, MLuaMemoryUsed(L));
  ASSERT_LT(sweptStats.ObjectCount[OBJTYPE_STRING],
            rootedStats.ObjectCount[OBJTYPE_STRING]);

  MLuaFreeState(L);
  ASSERT_EQ(counter.Outstanding, 0);
  ASSERT_EQ(counter.Allocations, counter.Frees);
}

TEST(Vector_TailGrowthDeclines) {
  CountingAllocator counter = {0, 0, 0};
  MLuaState *L = MLuaNewVectorState(&counter, CountingAlloc, CountingFree);
  U8 *p;
  Size top;
  ASSERT_NE(L, NULL);
  p = MLuaAlloc(L, 16);
  ASSERT_NE(p, NULL);
  p[0] = 42;
  top = L->HeapTop;
  ASSERT(!MLuaAllocGrowTail(L, p, 128));
  ASSERT_EQ(L->HeapTop, top);
  ASSERT_EQ(p[0], 42);
  MLuaFreeState(L);
  ASSERT_EQ(counter.Outstanding, 0);
}

TEST(VectorGC_ReusesWithoutFreeFunction) {
  ArenaAllocator arena;
  MLuaState *L;
  Size allocations;
  void *first;
  void *second;

  MemSet(&arena, 0, sizeof(arena));
  L = MLuaNewVectorState(&arena, ArenaAlloc, NULL);
  ASSERT_NE(L, NULL);
  first = MLuaAlloc(L, 257);
  ASSERT_NE(first, NULL);
  MLuaGCCollect(L);
  allocations = arena.Allocations;
  second = MLuaAlloc(L, 257);
  ASSERT_NE(second, NULL);
  ASSERT_EQ(second, first);
  ASSERT_EQ(arena.Allocations, allocations);
  MLuaFreeState(L); /* supported no-op: arena remains caller-owned */
}

TEST(VectorGC_FailedBytecodeLoadReclaimed) {
  CountingAllocator counter = {0, 0, 0};
  MLuaState *L =
      MLuaNewVectorState(&counter, CountingAlloc, CountingFree);
  const U8 truncated[] = {0x1B,
                          'M',
                          'L',
                          'u',
                          MLUA_BYTECODE_VERSION,
                          0,
                          MLUA_BYTECODE_ENDIAN_LITTLE,
                          0,
                          4,
                          4,
                          1,
                          8,
                          MLUA_BYTECODE_FLOAT_IEEE754};
  Size withFailure;
  Size freesBefore;
  Bool heapError;

  ASSERT_NE(L, NULL);
  ASSERT_EQ(MLuaLoadBytecode(L, (const char *)truncated, sizeof(truncated),
                            "truncated"),
            MLUA_ERRRUN);
  /* The loader's garbage is its public error value: a heap string, except
     in MLUA_ERROR_CODES builds, whose "E<n>" fits an inline short string */
  heapError = IsPtr(MLuaGetStack(L, -1));
  ASSERT(heapError || IsShortStr(MLuaGetStack(L, -1)));
  withFailure = MLuaMemoryUsed(L);
  freesBefore = counter.Frees;
  MLuaSetTop(L, 0); /* discard the loader's public error value */
  MLuaGCCollect(L);
  MLuaGCCollect(L);
  if (heapError) {
    ASSERT_LT(MLuaMemoryUsed(L), withFailure);
    ASSERT_GT(counter.Frees, freesBefore);
  } else {
    ASSERT(MLuaMemoryUsed(L) <= withFailure);
  }
  MLuaFreeState(L);
  ASSERT_EQ(counter.Outstanding, 0);
}

#if MLUA_ENABLE_COMPILER
TEST(VectorGC_CoroutineBuffersSurvive) {
  CountingAllocator counter = {0, 0, 0};
  MLuaState *L =
      MLuaNewVectorState(&counter, CountingAlloc, CountingFree);
  const char *start =
      "co=coroutine.create(function() coroutine.yield(42); return 9 end); "
      "ok,a=coroutine.resume(co)";
  const char *finish = "ok2,b=coroutine.resume(co)";

  ASSERT_NE(L, NULL);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaDoString(L, start, StrLen(start), "vector-coro"), MLUA_OK);
  ASSERT_EQ(MLuaGetIntVal(MLuaGetGlobal(L, "a")), 42);
  MLuaGCCollect(L);
  ASSERT_EQ(MLuaDoString(L, finish, StrLen(finish), "vector-coro"), MLUA_OK);
  ASSERT_EQ(MLuaGetIntVal(MLuaGetGlobal(L, "b")), 9);
  MLuaGCCollect(L);
  MLuaFreeState(L);
  ASSERT_EQ(counter.Outstanding, 0);
}

TEST(VectorGC_DeadCoroutineBuffersReclaimed) {
  CountingAllocator counter = {0, 0, 0};
  MLuaState *L = MLuaNewVectorState(&counter, CountingAlloc, CountingFree);
  MLuaMemoryStats before, after;
  MLuaThread *th;
  const char *start =
      "co=coroutine.create(function() coroutine.yield(42); return 9 end); "
      "assert(coroutine.resume(co))";
  const char *finish = "assert(coroutine.resume(co))";
  ASSERT_NE(L, NULL);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaDoString(L, start, StrLen(start), "vector-retain"), MLUA_OK);
  MLuaGCCollect(L);
  MLuaGetMemoryStats(L, &before);
  ASSERT_EQ(MLuaDoString(L, finish, StrLen(finish), "vector-retain"), MLUA_OK);
  MLuaGCCollect(L);
  MLuaGetMemoryStats(L, &after);
  th = MLUA_THREAD((MLuaGCHeader *)GetPtr(MLuaGetGlobal(L, "co")));
  ASSERT_EQ(th->Status, THREAD_DEAD);
  ASSERT_EQ(th->Ctx.EvalStack, NULL);
  ASSERT_EQ(th->Ctx.Frames, NULL);
  ASSERT_LT(after.HeapUsed, before.HeapUsed);
  MLuaFreeState(L);
  ASSERT_EQ(counter.Outstanding, 0);
}
#endif

/* ========================================================================== */
/* Main                                                                       */
/* ========================================================================== */

int main(void) {
  printf("MicroLua Allocator Tests\n");
  printf("========================\n\n");

  printf("State Initialization:\n");
  RUN_TEST(StateInit_Basic);
  RUN_TEST(StateInit_TooSmall);
  RUN_TEST(StateInit_NullMemory);
  RUN_TEST(StateInit_EvalStackInitialized);

  printf("\nAllocation:\n");
  RUN_TEST(Alloc_Basic);
  RUN_TEST(Alloc_Alignment);
  RUN_TEST(Alloc_ZeroSize);
  RUN_TEST(Alloc_Sequential);

  printf("\nObject Allocation:\n");
  RUN_TEST(AllocObject_Basic);
  RUN_TEST(AllocObject_DataAccess);
  RUN_TEST(AllocObject_Size);

  printf("\nMemory Statistics:\n");
  RUN_TEST(MemoryStats);
  RUN_TEST(CheckedSizeArithmetic);
  RUN_TEST(Alloc_TailGrowth);
  RUN_TEST(Alloc_ShrinkTail);
  RUN_TEST(Vector_TailGrowthDeclines);
  RUN_TEST(VectorGC_ReclaimsAndFreesState);
  RUN_TEST(VectorGC_ReusesWithoutFreeFunction);
  RUN_TEST(VectorGC_FailedBytecodeLoadReclaimed);
#if MLUA_ENABLE_COMPILER
  RUN_TEST(VectorGC_CoroutineBuffersSurvive);
  RUN_TEST(VectorGC_DeadCoroutineBuffersReclaimed);
#endif

  printf("\n========================\n");
  printf("Results: %d passed, %d failed\n", TestsPassed, TestsFailed);

  return TestsFailed > 0 ? 1 : 0;
}
