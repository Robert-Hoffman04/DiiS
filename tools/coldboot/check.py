#!/usr/bin/env python3
"""check.py <run folder> [-r <melonDS folder>]: what went wrong in a cold-boot run, one line per game. Exit code 1 on a problem.
From the logs, so it also works in Dolphin's fast mode (there the picture hashes are of blank pictures: "still" is then left out).
  end      the run reached its last frame; else crash, hang (no frame for 60 s), timeout
  still    the longest time without a new picture. A problem over LIMIT frames (900), unless the reference stands as long
  cpu9     both processors at the same address in every report for LIMIT frames: the game is stuck
  sound    the output ran dry (buffers without real sound after the first 10 s)
  silence  AUDIO=1: the longest silence in seconds. A problem over 20 s, unless the reference is silent as long
  memory   free host memory in the last third of the run against the middle third (caches and the save copy take some)
  viol     interrupts, FIFO entries or messages lost (relaxed_timing_diag.cpp)
"""
import argparse, json, os, re, sys
ap = argparse.ArgumentParser(); ap.add_argument('run'); ap.add_argument('-r'); ap.add_argument('--limit', type=int, default=900)
a = ap.parse_args(); bad = []
def read(p):
    try: return open(p, errors='replace').read()
    except OSError: return ''
def still(t):      # longest run of one hash: (length, first frame, hashes)
    h = {int(m[1]): m[2] for m in re.finditer(r'^fcrc (\d+) (\w+)$', t, re.M)}
    best, start, prev = (0, 0), 0, None
    for f in sorted(h):
        if h[f] != prev: start, prev = f, h[f]
        best = max(best, (f - start + 1, start))
    return (*best, len(set(h.values())))
s = json.loads(read(a.run + '/summary.json') or '{"end":"no summary","frame":0}')
out = [f"end={s['end']} frame={s['frame']}"]
if s['end'] != 'ok': bad.append(s['end'])
if s.get('asserts'): bad.append(f"{s['asserts']} asserts")
n, at, kinds = still(read(a.run + '/profile.log'))
ref = still(read(a.r + '/fcrc.txt'))[0] if a.r else 0
if kinds > 3:
    out.append(f'still={n}@{at}' + (f' (reference {ref})' if ref else '') + f' pictures={kinds}')
    if n > max(a.limit, ref * 1.3): bad.append('picture stopped')
elif n: out.append('still=? (blank pictures)')
d = read(a.run + '/rtdiag.log')
F = [(int(m[1]), m[2], m[3] + m[4]) for m in re.finditer(r'^F (\d+) .*viol=(\d+).* pc9=(\w+) pc7=(\w+)', d, re.M)]
if F:
    k = best = 0
    for i in range(1, len(F)): k = k + 1 if F[i][2] == F[i - 1][2] else 0; best = max(best, k)
    out.append(f'cpu={best * 60} viol={F[-1][1]}')
    if F[-1][1] != '0': bad.append('viol')
M = [int(m[2]) + int(m[3]) for m in re.finditer(r'^M (\d+) mem1=\d+ mem2=(\d+) used=\d+ free=(\d+)', d, re.M)]
if len(M) > 9:
    t = len(M) // 3; x, y = min(M[t:2 * t]) >> 10, min(M[2 * t:]) >> 10; out.append(f'free={x}->{y}K')
    if x - y > 1536: bad.append('memory shrinks')
A = [tuple(map(int, m.groups())) for m in re.finditer(r'^A (\d+) calls=\d+ want=(\d+) short=(\d+)', d, re.M)]
A = [x for x in A if x[0] >= 600]
if len(A) > 1:
    w, sh = A[-1][1] - A[0][1], A[-1][2] - A[0][2]; out.append(f'dry={100.0 * sh / max(1, w):.1f}%')
def silence(p):    # p: loudest sample per slice of 1/60 s
    best = run = 0
    for v in p: run = run + 1 if v < 64 else 0; best = max(best, run)
    return best / 60
if os.path.exists(a.run + '/audio.wav'):
    import numpy as np
    raw = open(a.run + '/audio.wav', 'rb').read(); rate = int.from_bytes(raw[24:28], 'little')
    w = np.abs(np.frombuffer(raw[44:len(raw) & ~3], dtype='<i2').astype(np.int32)); k = rate * 2 // 60
    q = silence(w[:len(w) // k * k].reshape(-1, k).max(axis=1)[600:])
    p = [int(m[1]) for m in re.finditer(r'^snd \d+ (\d+)$', read(a.r + '/fcrc.txt') if a.r else '', re.M)]
    qr = silence(p[600:]); out.append(f'silence={q:.0f}s' + (f' (reference {qr:.0f}s)' if p else ''))
    if q > max(20, qr * 1.5 + 3): bad.append('sound stopped')
print(f"{os.path.basename(a.run.rstrip('/'))}: {'PROBLEM (' + ', '.join(bad) + ')' if bad else 'ok'} " + ' '.join(out)); sys.exit(bool(bad))
