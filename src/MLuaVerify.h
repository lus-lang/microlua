/*
 * MicroLua - MLuaVerify.h
 * Executable prototype verification shared by source and bytecode loaders.
 */

#ifndef MLUA_VERIFY_H
#define MLUA_VERIFY_H

#include "MLuaCode.h"

/* Validate a complete prototype tree before constructing an executable
 * closure.  On failure L->ErrorMsg names the rejected invariant. */
#if MLUA_ENABLE_VERIFIER
Bool MLuaVerifyProto(MLuaState *L, MLuaProto *proto);

/* Parsed prototypes have compiler-maintained stack hints. Recompute those
 * hints through the same verifier before they become executable. */
Bool MLuaVerifyParsedProto(MLuaState *L, MLuaProto *proto);
#else
/* Trusted-bytecode build (MLUA_ENABLE_VERIFIER 0): chunks are accepted as
 * built. Only the container format is still checked by MLuaUndump. */
#define MLuaVerifyProto(L, proto) ((void)(L), (void)(proto), TRUE)
#endif

#endif /* MLUA_VERIFY_H */
