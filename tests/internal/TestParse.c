/*
 * MicroLua - TestParse.c
 * Tests for MLuaParse.c (parser and code generation)
 */

#include "MLuaAlloc.h"
#include "MLuaCode.h"
#include "MLuaCore.h"
#include "MLuaGC.h"
#include "MLuaParse.h"
#include "MLuaVM.h"
#include <stdio.h>

/* L->ErrorMsg as text: MLUA_ERROR_CODES builds raise "\x1BE<n>", decoded
   here through the same table the REPL installs (MLuaErrors.h) */
#include "MLuaErrors.h"
static const char *TestErrorTable(unsigned code) {
#define MLUA_ERROR_CASE(n, text)                                               \
  case n:                                                                      \
    return text;
  switch (code) { MLUA_ERROR_TABLE(MLUA_ERROR_CASE) }
#undef MLUA_ERROR_CASE
  return NULL;
}
static const char *ErrText(MLuaState *L) {
  MLuaSetErrorText(L, TestErrorTable);
  return MLuaErrorText(L, L->ErrorMsg);
}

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

#define ASSERT_NE(a, b) ASSERT((a) != (b))
#define ASSERT_EQ(a, b) ASSERT((a) == (b))

#define TEST_HEAP_SIZE (128 * 1024)
static U8 TestHeap[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

/* ========================================================================== */
/* Parse Tests                                                                */
/* ========================================================================== */

/* Only meaningful when MLuaIdx is narrower than Size (e.g. -DMLUA_IDX_T=U16
 * variant builds): a chunk whose bytecode outgrows MLUA_IDX_MAX must be
 * rejected with "function too large", never silently truncated. */
static U8 BigFnHeap[512 * 1024] MLUA_ALIGNAS(MLUA_ALIGNMENT);
static char BigFnSource[600 * 1024];

TEST(FunctionTooLarge) {
  MLuaState *L;
  MLuaProto *proto;
  Size pos = 0;
  static const char stmt[] = "x=x+1 "; /* one line: line map stays tiny */

  if ((Size)MLUA_IDX_MAX > 0xFFFFU) {
    return; /* limit unreachable with this test's source size */
  }

  L = MLuaStateInit(BigFnHeap, sizeof(BigFnHeap));
  ASSERT_NE(L, NULL);

  while (pos + sizeof(stmt) < sizeof(BigFnSource) - 1) {
    MemCpy(BigFnSource + pos, stmt, sizeof(stmt) - 1);
    pos += sizeof(stmt) - 1;
  }
  BigFnSource[pos] = '\0';

  proto = MLuaParse(L, BigFnSource, pos, "bigfn");
  ASSERT_EQ(proto, NULL);
  ASSERT_NE(L->ErrorMsg, NULL);
  ASSERT_EQ(StrCmp(ErrText(L), "function too large"), 0);
}

TEST(Empty) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "";

  MLuaProto *proto = MLuaParse(L, src, 0, "test");
  ASSERT_NE(proto, NULL);
  ASSERT(proto->CodeSize > 0); /* At least implicit RETURN */
}

TEST(Return) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "return 42";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
  /* Should have LOADK and RETURN */
  ASSERT(proto->CodeSize >= 2);
}

TEST(LocalVar) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "local x = 10";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(LocalMultiple) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "local a, b, c = 1, 2, 3";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(Assignment) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "x = 5";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

/* Helper: count occurrences of an opcode, walking whole instructions via
 * MLuaOpSize so operand bytes cannot alias opcodes. */
static int CountOp(const MLuaProto *proto, U8 op) {
  int n = 0;
  Size i = 0;
  while (i < proto->CodeSize) {
    U8 b;
    Size size;
    /* Canonical view: short forms count as their long opcode */
    if ((U8)MLuaDecodeInstr(proto->Code, i, proto->CodeSize, &b, &size) ==
        op) {
      n++;
    }
    if (size == 0) {
      break;
    }
    i += size;
  }
  return n;
}

/* A simple assignment must not execute a dead read of its own target:
 * `g = 5` used to compile to GETGLOBAL_K g; POP 1; ... (a live _G lookup
 * per execution). The read is retracted at parse time now. */
TEST(AssignmentRetractsDeadRead) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaProto *proto;

  proto = MLuaParse(L, "g = 5", 5, "test");
  ASSERT_NE(proto, NULL);
  ASSERT_EQ(CountOp(proto, (U8)OP_GETGLOBAL_K), 0);
  ASSERT_EQ(CountOp(proto, (U8)OP_POP), 0);

  {
    const char *src = "local x x = 5";
    proto = MLuaParse(L, src, StrLen(src), "test");
    ASSERT_NE(proto, NULL);
    ASSERT_EQ(CountOp(proto, (U8)OP_GETLOCAL), 0);
    ASSERT_EQ(CountOp(proto, (U8)OP_POP), 0);
  }

  { /* the read must survive when the value actually uses the variable */
    const char *src = "g = g + 1";
    proto = MLuaParse(L, src, StrLen(src), "test");
    ASSERT_NE(proto, NULL);
    ASSERT_EQ(CountOp(proto, (U8)OP_GETGLOBAL_K), 1);
  }
}

/* Global stores fuse to SETGLOBAL_K: `g = 5` is LOADINT; SETGLOBAL_K with
 * no residual LOADK/SWAP/SETGLOBAL triple (and, with the dead-read
 * retraction, no GETGLOBAL_K either). */
TEST(GlobalStoreFusesToSetGlobalK) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaProto *proto = MLuaParse(L, "g = 5", 5, "test");

  ASSERT_NE(proto, NULL);
  ASSERT_EQ(CountOp(proto, (U8)OP_SETGLOBAL_K), 1);
  ASSERT_EQ(CountOp(proto, (U8)OP_SETGLOBAL), 0);
  ASSERT_EQ(CountOp(proto, (U8)OP_SWAP), 0);

  { /* function statement assigns through the same fused store */
    const char *src = "function gf() end";
    proto = MLuaParse(L, src, StrLen(src), "test");
    ASSERT_NE(proto, NULL);
    ASSERT_EQ(CountOp(proto, (U8)OP_SETGLOBAL_K), 1);
    ASSERT_EQ(CountOp(proto, (U8)OP_SETGLOBAL), 0);
  }

  { /* multi-assign global targets fuse too */
    const char *src = "ga, gb = 1, 2";
    proto = MLuaParse(L, src, StrLen(src), "test");
    ASSERT_NE(proto, NULL);
    ASSERT_EQ(CountOp(proto, (U8)OP_SETGLOBAL_K), 2);
    ASSERT_EQ(CountOp(proto, (U8)OP_SETGLOBAL), 0);
  }
}

/* Find the code offset of an opcode's first occurrence (whole-instruction
 * walk), or (Size)-1. */
static Size FindOp(const MLuaProto *proto, U8 op) {
  Size i = 0;
  while (i < proto->CodeSize) {
    U8 b;
    Size size;
    if ((U8)MLuaDecodeInstr(proto->Code, i, proto->CodeSize, &b, &size) ==
        op) {
      return i;
    }
    if (size == 0) {
      break;
    }
    i += size;
  }
  return (Size)-1;
}

/* The generic-for body-target store (LOADK+SETLOCAL) is loop-invariant and
 * must sit BEFORE the loop head, not re-execute every iteration. */
TEST(GenericForHoistsBodyTarget) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "for k in pairs(t) do end";
  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  Size loadk;
  Size gloopCall;

  ASSERT_NE(proto, NULL);
  loadk = FindOp(proto, (U8)OP_LOADK);
  gloopCall = FindOp(proto, (U8)OP_GLOOP_CALL);
  ASSERT_NE(loadk, (Size)-1);
  ASSERT_NE(gloopCall, (Size)-1);
  ASSERT(loadk < gloopCall); /* hoisted above the back-jump target */
}

TEST(Arithmetic) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "local x = 1 + 2 * 3";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(IfThenElse) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "if true then local x = 1 else local x = 2 end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(WhileLoop) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "while true do local x = 1 end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(RepeatUntil) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "repeat local x = 1 until true";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(TableConstructor) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "local t = {1, 2, x = 3}";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(FunctionCall) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "print(1, 2, 3)";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(NumericFor) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "for i = 1, 10 do local x = i end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(NumericForWithStep) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "for i = 10, 1, -1 do local x = i end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(GenericFor) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "for k, v in pairs(t) do local x = k end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(FunctionDecl) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "function foo(a, b) return a + b end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(Break) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "while true do break end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(NestedControl) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src =
      "if true then while true do if false then break end end end";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

TEST(AndOr) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "local x = a and b or c";

  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
}

/* ========================================================================== */
/* Main                                                                       */
/* ========================================================================== */

#if MLUA_ENABLE_LINEINFO
TEST(LineMapBoundariesAndCompaction) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaFuncState fs;
  MLuaGCRef root;
  ASSERT_NE(L, NULL);
  ASSERT_NE(MLuaAlloc(L, 64), NULL); /* movable predecessor */
  MemSet(&fs, 0, sizeof(fs));
  fs.L = L;
  fs.Proto = MLuaProtoNew(L);
  ASSERT_NE(fs.Proto, NULL);
  MLuaEmitLine(&fs, 127);
  fs.Proto->CodeSize = 127;
  MLuaEmitLine(&fs, 128);
  MLuaEmitLine(&fs, 129); /* duplicate PC: last entry wins */
  fs.Proto->CodeSize = 128;
  MLuaEmitLine(&fs, 1); /* source line can move backwards */
  ASSERT_EQ(MLuaGetLine(fs.Proto, 0), 127);
  ASSERT_EQ(MLuaGetLine(fs.Proto, 126), 127);
  ASSERT_EQ(MLuaGetLine(fs.Proto, 127), 129);
  ASSERT_EQ(MLuaGetLine(fs.Proto, 128), 1);
  fs.Proto->CodeSize = 129;
  MLuaEmitLine(&fs, MLUA_LINE_MAX); /* native-width terminal varint */
  MLuaPushGCRef(L, &root, MakePtr(MLUA_OBJHEADER(fs.Proto)));
  MLuaGCCollect(L);
  fs.Proto = MLUA_PROTOHEADER((MLuaGCHeader *)GetPtr(root.Value));
  ASSERT_EQ(MLuaGetLine(fs.Proto, 127), 129);
  ASSERT_EQ(MLuaGetLine(fs.Proto, 129), MLUA_LINE_MAX);
  ASSERT_EQ(MLuaGetLine(fs.Proto, (Size)-1), MLUA_LINE_MAX);
  MLuaPopGCRef(L, &root);
}
#endif


/* ========================================================================== */
/* Short-Form Relaxation                                                      */
/* ========================================================================== */

/* Every opcode byte decodes consistently: a short form reports size 1 and
 * a long opcode whose size is 2; a long opcode decodes to itself. */
TEST(ShortFormsDecodeCanonically) {
  int byte;
  int shortCount = 0;
  for (byte = 0; byte < 256; byte++) {
    U8 code[2];
    U8 b;
    Size size;
    MLuaOpCode op;
    code[0] = (U8)byte;
    code[1] = 0x05;
    op = MLuaDecodeInstr(code, 0, 2, &b, &size);
    ASSERT_EQ(size, MLuaOpSize((MLuaOpCode)byte));
    if (size == 1 && (int)op != byte) { /* a short form */
      shortCount++;
      ASSERT(op < OP_COUNT);
      ASSERT_EQ(MLuaOpSize(op), 2);
    } else if (size) {
      ASSERT_EQ((int)op, byte);
      ASSERT_EQ(b, size == 2 ? 0x05 : 0);
    }
  }
  ASSERT_EQ(shortCount, 8 + 4 + 16 * 5 + 8 + 8 + 8 + 4 + 4 + 8 + 7);
  {
    U8 code[1];
    U8 b;
    Size size;
    code[0] = MLUA_SOP_LOADINT; /* first short LOADINT is -1 */
    ASSERT_EQ(MLuaDecodeInstr(code, 0, 1, &b, &size), OP_LOADINT);
    ASSERT_EQ((I8)b, -1);
    code[0] = MLUA_SOP_GETLOCAL + 15;
    ASSERT_EQ(MLuaDecodeInstr(code, 0, 1, &b, &size), OP_GETLOCAL);
    ASSERT_EQ(b, 15);
  }
}

static int CountRawByte(const MLuaProto *proto, U8 byte) {
  int n = 0;
  Size i = 0;
  while (i < proto->CodeSize) {
    Size size = MLuaOpSize((MLuaOpCode)proto->Code[i]);
    if (proto->Code[i] == byte) {
      n++;
    }
    if (size == 0) {
      break;
    }
    i += size;
  }
  return n;
}

/* Small operands relax to 1-byte forms; operands outside a family's range
 * keep the long form (and RET 0 becomes RET0). */
TEST(RelaxationUsesShortForms) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  const char *src = "local a, b = 1, 2 a = b return a";
  MLuaProto *proto = MLuaParse(L, src, StrLen(src), "test");
  ASSERT_NE(proto, NULL);
  ASSERT_EQ(CountRawByte(proto, (U8)OP_GETLOCAL), 0);
  ASSERT_EQ(CountRawByte(proto, (U8)OP_SETLOCAL), 0);
  ASSERT_EQ(CountRawByte(proto, (U8)OP_LOADINT), 0);
  ASSERT(CountOp(proto, (U8)OP_SETLOCAL) >= 1);
  ASSERT(CountOp(proto, (U8)OP_LOADINT) == 2);
  {
    Size i = 0;
    while (i < proto->CodeSize) { /* every instruction is one byte */
      ASSERT_EQ(MLuaOpSize((MLuaOpCode)proto->Code[i]), 1);
      i++;
    }
  }
  {
    /* A finished function is one exact-size heap object: struct, code,
     * constants and line map packed together, no grow slack */
    const char *loop = "local s = 0 for i = 1, 10 do s = s + i end return s";
    MLuaGCHeader *h;
    Size lm = 0;
    proto = MLuaParse(L, loop, StrLen(loop), "test");
    ASSERT_NE(proto, NULL);
    h = MLUA_OBJHEADER(proto);
    ASSERT(MLUA_GCFLAGS(h) & GCFLAG_PACKED);
#if MLUA_ENABLE_LINEINFO
    lm = proto->LineMapSize;
#endif
    ASSERT_EQ(MLuaObjectSize(h),
              ALIGN_UP(sizeof(MLuaGCHeader) +
                           MLuaPackedProtoBytes(proto->CodeSize,
                                                proto->ConstantsSize,
                                                proto->UpvaluesSize,
                                                proto->ProtosSize, lm),
                       MLUA_ALIGNMENT));
    ASSERT((U8 *)proto->Code > (U8 *)proto &&
           (U8 *)proto->Code + proto->CodeSize <= (U8 *)h + MLuaObjectSize(h));
  }
  {
    const char *big = "local a = 100 return a"; /* 100 > 14: long LOADINT */
    proto = MLuaParse(L, big, StrLen(big), "test");
    ASSERT_NE(proto, NULL);
    ASSERT_EQ(CountRawByte(proto, (U8)OP_LOADINT), 1);
  }
}

/* Sealed libraries: reads of sealed names compile to constants, and a
 * library call pinned to one value becomes OP_INTRINSIC. Stores into them,
 * shadowing locals and multi-value contexts keep the ordinary code. */
TEST(SealedLibrariesBindAndLower) {
  MLuaState *L = MLuaStateInit(TestHeap, TEST_HEAP_SIZE);
  MLuaProto *proto;
  const char *expr = "local x = 3 "
                     "return math.abs(x) + math.floor(x) + string.byte('a', 1)";
  const char *mixed = "local x = 3 "
                      "local f = math.abs "         /* a value, not a call */
                      "tostring(math.max(x, 1)) "   /* final arg: multret */
                      "local y = math.pi "          /* number constant */
                      "local math = {abs = f} "     /* shadowed from here */
                      "return (math.abs(x))";
  MLuaOpenLibs(L);

  /* unsealed: every name is a global/field read, every call a CALL */
  proto = MLuaParse(L, expr, StrLen(expr), "test");
  ASSERT_NE(proto, NULL);
  ASSERT_EQ(CountOp(proto, (U8)OP_GETGLOBAL_K), 3);
  ASSERT_EQ(CountOp(proto, (U8)OP_INTRINSIC), 0);

  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  proto = MLuaParse(L, expr, StrLen(expr), "test");
  ASSERT_NE(proto, NULL);
  ASSERT_EQ(CountOp(proto, (U8)OP_GETGLOBAL_K), 0);
  ASSERT_EQ(CountOp(proto, (U8)OP_GETFIELD_K), 0);
  ASSERT_EQ(CountOp(proto, (U8)OP_INTRINSIC), 3);
  ASSERT_EQ(CountOp(proto, (U8)OP_CALL) + CountOp(proto, (U8)OP_CALL1), 0);

  proto = MLuaParse(L, mixed, StrLen(mixed), "test");
  ASSERT_NE(proto, NULL);
  ASSERT_EQ(CountOp(proto, (U8)OP_GETGLOBAL_K), 0);
  /* only the shadowed math.abs reads a field (of the local table) */
  ASSERT_EQ(CountOp(proto, (U8)OP_GETFIELD_K), 1);
  ASSERT_EQ(CountOp(proto, (U8)OP_INTRINSIC), 0);

  { /* a store into a sealed library compiles as a store (raising at run
       time), never as an assignment to the global itself */
    const char *store = "math.pi = 3";
    proto = MLuaParse(L, store, StrLen(store), "test");
    ASSERT_NE(proto, NULL);
    ASSERT_EQ(CountOp(proto, (U8)OP_GETGLOBAL_K), 1);
    ASSERT_EQ(CountOp(proto, (U8)OP_SETFIELD_K_POP), 1);
    ASSERT_EQ(CountOp(proto, (U8)OP_SETGLOBAL_K), 0);
  }
}

int main(void) {
  printf("MicroLua Parser Tests\n");
  printf("=====================\n\n");

  printf("Basic Parsing:\n");
  RUN_TEST(FunctionTooLarge);
#if MLUA_ENABLE_LINEINFO
  RUN_TEST(LineMapBoundariesAndCompaction);
#endif
  RUN_TEST(Empty);
  RUN_TEST(Return);
  RUN_TEST(LocalVar);
  RUN_TEST(LocalMultiple);
  RUN_TEST(Assignment);
  RUN_TEST(AssignmentRetractsDeadRead);
  RUN_TEST(GenericForHoistsBodyTarget);
  RUN_TEST(GlobalStoreFusesToSetGlobalK);
  RUN_TEST(Arithmetic);
  RUN_TEST(ShortFormsDecodeCanonically);
  RUN_TEST(RelaxationUsesShortForms);
  RUN_TEST(SealedLibrariesBindAndLower);

  printf("\nControl Flow:\n");
  RUN_TEST(IfThenElse);
  RUN_TEST(WhileLoop);
  RUN_TEST(RepeatUntil);
  RUN_TEST(NumericFor);
  RUN_TEST(NumericForWithStep);
  RUN_TEST(GenericFor);
  RUN_TEST(Break);
  RUN_TEST(NestedControl);

  printf("\nExpressions:\n");
  RUN_TEST(TableConstructor);
  RUN_TEST(FunctionCall);
  RUN_TEST(AndOr);

  printf("\nDeclarations:\n");
  RUN_TEST(FunctionDecl);

  printf("\n=====================\n");
  printf("Results: %d passed, %d failed\n", TestsPassed, TestsFailed);

  return TestsFailed > 0 ? 1 : 0;
}
