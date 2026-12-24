#!/usr/bin/env python3
"""exact.py <a.wav> <b.wav>: sample for sample at the best whole-sample offset; where they differ."""
import sys, numpy as np
from scipy.io import wavfile
a = wavfile.read(sys.argv[1])[1].astype(int); b = wavfile.read(sys.argv[2])[1].astype(int); best = None
for d in range(-6, 7):
    x, y = a[max(0, d):], b[max(0, -d):]; n = min(len(x), len(y)); e = np.abs(x[:n] - y[:n]).max(1); k = (e > 0).sum()
    if best is None or k < best[0]: best = (k, d, e)
k, d, e = best; i = np.flatnonzero(e); r = 32728; sec = np.bincount(i // r, minlength=len(e) // r + 1)
print('%s: offset %d, %d of %d samples differ (max %d), last at %.2f s, per second: %s' % (sys.argv[2].split('/')[-1], d, k, len(e), e.max(), i[-1] / r if len(i) else 0, ' '.join(map(str, sec))))
