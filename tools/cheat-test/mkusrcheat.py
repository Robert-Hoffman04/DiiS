#!/usr/bin/env python3
"""Writes a usrcheat.dat ("R4 CheatCode") from Python data, for tests: no cheat database is kept in this repo.

games: [(game code, crc32, title, [entry..])]; entry: ("folder", name, note, one_only, [cheat..]) or
cheat: (name, note, [code words]). encoding: utf8, gbk, big5, sjis or None (older files: no marker)."""
import struct

MARK = {"utf8": b"\x55\x73\x41\x59", "gbk": b"\xD5\x53\x41\x59", "big5": b"\xF5\x53\x41\x59", "sjis": b"\x75\x53\x41\x59", None: bytes(4)}
CODEC = {"utf8": "utf-8", "gbk": "gbk", "big5": "big5", "sjis": "shift_jis", None: "gbk"}


def pad(b):
    return b + bytes(-len(b) % 4)


def part(title, entries, enc):
    t = lambda s: s.encode(CODEC[enc]) + b"\0"
    n, body = 0, b""

    def cheat(c):
        data = pad(t(c[0]) + t(c[1])) + struct.pack("<I", len(c[2])) + b"".join(struct.pack("<I", w) for w in c[2])
        return struct.pack("<I", len(data) // 4) + data
    for e in entries:
        n += 1
        if e[0] == "folder":
            body += struct.pack("<I", (0x11 if e[3] else 0x10) << 24 | len(e[4])) + pad(t(e[1]) + t(e[2]))
            for c in e[4]:
                n += 1
                body += cheat(c)
        else:
            body += cheat(e)
    return pad(t(title)) + struct.pack("<I", n | 0xF0000000) + struct.pack("<8I", 0, 1, 0, 0, 0, 0, 0, 0) + body


def build(games, enc="utf8"):
    head = (b"R4 CheatCode" + struct.pack("<I", 0x100) + b"test").ljust(0x4C, b"\0") + MARK[enc] + b"\1"
    parts = [part(g[2], g[3], enc) for g in games]
    at, index = 0x100 + 16 * (len(games) + 1), b""
    for g, p in zip(games, parts):
        index += g[0] + struct.pack("<III", g[1], at, 0)
        at += len(p)
    return head.ljust(0x100, b"\0") + index + bytes(16) + b"".join(parts)
