#!/usr/bin/env python3
"""Tests of source/cheat_ar.cpp and source/library/lib_cheats.cpp; run by build.sh. The code types are checked against
a second interpreter, written here from GBATEK's list in another way (byte memory, a real stack of conditions)."""
import os, random, shutil, struct, subprocess, sys, zlib
import mkusrcheat

OUT = sys.argv[1]
HOST = os.path.join(OUT, "host")
M = 0xFFFFFFFF
BASE, SIZE, CODE = 0x02000000, 4096, 0x0E000000
fails = 0


def check(name, ok, info=""):
    global fails
    if not ok:
        fails += 1
        print("FAIL", name, info)


# --- the reference interpreter -------------------------------------------------------------------
START = bytes((i * 7 ^ i >> 5) & 255 for i in range(SIZE))


class Ref:
    def __init__(self, words):
        self.code = bytearray(b"".join(struct.pack("<I", w) for w in words))
        self.mem = bytearray(START)
        self.count = 0

    def where(self, a):
        if BASE <= a < BASE + SIZE: return self.mem, a - BASE
        if CODE <= a < CODE + len(self.code): return self.code, a - CODE
        return None, 0

    def load(self, a, n):
        a = (a & M) // n * n
        m, o = self.where(a)
        return int.from_bytes(m[o:o + n], "little") if m is not None else 0

    def store(self, a, v, n):
        a = (a & M) // n * n
        m, o = self.where(a)
        if m is not None: m[o:o + n] = (v & (1 << 8 * n) - 1).to_bytes(n, "little")

    def line(self, i):
        return struct.unpack_from("<II", self.code, i * 8)

    def copy(self, dst, src, n):
        k = 0
        while n - k >= 4:
            self.store(dst + k, self.load(src + k, 4), 4); k += 4
        while k < n:
            self.store(dst + k, self.load(src + k, 1), 1); k += 1

    def frame(self):
        off = dat = pc = 0
        stack = []                 # the conditions passed or failed, innermost last
        loop = None                # [first line, runs left]
        saved = []
        end = len(self.code) // 8
        steps = 0
        while pc < end:
            steps += 1
            if steps > 5000: return False       # (C4 and a write can make an endless loop)
            a, b = self.line(pc)
            pc += 1
            op, X = a >> 24, a & 0x0FFFFFFF
            live = not stack or stack[-1]
            if op in (0xC1, 0xC2): return False     # (these two only in lines a program rewrote)
            if op == 0xCF: return True
            if op == 0xC5:
                self.count += 1
                if live: stack.append(self.count & (b & 0xFFFF) == b >> 16)
            elif op == 0xD0:
                stack = stack[:-1]
            elif op in (0xD1, 0xD2):
                stack = list(saved)
                if loop and loop[1] > 0:
                    loop[1] -= 1
                    pc = loop[0]
                elif op == 0xD2:
                    off = dat = 0
                    stack = []
            elif op >> 4 == 0xE:
                n = min(b, (end - pc) * 8)
                if live: self.copy(X + off, CODE + pc * 8, n)
                pc += (n + 7) // 8
            elif not live:
                pass
            elif op >> 4 <= 2:
                self.store(X + off, b, (4, 2, 1)[op >> 4])
            elif op >> 4 <= 0xA:
                if X % 2: X = X - 1 + off
                if X & M == 0: X = off
                t = op >> 4
                if t <= 6: left, right = b, self.load(X, 4)
                else: left, right = b & 0xFFFF, self.load(X, 2) & ~(b >> 16) & 0xFFFF
                stack.append({0: left != right, 1: left > right, 2: left < right, 3: left == right}[(t - 2) % 4])
            elif op >> 4 == 0xB: off = self.load(X + off, 4)
            elif op == 0xC0: loop, saved = [pc, b], list(stack)
            elif op == 0xC4: off = CODE + (pc - 1) * 8
            elif op == 0xC6: self.store(b, off, 4)
            elif op == 0xD3: off = b
            elif op == 0xD4:
                n, s = b & 255, dat - (dat >> 31 << 32)
                dat = [dat + b, dat | b, dat & b, dat ^ b, dat << n, dat >> n, (dat | dat << 32) >> n % 32, s >> n, dat * b, dat][min(a & 255, 9)] & M
            elif op == 0xD5: dat = b
            elif op in (0xD6, 0xD7, 0xD8):
                n = 4 >> op - 0xD6
                self.store(b + off, dat, n); off = off + n & M
            elif op in (0xD9, 0xDA, 0xDB): dat = self.load(b + off, 4 >> op - 0xD9)
            elif op == 0xDC: off = off + b & M
            elif op >> 4 == 0xF:
                if b > 4000000: return False    # (a rewritten length)
                self.copy(X, off, b)
        return True


def words(text):
    return [int(w, 16) for w in text.split()]


def host_ar(progs):
    inp = "\n".join("%d %d %s" % (f, len(w), " ".join("%x" % x for x in w)) for f, w in progs) + "\n"
    r = subprocess.run([HOST, "ar"], input=inp, capture_output=True, text=True, timeout=600)
    check("host exit", r.returncode == 0, r.stderr[-2000:])
    out = []
    for l in r.stdout.splitlines():
        p = l.split()
        out.append((int(p[0]), bytes.fromhex(p[1]), [int(x, 16) for x in p[2:]]))
    return out


def rom_ram(i):
    return (i * 7 ^ i >> 5) & 255


# Every code type once with the bytes GBATEK says it leaves: neither interpreter decides alone. {offset: bytes}
W = lambda *b: bytes(b)
DIRECTED = [
    ("0 word", "02000010 11223344", {0x10: W(0x44, 0x33, 0x22, 0x11)}),
    ("1 half", "12000010 0000AABB", {0x10: W(0xBB, 0xAA), 0x12: W(rom_ram(0x12))}),
    ("2 byte", "22000011 000000EE", {0x11: W(0xEE), 0x10: W(rom_ram(0x10))}),
    ("3 >", "02000000 00000005 32000000 00000006 22000020 1 D0000000 0 32000000 00000005 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("3 unsigned", "02000000 00000005 32000000 FFFFFFFF 22000020 1", {0x20: W(1)}),
    ("4 <", "02000000 00000005 42000000 00000004 22000020 1 D0000000 0 42000000 00000005 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("5 =", "02000000 00000005 52000000 00000005 22000020 1 D0000000 0 52000000 00000006 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("6 <>", "02000000 00000005 62000000 00000006 22000020 1 D0000000 0 62000000 00000005 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("7 mask >", "12000002 F010 72000002 FF000011 22000020 1 D0000000 0 72000002 00000011 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("8 mask <", "12000002 F010 82000002 00FF1000 22000020 1 D0000000 0 82000002 FF000010 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("9 mask =", "12000002 F010 92000002 FF000010 22000020 1 D0000000 0 92000002 00000010 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("A mask <>", "12000002 F010 A2000002 00000010 22000020 1 D0000000 0 A2000002 FF000010 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("if address 0: offset", "02000040 7 D3000000 02000040 50000000 7 20000001 9", {0x41: W(9)}),
    ("if odd address: + offset", "02000040 7 D3000000 40 52000001 7 D3000000 0 22000050 9", {0x50: W(9)}),
    ("B pointer", "02000040 02000080 B2000040 0 00000004 AABBCCDD", {0x84: W(0xDD, 0xCC, 0xBB, 0xAA)}),
    ("C0 D1 runs Y+1 times", "02000000 0 C0000000 3 D9000000 02000000 D4000000 2 D6000000 02000000 DC000000 FFFFFFFC D1000000 0", {0: W(8, 0, 0, 0)}),
    ("C0 D2 flushes", "D5000000 5 C0000000 2 D8000000 02000020 D2000000 0 D8000000 02000030", {0x20: W(5, 5, 5), 0x23: W(rom_ram(0x23)), 0x30: W(0)}),
    ("NEXT restores the conditions", "02000000 0 C0000000 1 52000000 1 D8000000 02000010 D1000000 0 22000020 1", {0x20: W(1), 0x10: W(rom_ram(0x10))}),
    ("C4 own address", "C4000000 0 D9000000 4 D4000000 1 D6000000 4 D3000000 0 D6000000 02000010", {0x10: W(1, 0, 0, 0)}),
    ("C5 counter", "C5000000 00010001 22000020 1 D0000000 0 C5000000 00010001 22000021 1", {0x20: W(1), 0x21: W(rom_ram(0x21))}),
    ("C6 store offset", "D3000000 12345678 C6000000 02000010", {0x10: W(0x78, 0x56, 0x34, 0x12)}),
    ("nested if", "02000000 5 52000000 5 52000000 6 22000020 1 D0000000 0 22000021 1", {0x20: W(rom_ram(0x20)), 0x21: W(1)}),
    ("D4 D5 D6", "D5000000 10 D4000000 FFFFFFFF D6000000 02000010 D6000000 02000010", {0x10: W(15, 0, 0, 0, 15, 0, 0, 0)}),
    ("D7 D8", "D5000000 1234 D7000000 02000010 D8000000 02000010", {0x10: W(0x34, 0x12, 0x34, rom_ram(0x13))}),
    ("D9 DA DB", "02000000 11223344 D9000000 02000000 D6000000 02000010 DA000000 01FFFFFE D6000000 02000010 DB000000 01FFFFF9 D6000000 02000010",
     {0x10: W(0x44, 0x33, 0x22, 0x11, 0x22, 0x11, 0, 0, 0x33, 0, 0, 0)}),
    ("DC D3", "D3000000 10 DC000000 4 02000000 1", {0x14: W(1, 0, 0, 0)}),
    ("E data, order and odd length", "E2000010 0000000A 44332211 88776655 0000AA99 00000000 22000020 1", {0x10: W(0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, rom_ram(0x1A)), 0x20: W(1)}),
    ("E skipped with its data", "02000000 0 52000000 1 E2000010 00000009 22000020 1 D0000000 0 D0000000 0 22000021 1", {0x20: W(rom_ram(0x20)), 0x21: W(1), 0x10: W(rom_ram(0x10))}),
    ("F copy", "02000000 44332211 02000004 88776655 D3000000 02000000 F2000010 00000007", {0x10: W(0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, rom_ram(0x17))}),
    ("D4 or and xor", "D5000000 F0 D4000001 0F D4000002 3C D4000003 FF D6000000 02000010", {0x10: W(0xC3, 0, 0, 0)}),
    ("D4 shifts", "D5000000 80000001 D4000004 1 D4000005 1 D4000006 1 D4000007 1F D4000008 3 D6000000 02000010", {0x10: W(0xFD, 0xFF, 0xFF, 0xFF)}),
]
res = host_ar([(1, words(p)) for _, p, _ in DIRECTED])
for (name, p, want), (r, mem, code) in zip(DIRECTED, res):
    ref = Ref(words(p)); ref.frame()
    for o, b in want.items():
        check(name, r == 0 and mem[o:o + len(b)] == b, mem[o:o + len(b)].hex() + " want " + b.hex())
        check(name + " (reference)", bytes(ref.mem[o:o + len(b)]) == b)

# Codes that must stop
bad = ["C0000000 FFFFFFFF D1000000 0", "F2000000 FFFFFFFF", "C1000000 02000000", "C2000000 10 0 0", "E2000000 FFFFFFFF 1 2",
       "D1000000 0", "C0000000 5", "D0000000 0 D0000000 0", "C4000000 0 C0000000 5 D5000000 0 D8000000 0 D1000000 0", "E2000FFC 100 1 2"]
codes = [r for r, _, _ in host_ar([(2, words(p)) for p in bad])]
check("limits", codes == [1, 1, 2, 2, 0, 0, 0, 0, 0, 0], codes)

# Random programs, several frames each
rnd = random.Random(1)


def program():
    p, addr = [], lambda n=1: BASE + rnd.randrange(0, 256) // n * n
    small = lambda: rnd.choice([0, 1, 2, 4, 8, 0x10, 0x100, rnd.randrange(256), rnd.getrandbits(32)])
    for _ in range(rnd.randrange(2, 24)):
        t = rnd.choice("0 1 2 3 4 5 6 7 8 9 A B C0 C4 C5 C6 D0 D0 D1 D1 D2 D3 D4 D5 D6 D7 D8 D9 DA DB DC E F".split())
        rel = rnd.choice([0, 0, BASE]) + rnd.randrange(64)
        if t in "012": p += [int(t, 16) << 28 | addr(), rnd.getrandbits(32)]
        elif t in "3456": p += [int(t, 16) << 28 | rnd.choice([0, addr(), addr(4)]), rnd.choice([small(), 0x40000000, rnd.getrandbits(32)])]
        elif t in "789A": p += [int(t, 16) << 28 | rnd.choice([0, addr(), addr(2)]), rnd.choice([0, 0xFF00, 0xFFFF, rnd.getrandbits(16)]) << 16 | rnd.getrandbits(rnd.choice([4, 8, 16]))]
        elif t == "B": p += [0xB0000000 | addr(), 0]
        elif t == "C0": p += [0xC0000000, rnd.randrange(6)]
        elif t == "C5": p += [0xC5000000, rnd.choice([0x00010001, 0x00010003, 0x00000001, 0x00020003])]
        elif t == "C6": p += [0xC6000000, addr(4)]
        elif t == "D3": p += [0xD3000000, rnd.choice([0, addr(), rnd.randrange(64)])]
        elif t == "D4": p += [0xD4000000 | rnd.choice([0, 0, rnd.randrange(9)]), small()]
        elif t == "D5": p += [0xD5000000, rnd.getrandbits(32)]
        elif t == "DC": p += [0xDC000000, rnd.choice([4, 0xFFFFFFFC, rnd.randrange(32)])]
        elif t == "E":
            n = rnd.randrange(0, 20)
            p += [0xE0000000 | addr(), n] + [rnd.getrandbits(32) for _ in range((n + 7) // 8 * 2)]
        elif t == "F": p += [0xF0000000 | addr(), rnd.randrange(40)]
        elif t[0] == "D" and t in ("D6", "D7", "D8", "D9", "DA", "DB"): p += [int(t, 16) << 24, rel]
        else: p += [int(t, 16) << 24, 0]
    return p


N = int(sys.argv[2]) if len(sys.argv) > 2 else 5000
progs = [(rnd.randrange(1, 4), program()) for _ in range(N)]
changed = endless = 0
for (f, w), (r, mem, code) in zip(progs, host_ar(progs)):
    ref = Ref(w)
    if not all([ref.frame() for _ in range(f)]):
        endless += r == 1
        continue
    changed += ref.mem != START
    want = list(struct.unpack("<%dI" % len(w), ref.code))
    if r != 0 or mem != ref.mem or code != want:
        check("random", False, "frames %d result %d: %s" % (f, r, " ".join("%08X" % x for x in w)))
        if fails > 5: break
print("random programs: %d, %d changed memory, %d without an end" % (N, changed, endless))

# --- the lists -----------------------------------------------------------------------------------
root = os.path.join(OUT, "sd")
shutil.rmtree(root, ignore_errors=True)
os.makedirs(root + "/DiiS/games"); os.makedirs(root + "/_nds/TWiLightMenu/extras")
rom = root + "/game.nds"
head = bytearray(b"TESTGAME\0\0\0\0ABCE01".ljust(0x400, b"\0"))
open(rom, "wb").write(head)
crc = zlib.crc32(bytes(head[:512]))


def host_list(*args):
    r = subprocess.run([HOST, "list", root, rom] + list(args), capture_output=True, timeout=60)
    check("list exit", r.returncode == 0, r.stderr.decode()[-2000:])
    return r.stdout.decode("utf-8", "replace").splitlines()


def items(lines):
    out = []
    for l in lines:
        p = l.split("|")
        if len(p) == 5: out.append((int(p[0]), p[1], p[2], p[3], int(p[4])))
    return out


FOLDER, IN, ONE, ON, BAD = 1, 2, 4, 8, 16
C = lambda *w: "".join("%08X" % x for x in w)
game = [("Coins", "Always 99", [0x22000000, 99]),
        ("folder", "Speed", "Pick one", True, [("Fast", "", [0x12000000, 1]), ("Slow", "second\nline", [0x12000000, 2])]),
        ("folder", "Items", "", False, [("Bomb", "", [0xE2000000, 9, 1, 2, 3, 4]), ("Broken", "", [0xE2000000, 90, 1, 2]), ("Heading", "", [])]),
        ("Coins", "a second one of that name", [0x22000004, 1]),
        ("Native", "", [0xC2000000, 8, 0, 0])]
want = [(0, "Coins", "Always 99", C(0x22000000, 99), 0), (FOLDER | ONE, "Speed", "Pick one", "", 0), (IN, "Fast", "", C(0x12000000, 1), 0), (IN, "Slow", "second", "", 0),
        (FOLDER, "Items", "", "", 0), (IN, "Bomb", "", C(0xE2000000, 9, 1, 2, 3, 4), 0), (IN | BAD, "Broken", "", C(0xE2000000, 90, 1, 2), 0), (IN | BAD, "Heading", "", "", 0),
        (0, "Coins", "a second one of that name", C(0x22000004, 1), 0), (BAD, "Native", "", C(0xC2000000, 8, 0, 0), 0)]
want_l = [w for w in want if w[1] != "Slow"]       # (its note has a line break: not one line of host's output)
other = [("Other", "", [0x02000000, 1])]
dat = root + "/_nds/usrcheat.dat"
many = [(b"X%03d" % i, i, "Game %d" % i, other) for i in range(700)]      # an index of more than one block
for enc in ("utf8", "gbk", "big5", "sjis", None):
    for order in (0, 350, 700):                                          # this game's part first, in the middle, last
        g = many[:]; g.insert(order, (b"ABCE", crc, "Test game", game))
        open(dat, "wb").write(mkusrcheat.build(g, enc))
        got = items(host_list())
        check("usrcheat %s %d" % (enc, order), got == want_l, got)
lines = host_list()
check("id line", lines[1] == "game ABCE %08X dat=1 other=0" % crc, lines[1])

# Text encodings: UTF-8 stays, wide Latin letters become ASCII, the rest '?'
for enc, name, exp in (("utf8", "Pokémon 金", "Pokémon 金"), ("gbk", "ＡＢ　金 x", "AB ? x"), ("sjis", "Ａｂ１　金 x", "Ab1 ? x"), ("big5", "金 x", "? x")):
    open(dat, "wb").write(mkusrcheat.build([(b"ABCE", crc, "金", [(name, name, [1, 2])])], enc))
    got = items(host_list())
    check("encoding " + enc, len(got) == 1 and got[0][1:3] == (exp, exp), got)

# Another version of the game, no game, no database; the order of the places
open(dat, "wb").write(mkusrcheat.build([(b"ABCE", crc ^ 1, "v2", game)]))
check("other version", host_list()[1].endswith("dat=1 other=1"))
open(root + "/_nds/TWiLightMenu/extras/usrcheat.dat", "wb").write(mkusrcheat.build([(b"ABCE", crc, "t", other)]))
check("first place that has the game", [i[1] for i in items(host_list())] == ["Other"])
open(root + "/DiiS/usrcheat.dat", "wb").write(mkusrcheat.build([(b"ABCE", crc, "t", game)]))
check("DiiS first", items(host_list()) == want_l)

# Damaged files: cut off anywhere, random bytes. Nothing but "no crash" (address sanitizer) is asked.
good = open(root + "/DiiS/usrcheat.dat", "rb").read()
for k in range(300):
    b = bytearray(good[:rnd.randrange(len(good))] if k % 2 else good)
    for _ in range(rnd.randrange(8)):
        if len(b) > 0x120: b[rnd.randrange(0x100, len(b))] = rnd.randrange(256)
    open(root + "/DiiS/usrcheat.dat", "wb").write(b)
    host_list()
os.remove(root + "/_nds/TWiLightMenu/extras/usrcheat.dat")
open(root + "/DiiS/usrcheat.dat", "wb").write(good)

# On / off, kept
idx = {n: i for i, (_, n, *_r) in enumerate(want)}
l = host_list("+0", "+%d" % idx["Fast"], "+%d" % idx["Slow"], "+%d" % idx["Broken"], "+%d" % idx["Speed"])
check("switches", l[:5] == ["set +0: 1", "set +2: 1", "set +3: 1", "set +6: 0", "set +1: 0"] and l[5].endswith("kept=2"), l[:6])
gdir = root + "/DiiS/games/ABCE-0000 game/"
check("cheats_on.txt", [x[9:] for x in open(gdir + "cheats_on.txt").read().splitlines()[1:]] == ["Coins", "Speed / Slow"])
on = [i[1:3] for i in items(host_list()) if i[0] & ON]
check("read back", on == [("Coins", "Always 99")], on)                    # (and "Slow", see want_l)
open(root + "/DiiS/usrcheat.dat", "wb").write(mkusrcheat.build([(b"ABCE", crc, "t", [("New first", "", [1, 1])] + game)]))
check("kept when the database changes", [i[1:3] for i in items(host_list()) if i[0] & ON] == on)
host_list("off")
check("all off removes the file", not os.path.exists(gdir + "cheats_on.txt"))

# cheats.txt
os.remove(root + "/DiiS/usrcheat.dat"); os.remove(dat)
text = """\ufeff# my cheats
Infinite coins\r
Note: 99 of them
94000130 FCFF0000   ; Select
0208B37C 00000063
D200000000000000

[Speed] one
Fast
12000000 00000001 12000002 00000001
Note: first
Note: second
Slow
12000000 0000002
[]
; a comment
Decade Face Bad
02000000 0000000O
Nothing here
Last one
// comment
02000000 00000001"""
open(gdir + "cheats.txt", "w", encoding="utf-8", newline="").write(text)
exp = [(0, "Infinite coins", "99 of them", C(0x94000130, 0xFCFF0000, 0x0208B37C, 0x63, 0xD2000000, 0), 0),
       (FOLDER | ONE, "Speed", "", "", 0), (IN, "Fast", "first second", C(0x12000000, 1, 0x12000002, 1), 0), (IN | BAD, "Slow", "", "", 14),
       (BAD, "Decade Face Bad", "", "", 18), (BAD, "Nothing here", "", "", 0), (0, "Last one", "", C(0x02000000, 1), 0)]
got = items(host_list())
check("cheats.txt", got == exp, got)
open(root + "/DiiS/usrcheat.dat", "wb").write(mkusrcheat.build([(b"ABCE", crc, "t", other)]))
check("both sources", [i[1] for i in items(host_list())] == [e[1] for e in exp] + ["Other"])
for k in range(200):
    b = bytearray(text.encode())
    for _ in range(rnd.randrange(1, 30)): b[rnd.randrange(len(b))] = rnd.choice(b"\n[]0A \0;")
    open(gdir + "cheats.txt", "wb").write(b[:rnd.randrange(len(b))])
    host_list()
for t in (b"", b"\n", b"a", b"a\n" * 5000, b"[a]\n" * 3000):
    open(gdir + "cheats.txt", "wb").write(t); host_list()

print("FAILED: %d" % fails if fails else "all passed")
sys.exit(fails != 0)
