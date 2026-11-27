/*
 * MicroLua - MLuaUndump.c
 * Portable bytecode deserialization.
 */

#include "MLuaUndump.h"
#include "MLuaDump.h"
#include "MLuaString.h"
#include "MLuaTable.h"
#include "MLuaVerify.h"
#if MLUA_FLOAT_BITS < 64
#include "MLuaFloatBits.h" /* boundary conversion; not needed for binary64 */
#endif

#define BC_MAX_CODE_SIZE ((U32)0x01000000)
#define BC_MAX_COUNT ((U32)0x00100000)

typedef struct {
  MLuaState *L;
  const U8 *Data;
  Size Len;
  Size Pos;
  Size Budget;
  Size Charged;
  int Endian;
  const char *Error;
  MLuaValue *Pool; /* the chunk's string pool (scratch; garbage after load) */
  U32 PoolCount;
  Bool InPlace; /* code and line maps stay in Data (execute in place) */
  Bool Refs;    /* MLUA_BC_FLAG_PROTOREFS: child records may be shared */
  Bool Sealed;  /* MLUA_BC_FLAG_SEALED: builtin constants may appear */
  MLuaProto **Loaded; /* records read so far, preorder (scratch) */
  U32 LoadedCount;
  U32 LoadedCap;
} BCReader;

static Bool Charge(BCReader *r, Size bytes) {
  if (r->Charged > r->Budget || bytes > r->Budget - r->Charged) {
    r->Error = MLUA_E(80, "bytecode allocation budget exceeded");
    return FALSE;
  }
  r->Charged += bytes;
  return TRUE;
}

static void Fail(BCReader *r, const char *msg) {
  if (!r->Error) {
    r->Error = msg;
  }
}

static Bool Need(BCReader *r, Size n) {
  if (r->Error) {
    return FALSE;
  }
  if (n > r->Len || r->Pos > r->Len - n) {
    Fail(r, MLUA_E(71, "truncated bytecode"));
    return FALSE;
  }
  return TRUE;
}

static U8 ReadU8(BCReader *r) {
  if (!Need(r, 1)) {
    return 0;
  }
  return r->Data[r->Pos++];
}

/* Unsigned LEB128 limited to 32 bits: at most 5 bytes, no bits above 31.
 * Over-long encodings are rejected so every value has one spelling. */
static U32 ReadVarFrom(BCReader *r, const U8 *data, Size len, Size *pos) {
  U32 value = 0;
  unsigned shift = 0;
  for (;;) {
    U8 b;
    if (r->Error) {
      return 0;
    }
    if (*pos >= len) {
      Fail(r, MLUA_E(71, "truncated bytecode"));
      return 0;
    }
    b = data[(*pos)++];
    if (shift == 28 && (b & 0xF0)) {
      Fail(r, MLUA_E(72, "invalid bytecode varint"));
      return 0;
    }
    value |= (U32)(b & 0x7F) << shift;
    if (!(b & 0x80)) {
      if (b == 0 && shift != 0) {
        Fail(r, MLUA_E(72, "invalid bytecode varint"));
        return 0;
      }
      return value;
    }
    shift += 7;
  }
}

static U32 ReadVar(BCReader *r) {
  return ReadVarFrom(r, r->Data, r->Len, &r->Pos);
}

static U64 ReadU64(BCReader *r) {
  U64 value = 0;
  int i;
  if (!Need(r, 8)) {
    return 0;
  }
  if (r->Endian == MLUA_BYTECODE_ENDIAN_BIG) {
    for (i = 0; i < 8; i++) {
      value = (value << 8) | (U64)r->Data[r->Pos++];
    }
  } else {
    for (i = 0; i < 8; i++) {
      value |= ((U64)r->Data[r->Pos++]) << (i * 8);
    }
  }
  return value;
}

static double ReadNumber(BCReader *r) {
#if MLUA_FLOAT_BITS < 64
  /* Narrow canonical binary64 from the wire to the native (narrow) float. */
  return (double)mlua_bits64_to_f(ReadU64(r));
#else
  union {
    double d;
    U64 u;
  } conv;
  conv.u = ReadU64(r);
  return conv.d;
#endif
}

static Bool ReadBytes(BCReader *r, U8 *out, Size len) {
  if (!Need(r, len)) {
    return FALSE;
  }
  MemCpy(out, r->Data + r->Pos, len);
  r->Pos += len;
  return TRUE;
}

static MLuaValue PoolString(BCReader *r, U32 index) {
  if (r->Error) {
    return MLUA_NIL;
  }
  if (index >= r->PoolCount) {
    Fail(r, MLUA_E(73, "invalid bytecode string index"));
    return MLUA_NIL;
  }
  return r->Pool[index];
}

static Bool ReadPool(BCReader *r) {
  U32 count = ReadVar(r), i;
  if (r->Error) {
    return FALSE;
  }
  if (count == 0) {
    return TRUE;
  }
  /* Every pooled string costs at least its length byte, which bounds the
   * scratch array by the input size before anything is allocated. */
  if (count > BC_MAX_COUNT || (Size)count > r->Len - r->Pos) {
    Fail(r, MLUA_E(74, "bytecode string pool too large"));
    return FALSE;
  }
  if (!Charge(r, sizeof(MLuaGCHeader) + (Size)count * sizeof(MLuaValue))) {
    return FALSE;
  }
  r->Pool = (MLuaValue *)MLuaAllocNC(r->L, (Size)count * sizeof(MLuaValue));
  if (!r->Pool) {
    Fail(r, MLUA_E(75, "out of memory loading bytecode"));
    return FALSE;
  }
  for (i = 0; i < count; i++) {
    U32 len = ReadVar(r);
    Size charge;
    if (r->Error) {
      return FALSE;
    }
    if (len > BC_MAX_CODE_SIZE) {
      Fail(r, MLUA_E(76, "bytecode string too large"));
      return FALSE;
    }
    if (!Need(r, (Size)len)) {
      return FALSE;
    }
    /* Short strings are immediates: only heap strings cost memory */
    if (len > MLUA_SHORTSTR_MAX &&
        (!MLuaSizeAdd((Size)len,
                      sizeof(MLuaGCHeader) + sizeof(MLuaStringHeader) + 1,
                      &charge) ||
         !Charge(r, charge))) {
      return FALSE;
    }
    r->Pool[i] = MLuaStringNew(r->L, (const char *)(r->Data + r->Pos),
                               (Size)len);
    if (IsNil(r->Pool[i])) {
      Fail(r, MLUA_E(75, "out of memory loading bytecode"));
      return FALSE;
    }
    r->Pos += (Size)len;
    r->PoolCount = i + 1;
  }
  return TRUE;
}

static MLuaValue ReadConstant(BCReader *r) {
  U8 tag = ReadU8(r);

  switch (tag) {
  case MLUA_BC_K_NIL:
    return MLUA_NIL;
  case MLUA_BC_K_FALSE:
    return MLUA_FALSE;
  case MLUA_BC_K_TRUE:
    return MLUA_TRUE;
  case MLUA_BC_K_INT: {
    U32 z = ReadVar(r);
    I32 value = (I32)((z >> 1) ^ (U32)(0U - (z & 1))); /* zigzag */
#if MLUA_PTR_SIZE == 4
    /* A hostile chunk can select only full-width values, forcing every
     * constant into a heap box on the alignment-tagged representation. */
    if (!Charge(r, sizeof(MLuaGCHeader) + sizeof(I32) +
                       MLUA_ALIGNMENT - 1)) {
      return MLUA_NIL;
    }
#endif
    return MLuaMakeInt(r->L, value);
  }
  case MLUA_BC_K_FLOAT: {
    double value = ReadNumber(r);
#if MLUA_PTR_SIZE == 4
    /* Numbers are heap objects on 32-bit targets (integral values may use a
     * smaller representation, so charging the worst case is conservative). */
    if (!Charge(r, sizeof(MLuaGCHeader) + sizeof(MLUA_FLOAT) +
                       MLUA_ALIGNMENT - 1)) {
      return MLUA_NIL;
    }
#endif
    /* A FLOAT record is a float even when integral (2.0 stays a float:
     * MLuaMakeNumber would demote it to the integer 2) */
    return MLuaMakeFloat(r->L, value);
  }
  case MLUA_BC_K_STRING:
    return PoolString(r, ReadVar(r));
  case MLUA_BC_K_BUILTIN: {
    /* A sealed library function by name, bound in this (sealed) state */
    U32 lib = ReadVar(r);
    U32 name = ReadVar(r);
    MLuaValue scope, v;
    if (r->Error) {
      return MLUA_NIL;
    }
    if (!r->Sealed) {
      Fail(r, MLUA_E(77, "invalid bytecode constant tag"));
      return MLUA_NIL;
    }
    scope = r->L->SealedNames;
    if (lib) {
      scope = MLuaTableRawGet(r->L, scope, PoolString(r, lib - 1));
      if (!IsTable(scope) ||
          !(MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(scope))->NodeState &
            MLUA_TABLE_GUARDED)) {
        scope = MLUA_NIL;
      }
    }
    v = IsNil(scope) ? MLUA_NIL
                     : MLuaTableRawGet(r->L, scope, PoolString(r, name));
    if (r->Error) {
      return MLUA_NIL;
    }
    if (!IsLightFunc(v)) {
      Fail(r, MLUA_E(78, "bytecode needs a sealed library function this state lacks"));
      return MLUA_NIL;
    }
    return v;
  }
  default:
    Fail(r, MLUA_E(77, "invalid bytecode constant tag"));
    return MLUA_NIL;
  }
}

/* Validate a delta-coded line map in place (canonical varints, totals
 * within MLUA_LINE_MAX) so MLuaReadLineMap can stay an unchecked decoder. */
static Bool CheckLineMap(BCReader *r, const U8 *map, Size size, U32 line) {
  Size off = 0;
  U32 pc = 0; /* lines start from the proto's LineDefined */
  while (off < size) {
    U32 dPC = ReadVarFrom(r, map, size, &off);
    U32 dLine = ReadVarFrom(r, map, size, &off);
    if (r->Error) {
      return FALSE;
    }
    /* Lines are 32-bit wrapping zigzag deltas (see MLuaEmitLine) */
    line += (dLine >> 1) ^ (U32)(0U - (dLine & 1));
    if (dPC > (U32)MLUA_LINE_MAX - pc || line > (U32)MLUA_LINE_MAX) {
      Fail(r, MLUA_E(79, "invalid bytecode line map"));
      return FALSE;
    }
    pc += dPC;
  }
  return TRUE;
}

/*
 * One proto record: every section size comes first, so the whole prototype
 * is allocated as a single packed object before any section is read.
 */
/* Reserve this record's preorder slot (NULL until the record completes) */
static Bool ReserveLoaded(BCReader *r, U32 *slot) {
  if (r->LoadedCount == r->LoadedCap) {
    U32 cap = r->LoadedCap ? r->LoadedCap * 2 : 8;
    MLuaProto **list;
    if (cap > BC_MAX_COUNT ||
        !Charge(r, (Size)cap * sizeof(MLuaProto *))) {
      Fail(r, MLUA_E(80, "bytecode allocation budget exceeded"));
      return FALSE;
    }
    list = (MLuaProto **)MLuaAllocNC(r->L, (Size)cap * sizeof(MLuaProto *));
    if (!list) {
      Fail(r, MLUA_E(75, "out of memory loading bytecode"));
      return FALSE;
    }
    if (r->LoadedCount) {
      MemCpy(list, r->Loaded, (Size)r->LoadedCount * sizeof(MLuaProto *));
    }
    r->Loaded = list; /* the old list is garbage; nothing collects here */
    r->LoadedCap = cap;
  }
  *slot = r->LoadedCount;
  r->Loaded[r->LoadedCount++] = NULL;
  return TRUE;
}

static MLuaProto *ReadProtoBody(BCReader *r, Size depth);

static MLuaProto *ReadProto(BCReader *r, Size depth) {
  U32 slot = 0;
  MLuaProto *p;
  if (depth >= MLUA_UNDUMP_MAX_DEPTH) {
    Fail(r, MLUA_E(81, "bytecode prototype nesting too deep"));
    return NULL;
  }
  if (r->Refs && !ReserveLoaded(r, &slot)) {
    return NULL;
  }
  p = ReadProtoBody(r, depth);
  if (p && r->Refs) {
    r->Loaded[slot] = p;
  }
  return p;
}

static MLuaProto *ReadProtoBody(BCReader *r, Size depth) {
  MLuaProto *p;
  U32 src, lineDefined, codeSize, nK, nUp, nProtos, lmSize, i;
  U8 numParams, numLocals, isVararg, maxStack;
  Size minBytes, packed, lmKept;

  src = ReadVar(r);
  lineDefined = ReadVar(r);
  numParams = ReadU8(r);
  numLocals = ReadU8(r);
  isVararg = ReadU8(r);
  maxStack = ReadU8(r);
  codeSize = ReadVar(r);
  nK = ReadVar(r);
  nUp = ReadVar(r);
  nProtos = ReadVar(r);
  lmSize = ReadVar(r);
  if (r->Error) {
    return NULL;
  }
  if (maxStack == 0 || isVararg > 1 || numLocals < numParams) {
    Fail(r, MLUA_E(82, "invalid bytecode stack size"));
    return NULL;
  }
  if (codeSize > BC_MAX_CODE_SIZE || (Size)codeSize > MLUA_IDX_MAX) {
    Fail(r, MLUA_E(83, "bytecode code section too large"));
    return NULL;
  }
  if (nK > BC_MAX_COUNT || (Size)nK > MLUA_IDX_MAX) {
    Fail(r, MLUA_E(84, "bytecode constant table too large"));
    return NULL;
  }
  if (nUp > 255) {
    Fail(r, MLUA_E(85, "bytecode upvalue table too large"));
    return NULL;
  }
  if (nProtos > 255) {
    Fail(r, MLUA_E(86, "bytecode proto table too large"));
    return NULL;
  }
  if (lmSize > 0x7FFFFFFFU) {
    Fail(r, MLUA_E(87, "bytecode line map too large"));
    return NULL;
  }
  /* Every section byte, constant, descriptor and child record (at least
   * 12 bytes, or a 1-byte reference to a shared one) must still be in the
   * input: refuse before allocating. */
  minBytes = (Size)codeSize + (Size)nK + (Size)nUp + (Size)lmSize +
             (Size)nProtos * (r->Refs ? 1 : 12);
  if (!Need(r, minBytes)) {
    return NULL;
  }
#if MLUA_ENABLE_LINEINFO
  lmKept = lmSize;
#else
  lmKept = 0;
#endif
  packed = r->InPlace ? MLuaPackedProtoBytes(0, nK, nUp, nProtos, 0)
                      : MLuaPackedProtoBytes(codeSize, nK, nUp, nProtos, lmKept);
  {
    Size charge;
    if (packed == (Size)-1 ||
        !MLuaSizeAdd(packed, sizeof(MLuaGCHeader), &charge) ||
        !Charge(r, charge)) {
      if (!r->Error) {
        Fail(r, MLUA_E(80, "bytecode allocation budget exceeded"));
      }
      return NULL;
    }
  }
  p = r->InPlace
          ? MLuaProtoNewPackedExternal(r->L, codeSize, nK, nUp, nProtos, lmKept)
          : MLuaProtoNewPacked(r->L, codeSize, nK, nUp, nProtos, lmKept);
  if (!p) {
    Fail(r, MLUA_E(75, "out of memory loading bytecode"));
    return NULL;
  }
  p->Source = src ? PoolString(r, src - 1) : MLUA_NIL;
  p->LineDefined = (MLUA_LINE_T)(lineDefined > (U32)MLUA_LINE_MAX
                                     ? (U32)MLUA_LINE_MAX
                                     : lineDefined);
  p->NumParams = numParams;
  p->NumLocals = numLocals;
  p->IsVararg = isVararg;
  p->MaxStackSize = maxStack;

  if (r->InPlace) {
    if (!Need(r, (Size)codeSize)) {
      return NULL;
    }
    /* The VM never writes code: the image stays read-only */
    p->Code = codeSize ? (U8 *)(UPtr)(r->Data + r->Pos) : NULL;
    r->Pos += (Size)codeSize;
  } else if (!ReadBytes(r, p->Code, codeSize)) {
    return NULL;
  }
  for (i = 0; i < nK; i++) {
    p->Constants[i] = ReadConstant(r);
    if (r->Error) {
      return NULL;
    }
  }
  for (i = 0; i < nUp; i++) {
    U32 desc = ReadVar(r);
    if (r->Error) {
      return NULL;
    }
    if (desc > 0x1FF) {
      Fail(r, MLUA_E(88, "invalid bytecode upvalue descriptor"));
      return NULL;
    }
    p->Upvalues[i].InStack = (U8)(desc & 1);
    p->Upvalues[i].Index = (U8)(desc >> 1);
  }
  /* The map is stored in its in-memory encoding: check it, then copy */
  if (!Need(r, (Size)lmSize) ||
      !CheckLineMap(r, r->Data + r->Pos, (Size)lmSize,
                    (U32)p->LineDefined)) {
    return NULL;
  }
#if MLUA_ENABLE_LINEINFO
  if (lmSize && r->InPlace) {
    p->LineMap = (U8 *)(UPtr)(r->Data + r->Pos);
  } else if (lmSize) {
    MemCpy(p->LineMap, r->Data + r->Pos, (Size)lmSize);
  }
#endif
  r->Pos += (Size)lmSize;

  for (i = 0; i < nProtos; i++) {
    if (r->Refs) {
      U32 ref = ReadVar(r);
      if (r->Error) {
        return NULL;
      }
      if (ref) {
        /* Shared with an earlier, fully read record. It cannot be one of
         * this record or one of its ancestors: their slots stay NULL until
         * they complete (sharing one would create a cycle). */
        if (ref > r->LoadedCount || !r->Loaded[ref - 1]) {
          Fail(r, MLUA_E(89, "invalid bytecode proto reference"));
          return NULL;
        }
        p->Protos[i] = r->Loaded[ref - 1];
        continue;
      }
    }
    p->Protos[i] = ReadProto(r, depth + 1);
    if (!p->Protos[i]) {
      return NULL;
    }
  }
  return p;
}

static MLuaProto *Undump(MLuaState *L, const char *data, Size len,
                         Bool inPlace);

MLuaProto *MLuaUndump(MLuaState *L, const char *data, Size len) {
  return Undump(L, data, len, FALSE);
}

MLuaProto *MLuaUndumpInPlace(MLuaState *L, const char *data, Size len) {
  return Undump(L, data, len, TRUE);
}

static MLuaProto *Undump(MLuaState *L, const char *data, Size len,
                         Bool inPlace) {
  BCReader r;
  MLuaProto *proto;
  U8 version, flags, floatFormat;

  if (!L) {
    return NULL;
  }
  if (!data && len != 0) {
    L->ErrorMsg = MLUA_E(63, "invalid bytecode buffer");
    return NULL;
  }
  MemSet(&r, 0, sizeof(r));
  r.L = L;
  r.Data = (const U8 *)data;
  r.Len = len;
  r.InPlace = inPlace;
  /* Allocation is bounded linearly by the input. v8 is dense (a minimal
   * proto record is 12 bytes, a constant 1, a pool entry 1), so the factor
   * covers a proto struct per 12 bytes and a value slot per byte. */
  if (len > ((Size)-1 - 1024) / 16) {
    L->ErrorMsg = MLUA_E(64, "bytecode allocation budget too large");
    return NULL;
  }
  r.Budget = len * 16 + 1024;

  if (!Need(&r, MLUA_BYTECODE_HEADER_SIZE)) {
    L->ErrorMsg = r.Error;
    return NULL;
  }

  if (ReadU8(&r) != 0x1B || ReadU8(&r) != 'M' || ReadU8(&r) != 'L' ||
      ReadU8(&r) != 'u') {
    L->ErrorMsg = MLUA_E(65, "bad bytecode magic");
    return NULL;
  }

  version = ReadU8(&r);
  r.Endian = ReadU8(&r);
  flags = ReadU8(&r);
  floatFormat = ReadU8(&r);

  if (version != MLUA_BYTECODE_VERSION) {
    L->ErrorMsg = MLUA_E(66, "unsupported bytecode version");
    return NULL;
  }
  if (r.Endian != MLUA_BYTECODE_ENDIAN_LITTLE &&
      r.Endian != MLUA_BYTECODE_ENDIAN_BIG) {
    L->ErrorMsg = MLUA_E(67, "unsupported bytecode endianness");
    return NULL;
  }
  r.Refs = (flags & MLUA_BC_FLAG_PROTOREFS) != 0;
  r.Sealed = (flags & MLUA_BC_FLAG_SEALED) != 0;
  if (r.Sealed && IsNil(L->SealedNames)) {
    L->ErrorMsg = MLUA_E(68, "bytecode requires sealed libraries");
    return NULL;
  }
  if ((flags & ~MLUA_BC_FLAGS_KNOWN) != 0 ||
      floatFormat != MLUA_BYTECODE_FLOAT_IEEE754) {
    L->ErrorMsg = MLUA_E(69, "unsupported bytecode format");
    return NULL;
  }
  if (!ReadPool(&r)) {
    L->ErrorMsg = r.Error ? r.Error : "invalid bytecode";
    return NULL;
  }

  proto = ReadProto(&r, 0);
  if (!proto) {
    L->ErrorMsg = r.Error ? r.Error : "invalid bytecode";
    return NULL;
  }
  if (r.Pos != r.Len) {
    L->ErrorMsg = MLUA_E(70, "trailing data after bytecode chunk");
    return NULL;
  }
  if (!MLuaVerifyProto(L, proto)) {
    return NULL;
  }
  return proto;
}
