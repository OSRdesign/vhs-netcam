#!/usr/bin/env python3
"""Builds and runs the host tests of the pure firmware code (src/core).

Uses the first C compiler found: $CC, gcc, cc, clang, or `zig cc`.
    python tools/run_native_tests.py
"""
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CORE = ROOT / "src" / "core"
TEST = ROOT / "test" / "native"
OUT = TEST / "build"


def find_compiler():
    if os.environ.get("CC"):
        return shlex.split(os.environ["CC"])
    for name in ("gcc", "cc", "clang"):
        if shutil.which(name):
            return [name]
    if shutil.which("zig"):
        return ["zig", "cc"]
    return None


def main():
    cc = find_compiler()
    if not cc:
        print("No C compiler found (gcc, cc, clang or zig). Set CC.", file=sys.stderr)
        return 2
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / ("test_core.exe" if os.name == "nt" else "test_core")
    sources = sorted(str(p) for p in CORE.glob("*.c")) + [str(TEST / "test_core.c")]
    cmd = cc + ["-std=c11", "-D_DEFAULT_SOURCE", "-D_USE_MATH_DEFINES", "-O1", "-Wall", "-Wextra",
                "-Werror", "-I", str(CORE), "-o", str(exe)] + sources + ["-lm"]
    print("$ " + " ".join(cmd[:2]) + " ... -o " + exe.name, flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    sys.exit(main())
