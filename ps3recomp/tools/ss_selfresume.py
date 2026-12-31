#!/usr/bin/env python3
"""Check a save-state P0 run (SS_SELFRESUME, runtime/savestate/ss_core.c +
runtime/ppu/ppu_selfresume.cpp) and grow the continuation list from it.

    py tools/ss_selfresume.py --log logs/run-X.log [--baseline logs/run-Y.log]
        [--tid N] [--min-resumes N] [--min-armed-s S] [--skip-first-s S]
        [--fps-ratio R] [--missing out.txt] [--off]

--log          the run log (UTF-16 from run.ps1, or UTF-8)
--off          the run had SS_SELFRESUME unset: PASS when the log carries no
               save-state line at all ([ss], [ss-resume], [resume]) -- the
               "unset = identical" check (compare fps with --baseline too)
--tid          judge this thread's resumes (default: all threads together)
--min-resumes  at least this many resumes (default 100)
--min-armed-s  self-resume armed for at least this long: one periodic summary
               is printed every 10 s (default 0)
--baseline     the same route with SS_SELFRESUME unset: the median FPS_LOG
               frame rate of this run (after --skip-first-s) must be at least
               --fps-ratio (default 0.90) of the baseline's
--missing      write the return addresses that had no continuation, in
               --cont-list form: append to config/ss_cont_list.txt and relift

PASS needs: armed; continuations registered; >= --min-resumes resumes;
REFUSED = 0 (a chain WITH continuations that disagreed with the stack);
context changed between park and root = 0; root host frame drift = 0; no
"recursion cap", no FATAL, no WATCHDOG; the armed span; fps (with
--baseline). Reported: skip reasons, latency, frame depths, per-thread
resume counts, the missing / unmodelled return addresses, REFUSED chains.
Exit status 0 = pass, 1 = fail, 2 = no data.
"""
import argparse
import collections
import re
import sys


def read_text(path):
    data = open(path, "rb").read()
    if data[:2] in (b"\xff\xfe", b"\xfe\xff") or data[1:2] == b"\x00":
        return data.decode("utf-16", errors="replace")
    return data.decode("utf-8", errors="replace")


FPS = re.compile(r"\[fps\] ([\d.]+) draws=\d+ t=(\d+)s")
RESUMED = re.compile(r"\[ss\] tid=(\d+) resumed frames=(\d+) at (\S+) ra=0x([0-9A-F]{8}) (\S+) icall=(-?\d+)"
                     r" after ([\d.]+) ms \(#(\d+)\)")
SUMMARY = re.compile(r"\[ss\] selfresume (periodic|exit): (.*)$")
MISSING = re.compile(r"\[ss-resume\] missing 0x([0-9A-F]{8}) \(([^)]*)\) tid=(\d+)")
UNMODELLED = re.compile(r"\[ss-resume\] unmodelled 0x([0-9A-F]{8}) \(([^)]*)\)")
PER_TID = re.compile(r"\[ss\]\s+tid=(\d+) '([^']*)' requests=(\d+) resumed=(\d+)")


def pct(v, p):
    if not v:
        return 0.0
    s = sorted(v)
    return s[min(len(s) - 1, int(round(p * (len(s) - 1))))]


def fps_median(text, skip_s):
    v = [float(m.group(1)) for m in FPS.finditer(text) if float(m.group(2)) >= skip_s]
    return (pct(v, 0.5), len(v)) if v else (None, 0)


def kv(s):
    return dict((k, v) for k, v in re.findall(r"([A-Za-z-]+)=([\d.]+)", s))


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--log", required=True)
    ap.add_argument("--baseline")
    ap.add_argument("--off", action="store_true")
    ap.add_argument("--tid", type=int, default=0)
    ap.add_argument("--min-resumes", type=int, default=100)
    ap.add_argument("--min-armed-s", type=float, default=0.0)
    ap.add_argument("--skip-first-s", type=float, default=60.0)
    ap.add_argument("--fps-ratio", type=float, default=0.90)
    ap.add_argument("--missing")
    a = ap.parse_args(argv)
    text = read_text(a.log)
    lines = text.splitlines()
    verdict = []

    if a.off:
        ss = [l for l in lines if re.search(r"\[(ss|ss-resume|resume|resume-check)\]", l)]
        verdict.append((not ss, f"no save-state line in the log ({len(ss)} found)"
                                + (f": first {ss[0][:120]!r}" if ss else "")))
    else:
        armed = [l for l in lines if "[ss] self-resume armed" in l]
        reg = [l for l in lines if re.search(r"\[ss\] self-resume: \d+ continuation", l)]
        nreg = int(re.search(r"(\d+) continuation", reg[-1]).group(1)) if reg else 0
        print(armed[0][armed[0].index("[ss]"):] if armed else "(no '[ss] self-resume armed' line)")
        print(reg[-1][reg[-1].index("[ss]"):] if reg else "(no continuation count line)")
        verdict.append((bool(armed), "SS_SELFRESUME armed"))
        verdict.append((nreg > 0, f"continuations registered: {nreg}"))

        per = collections.defaultdict(lambda: dict(n=0, frames=[], lat=[], ras=collections.Counter(),
                                                  at=collections.Counter()))
        for l in lines:
            m = RESUMED.search(l)
            if m:
                t = int(m.group(1))
                p = per[t]
                p["n"] = max(p["n"], int(m.group(8)))
                p["frames"].append(int(m.group(2)))
                p["lat"].append(float(m.group(7)))
                p["ras"][m.group(5)] += 1
                p["at"][m.group(3)] += 1
        sums = [m for m in (SUMMARY.search(l) for l in lines) if m]
        last = kv(sums[-1].group(2)) if sums else {}
        nper = sum(1 for m in sums if m.group(1) == "periodic")
        print(f"\nsummaries: {len(sums)} ({nper} periodic, ~{nper * 10} s armed)")
        if sums:
            print("last: [ss] selfresume " + sums[-1].group(1) + ": " + sums[-1].group(2))
        exit_tid = {}
        for l in lines:
            m = PER_TID.search(l)
            if m:
                exit_tid[int(m.group(1))] = (m.group(2), int(m.group(3)), int(m.group(4)))
        print("\nresumes per thread (from the resume lines; 'requests' from the exit summary when present):")
        for t in sorted(set(per) | set(exit_tid)):
            p = per[t]
            nm, rq, rs = exit_tid.get(t, ("", 0, 0))
            n = max(p["n"], rs)
            fr = p["frames"]
            print(f"  tid={t:<3} {nm:<16} resumed={n:<6} {'requests=' + str(rq) if t in exit_tid else ''}"
                  f" frames avg={sum(fr) / len(fr) if fr else 0:.1f} max={max(fr) if fr else 0}"
                  f" latency p50={pct(p['lat'], .5):.1f} max={max(p['lat']) if p['lat'] else 0:.1f} ms"
                  f" top ra: {', '.join(f'{k} x{v}' for k, v in p['ras'].most_common(3))}")
        total = int(last.get("resumed", 0)) if last else sum(p["n"] for p in per.values())
        total = max(total, sum(p["n"] for p in per.values()))
        got = per[a.tid]["n"] if a.tid else total
        if a.tid and a.tid in exit_tid:
            got = max(got, exit_tid[a.tid][2])
        who = f"tid {a.tid}" if a.tid else "all threads"
        verdict.append((got >= a.min_resumes, f"resumes ({who}): {got} (need >= {a.min_resumes})"))
        refused = int(last.get("REFUSED", 0))
        verdict.append((refused == 0, f"REFUSED (a chain with continuations that disagreed with the stack): {refused}"))
        verdict.append((int(last.get("ctx-changed", 0)) == 0,
                        f"context changed between park and root: {last.get('ctx-changed', '0')}"))
        verdict.append((int(last.get("host-sp-drift", 0)) == 0,
                        f"root host frame drift: {last.get('host-sp-drift', '0')} bytes"))
        if a.min_armed_s:
            verdict.append((nper * 10 >= a.min_armed_s,
                            f"armed span ~{nper * 10} s (need >= {a.min_armed_s:.0f} s)"))
        print("\nskips (last summary): " + ", ".join(f"{k}={last.get(k, '0')}" for k in
              ("not-covered", "no-ra", "callback", "trampoline", "bridge", "no-root", "no-ops", "overdue")))
        miss = collections.OrderedDict()
        for l in lines:
            m = MISSING.search(l)
            if m:
                miss.setdefault(m.group(1), (m.group(2), m.group(3)))
        unm = sorted(set(m.group(1) + " " + m.group(2) for m in (UNMODELLED.search(l) for l in lines) if m))
        ref = [l[l.index("[ss-resume]"):] for l in lines if "[ss-resume] REFUSED" in l]
        print(f"missing return addresses: {len(miss)} distinct; unmodelled: {len(unm)}; REFUSED chains logged: {len(ref)}")
        for r in ref[:20]:
            print("  " + r[:400])
        for u in unm[:10]:
            print("  unmodelled " + u)
        if a.missing:
            with open(a.missing, "w", newline="\n") as f:
                f.write(f"# from SS_SELFRESUME ({a.log}): return addresses with no continuation\n")
                for ra, (nm, tid) in miss.items():
                    f.write(f"0x{ra}   # {nm} tid={tid}\n")
            print(f"  written to {a.missing} (append to config/ss_cont_list.txt, relift, rebuild)")
    bad_lines = collections.Counter()
    for l in lines:
        for k in ("recursion cap", "[resume] FATAL", "[ss] FATAL", "[ss] WATCHDOG", "[ppu] FATAL"):
            if k in l:
                bad_lines[k] += 1
    for k in ("recursion cap", "[resume] FATAL", "[ss] FATAL", "[ss] WATCHDOG", "[ppu] FATAL"):
        verdict.append((bad_lines[k] == 0, f"no '{k}' line ({bad_lines[k]})"))
    exitln = [l for l in lines if "[checkpoint] exiting" in l]
    if exitln:
        print("\n" + exitln[-1][exitln[-1].index("[checkpoint]"):])
    if a.baseline:
        f_run, n_run = fps_median(text, a.skip_first_s)
        f_base, n_base = fps_median(read_text(a.baseline), a.skip_first_s)
        if f_run is None or f_base is None:
            verdict.append((False, "fps comparison: FPS_LOG=1 lines missing in the run or the baseline"))
        else:
            r = f_run / f_base if f_base else 0.0
            verdict.append((r >= a.fps_ratio, f"fps within noise: median {f_run:.2f} ({n_run} s) vs baseline"
                            f" {f_base:.2f} ({n_base} s) = {100.0 * r:.1f}% (need >= {100.0 * a.fps_ratio:.0f}%)"))
    print()
    for ok, what in verdict:
        print(("PASS " if ok else "FAIL ") + what)
    ok = all(v for v, _ in verdict)
    print("\nVERDICT: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
