#!/usr/bin/env python3
"""parts.py <entry folder> [from [to]]: the "parts" pass of an autotest entry (source/perf_run.h): what the GPU does in each part of
the 3D pass, per 3D pass drawn in frames from..to. Pixels are screens (49152 pixels; at 2x four times that): "in" what was rasterized,
"early" of it with the depth test before texturing, "out" what passed the depth test, "colour" what reached the blender. "early out"
is not shaded where it failed. ms: until the GPU was idle, the CPU's writing included; busy = the rasterizer's clocks, clocks - wait =
the GPU's, both in ms at 243 MHz. Dolphin counts pixels only with its Software Renderer and PerfQueriesEnable, and models no clocks."""
import collections, os, struct, sys
NAMES = ["other", "lane", "opaque", "idpoly", "idlane", "fogpoly", "foglane", "prefill", "tag", "shcount", "shdraw", "trans", "quads", "fogpost", "edge"]

def load(d, lo=0, hi=1 << 30):
    raw = open(os.path.join(d, "parts.bin"), "rb").read(); n = len(raw) // 56
    dol = "dolphin=1" in open(os.path.join(d, "entry.txt")).read()
    acc, passes = collections.defaultdict(lambda: [0] * 14), set()
    for k in range(n):
        r = struct.unpack_from(">14I", raw, k * 56)
        if not lo <= r[12] <= hi: continue
        passes.add(r[0] >> 16); a = acc[r[0] & 0xFF]; a[0] += 1; a[1] += r[1]
        for j in range(4): a[2 + j] += r[2 + j]
        # (Dolphin's Software Renderer counts every third pixel once, a Wii quads: 4 pixels)
        for j in range(5): a[6 + j] += r[6 + j] * (3 if dol else 4)
        a[11] += r[11]; a[12] += r[13]
    return acc, max(1, len(passes))

def table(acc, n):
    S = 49152.0 * n; M = 60750.0 * n; C = 243000.0 * n
    print("%-13s %6s %7s %7s %7s %7s %7s %7s | %6s %6s %6s" % ("part", "times", "in", "early", "out", "colour", "copied", "copyclk", "ms", "busy", "gpu"))
    tot = [0.0] * 14
    for k in sorted(acc, key=lambda k: (k & 31, k)):
        a = acc[k]; tot = [x + y for x, y in zip(tot, a)]
        row(NAMES[k & 31] + (" quads" if k & 32 else ""), a, S, M, C, n)
    row("all", tot, S, M, C, n)

def row(name, a, S, M, C, n):
    print("%-13s %6.1f %7.2f %7.2f %7.2f %7.2f %7.2f %7.0f | %6.2f %6.2f %6.2f" % (name, a[0] / n, (a[6] + a[8]) / S, a[6] / S, (a[7] + a[9]) / S, a[10] / S, a[12] / S, a[11] / n,
          a[1] / M, a[4] / C, (a[5] - a[2]) / C))

if __name__ == "__main__":
    acc, n = load(sys.argv[1], *[int(x) for x in sys.argv[2:4]])
    print("%s: %d passes" % (sys.argv[1], n)); table(acc, n)
