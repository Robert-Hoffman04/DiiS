#!/usr/bin/env python3
# mkmovie.py <script> <out.dmv>: script lines "frame buttons [hold]" (buttons: A B SEL ST R L U D RT LT joined by +),
# or "frame-frame2 every N buttons [hold]" for repeated taps. Hold default 4 frames. "end N" pads to N frames.
import sys
BIT = {"A":0,"B":1,"SEL":2,"ST":3,"RT":4,"LT":5,"U":6,"D":7,"R":8,"L":9}
ev = []; end = 0
for ln in open(sys.argv[1]):
    ln = ln.split("#")[0].split()
    if not ln: continue
    if ln[0] == "end": end = int(ln[1]); continue
    if "-" in ln[0]:
        a, b = map(int, ln[0].split("-")); n = int(ln[2]); btn = ln[3]; h = int(ln[4]) if len(ln) > 4 else 4
        for f in range(a, b, n): ev.append((f, btn, h))
    else:
        ev.append((int(ln[0]), ln[1], int(ln[2]) if len(ln) > 2 else 4))
end = max([end] + [f + h for f, _, h in ev])
k = [0] * end
for f, btn, h in ev:
    m = 0
    for b in btn.split("+"): m |= 1 << BIT[b]
    for i in range(f, f + h): k[i] |= m
with open(sys.argv[2], "wb") as o:
    o.write(b"DMOV\x01\x00\x00\x00")
    for v in k: o.write(bytes([v >> 8, v & 0xFF]))
print("frames", end)
