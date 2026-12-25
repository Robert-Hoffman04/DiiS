#!/usr/bin/env python3
"""compare_frames.py <DiiS run dir> <mGBA dump dir> [-w window] [-n worst] [--sheet out.png]

DiiS run dir: the capture of a -DDSLZ_FRAMECRC build (profile.log with "fcrc <n> <hash>" for every frame, and
frame_NNN.png captured every STEP frames, "rtdiag shot STEP"). mGBA dump dir: mgba_frames' output (fcrc.txt) and
f<n>.ppm for every frame. Same ROM, same button script, both from boot.

The two run at slightly different speeds (loading times, wait states), so frames are first aligned: hashes that are
in both, in order (longest common subsequence of the changing pictures), give the offset around each frame. Reported:
  exact    DiiS frames whose picture mGBA shows too, within the window around the local offset
  captures of the captured frames, how many are pixel-equal to an mGBA frame in that window; for the others the
           nearest mGBA frame and the number of different pixels (worst first)
"""
import argparse, bisect, difflib, glob, os, re, sys
import numpy as np
from PIL import Image

def crcs(path):
    d = {}
    for l in open(path, errors='replace'):
        w = l.split()
        if len(w) >= 3 and w[0] == 'fcrc': d.setdefault(int(w[1]), w[2])
    return [d.get(i) for i in range(max(d) + 1)] if d else []

def changes(h):   # (first frame, hash) of every new picture
    return [(i, x) for i, x in enumerate(h) if x and (i == 0 or h[i - 1] != x)]

ap = argparse.ArgumentParser(); ap.add_argument('diis'); ap.add_argument('mgba')
ap.add_argument('-w', type=int, default=20); ap.add_argument('-n', type=int, default=8)
ap.add_argument('--step', type=int, default=0); ap.add_argument('--sheet'); ap.add_argument('--until', type=int, default=0)
a = ap.parse_args()
A, B = crcs(a.diis + '/profile.log'), crcs(a.mgba + '/fcrc.txt')
if a.until: A = A[:a.until]
ca, cb = changes(A), changes(B)
m = difflib.SequenceMatcher(None, [x for _, x in ca], [x for _, x in cb], autojunk=False)
off = [(ca[i + k][0], cb[j + k][0] - ca[i + k][0]) for i, j, n in m.get_matching_blocks() for k in range(n)]
keys = [f for f, _ in off]
def offset(f):
    if not off: return 0
    i = bisect.bisect_right(keys, f) - 1
    return off[max(i, 0)][1]
def span(f):      # mGBA frames to look at: around the offsets of the matches before and after
    if not off: return range(max(0, f - a.w), min(len(B), f + a.w + 1))
    i = bisect.bisect_right(keys, f) - 1
    o = [off[max(i, 0)][1], off[min(i + 1, len(off) - 1)][1]]
    return range(max(0, f + min(o) - a.w), min(len(B), f + max(o) + a.w + 1))
hit = [bool(x) and any(B[g] == x for g in span(f)) for f, x in enumerate(A)]
print(f'{os.path.basename(a.diis)}: exact {sum(hit)}/{len(A)} frames ({100.0 * sum(hit) / max(1, len(A)):.1f} %), '
      f'different pictures matched in order {len(off)}/{len(ca)}, offset {off[0][1] if off else "-"} .. {off[-1][1] if off else "-"}')
runs, i = [], 0
while i < len(hit):
    if hit[i]: i += 1; continue
    j = i
    while j < len(hit) and not hit[j]: j += 1
    runs.append((j - i, i, j - 1)); i = j
print('  longest differing stretches:', ' '.join(f'{b}-{c}' for _, b, c in sorted(runs, reverse=True)[:a.n]) or 'none')
png = sorted(glob.glob(a.diis + '/frame_*.png'))
if not png: sys.exit()
step = a.step
def rgb5(p, box=None):
    im = Image.open(p).convert('RGB')
    if box: im = im.crop(box)
    return np.asarray(im) >> 3
bad, eq = [], 0
for p in png:
    f = int(re.search(r'(\d+)\.png$', p).group(1)) * step - 1 if step else None
    x = rgb5(p, (0, 0, 240, 160))
    if a.until and f >= a.until: break
    best = None
    for g in sorted(span(f), key=lambda g: abs(g - f - offset(f))):
        q = f'{a.mgba}/f{g:05d}.ppm'
        if not os.path.exists(q): continue
        n = int((x != rgb5(q)).any(axis=2).sum())
        if best is None or n < best[0]: best = (n, f, g, p, q)
        if n == 0: break
    if best is None: continue
    if best[0] == 0: eq += 1
    else: bad.append(best)
bad.sort(reverse=True)
print(f'  captures equal {eq}/{eq + len(bad)}; different pixels: ' + ' '.join(f'{f}~{g}:{n}' for n, f, g, _, _ in bad[:a.n]))
if a.sheet and bad:
    k = min(a.n, len(bad)); s = Image.new('RGB', (724, 162 * k))
    for i, (n, f, g, p, q) in enumerate(bad[:k]):
        u, v = Image.open(p).convert('RGB').crop((0, 0, 240, 160)), Image.open(q).convert('RGB')
        d = (rgb5(p, (0, 0, 240, 160)) != rgb5(q)).any(axis=2)
        s.paste(u, (0, 162 * i)); s.paste(v, (242, 162 * i)); s.paste(Image.fromarray((d * 255).astype('uint8')), (484, 162 * i))
    s.save(a.sheet); print('  sheet (DiiS, mGBA, difference):', a.sheet)
