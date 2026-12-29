// DS Engine B (sub screen) instance of the GX 2D compositor. The whole body lives
// in gx_ds_engine_impl.inc (shared with Engine A, see the header there); this file
// just selects the core and the public names. Behaviour is the tasks 7-11 code.
#define GXDS_CORE 1
#define GXDS_SCREEN SubScreen
#define GXDS_API(n) gxDsEngineB##n
#define GXDS_PLAN g_dsBFramePlan
#define GXDS_REGS g_dsBBandRegs
#define GXDS_TAG "dsb"
#ifdef DSB_FORCE_CPU
#define GXDS_FORCE_CPU 1
#endif
#include <math.h>
#include "../texcache.h"
#include "gx_ds_engine_impl.inc"

// Shared write-funnel entry points (declared in gx_ds_engineb_render.h): one call from
// MMU.cpp / GPU.cpp tags both engines' dirty plans.
// ---------------------------------------------------------------------------------------------
// Queue item 13j: deferred CPU line rendering -- barrier dispatch (see gx_ds_engine_impl.inc).
// ---------------------------------------------------------------------------------------------
u32 g_gxDsLazyPend = 0;
u32 g_gxDsLazyOn = 0;

// Which LCDC 16KB pages (MMU.ARM9_LCD, 41 of them) can be read by which engine's 2D compositor:
// the pages behind its BG and OBJ windows (vram_arm9_map) plus the extended BG / OBJ palette
// slots (MMU.ExtPal / ObjExtPal point straight into ARM9_LCD). A superset of any bake's/line's
// real read set, so a write that misses this map cannot change a deferred line. Recomputed
// lazily after a VRAMCNT write (which is itself a barrier), before the next VRAM query.
static u8 s_lzVis[48];        // bit 0 = Engine A, bit 1 = Engine B
static u8 s_lzVisCls[2][48];  // per engine: bit 0 = backs a BG, bit 1 = sprites, bit 2 = an extended palette
static bool s_lzVisDirty = true;

static void gxDsLzVisMark(int e, const u8 *p, u32 len)
{
	const s32 off = (s32)(p - MMU.ARM9_LCD);
	if (p < MMU.ARM9_LCD || off >= 0xA4000) return;
	for (u32 pg = (u32)off >> 14; pg <= ((u32)off + len - 1) >> 14 && pg < 41; ++pg)
		{ s_lzVis[pg] |= (u8)(1u << e); s_lzVisCls[e][pg] |= 4; }
}

static void gxDsLzVisRecompute()
{
	memset(s_lzVis, 0, sizeof(s_lzVis));
	memset(s_lzVisCls, 0, sizeof(s_lzVisCls));
	for (int e = 0; e < 2; ++e) {
		const int bg = e ? VRAM_PAGE_BBG : VRAM_PAGE_ABG, obj = e ? VRAM_PAGE_BOBJ : VRAM_PAGE_AOBJ;
		for (int i = 0; i < 128; ++i) {
			u32 lp = vram_arm9_map[bg + i];
			if (lp < 41) { s_lzVis[lp] |= (u8)(1u << e); s_lzVisCls[e][lp] |= 1; }
			lp = vram_arm9_map[obj + i];
			if (lp < 41) { s_lzVis[lp] |= (u8)(1u << e); s_lzVisCls[e][lp] |= 2; }
		}
		for (int i = 0; i < 4; ++i)
			if (MMU.ExtPal[e][i]) gxDsLzVisMark(e, MMU.ExtPal[e][i], 8192);
		if (MMU.ObjExtPal[e][0]) gxDsLzVisMark(e, MMU.ObjExtPal[e][0], 8192);
	}
	s_lzVisDirty = false;
}

void gxDsLazyFlushAll() { gxDsEngineALazyBarrier(0); gxDsEngineBLazyBarrier(0); }

// Task vramcnt: which engines' BG / OBJ / extended-palette slots VRAMCNT byte `cnt` of bank `block`
// (0x04000240 + block; 7 = WRAMCNT) maps into, bit 0 = Engine A, bit 1 = Engine B, per
// MMU_VRAMmapRefreshBank's table. Disabled, LCDC, texture / texture palette and ARM7 mappings feed
// neither; an unsupported MST value counts as both.
static u32 gxDsLzBankSees(u32 block, u8 cnt)
{
	if (!(cnt & 0x80) || block == 7) return 0;
	const u32 mst = cnt & 7;
	switch (block) {
	case 0: case 1: return (mst & 3) == 1 || (mst & 3) == 2 ? 1u : 0u;              // A, B: ABG / AOBJ
	case 2: case 3: return mst == 1 ? 1u : mst == 4 ? 2u : mst <= 3 ? 0u : 3u;      // C, D: ABG / BBG or BOBJ
	case 4:         return mst == 1 || mst == 2 || mst == 4 ? 1u : mst <= 3 ? 0u : 3u;  // E: ABG / AOBJ / A BG ext pal
	case 5: case 6: return mst == 1 || mst == 2 || mst == 4 || mst == 5 ? 1u : mst <= 3 ? 0u : 3u;  // F, G: + A OBJ ext pal
	default:        return (mst & 3) ? 2u : 0u;                                     // H: BBG / B BG ext pal; I: BBG / BOBJ / B OBJ ext pal
	}
}

// MMU_VRAMmapControl, before bank `block` is remapped from `oldCnt` to `newCnt`. A remap during a
// visible frame changes what the CPU compositor reads from that line on, whereas the GX pass bakes
// the frame-final mapping: an engine whose slots the bank leaves or enters takes it like a data
// write (flush + its GX pass bails). Task vramcnt: an engine whose slots the bank feeds neither
// before nor after is untouched (MKDS / PH move the 3D texture banks to LCDC for a DMA upload and
// back mid-frame): the rest of the map is rebuilt identically, so its pending lines would render
// the same. Engine A's display capture writes (source B / display mode 2 read) banks A-D by number
// whatever they are mapped as, so it keeps the barrier for those while capture or mode 2 is on.
void gxDsLazyVramRemapped(u32 block, u8 oldCnt, u8 newCnt)
{
	s_lzVisDirty = true;
	if (!g_gxDsLazyOn || oldCnt == newCnt) return;
#ifndef DSLZ_MUTATE_VRAMCNT   // mutation: no VRAMCNT remap is a barrier (the BG-bank fixture must FAIL)
	u32 m = gxDsLzBankSees(block, oldCnt) | gxDsLzBankSees(block, newCnt);
#else
	u32 m = 0;
#endif
#ifndef DSLZ_MUTATE_VRAMCNTCAP   // mutation: capture / mode 2 do not keep the barrier (lz_c35 frame f % 4 == 2 must FAIL)
	if (block < 4) {
		const GPU *g = MainScreen.gpu;
		if (g->dispCapCnt.enabled || (g->dispCapCnt.val & 0x80000000u) || g->dispMode == 2) m |= 1;
	}
#endif
	if (m & 1) gxDsEngineALazyBarrier(1);
	if (m & 2) gxDsEngineBLazyBarrier(1);
}

// Register / remap writes (adr = 0x04xxxxxx, called before the write lands).
void gxDsLazyIoWriteSlow(u32 adr, u32 size)
{
	if ((adr & 0xFFFFEF80u) == 0x04000000u) {
		// 0x04000000.. = Engine A, 0x04001000.. = Engine B. DISPSTAT/VCOUNT (0x04-0x07) and DISP3DCNT
		// (0x60-0x63) are not compositor state.
		const u32 off = adr & 0x7Fu;
		if (off < 4 || (off >= 8 && off < 0x60) || (off >= 0x64 && off < 0x70)) {
			// Task 2d-bails-1: BGxCNT (0x08-0x0F) and BLDCNT / BLDALPHA / BLDY (0x50-0x57) become a
			// pending-line segment instead of a flush where possible (writes are size-aligned, so
			// they stay inside their 8-byte range). Task 2d-bails-2: so do the scroll, affine and
			// window registers (0x10-0x4B); a 16/32-bit BGxX/BGxY write reloads that latch, an 8-bit
			// one (the running value poked without a reload) keeps the flush.
			if ((off >= 0x08 && off < 0x4C) || (off >= 0x50 && off < 0x58)) {
				const bool latch = (off >= 0x28 && off < 0x30) || (off >= 0x38 && off < 0x40);
#ifndef DSB_MUTATE_LZSEG2   // mutation: only the 2d-bails-1 registers become segments
				const bool seg = !(latch && size == 1);
#else
				const bool seg = (off < 0x10 || off >= 0x50);
#endif
				const u32 reload = latch ? (1u << (((off >> 2) & 1) + (off >= 0x38 ? 2 : 0))) : 0u;
#ifndef DSLZ_MUTATE_SCROLLONLY   // mutation / A-B: affine writes take full segments (4 a frame), as before
				const bool compact = off >= 0x10 && off < 0x40;
#else
				const bool compact = off >= 0x10 && off < 0x20;
#endif
				if (seg && ((adr & 0x1000u) ? gxDsEngineBLazySegWrite(reload, compact) : gxDsEngineALazySegWrite(reload, compact)))
					return;
			} else if (off < 4) {
				// Task 2d-bails-3: DISPCNT, a segment too (with GPU_setVideoProp's derived state).
#ifdef DSLZ_STATS
				if (adr & 0x1000u) gxDsEngineBLazyStatDc(); else gxDsEngineALazyStatDc();
#endif
				if ((adr & 0x1000u) ? gxDsEngineBLazySegWrite(0, false) : gxDsEngineALazySegWrite(0, false))
					return;
			}
#ifdef DSLZ_STATS
			if (adr & 0x1000u) gxDsEngineBLazyStatIo(off); else gxDsEngineALazyStatIo(off);
#endif
			if (adr & 0x1000u) gxDsEngineBLazyBarrier(0); else gxDsEngineALazyBarrier(0);
		}
		return;
	}
	// VRAMCNT_A..I: MMU_VRAMmapControl calls gxDsLazyVramRemapped per bank (it knows the old and new value).
	if ((adr & ~3u) == 0x04000304u) {        // POWCNT1: screen swap / engine enables
#ifdef DSLZ_STATS
		gxDsEngineALazyStatIo(0x7C); gxDsEngineBLazyStatIo(0x7C);
#endif
		if (gxOldDraws() & kGxOldSwap) gxDsLazyFlushAll();   // (else no barrier: a pending line keeps its screen, gxDsLzRenderLine)
	}
}

// Palette RAM (0x05) / OAM (0x07): 2KB, Engine A = first KB, Engine B = second KB.
static void gxDsLazyDataWrite(u32 adr)
{
	const u32 region = (adr >> 24) & 0xF;
	if (region != 5 && region != 7) return;
	if ((adr >> 10) & 1) gxDsEngineBLazyDataWrite(adr); else gxDsEngineALazyDataWrite(adr);
}

// VRAM, by LCDC byte offset (post MMU_LCDmap).
static void gxDsLazyVramWrite(u32 off, u32 size)
{
	if (s_lzVisDirty) gxDsLzVisRecompute();
	const u32 pg = off >> 14;
	if (pg >= 41) return;
	const u8 m = s_lzVis[pg];
	if (m & 1) gxDsEngineALazyVramWrite(off, size, s_lzVisCls[0][pg]);
	if (m & 2) gxDsEngineBLazyVramWrite(off, size, s_lzVisCls[1][pg]);
}

void gxDsMarkWrite(u32 adr, u32 size)     { if (g_gxDsLazyOn) gxDsLazyDataWrite(adr); gxDsEngineAMarkWrite(adr, size); gxDsEngineBMarkWrite(adr, size); }
void gxDsMarkVram(u32 lcdcOffset, u32 size) { TexCache_VramWritten(lcdcOffset, size); gxDsCapTouch(lcdcOffset, size, kGxDsCapWhyMark); if (g_gxDsHiCapN) gxDsHiCapWrote(lcdcOffset, size); if (g_gxDsLazyOn) gxDsLazyVramWrite(lcdcOffset, size); gxDsEngineAMarkVram(lcdcOffset, size); gxDsEngineBMarkVram(lcdcOffset, size); }
void gxDsInvalidateAll()                  { TexCache_VramWritten(0, 0xA4000); gxDsCapDropAll(); gxDsEngineAInvalidateAll(); gxDsEngineBInvalidateAll(); s_lzVisDirty = true; }
