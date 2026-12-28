#!/usr/bin/env python3
"""table.py <run folder> [build]: the performance set's results as a Markdown table, for BENCHMARKS.md. The build is read from testdefs.txt beside
the run folder or above it if not given. Average over the frames from perfset.txt's "measured from" on; the few frames after each saved TV
picture do not count."""
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(HERE, "../../perf-breakdown"))
from perf_breakdown import Entry, mean, pct
from perfset import read

AFTER_GAP = 3
def counted(e, lo, hi=1 << 30):
    """the frames lo.. of an entry without those that follow a pause (perf_run.h, prPause)"""
    gap = {i + k for i in range(e.n) if e.f[i][GAP] >> 31 for k in range(1, AFTER_GAP + 1)}
    return [i for i in range(lo, min(hi, e.n)) if i not in gap]
GAP = 7   # PrFrame::flags

def build(run):
    d = os.path.abspath(run)
    for _ in range(4):
        d = os.path.dirname(d); p = os.path.join(d, "testdefs.txt")
        if os.path.exists(p): return open(p).read().split("\n")[1].strip()
    return "?"

if __name__ == "__main__":
    run = sys.argv[1]; rev = sys.argv[2] if len(sys.argv) > 2 else build(run); sim = False
    print("| Game | Scene | fps *(uncapped)* | ms/frame | Slowest 5 % of frames | Of full speed | Build |\n|---|---|--:|--:|--:|--:|---|")
    for s in read():
        try: e = Entry(os.path.join(run, "perf_" + s["name"]))
        except OSError: e = None
        m = [e.ms(i) for i in counted(e, s["lo"])] if e else []
        if not m: print("| %s | %s | — | — | — | — | %s |" % (s["game"], s["scene"], rev)); continue
        sim |= e.num("dolphin") == 1; ms = mean(m)
        print("| %s | %s | %.1f | %.1f | %.1f ms | %d %% | %s |%s" % (s["game"], s["scene"], 1000 / ms, ms, pct(m, 95), round(100000 / ms / s["hz"]), rev,
              "  <!-- " + "; ".join(e.problems) + " -->" if e.problems else ""))
    if sim: print("\n(measured in Dolphin, not on a Wii: do not publish)")
