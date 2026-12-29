#!/usr/bin/env python3
"""mkbigrom.py <bigrom.gba>: the small ROM made of bigrom.c becomes a 32 MB one: every word a function of its offset, and across 32 KB
borders 32 small functions and three LZ77 streams (the numbers are in bigrom.c)."""
import struct, sys
from array import array
SIZE = 0x2000000
code = open(sys.argv[1], 'rb').read()
rom = bytearray(array('I', (((o >> 2) * 0x9E3779B1 ^ o >> 9) & 0xFFFFFFFF for o in range(0, SIZE, 4))).tobytes())
assert len(code) <= 0x20000 - 0x8000
rom[:len(code)] = code
def put(o, b):
    assert o >> 15 & 1 and (o + len(b)) >> 15 == (o >> 15) + 1, hex(o)   # from an odd page into an even one
    rom[o:o + len(b)] = b
for i in range(32):
    o = (0x108000 + i * 0x1A0000 if i < 8 else 0x1008000 + (i - 8) * 0xA0000) + 0x8000 - 8
    # r0 = r0 * 3 + i
    put(o, struct.pack('<HHHHHH', 0x1C01, 0x1840, 0x1840, 0x3000 | i, 0x46C0, 0x4770) if i & 1 else
           struct.pack('<IIII', 0xE1A01000, 0xE0800081, 0xE2800000 | i, 0xE12FFF1E))
for i in range(3):
    raw = bytes((k * 7 + i) & 255 for k in range(0x400)); out = bytearray(b'\x10\x00\x04\x00'); k = 0
    while k < len(raw):   # 256 literals, then copies of what is 256 bytes back, 18 at a time
        flags, part = 0, bytearray()
        for b in range(8):
            n = min(18, len(raw) - k)
            if k >= 256 and n >= 3: flags |= 0x80 >> b; part += bytes([(n - 3) << 4 | 0, 255]); k += n
            elif k < len(raw): part.append(raw[k]); k += 1
        out.append(flags); out += part
    put(0xE48000 + i * 0x5D0000 + 0x8000 - 0x100, bytes(out))
open(sys.argv[1], 'wb').write(rom)
