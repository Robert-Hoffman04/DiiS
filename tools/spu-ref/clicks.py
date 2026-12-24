#!/usr/bin/env python3
"""clicks.py [--block N] <wav...>: clicks and gaps in recordings without a reference.

A click is a jump the sound around it does not explain: the error of a short linear predictor, fitted
to the 20 ms around, against its usual size there. --block N also folds the jumps over blocks of N
samples: clicks that sit at one place of every block come from the buffers, not from the game."""
import sys, numpy as np
from scipy.io import wavfile
def predictor_error(x, rate, order=16):
    n = int(rate * 0.02); e = np.zeros(len(x)); lev = np.ones(len(x)) * 1e9
    for s in range(0, len(x) - n, n // 2):
        lo = max(0, s - n // 4); y = x[lo:s + n]
        if len(y) < 4 * order or np.abs(y).max() < 20: continue
        A = np.lib.stride_tricks.sliding_window_view(y[:-1], order); t = y[order:]
        AA = A.T @ A; w = np.linalg.solve(AA + np.eye(order) * (np.trace(AA) * 1e-7 + 1), A.T @ t); r = t - A @ w
        k = lo + order; a, b = max(s, k), min(s + n // 2, k + len(r))
        e[a:b] = r[a - k:b - k]; lev[a:b] = np.median(np.abs(r)) * 1.4826 + 8
    return np.abs(e), lev
def report(p, block=0):
    r, x = wavfile.read(p); x = x.astype(float).reshape(len(x), -1); hits = np.zeros(len(x), bool); hf = 0
    for c in range(x.shape[1]):
        e, l = predictor_error(x[:, c], r); hits |= (e > 12 * l) & (e > 250)
    i = np.flatnonzero(hits); ev = i[np.diff(i, prepend=-10**9) > r * 0.001]
    z = (np.abs(x) < 1).all(1).astype(int); d = np.diff(np.concatenate([[0], z, [0]])); a, b = np.flatnonzero(d > 0), np.flatnonzero(d < 0)
    gaps = [(k, m - k) for k, m in zip(a, b) if r * 0.002 < m - k < r * 0.2]
    s = '%-34s %6.1f s, clicks %5d = %6.2f/s, short gaps %d' % (p.split('/')[-1], len(x) / r, len(ev), len(ev) / (len(x) / r), len(gaps))
    if block and len(ev):
        h = np.bincount((ev % block) * 16 // block, minlength=16); s += ' | by place in the block (16ths): ' + ' '.join(map(str, h))
    return s
if __name__ == '__main__':
    a = sys.argv[1:]; bl = 0
    if a[0] == '--block': bl = int(a[1]); a = a[2:]
    for p in a: print(report(p, bl))
