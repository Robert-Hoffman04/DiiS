#!/usr/bin/env python3
"""regcheck.py <picture> [<picture>]: the words regcheck.gba put on the screen; with two, those that differ."""
import sys
from PIL import Image
def words(p):
    px = Image.open(p).convert('RGB').load(); c = lambda x, y: (px[x, y][0] >> 3) | (px[x, y][1] >> 3) << 5 | (px[x, y][2] >> 3) << 10
    return [c((n % 120) * 2, n // 120 * 2) | c((n % 120) * 2 + 1, n // 120 * 2) << 15 | c((n % 120) * 2, n // 120 * 2 + 1) << 30 for n in range(100)]
w = [words(p) for p in sys.argv[1:]]
for n in range(100):
    if len(w) == 1 or w[0][n] != w[1][n]: print(n, *('%08x' % (v[n] & 0xFFFFFFFF) for v in w))
