/*
 * MicroLua - MLuaConvert.c
 * String/Number conversion and formatting utilities
 */

#include "MLuaConvert.h"
#include "MLuaString.h"

/* ========================================================================== */
/* Integer to String                                                          */
/* ========================================================================== */

Size MLuaIntToStr(MLuaFmtInt n, char *buf) {
  char tmp[32];
  int i = 0;
  Size len = 0;
  Bool neg = FALSE;
  MLuaFmtUint u;

  /* Negate through unsigned so the most-negative value is exact (its
   * signed negation would overflow, visibly so once MLuaFmtInt is I32). */
  if (n < 0) {
    neg = TRUE;
    u = (MLuaFmtUint)0 - (MLuaFmtUint)n;
  } else {
    u = (MLuaFmtUint)n;
  }

  /* Handle zero */
  if (u == 0) {
    buf[0] = '0';
    buf[1] = '\0';
    return 1;
  }

  /* Build digits in reverse */
  while (u > 0) {
    tmp[i++] = '0' + (int)(u % 10);
    u /= 10;
  }

  /* Add sign */
  if (neg) {
    buf[len++] = '-';
  }

  /* Reverse digits */
  while (i > 0) {
    buf[len++] = tmp[--i];
  }

  buf[len] = '\0';
  return len;
}

/* ========================================================================== */
/* Double to String                                                           */
/* ========================================================================== */

Size MLuaDoubleToStr(double d, char *buf, int prec) {
  Size len = 0;
  Bool neg = FALSE;
  I64 intPart;
  double fracPart;
  int i;
  char tmp[32];
  int ti = 0;

  /* Handle special cases */
  if (d != d) { /* NaN */
    buf[0] = 'n';
    buf[1] = 'a';
    buf[2] = 'n';
    buf[3] = '\0';
    return 3;
  }

  if (d == MathHuge) {
    buf[0] = 'i';
    buf[1] = 'n';
    buf[2] = 'f';
    buf[3] = '\0';
    return 3;
  }

  if (d == -MathHuge) {
    buf[0] = '-';
    buf[1] = 'i';
    buf[2] = 'n';
    buf[3] = 'f';
    buf[4] = '\0';
    return 4;
  }

  /* Handle negative */
  if (d < 0) {
    neg = TRUE;
    d = -d;
  }

  /* Default precision */
  if (prec < 0)
    prec = 14;
  if (prec > 32)
    prec = 32;

  /* Converting a finite double outside I64's range to I64 is undefined C.
   * Use a compact scientific representation for that range instead. */
  if (d >= 9223372036854775808.0) {
    int exponent = 0;
    Size mantissaLen;
    char expBuf[32];
    Size expLen;
    while (d >= 10.0) {
      d /= 10.0;
      exponent++;
    }
    mantissaLen = MLuaDoubleToStr(d, buf + (neg ? 1 : 0), prec);
    if (neg) {
      buf[0] = '-';
      mantissaLen++;
    }
    buf[mantissaLen++] = 'e';
    buf[mantissaLen++] = '+';
    expLen = MLuaIntToStr((MLuaFmtInt)exponent, expBuf);
    MemCpy(buf + mantissaLen, expBuf, expLen + 1);
    return mantissaLen + expLen;
  }

  /* Split into integer and fractional parts */
  intPart = (I64)d;
  fracPart = d - (double)intPart;

  /* Integer part */
  if (intPart == 0) {
    tmp[ti++] = '0';
  } else {
    I64 t = intPart;
    while (t > 0) {
      tmp[ti++] = '0' + (int)(t % 10);
      t /= 10;
    }
  }

  if (neg)
    buf[len++] = '-';
  while (ti > 0)
    buf[len++] = tmp[--ti];

  /* Fractional part */
  if (prec > 0 && fracPart > 0) {
    buf[len++] = '.';

    for (i = 0; i < prec; i++) {
      fracPart *= 10.0;
      int digit = (int)fracPart;
      buf[len++] = '0' + digit;
      fracPart -= digit;

      /* Stop if remaining fraction is negligible */
      if (fracPart < 1e-15)
        break;
    }

    /* Remove trailing zeros */
    while (len > 1 && buf[len - 1] == '0')
      len--;
    if (buf[len - 1] == '.')
      len--;
  }

  buf[len] = '\0';
  return len;
}

/* ========================================================================== */
/* Value to String                                                            */
/* ========================================================================== */

/*
 * Helper: Write hex pointer address to buffer (without 0x prefix)
 */
static Size WriteHexPtr(void *ptr, char *buf, Size bufLen) {
  UPtr p = (UPtr)ptr;
  char tmp[32];
  int ti = 0;
  Size len = 0;
  static const char hex[] = "0123456789abcdef";

  if (p == 0) {
    if (bufLen >= 2) {
      buf[0] = '0';
      buf[1] = '\0';
      return 1;
    }
    return 0;
  }

  /* Build hex digits in reverse */
  while (p > 0) {
    tmp[ti++] = hex[p & 0xF];
    p >>= 4;
  }

  /* Write to buffer */
  if (bufLen >= 3) {
    buf[len++] = '0';
    buf[len++] = 'x';
  }
  while (ti > 0 && len < bufLen - 1) {
    buf[len++] = tmp[--ti];
  }
  buf[len] = '\0';
  return len;
}

/*
 * Convert any Lua value to a string representation.
 * For non-stringifiable types (tables, functions, etc.), returns "typename:
 * 0xADDR" Returns the number of characters written (not including null
 * terminator).
 */
Size MLuaValueToStr(MLuaState *L, MLuaValue v, char *buf, Size bufLen) {
  UNUSED(L);

  if (bufLen == 0)
    return 0;

  /* nil */
  if (IsNil(v)) {
    if (bufLen >= 4) {
      buf[0] = 'n';
      buf[1] = 'i';
      buf[2] = 'l';
      buf[3] = '\0';
      return 3;
    }
    return 0;
  }

  /* true */
  if (IsTrue(v)) {
    if (bufLen >= 5) {
      buf[0] = 't';
      buf[1] = 'r';
      buf[2] = 'u';
      buf[3] = 'e';
      buf[4] = '\0';
      return 4;
    }
    return 0;
  }

  /* false */
  if (IsFalse(v)) {
    if (bufLen >= 6) {
      buf[0] = 'f';
      buf[1] = 'a';
      buf[2] = 'l';
      buf[3] = 's';
      buf[4] = 'e';
      buf[5] = '\0';
      return 5;
    }
    return 0;
  }

  /* Integer */
  if (IsInt(v)) {
    return MLuaIntToStr(MLuaGetIntVal(v), buf);
  }

  /* Float: NaN-boxed inline on 64-bit, a heap OBJTYPE_NUMBER on the 32-bit
   * tagging path. */
#if MLUA_PTR_SIZE == 8
  if (IsDouble(v)) {
    return MLuaDoubleToStr(GetDouble(v), buf, -1);
  }
#else
  if (IsPtr(v) &&
      MLUA_OBJTYPE((MLuaGCHeader *)GetPtr(v)) == OBJTYPE_NUMBER) {
    return MLuaDoubleToStr(MLuaToNumber(v), buf, -1);
  }
#endif

  /* Short string (inline) */
  if (IsShortStr(v)) {
    const char *s = MLuaStringData(v);
    Size len = MLuaShortStrLen(v);
    Size i;
    Size out = 0;
    for (i = 0; i < len && out < bufLen - 1; i++) {
      buf[out++] = s[i];
    }
    buf[out] = '\0';
    return out;
  }

  /* Light function */
  if (IsLightFunc(v)) {
    const char *prefix = "function: ";
    Size len = 0;
    Size i;
    for (i = 0; prefix[i] && len < bufLen - 1; i++) {
      buf[len++] = prefix[i];
    }
    len += WriteHexPtr((void *)GetLightFuncIndex(v), buf + len, bufLen - len);
    return len;
  }

  /* Heap objects */
  if (IsPtr(v)) {
    void *ptr = GetPtr(v);
    if (ptr == NULL) {
      if (bufLen >= 4) {
        buf[0] = 'n';
        buf[1] = 'i';
        buf[2] = 'l';
        buf[3] = '\0';
        return 3;
      }
      return 0;
    }

    MLuaGCHeader *h = (MLuaGCHeader *)ptr;
    U8 objType = MLUA_OBJTYPE(h);

    /* Heap string - return actual string content */
    if (objType == OBJTYPE_STRING) {
      const char *s = MLuaStringData(v);
      Size slen = MLuaStringLen(v);
      Size i;
      if (slen >= bufLen)
        slen = bufLen - 1;
      for (i = 0; i < slen; i++)
        buf[i] = s[i];
      buf[slen] = '\0';
      return slen;
    }

    /* Non-stringifiable types: "typename: 0xADDR" */
    const char *typeName;
    switch (objType) {
    case OBJTYPE_TABLE:
      typeName = "table: ";
      break;
    case OBJTYPE_FUNCTION:
      typeName = "function: ";
      break;
    case OBJTYPE_PROTO:
      typeName = "proto: ";
      break;
    case OBJTYPE_USERDATA:
      typeName = "userdata: ";
      break;
    case OBJTYPE_UPVALUE:
      typeName = "upvalue: ";
      break;
    case OBJTYPE_THREAD:
      typeName = "thread: ";
      break;
    default:
      typeName = "unknown: ";
      break;
    }

    Size len = 0;
    Size i;
    for (i = 0; typeName[i] && len < bufLen - 1; i++) {
      buf[len++] = typeName[i];
    }
    len += WriteHexPtr(ptr, buf + len, bufLen - len);
    return len;
  }

  /* Unknown type */
  if (bufLen >= 8) {
    const char *s = "unknown";
    Size i;
    for (i = 0; s[i] && i < bufLen - 1; i++)
      buf[i] = s[i];
    buf[i] = '\0';
    return i;
  }
  return 0;
}

/* ========================================================================== */
/* String to Number                                                           */
/* ========================================================================== */

static double ScaleNumber(double value, double base, U32 exponent,
                          Bool divide) {
  double factor = base;
  if (value == 0.0) {
    return value;
  }
  while (exponent != 0) {
    if (exponent & 1U) {
      value = divide ? value / factor : value * factor;
    }
    exponent >>= 1;
    if (exponent != 0) {
      factor *= factor;
    }
  }
  return value;
}

Bool MLuaStrToNumber(const char *s, Size len, double *out) {
  if (!s || !out) {
    return FALSE;
  }
  const char *p = s;
  const char *end = s + len;
  double result = 0;
  double frac = 0.1;
  int expSign = 1;
  U32 exp = 0;
  Bool neg = FALSE;
  Bool hasDot = FALSE;
  Bool hasDigit = FALSE;
  Bool isHex = FALSE;

  /* Skip whitespace */
  while (p < end && (*p == ' ' || *p == '\t'))
    p++;
  if (p >= end)
    return FALSE;

  /* Sign */
  if (*p == '-') {
    neg = TRUE;
    p++;
  } else if (*p == '+')
    p++;

  /* Hex prefix */
  if (p + 1 < end && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
    isHex = TRUE;
    p += 2;
  }

  if (isHex) {
    /* Hex number */
    while (p < end) {
      char c = *p;
      int digit = -1;
      if (c >= '0' && c <= '9')
        digit = c - '0';
      else if (c >= 'a' && c <= 'f')
        digit = 10 + c - 'a';
      else if (c >= 'A' && c <= 'F')
        digit = 10 + c - 'A';
      else if (c == '.' && !hasDot) {
        hasDot = TRUE;
        p++;
        continue;
      } else
        break;

      if (hasDot) {
        result += digit * frac;
        frac /= 16.0;
      } else {
        result = result * 16 + digit;
      }
      hasDigit = TRUE;
      p++;
    }

    /* Hex exponent (p/P) */
    if (p < end && (*p == 'p' || *p == 'P')) {
      p++;
      if (p < end && *p == '-') {
        expSign = -1;
        p++;
      } else if (p < end && *p == '+') {
        p++;
      }

      while (p < end && *p >= '0' && *p <= '9') {
        if (exp < 4096U) {
          U32 digit = (U32)(*p - '0');
          exp = exp > (4096U - digit) / 10U
                    ? 4096U
                    : exp * 10U + digit;
        }
        p++;
      }
      /* Apply binary exponent */
      result = ScaleNumber(result, 2.0, exp, expSign < 0);
    }
  } else {
    /* Decimal number */
    while (p < end) {
      char c = *p;
      if (c >= '0' && c <= '9') {
        if (hasDot) {
          result += (c - '0') * frac;
          frac *= 0.1;
        } else {
          result = result * 10 + (c - '0');
        }
        hasDigit = TRUE;
      } else if (c == '.' && !hasDot) {
        hasDot = TRUE;
      } else {
        break;
      }
      p++;
    }

    /* Decimal exponent (e/E) */
    if (p < end && (*p == 'e' || *p == 'E')) {
      p++;
      if (p < end && *p == '-') {
        expSign = -1;
        p++;
      } else if (p < end && *p == '+')
        p++;

      while (p < end && *p >= '0' && *p <= '9') {
        if (exp < 4096U) {
          U32 digit = (U32)(*p - '0');
          exp = exp > (4096U - digit) / 10U
                    ? 4096U
                    : exp * 10U + digit;
        }
        p++;
      }
      /* Apply decimal exponent */
      result = ScaleNumber(result, 10.0, exp, expSign < 0);
    }
  }

  /* Skip trailing whitespace */
  while (p < end && (*p == ' ' || *p == '\t'))
    p++;

  /* Must have consumed all input */
  if (!hasDigit || p != end)
    return FALSE;

  *out = neg ? -result : result;
  return TRUE;
}

/* ========================================================================== */
/* String to Integer                                                          */
/* ========================================================================== */

Bool MLuaStrToInt(const char *s, Size len, int base, I64 *out) {
  if (!s || !out) {
    return FALSE;
  }
  const char *p = s;
  const char *end = s + len;
  U64 result = 0;
  U64 limit;
  Bool neg = FALSE;

  /* Skip whitespace */
  while (p < end && (*p == ' ' || *p == '\t'))
    p++;
  if (p >= end)
    return FALSE;

  /* Sign */
  if (*p == '-') {
    neg = TRUE;
    p++;
  } else if (*p == '+')
    p++;

  /* Auto-detect base */
  if (base == 0) {
    if (p + 1 < end && p[0] == '0') {
      if (p[1] == 'x' || p[1] == 'X') {
        base = 16;
        p += 2;
      } else if (p[1] == 'o' || p[1] == 'O') {
        base = 8;
        p += 2;
      } else if (p[1] == 'b' || p[1] == 'B') {
        base = 2;
        p += 2;
      } else
        base = 10;
    } else {
      base = 10;
    }
  }

  if (base < 2 || base > 36) {
    return FALSE;
  }
  limit = neg ? ((U64)9223372036854775807ULL + 1ULL)
              : (U64)9223372036854775807ULL;

  /* Parse digits */
  Bool hasDigit = FALSE;
  while (p < end) {
    char c = *p;
    int digit = -1;

    if (c >= '0' && c <= '9')
      digit = c - '0';
    else if (c >= 'a' && c <= 'z')
      digit = 10 + c - 'a';
    else if (c >= 'A' && c <= 'Z')
      digit = 10 + c - 'A';
    else
      break;

    if (digit >= base)
      break;

    if (result > (limit - (U64)digit) / (U64)base) {
      return FALSE;
    }
    result = result * (U64)base + (U64)digit;
    hasDigit = TRUE;
    p++;
  }

  /* Skip trailing whitespace */
  while (p < end && (*p == ' ' || *p == '\t'))
    p++;

  if (!hasDigit || p != end)
    return FALSE;

  if (neg && result == ((U64)9223372036854775807ULL + 1ULL)) {
    *out = (-9223372036854775807LL - 1LL);
  } else {
    *out = neg ? -(I64)result : (I64)result;
  }
  return TRUE;
}

/* ========================================================================== */
/* String Formatting                                                          */
/* ========================================================================== */

/*
 * Helper: Format unsigned integer to buffer in given base.
 * Returns number of characters written.
 */
static Size FmtUnsigned(MLuaFmtUint n, char *buf, Size bufLen, int base, Bool upper) {
  const char *hexL = "0123456789abcdef";
  const char *hexU = "0123456789ABCDEF";
  const char *digits = upper ? hexU : hexL;
  char tmp[32];
  int ti = 0;
  Size len = 0;

  if (n == 0) {
    if (bufLen > 0)
      buf[len++] = '0';
  } else {
    while (n > 0 && ti < 32) {
      tmp[ti++] = digits[n % base];
      n /= base;
    }
    while (ti > 0 && len < bufLen) {
      buf[len++] = tmp[--ti];
    }
  }
  return len;
}

typedef struct {
  char *Buf;
  Size Cap;
  Size Len;
  Bool Overflow;
} FormatOut;

static void FormatByte(FormatOut *out, char c) {
  if (out->Len == (Size)-1) {
    out->Overflow = TRUE;
    return;
  }
  if (out->Buf && out->Cap > 0 && out->Len < out->Cap - 1) {
    out->Buf[out->Len] = c;
  }
  out->Len++;
}

static void FormatBytes(FormatOut *out, const char *s, Size len) {
  Size i;
  for (i = 0; i < len && !out->Overflow; i++) FormatByte(out, s[i]);
}

static void FormatRepeat(FormatOut *out, char c, Size count) {
  Size next;
  Size writable = 0;
  if (!MLuaSizeAdd(out->Len, count, &next)) {
    out->Overflow = TRUE;
    return;
  }
  if (out->Buf && out->Cap > 0 && out->Len < out->Cap - 1) {
    writable = out->Cap - 1 - out->Len;
    if (writable > count) writable = count;
    MemSet(out->Buf + out->Len, c, writable);
  }
  out->Len = next;
}

static Bool FormatSignedValue(MLuaValue value, I32 *out) {
  double number;
  if (IsInt(value)) {
    *out = MLuaGetIntVal(value);
    return TRUE;
  }
  number = MLuaToNumber(value);
  if (MathIsNan(number) || MathIsInf(number) || number < -2147483648.0 ||
      number > 2147483647.0) {
    return FALSE;
  }
  *out = (I32)number;
  return TRUE;
}

static Bool FormatUnsignedValue(MLuaValue value, U32 *out) {
  double number;
  if (IsInt(value)) {
    *out = (U32)MLuaGetIntVal(value);
    return TRUE;
  }
  number = MLuaToNumber(value);
  if (MathIsNan(number) || MathIsInf(number) || number < 0.0 ||
      number > 4294967295.0) {
    return FALSE;
  }
  *out = (U32)number;
  return TRUE;
}

Size MLuaFormat(MLuaState *L, const char *fmt, Size fmtLen, MLuaValue *args,
                int nargs, char *buf, Size bufLen) {
  FormatOut out = {buf, bufLen, 0, FALSE};
  Size i = 0;
  int argIdx = 0;

  if ((!fmt && fmtLen != 0) || nargs < 0 || (nargs > 0 && !args)) {
    if (L) L->ErrorMsg = MLUA_E(1, "invalid format input");
    return (Size)-1;
  }
  if (!fmt) fmt = "";

  while (i < fmtLen && !out.Overflow) {
    if (fmt[i] != '%' || i + 1 >= fmtLen) {
      FormatByte(&out, fmt[i++]);
      continue;
    }
    {
      Size width = 0;
      Size prec = 0;
      Bool hasPrec = FALSE;
      Bool leftAlign = FALSE;
      Bool zeroPad = FALSE;
      char spec;
      char tmp[128];
      const char *piece = tmp;
      const char *quoted = NULL;
      Size pieceLen = 0;
      Size quotedLen = 0;
      Size j;
      Size pad;

      i++;
      while (i < fmtLen) {
        if (fmt[i] == '-') { leftAlign = TRUE; i++; }
        else if (fmt[i] == '0') { zeroPad = TRUE; i++; }
        else if (fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#') i++;
        else break;
      }
      while (i < fmtLen && fmt[i] >= '0' && fmt[i] <= '9') {
        Size scaled;
        if (!MLuaSizeMul(width, 10, &scaled) ||
            !MLuaSizeAdd(scaled, (Size)(fmt[i] - '0'), &width)) {
          out.Overflow = TRUE;
          break;
        }
        i++;
      }
      if (out.Overflow) break;
      if (i < fmtLen && fmt[i] == '.') {
        hasPrec = TRUE;
        i++;
        while (i < fmtLen && fmt[i] >= '0' && fmt[i] <= '9') {
          Size scaled;
          if (!MLuaSizeMul(prec, 10, &scaled) ||
              !MLuaSizeAdd(scaled, (Size)(fmt[i] - '0'), &prec)) {
            out.Overflow = TRUE;
            break;
          }
          i++;
        }
      }
      if (out.Overflow) break;
      if (i >= fmtLen) break;
      spec = fmt[i++];

      switch (spec) {
      case '%': tmp[0] = '%'; pieceLen = 1; break;
      case 's':
        if (argIdx < nargs) {
          MLuaValue v = args[argIdx++];
          piece = MLuaStringData(v);
          pieceLen = piece ? MLuaStringLen(v) : 0;
          if (hasPrec && prec < pieceLen) pieceLen = prec;
        }
        break;
      case 'd': case 'i':
        if (argIdx < nargs) {
          MLuaValue v = args[argIdx++];
          I32 n;
          if (!FormatSignedValue(v, &n)) {
            if (L) L->ErrorMsg = MLUA_E(2, "number out of range");
            return (Size)-1;
          }
          pieceLen = MLuaIntToStr(n, tmp);
        }
        break;
      case 'u': case 'x': case 'X': case 'o':
        if (argIdx < nargs) {
          MLuaValue v = args[argIdx++];
          U32 n;
          if (!FormatUnsignedValue(v, &n)) {
            if (L) L->ErrorMsg = MLUA_E(2, "number out of range");
            return (Size)-1;
          }
          int base = spec == 'o' ? 8 : ((spec == 'x' || spec == 'X') ? 16 : 10);
          pieceLen = FmtUnsigned(n, tmp, sizeof(tmp), base, spec == 'X');
        }
        break;
      case 'f': case 'e': case 'E': case 'g': case 'G':
        if (argIdx < nargs) {
          MLuaValue v = args[argIdx++];
          pieceLen = MLuaDoubleToStr(MLuaToNumber(v), tmp,
                                     !hasPrec ? 6 : (prec > 32 ? 32 : (int)prec));
        }
        break;
      case 'c':
        if (argIdx < nargs) {
          MLuaValue v = args[argIdx++];
          I32 n;
          if (!FormatSignedValue(v, &n)) {
            if (L) L->ErrorMsg = MLUA_E(2, "number out of range");
            return (Size)-1;
          }
          tmp[0] = (char)n;
          pieceLen = 1;
        }
        break;
      case 'q':
        if (argIdx < nargs) {
          MLuaValue v = args[argIdx++];
          quoted = MLuaStringData(v);
          quotedLen = quoted ? MLuaStringLen(v) : 0;
          pieceLen = 2;
          for (j = 0; j < quotedLen; j++) {
            if (!MLuaSizeAdd(pieceLen,
                             (quoted[j] == '"' || quoted[j] == '\\' ||
                              quoted[j] == '\n') ? 2 : 1,
                             &pieceLen)) {
              out.Overflow = TRUE;
              break;
            }
          }
        }
        break;
      default: tmp[0] = spec; pieceLen = 1; break;
      }

      pad = width > pieceLen ? width - pieceLen : 0;
      if (!leftAlign)
        FormatRepeat(&out, zeroPad ? '0' : ' ', pad);

      if (spec == 'q' && quoted) {
        FormatByte(&out, '"');
        for (j = 0; j < quotedLen; j++) {
          char c = quoted[j];
          if (c == '"' || c == '\\' || c == '\n') {
            FormatByte(&out, '\\');
            if (c == '\n') c = 'n';
          }
          FormatByte(&out, c);
        }
        FormatByte(&out, '"');
      } else {
        FormatBytes(&out, piece, pieceLen);
      }
      if (leftAlign)
        FormatRepeat(&out, ' ', pad);
    }
  }

  if (buf && bufLen > 0) {
    Size end = out.Len < bufLen ? out.Len : bufLen - 1;
    buf[end] = '\0';
  }
  if (out.Overflow) {
    if (L) L->ErrorMsg = MLUA_E(3, "format too large");
    return (Size)-1;
  }
  return out.Len;
}

/* ========================================================================== */
/* C Varargs Formatting                                                       */
/* ========================================================================== */

/*
 * Note: FmtUnsigned helper is defined above (shared with MLuaFormat)
 */

/*
 * Format a string using C varargs (va_list version).
 * Supports: %s, %d/%i, %u, %x/%X, %o, %c, %% (matches MLuaFormat specifiers).
 * Uses existing conversion functions where available.
 */
Size MLuaFormatVA(char *buf, Size bufLen, const char *fmt, va_list args) {
  char *out = buf;
  char *end = buf + bufLen - 1;
  const char *p = fmt;

  while (*p && out < end) {
    if (*p == '%' && p[1]) {
      p++;
      char spec = *p++;

      char tmp[64];
      Size tmpLen = 0;

      switch (spec) {
      case 's': {
        const char *s = va_arg(args, const char *);
        if (!s)
          s = "(null)";
        while (*s && out < end) {
          *out++ = *s++;
        }
        continue; /* Already wrote to output */
      }

      case 'd':
      case 'i': {
        int n = va_arg(args, int);
        tmpLen = MLuaIntToStr((MLuaFmtInt)n, tmp);
        break;
      }

      case 'u': {
        unsigned int n = va_arg(args, unsigned int);
        tmpLen = FmtUnsigned((MLuaFmtUint)n, tmp, sizeof(tmp), 10, FALSE);
        break;
      }

      case 'x': {
        unsigned int n = va_arg(args, unsigned int);
        tmpLen = FmtUnsigned((MLuaFmtUint)n, tmp, sizeof(tmp), 16, FALSE);
        break;
      }

      case 'X': {
        unsigned int n = va_arg(args, unsigned int);
        tmpLen = FmtUnsigned((U64)n, tmp, sizeof(tmp), 16, TRUE);
        break;
      }

      case 'o': {
        unsigned int n = va_arg(args, unsigned int);
        tmpLen = FmtUnsigned((U64)n, tmp, sizeof(tmp), 8, FALSE);
        break;
      }

      case 'c': {
        int c = va_arg(args, int);
        tmp[0] = (char)c;
        tmpLen = 1;
        break;
      }

      case 'p': {
        void *ptr = va_arg(args, void *);
        if (out < end)
          *out++ = '0';
        if (out < end)
          *out++ = 'x';
        tmpLen = FmtUnsigned((UPtr)ptr, tmp, sizeof(tmp), 16, FALSE);
        break;
      }

      case '%':
        tmp[0] = '%';
        tmpLen = 1;
        break;

      default:
        /* Unknown specifier - copy as-is */
        tmp[0] = '%';
        tmp[1] = spec;
        tmpLen = 2;
        break;
      }

      /* Copy tmp to output */
      Size j;
      for (j = 0; j < tmpLen && out < end; j++) {
        *out++ = tmp[j];
      }
    } else {
      *out++ = *p++;
    }
  }

  *out = '\0';
  return (Size)(out - buf);
}
