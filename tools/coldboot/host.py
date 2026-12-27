#!/usr/bin/env python3
"""host.py <run folder> <step> <last frame> <timeout s> <map file or -> [command ..]: the PC side of one run (run.sh).
Keeps what the emulator sends: harness.log, profile.log, crash_N.txt and the pictures as f<frame>.png, numbered like the
"fcrc" lines. Ends at <last frame>, on a crash, at the timeout, or when no frame arrives for 60 s (summary.json: "hang")."""
import argparse, json, os, selectors, socket, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'benchmark')); sys.path.insert(0, os.path.join(HERE, '..', 'harness-control'))
import capture, wire
from symbolicate import Symbolizer

out, step, until, tmo, mapf = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4]), sys.argv[5]
save, n = capture._save_frame, [0]
def numbered(f, d, base):
    n[0] += 1
    return save(f, d, 'f%05d' % (n[0] * step - 1))
capture._save_frame = numbered
c = capture.Capture(argparse.Namespace(out=out, capture_frame=None, settle_frame=0, until_frame=until),
                    Symbolizer(mapf) if os.path.exists(mapf) else None)
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(('127.0.0.1', 4300)); s.listen(1); s.settimeout(90)
end = 'ok'
try: conn, _ = s.accept()
except socket.timeout: conn, end = None, 'no connection'
if conn:
    for x in sys.argv[6:]: conn.sendall(wire.encode(wire.PKT_CTRL, x))
    dec, sel, t0 = wire.Decoder(), selectors.DefaultSelector(), time.monotonic()
    conn.setblocking(False); sel.register(conn, selectors.EVENT_READ); seen = (0, t0)
    while not c.done():
        now = time.monotonic()
        if c.frame != seen[0]: seen = (c.frame, now)
        if now - seen[1] > 60: end = 'hang'; break
        if now - t0 > tmo: end = 'timeout'; break
        data = b'x'
        for key, _ in sel.select(timeout=0.25):
            try: data = conn.recv(65536)
            except OSError: data = b''
            for t, p in dec.feed(data): c.handle(t, p, None)
        if not data: end = 'connection lost'; break
if c.crashes: end = 'crash'
json.dump(dict(end=end, frame=c.frame, crashes=c.crashes, asserts=c.asserts_fail), open(out + '/summary.json', 'w'))
sys.exit(end != 'ok')
