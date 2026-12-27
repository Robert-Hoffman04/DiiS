#!/usr/bin/env python3
"""sheet.py <out.png> <columns> <dir> [<dir2> ..] [-r from:to:step] [-t]: contact sheet of a run's pictures.
Takes f<frame>.ppm (melonds_frames) or f<frame>.png (run.sh) from each folder; with several folders each frame is shown
once per folder, side by side."""
import argparse, bisect, glob, os, re
from PIL import Image, ImageDraw

def load(d):
    r = {}
    for p in glob.glob(d + '/f*.p[pn][mg]'):
        m = re.search(r'f(\d+)\.p[pn][mg]$', p)
        if m: r[int(m.group(1))] = p
    return r

def main():
    ap = argparse.ArgumentParser(); ap.add_argument('out'); ap.add_argument('cols', type=int); ap.add_argument('dirs', nargs='+')
    ap.add_argument('-r', default='0:1000000:1'); ap.add_argument('-s', type=float, default=0.5)
    a = ap.parse_args(); lo, hi, st = map(int, a.r.split(':'))
    runs = [load(d) for d in a.dirs]; keys = [sorted(r) for r in runs]
    frames, last = [], -10**9
    for f in keys[0]:
        if lo <= f < hi and f - last >= st: frames.append(f); last = f
    w, h, n = int(256 * a.s), int(384 * a.s), len(runs)
    cell, rows = w * n + 4, -(-len(frames) // a.cols)
    im = Image.new('RGB', (cell * a.cols, (h + 14) * rows), (40, 40, 40)); d = ImageDraw.Draw(im)
    for i, f in enumerate(frames):
        x, y = cell * (i % a.cols), (h + 14) * (i // a.cols); d.text((x + 2, y + 1), str(f), fill=(255, 255, 0))
        for j, r in enumerate(runs):
            if not keys[j]: continue
            k = min(keys[j], key=lambda v: abs(v - f))
            im.paste(Image.open(r[k]).convert('RGB').crop((0, 0, 256, 384)).resize((w, h)), (x + w * j, y + 14))
    im.save(a.out); print(a.out, len(frames), 'pictures')

if __name__ == '__main__': main()
