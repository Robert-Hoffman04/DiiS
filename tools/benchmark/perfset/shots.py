#!/usr/bin/env python3
"""shots.py <run folder> [-o out] [--pairs]: the saved TV pictures of an autotest run (<entry>/shot_<frame>_<w>x<h>.yuy2) as PNG
in <out> (default <run folder>/png). --pairs compares every entry X_new (or perf_X) with each X_old...: pixels different and the largest difference (0 to 255)."""
import argparse, glob, os, re, sys
import numpy as np
from PIL import Image

def load(path):
    """YUY2 as the TV gets it -> (Y, U, V per pixel)"""
    w, h = map(int, re.search(r"_(\d+)x(\d+)\.yuy2$", path).groups())
    a = np.fromfile(path, np.uint8)
    if a.size != w * h * 2: raise ValueError("%s: %d bytes, not %d" % (path, a.size, w * h * 2))
    a = a.reshape(h, w // 2, 4).astype(np.int16)
    out = np.empty((h, w, 3), np.int16)
    out[:, 0::2, 0] = a[:, :, 0]; out[:, 1::2, 0] = a[:, :, 2]
    out[:, 0::2, 1] = out[:, 1::2, 1] = a[:, :, 1]; out[:, 0::2, 2] = out[:, 1::2, 2] = a[:, :, 3]
    return out

def rgb(yuv):
    y = (yuv[..., 0] - 16) * 1.164; u = yuv[..., 1] - 128.0; v = yuv[..., 2] - 128.0
    return np.clip(np.stack([y + 1.596 * v, y - 0.813 * v - 0.391 * u, y + 2.018 * u], -1) + 0.5, 0, 255).astype(np.uint8)

def shots(run, tag):
    return {int(re.search(r"shot_(\d+)_", p).group(1)): p for p in sorted(glob.glob(os.path.join(run, tag, "shot_*.yuy2")))}

def compare(a, b):
    d = np.abs(load(a) - load(b)).max(-1)
    return int((d > 0).sum()), int(d.max()), int((d > 8).sum())

if __name__ == "__main__":
    ap = argparse.ArgumentParser(); ap.add_argument("run"); ap.add_argument("-o"); ap.add_argument("--pairs", action="store_true"); a = ap.parse_args()
    out = a.o or os.path.join(a.run, "png"); os.makedirs(out, exist_ok=True)
    tags = sorted(t for t in os.listdir(a.run) if shots(a.run, t))
    for t in tags:
        for f, p in shots(a.run, t).items(): Image.fromarray(rgb(load(p))).save(os.path.join(out, "%s_%05d.png" % (t, f)))
    print("%d entries, pictures in %s" % (len(tags), out))
    if a.pairs:
        for t in tags:
            old = t.replace("_new", "_old") if "_new" in t else t[5:] + "_old" if t.startswith("perf_") else None
            for o in tags:
                if not old or not o.startswith(old): continue
                x, y = shots(a.run, t), shots(a.run, o)
                if sorted(x) != sorted(y): print("%-24s DIFFERENT FRAMES %s %s" % (o, sorted(x), sorted(y)))
                for f in sorted(set(x) & set(y)):
                    n, m, big = compare(x[f], y[f])
                    print("%-24s frame %5d  %s" % (o, f, "same" if not n else "%d pixels different, largest %d, %d by more than 8" % (n, m, big)))
