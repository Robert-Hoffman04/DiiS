#!/usr/bin/env python3
"""waitloops.py <picture of DiiS> <picture of mGBA>: cycles per round of waitloops.gba's loops, and where they differ by more
than the grain of DiiS's timers (0.13 cycles)."""
import sys
import numpy as np
from PIL import Image
def read(p):
    x = np.asarray(Image.open(p).convert('RGB').crop((0, 0, 240, 160))).astype(int) >> 3
    v = x[..., 0] | x[..., 1] << 5 | x[..., 2] << 10
    if v[12, 0] != 0x7FFF: sys.exit(p + ': not finished')
    return [[(v[r, 2 * i] | v[r, 2 * i + 1] << 15) / 16384 for i in range(10)] for r in range(12)]
a, b = read(sys.argv[1]), read(sys.argv[2]); bad = 0
for r in range(12):
    print(['0000', '0014', '4317', '4000'][r // 3], ['ROM  ', 'EWRAM', 'IWRAM'][r % 3],
          ' '.join('%7.2f%s' % (x, '      ' if abs(x - y) < 0.13 else '/%-5.1f' % y) for x, y in zip(a[r], b[r])))
    bad += sum(abs(x - y) >= 0.13 for x, y in zip(a[r], b[r]))
print('differ:', bad, 'of 120 (shown as DiiS/mGBA)')
