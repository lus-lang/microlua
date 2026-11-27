/*
 * MicroLua - MLuaErrors.h
 * The error message table behind MLUA_E (MLuaCore.h).
 *
 * Every error the core raises is written MLUA_E(code, "text") at its site.
 * Normal builds compile the text; MLUA_ERROR_CODES builds compile only
 * "\x1B" "E<code>" (the message text never reaches the image), and the
 * embedder may install MLuaSetErrorText to turn codes back into text -- the
 * REPL does, from this table. tools/check_error_codes.py (guard suite)
 * keeps every site's code and text in step with this list: codes are
 * stable, so a new message takes the next free number.
 */

#ifndef MLUA_ERRORS_H
#define MLUA_ERRORS_H

#define MLUA_ERROR_TABLE(X) \
  X(1, "invalid format input") \
  X(2, "number out of range") \
  X(3, "format too large") \
  X(4, "out of memory") \
  X(5, "invalid number: expected exponent digits") \
  X(6, "unfinished string") \
  X(7, "invalid escape sequence") \
  X(8, "invalid long string delimiter") \
  X(9, "unfinished long string") \
  X(10, "unexpected character '~'") \
  X(11, "unexpected character") \
  X(12, "unexpected token") \
  X(13, "source nesting too deep") \
  X(14, "too many constants in function") \
  X(15, "too many local variables (max 255)") \
  X(16, "too many local variables") \
  X(17, "scope nesting too deep") \
  X(18, "too many upvalues (max 255)") \
  X(19, "too many upvalues") \
  X(20, "too many pending jumps") \
  X(21, "'...' used outside vararg function") \
  X(22, "unexpected token in expression") \
  X(23, "expected field name") \
  X(24, "expected method name after ':'") \
  X(25, "expected arguments after method name") \
  X(26, "expected function name") \
  X(27, "expected variable name") \
  X(28, "too many loop variables (max 16)") \
  X(29, "expected '=' or 'in' after for variable") \
  X(30, "out of memory for function") \
  X(31, "expected parameter name") \
  X(32, "function too large") \
  X(33, "expression too complex") \
  X(34, "too many nested functions") \
  X(35, "invalid assignment target") \
  X(36, "too many assignment targets (max 8)") \
  X(37, "expected assignment target") \
  X(38, "invalid string buffer") \
  X(39, "string too long") \
  X(40, "invalid string builder") \
  X(41, "invalid string vector") \
  X(42, "table overflow") \
  X(43, "attempt to create a hole in a table array") \
  X(44, "attempt to assign to a sealed global") \
  X(45, "attempt to modify a sealed library") \
  X(46, "table operation failed") \
  X(47, "attempt to index a nil value") \
  X(48, "attempt to index a non-table value") \
  X(49, "null coroutine result count") \
  X(50, "negative coroutine argument count") \
  X(51, "null coroutine argument vector") \
  X(52, "cannot resume non-thread") \
  X(53, "cannot resume dead coroutine") \
  X(54, "cannot resume non-suspended coroutine") \
  X(55, "C stack overflow") \
  X(56, "coroutine argument stack overflow") \
  X(57, "invalid coroutine yield window") \
  X(58, "coroutine result stack overflow") \
  X(59, "invalid coroutine yield result count") \
  X(60, "attempt to yield from outside a coroutine") \
  X(61, "attempt to yield across a C-call boundary") \
  X(62, "error") \
  X(63, "invalid bytecode buffer") \
  X(64, "bytecode allocation budget too large") \
  X(65, "bad bytecode magic") \
  X(66, "unsupported bytecode version") \
  X(67, "unsupported bytecode endianness") \
  X(68, "bytecode requires sealed libraries") \
  X(69, "unsupported bytecode format") \
  X(70, "trailing data after bytecode chunk") \
  X(71, "truncated bytecode") \
  X(72, "invalid bytecode varint") \
  X(73, "invalid bytecode string index") \
  X(74, "bytecode string pool too large") \
  X(75, "out of memory loading bytecode") \
  X(76, "bytecode string too large") \
  X(77, "invalid bytecode constant tag") \
  X(78, "bytecode needs a sealed library function this state lacks") \
  X(79, "invalid bytecode line map") \
  X(80, "bytecode allocation budget exceeded") \
  X(81, "bytecode prototype nesting too deep") \
  X(82, "invalid bytecode stack size") \
  X(83, "bytecode code section too large") \
  X(84, "bytecode constant table too large") \
  X(85, "bytecode upvalue table too large") \
  X(86, "bytecode proto table too large") \
  X(87, "bytecode line map too large") \
  X(88, "invalid bytecode upvalue descriptor") \
  X(89, "invalid bytecode proto reference") \
  X(90, "attempt to perform arithmetic on a non-number value") \
  X(91, "negative argument count") \
  X(92, "invalid result count") \
  X(93, "not enough values on the stack") \
  X(94, "stack overflow") \
  X(95, "attempt to call an invalid function") \
  X(96, "no suspended frames to resume") \
  X(97, "attempt to execute an invalid closure") \
  X(98, "not enough arguments to execute") \
  X(99, "invalid source buffer") \
  X(100, "invalid input buffer") \
  X(101, "source compiler disabled") \
  X(102, "no global environment to seal") \
  X(103, "call stack overflow") \
  X(104, "argument stack overflow") \
  X(105, "invalid function prototype index") \
  X(106, "invalid upvalue reference") \
  X(107, "invalid upvalue") \
  X(108, "unknown opcode") \
  X(109, "bytecode load error") \
  X(110, "attempt to get length of a nil value") \
  X(111, "attempt to get length of a non-string/table value") \
  X(112, "attempt to concatenate a nil value") \
  X(113, "attempt to concatenate a non-string value") \
  X(114, "attempt to call a nil value") \
  X(115, "attempt to call a non-function value") \
  X(116, "bytecode jump target is not an instruction") \
  X(117, "bytecode jumps into a stack-carried instruction") \
  X(118, "bytecode stack state differs at control-flow join") \
  X(119, "bytecode local index out of range") \
  X(120, "bytecode function has no instructions") \
  X(121, "bytecode verifier workspace too large") \
  X(122, "truncated bytecode instruction") \
  X(123, "invalid bytecode opcode") \
  X(124, "bytecode uses fused-locals opcodes this build omits") \
  X(125, "bytecode constant index out of range") \
  X(126, "bytecode proto index out of range") \
  X(127, "bytecode upvalue index out of range") \
  X(128, "bytecode evaluator stack out of range") \
  X(129, "invalid generic-loop bytecode shape") \
  X(130, "invalid generic-loop metadata") \
  X(131, "numeric loop step has no matching preparation") \
  X(132, "out of memory verifying bytecode") \
  X(133, "invalid stack-carried prototype index") \
  X(134, "invalid numeric-loop metadata") \
  X(135, "generic loop does not consume call results") \
  X(136, "bytecode call stack underflow") \
  X(137, "bytecode call has no result capacity") \
  X(138, "invalid bytecode intrinsic") \
  X(139, "bytecode CALLM has no live result segment") \
  X(140, "bytecode CALLM stack underflow") \
  X(141, "bytecode VARARG used by non-vararg function") \
  X(142, "bytecode nests variable result segments") \
  X(143, "bytecode ADJUST has no live result segment") \
  X(144, "bytecode ADJUST exceeds evaluator stack") \
  X(145, "bytecode APPENDM has no live result segment") \
  X(146, "bytecode APPENDM has no table operand") \
  X(147, "bytecode RET0 cannot consume variable results") \
  X(148, "bytecode return stack out of range") \
  X(149, "bytecode root function has upvalues") \
  X(150, "bad argument #1 to 'create' (function expected)") \
  X(151, "cannot close a running coroutine") \
  X(152, "dump size changed") \
  X(153, "format size changed") \
  X(154, "pack integer out of range") \
  X(155, "bad argument #1 to 'insert' (table expected)") \
  X(156, "bad argument #2 to 'insert' (number expected)") \
  X(157, "bad argument #2 to 'insert' (position out of bounds)")

#endif /* MLUA_ERRORS_H */
