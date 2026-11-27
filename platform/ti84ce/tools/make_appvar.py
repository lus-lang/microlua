#!/usr/bin/env python3
"""make_appvar.py - wrap a file (e.g. a .mlu chunk) into a TI-84 Plus CE
AppVar (.8xv), archived, with no external tools.

Usage: make_appvar.py <input> <NAME> <out.8xv>

Produces the same layout convbin --iformat bin --oformat 8xv --archive
writes: the 55-byte "**TI83F*" file header, one 13-byte variable entry
(type 0x15 AppVar, archived flag 0x80), the 2-byte payload size, the
payload, and the 16-bit checksum of the data section.
"""

import struct
import sys

APPVAR = 0x15
ARCHIVED = 0x80


def build(payload, name):
    if len(name) > 8 or not name.isalnum() or not name[0].isalpha():
        raise ValueError("NAME must be 1-8 alphanumerics starting with a letter")
    if len(payload) > 0xFFFF - 2 - 17:
        raise ValueError("payload too large for one AppVar")
    var_data = struct.pack("<H", len(payload)) + payload
    entry = struct.pack("<HHB", 13, len(var_data), APPVAR)
    entry += name.upper().encode("ascii").ljust(8, b"\0")
    entry += bytes([0, ARCHIVED]) + struct.pack("<H", len(var_data))
    data = entry + var_data
    comment = b"MicroLua chunk".ljust(42, b"\0")
    header = b"**TI83F*\x1a\x0a\x00" + comment + struct.pack("<H", len(data))
    return header + data + struct.pack("<H", sum(data) & 0xFFFF)


def main():
    if len(sys.argv) != 4:
        print(__doc__, file=sys.stderr)
        return 1
    payload = open(sys.argv[1], "rb").read()
    open(sys.argv[3], "wb").write(build(payload, sys.argv[2]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
