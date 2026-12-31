"""tconst_scan.py - find a title's blur-tap vertex constants in its RSX command buffers.

Ground truth for a constant-bank question (is a value the title's own, or did
the recompiled build compute it differently?): scan guest memory for
SET_TRANSFORM_CONSTANT_LOAD packets (method 0x1EFC, incrementing, count 1+4k:
the load slot then k vec4s, big-endian floats) and report every set of
consecutive writes that fills a tap range (default c[462..466], inFamous 2's
separable blur, vertex program E073A4CCD77FD9ED: tcN.xyz = c[466-N].xyz +
(uv, 0), the fragment program weighting each tap by tcN.z). Each set is
classified by its offsets -- horizontal (all .y == 0) or vertical (all .x ==
0) -- and printed with the sum of its .z lane, the number RSX_CAP_VPC prints
as vcsum in a capture manifest.

Sources:
  --dump FILE --base HEX       a raw memory dump (guest byte order) at that EA
  --proc --elf EBOOT.elf --range LO-HI[,LO-HI...]
                               a running RPCS3, read straight from its process
                               (rpcs3_mem.py, ReadProcessMemory: 121 MB in
                               0.5 s). The title keeps running, so take it at
                               a quiet moment or run it twice. inFamous 2 on
                               RPCS3 v0.0.42: the 121 MB heap that holds the
                               command buffers is at 0x30400000-0x37D00000
                               (the recompiled build's 0x40400000-0x47D00000;
                               sys_memory_allocate in RPCS3.log).
  --live [--port 2345] --range LO-HI[,LO-HI...]
                               a running RPCS3 with its GDB stub: interrupts,
                               reads the ranges, then lets it run again (never
                               kills it). Default range: the IO mapping the
                               recompiled build sees (0x40400000-0x47D00000).
                               RPCS3's allocator may place the title's
                               IO-mapped main memory elsewhere: take
                               cellGcmInit's ioAddress/ioSize (and any
                               cellGcmMapMainMemory) from RPCS3's log, and add
                               C0000000-CFFFFFFF (RSX local memory) if
                               command lists may live there. No set found in
                               the default range proves nothing. Slow (~100
                               KB/s), and RPCS3 v0.0.42's stub drops the
                               connection ("Wrong acknowledge character") on
                               the interrupt after --run-s; --proc avoids both.
  --selftest                   synthetic command buffer, exits non-zero on failure

Only packets whose header and load slot look like libgcm's are taken (count
5..33 in steps of 4, slot <= 511, every value a finite float under 1e7), so a
stray match in texture data is unlikely; a reported set needs all of
lo..hi written within --window bytes.
"""
import argparse
import math
import os
import struct
import sys

LOAD_METHOD = 0x1EFC


def parse_packets(buf, base, max_slot=511):
    """Yield (ea, load_slot, [vec4...]) for every plausible LOAD packet."""
    n = len(buf) // 4
    words = struct.unpack(">%dI" % n, buf[: n * 4])
    i = 0
    while i < n - 1:
        w = words[i]
        if (w & 0xE0031FFF) == LOAD_METHOD:            # type 0 (incrementing), subch 0, no flags
            count = (w >> 18) & 0x7FF
            k, rem = divmod(count - 1, 4)
            slot = words[i + 1]
            if rem == 0 and 1 <= k <= 8 and slot + k - 1 <= max_slot and i + count < n:
                vals = []
                ok = True
                for j in range(k * 4):
                    f = struct.unpack(">f", struct.pack(">I", words[i + 2 + j]))[0]
                    if not math.isfinite(f) or abs(f) >= 1e7:
                        ok = False
                        break
                    vals.append(f)
                if ok:
                    yield (base + i * 4, slot, [tuple(vals[q * 4:q * 4 + 4]) for q in range(k)])
                    i += 1 + count
                    continue
        i += 1


def tap_sets(packets, lo, hi, window):
    """Consecutive writes covering every slot lo..hi within `window` bytes."""
    pending = {}           # slot -> (ea, vec4)
    out = []
    for ea, slot, vecs in packets:
        for q, v in enumerate(vecs):
            s = slot + q
            if lo <= s <= hi:
                pending[s] = (ea, v)
        if len(pending) == hi - lo + 1:
            eas = [e for e, _ in pending.values()]
            if max(eas) - min(eas) <= window:
                out.append((min(eas), [pending[s][1] for s in range(lo, hi + 1)]))
                pending = {}
            else:                                      # drop writes that are too old
                newest = max(eas)
                pending = {s: p for s, p in pending.items() if newest - p[0] <= window}
    return out


def classify(taps, eps=1e-7):
    xs = [abs(t[0]) for t in taps]
    ys = [abs(t[1]) for t in taps]
    if max(ys) <= eps and max(xs) > eps:
        return "H"
    if max(xs) <= eps and max(ys) > eps:
        return "V"
    return "?"


def report(sets, lo, hi, out=sys.stdout):
    counts = {}
    for ea, taps in sets:
        kind = classify(taps)
        zsum = sum(t[2] for t in taps)
        counts.setdefault(kind, []).append(zsum)
        offs = " ".join("%+.5f" % (t[0] if kind == "H" else t[1]) for t in taps)
        ws = " ".join("%.4f" % t[2] for t in taps)
        out.write("0x%08X %s c[%d..%d] z-sum %.4f  weights %s  offsets %s\n" % (ea, kind, lo, hi, zsum, ws, offs))
    for kind in sorted(counts):
        v = counts[kind]
        out.write("summary %s: %d sets, z-sum min %.4f max %.4f\n" % (kind, len(v), min(v), max(v)))
    return counts


def read_live(port, ranges, chunk=0x4000, run_s=0.0):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from rsp import RSPClient, RSPError
    import time
    rsp = RSPClient(port=port)
    rsp.connect()
    rsp.handshake()
    if run_s > 0:                                      # RPCS3 halts on attach: let it reach the scene
        rsp.cont()
        time.sleep(run_s)
    rsp.interrupt()                                    # already halted: no stop reply comes, fine
    rsp.wait_stop(deadline=time.time() + 3)
    def read_block(a, n):
        # one large 'm' packet (rsp.read_mem splits into 512-byte ones: too slow for
        # a 100+ MB scan); fall back to it if the stub answers short or with an error
        rsp._send_packet("m%x,%x" % (a & 0xFFFFFFFF, n))
        r = rsp._recv_packet()
        if r[:1] != b"E" and len(r) == 2 * n:
            return bytes.fromhex(r.decode("latin-1"))
        return rsp.read_mem(a, n)

    blobs = []
    try:
        for lo, hi in ranges:
            data = bytearray()
            a = lo
            while a < hi:
                n = min(chunk, hi - a)
                try:
                    data += read_block(a, n)
                except RSPError:
                    data += b"\0" * n                  # unmapped hole: keep offsets aligned
                a += n
            blobs.append((lo, bytes(data)))
    finally:
        rsp.cont()                                     # let the title run on
        rsp.close()
    return blobs


def selftest():
    def pkt(slot, vecs):
        words = [((1 + 4 * len(vecs)) << 18) | LOAD_METHOD, slot]
        for v in vecs:
            words += [struct.unpack(">I", struct.pack(">f", f))[0] for f in v]
        return struct.pack(">%dI" % len(words), *words)
    w = [0.182, 0.2955, 0.2955, 0.1135, 0.1135]
    off = [0.0, 1.39, -1.39, 3.29, -3.29]
    buf = b"\xde\xad\xbe\xef" * 7
    # horizontal pass as single-constant packets (the title's 0x00141EFC form), 466 down to 462
    for i in range(5):
        buf += pkt(466 - i, [(off[i] / 80.0, 0.0, w[i], 0.0)])
    buf += struct.pack(">II", (1 << 18) | 0x08E4, 0x0F2DEC01)   # SET_SHADER_PROGRAM
    # vertical pass at 2x as one 5-constant packet, with the literal and uv transform around it
    buf += pkt(461, [(0.0, 1.0, 0.0, 0.0)] + [(0.0, off[4 - q] / 45.0, 2 * w[4 - q], 0.0) for q in range(5)]
               + [(0.5, -0.5, 0.5, 0.5)])
    buf += b"\x00\x00\x00\x00" * 3
    # a header-looking word whose payload is not floats must not produce a set
    buf += struct.pack(">II", (21 << 18) | LOAD_METHOD, 462) + b"\x7f\xc0\x00\x00" * 20
    pk = list(parse_packets(buf, 0x40400000))
    sets = tap_sets(pk, 462, 466, 4096)
    import io
    s = io.StringIO()
    counts = report(sets, 462, 466, s)
    ok = (len(sets) == 2 and classify(sets[0][1]) == "H" and classify(sets[1][1]) == "V"
          and abs(counts["H"][0] - 1.0) < 1e-4 and abs(counts["V"][0] - 2.0) < 1e-4
          and abs(sets[1][1][0][1] - off[4] / 45.0) < 1e-7)
    sys.stdout.write(s.getvalue())
    print("selftest", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dump")
    ap.add_argument("--base", default="0")
    ap.add_argument("--live", action="store_true")
    ap.add_argument("--proc", action="store_true")
    ap.add_argument("--elf", help="--proc: the EBOOT ELF (locates RPCS3's guest base)")
    ap.add_argument("--port", type=int, default=2345)
    ap.add_argument("--range", default="40400000-47D00000")
    ap.add_argument("--slots", default="462-466")
    ap.add_argument("--window", type=int, default=4096)
    ap.add_argument("--run-s", type=float, default=0.0,
                    help="--live: continue the (attach-halted) title this many seconds before scanning")
    ap.add_argument("--rpcs3", help="--live: start this rpcs3.exe with --title first (left running)")
    ap.add_argument("--title", help="EBOOT.BIN for --rpcs3")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if a.rpcs3:
        import subprocess
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        subprocess.Popen([a.rpcs3, a.title, "--headless"], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, creationflags=flags)
    lo, hi = (int(x) for x in a.slots.split("-"))
    if a.dump:
        blobs = [(int(a.base, 16), open(a.dump, "rb").read())]
    elif a.live or a.proc:
        ranges = []
        for r in a.range.split(","):
            x, y = r.split("-")
            ranges.append((int(x, 16), int(y, 16)))
        if a.proc:
            sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
            import rpcs3_mem
            g = rpcs3_mem.Guest(a.elf)
            blobs = [(x, g.read_fast(x, y - x)) for x, y in ranges]
        else:
            blobs = read_live(a.port, ranges, run_s=a.run_s)
    else:
        ap.error("need --dump, --proc, --live or --selftest")
    allsets = []
    for base, data in blobs:
        allsets += tap_sets(parse_packets(data, base), lo, hi, a.window)
    if not allsets:
        print("no complete c[%d..%d] tap set found" % (lo, hi))
        return 1
    report(allsets, lo, hi)
    return 0


if __name__ == "__main__":
    sys.exit(main())
