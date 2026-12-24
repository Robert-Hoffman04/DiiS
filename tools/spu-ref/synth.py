#!/usr/bin/env python3
"""synth.py <dir>: small register logs, one per sound format and feature."""
import struct, sys, os, math, random
T = 2048
class Log:
    def __init__(s): s.b = bytearray(); s.mem(0x02000000, b'\0' * 64); s.w(0x500, 4, 0x807F, 0); s.w(0x504, 4, 0x200, 0)
    def rec(s, c, t): s.b += c + struct.pack('<Q', int(t * T) + 7)
    def w(s, a, n, v, t): s.rec(b'W', t); s.b += struct.pack('<HBI', a, n, v & 0xFFFFFFFF)
    def mem(s, a, d, t=0):
        for i in range(0, len(d), 4096): s.rec(b'M', t); c = d[i:i+4096]; s.b += struct.pack('<IH', a + i, len(c)) + c
    def end(s, t): s.rec(b'F', t); s.b += struct.pack('<I', 0)
    def chan(s, ch, fmt, addr, period, pnt, length, t, vol=127, pan=64, rep=1, shift=0, duty=0, hold=0):
        r = 0x400 + ch * 16; s.w(r, 4, 0, t); s.w(r + 4, 4, addr, t); s.w(r + 8, 4, (65536 - period) | pnt << 16, t); s.w(r + 12, 4, length, t)
        s.w(r, 4, 1 << 31 | fmt << 29 | rep << 27 | duty << 24 | pan << 16 | hold << 15 | shift << 8 | vol, t)
STEP = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767]
def adpcm(x):
    v = x[0]; i = 0; nib = []
    for s in x:
        d = s - v; st = STEP[i]; n = 8 if d < 0 else 0; d = abs(d)
        if d >= st: n |= 4; d -= st
        if d >= st // 2: n |= 2; d -= st // 2
        if d >= st // 4: n |= 1
        df = st // 8 + (st // 4 if n & 1 else 0) + (st // 2 if n & 2 else 0) + (st if n & 4 else 0)
        v = max(-32767, v - df) if n & 8 else min(32767, v + df); i = min(88, max(0, i + [-1, -1, -1, -1, 2, 4, 6, 8][n & 7])); nib.append(n)
    if len(nib) & 1: nib.append(0)
    b = struct.pack('<hH', x[0], 0) + bytes(nib[k] | nib[k + 1] << 4 for k in range(0, len(nib), 2))
    return b + b'\0' * (-len(b) % 4)
def tone(n, cyc, amp=20000): return [int(amp * math.sin(2 * math.pi * cyc * k / n)) for k in range(n)]
A = 0x02010000
def cases():
    p16 = struct.pack('<1024h', *tone(1024, 16)); p8 = bytes((v >> 8) & 255 for v in tone(1024, 16))
    l = Log(); l.mem(A, p16); l.chan(4, 1, A, 512, 0, 512, 10); yield 'pcm16', l
    l = Log(); l.mem(A, p16); l.chan(4, 1, A, 1047, 0, 512, 10); yield 'pcm16_slow', l
    l = Log(); l.mem(A, p16); l.chan(4, 1, A, 200, 128, 384, 10, shift=1, vol=90, pan=20); yield 'pcm16_fast_loop', l
    l = Log(); l.mem(A, p16); l.chan(4, 1, A, 700, 0, 512, 10, rep=2); yield 'pcm16_oneshot', l
    l = Log(); l.mem(A, p8); l.chan(0, 0, A, 777, 0, 256, 10); yield 'pcm8', l
    x = tone(4001, 60); d = adpcm(x); l = Log(); l.mem(A, d); l.chan(5, 2, A, 760, 251, len(d) // 4 - 251, 10); yield 'adpcm_loop', l
    l = Log(); l.mem(A, d); l.chan(5, 2, A, 380, 0, len(d) // 4, 10, rep=2, pan=100); yield 'adpcm_oneshot', l
    l = Log(); [l.chan(8 + k, 3, 0, 1200 + 333 * k, 0, 0, 10 + k * 7000, duty=k, vol=60, pan=20 * k) for k in range(6)]; yield 'psg', l
    l = Log(); l.chan(14, 3, 0, 3000, 0, 0, 10, vol=50); l.chan(15, 3, 0, 260, 0, 0, 9000, vol=40, pan=127); yield 'noise', l
    l = Log(); l.mem(A, p16); l.chan(2, 1, A, 300, 0, 512, 10)
    for k in range(400): l.w(0x420, 1, (k * 5) % 128, 100 + k * 171); l.w(0x422, 1, (k * 3) % 128, 100 + k * 171); l.w(0x428, 2, 65536 - 300 - k, 100 + k * 171)
    yield 'steps', l
    l = Log(); random.seed(5); l.mem(A, p16 * 4); l.mem(A + 0x4000, d)       # the capture set-up of NSMB / Mario Kart DS
    for c, dst, pan in ((1, 0x02020000, 0), (3, 0x02021000, 127)): l.chan(c, 1, dst, 512, 0, 512, 20, pan=pan)
    for c, dst in ((0, 0x02020000), (1, 0x02021000)): l.w(0x510 + 8 * c, 4, dst, 20); l.w(0x514 + 8 * c, 4, 512, 20)
    l.w(0x500, 2, 0xB97F, 20); l.w(0x508, 2, 0x8080, 20.3)
    for k in range(60): l.chan(4 + k % 8, 1 + k % 2, A + 0x4000 * (k % 2), random.randrange(300, 1500), 0, 512, 500 + k * 1000.4, pan=random.randrange(128), rep=2, vol=random.randrange(20, 127))
    yield 'capture', l
if __name__ == '__main__':
    os.makedirs(sys.argv[1], exist_ok=True)
    for n, l in cases(): l.end(70000); open('%s/%s.bin' % (sys.argv[1], n), 'wb').write(l.b)
