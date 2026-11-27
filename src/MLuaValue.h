/*
 * MicroLua - MLuaValue.h
 * Tagged value representation with alignment-based tagging
 *
 * Per spec: Values are pointer-sized words (upgraded from 32-bit for unlimited
 * heap). Heap objects are 8-byte aligned, leaving low 3 bits for type tags.
 */

#ifndef MLUA_VALUE_H
#define MLUA_VALUE_H

#include "MLuaCore.h"

/* Shared forward declarations (single definition avoids C99 duplicate-typedef) */
typedef struct MLuaState MLuaState;
typedef struct MLuaGCRef MLuaGCRef;

/* ========================================================================== */
/* MLuaValue Type                                                             */
/* ========================================================================== */

/*
 * MLuaValue representation:
 *
 * On 64-bit: NaN-boxing (LuaJIT style)
 *   - Doubles are stored directly with full 64-bit precision
 *   - Other values are encoded as quiet NaN payloads
 *   - A quiet NaN has: exponent=0x7FF, bit 51=1 (quiet), bits 0-50 = payload
 *   - We use pattern: 0xFFF8_0000_0000_0000 | (type << 47) | payload
 *
 * On 32-bit: Alignment-based tagging
 *   - Low 3 bits are type tag (pointers are 8-byte aligned)
 *   - Doubles must be heap-allocated
 */
typedef UPtr MLuaValue;

#if MLUA_PTR_SIZE == 8
/* ========================================================================== */
/* 64-bit NaN-Boxing                                                          */
/* ========================================================================== */

/*
 * NaN-boxing bit layout (64-bit):
 * - Bits 63-52: Exponent (0x7FF for NaN)
 * - Bit 51: Quiet NaN flag (must be 1)
 * - Bits 50-47: Type tag (0-15)
 * - Bits 46-0: Payload (47 bits, enough for pointers)
 *
 * A value is a double if (bits & NANBOX_MASK) != NANBOX_TAG
 */
#define NANBOX_MASK ((U64)0xFFFF000000000000ULL)
#define NANBOX_TAG ((U64)0xFFF8000000000000ULL) /* Quiet NaN base */
#define NANBOX_TYPE_SHIFT 47
#define NANBOX_PAYLOAD_MASK ((U64)0x00007FFFFFFFFFFFULL) /* 47 bits */

/* Type tags within NaN payload */
#define NANTYPE_NIL 0
#define NANTYPE_FALSE 1
#define NANTYPE_TRUE 2
#define NANTYPE_PTR 4
#define NANTYPE_LIGHTFUNC 5
#define NANTYPE_SHORTSTR 6
/* 3, 7-14: Reserved */
/* Integers take the all-ones type: the top 17 bits of an int are all set
 * and no other value has them all set, so "is an int" is one shift and
 * compare, and "are both ints" one AND more (MLuaBothInlineInt) */
#define NANTYPE_INT 15
#define NANBOX_INT_TOP 0x1FFFFU /* (v >> NANBOX_TYPE_SHIFT) of every int */

#define MLUA_SHORTSTR_MAX 5

/* Check if value is a double (not a NaN-boxed value) */
#define IsDouble(v)                                                            \
  (((v) & NANBOX_MASK) != NANBOX_TAG &&                                        \
   ((v) & NANBOX_MASK) != (NANBOX_MASK)) /* Exclude actual NaNs */

/* Actually, simpler: a value is double if high bits are NOT our NaN pattern */
#undef IsDouble
#define IsDouble(v)                                                            \
  ((((v) + ((U64)1 << 51)) & NANBOX_MASK) <=                                   \
   ((U64)0x7FF0000000000000ULL + ((U64)1 << 51)))

/* For simplicity, use: if high 16 bits < 0xFFF8, it's a double */
#undef IsDouble
#define IsDouble(v) (((v) >> 48) < 0xFFF8U)

/* Legacy compatibility macros (map to NaN-boxing) */
#define TAG_PTR 4
#define TAG_INT 15 /* NANTYPE_INT */
#define TAG_SPECIAL 0 /* Not used directly */
#define TAG_SHORTSTR 6
#define TAG_LIGHTFUNC 5
#define TAG_FLOAT 0xFF /* Not used in NaN-boxing */
#define TAG_MASK 0     /* Not used in NaN-boxing */
#define TAG_BITS 0     /* Not used in NaN-boxing */

#else /* 32-bit */
/* ========================================================================== */
/* 32-bit Alignment-Based Tagging                                             */
/* ========================================================================== */

#define TAG_PTR 0       /* 000: Heap pointer (mask low 3 bits) */
#define TAG_INT 7       /* 111: Signed integer (upper bits). All ones, so
                           two values are both ints iff their AND has it
                           (MLuaBothInlineInt) */
#define TAG_SPECIAL 2   /* 010: nil=0, false=1, true=2 in upper bits */
#define TAG_SHORTSTR 3  /* 011: 3 bytes of inline string data */
#define TAG_LIGHTFUNC 4 /* 100: Index into registered C function table */
#define TAG_FLOAT 5     /* 101: Not used on 32-bit (heap allocated) */
/* 1, 6: Reserved */

#define TAG_MASK 7 /* Low 3 bits */
#define TAG_BITS 3
/* Inline string capacity is derived from the value word: whole bytes that
 * fit above the tag (3 on a 32-bit word; a 16-bit-word experiment would
 * inherit 1 instead of a silently-wrong hardcoded 3). MLUA_PTR_SIZE rather
 * than sizeof so the tests' preprocessor checks can read it. */
#define MLUA_SHORTSTR_MAX ((MLUA_PTR_SIZE * 8 - TAG_BITS) / 8)

#endif /* MLUA_PTR_SIZE */

/* ========================================================================== */
/* Special Values                                                             */
/* ========================================================================== */

#if MLUA_PTR_SIZE == 8
/* NaN-boxed special values */
#define MLUA_NIL (NANBOX_TAG | ((U64)NANTYPE_NIL << NANBOX_TYPE_SHIFT))
#define MLUA_FALSE (NANBOX_TAG | ((U64)NANTYPE_FALSE << NANBOX_TYPE_SHIFT))
#define MLUA_TRUE (NANBOX_TAG | ((U64)NANTYPE_TRUE << NANBOX_TYPE_SHIFT))
#else
/* 32-bit special values */
#define SPECIAL_NIL 0
#define SPECIAL_FALSE 1
#define SPECIAL_TRUE 2
#define MLUA_NIL ((MLuaValue)((SPECIAL_NIL << TAG_BITS) | TAG_SPECIAL))
#define MLUA_FALSE ((MLuaValue)((SPECIAL_FALSE << TAG_BITS) | TAG_SPECIAL))
#define MLUA_TRUE ((MLuaValue)((SPECIAL_TRUE << TAG_BITS) | TAG_SPECIAL))
#endif

#define MLUA_BOOL(x) ((x) ? MLUA_TRUE : MLUA_FALSE)

/* ========================================================================== */
/* Tag Checking Macros                                                        */
/* ========================================================================== */

#if MLUA_PTR_SIZE == 8
/* NaN-boxing type checks */
#define IsDouble(v) (((v) >> 48) < 0xFFF8U)
#define GetNanType(v) (((v) >> NANBOX_TYPE_SHIFT) & 0xF)
#define IsPtr(v) (!IsDouble(v) && GetNanType(v) == NANTYPE_PTR)
#define IsInt(v) (((v) >> NANBOX_TYPE_SHIFT) == NANBOX_INT_TOP)
/* Inline (non-boxed) integer test. On the NaN-boxing path every integer is
 * inline, so this is identical to IsInt. */
#define IsInlineInt(v) (((v) >> NANBOX_TYPE_SHIFT) == NANBOX_INT_TOP)
#define MLuaBothInlineInt(a, b) ((((a) & (b)) >> NANBOX_TYPE_SHIFT) == NANBOX_INT_TOP)
#define IsShortStr(v) (!IsDouble(v) && GetNanType(v) == NANTYPE_SHORTSTR)
#define IsLightFunc(v) (!IsDouble(v) && GetNanType(v) == NANTYPE_LIGHTFUNC)
#define IsInlineFloat(v) IsDouble(v)
#define IsSpecial(v) (!IsDouble(v) && GetNanType(v) <= NANTYPE_TRUE)
#define GetTag(v) (IsDouble(v) ? 0xFF : GetNanType(v)) /* Compatibility */
#else
/* 32-bit type checks */
#define GetTag(v) ((v) & TAG_MASK)
#define IsPtr(v) (GetTag(v) == TAG_PTR)
#define IsInt(v) (GetTag(v) == TAG_INT)
/* Inline (non-boxed) integer test. Boxed integers (OBJTYPE_INT) are pointers;
 * IsInt is widened to include them separately, so paths that must treat only
 * the inline tag as an integer (array indices, next()) use IsInlineInt. */
#define IsInlineInt(v) (GetTag(v) == TAG_INT)
#define MLuaBothInlineInt(a, b) (GetTag((a) & (b)) == TAG_INT)
#define IsSpecial(v) (GetTag(v) == TAG_SPECIAL)
#define IsShortStr(v) (GetTag(v) == TAG_SHORTSTR)
#define IsLightFunc(v) (GetTag(v) == TAG_LIGHTFUNC)
#define IsInlineFloat(v) (0) /* Never inline on 32-bit */
#define IsDouble(v) (0)      /* Use IsNumber instead */
#endif

#define IsNil(v) ((v) == MLUA_NIL)
#define IsFalse(v) ((v) == MLUA_FALSE)
#define IsTrue(v) ((v) == MLUA_TRUE)
#define IsBool(v) (IsFalse(v) || IsTrue(v))

/* Truthiness: everything except nil and false is truthy */
#define IsTruthy(v) (!IsNil(v) && !IsFalse(v))
#define IsFalsy(v) (IsNil(v) || IsFalse(v))

/* ========================================================================== */
/* Value Creation Macros                                                      */
/* ========================================================================== */

#if MLUA_PTR_SIZE == 8
/* NaN-boxing value creation (64-bit) */

/* Pointer: stored in low 47 bits of NaN payload */
#define MakePtr(p)                                                             \
  ((MLuaValue)(NANBOX_TAG | ((U64)NANTYPE_PTR << NANBOX_TYPE_SHIFT) |          \
               ((UPtr)(p) & NANBOX_PAYLOAD_MASK)))
#define GetPtr(v) ((void *)((v) & NANBOX_PAYLOAD_MASK))

/* Integer: stored in low 32 bits of NaN payload */
#define MakeInt(i)                                                             \
  ((MLuaValue)(NANBOX_TAG | ((U64)NANTYPE_INT << NANBOX_TYPE_SHIFT) |          \
               ((U64)(U32)(i))))
#define GetInt(v) ((I32)(U32)((v) & 0xFFFFFFFFULL))

/* Short string: explicit length plus up to 5 bytes in NaN payload */
#define MLUA_SHORTSTR_LEN_SHIFT 40
#define MLUA_SHORTSTR_LEN_MASK ((U64)0x7ULL << MLUA_SHORTSTR_LEN_SHIFT)
#define MLUA_SHORTSTR_LEGACY_LEN(c0, c1, c2)                                   \
  ((c2) ? 3U : ((c1) ? 2U : ((c0) ? 1U : 0U)))
#define MakeShortStr5(c0, c1, c2, c3, c4, len)                                 \
  ((MLuaValue)(NANBOX_TAG | ((U64)NANTYPE_SHORTSTR << NANBOX_TYPE_SHIFT) |     \
               ((U64)(U8)(c0)) | ((U64)(U8)(c1) << 8) |                       \
               ((U64)(U8)(c2) << 16) | ((U64)(U8)(c3) << 24) |                \
               ((U64)(U8)(c4) << 32) |                                        \
               (((U64)(len) & 0x7ULL) << MLUA_SHORTSTR_LEN_SHIFT)))
#define MakeShortStr(c0, c1, c2)                                               \
  MakeShortStr5((c0), (c1), (c2), 0, 0,                                      \
                MLUA_SHORTSTR_LEGACY_LEN((c0), (c1), (c2)))
#define GetShortStrChar0(v) ((char)((v) & 0xFF))
#define GetShortStrChar1(v) ((char)(((v) >> 8) & 0xFF))
#define GetShortStrChar2(v) ((char)(((v) >> 16) & 0xFF))
#define GetShortStrChar3(v) ((char)(((v) >> 24) & 0xFF))
#define GetShortStrChar4(v) ((char)(((v) >> 32) & 0xFF))
#define GetShortStrEncodedLen(v) ((Size)(((v) & MLUA_SHORTSTR_LEN_MASK) >> MLUA_SHORTSTR_LEN_SHIFT))

/* Light function: index in NaN payload */
#define MakeLightFunc(idx)                                                     \
  ((MLuaValue)(NANBOX_TAG | ((U64)NANTYPE_LIGHTFUNC << NANBOX_TYPE_SHIFT) |    \
               (U64)(idx)))
#define GetLightFuncIndex(v) ((Size)((v) & NANBOX_PAYLOAD_MASK))

/* Double: stored directly (no encoding needed) - except NaNs. A hardware
 * NaN can be 0xFFF8000000000000 (the x86 default NaN, e.g. inf-inf), which
 * is exactly the NaN-box tag base: stored raw it aliases MLUA_NIL, turning
 * a NaN result into nil. Every NaN canonicalizes to the positive quiet NaN,
 * which the box range excludes (high 16 bits 0x7FF8 < 0xFFF8). */
#define MLUA_CANONICAL_NAN ((U64)0x7FF8000000000000ULL)
static inline MLuaValue MakeDouble(double d) {
  union {
    double d;
    U64 u;
  } conv;
  conv.d = d;
  if ((conv.u & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL &&
      (conv.u & 0x000FFFFFFFFFFFFFULL) != 0) {
    conv.u = MLUA_CANONICAL_NAN;
  }
  return (MLuaValue)conv.u;
}
static inline double GetDouble(MLuaValue v) {
  union {
    double d;
    U64 u;
  } conv;
  conv.u = (U64)v;
  return conv.d;
}

#else /* 32-bit */
/* 3-bit tagging value creation (32-bit) */

/* Pointer: must be 8-byte aligned */
#define MakePtr(p) ((MLuaValue)(UPtr)(p))
#define GetPtr(v) ((void *)((v) & ~(UPtr)TAG_MASK))

/* Integer: shift left to make room for tag. GetInt shifts the signed
 * pointer-width word right (arithmetic, sign-extending) before narrowing to
 * I32: a logical shift of the unsigned word would drop the sign of negative
 * inline integers on a true 32-bit value word, and casting to I32 before the
 * shift would truncate values that a wider (64-bit) tagging word still holds. */
#define MakeInt(i) ((MLuaValue)(((UPtr)(I32)(i) << TAG_BITS) | TAG_INT))
#define GetInt(v) ((I32)((IPtr)(v) >> TAG_BITS))

/* Short string: pack 3 bytes + tag */
#define MakeShortStr(c0, c1, c2)                                               \
  ((MLuaValue)(((UPtr)(U8)(c0) << (TAG_BITS + 16)) |                           \
               ((UPtr)(U8)(c1) << (TAG_BITS + 8)) |                            \
               ((UPtr)(U8)(c2) << TAG_BITS) | TAG_SHORTSTR))
#define GetShortStrChar0(v) ((char)(((v) >> (TAG_BITS + 16)) & 0xFF))
#define GetShortStrChar1(v) ((char)(((v) >> (TAG_BITS + 8)) & 0xFF))
#define GetShortStrChar2(v) ((char)(((v) >> TAG_BITS) & 0xFF))
#define GetShortStrChar3(v) ((char)0)
#define GetShortStrChar4(v) ((char)0)

/* Light function: index into C function table */
#define MakeLightFunc(idx)                                                     \
  ((MLuaValue)(((UPtr)(idx) << TAG_BITS) | TAG_LIGHTFUNC))
#define GetLightFuncIndex(v) ((Size)((v) >> TAG_BITS))

#endif /* MLUA_PTR_SIZE */

/* Integer range limits */
#ifndef MLUA_INT_MAX
#define MLUA_INT_MAX ((I32)0x7FFFFFFF)
#endif
#ifndef MLUA_INT_MIN
#define MLUA_INT_MIN ((I32)(-0x7FFFFFFF - 1))
#endif

/* Defined two's-complement modulo-2^32 arithmetic without signed overflow or
 * implementation-defined conversion of the upper half of U32 to I32. */
static inline I32 MLuaI32FromBits(U32 bits) {
  return bits <= (U32)MLUA_INT_MAX
             ? (I32)bits
             : (I32)(MLUA_INT_MIN + (I32)(bits - 0x80000000U));
}

static inline I32 MLuaI32Add(I32 a, I32 b) {
  return MLuaI32FromBits((U32)a + (U32)b);
}

static inline I32 MLuaI32Sub(I32 a, I32 b) {
  return MLuaI32FromBits((U32)a - (U32)b);
}

static inline I32 MLuaI32Mul(I32 a, I32 b) {
  return MLuaI32FromBits((U32)a * (U32)b);
}

static inline I32 MLuaI32Neg(I32 a) {
  return MLuaI32FromBits(0U - (U32)a);
}

/* C-truncated a % d for d != 0 and not (MLUA_INT_MIN, -1). With
 * MLUA_INT_MOD_POW2 a power-of-two |d| needs no division -- the low bits,
 * moved below zero for a negative dividend -- which matters on cores
 * without a divider (eZ80, Cortex-M0, RV32 without M: % is a library loop
 * there). With a hardware divider the extra test only costs (~12% on a
 * %-bound loop on arm64), hence the knob. */
static inline I32 MLuaI32Mod(I32 a, I32 d) {
#if MLUA_INT_MOD_POW2
  U32 m = d < 0 ? 0U - (U32)d : (U32)d;
  if ((m & (m - 1)) == 0) {
    U32 r = (U32)a & (m - 1);
    if (a < 0 && r) {
      r -= m; /* wraps to the negative remainder */
    }
    return MLuaI32FromBits(r);
  }
#endif
  return a % d;
}

/* Largest/smallest integer that fits inline (without a heap box). On the
 * NaN-boxing path the inline int holds a full 32 bits, so this is the whole I32
 * range; on the 32-bit tagging path it holds 29 (3-bit tag), so wider values
 * spill to an OBJTYPE_INT box. */
#if MLUA_PTR_SIZE == 8
#define MLUA_INLINE_INT_MAX MLUA_INT_MAX
#define MLUA_INLINE_INT_MIN MLUA_INT_MIN
#else
/* Derived from the value word: a tagging word of W bits holds W-TAG_BITS
 * payload bits, one of them the sign. Today's 32-bit word gives the same
 * 29-bit range the old hardcoded 0x0FFFFFFF literal did; a future narrower
 * word (a 16-bit port experimenting with 16-bit values) inherits the right
 * range instead of silently truncating behind a stale constant. */
#define MLUA_VALUE_BITS (MLUA_PTR_SIZE * 8)
#define MLUA_INLINE_INT_MAX                                                    \
  ((I32)((U32)1 << (MLUA_VALUE_BITS - TAG_BITS - 1)) - 1)
#define MLUA_INLINE_INT_MIN (-MLUA_INLINE_INT_MAX - 1)
#endif

/* Backward compatibility alias */
#define GetLightFuncIdx GetLightFuncIndex

/* ========================================================================== */
/* GC Object Header (Per Spec)                                                */
/* ========================================================================== */
/*
 * Every heap object begins with MLuaGCHeader: a forwarding pointer, an
 * aligned byte span, and type/GC flags. The span includes this header.
 */

/* Object types (stored in low 4 bits of flags) */
#define OBJTYPE_STRING 0x01   /* Long string */
#define OBJTYPE_TABLE 0x02    /* Table */
#define OBJTYPE_FUNCTION 0x03 /* Lua closure */
#define OBJTYPE_PROTO 0x04    /* Function prototype/bytecode */
#define OBJTYPE_USERDATA 0x05 /* Userdata */
#define OBJTYPE_UPVALUE 0x06  /* Open upvalue */
#define OBJTYPE_THREAD 0x07   /* Coroutine */
#define OBJTYPE_NUMBER 0x08   /* Heap-allocated floating point */
#define OBJTYPE_RAW 0x09      /* Movable raw buffer: marked through its owner,
                                 no references in the payload */
#define OBJTYPE_INT 0x0A      /* Heap-boxed 32-bit integer (tagging path only) */

/* Flag bits in header byte */
#define GCFLAG_TYPE_MASK 0x0F /* Low 4 bits: type */
#define GCFLAG_HASHSTALE 0x10 /* Bit 4: TABLE only - a pointer-hashed key
                                 moved in compaction; slots no longer match
                                 HashValue order until the table rehashes */
#define GCFLAG_FRESH 0x10     /* Bit 4: RAW only - buffer grew since the
                                 last collection (exempt from GC trimming) */
#define GCFLAG_PACKED 0x10    /* Bit 4: PROTO only - parts live inside the
                                 proto object (see MLuaProtoNewPacked) */
#define GCFLAG_UVOPEN 0x10    /* Bit 4: UPVALUE only - still open (Location
                                 aliases a stack slot, not its own Closed) */
#define GCFLAG_MARKED 0x20    /* Bit 5: marked by GC */
#define GCFLAG_PINNED 0x40    /* Bit 6: pinned (don't move) */
#define GCFLAG_ROM 0x80       /* Bit 7: read-only memory */

/*
 * GC Object Header: two 32-bit words on every target (8 bytes).
 *
 * Info packs the object's flags (low 8 bits) and its full ALIGNED span
 * (header + data + padding) in MLUA_ALIGNMENT units (high 24 bits), so the
 * linear heap walk steps exactly to the next header. One object spans at
 * most MLUA_GC_MAX_SPAN bytes (128 MiB at the default 8-byte alignment);
 * larger allocations fail like any other out-of-memory.
 *
 * Link is collector scratch, dead outside a collection. In a constrained
 * heap it threads the mark phase's gray list and then holds the Lisp-2
 * forwarding address, both as byte OFFSETS from HeapBase (0 = none; offset 0
 * is the MLuaState itself, never an object). Keeping the forwarding word
 * outside the payload means computing addresses never clobbers object data
 * the update phase still needs. Vector-mode objects are not in one address
 * range; their gray link lives in the allocator's block prefix instead.
 *
 * Constrained heaps are therefore limited to 4 GiB (checked at creation).
 * Object ADDRESSES align to MLUA_ALIGNMENT; the tagging path's low-bit tags
 * depend on it.
 */
typedef struct {
  U32 Link; /* GC scratch: gray link, then forwarding offset */
  U32 Info; /* [31:8] span / MLUA_ALIGNMENT, [7:0] flags */
} MLUA_ALIGNAS(MLUA_GC_HEADER_ALIGN) MLuaGCHeader;

#define MLUA_GC_SPAN_SHIFT 8
#define MLUA_GC_MAX_SPAN ((Size)0x00FFFFFFU * (Size)MLUA_ALIGNMENT)

/* The payload begins at sizeof(MLuaGCHeader); if the (possibly empty)
 * MLUA_ALIGNAS fallback did not pad the struct to the promised alignment,
 * payload fields would silently misalign. */
MLUA_STATIC_ASSERT(sizeof(MLuaGCHeader) % MLUA_GC_HEADER_ALIGN == 0,
                   "GC header size must be a multiple of its alignment");
MLUA_STATIC_ASSERT(sizeof(MLuaGCHeader) <= MLUA_ALIGNMENT ||
                       sizeof(MLuaGCHeader) % MLUA_ALIGNMENT == 0,
                   "GC header must keep spans alignment-sized");
#if MLUA_PTR_SIZE != 8
/* Alignment tagging stores 3 tag bits in the pointer's low bits, so heap
 * object addresses must stay 8-aligned regardless of the header packing. */
MLUA_STATIC_ASSERT(MLUA_ALIGNMENT >= 8,
                   "the tagging path needs 8-aligned object addresses");
#endif

/* Flag byte, type, and span accessors */
#define MLUA_GCFLAGS(h) ((U8)((h)->Info & 0xFFU))
#define MLUA_GCSETFLAG(h, f) ((h)->Info |= (U32)(f))
#define MLUA_GCCLEARFLAG(h, f) ((h)->Info &= ~(U32)(f))
#define MLUA_OBJTYPE(h) ((U8)((h)->Info & GCFLAG_TYPE_MASK))
#define MLUA_OBJSPAN(h)                                                        \
  ((Size)((h)->Info >> MLUA_GC_SPAN_SHIFT) * (Size)MLUA_ALIGNMENT)
/* span must be an MLUA_ALIGNMENT multiple <= MLUA_GC_MAX_SPAN */
#define MLUA_GCINFO(type, span)                                                \
  ((((U32)((span) / MLUA_ALIGNMENT)) << MLUA_GC_SPAN_SHIFT) | (U32)(type))
static inline void MLuaGCSetSpan(MLuaGCHeader *h, Size span) {
  h->Info = (h->Info & 0xFFU) |
            ((U32)(span / MLUA_ALIGNMENT) << MLUA_GC_SPAN_SHIFT);
}

/* Get pointer to object data (after header) */
#define MLUA_OBJDATA(h) ((void *)((U8 *)(h) + sizeof(MLuaGCHeader)))

/* ========================================================================== */
/* Varint Encoding (LEB128-style)                                             */
/* ========================================================================== */

/*
 * Encode a size as varint.
 * Returns number of bytes written.
 */
static inline Size VarintEncode(Size value, U8 *buf) {
  Size count = 0;
  do {
    U8 b = value & 0x7F;
    value >>= 7;
    if (value != 0)
      b |= 0x80; /* More bytes follow */
    buf[count++] = b;
  } while (value != 0);
  return count;
}

/*
 * Decode a varint.
 * Returns number of bytes consumed.
 */
static inline Size VarintDecode(const U8 *buf, Size *value) {
  Size result = 0;
  Size shift = 0;
  Size count = 0;
  U8 b;
  do {
    b = buf[count++];
    result |= (Size)(b & 0x7F) << shift;
    shift += 7;
  } while (b & 0x80);
  *value = result;
  return count;
}

/*
 * Get byte length needed for a varint.
 */
static inline Size VarintLen(Size value) {
  Size len = 1;
  while (value >= 0x80) {
    value >>= 7;
    len++;
  }
  return len;
}

/* ========================================================================== */
/* Type Checking for Heap Objects                                             */
/* ========================================================================== */

/* Check if value is a heap string (not short string) */
static inline Bool IsString(MLuaValue v) {
  if (!IsPtr(v))
    return FALSE;
  MLuaGCHeader *h = (MLuaGCHeader *)GetPtr(v);
  return MLUA_OBJTYPE(h) == OBJTYPE_STRING;
}

/* Check if value is any kind of string */
static inline Bool IsAnyString(MLuaValue v) {
  return IsShortStr(v) || IsString(v);
}

/* Check if value is a table */
static inline Bool IsTable(MLuaValue v) {
  if (!IsPtr(v))
    return FALSE;
  MLuaGCHeader *h = (MLuaGCHeader *)GetPtr(v);
  return MLUA_OBJTYPE(h) == OBJTYPE_TABLE;
}

/* Check if value is a function */
static inline Bool IsFunction(MLuaValue v) {
  if (!IsPtr(v))
    return FALSE;
  MLuaGCHeader *h = (MLuaGCHeader *)GetPtr(v);
  return MLUA_OBJTYPE(h) == OBJTYPE_FUNCTION;
}

/* ========================================================================== */
/* Value Utility Functions                                                    */
/* ========================================================================== */

/* Get human-readable type name */
const char *MLuaTypeName(MLuaValue v);

/* Check if integer fits in tagged format */
Bool MLuaIntFits(I32 i);

/* Create an integer value, spilling to a heap box when it does not fit inline
 * (the state is needed to allocate the box). */
MLuaValue MLuaMakeIntSafe(MLuaState *L, I32 i);

/* Get short string length (0-3) */
Size MLuaShortStrLen(MLuaValue v);

/* Create short string from bytes */
MLuaValue MLuaMakeShortStr(const char *s, Size len);

/* Raw equality check */
Bool MLuaRawEqual(MLuaValue a, MLuaValue b);

/* Compare two MLuaValues for integer equality */
Bool MLuaIntEqual(MLuaValue a, MLuaValue b);

/* ========================================================================== */
/* Heap Numbers (for floats that don't fit in tagged integer)                 */
/* ========================================================================== */

/* Heap number structure - stores a MLUA_FLOAT value on heap (32-bit path only;
 * the NaN-boxing path stores raw binary64 inline and never allocates one). */
#if MLUA_PTR_SIZE == 8
MLUA_STATIC_ASSERT(sizeof(MLuaValue) == 8,
                   "NaN-boxing requires a 64-bit value word");
#endif
typedef struct MLuaNumber {
  MLuaGCHeader Header;
  MLUA_FLOAT Value;
} MLuaNumber;

/* Macro to access number from GC header */
#define MLUA_NUMBER(h) ((MLuaNumber *)(h))

/* ========================================================================== */
/* Boxed Integers (32-bit tagging path)                                        */
/* ========================================================================== */

/*
 * On the 32-bit tagging path an inline integer only spans MLUA_INLINE_INT_MIN..
 * MAX (29 bits); a wider I32 is stored in a heap OBJTYPE_INT box so the runtime
 * keeps full 32-bit integer semantics. Values are canonical: anything that fits
 * inline is always inline, so the inline and boxed ranges are disjoint and an
 * inline integer and a boxed integer can never encode the same value. Like a
 * heap number, an int box is a GC leaf with no internal references.
 *
 * On the NaN-boxing path the inline integer already holds a full 32 bits, so no
 * boxing ever happens; the helpers below collapse to the plain inline ops,
 * which keeps the default build byte-identical.
 */
typedef struct MLuaIntBox {
  MLuaGCHeader Header;
  I32 Value;
} MLuaIntBox;
#define MLUA_INTBOX(h) ((MLuaIntBox *)(h))

#if MLUA_PTR_SIZE == 8
#define IsBoxedInt(v) (0)
#define MLuaGetIntVal(v) GetInt(v)
#define MLuaMakeInt(L, i) MakeInt(i)
#else
/* A boxed integer is a heap pointer to an OBJTYPE_INT object. */
static inline Bool IsBoxedInt(MLuaValue v) {
  if (!IsPtr(v))
    return FALSE;
  return MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(v)) == OBJTYPE_INT;
}
/* IsInt now covers both inline-tagged and heap-boxed integers. Paths that must
 * treat only the inline tag as an integer keep using IsInlineInt. */
#undef IsInt
#define IsInt(v) (IsInlineInt(v) || IsBoxedInt(v))
/* Read the full I32 value whether it is inline or boxed. */
static inline I32 MLuaGetIntVal(MLuaValue v) {
  if (IsBoxedInt(v)) {
    return MLUA_INTBOX((MLuaGCHeader *)GetPtr(v))->Value;
  }
  return GetInt(v);
}
/* Make an integer value, spilling to a box when it does not fit inline. */
#define MLuaMakeInt(L, i) MLuaMakeIntSafe((L), (i))
#endif

/* Check if value is a number (integer or heap number) */
Bool MLuaIsNumber(MLuaValue v);

/* Get numeric value (from integer or heap number) */
double MLuaToNumber(MLuaValue v);

/* Create heap number if needed */
MLuaValue MLuaMakeNumber(MLuaState *L, double n);

/* TRUE only for finite, integral doubles in the full I32 range. */
Bool MLuaDoubleToI32Exact(double n, I32 *out);

/* Create a floating-point value even when n has an integral value. */
MLuaValue MLuaMakeFloat(MLuaState *L, double n);

#endif /* MLUA_VALUE_H */
