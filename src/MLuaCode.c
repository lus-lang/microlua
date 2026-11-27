/*
 * MicroLua - MLuaCode.c
 * Bytecode generation for stack-based VM
 */

#include "MLuaCode.h"
#include "MLuaInternal.h"
#include "MLuaString.h"

/* ========================================================================== */
/* Instruction Sizes                                                          */
/* ========================================================================== */

/* Sealed-library functions OP_INTRINSIC may stand for (MLuaCode.h) */
const MLuaIntrinsicInfo MLuaIntrinsics[MLUA_INTRINSIC_COUNT] = {
    {"math", "abs", 1},    {"math", "floor", 1},  {"math", "ceil", 1},
    {"math", "sqrt", 1},   {"math", "min", 2},    {"math", "max", 2},
    {"string", "byte", 1}, {"string", "byte", 2}, {"string", "len", 1},
};

/*
 * Size 0 marks a byte that is not a live opcode: the bytecode loader rejects
 * the chunk and the parser's code walks bail conservatively. A flat table is
 * markedly smaller than the equivalent three-way switch on every target.
 */
static const U8 OpSizes[OP_COUNT] = {
    /* 1-byte instructions (no operand) */
    [OP_NOP] = 1,
    [OP_LOADNIL] = 1,
    [OP_LOADTRUE] = 1,
    [OP_LOADFALSE] = 1,
    [OP_GETGLOBAL] = 1,
    [OP_SETGLOBAL] = 1,
    [OP_DUP] = 1,
    [OP_SWAP] = 1,
    [OP_NEWTABLE] = 1,
    [OP_GETTABLE] = 1,
    [OP_SETTABLE] = 1,
    [OP_APPEND] = 1,
    [OP_APPENDM] = 1,
    [OP_SETTABLE_POP] = 1,
    [OP_NOT] = 1,
    [OP_EQ] = 1,
    [OP_LT] = 1,
    [OP_LE] = 1,
    [OP_NEQ] = 1,
    [OP_ADD] = 1,
    [OP_SUB] = 1,
    [OP_MUL] = 1,
    [OP_DIV] = 1,
    [OP_MOD] = 1,
    [OP_POW] = 1,
    [OP_UNM] = 1,
    [OP_LEN] = 1,
    [OP_JMP_S] = 1,
    [OP_LOOP_S] = 1,
    [OP_CLOSURE_S] = 1,
    [OP_RET0] = 1,
    [OP_RET1] = 1,

    /* 2-byte instructions (opcode + 8-bit operand) */
    [OP_LOADINT] = 2,
    [OP_LOADK] = 2,
    [OP_LOADKX] = 2,
    [OP_CALL0] = 2,
    [OP_CALL1] = 2,
    [OP_INTRINSIC] = 2,
    [OP_CLEARLOCAL] = 2,
    [OP_GETLOCAL_CLEAR] = 2,
    [OP_GETLOCAL] = 2,
    [OP_SETLOCAL] = 2,
    [OP_GETUPVAL] = 2,
    [OP_SETUPVAL] = 2,
    [OP_CLOSE] = 2,
    [OP_ADJUST] = 2,
    [OP_POP] = 2,
    [OP_JMP] = 2,
    [OP_JMPF] = 2,
    [OP_JMPT] = 2,
    [OP_LOOP] = 2,
    [OP_NLOOP_PREP] = 2,
    [OP_NLOOP_STEP] = 2,
    [OP_GLOOP_CALL] = 2,
    [OP_GLOOP_STEP] = 2,
    [OP_CLOSURE] = 2,
    [OP_CALL] = 2,
    [OP_CALLM] = 2,
    [OP_RET] = 2,
    [OP_VARARG] = 2,
    [OP_TAILCALL] = 2,
    [OP_CONCAT] = 2,
    [OP_GETLOCAL2] = 2,
    [OP_ADD_SET] = 2,
    [OP_GETGLOBAL_K] = 2,
    [OP_SETGLOBAL_K] = 2,
    [OP_GETFIELD_K] = 2,
    [OP_SETFIELD_K] = 2,
    [OP_SETFIELD_K_POP] = 2,
    [OP_SELF_K] = 2,
    [OP_JMPF_EQ] = 2,
    [OP_JMPF_NEQ] = 2,
    [OP_JMPF_LT] = 2,
    [OP_JMPF_LE] = 2,
    [OP_GETTABLE_LL] = 2,
    [OP_SETTABLE_LL] = 2,
};

/* Short-form families (see MLUA_SOP_* in MLuaCode.h) */
typedef struct {
  U8 First;
  U8 Count;
  U8 Canon; /* long-form opcode */
  I8 Lo;    /* operand value of the family's first opcode */
} MLuaShortFamily;

static const MLuaShortFamily ShortFamilies[] = {
    {MLUA_SOP_GETGLOBAL_K, 8, OP_GETGLOBAL_K, 0},
    {MLUA_SOP_SETFIELD_K, 4, OP_SETFIELD_K, 0},
    {MLUA_SOP_GETLOCAL, 16, OP_GETLOCAL, 0},
    {MLUA_SOP_SETLOCAL, 16, OP_SETLOCAL, 0},
    {MLUA_SOP_LOADK, 16, OP_LOADK, 0},
    {MLUA_SOP_GETFIELD_K, 16, OP_GETFIELD_K, 0},
    {MLUA_SOP_LOADINT, 16, OP_LOADINT, -1},
    {MLUA_SOP_CLEARLOCAL, 8, OP_CLEARLOCAL, 0},
    {MLUA_SOP_GETUPVAL, 8, OP_GETUPVAL, 0},
    {MLUA_SOP_CALL, 8, OP_CALL, 0},
    {MLUA_SOP_ADJUST, 4, OP_ADJUST, 0},
    {MLUA_SOP_GETLOCAL_CLEAR, 4, OP_GETLOCAL_CLEAR, 0},
    {MLUA_SOP_CALL0, 8, OP_CALL0, 0},
    {MLUA_SOP_CALL1, 7, OP_CALL1, 0},
};

#define SHORT_FAMILY_COUNT (sizeof(ShortFamilies) / sizeof(ShortFamilies[0]))

static const MLuaShortFamily *ShortFamilyOf(U8 byte) {
  Size i;
  for (i = 0; i < SHORT_FAMILY_COUNT; i++) {
    if ((U8)(byte - ShortFamilies[i].First) < ShortFamilies[i].Count) {
      return &ShortFamilies[i];
    }
  }
  return NULL;
}

Size MLuaOpSize(MLuaOpCode op) {
  /* Short families also occupy gaps below OP_COUNT (CALL0/CALL1's) */
  if ((unsigned)op < (unsigned)OP_COUNT && OpSizes[op]) {
    return OpSizes[op];
  }
  return ((unsigned)op <= 0xFFU && ShortFamilyOf((U8)op)) ? 1 : 0;
}

MLuaOpCode MLuaDecodeInstr(const U8 *code, Size pc, Size codeSize, U8 *b,
                           Size *size) {
  U8 byte = code[pc];
  const MLuaShortFamily *f;
  *b = 0;
  if (byte < (U8)OP_COUNT && OpSizes[byte]) {
    Size n = OpSizes[byte];
    if (n == 0 || n > codeSize - pc) {
      *size = 0;
    } else {
      *size = n;
      if (n == 2) {
        *b = code[pc + 1];
      }
    }
    return (MLuaOpCode)byte;
  }
  f = ShortFamilyOf(byte);
  if (!f) {
    *size = 0;
    return (MLuaOpCode)byte;
  }
  *b = (U8)(I8)((int)(byte - f->First) + f->Lo);
  *size = 1;
  return (MLuaOpCode)f->Canon;
}

/* The 1-byte encoding of a 2-byte instruction, or 0 when it has none */
static U8 ShortEncode(MLuaOpCode op, U8 b) {
  Size i;
  if (op == OP_RET && b <= 1) {
    return (U8)(b ? OP_RET1 : OP_RET0); /* identical semantics */
  }
  for (i = 0; i < SHORT_FAMILY_COUNT; i++) {
    const MLuaShortFamily *f = &ShortFamilies[i];
    if (f->Canon == (U8)op) {
      int v = (f->Lo < 0 ? (int)(I8)b : (int)b) - (int)f->Lo;
      if (v >= 0 && v < (int)f->Count) {
        return (U8)(f->First + v);
      }
    }
  }
  return 0;
}

/* ========================================================================== */
/* Prototype Allocation                                                       */
/* ========================================================================== */

MLuaProto *MLuaProtoNew(MLuaState *L) {
  MLuaGCHeader *gch;
  MLuaProto *p;

  gch = MLuaAllocObject(L, OBJTYPE_PROTO, sizeof(MLuaProto));
  if (!gch) {
    return NULL;
  }

  p = MLUA_PROTOHEADER(gch);
  MemSet(p, 0, sizeof(MLuaProto));

  return p;
}

/* ========================================================================== */
/* Code Emission                                                              */
/* ========================================================================== */

static Bool GrowCode(MLuaFuncState *fs) {
  MLuaProto *p = fs->Proto;
  Size newCap;
  U8 *newCode;

  if (fs->CodeCap >= MLUA_IDX_MAX) {
    fs->CodeOverflow = TRUE; /* body end reports "function too large" */
    return FALSE;
  }
  newCap = (fs->CodeCap == 0) ? 64 : (Size)fs->CodeCap * 2;
  if (newCap > MLUA_IDX_MAX) {
    newCap = MLUA_IDX_MAX;
  }
  newCode = (U8 *)MLuaAlloc(fs->L, newCap);

  if (!newCode) {
    return FALSE;
  }

  if (p->Code) {
    MemCpy(newCode, p->Code, p->CodeSize);
  }

  p->Code = newCode;
  fs->CodeCap = (MLuaIdx)newCap;
  return TRUE;
}

Size MLuaEmitBytes(MLuaFuncState *fs, const U8 *bytes, Size count) {
  MLuaProto *p = fs->Proto;
  Size i;
  Size needed;

  if (!MLuaSizeAdd(p->CodeSize, count, &needed) || needed > MLUA_IDX_MAX) {
    fs->CodeOverflow = TRUE;
    return 0;
  }
  while (needed > fs->CodeCap) {
    if (!GrowCode(fs)) {
      return 0; /* Error */
    }
  }

  for (i = 0; i < count; i++) {
    p->Code[p->CodeSize + i] = bytes[i];
  }

  Size pos = p->CodeSize;
  p->CodeSize += count;
  fs->PrevInstrPos = fs->LastInstrPos;
  fs->LastInstrPos = pos;
  return pos;
}

Size MLuaEmitOp(MLuaFuncState *fs, MLuaOpCode op) {
  U8 b = (U8)op;
  return MLuaEmitBytes(fs, &b, 1);
}

Bool MLuaInsertBytes(MLuaFuncState *fs, Size pos, const U8 *bytes,
                     Size count) {
  MLuaProto *p = fs->Proto;
  Size i;

  if (pos > p->CodeSize) {
    return FALSE;
  }
  while (p->CodeSize + count > fs->CodeCap) {
    if (!GrowCode(fs)) {
      return FALSE;
    }
  }

  for (i = p->CodeSize; i > pos; i--) {
    p->Code[i + count - 1] = p->Code[i - 1];
  }
  for (i = 0; i < count; i++) {
    p->Code[pos + i] = bytes[i];
  }
  p->CodeSize += count;

  /* Positions recorded inside the shifted block move with it. (Callers
   * only insert where no jump target, patch position, or line-map entry
   * can point past `pos` -- see the fusion-repair call site.) */
  if (fs->LastCallEnd > pos) {
    fs->LastCallEnd += count;
  }
  if (fs->LastInstrPos != (Size)-1 && fs->LastInstrPos >= pos) {
    fs->LastInstrPos += count;
  }
  if (fs->PrevInstrPos != (Size)-1 && fs->PrevInstrPos >= pos) {
    fs->PrevInstrPos += count;
  }
  return TRUE;
}

Size MLuaEmitOpB(MLuaFuncState *fs, MLuaOpCode op, U8 b) {
  U8 bytes[2];
  bytes[0] = (U8)op;
  bytes[1] = b;
  return MLuaEmitBytes(fs, bytes, 2);
}

Size MLuaCodePos(MLuaFuncState *fs) { return fs->Proto->CodeSize; }

/* ========================================================================== */
/* Constants                                                                  */
/* ========================================================================== */

static Bool GrowConstants(MLuaFuncState *fs) {
  MLuaProto *p = fs->Proto;
  Size newCap;
  Size bytes;
  MLuaValue *newK;

  if (fs->ConstantsCap > MLUA_IDX_MAX / 2) {
    return FALSE; /* callers report "too many constants in function" */
  }
  newCap = (fs->ConstantsCap == 0) ? 16 : (Size)fs->ConstantsCap * 2;
  if (!MLuaSizeMul(newCap, sizeof(MLuaValue), &bytes)) {
    return FALSE;
  }
  newK = (MLuaValue *)MLuaAlloc(fs->L, bytes);

  if (!newK) {
    return FALSE;
  }

  if (p->Constants) {
    MemCpy(newK, p->Constants, p->ConstantsSize * sizeof(MLuaValue));
  }

  p->Constants = newK;
  fs->ConstantsCap = (MLuaIdx)newCap;
  return TRUE;
}

int MLuaAddConstant(MLuaFuncState *fs, MLuaValue v) {
  MLuaProto *p = fs->Proto;
  Size i;

  /* Check if constant already exists (position constants are private:
   * MLuaRelaxCode rewrites them, which must not change a shared value) */
  for (i = 0; i < p->ConstantsSize; i++) {
    if (i < 256 && (fs->PosK[i >> 3] & (1U << (i & 7)))) {
      continue;
    }
    if (MLuaRawEqual(p->Constants[i], v)) {
      return (int)i;
    }
  }

  /* Add new constant */
  if (p->ConstantsSize >= fs->ConstantsCap) {
    if (!GrowConstants(fs)) {
      return -1; /* Error */
    }
  }

  p->Constants[p->ConstantsSize] = v;
  return (int)p->ConstantsSize++;
}

int MLuaAddConstantRaw(MLuaFuncState *fs, MLuaValue v) {
  MLuaProto *p = fs->Proto;

  if (p->ConstantsSize >= fs->ConstantsCap) {
    if (!GrowConstants(fs)) {
      return -1; /* Error */
    }
  }

  p->Constants[p->ConstantsSize] = v;
  return (int)p->ConstantsSize++;
}

int MLuaAddStringK(MLuaFuncState *fs, const char *str, Size len) {
  MLuaValue s = MLuaStringNew(fs->L, str, len);
  if (IsNil(s)) {
    return -1;
  }
  return MLuaAddConstant(fs, s);
}

/* ========================================================================== */
/* Jump Patching                                                              */
/* ========================================================================== */

void MLuaPatchJump(MLuaFuncState *fs, Size jmp, Size target) {
  MLuaProto *p = fs->Proto;
  int offset;

  /* jmp points to the opcode, the 8-bit offset is at jmp+1 */
  if (jmp + 1 >= p->CodeSize) {
    return; /* Invalid jump position */
  }

  /* Calculate signed offset from instruction AFTER the jump (jmp + 2 for 2-byte
   * instr) */
  offset = (int)target - (int)(jmp + 2);

  /* Truncating silently would create a wild jump; flag it so the parser can
   * report "control structure too long" instead of emitting broken code. */
  if (offset < -128 || offset > 127) {
    fs->JumpOverflow = TRUE;
    return;
  }

  /* Store as signed 8-bit */
  p->Code[jmp + 1] = (U8)(I8)offset;
}


/* ========================================================================== */
/* Packed Prototypes                                                          */
/* ========================================================================== */

typedef struct {
  Size K, P, C, U, M, Total;
} PackLayout;

static Bool PackedLayout(Size codeSize, Size nK, Size nU, Size nP, Size lm,
                         PackLayout *o) {
  Size at = ALIGN_UP(sizeof(MLuaProto), sizeof(MLuaValue));
  Size bytes;
  o->K = at;
  if (!MLuaSizeMul(nK, sizeof(MLuaValue), &bytes) ||
      !MLuaSizeAdd(at, bytes, &at)) {
    return FALSE;
  }
  o->P = at;
  if (!MLuaSizeMul(nP, sizeof(MLuaProto *), &bytes) ||
      !MLuaSizeAdd(at, bytes, &at)) {
    return FALSE;
  }
  o->C = at;
  if (!MLuaSizeAdd(at, codeSize, &at)) {
    return FALSE;
  }
  o->U = at;
  if (!MLuaSizeMul(nU, sizeof(MLuaUpvalDesc), &bytes) ||
      !MLuaSizeAdd(at, bytes, &at)) {
    return FALSE;
  }
  o->M = at;
  if (!MLuaSizeAdd(at, lm, &at)) {
    return FALSE;
  }
  o->Total = at;
  return TRUE;
}

Size MLuaPackedProtoBytes(Size codeSize, Size nConstants, Size nUpvalues,
                          Size nProtos, Size lineMapSize) {
  PackLayout o;
  return PackedLayout(codeSize, nConstants, nUpvalues, nProtos, lineMapSize,
                      &o)
             ? o.Total
             : (Size)-1;
}

static MLuaProto *NewPacked(MLuaState *L, Size codeSize, Size nConstants,
                            Size nUpvalues, Size nProtos, Size lineMapSize,
                            Bool external) {
  PackLayout o;
  MLuaGCHeader *gch;
  MLuaProto *p;
  U8 *base;
  if (!PackedLayout(external ? 0 : codeSize, nConstants, nUpvalues, nProtos,
                    external ? 0 : lineMapSize, &o) ||
      codeSize > MLUA_IDX_MAX || nConstants > MLUA_IDX_MAX ||
      nUpvalues > MLUA_IDX_MAX || nProtos > MLUA_IDX_MAX ||
      lineMapSize > 0x7FFFFFFFU) {
    return NULL;
  }
  gch = MLuaAllocObject(L, OBJTYPE_PROTO, o.Total);
  if (!gch) {
    return NULL;
  }
  base = (U8 *)MLUA_OBJDATA(gch);
  MemSet(base, 0, o.Total);
  MLUA_GCSETFLAG(gch, GCFLAG_PACKED);
  p = (MLuaProto *)base;
  p->Source = MLUA_NIL;
  p->Constants = nConstants ? (MLuaValue *)(base + o.K) : NULL;
  p->Protos = nProtos ? (MLuaProto **)(base + o.P) : NULL;
  p->Code = (codeSize && !external) ? base + o.C : NULL;
  p->Upvalues = nUpvalues ? (MLuaUpvalDesc *)(base + o.U) : NULL;
  p->CodeSize = (MLuaIdx)codeSize;
  p->ConstantsSize = (MLuaIdx)nConstants;
  p->UpvaluesSize = (MLuaIdx)nUpvalues;
  p->ProtosSize = (MLuaIdx)nProtos;
#if MLUA_ENABLE_LINEINFO
  p->LineMap = (lineMapSize && !external) ? base + o.M : NULL;
  p->LineMapSize = (U32)lineMapSize;
#endif
  return p;
}

MLuaProto *MLuaProtoNewPacked(MLuaState *L, Size codeSize, Size nConstants,
                              Size nUpvalues, Size nProtos,
                              Size lineMapSize) {
  return NewPacked(L, codeSize, nConstants, nUpvalues, nProtos, lineMapSize,
                   FALSE);
}

MLuaProto *MLuaProtoNewPackedExternal(MLuaState *L, Size codeSize,
                                      Size nConstants, Size nUpvalues,
                                      Size nProtos, Size lineMapSize) {
  return NewPacked(L, codeSize, nConstants, nUpvalues, nProtos, lineMapSize,
                   TRUE);
}

MLuaProto *MLuaPackProto(MLuaState *L, MLuaProto *p) {
  MLuaProto *q;
  Size lm = 0, parts;
#if MLUA_ENABLE_LINEINFO
  lm = p->LineMapSize;
#endif
  if (MLUA_GCFLAGS(MLUA_OBJHEADER(p)) & GCFLAG_PACKED) {
    return p;
  }
  parts = MLuaPackedProtoBytes(p->CodeSize, p->ConstantsSize,
                               p->UpvaluesSize, p->ProtosSize, lm);
  if (parts == (Size)-1 || parts > MLUA_PROTO_PACK_LIMIT + sizeof(MLuaProto)) {
    return p;
  }
  q = MLuaProtoNewPacked(L, p->CodeSize, p->ConstantsSize, p->UpvaluesSize,
                         p->ProtosSize, lm);
  if (!q) {
    return p; /* the unpacked form stays valid */
  }
  q->Source = p->Source;
  q->LineDefined = p->LineDefined;
  q->NumParams = p->NumParams;
  q->NumLocals = p->NumLocals;
  q->IsVararg = p->IsVararg;
  q->MaxStackSize = p->MaxStackSize;
  if (p->CodeSize) {
    MemCpy(q->Code, p->Code, p->CodeSize);
  }
  if (p->ConstantsSize) {
    MemCpy(q->Constants, p->Constants,
           (Size)p->ConstantsSize * sizeof(MLuaValue));
  }
  if (p->ProtosSize) {
    MemCpy(q->Protos, p->Protos, (Size)p->ProtosSize * sizeof(MLuaProto *));
  }
  if (p->UpvaluesSize) {
    MemCpy(q->Upvalues, p->Upvalues,
           (Size)p->UpvaluesSize * sizeof(MLuaUpvalDesc));
  }
#if MLUA_ENABLE_LINEINFO
  if (lm) {
    MemCpy(q->LineMap, p->LineMap, lm);
  }
#endif
  return q;
}

/* ========================================================================== */
/* Short-Form Relaxation                                                      */
/* ========================================================================== */

void MLuaMarkPosConstant(MLuaFuncState *fs, int k) {
  if (k >= 0 && k < 256) {
    fs->PosK[k >> 3] = (U8)(fs->PosK[k >> 3] | (1U << (k & 7)));
  }
}

static Size Pop8(U8 v) {
  Size n = 0;
  while (v) {
    v = (U8)(v & (v - 1));
    n++;
  }
  return n;
}

/* Bit x of `bits` is set when the (2-byte) instruction starting at x
 * shrinks by one byte; ck[i] counts the set bits below byte 64*i. */
typedef struct {
  U8 *Bits;
  MLuaIdx *Ck;
} RelaxMap;

static Size NewPos(const RelaxMap *m, Size x) {
  Size blk = x >> 6;
  Size removed = m->Ck[blk];
  Size i;
  for (i = blk << 3; i < (x >> 3); i++) {
    removed += Pop8(m->Bits[i]);
  }
  removed += Pop8((U8)(m->Bits[x >> 3] & ((1U << (x & 7)) - 1U)));
  return x - removed;
}

static Bool IsRelativeJump(U8 op) {
  return op == OP_JMP || op == OP_JMPF || op == OP_JMPT ||
         op == OP_JMPF_EQ || op == OP_JMPF_NEQ || op == OP_JMPF_LT ||
         op == OP_JMPF_LE;
}

#define BIT_SET(bits, x) ((bits)[(x) >> 3] = (U8)((bits)[(x) >> 3] | (1U << ((x) & 7))))
#define BIT_GET(bits, x) (((bits)[(x) >> 3] >> ((x) & 7)) & 1U)

/* Every position some jump, long jump or loop target can land on */
static void MarkTargets(MLuaFuncState *fs, U8 *t, Size n) {
  MLuaProto *p = fs->Proto;
  const U8 *code = p->Code;
  Size pc;
  for (pc = 0; pc < n; pc += MLuaOpSize((MLuaOpCode)code[pc])) {
    U8 op = code[pc];
    Size target = (Size)-1;
    if (IsRelativeJump(op)) {
      target = (Size)((IPtr)(pc + 2) + (IPtr)(I8)code[pc + 1]);
    } else if (op == OP_LOOP) {
      target = pc + 2 - (Size)code[pc + 1];
    } else if (op == OP_LOADK) {
      U8 k = code[pc + 1];
      if ((fs->PosK[k >> 3] & (1U << (k & 7))) && k < p->ConstantsSize &&
          IsInt(p->Constants[k])) {
        I32 val = MLuaGetIntVal(p->Constants[k]);
        if (pc + 2 < n && code[pc + 2] == OP_JMP_S) {
          target = (Size)((IPtr)(pc + 3) + (IPtr)val);
        } else if (pc + 2 < n && code[pc + 2] == OP_LOOP_S) {
          target = pc + 3 - (Size)(U32)val;
        } else {
          target = (Size)(U32)val;
        }
      }
    }
    if (target < n) {
      BIT_SET(t, target);
    }
  }
}

/* CALL B; ADJUST 0|1 (the ADJUST no jump lands on) fuses to CALL0/CALL1 */
static Bool FusesCall(const U8 *code, Size pc, Size n, const U8 *targets) {
  return code[pc] == OP_CALL && pc + 3 < n && code[pc + 2] == OP_ADJUST &&
         code[pc + 3] <= 1 && !BIT_GET(targets, pc + 2);
}

static void RelaxShortForms(MLuaFuncState *fs) {
  MLuaProto *p = fs->Proto;
  U8 *code;
  U8 *targets;
  Size n, blocks, pc, src, dst, total = 0, i;
  RelaxMap m;
  U8 done[32];

  if (!p || p->CodeSize == 0) {
    return;
  }
  code = p->Code;
  n = p->CodeSize;
  blocks = (n >> 6) + 1;
  /* Scratch (garbage once this returns): 2 bits per code byte (removed
   * bytes, jump targets) plus one counter per 64 bytes -- far below the
   * code buffer itself. */
  m.Ck = (MLuaIdx *)MLuaAllocNC(fs->L, blocks * (sizeof(MLuaIdx) + 16));
  if (!m.Ck) {
    return; /* long forms stay valid */
  }
  m.Bits = (U8 *)(m.Ck + blocks);
  targets = m.Bits + blocks * 8;
  MemSet(m.Bits, 0, blocks * 16);

  for (pc = 0; pc < n;) {
    Size size = MLuaOpSize((MLuaOpCode)code[pc]);
    if (size == 0 || size > n - pc) {
      return; /* malformed: leave the verifier to report it */
    }
    pc += size;
  }
  MarkTargets(fs, targets, n);

  /* A set bit marks one removed byte: a 2-byte instruction that relaxes to
   * one byte marks its first byte; a fused-away ADJUST marks both. */
  for (pc = 0; pc < n;) {
    U8 op = code[pc];
    Size size = MLuaOpSize((MLuaOpCode)op);
    if (size == 2 && FusesCall(code, pc, n, targets)) {
      U8 fused = code[pc + 3] ? OP_CALL1 : OP_CALL0;
      if (ShortEncode((MLuaOpCode)fused, code[pc + 1])) {
        BIT_SET(m.Bits, pc);
      }
      BIT_SET(m.Bits, pc + 2);
      BIT_SET(m.Bits, pc + 3);
      pc += 4;
      continue;
    }
    if (size == 2 && ShortEncode((MLuaOpCode)op, code[pc + 1])) {
      BIT_SET(m.Bits, pc);
    }
    pc += size;
  }
  for (i = 0; i < blocks; i++) {
    Size j;
    m.Ck[i] = (MLuaIdx)total;
    for (j = 0; j < 8; j++) {
      total += Pop8(m.Bits[i * 8 + j]);
    }
  }
  if (total == 0) {
    return;
  }

  /* Code-position constants, computed against the old layout. Each is
   * private to one LOADK (see MLuaAddConstant), rewritten exactly once. */
  MemSet(done, 0, sizeof(done));
  for (pc = 0; pc < n; pc += MLuaOpSize((MLuaOpCode)code[pc])) {
    U8 k;
    I32 val;
    if (code[pc] != OP_LOADK) {
      continue;
    }
    k = code[pc + 1];
    if (!(fs->PosK[k >> 3] & (1U << (k & 7))) ||
        (done[k >> 3] & (1U << (k & 7))) || k >= p->ConstantsSize ||
        !IsInt(p->Constants[k])) {
      continue;
    }
    done[k >> 3] = (U8)(done[k >> 3] | (1U << (k & 7)));
    val = MLuaGetIntVal(p->Constants[k]);
    if (pc + 2 < n && (code[pc + 2] == OP_JMP_S || code[pc + 2] == OP_LOOP_S)) {
      Size origin = pc + 3;
      if (code[pc + 2] == OP_JMP_S) {
        Size target = (Size)((IPtr)origin + (IPtr)val);
        val = (I32)((IPtr)NewPos(&m, target) - (IPtr)NewPos(&m, origin));
      } else {
        Size target = origin - (Size)(U32)val;
        val = (I32)(NewPos(&m, origin) - NewPos(&m, target));
      }
    } else {
      val = (I32)NewPos(&m, (Size)(U32)val); /* absolute loop target */
    }
    p->Constants[k] = MakeInt(val);
  }

  /* Rewrite in place: dst never passes src, and each instruction is read
   * into locals before its (possibly overlapping) store. */
  for (src = 0, dst = 0; src < n;) {
    U8 op = code[src];
    Size size = MLuaOpSize((MLuaOpCode)op);
    if (size == 2 && FusesCall(code, src, n, targets)) {
      U8 b = code[src + 1];
      U8 fused = code[src + 3] ? OP_CALL1 : OP_CALL0;
      U8 shortOp = ShortEncode((MLuaOpCode)fused, b);
      if (shortOp) {
        code[dst++] = shortOp;
      } else {
        code[dst] = fused;
        code[dst + 1] = b;
        dst += 2;
      }
      src += 4; /* the ADJUST is folded into the call */
      continue;
    }
    if (size == 2) {
      U8 b = code[src + 1];
      U8 shortOp = ShortEncode((MLuaOpCode)op, b);
      if (shortOp) {
        code[dst++] = shortOp;
      } else {
        if (IsRelativeJump(op)) {
          Size target = (Size)((IPtr)(src + 2) + (IPtr)(I8)b);
          b = (U8)(I8)((IPtr)NewPos(&m, target) - (IPtr)(dst + 2));
        } else if (op == OP_LOOP) {
          Size target = src + 2 - (Size)b;
          b = (U8)((dst + 2) - NewPos(&m, target));
        }
        code[dst] = op;
        code[dst + 1] = b;
        dst += 2;
      }
    } else {
      code[dst++] = op;
    }
    src += size;
  }
  p->CodeSize = (MLuaIdx)dst;

#if MLUA_ENABLE_LINEINFO
  /* Remap the delta-coded line map in place: every new PC delta is at most
   * the old one, so no entry's encoding grows past what it replaces. */
  {
    Size r = 0, w = 0, oldPC = 0, prevNew = 0;
    while (r < p->LineMapSize) {
      Size dPC, dLine, newPC;
      r += VarintDecode(p->LineMap + r, &dPC);
      r += VarintDecode(p->LineMap + r, &dLine);
      oldPC += dPC;
      newPC = NewPos(&m, oldPC > n ? n : oldPC);
      w += VarintEncode(newPC - prevNew, p->LineMap + w);
      w += VarintEncode(dLine, p->LineMap + w);
      prevNew = newPC;
    }
    p->LineMapSize = (U32)w;
  }
#endif
}

void MLuaRelaxCode(MLuaFuncState *fs) {
  MLuaProto *p = fs->Proto;
  if (!p) {
    return;
  }
  RelaxShortForms(fs);
  /* The function is complete: release the grow slack of its buffers (the
   * code shrank too). In place, so compiling never needs old and new
   * copies live at once. */
  MLuaAllocShrinkTail(fs->L, p->Code, p->CodeSize);
  MLuaAllocShrinkTail(fs->L, p->Constants,
                      (Size)p->ConstantsSize * sizeof(MLuaValue));
#if MLUA_ENABLE_LINEINFO
  MLuaAllocShrinkTail(fs->L, p->LineMap, p->LineMapSize);
#endif
  fs->CodeCap = p->CodeSize;
  fs->ConstantsCap = p->ConstantsSize;
#if MLUA_ENABLE_LINEINFO
  fs->LineMapCap = p->LineMapSize;
#endif
}

/* ========================================================================== */
/* Opcode Names                                                               */
/* ========================================================================== */

/* Only the MLUA_PROFILE_OPS dump consumes these strings; as an exported
 * symbol the table would otherwise survive linkers that run without
 * --gc-sections/LTO, so the guard makes its removal unconditional. */
#if MLUA_PROFILE_OPS
const char *MLuaOpName(MLuaOpCode op) {
  static const char *const names[OP_COUNT] = {
      [OP_NOP] = "NOP",
      [OP_LOADNIL] = "LOADNIL",
      [OP_LOADTRUE] = "LOADTRUE",
      [OP_LOADFALSE] = "LOADFALSE",
      [OP_CLEARLOCAL] = "CLEARLOCAL",
      [OP_GETLOCAL_CLEAR] = "GETLOCAL_CLEAR",
      [OP_LOADINT] = "LOADINT",
      [OP_LOADK] = "LOADK",
      [OP_LOADKX] = "LOADKX",
      [OP_CALL0] = "CALL0",
      [OP_CALL1] = "CALL1",
      [OP_INTRINSIC] = "INTRINSIC",
      [OP_GETLOCAL] = "GETLOCAL",
      [OP_SETLOCAL] = "SETLOCAL",
      [OP_GETUPVAL] = "GETUPVAL",
      [OP_SETUPVAL] = "SETUPVAL",
      [OP_GETGLOBAL] = "GETGLOBAL",
      [OP_SETGLOBAL] = "SETGLOBAL",
      [OP_POP] = "POP",
      [OP_DUP] = "DUP",
      [OP_SWAP] = "SWAP",
      [OP_CLOSE] = "CLOSE",
      [OP_ADJUST] = "ADJUST",
      [OP_APPENDM] = "APPENDM",
      [OP_CALLM] = "CALLM",
      [OP_NEWTABLE] = "NEWTABLE",
      [OP_GETTABLE] = "GETTABLE",
      [OP_SETTABLE] = "SETTABLE",
      [OP_APPEND] = "APPEND",
      [OP_GETGLOBAL_K] = "GETGLOBAL_K",
      [OP_GETTABLE_LL] = "GETTABLE_LL",
      [OP_SETTABLE_LL] = "SETTABLE_LL",
      [OP_SETTABLE_POP] = "SETTABLE_POP",
      [OP_NOT] = "NOT",
      [OP_EQ] = "EQ",
      [OP_LT] = "LT",
      [OP_LE] = "LE",
      [OP_NEQ] = "NEQ",
      [OP_ADD] = "ADD",
      [OP_SUB] = "SUB",
      [OP_MUL] = "MUL",
      [OP_DIV] = "DIV",
      [OP_MOD] = "MOD",
      [OP_POW] = "POW",
      [OP_UNM] = "UNM",
      [OP_LEN] = "LEN",
      [OP_JMP] = "JMP",
      [OP_JMPF] = "JMPF",
      [OP_JMPT] = "JMPT",
      [OP_LOOP] = "LOOP",
      [OP_JMP_S] = "JMP_S",
      [OP_LOOP_S] = "LOOP_S",
      [OP_NLOOP_PREP] = "NLOOP_PREP",
      [OP_NLOOP_STEP] = "NLOOP_STEP",
      [OP_GLOOP_CALL] = "GLOOP_CALL",
      [OP_GLOOP_STEP] = "GLOOP_STEP",
      [OP_CLOSURE] = "CLOSURE",
      [OP_CLOSURE_S] = "CLOSURE_S",
      [OP_CALL] = "CALL",
      [OP_RET] = "RET",
      [OP_RET0] = "RET0",
      [OP_RET1] = "RET1",
      [OP_VARARG] = "VARARG",
      [OP_TAILCALL] = "TAILCALL",
      [OP_CONCAT] = "CONCAT",
      [OP_ADD_SET] = "ADD_SET",
      [OP_GETLOCAL2] = "GETLOCAL2",
      [OP_SETGLOBAL_K] = "SETGLOBAL_K",
      [OP_JMPF_LE] = "JMPF_LE",
      [OP_JMPF_LT] = "JMPF_LT",
      [OP_JMPF_NEQ] = "JMPF_NEQ",
      [OP_JMPF_EQ] = "JMPF_EQ",
      [OP_SELF_K] = "SELF_K",
      [OP_SETFIELD_K_POP] = "SETFIELD_K_POP",
      [OP_SETFIELD_K] = "SETFIELD_K",
      [OP_GETFIELD_K] = "GETFIELD_K",
  };

  if ((unsigned)op < (unsigned)OP_COUNT && names[op]) {
    return names[op];
  }
  if ((unsigned)op <= 0xFFU && ShortFamilyOf((U8)op)) {
    return names[ShortFamilyOf((U8)op)->Canon]; /* see MLuaDumpOpProfile */
  }
  return "UNKNOWN";
}
#endif /* MLUA_PROFILE_OPS */

/* ========================================================================== */
/* Line Number Info                                                           */
/* ========================================================================== */

/* Track current line and add to LineMap */
MLUA_STATIC_ASSERT(MLUA_LINE_MAX <= (Size)0xFFFFFFFFUL,
                   "MLUA_LINE_T wider than the 32-bit line-map deltas");

void MLuaEmitLine(MLuaFuncState *fs, Size line) {
  MLuaProto *p = fs->Proto;

  /* Set LineDefined on first call (function's starting line) */
  if (p->LineDefined == 0 && line > 0) {
    p->LineDefined =
        (MLUA_LINE_T)(line > MLUA_LINE_MAX ? MLUA_LINE_MAX : line);
#if MLUA_ENABLE_LINEINFO
    /* The map's line deltas start from LineDefined, not 0: the first entry
     * is then usually a 1-byte 0 and the map is position-independent */
    fs->MapLine = p->LineDefined;
#endif
  }

  /* Skip if same line as last entry */
  if (line == fs->LastLine && line > 0) {
    return;
  }
  fs->LastLine = line;

#if MLUA_ENABLE_LINEINFO
  {
    Size currentPC = p->CodeSize; /* PC where next bytecode is emitted */

    /* Saturate: once the PC or line outgrows MLUA_LINE_T the map keeps its
     * prefix and MLuaGetLine reports the last recorded line from there. */
    if (currentPC > MLUA_LINE_MAX || line > MLUA_LINE_MAX) {
      return;
    }

    U8 pair[2 * ((sizeof(Size) * 8 + 6) / 7)];
    Size bytes, needed;
    /* Pairs are deltas from the previous entry: PCs only grow, lines move
     * either way (zigzag). Most pairs encode in two bytes. */
    /* 32-bit wrapping zigzag: a bijection on U32, so any two lines
     * (MLUA_LINE_MAX <= 0xFFFFFFFF on every target) round-trip exactly and
     * the bytes are the same on every word size */
    U32 d32 = (U32)line - (U32)fs->MapLine;
    Size dLine = (Size)((d32 << 1) ^ (U32)(0U - (d32 >> 31)));
    /* A retracted fusion can leave CodeSize below the last entry's PC; the
     * entry then starts at that PC (keeps the map monotonic). */
    bytes = VarintEncode(currentPC > fs->MapPC ? currentPC - fs->MapPC : 0,
                         pair);
    bytes += VarintEncode(dLine, pair + bytes);
    if (!MLuaSizeAdd(p->LineMapSize, bytes, &needed) ||
        needed > (Size)0x7FFFFFFFU) {
      return; /* map full; later lines degrade like an alloc failure */
    }
    if (needed > fs->LineMapCap) {
      Size cap = fs->LineMapCap ? fs->LineMapCap : 16;
      U8 *map;
      while (cap < needed) {
        if (!MLuaSizeMul(cap, 2, &cap)) {
          return;
        }
      }
      map = MLuaAllocNC(fs->L, cap);
      if (!map) {
        return;
      }
      if (p->LineMapSize) {
        MemCpy(map, p->LineMap, p->LineMapSize);
      }
      p->LineMap = map;
      fs->LineMapCap = cap;
    }
    MemCpy(p->LineMap + p->LineMapSize, pair, bytes);
    p->LineMapSize = (U32)needed;
    fs->MapPC = currentPC;
    fs->MapLine = line;
  }
#endif
}

/* Get line number for a given PC offset using LineMap */
#if MLUA_ENABLE_LINEINFO
Bool MLuaReadLineMap(MLuaProto *p, Size *offset, Size *pc, Size *line) {
  Size dPC, dLine;
  if (*offset >= p->LineMapSize) {
    return FALSE;
  }
  *offset += VarintDecode(p->LineMap + *offset, &dPC);
  *offset += VarintDecode(p->LineMap + *offset, &dLine);
  *pc += dPC;
  *line = (Size)(U32)((U32)*line +
                      (((U32)dLine >> 1) ^ (U32)(0U - ((U32)dLine & 1))));
  return TRUE;
}
#endif

Size MLuaGetLine(MLuaProto *p, Size pc) {
#if MLUA_ENABLE_LINEINFO
  Size line = p->LineDefined;
  Size off = 0, entryPC = 0, entryLine = p->LineDefined;
  while (MLuaReadLineMap(p, &off, &entryPC, &entryLine)) {
    if (entryPC > pc) {
      break;
    }
    line = entryLine;
  }
  return line;
#else
  UNUSED(pc);
  UNUSED(p);
  return 0;
#endif
}
