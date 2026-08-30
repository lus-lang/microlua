/*
 * MicroLua - MLuaVerify.h
 * Executable prototype verification shared by source and bytecode loaders.
 */

#ifndef MLUA_VERIFY_H
#define MLUA_VERIFY_H

#include "MLuaCode.h"

/* Validate a complete prototype tree before constructing an executable
 * closure.  On failure L->ErrorMsg names the rejected invariant. */
Bool MLuaVerifyProto(MLuaState *L, MLuaProto *proto);

/* Parsed prototypes have compiler-maintained stack hints. Recompute those
 * hints through the same verifier before they become executable. */
Bool MLuaVerifyParsedProto(MLuaState *L, MLuaProto *proto);

#endif /* MLUA_VERIFY_H */
