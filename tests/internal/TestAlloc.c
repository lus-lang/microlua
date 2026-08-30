/*
 * MicroLua - TestAlloc.c
 * Tests for MLuaAlloc.c (heap allocator)
 */

#include "MLuaAlloc.h"
#include "MLuaCore.h"
#include "MLuaDump.h"
#include "MLuaGC.h"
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

TEST(StateInit_EvalStackInitialized) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);
  ASSERT_NE(L->EvalStack, NULL);
  ASSERT_EQ(L->EvalTop, 0);
  ASSERT_EQ(L->EvalStackSize, MLUA_DEFAULT_STACK_SIZE);
  /* EvalStack should be initialized to nil */
  ASSERT(IsNil(L->EvalStack[0]));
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
  ASSERT_EQ(obj->Flags & ~GCFLAG_TYPE_MASK, 0); /* No GC flags set */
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

  ASSERT_NE(L, NULL);
  ASSERT_EQ(MLuaLoadBytecode(L, (const char *)truncated, sizeof(truncated),
                            "truncated"),
            MLUA_ERRRUN);
  withFailure = MLuaMemoryUsed(L);
  freesBefore = counter.Frees;
  MLuaSetTop(L, 0); /* discard the loader's public error value */
  MLuaGCCollect(L);
  MLuaGCCollect(L);
  ASSERT_LT(MLuaMemoryUsed(L), withFailure);
  ASSERT_GT(counter.Frees, freesBefore);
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
  RUN_TEST(VectorGC_ReclaimsAndFreesState);
  RUN_TEST(VectorGC_ReusesWithoutFreeFunction);
  RUN_TEST(VectorGC_FailedBytecodeLoadReclaimed);
#if MLUA_ENABLE_COMPILER
  RUN_TEST(VectorGC_CoroutineBuffersSurvive);
#endif

  printf("\n========================\n");
  printf("Results: %d passed, %d failed\n", TestsPassed, TestsFailed);

  return TestsFailed > 0 ? 1 : 0;
}
