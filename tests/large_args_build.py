#!/usr/bin/env python3

import os
import subprocess
import sys
import tempfile

import _wrap


def run(cmd, **kwargs):
    return subprocess.run(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False, **kwargs
    )


def main(argv):
    if _wrap.wrapped():
        sys.stderr.write("skipped: exe-wrapper cross run\n")
        return 77
    if len(argv) != 2:
        print("usage: large_args_build.py SOURCE_ROOT", file=sys.stderr)
        return 2

    source_root = os.path.abspath(argv[1])
    with tempfile.TemporaryDirectory() as td:
        builddir = os.path.join(td, "build-large-args")
        c_args = (
            "-DMLUA_DEFAULT_STACK_SIZE=512 "
            "-DMLUA_DEFAULT_LOCALS_SIZE=512 "
            "-DMLUA_DEFAULT_ARGS_SIZE=512"
        )
        setup = run(["meson", "setup", builddir, source_root, f"-Dc_args={c_args}"])
        if setup.returncode != 0:
            sys.stderr.write((setup.stdout + setup.stderr).decode("utf-8", "replace"))
            return setup.returncode
        build = run(["ninja", "-C", builddir, "mlua"])
        if build.returncode != 0:
            sys.stderr.write((build.stdout + build.stderr).decode("utf-8", "replace"))
            return build.returncode

        source = (
            "local t={}; for i=1,300 do t[i]=65 end; "
            "print(#string.char(table.unpack(t)))"
        )
        result = run([os.path.join(builddir, "mlua"), "-e", source])
        if result.returncode != 0:
            sys.stderr.write(result.stderr.decode("utf-8", "replace"))
            return result.returncode
        if result.stdout != b"300\n":
            sys.stderr.write(f"unexpected string.char result: {result.stdout!r}\n")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
