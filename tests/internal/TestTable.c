/*
 * MicroLua - TestTable.c
 * Tests for MLuaTable.c (tables)
 */

#include "MLuaAlloc.h"
#include "MLuaCore.h"
#include "MLuaString.h"
#include "MLuaTable.h"
#include <stdio.h>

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

#define TEST_HEAP_SIZE (128 * 1024)
static U8 TestHeap[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

/* ========================================================================== */
/* Creation Tests                                                             */
/* ========================================================================== */

TEST(Create_Empty) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  ASSERT(IsTable(tbl));
  ASSERT_EQ(MLuaTableLen(tbl), 0);
}

TEST(Create_Sized) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNewSized(L, 10, 5);
  ASSERT(IsTable(tbl));
  ASSERT_EQ(MLuaTableLen(tbl), 0);
}

TEST(Create_HintsSizeExternalParts) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaTableHeader *th;
  ASSERT_NE(L, NULL);

  /* No hints: no part buffers at all (an empty table is header-only) */
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(MLuaTableNew(L)));
  ASSERT_EQ(th->Array, NULL);
  ASSERT_EQ(th->Nodes, NULL);
  ASSERT_EQ(MLuaTableArrayCap(th), 0);
  ASSERT_EQ(MLuaTableNodeCap(th), 0);

  /* An array hint allocates at least that many slots */
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(MLuaTableNewSized(L, 3, 0)));
  ASSERT(MLuaTableArrayCap(th) >= 3);
  ASSERT_EQ(th->Nodes, NULL);

  /* Small hash parts may fill completely: one or two fields, as many nodes */
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(MLuaTableNewSized(L, 0, 1)));
  ASSERT_EQ(th->Array, NULL);
  ASSERT_EQ(MLuaTableNodeCap(th), 1);
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(MLuaTableNewSized(L, 0, 2)));
  ASSERT_EQ(MLuaTableNodeCap(th), 2);
  /* Larger ones keep a 75% load factor */
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(MLuaTableNewSized(L, 0, 13)));
  ASSERT_EQ(MLuaTableNodeCap(th), 32);
}

/* ========================================================================== */
/* Array Part Tests                                                           */
/* ========================================================================== */

TEST(Array_SetGet) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  ASSERT(MLuaTableSet(L, tbl, MakeInt(1), MakeInt(100)));

  MLuaValue v = MLuaTableGet(L, tbl, MakeInt(1));
  ASSERT_EQ(GetInt(v), 100);
  ASSERT_EQ(MLuaTableLen(tbl), 1);
}

TEST(Array_Sequential) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  ASSERT(MLuaTableSet(L, tbl, MakeInt(1), MakeInt(10)));
  ASSERT(MLuaTableSet(L, tbl, MakeInt(2), MakeInt(20)));
  ASSERT(MLuaTableSet(L, tbl, MakeInt(3), MakeInt(30)));

  ASSERT_EQ(MLuaTableLen(tbl), 3);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, MakeInt(2))), 20);
}

TEST(Array_GrowthPreservesValues) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaTableHeader *th;
  Size i;
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
  for (i = 1; i <= 100; i++) {
    ASSERT(MLuaTableSet(L, tbl, MakeInt((I32)i), MakeInt((I32)(i * 10))));
    ASSERT(MLuaTableArrayCap(th) >= i);
  }
  for (i = 1; i <= 100; i++) {
    ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, MakeInt((I32)i))), (I32)(i * 10));
  }
  /* Every slot past the length is nil (the collector relies on it) */
  for (i = 100; i < MLuaTableArrayCap(th); i++) {
    ASSERT(IsNil(th->Array[i]));
  }
}

TEST(Array_Append) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  ASSERT(MLuaTableAppend(L, tbl, MakeInt(1)));
  ASSERT(MLuaTableAppend(L, tbl, MakeInt(2)));
  ASSERT(MLuaTableAppend(L, tbl, MakeInt(3)));

  ASSERT_EQ(MLuaTableLen(tbl), 3);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, MakeInt(3))), 3);
}

TEST(Array_NoHoles) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  ASSERT(MLuaTableSet(L, tbl, MakeInt(1), MakeInt(10)));

  /* Setting index 3 while index 2 is absent would create a hole: rejected,
     and the value must not leak into the hash part. */
  ASSERT(!MLuaTableSet(L, tbl, MakeInt(3), MakeInt(30)));
  ASSERT(IsNil(MLuaTableGet(L, tbl, MakeInt(3))));
  ASSERT_EQ(MLuaTableLen(tbl), 1);

  /* Assigning nil to a would-be hole is a harmless no-op, not an error. */
  ASSERT(MLuaTableSet(L, tbl, MakeInt(3), MLUA_NIL));
  ASSERT_EQ(MLuaTableLen(tbl), 1);

  /* Filling the gap contiguously still works afterwards. */
  ASSERT(MLuaTableSet(L, tbl, MakeInt(2), MakeInt(20)));
  ASSERT(MLuaTableSet(L, tbl, MakeInt(3), MakeInt(30)));
  ASSERT_EQ(MLuaTableLen(tbl), 3);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, MakeInt(3))), 30);
}

/* ========================================================================== */
/* Hash Part Tests                                                            */
/* ========================================================================== */

TEST(Hash_StringKey) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  MLuaValue key = MLuaStringNew(L, "name", 4);

  ASSERT(MLuaTableSet(L, tbl, key, MakeInt(42)));
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, key)), 42);
}

TEST(Hash_Multiple) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  MLuaValue k1 = MLuaStringNew(L, "one", 3);
  MLuaValue k2 = MLuaStringNew(L, "two", 3);
  MLuaValue k3 = MLuaStringNew(L, "three", 5);

  ASSERT(MLuaTableSet(L, tbl, k1, MakeInt(1)));
  ASSERT(MLuaTableSet(L, tbl, k2, MakeInt(2)));
  ASSERT(MLuaTableSet(L, tbl, k3, MakeInt(3)));

  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, k1)), 1);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, k2)), 2);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, k3)), 3);
}

TEST(Hash_SmallPartsFillBeforeGrowing) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaTableHeader *th;
  MLuaValue tbl;
  MLuaValue k1;
  MLuaValue k2;
  MLuaValue k3;
  ASSERT_NE(L, NULL);

  tbl = MLuaTableNew(L);
  k1 = MLuaStringNew(L, "one", 3);
  k2 = MLuaStringNew(L, "two", 3);
  k3 = MLuaStringNew(L, "three", 5);
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
  ASSERT(MLuaTableSet(L, tbl, k1, MakeInt(1)));
  ASSERT_EQ(MLuaTableNodeCap(th), 1);
  ASSERT(MLuaTableSet(L, tbl, k2, MakeInt(2)));
  ASSERT_EQ(MLuaTableNodeCap(th), 2);
  ASSERT(MLuaTableSet(L, tbl, k3, MakeInt(3)));
  ASSERT_EQ(MLuaTableNodeCap(th), 4);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, k1)), 1);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, k2)), 2);
  ASSERT_EQ(GetInt(MLuaTableGet(L, tbl, k3)), 3);
  /* A miss in a completely full part terminates (bounded probe) */
  ASSERT(MLuaTableSet(L, tbl, MLuaStringNew(L, "four", 4), MakeInt(4)));
  ASSERT_EQ(MLuaTableNodeCap(th), 4);
  ASSERT(IsNil(MLuaTableGet(L, tbl, MLuaStringNew(L, "absent", 6))));
}

TEST(Hash_Delete) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  MLuaValue key = MLuaStringNew(L, "key", 3);

  ASSERT(MLuaTableSet(L, tbl, key, MakeInt(100)));
  ASSERT(!IsNil(MLuaTableGet(L, tbl, key)));

  /* Delete by setting to nil */
  ASSERT(MLuaTableSet(L, tbl, key, MLUA_NIL));
  ASSERT(IsNil(MLuaTableGet(L, tbl, key)));
}

/* ========================================================================== */
/* Forward Delegation Tests                                                   */
/* ========================================================================== */

TEST(Forward_Basic) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue proto = MLuaTableNew(L);
  MLuaValue child = MLuaTableNew(L);

  MLuaValue key = MLuaStringNew(L, "inherited", 9);
  ASSERT(MLuaTableSet(L, proto, key, MakeInt(999)));

  MLuaTableSetForward(child, proto);

  /* Child should find value in prototype */
  ASSERT_EQ(GetInt(MLuaTableGet(L, child, key)), 999);
}

TEST(Forward_Override) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue proto = MLuaTableNew(L);
  MLuaValue child = MLuaTableNew(L);

  MLuaValue key = MLuaStringNew(L, "value", 5);
  ASSERT(MLuaTableSet(L, proto, key, MakeInt(1)));
  ASSERT(MLuaTableSet(L, child, key, MakeInt(2)));

  MLuaTableSetForward(child, proto);

  /* Child's value should override prototype */
  ASSERT_EQ(GetInt(MLuaTableGet(L, child, key)), 2);
}

#if MLUA_TABLE_NUM_ARRAYS
/* ========================================================================== */
/* Typed Numeric Array Tests (knob-on builds only)                            */
/* ========================================================================== */

#include "MLuaGC.h"

TEST(NumArray_SurvivesCompaction) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaGCRef tblRef;
  MLuaTableHeader *th;
  MLuaValue v;
  int round;
  Size i;
  ASSERT_NE(L, NULL);

  MLuaGCEnable(L, FALSE);
  MLuaPushGCRef(L, &tblRef, MLuaTableNew(L));

  /* Seed with a heap float: the array part must adopt the NUM kind */
  ASSERT(MLuaTableSet(L, tblRef.Value, MakeInt(1), MLuaMakeFloat(L, 1.5)));
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tblRef.Value));
  ASSERT_EQ(MLuaTableArrayKind(th), MLUA_TABLE_ARRAY_NUM);
  ASSERT_EQ(th->ArrayLen, 0); /* the no-regression invariant */

  for (i = 2; i <= 40; i++) {
    ASSERT(MLuaTableSet(L, tblRef.Value, MakeInt((I32)i),
                        MLuaMakeFloat(L, (double)i + 0.5)));
  }
  ASSERT_EQ(MLuaTableLen(tblRef.Value), 40);

  /* Repeated collections must remap the raw buffer without scanning its
   * float bits as values; contents stay exact across moves. */
  for (round = 0; round < 3; round++) {
    MLuaAllocObject(L, OBJTYPE_STRING, 100 + (Size)round); /* garbage */
    MLuaGCCollect(L);

    th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tblRef.Value));
    ASSERT_EQ(MLuaTableArrayKind(th), MLUA_TABLE_ARRAY_NUM);
    for (i = 1; i <= 40; i++) {
      v = MLuaTableGet(L, tblRef.Value, MakeInt((I32)i));
      ASSERT(MLuaToNumber(v) == (double)i + 0.5);
    }
  }

  /* Demotion in place: prior values preserved, kind locked */
  ASSERT(MLuaTableSet(L, tblRef.Value, MakeInt(2),
                      MLuaStringNew(L, "demoted", 7)));
  th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tblRef.Value));
  ASSERT_EQ(MLuaTableArrayKind(th), MLUA_TABLE_ARRAY_LOCKED);
  ASSERT_EQ(MLuaTableLen(tblRef.Value), 40);
  v = MLuaTableGet(L, tblRef.Value, MakeInt(1));
  ASSERT(MLuaToNumber(v) == 1.5);
  v = MLuaTableGet(L, tblRef.Value, MakeInt(40));
  ASSERT(MLuaToNumber(v) == 40.5);

  MLuaPopGCRef(L, &tblRef);
}
#endif /* MLUA_TABLE_NUM_ARRAYS */

/* ========================================================================== */
/* Iteration Tests                                                            */
/* ========================================================================== */

TEST(Iteration_Array) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_NE(L, NULL);

  MLuaValue tbl = MLuaTableNew(L);
  ASSERT(MLuaTableAppend(L, tbl, MakeInt(10)));
  ASSERT(MLuaTableAppend(L, tbl, MakeInt(20)));

  MLuaValue value;
  MLuaValue key = MLuaTableNext(L, tbl, MLUA_NIL, &value);

  ASSERT(!IsNil(key));
  ASSERT_EQ(GetInt(key), 1);
  ASSERT_EQ(GetInt(value), 10);

  key = MLuaTableNext(L, tbl, key, &value);
  ASSERT(!IsNil(key));
  ASSERT_EQ(GetInt(key), 2);
  ASSERT_EQ(GetInt(value), 20);

  key = MLuaTableNext(L, tbl, key, &value);
  ASSERT(IsNil(key)); /* End of iteration */
}

/* ========================================================================== */
/* Main                                                                       */
/* ========================================================================== */

int main(void) {
  printf("MicroLua Table Tests\n");
  printf("====================\n\n");

  printf("Creation:\n");
  RUN_TEST(Create_Empty);
  RUN_TEST(Create_Sized);
  RUN_TEST(Create_HintsSizeExternalParts);

  printf("\nArray Part:\n");
  RUN_TEST(Array_SetGet);
  RUN_TEST(Array_Sequential);
  RUN_TEST(Array_GrowthPreservesValues);
  RUN_TEST(Array_Append);
  RUN_TEST(Array_NoHoles);

  printf("\nHash Part:\n");
  RUN_TEST(Hash_StringKey);
  RUN_TEST(Hash_Multiple);
  RUN_TEST(Hash_SmallPartsFillBeforeGrowing);
  RUN_TEST(Hash_Delete);

  printf("\nForward Delegation:\n");
  RUN_TEST(Forward_Basic);
  RUN_TEST(Forward_Override);

  printf("\nIteration:\n");
  RUN_TEST(Iteration_Array);

#if MLUA_TABLE_NUM_ARRAYS
  printf("\nTyped Numeric Arrays:\n");
  RUN_TEST(NumArray_SurvivesCompaction);
#endif

  printf("\n====================\n");
  printf("Results: %d passed, %d failed\n", TestsPassed, TestsFailed);

  return TestsFailed > 0 ? 1 : 0;
}
