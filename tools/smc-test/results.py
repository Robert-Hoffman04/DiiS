#!/usr/bin/env python3
"""results.py <Dolphin folder> <seconds>: waits for the Dolphin with that folder and reads both CPUs' results (smc.c) from its memory.
Any build of DiiS does: the DS's memory is found by the word the test leaves there. Exit code 1 unless both ended with 0 wrong."""
import glob, os, struct, sys, time

def memory():
    for p in glob.glob('/proc/[0-9]*'):
        try:
            if open(p + '/comm').read().strip() != 'dolphin-emu' or sys.argv[1].encode() not in open(p + '/cmdline', 'rb').read(): continue
            for f in glob.glob(p + '/fd/*'):
                if '/dev/shm/dolphin-emu' in os.readlink(f): return open(f, 'rb')
        except OSError: pass

end, found = time.time() + float(sys.argv[2]), {}
while time.time() < end and len(found) < 2:
    time.sleep(1)
    try:
        m = memory()
        if not m: continue
        with m: b = m.read()
    except OSError: continue
    for cpu in (9, 7):
        i = -1
        while cpu not in found:
            i = b.find(struct.pack('<I', 0xD07E) + b'SMC%d' % cpu, i + 1)
            if i < 0: break
            n = struct.unpack_from('<I', b, i - 4)[0]
            if 0 < n < 300: found[cpu] = [struct.unpack_from('<3I', b, i + 12 + 12 * k) for k in range(n)]
wrong = 0
for cpu in (9, 7):
    r = found.get(cpu)
    if r is None: print(f'ARM{cpu}: no result'); wrong += 1; continue
    w = [x for x in r if x[1] != x[2]]; wrong += len(w)
    print(f'ARM{cpu}: {len(r)} checks, {len(w)} wrong')
    for x in w: print('  case %04x got %u want %u' % x)
sys.exit(wrong != 0)
