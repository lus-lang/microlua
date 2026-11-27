/*
 * MicroLua - MLuaVerify.c
 * Compact bytecode verifier: instruction/operand validation plus control-flow
 * dataflow for the evaluator stack and LastCallResults segment.
 */

#include "MLuaVerify.h"
#include "MLuaVM.h"

#if MLUA_ENABLE_VERIFIER

#define V_NOT_INSTR ((U32)0xFFFFFFFFU)
#define V_UNREACHED ((U32)0x03FFFFFEU)
#define V_PROCESSED ((U32)0x80000000U)
#define V_DYNAMIC ((U32)0x00000100U)
#define V_LR_SHIFT 9
#define V_LR_MASK ((U32)0x0003FE00U)
#define V_BASE_SHIFT 18
#define V_BASE_MASK ((U32)0x03FC0000U)
#define V_DATA_MASK ((U32)0x03FFFFFFU)

static Bool VFail(MLuaState *L, const char *msg) {
  L->ErrorMsg = msg;
  return FALSE;
}

static U32 VFixed(Size height) { return (U32)height; }

static U32 VDynamic(Size base) { return (U32)base | V_DYNAMIC; }

static Bool VIsDynamic(U32 state) { return (state & V_DYNAMIC) != 0; }

static Size VHeight(U32 state) { return (Size)(state & 0xFFU); }

static Size VLRCount(U32 state) {
  U32 encoded = (state & V_LR_MASK) >> V_LR_SHIFT;
  return encoded == 0 ? (Size)-1 : (Size)(encoded - 1U);
}

static Size VLRBase(U32 state) {
  return (Size)((state & V_BASE_MASK) >> V_BASE_SHIFT);
}

static Bool VIsStart(const U32 *states, Size codeSize, Size pc) {
  return pc < codeSize && states[pc] != V_NOT_INSTR;
}

static Bool VTargetNeedsFallthrough(MLuaOpCode op) {
  return op == OP_JMP_S || op == OP_LOOP_S || op == OP_CLOSURE_S ||
         op == OP_LOADKX ||
         op == OP_NLOOP_PREP || op == OP_GLOOP_STEP;
}

static Bool VPropagate(MLuaState *L, MLuaProto *p, U32 *states, Size target,
                       U32 state, Bool fallthrough) {
  U32 old;
  if (!VIsStart(states, p->CodeSize, target)) {
    return VFail(L, MLUA_E(116, "bytecode jump target is not an instruction"));
  }
  if (!fallthrough &&
      VTargetNeedsFallthrough((MLuaOpCode)p->Code[target])) {
    return VFail(L, MLUA_E(117, "bytecode jumps into a stack-carried instruction"));
  }
  old = states[target];
  if ((old & V_DATA_MASK) == V_UNREACHED) {
    states[target] = state;
    return TRUE;
  }
  if ((old & V_DATA_MASK) != state) {
    return VFail(L, MLUA_E(118, "bytecode stack state differs at control-flow join"));
  }
  return TRUE;
}

static Bool VAddSignedTarget(Size origin, I32 offset, Size limit, Size *out) {
  if (offset < 0) {
    U32 magnitude = 0U - (U32)offset;
    if ((Size)magnitude > origin) {
      return FALSE;
    }
    *out = origin - (Size)magnitude;
  } else {
    Size positive = (Size)(U32)offset;
    if (positive > limit - origin) {
      return FALSE;
    }
    *out = origin + positive;
  }
  return *out < limit;
}

static Bool VConstantInt(MLuaProto *p, U8 index, I32 *out) {
  if ((Size)index >= p->ConstantsSize || !IsInt(p->Constants[index])) {
    return FALSE;
  }
  *out = MLuaGetIntVal(p->Constants[index]);
  return TRUE;
}

/* The instruction ending exactly at pc (states marks instruction starts;
 * 1-byte instructions are short forms or long 1-byte opcodes). Decoded to
 * its long form; *start receives its position. */
static Bool VPrevInstr(MLuaProto *p, const U32 *states, Size pc, Size *start,
                       MLuaOpCode *op, U8 *b) {
  Size size;
  if (pc >= 1 && VIsStart(states, p->CodeSize, pc - 1) &&
      MLuaOpSize((MLuaOpCode)p->Code[pc - 1]) == 1) {
    *start = pc - 1;
  } else if (pc >= 2 && VIsStart(states, p->CodeSize, pc - 2) &&
             MLuaOpSize((MLuaOpCode)p->Code[pc - 2]) == 2) {
    *start = pc - 2;
  } else {
    return FALSE;
  }
  *op = MLuaDecodeInstr(p->Code, *start, p->CodeSize, b, &size);
  return size != 0;
}

/* The previous instruction is LOADK k (either form) with an int k */
static Bool VPreviousLoadInt(MLuaProto *p, const U32 *states, Size pc,
                             I32 *out) {
  Size start;
  MLuaOpCode op;
  U8 b;
  if (!VPrevInstr(p, states, pc, &start, &op, &b) || op != OP_LOADK) {
    return FALSE;
  }
  return VConstantInt(p, b, out);
}

static Bool VStaticTarget(MLuaState *L, MLuaProto *p, const U32 *states,
                          Size origin, I32 offset, Size *out) {
  if (!VAddSignedTarget(origin, offset, p->CodeSize, out) ||
      !VIsStart(states, p->CodeSize, *out)) {
    return VFail(L, MLUA_E(116, "bytecode jump target is not an instruction"));
  }
  return TRUE;
}

static Bool VCheckLocalSpan(MLuaState *L, MLuaProto *p, U8 base, Size width) {
  if ((Size)base > p->NumLocals || width > p->NumLocals - (Size)base) {
    return VFail(L, MLUA_E(119, "bytecode local index out of range"));
  }
  return TRUE;
}

static Bool VCheckOperands(MLuaState *L, MLuaProto *p, U32 *states) {
  Size pc = 0;
  Size stateBytes;

  if (p->CodeSize == 0) {
    return VFail(L, MLUA_E(120, "bytecode function has no instructions"));
  }
  if (!MLuaSizeMul(p->CodeSize, sizeof(U32), &stateBytes)) {
    return VFail(L, MLUA_E(121, "bytecode verifier workspace too large"));
  }
  MemSet(states, 0xFF, stateBytes);

  while (pc < p->CodeSize) {
    U8 b;
    Size size;
    MLuaOpCode op = MLuaDecodeInstr(p->Code, pc, p->CodeSize, &b, &size);

    if (size == 0) {
      return MLuaOpSize((MLuaOpCode)p->Code[pc])
                 ? VFail(L, MLUA_E(122, "truncated bytecode instruction"))
                 : VFail(L, MLUA_E(123, "invalid bytecode opcode"));
    }
    states[pc] = V_UNREACHED;

    switch (op) {
    case OP_CLEARLOCAL:
    case OP_GETLOCAL:
    case OP_GETLOCAL_CLEAR:
    case OP_SETLOCAL:
    case OP_ADD_SET:
#if !MLUA_VM_FUSED_LOCALS_OPS
      if (op == OP_ADD_SET) {
        return VFail(L, MLUA_E(124, "bytecode uses fused-locals opcodes this build omits"));
      }
#endif
      if (!VCheckLocalSpan(L, p, b, 1)) {
        return FALSE;
      }
      break;
    case OP_CLOSE:
      if ((Size)b > p->NumLocals) {
        return VFail(L, MLUA_E(119, "bytecode local index out of range"));
      }
      break;
    case OP_GETLOCAL2:
#if !MLUA_VM_FUSED_LOCALS_OPS
      return VFail(L, MLUA_E(124, "bytecode uses fused-locals opcodes this build omits"));
#else
      if (!VCheckLocalSpan(L, p, b >> 4, 1) ||
          !VCheckLocalSpan(L, p, b & 0x0F, 1)) {
        return FALSE;
      }
#endif
      break;
    case OP_GETTABLE_LL:
    case OP_SETTABLE_LL:
      if (!VCheckLocalSpan(L, p, b >> 4, 1) ||
          !VCheckLocalSpan(L, p, b & 0x0F, 1)) {
        return FALSE;
      }
      break;
    case OP_NLOOP_PREP:
    case OP_NLOOP_STEP:
      if (!VCheckLocalSpan(L, p, b, 4)) {
        return FALSE;
      }
      break;
    case OP_GLOOP_CALL:
      if (!VCheckLocalSpan(L, p, b, 3)) {
        return FALSE;
      }
      break;
    case OP_GLOOP_STEP:
      if (!VCheckLocalSpan(L, p, b, 5)) {
        return FALSE;
      }
      break;
    case OP_LOADK:
    case OP_GETGLOBAL_K:
    case OP_SETGLOBAL_K:
    case OP_GETFIELD_K:
    case OP_SETFIELD_K:
    case OP_SETFIELD_K_POP:
    case OP_SELF_K:
      if ((Size)b >= p->ConstantsSize) {
        return VFail(L, MLUA_E(125, "bytecode constant index out of range"));
      }
      break;
    case OP_LOADKX: {
      /* The high index byte comes from the LOADINT right before it */
      Size start;
      MLuaOpCode prev;
      U8 hi;
      if (!VPrevInstr(p, states, pc, &start, &prev, &hi) ||
          prev != OP_LOADINT || (I8)hi < 1 ||
          (Size)(I8)hi * 256 + b >= p->ConstantsSize) {
        return VFail(L, MLUA_E(125, "bytecode constant index out of range"));
      }
      break;
    }
    case OP_CLOSURE:
      if ((Size)b >= p->ProtosSize) {
        return VFail(L, MLUA_E(126, "bytecode proto index out of range"));
      }
      break;
    case OP_GETUPVAL:
    case OP_SETUPVAL:
      if ((Size)b >= p->UpvaluesSize) {
        return VFail(L, MLUA_E(127, "bytecode upvalue index out of range"));
      }
      break;
    default:
      break;
    }
    pc += size;
  }
  return TRUE;
}

static Bool VApply(MLuaState *L, MLuaProto *p, U32 in, Size pop, Size push,
                   U32 *out) {
  Size height;
  Size next;
  if (VIsDynamic(in)) {
    /* A normal expression consumer observes one result. The VM guarantees at
     * least one (nil for an empty return); only ADJUST/CALLM/APPENDM/return
     * and generic-loop bytecode may consume the full dynamic segment. */
    height = VHeight(in) + 1;
  } else {
    height = VHeight(in);
  }
  if (height < pop || !MLuaSizeAdd(height - pop, push, &next) ||
      next > p->MaxStackSize) {
    return VFail(L, MLUA_E(128, "bytecode evaluator stack out of range"));
  }
  *out = VFixed(next);
  return TRUE;
}

/* Walk back one instruction from *pc, requiring long-form opcode `want`;
 * stores its operand and moves *pc to its start. */
static Bool VExpectPrev(MLuaProto *p, const U32 *states, Size *pc,
                        MLuaOpCode want, U8 *b) {
  Size start;
  MLuaOpCode op;
  if (!VPrevInstr(p, states, *pc, &start, &op, b) || op != want) {
    return FALSE;
  }
  *pc = start;
  return TRUE;
}

/* The generic-for head the parser emits ahead of GLOOP_STEP (any mix of
 * long and short encodings):
 *   LOADINT nvars; SETLOCAL base+4; LOADK bodyK; SETLOCAL base+3;
 *   GLOOP_CALL base; CALL 2; GLOOP_STEP base */
static Bool VGLoopInfo(MLuaState *L, MLuaProto *p, const U32 *states,
                       Size stepPC, U8 base, Size *body, Size *nvars) {
  Size pc = stepPC;
  U8 callArgs, headBase, slot3, kIndex, slot4, countByte;
  I32 bodyPC;
  I32 count;
  if (!VExpectPrev(p, states, &pc, OP_CALL, &callArgs) || callArgs != 2 ||
      !VExpectPrev(p, states, &pc, OP_GLOOP_CALL, &headBase) ||
      headBase != base ||
      !VExpectPrev(p, states, &pc, OP_SETLOCAL, &slot3) ||
      slot3 != (U8)(base + 3) ||
      !VExpectPrev(p, states, &pc, OP_LOADK, &kIndex) ||
      !VExpectPrev(p, states, &pc, OP_SETLOCAL, &slot4) ||
      slot4 != (U8)(base + 4) ||
      !VExpectPrev(p, states, &pc, OP_LOADINT, &countByte)) {
    return VFail(L, MLUA_E(129, "invalid generic-loop bytecode shape"));
  }
  count = (I8)countByte;
  if (count <= 0 || count > 16 ||
      !VCheckLocalSpan(L, p, base, (Size)(5 + count)) ||
      !VConstantInt(p, kIndex, &bodyPC) || bodyPC < 0 ||
      !VIsStart(states, p->CodeSize, (Size)(U32)bodyPC)) {
    return VFail(L, MLUA_E(130, "invalid generic-loop metadata"));
  }
  *body = (Size)(U32)bodyPC;
  *nvars = (Size)count;
  return TRUE;
}

static Bool VNLoopBody(MLuaState *L, MLuaProto *p, const U32 *states,
                       Size stepPC, U8 base, Size *body) {
  Size pc = 0;
  Bool found = FALSE;
  while (pc < stepPC) {
    Size size = MLuaOpSize((MLuaOpCode)p->Code[pc]);
    if (p->Code[pc] == OP_NLOOP_PREP && p->Code[pc + 1] == base) {
      *body = pc + size;
      found = TRUE;
    }
    pc += size;
  }
  if (!found || !VIsStart(states, p->CodeSize, *body)) {
    return VFail(L, MLUA_E(131, "numeric loop step has no matching preparation"));
  }
  return TRUE;
}

static Bool VVerifyCode(MLuaState *L, MLuaProto *p, Bool parsed) {
  Size stateBytes;
  Size mark = MLuaAllocCheckpoint(L);
  Bool savedPending = L->GCPending;
  U8 declaredMax = p->MaxStackSize;
  Size observedMax = 0;
  U32 *states;
  Bool ok = FALSE;

  if (!MLuaSizeMul(p->CodeSize, sizeof(U32), &stateBytes)) {
    return VFail(L, MLUA_E(121, "bytecode verifier workspace too large"));
  }
  states = (U32 *)MLuaAlloc(L, stateBytes);
  if (!states) {
    return VFail(L, MLUA_E(132, "out of memory verifying bytecode"));
  }
  if (parsed) {
    p->MaxStackSize = 255;
  }
  if (!VCheckOperands(L, p, states)) {
    goto done;
  }
  states[0] = VFixed(0);

  /* Each instruction is processed at most once.  Iterate until the fixed
   * point instead of imposing an arbitrary pass cap that could reject valid
   * functions with deeply nested backward control flow. */
  for (;;) {
    Size pc = 0;
    Bool processedAny = FALSE;
    while (pc < p->CodeSize) {
      Size size = MLuaOpSize((MLuaOpCode)p->Code[pc]);
      U32 stored = states[pc];
      U32 in;
      U32 out;
      MLuaOpCode op;
      U8 b;
      Size next;
      Bool terminal = FALSE;

      if (stored == V_NOT_INSTR || (stored & V_DATA_MASK) == V_UNREACHED ||
          (stored & V_PROCESSED) != 0) {
        pc += size;
        continue;
      }
      processedAny = TRUE;
      states[pc] = stored | V_PROCESSED;
      in = stored & V_DATA_MASK;
      if ((VIsDynamic(in) ? VHeight(in) + 1 : VHeight(in)) > observedMax) {
        observedMax = VIsDynamic(in) ? VHeight(in) + 1 : VHeight(in);
      }
      op = MLuaDecodeInstr(p->Code, pc, p->CodeSize, &b, &size);
      next = pc + size;
      out = in;

      switch (op) {
      case OP_NOP:
      case OP_CLEARLOCAL:
      case OP_CLOSE:
        break; /* Stack and LastCallResults segment stay intact. */

      case OP_LOADNIL:
      case OP_LOADTRUE:
      case OP_LOADFALSE:
      case OP_LOADINT:
      case OP_LOADK:
      case OP_GETLOCAL:
      case OP_GETLOCAL_CLEAR:
      case OP_GETUPVAL:
      case OP_GETGLOBAL_K:
      case OP_GETTABLE_LL:
      case OP_NEWTABLE:
      case OP_CLOSURE:
        if (!VApply(L, p, in, 0, 1, &out))
          goto done;
        break;

      case OP_GETLOCAL2:
        if (!VApply(L, p, in, 0, 2, &out))
          goto done;
        break;

      case OP_SETLOCAL:
      case OP_SETUPVAL:
      case OP_SETGLOBAL_K:
      case OP_SETTABLE_LL:
        if (!VApply(L, p, in, 1, 0, &out))
          goto done;
        break;

      case OP_ADD_SET:
      case OP_SETGLOBAL:
      case OP_SETFIELD_K_POP:
        if (!VApply(L, p, in, 2, 0, &out))
          goto done;
        break;

      case OP_GETGLOBAL:
      case OP_GETFIELD_K:
      case OP_LOADKX:
      case OP_NOT:
      case OP_UNM:
      case OP_LEN:
        if (!VApply(L, p, in, 1, 1, &out))
          goto done;
        break;

      case OP_POP:
        if (!VApply(L, p, in, b, 0, &out))
          goto done;
        break;

      case OP_DUP:
        if (!VApply(L, p, in, 1, 2, &out))
          goto done;
        break;

      case OP_SWAP:
        if (!VApply(L, p, in, 2, 2, &out))
          goto done;
        break;

      case OP_GETTABLE:
      case OP_EQ:
      case OP_NEQ:
      case OP_LT:
      case OP_LE:
      case OP_ADD:
      case OP_SUB:
      case OP_MUL:
      case OP_DIV:
      case OP_MOD:
      case OP_POW:
        if (!VApply(L, p, in, 2, 1, &out))
          goto done;
        break;

      case OP_SETTABLE:
        if (!VApply(L, p, in, 3, 1, &out))
          goto done;
        break;

      case OP_APPEND:
      case OP_SETFIELD_K:
        if (!VApply(L, p, in, 2, 1, &out))
          goto done;
        break;

      case OP_SETTABLE_POP:
        if (!VApply(L, p, in, 3, 0, &out))
          goto done;
        break;

      case OP_SELF_K:
        if (!VApply(L, p, in, 1, 2, &out))
          goto done;
        break;

      case OP_CONCAT:
        if (!VApply(L, p, in, b, 1, &out))
          goto done;
        break;

      case OP_JMP:
      case OP_LOOP: {
        Size target;
        I32 off = op == OP_JMP ? (I8)b : -(I32)b;
        if (!VStaticTarget(L, p, states, next, off, &target) ||
            !VPropagate(L, p, states, target, in, FALSE))
          goto done;
        terminal = TRUE;
        break;
      }

      case OP_JMPF:
      case OP_JMPT:
      case OP_JMPF_EQ:
      case OP_JMPF_NEQ:
      case OP_JMPF_LT:
      case OP_JMPF_LE: {
        Size target;
        Size pop = (op == OP_JMPF || op == OP_JMPT) ? 1 : 2;
        if (!VApply(L, p, in, pop, 0, &out) ||
            !VStaticTarget(L, p, states, next, (I8)b, &target) ||
            !VPropagate(L, p, states, target, out, FALSE))
          goto done;
        break;
      }

      case OP_JMP_S:
      case OP_LOOP_S: {
        I32 amount;
        Size target;
        if (!VPreviousLoadInt(p, states, pc, &amount) ||
            (op == OP_LOOP_S && amount < 0) ||
            !VApply(L, p, in, 1, 0, &out) ||
            !VStaticTarget(L, p, states, next,
                           op == OP_JMP_S ? amount : -amount,
                           &target) ||
            !VPropagate(L, p, states, target, out, FALSE))
          goto done;
        terminal = TRUE;
        break;
      }

      case OP_CLOSURE_S: {
        I32 index;
        if (!VPreviousLoadInt(p, states, pc, &index) || index < 0 ||
            (Size)(U32)index >= p->ProtosSize ||
            !VApply(L, p, in, 1, 1, &out)) {
          if (!L->ErrorMsg)
            VFail(L, MLUA_E(133, "invalid stack-carried prototype index"));
          goto done;
        }
        break;
      }

      case OP_NLOOP_PREP: {
        I32 exitPC;
        I32 bodyPC;
        Size exitTarget;
        U32 exitState;
        U32 bodyState;
        Size head = pc;
        U8 exitK, bodyK;
        if (!VExpectPrev(p, states, &head, OP_LOADK, &bodyK) ||
            !VExpectPrev(p, states, &head, OP_LOADK, &exitK) ||
            !VConstantInt(p, exitK, &exitPC) ||
            !VConstantInt(p, bodyK, &bodyPC) || bodyPC < 0 ||
            (Size)(U32)bodyPC != next || exitPC < 0 ||
            !VIsStart(states, p->CodeSize, (Size)(U32)exitPC) ||
            !VApply(L, p, in, 5, 0, &exitState) ||
            !VApply(L, p, in, 5, 1, &bodyState)) {
          if (!L->ErrorMsg)
            VFail(L, MLUA_E(134, "invalid numeric-loop metadata"));
          goto done;
        }
        exitTarget = (Size)(U32)exitPC;
        if (!VPropagate(L, p, states, exitTarget, exitState, FALSE) ||
            !VPropagate(L, p, states, next, bodyState, TRUE))
          goto done;
        terminal = TRUE;
        break;
      }

      case OP_NLOOP_STEP: {
        Size body;
        U32 continueState;
        if (VIsDynamic(in) || !VNLoopBody(L, p, states, pc, b, &body) ||
            !VApply(L, p, in, 0, 1, &continueState) ||
            !VPropagate(L, p, states, body, continueState, FALSE))
          goto done;
        break;
      }

      case OP_GLOOP_CALL:
        if (!VApply(L, p, in, 0, 3, &out))
          goto done;
        break;

      case OP_GLOOP_STEP: {
        Size body;
        Size nvars;
        Size base;
        U32 failState;
        U32 bodyState;
        if (!VIsDynamic(in) ||
            !VGLoopInfo(L, p, states, pc, b, &body, &nvars)) {
          if (!L->ErrorMsg)
            VFail(L, MLUA_E(135, "generic loop does not consume call results"));
          goto done;
        }
        base = VHeight(in);
        if (!VApply(L, p, VFixed(base), 0, 0, &failState) ||
            !VApply(L, p, VFixed(base), 0, nvars, &bodyState) ||
            !VPropagate(L, p, states, body, bodyState, FALSE))
          goto done;
        out = failState;
        break;
      }

      case OP_CALL:
      case OP_TAILCALL: {
        Size height;
        Size base;
        if (VIsDynamic(in)) {
          height = VHeight(in) + 1;
        } else {
          height = VHeight(in);
        }
        if (height < (Size)b + 1) {
          VFail(L, MLUA_E(136, "bytecode call stack underflow"));
          goto done;
        }
        base = height - (Size)b - 1;
        if (base >= p->MaxStackSize) {
          VFail(L, MLUA_E(137, "bytecode call has no result capacity"));
          goto done;
        }
        if (op == OP_TAILCALL) {
          terminal = TRUE;
        } else {
          out = VDynamic(base);
        }
        break;
      }

      case OP_INTRINSIC: {
        /* [f, Arity args] -> one value, like CALL1 Arity. Only sealed
         * states run it (its library binding is fixed there). */
        Size height = VHeight(in);
        Size base;
        if (b >= MLUA_INTRINSIC_COUNT || !MLuaIsSealed(L)) {
          VFail(L, MLUA_E(138, "invalid bytecode intrinsic"));
          goto done;
        }
        if (VIsDynamic(in) || height < (Size)MLuaIntrinsics[b].Arity + 1) {
          VFail(L, MLUA_E(136, "bytecode call stack underflow"));
          goto done;
        }
        base = height - (Size)MLuaIntrinsics[b].Arity - 1;
        out = VFixed(base + 1);
        break;
      }

      case OP_CALL0:
      case OP_CALL1: {
        /* CALL B then ADJUST 0/1: a fixed height afterwards */
        Size height = VIsDynamic(in) ? VHeight(in) + 1 : VHeight(in);
        Size base;
        if (height < (Size)b + 1) {
          VFail(L, MLUA_E(136, "bytecode call stack underflow"));
          goto done;
        }
        base = height - (Size)b - 1;
        if (base + (Size)(op - OP_CALL0) > p->MaxStackSize ||
            base >= p->MaxStackSize) {
          VFail(L, MLUA_E(137, "bytecode call has no result capacity"));
          goto done;
        }
        out = VFixed(base + (Size)(op - OP_CALL0));
        break;
      }

      case OP_CALLM: {
        Size resultBase;
        if (VIsDynamic(in)) {
          resultBase = VHeight(in);
        } else {
          Size count = VLRCount(in);
          if (count == (Size)-1 || VLRBase(in) + count != VHeight(in)) {
            VFail(L, MLUA_E(139, "bytecode CALLM has no live result segment"));
            goto done;
          }
          resultBase = VLRBase(in);
        }
        if (resultBase < (Size)b + 1) {
          VFail(L, MLUA_E(140, "bytecode CALLM stack underflow"));
          goto done;
        }
        resultBase -= (Size)b + 1;
        if (resultBase >= p->MaxStackSize) {
          VFail(L, MLUA_E(137, "bytecode call has no result capacity"));
          goto done;
        }
        out = VDynamic(resultBase);
        break;
      }

      case OP_VARARG:
        if (!p->IsVararg) {
          VFail(L, MLUA_E(141, "bytecode VARARG used by non-vararg function"));
          goto done;
        }
        if (b == 0) {
          if (VIsDynamic(in)) {
            VFail(L, MLUA_E(142, "bytecode nests variable result segments"));
            goto done;
          }
          out = VDynamic(VHeight(in));
        } else if (!VApply(L, p, in, 0, b, &out)) {
          goto done;
        }
        break;

      case OP_ADJUST: {
        Size base;
        Size count;
        Size height;
        if (VIsDynamic(in)) {
          base = VHeight(in);
        } else {
          count = VLRCount(in);
          if (count == (Size)-1 || VLRBase(in) + count != VHeight(in)) {
            VFail(L, MLUA_E(143, "bytecode ADJUST has no live result segment"));
            goto done;
          }
          base = VLRBase(in);
        }
        if (!MLuaSizeAdd(base, b, &height) || height > p->MaxStackSize) {
          VFail(L, MLUA_E(144, "bytecode ADJUST exceeds evaluator stack"));
          goto done;
        }
        out = VFixed(height);
        break;
      }

      case OP_APPENDM: {
        Size base;
        Size count;
        if (VIsDynamic(in)) {
          base = VHeight(in);
        } else {
          count = VLRCount(in);
          if (count == (Size)-1 || VLRBase(in) + count != VHeight(in)) {
            VFail(L, MLUA_E(145, "bytecode APPENDM has no live result segment"));
            goto done;
          }
          base = VLRBase(in);
        }
        if (base == 0) {
          VFail(L, MLUA_E(146, "bytecode APPENDM has no table operand"));
          goto done;
        }
        out = VFixed(base);
        break;
      }

      case OP_RET:
      case OP_RET0:
      case OP_RET1:
        if (VIsDynamic(in) && op == OP_RET0) {
          VFail(L, MLUA_E(147, "bytecode RET0 cannot consume variable results"));
          goto done;
        }
        if (!VIsDynamic(in)) {
          Size height = VHeight(in);
          Size need = op == OP_RET ? b : (op == OP_RET1 ? 1 : 0);
          if (height < need || (need == 0 && height >= p->MaxStackSize)) {
            VFail(L, MLUA_E(148, "bytecode return stack out of range"));
            goto done;
          }
        }
        terminal = TRUE;
        break;

      default:
        VFail(L, MLUA_E(123, "invalid bytecode opcode"));
        goto done;
      }

      if (!terminal && !VPropagate(L, p, states, next, out, TRUE)) {
        goto done;
      }
      if (!terminal &&
          (VIsDynamic(out) ? VHeight(out) + 1 : VHeight(out)) > observedMax) {
        observedMax = VIsDynamic(out) ? VHeight(out) + 1 : VHeight(out);
      }
      pc += size;
    }
    if (!processedAny) {
      ok = TRUE;
      break;
    }
  }

  if (ok && parsed) {
    p->MaxStackSize = (U8)(observedMax > 2 ? observedMax : 2);
  }

done:
  if (!ok && parsed) {
    p->MaxStackSize = declaredMax;
  }
  MLuaAllocRelease(L, states);
  MLuaAllocRewind(L, mark);
  L->GCPending = savedPending;
  return ok;
}

static Bool VVerifyTree(MLuaState *L, MLuaProto *p, MLuaProto *parent,
                        Size depth, Bool parsed) {
  Size i;
  if (!p || depth >= MLUA_UNDUMP_MAX_DEPTH) {
    return VFail(L, MLUA_E(81, "bytecode prototype nesting too deep"));
  }
  if (p->UpvaluesSize > 255) {
    return VFail(L, MLUA_E(85, "bytecode upvalue table too large"));
  }
  if (!parent && p->UpvaluesSize != 0) {
    return VFail(L, MLUA_E(149, "bytecode root function has upvalues"));
  }
  if (parent) {
    for (i = 0; i < p->UpvaluesSize; i++) {
      MLuaUpvalDesc d = p->Upvalues[i];
      if (d.InStack > 1 ||
          (d.InStack && (Size)d.Index >= parent->NumLocals) ||
          (!d.InStack && (Size)d.Index >= parent->UpvaluesSize)) {
        return VFail(L, MLUA_E(88, "invalid bytecode upvalue descriptor"));
      }
    }
  }
  if (!VVerifyCode(L, p, parsed)) {
    return FALSE;
  }
  for (i = 0; i < p->ProtosSize; i++) {
    if (!VVerifyTree(L, p->Protos[i], p, depth + 1, parsed)) {
      return FALSE;
    }
  }
  return TRUE;
}

Bool MLuaVerifyProto(MLuaState *L, MLuaProto *proto) {
  if (!L || !proto) {
    return FALSE;
  }
  L->ErrorMsg = NULL;
  return VVerifyTree(L, proto, NULL, 0, FALSE);
}

Bool MLuaVerifyParsedProto(MLuaState *L, MLuaProto *proto) {
  if (!L || !proto) {
    return FALSE;
  }
  L->ErrorMsg = NULL;
  return VVerifyTree(L, proto, NULL, 0, TRUE);
}

#endif /* MLUA_ENABLE_VERIFIER */
