#!/usr/bin/env python3
"""compare.py <reference.wav> <other.wav>: how far the second is from the first.

Resamples to the reference's rate, finds the time offset (whole file, then per second), and prints
offset, drift, SNR, largest error and the clicks the reference does not have."""
import sys, numpy as np
from scipy.io import wavfile
from scipy import signal
def load(p):
    r, x = wavfile.read(p); return (67027964 / 2048 if r == 32728 else r), x.astype(np.float64).reshape(-1, 2)     # (the DS's rate is not a whole number)
def resample(x, src, dst):
    if src == dst: return x
    from fractions import Fraction
    f = Fraction(dst) / Fraction(src); f = f.limit_denominator(4000)
    return signal.resample_poly(x, f.numerator, f.denominator, axis=0)
def offset(a, b, lim):
    """samples b lags a (parabolic peak of the correlation)"""
    a = a.sum(1); b = b.sum(1); n = min(len(a), len(b)); a = a[:n] - a[:n].mean(); b = b[:n] - b[:n].mean()
    N = 1 << int(np.ceil(np.log2(2 * n))); c = np.fft.irfft(np.conj(np.fft.rfft(a, N)) * np.fft.rfft(b, N), N)
    c = np.concatenate([c[-lim:], c[:lim + 1]]); k = int(np.argmax(c)); norm = np.sqrt((a * a).sum() * (b * b).sum()) or 1
    d = 0.0
    if 0 < k < 2 * lim: y0, y1, y2 = c[k-1:k+2]; den = y0 - 2*y1 + y2; d = 0.5 * (y0 - y2) / den if den else 0
    return k - lim + d, c[k] / norm
def shift(x, d):
    """x delayed by -d samples (d may be fractional: by phase)"""
    i = int(np.round(d)); f = d - i
    x = x[i:] if i >= 0 else np.vstack([np.zeros((-i, 2)), x])
    if abs(f) < 1e-3: return x
    n = len(x); N = 1 << int(np.ceil(np.log2(n + 64))); X = np.fft.rfft(x, N, axis=0); return np.fft.irfft(X * np.exp(2j * np.pi * np.fft.rfftfreq(N) * f)[:, None], N, axis=0)[:n]
def clicks(ref, x, r):
    """second differences far above what the reference does around the same time"""
    n = min(len(ref), len(x)); d = lambda y: np.abs(np.diff(y[:n], 2, axis=0)).max(1); a, b = d(ref), d(x)
    r = int(r); w = int(r * 0.004); m = np.lib.stride_tricks.sliding_window_view(np.pad(a, (w, w)), 2 * w + 1).max(1) if n < 3000000 else a
    hit = b > 1.6 * m + 700; idx = np.flatnonzero(hit); return (np.flatnonzero(np.diff(idx, prepend=-10**9) > r * 0.002).size, idx)
def compare(pa, pb, lim_s=0.25, quiet=False):
    ra, a = load(pa); rb, b = load(pb); b = resample(b, rb, ra); lim = int(ra * lim_s)
    d, corr = offset(a, b, lim); al = shift(b, d); n = min(len(a), len(al)); e = al[:n] - a[:n]
    p = (a[:n] ** 2).mean(); q = (e ** 2).mean()
    local = []                                  # offset of each second
    for s in range(0, n - int(ra), int(ra)):
        if np.sqrt((a[s:s+int(ra)] ** 2).mean()) < 50: continue
        o, c = offset(a[s:s+int(ra)], al[s:s+int(ra)], 1000)
        if c > 0.5: local.append(o)
    res = dict(rms=np.sqrt(p), off_ms=1000 * d / ra, corr=corr, snr=10 * np.log10(p / q) if q else 999, maxerr=np.abs(e).max() if n else 0,
        wander_ms=1000 * (max(local) - min(local)) / ra if local else 0, clicks=clicks(a[:n], al[:n], ra)[0], secs=n / ra,
        gain=(a[:n] * al[:n]).sum() / ((a[:n] ** 2).sum() or 1))
    return res
def line(name, r):
    return '%-22s %5.1f s rms %6.0f | offset %7.2f ms wander %5.2f ms | SNR %6.1f dB corr %.4f gain %.3f max err %6.0f | extra clicks %4d (%.1f/s)' % (
        name, r['secs'], r['rms'], r['off_ms'], r['wander_ms'], r['snr'], r['corr'], r['gain'], r['maxerr'], r['clicks'], r['clicks'] / max(r['secs'], .1))
if __name__ == '__main__':
    print(line(sys.argv[2].split('/')[-1], compare(sys.argv[1], sys.argv[2])))
