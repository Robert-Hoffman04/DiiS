#!/usr/bin/env python3
"""notes.py <engine> <log.bin...>: note by note, how <engine> plays what the reference plays.

Renders every channel alone with both, cuts at the key-ons and aligns each note by itself: start
error, likeness once aligned, level, notes that are missing or wrong."""
import sys, os, struct, subprocess, tempfile, collections, numpy as np
from concurrent.futures import ThreadPoolExecutor
import compare as C
from survey import records
B = os.environ.get('BIN') or os.path.join(os.path.dirname(os.path.abspath(__file__)), '../benchmark/results/sound/bin')
RATE = 67027964 / 2048
def keyons(path):
    reg = bytearray(0x520); t0 = None; out = collections.defaultdict(list)
    for r in records(path):
        if t0 is None: t0 = r[1] // 2048
        if r[0] == 'R': reg[0x400:0x520] = r[2]; t0 = r[1] // 2048; out.clear()
        elif r[0] == 'W':
            _, t, a, s, v = r; old = reg[a | 3] >> 7 if a < 0x500 else 0
            for k in range(s): reg[a + k] = (v >> 8 * k) & 255
            if a < 0x500 and (a & 15) + s == 4 and reg[a | 3] >> 7: out[a >> 4 & 15].append((t // 2048 - t0, old))
    return out
def analyse(path, eng):
    ks = keyons(path); res = []
    def one(ch):
        r = []
        with tempfile.TemporaryDirectory() as d:
            for e in ('ref', eng): subprocess.run([B + '/' + e, path, d + '/%s.wav' % e, str(ch)], check=True, stderr=subprocess.DEVNULL)
            ra, a = C.load(d + '/ref.wav'); rb, b = C.load(d + '/%s.wav' % eng); b = C.resample(b, rb, ra)
        k = [x for x, old in ks[ch]]
        for i, x in enumerate(k):
            e = min(k[i + 1] if i + 1 < len(k) else len(a), x + int(ra * 0.4), len(a), len(b))
            if e - x < 400: continue
            s = a[x:e]
            if np.sqrt((s ** 2).mean()) < 30: continue
            lo = max(0, x - 1000); o, c = C.offset(np.vstack([np.zeros((x - lo, 2)), s]), b[lo:e + 0], 990)
            y = C.shift(b[lo:min(len(b), e + 1000)], o)[x - lo:]; n = min(len(y), len(s)); y = y[:n]; z = s[:n]
            err = ((y - z) ** 2).mean(); r.append((1000 * o / ra, c, 10 * np.log10((z ** 2).mean() / max(err, 1e-9)), np.sqrt((y ** 2).mean() / (z ** 2).mean())))
        return r
    with ThreadPoolExecutor(8) as ex:
        for r in ex.map(one, sorted(ks)): res += r
    return res
if __name__ == '__main__':
    for p in sys.argv[2:]:
        r = analyse(p, sys.argv[1]); n = p.split('/')[-1][:-4]
        if not r: print('%-8s no notes' % n); continue
        o, c, s, g = map(np.array, zip(*r)); good = c > 0.8
        print('%-8s %4d notes: start error ms p5 %.2f median %.2f p95 %.2f spread %.2f | aligned likeness median %.4f, SNR median %.1f dB | level median %.3f | wrong or missing %d' % (
            n, len(r), np.percentile(o[good], 5), np.median(o[good]), np.percentile(o[good], 95), np.percentile(o[good], 95) - np.percentile(o[good], 5), np.median(c), np.median(s), np.median(g), (~good).sum()))
