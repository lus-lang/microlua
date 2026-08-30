/*
 * MicroLua - TestBytecode.c
 * Portable bytecode dump/load tests.
 */

#include "MLuaAlloc.h"
#include "MLuaCode.h"
#include "MLuaDump.h"
#include "MLuaFunc.h"
#include "MLuaString.h"
#include "MLuaVM.h"
#include <stdio.h>

#define TEST_HEAP_SIZE (256 * 1024)
static U8 TestHeapA[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);
static U8 TestHeapB[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

static int TestsPassed = 0;
static int TestsFailed = 0;

#define TEST(name) static void Test_##name(void)
#define RUN_TEST(name)                                                         \
  do {                                                                         \
    printf("  Testing %s... ", #name);                                         \
    Test_##name();                                                             \
    printf("OK\n");                                                           \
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

static Size CompileDump(const char *src, char *buf, Size cap, int endian) {
  MLuaState *L = MLuaStateInit(TestHeapA, TEST_HEAP_SIZE);
  MLuaStatus st;
  MLuaValue func;

  MLuaOpenLibs(L);
  st = MLuaLoadString(L, src, StrLen(src), "bytecode-test");
  if (st != MLUA_OK) {
    return 0;
  }
  func = MLuaPop(L);
  return MLuaDumpFunctionEndian(L, func, buf, cap, endian);
}

static void RunDumpedReturn(int endian) {
  const char *src = "local x = 21 * 2; return x";
  char buf[4096];
  Size size = CompileDump(src, NULL, 0, endian);
  MLuaState *L;
  MLuaStatus st;
  MLuaValue result;

  ASSERT(size > 0);
  ASSERT(size <= sizeof(buf));
  ASSERT_EQ(CompileDump(src, buf, sizeof(buf), endian), size);

  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  st = MLuaDoBytecode(L, buf, size, "bytecode-test");
  ASSERT_EQ(st, MLUA_OK);
  result = MLuaPop(L);
  ASSERT(IsInt(result));
  ASSERT_EQ(GetInt(result), 42);
}

TEST(RoundTripLittleEndian) {
  RunDumpedReturn(MLUA_BYTECODE_ENDIAN_LITTLE);
}

TEST(RoundTripBigEndian) { RunDumpedReturn(MLUA_BYTECODE_ENDIAN_BIG); }

TEST(RejectBadMagic) {
  char bad[13] = {0};
  MLuaState *L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, bad, sizeof(bad), "bad"), MLUA_ERRRUN);
}

TEST(RejectBadVersion) {
  const char *src = "return 1";
  char buf[512];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L;

  ASSERT(size > 5);
  buf[4] = 0x7F;

  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "bad"), MLUA_ERRRUN);
}

TEST(RejectBadEndian) {
  const char *src = "return 1";
  char buf[512];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L;

  ASSERT(size > 7);
  buf[6] = 0x7F;

  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "bad"), MLUA_ERRRUN);
}

TEST(RejectTruncatedChunk) {
  const char *src = "return 1";
  char buf[512];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);

  ASSERT(size > 20);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size - 1, "bad"), MLUA_ERRRUN);
}

TEST(RejectPriorVersion) {
  /* v4 chunks (and older) must be rejected deterministically: v5 removed
   * the line-info section, so a v4 body cannot be parsed as v5. */
  const char *src = "return 1";
  char buf[512];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L;

  ASSERT(size > 5);
  ASSERT_EQ((U8)buf[4], MLUA_BYTECODE_VERSION);
  buf[4] = MLUA_BYTECODE_VERSION - 1;

  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "bad"), MLUA_ERRRUN);
}

/* Little-endian u32 at buf[pos] (the header written by CompileDump below
 * always uses MLUA_BYTECODE_ENDIAN_LITTLE). */
static U32 ReadLE32(const char *buf, Size pos) {
  return (U32)(U8)buf[pos] | ((U32)(U8)buf[pos + 1] << 8) |
         ((U32)(U8)buf[pos + 2] << 16) | ((U32)(U8)buf[pos + 3] << 24);
}

static U32 Read32(const char *buf, Size pos, int endian) {
  if (endian == MLUA_BYTECODE_ENDIAN_BIG) {
    return ((U32)(U8)buf[pos] << 24) | ((U32)(U8)buf[pos + 1] << 16) |
           ((U32)(U8)buf[pos + 2] << 8) | (U32)(U8)buf[pos + 3];
  }
  return ReadLE32(buf, pos);
}

static Size RootCodeOffset(const char *buf, int endian, Size *maxStackPos,
                           Size *codeSize) {
  Size pos = 13;
  U8 tag = (U8)buf[pos++];
  if (tag == 5) {
    U32 len = Read32(buf, pos, endian);
    pos += 4 + (Size)len;
  }
  pos += 4; /* line */
  pos += 3; /* params, locals, vararg */
  *maxStackPos = pos++;
  *codeSize = (Size)Read32(buf, pos, endian);
  return pos + 4;
}

typedef struct {
  char *Buf;
  Size Cap;
  Size Pos;
  int Endian;
} ChunkWriter;

static void Put8(ChunkWriter *w, U8 value) {
  if (w->Pos < w->Cap) w->Buf[w->Pos] = (char)value;
  w->Pos++;
}

static void Put32(ChunkWriter *w, U32 value) {
  int i;
  for (i = 0; i < 4; i++) {
    int shift = w->Endian == MLUA_BYTECODE_ENDIAN_BIG ? 24 - 8 * i : 8 * i;
    Put8(w, (U8)(value >> shift));
  }
}

static void PutHeader(ChunkWriter *w) {
  Put8(w, 0x1B); Put8(w, 'M'); Put8(w, 'L'); Put8(w, 'u');
  Put8(w, MLUA_BYTECODE_VERSION); Put8(w, 0); Put8(w, (U8)w->Endian);
  Put8(w, 0); Put8(w, 4); Put8(w, 4); Put8(w, 1); Put8(w, 8);
  Put8(w, MLUA_BYTECODE_FLOAT_IEEE754);
}

static void PutProtoPrefix(ChunkWriter *w, U8 numLocals) {
  Put8(w, 0);       /* nil source */
  Put32(w, 0);      /* line */
  Put8(w, 0);       /* params */
  Put8(w, numLocals);
  Put8(w, 0);       /* vararg */
  Put8(w, 2);       /* max stack */
  Put32(w, 1); Put8(w, OP_RET0);
  Put32(w, 0);      /* constants */
}

static void PutProtoChain(ChunkWriter *w, Size depth) {
  PutProtoPrefix(w, 0);
  Put32(w, 0); /* upvalues */
  Put32(w, depth > 1 ? 1 : 0);
  if (depth > 1) PutProtoChain(w, depth - 1);
  Put32(w, 0); /* line map */
}

static Size BuildDepthChunk(char *buf, Size cap, int endian, Size depth) {
  ChunkWriter w = {buf, cap, 0, endian};
  PutHeader(&w);
  PutProtoChain(&w, depth);
  return w.Pos;
}

static Size BuildUpvalueChunk(char *buf, Size cap, U32 upvalues,
                              Bool complete) {
  ChunkWriter w = {buf, cap, 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  U32 i;
  PutHeader(&w);
  PutProtoPrefix(&w, 255);
  Put32(&w, 0); /* root upvalues */
  Put32(&w, 1); /* child */
  PutProtoPrefix(&w, 0);
  Put32(&w, upvalues);
  if (complete) {
    for (i = 0; i < upvalues; i++) {
      Put8(&w, 1);
      Put8(&w, (U8)i);
    }
    Put32(&w, 0); /* child protos */
    Put32(&w, 0); /* child line map */
    Put32(&w, 0); /* root line map */
  }
  return w.Pos;
}

static Size BuildUpvalueReferenceChunk(char *buf, Size cap, U8 inStack,
                                       U8 index) {
  ChunkWriter w = {buf, cap, 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  PutHeader(&w);
  PutProtoPrefix(&w, 0);
  Put32(&w, 0); /* root upvalues */
  Put32(&w, 1); /* child */
  PutProtoPrefix(&w, 0);
  Put32(&w, 1); /* child upvalues */
  Put8(&w, inStack);
  Put8(&w, index);
  Put32(&w, 0); /* child protos */
  Put32(&w, 0); /* child line map */
  Put32(&w, 0); /* root line map */
  return w.Pos;
}

static Size BuildCodeChunk(char *buf, Size cap, const U8 *code, Size codeSize,
                           U8 isVararg, U8 maxStack) {
  ChunkWriter w = {buf, cap, 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  Size i;
  PutHeader(&w);
  Put8(&w, 0); Put32(&w, 0);
  Put8(&w, 0); Put8(&w, 0); Put8(&w, isVararg); Put8(&w, maxStack);
  Put32(&w, (U32)codeSize);
  for (i = 0; i < codeSize; i++) Put8(&w, code[i]);
  Put32(&w, 0); /* constants */
  Put32(&w, 0); /* upvalues */
  Put32(&w, 0); /* protos */
  Put32(&w, 0); /* line map */
  return w.Pos;
}

TEST(RejectRetiredOpcode) {
  /* Bytes in the retired opcode slots (0x50 was OP_BAND) must fail
   * ValidateCode at load time instead of reaching the dispatch loop. */
  const char *src = "return 1";
  char buf[512];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L;
  Size pos = 13; /* fixed-size header */
  U32 codeSize;

  ASSERT(size > 32);
  /* Walk the proto record to its code section: Source string value
   * (tag byte 5 + u32 length + bytes), LineDefined u32, four U8 flags,
   * then the u32 code size immediately before the code bytes. */
  ASSERT_EQ((U8)buf[pos], 5);
  pos += 1;
  pos += 4 + ReadLE32(buf, pos);
  pos += 4 + 4;
  codeSize = ReadLE32(buf, pos);
  pos += 4;
  ASSERT(codeSize > 0);
  ASSERT(pos + codeSize <= size);

  /* The unpatched chunk loads; the same chunk with a retired opcode in
   * its first code byte must not. */
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "ok"), MLUA_OK);

  buf[pos] = 0x50;
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "bad"), MLUA_ERRRUN);
}

TEST(RejectOversizedSectionCount) {
  /* A proto record claiming 0x10000 code bytes: builds with a narrowed
   * MLuaIdx (e.g. -DMLUA_IDX_T=U16) must reject the count itself; wide
   * builds still fail on the truncated body. Never a silent narrow. */
  unsigned char chunk[] = {
      0x1B, 'M', 'L', 'u',              /* magic */
      MLUA_BYTECODE_VERSION, 0, 0, 0,   /* version, format, LE, flags */
      4, 4, 1, 8, 1,                    /* int/size/instr/number widths */
      0x00,                             /* Source = nil */
      0, 0, 0, 0,                       /* LineDefined */
      0, 0, 0, 2,                       /* params, locals, vararg, maxstack */
      0x00, 0x00, 0x01, 0x00,           /* code count = 0x10000 (LE) */
  };
  MLuaState *L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);

  ASSERT_EQ(MLuaLoadBytecode(L, (const char *)chunk, sizeof(chunk), "big"),
            MLUA_ERRRUN);
  if (sizeof(MLuaIdx) < sizeof(Size)) {
    ASSERT(L->ErrorMsg != NULL);
    ASSERT_EQ(StrCmp(L->ErrorMsg, "bytecode code section too large"), 0);
  }
}

static void RejectStackAndTargetMutations(int endian) {
  const char *src = "return 1";
  char buf[512];
  Size maxStackPos;
  Size codeSize;
  Size codePos;
  Size i;
  Size size = CompileDump(src, buf, sizeof(buf), endian);
  MLuaState *L;

  ASSERT(size > 0);
  codePos = RootCodeOffset(buf, endian, &maxStackPos, &codeSize);
  ASSERT(codeSize >= 3);

  /* POP from an empty evaluator stack. */
  for (i = 0; i < codeSize; i++) buf[codePos + i] = OP_RET0;
  buf[codePos] = OP_POP;
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "underflow"), MLUA_ERRRUN);

  /* Three pushes exceed the declared maximum of two. */
  for (i = 0; i < codeSize; i++) buf[codePos + i] = OP_LOADNIL;
  buf[maxStackPos] = 2;
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "overflow"), MLUA_ERRRUN);

  /* A short jump into its own operand byte is not an instruction target. */
  buf[codePos] = OP_JMP;
  buf[codePos + 1] = (char)-1;
  for (i = 2; i < codeSize; i++) buf[codePos + i] = OP_RET0;
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "target"), MLUA_ERRRUN);
}

TEST(RejectMalformedFlowLittleEndian) {
  RejectStackAndTargetMutations(MLUA_BYTECODE_ENDIAN_LITTLE);
}

TEST(RejectMalformedFlowBigEndian) {
  RejectStackAndTargetMutations(MLUA_BYTECODE_ENDIAN_BIG);
}

TEST(UpvalueCountBoundary) {
  char buf[4096];
  Size size = BuildUpvalueChunk(buf, sizeof(buf), 255, TRUE);
  MLuaState *L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaValue root;
  MLuaClosure *rootCl;
  MLuaClosure *childCl;

  ASSERT(size < sizeof(buf));
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "up255"), MLUA_OK);
  root = MLuaPop(L);
  rootCl = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(root));
  ASSERT_EQ(rootCl->Proto->Protos[0]->UpvaluesSize, 255);
  childCl = MLuaClosureNew(L, rootCl->Proto->Protos[0], 255);
  ASSERT(childCl != NULL);
  ASSERT(MLuaClosureNew(L, rootCl->Proto->Protos[0], 256) == NULL);

  size = BuildUpvalueChunk(buf, sizeof(buf), 256, FALSE);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "up256"), MLUA_ERRRUN);
}

TEST(RejectInvalidParentChildUpvalues) {
  char buf[256];
  Size size;
  MLuaState *L;

  size = BuildUpvalueReferenceChunk(buf, sizeof(buf), 1, 0);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "bad-local-upvalue"), MLUA_ERRRUN);

  size = BuildUpvalueReferenceChunk(buf, sizeof(buf), 0, 0);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "bad-parent-upvalue"),
            MLUA_ERRRUN);
}

TEST(PrototypeDepthBoundary) {
  static char buf[64 * 1024];
  Size size;
  MLuaState *L;

  size = BuildDepthChunk(buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE,
                         MLUA_UNDUMP_MAX_DEPTH);
  ASSERT(size < sizeof(buf));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "depth-ok"), MLUA_OK);

  size = BuildDepthChunk(buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_BIG,
                         MLUA_UNDUMP_MAX_DEPTH + 1);
  ASSERT(size < sizeof(buf));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "depth-bad"), MLUA_ERRRUN);
}

TEST(RejectInvalidJoinsAndMultiResults) {
  char buf[256];
  const U8 joinCode[] = {OP_LOADTRUE, OP_JMPF, 1, OP_LOADNIL, OP_RET0};
  const U8 multiCode[] = {OP_VARARG, 0, OP_RET0};
  Size size;
  MLuaState *L;

  size = BuildCodeChunk(buf, sizeof(buf), joinCode, sizeof(joinCode), 0, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "join"), MLUA_ERRRUN);

  size = BuildCodeChunk(buf, sizeof(buf), multiCode, sizeof(multiCode), 1, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "multi"), MLUA_ERRRUN);
}

static void RunLongTargetRoundTrip(int endian) {
  char source[8192];
  char chunk[8192];
  const char *head = "if false then local x=0;";
  const char *body = "x=x+1;";
  const char *tail = "end return 42";
  Size pos = 0;
  Size i;
  Size size;
  MLuaState *L;
  MLuaValue result;
  MemCpy(source + pos, head, StrLen(head)); pos += StrLen(head);
  for (i = 0; i < 100; i++) {
    MemCpy(source + pos, body, StrLen(body)); pos += StrLen(body);
  }
  MemCpy(source + pos, tail, StrLen(tail)); pos += StrLen(tail);
  source[pos] = '\0';
  size = CompileDump(source, chunk, sizeof(chunk), endian);
  ASSERT(size > 0 && size < sizeof(chunk));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaDoBytecode(L, chunk, size, "long-target"), MLUA_OK);
  result = MLuaPop(L);
  ASSERT(IsInt(result));
  ASSERT_EQ(MLuaGetIntVal(result), 42);
}

TEST(DynamicLongTargetsBothEndians) {
  RunLongTargetRoundTrip(MLUA_BYTECODE_ENDIAN_LITTLE);
  RunLongTargetRoundTrip(MLUA_BYTECODE_ENDIAN_BIG);
}

#if !MLUA_ENABLE_LINEINFO
TEST(RejectHugeSkippedLineMap) {
  char buf[128];
  ChunkWriter w = {buf, sizeof(buf), 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  MLuaState *L;
  PutHeader(&w);
  PutProtoPrefix(&w, 0);
  Put32(&w, 0);
  Put32(&w, 0);
  Put32(&w, 0xFFFFFFFFU); /* no line-map payload follows */
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, w.Pos, "line-map"), MLUA_ERRRUN);
}
#endif

int main(void) {
  printf("MicroLua Bytecode Tests\n");
  printf("=======================\n\n");

  printf("Portable bytecode:\n");
  RUN_TEST(RoundTripLittleEndian);
  RUN_TEST(RoundTripBigEndian);
  RUN_TEST(RejectBadMagic);
  RUN_TEST(RejectBadVersion);
  RUN_TEST(RejectBadEndian);
  RUN_TEST(RejectTruncatedChunk);
  RUN_TEST(RejectPriorVersion);
  RUN_TEST(RejectRetiredOpcode);
  RUN_TEST(RejectOversizedSectionCount);
  RUN_TEST(RejectMalformedFlowLittleEndian);
  RUN_TEST(RejectMalformedFlowBigEndian);
  RUN_TEST(UpvalueCountBoundary);
  RUN_TEST(RejectInvalidParentChildUpvalues);
  RUN_TEST(PrototypeDepthBoundary);
  RUN_TEST(RejectInvalidJoinsAndMultiResults);
  RUN_TEST(DynamicLongTargetsBothEndians);
#if !MLUA_ENABLE_LINEINFO
  RUN_TEST(RejectHugeSkippedLineMap);
#endif

  printf("\nResults: %d passed, %d failed\n", TestsPassed, TestsFailed);
  return TestsFailed > 0 ? 1 : 0;
}
