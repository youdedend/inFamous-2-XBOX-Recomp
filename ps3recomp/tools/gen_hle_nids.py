#!/usr/bin/env python3
"""
Generate the HLE NID -> handler registration unit from the /* NID: 0x.. */
annotations in the HLE library sources.

For each annotated function it emits a `ps3_hle_register(nid, "name", name)`
call inside `ppu_hle_register_all()` (the strong override of the weak default
in ppu_hle.cpp). The matching library headers are #included so the symbols are
declared.

A function whose prototype has a float/double parameter or result cannot go
through the dispatcher's integer adapter: PPC64 ELFv1 passes floats in
f1..f13 with the parameter slots numbered across integer and float arguments
alike (include/ps3emu/hle_abi.h). For each of those this emits a typed thunk
that pulls the arguments in declaration order through a ps3_abi_args cursor,
and registers it with `ps3_hle_register_abi`. A prototype with more than
eight parameters gets one too: the ninth and later are in the caller's
parameter save area at r1+0x70, which the integer adapter never reads. A
prototype it cannot classify
(a struct passed by value, varargs, an unknown typedef) next to a float is a
hard error rather than a silently wrong call.

Usage:
    python gen_hle_nids.py --out gen/ppu_hle_nids.cpp cellGcmSys [cellSysutil ...]
    (lib names resolve to libs/**/<name>.c and the sibling <name>.h)
    python gen_hle_nids.py --out t.cpp --src some/file.c   (explicit sources)
"""
import argparse
import glob
import os
import sys
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nid_database import compute_nid

# Non-static, top-level definitions of exported-looking functions. The NID is
# COMPUTED from the name (the firmware-correct algorithm in nid_database.py),
# not read from a /* NID */ comment -- computation matches the real imports far
# better and needs no manual annotation.
DEF_RE = re.compile(
    r"^(?!static)[A-Za-z_][\w \t\*]*?\b(_?(?:cell|sys|sce|_sys)\w+)\s*\([^;]*?\)\s*\{",
    re.M)


def scan(c_path):
    txt = open(c_path, encoding="latin1").read()
    out = []
    for m in DEF_RE.finditer(txt):
        name = m.group(1)
        out.append((compute_nid(name), name))
    return out


# ---------------------------------------------------------------------------
# Prototype classification for the float/double ABI thunks
# ---------------------------------------------------------------------------
# Same definitions DEF_RE finds, with the return type and parameter list kept.
SIG_RE = re.compile(
    r"^(?!static)([A-Za-z_][\w \t\*]*?)\b(_?(?:cell|sys|sce|_sys)\w+)\s*\(([^;]*?)\)\s*\{",
    re.M)
FLOAT_WORDS = {"float": "f32", "f32": "f32", "double": "f64", "f64": "f64"}
# Host C type for each integer scalar the HLE sources use, and its signedness.
INT_SCALARS = {
    "u8": ("uint8_t", False), "u16": ("uint16_t", False), "u32": ("uint32_t", False),
    "u64": ("uint64_t", False), "s8": ("int8_t", True), "s16": ("int16_t", True),
    "s32": ("int32_t", True), "s64": ("int64_t", True), "b8": ("uint8_t", False),
    "uint8_t": ("uint8_t", False), "uint16_t": ("uint16_t", False),
    "uint32_t": ("uint32_t", False), "uint64_t": ("uint64_t", False),
    "int8_t": ("int8_t", True), "int16_t": ("int16_t", True),
    "int32_t": ("int32_t", True), "int64_t": ("int64_t", True),
    "size_t": ("size_t", False), "uintptr_t": ("uintptr_t", False),
    "intptr_t": ("intptr_t", True),
    "char": ("char", True), "signed char": ("signed char", True),
    "unsigned char": ("unsigned char", False), "short": ("short", True),
    "unsigned short": ("unsigned short", False), "int": ("int", True),
    "signed": ("int", True), "signed int": ("int", True),
    "unsigned": ("unsigned int", False), "unsigned int": ("unsigned int", False),
    "long": ("long", True), "unsigned long": ("unsigned long", False),
    "long long": ("long long", True), "unsigned long long": ("unsigned long long", False),
    "bool": ("bool", False), "_Bool": ("bool", False),
}
QUALIFIERS = {"const", "volatile", "register", "restrict", "__restrict", "extern"}
TYPE_KEYWORDS = {"int", "long", "short", "char", "signed", "unsigned", "float",
                 "double", "void", "bool", "_Bool"}
PTR_TYPEDEF = "__ptr__"
TYPEDEF_RE = re.compile(r"\btypedef\s+([A-Za-z_][\w \t]*?)\s+([A-Za-z_]\w*)\s*;")
TYPEDEF_ENUM_RE = re.compile(r"\btypedef\s+enum\b[^;{]*\{[^}]*\}\s*([A-Za-z_]\w*)\s*;", re.S)
TYPEDEF_PTR_RE = re.compile(r"\btypedef\s+[^;{}()]*\*\s*([A-Za-z_]\w*)\s*;")
TYPEDEF_FNPTR_RE = re.compile(r"\btypedef\s+[^;{}]*?\(\s*\*\s*([A-Za-z_]\w*)\s*\)\s*\(")


def _strip_comments(s):
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", s, flags=re.S))


def load_scalar_typedefs(extra_files=()):
    """name -> canonical scalar key, for `typedef <scalar> Name;` and
    `typedef enum {..} Name;` in the toolkit headers (plus extra files);
    PTR_TYPEDEF for pointer and function-pointer typedefs. Typedefs that do
    not resolve to one of those (a struct) stay unknown, and an unknown type
    next to a float is an error below."""
    raw, out = {}, {}
    paths = glob.glob(os.path.join(ROOT, "include", "**", "*.h"), recursive=True)
    paths += glob.glob(os.path.join(ROOT, "libs", "**", "*.h"), recursive=True)
    paths += [p for p in extra_files if os.path.exists(p)]
    for p in paths:
        try:
            txt = _strip_comments(open(p, encoding="latin1").read())
        except OSError:
            continue
        for m in TYPEDEF_ENUM_RE.finditer(txt):
            out.setdefault(m.group(1), "int")
        for m in TYPEDEF_PTR_RE.finditer(txt):
            out.setdefault(m.group(1), PTR_TYPEDEF)
        for m in TYPEDEF_FNPTR_RE.finditer(txt):
            out.setdefault(m.group(1), PTR_TYPEDEF)
        for m in TYPEDEF_RE.finditer(txt):
            base = " ".join(w for w in m.group(1).split() if w not in QUALIFIERS)
            raw.setdefault(m.group(2), base)
    for _ in range(8):                      # follow typedef chains
        changed = False
        for name, base in raw.items():
            if name in out:
                continue
            if base in INT_SCALARS or base in FLOAT_WORDS:
                out[name] = base; changed = True
            elif base in out:
                out[name] = out[base]; changed = True
        if not changed:
            break
    return out


def classify_type(text, typedefs):
    """('ptr', None) | ('int', (ctype, signed)) | ('f32'|'f64', ctype) |
    ('void', None) | ('bad', why) for one parameter or return type (the
    parameter name, if any, already removed by the caller)."""
    t = _strip_comments(text).strip()
    if "[" in t or "*" in t:
        return ("ptr", None)                # arrays decay to pointers
    words = [w for w in t.split() if w not in QUALIFIERS]
    if not words:
        return ("bad", "empty type")
    if words[0] in ("struct", "union"):
        return ("bad", "aggregate passed by value: " + t)
    if words[0] == "enum":
        return ("int", ("int", True))
    base = " ".join(words)
    if base == "void":
        return ("void", None)
    base = typedefs.get(base, base)
    if base == PTR_TYPEDEF:
        return ("ptr", None)
    if base in FLOAT_WORDS:
        k = FLOAT_WORDS[base]
        return (k, "float" if k == "f32" else "double")
    if base in INT_SCALARS:
        return ("int", INT_SCALARS[base])
    return ("bad", "unknown type '%s' (not a scalar typedef the generator can see)" % t)


def split_param(p):
    """'const u32 videoOut' -> 'const u32'; 'float' -> 'float'; arrays and
    pointers keep their declarator punctuation so they classify as ptr."""
    p = _strip_comments(p).strip()
    if "(" in p:
        return p                            # function pointer: has '*'
    m = re.match(r"^(.*?)([A-Za-z_]\w*)\s*(\[[^\]]*\])?\s*$", p)
    if not m:
        return p
    head, ident, arr = m.group(1), m.group(2), m.group(3)
    head_words = [w for w in head.replace("*", " ").split() if w not in QUALIFIERS]
    # An unnamed parameter ('float', 'u32', 'unsigned int') is all type.
    if (not head_words and "*" not in head) or (ident in TYPE_KEYWORDS and not arr):
        return p
    return head + (" *" if arr else "")


def split_params(params_txt):
    """Split a parameter list at its top-level commas only: a raw
    function-pointer parameter `void (*cb)(u32 a, u32 b)` is ONE parameter.
    A plain split(",") cut it in three, which miscounted the slots (a ninth
    'parameter' that does not exist) and left an unclassifiable fragment."""
    parts, depth, cur = [], 0, []
    for ch in params_txt:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    parts.append("".join(cur))
    return [p for p in parts if p.strip()]


def scan_sigs(c_path, typedefs):
    """[(nid, name, ret_cls, [param_cls...], error-or-None)] for every
    definition; *_cls as returned by classify_type."""
    txt = open(c_path, encoding="latin1").read()
    out = []
    for m in SIG_RE.finditer(txt):
        ret_txt, name, params_txt = m.group(1), m.group(2), m.group(3)
        params_txt = _strip_comments(params_txt).strip()
        err = None
        if params_txt in ("", "void"):
            params = []
        else:
            parts = split_params(params_txt)
            if parts and parts[-1].strip() == "...":
                parts, err = parts[:-1], "varargs"   # named parameters still classified
            params = [classify_type(split_param(p), typedefs) for p in parts]
        ret = classify_type(ret_txt, typedefs)
        out.append((compute_nid(name), name, ret, params, err))
    return out


def needs_fp_abi(ret, params):
    return ret[0] in ("f32", "f64") or any(p[0] in ("f32", "f64") for p in params)


def needs_abi_thunk(ret, params):
    """A float/double prototype, or more than the eight parameters the
    integer adapter passes (r3..r10): the ninth and later are in the caller's
    parameter save area, which the adapter never reads."""
    return needs_fp_abi(ret, params) or len(params) > 8


def emit_abi_thunk(name, ret, params):
    """C/C++ source of the marshalling thunk for one handler. Arguments are
    pulled in declaration order (the cursor is stateful), each into its own
    local, then the handler is called through its real prototype."""
    lines = ["static void hle_abi_%s(ps3_abi_args* a, ps3_abi_ret* r)" % name, "{"]
    ctypes, args = [], []
    if not params:
        lines.append("    (void)a;")
    for i, (cls, info) in enumerate(params):
        if cls == "ptr":
            ctypes.append("uint64_t")      # raw guest EA, as the integer adapter passes it
            lines.append("    uint64_t a%d = ps3_abi_int(a);" % i)
        elif cls == "int":
            ctype = info[0]
            ctypes.append(ctype)
            lines.append("    %s a%d = (%s)ps3_abi_int(a);" % (ctype, i, ctype))
        elif cls == "f32":
            ctypes.append("float")
            lines.append("    float a%d = ps3_abi_f32(a);" % i)
        elif cls == "f64":
            ctypes.append("double")
            lines.append("    double a%d = ps3_abi_f64(a);" % i)
        else:
            raise ValueError("%s: parameter %d: %s" % (name, i, info))
        args.append("a%d" % i)
    proto = ", ".join(ctypes) if ctypes else "void"
    call_args = ", ".join(args)
    rcls, rinfo = ret
    if rcls == "void":
        lines.append("    ((void (*)(%s))%s)(%s);" % (proto, name, call_args))
        lines.append("    ps3_abi_ret_none(r);")
    elif rcls == "f32":
        lines.append("    ps3_abi_ret_f32(r, ((float (*)(%s))%s)(%s));" % (proto, name, call_args))
    elif rcls == "f64":
        lines.append("    ps3_abi_ret_f64(r, ((double (*)(%s))%s)(%s));" % (proto, name, call_args))
    elif rcls == "int":
        ctype, signed = rinfo
        if signed:
            lines.append("    ps3_abi_ret_s64(r, (int64_t)((%s (*)(%s))%s)(%s));"
                         % (ctype, proto, name, call_args))
        else:
            lines.append("    ps3_abi_ret_u64(r, (uint64_t)((%s (*)(%s))%s)(%s));"
                         % (ctype, proto, name, call_args))
    elif rcls == "ptr":
        lines.append("    ps3_abi_ret_u64(r, (uint64_t)(uintptr_t)((void* (*)(%s))%s)(%s));"
                     % (proto, name, call_args))
    else:
        raise ValueError("%s: return type: %s" % (name, rinfo))
    lines.append("}")
    return "\n".join(lines) + "\n"


def discover_all():
    """Every PRX-style HLE module compiled into the runtime lib.

    The registration table must cover EVERY library the runtime implements:
    an unregistered import silently fakes CELL_OK (see the note below), and a
    hand-passed module list is the single point where a whole library gets
    dropped by accident -- exactly what happened when gen/ppu_hle_nids.cpp was
    regenerated with only cellFs/cellGcmSys/cellSysmodule and LBP then called
    cellSysutilCheckCallback unregistered, faked it, and diverged at boot. So
    `--all` is the canonical invocation; discover the same dirs CMakeLists.txt
    globs into ps3recomp_runtime, and take the cell*/sce*/sys* file names."""
    dirs = ["system", "filesystem", "input", "audio", "video", "network",
            "spurs", "sync", "codec", "font", "misc", "hardware"]
    names = set()
    for d in dirs:
        for p in glob.glob(os.path.join(ROOT, "libs", d, "*.c")):
            n = os.path.splitext(os.path.basename(p))[0]
            if re.match(r"^(cell|sce|sys)", n) and not re.match(r"^(test_|validate_)", n):
                names.add(n)
    return sorted(names)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("libs", nargs="*",
                    help="Module (file) names to register; omit with --all.")
    ap.add_argument("--all", action="store_true",
                    help="Register EVERY PRX module compiled into the runtime "
                         "(the canonical invocation -- can't silently drop a "
                         "library the way a hand-typed list can).")
    ap.add_argument("--src", action="append", default=[],
                    help="An explicit source file to scan (repeatable), e.g. "
                         "the ABI unit test's mock handlers.")
    ap.add_argument("--out", default="ppu_hle_nids.cpp")
    args = ap.parse_args()

    if args.all:
        args.libs = discover_all() + list(args.libs)
    if not args.libs and not args.src:
        ap.error("no modules given; pass module names or --all")

    sources, nlibs, missing = [], 0, []
    for lib in args.libs:
        cs = glob.glob(os.path.join(ROOT, "libs", "**", lib + ".c"), recursive=True)
        if not cs:
            missing.append(lib); continue
        nlibs += 1
        sources.append(cs[0])
    for s in args.src:
        if not os.path.exists(s):
            missing.append(s); continue
        nlibs += 1
        sources.append(os.path.abspath(s))

    typedefs = load_scalar_typedefs(
        [p for s in sources for p in (s, os.path.splitext(s)[0] + ".h")])
    regs, seen, abi_errors = [], set(), []
    for src in sources:
        for nid, name, ret, params, err in scan_sigs(src, typedefs):
            if nid in seen:
                continue
            seen.add(nid)
            fp = needs_abi_thunk(ret, params)
            if fp:
                bad = [what for cls, what in [ret] + params if cls == "bad"]
                if err or bad:
                    abi_errors.append("%s (%s): %s" % (name, os.path.relpath(src, ROOT),
                                                       "; ".join(([err] if err else []) + bad)))
                    continue
            regs.append((nid, name, ret, params, fp))

    # A float/double prototype the generator cannot marshal must not fall back
    # to the integer adapter: that is the bug the thunks exist to fix, and it
    # would be silent again. Make the prototype classifiable instead (a scalar
    # typedef in a header, or a pointer).
    if abi_errors:
        print("error: these handlers take or return float/double (or take more "
              "than 8 parameters), but their prototype has a part the ELFv1 "
              "thunk generator cannot classify:",
              file=sys.stderr)
        for e in abi_errors:
            print("  " + e, file=sys.stderr)
        sys.exit(1)

    # A name that resolves to no .c file used to print a warning and carry on.
    # That is the worst possible outcome: every NID in that module stays
    # unregistered, so the dispatcher's unresolved path answers CELL_OK with
    # untouched out-params and the title runs on fabricated success. It is also
    # silent -- the warning scrolls past in the build noise. The trap is that
    # these are PRX names, while the files are named after the LIBRARY:
    # `sys_io` is cellMouse.c + cellKb.c, `sys_fs` is cellFs.c, and so on. LBP
    # shipped six such names (sys_io, sys_fs, sys_net, sceNp2,
    # cellSysutilAvconfExt, cellDiscGame) and silently faked all of them --
    # cellMouseInit/cellMouseGetInfo/cellKbInit were fully implemented and never
    # registered. Fail loudly instead, and suggest the file that probably meant.
    if missing:
        have = sorted(os.path.splitext(os.path.basename(p))[0]
                      for p in glob.glob(os.path.join(ROOT, "libs", "**", "*.c"),
                                         recursive=True))
        print("error: these module names match no libs/**/<name>.c, so every NID "
              "they export would go unregistered and silently fake CELL_OK:",
              file=sys.stderr)
        for lib in missing:
            near = [h for h in have if lib.lower() in h.lower()
                    or h.lower() in lib.lower()]
            hint = f"  did you mean: {', '.join(near)}" if near else \
                   "  no similar file -- implement it or drop it from the list"
            print(f"  {lib}.c NOT FOUND\n{hint}", file=sys.stderr)
        sys.exit(1)

    abi = [r for r in regs if r[4]]
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w") as f:
        f.write("/* Auto-generated by gen_hle_nids.py -- do not edit. */\n")
        f.write('extern "C" void ps3_hle_register(unsigned int nid, const char* name, void* handler);\n')
        if abi:
            f.write('#include <stddef.h>\n#include <stdint.h>\n#include "ps3emu/hle_abi.h"\n')
            f.write('extern "C" void ps3_hle_register_abi(unsigned int nid, const char* name, '
                    'ps3_abi_thunk thunk, void* handler);\n')
        # Forward-declare every handler ourselves (extern "C", all libs/*.c are C)
        # instead of #including module headers: some functions are defined in the
        # .c but not declared in the .h, and we only need the address for the
        # registration table. This keeps the unit self-contained.
        f.write("extern \"C\" {\n")
        for _nid, name, _r, _p, _fp in regs:
            f.write(f"    void {name}(void);\n")
        f.write("}\n")
        if abi:
            # Float/double prototypes: called through their real signature by
            # a thunk that takes each argument from the ELFv1 slot it is in.
            f.write("\n/* PPC64 ELFv1 float/double marshalling (include/ps3emu/hle_abi.h) */\n")
            for _nid, name, ret, params, _fp in abi:
                f.write(emit_abi_thunk(name, ret, params))
            f.write("\n")
        if any(r[1] == 'cellSaveDataListAutoLoad' for r in regs):
            f.write('struct ppu_context;\n')
            f.write('extern "C" void ps3_savedata_list_auto_load(ppu_context*);\n')
            f.write('extern "C" void ps3_hle_register_ctx(unsigned, const char*, void (*)(ppu_context*));\n')
        f.write('extern "C" void ppu_hle_register_all(void) {\n')
        for nid, name, _r, _p, fp in regs:
            if fp:
                f.write(f'    ps3_hle_register_abi(0x{nid:08X}u, "{name}", hle_abi_{name}, (void*){name});\n')
            else:
                f.write(f'    ps3_hle_register(0x{nid:08X}u, "{name}", (void*){name});\n')
        if any(r[1] == 'cellSaveDataListAutoLoad' for r in regs):
            f.write('    ps3_hle_register_ctx(0x21425307u, "cellSaveDataListAutoLoad", ps3_savedata_list_auto_load);\n')
        f.write("}\n")
    print(f"wrote {args.out}: {len(regs)} NID handlers from {nlibs} module(s); "
          f"{len(abi)} with a float/double or >8-parameter prototype get an ELFv1 thunk"
          + (": " + ", ".join(r[1] for r in abi) if abi else ""))


if __name__ == "__main__":
    main()
