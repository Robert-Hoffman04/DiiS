#!/usr/bin/env python3
"""borders.py's shells -> data/borders/<layout>.shl, linked into the program (source/screen_border.cpp).
   python3 tools/borders/pack.py [folder with <layout>_<finish>.png to compare with]
One file per layout holds all finishes: they are the same drawing with other colours. Big endian:
   "SHL1", u16 width, height (art pixels, strip included), u16 picture height, u8 scale, u8 colours, u8 finishes, u8 buttons,
   u16 button width, height, then finishes x colours x RGB, then the zlib stream of the colour numbers, row by row.
Below the picture lies the strip with the buttons, 4 pictures each: none (hidden), idle, hover, pressed."""
import os, struct, sys, zlib
import numpy as np
from PIL import Image
import borders as B

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'data', 'borders')
BUTTONS = ['save', 'load']                       # the BP_* order in screen_border.cpp
STATES = ['none', 'idle', 'hover', 'pressed']    # the BS_* order

def rgb(im, scale):
    a = np.array(im.convert('RGBA')); a = a[::scale, ::scale]
    return np.where(a[..., 3:] == 0, 0, a[..., :3]).astype(np.uint8)

os.makedirs(OUT, exist_ok=True)
total = 0
for name, L in B.LAYOUTS.items():
    s, (bw, bh) = L['scale'], B.btn(L)
    pics = []
    for fin in B.FINISHES:
        im, spr = B.draw(name, fin)
        if len(sys.argv) > 1:
            ref = Image.open(f'{sys.argv[1]}/{name}_{fin}.png').convert('RGBA')
            assert np.array_equal(np.array(ref), np.array(im.convert('RGBA'))), (name, fin)
        pic = rgb(im, s); h, w = pic.shape[:2]
        sheet = np.zeros((h + (bh + 3 & ~3), w, 3), np.uint8); sheet[:h] = pic
        for i, b in enumerate(BUTTONS):
            for k, st in enumerate(STATES):
                x = (i * 4 + k) * bw; sheet[h:h+bh, x:x+bw] = rgb(spr[b, st], s)
        pics.append(sheet)
    H, W = pics[0].shape[:2]
    col, idx = np.unique(np.concatenate(pics, 2).reshape(-1, 3 * len(pics)), axis=0, return_inverse=True)
    n = len(col); assert n <= 256 and W % 8 == 0 and H % 4 == 0, (name, n, W, H)
    data = struct.pack('>4sHHHBBBBHH', b'SHL1', W, H, h, s, n, len(pics), len(BUTTONS), bw, bh)
    for f in range(len(pics)): data += col[:, 3*f:3*f+3].tobytes()
    data += zlib.compress(idx.astype(np.uint8).reshape(H, W).tobytes(), 9)
    open(f'{OUT}/{name}.shl', 'wb').write(data); total += len(data)
    print(f'{name}: {W}x{H} {n} colours {len(data)} bytes')
    for b in BUTTONS:
        x, y = L[b]; print(f'\t{{ {{ {x*s-B.PAD}, {y*s}, {bw*s}, {bh*s} }}, BP_{b.upper()}, ... }},')
print(total, 'bytes')
