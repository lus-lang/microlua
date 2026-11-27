#!/usr/bin/env python3
"""check_error_codes.py - keep MLUA_E(code, "text") sites and the table in
src/MLuaErrors.h in step (the guard suite runs it in every build).

Each site's code must name the table entry with exactly its text, every
table entry must be used, and no text or code may appear twice: an
MLUA_ERROR_CODES build reports only the code, so a mismatch would decode
to the wrong message.
"""

import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIT = r'"((?:[^"\\]|\\.)*)"'


def main():
    table_src = open(os.path.join(ROOT, "src", "MLuaErrors.h")).read()
    table = {}
    errors = []
    for m in re.finditer(r"X\((\d+),\s*" + LIT + r"\)", table_src):
        code, text = int(m.group(1)), m.group(2)
        if code in table:
            errors.append("code %d listed twice" % code)
        table[code] = text
    texts = list(table.values())
    for t in set(texts):
        if texts.count(t) > 1:
            errors.append("text listed twice: %r" % t)

    used = set()
    sources = glob.glob(os.path.join(ROOT, "src", "**", "*.c"), recursive=True)
    for path in sorted(sources):
        src = open(path).read()
        for m in re.finditer(r"MLUA_E\((\d+),\s*" + LIT + r"\)", src):
            code, text = int(m.group(1)), m.group(2)
            line = src.count("\n", 0, m.start()) + 1
            where = "%s:%d" % (os.path.relpath(path, ROOT), line)
            if code not in table:
                errors.append("%s: code %d is not in MLuaErrors.h" % (where, code))
            elif table[code] != text:
                errors.append("%s: code %d is %r in MLuaErrors.h, not %r"
                              % (where, code, table[code], text))
            used.add(code)
    for code in sorted(set(table) - used):
        errors.append("MLuaErrors.h: code %d (%r) is unused" % (code, table[code]))

    for e in errors:
        print(e)
    if errors:
        return 1
    print("error codes OK: %d messages" % len(table))
    return 0


if __name__ == "__main__":
    sys.exit(main())
