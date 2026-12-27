// -DGX_STREAM_CHECK: reads back the command stream the GPU gets and looks for what a real one hangs on (gx_stream_check.h).
#ifdef GX_STREAM_CHECK
#include <gccore.h>
#include <stdio.h>
#include <string.h>
#include "gx_stream_check.h"
#include "../harness/harness.h"
#include "../harness/harness_profile.h"

static u32 s_cp[256], s_xf[0x1100], s_bp[256];
static bool s_known[3];            // the GPU's registers were written at least once (CP descriptors, XF, BP)
static u32 s_rd, s_n[8], s_maxBatch, s_hits, s_cmdAt, s_bpMask = 0xFFFFFF;
static char s_msg[32][200];
static int s_msgN;
static struct { char key[28]; u32 n; } s_why[48];

#define HIT(key, ...) do { char _d[120]; snprintf(_d, sizeof(_d), __VA_ARGS__); hit(key, _d); } while (0)
static void hit(const char *key, const char *d)
{
	++s_hits;
	int i = 0;
	while (i < 47 && s_why[i].key[0] && strcmp(s_why[i].key, key)) ++i;
	if (!s_why[i].key[0]) snprintf(s_why[i].key, sizeof(s_why[i].key), "%s", key);
	if (s_why[i].n++ < 6 && s_msgN < 32) {
		snprintf(s_msg[s_msgN], sizeof(s_msg[0]), "gxstreamhit %s %s at=%08x", key, d, (unsigned)s_cmdAt);
		++s_msgN;
	}
}

// What is read: the FIFO's ring or a display list, uncached (the write-gather pipe wrote it past the cache).
struct Rd {
	u32 at, end, base, top;   // physical; base/top: the ring's limits (top 0: a list)
	bool over;
	u8 b()
	{
		if (at == end) { over = true; return 0; }
		const u8 v = *(vu8 *)(at | 0xC0000000);
		if (++at == top) at = base;
		return v;
	}
	u16 h() { const u16 a = b(); return (u16)(a << 8 | b()); }
	u32 w() { const u32 a = h(); return a << 16 | h(); }
};

static bool ramAt(u32 phys, u32 len) { return (phys < 0x01800000 && phys + len <= 0x01800000) || (phys >= 0x10000000 && phys + len <= 0x14000000); }

static u32 compSize(u32 fmt) { return fmt < 2 ? 1 : fmt < 4 ? 2 : 4; }
static u32 colSize(u32 fmt) { static const u8 k[8] = { 2, 3, 4, 2, 3, 4, 0, 0 }; return k[fmt]; }

static void draw(Rd &r, u8 op)
{
	const u32 n = r.h(), prim = op >> 3 & 7, vat = op & 7;
	const u32 lo = s_cp[0x50], hi = s_cp[0x60], a = s_cp[0x70 + vat], b = s_cp[0x80 + vat], c = s_cp[0x90 + vat];
	++s_n[1]; s_n[2] += n;
	static const u8 kMin[8] = { 4, 4, 3, 3, 3, 2, 2, 1 }, kMul[8] = { 4, 4, 3, 1, 1, 2, 1, 1 };
	if (!n || n < kMin[prim] || (kMul[prim] > 1 && n % kMul[prim])) HIT("count", "prim=%02x n=%u", op, (unsigned)n);
	u32 size = 0;
	for (u32 v = lo & 0x1FF; v; v >>= 1) size += v & 1;
	u32 cols = 0, tex = 0, nrm = 0;
	struct { u32 at, wide, arr, bytes; } idx[12]; u32 idxN = 0;
	const u32 posLen = (2 + (a & 1)) * compSize(a >> 1 & 7);
	#define ATTR(d, len, array) do { if ((d) == 1) size += (len); else if ((d) >= 2) { idx[idxN].at = size; idx[idxN].wide = (d) - 1; idx[idxN].arr = (array); idx[idxN++].bytes = (len); size += (d) - 1; } } while (0)
	const u32 pd = lo >> 9 & 3, nd = lo >> 11 & 3;
	if (!pd) HIT("nopos", "vcd=%08x", (unsigned)lo);
	ATTR(pd, posLen, 0);
	if (nd) { const bool nbt = a >> 9 & 1; nrm = nbt ? 2 : 1; ATTR(nd, (nbt ? 9 : 3) * compSize(a >> 10 & 7), 1); if (nbt && (a >> 31) && nd >= 2) size += 2 * (nd - 1); }
	for (int i = 0; i < 2; ++i) { const u32 d = lo >> (13 + 2 * i) & 3; if (d) { ++cols; ATTR(d, colSize(a >> (14 + 4 * i) & 7), 2 + i); } }
	for (int i = 0; i < 8; ++i) {
		const u32 d = hi >> (2 * i) & 3;
		if (!d) continue;
		++tex;
		static const struct { u8 reg, sh; } k[8] = { { 0, 21 }, { 1, 0 }, { 1, 9 }, { 1, 18 }, { 1, 27 }, { 2, 5 }, { 2, 14 }, { 2, 23 } };
		const u32 v = (k[i].reg == 0 ? a : k[i].reg == 1 ? b : c) >> k[i].sh;
		const u32 fmt = i == 4 ? (b >> 28 & 7) : (v >> 1 & 7);
		ATTR(d, (1 + (v & 1)) * compSize(fmt), 4 + i);
	}
	// the vertex parts CP sends, XF expects and BP rasterizes
	const u32 iv = s_xf[0x1008], ng = s_xf[0x103F] & 15, nc = s_xf[0x1009] & 3, gm = s_bp[0];
	if (s_known[1] && ((iv & 3) != cols || (iv >> 2 & 3) != nrm || (iv >> 4 & 15) != tex))
		HIT("invtx", "xf=%u/%u/%u cp=%u/%u/%u", (unsigned)(iv & 3), (unsigned)(iv >> 2 & 3), (unsigned)(iv >> 4 & 15), (unsigned)cols, (unsigned)nrm, (unsigned)tex);
	if ((gm & 15) != ng) HIT("texgens", "xf=%u bp=%u", (unsigned)ng, (unsigned)(gm & 15));
	if ((gm >> 4 & 7) != nc) HIT("colchans", "xf=%u bp=%u", (unsigned)nc, (unsigned)(gm >> 4 & 7));
	if (!cols && !tex && !nrm) HIT("posonly", "vcd=%08x n=%u", (unsigned)lo, (unsigned)n);
	if (!nc && !ng) HIT("nothing", "no colour channel and no coordinate");
	if (s_xf[0x1005] & 7) HIT("clipoff", "%08x", (unsigned)s_xf[0x1005]);
	const u32 stages = (gm >> 10 & 15) + 1, ind = gm >> 16 & 7;
	u32 used = 0;   // coordinates something samples with
	for (u32 s = 0; s < stages; ++s) {
		const u32 o = s_bp[0x28 + s / 2] >> (s & 1 ? 12 : 0);
		if ((o >> 6 & 1) && (o >> 3 & 7) >= ng) HIT("order", "stage=%u coord=%u gens=%u", (unsigned)s, (unsigned)(o >> 3 & 7), (unsigned)ng);
		if ((o >> 7 & 7) < 2 && (o >> 7 & 7) >= nc) HIT("ordercol", "stage=%u chan=%u of %u", (unsigned)s, (unsigned)(o >> 7 & 7), (unsigned)nc);
		if (o >> 6 & 1) {
			used |= 1u << (o >> 3 & 7);
			const u32 m = o & 7, q = (m >> 2) * 0x20 + (m & 3);
			const u32 ad = (s_bp[0x94 + q] & 0xFFFFFF) << 5;
			if (!ramAt(ad, 32)) HIT("texaddr", "map=%u addr=%08x", (unsigned)m, (unsigned)ad);
		}
		if (ind < 4 && (s_bp[0x10 + s] & 0x1FF) && (s_bp[0x10 + s] & 3) >= ind && (s_bp[0x10 + s] >> 4 & 7)) HIT("indstage", "stage=%u uses=%u of %u", (unsigned)s, (unsigned)(s_bp[0x10 + s] & 3), (unsigned)ind);
	}
	for (u32 s = 0; s < ind && s < 4; ++s) {
		const u32 o = s_bp[0x27] >> (6 * s);
		used |= 1u << (o >> 3 & 7);
		if ((o >> 3 & 7) >= ng) HIT("indorder", "ind=%u coord=%u gens=%u", (unsigned)s, (unsigned)(o >> 3 & 7), (unsigned)ng);
	}
	for (u32 g = 0; g < ng; ++g) {
		if (!(used >> g & 1)) continue;   // (a gap in the numbering: whatever the register still says)
		const u32 t = s_xf[0x1040 + g], ty = t >> 4 & 7, row = t >> 7 & 31;
		if (ty == 0 && ((row == 1 && !nrm) || (row >= 5 && row < 13 && row - 5 >= tex) || (row == 2 && !cols))) HIT("genrow", "gen=%u row=%u tex=%u", (unsigned)g, (unsigned)row, (unsigned)tex);
		if ((ty == 2 || ty == 3) && ty - 2 >= nc) HIT("gencol", "gen=%u chan=%u of %u", (unsigned)g, (unsigned)(ty - 2), (unsigned)nc);
	}
	const u32 tl = s_bp[0x20], br = s_bp[0x21];
	if ((tl >> 12 & 0x7FF) > (br >> 12 & 0x7FF) + 1 || (tl & 0x7FF) > (br & 0x7FF) + 1) HIT("scissor", "tl=%06x br=%06x", (unsigned)tl, (unsigned)br);
	for (u32 v = 0; v < n; ++v) {
		u32 at = 0, k = 0, f = 0;
		const u32 p0 = __builtin_popcount(lo & 0x1FF);
		while (at < size) {
			if (k < idxN && idx[k].at == at) {
				const u32 i = idx[k].wide == 2 ? r.h() : r.b(), e = (s_cp[0xA0 + idx[k].arr] & 0x1FFFFFFF) + i * s_cp[0xB0 + idx[k].arr];
				if (!ramAt(e, idx[k].bytes)) HIT("array", "arr=%u i=%u at=%08x", (unsigned)idx[k].arr, (unsigned)i, (unsigned)e);
				at += idx[k].wide; ++k;
				if (idx[k - 1].arr == 0 && (a >> 1 & 7) == 4 && ramAt(e, posLen))
					for (u32 q = 0; q < posLen; q += 4) { const u32 x = *(vu32 *)((e + q) | 0xC0000000); if ((x >> 23 & 255) > 127 + 24) HIT("vtxhuge", "%08x n=%u array", (unsigned)x, (unsigned)n); }
			} else {
				f = f << 8 | r.b(); ++at;
				if (pd == 1 && (a >> 1 & 7) == 4 && at > p0 && at <= p0 + posLen && !((at - p0) & 3) && (f >> 23 & 255) > 127 + 24) HIT("vtxhuge", "%08x n=%u v=%u prim=%02x", (unsigned)f, (unsigned)n, (unsigned)v, op);
			}
		}
		if (r.over) { HIT("short", "prim=%02x n=%u size=%u at vertex %u vcd=%08x/%08x", op, (unsigned)n, (unsigned)size, (unsigned)v, (unsigned)lo, (unsigned)hi); return; }
	}
}

static void bpWrite(u32 v)
{
	const u32 reg = v >> 24;
	u32 d = v & 0xFFFFFF;
	if (reg == 0xFE) { s_bpMask = d; return; }
	s_bp[reg] = (s_bp[reg] & ~s_bpMask) | (d & s_bpMask); s_bpMask = 0xFFFFFF; d = s_bp[reg];
	s_known[2] = true;
	if (reg == 0x52) {   // EFB copy
		const u32 x = s_bp[0x49] & 0x3FF, y = s_bp[0x49] >> 10 & 0x3FF, w = (s_bp[0x4A] & 0x3FF) + 1, h = (s_bp[0x4A] >> 10 & 0x3FF) + 1, ad = (s_bp[0x4B] & 0xFFFFFF) << 5;
		++s_n[3];
		if (x + w > 640 || y + h > 528) HIT("copyrect", "%u,%u %ux%u", (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h);
		if ((x | y) & 1 || (w | h) & 1) HIT("copyodd", "%u,%u %ux%u", (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h);
		if (!ramAt(ad, (s_bp[0x4D] & 0x3FF) << 5)) HIT("copyaddr", "%08x stride=%u", (unsigned)ad, (unsigned)(s_bp[0x4D] & 0x3FF));
		if (!(s_bp[0x4D] & 0x3FF)) HIT("copystride", "w=%u", (unsigned)w);
	}
	if (reg == 0x65) { const u32 ad = (s_bp[0x64] & 0xFFFFFF) << 5, len = (d >> 10 & 0x7FF) << 5; ++s_n[4]; if (!ramAt(ad, len) || !len) HIT("tlut", "%08x len=%u", (unsigned)ad, (unsigned)len); }
}

static void run(Rd &r, int depth)
{
	while (r.at != r.end && !r.over) {
		s_cmdAt = r.at;
		const u8 op = r.b();
		if (op == 0x00 || op == 0x48) continue;
		++s_n[0];
		if (op == 0x08) { const u32 g = r.b(), v = r.w(); if (!r.over) { s_cp[g] = v; s_known[0] = true; } if ((g < 0x30 && g != 0x20) || g >= 0xC0) HIT("cpreg", "%02x=%08x", (unsigned)g, (unsigned)v); }   // (0x20: GX_Init's)
		else if (op == 0x10) {
			const u32 c = r.w(), n = (c >> 16 & 0xFFFF) + 1, a = c & 0xFFFF;
			if (n > 16 || !((a < 0x700) || (a >= 0x1000 && a + n <= 0x1058))) HIT("xfload", "addr=%04x n=%u", (unsigned)a, (unsigned)n);
			for (u32 i = 0; i < n && !r.over; ++i) { const u32 v = r.w(); if (a + i < 0x1100) s_xf[a + i] = v; if ((v >> 23 & 255) == 255 && (a < 0x500 || (a >= 0x101A && a < 0x1027))) HIT("xfnan", "addr=%04x n=%u v=%08x", (unsigned)(a + i), (unsigned)n, (unsigned)v); }
			s_known[1] = true;
		}
		else if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) {
			const u32 c = r.w(), arr = 12 + (op >> 3 & 3), e = (s_cp[0xA0 + arr] & 0x1FFFFFFF) + (c >> 16) * s_cp[0xB0 + arr];
			if (!ramAt(e, ((c >> 12 & 15) + 1) * 4)) HIT("xfidx", "arr=%u at=%08x", (unsigned)arr, (unsigned)e);
		}
		else if (op == 0x40) {
			const u32 a = r.w(), n = r.w();
			++s_n[5];
			if (depth || (a | n) & 31 || !n || !ramAt(a & 0x1FFFFFFF, n)) { HIT("list", "%08x n=%u depth=%d", (unsigned)a, (unsigned)n, depth); continue; }
			Rd l = { a & 0x1FFFFFFF, (a & 0x1FFFFFFF) + n, 0, 0, false };
			run(l, 1);
			if (l.over) HIT("listend", "%08x n=%u", (unsigned)a, (unsigned)n);
		}
		else if (op == 0x61) { const u32 v = r.w(); if (!r.over) bpWrite(v); }
		else if (op & 0x80) draw(r, op);
		else { HIT("opcode", "%02x depth=%d", op, depth); return; }
	}
}

void gxStreamCheckFence()
{
	const u32 base = *(vu32 *)0xCC00300C & 0x1FFFFFFF, top = (*(vu32 *)0xCC003010 & 0x1FFFFFE0) + 32;   // (the end register names the last word)
	const u32 wr = *(vu32 *)0xCC003014 & 0x1FFFFFE0;
	if (!s_rd) s_rd = base;
	const u32 len = wr >= s_rd ? wr - s_rd : wr + (top - base) - s_rd;
	if (len > s_maxBatch) s_maxBatch = len;
	Rd r = { s_rd, wr, base, top, false };
	run(r, 0);
	if (r.over) HIT("batchend", "rd=%08x wr=%08x base=%08x top=%08x", (unsigned)s_rd, (unsigned)wr, (unsigned)base, (unsigned)top);
	s_rd = wr;
	++s_n[6];
}

void gxStreamCheckTick()
{
	static u32 f;
	for (int i = 0; i < s_msgN; ++i) harness_profile_emitf("%s", s_msg[i]);
	s_msgN = 0;
	if (++f % 60) return;
	harness_profile_emitf("gxstream frame=%u cmds=%u draws=%u verts=%u copies=%u tluts=%u lists=%u fences=%u maxbatch=%u hits=%u", (unsigned)f, (unsigned)s_n[0], (unsigned)s_n[1],
	                      (unsigned)s_n[2], (unsigned)s_n[3], (unsigned)s_n[4], (unsigned)s_n[5], (unsigned)s_n[6], (unsigned)s_maxBatch, (unsigned)s_hits);
	s_maxBatch = 0;
	for (int i = 0; i < 48 && s_why[i].key[0]; ++i) harness_profile_emitf("gxstream why %s n=%u", s_why[i].key, (unsigned)s_why[i].n);
}
#endif
