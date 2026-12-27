#!/usr/bin/env python3
"""pairs.py <run> <other run or melonDS folder> [-w frames] [-n worst] [-o out.png] [-r from:to]: every picture of <run> beside the
most similar one of the other folder within -w frames (loading times differ, so equal frame numbers show other moments).
Prints how much still differs (percent of the pixels, more than 24 of 255 in a channel) and writes the -n worst as a sheet."""
import argparse, bisect
import numpy as np
from PIL import Image, ImageDraw
from sheet import load
ap = argparse.ArgumentParser(); ap.add_argument('run'); ap.add_argument('other'); ap.add_argument('-w', type=int, default=300)
ap.add_argument('-n', type=int, default=24); ap.add_argument('-o'); ap.add_argument('-r', default='0:1000000'); ap.add_argument('-c', type=int, default=6)
a = ap.parse_args(); lo, hi = map(int, a.r.split(':'))
A, B = load(a.run), load(a.other); kb = sorted(B); full = {}
def img(p): return np.asarray(Image.open(p).convert('RGB').crop((0, 0, 256, 384)), dtype=np.int16)
def small(f):
    if f not in full: full[f] = img(B[f])[1::4, 1::4]
    return full[f]
res, off = [], 0
for f in sorted(k for k in A if lo <= k < hi):
    x = img(A[f]); s = x[1::4, 1::4]
    c = kb[bisect.bisect_left(kb, f - a.w):bisect.bisect_right(kb, f + a.w)]
    c = sorted(c, key=lambda g: (np.abs(s - small(g)).mean(), abs(g - f - off)))[:6]
    if not c: continue
    d, g = min(((np.abs(x - img(B[g])).max(axis=2) > 24).mean() * 100, g) for g in c)
    res.append((d, f, g)); off = g - f if d < 2 else off
    for k in [k for k in full if k < f - a.w - 100]: del full[k]
v = np.array([r[0] for r in res]); print(f'{a.run}: {len(v)} pictures, median {np.median(v):.2f} % different, under 1 %: {(v < 1).sum()}, over 10 %: {(v > 10).sum()}')
w = sorted(sorted(res, reverse=True)[:a.n], key=lambda r: r[1]); print(' '.join(f'{f}~{g}:{d:.1f}' for d, f, g in w))
if a.o:
    im = Image.new('RGB', (516 * a.c, 400 * -(-len(w) // a.c)), (40, 40, 40)); dr = ImageDraw.Draw(im)
    for i, (d, f, g) in enumerate(w):
        x, y = 516 * (i % a.c), 400 * (i // a.c); dr.text((x + 2, y + 2), f'{f} ~ {g}: {d:.1f} %', fill=(255, 255, 0))
        for j, p in enumerate((A[f], B[g])): im.paste(Image.open(p).convert('RGB').crop((0, 0, 256, 384)), (x + 257 * j, y + 15))
    im.save(a.o)
