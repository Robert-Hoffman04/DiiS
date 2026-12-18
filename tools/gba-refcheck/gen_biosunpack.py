#!/usr/bin/env python3
# gen_biosunpack.py: writes biosunpack.s (SWI 0x10 BitUnPack, 0x11/0x12 LZ77, 0x13 HuffUnComp, 0x14/0x15 RL, 0x16/0x17/0x18 Diff
# unfilters; Wram variants go to EWRAM and are copied to VRAM) into mode-3 VRAM
# and prints the fcrc of the VRAM image GBATEK's algorithms predict (cross-checked against mGBA: fdd3ccb5).
# biosunpack.s is committed; rerun this only to change the cases, then tools/gba-refcheck/build_roms.sh.
import os, random, struct, heapq
R = os.path.dirname(os.path.abspath(__file__))
random.seed(1234)

def bitunpack(src, srcw, dstw, bias):
    out = b''; word = 0; pos = 0
    zero = bias >> 31; off = bias & 0x7FFFFFFF
    for b in src:
        for k in range(0, 8, srcw):
            u = (b >> k) & ((1 << srcw) - 1)
            if u or zero: u += off
            word |= (u << pos) & 0xFFFFFFFF; pos += dstw
            if pos == 32: out += struct.pack('<I', word); word = 0; pos = 0
    return out

def huff_tree(symbols):
    freq = {}
    for s in symbols: freq[s] = freq.get(s, 0) + 1
    h = [(f, i, s) for i, (s, f) in enumerate(sorted(freq.items()))]
    heapq.heapify(h); n = len(h)
    while len(h) > 1:
        a = heapq.heappop(h); b = heapq.heappop(h); n += 1
        heapq.heappush(h, (a[0] + b[0], n, (a[2], b[2])))
    return h[0][2]

def huff_encode(data, bits, rootgap):
    syms = list(data) if bits == 8 else [x for b in data for x in (b & 15, b >> 4)]
    tree = huff_tree(syms)
    codes = {}
    def walk(t, c):
        if isinstance(t, tuple): walk(t[0], c + '0'); walk(t[1], c + '1')
        else: codes[t] = c
    walk(tree, '')
    # table: byte0 = size, root at 1, child pairs from 2 (+rootgap pairs of filler to give the root a non-zero offset)
    table = {}; nxt = 2 + 2 * rootgap
    q = [(tree, 1)]
    while q:
        t, idx = q.pop(0)
        p = nxt; nxt += 2
        off = (p - (idx & ~1) - 2) // 2
        assert 0 <= off < 64, off
        flags = 0
        for k, ch in enumerate(t):
            if isinstance(ch, tuple): q.append((ch, p + k))
            else: table[p + k] = ch; flags |= 0x80 >> k
        table[idx] = off | flags
    size = nxt
    while size % 4: size += 1
    tb = bytearray(size)
    for i in range(2, 2 + 2 * rootgap): tb[i] = 0xEE
    for i, v in table.items(): tb[i] = v
    tb[0] = size // 2 - 1
    bitstr = ''.join(codes[s] for s in syms)
    while len(bitstr) % 32: bitstr += '0'
    bs = b''.join(struct.pack('<I', int(bitstr[i:i + 32], 2)) for i in range(0, len(bitstr), 32))
    hdr = struct.pack('<I', (len(data) << 8) | 0x20 | bits)
    return hdr + bytes(tb) + bs

tests = []   # (label, kind, payload, dest)
vram = bytearray(0x18000)
def bu(name, n, srcw, dstw, bias, dest):
    src = bytes(random.choice([0, 0, random.randrange(256)]) for _ in range(n))
    exp = bitunpack(src, srcw, dstw, bias)
    vram[dest:dest + len(exp)] = exp
    tests.append((name, 'bu', (src, n, srcw, dstw, bias), dest))
def hu(name, n, bits, rootgap, dest, r0off=0):
    data = bytes(random.choice(b'\x00\x11\x23\x45\x67\x89\xAB\xCD\x01\x10') for _ in range(n))
    vram[dest:dest + n] = data
    tests.append((name, 'hu', (huff_encode(data, bits, rootgap), r0off), dest))

bu('bu1', 64, 1, 4, 0, 0x0000)
bu('bu2', 64, 2, 8, 0x80000005, 0x0800)
bu('bu4', 64, 4, 16, 0x00001234, 0x1000)
bu('bu8', 64, 8, 32, 0x00000300, 0x1800)
bu('bu1z', 32, 1, 2, 0x80000001, 0x2000)
hu('hu8', 512, 8, 0, 0x2800)
hu('hu4', 512, 4, 0, 0x3000)
hu('hu8g', 256, 8, 3, 0x3800)

def lz_encode(data, mind):
    out = bytearray(struct.pack('<I', (len(data) << 8) | 0x10)); i = 0
    while i < len(data):
        fpos = len(out); out.append(0); flags = 0
        for k in range(8):
            if i >= len(data): break
            best = (0, 0)
            for d in range(mind, min(i, 4096) + 1):
                l = 0
                while l < 18 and i + l < len(data) and data[i + l - d] == data[i + l]: l += 1
                if l > best[0]: best = (l, d)
            if best[0] >= 3:
                l, d = best; flags |= 0x80 >> k
                out += bytes([((l - 3) << 4) | ((d - 1) >> 8), (d - 1) & 0xFF]); i += l
            else:
                out.append(data[i]); i += 1
        out[fpos] = flags
    return bytes(out)

def lz_decode(b):
    n = struct.unpack_from('<I', b)[0] >> 8; o = bytearray(); p = 4
    while len(o) < n:
        f = b[p]; p += 1
        for k in range(8):
            if len(o) >= n: break
            if f & (0x80 >> k):
                l = (b[p] >> 4) + 3; d = ((b[p] & 15) << 8 | b[p + 1]) + 1; p += 2
                for _ in range(l): o.append(o[-d])
            else: o.append(b[p]); p += 1
    return bytes(o[:n])

def rl_encode(data):
    out = bytearray(struct.pack('<I', (len(data) << 8) | 0x30)); i = 0
    while i < len(data):
        r = 1
        while r < 130 and i + r < len(data) and data[i + r] == data[i]: r += 1
        if r >= 3: out += bytes([0x80 | (r - 3), data[i]]); i += r; continue
        j = i
        while j < len(data) and j - i < 128 and not (j + 2 < len(data) and data[j] == data[j + 1] == data[j + 2]): j += 1
        out.append(j - i - 1); out += data[i:j]; i = j
    return bytes(out)

def rl_decode(b):
    n = struct.unpack_from('<I', b)[0] >> 8; o = bytearray(); p = 4
    while len(o) < n:
        f = b[p]; p += 1
        if f & 0x80: o += bytes([b[p]]) * ((f & 0x7F) + 3); p += 1
        else: o += b[p:p + (f & 0x7F) + 1]; p += (f & 0x7F) + 1
    return bytes(o[:n])

def lzrl_data(n):
    d = bytearray()
    while len(d) < n:
        r = random.random()
        if r < 0.3 and len(d) > 8: k = random.randrange(2, min(len(d), 300)); d += d[-k:][:random.randrange(3, 20)]
        elif r < 0.5: d += bytes([random.randrange(256)]) * random.randrange(3, 40)
        else: d += bytes(random.randrange(256) for _ in range(random.randrange(1, 12)))
    return bytes(d[:n])

EW = 0x02000000
def lz(name, n, vram_dst, dest):
    data = lzrl_data(n); p = lz_encode(data, 2 if vram_dst else 1)
    assert lz_decode(p) == data
    vram[dest:dest + n] = data
    tests.append((name, 'lz', (p, 0x120000 if vram_dst else 0x110000, n, vram_dst), dest))
def rl(name, n, vram_dst, dest):
    data = lzrl_data(n); p = rl_encode(data)
    assert rl_decode(p) == data
    vram[dest:dest + n] = data
    tests.append((name, 'lz', (p, 0x150000 if vram_dst else 0x140000, n, vram_dst), dest))
def diff(name, n, kind, dest, r0off=0):
    # kind 8w/8v/16; payload = header + deltas (+ one trailing unit the VRAM/16-bit odd-length tails read)
    w = 2 if kind == '16' else 1
    units = (n + 1) // 2 if w == 2 else n
    vals = [random.randrange(1 << (8 * w)) for _ in range(units + 1)]
    deltas = [(vals[i] - (vals[i - 1] if i else 0)) & ((1 << (8 * w)) - 1) for i in range(units + 1)]
    p = struct.pack('<I', (n << 8) | 0x80 | w) + b''.join(x.to_bytes(w, 'little') for x in deltas)
    out = b''.join(v.to_bytes(w, 'little') for v in vals)
    m = n if kind == '8w' else (n + 1) & ~1          # mGBA _unFilter: VRAM/16-bit store whole halfwords
    vram[dest:dest + m] = out[:m]
    swi = {'8w': 0x160000, '8v': 0x170000, '16': 0x180000}[kind]
    tests.append((name, 'lz', (p, swi, n, kind != '8w', r0off), dest))

lz('lzw', 1024, False, 0x4000)
lz('lzv', 1024, True, 0x4800)
rl('rlw', 1024, False, 0x5000)
rl('rlv', 1024, True, 0x5800)
diff('d8w', 512, '8w', 0x6000)
diff('d8v', 512, '8v', 0x6800)
diff('d8vo', 255, '8v', 0x7000)
diff('d16', 512, '16', 0x7800)
diff('d16o', 255, '16', 0x8000, 2)
diff('d8wu', 296, '8w', 0x8800, 3)
hu('hu8u', 256, 8, 1, 0x9000, 2)

def db(b): return '\n'.join('    .byte ' + ','.join('0x%02x' % x for x in b[i:i + 16]) for i in range(0, len(b), 16))
s = ['    .arm', '    .section .text', '    .global _start', '_start:']
for name, kind, p, dest in tests:
    if kind == 'bu':
        s += ['    ldr r0, =%s_src' % name, '    ldr r1, =0x%08x' % (0x06000000 + dest), '    ldr r2, =%s_info' % name, '    swi 0x100000']
    elif kind == 'hu':
        s += ['    ldr r0, =%s+%d' % (name, p[1]), '    ldr r1, =0x%08x' % (0x06000000 + dest), '    swi 0x130000']
    else:
        pl, swi, n, todv = p[:4]; off = p[4] if len(p) > 4 else 0
        s += ['    ldr r0, =%s+%d' % (name, off), '    ldr r1, =0x%08x' % ((0x06000000 if todv else EW) + dest), '    swi 0x%x' % swi]
        if not todv:
            s += ['    ldr r0, =0x%08x' % (EW + dest), '    ldr r1, =0x%08x' % (0x06000000 + dest), '    ldr r2, =%d' % ((n + 3) // 4),
                  '%s_cp: ldr r3, [r0], #4' % name, '    str r3, [r1], #4', '    subs r2, r2, #1', '    bne %s_cp' % name]
s += ['    ldr r0, =0x04000000', '    ldr r1, =0x0403', '    strh r1, [r0]', 'spin: b spin', '    .ltorg', '    .align 2']
for name, kind, p, dest in tests:
    if kind == 'bu':
        src, n, srcw, dstw, bias = p
        s += ['%s_info:' % name, '    .hword %d' % n, '    .byte %d, %d' % (srcw, dstw), '    .word 0x%08x' % bias, '%s_src:' % name, db(src), '    .align 2']
    else:
        s += ['%s:' % name, db(p[0]), '    .align 2']
open(os.path.join(R, 'biosunpack.s'), 'w').write('\n'.join(s) + '\n')
# mode 3 frame image as the FNV-1a DiiS/mgba_frames hash (240x160 BGR555 halfwords)
h = 2166136261
for i in range(240 * 160):
    h = ((h ^ (struct.unpack_from('<H', vram, i * 2)[0] & 0x7FFF)) * 16777619) & 0xFFFFFFFF
print('expected fcrc %08x' % h)
