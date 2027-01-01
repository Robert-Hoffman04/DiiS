#!/usr/bin/env python3
"""remote.py <folder>: the PC side. Takes one connection; commands are lines written to <folder>/cmd (a FIFO):
   up down left right a b x y plus home | shot NAME (-> NAME.png) | sum PATH | stop.  Log: <folder>/log.txt"""
import os, socket, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)) + '/..')
import wire
from PIL import Image
OUT = os.path.abspath(sys.argv[1]); os.makedirs(OUT, exist_ok=True)
BTN = dict(a=1, b=2, x=4, y=8, l=16, r=32, plus=64, minus=128, home=256, up=512, down=1024, left=2048, right=4096)   # GuiBtn, gui.h
log = open(OUT + '/log.txt', 'w', buffering=1)
def say(s): log.write(time.strftime('%H:%M:%S ') + s + '\n')
fifo = OUT + '/cmd'
if not os.path.exists(fifo): os.mkfifo(fifo)
srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); srv.bind(('0.0.0.0', 4300)); srv.listen(1)
say('listening'); srv.settimeout(150); conn, addr = srv.accept(); say('connected %s' % addr[0]); conn.settimeout(None)
def commands():
    while True:
        for line in open(fifo):
            w = line.split()
            if not w: continue
            if w[0] == 'stop': os._exit(0)
            c = 'press %d' % BTN[w[0]] if w[0] in BTN else line.strip()
            conn.sendall(wire.encode(wire.PKT_CTRL, c.encode())); say('-> ' + line.strip())
threading.Thread(target=commands, daemon=True).start()
def save(name, w, h, d):
    y0, u, y1, v = d[0::4], d[1::4], d[2::4], d[3::4]
    y = bytearray(w * h); y[0::2] = y0; y[1::2] = y1
    half = lambda c: Image.frombytes('L', (w // 2, h), bytes(c)).resize((w, h), Image.NEAREST)
    yy = Image.frombytes('L', (w, h), bytes(y)).point(lambda p: max(0, min(255, round((p - 16) * 255 / 219))))
    cb, cr = (half(c).point(lambda p: max(0, min(255, round((p - 128) * 255 / 224 + 128)))) for c in (u, v))
    Image.merge('YCbCr', (yy, cb, cr)).convert('RGB').save('%s/%s.png' % (OUT, name))
dec = wire.Decoder(); shot = None
while True:
    d = conn.recv(65536)
    if not d: say('closed'); break
    for t, p in dec.feed(d):
        if t == 8 and shot:
            shot[3] += p
            if len(shot[3]) >= shot[1] * shot[2] * 2: save(shot[0], shot[1], shot[2], bytes(shot[3])); say('saved ' + shot[0]); shot = None
        elif t == wire.PKT_CTRL and p.startswith(b'shot '):
            _, n, w, h = p.decode().split(); shot = [n, int(w), int(h), bytearray()]
        else: say(p.decode('utf-8', 'replace'))
