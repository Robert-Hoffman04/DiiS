#!/usr/bin/env python3
"""dma.py <entry dir...>: what an autotest entry recorded of the audio DMA (audio.raw, .blk, .sum; playlist field 11, bit 2).

Per entry: a WAV to listen to, clicks and gaps, blocks that came late, and the share of 32-byte lines that no
longer held their block's sound when the DMA read them (the old double buffer's fault; must be 0)."""
import sys, os, numpy as np
from scipy.io import wavfile
import clicks
TB = 60750000.0
for d in sys.argv[1:]:
    raw = open(os.path.join(d, 'audio.raw'), 'rb').read(); b = np.fromfile(os.path.join(d, 'audio.blk'), '>u4').reshape(-1, 8)
    x = np.frombuffer(raw[:len(raw) // 4 * 4], '>i2').reshape(-1, 2).astype(np.int16)
    # (the DMA takes the right sample first)
    w = os.path.join(d, 'audio.wav'); wavfile.write(w, 48000, x[:, ::-1]); bl = int(b[0][2])
    at = b[:, 1].astype(int); ok = np.flatnonzero(np.diff(at) == bl); n = bl // 32
    want = np.fromfile(os.path.join(d, 'audio.sum'), '>u4').reshape(-1, 48)[ok, :n]
    v = np.stack([np.frombuffer(raw[at[k]:at[k] + bl], '>u4').reshape(-1, 8) for k in ok]); h = np.zeros(v.shape[:2], np.uint32)
    for k in range(8): h = (h << 5 | h >> 27) ^ v[:, :, k]
    bad = h != want
    dt = np.diff(b[:, 0].astype(np.int64)) % (1 << 32) / TB * 1000
    print('%s: %d blocks of %d samples, every %.3f ms (longest %.3f), recorded %.1f s' % (d, len(b), bl // 4, np.median(dt), dt.max(), len(x) / 48000))
    print('   overwritten before the DMA read them: %d of %d lines = %.1f %%; by place in the block, %%: %s' % (bad.sum(), bad.size, 100 * bad.mean(), ' '.join('%d' % x for x in 100 * bad.mean(0))))
    print('   while recording: played twice %d, left out %d, silent blocks %d, blocks late %d; queue %.1f ms (lowest %.1f)' % (tuple(int(b[-1][i]) - int(b[0][i]) for i in (4, 5, 6, 7)) + (np.median(b[:, 3]) / 32.7285, b[:, 3].min() / 32.7285)))
    print('   ' + clicks.report(w, bl // 4))
