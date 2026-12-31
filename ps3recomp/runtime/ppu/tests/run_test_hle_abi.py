#!/usr/bin/env python3
"""Build and run the ELFv1 float/double HLE marshalling tests.

    py runtime/ppu/tests/run_test_hle_abi.py [--lift DIR] [--cc COMPILER] [--out DIR]

1. gen_hle_nids.py on hle_abi_mock.c -> the thunks under test;
2. gen_hle_nids.py on hle_abi_mock_bad.c must FAIL, naming both prototypes;
3. test_hle_abi (cursor rule + generated thunks);
4. with --lift (a directory holding a lift's ppu_recomp.h, e.g. a port's
   generated/ppu): test_hle_abi_dispatch against the real ppu_hle.cpp, once
   normally and once with PS3_HLE_ABI=0.

The compiler defaults to clang-cl on Windows, c++ elsewhere; an MSVC-style
driver is recognised by its file name (cl, clang-cl). Stdlib only.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))   # external/ps3recomp


def run(cmd, env=None, expect=0):
    print("+ " + " ".join(cmd))
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    sys.stdout.write(r.stdout)
    sys.stdout.write(r.stderr)
    if expect is not None and r.returncode != expect:
        print("FAILED: exit status %d, expected %d" % (r.returncode, expect))
        sys.exit(1)
    return r


def compile_exe(cc, srcs, incs, exe):
    # cl / clang-cl take MSVC-style flags; clang, clang++, gcc, c++ do not
    # (a substring test for "cl" also matched plain "clang").
    base = os.path.splitext(os.path.basename(cc).lower())[0]
    msvc = base == "cl" or base.endswith("-cl")
    if msvc:
        cmd = [cc, "/nologo", "/EHsc", "/O1", "/TP", "-std:c++17"]
        cmd += ["-I" + i for i in incs] + srcs + ["/Fe:" + exe, "/Fo:" + os.path.dirname(exe) + os.sep]
    else:
        cmd = [cc, "-O1", "-x", "c++", "-std=c++17"]
        cmd += ["-I" + i for i in incs] + srcs + ["-o", exe]
    run(cmd)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lift", help="directory with a lift's ppu_recomp.h (dispatch test)")
    ap.add_argument("--cc", default="clang-cl" if os.name == "nt" else "c++")
    ap.add_argument("--out", help="build directory (default: a temporary one)")
    a = ap.parse_args()
    out = a.out or tempfile.mkdtemp(prefix="hleabi_")
    os.makedirs(out, exist_ok=True)
    py = sys.executable
    gen = os.path.join(ROOT, "tools", "gen_hle_nids.py")

    good = os.path.join(out, "hle_abi_mock_gen.cpp")
    run([py, gen, "--src", os.path.join(HERE, "hle_abi_mock.c"), "--out", good])

    r = run([py, gen, "--src", os.path.join(HERE, "hle_abi_mock_bad.c"),
             "--out", os.path.join(out, "bad.cpp")], expect=1)
    if "cellMockBadStruct" not in r.stderr or "cellMockBadVarargs" not in r.stderr:
        print("FAILED: the generator's refusal does not name both bad prototypes")
        return 1
    print("[PASS] gen_hle_nids.py refuses a float next to a by-value struct and a float varargs")

    exe = os.path.join(out, "test_hle_abi" + (".exe" if os.name == "nt" else ""))
    # Everything is compiled as C++ (hle_abi_mock.c has extern "C" guards).
    compile_exe(a.cc, [os.path.join(HERE, "test_hle_abi.cpp"), os.path.join(HERE, "hle_abi_mock.c"), good],
                [os.path.join(ROOT, "include")], exe)
    run([exe])

    if a.lift:
        dexe = os.path.join(out, "test_hle_abi_dispatch" + (".exe" if os.name == "nt" else ""))
        compile_exe(a.cc, [os.path.join(HERE, "test_hle_abi_dispatch.cpp"),
                           os.path.join(ROOT, "runtime", "ppu", "ppu_hle.cpp")],
                    [a.lift, os.path.join(ROOT, "include"), os.path.join(ROOT, "runtime", "ppu")], dexe)
        run([dexe])
        env = dict(os.environ, PS3_HLE_ABI="0")
        run([dexe, "legacy"], env=env)
    else:
        print("(dispatch test skipped: pass --lift <dir with ppu_recomp.h>)")
    if not a.out:
        shutil.rmtree(out, ignore_errors=True)
    print("run_test_hle_abi: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
