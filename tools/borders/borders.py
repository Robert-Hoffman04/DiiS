#!/usr/bin/env python3
"""DiiS screen borders: draws the shells and the buttons from parameters.
   python3 borders.py <folder>   PNGs and JSON to look at (pack.py makes what the program loads)
Everything is drawn in ART pixels, then enlarged by the layout's integer scale (nearest)."""
import json, os, sys, math
import numpy as np
from PIL import Image

HERE = sys.argv[1] if len(sys.argv) > 1 else '.'
CW, CH, PAD = 704, 480, 32              # TV picture; canvas x = picture x - PAD
EDGE = 24                               # a TV can cut off 5% at the top and bottom: a shell ends here, or runs off the picture
LIGHT = np.array([-0.50, -0.866])       # towards the light: upper left

# ------------------------------------------------------------------ finishes
def hexs(s): return [tuple(int(x[i:i+2], 16) for i in (0, 2, 4)) for x in s.split()]
COMMON = dict(
    glass=hexs('08080a 101114 191a1f 25272d 363941'),            # bezel plate
    hole=hexs('0a0a0c 17181b'),
    led=hexs('1c5a2c 38b04c a0f0a0'),
    amber=hexs('4a2c14 7a4a1c'),
    metal=hexs('26282c 4a4d53 787c83 a4a8ae'),
)
FINISHES = {
 'silver': dict(COMMON, name='Silver', grain=hexs('abafb4'),
    shell=hexs('2e3036 4b4e55 666a71 7f838a 92969c a1a5aa b0b4b8 c2c5c8 d8dadb'), base=5,
    hinge=hexs('26282d 3b3e44 53575e 6c7077 868a91 a0a4aa bcbfc3'),
    desk=hexs('0a0b0e 101116 16181e 1c1f26'),
    key=hexs('33363c 5b5f66 7c8087 b4b7bb c6c9cb dcdedf'), ink=hexs('3c4047'), print=hexs('565a61'),
    glow=hexs('0b4a6e 1878a8 48b8e8')),
 'graphite': dict(COMMON, name='Graphite', grain=hexs('3b3f47'),
    shell=hexs('0d0e10 181a1d 22242a 2b2e34 33363d 3b3f47 484c55 5a5f69 747a85'), base=4,
    hinge=hexs('0b0c0e 131418 1b1d21 25272c 31343a 40444b 545961'),
    desk=hexs('050506 08080a 0b0c0e 0f1012'),
    key=hexs('0b0c0e 1f2126 2f3238 484c55 5a5f69 787e89'), ink=hexs('b4b9c2'), print=hexs('868b95'),
    glow=hexs('0b4a6e 38a0d0 a8e8ff')),
 'violet': dict(COMMON, name='Violet', grain=hexs('5c4e9c'),
    shell=hexs('170f33 281c52 3a2c72 453783 534592 6353a9 7969bf 9a8cd8 cfc6f6'), base=4,
    hinge=hexs('170f33 281c52 3a2c72 4f3f92 6857b0 8676ca b4a8ea'),
    desk=hexs('07060c 0b0913 100d1b 151123'),
    key=hexs('170f33 3a2c72 5a49a0 8575c8 a092dc cfc6f6'), ink=hexs('efeaff'), print=hexs('b0a2e2'),
    glow=hexs('0b4a6e 40b0dc c0f0ff')),
}

# ------------------------------------------------------------------ canvas
class Art:
    def __init__(s, w, h, fin):
        s.w, s.h, s.f = w, h, fin
        s.mats = [k for k, v in fin.items() if isinstance(v, list)]
        s.m = np.full((h, w), s.mats.index('desk')); s.l = np.ones((h, w), int)
        s.Y, s.X = np.mgrid[0:h, 0:w] + 0.5
        s.alpha = np.ones((h, w), bool)
    def rr(s, x, y, w, h, r=0):
        """signed distance to a rounded rectangle; r: one radius or (tl, tr, br, bl)"""
        if not hasattr(r, '__len__'): r = (r,) * 4
        px, py = s.X - (x + w / 2), s.Y - (y + h / 2)
        R = np.where(py < 0, np.where(px < 0, r[0], r[1]), np.where(px < 0, r[3], r[2]))
        qx, qy = np.abs(px) - w / 2 + R, np.abs(py) - h / 2 + R
        return np.hypot(np.maximum(qx, 0), np.maximum(qy, 0)) + np.minimum(np.maximum(qx, qy), 0) - R
    def disc(s, x, y, r): return np.hypot(s.X - x, s.Y - y) - r
    def fill(s, mask, mat, lvl):
        s.m[mask] = s.mats.index(mat); s.l[mask] = lvl if np.isscalar(lvl) else lvl[mask]
    def add(s, mask, d): s.l[mask] += d if np.isscalar(d) else d[mask]
    def lit(s, d):
        gy, gx = np.gradient(d); n = np.hypot(gx, gy) + 1e-6
        return (gx * LIGHT[0] + gy * LIGHT[1]) / n              # +1 faces the light
    def bevel(s, d, bands, sign=1):
        """bands: [(depth from, depth to, strength)], in whole levels by how the edge faces the light"""
        t = s.lit(d) * sign
        for a, b, k in bands:
            s.add((d <= -a) & (d > -b), np.round(t * k).astype(int))
    def glyph(s, rows, x, y, mat, lvl):
        for j, row in enumerate(rows):
            for i, c in enumerate(row):
                if c == '#' and 0 <= y+j < s.h and 0 <= x+i < s.w:
                    s.m[y+j, x+i] = s.mats.index(mat); s.l[y+j, x+i] = lvl
    def grain(s):
        """matte plastic: sparse specks, only on the flat faces"""
        x, y = s.X.astype(int), s.Y.astype(int); g = (x*7 + y*13 + (x//3)*(y//2)*5) % 23 == 0
        s.fill(g & (s.m == s.mats.index('shell')) & (s.l == s.f['base']), 'grain', 0)
    def image(s, scale):
        pal, off = [], []
        for k in s.mats: off.append(len(pal)); pal += s.f[k]
        off = np.array(off); n = np.array([len(s.f[k]) for k in s.mats])
        idx = off[s.m] + np.clip(s.l, 0, n[s.m] - 1) + 1       # 0 = transparent
        idx[~s.alpha] = 0
        used = np.unique(idx[idx > 0]); lut = np.zeros(len(pal) + 1, int); lut[used] = np.arange(len(used)) + 1
        im = Image.fromarray(np.kron(lut[idx], np.ones((scale, scale), int)).astype(np.uint8), 'P')
        im.putpalette(sum(([*pal[u-1]] for u in used), [255, 0, 255])); im.info['transparency'] = 0
        im.ncol = len(used) + 1
        return im

# ------------------------------------------------------------------ parts
def shell(a, d, rim=1.0):
    """a body part: dark outline, lit rounded edge, seam groove, flat face"""
    base = a.f['base']; k = rim
    a.fill(d <= 0, 'shell', base)
    a.bevel(d, [(0, 2*k, 4.4), (2*k, 5*k, 3.0), (5*k, 9*k, 1.9), (9*k, 14*k, 1.0)])
    a.add((d <= 0) & (d > -1.0), -1)
def groove(a, d, at, w=1):
    m = (d <= -at) & (d > -at - w); a.add(m, -2)
    m2 = (d <= -at - w) & (d > -at - 2*w); a.add(m2 & (a.lit(d) < -0.2), 1)
def shadow(a, d, dx, dy, steps):
    for r in steps:
        s = np.roll(np.roll(d, dy, 0), dx, 1)
        if a.wide: s[:dy], s[:, :dx] = 99, 99                    # (else what leaves on one side comes in on the other)
        a.add((s <= r) & (a.m == a.mats.index('desk')), -1)
def well(a, d, w):
    """something sunk into the shell: shaded upper left lip, lit lower right lip"""
    m = (d > 0) & (d <= w); a.add(m, np.where(a.lit(d) > 0, -1, 2))
def bezel(a, d, screens, gl):
    """glossy black plate with a recessed picture"""
    well(a, d, gl); a.fill(d <= 0, 'glass', 1)
    t = a.lit(d); a.fill((d <= 0) & (d > -gl) & (t > 0.25), 'glass', 0)
    a.fill((d <= 0) & (d > -gl) & (t < -0.25), 'glass', 3)
    # one hard reflection across the plate
    u = a.X * 0.8 + a.Y
    for lo, hi in a.gloss: a.fill((d <= -gl) & (u > lo) & (u < hi), 'glass', 2)
    for (x, y, w, h) in screens:
        s = a.rr(x, y, w, h)
        a.fill((s <= 2*gl) & (d <= 0), 'glass', 0)
        a.fill((s <= 2*gl) & (s > gl) & (d <= -gl) & (a.lit(s) < 0), 'glass', 3)
def holes(a, cx, cy, rad, pitch, r):
    n = int(rad / pitch) + 1; ph = max(int(pitch * 0.87 + .5), 1)
    for j in range(-n, n+1):
        for i in range(-n, n+1):
            x, y = cx + i*pitch + (pitch//2 if j & 1 else 0), cy + j*ph
            if math.hypot(x-cx, y-cy) > rad: continue
            hole(a, x, y, r)
def hole(a, x, y, r):
    d = a.disc(x, y, r); m = (d > 0) & (d <= 1.1)
    a.add(m, np.where(a.lit(d) > 0.2, -1, np.where(a.lit(d) < -0.2, 2, 0)))
    a.fill(d <= 0, 'hole', 0); a.fill((d <= 0) & (d > -1.2) & (a.lit(d) < -0.5), 'hole', 1)
def slots(a, x, y, n, pitch, w, h):
    for i in range(n):
        d = a.rr(x + i*pitch, y, w, h, w/2); a.add((d > 0) & (d <= 1) & (a.X > x + i*pitch + w), 2)
        a.fill(d <= 0, 'hole', 0)
def screw(a, x, y, r):
    d = a.disc(x, y, r+1.6); a.add((d <= 0), np.where(a.lit(d) > 0, -2, 1)); d = a.disc(x, y, r)
    a.fill(d <= 0, 'metal', 1); a.fill((d <= 0) & (a.lit(d) > 0.35) & (d > -1.6), 'metal', 2)
    if r >= 4:
        for ang in (90, 210, 330):
            c, s = math.cos(math.radians(ang)), math.sin(math.radians(ang))
            t = (a.X-x)*c + (a.Y-y)*s; v = np.abs(-(a.X-x)*s + (a.Y-y)*c)
            a.fill((t > -0.6) & (t < r-1.6) & (v < 0.95), 'metal', 0)
    else: a.fill(a.disc(x, y, 1.0) <= 0, 'metal', 0)
def foot(a, x, y, w, h, r):
    d = a.rr(x, y, w, h, r); well(a, d, 1.5); a.fill(d <= 0, 'glass', 2)
    t = a.lit(d); a.fill((d <= 0) & (d > -2) & (t > 0.3), 'glass', 4); a.fill((d <= 0) & (d > -2) & (t < -0.3), 'glass', 0)
def barrel(a, x, y, w, h, vert, cuts):
    """hinge cylinder: bands across its axis"""
    prof = [1, 3, 5, 6, 5, 4, 4, 3, 3, 2, 2, 1, 1, 0]
    ax, lo, ln = (a.X, x, w) if vert else (a.Y, y, h)
    p = np.clip(((ax - lo) / ln * len(prof)).astype(int), 0, len(prof)-1)
    d = a.rr(x, y, w, h, 3); a.fill(d <= 0, 'hinge', np.array(prof)[p])
    al, s0, s1 = (a.Y, y, y+h) if vert else (a.X, x, x+w)
    for c in [s0] + list(cuts) + [s1]:
        a.fill((d <= 0) & (np.abs(al - c) < 1.5), 'hinge', 0)
        a.add((d <= 0) & (al - c >= 1.5) & (al - c < 3.5), 1)
def led(a, x, y, w, h, on):
    d = a.rr(x, y, w, h, min(w, h)/2); well(a, d, 1)
    a.fill(d <= 0, 'led' if on else 'amber', 1 if on else 0)
    a.fill((d <= -1) & (a.X < x + w*0.6) & (a.Y < y + h*0.6), 'led' if on else 'amber', 2 if on else 1)
# ------------------------------------------------------------------ symbols, print
FLOPPY_S = """
###########.
##.....#####
##.....##.##
##.....##.##
##.....#####
############
############
##........##
##.######.##
##........##
############""".split()
FOLDER_S = """
.####.......
######......
############
#####..#####
####....####
###......###
#####..#####
#####..#####
############
############
.##########.""".split()
def big(kind):
    g = [['.']*22 for _ in range(22)]
    def box(x, y, w, h, c='#'):
        for j in range(y, y+h):
            for i in range(x, x+w): g[j][i] = c
    if kind == 'save':
        box(1, 1, 20, 20); g[1][20] = g[1][19] = g[2][20] = '.'
        box(5, 1, 11, 7, '.'); box(12, 2, 3, 5)
        box(4, 11, 14, 8, '.'); box(6, 13, 10, 2); box(6, 16, 10, 2)
    else:
        box(1, 2, 8, 3); box(0, 3, 10, 3); box(0, 5, 22, 15); g[5][21] = g[19][0] = g[19][21] = '.'
        for j in range(5): box(10-j, 7+j, 2+2*j, 1, '.')         # arrow cut out: "take it out"
        box(9, 12, 4, 5, '.')
    return [''.join(r) for r in g]
FONT_S = {'S': '.### #... .##. ...# ###.', 'A': '.##. #..# #### #..# #..#', 'V': '#..# #..# #..# .##. .##.',
          'E': '#### #... ###. #... ####', 'L': '#... #... #... #... ####', 'O': '.##. #..# #..# #..# .##.',
          'D': '###. #..# #..# #..# ###.'}
FONT_B = {'S': '.#####. ##...## ##..... .#####. .....## ##...## .#####.', 'A': '..###.. .##.##. ##...## ##...## ####### ##...## ##...##',
          'V': '##...## ##...## ##...## ##...## .##.##. ..###.. ...#...', 'E': '####### ##..... ##..... #####.. ##..... ##..... #######',
          'L': '##..... ##..... ##..... ##..... ##..... ##..... #######', 'O': '.#####. ##...## ##...## ##...## ##...## ##...## .#####.',
          'D': '######. ##...## ##...## ##...## ##...## ##...## ######.'}
def text(a, s, cx, y, font, mat, lvl, gap):
    gl = [font[c].split() for c in s]; w = sum(len(g[0]) for g in gl) + gap*(len(gl)-1); x = cx - w//2
    for g in gl: a.glyph(g, x, y, mat, lvl); x += len(g[0]) + gap

def button(a, x, y, w, h, kind, state, u):
    """u = detail unit: 1 on the 2x grid, 2 on the 1x grid. x,y,w,h = the whole sprite, socket included"""
    r = h * 0.36; d = a.rr(x, y, w, h, r)
    a.fill(d <= 0, 'key', 0)                                     # socket
    a.fill((d <= 0) & (d > -1) & (a.lit(d) < -0.3), 'key', 3)
    drop = u if state == 'pressed' else 0                        # travel
    k = a.rr(x + u, y + u + drop, w - 2*u, h - 3*u, r - u)
    skirt = a.rr(x + u, y + 2*u, w - 2*u, h - 3*u, r - u)
    if not drop: a.fill(skirt <= 0, 'key', 1)
    face = 2 if state == 'pressed' else 3
    a.fill(k <= 0, 'key', face); t = a.lit(k)
    if state == 'pressed':
        a.fill((k <= 0) & (k > -u) & (t > 0.2), 'key', 1)
    else:
        a.fill((k <= 0) & (k > -2*u) & (t > 0.3), 'key', 4)
        a.fill((k <= 0) & (k > -u) & (t > 0.3), 'key', 5)
        a.fill((k <= 0) & (k > -u) & (t < -0.3), 'key', 2)
    if state != 'idle':                                          # light ring in the socket
        ring = (d <= 0) & (k > 0) & ((skirt > 0) | (state == 'pressed'))
        a.fill(ring, 'glow', 2 if state == 'hover' else 1)
    g = (FLOPPY_S if kind == 'save' else FOLDER_S) if u == 1 else big(kind)
    gx, gy = x + (w - len(g[0]))//2, y + u + drop + (h - 3*u - len(g))//2
    light = a.f['ink'][0][0] > 128
    if state == 'idle': a.glyph(g, gx, gy, 'ink', 0)
    elif state == 'hover': a.glyph(g, gx, gy, 'glow', 2 if light else 1)
    else: a.glyph(g, gx, gy, 'glow', 2 if light else 0)

# ------------------------------------------------------------------ layouts (picture coordinates, art pixels)
# ds_side_wide: for 16:9 TVs, drawn 1x by 4/3, so 360 rows of 4:3 pixels there (`rows`). All others are squeezed to 3/4 by the program.
W, H = 256, 192
LAYOUTS = {   # id = the screen_layout number in source/FrontEnd.h
 'ds_stacked':     dict(id=0, scale=1, top=(224, 48),  bottom=(224, 240), save=(96, 304), load=(544, 304), free=[(96, 376), (544, 376)]),
 'ds_stacked_gap': dict(id=1, scale=1, top=(224, 32),  bottom=(224, 256), save=(96, 322), load=(544, 322), free=[(96, 388), (544, 388)]),
 'ds_side':        dict(id=2, scale=1, top=(96, 144),  bottom=(352, 144), wall=48, save=(254, 362), load=(386, 362), free=[(168, 362), (472, 362)]),
 'ds_side_wide':   dict(id=2, scale=1, rows=360, top=(96, 84), bottom=(352, 84), btn=(44, 42), save=(36, 164), load=(624, 164), free=[(36, 230), (624, 230)]),
 'ds_top':         dict(id=5, scale=2, top=(48, 24),   bottom=None,       btn=(22, 21), save=(18, 92), load=(312, 92), free=[(18, 130), (312, 130), (18, 168), (312, 168)]),
 'ds_bottom':      dict(id=6, scale=2, top=None,       bottom=(48, 24),   btn=(22, 21), save=(18, 78), load=(312, 78), free=[(18, 116), (312, 116), (18, 154), (312, 154)]),
 'gba':            dict(id=-1, scale=2, gba=(56, 40),                     save=(19, 78), load=(307, 78), free=[(19, 114), (19, 150)]),
}
BTN = {1: (64, 44), 2: (26, 21)}

def btn(L): return L.get('btn', BTN[L['scale']])
def label(a, name, L, x, y):
    w, h = btn(L); sc = L['scale']
    text(a, name.upper(), x + w//2, y + h + (3 if sc == 2 else 7), FONT_S if sc == 2 else FONT_B, 'print', 0, 1 if sc == 2 else 2)
def draw_side(a, L):
    """one-piece wide handheld, 1x grid: equal side and top walls (wall = shell outside the glass), deeper strip below"""
    x, y = L['top']; t = L['wall']; m = 16; a.gloss = [(480, 504), (512, 520)]
    d = a.rr(x-m-t, y-m-t, 512 + 2*(m+t), 440 - (y-m-t), (t, t, t+22, t+22))
    shadow(a, d, 5, 8, [14, 7, 1]); shell(a, d, 1.3); groove(a, d, 14)
    pic = [(x, y, 512, 192)]; p = a.rr(x-m, y-m, 512 + 2*m, 192 + 2*m, 14); bezel(a, p, pic, 2)
    a.fill((np.abs(a.X - 352) < 1) & (a.Y < y) & (p <= -2) & (a.rr(*pic[0]) > 4), 'glass', 0)   # joint of the two panels
    for s in (-1, 1):
        holes(a, 352 + s*228, 388, 24, 11, 2.6); screw(a, 352 + s*(272 + t//2 - 9), y - m - t//2 + 9, 5)
    led(a, 345, 381, 14, 6, True)

def draw_side_wide(a, L):
    """the one-piece handheld for 16:9, 1x grid: thin walls above and below, the buttons beside the glass"""
    x, y = L['top']; m = 10; e = 38; a.gloss = [(480, 504), (512, 520)]
    d = a.rr(8, y-m-e, 688, 192 + 2*(m+e), (48, 48, 60, 60))
    shadow(a, d, 5, 8, [14, 7, 1]); shell(a, d, 1.3); groove(a, d, 14)
    pic = [(x, y, 512, 192)]; p = a.rr(x-m, y-m, 512 + 2*m, 192 + 2*m, 10); bezel(a, p, pic, 2)
    a.fill((np.abs(a.X - 352) < 1) & (a.Y < y) & (p <= -2) & (a.rr(*pic[0]) > 4), 'glass', 0)
    for s in (-1, 1):
        holes(a, 352 + s*294, 118, 22, 11, 2.6); screw(a, 352 + s*294, 262, 5)
    led(a, 345, y + 192 + m + 12, 14, 6, True)

def draw_half(a, L):
    """close-up of one clamshell half, 2x grid: Top = lid with the hinge below, Bottom = base with the hinge above"""
    top = bool(L['top']); x, y = L['top'] or L['bottom']; a.gloss = [(300, 314), (319, 323)] if top else [(250, 264), (269, 273)]
    e = EDGE // 2                                                # the hinge side runs off the picture
    if top: d, o = a.rr(5, e, 342, 227 - e, (26, 26, 5, 5)), a.rr(5, 229, 342, 60, 5)
    else:   d, o = a.rr(5, 13, 342, 227 - e, (5, 5, 26, 26)), a.rr(5, -49, 342, 60, 5)
    shadow(a, np.minimum(d, o), 2, 4, [6, 3, 0])
    for q in (o, d): shell(a, q, 0.7); groove(a, q, 5)
    bezel(a, a.rr(x-5, y-5, W+10, H+10, 5), [(x, y, W, H)], 1)
    hy = 223 if top else 1
    barrel(a, 18, hy, 316, 15, False, [44, 308])
    ly = hy + 3 if top else 25                                   # Bottom: on the base, the hinge may be cut off
    led(a, 314, ly, 7, 4, True); led(a, 323, ly, 4, 4, False)
    if top:
        for cx in (29, 323):                                     # speaker: 2x2 holes with a lit lower right
            for j in range(-2, 3):
                for i in range(-2, 3):
                    if abs(i) + abs(j) > 3: continue
                    q = a.rr(cx - 1 + i*5, 58 + j*5, 2, 2); a.add((q > 0) & (q <= 1) & (a.lit(q) < -0.3), 1); a.fill(q <= 0, 'hole', 0)
    for sx in (29, 323): screw(a, sx, 208, 3)

def draw_ds(a, L):
    lay = L['id']; 
    def halves(lid, base, vert):
        dl, db = a.rr(*lid[0], lid[1]), a.rr(*base[0], base[1])
        shadow(a, np.minimum(dl, db), 5, 8, [14, 7, 1])
        return dl, db
    R, q = 34, 8                                                 # outer / hinge-side corner radii
    if lay in (0, 1):
        cy = 240; x, w = 50, 604; gap = 2 if lay == 0 else 0
        y0, y1 = EDGE, CH-EDGE
        hb = 14 if lay == 0 else 20
        dl, db = halves(((x, y0, w, cy-gap-y0), (R, R, q, q)), ((x, cy+gap, w, y1-cy-gap), (q, q, R, R)), False)
    for d in (dl, db):
        shell(a, d)
        if lay == 0: groove(a, d, 8)                             # (gap: the rim is too thin for one)
    # plates and the pictures
    G = (16, 6)[lay]; a.gloss = [(L['top'][0] + 300, L['top'][0] + 324), (L['top'][0]+332, L['top'][0]+340)]
    ls = [(*L['top'], W, H)]; bs = [(*L['bottom'], W, H)]
    def plate(s, sq):
        x, y, w, h = s[0]; t, r, b, l = [0 if c in sq else (12, 3)[lay] if c in 'tb' else G for c in 'trbl']; rr = (10, 5)[lay]
        rad = (0 if 't' in sq or 'l' in sq else rr, 0 if 't' in sq or 'r' in sq else rr, 0 if 'b' in sq or 'r' in sq else rr, 0 if 'b' in sq or 'l' in sq else rr)
        return a.rr(x-l, y-t, w+l+r, h+t+b, rad)
    if ls: bezel(a, plate(ls, 'b' if lay == 0 else ''), ls, 2)
    if bs: bezel(a, plate(bs, 't' if lay == 0 else ''), bs, 2)
    # hinge
    if lay == 0:
        for bx, cut in ((66, 104), (514, 600)):
            barrel(a, bx, 226, 124, 28, False, [cut])
        for bx in (208, 480): a.fill((a.X >= bx) & (a.X < bx+16) & (np.abs(a.Y-240) < 1), 'glass', 0)
    elif lay == 1: barrel(a, 66, 226, 572, 28, False, [122, 582]); mic = (352, 240)
    if lay == 1:
        a.fill(a.disc(*mic, 2.6) <= 0, 'hinge', 0)
        led(a, 596, mic[1]-3, 14, 6, True); led(a, 614, mic[1]-3, 8, 6, False)
    # speaker, screws, feet
    if lay in (0, 1):
        cy = L['top'][1] + (92 if lay == 0 else 96)
        for cx in (128, 576): holes(a, cx, cy, 33, 11, 2.6)
        yb = L['bottom'][1] + (204 if lay == 0 else 188)
        for sx in (84, 620): screw(a, sx, 428, 5)
        if lay == 0:
            for fx in (106, 566): foot(a, fx, EDGE + 10, 32, 9, 4)
            led(a, 596, 268, 14, 6, True); led(a, 614, 268, 8, 6, False)
    return a

def draw_gba(a, L):
    x, y = L['gba']; a.gloss = [(238, 252), (257, 261)]
    d = a.rr(5, EDGE//2, 342, (CH - 2*EDGE)//2, (44, 44, 62, 62))
    shadow(a, d, 2, 4, [6, 3, 0])
    cart = a.rr(116, -8, 120, 30, 3); a.fill(cart <= 0, 'glass', 2); a.fill((cart <= 0) & (a.X.astype(int) % 6 < 2), 'glass', 1)
    shell(a, d, 0.7); groove(a, d, 8)
    e1, e2 = a.rr(x-9, y-11, 258, 190, (12, 12, 0, 0)), a.disc(x+120, 212.5-950, 950); k = 9   # straight sides, curved chin
    p = np.where(a.Y < y + 100, e1, np.hypot(np.maximum(e1+k, 0), np.maximum(e2+k, 0)) - k + np.minimum(np.maximum(e1, e2)+k, 0)); bezel(a, p, [(x, y, 240, 160)], 1)
    led(a, x + 116, y + 165, 8, 4, True)
    for i, n in enumerate((14, 20, 24, 24, 20, 14)): slots(a, 308 + 4*i, 143 - n//2, 1, 4, 2, n)
    for sx in (74, 278): screw(a, sx, 213, 3)
    for i in range(9): # grip ribs under the lens
        r = a.rr(142 + i*8, 214, 4, 5, 2); a.add(r <= 0, np.where(a.X < 144 + i*8, 1, -1))

def draw(layout, finish, L=None):
    L = L or LAYOUTS[layout]; sc = L['scale']; a = Art(CW//sc, L.get('rows', CH)//sc, FINISHES[finish])
    a.wide = 'rows' in L
    dict(gba=draw_gba, ds_side=draw_side, ds_side_wide=draw_side_wide, ds_top=draw_half, ds_bottom=draw_half).get(layout, draw_ds)(a, L); a.grain()
    w, h = btn(L); spr = {}
    for kind in ('save', 'load'):
        x, y = L[kind]; label(a, kind, L, x, y); keep = a.m.copy(), a.l.copy()
        for st in ('none', 'pressed', 'hover', 'idle'):          # none: the bare shell, for a button that is not there
            a.m, a.l = keep[0].copy(), keep[1].copy()
            if st != 'none': button(a, x, y, w, h, kind, st, 1 if sc == 2 else 2)
            b = Art(w, h, a.f); b.m, b.l = a.m[y:y+h, x:x+w].copy(), a.l[y:y+h, x:x+w].copy(); spr[kind, st] = b.image(sc)
    rects = game_rects(L)
    for r in rects.values(): a.alpha[(a.rr(*r)) <= 0] = False
    return a.image(sc), spr
def game_rects(L):
    r = {}
    if L.get('gba'): r['game'] = (*L['gba'], 240, 160)
    if L.get('top'): r['top'] = (*L['top'], W, H)
    if L.get('bottom'): r['bottom'] = (*L['bottom'], W, H)
    return r

def write(layout, finish):
    im, spr = draw(layout, finish); L = LAYOUTS[layout]; s = L['scale']; n = f'{layout}_{finish}'
    im.save(f'{HERE}/{n}.png', transparency=0, optimize=True); w, h = btn(L)
    R = lambda t: dict(x=t[0]*s - PAD, y=t[1]*s, w=t[2]*s, h=t[3]*s)
    js = dict(image=n + '.png', finish=finish, layout=L['id'], scale=s, picture=[CW, CH], canvas_x=PAD, colours=im.ncol,
              note='rectangles are in 640x480 canvas coordinates; picture x = canvas x + canvas_x',
              game={k: R(v) for k, v in game_rects(L).items()}, buttons=[], free_slots=[R((*f, w, h)) for f in L['free']])
    for kind in ('save', 'load'):
        sp = {}
        for st in ('idle', 'hover', 'pressed'):
            sp[st] = f'btn_{kind}_{st}_{n}.png'; spr[kind, st].save(f'{HERE}/{sp[st]}', optimize=True)
        js['buttons'].append(dict(action=kind + '_state', rect=R((*L[kind], w, h)), sprites=sp))
    json.dump(js, open(f'{HERE}/{n}.json', 'w'), indent=1); print(n, im.ncol, 'colours', os.path.getsize(f'{HERE}/{n}.png'), 'bytes')

def main():
    if len(sys.argv) < 2: sys.exit(__doc__)
    for f in FINISHES:
        for l in LAYOUTS: write(l, f)
if __name__ == '__main__': main()
