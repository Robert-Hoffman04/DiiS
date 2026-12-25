// -DGX_RACE_CHECK: CPU writes to memory queued GX commands still read (see gx_race_check.h).
#ifdef GX_RACE_CHECK
#include <gccore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ogc/machine/processor.h>   // _CPU_ISR_Disable/Restore
#include "gx_race_check.h"
#include "gx_fence.h"
#include "../harness/harness.h"
#include "../harness/harness_profile.h"

extern "C" {
void __real_GX_LoadTexObj(GXTexObj *obj, u8 mapid);
void __real_GX_LoadTlut(GXTlutObj *obj, u32 name);
void __real_GX_CallDispList(void *list, u32 n);
void __real_GX_BeginDispList(void *list, u32 size);
u32 __real_GX_EndDispList(void);
void __real_GX_CopyTex(void *dest, u8 clear);
void __real_GX_SetTexCopyDst(u16 w, u16 h, u32 fmt, u8 mipmap);
void __real_GX_InvalidateTexAll(void);
void __real_GX_DrawDone(void);
void __wrap_GX_LoadTexObj(GXTexObj *obj, u8 mapid);
void __wrap_GX_LoadTlut(GXTlutObj *obj, u32 name);
void __wrap_GX_CallDispList(void *list, u32 n);
void __wrap_GX_BeginDispList(void *list, u32 size);
u32 __wrap_GX_EndDispList(void);
void __wrap_GX_CopyTex(void *dest, u8 clear);
void __wrap_GX_SetTexCopyDst(u16 w, u16 h, u32 fmt, u8 mipmap);
void __wrap_GX_InvalidateTexAll(void);
void __wrap_GX_DrawDone(void);
}

struct Range {
	const u8 *p; u32 len, hash;
	u32 inv;             // s_inv at the load (TMEM contents are dropped when it moves on)
	u16 tok;             // the fence that covers it; 0: not fenced yet
	char kind;           // 't' texels, 'p' TLUT, 'd' display list
	const void *site;
};
static const int kCap = 4096, kDlCap = 2048;
static Range s_r[kCap];   // issued, not waited for (all users hold vidmutex or are the emulation thread)
static int s_n;
static struct { const u8 *p; u32 len; u16 tok; } s_c[256];   // EFB copies the GPU may still be writing
static int s_cn;
static struct { const u8 *p; u32 len; char kind; const void *site; } s_dl[kDlCap];   // what the last recorded list loads
static int s_dlN;
static const void *s_dlBuf;
static bool s_rec;
static u32 s_inv, s_copyBytes, s_loads, s_checked, s_race, s_stale, s_full, s_hits, s_flush;
// Hits wait here for the tick: the harness transport flushes buffers itself.
static char s_msg[32][160];
static int s_msgN;
#define HIT(...) do { if (s_msgN < 32) { snprintf(s_msg[s_msgN], sizeof(s_msg[0]), __VA_ARGS__); ++s_msgN; } } while (0)
static lwp_t s_emu = LWP_THREAD_NULL;

// (GX_GetTexBufferSize counts the CI formats as 16 bpp)
static u32 texBytes(u32 w, u32 h, u32 fmt)
{
	const u32 f = fmt & 0xF;   // of a copy format too: the low nibble is the texel size's
	const u32 bpp = (f == GX_TF_I4 || f == GX_TF_CI4 || f == GX_TF_CMPR) ? 4 : f == GX_TF_RGBA8 ? 32 :
	                (f == GX_TF_I8 || f == GX_TF_IA4 || f == GX_TF_CI8 || f == 7) ? 8 : 16;
	const u32 bw = bpp == 4 ? 8 : bpp == 8 ? 8 : 4, bh = bpp == 4 ? 8 : 4;
	return ((w + bw - 1) & ~(bw - 1)) * ((h + bh - 1) & ~(bh - 1)) * bpp / 8;
}

static u32 hashOf(const u8 *p, u32 len)
{
	const u32 *w = (const u32 *)p;
	u32 h = 2166136261u;
	for (u32 i = 0; i < len / 4; ++i) h = (h ^ w[i]) * 16777619u;
	return h;
}

// What TMEM may hold: the last load of each texture / TLUT, whoever issued it (the present quads too).
// ver: EFB copies made into the range so far (its content while it is the GPU's); else the CPU's hash.
static struct Tmem { const u8 *p; u32 len, inv, ver, hash; const void *site; } s_t[512];
static u32 s_tmem, s_tmemHits, s_presentLoads;
static const u8 *s_present[2];
static struct { const u8 *p; u32 len, ver; } s_cv[512];   // copy targets
static u32 copyVer(const u8 *p, u32 len)
{
	u32 v = 0;
	for (int i = 0; i < 512 && s_cv[i].p; ++i) if (s_cv[i].p < p + len && p < s_cv[i].p + s_cv[i].len) v += s_cv[i].ver;
	return v;
}
static void tmemLoad(const u8 *p, u32 len, char kind, const void *site)
{
	u32 level;
	const u32 ver = copyVer(p, len), h = ver ? 0 : hashOf(p, len);
	_CPU_ISR_Disable(level);
	Tmem *e = &s_t[0];
	for (int i = 0; i < 512; ++i) {
		if (s_t[i].p == p && s_t[i].len == len) { e = &s_t[i]; break; }
		if (s_t[i].inv < e->inv) e = &s_t[i];   // the one loaded longest ago
	}
	if (e->p == p && e->len == len && e->inv == s_inv && (e->ver != ver || e->hash != h)) {
		++s_tmem;
		if (s_tmemHits++ < 16) HIT("gxracehit tmem %c %p len=%u %s site=%p,%p", kind, p, (unsigned)len, ver ? "copy" : "cpu", e->site, site);
	}
	e->p = p; e->len = len; e->inv = s_inv; e->ver = ver; e->hash = h; e->site = site;
	if (p == s_present[0] || p == s_present[1]) ++s_presentLoads;
	_CPU_ISR_Restore(level);
}
void gxRaceCheckPresent(const void *top, const void *bottom) { s_present[0] = (const u8 *)top; s_present[1] = (const u8 *)bottom; }

static void add(const u8 *p, u32 len, char kind, const void *site)
{
	u32 level;
	if (kind != 'd') tmemLoad(p, len, kind, site);
	_CPU_ISR_Disable(level);
	++s_loads;
	bool have = false;
	for (int i = 0; i < s_cn && !have; ++i) have = s_c[i].p < p + len && p < s_c[i].p + s_c[i].len;   // GPU-written: ordered by the FIFO
	for (int i = s_n - 1; i >= 0 && !have; --i)
		have = s_r[i].tok == 0 && s_r[i].p == p && s_r[i].len == len && s_r[i].inv == s_inv && s_r[i].kind == kind;
	if (!have && s_n == kCap) { ++s_full; have = true; }
	_CPU_ISR_Restore(level);
	if (have) return;
	const u32 h = hashOf(p, len);
	_CPU_ISR_Disable(level);
	if (s_n < kCap) {
		Range &r = s_r[s_n++];
		r.p = p; r.len = len; r.kind = kind; r.site = site; r.tok = 0; r.inv = s_inv; r.hash = h;
		if (kind != 'd')
			for (int i = 0; i < s_n - 1; ++i)
				if (s_r[i].p == p && s_r[i].len == len && s_r[i].inv == s_inv && s_r[i].hash != h) {
					if (s_stale++ < 8) HIT("gxracehit stale %c %p len=%u site=%p,%p", kind, p, (unsigned)len, s_r[i].site, site);
					break;
				}
	}
	_CPU_ISR_Restore(level);
}

static void copied(const u8 *a, u32 len)
{
	const u8 *b = a + len;
	u32 level;
	_CPU_ISR_Disable(level);
	int w = 0;
	for (int i = 0; i < s_n; ++i)
		if (s_r[i].p >= b || s_r[i].p + s_r[i].len <= a) s_r[w++] = s_r[i];
	s_n = w;
	w = 0;
	while (w < 512 && s_cv[w].p && !(s_cv[w].p == a && s_cv[w].len == len)) ++w;
	if (w < 512) { s_cv[w].p = a; s_cv[w].len = len; ++s_cv[w].ver; } else ++s_full;
	if (s_cn < 256) { s_c[s_cn].p = a; s_c[s_cn].len = len; s_c[s_cn].tok = 0; ++s_cn; }
	else ++s_full;
	_CPU_ISR_Restore(level);
}

// What memory holds, for a cache that never writes a line back by itself (the Wii's 256 KB second level
// comes close, Dolphin's emulated 32 KB one does not): the hash of each 32-byte line when it was last
// flushed or stored. The GPU reading a line that has changed since, or was never pushed out, counts.
// Lines an EFB copy wrote are the GPU's until the CPU's next flush.
static const u32 kLines = 1u << 19;
static struct Line { u32 addr, hash; } *s_line;
static u32 s_lineN, s_lag, s_lagHits, s_lagLines, s_lagNever;
static const u32 kGpuLine = 0;
static Line *lineAt(u32 a, bool add)
{
	if (!s_line) {
		if (!add || !(s_line = (Line *)calloc(kLines, sizeof(Line)))) return NULL;
	}
	u32 k = (a >> 5) * 0x9E3779B1u >> 13;
	while (s_line[k].addr && s_line[k].addr != a) k = (k + 1) & (kLines - 1);
	if (s_line[k].addr) return &s_line[k];
	if (!add) return NULL;
	if (s_lineN > kLines * 7 / 8) { ++s_full; return NULL; }
	++s_lineN;
	s_line[k].addr = a;
	return &s_line[k];
}
static inline u32 lineHash(u32 a) { const u32 h = hashOf((const u8 *)a, 32); return h == kGpuLine ? 1 : h; }
static void linesOut(const void *p, u32 len, bool gpu)
{
	if (!len) return;
	for (u32 a = (u32)p & ~31u; a < (u32)p + len; a += 32) {
		u32 level;
		_CPU_ISR_Disable(level);
		if (Line *l = lineAt(a, true)) l->hash = gpu ? kGpuLine : lineHash(a);
		_CPU_ISR_Restore(level);
	}
}
void gxRaceCheckStore(const void *line) { linesOut(line, 32, false); }
static void stored(const void *p, u32 len, char kind, const void *site)
{
	u32 bad = 0, never = 0, first = 0;
	for (u32 a = (u32)p & ~31u; a < (u32)p + len; a += 32) {
		const Line *const l = lineAt(a, false);
		++s_lagLines;
		if (l && (l->hash == kGpuLine || l->hash == lineHash(a))) continue;
		if (!l) ++never;
		if (!bad++) first = a;
	}
	if (!bad) return;
	++s_lag; s_lagNever += never == bad;
	if (s_lagHits++ < 48) HIT("gxracehit lag %c %p len=%u lines=%u never=%u first=%08x site=%p", kind, p, (unsigned)len, (unsigned)bad, (unsigned)never, (unsigned)first, site);
}
void gxRaceCheckStored(const void *p, u32 len, char kind) { stored(p, len, kind, __builtin_return_address(0)); }

static void load(const u8 *p, u32 len, char kind, const void *site)
{
	if (s_rec && s_dlN < kDlCap) { s_dl[s_dlN].p = p; s_dl[s_dlN].len = len; s_dl[s_dlN].kind = kind; s_dl[s_dlN].site = site; ++s_dlN; }
	add(p, len, kind, site);
}

void gxRaceCheckRead(const void *p, u32 len) { stored(p, len, 'v', __builtin_return_address(0)); load((const u8 *)p, len & ~3u, 'd', __builtin_return_address(0)); }

void gxRaceCheckFence(u16 t)
{
	for (int i = 0; i < s_n; ++i) if (!s_r[i].tok) s_r[i].tok = t;
	for (int i = 0; i < s_cn; ++i) if (!s_c[i].tok) s_c[i].tok = t;
}

// all: the GPU is idle. Only the emulation thread's waits count: draw_thread's say nothing about
// what the emulation thread may write.
static void waited(u16 t, bool all)
{
	if (s_emu == LWP_THREAD_NULL || LWP_GetSelf() != s_emu) return;
	int w = 0;
	for (int i = 0; i < s_n; ++i) {
		Range &r = s_r[i];
		if (!all && (!r.tok || (s16)(u16)(t - r.tok) < 0)) { s_r[w++] = r; continue; }
		++s_checked;
		if (hashOf(r.p, r.len) != r.hash) {
			++s_race;
			if (s_hits++ < 48)
				HIT("gxracehit race %c %p len=%u tok=%u waited=%u site=%p", r.kind, r.p, (unsigned)r.len, r.tok, t, r.site);
		}
	}
	s_n = w;
	w = 0;
	for (int i = 0; i < s_cn; ++i)
		if (!all && (!s_c[i].tok || (s16)(u16)(t - s_c[i].tok) < 0)) s_c[w++] = s_c[i];
	s_cn = w;
}
void gxRaceCheckWaited(u16 t)
{
	s_emu = LWP_GetSelf();   // gxFenceWait's only caller
	if (t) waited(t, false);
}

void gxRaceCheckPresented(u16 t, const void *p, u32 len)
{
	int w = 0;
	for (int i = 0; i < s_n; ++i) {
		const Range &r = s_r[i];
		if (r.p < (const u8 *)p || r.p >= (const u8 *)p + len || !r.tok || (s16)(u16)(t - r.tok) < 0) { s_r[w++] = r; continue; }
		++s_checked;
		if (hashOf(r.p, r.len) != r.hash) { ++s_race; HIT("gxracehit present race %c %p tok=%u waited=%u", r.kind, r.p, r.tok, t); }
	}
	s_n = w;
}

void __wrap_GX_LoadTexObj(GXTexObj *obj, u8 mapid)
{
	__real_GX_LoadTexObj(obj, mapid);
	const u8 *const p = (const u8 *)MEM_PHYSICAL_TO_K0(GX_GetTexObjData(obj));
	const u32 len = texBytes(GX_GetTexObjWidth(obj), GX_GetTexObjHeight(obj), GX_GetTexObjFmt(obj));
	stored(p, len, 't', __builtin_return_address(0));
	load(p, len, 't', __builtin_return_address(0));
}

void __wrap_GX_LoadTlut(GXTlutObj *obj, u32 name)
{
	__real_GX_LoadTlut(obj, name);
	const u32 *v = (const u32 *)obj;   // GX_InitTlutObj: fmt, 0x64000000 | addr >> 5, entries (u16)
	const u8 *const p = (const u8 *)MEM_PHYSICAL_TO_K0((v[1] & 0x00FFFFFF) << 5);
	stored(p, (v[2] >> 16) * 2, 'p', __builtin_return_address(0));
	load(p, (v[2] >> 16) * 2, 'p', __builtin_return_address(0));
}

void __wrap_GX_BeginDispList(void *list, u32 size)
{
	__real_GX_BeginDispList(list, size);
	s_rec = true; s_dlN = 0; s_dlBuf = list;
}

u32 __wrap_GX_EndDispList(void)
{
	s_rec = false;
	return __real_GX_EndDispList();
}

void __wrap_GX_CallDispList(void *list, u32 n)
{
	__real_GX_CallDispList(list, n);
	if (list == s_dlBuf) {
		for (int i = 0; i < s_dlN; ++i) {
			if (s_dl[i].kind == 'c') copied(s_dl[i].p, s_dl[i].len);
			else if (s_dl[i].kind == 'i') ++s_inv;
			else add(s_dl[i].p, s_dl[i].len, s_dl[i].kind, s_dl[i].site);
		}
		DCInvalidateRange(list, n);   // the write-gather pipe wrote it, not the cache
	}
	load((const u8 *)list, n, 'd', __builtin_return_address(0));
}

void __wrap_GX_SetTexCopyDst(u16 w, u16 h, u32 fmt, u8 mipmap)
{
	__real_GX_SetTexCopyDst(w, h, fmt, mipmap);
	s_copyBytes = texBytes(w, h, fmt >= (u32)GX_CTF_R8 && fmt <= (u32)GX_CTF_B8 ? (u32)GX_TF_I8 : fmt);   // (their low nibbles are other formats')
}

void __wrap_GX_CopyTex(void *dest, u8 clear)
{
	__real_GX_CopyTex(dest, clear);
	const u8 *a = (const u8 *)dest;
	if (s_rec && s_dlN < kDlCap) { s_dl[s_dlN].p = a; s_dl[s_dlN].len = s_copyBytes; s_dl[s_dlN].kind = 'c'; ++s_dlN; }
	copied(a, s_copyBytes);
	linesOut(a, s_copyBytes, true);
}

// The write itself, named: a flush of a range still in use whose contents changed.
static void flushed(const u8 *p, u32 len, const char *file, int line, const void *ra)
{
	if (s_emu == LWP_THREAD_NULL || LWP_GetSelf() != s_emu) return;
	for (int i = 0; i < s_n; ++i) {
		Range &r = s_r[i];
		if (r.p >= p + len || r.p + r.len <= p || hashOf(r.p, r.len) == r.hash) continue;
		if (s_flush++ < 48)
			HIT("gxracehit write %c %p len=%u tok=%u next=%u load=%p at %s:%d %p+%u ra=%p", r.kind, r.p, (unsigned)r.len, r.tok, g_gxFenceNext, r.site, strrchr(file, '/') ? strrchr(file, '/') + 1 : file, line, p, (unsigned)len, ra);
	}
}
#undef DCFlushRange
#undef DCInvalidateRange
void gxRaceCheckInval(void *p, u32 len) { DCInvalidateRange(p, len); linesOut(p, len, true); }
void gxRaceCheckFlush(void *p, u32 len, const char *file, int line) { flushed((const u8 *)p, len, file, line, __builtin_return_address(0)); DCFlushRange(p, len); linesOut(p, len, false); }

void __wrap_GX_InvalidateTexAll(void)
{
	__real_GX_InvalidateTexAll();
	if (s_rec && s_dlN < kDlCap) s_dl[s_dlN++].kind = 'i';   // (and again when the list is called)
	++s_inv;
}
void __wrap_GX_DrawDone(void) { __real_GX_DrawDone(); waited(0, true); }

void gxRaceCheckTick(void)
{
	for (int i = 0; i < s_msgN; ++i) harness_profile_emitf("%s", s_msg[i]);
	s_msgN = 0;
	// A game that rewrites nothing never waits (gxDsBWaitLast): before the tables fill up, what the GPU
	// really is through with is checked and dropped.
	if (s_n > kCap / 2 || s_cn > 128) { s_emu = LWP_GetSelf(); waited(GX_GetDrawSync(), false); }
	static u32 s_tick;
	if (++s_tick % 60) return;
	harness_profile_emitf("gxrace loads=%u checked=%u open=%d full=%u race=%u write=%u stale=%u tmem=%u present=%u lag=%u never=%u lines=%u", (unsigned)s_loads, (unsigned)s_checked, s_n,
	                      (unsigned)s_full, (unsigned)s_race, (unsigned)s_flush, (unsigned)s_stale, (unsigned)s_tmem, (unsigned)s_presentLoads, (unsigned)s_lag, (unsigned)s_lagNever, (unsigned)s_lagLines);
}
#endif
