#!/usr/bin/env python3
"""survey.py <log.bin...>: what each logged game uses of the DS sound hardware."""
import struct, sys, collections
def records(path):
    d = open(path, 'rb').read(); i = 0
    while i + 9 <= len(d):
        c = d[i:i+1]; t, = struct.unpack_from('<Q', d, i+1); i += 9
        if c == b'W':   a, s, v = struct.unpack_from('<HBI', d, i); i += 7; yield 'W', t, a, s, v
        elif c == b'M': a, n = struct.unpack_from('<IH', d, i); i += 6; yield 'M', t, a, d[i:i+n]; i += n
        elif c == b'F': u, = struct.unpack_from('<I', d, i); i += 4; yield 'F', t, u
        elif c == b'R': yield 'R', t, d[i:i+0x120], struct.unpack_from('<H', d, i+0x120)[0]; i += 0x122
        elif c == b'S': yield ('S', t) + struct.unpack_from('<BIIHiH', d, i); i += 17
        else: print(path, 'bad record at', i-9, c); return
if __name__ == '__main__':
    for p in sys.argv[1:]:
        reg = bytearray(0x520); on = collections.Counter(); cap = collections.Counter(); glob = collections.Counter(); hold = collections.Counter()
        rep = collections.Counter(); rate = collections.Counter(); nw = nf = 0; restart = 0; t0 = t1 = None; sizes = collections.Counter(); st = []
        fmtn = ['pcm8', 'pcm16', 'adpcm', 'psg']
        for r in records(p):
            t1 = r[1]; t0 = t0 or t1
            if r[0] == 'F': nf += 1
            if r[0] == 'S': st.append((r[2], r[3]))
            if r[0] == 'R': reg[0x400:0x520] = r[2]
            if r[0] == 'W':
                nw += 1; _, t, a, s, v = r; sizes[s] += 1; old = reg[a | 3] if a < 0x500 else 0
                for k in range(s): reg[a + k] = (v >> 8 * k) & 255
                if a < 0x500 and a <= (a & ~15) + 3 < a + s:
                    c = a & 0x4F0; cnt, = struct.unpack_from('<I', reg, c)
                    if cnt >> 31:
                        if old >> 7 == 0:
                            f = cnt >> 29 & 3; n = c >> 4 & 15
                            on[fmtn[f] if f < 3 else ('noise' if n > 13 else 'psg')] += 1; rep[cnt >> 27 & 3] += 1
                            tm, = struct.unpack_from('<H', reg, c + 8); hz = 16756991 / (65536 - tm); rate[int(hz / 8000) * 8] += 1
                if a < 0x500 and a & 15 < 4: hold[reg[a & 0x4F0 | 1] >> 7] += 1
                if a >= 0x500: (cap if a >= 0x508 else glob)['%03x=%0*x' % (a, s * 2, v)] += 1
        print('%s: %d frames, %d writes %s, key-ons %s repeat %s rate(kHz bucket) %s hold %s\n   playing at the load %s\n   global %s\n   capture %s' % (p, nf, nw, dict(sizes), dict(on), dict(rep), dict(sorted(rate.items())), dict(hold), st, dict(glob.most_common(8)), dict(cap.most_common(12))))
