#!/usr/bin/env python3
"""snap.py <dol> <elf> <playlist-line> <outdir> <frame> [post_poke addr=val,...]
Boots the autotest dol in Dolphin with the GDB stub, runs it to pzFrameTick at <frame> (in-entry frame counter),
saves registers (regs.txt) + MEM1/MEM2 (mem1.bin, mem2.bin), kills Dolphin."""
import sys, os, socket, subprocess, time, struct, signal, glob
dol, elf, line, out, frame = sys.argv[1:6]; frame = int(frame)
W = os.path.dirname(os.path.abspath(__file__)); IMG = os.environ.get("SDIMG", W + "/sd.raw"); PORT = 24600
NM = "/opt/devkitpro/devkitPPC/bin/powerpc-eabi-nm"
syms = {}; DBG = 'DBG' in os.environ
for l in subprocess.run([NM, "-C", elf], capture_output=True, text=True).stdout.splitlines():
    p = l.split(" ", 2)
    if len(p) == 3 and p[0]: syms.setdefault(p[2], int(p[0], 16))
BP = syms["pzFrameTick()"]; FR = syms["pzFrameTick()::frame"]
os.makedirs(out, exist_ok=True)
if subprocess.run(["pgrep", "-x", "dolphin-emu"], capture_output=True).stdout: sys.exit("dolphin already running")
open(W + "/playlist.txt", "w").write(line + "\n")
env = dict(os.environ, MTOOLS_SKIP_CHECK="1")
subprocess.run(["mcopy", "-o", "-i", IMG, W + "/playlist.txt", "::/autotest/playlist.txt"], env=env, check=True, timeout=60)
log = open(out + "/dolphin.log", "w")
p = subprocess.Popen(["setsid", "flatpak", "run", "org.DolphinEmu.dolphin-emu", "-b", "-e", dol, "-C", "Dolphin.Core.WiiSDCard=True",
    "-C", "Dolphin.Interface.ConfirmStop=False", "-C", "Graphics.Settings.SafeTextureCacheColorSamples=0",
    "-C", "Dolphin.General.WiiSDCardPath=" + IMG, "-C", "Dolphin.DSP.Volume=0", "-C", "Dolphin.Interface.DebugModeEnabled=True", "-C", "Dolphin.Core.EmulationSpeed=0.0",
    "-C", f"Dolphin.General.GDBPort={PORT}"], stdout=log, stderr=log)
def kill():
    subprocess.run(["pkill", "-x", "dolphin-emu"]); time.sleep(2); subprocess.run(["pkill", "-9", "-x", "dolphin-emu"]); time.sleep(1)
    print("dolphin left:", subprocess.run(["pgrep", "-x", "dolphin-emu"], capture_output=True, text=True).stdout.strip() or "none")
def alarm(*a): raise TimeoutError
signal.signal(signal.SIGALRM, alarm); signal.alarm(int(os.environ.get("MAXSEC", "420")))
try:
    s = None
    for _ in range(60):
        time.sleep(1)
        try: s = socket.create_connection(("127.0.0.1", PORT), 2); break
        except OSError: pass
    if not s: raise RuntimeError("no gdb")
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    buf = b""
    def rx(t=None):
        global buf
        s.settimeout(t)
        while True:
            i = buf.find(b"$"); j = buf.find(b"#", i + 1)
            if i >= 0 and j >= 0 and len(buf) >= j + 3:
                r = buf[i + 1:j]; buf = buf[j + 3:]; s.sendall(b"+"); DBG and print("<", r[:60], flush=True); return r.decode()
            d = s.recv(65536)
            if not d: raise RuntimeError("closed")
            buf += d
    def tx(c): DBG and print(">", c, flush=True); s.sendall(b"$" + c.encode() + b"#%02x" % (sum(c.encode()) & 255))
    def cmd(c, t=20): tx(c); return rx(t)
    def m32(a):
        r = cmd(f"m{a:x},4")
        while not r: r = rx(20)
        return int(r, 16)
    print("stub:", cmd("?"))
    t0 = time.time(); tx("c")
    def brk():
        s.sendall(b"\x03"); r = rx(30)
        while not r.startswith("T"): r = rx(30)
        while True:          # late replies to the ^C
            try: rx(0.4)
            except socket.timeout: return r
    wait = float(os.environ.get("BOOTSEC", "25"))
    while True:
        time.sleep(wait); wait = 2
        r = brk(); f = m32(FR); print(f"{time.time()-t0:.0f}s stop {r} frame {f}", flush=True)
        if f >= int(os.environ.get("ARMFRAME", "1")): break
        tx("c")
    # step whole frames with the breakpoint until the target
    print("bp", cmd(f"Z0,{BP:x},4"))
    while True:
        tx("c"); r = rx(60); f = m32(FR)
        if f >= frame: break
        if frame - f > 40:   # run free for a while
            cmd(f"z0,{BP:x},4"); tx("c"); time.sleep(min(2.0, (frame - f - 30) / 80)); brk(); cmd(f"Z0,{BP:x},4")
    pc = int(cmd("p40"), 16); print("at frame", f, "pc %08x" % pc, r)
    assert pc == BP
    with open(out + "/regs.txt", "w") as g:
        for n in list(range(0, 32)) + list(range(64, 70 + 1)) + list(range(71, 148)): g.write(f"{n} {cmd('p%x' % n)}\n")
        for n in range(32, 64): g.write(f"{n} {cmd('p%x' % n)}\n")
    pid = subprocess.run(["pgrep", "-x", "dolphin-emu"], capture_output=True, text=True).stdout.split()[-1]
    fd = None
    for q in glob.glob(f"/proc/{pid}/fd/*"):
        try: l = os.readlink(q)
        except OSError: continue
        if "dolphin-emu" in l and ("shm" in l or "memfd" in l): fd = q; print("shm", q, l, os.stat(q).st_size)
    with open(fd, "rb") as g:
        d = g.read(24 << 20); open(out + "/mem1.bin", "wb").write(d)
        # check + find MEM2: compare against a stub read
        assert m32(0x80003f00) == struct.unpack(">I", d[0x3f00:0x3f04])[0]
        size = os.fstat(g.fileno()).st_size
        probe = cmd("m90100000,400").lower(); pb = bytes.fromhex(probe)
        for off in range(32 << 20, size - (64 << 20) + 1, 0x20000):
            g.seek(off + 0x100000)
            if g.read(len(pb)) == pb and any(pb):
                g.seek(off); open(out + "/mem2.bin", "wb").write(g.read(64 << 20)); print("mem2 at %x" % off); break
        else: print("MEM2 not found", probe[:80])
except BaseException as e:
    print("ERR", type(e), e)
finally:
    signal.alarm(0); kill()
