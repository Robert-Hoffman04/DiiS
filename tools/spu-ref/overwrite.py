#!/usr/bin/env python3
"""overwrite.py <in.wav> <out.wav>: what the old double buffer played on a real Wii (model).

The audio thread wrote block k+1 into the buffer block k was still playing from. (Dolphin has
no CPU cache: there everything after the first 1.2 ms is new.) On a Wii the cache holds the new data back for a while; whatever 32-byte line has reached RAM before the DMA gets there is
heard 8 ms early. Residence times: cache model of three games (p10 1.4, p50 2.2, p90 4.5 ms)."""
import sys, numpy as np
from scipy.io import wavfile
r, x = wavfile.read(sys.argv[1]); x = x.copy(); B = 384; rng = np.random.default_rng(1); y = x.copy(); early = 0; n = len(x) // B - 1
for k in range(n):
    t = np.interp(rng.random(48), [0, .1, .5, .9, 1], [1.2, 1.4, 2.2, 4.5, 9])
    for i in np.flatnonzero(t < np.arange(48) / 6):
        y[k * B + i * 8:k * B + i * 8 + 8] = x[(k + 1) * B + i * 8:(k + 1) * B + i * 8 + 8]; early += 1
wavfile.write(sys.argv[2], r, y); print('%.0f %% of the lines are heard a block early' % (100 * early / (48 * n)))
