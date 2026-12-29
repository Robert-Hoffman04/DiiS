#!/usr/bin/env python3
"""mkmovie.py <script> <out.dmv>: a button and stylus script as a DMOV movie (version 2, harness_input.cpp).

One event per line, frames counted from boot, '#' starts a comment:
  600 A [hold]                          buttons A B SEL ST RT LT U D R L X Y, joined by +; hold in frames (default 4)
  700 tap X Y [hold]                    stylus down at X,Y of the bottom screen (default 6 frames)
  800 drag X1 Y1 X2 Y2 [hold]           stylus moved in a straight line (default 30 frames)
  900-1500 every 40 <any of the above>  repeated from 900 up to, not including, 1500
  900 stick LX LY [RX RY] [hold]        sticks of the slot-2 Controller Pak, -100..100, right and down positive (default 30 frames)
  900 trig L R [hold]                   its triggers, 0..100 (default 30 frames)
  pak gc                                which controller it reports: gc wiimote nunchuk classic (without this line: gc)
  2000-5000 play SEED B1,B2,.. [T]      something from the list held in turn, chosen by SEED, each for 8 to 40 frames;
                                        T is the share of time without a button in percent (default 15)
  2000-5000 poke SEED X1 Y1 X2 Y2 [N]   random taps and short drags inside the rectangle, one every N frames (default 40)
  end 8000                              length of the movie
Buttons of overlapping events add up; of overlapping stylus, stick and trigger events the later line wins.
With a stick, trig or pak line the movie is version 3.
"""
import random, sys
BIT = {"A": 0, "B": 1, "SEL": 2, "ST": 3, "RT": 4, "LT": 5, "U": 6, "D": 7, "R": 8, "L": 9, "X": 10, "Y": 11}
keys, pen, end = {}, {}, 0
PAK = {"gc": 2, "wiimote": 3, "nunchuk": 4, "classic": 5}
stick, trig, pak = {}, {}, None

def mask(s):
    m = 0
    for b in s.split("+"): m |= 1 << BIT[b]
    return m

def event(f, w):
    if w[0] == "tap":
        for i in range(int(w[3]) if len(w) > 3 else 6): pen[f + i] = (int(w[1]), int(w[2]))
    elif w[0] == "drag":
        x1, y1, x2, y2 = map(int, w[1:5]); n = int(w[5]) if len(w) > 5 else 30
        for i in range(n): pen[f + i] = (x1 + (x2 - x1) * i // max(1, n - 1), y1 + (y2 - y1) * i // max(1, n - 1))
    elif w[0] == "stick":
        v = [int(x) for x in w[1:]]
        if len(v) not in (2, 3, 4, 5): raise ValueError(w)
        n = v.pop() if len(v) in (3, 5) else 30
        for i in range(n): stick[f + i] = (v + [0, 0])[:4]
    elif w[0] == "trig":
        for i in range(int(w[3]) if len(w) > 3 else 30): trig[f + i] = (int(w[1]), int(w[2]))
    else:
        for i in range(int(w[1]) if len(w) > 1 else 4): keys[f + i] = keys.get(f + i, 0) | mask(w[0])

def build(path):
    global end, pak
    for no, ln in enumerate(open(path), 1):
        w = ln.split("#")[0].split()
        if not w: continue
        try:
            if w[0] == "end": end = int(w[1]); continue
            if w[0] == "pak": pak = PAK[w[1]]; continue
            if "-" not in w[0]: event(int(w[0]), w[1:]); continue
            a, b = map(int, w[0].split("-"))
            if w[1] == "every":
                for f in range(a, b, int(w[2])): event(f, w[3:])
            elif w[1] == "play":
                r, idle, f = random.Random(int(w[2])), int(w[4]) if len(w) > 4 else 15, a
                while f < b:
                    n = min(r.randint(8, 40), b - f)
                    if r.randrange(100) >= idle: event(f, [r.choice(w[3].split(",")), n - 2])
                    f += n
            elif w[1] == "poke":
                r, n = random.Random(int(w[2])), int(w[7]) if len(w) > 7 else 40
                x1, y1, x2, y2 = map(int, w[3:7])
                for f in range(a, b, n):
                    p, q = (r.randint(x1, x2), r.randint(y1, y2)), (r.randint(x1, x2), r.randint(y1, y2))
                    event(f, ["tap", *p] if r.randrange(3) else ["drag", *p, *q, max(4, n * 2 // 3)])
            else: raise ValueError(w[1])
        except (ValueError, KeyError, IndexError) as e:
            sys.exit(f"{path}:{no}: {ln.strip()!r}: {e!r}")

if __name__ == "__main__":
    build(sys.argv[1])
    end = end or max([0, *keys, *pen, *stick, *trig]) + 1
    if stick or trig: pak = pak or PAK["gc"]
    with open(sys.argv[2], "wb") as o:
        o.write(b"DMOV" + bytes([3 if pak else 2, 0, 0, 0]))
        for f in range(end):
            p = pen.get(f)
            o.write((keys.get(f, 0) | (0x8000 if p else 0)).to_bytes(2, "big") + bytes(p or (0, 0)))
            if pak:
                o.write(bytes([pak, 0]))
                for v in (*stick.get(f, (0, 0, 0, 0)), *trig.get(f, (0, 0))): o.write(round(v * 327.67).to_bytes(2, "big", signed=True))
    print(end)
