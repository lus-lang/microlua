/*
 * MicroLua - TestVM.c
 * Tests for MLuaVM.c (virtual machine)
 */

#include "MLuaAlloc.h"
#include "MLuaCode.h"
#include "MLuaCore.h"
#include "MLuaFunc.h"
#include "MLuaParse.h"
#include "MLuaVM.h"
#include "MLuaInternal.h"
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

#define TEST_HEAP_SIZE (256 * 1024)
static U8 TestHeap[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

static int BadCResultCount(MLuaState *L) {
  UNUSED(L);
  return 2; /* claims two values without pushing either */
}

/* ========================================================================== */
/* VM Stack Tests                                                             */
/* ========================================================================== */

TEST(StackPushPop) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);

  ASSERT_EQ(MLuaGetTop(L), 0);

  MLuaPush(L, MakeInt(42));
  ASSERT_EQ(MLuaGetTop(L), 1);

  MLuaPush(L, MakeInt(100));
  ASSERT_EQ(MLuaGetTop(L), 2);

  MLuaValue v = MLuaPop(L);
  ASSERT_EQ(GetInt(v), 100);
  ASSERT_EQ(MLuaGetTop(L), 1);

  v = MLuaPop(L);
  ASSERT_EQ(GetInt(v), 42);
  ASSERT_EQ(MLuaGetTop(L), 0);
}

TEST(StackIndexing) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);

  MLuaPush(L, MakeInt(10));
  MLuaPush(L, MakeInt(20));
  MLuaPush(L, MakeInt(30));

  /* Positive indexing (1-based) */
  ASSERT_EQ(GetInt(MLuaGetStack(L, 1)), 10);
  ASSERT_EQ(GetInt(MLuaGetStack(L, 2)), 20);
  ASSERT_EQ(GetInt(MLuaGetStack(L, 3)), 30);

  /* Negative indexing (from top) */
  ASSERT_EQ(GetInt(MLuaGetStack(L, -1)), 30);
  ASSERT_EQ(GetInt(MLuaGetStack(L, -2)), 20);
  ASSERT_EQ(GetInt(MLuaGetStack(L, -3)), 10);
}

/* ========================================================================== */
/* Arithmetic Tests                                                           */
/* ========================================================================== */

TEST(ArithAdd) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaValue result = MLuaArith(L, OP_ADD, MakeInt(10), MakeInt(32));
  ASSERT_EQ(GetInt(result), 42);
}

TEST(ArithSub) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaValue result = MLuaArith(L, OP_SUB, MakeInt(50), MakeInt(8));
  ASSERT_EQ(GetInt(result), 42);
}

TEST(ArithMul) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaValue result = MLuaArith(L, OP_MUL, MakeInt(6), MakeInt(7));
  ASSERT_EQ(GetInt(result), 42);
}

TEST(ArithNeg) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaValue result = MLuaArith(L, OP_UNM, MakeInt(42), MLUA_NIL);
  ASSERT_EQ(GetInt(result), -42);
}

TEST(ArithWrapsDefined) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaValue result;
  result = MLuaArith(L, OP_ADD, MLuaMakeInt(L, 2147483647), MakeInt(1));
  ASSERT_EQ(MLuaGetIntVal(result), (-2147483647 - 1));
  result =
      MLuaArith(L, OP_SUB, MLuaMakeInt(L, (-2147483647 - 1)), MakeInt(1));
  ASSERT_EQ(MLuaGetIntVal(result), 2147483647);
  result = MLuaArith(L, OP_MUL, MLuaMakeInt(L, 0x40000000), MakeInt(4));
  ASSERT_EQ(MLuaGetIntVal(result), 0);
  result = MLuaArith(L, OP_UNM, MLuaMakeInt(L, (-2147483647 - 1)),
                     MLUA_NIL);
  ASSERT_EQ(MLuaGetIntVal(result), (-2147483647 - 1));
}

TEST(NumberSpecialsStayFloats) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaValue huge = MLuaMakeNumber(L, 1e300);
  MLuaValue nan = MLuaMakeNumber(L, MathHuge - MathHuge);
  ASSERT(MLuaIsNumber(huge));
  ASSERT(!IsInt(huge));
  ASSERT(MLuaIsNumber(nan));
  ASSERT(!IsInt(nan));
}

/* ========================================================================== */
/* Comparison Tests                                                           */
/* ========================================================================== */

TEST(CompareEq) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT(MLuaCompare(L, OP_EQ, MakeInt(42), MakeInt(42)));
  ASSERT(!MLuaCompare(L, OP_EQ, MakeInt(42), MakeInt(43)));
}

TEST(CompareLt) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT(MLuaCompare(L, OP_LT, MakeInt(1), MakeInt(2)));
  ASSERT(!MLuaCompare(L, OP_LT, MakeInt(2), MakeInt(2)));
  ASSERT(!MLuaCompare(L, OP_LT, MakeInt(3), MakeInt(2)));
}

TEST(CompareLe) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT(MLuaCompare(L, OP_LE, MakeInt(1), MakeInt(2)));
  ASSERT(MLuaCompare(L, OP_LE, MakeInt(2), MakeInt(2)));
  ASSERT(!MLuaCompare(L, OP_LE, MakeInt(3), MakeInt(2)));
}

/* ========================================================================== */
/* DoString Tests                                                             */
/* ========================================================================== */

TEST(DoStringReturn) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "return 42";

  MLuaStatus status = MLuaDoString(L, src, StrLen(src), "test");
  ASSERT_EQ(status, MLUA_OK);
}

TEST(DoStringSimple) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "local x = 1 + 2";

  MLuaStatus status = MLuaDoString(L, src, StrLen(src), "test");
  ASSERT_EQ(status, MLUA_OK);
}

TEST(NativeCountsRejectedBeforeMutation) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  Size top;

  MLuaPush(L, MLUA_NIL);
  top = L->EvalTop;
  ASSERT_EQ(MLuaCall(L, -1, 0), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, top);
  ASSERT_EQ(MLuaCall(L, 0, MLUA_MULTRET - 1), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, top);
  ASSERT_EQ(MLuaCall(L, 2147483647, 0), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, top);
  ASSERT_EQ(MLuaExecute(L, NULL, -1, 0), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, top);
}

TEST(ProtectedCallCleanup) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaPush(L, MLUA_NIL);
  ASSERT_EQ(MLuaPCall(L, 0, 0, 0), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, 1);
  ASSERT(IsAnyString(MLuaGetStack(L, 1)));
  ASSERT_EQ(MLuaPCall(L, -1, 0, 0), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, 1);
}

TEST(NullInputBuffersRejected) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, NULL, 1, "null"), MLUA_ERRRUN);
  ASSERT_EQ(MLuaDoBytecode(L, NULL, 1, "null"), MLUA_ERRRUN);
  ASSERT_EQ(MLuaLoadBuffer(L, NULL, 1, "null"), MLUA_ERRRUN);
  ASSERT_EQ(MLuaDoBuffer(L, NULL, 1, "null"), MLUA_ERRRUN);
}

TEST(CResultCountValidated) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaPush(L, MLuaRegisterCFunc(L, BadCResultCount));
  ASSERT_EQ(MLuaCall(L, 0, 0), MLUA_ERRRUN);
  ASSERT_EQ(L->EvalTop, 0);
}

/* ========================================================================== */
/* Main                                                                       */
/* ========================================================================== */

#if MLUA_INT_MOD_MAGIC
/* The fastmod remainder equals C's truncated % across signs, divisor
 * switches (the per-state cache) and the extremes */
TEST(ModMagicMatchesTruncatedMod) {
  static U8 heap[16 * 1024] MLUA_ALIGNAS(MLUA_ALIGNMENT);
  MLuaState *L = MLuaStateInit(heap, sizeof(heap));
  static const I32 divisors[] = {1, -1, 3, -3, 7, 10, -9, 100, 641, 65537,
                                 2147483647, -2147483647, MLUA_INT_MIN, 6, 12};
  U32 x = 12345u;
  Size i;
  I32 a;
  int n;
  for (i = 0; i < sizeof(divisors) / sizeof(divisors[0]); i++) {
    I32 d = divisors[i];
    for (a = -3000; a <= 3000; a++) {
      ASSERT_EQ(MLuaIntModMagic(L, a, d), a % d);
    }
    if (d != -1) {
      ASSERT_EQ(MLuaIntModMagic(L, MLUA_INT_MIN, d), MLUA_INT_MIN % d);
    }
    ASSERT_EQ(MLuaIntModMagic(L, MLUA_INT_MAX, d), MLUA_INT_MAX % d);
  }
  for (n = 0; n < 200000; n++) { /* xorshift: random pairs */
    I32 d;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    a = (I32)x;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    d = (I32)(x >> (x & 31));
    if (d == 0 || (d == -1 && a == MLUA_INT_MIN)) continue;
    ASSERT_EQ(MLuaIntModMagic(L, a, d), a % d);
  }
}
#endif

int main(void) {
  printf("MicroLua VM Tests\n");
  printf("=================\n\n");

  printf("Stack Operations:\n");
#if MLUA_INT_MOD_MAGIC
  RUN_TEST(ModMagicMatchesTruncatedMod);
#endif
  RUN_TEST(StackPushPop);
  RUN_TEST(StackIndexing);

  printf("\nArithmetic:\n");
  RUN_TEST(ArithAdd);
  RUN_TEST(ArithSub);
  RUN_TEST(ArithMul);
  RUN_TEST(ArithNeg);
  RUN_TEST(ArithWrapsDefined);
  RUN_TEST(NumberSpecialsStayFloats);

  printf("\nComparison:\n");
  RUN_TEST(CompareEq);
  RUN_TEST(CompareLt);
  RUN_TEST(CompareLe);

  printf("\nExecution:\n");
  RUN_TEST(DoStringReturn);
  RUN_TEST(DoStringSimple);
  RUN_TEST(NativeCountsRejectedBeforeMutation);
  RUN_TEST(ProtectedCallCleanup);
  RUN_TEST(NullInputBuffersRejected);
  RUN_TEST(CResultCountValidated);

  printf("\n=================\n");
  printf("Results: %d passed, %d failed\n", TestsPassed, TestsFailed);

  return TestsFailed > 0 ? 1 : 0;
}
