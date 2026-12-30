#!/usr/bin/env python3
"""Where the frame time goes: one report from the measuring passes of an autotest run.

  perf_breakdown.py RUN_DIR --elf boot.elf [--playlist playlist.txt] [-o report.md]

RUN_DIR holds one folder per playlist entry (sd:/autotest/<run>/, copied from the card).
Entries called <game>_<pass> are put together per game: truth, truth2, sample, why1..,
zones, gpu, gpum. See README.md for what each number means and where it comes from.
"""
import argparse, array, bisect, collections, os, re, struct, subprocess, sys

TB = 60.75e6                 # time base ticks per second
CORE = 729e6
CYC = CORE / TB              # core cycles per tick
WAITS = ["GPU fence", "GPU draw-done", "GX lock (present thread)", "SD read", "audio"]
WHY = ["why%d" % i for i in range(1, 10)]
RAM_PARTS = [(0x02000000, 0x400000), (0x01FF8000, 0x8000), (0x03800000, 0x10000), (0x037F8000, 0x8000)]

# Which subsystem a host function belongs to: first match on "file:function".
SUBSYSTEMS = [
    (r"perf_run|perf_zones|libtick|:KTickTask", "Measuring"),
    (r"^jit_(arm9|arm7|arm7gba)_profile|:arm[79]_slow|:gxfifoWrite", "Memory and I/O from game code"),
    (r"^jit_|^jit\.", "JIT: compile and dispatch"),
    (r"^gx_ds_3d_render|^gx_texconv|^texcache", "3D: drawing on GX (CPU side)"),
    (r"^gfx3d|^matrix|^render3D|^rasterize|^FIFO", "3D: geometry engine"),
    (r"^gx_ds_engine|^gx_ds_present|^gx_frameplan|^gx_mask|^gx_swizzle|^gx_rendermode|^GPU|^gx_", "2D: compositor and scanlines"),
    (r"^SPU|^spu_|^sndogc|^aud_rec|^gba_apu|^asnd", "Sound"),
    (r":draw_thread|:Draw$|^fps_overlay|:lwpEntry.*draw|:presentRetraceCb", "Present to the TV"),
    (r"^main|^ctrlssdl|^harness|^geckoinput|:WPAD|:PAD_|:_?wiiuse|^wiiuse|:bte|:l2cap|:hci", "Main loop and controllers"),
    (r"^(arm|thumb)_instructions|^armcpu|^bios|^cp15", "Interpreter and BIOS calls"),
    (r"^NDSSystem|^relaxed_timing|^skip3d", "Scheduler and events"),
    (r"^MMU|^mem\.|^mc\.|^registers|^readwrite|^rtc|^firmware|^addons|^wifi|^ROMReader|^dscard", "Memory and I/O from game code"),
    (r"^(saves|emufile|library|gui)", "Other emulator code"),
]
JIT9, JIT7 = "Game code: ARM9 (JIT)", "Game code: ARM7 (JIT)"
WAITING, UNKNOWN, LIB = "Waiting (CPU idle)", "No symbol", "Library code, caller unknown"
# The perf_zones zones whose stall counts stand for a subsystem.
ZONES_OF = {
    JIT9: ["j9_exec"], JIT7: ["j7_exec"],
    "Memory and I/O from game code": ["j9m_io", "j9m_gxfifo", "j9m_vram", "j9m_palobj", "j9m_wram", "j9m_other", "j7_mem", "dma"],
    "JIT: compile and dispatch": ["sched"], "Scheduler and events": ["sched"],
    "3D: drawing on GX (CPU side)": ["g3rec", "g3replay", "g3prep", "g3tex", "a_3drb", "a_3dgeomtex"],
    "3D: geometry engine": ["gpu_ge"],
    "2D: compositor and scanlines": ["a_gx", "b_gx", "gpu_2d", "a_cpu", "b_cpu", "a_bakebg", "a_bakeobj", "b_bakebg", "b_bakeobj", "bakebd", "efb_copy"],
    "Sound": ["spu"],
    "Interpreter and BIOS calls": ["arm9_interp", "arm7_interp", "j9_fb", "j7_fb"],
    "Main loop and controllers": ["host"],
}
XF_NAMES = ["XF waits for input", "XF waits for the rasterizer", "rasterizer busy", "clocks"]
METRICS = [None, ("vertices", "texels"), ("triangles", "texture unit idle clocks"), ("triangles after culling", "texture unit waits for memory, clocks"),
           ("clipping clocks", "texture cache checks, 1-2 lines"), ("transform clocks", "texture cache checks, 3-4 lines"),
           ("lighting clocks", "texture cache misses"), ("covered quads", "FIFO reads, 32 B"), ("empty quads", "display list reads, 32 B"),
           ("XF register load clocks", "vertex cache misses"), ("GP clocks", "GP clocks (2)")]
PIX = ["Z-top in", "Z-top out", "Z-bottom in", "Z-bottom out", "colour in", "copy clocks"]


def words(path):
    a = array.array("I")
    try:
        with open(path, "rb") as f:
            b = f.read()
    except OSError:
        return a
    a.frombytes(b[:len(b) & ~3])
    if sys.byteorder == "little":
        a.byteswap()
    return a


def pct(v, p):
    s = sorted(v)
    return s[min(len(s) - 1, int(len(s) * p / 100))] if s else 0.0


def mean(v):
    v = list(v)
    return sum(v) / len(v) if v else 0.0


class Entry:
    def __init__(self, path):
        self.path, self.tag, self.kv, self.problems = path, os.path.basename(path), {}, []
        with open(os.path.join(path, "entry.txt"), errors="replace") as f:
            for l in f.read().replace("\0", "").splitlines():
                if "=" in l:
                    k, v = l.split("=", 1)
                    self.kv[k] = v
        self.mode = self.kv.get("mode", "?")
        self.events = self.kv.get("events", "").split(",")
        self.n = self.num("frames")
        nw = self.num("frame_words", 16)
        w = words(os.path.join(path, "frames.bin"))
        if len(w) < self.n * nw:
            self.problems.append("frames.bin is cut short (%d of %d frames)" % (len(w) // nw, self.n))
            self.n = len(w) // nw
        self.f = [w[i * nw:(i + 1) * nw] for i in range(self.n)]
        for k in ("samples_lost", "jit_lost", "gpu_lost", "write_errors"):
            if self.num(k):
                self.problems.append("%s=%s" % (k, self.kv[k]))

    def num(self, k, d=0):
        try:
            return int(self.kv.get(k, d))
        except ValueError:
            return d

    def ms(self, i):
        return self.f[i][0] / TB * 1e3

    def is3d(self, i):
        """The frame's 3D layer was drawn anew (recorded GX pass, CPU raster); replays are in-between frames."""
        cls = self.f[i][7] >> 8 & 0xFF
        return bool(cls & 13)

    def words(self, name):
        return words(os.path.join(self.path, name))


# ---- host symbols ---------------------------------------------------------------------------
class Elf:
    def __init__(self, path):
        self.path = path
        pre = os.path.join(os.environ.get("DEVKITPPC", "/opt/devkitpro/devkitPPC"), "bin", "powerpc-eabi-")
        self.a2l = pre + "addr2line"
        out = subprocess.run([pre + "nm", "-n", "-C", "-S", "--defined-only", path], capture_output=True, text=True, check=True).stdout
        self.addr, self.name, self.end = [], [], []
        for l in out.splitlines():
            m = re.match(r"([0-9a-f]+)(?: ([0-9a-f]+))? ([tTwW]) (.*)", l)
            if not m or m.group(4).startswith("."):
                continue
            a, size = int(m.group(1), 16), int(m.group(2) or "0", 16)
            if self.addr and self.addr[-1] == a:
                if size:
                    self.name[-1], self.end[-1] = m.group(4), a + size
                continue
            self.addr.append(a); self.name.append(m.group(4)); self.end.append(a + size if size else 0)
        self.lines = {}
        self.build = self.key_hash()

    def key_hash(self):
        """The hash perf_run.cpp logs as build=: every word of the section pr_keys."""
        b = open(self.path, "rb").read()
        shoff, = struct.unpack_from(">I", b, 0x20)
        size, num, stri = struct.unpack_from(">HHH", b, 0x2E)
        sec = [struct.unpack_from(">10I", b, shoff + i * size) for i in range(num)]
        for s in sec:
            if b[sec[stri][4] + s[0]:].startswith(b"pr_keys\0"):
                h = 2166136261
                for w, in struct.iter_unpack(">I", b[s[4]:s[4] + s[5]]):
                    h = ((h ^ w) * 16777619) & 0xFFFFFFFF
                return "%08x" % h
        return "none"

    def func(self, pc):
        """(start, name) of the function at pc, None outside the program."""
        i = bisect.bisect_right(self.addr, pc) - 1
        if i < 0 or pc >= 0x81800000:
            return None
        end = self.end[i] or (self.addr[i + 1] if i + 1 < len(self.addr) else self.addr[i] + 0x1000)
        if pc >= end:
            return None
        return self.addr[i], re.sub(r"\.(lto_priv|constprop|isra|part|cold)(\.\d+)?", "", self.name[i])

    def resolve(self, pcs):
        """Fills lines[pc] = [(function, file, line), ...], innermost inlined function first."""
        todo = sorted(p for p in set(pcs) if p not in self.lines)
        if not todo:
            return
        out = subprocess.run([self.a2l, "-a", "-f", "-i", "-C", "-e", self.path], input="\n".join("%x" % p for p in todo),
                             capture_output=True, text=True).stdout.splitlines()
        cur = None
        it = iter(out)
        for l in it:
            if l.startswith("0x"):
                cur = self.lines.setdefault(int(l, 16), [])
                continue
            loc = next(it, "??:0")
            f, _, ln = loc.partition(" ")[0].rpartition(":")
            cur.append((l, os.path.basename(f), ln))


def short(name, n=70):
    name = re.sub(r"\((?!anonymous).*", "", name).replace("(anonymous namespace)::", "")
    return name if len(name) <= n else name[:n - 3] + "..."


def subsystem(fname, file):
    s = "%s:%s" % (file, short(fname, 200))
    for rx, sub in SUBSYSTEMS:
        if re.search(rx, s):
            return sub
    return None


# ---- guest functions --------------------------------------------------------------------------
class Guest:
    """Function starts of the game, taken as the targets of the BL / BLX instructions in its RAM."""

    def __init__(self, path):
        self.starts = []
        try:
            ram = open(path, "rb").read()
        except OSError:
            return
        hits, off = collections.Counter(), 0
        for base, size in RAM_PARTS:
            part = ram[off:off + size]
            off += size
            for i, (w,) in enumerate(struct.iter_unpack("<I", part[:len(part) & ~3])):
                pc = base + i * 4
                if w >> 24 == 0xEB or w >> 25 == 0x7D:             # BL (always), BLX
                    t = pc + 8 + ((w & 0xFFFFFF ^ 0x800000) - 0x800000) * 4
                    hits[(t + (w >> 23 & 2 if w >> 25 == 0x7D else 0)) & 0xFFFFFFFF] += 1
            h = [x for x, in struct.iter_unpack("<H", part[:len(part) & ~1])]
            for i in range(len(h) - 1):
                if h[i] >> 11 == 0x1E and h[i + 1] >> 11 in (0x1F, 0x1D):   # THUMB BL / BLX pair
                    pc = base + i * 2
                    t = pc + 4 + ((h[i] & 0x7FF ^ 0x400) - 0x400 << 12) + ((h[i + 1] & 0x7FF) << 1)
                    hits[(t & ~3 if h[i + 1] >> 11 == 0x1D else t) & 0xFFFFFFFF] += 1
        ok = lambda t: any(b <= t < b + s for b, s in RAM_PARTS)
        self.starts = sorted(t for t in hits if ok(t))

    def func(self, pc):
        i = bisect.bisect_right(self.starts, pc) - 1
        if i < 0 or pc - self.starts[i] > 0x4000:
            return pc
        return self.starts[i]


class JitMap:
    """Host address -> guest block, following compiles and arena flushes in time."""

    def __init__(self, e):
        w = e.words("jitmap.bin")
        self.ev = [w[i:i + 4] for i in range(0, len(w) - 3, 4)]
        self.p = 0
        self.host = [[], []]
        self.blk = [[], []]
        self.last = [0, 0]
        self.arena = []
        for c, n in enumerate(("arm9", "arm7")):
            a, s = (int(x, 16) for x in e.kv.get("arena_" + n, "0,0").split(","))
            th = sorted((int(v, 16), k.split("_", 2)[2]) for k, v in e.kv.items() if k.startswith("thunk_%s_" % n))
            self.arena.append((a, a + s, [t[0] for t in th], [t[1] for t in th]))

    def advance(self, at):
        while self.p < len(self.ev) and self.ev[self.p][3] <= at:
            host, pc, ln, _ = self.ev[self.p]
            self.p += 1
            c = ln >> 30 & 1
            if not host:
                self.host[c], self.blk[c], self.last[c] = [], [], 0
                continue
            # Blocks are laid down upwards, then from the arena's start again over the oldest ones:
            # what lies between the last one and this one is overwritten.
            i = bisect.bisect_left(self.host[c], host)
            j = bisect.bisect_right(self.host[c], self.last[c]) if self.last[c] < host else i
            k = i + (i < len(self.host[c]) and self.host[c][i] == host)
            self.host[c][j:k] = [host]; self.blk[c][j:k] = [(pc, ln & 0x3FFFFFFF, ln >> 31)]
            self.last[c] = host

    def core(self, a):
        for c in (0, 1):
            if self.arena[c][0] <= a < self.arena[c][1]:
                return c
        return None

    def find(self, a):
        """(core, thunk name or None, block or None) of an address in an arena."""
        c = self.core(a)
        if c is None:
            return None
        i = bisect.bisect_right(self.host[c], a) - 1
        if i >= 0:
            return c, None, self.blk[c][i]
        j = bisect.bisect_right(self.arena[c][2], a) - 1
        return c, self.arena[c][3][j] if j >= 0 else "stub", None


# ---- samples --------------------------------------------------------------------------------------
class Row:
    __slots__ = ("n", "cls", "slow")

    def __init__(self):
        self.n, self.cls, self.slow = 0, [0, 0], 0


class Samples:
    def __init__(self, e, elf, lo, hi):
        self.e, self.total, self.cls = e, 0, [0, 0]
        w = e.words("samples.bin")
        jm = JitMap(e)
        guest = Guest(os.path.join(e.path, "ram.bin"))
        raw = []
        for k in range(len(w) // 8):
            s = w[k * 8:k * 8 + 8]
            jm.advance(k)
            fr = s[6] & 0xFFFF
            if not lo <= fr < hi:
                continue
            at = jm.find(s[0])
            blk = None
            if at:
                blk = at[2] or (jm.find(s[1]) or (0, 0, None))[2]
            elif s[6] >> 24 & 1:
                blk = (jm.find(s[5]) or (0, 0, None))[2]
            raw.append((s, at, blk, fr))
        pcs = set()
        for s, at, _, _ in raw:
            if not at:
                pcs.add(s[0])
                for a in (s[1], s[2], s[3], s[4]):
                    f = elf.func(a) if a else None
                    if f:
                        pcs.add(f[0])
                f = elf.func(s[0])
                if f:
                    pcs.add(f[0])
        elf.resolve(pcs)

        def home(a):
            f = elf.func(a)
            if not f:
                return None
            loc = elf.lines.get(f[0]) or [("??", "??", "0")]
            return f[1], loc[-1][1], subsystem(f[1], loc[-1][1])

        lim = pct([e.f[i][0] for i in range(lo, hi)], 95)
        self.sub, self.fn, self.guest, self.block = (collections.defaultdict(Row) for _ in range(4))
        self.guestown = collections.defaultdict(lambda: [0, 0])      # samples in compiled code, in helpers
        self.inl, self.thr = collections.defaultdict(collections.Counter), collections.Counter()
        for s, at, blk, fr in raw:
            thr = s[6] >> 20 & 15
            if thr == 1:                                             # CPU idle: what the emulation thread waits for
                why = s[6] >> 16 & 15
                who = next((h for h in (home(a) for a in (s[0], s[1], s[2], s[3], s[4])) if h and h[2]), None)
                sub = WAITING
                fn = WAITS[why - 1] if 0 < why <= len(WAITS) else "blocked in " + (short(who[0]) if who else "library code")
            elif at:
                sub = JIT7 if at[0] else JIT9
                fn = "compiled blocks" if not at[1] else "memory and exit thunks"
            else:
                h = home(s[0])
                if not h:
                    sub, fn = UNKNOWN, "%08x" % (s[0] & ~0xFFF)
                elif h[2]:
                    sub, fn = h[2], short(h[0])
                    inner = (elf.lines.get(s[0]) or [None])[0]
                    if inner:
                        self.inl[sub, fn]["%s (%s:%s)" % (short(inner[0], 40), inner[1], inner[2])] += 1
                else:                                                # a library function: its caller's work
                    by = None
                    for a in (s[1], s[2], s[3], s[4]):
                        c = jm.core(a)
                        if c is not None:
                            by = ("compiled code", "", JIT7 if c else JIT9)
                            break
                        c = home(a)
                        if c and c[2]:
                            by = c
                            break
                    sub = by[2] if by else LIB
                    fn = "%s, called by %s" % (short(h[0], 40), short(by[0], 50)) if by else short(h[0])
            c3 = 0 if e.is3d(fr) else 1
            slow = e.f[fr][0] >= lim
            rows = [self.sub[sub], self.fn[sub, fn]]
            if blk and thr != 1:
                own = 0 if at else 1
                g = guest.func(blk[0])
                rows += [self.guest[g, blk[2]]]
                self.block[blk[0], blk[2], own].n += 1
            for r in rows:
                r.n += 1; r.cls[c3] += 1; r.slow += slow
            if blk and thr != 1:
                self.guestown[g, blk[2]][1 if not at else 0] += 1
            self.total += 1
            self.cls[c3] += 1
            self.thr[thr] += 1
        self.nslow = sum(e.f[i][0] >= lim for i in range(lo, hi))
        self.limit = lim

# ---- report ----------------------------------------------------------------------------------------
class Report:
    def __init__(self):
        self.o = []

    def __call__(self, s=""):
        self.o.append(s)

    def table(self, head, rows, align=None):
        self("| " + " | ".join(head) + " |")
        self("|" + "|".join("---" if i == 0 or (align and align[i] == "l") else "---:" for i in range(len(head))) + "|")
        for r in rows:
            self("| " + " | ".join(str(x) for x in r) + " |")
        self()


def dist(e, idx):
    t = [e.ms(i) for i in idx]
    return [("%.2f" % x) for x in (mean(t), pct(t, 50), pct(t, 95), max(t) if t else 0)]


def game_report(R, name, es, elf, a):
    T = es["truth"]
    dol = T.kv.get("dolphin") == "1"
    n = min(e.n for k, e in es.items() if e.n > a.warm)
    if a.frames:
        n = min(n, a.warm + a.frames)
    lo, hi = a.warm, n
    idx = range(lo, hi)
    R("## %s" % name)
    R()
    if hi - lo < 60:
        R("Not enough frames (%d after the warm-up)." % (hi - lo))
        return
    ia = [i for i in idx if T.is3d(i)]
    ib = [i for i in idx if not T.is3d(i)]
    Tm = mean(T.ms(i) for i in idx)
    swaps = sum(T.f[i][7] & 0xFF for i in idx)

    # ---- 1. the frame
    R("### 1. The frame (truth pass)")
    R()
    R("Frames %d to %d of the entry: **%.2f ms per frame, %.1f frames per second** (full speed: 16.72 ms, 59.83). "
      "The game shows a new 3D picture every %.2f frames." % (lo, hi - 1, Tm, 1e3 / Tm, len(idx) / swaps if swaps else 0))
    R()
    rows = [["all", len(idx)] + dist(T, idx)]
    if ia and ib:
        rows += [["new 3D picture drawn", len(ia)] + dist(T, ia), ["in between", len(ib)] + dist(T, ib)]
    R.table(["frames", "count", "mean ms", "p50", "p95", "worst"], rows)
    ins, imc, ldc = (sum(T.f[i][1 + k] for i in idx) / len(idx) for k in range(3))
    cyc = sum(T.f[i][0] for i in idx) / len(idx) * CYC
    G = next((e for k, e in es.items() if k not in ("truth", "truth2")), T)
    g9, g7 = (sum(G.f[i][5 + k] for i in idx) / len(idx) for k in (0, 1))
    if ins:
        R("Per frame: %.2f M Wii instructions in %.2f M cycles, **%.2f cycles per instruction**. The CPU spent %.1f%% of the cycles "
          "on instruction fetches that missed the first cache and %.1f%% on loads that missed it (the two can overlap, and some of it is hidden behind other work)." %
          (ins / 1e6, cyc / 1e6, cyc / ins, 100 * imc / cyc, 100 * ldc / cyc))
    else:
        R("Per frame: %.2f M cycles. No instruction or cache counts: %s." % (cyc / 1e6, "Dolphin does not count them" if dol else "the counters read 0"))
    R()
    R("Game instructions run by the JIT per frame: ARM9 %d, ARM7 %d%s." % (g9, g7, ", %.1f Wii instructions per game instruction overall" % (ins / (g9 + g7)) if ins and g9 + g7 else ""))
    req, got = sum(T.f[i][13] for i in idx), sum(T.f[i][14] for i in idx)
    if req:
        R("Sound: the player asked for %d samples and got %d (%.2f%% missing, heard as gaps)." % (req, got, 100.0 * (req - got) / req))
    R()

    # ---- 2. passes
    R("### 2. Can the passes be compared?")
    R()
    base = [T.f[i][15] for i in idx]
    rows, warn = [], []
    for k, e in es.items():
        same = sum(e.f[i][15] == b for i, b in zip(idx, base))
        m = mean(e.ms(i) for i in idx)
        rows.append([k, "%.2f" % m, "%+.1f%%" % (100 * (m / Tm - 1)), "all" if same == len(idx) else "%d of %d" % (same, len(idx)), "; ".join(e.problems) or "none"])
        if same != len(idx):
            warn.append("%s: %d frames differ from the truth pass" % (k, len(idx) - same))
    R.table(["pass", "ms per frame", "against truth", "same game frames", "problems"], rows, "lrrll")
    if "truth2" in es:
        m2 = mean(es["truth2"].ms(i) for i in idx)
        R("Drift: the second truth pass, run after the others, is %+.2f%% off the first. Differences below that size mean nothing." % (100 * (m2 / Tm - 1)))
        R()
    for w in warn:
        R("**Warning:** " + w)
    if warn:
        R()

    # ---- causes from the zones pass
    cause = {}
    Z = es.get("zones")
    zn = Z.kv.get("zones", "").split(",") if Z else []
    if Z:
        zw = Z.words("zones.bin")
        st = len(zn) * 6
        zs = [[0] * 6 for _ in zn]
        for i in idx:
            row = zw[i * st:(i + 1) * st]
            for z in range(len(zn)):
                for k in range(6):
                    zs[z][k] += row[z * 6 + k]
        zi = {z: zs[j] for j, z in enumerate(zn)}
        for sub, zl in ZONES_OF.items():
            v = [sum(zi[z][k] for z in zl if z in zi) for k in range(6)]
            c = v[0] * CYC
            if v[2] and c:
                cause[sub] = ["%.2f" % (c / v[2]), "%.0f%%" % (100 * v[3] / c), "%.0f%%" % (100 * v[4] / c), "%.1f" % (1e3 * v[5] / v[2])]

    # ---- 3. where
    S = None
    if "sample" in es and es["sample"].num("samples"):
        E = es["sample"]
        S = Samples(E, elf, lo, hi)
        per = E.num("period") / TB * 1e3
        Sm = mean(E.ms(i) for i in idx)
        scale = Tm / Sm
        ms = lambda c: c * per * scale / len(idx)
        gap = Tm - ms(S.total)
        nosym = S.sub[UNKNOWN].n + S.sub[LIB].n if UNKNOWN in S.sub or LIB in S.sub else 0
        for k in (UNKNOWN, LIB):
            if k in S.sub and not S.sub[k].n:
                del S.sub[k]
        R("### 3. Where the time goes (sampler)")
        R()
        R("%d samples, one every %.3f ms. Milliseconds are per display frame and scaled to the truth pass (the sampler's own cost, %+.1f%%, is taken out). "
          "A row of n samples is good to about 1/sqrt(n): 100 samples +-10%%, 1000 +-3%%." % (S.total, per, 100 * (Sm / Tm - 1)))
        R()
        ta, tb = mean(T.ms(i) for i in ia), mean(T.ms(i) for i in ib)

        def cols(r):
            c = ["%.2f" % ms(r.n), "%.1f%%" % (100 * ms(r.n) / Tm)]
            if ia and ib:
                c += ["%.2f" % (r.cls[0] / max(1, S.cls[0]) * ta), "%.2f" % (r.cls[1] / max(1, S.cls[1]) * tb)]
            return c
        two = ["new 3D picture, ms", "in between, ms"] if ia and ib else []
        head = ["what", "ms", "share"] + two + ["cycles / instr.", "instr. fetch stall", "load stall", "mispredicts / 1000"]
        order = sorted(S.sub.items(), key=lambda kv: -kv[1].n)
        rows = [[k] + cols(r) + cause.get(k, ["-"] * 4) for k, r in order]
        rows.append(["**unexplained** (time no sample stands for)", "%.2f" % gap, "%.1f%%" % (100 * gap / Tm)] + ["-"] * (len(two) + 4))
        rows.append(["**total = truth pass**", "%.2f" % Tm, "100%"] + (["%.2f" % ta, "%.2f" % tb] if two else []) + ["-"] * 4)
        R.table(head, rows)
        ok = abs(gap) <= a.tolerance / 100 * Tm
        R("Check: the rows add up to %.2f ms, the truth pass is %.2f ms, tolerance %.1f%%: **%s**. Of the sampled time %.1f%% has no function name." %
          (ms(S.total), Tm, a.tolerance, "OK" if ok else "FAILED", 100.0 * nosym / max(1, S.total)))
        R("The four stall columns come from the zones pass and stand for the matching zones, not for the exact rows; \"-\": not known%s." % (" (Dolphin has no such counters)" if dol else ""))
        R()
        R("#### Functions")
        R()
        rows, left = [], 0
        for (sub, fn), r in sorted(S.fn.items(), key=lambda kv: -kv[1].n):
            if ms(r.n) < a.min_ms:
                left += r.n
                continue
            hot = ", ".join("%s %.0f%%" % (k, 100.0 * v / r.n) for k, v in S.inl[sub, fn].most_common(2))
            rows.append([fn, sub] + cols(r) + [r.n, hot])
        rows.append(["everything below %.2f ms" % a.min_ms, "", "%.2f" % ms(left), "%.1f%%" % (100 * ms(left) / Tm)] + [""] * (len(two) + 2))
        R.table(["function", "part", "ms", "share"] + two + ["samples", "hottest source lines"], rows, "llrr" + "r" * len(two) + "rl")
        R("#### Game functions")
        R()
        R("The game's own functions by address (found through the BL instructions in its RAM, so a function only called through pointers is counted with the one before it). "
          "\"helpers\" is emulator code called from the function's compiled blocks: I/O registers, GX commands, slow memory.")
        R()
        rows, left = [], [0, 0]
        for (g, th), r in sorted(S.guest.items(), key=lambda kv: -kv[1].n):
            own, hlp = S.guestown[g, th]
            if len(rows) >= a.top:
                left[0] += own; left[1] += hlp
                continue
            rows.append(["%08x" % g, "ARM7" if g >= 0x03000000 else "ARM9", "THUMB" if th else "ARM", "%.3f" % ms(own), "%.3f" % ms(hlp), "%.1f%%" % (100 * ms(r.n) / Tm), r.n])
        rows.append(["%d more functions" % max(0, len(S.guest) - a.top), "", "", "%.3f" % ms(left[0]), "%.3f" % ms(left[1]), "%.1f%%" % (100 * ms(sum(left)) / Tm), sum(left)])
        R.table(["function", "CPU", "code", "compiled code, ms", "helpers, ms", "share", "samples"], rows, "lllrrrr")
        R("#### What makes the slow frames slow")
        R()
        R("The slowest 5%% of the sampler pass's frames (%d frames, %.2f ms and up) against the average frame:" % (S.nslow, S.limit / TB * 1e3))
        R()
        rows = []
        for k, r in order:
            x, y = r.slow * per * scale / max(1, S.nslow), ms(r.n)
            rows.append((x - y, [k, "%.2f" % y, "%.2f" % x, "%+.2f" % (x - y)]))
        R.table(["what", "average frame, ms", "slow frame, ms", "difference"], [r for _, r in sorted(rows, key=lambda t: -t[0])])
        R("Threads: " + ", ".join("%s %.1f%%" % (E.kv.get("thread%d" % t, "?"), 100.0 * c / S.total) for t, c in S.thr.most_common()) + ".")
        R()

    # ---- 4. waits
    R("### 4. Waiting (truth pass)")
    R()
    rows = []
    for k, w in enumerate(WAITS):
        t = [T.f[i][8 + k] / TB * 1e3 for i in idx]
        rows.append([w, "%.3f" % mean(t), "%.2f" % pct(t, 95), "%.2f" % max(t), "%d" % sum(x > 0.05 for x in t)])
    R.table(["the emulation thread waits for", "ms per frame", "p95", "worst", "frames with more than 0.05 ms"], rows)

    # ---- 5. counters
    R("### 5. CPU events per frame (truth and why passes)")
    R()
    ev = {}
    for k in ["truth"] + WHY:
        if k in es:
            for j, nme in enumerate(es[k].events):
                if nme not in ev:
                    ev[nme] = sum(es[k].f[i][1 + j] for i in idx) / len(idx)
    if ins:
        rows = [[k, "{:,.0f}".format(v), "%.2f" % (1e3 * v / ins), "%.1f%%" % (100 * v / cyc) if k.endswith("cyc") or k == "cycles" else ""] for k, v in ev.items()]
        R.table(["event", "per frame", "per 1000 instructions", "share of the cycles"], rows)
        R("Names: `tools/perf-breakdown/README.md`.")
    else:
        R("Not available%s." % (": Dolphin counts only cycles" if dol else ""))
    R()
    whyz = [k for k in WHY if k in es and es[k].kv.get("zones")]
    if whyz and ins:
        R("The same counts at the borders of the big zones (everything not listed, mostly game code and the scheduler, is in `other`), per frame:")
        R()
        rows, head = collections.OrderedDict(), []
        for k in whyz:
            e = es[k]
            zl = e.kv["zones"].split(",")
            w = e.words("zones.bin")
            head += e.events
            for z, zname in enumerate(zl):
                t = sum(w[i * len(zl) * 6 + z * 6] for i in idx) / len(idx) / TB * 1e3
                if t < 0.02:
                    continue
                v = [sum(w[i * len(zl) * 6 + z * 6 + 2 + j] for i in idx) / len(idx) for j in range(4)]
                rows.setdefault(zname, {"t": t}).update({(k, j): v[j] for j in range(4)})
        R.table(["zone", "ms"] + head, [[z, "%.2f" % d["t"]] + ["{:,.0f}".format(d[k, j]) if (k, j) in d else "" for k in whyz for j in range(4)] for z, d in rows.items()])

    # ---- 6. zones
    if Z:
        R("### 6. Cross-check: zones")
        R()
        Zm = mean(Z.ms(i) for i in idx)
        R("Zone switches cost time themselves (this pass: %+.1f%%), mostly in the zones with many entries. Milliseconds as measured." % (100 * (Zm / Tm - 1)))
        R()
        rows = []
        for j in sorted(range(len(zn)), key=lambda j: -zs[j][0]):
            v = [x / len(idx) for x in zs[j]]
            t = v[0] / TB * 1e3
            if t < 0.02:
                continue
            c = v[0] * CYC
            rows.append([zn[j], "%.2f" % t, "%.0f" % v[1]] + (["%.2f" % (c / v[2]), "%.0f%%" % (100 * v[3] / c), "%.0f%%" % (100 * v[4] / c), "%.1f" % (1e3 * v[5] / v[2])] if v[2] else ["-"] * 4))
        rows.append(["sum", "%.2f" % (sum(z[0] for z in zs) / len(idx) / TB * 1e3), "", "", "", "", ""])
        R.table(["zone", "ms", "entries", "cycles / instr.", "instr. fetch stall", "load stall", "mispredicts / 1000"], rows)

    # ---- 7. GPU
    gpu_report(R, es, T, idx, Tm, dol)


def gpu_report(R, es, T, idx, Tm, dol):
    if "gpu" not in es and "gpum" not in es:
        return
    R("### 7. The GPU")
    R()
    lo, hi = idx[0], idx[-1]
    if "gpu" in es:
        e = es["gpu"]
        tags = e.kv["gpu_tags"].split(",")
        w = e.words("gpu.bin")
        prev, busy, lat, cnt, cpu = None, collections.Counter(), collections.Counter(), collections.Counter(), collections.Counter()
        undone = 0
        for k in range(len(w) // 8):
            ft, beg, iss, done = w[k * 8:k * 8 + 4]
            fr, tag = ft & 0xFFFF, tags[ft >> 16 & 0xFF]
            if not done:
                undone += lo <= fr <= hi
                continue
            start = beg if prev is None or (beg - prev) & 0xFFFFFFFF < 0x80000000 else prev
            d = (done - start) & 0xFFFFFFFF
            if d >= 0x80000000:
                d = 0
            prev = done
            if lo <= fr <= hi:
                busy[tag] += d; cnt[tag] += 1; cpu[tag] += (iss - beg) & 0xFFFFFFFF; lat[tag] += (done - iss) & 0xFFFFFFFF
        N = len(idx)
        R("Time stamps of the running game, nothing drained: a batch starts when the CPU writes its first command (or the batch before it ends) and ends at the GPU's draw-sync interrupt. "
          "While the CPU is still writing a batch the GPU may be waiting for commands, so \"active\" is an upper limit of its work.")
        R()
        f = 1e3 / TB / N
        rows = [[t, "%.2f" % (cnt[t] / N), "%.2f" % (busy[t] * f), "%.2f" % (cpu[t] * f), "%.2f" % (lat[t] / cnt[t] / TB * 1e3)] for t in tags if cnt[t]]
        tot = sum(busy.values()) * f
        rows.append(["**all**", "%.2f" % (sum(cnt.values()) / N), "%.2f" % tot, "%.2f" % (sum(cpu.values()) * f), ""])
        R.table(["batch", "per frame", "GPU active, ms per frame", "CPU writing it, ms per frame", "GPU finishes after the CPU, ms"], rows)
        R("The GPU is active at most %.0f%% of the frame%s." % (100 * tot / mean(e.ms(i) for i in idx), "; %d batches have no end stamp" % undone if undone else ""))
        R()
    if "gpum" in es:
        e = es["gpum"]
        tags = e.kv["gpu_tags"].split(",")
        g, m = e.words("gpu.bin"), e.words("gpum.bin")
        N = len(idx)
        acc = collections.defaultdict(lambda: [0.0] * 8)
        gp = collections.defaultdict(lambda: [0.0] * 4)
        nset = collections.Counter((i % 11) for i in idx)
        any_ = False
        for k in range(min(len(g) // 8, len(m) // 20)):
            ft, beg, iss, done = g[k * 8:k * 8 + 4]
            fr, tag, st = ft & 0xFFFF, tags[ft >> 16 & 0xFF], ft >> 24
            if not lo <= fr <= hi:
                continue
            v = acc[tag]
            v[0] += (iss - beg) & 0xFFFFFFFF
            v[1] += (done - beg) & 0xFFFFFFFF
            for j in range(6):   # running totals: this batch's part is the step from the one before
                v[2 + j] += (m[k * 20 + 4 + j] - m[k * 20 - 16 + j]) & 0xFFFFFFFF if k else 0
                any_ = any_ or m[k * 20 + 4 + j]
            for j in range(4):
                gp[tag, st][j] += m[k * 20 + j]
                any_ = any_ or m[k * 20 + j]
        R("The GPU drained after every batch (frame times of this pass mean nothing):")
        R()
        used = [t for t in tags if t in acc]
        f = 1e3 / TB / N
        R.table(["batch", "CPU writing, ms per frame", "until the GPU is done, ms per frame"], [[t, "%.2f" % (acc[t][0] * f), "%.2f" % (acc[t][1] * f)] for t in used])
        if any_:
            R("GPU counters per frame, by batch. Each pair of GP counters was read every 11th frame.")
            R()
            rows = [[nme] + ["{:,.0f}".format(gp[t, 0][j] / max(1, nset[0])) for t in used] for j, nme in enumerate(XF_NAMES)]
            for s in range(1, len(METRICS)):
                for j in (0, 1):
                    rows.append([METRICS[s][j]] + ["{:,.0f}".format(gp[t, s][j] / max(1, nset[s])) for t in used])
            rows += [["pixels: " + p if j < 5 else p] + ["{:,.0f}".format(acc[t][2 + j] * (4 if j < 5 else 1) / N) for t in used] for j, p in enumerate(PIX)]
            R.table(["counter"] + used, [r for r in rows if any(x != "0" for x in r[1:])])
        else:
            R("All GPU counters read 0%s." % (" (Dolphin does not have them)" if dol else ""))
            R()


def ab_report(R, entries, play, a):
    rows, base, series = [], {}, []
    for e in entries:
        p = play.get(e.tag, [""] * 10)
        lo = a.warm if e.n > a.warm + 60 else min(95, e.n // 2)
        t = [e.ms(i) for i in range(lo, e.n)]
        if not t:
            continue
        key = (p[1], p[2]) if p[1] else None
        opts = "%s/%s/%s/%s" % tuple((p[k] or "0") for k in (4, 5, 6, 7))
        d = ""
        if key and key in base:
            b = base[key]
            n = min(e.n, b.n)
            if n > lo:
                same = sum(e.f[i][15] == b.f[i][15] for i in range(lo, n))
                d = "%+.2f (%s)" % (mean(e.ms(i) - b.ms(i) for i in range(lo, n)), "same frames" if same == n - lo else "other timeline" if same < (n - lo) // 2 else "%d of %d frames same" % (same, n - lo))
        elif key and opts == "0/0/0/0" and e.mode == "truth":
            base[key] = e
            d = "reference"
        ins = sum(e.f[i][1] for i in range(lo, e.n)) if e.events[:1] == ["instr"] else 0
        cyc = sum(e.f[i][0] for i in range(lo, e.n)) * CYC
        rows.append([e.tag, e.mode, opts, len(t), "%.2f" % mean(t), "%.2f" % pct(t, 50), "%.2f" % pct(t, 95), "%.1f" % (1e3 / mean(t)),
                     "%.2f" % (cyc / ins) if ins else "-", d])
        if e.mode == "truth":
            series.append([e.tag] + ["%.1f" % mean(e.ms(i) for i in range(k, min(k + 100, e.n))) for k in range(100, min(e.n, 1300), 100)])
    R("## All entries")
    R()
    R("Options: relaxed timing / 3D at 30 fps / old GX draws / memory options. The last column compares with the first plain entry of the same scene, frame by frame.")
    R()
    R.table(["entry", "pass", "options", "frames", "mean ms", "p50", "p95", "fps", "cycles / instr.", "against the reference, ms"], rows, "lllrrrrrrl")
    R("Milliseconds per frame, by 100 frames from frame 100 on (truth passes):")
    R()
    w = max((len(s) for s in series), default=1)
    R.table(["entry"] + [str(100 * k) for k in range(1, w)], [s + [""] * (w - len(s)) for s in series])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--elf", required=True, help="the .elf of exactly the dol that ran")
    ap.add_argument("--playlist", help="for the options of each entry (default: playlist.txt in or next to the run folder)")
    ap.add_argument("-o", "--out", help="report file (default: stdout)")
    ap.add_argument("--warm", type=int, default=200, help="frames to leave out at the start of every entry (default 200; the state loads at 90)")
    ap.add_argument("--frames", type=int, default=0, help="frames to use after the warm-up (default: all that every pass has)")
    ap.add_argument("--min-ms", type=float, default=0.05, help="smallest function row (default 0.05 ms)")
    ap.add_argument("--top", type=int, default=40, help="game functions to list (default 40)")
    ap.add_argument("--tolerance", type=float, default=1.0, help="allowed difference between the rows and the truth pass, percent (default 1)")
    ap.add_argument("--title", default="Where the frame time goes")
    a = ap.parse_args()

    entries, bad = [], []
    for d in sorted(os.listdir(a.run), key=lambda d: os.path.getmtime(os.path.join(a.run, d))):
        p = os.path.join(a.run, d)
        if not os.path.isdir(p):
            continue
        if not os.path.exists(os.path.join(p, "entry.txt")):
            bad.append("%s: no entry.txt (the entry did not finish, or its logs could not be written)" % d)
            continue
        entries.append(Entry(p))
    if not entries:
        sys.exit("no entries in " + a.run)
    play, order = {}, []
    for c in (a.playlist, os.path.join(a.run, "playlist.txt"), os.path.join(a.run, "..", "playlist.txt")):
        if c and os.path.exists(c):
            for l in open(c, errors="replace"):
                l = l.strip()
                if l and l[0] != "#":
                    v = (l.split("|") + [""] * 10)[:10]
                    play[v[0]] = v
                    order.append(v[0])
            break
    if order:
        entries.sort(key=lambda e: order.index(e.tag) if e.tag in order else 999)
        bad += ["%s: no folder" % t for t in order if not os.path.isdir(os.path.join(a.run, t))]

    R = Report()
    R("# " + a.title)
    R()
    if any(e.kv.get("dolphin") == "1" for e in entries):
        R("**DOLPHIN DATA. This shows that the tools work. It says nothing about a Wii:** Dolphin has no caches, no stall or instruction counters and a much cheaper CPU model, and its GPU times belong to the PC.")
        R()
    log = os.path.join(a.run, "status.log")
    if os.path.exists(log):
        st = open(log, errors="replace").read().replace("\0", "")
        bad += [l for l in st.splitlines() if l.split(" ")[0] in ("ERROR", "CRASHED", "HANG", "QUIT", "RESUME")]
        if "ALL DONE" not in st:
            bad.append("the run did not reach its end")
    for b in bad:
        R("- **Problem:** " + b)
    if bad:
        R()
    elf = Elf(a.elf)
    wrong = sorted({e.kv.get("build", "?") for e in entries} - {elf.build})
    if wrong:
        sys.exit("%s is not the program that wrote these logs (build %s, logs %s)" % (a.elf, elf.build, ", ".join(wrong)))
    games = collections.OrderedDict()
    for e in entries:
        m = re.match(r"(.+)_(truth2?|sample|why\d|zones|gpum?)$", e.tag)
        if m:
            games.setdefault(m.group(1), {})[m.group(2)] = e
    for g, es in games.items():
        if "truth" in es:
            game_report(R, g, es, elf, a)
        else:
            R("## %s\n\nNo truth pass, so nothing to scale the others to.\n" % g)
    ab_report(R, entries, play, a)
    text = "\n".join(R.o) + "\n"
    if a.out:
        with open(a.out, "w") as f:
            f.write(text)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
