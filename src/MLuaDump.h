/*
 * MicroLua - MLuaDump.h
 * Bytecode serialization
 */

#ifndef MLUA_DUMP_H
#define MLUA_DUMP_H

#include "MLuaCore.h"
#include "MLuaValue.h"

/* v4: fused opcodes GETGLOBAL_K, GETTABLE_LL, SETTABLE_LL, SETTABLE_POP
 * v5: dead opcodes retired and the (always-empty) Exp-Golomb line-info
 *     section removed from the proto record */
/* v7: appended OP_GETLOCAL2 and OP_ADD_SET (fused local reads /
 * accumulator stores). Chunks are not backward compatible: recompile. */
#define MLUA_BYTECODE_VERSION 9
#define MLUA_BYTECODE_ENDIAN_LITTLE 0
#define MLUA_BYTECODE_ENDIAN_BIG 1
#define MLUA_BYTECODE_FLOAT_IEEE754 1
#define MLUA_BYTECODE_HEADER_SIZE 8

/* Header flag bits (byte 6) */
#define MLUA_BC_FLAG_PROTOREFS 0x01 /* each child record is prefixed by a
                                       varint: 0 = a proto record follows,
                                       k = the k-th proto record of the chunk
                                       (preorder, root = 1), shared */
#define MLUA_BC_FLAG_SEALED 0x02 /* compiled against sealed libraries:
                                    MLUA_BC_K_BUILTIN constants and/or
                                    OP_INTRINSIC; loads only into a sealed
                                    state (MLuaSealLibraries) */
#define MLUA_BC_FLAGS_KNOWN (MLUA_BC_FLAG_PROTOREFS | MLUA_BC_FLAG_SEALED)

/* MLuaDumpFunctionOpts flags */
#define MLUA_DUMP_STRIP 0x01 /* omit source names and line maps */

/* v8 constant tags */
#define MLUA_BC_K_NIL 0
#define MLUA_BC_K_FALSE 1
#define MLUA_BC_K_TRUE 2
#define MLUA_BC_K_INT 3    /* zigzag varint of the 32-bit value */
#define MLUA_BC_K_FLOAT 4  /* 8 bytes canonical binary64, header byte order */
#define MLUA_BC_K_STRING 5 /* varint index into the chunk's string pool */
#define MLUA_BC_K_BUILTIN 6 /* a sealed library function, by name: varint
                               (library name pool index + 1, 0 = a global),
                               varint (name pool index) */

/* MLuaDumpFunction results besides the size: 0 = not a Lua function (or a
 * proto too large for the format), (Size)-1 = the size overflowed,
 * MLUA_DUMP_NOMEM = the dump's scratch string pool could not be allocated
 * (L->ErrorMsg is set). */
#define MLUA_DUMP_NOMEM ((Size)-2)

#if MLUA_ENABLE_DUMP
/*
 * Serialize a Lua closure in MicroLua's bytecode format.
 *
 * Passing buf == NULL or cap == 0 performs a sizing pass and returns the exact
 * number of bytes required. Passing a buffer writes up to cap bytes while still
 * returning the total required size, so callers can detect truncation.
 */
Size MLuaDumpFunction(MLuaState *L, MLuaValue func, char *buf, Size cap);

/*
 * Serialize with an explicit byte order. Endian must be
 * MLUA_BYTECODE_ENDIAN_LITTLE or MLUA_BYTECODE_ENDIAN_BIG.
 */
Size MLuaDumpFunctionEndian(MLuaState *L, MLuaValue func, char *buf, Size cap,
                            int endian);

/*
 * Serialize with a byte order and MLUA_DUMP_* flags. MLUA_DUMP_STRIP drops
 * debug information (source names, line maps); a stripped chunk then also
 * shares identical function bodies (MLUA_BC_FLAG_PROTOREFS).
 */
Size MLuaDumpFunctionOpts(MLuaState *L, MLuaValue func, char *buf, Size cap,
                          int endian, unsigned flags);
#endif /* MLUA_ENABLE_DUMP */

#endif /* MLUA_DUMP_H */
