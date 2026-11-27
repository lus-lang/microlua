/*
 * MicroLua - MLuaVM.c
 * Virtual Machine interpreter (stack-based, variable-length bytecode)
 */

#include "MLuaVM.h"
#include "MLuaInternal.h"
#include "MLuaCode.h"
#include "MLuaConvert.h"
#include "MLuaDebug.h"
#include "MLuaError.h"
#include "MLuaGC.h"
#if MLUA_ENABLE_COMPILER
#include "MLuaParse.h"
#endif
#include "MLuaString.h"
#include "MLuaUndump.h"
#if MLUA_FAST_MATH
#include "library/MLuaFastMath.h"
#endif

#define IS_BYTECODE(data, len)                                                 \
  ((len) >= 4 && (U8)(data)[0] == 0x1B && (data)[1] == 'M' &&                 \
   (data)[2] == 'L' && (data)[3] == 'u')

/* ========================================================================== */
/* VM Error Handling with Line Info                                           */
/* ========================================================================== */

/*
 * VM error handling. Used inside RunVM where proto, pc and baseFrame are in
 * scope. On error: capture line + stack trace while the frames are intact,
 * then unwind every frame this RunVM owns (closing upvalues per frame) and
 * return the status. The C caller (MLuaCall) restores its own registers.
 */
#define VM_FAIL(L, code, msg)                                                  \
  do {                                                                         \
    (L)->ErrorMsg = (msg);                                                     \
    return VMRaise(L, proto, pc, baseFrame, (code));                           \
  } while (0)

/*
 * VM_TRY: Like M_TRY but captures line info on error.
 * Used when calling helper functions that set ErrorMsg but not ErrorLine.
 */
#define VM_TRY(expr)                                                           \
  do {                                                                         \
    MLuaStatus _s = (expr);                                                    \
    if (_s != MLUA_OK) {                                                       \
      return VMRaise(L, proto, pc, baseFrame, _s);                             \
    }                                                                          \
  } while (0)

/*
 * VM_CHECK: Check if a helper function indicated error (returned sentinel + set
 * ErrorMsg). Captures line info and returns error.
 */
#define VM_CHECK_NIL(result)                                                   \
  do {                                                                         \
    if (IsNil(result) && L->ErrorMsg) {                                        \
      return VMRaise(L, proto, pc, baseFrame, MLUA_ERR_RUNTIME);               \
    }                                                                          \
  } while (0)

/* ========================================================================== */
/* EvalStack Operations (Three-Array Architecture)                            */
/* ========================================================================== */

void MLuaPush(MLuaState *L, MLuaValue v) {
  /* Push to EvalStack (a running coroutine's stack grows on demand) */
  if (L->EvalTop >= L->EvalStackSize &&
      !MLuaGrowStack(L, MLUA_STACK_EVAL, L->EvalTop + 1)) {
    L->ErrorMsg = STACK_FAIL_MSG(L, MLUA_E(94, "stack overflow"));
    return;
  }
  L->EvalStack[L->EvalTop++] = v;
}

MLuaValue MLuaPop(MLuaState *L) {
  /* Pop from EvalStack */
  if (L->EvalTop == 0) {
    return MLUA_NIL;
  }
  return L->EvalStack[--L->EvalTop];
}

/* Get argument from the current frame's Args window (0-based) */
MLuaValue MLuaGetArg(MLuaState *L, int index) {
  if (index >= 0 && (Size)index < L->ArgsCount) {
    return L->Args[L->ArgsBase + (Size)index];
  }
  return MLUA_NIL;
}

int MLuaGetArgCount(MLuaState *L) { return (int)L->ArgsCount; }

/* Push result to EvalStack (for C function returns) */
void MLuaPushResult(MLuaState *L, MLuaValue v) { MLuaPush(L, v); }

/*
 * Stack access. Inside a light C function (InCCall), positive indices
 * address the call's arguments — Lua-style: index 1 is the first argument.
 * Outside any C call (embedding code), positive indices address the
 * EvalStack from its bottom. Negative indices always address the EvalStack
 * from its top.
 */
MLuaValue MLuaGetStack(MLuaState *L, int index) {
  if (index > 0) {
    if (L->InCCall) {
      return MLuaGetArg(L, index - 1);
    }
    if ((Size)index <= L->EvalTop) {
      return L->EvalStack[index - 1];
    }
  } else if (index < 0) {
    /* Negative: relative from EvalTop */
    int absIdx = (int)L->EvalTop + index;
    if (absIdx >= 0 && (Size)absIdx < L->EvalTop) {
      return L->EvalStack[absIdx];
    }
  }
  return MLUA_NIL;
}

void MLuaSetStack(MLuaState *L, int index, MLuaValue v) {
  if (index > 0) {
    if (L->InCCall) {
      if ((Size)(index - 1) < L->ArgsCount) {
        L->Args[L->ArgsBase + (Size)(index - 1)] = v;
      }
      return;
    }
    if ((Size)index <= L->EvalTop) {
      L->EvalStack[index - 1] = v;
    }
  } else if (index < 0) {
    /* Negative: relative from EvalTop */
    int absIdx = (int)L->EvalTop + index;
    if (absIdx >= 0 && (Size)absIdx < L->EvalTop) {
      L->EvalStack[absIdx] = v;
    }
  }
}

int MLuaGetTop(MLuaState *L) {
  return L->InCCall ? (int)L->ArgsCount : (int)L->EvalTop;
}

void MLuaSetTop(MLuaState *L, int index) {
  if (index >= 0) {
    /* Expand or shrink EvalStack */
    if ((Size)index > L->EvalStackSize) {
      (void)MLuaGrowStack(L, MLUA_STACK_EVAL, (Size)index);
    }
    while ((Size)index > L->EvalTop && L->EvalTop < L->EvalStackSize) {
      L->EvalStack[L->EvalTop++] = MLUA_NIL;
    }
    if ((Size)index < L->EvalTop) {
      L->EvalTop = (Size)index;
    }
  } else {
    /* Relative shrink */
    int newTop = (int)L->EvalTop + index + 1;
    if (newTop >= 0) {
      L->EvalTop = (Size)newTop;
    }
  }
}

/* ========================================================================== */
/* Globals                                                                    */
/* ========================================================================== */

MLuaValue MLuaGetGlobal(MLuaState *L, const char *name) {
  MLuaValue key;

  if (IsNil(L->Globals)) {
    return MLUA_NIL;
  }

  key = MLuaStringNew(L, name, StrLen(name));
  return MLuaTableGet(L, L->Globals, key);
}

void MLuaSetGlobal(MLuaState *L, const char *name, MLuaValue value) {
  MLuaValue key;

  if (IsNil(L->Globals)) {
    return;
  }

  key = MLuaStringNew(L, name, StrLen(name));
  MLuaTableSet(L, L->Globals, key, value);
}

/* ========================================================================== */
/* Error Handling                                                             */
/* ========================================================================== */
/* Error Message Infrastructure                                               */
/* ========================================================================== */

#include <stdarg.h>

/* Static buffer for stacktrace (size is a port knob; writes are clamped) */
static char StackTraceBuffer[MLUA_STACKTRACE_BUF_SIZE];

/*
 * Append formatted pieces to the stack-trace buffer without libc.
 */
static char *TraceAppend(char *p, char *end, const char *s, Size len) {
  while (len-- && p < end) {
    *p++ = *s++;
  }
  return p;
}

static char *TraceAppendLine(char *p, char *end, const char *src, Size srcLen,
                             Size line, const char *label) {
  char numBuf[24];
  Size numLen;

  /* Line 0 means "unknown" (e.g. line info disabled by the port). */
  if (line == 0) {
    numBuf[0] = '?';
    numLen = 1;
  } else {
    numLen = MLuaIntToStr((MLuaFmtInt)line, numBuf);
  }

  p = TraceAppend(p, end, "\t", 1);
  p = TraceAppend(p, end, src, srcLen);
  p = TraceAppend(p, end, ":", 1);
  p = TraceAppend(p, end, numBuf, numLen);
  p = TraceAppend(p, end, ": ", 2);
  p = TraceAppend(p, end, label, StrLen(label));
  p = TraceAppend(p, end, "\n", 1);
  return p;
}

/*
 * Build a stacktrace string from the current call stack.
 * Returns pointer to static buffer with formatted trace.
 */
static const char *BuildStackTrace(MLuaState *L, MLuaProto *currentProto,
                                   Size currentPC) {
  char *p = StackTraceBuffer;
  char *end = StackTraceBuffer + sizeof(StackTraceBuffer) - 1;
  Size i;

  /* Start with current frame (where error occurred) */
  if (currentProto) {
    Size line = MLuaGetLine(currentProto, currentPC);
    const char *src = "?";
    Size srcLen = 1;
    const char *label = (L->FrameTop <= 1) ? "in main chunk" : "in function";

    /* Get source name if available */
    if (IsString(currentProto->Source)) {
      src = MLuaStringData(currentProto->Source);
      srcLen = MLuaStringLen(currentProto->Source);
    } else if (IsShortStr(currentProto->Source)) {
      src = MLuaStringData(currentProto->Source);
      srcLen = MLuaShortStrLen(currentProto->Source);
    }

    /* Format: "source:line: in function" */
    p = TraceAppendLine(p, end, src, srcLen, line, label);
  }

  /* Walk the caller frames (most recent first); the topmost frame is the
   * current one and was reported above with its precise PC */
  for (i = L->FrameTop > 0 ? L->FrameTop - 1 : 0; i > 0; i--) {
    MLuaFrame *f = &L->Frames[i - 1];
    MLuaProto *proto;
    Size line;
    const char *src = "?";
    Size srcLen = 1;
    const char *label = (i == 1) ? "in main chunk" : "in function";

    if (!IsPtr(f->Func)) {
      continue;
    }
    proto = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(f->Func))->Proto;
    if (!proto) {
      continue;
    }

    line = MLuaGetLine(proto, f->PC);

    /* Get source name if available */
    if (IsString(proto->Source)) {
      src = MLuaStringData(proto->Source);
      srcLen = MLuaStringLen(proto->Source);
    } else if (IsShortStr(proto->Source)) {
      src = MLuaStringData(proto->Source);
      srcLen = MLuaShortStrLen(proto->Source);
    }

    p = TraceAppendLine(p, end, src, srcLen, line, label);
  }

  *p = '\0';
  return StackTraceBuffer;
}

/* ========================================================================== */
/* Arithmetic Helpers                                                         */
/* ========================================================================== */

static double ToNumber(MLuaValue v) { return MLuaToNumber(v); }

static MLuaValue MakeNumber(MLuaState *L, double n) {
  return MLuaMakeNumber(L,
                        n); /* Use proper implementation with heap allocation */
}

#if MLUA_INT_MOD_MAGIC
/* C-truncated a % d by direct computation: with M = ceil(2^64 / |d|), the
 * low 64 bits of M * |a| times |d|, shifted down 64, are |a| mod |d| for
 * every 32-bit |a| and |d| >= 1 (|d| = 1 gives M = 0 and remainder 0). */
I32 MLuaIntModMagic(MLuaState *L, I32 a, I32 d) {
  U32 ua = a < 0 ? 0U - (U32)a : (U32)a;
  U32 ud = d < 0 ? 0U - (U32)d : (U32)d;
  U64 low;
  U32 r;
  if (ud != L->ModDivisor) {
    L->ModDivisor = ud;
    L->ModMagic = ~(U64)0 / ud + 1;
  }
  low = L->ModMagic * ua;
  /* the high word of the 64x32-bit product low * ud, from 32-bit halves */
  r = (U32)(((low >> 32) * ud + (((low & 0xFFFFFFFFU) * ud) >> 32)) >> 32);
  return a < 0 ? MLuaI32FromBits(0U - r) : (I32)r;
}
#endif

/* % for the integer paths: d != 0 and not (MLUA_INT_MIN, -1) */
static inline I32 IntMod(MLuaState *L, I32 a, I32 d) {
#if MLUA_INT_MOD_MAGIC
  U32 m = d < 0 ? 0U - (U32)d : (U32)d;
  if (m & (m - 1)) {
    return MLuaIntModMagic(L, a, d);
  }
#else
  UNUSED(L);
#endif
  return MLuaI32Mod(a, d);
}

MLuaValue MLuaArith(MLuaState *L, MLuaOpCode op, MLuaValue a, MLuaValue b) {
  /* Type check: both operands must be numbers (except for UNM which only uses
   * a) */
  Bool aIsNum = IsInt(a) || MLuaIsNumber(a);
  Bool bIsNum = (op == OP_UNM) || IsInt(b) || MLuaIsNumber(b);

  if (!aIsNum) {
    L->ErrorMsg = MLUA_E(90, "attempt to perform arithmetic on a non-number value");
    return MLUA_NIL;
  }

  if (!bIsNum) {
    L->ErrorMsg = MLUA_E(90, "attempt to perform arithmetic on a non-number value");
    return MLUA_NIL;
  }

  /* Integer fast-path: if both operands are integers, stay in integer domain */
  if (IsInt(a) && (op == OP_UNM || IsInt(b))) {
    I32 ia = MLuaGetIntVal(a);
    I32 ib = IsInt(b) ? MLuaGetIntVal(b) : 0;
    switch (op) {
    case OP_ADD:
      return MLuaMakeInt(L, MLuaI32Add(ia, ib));
    case OP_SUB:
      return MLuaMakeInt(L, MLuaI32Sub(ia, ib));
    case OP_MUL:
      return MLuaMakeInt(L, MLuaI32Mul(ia, ib));
    case OP_MOD:
      /* MLUA_INT_MIN % -1 is mathematically 0 but traps on x86 (the
       * paired quotient overflows I32) -- hardware UB, not a semantic
       * choice, so answer it explicitly. */
      if (ib == 0 || (ia == MLUA_INT_MIN && ib == -1)) {
        return MakeInt(0);
      }
      return MLuaMakeInt(L, IntMod(L, ia, ib));
    case OP_UNM:
      return MLuaMakeInt(L, MLuaI32Neg(ia));
    default:
      break; /* Fall through to float path */
    }
  }

  /* Float path for DIV, POW, or when operands are floats */
  double na = ToNumber(a);
  double nb = ToNumber(b);

  switch (op) {
  case OP_ADD:
    return MakeNumber(L, na + nb);
  case OP_SUB:
    return MakeNumber(L, na - nb);
  case OP_MUL:
    return MakeNumber(L, na * nb);
  case OP_DIV:
    return MakeNumber(L, nb != 0 ? na / nb : 0);
  case OP_MOD:
    return MakeNumber(L, nb != 0 ? MathFmod(na, nb) : 0);
  case OP_POW: {
    /* Simple integer power */
    double result = 1.0;
    int exp = (int)nb;
    int i;
    if (exp >= 0) {
      for (i = 0; i < exp; i++)
        result *= na;
    } else {
      for (i = 0; i < -exp; i++)
        result /= na;
    }
    return MakeNumber(L, result);
  }
  case OP_UNM:
    return MakeNumber(L, -na);
  default:
    return MLUA_NIL;
  }
}

Bool MLuaCompare(MLuaState *L, MLuaOpCode op, MLuaValue a, MLuaValue b) {
  Bool aStr;
  Bool bStr;

  UNUSED(L);

  if (IsInt(a) && IsInt(b)) {
    I32 ia = MLuaGetIntVal(a);
    I32 ib = MLuaGetIntVal(b);
    switch (op) {
    case OP_EQ:
      return ia == ib;
    case OP_NEQ:
      return ia != ib;
    case OP_LT:
      return ia < ib;
    case OP_LE:
      return ia <= ib;
    default:
      return FALSE;
    }
  }

  /* Numeric equality crosses the int/float divide (5 == 5.0 in Lua) */
  if (op == OP_EQ || op == OP_NEQ) {
    Bool aNum = IsInt(a) || MLuaIsNumber(a);
    Bool bNum = IsInt(b) || MLuaIsNumber(b);
    if (aNum && bNum) {
      Bool eq = ToNumber(a) == ToNumber(b);
      return (op == OP_EQ) ? eq : !eq;
    }
    /* Value equality otherwise (strings are interned: pointer equality
     * is value equality; short strings compare by their packed bits) */
    return (op == OP_EQ) ? (a == b) : (a != b);
  }

  /* Lexicographic byte comparison for two strings */
  aStr = IsString(a) || IsShortStr(a);
  bStr = IsString(b) || IsShortStr(b);
  if (aStr && bStr) {
    int cmp = MLuaStringCompare(a, b);
    switch (op) {
    case OP_LT:
      return cmp < 0;
    case OP_LE:
      return cmp <= 0;
    default:
      return FALSE;
    }
  }

  /* Numeric comparison for numbers */
  {
    double na = ToNumber(a);
    double nb = ToNumber(b);
    switch (op) {
    case OP_LT:
      return na < nb;
    case OP_LE:
      return na <= nb;
    default:
      return FALSE;
    }
  }
}

MLuaValue MLuaLen(MLuaState *L, MLuaValue v) {
  if (IsString(v)) {
    return MLuaMakeInt(L, (I32)MLuaStringLen(v));
  }
  if (IsShortStr(v)) {
    return MakeInt((I32)MLuaShortStrLen(v));
  }
  if (IsPtr(v)) {
    MLuaGCHeader *h = (MLuaGCHeader *)GetPtr(v);
    if (MLUA_OBJTYPE(h) == OBJTYPE_TABLE) {
      return MLuaMakeInt(L, (I32)MLuaTableLen(v));
    }
  }
  /* Invalid type for length - set error message */
  L->ErrorMsg = IsNil(v) ? MLUA_E(110, "attempt to get length of a nil value")
                         : MLUA_E(111, "attempt to get length of a non-string/table value");
  return MLUA_NIL; /* Sentinel for error */
}

MLuaValue MLuaConcat(MLuaState *L, int count) {
  /* Concatenate 'count' values from top of stack into a single string */
  Size totalLen = 0;
  Bool allStrings = TRUE;
  MLuaStringBuilder builder;
  char *buffer;
  U8 *p;
  U32 hash = MLUA_STRING_HASH_BASIS;
  Bool ascii = TRUE;
  int i;

  if (count <= 0) {
    return MLuaStringNew(L, "", 0);
  }

  /* Most concatenations already contain only strings.  Type-check that hot
   * path first and let MLuaStringConcatMany measure once rather than twice. */
  for (i = 0; i < count; i++) {
    MLuaValue v = L->EvalStack[L->EvalTop - count + i];
    if (IsString(v) || IsShortStr(v)) {
      continue;
    } else if (IsInt(v) || MLuaIsNumber(v)) {
      allStrings = FALSE;
    } else {
      /* Invalid type for concatenation */
      L->ErrorMsg = IsNil(v) ? MLUA_E(112, "attempt to concatenate a nil value")
                             : MLUA_E(113, "attempt to concatenate a non-string value");
      return MLUA_NIL;
    }
  }

  /*
   * Common case: every operand is already a string. Build the interned result
   * directly from the operands (no temporary buffer, no second copy) instead
   * of materializing into a scratch buffer and re-hashing via MLuaStringNew.
   * The number-bearing case still needs the scratch buffer to convert digits.
   */
  if (allStrings) {
    return MLuaStringConcatMany(L, &L->EvalStack[L->EvalTop - count], count);
  }

  /* Mixed string/number concatenation needs an exact sizing pass. Numbers
   * render through the same MLuaValueToStr as table.concat/tostring. */
  for (i = 0; i < count; i++) {
    MLuaValue v = L->EvalStack[L->EvalTop - count + i];
    Size partLen;
    if (IsString(v))
      partLen = MLuaStringLen(v);
    else if (IsShortStr(v))
      partLen = MLuaShortStrLen(v);
    else {
      char numBuf[40];
      partLen = MLuaValueToStr(L, v, numBuf, sizeof(numBuf));
    }
    if (partLen > (Size)MLUA_STR_LEN_MASK - totalLen)
      goto too_long;
    totalLen += partLen;
  }

  buffer = MLuaStringBuilderBegin(L, &builder, totalLen);
  if (!buffer) {
    return MLUA_NIL;
  }

  /* Copy strings into buffer */
  p = (U8 *)buffer;
  for (i = 0; i < count; i++) {
    MLuaValue v = L->EvalStack[L->EvalTop - count + i];
    const char *part;
    Size partLen;
    if (IsString(v)) {
      MLuaStringHeader *sh = MLUA_STRHEADER((MLuaGCHeader *)GetPtr(v));
      part = MLUA_STRDATA(sh);
      partLen = MLuaStrHeaderLen(sh);
      MemCpy(p, part, partLen);
      if (i == 0) {
        hash = sh->Hash;
        ascii = MLuaStrHeaderAscii(sh);
        p += partLen;
        continue;
      }
    } else if (IsShortStr(v)) {
      part = MLuaStringData(v);
      partLen = MLuaShortStrLen(v);
      MemCpy(p, part, partLen);
    } else {
      /* Number (int or float): same renderer as the length pass */
      char numBuf[40];
      partLen = MLuaValueToStr(L, v, numBuf, sizeof(numBuf));
      MemCpy(p, numBuf, partLen);
      part = (const char *)p;
    }
    {
      Size j;
      for (j = 0; j < partLen; j++) {
        U8 c = (U8)p[j];
        hash = MLuaStringHashByte(hash, c);
        if (c & 0x80U)
          ascii = FALSE;
      }
    }
    p += partLen;
  }
  return MLuaStringBuilderFinishHashed(L, &builder, hash, ascii);

too_long:
  L->ErrorMsg = MLUA_E(39, "string too long");
  return MLUA_NIL;
}

/* ========================================================================== */
/* VM Interpreter Loop                                                        */
/* ========================================================================== */

#if MLUA_PROFILE_OPS
static U32 OpProfileCounts[256];

void MLuaDumpOpProfile(MLuaState *L) {
  int i;
  if (!L->OutputFunc) {
    return;
  }
  for (i = 0; i < 256; i++) {
    char buf[64];
    Size pos = 0;
    const char *name;
    Size nameLen;
    if (OpProfileCounts[i] == 0) {
      continue;
    }
    name = MLuaOpName((MLuaOpCode)i);
    nameLen = StrLen(name);
    MemCpy(buf, name, nameLen);
    pos = nameLen;
    if (MLuaOpSize((MLuaOpCode)i) == 1 &&
        StrCmp(name, MLuaOpName((MLuaOpCode)i)) == 0 &&
        (i >= OP_COUNT || i == MLUA_SOP_CALL0 ||
         (i > MLUA_SOP_CALL0 && i < MLUA_SOP_CALL0 + 8) ||
         (i >= MLUA_SOP_CALL1 && i < MLUA_SOP_CALL1 + 7))) {
      buf[pos++] = '/'; /* short form: the operand is in the opcode */
      buf[pos++] = 's';
    }
    buf[pos++] = '\t';
    pos += MLuaIntToStr((MLuaFmtInt)OpProfileCounts[i], buf + pos);
    buf[pos++] = '\n';
    L->OutputFunc(L, MLUA_OUTPUT_PRINT, buf, pos);
  }
}
#endif

#define READ_BYTE() (*pc++)
#define READ_U16() (pc += 2, (U16)((pc[-2]) | ((pc[-1]) << 8)))
#define READ_I16() ((I16)READ_U16())

/* Three-array architecture macros */
#define EVAL_PUSH(v)                                                           \
  do {                                                                         \
    L->EvalStack[L->EvalTop++] = (v);                                          \
  } while (0)
#define EVAL_POP() (L->EvalStack[--L->EvalTop])
#define EVAL_TOP() (L->EvalStack[L->EvalTop - 1])
#define EVAL_PEEK(n) (L->EvalStack[L->EvalTop - 1 - (n)])

/* Local-slot access through RunVM's cached frame-base pointer: LocalsBase
 * only changes at frame switches, which all funnel through RELOAD_FRAME,
 * and the Locals arena is a pinned RAW buffer (never moved by the GC), so
 * the cached pointer saves two dependent loads on every local access. */
/* OP_ADJUST's body, shared with the fused return paths: truncate or
 * nil-pad the last call's results to exactly `want` values. FALSE (with
 * ErrorMsg) only when padding cannot grow the eval stack. */
static Bool AdjustResults(MLuaState *L, Size want) {
  Size have = L->LastCallResults;
  if (have > want) {
    Size drop = have - want;
    L->EvalTop = drop < L->EvalTop ? L->EvalTop - drop : 0;
  } else if (have < want) {
    if (want - have > L->EvalStackSize - L->EvalTop &&
        !MLuaGrowStack(L, MLUA_STACK_EVAL, L->EvalTop + (want - have))) {
      L->ErrorMsg = STACK_FAIL_MSG(L, MLUA_E(94, "stack overflow"));
      return FALSE;
    }
    while (have < want) {
      L->EvalStack[L->EvalTop++] = MLUA_NIL;
      have++;
    }
  }
  L->LastCallResults = want;
  return TRUE;
}

/* Nothing to do when the count already matches (an expression call
 * returning one value: the common case). Padding may grow (move) the value
 * stack: re-derive the locals cache after it. */
#define ADJUST_RESULTS(want)                                                   \
  do {                                                                         \
    if (L->LastCallResults != (Size)(want)) {                                  \
      if (!AdjustResults(L, (want))) {                                         \
        return VMRaise(L, proto, pc, baseFrame, MLUA_ERR_RUNTIME);             \
      }                                                                        \
      locals = L->EvalStack + L->LocalsBase;                                   \
    }                                                                          \
  } while (0)

#if MLUA_VM_PEEK_FUSION
/* Fused-ADJUST peek: when the instruction at pc is an ADJUST (long or
 * short form), consume it and normalize the results right here. */
#define PEEK_ADJUST()                                                          \
  do {                                                                         \
    if (*pc == OP_ADJUST) {                                                    \
      U8 want_ = pc[1];                                                        \
      pc += 2;                                                                 \
      ADJUST_RESULTS(want_);                                                   \
    } else if ((U8)(*pc - MLUA_SOP_ADJUST) < 4) {                              \
      U8 want_ = (U8)(*pc - MLUA_SOP_ADJUST);                                  \
      pc += 1;                                                                 \
      ADJUST_RESULTS(want_);                                                   \
    }                                                                          \
  } while (0)
#endif

#define LOCAL_GET(slot) (locals[slot])
#define LOCAL_SET(slot, v) (locals[slot] = (v))

/* Stack macros now redirect to EvalStack */
#define STACK_PUSH(v) EVAL_PUSH(v)
#define STACK_POP() EVAL_POP()
#define STACK_TOP() EVAL_TOP()

/* ========================================================================== */
/* Frame Management                                                           */
/* ========================================================================== */

/*
 * Push a Lua call frame. The callable Lua closure sits at EvalStack[funcPos]
 * with its nargs arguments above it. On success the func+args are popped,
 * the args copied into a fresh Args window, locals initialized at LocalsTop,
 * and L's frame registers switched to the new frame. ErrorMsg is set on
 * failure.
 */
/* 64-bit hosts (the image-rich builds) inline the frame push into the call
 * handler; size-constrained ports keep one copy. */
#if MLUA_VM_COMPUTED_GOTO && MLUA_PTR_SIZE == 8 &&                           \
    (defined(__GNUC__) || defined(__clang__))
#define MLUA_HOT_INLINE inline __attribute__((always_inline))
#else
#define MLUA_HOT_INLINE
#endif

static MLUA_HOT_INLINE MLuaStatus PushFrame(MLuaState *L, Size funcPos,
                                            Size nargs, U8 want) {
  MLuaValue func = L->EvalStack[funcPos];
  MLuaClosure *cl = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func));
  MLuaProto *proto = cl->Proto;
  MLuaFrame *f;
  Size base = funcPos + 1; /* the arguments ARE the first locals */
  Size win;
  Size i;

  if (L->FrameTop >= L->FrameCap &&
      !MLuaGrowStack(L, MLUA_STACK_FRAMES, L->FrameTop + 1)) {
    L->ErrorMsg = STACK_FAIL_MSG(L, MLUA_E(103, "call stack overflow"));
    return MLUA_ERRRUN;
  }

  /* Locals then operands: [base, base+NumLocals) [.. +MaxStackSize) */
  if (base + proto->NumLocals + proto->MaxStackSize > L->EvalStackSize &&
      !MLuaGrowStack(L, MLUA_STACK_EVAL,
                     base + proto->NumLocals + proto->MaxStackSize)) {
    L->ErrorMsg = STACK_FAIL_MSG(L, MLUA_E(94, "stack overflow"));
    return MLUA_ERRRUN;
  }

  win = L->ArgsTop;

  /* Only a VARARG callee ever reads its Args window after this point
   * (OP_VARARG is not emitted otherwise), so the copy is skipped for the
   * common fixed-arity call: those frames record an EMPTY window. */
  if (proto->IsVararg) {
    if (win + nargs > L->ArgsSize &&
        !MLuaGrowStack(L, MLUA_STACK_ARGS, win + nargs)) {
      L->ErrorMsg = STACK_FAIL_MSG(L, MLUA_E(104, "argument stack overflow"));
      return MLUA_ERRRUN;
    }
    for (i = 0; i < nargs; i++) {
      L->Args[win + i] = L->EvalStack[base + i];
    }
  } else {
    nargs = 0; /* the recorded window is empty */
  }

  f = &L->Frames[L->FrameTop++];
  f->Func = func;
  f->PC = 0;
  f->LocalsBase = base;
  f->ArgsBase = win;
  f->ArgsCount = nargs;
  f->Want = want;

  /* The arguments already sit in the parameter slots. Nil the locals the
   * caller did not supply; extra arguments are simply left above the
   * locals, where the operand stack overwrites them. */
  {
    MLuaValue *loc = L->EvalStack + base;
    Size n = proto->NumLocals;
    Size have = L->EvalTop - base;
    for (i = have; i < n; i++) {
      loc[i] = MLUA_NIL;
    }
  }

  L->EvalTop = base + proto->NumLocals; /* empty operand stack */
  L->LocalsBase = base;
  /* L->ArgsBase/ArgsCount describe a C function's window only: a Lua
   * frame's own window lives in its frame (OP_VARARG reads it there) */
  L->ArgsTop = win + nargs;

  return MLUA_OK;
}

/*
 * Pop the top frame: close upvalues pointing into its locals, release its
 * Args window, and restore the caller frame's registers (when one exists
 * within the current context; at a C boundary the caller restores its own
 * snapshot). The value stack is the caller's to reset: the return path
 * moves the results down over the dead frame.
 */
static void PopFrame(MLuaState *L) {
  MLuaFrame *f = &L->Frames[L->FrameTop - 1];

  /* The open list is sorted highest slot first: only call out when its
   * head actually points into this frame (an enclosing function's
   * captured locals keep the list non-empty across every inner return) */
  if (L->OpenUpvalues &&
      L->OpenUpvalues->Location >= &L->EvalStack[f->LocalsBase]) {
    MLuaCloseUpvalues(L, &L->EvalStack[f->LocalsBase]);
  }

  L->ArgsTop = f->ArgsBase;
  L->FrameTop--;

  if (L->FrameTop > 0) {
    L->LocalsBase = L->Frames[L->FrameTop - 1].LocalsBase;
  }
}

/* Unwind every frame above baseFrame (error path) */
static void UnwindFrames(MLuaState *L, Size baseFrame) {
  while (L->FrameTop > baseFrame) {
    PopFrame(L);
  }
}

/*
 * Cold tail shared by every VM_FAIL/VM_TRY/VM_CHECK_NIL expansion: capture
 * the line and stack trace while the frames are intact, unwind this RunVM's
 * frames, and propagate the status. Out of line so the dozens of error
 * checks in the dispatch loop each cost one call, not four statements.
 */
static MLuaStatus VMRaise(MLuaState *L, MLuaProto *proto, const U8 *pc,
                          Size baseFrame, MLuaStatus status) {
  Size pcOff = (Size)(pc - proto->Code);
  L->ErrorLine = MLuaGetLine(proto, pcOff);
  L->StackTrace = BuildStackTrace(L, proto, pcOff);
  UnwindFrames(L, baseFrame);
  return status;
}

/* Reload the dispatch loop's execution registers from the top frame */
static void ReloadFrame(MLuaState *L, const U8 **pc, MLuaProto **proto,
                        MLuaClosure **cl) {
  MLuaFrame *f = &L->Frames[L->FrameTop - 1];
  *cl = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(f->Func));
  *proto = (*cl)->Proto;
  *pc = (*proto)->Code + f->PC;
  L->LocalsBase = f->LocalsBase;
}

/* ========================================================================== */
/* The Dispatch Loop                                                          */
/* ========================================================================== */

/*
 * Run the VM until the frame stack returns to baseFrame (the function whose
 * frame is at baseFrame has returned), an error unwinds to it, or a yield
 * suspends execution (frames are left intact for resume).
 *
 * The loop is frame-iterative: OP_CALL of a Lua closure pushes a frame and
 * continues in the same C invocation. C recursion only happens at genuine
 * C boundaries (pcall, require, library callbacks via MLuaCall) — which is
 * exactly where yielding is forbidden.
 */

/*
 * Direct array-window access, the hot shape of every indexed loop: an
 * inline-int key hitting a live array slot. TRUE when handled; any
 * precondition miss (nil slot -- which must consult the hash part and the
 * Forward chain -- boxed-int keys, appends, growth, holes, nil stores)
 * returns FALSE and the caller takes the generic path. Used by the fused
 * indexing opcodes (the hot loop shapes) to skip even the call into
 * MLuaTableGetSafe/MLuaTableSetSafe, whose entry points carry the same
 * fast path for every other caller.
 */
static Bool TryArrayGetFast(MLuaState *L, MLuaValue tbl, MLuaValue key,
                            MLuaValue *out) {
  UNUSED(L);
  if (IsTable(tbl) && IsInlineInt(key)) {
    I32 i = GetInt(key);
    MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
    if (i >= 1 && (U32)i <= th->ArrayLen) {
      MLuaValue v = MLuaTableArrayData(th)[i - 1];
      if (!IsNil(v)) {
        *out = v;
        return TRUE;
      }
    }
#if MLUA_TABLE_NUM_ARRAYS
    /* Typed arrays keep ArrayLen == 0, so they land here on the generic
     * miss path: the hit path above is byte-identical for generic tables. */
    if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
      return MLuaTableNumGetFast(L, th, i, out);
    }
#endif
  }
  return FALSE;
}

static Bool TryArraySetFast(MLuaValue tbl, MLuaValue key, MLuaValue val) {
  if (IsTable(tbl) && IsInlineInt(key) && !IsNil(val)) {
    I32 i = GetInt(key);
    MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(tbl));
    if (i >= 1 && (U32)i <= th->ArrayLen) {
      MLuaTableArrayData(th)[i - 1] = val;
      return TRUE;
    }
    /* Append without growth: the shape sequential fills take on every
     * iteration that doesn't grow (growth is geometric, so almost all of
     * them). Only past the first element (ArrayLen >= 1): a store into a
     * virgin array must keep taking MLuaTableSet, where the typed-NUM
     * promotion decision lives -- and NUM arrays themselves keep
     * ArrayLen == 0, so they can never reach this arm either. */
    if (i >= 1 && (U32)i == th->ArrayLen + 1 && th->ArrayLen >= 1 &&
        (Size)i <= MLuaTableArrayCap(th)) {
      MLuaTableArrayData(th)[i - 1] = val;
      th->ArrayLen = (U32)i;
      return TRUE;
    }
#if MLUA_TABLE_NUM_ARRAYS
    if (MLuaTableArrayKind(th) == MLUA_TABLE_ARRAY_NUM) {
      return MLuaTableNumSetFast(th, i, val);
    }
#endif
  }
  return FALSE;
}

/*
 * Dispatch plumbing. The default is a plain switch; MLUA_VM_COMPUTED_GOTO
 * (GNU C labels-as-values) turns each case into a label reached through a
 * 256-entry table -- one indirect jump per instruction, no bounds check.
 * Both forms funnel every instruction through the same head: the GC
 * safepoint check runs before EVERY instruction in either mode (that
 * invariant is load-bearing -- see the safepoint comment below).
 */
/* Short-form families (MLUA_SOP_*): one handler serves every opcode of a
 * family and recovers the operand from the opcode byte. */
#define VM_CASES4(b) case (b): case (b) + 1: case (b) + 2: case (b) + 3
#define VM_CASES7(b) VM_CASES4(b): case (b) + 4: case (b) + 5: case (b) + 6
#define VM_CASES8(b) VM_CASES4(b): VM_CASES4((b) + 4)
#define VM_CASES16(b) VM_CASES8(b): VM_CASES8((b) + 8)
#if MLUA_VM_COMPUTED_GOTO
#define VM_SCASE(name, n, first) L_SOP_##name
#else
#define VM_SCASE(name, n, first) VM_CASES##n(first)
#endif

#if MLUA_VM_COMPUTED_GOTO
#define VM_SWITCH(op) goto *DispatchTable[op];
#define VM_CASE(name) L_##name
#define VM_CASE_DEFAULT L_VM_UNKNOWN
#define VM_BREAK goto VM_DispatchNext
#else
#define VM_SWITCH(op) switch (op)
#define VM_CASE(name) case name
#define VM_CASE_DEFAULT default
#define VM_BREAK break
#endif

/* ========================================================================== */
/* Sealed-library intrinsics                                                  */
/* ========================================================================== */

/* MLuaMakeNumber's result when it needs no allocation */
static Bool InlineNumber(double d, MLuaValue *out) {
  I32 i;
  if (MLuaDoubleToI32Exact(d, &i)) {
    if (i < MLUA_INLINE_INT_MIN || i > MLUA_INLINE_INT_MAX) {
      return FALSE;
    }
    *out = MakeInt(i);
    return TRUE;
  }
#if MLUA_PTR_SIZE == 8
  *out = MakeDouble(d);
  return TRUE;
#else
  return FALSE; /* a heap float: the library function allocates it */
#endif
}

#if MLUA_FAST_MATH
#define IntrinsicSqrt MLuaFastSqrt
#else
#define IntrinsicSqrt MathSqrt
#endif

/*
 * OP_INTRINSIC's inline cases. Each computes exactly what the library
 * function returns (adjusted to one value) for the operand shapes it
 * accepts, without allocating; any other shape returns FALSE and the
 * instruction performs the real call instead, so behaviour (coercions,
 * errors, Unicode positions, boxed results) is the library's by
 * construction.
 */
/* Out of line, and writing the result straight into the callee slot
 * (a[-1]): inlined into RunVM, or returning through the address of a RunVM
 * local, it cost unrelated handlers ~5% (listops) */
static MLUA_NOINLINE Bool IntrinsicFast(U8 id, MLuaValue *a) {
  MLuaValue *out = a - 1; /* the callee slot receives the result */
  MLuaValue x = a[0];
  switch (id) {
  case MLUA_INTRINSIC_ABS:
    if (IsInlineInt(x)) {
      I32 i = GetInt(x);
      if (i != MLUA_INT_MIN && (i < 0 ? -i : i) <= MLUA_INLINE_INT_MAX) {
        *out = MakeInt(i < 0 ? -i : i);
        return TRUE;
      }
      return FALSE;
    }
    return MLuaIsNumber(x) && InlineNumber(MathFabs(MLuaToNumber(x)), out);
  case MLUA_INTRINSIC_FLOOR:
  case MLUA_INTRINSIC_CEIL:
    if (IsInlineInt(x)) {
      *out = x; /* integral already: floor/ceil give it back */
      return TRUE;
    }
    if (!MLuaIsNumber(x)) {
      return FALSE;
    }
    return InlineNumber(id == MLUA_INTRINSIC_FLOOR
                            ? MathFloor(MLuaToNumber(x))
                            : MathCeil(MLuaToNumber(x)),
                        out);
  case MLUA_INTRINSIC_SQRT:
    return MLuaIsNumber(x) && InlineNumber(IntrinsicSqrt(MLuaToNumber(x)), out);
  case MLUA_INTRINSIC_MIN:
  case MLUA_INTRINSIC_MAX: {
    MLuaValue y = a[1];
    double dx, dy;
    if (MLuaBothInlineInt(x, y)) {
      I32 ix = GetInt(x), iy = GetInt(y);
      *out = (id == MLUA_INTRINSIC_MIN ? iy < ix : iy > ix) ? y : x;
      return TRUE;
    }
    if (!MLuaIsNumber(x) || !MLuaIsNumber(y)) {
      return FALSE;
    }
    /* the library folds in double and returns MLuaMakeNumber(result) */
    dx = MLuaToNumber(x);
    dy = MLuaToNumber(y);
    return InlineNumber(
        (id == MLUA_INTRINSIC_MIN ? dy < dx : dy > dx) ? dy : dx, out);
  }
  case MLUA_INTRINSIC_BYTE1:
  case MLUA_INTRINSIC_BYTE2:
  case MLUA_INTRINSIC_LEN: {
    Size len, pos = 1;
    /* ASCII only: there positions and results are bytes; Unicode strings
     * take the library's codepoint path */
    if (!IsAnyString(x) || !MLuaStringIsAscii(x)) {
      return FALSE;
    }
    len = MLuaStringLen(x);
    if (id == MLUA_INTRINSIC_LEN) {
      if (len > (Size)MLUA_INLINE_INT_MAX) {
        return FALSE;
      }
      *out = MakeInt((I32)len);
      return TRUE;
    }
    if (id == MLUA_INTRINSIC_BYTE2) {
      if (!IsInlineInt(a[1]) || GetInt(a[1]) < 1) {
        return FALSE; /* negative positions count from the end */
      }
      pos = (Size)GetInt(a[1]);
    }
    if (pos > len) {
      *out = MLUA_NIL; /* no byte there: no results, adjusted to one nil */
      return TRUE;
    }
    *out = MakeInt((I32)(U8)MLuaStringData(x)[pos - 1]);
    return TRUE;
  }
  default:
    return FALSE;
  }
}

static MLuaStatus RunVM(MLuaState *L, Size baseFrame) {
  const U8 *pc;
  MLuaProto *proto;
  MLuaClosure *cl;
  MLuaValue *locals;
  const MLuaValue *consts;

  /* Load (or reload after resume) the top frame's execution registers
   * (shared out-of-line body: this runs at frame switches, not per
   * instruction, and is expanded at many call sites). locals/consts are
   * derived caches: LocalsBase and proto only change at frame switches or
   * a collection, and both events funnel through this reload. */
#define RELOAD_FRAME()                                                         \
  (ReloadFrame(L, &pc, &proto, &cl), locals = L->EvalStack + L->LocalsBase,    \
   consts = proto->Constants)

  /* The same reload expanded in place, for the two sites every Lua call
   * and return pass through (entering the callee, resuming the caller) */
#define RELOAD_FRAME_HOT()                                                     \
  do {                                                                         \
    const MLuaFrame *rf_ = &L->Frames[L->FrameTop - 1];                        \
    cl = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(rf_->Func));                      \
    proto = cl->Proto;                                                         \
    pc = proto->Code + rf_->PC;                                                \
    L->LocalsBase = rf_->LocalsBase;                                           \
    locals = L->EvalStack + rf_->LocalsBase;                                   \
    consts = proto->Constants;                                                 \
  } while (0)

#if MLUA_VM_COMPUTED_GOTO
  /* Label-address table: opcodes not listed dispatch to the unknown-opcode
   * failure path, exactly like the switch default. (Range initializer plus
   * per-opcode overrides is the intended pattern; silence the override
   * warning for it.) */
#pragma GCC diagnostic push
#if defined(__clang__)
#pragma GCC diagnostic ignored "-Winitializer-overrides"
#else
#pragma GCC diagnostic ignored "-Woverride-init"
#endif
  static const void *const DispatchTable[256] = {
      [0 ... 255] = &&L_VM_UNKNOWN,
      [OP_NOP] = &&L_OP_NOP,
      [OP_LOADNIL] = &&L_OP_LOADNIL,
      [OP_LOADFALSE] = &&L_OP_LOADFALSE,
      [OP_LOADTRUE] = &&L_OP_LOADTRUE,
      [OP_LOADINT] = &&L_OP_LOADINT,
      [OP_LOADK] = &&L_OP_LOADK,
      [OP_LOADKX] = &&L_OP_LOADKX,
      [OP_CALL0] = &&L_OP_CALL0,
      [OP_CALL1] = &&L_OP_CALL1,
      [OP_INTRINSIC] = &&L_OP_INTRINSIC,
      [MLUA_SOP_CALL0 ... MLUA_SOP_CALL0 + 7] = &&L_SOP_CALL0,
      [MLUA_SOP_CALL1 ... MLUA_SOP_CALL1 + 6] = &&L_SOP_CALL1,
      [OP_GETLOCAL] = &&L_OP_GETLOCAL,
      [OP_GETLOCAL_CLEAR] = &&L_OP_GETLOCAL_CLEAR,
      [OP_SETLOCAL] = &&L_OP_SETLOCAL,
      [OP_CLEARLOCAL] = &&L_OP_CLEARLOCAL,
      [OP_GETGLOBAL] = &&L_OP_GETGLOBAL,
      [OP_SETGLOBAL] = &&L_OP_SETGLOBAL,
      [OP_GETGLOBAL_K] = &&L_OP_GETGLOBAL_K,
      [OP_SETGLOBAL_K] = &&L_OP_SETGLOBAL_K,
      [OP_GETFIELD_K] = &&L_OP_GETFIELD_K,
      [OP_SETFIELD_K] = &&L_OP_SETFIELD_K,
      [OP_SETFIELD_K_POP] = &&L_OP_SETFIELD_K_POP,
      [OP_SELF_K] = &&L_OP_SELF_K,
      [OP_JMPF_EQ] = &&L_OP_JMPF_EQ,
      [OP_JMPF_NEQ] = &&L_OP_JMPF_NEQ,
      [OP_JMPF_LT] = &&L_OP_JMPF_LT,
      [OP_JMPF_LE] = &&L_OP_JMPF_LE,
      [OP_POP] = &&L_OP_POP,
      [OP_DUP] = &&L_OP_DUP,
      [OP_SWAP] = &&L_OP_SWAP,
      [OP_NEWTABLE] = &&L_OP_NEWTABLE,
      [OP_GETTABLE] = &&L_OP_GETTABLE,
      [OP_SETTABLE] = &&L_OP_SETTABLE,
      [OP_APPEND] = &&L_OP_APPEND,
      [OP_GETTABLE_LL] = &&L_OP_GETTABLE_LL,
      [OP_SETTABLE_LL] = &&L_OP_SETTABLE_LL,
      [OP_SETTABLE_POP] = &&L_OP_SETTABLE_POP,
      [OP_NOT] = &&L_OP_NOT,
      [OP_EQ] = &&L_OP_EQ,
      [OP_NEQ] = &&L_OP_NEQ,
      [OP_LT] = &&L_OP_LT,
      [OP_LE] = &&L_OP_LE,
      [OP_ADD] = &&L_OP_ADD,
      [OP_SUB] = &&L_OP_SUB,
      [OP_MUL] = &&L_OP_MUL,
      [OP_DIV] = &&L_OP_DIV,
      [OP_MOD] = &&L_OP_MOD,
      [OP_POW] = &&L_OP_POW,
      [OP_UNM] = &&L_OP_UNM,
      [OP_LEN] = &&L_OP_LEN,
      [OP_CONCAT] = &&L_OP_CONCAT,
#if MLUA_VM_FUSED_LOCALS_OPS
      [OP_GETLOCAL2] = &&L_OP_GETLOCAL2,
      [OP_ADD_SET] = &&L_OP_ADD_SET,
#endif
      [OP_JMP] = &&L_OP_JMP,
      [OP_JMPF] = &&L_OP_JMPF,
      [OP_JMPT] = &&L_OP_JMPT,
      [OP_LOOP] = &&L_OP_LOOP,
      [OP_JMP_S] = &&L_OP_JMP_S,
      [OP_LOOP_S] = &&L_OP_LOOP_S,
      [OP_NLOOP_PREP] = &&L_OP_NLOOP_PREP,
      [OP_NLOOP_STEP] = &&L_OP_NLOOP_STEP,
      [OP_GLOOP_CALL] = &&L_OP_GLOOP_CALL,
      [OP_GLOOP_STEP] = &&L_OP_GLOOP_STEP,
      [OP_CALL] = &&L_OP_CALL,
      [OP_CALLM] = &&L_OP_CALLM,
      [OP_TAILCALL] = &&L_OP_TAILCALL,
      [OP_CLOSURE] = &&L_OP_CLOSURE,
      [OP_CLOSURE_S] = &&L_OP_CLOSURE_S,
      [OP_GETUPVAL] = &&L_OP_GETUPVAL,
      [OP_SETUPVAL] = &&L_OP_SETUPVAL,
      [OP_CLOSE] = &&L_OP_CLOSE,
      [OP_VARARG] = &&L_OP_VARARG,
      [OP_ADJUST] = &&L_OP_ADJUST,
      [OP_APPENDM] = &&L_OP_APPENDM,
      [OP_RET] = &&L_OP_RET,
      [OP_RET0] = &&L_OP_RET0,
      [OP_RET1] = &&L_OP_RET1,
      [MLUA_SOP_GETGLOBAL_K ... MLUA_SOP_GETGLOBAL_K + 7] = &&L_SOP_GETGLOBAL_K,
      [MLUA_SOP_SETFIELD_K ... MLUA_SOP_SETFIELD_K + 3] = &&L_SOP_SETFIELD_K,
      [MLUA_SOP_GETLOCAL ... MLUA_SOP_GETLOCAL + 15] = &&L_SOP_GETLOCAL,
      [MLUA_SOP_SETLOCAL ... MLUA_SOP_SETLOCAL + 15] = &&L_SOP_SETLOCAL,
      [MLUA_SOP_LOADK ... MLUA_SOP_LOADK + 15] = &&L_SOP_LOADK,
      [MLUA_SOP_GETFIELD_K ... MLUA_SOP_GETFIELD_K + 15] = &&L_SOP_GETFIELD_K,
      [MLUA_SOP_LOADINT ... MLUA_SOP_LOADINT + 15] = &&L_SOP_LOADINT,
      [MLUA_SOP_CLEARLOCAL ... MLUA_SOP_CLEARLOCAL + 7] = &&L_SOP_CLEARLOCAL,
      [MLUA_SOP_GETUPVAL ... MLUA_SOP_GETUPVAL + 7] = &&L_SOP_GETUPVAL,
      [MLUA_SOP_CALL ... MLUA_SOP_CALL + 7] = &&L_SOP_CALL,
      [MLUA_SOP_ADJUST ... MLUA_SOP_ADJUST + 3] = &&L_SOP_ADJUST,
      [MLUA_SOP_GETLOCAL_CLEAR ... MLUA_SOP_GETLOCAL_CLEAR + 3] =
          &&L_SOP_GETLOCAL_CLEAR,
  };
#pragma GCC diagnostic pop
#endif

  RELOAD_FRAME();

  for (;;) {
    U8 op;
    U8 sopnd; /* operand of a short form, handed to the long body */
    U8 cwant; /* results a call instruction wants (MLUA_WANT_ALL: any) */

#if MLUA_VM_COMPUTED_GOTO
  VM_DispatchNext:
#endif

    /*
     * GC safepoint. Allocations never collect directly (they only set
     * GCPending), so C library code and the parser never see objects move
     * mid-operation. Here, between instructions, every live pointer is
     * reloadable from the frames: save the PC offset, collect, reload.
     * (pc itself stays valid — code buffers are pinned — but proto/cl move.)
     */
    if (L->GCPending) {
      L->GCPending = FALSE;
      L->Frames[L->FrameTop - 1].PC = (Size)(pc - proto->Code);
      MLuaGCCollect(L);
      RELOAD_FRAME();
    }

    op = READ_BYTE();

#if MLUA_PROFILE_OPS
    OpProfileCounts[op]++;
#endif

    VM_SWITCH(op)
    {
    VM_CASE(OP_NOP):
      VM_BREAK;

    VM_CASE(OP_LOADNIL):
      STACK_PUSH(MLUA_NIL);
      VM_BREAK;

    VM_CASE(OP_LOADFALSE):
      STACK_PUSH(MLUA_FALSE);
      VM_BREAK;

    VM_CASE(OP_LOADTRUE):
      STACK_PUSH(MLUA_TRUE);
      VM_BREAK;

    VM_CASE(OP_LOADINT):
      sopnd = READ_BYTE();
      goto L_LoadIntBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(LOADINT, 16, MLUA_SOP_LOADINT):
      sopnd = (U8)(I8)((int)(op - MLUA_SOP_LOADINT) - 1);
    L_LoadIntBody: {
      I8 val = (I8)sopnd;
#if MLUA_VM_PEEK_FUSION
      /*
       * Dynamic superinstruction: `x op k` and `x < k` compile to
       * LOADINT k; <op>, and the left operand is already on the stack.
       * When it is an inline int, execute the following instruction here
       * against the immediate -- one dispatch and no push/pop of k. The
       * results are exactly the unfused handlers' int fast paths; any
       * other operand (or result outside the inline range) leaves the
       * pair to run normally. Bytecode is unchanged: this only reads the
       * next opcode, which the dispatch was about to fetch anyway.
       */
      /* (An if-chain, not a switch: in switch-dispatch builds VM_BREAK is
       * `break`, which would only leave an inner switch.) */
      if (L->EvalTop > 0 && IsInlineInt(EVAL_TOP())) {
        I32 ia = GetInt(EVAL_TOP());
        U8 next = *pc;
        if (next == OP_ADD || next == OP_SUB || next == OP_MUL) {
          I32 r = (next == OP_ADD)   ? MLuaI32Add(ia, val)
                  : (next == OP_SUB) ? MLuaI32Sub(ia, val)
                                     : MLuaI32Mul(ia, val);
          if (r >= MLUA_INLINE_INT_MIN && r <= MLUA_INLINE_INT_MAX) {
            EVAL_TOP() = MakeInt(r);
            pc++;
            VM_BREAK;
          }
        }
#if MLUA_VM_INT_DIVMOD_FASTPATH
        /* k != 0 keeps division by zero in MLuaArith; k == -1 dodges the
         * INT_MIN % -1 trap (MLuaArith answers it) */
        else if (next == OP_MOD && val != 0 && val != -1) {
          EVAL_TOP() = MakeInt(IntMod(L, ia, val));
          pc++;
          VM_BREAK;
        }
#endif
        else if (next >= OP_JMPF_EQ && next <= OP_JMPF_LE) {
          I8 offset = (I8)pc[1];
          Bool res = (next == OP_JMPF_EQ)    ? (ia == val)
                     : (next == OP_JMPF_NEQ) ? (ia != val)
                     : (next == OP_JMPF_LT)  ? (ia < val)
                                             : (ia <= val);
          L->EvalTop--;
          pc += 2;
          if (!res) {
            pc += offset;
          }
          VM_BREAK;
        }
      }
#endif
      STACK_PUSH(MakeInt(val));
      VM_BREAK;
    }

    VM_CASE(OP_LOADK):
      sopnd = READ_BYTE();
      goto L_LoadKBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(LOADK, 16, MLUA_SOP_LOADK):
      sopnd = (U8)(op - MLUA_SOP_LOADK);
    L_LoadKBody: {
      U8 k = sopnd;
      if (k < proto->ConstantsSize) {
        STACK_PUSH(consts[k]);
      } else {
        STACK_PUSH(MLUA_NIL);
      }
      VM_BREAK;
    }

    VM_CASE(OP_LOADKX): {
      /* Far constant: the index's high byte was pushed by a LOADINT
       * (verified static), the low byte is the operand */
      Size k = (Size)GetInt(STACK_POP()) * 256 + READ_BYTE();
      STACK_PUSH(k < proto->ConstantsSize ? consts[k] : MLUA_NIL);
      VM_BREAK;
    }

    VM_CASE(OP_GETLOCAL): {
      U8 slot = READ_BYTE();
      MLuaValue val = LOCAL_GET(slot);
      STACK_PUSH(val);
      VM_BREAK;
    }

    VM_SCASE(GETLOCAL, 16, MLUA_SOP_GETLOCAL): {
      MLuaValue val = LOCAL_GET(op - MLUA_SOP_GETLOCAL);
      STACK_PUSH(val);
      VM_BREAK;
    }

    VM_SCASE(GETLOCAL_CLEAR, 4, MLUA_SOP_GETLOCAL_CLEAR): {
      U8 slot = (U8)(op - MLUA_SOP_GETLOCAL_CLEAR);
      MLuaValue val = LOCAL_GET(slot);
      LOCAL_SET(slot, MLUA_NIL);
      STACK_PUSH(val);
      VM_BREAK;
    }

    VM_SCASE(SETLOCAL, 16, MLUA_SOP_SETLOCAL): {
      MLuaValue val = STACK_POP();
      LOCAL_SET(op - MLUA_SOP_SETLOCAL, val);
      VM_BREAK;
    }

    VM_SCASE(CLEARLOCAL, 8, MLUA_SOP_CLEARLOCAL):
      LOCAL_SET(op - MLUA_SOP_CLEARLOCAL, MLUA_NIL);
      VM_BREAK;

    VM_CASE(OP_GETLOCAL_CLEAR): {
      U8 slot = READ_BYTE();
      MLuaValue val = LOCAL_GET(slot);
      LOCAL_SET(slot, MLUA_NIL);
      STACK_PUSH(val);
      VM_BREAK;
    }

    VM_CASE(OP_SETLOCAL): {
      U8 slot = READ_BYTE();
      MLuaValue val = STACK_POP();
      LOCAL_SET(slot, val);
      VM_BREAK;
    }

    VM_CASE(OP_CLEARLOCAL): {
      U8 slot = READ_BYTE();
      LOCAL_SET(slot, MLUA_NIL);
      VM_BREAK;
    }

#if MLUA_VM_FUSED_LOCALS_OPS
    VM_CASE(OP_GETLOCAL2): {
      /* Parser-fused pair of adjacent local reads (slots nibble-packed) */
      U8 slots = READ_BYTE();
      STACK_PUSH(LOCAL_GET(slots >> 4));
      STACK_PUSH(LOCAL_GET(slots & 0x0F));
      VM_BREAK;
    }

    VM_CASE(OP_ADD_SET): {
      /* Parser-fused ADD;SETLOCAL tail (accumulator assignments). Same
       * fast paths as OP_ADD; the result lands in a local, not the
       * stack. */
      U8 slot = READ_BYTE();
      MLuaValue b = STACK_POP();
      MLuaValue a = STACK_POP();
      MLuaValue result;
      if (MLuaBothInlineInt(a, b)) {
        I32 r = MLuaI32Add(GetInt(a), GetInt(b));
        if (r >= MLUA_INLINE_INT_MIN && r <= MLUA_INLINE_INT_MAX) {
          LOCAL_SET(slot, MakeInt(r));
          VM_BREAK;
        }
      }
#if MLUA_PTR_SIZE == 8
      if (IsDouble(a) && IsDouble(b)) {
        double r = GetDouble(a) + GetDouble(b);
        I32 i;
        if (MLuaDoubleToI32Exact(r, &i)) {
          LOCAL_SET(slot, MakeInt(i));
        } else {
          LOCAL_SET(slot, MakeDouble(r));
        }
        VM_BREAK;
      }
#endif
      result = MLuaArith(L, OP_ADD, a, b);
      VM_CHECK_NIL(result); /* Type error in arithmetic */
      LOCAL_SET(slot, result);
      VM_BREAK;
    }
#endif /* MLUA_VM_FUSED_LOCALS_OPS */

    VM_CASE(OP_GETGLOBAL): {
      /* Stack-based: pops key, pushes _G[key] */
      MLuaValue key = STACK_POP();
      MLuaValue val = MLuaTableGet(L, L->Globals, key);
      MLuaDebugPrint("OP_GETGLOBAL val_type=%llx\n", (unsigned long long)val);
      STACK_PUSH(val);
      VM_BREAK;
    }

    VM_CASE(OP_SETGLOBAL): {
      /* Stack-based: pops key and val, sets _G[key]=val */
      MLuaValue val = STACK_POP();
      MLuaValue key = STACK_POP();
      L->ErrorMsg = NULL;
      if (!MLuaTableSet(L, L->Globals, key, val)) {
        VM_FAIL(L, MLUA_ERR_RUNTIME,
                L->ErrorMsg ? L->ErrorMsg : MLUA_E(46, "table operation failed"));
      }
      VM_BREAK;
    }

    VM_CASE(OP_GETGLOBAL_K):
      sopnd = READ_BYTE();
      goto L_GetGlobalKBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(GETGLOBAL_K, 8, MLUA_SOP_GETGLOBAL_K):
      sopnd = (U8)(op - MLUA_SOP_GETGLOBAL_K);
    L_GetGlobalKBody: {
      /* Fused LOADK B; GETGLOBAL */
      U8 k = sopnd;
      MLuaValue val = MLuaTableGetField(L, L->Globals, consts[k]);
      STACK_PUSH(val);
      VM_BREAK;
    }

    VM_CASE(OP_SETGLOBAL_K): {
      /* Fused LOADK B; SWAP; SETGLOBAL */
      U8 k = READ_BYTE();
      MLuaValue val = STACK_POP();
      L->ErrorMsg = NULL;
      if (!MLuaTableSetField(L, L->Globals, consts[k], val)) {
        VM_FAIL(L, MLUA_ERR_RUNTIME,
                L->ErrorMsg ? L->ErrorMsg : MLUA_E(46, "table operation failed"));
      }
      VM_BREAK;
    }

    VM_CASE(OP_POP): {
      U8 count = READ_BYTE();
      L->EvalTop -= count;
      VM_BREAK;
    }

    VM_CASE(OP_DUP): {
      /* Duplicate top of stack */
      MLuaValue val = STACK_TOP();
      STACK_PUSH(val);
      VM_BREAK;
    }

    VM_CASE(OP_SWAP): {
      /* Swap top two values */
      MLuaValue a = STACK_POP();
      MLuaValue b = STACK_POP();
      STACK_PUSH(a);
      STACK_PUSH(b);
      VM_BREAK;
    }

    VM_CASE(OP_NEWTABLE): {
      MLuaValue t = MLuaTableNew(L);
      if (IsNil(t)) {
        VM_FAIL(L, MLUA_ERRMEM, MLUA_E(4, "out of memory"));
      }
      STACK_PUSH(t);
      VM_BREAK;
    }

    VM_CASE(OP_GETTABLE): {
      MLuaValue key = STACK_POP();
      MLuaValue tbl = STACK_POP();
      MLuaValue result;
      VM_TRY(MLuaTableGetSafe(L, tbl, key, &result));
      STACK_PUSH(result);
      VM_BREAK;
    }

    VM_CASE(OP_SETTABLE): {
      MLuaValue val = STACK_POP();
      MLuaValue key = STACK_POP();
      MLuaValue tbl = STACK_TOP();
      VM_TRY(MLuaTableSetSafe(L, tbl, key, val));
      VM_BREAK;
    }

    VM_CASE(OP_APPEND): {
      MLuaValue val = STACK_POP();
      MLuaValue tbl = STACK_TOP();
      L->ErrorMsg = NULL;
      if (!MLuaTableAppend(L, tbl, val)) {
        VM_FAIL(L, MLUA_ERR_RUNTIME,
                L->ErrorMsg ? L->ErrorMsg : MLUA_E(46, "table operation failed"));
      }
      VM_BREAK;
    }

    VM_CASE(OP_GETTABLE_LL): {
      /* Fused GETLOCAL t; GETLOCAL k; GETTABLE. Operand: (t << 4) | k. */
      U8 slots = READ_BYTE();
      MLuaValue tbl = LOCAL_GET(slots >> 4);
      MLuaValue key = LOCAL_GET(slots & 0x0F);
      MLuaValue result;
      if (TryArrayGetFast(L, tbl, key, &result)) {
        STACK_PUSH(result);
        VM_BREAK;
      }
      VM_TRY(MLuaTableGetSafe(L, tbl, key, &result));
      STACK_PUSH(result);
      VM_BREAK;
    }

    VM_CASE(OP_SETTABLE_LL): {
      /* Fused GETLOCAL t; GETLOCAL k; <value>; SETTABLE; POP 1: pops only
       * the value, the table never crosses the stack. */
      U8 slots = READ_BYTE();
      MLuaValue val = STACK_POP();
      MLuaValue tbl = LOCAL_GET(slots >> 4);
      MLuaValue key = LOCAL_GET(slots & 0x0F);
      if (TryArraySetFast(tbl, key, val)) {
        VM_BREAK;
      }
      VM_TRY(MLuaTableSetSafe(L, tbl, key, val));
      VM_BREAK;
    }

    VM_CASE(OP_SETTABLE_POP): {
      /* SETTABLE that also drops the table (fuses the trailing POP 1) */
      MLuaValue val = STACK_POP();
      MLuaValue key = STACK_POP();
      MLuaValue tbl = STACK_POP();
      VM_TRY(MLuaTableSetSafe(L, tbl, key, val));
      VM_BREAK;
    }

    VM_CASE(OP_GETFIELD_K):
      sopnd = READ_BYTE();
      goto L_GetFieldKBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(GETFIELD_K, 16, MLUA_SOP_GETFIELD_K):
      sopnd = (U8)(op - MLUA_SOP_GETFIELD_K);
    L_GetFieldKBody: {
      /* Fused LOADK B; GETTABLE */
      U8 k = sopnd;
      MLuaValue tbl = STACK_POP();
      MLuaValue result;
      VM_TRY(MLuaTableGetSafe(L, tbl, consts[k], &result));
      STACK_PUSH(result);
      VM_BREAK;
    }

    VM_CASE(OP_SETFIELD_K):
      sopnd = READ_BYTE();
      goto L_SetFieldKBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(SETFIELD_K, 4, MLUA_SOP_SETFIELD_K):
      sopnd = (U8)(op - MLUA_SOP_SETFIELD_K);
    L_SetFieldKBody: {
      /* Fused LOADK B; SWAP; SETTABLE (keeps the table: constructors) */
      U8 k = sopnd;
      MLuaValue val = STACK_POP();
      MLuaValue tbl = STACK_TOP();
      VM_TRY(MLuaTableSetSafe(L, tbl, consts[k], val));
      VM_BREAK;
    }

    VM_CASE(OP_SETFIELD_K_POP): {
      /* Fused LOADK B; SWAP; SETTABLE_POP (statement store: drops it) */
      U8 k = READ_BYTE();
      MLuaValue val = STACK_POP();
      MLuaValue tbl = STACK_POP();
      VM_TRY(MLuaTableSetSafe(L, tbl, consts[k], val));
      VM_BREAK;
    }

    VM_CASE(OP_SELF_K): {
      /* Fused DUP; LOADK B; GETTABLE; SWAP: [t] -> [method, t] */
      U8 k = READ_BYTE();
      MLuaValue tbl = STACK_POP();
      MLuaValue method;
      VM_TRY(MLuaTableGetSafe(L, tbl, consts[k], &method));
      STACK_PUSH(method);
      STACK_PUSH(tbl);
      VM_BREAK;
    }

    VM_CASE(OP_NOT): {
      MLuaValue v = STACK_POP();
      STACK_PUSH(IsTruthy(v) ? MLUA_FALSE : MLUA_TRUE);
      VM_BREAK;
    }

    VM_CASE(OP_EQ):
    VM_CASE(OP_NEQ):
    VM_CASE(OP_LT):
    VM_CASE(OP_LE): {
      MLuaValue b = STACK_POP();
      MLuaValue a = STACK_POP();
      Bool res;
      /* Inline int-int fast path, mirroring MLuaCompare's integer branch
       * exactly (same idiom as the arithmetic fast path above). */
      if (MLuaBothInlineInt(a, b)) {
        I32 ia = GetInt(a);
        I32 ib = GetInt(b);
        res = (op == OP_EQ)    ? (ia == ib)
              : (op == OP_NEQ) ? (ia != ib)
              : (op == OP_LT)  ? (ia < ib)
                               : (ia <= ib);
      } else {
        res = MLuaCompare(L, (MLuaOpCode)op, a, b);
      }
      STACK_PUSH(res ? MLUA_TRUE : MLUA_FALSE);
      VM_BREAK;
    }

    VM_CASE(OP_ADD):
    VM_CASE(OP_SUB):
    VM_CASE(OP_MUL): {
      MLuaValue b = STACK_POP();
      MLuaValue a = STACK_POP();
      MLuaValue result;
      /*
       * Fast path: two inline ints whose result stays inline. The
       * expressions match MLuaArith's integer path exactly; a result
       * outside the inline range falls through so the generic path does
       * the boxing (the range test folds to always-true on the 64-bit
       * representation, where every I32 is inline).
       */
      if (MLuaBothInlineInt(a, b)) {
        I32 ia = GetInt(a);
        I32 ib = GetInt(b);
        I32 r = (op == OP_ADD)   ? MLuaI32Add(ia, ib)
                : (op == OP_SUB) ? MLuaI32Sub(ia, ib)
                                 : MLuaI32Mul(ia, ib);
        if (r >= MLUA_INLINE_INT_MIN && r <= MLUA_INLINE_INT_MAX) {
          STACK_PUSH(MakeInt(r));
          VM_BREAK;
        }
      }
#if MLUA_PTR_SIZE == 8
      /* Inline double-double fast path (NaN-boxing only: floats live in
       * the value word, so no allocation is possible here). The result is
       * canonicalized exactly like MLuaMakeNumber: an integral value
       * collapses back to an int, preserving 2.5+2.5 == 5 (integer). */
      if (IsDouble(a) && IsDouble(b)) {
        double da = GetDouble(a);
        double db = GetDouble(b);
        double r = (op == OP_ADD)   ? da + db
                   : (op == OP_SUB) ? da - db
                                    : da * db;
        I32 i;
        if (MLuaDoubleToI32Exact(r, &i)) {
          STACK_PUSH(MakeInt(i));
        } else {
          STACK_PUSH(MakeDouble(r));
        }
        VM_BREAK;
      }
#endif
      result = MLuaArith(L, (MLuaOpCode)op, a, b);
      VM_CHECK_NIL(result); /* Type error in arithmetic */
      STACK_PUSH(result);
      VM_BREAK;
    }

    VM_CASE(OP_DIV):
    VM_CASE(OP_MOD):
    VM_CASE(OP_POW): {
      MLuaValue b = STACK_POP();
      MLuaValue a = STACK_POP();
      MLuaValue result;
      /*
       * Inline int-int fast path mirroring the OP_ADD block. Guards:
       * ib == 0 keeps the divide-by-zero semantics centralized in
       * MLuaArith, and MLUA_INT_MIN / -1 falls through (its quotient
       * overflows I32; MLuaArith guards the same pair). MOD's result is
       * always inline (|r| < |ib|); DIV stays here only when it divides
       * evenly (quotient magnitude <= |ia|, inline as well) -- fractional
       * quotients take MLuaArith's float path. POW never enters. The
       * expressions match MLuaArith's integer semantics (C-truncated).
       */
#if MLUA_VM_INT_DIVMOD_FASTPATH
      if (op != OP_POW && MLuaBothInlineInt(a, b)) {
        I32 ia = GetInt(a);
        I32 ib = GetInt(b);
        if (ib != 0 && !(ia == MLUA_INT_MIN && ib == -1)) {
          if (op == OP_MOD) {
            STACK_PUSH(MakeInt(IntMod(L, ia, ib)));
            VM_BREAK;
          }
          if (ia % ib == 0) {
            STACK_PUSH(MakeInt((I32)(ia / ib)));
            VM_BREAK;
          }
        }
      }
#endif
      result = MLuaArith(L, (MLuaOpCode)op, a, b);
      VM_CHECK_NIL(result); /* Type error in arithmetic */
      STACK_PUSH(result);
      VM_BREAK;
    }

    VM_CASE(OP_UNM): {
      MLuaValue a = STACK_POP();
      MLuaValue result = MLuaArith(L, OP_UNM, a, MLUA_NIL);
      VM_CHECK_NIL(result); /* Type error in unary minus */
      STACK_PUSH(result);
      VM_BREAK;
    }

    VM_CASE(OP_LEN): {
      MLuaValue v = STACK_POP();
      MLuaValue len = MLuaLen(L, v);
      VM_CHECK_NIL(len);
      STACK_PUSH(len);
      VM_BREAK;
    }

    VM_CASE(OP_CONCAT): {
      U8 count = READ_BYTE();
      MLuaValue result = MLuaConcat(L, count);
      VM_CHECK_NIL(result);
      L->EvalTop -= count;
      STACK_PUSH(result);
      VM_BREAK;
    }

    VM_CASE(OP_JMP): {
      I8 offset = (I8)READ_BYTE();
      pc += offset;
      VM_BREAK;
    }

    VM_CASE(OP_JMPF): {
      I8 offset = (I8)READ_BYTE();
      MLuaValue v = STACK_POP();
      if (!IsTruthy(v)) {
        pc += offset;
      }
      VM_BREAK;
    }

    VM_CASE(OP_JMPF_EQ):
    VM_CASE(OP_JMPF_NEQ):
    VM_CASE(OP_JMPF_LT):
    VM_CASE(OP_JMPF_LE): {
      /* Fused compare+JMPF: the bool never crosses the stack. Comparison
       * semantics (incl. the no-error mixed-type result) are exactly
       * MLuaCompare's, same as the unfused opcodes. */
      I8 offset = (I8)READ_BYTE();
      MLuaValue b = STACK_POP();
      MLuaValue a = STACK_POP();
      Bool res;
      if (MLuaBothInlineInt(a, b)) {
        /* Inline int-int fast path (see the compare opcodes) */
        I32 ia = GetInt(a);
        I32 ib = GetInt(b);
        res = (op == OP_JMPF_EQ)    ? (ia == ib)
              : (op == OP_JMPF_NEQ) ? (ia != ib)
              : (op == OP_JMPF_LT)  ? (ia < ib)
                                    : (ia <= ib);
      } else {
        MLuaOpCode cmp = (op == OP_JMPF_EQ)    ? OP_EQ
                         : (op == OP_JMPF_NEQ) ? OP_NEQ
                         : (op == OP_JMPF_LT)  ? OP_LT
                                               : OP_LE;
        res = MLuaCompare(L, cmp, a, b);
      }
      if (!res) {
        pc += offset;
      }
      VM_BREAK;
    }

    VM_CASE(OP_JMPT): {
      I8 offset = (I8)READ_BYTE();
      MLuaValue v = STACK_POP();
      if (IsTruthy(v)) {
        pc += offset;
      }
      VM_BREAK;
    }

    VM_CASE(OP_LOOP): {
      U8 offset = READ_BYTE();
      pc -= offset;
      VM_BREAK;
    }

    VM_CASE(OP_JMP_S): {
      /* Long forward jump: signed offset pushed via constant */
      MLuaValue v = STACK_POP();
      pc += GetInt(v);
      VM_BREAK;
    }

    VM_CASE(OP_LOOP_S): {
      /* Long backward jump: unsigned distance pushed via constant */
      MLuaValue v = STACK_POP();
      pc -= GetInt(v);
      VM_BREAK;
    }

    VM_CASE(OP_NLOOP_PREP): {
      /*
       * NLOOP_PREP: Numeric for-loop preparation (SPEC.FORLOOP.md).
       * Format: [OP_NLOOP_PREP] [u8 Base_Index] (2 Bytes)
       * Stack: [Body_Target, Exit_Target, Step, Limit, Start] (5 items, TOS
       * first)
       *
       * 1. Pop 5 values from EvalStack
       * 2. Store: Locals[Base]=Start, [Base+1]=Limit, [Base+2]=Step,
       * [Base+3]=Body_Target
       * 3. If (Step>0 && Start>Limit) || (Step<0 && Start<Limit): Jump to
       * Exit_Target
       * 4. Else: Push Start to EvalStack, fallthrough
       */
      U8 base = READ_BYTE();

      /* Pop values from EvalStack (TOS first, so reverse order) */
      MLuaValue bodyTarget = STACK_POP();
      MLuaValue exitTarget = STACK_POP();
      MLuaValue stepVal = STACK_POP();
      MLuaValue limitVal = STACK_POP();
      MLuaValue startVal = STACK_POP();

      I32 start = MLuaGetIntVal(startVal);
      I32 limit = MLuaGetIntVal(limitVal);
      I32 step = MLuaGetIntVal(stepVal);
      I32 bodyPC = GetInt(bodyTarget);
      I32 exitPC = GetInt(exitTarget);

      /* Store to shadow locals */
      LOCAL_SET(base, startVal);     /* Index */
      LOCAL_SET(base + 1, limitVal); /* Limit */
      LOCAL_SET(base + 2, stepVal);  /* Step */
      (void)bodyPC; /* Body is inline: it starts right here */
#if MLUA_VM_PEEK_FUSION
      /* The compiler's body always opens with SETLOCAL base+4 (assigning
       * the visible loop variable from the pushed index). When it does,
       * every iteration can store the variable directly and enter the body
       * past that instruction; the body pointer records the choice as a
       * negative, -(entry + 1), so NLOOP_STEP tests one sign bit instead
       * of re-reading the code. Any other shape keeps the plain protocol. */
      {
        /* The SETLOCAL may be in its short form (one byte) */
        Size setLen =
            (pc + 1 < proto->Code + proto->CodeSize && pc[0] == OP_SETLOCAL &&
             pc[1] == (U8)(base + 4))
                ? 2
                : (pc[0] == (U8)(MLUA_SOP_SETLOCAL + base + 4) &&
                   base + 4 < 16)
                      ? 1
                      : 0;
        if (setLen) {
          LOCAL_SET(base + 3,
                    MakeInt(-(I32)(pc + setLen - proto->Code) - 1));
          if ((step > 0 && start > limit) || (step < 0 && start < limit)) {
            pc = proto->Code + exitPC;
          } else {
            LOCAL_SET(base + 4, startVal);
            pc += setLen;
          }
          VM_BREAK;
        }
      }
#endif
      LOCAL_SET(
          base + 3,
          MakeInt((I32)(pc - proto->Code))); /* Current PC for body reference */

      /* Pre-loop condition check */
      if ((step > 0 && start > limit) || (step < 0 && start < limit)) {
        /* Loop doesn't run - jump to Exit_Target (absolute address in bytecode)
         */
        pc = proto->Code + exitPC;
      } else {
        /* Loop runs - push Start for user 'i' assignment */
        STACK_PUSH(startVal);
      }
      VM_BREAK;
    }

    VM_CASE(OP_NLOOP_STEP): {
      /*
       * NLOOP_STEP: Numeric for-loop step (SPEC.FORLOOP.md).
       * Format: [OP_NLOOP_STEP] [u8 Base_Index] (2 Bytes)
       * Stack: None (empty)
       *
       * 1. Load Index, Limit, Step from Locals[Base..Base+2]
       * 2. If Index + Step stays within Limit (checked without overflow):
       *    store it to Locals[Base], push it (or assign the loop variable,
       *    see NLOOP_PREP), jump to Body_Target from Locals[Base+3]
       * 3. Else: Fallthrough (loop ends)
       */
      U8 base = READ_BYTE();

      /* Load loop state from shadow locals */
      I32 idx = MLuaGetIntVal(LOCAL_GET(base));
      I32 limit = MLuaGetIntVal(LOCAL_GET(base + 1));
      I32 step = MLuaGetIntVal(LOCAL_GET(base + 2));
      I32 bodyPC = GetInt(LOCAL_GET(base + 3)); /* Stored body target PC */

      /* Continue iff the next index stays within the limit. Tested as
       * "room left >= |step|" in unsigned arithmetic: the index always
       * lies between start and limit, so the room cannot wrap, and the
       * increment is only performed when it cannot overflow -- a loop
       * ending at the int limits terminates (adding first wrapped to the
       * other end and ran forever). A zero step ends after one pass. */
      {
        U32 room = step > 0 ? (U32)limit - (U32)idx : (U32)idx - (U32)limit;
        U32 mag = step > 0 ? (U32)step : (U32)0 - (U32)step;
        if (step != 0 && room >= mag) {
          MLuaValue nv;
          idx = MLuaI32Add(idx, step);
          nv = MLuaMakeInt(L, idx);
          VM_CHECK_NIL(nv); /* 32-bit boxing can hit out-of-memory */
          LOCAL_SET(base, nv);
          if (bodyPC < 0) {
            /* Fused entry (see NLOOP_PREP): assign the loop variable */
            LOCAL_SET(base + 4, nv);
            pc = proto->Code + (-bodyPC - 1);
          } else {
            /* Continue loop - push new index, jump to body */
            STACK_PUSH(nv);
            pc = proto->Code + bodyPC;
          }
        }
      }
      /* Else: loop ends, fallthrough */
      VM_BREAK;
    }

    VM_CASE(OP_GLOOP_CALL): {
      /*
       * GLOOP_CALL: Generic for-loop call prep (SPEC.FORLOOP.md).
       * Format: [OP_GLOOP_CALL] [u8 Base_Index] (2 Bytes)
       * Stack: None -> [Func, State, Control] (pushed for CALL)
       *
       * 1. Push Locals[Base] (Func)
       * 2. Push Locals[Base+1] (State)
       * 3. Push Locals[Base+2] (Control)
       * 4. Fallthrough (followed by OP_CALL)
       */
      U8 base = READ_BYTE();

      /* Push Func, State, Control for iterator call */
      STACK_PUSH(LOCAL_GET(base));     /* Func */
      STACK_PUSH(LOCAL_GET(base + 1)); /* State */
      STACK_PUSH(LOCAL_GET(base + 2)); /* Control */

      /* Fallthrough to OP_CALL - iterator takes 2 args (state, ctrl) */
      VM_BREAK;
    }

    VM_CASE(OP_GLOOP_STEP): {
      /*
       * GLOOP_STEP: Generic for-loop step.
       * Format: [OP_GLOOP_STEP] [u8 Base_Index] (2 Bytes)
       * Stack: the iterator call's results (count = L->LastCallResults).
       * Locals: [Base]=Func, [Base+1]=State, [Base+2]=Control,
       *         [Base+3]=Body_Target, [Base+4]=VarCount (loop var count).
       *
       * 1. Normalize the results to exactly VarCount values (truncate or
       *    nil-pad). Only the iterator's own results are touched — never
       *    enclosing frames' stack (this loop may run inside nested calls).
       * 2. If the first result is nil: drop the results, fallthrough (exit).
       * 3. Else: Control = first result, jump to Body_Target (the body's
       *    SETLOCALs consume the results).
       */
      U8 base = READ_BYTE();
      I32 nvars = GetInt(LOCAL_GET(base + 4));
      Size nres = L->LastCallResults;
      MLuaValue firstResult;

      /* Normalize result count to the loop's variable count */
      while ((I32)nres > nvars && nres > 0) {
        L->EvalTop--;
        nres--;
      }
      while ((I32)nres < nvars) {
        STACK_PUSH(MLUA_NIL);
        nres++;
      }

      firstResult = L->EvalStack[L->EvalTop - (Size)nvars];

      if (IsNil(firstResult)) {
        /* End of iteration - drop exactly the iterator's results */
        L->EvalTop -= (Size)nvars;
        /* Fallthrough (loop ends) */
      } else {
        /* Continue: update control variable, jump to body */
        LOCAL_SET(base + 2, firstResult);
        pc = proto->Code + GetInt(LOCAL_GET(base + 3));
      }
      VM_BREAK;
    }

    VM_CASE(OP_CALL0):
    VM_CASE(OP_CALL1):
      cwant = (U8)(op - OP_CALL0);
      sopnd = READ_BYTE();
      op = OP_CALL;
      goto L_CallBody;

    VM_SCASE(CALL0, 8, MLUA_SOP_CALL0):
      cwant = 0;
      sopnd = (U8)(op - MLUA_SOP_CALL0);
      op = OP_CALL;
      goto L_CallBody;

    VM_SCASE(CALL1, 7, MLUA_SOP_CALL1):
      cwant = 1;
      sopnd = (U8)(op - MLUA_SOP_CALL1);
      op = OP_CALL;
      goto L_CallBody;

    VM_CASE(OP_CALL):
    VM_CASE(OP_CALLM):
    VM_CASE(OP_TAILCALL):
      cwant = MLUA_WANT_ALL;
      sopnd = READ_BYTE();
      goto L_CallBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(CALL, 8, MLUA_SOP_CALL):
      cwant = MLUA_WANT_ALL;
      sopnd = (U8)(op - MLUA_SOP_CALL);
      op = OP_CALL;
    L_CallBody: {
      /*
       * Function call. Stack: [..., func, arg1 .. argN].
       * OP_CALL:     N = operand.
       * OP_CALLM:    N = operand fixed args + the last call's results
       *              (supports f(g()) and f(...) passing everything).
       * OP_TAILCALL: like OP_CALL but the current frame is replaced, so
       *              tail-recursive Lua code runs in constant frame space.
       */
      U8 operand = sopnd;
      Size nargs_call = (op == OP_CALLM)
                            ? (Size)operand + L->LastCallResults
                            : (Size)operand;
      Size funcPos = L->EvalTop - nargs_call - 1;
      MLuaValue func = L->EvalStack[funcPos];

      if (IsLightFunc(func)) {
        /* Light C function: give it a fresh Args window */
        Size funcIdx = GetLightFuncIdx(func);
        if (funcIdx >= L->LightFuncCount || !L->LightFuncs) {
          VM_FAIL(L, MLUA_ERR_RUNTIME, MLUA_E(95, "attempt to call an invalid function"));
        }

        {
          MLuaCFunction cfunc = (MLuaCFunction)L->LightFuncs[funcIdx];
          Size win = L->ArgsTop;
          Bool savedInC;
          int results;
          Size i;

          if (win + nargs_call > L->ArgsSize &&
              !MLuaGrowStack(L, MLUA_STACK_ARGS, win + nargs_call)) {
            VM_FAIL(L, MLUA_ERR_RUNTIME, STACK_FAIL_MSG(L, MLUA_E(104, "argument stack overflow")));
          }
          for (i = 0; i < nargs_call; i++) {
            L->Args[win + i] = L->EvalStack[funcPos + 1 + i];
          }
          L->EvalTop = funcPos;
          L->ArgsBase = win;
          L->ArgsCount = nargs_call;
          L->ArgsTop = win + nargs_call;

          U32 movesBefore = L->MoveEpoch;

          L->Frames[L->FrameTop - 1].PC = (Size)(pc - proto->Code);
          savedInC = L->InCCall;
          L->InCCall = TRUE;
          results = cfunc(L);
          L->InCCall = savedInC;

          /* Yield requested (only coroutine.yield sets this): save the
           * resume point and suspend. The yield args stay reserved in
           * their Args window for the resumer to collect. */
          if (L->YieldFlag) {
            L->YieldFlag = FALSE;
            L->CurrentThread->ResumeWant = cwant; /* see MLuaThreadResume */
            L->Frames[L->FrameTop - 1].PC = (Size)(pc - proto->Code);
            {
              MLuaFrame *cf = &L->Frames[L->FrameTop - 1];
              L->ArgsBase = cf->ArgsBase;
              L->ArgsCount = cf->ArgsCount;
            }
            return MLUA_YIELD;
          }

          /* The C function may have called back into Lua and triggered a
           * compacting GC (moving proto/cl) or grown this coroutine's
           * stacks (moving locals); nested calls restore the register
           * fields on their way out. Re-derive the raw pointers only when
           * something actually moved. */
          if (L->MoveEpoch != movesBefore) {
            RELOAD_FRAME();
          }

          /* Release the C call's window, restore this frame's */
          L->ArgsTop = win;
          {
            MLuaFrame *cf = &L->Frames[L->FrameTop - 1];
            L->ArgsBase = cf->ArgsBase;
            L->ArgsCount = cf->ArgsCount;
          }

          if (results < 0) {
            /* C function signaled error - L->ErrorMsg should be set */
            VM_TRY(MLUA_ERRRUN);
          }
          if (L->EvalTop - funcPos < (Size)results) {
            VM_FAIL(L, MLUA_ERR_RUNTIME, MLUA_E(94, "stack overflow"));
          }
          if (results == 0) {
            STACK_PUSH(MLUA_NIL);
          }
          L->LastCallResults = (results == 0) ? 1 : (Size)results;

          /* A tail call to a C function is call + immediate return */
          if (op == OP_TAILCALL) {
            goto do_return;
          }
          if (cwant != MLUA_WANT_ALL) {
            /* CALL0/CALL1: there is always at least one result */
            L->EvalTop = funcPos + cwant;
            L->LastCallResults = cwant;
          }
#if MLUA_VM_PEEK_FUSION
          else {
            PEEK_ADJUST();
          }
#endif
        }
        VM_BREAK;
      }

      if (!IsPtr(func) ||
          MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(func)) != OBJTYPE_FUNCTION ||
          !MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto) {
        VM_FAIL(L, MLUA_ERR_RUNTIME,
                IsNil(func) ? MLUA_E(114, "attempt to call a nil value")
                            : MLUA_E(115, "attempt to call a non-function value"));
      }

      /* Lua closure: push (or replace, for tail calls) a frame and keep
       * dispatching — no C recursion. */
      if (op == OP_TAILCALL && L->FrameTop > baseFrame) {
        /* Replace the current frame: free its locals/window and slide the
         * func+args down to where our results were expected. */
        MLuaFrame dying = L->Frames[L->FrameTop - 1];
        Size span = nargs_call + 1;
        Size i;

        if (L->OpenUpvalues &&
            L->OpenUpvalues->Location >= &L->EvalStack[dying.LocalsBase]) {
          MLuaCloseUpvalues(L, &L->EvalStack[dying.LocalsBase]);
        }
        L->FrameTop--;
        L->ArgsTop = dying.ArgsBase;

        if (funcPos != (Size)dying.LocalsBase - 1) {
          for (i = 0; i < span; i++) {
            L->EvalStack[dying.LocalsBase - 1 + i] = L->EvalStack[funcPos + i];
          }
        }
        L->EvalTop = dying.LocalsBase - 1 + span;
        funcPos = dying.LocalsBase - 1;
        cwant = dying.Want; /* the replacement returns to the same caller */
      } else {
        /* Save the return point in the calling frame */
        L->Frames[L->FrameTop - 1].PC = (Size)(pc - proto->Code);
      }

      {
        MLuaStatus st = PushFrame(L, funcPos, nargs_call, cwant);
        if (st != MLUA_OK) {
          VM_TRY(st);
        }
      }
      RELOAD_FRAME_HOT();
      VM_BREAK;
    }

    VM_CASE(OP_CLOSURE):
    VM_CASE(OP_CLOSURE_S): {
      /* Create closure from nested proto and capture its upvalues */
      Size protoIdx;
      MLuaProto *childProto;
      MLuaClosure *newCl;
      Size u;

      if (op == OP_CLOSURE) {
        protoIdx = READ_BYTE();
      } else {
        /* Stack variant: index was pushed by preceding instructions */
        MLuaValue idxVal = STACK_POP();
        protoIdx = (Size)GetInt(idxVal);
      }

      if (protoIdx >= proto->ProtosSize) {
        VM_FAIL(L, MLUA_ERR_RUNTIME, MLUA_E(105, "invalid function prototype index"));
      }

      childProto = proto->Protos[protoIdx];
      newCl = MLuaClosureNew(L, childProto, childProto->UpvaluesSize);
      if (!newCl) {
        VM_FAIL(L, MLUA_ERRMEM, MLUA_E(4, "out of memory"));
      }

      /* Root the closure on the EvalStack BEFORE capturing: creating an
       * upvalue allocates and may trigger a compacting collection. */
      STACK_PUSH(MakePtr(newCl));

      for (u = 0; u < childProto->UpvaluesSize; u++) {
        MLuaUpvalDesc d = childProto->Upvalues[u];
        MLuaUpvalue *uv;

        if (d.InStack) {
          /* Capture a local of THIS frame (open upvalue into Locals) */
          uv = MLuaFindUpvalue(L, &L->EvalStack[L->LocalsBase + d.Index]);
          if (!uv) {
            VM_FAIL(L, MLUA_ERRMEM, MLUA_E(4, "out of memory"));
          }
          /* Reload: the allocation above may have moved the closure */
          newCl = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(EVAL_TOP()));
          childProto = newCl->Proto;
        } else {
          /* Share an upvalue of the currently-executing closure */
          if (!cl || d.Index >= proto->UpvaluesSize) {
            VM_FAIL(L, MLUA_ERR_RUNTIME, MLUA_E(106, "invalid upvalue reference"));
          }
          uv = MLUA_CLOSURE_UPVALS(cl)[d.Index];
        }

        MLUA_CLOSURE_UPVALS(newCl)[u] = uv;
      }
      VM_BREAK;
    }

    VM_CASE(OP_GETUPVAL):
      sopnd = READ_BYTE();
      goto L_GetUpvalBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(GETUPVAL, 8, MLUA_SOP_GETUPVAL):
      sopnd = (U8)(op - MLUA_SOP_GETUPVAL);
    L_GetUpvalBody: {
      U8 idx = sopnd;
      MLuaUpvalue *uv;
      if (!cl || idx >= proto->UpvaluesSize ||
          !(uv = MLUA_CLOSURE_UPVALS(cl)[idx])) {
        VM_FAIL(L, MLUA_ERR_RUNTIME, MLUA_E(107, "invalid upvalue"));
      }
      STACK_PUSH(*uv->Location);
      VM_BREAK;
    }

    VM_CASE(OP_SETUPVAL): {
      U8 idx = READ_BYTE();
      MLuaValue val = STACK_POP();
      MLuaUpvalue *uv;
      if (!cl || idx >= proto->UpvaluesSize ||
          !(uv = MLUA_CLOSURE_UPVALS(cl)[idx])) {
        VM_FAIL(L, MLUA_ERR_RUNTIME, MLUA_E(107, "invalid upvalue"));
      }
      *uv->Location = val;
      VM_BREAK;
    }

    VM_CASE(OP_CLOSE): {
      U8 base = READ_BYTE();
      if (L->OpenUpvalues) {
        MLuaCloseUpvalues(L, &L->EvalStack[L->LocalsBase + base]);
      }
      VM_BREAK;
    }

    VM_CASE(OP_VARARG): {
      /*
       * Push varargs from this frame's Args window.
       * Varargs are Args[ArgsBase + NumParams .. ArgsBase + ArgsCount).
       * want > 0: push exactly that many (nil-padded).
       * want == 0: push ALL varargs and set LastCallResults, so the
       *            multi-result machinery (ADJUST/CALLM/APPENDM) applies.
       */
      U8 want = READ_BYTE();
      const MLuaFrame *vf = &L->Frames[L->FrameTop - 1]; /* its own window */
      int varargCount = (int)vf->ArgsCount - (int)proto->NumParams;
      Size varargStart = vf->ArgsBase + proto->NumParams;
      Size i;

      if (varargCount < 0) {
        varargCount = 0;
      }
      /* The vararg count is dynamic, so the callee's static MaxStackSize
       * cannot cover these pushes: reserve them explicitly. */
      {
        Size n = want ? (Size)want : (Size)varargCount;
        if (n > L->EvalStackSize - L->EvalTop) {
          if (!MLuaGrowStack(L, MLUA_STACK_EVAL, L->EvalTop + n)) {
            VM_FAIL(L, MLUA_ERR_RUNTIME, STACK_FAIL_MSG(L, MLUA_E(94, "stack overflow")));
          }
          locals = L->EvalStack + L->LocalsBase; /* the stack moved */
        }
      }

      if (want == 0) {
        for (i = 0; i < (Size)varargCount; i++) {
          STACK_PUSH(L->Args[varargStart + i]);
        }
        L->LastCallResults = (Size)varargCount;
      } else {
        for (i = 0; i < want; i++) {
          if ((int)i < varargCount) {
            STACK_PUSH(L->Args[varargStart + i]);
          } else {
            STACK_PUSH(MLUA_NIL);
          }
        }
      }
      VM_BREAK;
    }

    VM_CASE(OP_ADJUST):
      sopnd = READ_BYTE();
      goto L_AdjustBody;

    /* the short form (the common one) falls through: no jump */
    VM_SCASE(ADJUST, 4, MLUA_SOP_ADJUST):
      sopnd = (U8)(op - MLUA_SOP_ADJUST);
    L_AdjustBody: {
      /* Normalize the last call's results to exactly 'want' values */
      U8 want = sopnd;
      ADJUST_RESULTS(want);
      VM_BREAK;
    }

    VM_CASE(OP_APPENDM): {
      /* Append the last call's results to the table beneath them */
      Size n = L->LastCallResults;
      MLuaValue tbl = L->EvalStack[L->EvalTop - n - 1];
      Size i;

      L->ErrorMsg = NULL;
      for (i = 0; i < n; i++) {
        if (!MLuaTableAppend(L, tbl, L->EvalStack[L->EvalTop - n + i])) {
          VM_FAIL(L, MLUA_ERR_RUNTIME,
                  L->ErrorMsg ? L->ErrorMsg : MLUA_E(46, "table operation failed"));
        }
      }
      L->EvalTop -= n;
      VM_BREAK;
    }

    VM_CASE(OP_RET):
    VM_CASE(OP_RET0):
    VM_CASE(OP_RET1): {
      U8 nret;

      if (op == OP_RET) {
        nret = READ_BYTE();
      } else {
        nret = (op == OP_RET1) ? 1 : 0;
      }

      /*
       * Return values are already on the EvalStack above this frame's
       * EvalBase. If nothing was returned, push nil (Lua convention:
       * every call yields at least one value).
       */
      if (nret == 0) {
        STACK_PUSH(MLUA_NIL);
      }

    do_return : {
      /* The results are the whole operand stack above the frame's locals;
       * after the frame's upvalues close they move down to its function
       * slot, where the caller expects them. */
      MLuaFrame *f = &L->Frames[L->FrameTop - 1];
      Size dst = f->LocalsBase - 1;
      Size src = f->LocalsBase + proto->NumLocals;
      Size n = L->EvalTop - src;
      U8 want = f->Want;

      PopFrame(L);
      {
        MLuaValue *st = L->EvalStack;
        if (n == 1) {
          st[dst] = st[src]; /* the common single result */
        } else {
          Size k;
          for (k = 0; k < n; k++) {
            st[dst + k] = st[src + k];
          }
        }
      }
      if (want != MLUA_WANT_ALL) {
        n = want; /* CALL0/CALL1 caller: n >= 1 >= want, so truncate */
      }
      L->EvalTop = dst + n;
      L->LastCallResults = n;

      if (L->FrameTop == baseFrame) {
        /* This RunVM invocation's work is done; the C caller restores
         * its own register snapshot. */
        return MLUA_OK;
      }

      RELOAD_FRAME_HOT();
#if MLUA_VM_PEEK_FUSION
      /* A plain CALL followed by ADJUST (CALL0/CALL1 could not be fused,
       * e.g. the ADJUST is a jump target, or wants 2+): normalize here
       * and skip its dispatch */
      if (want == MLUA_WANT_ALL) {
        PEEK_ADJUST();
      }
#endif
      VM_BREAK;
    }
    }

    /* Last on purpose: placing new handlers among the hot ones shifted
     * the dispatch loop's layout enough to cost unrelated workloads ~5% */
    VM_CASE(OP_INTRINSIC): {
      /* [f, args] -> one value: inline, or the very CALL1 it stands for
       * (the verifier guarantees the index and the stack shape) */
      U8 id = READ_BYTE();
      U8 n = MLuaIntrinsics[id].Arity;
      if (IntrinsicFast(id, &L->EvalStack[L->EvalTop - n])) {
        L->EvalTop -= n;
        VM_BREAK;
      }
      cwant = 1;
      sopnd = n;
      op = OP_CALL;
      goto L_CallBody;
    }

    VM_CASE_DEFAULT:
      VM_FAIL(L, MLUA_ERRRUN, MLUA_E(108, "unknown opcode"));
    }
  }
}

/* ==========================================================================
 */
/* High-Level API */
/* ==========================================================================
 */

static Bool ValidateNativeCounts(MLuaState *L, int nargs, int nresults) {
  if (nargs < 0) {
    L->ErrorMsg = MLUA_E(91, "negative argument count");
    return FALSE;
  }
  if (nresults < MLUA_MULTRET) {
    L->ErrorMsg = MLUA_E(92, "invalid result count");
    return FALSE;
  }
  return TRUE;
}

static Bool ValidateNativeCall(MLuaState *L, int nargs, int nresults,
                               Size *funcPos) {
  Size need;
  if (!ValidateNativeCounts(L, nargs, nresults)) {
    return FALSE;
  }
  if (!MLuaSizeAdd((Size)nargs, 1, &need) || L->EvalTop < need) {
    L->ErrorMsg = MLUA_E(93, "not enough values on the stack");
    return FALSE;
  }
  *funcPos = L->EvalTop - need;
  return TRUE;
}

MLuaStatus MLuaCall(MLuaState *L, int nargs, int nresults) {
  MLuaValue func;
  Size funcPos;

  if (!ValidateNativeCall(L, nargs, nresults, &funcPos)) {
    return MLUA_ERRRUN;
  }

  func = L->EvalStack[funcPos];

  if (IsLightFunc(func)) {
    /* Light C function called from the C boundary */
    Size funcIdx = GetLightFuncIdx(func);
    if (funcIdx < L->LightFuncCount && L->LightFuncs) {
      MLuaCFunction cfunc = (MLuaCFunction)L->LightFuncs[funcIdx];
      Size win = L->ArgsTop;
      Size savedArgsBase = L->ArgsBase;
      Size savedArgsCount = L->ArgsCount;
      Size argEnd;
      Bool savedInC = L->InCCall;
      int results;
      int i;

      L->ErrorMsg = NULL;
      if (!MLuaSizeAdd(win, (Size)nargs, &argEnd) ||
          (argEnd > L->ArgsSize &&
           !MLuaGrowStack(L, MLUA_STACK_ARGS, argEnd))) {
        L->ErrorMsg = STACK_FAIL_MSG(L, MLUA_E(104, "argument stack overflow"));
        return MLUA_ERRRUN;
      }
      for (i = 0; i < nargs; i++) {
        L->Args[win + (Size)i] = L->EvalStack[funcPos + 1 + (Size)i];
      }
      L->EvalTop = funcPos;
      L->ArgsBase = win;
      L->ArgsCount = (Size)nargs;
      L->ArgsTop = argEnd;

      L->InCCall = TRUE;
      results = cfunc(L);
      L->InCCall = savedInC;

      L->ArgsTop = win;
      L->ArgsBase = savedArgsBase;
      L->ArgsCount = savedArgsCount;

      if (results < 0) {
        return MLUA_ERRRUN; /* ErrorMsg set by the C function */
      }
      if (L->EvalTop < funcPos ||
          (Size)results > L->EvalTop - funcPos) {
        L->ErrorMsg = MLUA_E(94, "stack overflow");
        return MLUA_ERRRUN;
      }
      if (results == 0) {
        MLuaPush(L, MLUA_NIL);
      }
      L->LastCallResults = (results == 0) ? 1 : (Size)results;
      return MLUA_OK;
    }
    L->ErrorMsg = MLUA_E(95, "attempt to call an invalid function");
    return MLUA_ERRRUN;
  }

  if (IsPtr(func) &&
      MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(func)) == OBJTYPE_FUNCTION &&
      MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func))->Proto) {
    /* Lua closure: enter the frame machine. This is the C boundary —
     * yields cannot cross it. */
    Size savedLocalsBase = L->LocalsBase;
    Size savedArgsBase = L->ArgsBase;
    Size savedArgsCount = L->ArgsCount;
    Bool savedInC = L->InCCall;
    Size evalBase = funcPos;
    MLuaStatus st;

    if (L->CCallDepth >= MLUA_MAX_CCALLS) {
      L->ErrorMsg = MLUA_E(55, "C stack overflow");
      return MLUA_ERRRUN;
    }
    L->InCCall = FALSE; /* Lua code is running, not C */
    L->CCallDepth++;

    st = PushFrame(L, funcPos, (Size)nargs, MLUA_WANT_ALL);
    if (st == MLUA_OK) {
      st = RunVM(L, L->FrameTop - 1);
    }

    L->CCallDepth--;
    L->InCCall = savedInC;

    if (st == MLUA_OK) {
      L->LastCallResults = L->EvalTop - evalBase;
    }

    /* On MLUA_YIELD the frames stay suspended (the thread context snapshot
     * picks them up); the register restore below is still correct because
     * RunVM reloads them from the frame on resume. */
    L->LocalsBase = savedLocalsBase;
    L->ArgsBase = savedArgsBase;
    L->ArgsCount = savedArgsCount;

    return st;
  }

  L->ErrorMsg = IsNil(func) ? MLUA_E(114, "attempt to call a nil value")
                            : MLUA_E(115, "attempt to call a non-function value");
  return MLUA_ERRRUN;
}

/*
 * Re-enter the dispatch loop for a suspended thread context whose frames
 * are already in place (resume-after-yield). Runs until frame 0 returns.
 */
MLuaStatus MLuaRunSuspended(MLuaState *L) {
  if (L->FrameTop == 0) {
    L->ErrorMsg = MLUA_E(96, "no suspended frames to resume");
    return MLUA_ERRRUN;
  }
  return RunVM(L, 0);
}

/*
 * Legacy execution entry: run a closure with nargs arguments pre-loaded in
 * the current Args window (Args[ArgsBase..ArgsBase+nargs)). Kept for the
 * embedding API and internal tests; new code should push func+args on the
 * EvalStack and use MLuaCall.
 */
MLuaStatus MLuaExecute(MLuaState *L, MLuaClosure *cl, int nargs,
                       int nresults) {
  int i;
  Size need;

  if (!ValidateNativeCounts(L, nargs, nresults)) {
    return MLUA_ERRRUN;
  }
  if (!cl || !cl->Proto) {
    L->ErrorMsg = MLUA_E(97, "attempt to execute an invalid closure");
    return MLUA_ERRRUN;
  }
  if ((Size)nargs > L->ArgsCount) {
    L->ErrorMsg = MLUA_E(98, "not enough arguments to execute");
    return MLUA_ERRRUN;
  }
  L->ErrorMsg = NULL;
  if (!MLuaSizeAdd((Size)nargs, 1, &need) || L->EvalTop > L->EvalStackSize ||
      (need > L->EvalStackSize - L->EvalTop &&
       !MLuaGrowStack(L, MLUA_STACK_EVAL, L->EvalTop + need))) {
    L->ErrorMsg = STACK_FAIL_MSG(L, MLUA_E(94, "stack overflow"));
    return MLUA_ERRRUN;
  }

  MLuaPush(L, MakePtr(cl));
  for (i = 0; i < nargs; i++) {
    MLuaPush(L, MLuaGetArg(L, i));
  }

  return MLuaCall(L, nargs, nresults);
}

MLuaStatus MLuaPCall(MLuaState *L, int nargs, int nresults, int errfunc) {
  /*
   * Protected call - saves EvalStack state and restores on error.
   * Note: Full implementation would use setjmp/longjmp, but we avoid
   * those for freestanding environments. Instead, we check return codes.
   */
  Size funcPos;
  MLuaStatus status;

  UNUSED(errfunc);

  if (!ValidateNativeCall(L, nargs, nresults, &funcPos)) {
    return MLUA_ERRRUN;
  }

  status = MLuaCall(L, nargs, nresults);

  if (status != MLUA_OK) {
    /* Restore EvalStack to saved position (minus func and args) */
    L->EvalTop = funcPos;
    /* Push error message if available */
    if (L->ErrorMsg) {
      STACK_PUSH(MLuaErrorString(L, L->ErrorMsg));
    } else {
      STACK_PUSH(MLuaStringNew(L, "error", 5));
    }
  }

  return status;
}

#if MLUA_ENABLE_COMPILER
MLuaStatus MLuaDoString(MLuaState *L, const char *source, Size len,
                        const char *name) {
  MLuaProto *proto;
  MLuaClosure *cl;

  if (!source) {
    if (len != 0) {
      L->ErrorMsg = MLUA_E(99, "invalid source buffer");
      return MLUA_ERRRUN;
    }
    source = "";
  }

  /* Parse and compile */
  proto = MLuaParse(L, source, len, name);
  if (!proto) {
    return MLUA_ERRRUN;
  }
  /* Create closure */
  cl = MLuaClosureNew(L, proto, 0);
  if (!cl) {
    return MLUA_ERRMEM;
  }

  /* Execute */
  return MLuaExecute(L, cl, 0, 0);
}

MLuaStatus MLuaLoadString(MLuaState *L, const char *source, Size len,
                          const char *name) {
  MLuaProto *proto;
  MLuaClosure *cl;

  if (!source) {
    if (len != 0) {
      L->ErrorMsg = MLUA_E(99, "invalid source buffer");
      MLuaPush(L, MLuaErrorString(L, L->ErrorMsg));
      return MLUA_ERRRUN;
    }
    source = "";
  }

  /* Parse and compile */
  proto = MLuaParse(L, source, len, name);
  if (!proto) {
    MLuaPush(L, MLuaStringNew(L, "compile error", 13));
    return MLUA_ERRRUN;
  }
  /* Create closure */
  cl = MLuaClosureNew(L, proto, 0);
  if (!cl) {
    MLuaPush(L, MLuaStringNew(L, "memory error", 12));
    return MLUA_ERRMEM;
  }

  /* Push closure as a pointer value (will be called via CALL instruction) */
  MLuaPush(L, MakePtr(cl));

  return MLUA_OK;
}
#endif

static MLuaStatus LoadBytecode(MLuaState *L, const char *data, Size len,
                               Bool inPlace) {
  MLuaProto *proto;
  MLuaClosure *cl;

  proto = inPlace ? MLuaUndumpInPlace(L, data, len) : MLuaUndump(L, data, len);
  if (!proto) {
    const char *msg = L->ErrorMsg ? L->ErrorMsg : MLUA_E(109, "bytecode load error");
    MLuaPush(L, MLuaErrorString(L, msg));
    return MLUA_ERRRUN;
  }

  cl = MLuaClosureNew(L, proto, 0);
  if (!cl) {
    MLuaPush(L, MLuaStringNew(L, "memory error", 12));
    return MLUA_ERRMEM;
  }

  MLuaPush(L, MakePtr(cl));
  return MLUA_OK;
}

MLuaStatus MLuaLoadBytecode(MLuaState *L, const char *data, Size len,
                            const char *name) {
  UNUSED(name);
  return LoadBytecode(L, data, len, FALSE);
}

MLuaStatus MLuaLoadBytecodeInPlace(MLuaState *L, const char *data, Size len,
                                   const char *name) {
  UNUSED(name);
  return LoadBytecode(L, data, len, TRUE);
}

MLuaStatus MLuaDoBytecode(MLuaState *L, const char *data, Size len,
                          const char *name) {
  MLuaStatus status;
  MLuaValue func;
  MLuaClosure *cl;

  status = MLuaLoadBytecode(L, data, len, name);
  if (status != MLUA_OK) {
    return status;
  }
  func = MLuaPop(L);
  cl = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func));
  return MLuaExecute(L, cl, 0, 0);
}

MLuaStatus MLuaLoadBuffer(MLuaState *L, const char *data, Size len,
                          const char *name) {
  if (!data && len != 0) {
    L->ErrorMsg = MLUA_E(100, "invalid input buffer");
    MLuaPush(L, MLuaErrorString(L, L->ErrorMsg));
    return MLUA_ERRRUN;
  }
  if (!data) data = "";
  if (IS_BYTECODE(data, len)) {
    return MLuaLoadBytecode(L, data, len, name);
  }
#if MLUA_ENABLE_COMPILER
  return MLuaLoadString(L, data, len, name);
#else
  UNUSED(name);
  L->ErrorMsg = MLUA_E(101, "source compiler disabled");
  MLuaPush(L, MLuaErrorString(L, L->ErrorMsg));
  return MLUA_ERRRUN;
#endif
}

MLuaStatus MLuaDoBuffer(MLuaState *L, const char *data, Size len,
                        const char *name) {
  if (!data && len != 0) {
    L->ErrorMsg = MLUA_E(100, "invalid input buffer");
    return MLUA_ERRRUN;
  }
  if (!data) data = "";
  if (IS_BYTECODE(data, len)) {
    return MLuaDoBytecode(L, data, len, name);
  }
#if MLUA_ENABLE_COMPILER
  return MLuaDoString(L, data, len, name);
#else
  UNUSED(name);
  L->ErrorMsg = MLUA_E(101, "source compiler disabled");
  return MLUA_ERRRUN;
#endif
}

/* ==========================================================================
 */
/* C Function Registration */
/* ==========================================================================
 */

/* Grow the light-function registry to hold `extra` more entries: exactly
 * when a library announces its size, in small steps for one-off calls. The
 * replaced array is ordinary garbage. */
static Bool ReserveLightFuncs(MLuaState *L, Size extra, Bool exact) {
  Size need, newCap, bytes, i;
  void **newFuncs;
  if (!MLuaSizeAdd(L->LightFuncCount, extra, &need)) {
    return FALSE;
  }
  if (need <= L->LightFuncCap) {
    return TRUE;
  }
  /* One-off registrations are rare and cold: a small linear step keeps
   * the registry tight (doubling left ~half of a 77-entry stdlib unused) */
  newCap = need;
  if (!exact && !MLuaSizeAdd(need, 7, &newCap)) {
    return FALSE;
  }
  if (!MLuaSizeMul(newCap, sizeof(void *), &bytes)) {
    return FALSE;
  }
  newFuncs = (void **)MLuaAllocNC(L, bytes);
  if (!newFuncs) {
    return FALSE;
  }
  for (i = 0; i < L->LightFuncCount; i++) {
    newFuncs[i] = L->LightFuncs[i];
  }
  L->LightFuncs = newFuncs;
  L->LightFuncCap = newCap;
  return TRUE;
}

MLuaValue MLuaRegisterCFunc(MLuaState *L, MLuaCFunction func) {
  Size idx;

  if (!ReserveLightFuncs(L, 1, FALSE)) {
    return MLUA_NIL;
  }
  idx = L->LightFuncCount;
  L->LightFuncs[idx] = (void *)func;
  L->LightFuncCount++;

  return MakeLightFunc(idx);
}

void MLuaRegisterGlobal(MLuaState *L, const char *name, MLuaCFunction func) {
  MLuaValue fval = MLuaRegisterCFunc(L, func);
  if (!IsNil(fval)) {
    MLuaSetGlobal(L, name, fval);
  }
}

MLuaValue MLuaNewLib(MLuaState *L, const char *name) {
  /* Sized by MLuaRegisterLib once the entry count is known */
  MLuaValue lib = MLuaTableNew(L);
  if (IsNil(lib)) {
    return MLUA_NIL;
  }
  MLuaSetGlobal(L, name, lib);
  return lib;
}

void MLuaRegisterLib(MLuaState *L, MLuaValue lib, const MLuaLibEntry *entries) {
  Size n = 0;
  while (entries[n].Name != NULL) {
    n++;
  }
  /* Best effort: a failed reservation just falls back to growth */
  (void)ReserveLightFuncs(L, n, TRUE);
  (void)MLuaTableReserve(L, lib, n);
  while (entries->Name != NULL) {
    MLuaValue key = MLuaStringNew(L, entries->Name, StrLen(entries->Name));
    MLuaValue fval = MLuaRegisterCFunc(L, entries->Func);
    if (!IsNil(key) && !IsNil(fval)) {
      MLuaTableSet(L, lib, key, fval);
    }
    entries++;
  }
}

/* ==========================================================================
 */
/* Sealed libraries */
/* ==========================================================================
 */

/*
 * Freeze the environment as it stands: every global defined now becomes
 * read-only (SETGLOBAL to it raises), and every table-valued global
 * without an array part -- the libraries -- refuses all writes and
 * forward changes. Code compiled afterwards may then bind library names
 * at compile time (constants instead of _G and field lookups) and lower
 * hot library calls to OP_INTRINSIC; such bytecode only loads into sealed
 * states. Sealing cannot be undone. Globals defined later stay writable.
 */
MLuaStatus MLuaSealLibraries(MLuaState *L) {
  MLuaValue names, key = MLUA_NIL, val = MLUA_NIL;
  if (!IsNil(L->SealedNames)) {
    return MLUA_OK;
  }
  if (!IsTable(L->Globals)) {
    L->ErrorMsg = MLUA_E(102, "no global environment to seal");
    return MLUA_ERRRUN;
  }
  names = MLuaTableNew(L); /* allocations never collect: no root needed */
  if (IsNil(names)) {
    L->ErrorMsg = MLUA_E(4, "out of memory");
    return MLUA_ERRMEM;
  }
  for (;;) {
    key = MLuaTableNext(L, L->Globals, key, &val);
    if (IsNil(key)) {
      break;
    }
    if (!MLuaTableSet(L, names, key, val)) {
      L->ErrorMsg = MLUA_E(4, "out of memory");
      return MLUA_ERRMEM; /* nothing guarded yet: the state stays open */
    }
  }
  for (key = MLUA_NIL;;) {
    key = MLuaTableNext(L, names, key, &val);
    if (IsNil(key)) {
      break;
    }
    if (IsTable(val) && val != L->Globals) {
      MLuaTableHeader *th = MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(val));
      if (th->ArrayLen == 0 && MLuaTableArrayKind(th) != MLUA_TABLE_ARRAY_NUM) {
        th->NodeState |= MLUA_TABLE_GUARDED;
      }
    }
  }
  MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(L->Globals))->NodeState |=
      MLUA_TABLE_GUARDED;
  L->SealedNames = names;
  return MLUA_OK;
}

Bool MLuaIsSealed(MLuaState *L) { return !IsNil(L->SealedNames); }

/* ==========================================================================
 */
/* Error text */
/* ==========================================================================
 */

void MLuaSetErrorText(MLuaState *L, const char *(*func)(unsigned code)) {
#if MLUA_ERROR_CODES
  L->ErrorTextFunc = func;
#else
  UNUSED(L);
  UNUSED(func); /* messages are text already */
#endif
}

const char *MLuaErrorText(MLuaState *L, const char *msg) {
#if MLUA_ERROR_CODES
  if (msg && msg[0] == '\x1B' && msg[1] == 'E') {
    unsigned code = 0;
    const char *d;
    for (d = msg + 2; *d >= '0' && *d <= '9'; d++) {
      code = code * 10 + (unsigned)(*d - '0');
    }
    if (L->ErrorTextFunc) {
      const char *text = L->ErrorTextFunc(code);
      if (text) {
        return text;
      }
    }
    return msg + 1; /* "E<code>" */
  }
#else
  UNUSED(L);
#endif
  return msg;
}

MLuaValue MLuaErrorString(MLuaState *L, const char *msg) {
  const char *text = MLuaErrorText(L, msg);
  return MLuaStringNew(L, text, StrLen(text));
}

/* ==========================================================================
 */
/* I/O Configuration */
/* ==========================================================================
 */

void MLuaSetOutput(MLuaState *L, MLuaOutputFunc func) { L->OutputFunc = func; }

void MLuaSetRequirer(MLuaState *L, MLuaRequireFunc func) {
  L->RequireFunc = func;
}

/* print() global - only available if OutputFunc is set */
static int BasePrint(MLuaState *L) {
  int top = MLuaGetTop(L);
  int i;
  char buf[MLUA_PRINT_BUF_SIZE];
  Size bufpos = 0;

  MLuaDebugPrint("BasePrint called, top=%d, OutputFunc=%p\n", top,
                 (void *)L->OutputFunc);

  if (!L->OutputFunc) {
    return 0;
  }

  for (i = 1; i <= top; i++) {
    MLuaValue v = MLuaGetStack(L, i);

    /* Add tab separator BEFORE each value (except the first) */
    if (i > 1 && bufpos < sizeof(buf)) {
      buf[bufpos++] = '\t';
    }

    /* Use MLuaValueToStr for all type conversions */
    char tmp[256];
    Size len = MLuaValueToStr(L, v, tmp, sizeof(tmp));
    Size j;
    for (j = 0; j < len && bufpos < sizeof(buf) - 1; j++) {
      buf[bufpos++] = tmp[j];
    }
  }

  /* Add newline */
  if (bufpos < sizeof(buf)) {
    buf[bufpos++] = '\n';
  }

  L->OutputFunc(L, MLUA_OUTPUT_PRINT, buf, bufpos);
  return 0;
}

/* require() global - only available if RequireFunc is set */
static int BaseRequire(MLuaState *L) {
  MLuaValue modname = MLuaGetStack(L, 1);
  const char *name;
  MLuaValue result;

  MLuaDebugStack(L, "BaseRequire entry");

  if (!L->RequireFunc) {
    MLuaDebugPrint("BaseRequire: no RequireFunc\n");
    MLuaPush(L, MLUA_NIL);
    return 1;
  }

  name = MLuaStringData(modname);
  if (!name) {
    MLuaDebugPrint("BaseRequire: modname not string\n");
    MLuaPush(L, MLUA_NIL);
    return 1;
  }

  MLuaDebugPrint("BaseRequire: calling RequireFunc for '%s'\n", name);
  MLuaDebugStack(L, "before RequireFunc");

  result = L->RequireFunc(L, name);

  MLuaDebugPrint("BaseRequire: RequireFunc returned %llx\n",
                 (unsigned long long)result);
  MLuaDebugStack(L, "after RequireFunc");

  MLuaPush(L, result);
  MLuaDebugStack(L, "BaseRequire exit");
  return 1;
}

/* ==========================================================================
 */
/* Library Initialization */
/* ==========================================================================
 */

/* Forward declarations for library openers */
extern void MLuaOpenBase(MLuaState *L);
extern void MLuaOpenMath(MLuaState *L);
extern void MLuaOpenCoroutine(MLuaState *L);
extern void MLuaOpenString(MLuaState *L);
extern void MLuaOpenTable(MLuaState *L);

void MLuaOpenLibs(MLuaState *L) {
  /* Create globals table if not already created */
  if (IsNil(L->Globals)) {
    L->Globals = MLuaTableNewSized(L, 0, 16);
  }

  /* Open all standard libraries (each behind its image knob) */
  MLuaOpenBase(L);
#if MLUA_ENABLE_MATHLIB
  MLuaOpenMath(L);
#endif
#if MLUA_ENABLE_COROLIB
  MLuaOpenCoroutine(L);
#endif
#if MLUA_ENABLE_STRINGLIB
  MLuaOpenString(L);
#endif
#if MLUA_ENABLE_TABLELIB
  MLuaOpenTable(L);
#endif

  /* Register print if output is available */
  if (L->OutputFunc) {
    MLuaRegisterGlobal(L, "print", BasePrint);
  }

  /* Register require if requirer is available */
  if (L->RequireFunc) {
    MLuaRegisterGlobal(L, "require", BaseRequire);
  }
}
