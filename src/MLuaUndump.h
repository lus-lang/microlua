/*
 * MicroLua - MLuaUndump.h
 * Bytecode deserialization.
 */

#ifndef MLUA_UNDUMP_H
#define MLUA_UNDUMP_H

#include "MLuaCode.h"
#include "MLuaCore.h"

MLuaProto *MLuaUndump(MLuaState *L, const char *data, Size len);

/*
 * Execute-in-place load: the prototypes' code and line maps are NOT copied
 * -- they point into `data`, which must stay mapped, unchanged and alive
 * for as long as any function loaded from it can run (a chunk in flash or
 * ROM, an archived calculator variable, a const array). Constants, string
 * pool and descriptors still live in the heap. Saves the code and line-map
 * bytes of RAM.
 */
MLuaProto *MLuaUndumpInPlace(MLuaState *L, const char *data, Size len);

#endif /* MLUA_UNDUMP_H */
