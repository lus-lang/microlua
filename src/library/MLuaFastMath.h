/*
 * MicroLua - MLuaFastMath.h
 * Approximate sqrt/exp/log for MLUA_FAST_MATH (opt-in LOSSY math).
 *
 * Each works on the binary32 bit pattern -- exponent arithmetic in place of
 * range-reduction loops -- and needs no library call: the cases they skip
 * (zero, negatives, NaN/inf, magnitudes outside binary32's normal range)
 * fall back to the exact MathSqrt/MathExp/MathLog. Relative error bounds,
 * checked by TestCore over the whole normal range (measured on a binary64
 * host: sqrt 4.8e-6, exp 1.6e-7, log 5.7e-8; the exp/log bounds leave room
 * for binary32 evaluation on targets where double is float):
 *
 *   MLuaFastSqrt  <= 5e-6   inverse-sqrt seed 0x5F375A86 (the refined
 *                           0x5F3759DF), two Newton steps, then x * 1/sqrt
 *   MLuaFastExp   <= 3e-6   e^x = 2^k * e^r, |r| <= ln2/2, degree-6 Taylor,
 *                           2^k built directly in the exponent field
 *   MLuaFastLog   <= 2e-7   log x = e*ln2 + log m, m in [sqrt(1/2), sqrt 2),
 *                           log m = 2 atanh((m-1)/(m+1)) to the s^9 term
 *                           (absolute error near x = 1)
 *
 * They exist for cores whose float math is software (the eZ80's binary32
 * libm, FPU-less Cortex-M). With a hardware FPU, sqrt is one instruction and
 * these are slower: leave MLUA_FAST_MATH off there.
 */

#ifndef MLUA_FAST_MATH_H
#define MLUA_FAST_MATH_H

#include "MLuaCore.h"

typedef union {
  float F;
  U32 U;
} MLuaF32Bits;

/* Inside binary32's normal range, where the bit tricks hold */
static inline Bool MLuaFastNormal(double x) {
  return x >= 1.1754944e-38 && x <= 3.4028234e38;
}

static inline double MLuaFastSqrt(double x) {
  MLuaF32Bits b;
  float f, y;
  if (!MLuaFastNormal(x)) {
    return MathSqrt(x);
  }
  f = (float)x;
  b.F = f;
  b.U = 0x5F375A86U - (b.U >> 1); /* ~1/sqrt(f) to within ~3.4% */
  y = b.F;
  y = y * (1.5f - 0.5f * f * y * y);
  y = y * (1.5f - 0.5f * f * y * y);
  return (double)(f * y);
}

static inline double MLuaFastExp(double x) {
  MLuaF32Bits scale;
  double r, p;
  int k;
  if (!(x > -87.0 && x < 88.0)) { /* NaN, overflow, underflow */
    return MathExp(x);
  }
  k = (int)(x * 1.4426950408889634 + (x < 0 ? -0.5 : 0.5));
  r = x - (double)k * 0.6931471805599453;
  p = 1.0 +
      r * (1.0 +
           r * (0.5 + r * (1.0 / 6 + r * (1.0 / 24 +
                                          r * (1.0 / 120 + r * (1.0 / 720))))));
  scale.U = (U32)(k + 127) << 23; /* 2^k, k in [-126, 127] */
  return p * (double)scale.F;
}

static inline double MLuaFastLog(double x) {
  MLuaF32Bits b;
  double m, s, s2;
  int e;
  if (!MLuaFastNormal(x)) {
    return MathLog(x);
  }
  b.F = (float)x;
  e = (int)((b.U >> 23) & 0xFF) - 127;
  b.U = (b.U & 0x007FFFFFU) | 0x3F800000U; /* mantissa in [1, 2) */
  m = (double)b.F;
  if (m > 1.4142135623730951) {
    m *= 0.5;
    e++;
  }
  s = (m - 1.0) / (m + 1.0);
  s2 = s * s;
  return (double)e * 0.6931471805599453 +
         2.0 * s *
             (1.0 + s2 * (1.0 / 3 + s2 * (1.0 / 5 + s2 * (1.0 / 7 + s2 / 9))));
}

#endif /* MLUA_FAST_MATH_H */
