/*
 * MicroLua - MLuaDump.c
 * Portable bytecode serialization (format v8).
 *
 * Chunk layout (every count, length and index is an unsigned LEB128 varint;
 * the only fixed-width field is a float constant's 8 canonical binary64
 * bytes, in the header's byte order):
 *
 *   header   1B 'M' 'L' 'u', version, endian, flags (0), float format
 *   strings  count, then per string: length, bytes. Each distinct string
 *            the chunk references (source names and string constants)
 *            is stored ONCE; protos refer to it by index.
 *   proto    source (0 = nil, else string index + 1), line defined,
 *            params, locals, vararg, max stack (one byte each),
 *            code size, constant count, upvalue count, child count and
 *            line-map byte count -- all sizes first, so the loader
 *            allocates one packed prototype up front -- then
 *            the code bytes,
 *            the constants (tag byte; int = zigzag varint, float = 8
 *            bytes, string = pool index),
 *            per upvalue a varint (Index << 1 | InStack),
 *            the line map exactly as MLuaProto holds it (delta-coded
 *            pc/line pairs starting from pc 0 and the line defined, see
 *            MLuaEmitLine),
 *            and finally the child records (with header flag
 *            MLUA_BC_FLAG_PROTOREFS each is prefixed by a varint: 0 = a
 *            record follows, k = share the chunk's k-th record, preorder)
 *
 * The line map and code are stored in their in-memory encoding, so a
 * loader copies them verbatim.
 */

#include "MLuaDump.h"
#include "MLuaFunc.h"
#include "MLuaInternal.h"
#include "MLuaString.h"
#include "MLuaTable.h"
#if MLUA_FLOAT_BITS < 64
#include "MLuaFloatBits.h" /* boundary conversion; not needed for binary64 */
#endif

#if MLUA_ENABLE_DUMP

typedef struct {
  char *Buf;
  Size Cap;
  Size Pos; /* (Size)-1 once the size overflowed */
  int Endian;
  MLuaValue *Pool; /* distinct strings, first-occurrence order */
  Size PoolCount;
  Bool Strip;
  Bool Sealed;        /* MLUA_BC_FLAG_SEALED */
  Bool Unnamed;       /* a function constant with no sealed name */
  MLuaState *L;
  Bool Refs;          /* MLUA_BC_FLAG_PROTOREFS: duplicates found */
  MLuaProto **Seen;   /* proto records written so far, preorder */
  Size SeenCount;
} DumpState;

static void DumpByte(DumpState *d, U8 b) {
  if (d->Pos == (Size)-1) {
    return;
  }
  if (d->Buf && d->Pos < d->Cap) {
    d->Buf[d->Pos] = (char)b;
  }
  d->Pos++;
}

static void DumpBytes(DumpState *d, const U8 *data, Size len) {
  Size end;
  if (d->Pos == (Size)-1) {
    return;
  }
  if (d->Buf && d->Pos < d->Cap) {
    Size writable = MIN(len, d->Cap - d->Pos);
    MemCpy(d->Buf + d->Pos, data, writable);
  }
  d->Pos = MLuaSizeAdd(d->Pos, len, &end) ? end : (Size)-1;
}

static void DumpVar(DumpState *d, Size v) {
  U8 tmp[(sizeof(Size) * 8 + 6) / 7];
  DumpBytes(d, tmp, VarintEncode(v, tmp));
}

static void DumpNumber(DumpState *d, double num) {
  U64 u;
  int i;
#if MLUA_FLOAT_BITS < 64
  /* Widen the native (narrow) float to canonical binary64 for the wire. */
  u = mlua_f_to_bits64((MLUA_FLOAT)num);
#else
  union {
    double d;
    U64 u;
  } conv;
  conv.d = num;
  u = conv.u;
#endif
  for (i = 0; i < 8; i++) {
    int shift = (d->Endian == MLUA_BYTECODE_ENDIAN_BIG) ? (56 - i * 8) : (i * 8);
    DumpByte(d, (U8)(u >> shift));
  }
}

/* Index of a pooled string (always present: CollectStrings ran first) */
static Size PoolIndex(const DumpState *d, MLuaValue s) {
  Size i;
  for (i = 0; i < d->PoolCount; i++) {
    if (d->Pool[i] == s) { /* interned: equal contents => equal values */
      break;
    }
  }
  return i;
}

static void PoolAdd(DumpState *d, MLuaValue s) {
  if (PoolIndex(d, s) == d->PoolCount) {
    d->Pool[d->PoolCount++] = s;
  }
}

static Size CountProtos(MLuaProto *p) {
  Size i, n = 1;
  for (i = 0; i < p->ProtosSize; i++) {
    n += CountProtos(p->Protos[i]);
  }
  return n;
}

static Bool ConstSame(MLuaValue a, MLuaValue b) {
  if (a == b) {
    return TRUE;
  }
  if (IsInt(a) || IsInt(b)) { /* 32-bit targets box wide ints */
    return IsInt(a) && IsInt(b) && MLuaGetIntVal(a) == MLuaGetIntVal(b);
  }
  if (MLuaIsNumber(a) && MLuaIsNumber(b)) { /* boxed floats: same bits */
    double x = MLuaToNumber(a), y = MLuaToNumber(b);
    return MemCmp(&x, &y, sizeof(x)) == 0;
  }
  return FALSE; /* strings are interned: equal contents => equal values */
}

/* Would a and b dump to the same record (children included)? */
static Bool ProtoSame(const DumpState *d, MLuaProto *a, MLuaProto *b) {
  Size i;
  if (a == b) {
    return TRUE;
  }
  if (a->CodeSize != b->CodeSize || a->ConstantsSize != b->ConstantsSize ||
      a->UpvaluesSize != b->UpvaluesSize || a->ProtosSize != b->ProtosSize ||
      a->NumParams != b->NumParams || a->NumLocals != b->NumLocals ||
      a->IsVararg != b->IsVararg || a->MaxStackSize != b->MaxStackSize ||
      MemCmp(a->Code, b->Code, (Size)a->CodeSize) != 0) {
    return FALSE;
  }
  if (!d->Strip) {
    if (a->Source != b->Source || a->LineDefined != b->LineDefined) {
      return FALSE;
    }
#if MLUA_ENABLE_LINEINFO
    if (a->LineMapSize != b->LineMapSize ||
        MemCmp(a->LineMap, b->LineMap, (Size)a->LineMapSize) != 0) {
      return FALSE;
    }
#endif
  }
  for (i = 0; i < a->ConstantsSize; i++) {
    if (!ConstSame(a->Constants[i], b->Constants[i])) {
      return FALSE;
    }
  }
  for (i = 0; i < a->UpvaluesSize; i++) {
    if (a->Upvalues[i].Index != b->Upvalues[i].Index ||
        a->Upvalues[i].InStack != b->Upvalues[i].InStack) {
      return FALSE;
    }
  }
  for (i = 0; i < a->ProtosSize; i++) {
    if (!ProtoSame(d, a->Protos[i], b->Protos[i])) {
      return FALSE;
    }
  }
  return TRUE;
}

/* 1 + the index of an already-written record equal to p, or 0 */
static Size SeenRef(const DumpState *d, MLuaProto *p) {
  Size i;
  for (i = 0; i < d->SeenCount; i++) {
    if (ProtoSame(d, d->Seen[i], p)) {
      return i + 1;
    }
  }
  return 0;
}

static void DumpProto(DumpState *d, MLuaProto *p);

/* Bytes p's record (children included, unshared) takes */
static Size RecordSize(const DumpState *d, MLuaProto *p) {
  DumpState s;
  MemCpy(&s, d, sizeof(s)); /* not `s = *d`: that lowers to libc memcpy */
  s.Buf = NULL;
  s.Pos = 0;
  s.Refs = FALSE;
  s.Seen = NULL;
  DumpProto(&s, p);
  return s.Pos == (Size)-1 ? 0 : s.Pos;
}

/* The dump's preorder walk without output: records which protos it would
 * write and adds up the bytes sharing would save */
static Size FindShared(DumpState *d, MLuaProto *p) {
  Size i, saved = 0;
  d->Seen[d->SeenCount++] = p;
  for (i = 0; i < p->ProtosSize; i++) {
    if (SeenRef(d, p->Protos[i])) {
      saved += RecordSize(d, p->Protos[i]);
    } else {
      saved += FindShared(d, p->Protos[i]);
    }
  }
  return saved;
}

/*
 * The sealed name of a library-function constant (MLuaSealLibraries bound
 * it at compile time): *lib = its library's name (nil for a global),
 * *name = its field. FALSE when the state has no such binding.
 */
static Bool BuiltinName(MLuaState *L, MLuaValue fn, MLuaValue *lib,
                        MLuaValue *name) {
  MLuaValue k = MLUA_NIL, v = MLUA_NIL;
  if (IsNil(L->SealedNames)) {
    return FALSE;
  }
  for (;;) { /* globals first: print, type, ... */
    k = MLuaTableNext(L, L->SealedNames, k, &v);
    if (IsNil(k)) {
      break;
    }
    if (v == fn && IsAnyString(k)) {
      *lib = MLUA_NIL;
      *name = k;
      return TRUE;
    }
  }
  for (k = MLUA_NIL;;) { /* then the sealed library tables */
    k = MLuaTableNext(L, L->SealedNames, k, &v);
    if (IsNil(k)) {
      return FALSE;
    }
    if (IsAnyString(k) && IsTable(v) &&
        (MLUA_TABLEHEADER((MLuaGCHeader *)GetPtr(v))->NodeState &
         MLUA_TABLE_GUARDED)) {
      MLuaValue fk = MLUA_NIL, fv = MLUA_NIL;
      for (;;) {
        fk = MLuaTableNext(L, v, fk, &fv);
        if (IsNil(fk)) {
          break;
        }
        if (fv == fn && IsAnyString(fk)) {
          *lib = k;
          *name = fk;
          return TRUE;
        }
      }
    }
  }
}

static Size CountStringSlots(MLuaProto *p) {
  Size i, n = IsAnyString(p->Source) ? 1 : 0;
  for (i = 0; i < p->ConstantsSize; i++) {
    n += IsAnyString(p->Constants[i]) ? 1 : 0;
    n += IsLightFunc(p->Constants[i]) ? 2 : 0; /* library + name */
  }
  for (i = 0; i < p->ProtosSize; i++) {
    n += CountStringSlots(p->Protos[i]);
  }
  return n;
}

static void CollectStrings(DumpState *d, MLuaProto *p) {
  Size i, pc;
  if (!d->Strip && IsAnyString(p->Source)) {
    PoolAdd(d, p->Source);
  }
  for (i = 0; i < p->ConstantsSize; i++) {
    if (IsAnyString(p->Constants[i])) {
      PoolAdd(d, p->Constants[i]);
    } else if (IsLightFunc(p->Constants[i])) {
      MLuaValue lib, name;
      d->Sealed = TRUE;
      if (!BuiltinName(d->L, p->Constants[i], &lib, &name)) {
        d->Unnamed = TRUE;
        continue;
      }
      if (!IsNil(lib)) {
        PoolAdd(d, lib);
      }
      PoolAdd(d, name);
    }
  }
  for (pc = 0; pc < p->CodeSize && !d->Sealed;) {
    U8 b;
    Size size;
    if (MLuaDecodeInstr(p->Code, pc, p->CodeSize, &b, &size) ==
        OP_INTRINSIC) {
      d->Sealed = TRUE;
    }
    pc += size ? size : 1;
  }
  for (i = 0; i < p->ProtosSize; i++) {
    CollectStrings(d, p->Protos[i]);
  }
}

static void DumpConstant(DumpState *d, MLuaValue v) {
  if (IsFalse(v)) {
    DumpByte(d, MLUA_BC_K_FALSE);
  } else if (IsTrue(v)) {
    DumpByte(d, MLUA_BC_K_TRUE);
  } else if (IsInt(v)) {
    U32 u = (U32)MLuaGetIntVal(v);
    DumpByte(d, MLUA_BC_K_INT);
    DumpVar(d, (Size)((u << 1) ^ (U32)(0U - (u >> 31)))); /* zigzag */
  } else if (MLuaIsNumber(v)) {
    DumpByte(d, MLUA_BC_K_FLOAT);
    DumpNumber(d, MLuaToNumber(v));
  } else if (IsAnyString(v)) {
    DumpByte(d, MLUA_BC_K_STRING);
    DumpVar(d, PoolIndex(d, v));
  } else if (IsLightFunc(v)) {
    MLuaValue lib = MLUA_NIL, name = MLUA_NIL;
    (void)BuiltinName(d->L, v, &lib, &name); /* found: CollectStrings ran */
    DumpByte(d, MLUA_BC_K_BUILTIN);
    DumpVar(d, IsNil(lib) ? 0 : PoolIndex(d, lib) + 1);
    DumpVar(d, PoolIndex(d, name));
  } else {
    DumpByte(d, MLUA_BC_K_NIL);
  }
}

static void DumpProto(DumpState *d, MLuaProto *p) {
  Size i, lm = 0;
#if MLUA_ENABLE_LINEINFO
  lm = d->Strip ? 0 : (Size)p->LineMapSize;
#endif
  if (d->Seen) {
    d->Seen[d->SeenCount++] = p;
  }

  /* Fixed fields and every section size first: the loader allocates the
   * whole (packed) prototype before reading a section */
  DumpVar(d, (!d->Strip && IsAnyString(p->Source))
                 ? PoolIndex(d, p->Source) + 1
                 : 0);
  DumpVar(d, d->Strip ? 0 : (Size)p->LineDefined);
  DumpByte(d, p->NumParams);
  DumpByte(d, p->NumLocals);
  DumpByte(d, p->IsVararg);
  DumpByte(d, p->MaxStackSize);
  DumpVar(d, (Size)p->CodeSize);
  DumpVar(d, (Size)p->ConstantsSize);
  DumpVar(d, (Size)p->UpvaluesSize);
  DumpVar(d, (Size)p->ProtosSize);
  DumpVar(d, lm); /* a build without line info dumps the map empty */

  DumpBytes(d, p->Code, (Size)p->CodeSize);
  for (i = 0; i < p->ConstantsSize; i++) {
    DumpConstant(d, p->Constants[i]);
  }
  for (i = 0; i < p->UpvaluesSize; i++) {
    DumpVar(d, ((Size)p->Upvalues[i].Index << 1) |
                   (Size)(p->Upvalues[i].InStack & 1));
  }
#if MLUA_ENABLE_LINEINFO
  DumpBytes(d, p->LineMap, lm);
#endif
  for (i = 0; i < p->ProtosSize; i++) {
    if (d->Refs) {
      Size ref = SeenRef(d, p->Protos[i]);
      DumpVar(d, ref);
      if (ref) {
        continue; /* the loader shares the earlier record's proto */
      }
    }
    DumpProto(d, p->Protos[i]);
  }
}

static Bool FitsU32(Size value) { return value <= (Size)0xFFFFFFFFUL; }

static Bool ProtoFits(MLuaProto *proto) {
  Size i;
  if (!FitsU32(proto->LineDefined) || !FitsU32(proto->CodeSize) ||
      !FitsU32(proto->ConstantsSize) || !FitsU32(proto->UpvaluesSize) ||
      !FitsU32(proto->ProtosSize)) {
    return FALSE;
  }
  if (IsAnyString(proto->Source) && !FitsU32(MLuaStringLen(proto->Source))) {
    return FALSE;
  }
  for (i = 0; i < proto->ConstantsSize; i++) {
    MLuaValue v = proto->Constants[i];
    if (IsAnyString(v) && !FitsU32(MLuaStringLen(v))) {
      return FALSE;
    }
  }
  for (i = 0; i < proto->ProtosSize; i++) {
    if (!ProtoFits(proto->Protos[i])) {
      return FALSE;
    }
  }
  return TRUE;
}

Size MLuaDumpFunctionOpts(MLuaState *L, MLuaValue func, char *buf, Size cap,
                          int endian, unsigned flags) {
  MLuaClosure *cl;
  MLuaProto *proto;
  DumpState d;
  Size slots, i, nProtos;

  if (endian != MLUA_BYTECODE_ENDIAN_LITTLE &&
      endian != MLUA_BYTECODE_ENDIAN_BIG) {
    return 0;
  }
  if (!IsPtr(func) || MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(func)) !=
                          OBJTYPE_FUNCTION) {
    return 0;
  }

  cl = MLUA_CLOSURE((MLuaGCHeader *)GetPtr(func));
  proto = cl->Proto;
  if (!proto || !ProtoFits(proto)) {
    return 0;
  }

  MemSet(&d, 0, sizeof(d));
  d.Buf = buf;
  d.Cap = cap;
  d.Endian = endian;
  d.Strip = (flags & MLUA_DUMP_STRIP) != 0;
  d.L = L;

  /* The pool is scratch: allocations never collect, and it is unreachable
   * (garbage) as soon as this call returns. */
  slots = CountStringSlots(proto);
  if (slots) {
    d.Pool = (MLuaValue *)MLuaAllocNC(L, slots * sizeof(MLuaValue));
    if (!d.Pool) {
      L->ErrorMsg = MLUA_E(4, "out of memory");
      return MLUA_DUMP_NOMEM;
    }
    CollectStrings(&d, proto);
    if (d.Unnamed) {
      return 0; /* a function constant this state cannot name */
    }
  }
  nProtos = CountProtos(proto);
  if (nProtos > 1) { /* only children can be shared */
    d.Seen = (MLuaProto **)MLuaAllocNC(L, nProtos * sizeof(MLuaProto *));
    if (!d.Seen) {
      L->ErrorMsg = MLUA_E(4, "out of memory");
      return MLUA_DUMP_NOMEM;
    }
    /* Sharing costs a prefix byte (or more) per child record: use it only
     * when the shared records outweigh that */
    d.Refs = FindShared(&d, proto) > 2 * (nProtos - 1);
    d.SeenCount = 0;
  }

  DumpByte(&d, 0x1B);
  DumpByte(&d, 'M');
  DumpByte(&d, 'L');
  DumpByte(&d, 'u');
  DumpByte(&d, MLUA_BYTECODE_VERSION);
  DumpByte(&d, (U8)endian);
  DumpByte(&d, (U8)((d.Refs ? MLUA_BC_FLAG_PROTOREFS : 0) |
                     (d.Sealed ? MLUA_BC_FLAG_SEALED : 0))); /* flags */
  DumpByte(&d, MLUA_BYTECODE_FLOAT_IEEE754);

  DumpVar(&d, d.PoolCount);
  for (i = 0; i < d.PoolCount; i++) {
    Size len = MLuaStringLen(d.Pool[i]);
    DumpVar(&d, len);
    DumpBytes(&d, (const U8 *)MLuaStringData(d.Pool[i]), len);
  }

  DumpProto(&d, proto);
  return d.Pos;
}

Size MLuaDumpFunctionEndian(MLuaState *L, MLuaValue func, char *buf, Size cap,
                            int endian) {
  return MLuaDumpFunctionOpts(L, func, buf, cap, endian, 0);
}

Size MLuaDumpFunction(MLuaState *L, MLuaValue func, char *buf, Size cap) {
  return MLuaDumpFunctionEndian(L, func, buf, cap,
                               MLUA_BYTECODE_ENDIAN_LITTLE);
}

#endif /* MLUA_ENABLE_DUMP */
