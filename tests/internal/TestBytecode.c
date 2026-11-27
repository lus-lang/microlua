/*
 * MicroLua - TestBytecode.c
 * Portable bytecode dump/load tests.
 */

#include "MLuaAlloc.h"
#include "MLuaCode.h"
#include "MLuaDump.h"
#include "MLuaFunc.h"
#include "MLuaGC.h"
#include "MLuaString.h"
#include "MLuaUndump.h"
#include "MLuaVM.h"
#include <stdio.h>

#define TEST_HEAP_SIZE (256 * 1024)
static U8 TestHeapA[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);
static U8 TestHeapB[TEST_HEAP_SIZE] MLUA_ALIGNAS(MLUA_ALIGNMENT);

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

TEST(LineMapRoundTrip) {
  char source[4096], bytes[8192], again[8192];
  Size len = 0, i, size;
  int endian;
  const char *start = "local x=0\n";
  const char *statement = "x=x+1\n";
  MemCpy(source, start, StrLen(start));
  len = StrLen(start);
  for (i = 0; i < 160; i++) {
    MemCpy(source + len, statement, StrLen(statement));
    len += StrLen(statement);
  }
  MemCpy(source + len, "return x\n", 10); /* includes NUL */
  for (endian = MLUA_BYTECODE_ENDIAN_LITTLE;
       endian <= MLUA_BYTECODE_ENDIAN_BIG; endian++) {
    MLuaState *L;
    MLuaValue func;
    MLuaProto *p;
    size = CompileDump(source, bytes, sizeof(bytes), endian);
    ASSERT(size > 0 && size <= sizeof(bytes));
    L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
    ASSERT_EQ(MLuaLoadBytecode(L, bytes, size, "line-roundtrip"), MLUA_OK);
    func = MLuaPop(L);
    p = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto;
#if MLUA_ENABLE_LINEINFO
    ASSERT_EQ(MLuaGetLine(p, 0), 1);
    ASSERT_EQ(MLuaGetLine(p, p->CodeSize - 1), 162);
#else
    ASSERT_EQ(MLuaGetLine(p, 0), 0);
#endif
    ASSERT_EQ(MLuaDumpFunctionEndian(L, func, again, sizeof(again), endian), size);
    ASSERT_EQ(MemCmp(bytes, again, size), 0);
  }
}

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

  ASSERT(size > 6);
  buf[5] = 0x7F; /* header: magic(4) version endian flags float-format */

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

/* Unsigned LEB128 at buf[*pos] (every v8 count/length/index) */
static Size ReadVar(const char *buf, Size *pos) {
  Size v = 0, shift = 0;
  U8 b;
  do {
    b = (U8)buf[(*pos)++];
    v |= (Size)(b & 0x7F) << shift;
    shift += 7;
  } while (b & 0x80);
  return v;
}

/* Walk a dumped chunk to its root proto's code: header, string pool,
 * then source index, line defined, three flag bytes and max stack. */
static Size RootCodeOffset(const char *buf, Size *maxStackPos,
                           Size *codeSize) {
  Size pos = MLUA_BYTECODE_HEADER_SIZE;
  Size n = ReadVar(buf, &pos);
  while (n--) {
    Size len = ReadVar(buf, &pos);
    pos += len;
  }
  (void)ReadVar(buf, &pos); /* source */
  (void)ReadVar(buf, &pos); /* line */
  pos += 3;                 /* params, locals, vararg */
  *maxStackPos = pos++;
  *codeSize = ReadVar(buf, &pos);
  for (n = 0; n < 4; n++) {
    (void)ReadVar(buf, &pos); /* constants, upvalues, children, line map */
  }
  return pos; /* the code section follows the sizes */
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

/* Unsigned LEB128 (v8 counts, lengths and indices) */
static void PutVar(ChunkWriter *w, U32 value) {
  do {
    U8 b = (U8)(value & 0x7F);
    value >>= 7;
    Put8(w, (U8)(b | (value ? 0x80 : 0)));
  } while (value);
}

/* Header plus an empty string pool */
static void PutHeader(ChunkWriter *w) {
  Put8(w, 0x1B); Put8(w, 'M'); Put8(w, 'L'); Put8(w, 'u');
  Put8(w, MLUA_BYTECODE_VERSION); Put8(w, (U8)w->Endian); Put8(w, 0);
  Put8(w, MLUA_BYTECODE_FLOAT_IEEE754);
  PutVar(w, 0); /* strings */
}

/* A v8 proto record's fixed head: nil source, line 0, the four flag bytes
 * and every section size (code, constants, upvalues, children, line map).
 * Section contents follow in that order, then the child records. */
static void PutProtoHead(ChunkWriter *w, U8 numLocals, U8 isVararg,
                         U8 maxStack, U32 codeSize, U32 nK, U32 nUp,
                         U32 nChildren, U32 lineMapSize) {
  PutVar(w, 0); /* nil source */
  PutVar(w, 0); /* line */
  Put8(w, 0);   /* params */
  Put8(w, numLocals);
  Put8(w, isVararg);
  Put8(w, maxStack);
  PutVar(w, codeSize);
  PutVar(w, nK);
  PutVar(w, nUp);
  PutVar(w, nChildren);
  PutVar(w, lineMapSize);
}

static void PutProtoChain(ChunkWriter *w, Size depth) {
  PutProtoHead(w, 0, 0, 2, 1, 0, 0, depth > 1 ? 1 : 0, 0);
  Put8(w, OP_RET0);
  if (depth > 1) PutProtoChain(w, depth - 1);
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
  PutProtoHead(&w, 255, 0, 2, 1, 0, 0, 1, 0); /* root: one child */
  Put8(&w, OP_RET0);
  PutProtoHead(&w, 0, 0, 2, 1, 0, upvalues, 0, 0);
  Put8(&w, OP_RET0);
  if (complete) {
    for (i = 0; i < upvalues; i++) {
      PutVar(&w, (i << 1) | 1); /* Index << 1 | InStack */
    }
  }
  return w.Pos;
}

static Size BuildUpvalueReferenceChunk(char *buf, Size cap, U8 inStack,
                                       U8 index) {
  ChunkWriter w = {buf, cap, 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  PutHeader(&w);
  PutProtoHead(&w, 0, 0, 2, 1, 0, 0, 1, 0); /* root: one child */
  Put8(&w, OP_RET0);
  PutProtoHead(&w, 0, 0, 2, 1, 0, 1, 0, 0); /* child: one upvalue */
  Put8(&w, OP_RET0);
  PutVar(&w, ((U32)index << 1) | inStack);
  return w.Pos;
}

static Size BuildCodeChunk(char *buf, Size cap, const U8 *code, Size codeSize,
                           U8 isVararg, U8 maxStack) {
  ChunkWriter w = {buf, cap, 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  Size i;
  PutHeader(&w);
  PutProtoHead(&w, 0, isVararg, maxStack, (U32)codeSize, 0, 0, 0, 0);
  for (i = 0; i < codeSize; i++) Put8(&w, code[i]);
  return w.Pos;
}

TEST(RejectRetiredOpcode) {
  /* Bytes in the retired opcode slots (0x50 was OP_BAND) must fail
   * ValidateCode at load time instead of reaching the dispatch loop. */
  const char *src = "return 1";
  char buf[512];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L;
  Size pos, maxStackPos;
  Size codeSize;

  ASSERT(size > 16);
  pos = RootCodeOffset(buf, &maxStackPos, &codeSize);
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
      MLUA_BYTECODE_VERSION, 0, 0,      /* version, LE, flags */
      MLUA_BYTECODE_FLOAT_IEEE754,      /* float format */
      0x00,                             /* no strings */
      0x00,                             /* Source = nil */
      0x00,                             /* LineDefined */
      0, 0, 0, 2,                       /* params, locals, vararg, maxstack */
      0x80, 0x80, 0x04,                 /* code count = 0x10000 (LEB128) */
      0, 0, 0, 0,                       /* constants, upvalues, kids, map */
  };
  MLuaState *L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);

  ASSERT_EQ(MLuaLoadBytecode(L, (const char *)chunk, sizeof(chunk), "big"),
            MLUA_ERRRUN);
  if ((Size)MLUA_IDX_MAX < 0x10000U) {
    ASSERT(L->ErrorMsg != NULL);
    ASSERT_EQ(StrCmp(ErrText(L), "bytecode code section too large"), 0);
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
  codePos = RootCodeOffset(buf, &maxStackPos, &codeSize);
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

TEST(RejectOutOfRangeShortForms) {
  /* Short forms carry their operand in the opcode byte; the verifier
   * checks it exactly like the long form's operand byte. */
  char buf[256];
  const U8 setLocal[] = {OP_LOADNIL, MLUA_SOP_SETLOCAL + 15, OP_RET0};
  const U8 loadK[] = {MLUA_SOP_LOADK + 3, OP_RET1};
  const U8 upval[] = {MLUA_SOP_GETUPVAL + 2, OP_RET1};
  const U8 ok[] = {MLUA_SOP_LOADINT + 5, OP_RET1};
  Size size;
  MLuaState *L;

  size = BuildCodeChunk(buf, sizeof(buf), setLocal, sizeof(setLocal), 0, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "local"), MLUA_ERRRUN);

  size = BuildCodeChunk(buf, sizeof(buf), loadK, sizeof(loadK), 0, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "k"), MLUA_ERRRUN);

  size = BuildCodeChunk(buf, sizeof(buf), upval, sizeof(upval), 0, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "upval"), MLUA_ERRRUN);

  size = BuildCodeChunk(buf, sizeof(buf), ok, sizeof(ok), 0, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaDoBytecode(L, buf, size, "ok"), MLUA_OK);
  ASSERT_EQ(MLuaGetIntVal(MLuaPop(L)), 4); /* first short LOADINT is -1 */
}

TEST(RejectUnanchoredFarConstants) {
  /* LOADKX takes its high index byte from the LOADINT right before it;
   * any other producer, or an index past the pool, is refused. */
  char buf[256];
  const U8 noLoadInt[] = {OP_LOADTRUE, OP_LOADKX, 0, OP_RET1};
  const U8 outOfRange[] = {OP_LOADINT, 1, OP_LOADKX, 0, OP_RET1};
  const U8 intoPair[] = {OP_LOADINT, 1, OP_LOADTRUE, OP_JMPT, 0xFC,
                         OP_LOADKX, 0, OP_RET1};
  Size size;
  MLuaState *L;

  size = BuildCodeChunk(buf, sizeof(buf), noLoadInt, sizeof(noLoadInt), 0, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "no-loadint"), MLUA_ERRRUN);

  size = BuildCodeChunk(buf, sizeof(buf), outOfRange, sizeof(outOfRange), 0, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "range"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "bytecode constant index out of range"), 0);

  size = BuildCodeChunk(buf, sizeof(buf), intoPair, sizeof(intoPair), 0, 3);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "into-pair"), MLUA_ERRRUN);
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
  PutProtoHead(&w, 0, 0, 2, 1, 0, 0, 0, 0xFFFFFFFFU); /* no map follows */
  Put8(&w, OP_RET0);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, w.Pos, "line-map"), MLUA_ERRRUN);
}
#endif

static Size CountOccurrences(const char *buf, Size size, const char *needle) {
  Size n = StrLen(needle), i, count = 0;
  for (i = 0; i + n <= size; i++) {
    if (MemCmp(buf + i, needle, n) == 0) {
      count++;
    }
  }
  return count;
}

TEST(StringPoolStoresEachStringOnce) {
  /* The same long string constant in three functions, plus the chunk name
   * that every proto records as its source: each lands in the pool once. */
  const char *src =
      "local function a() return 'pooled-constant-xyz' end\n"
      "local function b() return 'pooled-constant-xyz' end\n"
      "local function c(x) return x == 'pooled-constant-xyz' end\n"
      "return a() == b() and c(a())";
  char buf[4096];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L;
  MLuaValue r;

  ASSERT(size > 0 && size < sizeof(buf));
  ASSERT_EQ(CountOccurrences(buf, size, "pooled-constant-xyz"), 1);
  ASSERT_EQ(CountOccurrences(buf, size, "bytecode-test"), 1);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaDoBytecode(L, buf, size, "pool"), MLUA_OK);
  r = MLuaPop(L);
  ASSERT(IsTrue(r));
}

TEST(ConstantsRoundTrip) {
  const char *src =
      "local t = {-1, 63, -64, 64, -100000, 2147483647, -2147483647 - 1,"
      " 1.5, -0.25, 'short', 'a longer string constant', true, false}\n"
      "return t[1] == -1 and t[2] == 63 and t[3] == -64 and t[4] == 64"
      " and t[5] == -100000 and t[6] == 2147483647"
      " and t[7] == -2147483647 - 1 and t[8] == 1.5 and t[9] == -1/4"
      " and t[10] == 'short' and t[11] == 'a longer string constant'"
      " and t[12] == true and t[13] == false";
  char buf[4096];
  int endian;
  for (endian = MLUA_BYTECODE_ENDIAN_LITTLE;
       endian <= MLUA_BYTECODE_ENDIAN_BIG; endian++) {
    Size size = CompileDump(src, buf, sizeof(buf), endian);
    MLuaState *L;
    ASSERT(size > 0 && size < sizeof(buf));
    L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
    ASSERT_EQ(MLuaDoBytecode(L, buf, size, "consts"), MLUA_OK);
    ASSERT(IsTrue(MLuaPop(L)));
  }
}

#if MLUA_ENABLE_LINEINFO
static void CheckLinesMatch(MLuaProto *a, MLuaProto *b, Bool *ok) {
  Size pc, i;
  if (a->CodeSize != b->CodeSize || a->ProtosSize != b->ProtosSize) {
    *ok = FALSE;
    return;
  }
  for (pc = 0; pc < a->CodeSize; pc++) {
    if (MLuaGetLine(a, pc) != MLuaGetLine(b, pc)) {
      *ok = FALSE;
    }
  }
  for (i = 0; i < a->ProtosSize; i++) {
    CheckLinesMatch(a->Protos[i], b->Protos[i], ok);
  }
}
#endif

TEST(LineMapBackwardLinesRoundTrip) {
  /* Loops attribute later code to earlier lines (negative line deltas);
   * every PC must report the same line before and after a round trip. */
  const char *src = "local s = 0\n"
                    "for i = 1, 3 do\n"
                    "  s = s + i\n"
                    "end\n"
                    "while s > 0 do\n"
                    "  s = s - 1\n"
                    "end\n"
                    "local function f(x)\n"
                    "  return x\n"
                    "end\n"
                    "return f(s)\n";
  char buf[2048];
  MLuaState *LA = MLuaStateInit(TestHeapA, TEST_HEAP_SIZE);
  MLuaState *LB;
  MLuaValue fa, fb;
  Size size;
  Bool ok = TRUE;

  ASSERT_EQ(MLuaLoadString(LA, src, StrLen(src), "lines"), MLUA_OK);
  fa = MLuaPop(LA);
  size = MLuaDumpFunction(LA, fa, buf, sizeof(buf));
  ASSERT(size > 0 && size < sizeof(buf));
  LB = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(LB, buf, size, "lines"), MLUA_OK);
  fb = MLuaPop(LB);
#if MLUA_ENABLE_LINEINFO
  CheckLinesMatch(MLUA_CLOSURE((MLuaGCHeader *)GetPtr(fa))->Proto,
                  MLUA_CLOSURE((MLuaGCHeader *)GetPtr(fb))->Proto, &ok);
  ASSERT_EQ(MLuaGetLine(MLUA_CLOSURE((MLuaGCHeader *)GetPtr(fb))->Proto,
                        MLUA_CLOSURE((MLuaGCHeader *)GetPtr(fb))
                                ->Proto->CodeSize - 1),
            11);
#endif
  ASSERT(ok);
}

/* One-proto chunk with the given string pool and trailing proto fields */
static Size BuildPoolChunk(char *buf, Size cap, U32 poolCount, U32 sourceRef,
                           const U8 *lineMap, U32 lineMapSize) {
  ChunkWriter w = {buf, cap, 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  U32 i;
  Put8(&w, 0x1B); Put8(&w, 'M'); Put8(&w, 'L'); Put8(&w, 'u');
  Put8(&w, MLUA_BYTECODE_VERSION); Put8(&w, 0); Put8(&w, 0);
  Put8(&w, MLUA_BYTECODE_FLOAT_IEEE754);
  PutVar(&w, poolCount);
  for (i = 0; i < poolCount; i++) {
    PutVar(&w, 1);
    Put8(&w, (U8)('a' + i));
  }
  PutVar(&w, sourceRef);
  PutVar(&w, 1);
  Put8(&w, 0); Put8(&w, 0); Put8(&w, 0); Put8(&w, 2);
  PutVar(&w, 1);           /* code */
  PutVar(&w, 0);           /* constants */
  PutVar(&w, 0);           /* upvalues */
  PutVar(&w, 0);           /* children */
  PutVar(&w, lineMapSize);
  Put8(&w, OP_RET0);
  for (i = 0; i < lineMapSize; i++) Put8(&w, lineMap[i]);
  return w.Pos;
}

/* A root with three children, each prefixed by a sharing reference (flag
 * MLUA_BC_FLAG_PROTOREFS). refs[i] == 0 writes a fresh leaf record;
 * nestedRef != 0 gives the first fresh leaf one child of its own with that
 * reference (NESTED_FRESH: a fresh grandchild record). */
#define NESTED_FRESH ((U32)-1)
static Size BuildRefChunk(char *buf, Size cap, U8 flags, const U32 refs[3],
                          U32 nestedRef) {
  ChunkWriter w = {buf, cap, 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  Bool nestedDone = FALSE;
  int i;
  Put8(&w, 0x1B); Put8(&w, 'M'); Put8(&w, 'L'); Put8(&w, 'u');
  Put8(&w, MLUA_BYTECODE_VERSION); Put8(&w, 0); Put8(&w, flags);
  Put8(&w, MLUA_BYTECODE_FLOAT_IEEE754);
  PutVar(&w, 0);
  PutProtoHead(&w, 0, 0, 2, 1, 0, 0, 3, 0);
  Put8(&w, OP_RET0);
  for (i = 0; i < 3; i++) {
    PutVar(&w, refs[i]);
    if (refs[i]) continue;
    if (nestedRef && !nestedDone) {
      nestedDone = TRUE;
      PutProtoHead(&w, 0, 0, 2, 1, 0, 0, 1, 0);
      Put8(&w, OP_RET0);
      if (nestedRef == NESTED_FRESH) { /* a fresh grandchild record */
        PutVar(&w, 0);
        PutProtoHead(&w, 0, 0, 2, 1, 0, 0, 0, 0);
        Put8(&w, OP_RET0);
      } else {
        PutVar(&w, nestedRef);
      }
      continue;
    }
    PutProtoHead(&w, 0, 0, 2, 1, 0, 0, 0, 0);
    Put8(&w, OP_RET0);
  }
  return w.Pos;
}

TEST(SharedProtoReferences) {
  char buf[256];
  static const U32 share[3] = {0, 2, 2};
  static const U32 self[3] = {1, 0, 0};
  static const U32 ahead[3] = {0, 3, 0};
  static const U32 fresh[3] = {0, 0, 0};
  static const U32 afterNested[3] = {0, 3, 2};
  MLuaState *L;
  MLuaProto *p;
  Size size;

  /* children 2 and 3 share child 1's record (preorder index 2) */
  size = BuildRefChunk(buf, sizeof(buf), MLUA_BC_FLAG_PROTOREFS, share, 0);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  p = MLuaUndump(L, buf, size);
  ASSERT(p != NULL);
  ASSERT_EQ(p->ProtosSize, 3);
  ASSERT(p->Protos[0] != p);
  ASSERT(p->Protos[1] == p->Protos[0]);
  ASSERT(p->Protos[2] == p->Protos[0]);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "share"), MLUA_OK);

  /* a reference to a record still being read (the root) is a cycle */
  size = BuildRefChunk(buf, sizeof(buf), MLUA_BC_FLAG_PROTOREFS, self, 0);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "self"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode proto reference"), 0);

  /* ... and so is a child naming its own (open) parent record */
  size = BuildRefChunk(buf, sizeof(buf), MLUA_BC_FLAG_PROTOREFS, fresh, 2);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "parent"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode proto reference"), 0);

  /* a record not read yet */
  size = BuildRefChunk(buf, sizeof(buf), MLUA_BC_FLAG_PROTOREFS, ahead, 0);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "ahead"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode proto reference"), 0);

  /* a completed grandchild (preorder 3) may be shared by a later child */
  size = BuildRefChunk(buf, sizeof(buf), MLUA_BC_FLAG_PROTOREFS, afterNested,
                       NESTED_FRESH);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  p = MLuaUndump(L, buf, size);
  ASSERT(p != NULL);
  ASSERT(p->Protos[1] == p->Protos[0]->Protos[0]);
  ASSERT(p->Protos[2] == p->Protos[0]);

  /* without the flag the prefixes are not expected: unknown flag bits are
   * rejected, and flag-free chunks carry no prefixes */
  size = BuildRefChunk(buf, sizeof(buf), 0x80, fresh, 0);
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "flags"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "unsupported bytecode format"), 0);
}

/* Bytecode compiled against sealed libraries names its library functions
 * (MLUA_BC_K_BUILTIN) and carries MLUA_BC_FLAG_SEALED: it runs in another
 * sealed state, and is refused -- deterministically -- everywhere else. */
TEST(SealedBytecode) {
  const char *src = "local v = -7 return math.abs(v) + math.max(v, 2) + "
                    "string.byte('A')";
  char buf[1024], bad[1024];
  Size size, i;
  MLuaState *L;
  MLuaValue f;

  L = MLuaStateInit(TestHeapA, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  ASSERT_EQ(MLuaLoadString(L, src, StrLen(src), "sealed"), MLUA_OK);
  f = MLuaPop(L);
  size = MLuaDumpFunction(L, f, buf, sizeof(buf));
  ASSERT(size > 0 && size <= sizeof(buf));
  ASSERT_EQ((U8)buf[6], MLUA_BC_FLAG_SEALED);

  /* another sealed state: runs */
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  ASSERT_EQ(MLuaDoBytecode(L, buf, size, "sealed"), MLUA_OK);
  f = MLuaPop(L);
  ASSERT(IsInt(f));
  ASSERT_EQ(GetInt(f), 7 + 2 + 65);

  /* an unsealed state: refused */
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "sealed"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "bytecode requires sealed libraries"), 0);

  /* the flag stripped: a builtin constant is then a bad tag */
  MemCpy(bad, buf, size);
  bad[6] = 0;
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaLoadBytecode(L, bad, size, "sealed"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode constant tag"), 0);

  /* a name the loading state does not have ("abs" respelled "abz") */
  MemCpy(bad, buf, size);
  for (i = 0; i + 3 <= size; i++) {
    if (MemCmp(bad + i, "abs", 3) == 0) {
      bad[i + 2] = 'z';
    }
  }
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  ASSERT_EQ(MLuaLoadBytecode(L, bad, size, "sealed"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L),
                   "bytecode needs a sealed library function this state lacks"),
            0);
}

/* OP_INTRINSIC is verified like the call it stands for, and only in a
 * sealed state; a non-function in its callee slot fails like the call. */
TEST(IntrinsicVerification) {
  char buf[128];
  ChunkWriter w = {buf, sizeof(buf), 0, MLUA_BYTECODE_ENDIAN_LITTLE};
  MLuaState *L;
  Size size;

  PutHeader(&w);
  PutProtoHead(&w, 0, 0, 2, 5, 0, 0, 0, 0);
  Put8(&w, OP_LOADNIL); /* "function" */
  Put8(&w, OP_LOADNIL); /* argument */
  Put8(&w, OP_INTRINSIC);
  Put8(&w, MLUA_INTRINSIC_ABS);
  Put8(&w, OP_RET1);
  size = w.Pos;

  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "intr"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode intrinsic"), 0);

  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  ASSERT_EQ(MLuaDoBytecode(L, buf, size, "intr"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "attempt to call a nil value"), 0);

  buf[size - 2] = MLUA_INTRINSIC_COUNT; /* no such intrinsic */
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "intr"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode intrinsic"), 0);

  buf[size - 2] = MLUA_INTRINSIC_MIN; /* two arguments: underflow */
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaSealLibraries(L), MLUA_OK);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "intr"), MLUA_ERRRUN);
}

TEST(RejectMalformedV8Fields) {
  char buf[256];
  const U8 goodMap[] = {0x00, 0x02};          /* pc +0, line +1 */
  /* PC total past MLUA_LINE_MAX: 0xFFFFFFFF, then one more */
  const U8 pcOverflow[] = {0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x00, 0x01, 0x00};
  const U8 truncated[] = {0x00, 0x82};        /* varint runs off the map */
  const U8 overlong[] = {0x80, 0x00, 0x02};   /* 0 spelled in two bytes */
  const U8 wide[] = {0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00}; /* > 32 bits */
  Size size;
  MLuaState *L;

  size = BuildPoolChunk(buf, sizeof(buf), 2, 2, goodMap, sizeof(goodMap));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "good"), MLUA_OK);

  size = BuildPoolChunk(buf, sizeof(buf), 2, 3, goodMap, sizeof(goodMap));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "index"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode string index"), 0);

  size = BuildPoolChunk(buf, sizeof(buf), 0, 0, pcOverflow, sizeof(pcOverflow));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "pc-overflow"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode line map"), 0);

  size = BuildPoolChunk(buf, sizeof(buf), 0, 0, truncated, sizeof(truncated));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "trunc"), MLUA_ERRRUN);

  size = BuildPoolChunk(buf, sizeof(buf), 0, 0, overlong, sizeof(overlong));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "overlong"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode varint"), 0);

  size = BuildPoolChunk(buf, sizeof(buf), 0, 0, wide, sizeof(wide));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "wide"), MLUA_ERRRUN);
  ASSERT_EQ(StrCmp(ErrText(L), "invalid bytecode varint"), 0);

  /* A pool count larger than the remaining input is refused before any
   * scratch allocation. */
  size = BuildPoolChunk(buf, sizeof(buf), 0, 0, goodMap, sizeof(goodMap));
  buf[MLUA_BYTECODE_HEADER_SIZE] = 0x7F;
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "pool"), MLUA_ERRRUN);
}

/* Runtime errors report their source line through the relaxed line map,
 * in both jump modes (the long-jump re-parse uses LOADK+JMP_S/LOOP_S whose
 * position constants the relaxation rewrites). */
static Size ErrorLineOf(const char *src) {
  MLuaState *L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  if (MLuaDoString(L, src, StrLen(src), "lines") == MLUA_OK) {
    return 0;
  }
  return L->ErrorLine;
}

TEST(ErrorLinesSurviveRelaxation) {
  static char src[16384];
  Size pos = 0, i;
  const char *head = "local a, b, c = 1, 2, 3\n"
                     "local t = {}\n"
                     "for i = 1, 3 do a = a + i end\n"
                     "local function f(x) return x.y.z end\n"
                     "b = a\n";
#if MLUA_ENABLE_LINEINFO
  ASSERT_EQ(ErrorLineOf("local a = 1\nlocal b = 2\nlocal c = nil\n"
                        "a = b\nreturn c.x\n"),
            5);
  ASSERT_EQ(ErrorLineOf("local function f(x)\n  local y = x\n"
                        "  return y.k.j\nend\nreturn f({})\n"),
            3);
  /* Long-jump mode: an if-body over 127 bytes, then an error after it */
  MemCpy(src + pos, head, StrLen(head));
  pos += StrLen(head);
  MemCpy(src + pos, "if a > 0 then\n", 14);
  pos += 14;
  for (i = 0; i < 60; i++) {
    MemCpy(src + pos, "  a = a + b\n", 12);
    pos += 12;
  }
  MemCpy(src + pos, "end\nreturn f(t)\n", 17);
  pos += 17;
  src[pos] = '\0';
  ASSERT_EQ(ErrorLineOf(src), 4); /* raised inside f, defined on line 4 */
#else
  (void)src;
  (void)pos;
  (void)i;
  (void)head;
#endif
}

static Bool ProtoIsPackedTree(MLuaProto *p) {
  MLuaGCHeader *h = MLUA_OBJHEADER(p);
  U8 *lo = (U8 *)p, *hi = (U8 *)h + MLuaObjectSize(h);
  Size i;
  if (!(MLUA_GCFLAGS(h) & GCFLAG_PACKED) ||
      (p->Code && ((U8 *)p->Code < lo || p->Code + p->CodeSize > hi)) ||
      (p->Constants && ((U8 *)p->Constants < lo ||
                        (U8 *)(p->Constants + p->ConstantsSize) > hi))) {
    return FALSE;
  }
  for (i = 0; i < p->ProtosSize; i++) {
    if (!ProtoIsPackedTree(p->Protos[i])) {
      return FALSE;
    }
  }
  return TRUE;
}

TEST(LoadedProtosArePackedAndMove) {
  /* Every loaded prototype is one heap object; a compaction that slides
   * it (garbage allocated before it) moves its interior parts with it. */
  const char *src = "local function add(a, b) return a + b end\n"
                    "local t = {'x', 'y'}\n"
                    "return add(40, 2), t[2], (function() return 'k' end)()";
  char buf[2048];
  Size size = CompileDump(src, buf, sizeof(buf), MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaValue func;
  MLuaGCRef ref;
  U8 *before;
  MLuaStatus st;

  ASSERT(size > 0 && size < sizeof(buf));
  ASSERT(MLuaAlloc(L, 512) != NULL); /* garbage below the chunk */
  ASSERT_EQ(MLuaLoadBytecode(L, buf, size, "packed"), MLUA_OK);
  func = MLuaPop(L);
  ASSERT(ProtoIsPackedTree(MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto));
  before = (U8 *)MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto;
  MLuaPushGCRef(L, &ref, func);
  MLuaGCCollect(L);
  func = ref.Value;
  ASSERT((U8 *)MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto != before);
  ASSERT(ProtoIsPackedTree(MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto));
  MLuaPush(L, func);
  st = MLuaPCall(L, 0, 3, 0);
  MLuaPopGCRef(L, &ref);
  ASSERT_EQ(st, MLUA_OK);
  ASSERT_EQ(StrCmp(MLuaStringData(MLuaPop(L)), "k"), 0);
  ASSERT_EQ(StrCmp(MLuaStringData(MLuaPop(L)), "y"), 0);
  ASSERT_EQ(MLuaGetIntVal(MLuaPop(L)), 42);
}

static Bool CodeInImage(MLuaProto *p, const char *lo, const char *hi) {
  Size i;
  if (p->CodeSize && ((const char *)p->Code < lo ||
                      (const char *)p->Code + p->CodeSize > hi)) {
    return FALSE;
  }
  for (i = 0; i < p->ProtosSize; i++) {
    if (!CodeInImage(p->Protos[i], lo, hi)) {
      return FALSE;
    }
  }
  return TRUE;
}

TEST(LoadInPlaceExecutesFromImage) {
  /* Execute in place: code and line maps stay in the (immutable) chunk
   * buffer; the prototypes still move with compaction, their code does
   * not, and runtime errors still find their lines in the image. */
  const char *src = "local function add(a, b) return a + b end\n"
                    "local function bad(t)\n"
                    "  return t.x.y\n"
                    "end\n"
                    "if add(1, 2) ~= 3 then return 0 end\n"
                    "return add(40, 2), pcall(bad, {})";
  static char image[2048];
  Size size = CompileDump(src, image, sizeof(image),
                          MLUA_BYTECODE_ENDIAN_LITTLE);
  MLuaState *L;
  MLuaValue func;
  MLuaGCRef ref;
  MLuaStatus st;
  MLuaMemoryStats copied, inPlace;
  MLuaProto *p;

  ASSERT(size > 0 && size < sizeof(image));
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT_EQ(MLuaLoadBytecode(L, image, size, "copy"), MLUA_OK);
  MLuaGCCollect(L);
  MLuaGetMemoryStats(L, &copied);

  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  ASSERT(MLuaAlloc(L, 512) != NULL); /* garbage below: compaction moves */
  ASSERT_EQ(MLuaLoadBytecodeInPlace(L, image, size, "xip"), MLUA_OK);
  func = MLuaPop(L);
  p = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto;
  ASSERT(CodeInImage(p, image, image + size));
  MLuaPushGCRef(L, &ref, func);
  MLuaGCCollect(L);
  MLuaGetMemoryStats(L, &inPlace);
  func = ref.Value;
  p = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto;
  ASSERT(CodeInImage(p, image, image + size)); /* proto moved, code not */
  /* the heap no longer holds the code: at least the root's bytes saved */
  ASSERT(inPlace.HeapUsed < copied.HeapUsed);
  ASSERT(copied.HeapUsed - inPlace.HeapUsed >= p->CodeSize);
  MLuaPush(L, func);
  st = MLuaPCall(L, 0, 3, 0);
  MLuaPopGCRef(L, &ref);
  ASSERT_EQ(st, MLUA_OK);
  ASSERT(IsAnyString(MLuaPop(L))); /* bad()'s error message */
  ASSERT(IsFalse(MLuaPop(L)));
  ASSERT_EQ(MLuaGetIntVal(MLuaPop(L)), 42);
#if MLUA_ENABLE_LINEINFO
  /* the line map is read from the image too */
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  MLuaOpenLibs(L);
  {
    const char *errSrc = "local a = 1\nlocal b = nil\nreturn b.c\n";
    size = CompileDump(errSrc, image, sizeof(image),
                       MLUA_BYTECODE_ENDIAN_LITTLE);
    L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
    ASSERT_EQ(MLuaLoadBytecodeInPlace(L, image, size, "xip-err"), MLUA_OK);
    func = MLuaPop(L);
    MLuaPush(L, func);
    ASSERT(MLuaPCall(L, 0, 0, 0) != MLUA_OK);
    ASSERT_EQ(L->ErrorLine, 3);
  }
#endif
  /* corrupt in-place input is rejected like any other */
  image[size - 1] ^= 0x7F;
  L = MLuaStateInit(TestHeapB, TEST_HEAP_SIZE);
  (void)MLuaLoadBytecodeInPlace(L, image, size - 1, "xip-trunc");
  ASSERT_EQ(MLuaLoadBytecodeInPlace(L, image, size - 1, "xip-trunc"),
            MLUA_ERRRUN);
}

int main(void) {
  printf("MicroLua Bytecode Tests\n");
  printf("=======================\n\n");

  printf("Portable bytecode:\n");
  RUN_TEST(RoundTripLittleEndian);
  RUN_TEST(RoundTripBigEndian);
  RUN_TEST(LineMapRoundTrip);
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
  RUN_TEST(RejectOutOfRangeShortForms);
  RUN_TEST(RejectUnanchoredFarConstants);
  RUN_TEST(RejectInvalidJoinsAndMultiResults);
  RUN_TEST(DynamicLongTargetsBothEndians);
  RUN_TEST(StringPoolStoresEachStringOnce);
  RUN_TEST(ConstantsRoundTrip);
  RUN_TEST(LineMapBackwardLinesRoundTrip);
  RUN_TEST(RejectMalformedV8Fields);
  RUN_TEST(SharedProtoReferences);
  RUN_TEST(SealedBytecode);
  RUN_TEST(IntrinsicVerification);
  RUN_TEST(ErrorLinesSurviveRelaxation);
  RUN_TEST(LoadedProtosArePackedAndMove);
  RUN_TEST(LoadInPlaceExecutesFromImage);
#if !MLUA_ENABLE_LINEINFO
  RUN_TEST(RejectHugeSkippedLineMap);
#endif

  printf("\nResults: %d passed, %d failed\n", TestsPassed, TestsFailed);
  return TestsFailed > 0 ? 1 : 0;
}
