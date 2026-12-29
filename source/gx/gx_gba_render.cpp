#include <math.h>
#include "gx_gba_render.h"
#include "gx_color.h"
#include "gx_swizzle.h"
#include "gx_texformat.h"
#include "gx_rendermode.h"
#include "gx_fence.h"
#include "gx_tlut.h"
#include "../gba_ppu.h"
#include "../MMU.h"
#include "../readwrite.h"
#include <gccore.h>
#include <malloc.h>
#include <string.h>
#include <ogc/lwp.h>
#include <ogc/mutex.h>

// same present-state discipline as
// gx_ds_engineb_render.cpp (task 7). See gxGbaRenderFrame()'s GX section.
extern void GxRestorePresentState(void);
extern mutex_t vidmutex;
extern GXRModeObj *rmode;   // main.cpp (EFB pixel format: the compose's Z8 copy needs RGB8_Z24, not aa's RGB565_Z16)

GxGbaBandRegs g_gbaBandRegs[GX_GBA_MAX_BAND_REGS];
GxGbaBlendLine g_gbaBlendLines[GX_GBA_LINES];
GxGbaWinLine g_gbaWinLines[GX_GBA_LINES];
GxGbaScrollLine g_gbaScrollLines[GX_GBA_LINES];
GxGbaAffLine g_gbaAffLines[GX_GBA_LINES];
// The frame's draw bands: each register band (g_gbaBandRegs, in every mode) split
// into runs of lines with equal blend registers (g_gbaBlendLines), with those filled in (gxSplitBlendRuns).
// Every draw-side band index (blend plan, effect reserve, mosaic, layer draws, compose) is into this.
static GxGbaBandRegs s_bandRegs[GX_GBA_LINES];

// ---------------------------------------------------------------------
// Small local duplicates of gba_ppu.cpp's private VRAM/palette helpers.
// Not shared via a header on purpose: gba_ppu.cpp's renderScanline() path
// stays the untouched, independently-verified CPU reference implementation
// this file's output is meant to match, not a library this file builds on
// top of -- see gx_gba_render.h's header comment.
// ---------------------------------------------------------------------
static inline u16 gxBgPalColor(int idx) { return T1ReadWord(MMU.GBA_PALETTE, idx * 2); }
static inline u16 gxObjPalColor(int idx) { return T1ReadWord(MMU.GBA_PALETTE, 0x200 + idx * 2); }

static inline u32 gxVramAddr(u32 addr)
{
	u32 m = addr & 0x1FFFF;
	if (m >= 0x18000) m -= 0x8000;
	return m;
}

// gba_ppu.cpp's objTexelAddr (see there): VRAM offset of OBJ texel (texx, texy). The tile number
// counts 32-byte units in both depths; 2D mapping is a 32x32 slot grid whose rows wrap; the address
// wraps within OBJ VRAM.
static inline u32 gxObjTexelAddr(bool oneDim, bool colorMode, int tileNum, int w, int texx, int texy)
{
	const int tileX = texx >> 3, tileY = texy >> 3, subx = texx & 7, suby = texy & 7;
	const u32 xb = colorMode ? tileX * 64 + subx : tileX * 32 + subx / 2;
	const u32 yb = colorMode ? suby * 8 : suby * 4;
	u32 off;
#ifndef GBA_MUTATE_OBJTILE8   // mutation: 8bpp tile number in 64-byte units, no 2D row wrap (objtile8 must differ)
	if (oneDim) {
		off = (u32)tileNum * 32 + tileY * (w / 8) * (colorMode ? 64 : 32) + xb + yb;
	} else {
		const u32 cb = (u32)(tileNum & ~(int)colorMode) * 32;
		off = (cb & 0x7C00) + tileY * 0x400 + ((cb + xb) & 0x3FF) + yb;
	}
#else
	off = oneDim ? ((u32)tileNum + tileY * (w / 8)) * (colorMode ? 64 : 32) + xb + yb : ((u32)tileNum + tileY * 32) * 32 + xb + yb;
#endif
	return 0x10000 + (off & 0x7FFF);
}

// RGB5A3 -> GBA-native BGR555 (GBA_screen's documented layout, gba_ppu.h).
// Exact inverse of gx_color.h's gxPackRGB5A3Opaque/Alpha given the same
// GxRgb5 field convention (r = NDS bits0-4 etc.) -- see that file for why
// the bit positions look transposed at first glance. Every texel this file
// ever bakes is opaque-or-fully-transparent (never partial alpha), and a
// fully-transparent texel is never the final EFB pixel (something opaque --
// at minimum the backdrop quad -- is always drawn first), so the alpha
// sub-format branch below is a defensive fallback, not an expected path.
static inline u16 gxRgb5a3ToGbaBgr555(u16 v)
{
	u8 r, g, b;
	if (v & 0x8000) {
		r = (v >> 10) & 0x1F;
		g = (v >> 5) & 0x1F;
		b = v & 0x1F;
	} else {
		u8 r4 = (v >> 8) & 0xF, g4 = (v >> 4) & 0xF, b4 = v & 0xF;
		r = (u8)((r4 << 1) | (r4 >> 3));
		g = (u8)((g4 << 1) | (g4 >> 3));
		b = (u8)((b4 << 1) | (b4 >> 3));
	}
	return (u16)((b << 10) | (g << 5) | r);
}

static inline u16 gxOpaqueTexel(u16 ndsColor) { return gxPackRGB5A3Opaque(gxExtractBGR555(ndsColor)); }
static const u16 kTransparentTexel = 0; // RGB5A3 alpha sub-format, alpha=0, top bit clear

// ---------------------------------------------------------------------
// Bake-time blend (BLDCNT/BLDALPHA/BLDY): see gx_gba_render.h's "Blend"
// section. A target-1 layer's opaque texels are recolored/alpha-scaled at
// bake time rather than via any per-frame TEV/blend state change; every
// bake call site below routes its per-texel opaque-color choice through
// gxTexel() with a GxTexelEffectParams that's GXTEXEFFECT_NONE for the
// ordinary (unblended) case, so this is a strict superset of the existing
// bake behavior, not a fork of it.
// ---------------------------------------------------------------------
enum GxTexelEffect { GXTEXEFFECT_NONE, GXTEXEFFECT_ALPHA, GXTEXEFFECT_BRIGHTEN, GXTEXEFFECT_DARKEN };
struct GxTexelEffectParams { GxTexelEffect mode; int eva; int evy; };
static const GxTexelEffectParams kTexelEffectNone = { GXTEXEFFECT_NONE, 0, 0 };

// Local port of gba_ppu.cpp's blendFade() (brighten toward white / darken
// toward black, EVY in 16ths) -- see that file for the reference formula.
// Not shared via a header on purpose, same rationale as this file's other
// small local duplicates (top of file).
static inline u16 gxBlendFade(u16 ndsColor, int evy, bool toWhite)
{
	int r = ndsColor & 0x1F, g = (ndsColor >> 5) & 0x1F, b = (ndsColor >> 10) & 0x1F;
	if (toWhite) { r += ((31 - r) * evy) / 16; g += ((31 - g) * evy) / 16; b += ((31 - b) * evy) / 16; }
	else         { r -= (r * evy) / 16;        g -= (g * evy) / 16;        b -= (b * evy) / 16; }
	if (r < 0) r = 0;
	if (r > 31) r = 31;
	if (g < 0) g = 0;
	if (g > 31) g = 31;
	if (b < 0) b = 0;
	if (b > 31) b = 31;
	return (u16)((b << 10) | (g << 5) | r);
}

// One opaque source texel (NDS BGR555, already palette-resolved), with
// this layer's this-frame texel effect applied. `opaque` false always
// yields fully transparent, regardless of fx -- effects never apply to a
// texel that wouldn't have drawn at all.
static inline u16 gxTexel(u16 ndsColor, bool opaque, const GxTexelEffectParams &fx)
{
	if (!opaque) return kTransparentTexel;
	switch (fx.mode) {
	case GXTEXEFFECT_ALPHA: {
		// RGB5A3's alpha sub-format has only 3 bits of alpha (0-7) and
		// 4 bits/channel of color (see gx_color.h) -- EVA/16 (17 possible
		// levels) is rounded to the nearest of 8 representable levels,
		// and color loses its LSB of precision. Documented near-match,
		// GxFast only: see gx_gba_render.h's "Blend" section.
		u8 a3 = (u8)((fx.eva * 7 + 8) / 16);
		return gxPackRGB5A3AlphaFull(a3, ndsColor);
	}
	case GXTEXEFFECT_BRIGHTEN: return gxOpaqueTexel(gxBlendFade(ndsColor, fx.evy, true));
	case GXTEXEFFECT_DARKEN:   return gxOpaqueTexel(gxBlendFade(ndsColor, fx.evy, false));
	default:                   return gxOpaqueTexel(ndsColor);
	}
}

// ---------------------------------------------------------------------
// Windows (WIN0/WIN1): see gx_gba_render.h's "Windows" section. Local
// ports of gba_ppu.cpp's windowXRange/windowYRange (same GBATEK rules --
// garbage X2>240/Y2>160 or X1>X2/Y1>Y2 clamps to 240/160), not shared via
// a header for the same reason as this file's other CPU-reference
// duplicates.
// ---------------------------------------------------------------------
static inline void gxWindowXRange(u16 winH, int &x1, int &x2)
{
	x1 = (winH >> 8) & 0xFF;
	x2 = winH & 0xFF;
	if (x2 > GBA_SCREEN_W || x1 > x2) x2 = GBA_SCREEN_W;
}
static inline void gxWindowYRange(u16 winV, int &y1, int &y2)
{
	y1 = (winV >> 8) & 0xFF;
	y2 = winV & 0xFF;
	if (y2 > GBA_SCREEN_H || y1 > y2) y2 = GBA_SCREEN_H;
}

// The per-line window texture: texel (x, y) = the WININ/WINOUT byte (bits 0-5) that wins pixel
// (x, y), 0x3F on a line with no window enabled. CI8 256x256 (pow2, rows [0, 160) used), sampled
// through one of s_winTlut's IA8 tables: table layerBit * 3 + sel gives 255 where that layer is
// enabled and the effect bit matches sel (kWinAny: either), else 0; table kWinAll (the backdrop,
// which no window removes) is 255 everywhere. The backdrop's layer bit 5 is the effect bit itself,
// so its kWinFx table (16) is "effect on" and its kWinNoFx table (17) never passes.
enum { kWinAny = 0, kWinFx = 1, kWinNoFx = 2, kWinAll = 15, kWinTluts = 18 };
static const int kWinTexW = 256, kWinTexH = 256;
static const u8 kWinTlutSlot = GX_TLUT8;
static u8 *s_winTex;
static GXTexObj s_winTexObj;
static u16 *s_winTlut;                    // kWinTluts x 256 entries
static GXTlutObj s_winTlutObj[kWinTluts];
static u64 s_winAllow[kWinTluts];         // bit b: window byte b passes table k
static GxGbaWinLine s_winBuilt[GX_GBA_LINES];
static bool s_winBuiltValid = false;
static u64 s_winLineSet[GX_GBA_LINES];    // bit b: window byte b occurs on that line
static bool s_winOn = false;              // this frame draws through the window texture
static u64 s_winBandSet = 0;              // window bytes on the lines of the band being drawn
static int s_winTlutLoaded = -1;

// Allocates the window texture and builds the static tables (once).
static bool gxWinAlloc()
{
	if (s_winTex)
		return true;
	s_winTex = (u8 *)memalign(32, kWinTexW * kWinTexH);
	s_winTlut = (u16 *)memalign(32, kWinTluts * 256 * sizeof(u16));
	if (!s_winTex || !s_winTlut) {
		free(s_winTex); free(s_winTlut); s_winTex = nullptr; s_winTlut = nullptr;
		return false;
	}
	memset(s_winTex, 0, kWinTexW * kWinTexH);
	DCFlushRange(s_winTex, kWinTexW * kWinTexH);
	for (int k = 0; k < kWinTluts; ++k) {
		const int bit = k / 3, sel = k % 3;
		s_winAllow[k] = 0;
		for (int e = 0; e < 256; ++e) {
			const bool fx = (e >> 5) & 1;
			const bool on = k == kWinAll || (e < 64 && ((e >> bit) & 1) && (sel == kWinAny || fx == (sel == kWinFx)));
			s_winTlut[k * 256 + e] = on ? 0xFFFF : 0x0000;
			if (on && e < 64) s_winAllow[k] |= 1ull << e;
		}
		GX_InitTlutObj(&s_winTlutObj[k], s_winTlut + k * 256, GX_TL_IA8, 256);
	}
	DCFlushRange(s_winTlut, kWinTluts * 256 * sizeof(u16));
	GX_InitTexObjCI(&s_winTexObj, s_winTex, kWinTexW, kWinTexH, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, kWinTlutSlot);
	GX_InitTexObjFilterMode(&s_winTexObj, GX_NEAR, GX_NEAR);
	s_winBuiltValid = false;
	return true;
}

// OBJ window (DISPCNT bit 15): OAM mode-2 sprites never draw; where one has a non-transparent texel
// the pixel takes WINOUT's high byte, below WIN0/WIN1. The mask is sampled on the CPU, a port of
// gba_ppu.cpp's renderObjLine for objMode == 2 (affine incl. double-size, vertical mosaic with its edge
// clamp, 4/8bpp, 1D/2D): only the colour index's zero test matters, never the palette.
static const u8 s_objSizeW[4][4] = { {8,16,32,64}, {16,32,32,64}, {8,8,16,32}, {0,0,0,0} };
static const u8 s_objSizeH[4][4] = { {8,16,32,64}, {8,8,16,32}, {16,32,32,64}, {0,0,0,0} };
struct GxWinObj {
	s16 x, y;
	u16 w, h, boxW, boxH;
	s16 pa, pb, pc, pd;
	u16 tileNum;
	bool affine, hflip, vflip, colorMode, mosaic;
};
static GxWinObj s_winObjs[256];
static int s_winObjCount;
static u8 s_winObjOam[0x400];     // the OAM the window texture's OBJ mask was built from
static bool s_winObjStale = true; // VRAM written since then (latched in gxInvalidateStaleCaches)

static void gxCollectWinObj()
{
	s_winObjCount = 0;
	for (int i = 0; i < 128; ++i) {
		const u16 a0 = T1ReadWord(MMU.GBA_OAM, i * 8), a1 = T1ReadWord(MMU.GBA_OAM, i * 8 + 2);
		const u16 a2 = T1ReadWord(MMU.GBA_OAM, i * 8 + 4);
		const bool affine = (a0 >> 8) & 1, dbl = (a0 >> 9) & 1;
		if (!affine && dbl) continue;            // OBJ disable bit
		if (((a0 >> 10) & 3) != 2) continue;     // not an OBJ-window entry
		const int shape = (a0 >> 14) & 3, sizeSel = (a1 >> 14) & 3;
		if (shape == 3) continue;
		const int w = s_objSizeW[shape][sizeSel], h = s_objSizeH[shape][sizeSel];
		GxWinObj &o = s_winObjs[s_winObjCount++];
		o.w = (u16)w; o.h = (u16)h;
		o.boxW = (u16)(affine && dbl ? w * 2 : w); o.boxH = (u16)(affine && dbl ? h * 2 : h);
		int y = a0 & 0xFF; if (y >= 160) y -= 256;
		int x = a1 & 0x1FF; if (x >= 240) x -= 512;
		o.x = (s16)x; o.y = (s16)y;
		o.affine = affine;
		o.pa = 256; o.pb = 0; o.pc = 0; o.pd = 256;
		o.hflip = o.vflip = false;
		if (affine) {
			const int grp = (a1 >> 9) & 0x1F;
			o.pa = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 6);
			o.pb = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 14);
			o.pc = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 22);
			o.pd = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 30);
		} else {
			o.hflip = (a1 >> 12) & 1; o.vflip = (a1 >> 13) & 1;
		}
		o.colorMode = (a0 >> 13) & 1;
		o.mosaic = (a0 >> 12) & 1;
		o.tileNum = a2 & 0x3FF;
		if (y + o.boxH > 256 && !o.mosaic) {   // renderObjLine: a tall box goes on at the top
			s_winObjs[s_winObjCount] = o;
			s_winObjs[s_winObjCount++].y = (s16)(y - 256);
		}
	}
}

// Writes `b` into line[x] wherever line y's OBJ window mask is set (w: that line's window state).
static void gxWinObjLine(int line, const GxGbaWinLine &w, u8 *row, u8 b)
{
	if (!(w.objDc & 0x1000)) return;   // OBJ disabled: no window sprites either
	const bool oneDim = (w.objDc >> 6) & 1;
	const bool bitmap = (w.objDc & 7) >= 3;   // modes 3-5: sprites with a tile number below 512 are not drawn
	int mosV = ((w.mosaic >> 12) & 0xF) + 1;   // no horizontal mosaic for window sprites (renderObjLine, mGBA)
#ifdef GBA_MUTATE_OBJWIN   // mutation: no OBJ mosaic V snap (objwin must then differ)
	mosV = 1;
#endif
	for (int i = 0; i < s_winObjCount; ++i) {
		const GxWinObj &o = s_winObjs[i];
		if (bitmap && o.tileNum < 512) continue;
		const int rowInBox = line - o.y;
		if (rowInBox < 0 || rowInBox >= o.boxH) continue;
		for (int col = 0; col < o.boxW; ++col) {
			const int sx = o.x + col;
			if (sx < 0 || sx >= GBA_SCREEN_W) continue;
			int sampleCol = col, sampleRow = rowInBox;
			if (o.mosaic) {   // renderObjLine's screen-aligned row snap, clamped into the sprite's box
				sampleRow = line - (line % mosV) - o.y;
				if (sampleRow < 0) sampleRow = 0;
				if (sampleRow >= o.boxH) sampleRow = o.boxH - 1;
			}
			int texx, texy;
			if (o.affine) {
				const s32 relx = sampleCol - o.boxW / 2, rely = sampleRow - o.boxH / 2;
				texx = ((relx * o.pa + rely * o.pb) >> 8) + o.w / 2;
				texy = ((relx * o.pc + rely * o.pd) >> 8) + o.h / 2;
				if (texx < 0 || texy < 0 || texx >= o.w || texy >= o.h) continue;
			} else {
				texx = o.hflip ? (o.w - 1 - sampleCol) : sampleCol;
				texy = o.vflip ? (o.h - 1 - sampleRow) : sampleRow;
			}
			const u8 v = T1ReadByte(MMU.GBA_VRAM, gxObjTexelAddr(oneDim, o.colorMode, o.tileNum, o.w, texx, texy));
			const u8 idx = o.colorMode ? v : (texx & 1) ? (v >> 4) : (v & 0xF);
			if (idx) row[sx] = b;
		}
	}
}

// Builds this frame's window texture from g_gbaWinLines (skipped when the table is unchanged and,
// with the OBJ window on, OAM and VRAM are too).
// s_winOn = some line has a window enabled. False only if the texture cannot be allocated.
static bool gxWinPrepare()
{
	s_winOn = false;
	bool objWin = false;
	for (int y = 0; y < GBA_SCREEN_H; ++y) {
		if (g_gbaWinLines[y].winEn) s_winOn = true;
		if (g_gbaWinLines[y].winEn & 0x8000) { objWin = true; break; }
	}
	if (!s_winOn)
		return true;
	if (!gxWinAlloc())
		return false;
	bool objStale = false;
	if (objWin) {
		objStale = s_winObjStale || memcmp(s_winObjOam, MMU.GBA_OAM, sizeof(s_winObjOam));
		if (objStale) {
			memcpy(s_winObjOam, MMU.GBA_OAM, sizeof(s_winObjOam));
			s_winObjStale = false;
			gxCollectWinObj();
		}
	}
	if (s_winBuiltValid && !objStale && !memcmp(s_winBuilt, g_gbaWinLines, sizeof(s_winBuilt)))
		return true;
	memcpy(s_winBuilt, g_gbaWinLines, sizeof(s_winBuilt));
	s_winBuiltValid = true;
	for (int y = 0; y < GBA_SCREEN_H; ++y) {
#ifndef GBA_MUTATE_WINLINE   // mutation: every line uses line 0's window state (winhdma must then differ)
		const GxGbaWinLine &w = g_gbaWinLines[y];
#else
		const GxGbaWinLine &w = g_gbaWinLines[0];
#endif
		u8 line[GBA_SCREEN_W];
		u64 set;
		if (!w.winEn) {
			memset(line, 0x3F, GBA_SCREEN_W);
			set = 1ull << 0x3F;
		} else {
			const u8 out = w.winOut & 0x3F;
			memset(line, out, GBA_SCREEN_W);
			set = 1ull << out;
			if (w.winEn & 0x8000) {   // OBJ window: above outside, below WIN1/WIN0
				const u8 ob = (u8)(w.winOut >> 8) & 0x3F;
				gxWinObjLine(y, w, line, ob);
				set |= 1ull << ob;
			}
			for (int k = 1; k >= 0; --k) {   // WIN1 first: WIN0 overwrites it where they overlap
				if (!(w.winEn & (k ? 0x4000 : 0x2000))) continue;
				int y1, y2, x1, x2;
				gxWindowYRange(k ? w.win1v : w.win0v, y1, y2);
				if (y < y1 || y >= y2) continue;
				gxWindowXRange(k ? w.win1h : w.win0h, x1, x2);
				if (x2 <= x1) continue;
				const u8 b = (u8)(w.winIn >> (k ? 8 : 0)) & 0x3F;
				memset(line + x1, b, x2 - x1);
				set |= 1ull << b;
			}
		}
		s_winLineSet[y] = set;
		u8 *trow = s_winTex + (y >> 2) * (kWinTexW / 8) * 32 + (y & 3) * 8;   // CI8: 8x4 tiles
		for (int tx = 0; tx < GBA_SCREEN_W / 8; ++tx)
			memcpy(trow + tx * 32, line + tx * 8, 8);
	}
	DCFlushRange(s_winTex, kWinTexW * GBA_SCREEN_H);
	return true;
}

// TEV stage 1 (frames with s_winOn): alpha *= the window texture's table entry (0 or 255, exact),
// colour passes through, so a masked-off texel is a transparent one under SRCALPHA blending.
static void gxWinStageOn()
{
	static const Mtx kScreenToUv = { { 1.0f / kWinTexW, 0, 0, 0 }, { 0, 1.0f / kWinTexH, 0, 0 }, { 0, 0, 1, 0 } };
	GX_LoadTexMtxImm(const_cast<f32 (*)[4]>(kScreenToUv), GX_TEXMTX9, GX_MTX2x4);
	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX9);
	// a TLUT before the texture: GX_LoadTexObj takes the CI texture's TLUT format/offset from the
	// slot's last GX_LoadTlut (without one, the first window frame drew nothing)
	gxLoadTlut(&s_winTlutObj[kWinAll], kWinTlutSlot);
	s_winTlutLoaded = kWinAll;
	GX_LoadTexObj(&s_winTexObj, GX_TEXMAP1);
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_APREV, GX_CA_TEXA, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetNumTevStages(2);
}

// Loads window table k (frames with s_winOn).
static inline void gxWinTlut(int k)
{
	if (s_winOn && s_winTlutLoaded != k) {
		gxLoadTlut(&s_winTlutObj[k], kWinTlutSlot);
		s_winTlutLoaded = k;
	}
}

// The window bytes present on lines [y0, y1) (the band about to be drawn).
static inline void gxWinBand(int y0, int y1)
{
	u64 set = 0;
	if (s_winOn)
		for (int y = y0; y < y1; ++y) set |= s_winLineSet[y];
	s_winBandSet = set;
}

// Exact alpha-blend compose (see gx_gba_render.h's "Blend" section): a frame whose alpha blend the
// single SRCALPHA pass cannot reproduce is drawn three times, each pass copied out of the EFB:
//   kPassTop       the plain painter's stack, no alpha effect (= the CPU's top layer per pixel), writing
//                  each draw's layer code (gxCmpCode) into Z; Z is copied out too (Z8, the top's code);
//   kPassUnder     the same stack with Z tested, not written: a BG/backdrop draw fails where Z holds
//                  its own code (NEQUAL), a sprite fails where Z holds any OBJ code (GREATER against
//                  the lowest OBJ code), so each pixel ends up with the layer directly under its top
//                  (GBA has one OBJ pixel per x: under a sprite is never another sprite);
//   kPassUnderMask kPassUnder's stack, flat white where the layer there is a BLDCNT 2nd target.
// Whatever the number of 1st-target layers, the CPU then blends top/under with the GBATEK formula
// where the mask is set and the top's code says BLDCNT 1st target with the window effect bit set
// (effect-1 bands) or semi-transparent sprite (any band, effect bit or not: gxComposeAlpha). Transparent texels are dropped by the alpha compare, so they
// never write Z. The mask pass recolours every draw through TEV C0 (texture alpha kept).
enum { kPassTop = 0, kPassUnder = 1, kPassUnderMask = 2 };
static int s_pass = kPassTop;
static bool s_cmp;           // the frame composes: draws carry a Z code (gxPassState)
static int s_passLayer;      // layer bit of the draw in flight (BG0-3, 4 OBJ, 5 backdrop)
static bool s_passFx;        // window effect bit of the region being drawn
static bool s_passObjSemi;   // the sprite being drawn is semi-transparent
static int s_passT2;         // this band's BLDCNT 2nd-target bits
static int s_cmpZLoaded;     // Z code / compare loaded for the draws (gxPassState), -1 none

// Layer code in Z: slot (BG0-3 = 0-3, backdrop 4, OBJ 5, so OBJ codes are the highest) * 4 +
// effect bit * 2 + semi-transparent. Depth = code / 64 (+ half a step), so a Z8 copy reads
// code * 4 + 2 and the CPU decodes byte >> 2 (gxComposeAlpha).
static const int kCmpObjCode0 = 5 * 4;
static inline int gxCmpCode()
{
	if (s_passLayer == 5)
		return 4 * 4;
	if (s_passLayer == 4)
		return kCmpObjCode0 + (s_passFx ? 2 : 0) + (s_passObjSemi ? 1 : 0);
	return s_passLayer * 4 + (s_passFx ? 2 : 0);
}

static inline void gxPassState()
{
	if (!s_cmp)
		return;
	// the under passes test sprites against the first OBJ code itself (GREATER: below it passes)
#ifndef GBA_MUTATE_CMPOBJ   // mutation: sprites only exclude their own code (a sprite under a sprite shows: alpha2 must differ)
	const bool obj = s_pass != kPassTop && s_passLayer == 4;
#else
	const bool obj = false;
#endif
	const int code = obj ? kCmpObjCode0 : gxCmpCode();
	const int key = code * 2 + (obj ? 1 : 0);
	if (key != s_cmpZLoaded) {
		s_cmpZLoaded = key;
		Mtx mv;
		guMtxIdentity(mv);
		mv[2][3] = -((f32)code + (obj ? 0.0f : 0.5f)) / 64.0f;
		GX_LoadPosMtxImm(mv, GX_PNMTX0);
		if (s_pass == kPassTop) GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
		else GX_SetZMode(GX_TRUE, obj ? GX_GREATER : GX_NEQUAL, GX_FALSE);
	}
	if (s_pass == kPassUnderMask) {
		const u8 v = ((s_passT2 >> s_passLayer) & 1) ? 255 : 0;
		GX_SetTevColor(GX_TEVREG0, (GXColor){ v, v, v, 255 });
	}
}

// Invokes `draw(effectEnabled)` for one layer slice of the current band (layer bit `layerBit`):
// once unmasked (effect on) when the frame has no window, else once per window table that lets
// the layer through somewhere on the band, with that table loaded. `split` (the layer has an
// effect texture) draws the effect-on and effect-off pixels separately; so does every compose
// pass, whose Z code carries the effect bit (gxCmpCode).
template <class DrawFn>
static inline void gxForWindowSel(int layerBit, bool split, DrawFn draw)
{
	if (!s_winOn) {
		s_passFx = true;
		draw(true);
		return;
	}
	if (s_cmp)
		split = true;   // the effect bit is part of the Z code (gxCmpCode)
	const int sel0 = split ? kWinFx : kWinAny, sel1 = split ? kWinNoFx : kWinAny;
	for (int sel = sel0; sel <= sel1; ++sel) {
		const int k = layerBit * 3 + sel;
		if (!(s_winBandSet & s_winAllow[k])) continue;
		gxWinTlut(k);
		s_passFx = sel != kWinNoFx;
		draw(sel != kWinNoFx);
	}
}

// ---------------------------------------------------------------------
// BG plane cache: one baked RGB5A3 texture per BG (0-3), sized to that BG's
// full tilemap extent (up to 64x64 tiles = 512x512px, text mode's max), so
// a whole frame's worth of per-band scroll can be expressed as GX_REPEAT
// texture-coordinate offsets rather than a re-bake per band.
// ---------------------------------------------------------------------
struct GxBgPlaneCache {
	GXTexObj texObj;
	void *texData;
	// this plane's dedicated TLUT (see "Native
	// CI4/CI8" in gx_gba_render.h) -- tlutData holds a 256-entry RGB5A3
	// table built from the live BG palette bank at bake time; tlutObj wraps
	// it for GX_LoadTlut(). Each BG index gets its OWN permanently-dedicated
	// GX_TLUTn name (GX_TLUT0+bg for text mode, GX_TLUT6/7 for the affine
	// variant of BG2/BG3 -- see gxBakeAffineBgPlane) rather than sharing one
	// slot between a BG index's text and affine bakes, specifically so a
	// mode switch (text <-> affine) can never leave a cache's `valid` flag
	// true while the TMEM slot it references was silently overwritten by
	// the other variant's bake in between -- see the "Deviations" section
	// of task 6's log entry for the cross-mode-clobber hazard this avoids.
	GXTlutObj tlutObj;
	void *tlutData;
	u16 mapWpx, mapHpx;
	bool valid;
	// last-baked-configuration fingerprint
	// (mapWpx/mapHpx above double as the resolved map-size half of this
	// fingerprint -- the four BGxCNT size selectors produce four distinct
	// (mapWpx,mapHpx) pairs, so no separate size field is needed). See
	// gxBgPlaneNeedsRebake().
	u32 cfgCharBase, cfgMapBase;
	bool cfgColorMode;
	// the BG palette bank was written since tlutData was built (gxInvalidateStaleCaches); the TLUT
	// is rebuilt in place before the plane is next drawn (gxBgPlaneNeedsRebake)
	bool tlutStale;
	u16 cfgKey;   // gxPlaneCfg of the BGxCNT baked (with `valid`: which config this plane holds)
	u32 lastUse;  // s_planeFrame of the last frame that drew this plane (gxInvalidateStaleCaches: patch or drop)
};
// Plane index pi = bg + 4 * slot: slot 0 is the BG's plane, slot 1 its second plane for a frame whose
// bands draw the BG with two BGxCNT configs (gxAssignPlanes); slot 1's texture is allocated on first use.
static GxBgPlaneCache s_bgPlane[8];
static const int kBgPlaneMaxPx = 512;
static u16 *s_bgBakeScratch; // linear (pre-swizzle) scratch (bitmap-mode bakes)
static u8 *s_bgBakeIdxScratch; // linear raw-index scratch for the persistent CI8 bake, reused per-BG

// ---------------------------------------------------------------------
// Affine BG plane cache (BG2/BG3 in modes 1/2), index 0=BG2, 1=BG3. Affine
// maps are square, up to 128x128 tiles = 1024x1024px (vs. text mode's
// 64x64-tile max), so this is sized/allocated independently from
// GxBgPlaneCache rather than reusing it. When the map's overflow bit
// (BGxCNT bit13) is clear, the baked texture carries a 1-texel transparent
// border (padded to a multiple of 4) and is addressed GX_CLAMP so an
// affine-transformed UV landing outside the map reads transparent instead
// of a clamped edge texel; when overflow wraps, it's baked at exactly the
// map's own size and addressed GX_REPEAT so hardware wraparound handles
// arbitrary UV. See gx_gba_render.h's header comment.
// ---------------------------------------------------------------------
struct GxAffineBgPlaneCache {
	GXTexObj texObj;
	void *texData;
	u32 texDataCap; // bytes currently allocated at texData; regrown on demand
	// dedicated TLUT, same pattern/rationale as
	// GxBgPlaneCache's tlutObj/tlutData above -- GX_TLUT6 (which=0, BG2) /
	// GX_TLUT7 (which=1, BG3), deliberately NOT shared with the text-mode
	// GX_TLUT0-3 slots, so a mode switch can't clobber a still-"valid"
	// cache's TMEM TLUT contents out from under it (see GxBgPlaneCache's
	// comment for the full hazard this avoids).
	GXTlutObj tlutObj;
	void *tlutData; // fixed 256-entry RGB5A3 table (affine BG is always 8bpp) -- allocated once at init, not regrown
	u16 mapPx;      // logical (unbordered) map size, square
	u16 bufPx;      // baked/allocated texture size (mapPx if wrapping, else gxAffineBufDim(mapPx): pow2 >= mapPx+2, task 19)
	bool wrap;
	bool valid;
	// last-baked-configuration fingerprint
	// (mapPx/wrap above already capture the size-selector and overflow-bit
	// half of this fingerprint -- see gxAffineBgPlaneNeedsRebake()).
	u32 cfgCharBase, cfgMapBase;
	u16 cfgKey;   // as GxBgPlaneCache::cfgKey
	bool tlutStale;   // as GxBgPlaneCache::tlutStale
	u32 lastUse;      // as GxBgPlaneCache::lastUse
};
// Plane index pi = (bg - 2) + 2 * slot, slots as s_bgPlane.
static GxAffineBgPlaneCache s_affBgPlane[4];
// Per draw band and BG: the plane slot (0/1) the band draws the BG from (gxAssignPlanes).
static u8 s_bandPlane[GX_GBA_LINES][4];
// +8 (not +4) so the persistent CI8 bake's
// bordered buffer size (mapPx+8, see gxBakeAffineBgPlane) always fits --
// CI8's block shape is 8x4 (gx_texformat.h), wider than RGB5A3's 4x4, so a
// +4 pad (only ever a multiple of 4) isn't guaranteed to be a multiple of 8
// the way +8 is (mapPx itself is always a multiple of 8).
// Task 19: a bordered (non-wrapping) affine plane is baked into a
// POWER-OF-TWO texture (gxAffineBufDim: smallest pow2 >= mapPx+2), because
// non-pow2 textures sample with a small negative bias under Dolphin that
// flips lattice-edge texels of a zoomed/rotated plane (DS Engine B task 8,
// finding 2; reproduced here by tools/gba-refcheck/affinenowrap.s). That
// makes a non-wrapping 1024px map need a 2048 texture, past GX's 1024 limit
// -> gxAffinePlaneUnsupported() bails that one case to the CPU compositor
// (this also fixes the earlier latent 1024+8=1032 > 1024 texture).
// Wrapping planes are already exactly mapPx (128/256/512/1024, all pow2).
static const int kAffineBgPlaneMaxPx = 1024;
static inline int gxAffineBufDim(int mapPx)
{
	int n = 8;
	while (n < mapPx + 2) n <<= 1;
	return n;
}
// True for the one affine-plane config GX cannot hold (see above).
static inline bool gxAffinePlaneUnsupported(u16 cnt)
{
	return !((cnt >> 13) & 1) && ((cnt >> 14) & 3) == 3;
}
static u8 *s_affBgBakeIdxScratch; // linear raw-index scratch for the persistent CI8 bake, reused per-BG

// ---------------------------------------------------------------------
// OBJ: one persistent texture slot per OAM index (128), sized to the max
// regular-OBJ box (64x64). Each slot also
// remembers the OAM fields + DISPCNT 1D/2D bit its *current* bake was
// built from, so gxObjNeedsRebake() can skip re-decoding a sprite whose
// own config and dependency bytes (VRAM tiles + palette entries) are both
// unchanged since, instead of re-baking every visible sprite on any
// VRAM/palette write anywhere.
// ---------------------------------------------------------------------
struct GxObjTexSlot {
	GXTexObj texObj;
	void *texData;
	// this sprite's dedicated TLUT source data
	// (up to 256 RGB5A3 entries -- 16 for CI4/4bpp, 256 for CI8/8bpp). All
	// 128 slots share ONE hardware TLUT name, GX_TLUT5 (unlike the BG planes
	// above, which each get their own permanently-dedicated slot): 128
	// sprites can't each have a dedicated TMEM TLUT (only 16 GX_TLUTn names
	// exist), so instead every draw of a persistent-cache OBJ texture
	// reloads GX_TLUT5 from this slot's own tlutData immediately before
	// GX_LoadTexObj (see gxDrawObjLayerWindowed) -- the index texture data
	// itself is still cached/reused across frames exactly as task 4 already
	// does; only the TLUT is reloaded (cheap: 32-512 bytes) every draw.
	GXTlutObj tlutObj;
	void *tlutData;
	bool valid;       // false until this slot has been baked at least once
	bool oneDim;       // DISPCNT bit6 at bake time
	bool colorMode;    // attribute0 bit13 (4bpp/8bpp) at bake time
	u16 tileNum;       // attribute2 bits0-9 at bake time
	u8  palNum;        // attribute2 bits12-15 at bake time (4bpp only, harmless for 8bpp)
	u16 texW, texH;    // resolved source pixel size at bake time (shape+size)
	u16 bufW, bufH;    // actual baked/allocated CI4/CI8 texture size (texW/texH + 8 -- see gxBakeObjTexture's padding note), needed by gxDrawOneObj's UV normalization
};
static GxObjTexSlot s_objTex[128];
static const int kObjTexMaxPx = 64; // max regular-OBJ box (visibility/size gate)
// Every OBJ texture is baked with a 1-texel transparent border so affine
// sampling that lands outside the real sprite content clamps onto
// transparent border texels instead of smearing the edge row/column -- see
// gx_gba_render.h. Non-affine sprites never actually sample the border
// (their UV range is always exactly [0,w]x[0,h] in source-texel space) but
// are baked the same way for one code path.
//
// +8, not +4 -- same reasoning as
// kAffineBgPlaneMaxPx above (CI4's block shape is 8x8 and CI8's is 8x4,
// gx_texformat.h, both wider than RGB5A3's 4x4 that the old +4 padding was
// sized for).
// Task 19: OBJ texture buffers are now POWER-OF-TWO sized (gxObjBufDim):
// the smallest power of two >= texW+2 (1-texel border each side), min 8.
// Max is therefore 128 for a 64px sprite. Reason: non-power-of-two
// textures sampled with the affine corner-UV technique showed a small
// negative sample bias in Dolphin (DS Engine B task 8, finding 2: every
// 5th column of a 20px affine sprite wrong; identical UVs on 32x32 exact),
// which flips the texel right on a lattice edge -- exactly where a zoomed
// affine sprite's first row/column of texels sit. Also covers CI4's 8x8 /
// CI8's 8x4 block alignment (kObjTexBufMaxPx replaces the old +8 padding).
static const int kObjTexBufMaxPx = 128;
static inline int gxObjBufDim(int texPx)
{
	int n = 8;
	while (n < texPx + 2) n <<= 1;
	return n;
}
static u8 *s_objBakeIdxScratch; // persistent CI4/CI8 path

struct GxObjDraw {
	s16 x, y;             // on-screen top-left of the (possibly doubled) box
	u16 boxW, boxH;        // on-screen box size (doubled for double-size affine)
	u16 texW, texH;        // source sprite pixel size (<= kObjTexMaxPx)
	u8 priority;
	bool hflip, vflip;     // meaningful only when !affine
	bool affine;
	s16 pa, pb, pc, pd;    // meaningful only when affine, 8.8 fixed point
	u8 oamIndex;
	bool semiTransparent;  // attribute0 objMode==1 -- forces alpha-blend
	                       // 1st-target behavior regardless of BLDCNT's OBJ
	                       // bit, GBATEK; see gx_gba_render.h's "Blend".
};
static GxObjDraw s_objDraws[256];   // a sprite twice when it wraps from the bottom to the top
static int s_objDrawCount;

// ---------------------------------------------------------------------
// Bitmap-mode (3/4/5) plane: one full-screen-sized RGB5A3 buffer, reused
// across all three modes (mode 5's 160x128 content just occupies the
// top-left corner of the same buffer/texture, matching the CPU path's
// same-buffer-different-visible-rect treatment).
// ---------------------------------------------------------------------
static GXTexObj s_bmpTexObj;
static void *s_bmpTexData;
static bool s_bmpValid;
// mode 4 (8bpp palette-indexed bitmap) gets its
// own CI8+TLUT texture object, kept separate from s_bmpTexObj/s_bmpTexData
// (modes 3/5, direct 16bpp truecolor, stay RGB5A3 unchanged -- see
// gx_gba_render.h). s_bmpValid/s_bmpValidCI are mutually exclusive in
// practice (DISPCNT's mode field picks exactly one bitmap mode per frame)
// but kept as separate flags rather than one shared bool + format tag, to
// avoid touching the mode-3/5 code path's existing flag at all.
static GXTexObj s_bmpTexObjCI;
static void *s_bmpTexDataCI;
static GXTlutObj s_bmpTlutObj;
static void *s_bmpTlutData;
static bool s_bmpValidCI;
// Task 21: the mode/page the bitmap cache (either s_bmpTexObj or s_bmpTexObjCI)
// was last baked for. Modes 3/4/5 read different VRAM layouts, and DISPCNT
// bit4 flips the page, none of which raises a dirty bit, so a mode/page
// change with no VRAM/palette write must still re-bake.
static int s_bmpCfgMode = -1;
static bool s_bmpCfgPage;
static u8 *s_bmpBakeIdxScratch;

// 1x1 solid-color texture used for the backdrop fill (see gxGbaRenderFrame).
static GXTexObj s_backdropTexObj;
static void *s_backdropTexData;
static bool s_backdropValid; // false until first bake

// ---------------------------------------------------------------------
// Effect textures: the bake-time blend effect's "effected" variant of a
// layer (see gx_gba_render.h's "Blend" section). A layer's ordinary
// (unblended) bake stays in its own persistent cache (s_bgPlane/
// s_affBgPlane/s_objTex/s_bmpTexObj); each effect variant gets its own
// slot of this per-frame pool, keyed by (layer, effect, coefficient,
// layout), so a key baked once is reused by every band/pass/sprite draw
// of the frame that needs it.
//
// GPU hazard rule: a slot's memory is written at most once between two
// GPU drains (GX_DrawDone or a fence wait, + GX_InvalidateTexAll), since an
// earlier queued draw may still read it (or TMEM may still hold it) on
// hardware. Every GBA frame ends with GX_InvalidateTexAll and a fence that
// the next frame waits for first (gxCopyBackWait), so the pool restarts empty
// each frame (gxEffectFrameBegin); when it runs out of the frame's slots
// mid-frame, gxEffectTexLookup drains the GPU itself and reuses the slots
// from the start. Mid-frame drains are counted as `fxdrain` under
// -DGBA_GX_STATS. Slots are only (re)allocated before the vidmutex lock
// (gxEffectReserve), so a failed allocation bails the frame instead of
// drawing a layer plain.
// ---------------------------------------------------------------------
struct GxEffectSlot { GXTexObj texObj; void *texData; u32 cap; u64 key; };
static const int kEffectSlots = 16;
static const u32 kEffectPoolBudget = 4u << 20;   // bytes kept across frames before mid-frame drains reuse slots
static GxEffectSlot s_effectTex[kEffectSlots];
static int s_effectUsed;   // slots written since the last GPU drain (keys valid below this)
static int s_effectLimit;  // slots this frame may use (gxEffectReserve: each holds the frame's largest bake)
static int s_effectCur;    // slot gxUploadEffectTex writes next (set by gxEffectTexLookup)
static u32 s_effectBytes;  // sum of the slots' caps
static GXTexObj *s_effectBaked;   // what the last gxUploadEffectTex produced (nullptr: allocation failed)
// effect TLUTs (gxFxTlutLoad, below)
static const int kFxTluts = 128;
static u16 *s_fxTlutData;               // kFxTluts x 256 RGB5A3
static GXTlutObj s_fxTlutObj[kFxTluts];
static u64 s_fxTlutKey[kFxTluts];       // the TLUT buffer i holds (0: none); kept across frames until stale
static u32 s_fxTlutStamp[kFxTluts];     // s_fxTlutEpoch of buffer i's last write or GX_LoadTlut
static u32 s_fxTlutEpoch = 1;           // advanced at every GPU drain: a buffer stamped before it is idle
static u8 s_fxTlutHint[256];            // key hash -> the buffer that last held that key (verified on use)
static int s_fxSlotHeld = -1;           // the buffer kFxTlutSlot was last loaded from (-1: unknown)
static u32 s_fxTlutSerial[kFxTluts];    // unique per build: equal serials, equal contents (gxFxLineRow)
static u32 s_fxTlutSerialNext = 1;
// per-line effect lookups (gxFxLineStage, below)
static const int kFxLineW = 256, kFxLineBdW = 4;
static u16 *s_fxLineTex[5];                   // BG0-3, [4] backdrop; allocated before the lock (gxFxLineReserve)
static GXTexObj s_fxLineObj[5];
static u32 s_fxLineSrc[4][GX_GBA_LINES];      // s_fxTlutSerial row y holds (0: none)
static GXTexObj s_fxIdxObj;
static u8 s_runLine[GX_GBA_LINES];            // top-pass run: bit l = layer l's effect varies over its bands (4: OBJ, 5: backdrop)
static u8 s_runLineTex[GX_GBA_LINES];         // top-pass run: bits 2l..2l+1 = the line texture BG l draws through
static int s_fxLineUse;                       // the line texture of the lookup draw in flight (gxFxLineStage)
#ifdef GBA_GX_STATS
static u32 s_gbaStFxLine;                     // layer draws through a line lookup
#endif
static GXTexObj s_fxCiTexObj;
static GXTexObj s_bdFxTexObj;   // 1x1 CI8 index 0 through kFxTlutSlot: the faded backdrop (gxBackdropEffectTex)
static void *s_bdFxTexData;
#ifdef GBA_GX_STATS
static u32 s_gbaStFxTlut;
#endif
#ifdef GBA_GX_STATS
static u32 s_gbaStFxBake, s_gbaStFxDrain;   // effect textures baked / mid-frame pool drains
static u32 s_gbaStA1p;   // handled frames that drew an alpha effect in the single SRCALPHA pass (GxFast only)
static u32 s_gbaStBgBake, s_gbaStAffBake, s_gbaStBgPatch, s_gbaStBgTlut;   // full text / affine plane bakes, patches, TLUT rebuilds
#define GBA_ST_FX(c) (++(c))
#else
#define GBA_ST_FX(c) ((void)0)
#endif

static inline u64 gxEffectKey(u32 layer, u32 cfg, const GxTexelEffectParams &fx)
{
	return ((u64)layer << 40) | ((u64)(cfg & 0xFFFFFF) << 16) | ((u64)(fx.mode & 0xF) << 12) | ((u64)(fx.evy & 63) << 6) | (u64)(fx.eva & 63);
}

static void gxEffectFrameBegin()
{
	s_effectUsed = 0;
	++s_fxTlutEpoch;   // every fx TLUT buffer is idle (kept TLUTs stay valid, see gxFxTlutLoad)
	s_fxSlotHeld = -1;
}

// The baked texture for `key` if this frame (since the last drain) already
// has it, else nullptr and the next gxUploadEffectTex writes a fresh slot.
static GXTexObj *gxEffectTexLookup(u64 key)
{
#ifndef GBA_MUTATE_FXSHARED   // mutation: one shared slot, rebaked per draw with no drain (effx must then differ)
	for (int i = 0; i < s_effectUsed; ++i)
		if (s_effectTex[i].key == key) return &s_effectTex[i].texObj;
	if (s_effectUsed == s_effectLimit) {
		GBA_ST_FX(s_gbaStFxDrain);
		GX_DrawDone();
		GX_InvalidateTexAll();
		s_effectUsed = 0;
		++s_fxTlutEpoch;
	}
	s_effectCur = s_effectUsed;
#else
	s_effectCur = 0;
#endif
	s_effectTex[s_effectCur].key = key;
	return nullptr;
}

// Before the lock: makes slots [0, n) each hold `maxNeed` bytes, the largest effect texture this
// frame bakes, for n = min(distinct keys, slots, budget / maxNeed) (at least 1), so the frame never
// allocates under the lock. False (the frame bails) when not even slot 0 can be had. The previous
// frame drained the GPU, so freeing or growing any slot here is safe.
static bool gxEffectReserve(u32 maxNeed, int keys)
{
	if (keys == 0)
		return true;
	int n = keys < kEffectSlots ? keys : kEffectSlots;
	const int fit = (int)(kEffectPoolBudget / maxNeed);
	if (n > fit) n = fit > 0 ? fit : 1;
	u32 grow = 0;
	for (int i = 0; i < n; ++i)
		if (s_effectTex[i].cap < maxNeed) grow += maxNeed - s_effectTex[i].cap;
	for (int i = kEffectSlots - 1; i >= n && s_effectBytes + grow > kEffectPoolBudget; --i) {
		s_effectBytes -= s_effectTex[i].cap;   // drop unused slots kept from earlier frames
		free(s_effectTex[i].texData); s_effectTex[i].texData = nullptr; s_effectTex[i].cap = 0;
	}
	for (int i = 0; i < n; ++i) {
		GxEffectSlot &sl = s_effectTex[i];
		if (sl.cap >= maxNeed) continue;
		s_effectBytes -= sl.cap;
		free(sl.texData);
		sl.texData = memalign(32, maxNeed);
		sl.cap = sl.texData ? maxNeed : 0;
		s_effectBytes += sl.cap;
		if (!sl.texData) {
			if (i == 0) return false;
			n = i;
			break;
		}
	}
	s_effectLimit = n;
	return true;
}

// Swizzles `linear` (w x h RGB5A3 texels, w/h already multiples of 4) into
// slot s_effectCur and initializes its GXTexObj with the given wrap mode
// (result in s_effectBaked; gxEffectReserve sized the slot for it).
static void gxUploadEffectTex(const u16 *linear, int w, int h, u8 wrapMode)
{
	u32 needed = (u32)w * h * sizeof(u16);
	GxEffectSlot *sl = &s_effectTex[s_effectCur];
	s_effectBaked = nullptr;
	if (needed > sl->cap) return;   // not reserved (never: the reserve walk mirrors every bake)
	GBA_ST_FX(s_gbaStFxBake);
	GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
	gxSwizzle16bpp(linear, (u16 *)sl->texData, blk.texelsWide, blk.texelsTall, w, h);
	DCFlushRange(sl->texData, needed);
	GX_InitTexObj(&sl->texObj, sl->texData, w, h, GX_TF_RGB5A3, wrapMode, wrapMode, GX_FALSE);
	GX_InitTexObjFilterMode(&sl->texObj, GX_NEAR, GX_NEAR); // task 19: GX_LINEAR bleeds (see kGbaGxSamplePoint)
#ifndef GBA_MUTATE_FXSHARED
	if (s_effectCur == s_effectUsed) ++s_effectUsed;
#endif
	s_effectBaked = &sl->texObj;
}

// ---------------------------------------------------------------------
// fixed GX_TLUTn name assignment for every
// persistent CI4/CI8 texture this file bakes -- see gx_gba_render.h's
// "Native CI4/CI8" section. Text BG and affine BG each get their OWN
// dedicated slot (not shared between a BG index's text/affine variants)
// specifically to avoid a cross-mode-clobber hazard: see GxBgPlaneCache's
// comment above. All 16 GX_TLUT0-15 names are used (GX_Init()'s default
// TMEM layout reserves all 16); the DS engines' names overlap 10-15, but GBA
// mode never runs alongside them.
// ---------------------------------------------------------------------
static inline u8 gxBgTlutSlot(int pi) { return (u8)(pi < 4 ? GX_TLUT0 + pi : GX_TLUT10 + pi - 4); }   // text BG0-3 (slot 1: TLUT10-13)
static const u8 kBmpTlutSlot = GX_TLUT4;                                          // bitmap mode 4
static const u8 kObjTlutSlot = GX_TLUT5;                                          // OBJ, shared/reloaded per-draw
static inline u8 gxAffineBgTlutSlot(int pi) { return (u8)(pi < 2 ? GX_TLUT6 + pi : GX_TLUT14 + pi - 2); }   // affine BG2/BG3 (slot 1: TLUT14/15)
static const u8 kFxTlutSlot = GX_TLUT9;                                           // effect TLUTs, reloaded per draw

// Brighten/darken (and the GxFast single pass's alpha) of a CI8 layer -- text BG, affine BG, bitmap
// mode 4 -- without re-baking the plane: the effect bake's texel is gxTexel(palette[index], opaque(index),
// fx), a function of the index alone, so the same CI8 plane drawn through a TLUT of those 256 texels is
// the bake, bit for bit. A per-line BLDY ramp then costs one 512-byte TLUT per (layer, EVY) instead of
// one whole-plane bake. The TLUTs live in a keyed pool that is kept across frames: a TLUT is a
// function of its key and the palette half it reads, so gxInvalidateStaleCaches drops the keys whose
// palette entries changed (gxFxTlutInvalidate) and every other key is reused as is. The backdrop's
// key holds its colour and is never stale.
// GPU hazard rule: a buffer is (re)written only while no queued command may still read it, i.e. when
// its stamp (the s_fxTlutEpoch of its last write or GX_LoadTlut) is older than the last GPU drain.
// Every GX frame ends with a drain (gxEffectFrameBegin advances the epoch), so a buffer kept from an
// earlier frame may be rewritten once; when every buffer is in use this epoch, gxFxTlutLoad drains
// itself. A kept buffer is never written by the CPU again until it is rebuilt, and each build ends
// in DCFlushRange. The draw loads its TLUT into kFxTlutSlot just before the layer's draws
// (gxFxTlutLoad) and samples the plane through s_fxCiTexObj, a CI8 texture object over the plane's
// data naming that slot.

static inline int gxFxTlutHash(u64 key) { return (int)((key * 0x9E3779B97F4A7C15ull) >> 56); }

// The buffer a miss may build into: idle (stamped before the last drain), empty first, else least
// recently used. -1: every buffer is in use since the last drain.
static int gxFxTlutVictim()
{
	int v = -1;
	for (int i = 0; i < kFxTluts; ++i) {
		if (s_fxTlutStamp[i] == s_fxTlutEpoch)
			continue;
		if (!s_fxTlutKey[i])
			return i;
		if (v < 0 || (s32)(s_fxTlutStamp[i] - s_fxTlutStamp[v]) < 0)
			v = i;
	}
	return v;
}

// The buffer holding the effect TLUT for `key` (`entries` long), built with build(u16 *tlut) on a miss.
template <class Build>
static int gxFxTlutFind(u64 key, Build build, int entries)
{
	const int h = gxFxTlutHash(key);
	int i = s_fxTlutHint[h];
	if (s_fxTlutKey[i] != key) {
		i = 0;
		while (i < kFxTluts && s_fxTlutKey[i] != key) ++i;
		if (i == kFxTluts) {
			i = gxFxTlutVictim();
			if (i < 0) {   // every buffer may still be pending a load: drain, then reuse
				GBA_ST_FX(s_gbaStFxDrain);
				GX_DrawDone();
				GX_InvalidateTexAll();
				++s_fxTlutEpoch;
				i = gxFxTlutVictim();
			}
			u16 *t = s_fxTlutData + i * 256;
			build(t);
			DCFlushRange(t, entries * sizeof(u16));
			GX_InitTlutObj(&s_fxTlutObj[i], t, GX_TL_RGB5A3, entries);
			s_fxTlutKey[i] = key;
			s_fxTlutSerial[i] = s_fxTlutSerialNext++;
			GBA_ST_FX(s_gbaStFxTlut);
			if (s_fxSlotHeld == i) s_fxSlotHeld = -1;
		}
		s_fxTlutHint[h] = (u8)i;
	}
	return i;
}

// Loads the effect TLUT for `key` into `slot` (`entries` long), building it with build(u16 *tlut) on
// a miss. OBJ fade TLUTs (gxDrawObjLayerWindowed) go into kObjTlutSlot, which every sprite draw reloads.
template <class Build>
static void gxFxTlutLoad(u64 key, Build build, u8 slot = kFxTlutSlot, int entries = 256)
{
	const int i = gxFxTlutFind(key, build, entries);
	s_fxTlutStamp[i] = s_fxTlutEpoch;
	if (slot == kFxTlutSlot) {   // only this function loads kFxTlutSlot: the layers of a band sharing a TLUT load it once
		if (s_fxSlotHeld == i)
			return;
		s_fxSlotHeld = i;
	}
	gxLoadTlut(&s_fxTlutObj[i], slot);
}

// s_fxCiTexObj over a CI8 plane, sampled through kFxTlutSlot.
static GXTexObj *gxFxCiTex(void *data, int w, int h, u8 wrap)
{
	GX_InitTexObjCI(&s_fxCiTexObj, data, w, h, GX_TF_CI8, wrap, wrap, GX_FALSE, kFxTlutSlot);
	GX_InitTexObjFilterMode(&s_fxCiTexObj, GX_NEAR, GX_NEAR);
	return &s_fxCiTexObj;
}

// Copy-back scratch: GX_CopyTex's destination is real system memory, but in
// GX's own block-tiled layout for the copy format (see gx_texformat.h) --
// gxUnswizzle16bpp turns that back into a plain row-major buffer before the
// RGB5A3->GBA-BGR555 conversion pass writes into GBA_screen.
//
// CPU access order (real-HW cache coherency; Dolphin doesn't model it): every frame that copies into
// it issues a fence (gx_fence.h) *after* its last GX_CopyTex (the PE reaches the token only once the
// copies before it have reached memory), and gxCopyBackWait waits for it and then DCInvalidateRange's
// the buffer, so the CPU readers after that (gxComposeAlpha, the cpuRows writes, gxGbaBlitNativeTop's
// per-frame memcpy, the lazy gxGbaReadbackScreen) never see cache lines older than the copy, and the
// cpuRows writes can't race the copy. Every CPU write ends in DCFlushRange (dcbf), so no dirty line is
// left to be evicted over the next frame's copy. The fence also follows every frame command that reads
// memory (only the TMEM invalidate and state restores come after it), so reaching it means the GPU is done with every texture / TLUT the frame read: gxGbaRenderFrame
// waits for it first thing, before any CPU texture write (gxInvalidateStaleCaches' patches, the
// bakes, the effect pool restart in gxEffectFrameBegin). A frame that needs nothing on the CPU right
// away (no compose, no CPU rows) leaves the wait to the first of those, so the VBlank lines emulate
// while the GPU renders (open-items A.15; it used to be a GX_DrawDone under vidmutex).
static void *s_copyBackBuf;
static u32 s_copyBackSz;
static u16 *s_copyBackLinear;
// Exact alpha compose copy targets (see s_pass), allocated on the first frame that needs them.
static void *s_cmpUnder, *s_cmpTopZ, *s_cmpUnderMask;
static u32 s_cmpSz16, s_cmpSz8;
static u16 s_copyFence;   // the token after the last GX frame's copies (0: none pending)

// Waits for the last GX frame's copies (and so for all its GPU work), see above.
static void gxCopyBackWait()
{
	if (!s_copyFence)
		return;
	gxFenceWait(s_copyFence);
	s_copyFence = 0;
	DCInvalidateRange(s_copyBackBuf, s_copyBackSz);
}

// true only while s_copyBackBuf holds *this*
// frame's real GX_CopyTex output (the actual draw+copy path just below,
// not the forced-blank or CPU-bail early returns in gxGbaRenderFrame()) --
// set true right before that function's final `return true`, and false at
// its very first line every call, so every other return path (there are
// several bail points) leaves it false with no need to touch each one.
// Consumed by gxGbaBlitNativeTop(), main.cpp's Draw() direct-present fast
// path -- see that function's comment and gx_gba_render.h's header.
static bool s_lastFrameNative = false;

// Lazy readback: a GX-handled frame leaves GBA_screen rows [s_pendingCpuRows, 160) (and GPU_screen's
// GBA rows) stale; the frame is only in s_copyBackBuf, which the direct present shows as is.
// gbaPpuResolveScreen() (every GBA_screen / GPU_screen reader and the CPU compositor's first line)
// fills them in through gxGbaReadbackScreen().
bool g_gbaScreenPending = false;
static int s_pendingCpuRows;

static bool s_initDone = false;

// Per-BG mosaic textures (gxBuildMosaicTex / gxBuildAffineMosaicTex / gxBuildBitmapMosaicTex), allocated
// on first use: CI8 for text / affine BGs and mode 4, RGB5A3 (s_mosTex16) for the mode 3/5 bitmap.
static const int kMosTexW = 256, kMosTexH = 256;   // pow2 (task 19); rows [0, 160) used
struct GxMosaicTex { GXTexObj texObj[2]; u8 *texData; };   // texObj[slot]: the plane slot's TLUT
static GxMosaicTex s_mosTex[4];
static u16 *s_mosTex16;
static GXTexObj s_mosTex16Obj;
static u16 *s_mosTex16Fx;       // modes 3/5: s_mosTex16 with each line's brighten/darken (gxBuildBitmapMosaicTex)
static GXTexObj s_mosTex16FxObj;
// OBJ mosaic (gxObjMosaicPlan / gxBuildObjMosaicTex): per OAM index, a CI8 texture of the sprite as drawn
// on screen (screen rect x0,y0 w x h, texture tw x th) in s_objMosPool, through the sprite's TLUT.
struct GxObjMosTex { GXTexObj texObj; u32 off; s16 x0, y0; u16 w, h, tw, th; };
static GxObjMosTex s_objMos[128];
static bool s_objMosOn[128];    // this frame draws OAM index i from s_objMos[i]
static u8 *s_objMosPool;
static u32 s_objMosPoolSz;
static u8 *s_objLiftPool;       // gxObjLiftPlan's textures, allocated by the first frame that lifts a pixel
static u16 s_lineMosaic[GBA_SCREEN_H];   // MOSAIC of each line's draw band

bool gxGbaRenderInit()
{
	if (s_initDone)
		return true;

	for (int i = 0; i < 8; ++i) {
		u32 sz = kBgPlaneMaxPx * kBgPlaneMaxPx * sizeof(u16);
		s_bgPlane[i].texData = i < 4 ? memalign(32, sz) : nullptr;   // slot 1: gxAssignPlanes
		if (i < 4 && !s_bgPlane[i].texData) return false;
		if (i < 4) memset(s_bgPlane[i].texData, 0, sz);
		s_bgPlane[i].tlutData = memalign(32, 256 * sizeof(u16));
		if (!s_bgPlane[i].tlutData) return false;
		memset(s_bgPlane[i].tlutData, 0, 256 * sizeof(u16));
		s_bgPlane[i].valid = false;
	}
	s_bgBakeScratch = (u16 *)malloc(kBgPlaneMaxPx * kBgPlaneMaxPx * sizeof(u16));
	if (!s_bgBakeScratch) return false;
	s_bgBakeIdxScratch = (u8 *)malloc((u32)kBgPlaneMaxPx * kBgPlaneMaxPx);
	if (!s_bgBakeIdxScratch) return false;

	for (int i = 0; i < 4; ++i) {
		s_affBgPlane[i].texData = nullptr;
		s_affBgPlane[i].texDataCap = 0;
		s_affBgPlane[i].tlutData = memalign(32, 256 * sizeof(u16));
		if (!s_affBgPlane[i].tlutData) return false;
		memset(s_affBgPlane[i].tlutData, 0, 256 * sizeof(u16));
		s_affBgPlane[i].valid = false;
	}
	s_affBgBakeIdxScratch = (u8 *)malloc((u32)kAffineBgPlaneMaxPx * kAffineBgPlaneMaxPx);
	if (!s_affBgBakeIdxScratch) return false;

	for (int i = 0; i < 128; ++i) {
		u32 sz = kObjTexBufMaxPx * kObjTexBufMaxPx; // CI8 worst case, 1 byte/texel (task 19: pow2 buffers)
		s_objTex[i].texData = memalign(32, sz);
		if (!s_objTex[i].texData) return false;
		memset(s_objTex[i].texData, 0, sz);
		s_objTex[i].tlutData = memalign(32, 256 * sizeof(u16));
		if (!s_objTex[i].tlutData) return false;
		memset(s_objTex[i].tlutData, 0, 256 * sizeof(u16));
		s_objTex[i].valid = false;
	}
	s_objBakeIdxScratch = (u8 *)malloc((u32)kObjTexBufMaxPx * kObjTexBufMaxPx);
	if (!s_objBakeIdxScratch) return false;

	u32 bmpSz = GBA_SCREEN_W * GBA_SCREEN_H * sizeof(u16);
	s_bmpTexData = memalign(32, bmpSz);
	if (!s_bmpTexData) return false;
	memset(s_bmpTexData, 0, bmpSz);
	s_bmpValid = false;

	u32 bmpCiSz = GBA_SCREEN_W * GBA_SCREEN_H; // CI8: 1 byte/texel
	s_bmpTexDataCI = memalign(32, bmpCiSz);
	if (!s_bmpTexDataCI) return false;
	memset(s_bmpTexDataCI, 0, bmpCiSz);
	s_bmpTlutData = memalign(32, 256 * sizeof(u16));
	if (!s_bmpTlutData) return false;
	memset(s_bmpTlutData, 0, 256 * sizeof(u16));
	s_bmpBakeIdxScratch = (u8 *)malloc(bmpCiSz);
	if (!s_bmpBakeIdxScratch) return false;
	s_bmpValidCI = false;
	s_fxTlutData = (u16 *)memalign(32, kFxTluts * 256 * sizeof(u16));
	if (!s_fxTlutData) return false;
	for (int i = 0; i < kFxTluts; ++i) { s_fxTlutKey[i] = 0; s_fxTlutStamp[i] = 0; }

	s_backdropTexData = memalign(32, 32); // GX's minimum texture alloc granularity
	if (!s_backdropTexData) return false;
	memset(s_backdropTexData, 0, 32);
	GX_InitTexObj(&s_backdropTexObj, s_backdropTexData, 1, 1, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_backdropTexObj, GX_NEAR, GX_NEAR); // task 19: GX_LINEAR bleeds (see kGbaGxSamplePoint)
	s_bdFxTexData = memalign(32, 32);
	if (!s_bdFxTexData) return false;
	memset(s_bdFxTexData, 0, 32);
	DCFlushRange(s_bdFxTexData, 32);
	GX_InitTexObjCI(&s_bdFxTexObj, s_bdFxTexData, 1, 1, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, kFxTlutSlot);
	GX_InitTexObjFilterMode(&s_bdFxTexObj, GX_NEAR, GX_NEAR);
	s_backdropValid = false;

	s_copyBackSz = GX_GetTexBufferSize(GBA_SCREEN_W, GBA_SCREEN_H, GX_TF_RGB5A3, GX_FALSE, 0);
	s_copyBackBuf = memalign(32, s_copyBackSz);
	if (!s_copyBackBuf) return false;
	DCInvalidateRange(s_copyBackBuf, s_copyBackSz);   // (an EFB copy target)
	s_copyBackLinear = (u16 *)malloc(GBA_SCREEN_W * GBA_SCREEN_H * sizeof(u16));
	if (!s_copyBackLinear) return false;

	for (int i = 0; i < kEffectSlots; ++i) { s_effectTex[i].texData = nullptr; s_effectTex[i].cap = 0; }
	s_effectBytes = 0;
	s_effectUsed = 0;
	s_effectLimit = 1;

	s_initDone = true;
	return true;
}

void gxGbaRenderShutdown()
{
	// (also after an init that ran out of memory half-way)
	gxCopyBackWait();
	free(s_winTex); s_winTex = nullptr;
	free(s_winTlut); s_winTlut = nullptr;
	s_winBuiltValid = false; s_winTlutLoaded = -1;
	for (int i = 0; i < 8; ++i) { free(s_bgPlane[i].texData); s_bgPlane[i].texData = nullptr; free(s_bgPlane[i].tlutData); s_bgPlane[i].tlutData = nullptr; }
	free(s_bgBakeScratch); s_bgBakeScratch = nullptr;
	free(s_bgBakeIdxScratch); s_bgBakeIdxScratch = nullptr;
	for (int i = 0; i < 4; ++i) { free(s_affBgPlane[i].texData); s_affBgPlane[i].texData = nullptr; s_affBgPlane[i].texDataCap = 0; free(s_affBgPlane[i].tlutData); s_affBgPlane[i].tlutData = nullptr; }
	free(s_affBgBakeIdxScratch); s_affBgBakeIdxScratch = nullptr;
	for (int i = 0; i < 128; ++i) { free(s_objTex[i].texData); s_objTex[i].texData = nullptr; free(s_objTex[i].tlutData); s_objTex[i].tlutData = nullptr; }
	free(s_objBakeIdxScratch); s_objBakeIdxScratch = nullptr;
	free(s_bmpTexData); s_bmpTexData = nullptr;
	free(s_bmpTexDataCI); s_bmpTexDataCI = nullptr;
	free(s_bmpTlutData); s_bmpTlutData = nullptr;
	free(s_bmpBakeIdxScratch); s_bmpBakeIdxScratch = nullptr;
	free(s_fxTlutData); s_fxTlutData = nullptr;
	for (int l = 0; l < 5; ++l) { free(s_fxLineTex[l]); s_fxLineTex[l] = nullptr; }
	free(s_backdropTexData); s_backdropTexData = nullptr;
	free(s_bdFxTexData); s_bdFxTexData = nullptr;
	free(s_copyBackBuf); s_copyBackBuf = nullptr;
	free(s_copyBackLinear); s_copyBackLinear = nullptr;
	free(s_cmpUnder); s_cmpUnder = nullptr;
	free(s_cmpTopZ); s_cmpTopZ = nullptr;
	free(s_cmpUnderMask); s_cmpUnderMask = nullptr;
	for (int i = 0; i < kEffectSlots; ++i) { free(s_effectTex[i].texData); s_effectTex[i].texData = nullptr; s_effectTex[i].cap = 0; }
	s_effectBytes = 0;
	for (int i = 0; i < 4; ++i) { free(s_mosTex[i].texData); s_mosTex[i].texData = nullptr; }
	free(s_mosTex16); s_mosTex16 = nullptr;
	free(s_mosTex16Fx); s_mosTex16Fx = nullptr;
	free(s_objMosPool); s_objMosPool = nullptr; s_objMosPoolSz = 0;
	free(s_objLiftPool); s_objLiftPool = nullptr;
	s_initDone = false;
}

// ---------------------------------------------------------------------
// GX pipeline state: texture-only TEV (replace), alpha blend (so a
// transparent/alpha-0 texel leaves the destination untouched -- exactly the
// CPU compositor's per-pixel opaque/transparent semantics), no depth test
// (painter's-algorithm draw order, same as renderScanline()), orthographic
// projection mapping model-space (x,y) 1:1 onto EFB pixel (x,y). Idempotent
// and cheap; called once per gxGbaRenderFrame() invocation rather than
// cached across frames, since nothing else in this build currently shares
// the GX FIFO with the GBA PPU (no concurrent DS 3D layer in GBA mode).
// ---------------------------------------------------------------------
static void gxSetup2DState()
{
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetColorUpdate(GX_TRUE);

	GX_SetNumChans(1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetChanMatColor(GX_COLOR0A0, (GXColor){255, 255, 255, 255});

	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);

	GX_SetNumTevStages(1);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);

	Mtx44 proj;
	guOrtho(proj, 0, GBA_SCREEN_H, 0, GBA_SCREEN_W, 0, 1);
	GX_LoadProjectionMtx(proj, GX_ORTHOGRAPHIC);

	Mtx mv;
	guMtxIdentity(mv);
	GX_LoadPosMtxImm(mv, GX_PNMTX0);
	GX_SetCurrentMtx(GX_PNMTX0);

	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
}

static void gxDrawQuad(GXTexObj *tex, f32 x0, f32 y0, f32 x1, f32 y1, f32 s0, f32 t0, f32 s1, f32 t1)
{
	gxPassState();
	GX_LoadTexObj(tex, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x0, y0); GX_TexCoord2f32(s0, t0);
		GX_Position2f32(x1, y0); GX_TexCoord2f32(s1, t0);
		GX_Position2f32(x1, y1); GX_TexCoord2f32(s1, t1);
		GX_Position2f32(x0, y1); GX_TexCoord2f32(s0, t1);
	GX_End();
}

// Same screen-space rectangle as gxDrawQuad, but with an independent UV pair
// per corner rather than a single (s0,t0)-(s1,t1) rectangle -- needed for
// affine BG/OBJ, where the quad's 4 corners generally map to a skewed
// parallelogram in texture space, not an axis-aligned rectangle. GX's
// per-pixel UV interpolation across the quad is linear, matching the affine
// transform's own linearity in screen (x,y) exactly.
static void gxDrawQuadFree(GXTexObj *tex, f32 x0, f32 y0, f32 x1, f32 y1,
                           f32 u0, f32 v0, f32 u1, f32 v1, f32 u2, f32 v2, f32 u3, f32 v3)
{
	gxPassState();
	GX_LoadTexObj(tex, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x0, y0); GX_TexCoord2f32(u0, v0);
		GX_Position2f32(x1, y0); GX_TexCoord2f32(u1, v1);
		GX_Position2f32(x1, y1); GX_TexCoord2f32(u2, v2);
		GX_Position2f32(x0, y1); GX_TexCoord2f32(u3, v3);
	GX_End();
}

// ---------------------------------------------------------------------
// Stage 1: bake helpers
// ---------------------------------------------------------------------
struct GxBgLayout {
	u32 charBase, mapBase;
	bool colorMode; // 0=4bpp/16pal, 1=8bpp/256pal
	int mapWtiles, mapHtiles;
};

static GxBgLayout gxBgLayoutFromCnt(u16 cnt)
{
	GxBgLayout li;
	li.charBase = ((cnt >> 2) & 3) * 0x4000;
	li.colorMode = (cnt >> 7) & 1;
	li.mapBase = ((cnt >> 8) & 0x1F) * 0x800;
	int sizeSel = (cnt >> 14) & 3;
	static const int mapWtiles[4] = { 32, 64, 32, 64 };
	static const int mapHtiles[4] = { 32, 32, 64, 64 };
	li.mapWtiles = mapWtiles[sizeSel];
	li.mapHtiles = mapHtiles[sizeSel];
	return li;
}

// A text BG map entry's VRAM address (raw, before gxVramAddr): 32x32-entry screen blocks of 0x800
// bytes, laid out left to right then top to bottom.
static inline u32 gxBgMapEntryAddr(u32 mapBase, int mapWtiles, int tx, int ty)
{
	int blockIdx = tx / 32 + (ty / 32) * (mapWtiles / 32);
	return mapBase + blockIdx * 0x800 + ((ty % 32) * 32 + (tx % 32)) * 2;
}

// One text BG map entry's 8x8 texels, row-major with the entry's flips applied, as the CI8 bake's
// combined 8-bit index: palNum*16+idx for 4bpp (not the raw nibble -- see the CI8 comment block in
// gxBakeBgPlane for why 4bpp text BG can't use plain CI4), idx for 8bpp. Index 0 of each 16-colour
// sub-bank (4bpp) / index 0 (8bpp) is transparent.
static inline void gxDecodeBgTile(u32 charBase, bool colorMode, u16 entry, u8 *out)
{
	int tileNum = entry & 0x3FF;
	bool hflip = (entry >> 10) & 1;
	bool vflip = (entry >> 11) & 1;
	int palNum = (entry >> 12) & 0xF;
	if (charBase + tileNum * (colorMode ? 64 : 32) >= 0x10000) {   // sampleTextBg: the BGs do not reach the OBJ tiles
		memset(out, 0, 64);
		return;
	}
	for (int suby = 0; suby < 8; ++suby) {
		int srcY = vflip ? 7 - suby : suby;
		for (int subx = 0; subx < 8; ++subx) {
			int srcX = hflip ? 7 - subx : subx;
			if (!colorMode) {
				u32 tileAddr = charBase + tileNum * 32 + srcY * 4 + srcX / 2;
				u8 byte = T1ReadByte(MMU.GBA_VRAM, gxVramAddr(tileAddr));
				int idx = (srcX & 1) ? (byte >> 4) : (byte & 0xF);
				out[suby * 8 + subx] = (u8)(palNum * 16 + idx);
			} else {
				u32 tileAddr = charBase + tileNum * 64 + srcY * 8 + srcX;
				out[suby * 8 + subx] = T1ReadByte(MMU.GBA_VRAM, gxVramAddr(tileAddr));
			}
		}
	}
}

// The BGxCNT bits a baked plane depends on: text char/map base, colour mode, size; affine char/map
// base, size, wrap (priority and mosaic are applied at draw time).
static inline u16 gxPlaneCfg(bool affine, u16 cnt) { return cnt & (affine ? 0xFF0C : 0xDF8C); }

// Writes one decoded text BG tile (gxDecodeBgTile) into a swizzled CI8 plane `mapWpx` texels wide. A CI8
// block is 8x4 texels, 32 bytes row-major, so tile (tx, ty) is exactly blocks (tx, 2ty) and (tx, 2ty+1)
// and each is 32 contiguous bytes of t (one cache line each). Returns the first block's address.
static inline u8 *gxPutBgTile(u8 *tex, int mapWpx, int tx, int ty, const u8 *t)
{
	u8 *b0 = tex + ((2 * ty) * (mapWpx / 8) + tx) * 32;
	memcpy(b0, t, 32);
	memcpy(b0 + mapWpx * 4, t + 32, 32);   // next block row: mapWpx / 8 blocks of 32 bytes
	return b0;
}

// Bakes plane `pi` (bg + 4 * slot) from BGxCNT `cnt` (gxAssignPlanes: the config of the bands drawing
// from it). Brighten/darken draws the plane through an effect TLUT (gxFxTlutLoad), never a re-bake.
static void gxBakeBgPlane(int pi, u16 cnt)
{
	GBA_ST_FX(s_gbaStBgBake);
	GxBgLayout li = gxBgLayoutFromCnt(cnt);
	int mapWpx = li.mapWtiles * 8, mapHpx = li.mapHtiles * 8;

	GxBgPlaneCache &pc = s_bgPlane[pi];
	for (int ty = 0; ty < li.mapHtiles; ++ty) {
		for (int tx = 0; tx < li.mapWtiles; ++tx) {
			u8 t[64];
			gxDecodeBgTile(li.charBase, li.colorMode, T1ReadWord(MMU.GBA_VRAM, gxVramAddr(gxBgMapEntryAddr(li.mapBase, li.mapWtiles, tx, ty))), t);
			gxPutBgTile((u8 *)pc.texData, mapWpx, tx, ty, t);   // straight into the swizzled texture
		}
	}

	// CI8 raw-index bake, replacing the old
	// pre-resolved RGB5A3 bake, for the persistent cache --
	// see gx_gba_render.h's "Native CI4/CI8" section. Both 4bpp and 8bpp
	// text BG content are baked into the SAME CI8 format (not CI4 for
	// 4bpp, despite the task brief's literal wording) using an 8-bit
	// COMBINED index (palNum*16+idx for 4bpp, idx directly for 8bpp) --
	// a deliberate, documented deviation: a text BG map entry carries its
	// OWN palNum per TILE (bits 12-15), so a single baked plane texture
	// routinely spans multiple different 16-color sub-banks (palNum
	// values) across its tiles, but GX binds exactly one TLUT per texture
	// object per draw call -- a 16-entry CI4 TLUT could only ever
	// correctly represent ONE of those sub-banks, silently corrupting
	// every tile using a different one. The combined index already
	// exactly matches gxBgPalColor()'s own existing palette-offset math,
	// and a 256-entry
	// CI8 TLUT spanning the *whole* BG palette bank makes every possible
	// combined-index value resolve correctly regardless of which
	// sub-banks this plane's tiles actually reference -- still a real,
	// correct bandwidth/TMEM win over RGB5A3 (8 bits/texel instead of 16),
	// just not the maximal 4-bit win a per-palette-group multi-draw
	// scheme (docs/ARCHITECTURE.md's "Extended-palette 2D
	// BGs" option) would have given for the 4bpp case -- that multi-draw
	// scheme is a real, larger follow-up, not attempted this pass.
	DCFlushRange(pc.texData, (u32)mapWpx * mapHpx);

	// Index-0 transparency (see gx_gba_render.h "Native CI4/CI8" and the
	// two correctness subtleties in this task's log entry): GBA hardware
	// treats palette index 0 WITHIN EACH 16-color sub-bank as transparent
	// for 4bpp tile texels -- i.e. every combined index that's a multiple
	// of 16 (palNum*16+0, for every palNum 0-15), not just combined index
	// 0 itself. For 8bpp there's only one bank, so only combined index 0
	// is transparent.
	u16 *tlut = (u16 *)pc.tlutData;
	for (int e = 0; e < 256; ++e) {
		bool transparentEntry = li.colorMode ? (e == 0) : ((e & 0xF) == 0);
		tlut[e] = transparentEntry ? kTransparentTexel : gxOpaqueTexel(gxBgPalColor(e));
	}
	DCFlushRange(pc.tlutData, 256 * sizeof(u16));
	u8 tlutSlot = gxBgTlutSlot(pi);
	GX_InitTlutObj(&pc.tlutObj, pc.tlutData, GX_TL_RGB5A3, 256);
	gxLoadTlut(&pc.tlutObj, tlutSlot);
	GX_InitTexObjCI(&pc.texObj, pc.texData, mapWpx, mapHpx, GX_TF_CI8, GX_REPEAT, GX_REPEAT, GX_FALSE, tlutSlot);
	GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR); // task 19: GX_LINEAR bleeds (see kGbaGxSamplePoint)
	pc.mapWpx = (u16)mapWpx;
	pc.mapHpx = (u16)mapHpx;
	pc.cfgCharBase = li.charBase;
	pc.cfgMapBase = li.mapBase;
	pc.cfgColorMode = li.colorMode;
	pc.cfgKey = gxPlaneCfg(false, cnt);
	pc.tlutStale = false;
	pc.valid = true;
}

// Affine BG map entries are 1 byte (tile index 0-255 into a fixed 8bpp
// charset), no per-tile flip -- unlike text mode's 2-byte entries with
// hflip/vflip/palette bits. pi: (bg - 2) + 2 * slot, as gxBakeBgPlane.
static void gxBakeAffineBgPlane(int pi, u16 cnt)
{
	GBA_ST_FX(s_gbaStAffBake);
	u32 charBase = ((cnt >> 2) & 3) * 0x4000;
	u32 mapBase = ((cnt >> 8) & 0x1F) * 0x800;
	int sizeSel = (cnt >> 14) & 3;
	int mapTiles = 16 << sizeSel; // 16/32/64/128
	int mapPx = mapTiles * 8;
	bool wrap = (cnt >> 13) & 1;

	// CI8 raw-index bake for the persistent
	// cache -- affine BG map entries are a full byte (0-255) indexing
	// directly into an always-8bpp charset with NO per-tile palette
	// selection (unlike text mode), so this is a clean, exact CI8
	// conversion: one 256-entry TLUT covering the whole BG palette bank,
	// no combined-index trick needed.
	//
	// Buffer padding: +8, not +4, when bordered (see kAffineBgPlaneMaxPx's
	// comment) -- CI8's block shape is 8x4 (gx_texformat.h), and mapPx+4
	// isn't guaranteed to be a multiple of 8 the way mapPx+8 is (mapPx
	// itself always is). The wrap (unbordered) case needs no padding at
	// all -- mapPx is already a multiple of 8.
	int bufPx = wrap ? mapPx : gxAffineBufDim(mapPx);
	int borderOff = wrap ? 0 : 1;
	// Zero the WHOLE buffer up front (index 0 == transparent via the TLUT
	// built below) rather than writing an explicit 1-texel border loop
	// afterward -- this also correctly zeros the extra unused padding
	// columns/rows beyond the real 1-texel border (indices [mapPx+2,
	// bufPx) when bordered), which a border-only loop would leave as
	// stale scratch-buffer content; GX_CLAMP never samples out there, but
	// zeroing is cheap and removes any doubt.
	memset(s_affBgBakeIdxScratch, 0, (size_t)bufPx * bufPx);
	for (int ty = 0; ty < mapTiles; ++ty) {
		for (int tx = 0; tx < mapTiles; ++tx) {
			u32 entryAddr = mapBase + (ty * mapTiles + tx);
			u8 tileNum = T1ReadByte(MMU.GBA_VRAM, gxVramAddr(entryAddr));
			for (int suby = 0; suby < 8; ++suby) {
				for (int subx = 0; subx < 8; ++subx) {
					u32 tileAddr = charBase + tileNum * 64 + suby * 8 + subx;
					u8 idx = T1ReadByte(MMU.GBA_VRAM, gxVramAddr(tileAddr));
					int dstX = tx * 8 + subx + borderOff;
					int dstY = ty * 8 + suby + borderOff;
					s_affBgBakeIdxScratch[dstY * bufPx + dstX] = idx;
				}
			}
		}
	}

	GxAffineBgPlaneCache &pc = s_affBgPlane[pi];
	u32 needed = (u32)bufPx * bufPx; // CI8: 1 byte/texel
	if (needed > pc.texDataCap) {
		if (pc.texData) free(pc.texData);
		pc.texData = memalign(32, needed);
		pc.texDataCap = pc.texData ? needed : 0;
	}
	if (!pc.texData) { pc.valid = false; return; }

	GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
	gxSwizzle8bpp(s_affBgBakeIdxScratch, (u8 *)pc.texData, blk.texelsWide, blk.texelsTall, bufPx, bufPx);
	DCFlushRange(pc.texData, needed);

	// Index-0 transparency: affine BG tile texels use idx!=0 as their
	// opacity test (gba_ppu.cpp sampleAffineBg), so TLUT entry 0
	// must be forced alpha=0 regardless of its real stored RGB -- this is
	// also what makes the border-clamp technique (border/padding filled
	// with raw index 0 above) keep working under CI8.
	u16 *tlut = (u16 *)pc.tlutData;
	for (int e = 0; e < 256; ++e)
		tlut[e] = (e == 0) ? kTransparentTexel : gxOpaqueTexel(gxBgPalColor(e));
	DCFlushRange(pc.tlutData, 256 * sizeof(u16));
	u8 tlutSlot = gxAffineBgTlutSlot(pi);
	GX_InitTlutObj(&pc.tlutObj, pc.tlutData, GX_TL_RGB5A3, 256);
	gxLoadTlut(&pc.tlutObj, tlutSlot);
	u8 wm = wrap ? GX_REPEAT : GX_CLAMP;
	GX_InitTexObjCI(&pc.texObj, pc.texData, bufPx, bufPx, GX_TF_CI8, wm, wm, GX_FALSE, tlutSlot);
	GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR); // task 19: GX_LINEAR bleeds (see kGbaGxSamplePoint)
	pc.mapPx = (u16)mapPx;
	pc.bufPx = (u16)bufPx;
	pc.wrap = wrap;
	pc.cfgCharBase = charBase;
	pc.cfgMapBase = mapBase;
	pc.cfgKey = gxPlaneCfg(true, cnt);
	pc.tlutStale = false;
	pc.valid = true;
}

static void gxBakeBackdrop()
{
	u16 texel = gxOpaqueTexel(gxBgPalColor(0));
	((u16 *)s_backdropTexData)[0] = texel;
	DCFlushRange(s_backdropTexData, 32);
	s_backdropValid = true;
}


// Scans OAM for this frame's visible, drawable, non-window OBJ entries
// (both regular and affine -- see gx_gba_render.h). Mirrors renderObjLine()'s
// OAM field decode (gba_ppu.cpp) exactly, including that attribute0 bit9 is
// the OBJ-disable bit for a regular sprite but the double-size flag for an
// affine one (they share the bit; GBATek's actual hardware layout, not a
// coincidence in this codebase).
static bool gxCollectVisibleObj(u16 dispcnt)
{
	s_objDrawCount = 0;
	if (!((dispcnt >> 12) & 1))
		return true; // OBJ disabled entirely: trivially "collected", zero sprites

	for (int i = 0; i < 128; ++i) {
		u32 oamOff = i * 8;
		u16 a0 = T1ReadWord(MMU.GBA_OAM, oamOff);
		u16 a1 = T1ReadWord(MMU.GBA_OAM, oamOff + 2);
		u16 a2 = T1ReadWord(MMU.GBA_OAM, oamOff + 4);

		bool affine = (a0 >> 8) & 1;
		bool doubleOrDisable = (a0 >> 9) & 1;
		if (!affine && doubleOrDisable) continue; // OBJ-disable bit
		int objMode = (a0 >> 10) & 3;
		if (objMode == 2) continue; // OBJ-window entries don't draw pixels
		if ((dispcnt & 7) >= 3 && (a2 & 0x3FF) < 512) continue; // bitmap modes: not drawn (renderObjLine)
		int shape = (a0 >> 14) & 3;
		if (shape == 3) continue;

		int sizeSel = (a1 >> 14) & 3;
		int w = s_objSizeW[shape][sizeSel];
		int h = s_objSizeH[shape][sizeSel];
		if (w == 0 || w > kObjTexMaxPx || h > kObjTexMaxPx) continue;

		int boxW = w, boxH = h;
		if (affine && doubleOrDisable) { boxW *= 2; boxH *= 2; } // double-size affine

		int y = a0 & 0xFF;
		if (y >= 160) y -= 256;
		int x = a1 & 0x1FF;
		if (x >= 240) x -= 512;
		if (x + boxW <= 0 || x >= GBA_SCREEN_W || y + boxH <= 0 || y >= GBA_SCREEN_H) continue;

		GxObjDraw &d = s_objDraws[s_objDrawCount++];
		d.x = (s16)x; d.y = (s16)y;
		d.boxW = (u16)boxW; d.boxH = (u16)boxH;
		d.texW = (u16)w; d.texH = (u16)h;
		d.priority = (u8)((a2 >> 10) & 3);
		d.affine = affine;
		if (affine) {
			int grp = (a1 >> 9) & 0x1F;
			d.pa = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 6);
			d.pb = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 14);
			d.pc = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 22);
			d.pd = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 30);
			d.hflip = d.vflip = false;
		} else {
			d.hflip = (a1 >> 12) & 1;
			d.vflip = (a1 >> 13) & 1;
		}
		d.oamIndex = (u8)i;
		d.semiTransparent = (objMode == 1);
		if (y + boxH > 256 && !((a0 >> 12) & 1)) {   // renderObjLine: a tall box goes on at the top
			s_objDraws[s_objDrawCount] = d;
			s_objDraws[s_objDrawCount++].y = (s16)(y - 256);
		}
	}
	return true;
}

// ---------------------------------------------------------------------
// per-OAM-index re-bake gate. A baked OBJ
// texture is a pure function of (DISPCNT's OBJ 1D/2D mapping bit, this
// OAM entry's own color-mode/shape/size/tile-index/palette-index fields,
// and the exact VRAM tile bytes + palette bytes that configuration reads)
// -- nothing else. Screen position/priority/flip and the affine matrix
// are read fresh every frame regardless (gxCollectVisibleObj/
// gxAffineObjTexCorner) and never affect the baked pixels, so they are
// deliberately NOT part of this dependency set -- including them would
// only defeat the cache for ordinary moving/animating-via-matrix sprites
// without buying any extra correctness.
// ---------------------------------------------------------------------

// Page-granularity range query built on top of GxDirtyBitmap's existing
// isPageDirty() -- see gx_frameplan.h; no new dirty-tracking infrastructure,
// just a range-shaped consumer of what's already there.
static bool gxRangeDirty(const GxDirtyBitmap &bm, u32 offset, u32 size)
{
	if (size == 0) return false;
	u32 pageSize = bm.pageSize();
	if (pageSize == 0) return bm.anyDirty(); // untracked bitmap: conservative fallback
	u32 first = offset / pageSize;
	u32 last = (offset + size - 1) / pageSize;
	for (u32 p = first; p <= last; ++p)
		if (bm.isPageDirty(p)) return true;
	return false;
}

// Wraps a raw VRAM byte range [rawAddr, rawAddr+len) through gxVramAddr()'s
// own mirror-wrap rule (see its comment) and queries dirty status for the
// resulting real-VRAM sub-range(s). Shared by every VRAM dependency check in
// this file (OBJ, task 4; BG/affine-BG, task 5) rather than duplicated per
// caller. A span landing entirely on one side of the 0x18000 mirror boundary
// just needs that one offset normalized; a span straddling it is checked as
// two sub-ranges. A span reaching past the 17-bit mask boundary gxVramAddr
// applies per-byte (addr & 0x1FFFF) is pathological (e.g. an OBJ tileNum near
// its 10-bit max combined with a large sprite, or a BG char-base index 3
// combined with 8bpp's full 1024-tile addressable range -- see
// gxBgPlaneNeedsRebake) and not worth reasoning about precisely -- bail
// conservative (treat as dirty) instead.
static bool gxVramSpanDirty(u32 rawAddr, u32 len)
{
	u32 end = rawAddr + len;
	if (end > 0x20000) return true;
	if (rawAddr < 0x18000 && end > 0x18000) {
		return gxRangeDirty(g_gbaFramePlan.vram, rawAddr, 0x18000 - rawAddr) ||
		       gxRangeDirty(g_gbaFramePlan.vram, 0x18000 - 0x8000, end - 0x18000);
	}
	u32 m = (rawAddr >= 0x18000) ? (rawAddr - 0x8000) : rawAddr;
	return gxRangeDirty(g_gbaFramePlan.vram, m, len);
}

// OBJ char-VRAM byte range dirty check for a `tilesW`x`tilesH` (in whole 8px tiles) sprite starting
// at `tileNum`: the bytes gxObjTexelAddr reads for it (see there).
static bool gxObjVramDepsDirty(bool oneDim, bool colorMode, int tileNum, int tilesW, int tilesH)
{
	const u32 tileBytes = colorMode ? 64 : 32;
	if (oneDim) {
		// Contiguous from tileNum*32 (gxVramSpanDirty's mirror rule wraps it within OBJ VRAM).
		return gxVramSpanDirty(0x10000 + (u32)tileNum * 32, (u32)tilesW * tilesH * tileBytes);
	}
	// 2D: one span per 1 KB grid row, wrapping within the row.
	const u32 cb = (u32)(tileNum & ~(int)colorMode) * 32, col = cb & 0x3E0, len = (u32)tilesW * tileBytes;
	for (int tileY = 0; tileY < tilesH; ++tileY) {
		const u32 row = 0x10000 + (((cb & 0x7C00) + (u32)tileY * 0x400) & 0x7FFF);
		if (col + len <= 0x400 ? gxVramSpanDirty(row + col, len) : gxVramSpanDirty(row, 0x400))
			return true;
	}
	return false;
}

// Palette dependency: a 4bpp sprite only ever reads its own 16-entry
// sub-palette (palNum*16..+15); an 8bpp sprite reads the full 256-entry
// OBJ palette bank (see gxBakeObjTexture's gxObjPalColor(idx) call, no
// palNum offset at all in that branch) -- so, contrary to a naive
// "whole OBJ palette bank is always a dependency" assumption, most
// sprites (4bpp is the overwhelmingly common case) only actually care
// about a 32-byte slice.
static bool gxObjPaletteDepsDirty(bool colorMode, int palNum)
{
	if (colorMode) // 8bpp
		return gxRangeDirty(g_gbaFramePlan.palette, 0x200, 512);
	return gxRangeDirty(g_gbaFramePlan.palette, 0x200 + (u32)palNum * 32, 32);
}

// Dependency test of a slot's OWN cached fingerprint (the config its current
// bake was built from), independent of what the OAM entry says now. Used both
// by gxObjNeedsRebake (fingerprint matches -> same answer as with the live
// fields) and by the task 21 not-drawn invalidation pass.
static bool gxObjSlotDepsDirty(const GxObjTexSlot &slot)
{
	if (gxObjVramDepsDirty(slot.oneDim, slot.colorMode, slot.tileNum, slot.texW / 8, slot.texH / 8))
		return true;
	return gxObjPaletteDepsDirty(slot.colorMode, slot.palNum);
}

// Task 23: split form of gxObjSlotDepsDirty(), same rationale as the BG-plane
// split helpers above.
static void gxObjSlotDepsDirtySplit(const GxObjTexSlot &slot, bool *vramDirty, bool *palDirty)
{
	*vramDirty = gxObjVramDepsDirty(slot.oneDim, slot.colorMode, slot.tileNum, slot.texW / 8, slot.texH / 8);
	*palDirty = gxObjPaletteDepsDirty(slot.colorMode, slot.palNum);
}

// Task 23: rebuild ONLY this sprite slot's TLUT -- see gxRebuildBgPlaneTlut's
// identical rationale. Mirrors gxBakeObjTexture's TLUT-build block exactly.
// No GX_LoadTlut here: s_objTex[] slots share ONE hardware TLUT name
// (kObjTlutSlot), reloaded from slot.tlutData at DRAW time every draw
// regardless of whether this frame rebaked or rebuilt-only (see
// gxDrawObjLayerWindowed) -- a full bake relies on exactly the same reload,
// so this fast path needs no extra bookkeeping to stay correct.
static void gxRebuildObjTlut(GxObjTexSlot &slot)
{
	u16 *tlut = (u16 *)slot.tlutData;
	if (slot.colorMode) {
		for (int e = 0; e < 256; ++e)
			tlut[e] = (e == 0) ? kTransparentTexel : gxOpaqueTexel(gxObjPalColor(e));
		DCFlushRange(slot.tlutData, 256 * sizeof(u16));
		GX_InitTlutObj(&slot.tlutObj, slot.tlutData, GX_TL_RGB5A3, 256);
	} else {
		for (int e = 0; e < 16; ++e)
			tlut[e] = (e == 0) ? kTransparentTexel : gxOpaqueTexel(gxObjPalColor(slot.palNum * 16 + e));
		DCFlushRange(slot.tlutData, 16 * sizeof(u16));
		GX_InitTlutObj(&slot.tlutObj, slot.tlutData, GX_TL_RGB5A3, 16);
	}
}

// True if s_objTex[d.oamIndex] is stale and gxBakeObjTexture() needs to
// run for it this frame -- either its own OAM fields changed since the
// last bake into this slot (including a completely different sprite now
// occupying this OAM index: its tile-index/shape/size/color-mode/
// palette-index will essentially always differ, and even in the
// coincidental case they don't, the resulting bake is provably identical
// bytes since both bakes read the same VRAM/palette bytes under the same
// field values), or its fields are unchanged but the exact VRAM/palette
// bytes that configuration depends on were written since.
// Task 23: when the config fingerprint and the VRAM tile bytes are unchanged
// and only this sprite's palette dependency was written, this rebuilds the
// TLUT in place (cheap: 32-512 bytes) and returns false -- no full re-bake
// (re-decode + re-swizzle + re-upload of the index texture) needed.
static bool gxObjNeedsRebake(u16 dispcnt, const GxObjDraw &d)
{
	GxObjTexSlot &slot = s_objTex[d.oamIndex];

	u32 oamOff = d.oamIndex * 8;
	u16 a0 = T1ReadWord(MMU.GBA_OAM, oamOff);
	u16 a2 = T1ReadWord(MMU.GBA_OAM, oamOff + 4);
	bool colorMode = (a0 >> 13) & 1;
	int tileNum = a2 & 0x3FF;
	int palNum = (a2 >> 12) & 0xF;
	bool oneDim = (dispcnt >> 6) & 1;

	bool sameConfig = slot.valid &&
		slot.oneDim == oneDim && slot.colorMode == colorMode &&
		slot.tileNum == tileNum && slot.palNum == (u8)palNum &&
		slot.texW == d.texW && slot.texH == d.texH;
	if (!sameConfig)
		return true;

	bool vramDirty, palDirty;
	gxObjSlotDepsDirtySplit(slot, &vramDirty, &palDirty);
	if (vramDirty)
		return true;
	if (palDirty)
		gxRebuildObjTlut(slot);
	return false;
}

// ---------------------------------------------------------------------
// backdrop + per-BG-plane re-bake gates, same
// fingerprint + gxRangeDirty()/gxVramSpanDirty() pattern as task 4's OBJ
// gate above -- replaces the single coarse `g_gbaFramePlan.vram.anyDirty()
// || palette.anyDirty()` check that used to gate the backdrop and all four
// BG planes together (see gxGbaRenderFrame).
//
// Dependency-range design (see this task's log section for the full
// writeup):
//  - Text BG char-VRAM range: this file's existing bake loop only ever
//    reads tile indices actually present in the current tilemap, so a
//    byte-exact dependency would need to walk the map first (same cost as
//    the bake itself) just to decide whether to bake. Deliberately NOT
//    done: instead this uses a conservative superset, [charBase, charBase +
//    1024*tileBytes) -- the full range any of the map's 10-bit tile indices
//    could possibly address at this BG's current color depth. Note this is
//    wider than "one 16KB char-base block": a 10-bit tile index can reach
//    up to 2 blocks (4bpp, 32KB) or 4 blocks (8bpp, 64KB) past the selected
//    base, so a single-block range would have been an UNDER-count (a real
//    correctness bug, not just an imprecision) -- widened here per this
//    task's "when in doubt, widen" rule rather than trusting a single-block
//    assumption that doesn't hold for every BGxCNT color-depth combination.
//  - Text BG map-VRAM range: [mapBase, mapBase + mapWtiles*mapHtiles*2) --
//    exact, not conservative: gxBakeBgPlane's own blockIdx addressing
//    (blockIdx = blockX + blockY*(mapWtiles/32)) always produces a
//    contiguous span of whole 0x800-byte blocks starting at mapBase for
//    every one of the four BGxCNT size selectors, so this range is a
//    precise description of what the bake loop reads, no map-walk needed.
//  - Affine BG char-VRAM range: [charBase, charBase + 256*64) -- affine
//    tile indices are a full byte (0-255) into an always-8bpp (64
//    bytes/tile) charset, so this is the exact full addressable range, not
//    an approximation.
//  - Affine BG map-VRAM range: [mapBase, mapBase + mapTiles*mapTiles) --
//    exact (1 byte per map entry, contiguous, no block-splitting like text
//    mode).
//  - Palette: every BG plane (4bpp text, 8bpp text, and affine, which is
//    always 8bpp) gates on the *whole* 512-byte BG palette bank rather than
//    the tightest-possible per-map-entry sub-palette. Unlike OBJ (task 4),
//    a sprite has one fixed OAM palNum field, so tracking its exact
//    16-color sub-palette is free; a text BG's map has a DIFFERENT palNum
//    per tile entry, so computing the exact set of referenced sub-palettes
//    would require the same full map walk the char-VRAM case above already
//    declined for the same reason (chicken-and-egg with the bake itself).
//    512 bytes is small next to the VRAM savings already made above, so
//    this is a deliberately simple, safe choice, not an oversight.
//
// HOFS/VOFS (scroll) and, for affine, PA/PB/PC/PD/reference-point are
// intentionally NOT part of any fingerprint here -- see gx_gba_render.h and
// task 4's identical note for OBJ's affine matrix: those are read fresh
// every frame via UV/quad math (gxDrawBgQuad/gxDrawAffineBgQuad) and never
// affect the baked texture's pixels, so including them would only defeat
// the cache for ordinary scrolling/rotation without buying correctness.
// ---------------------------------------------------------------------

static bool gxBackdropNeedsRebake()
{
	if (!s_backdropValid)
		return true;
	// gxBakeBackdrop() reads exactly gxBgPalColor(0) == palette offset 0,
	// 2 bytes (T1ReadWord(MMU.GBA_PALETTE, 0*2)).
	return gxRangeDirty(g_gbaFramePlan.palette, 0, 2);
}

// Task 21/23: VRAM (char+map) dependency test from the plane's cached fingerprint (see
// gxObjSlotDepsDirty). The palette half is separate (gxBgPlanePalInvalidate): the text-BG TLUT (see
// gxBakeBgPlane) is a pure function of the BG palette bank -- it never walks the tilemap, so a
// palette change only rebuilds the TLUT, with no tilemap/tile re-decode, re-swizzle or re-upload
// of the (unchanged) index texture at all.
static bool gxBgPlaneVramDirty(const GxBgPlaneCache &pc)
{
	u32 tileBytes = pc.cfgColorMode ? 64 : 32;
	if (gxVramSpanDirty(pc.cfgCharBase, 1024u * tileBytes))
		return true;
	u32 mapRangeBytes = (u32)(pc.mapWpx / 8) * (u32)(pc.mapHpx / 8) * 2;
	return gxVramSpanDirty(pc.cfgMapBase, mapRangeBytes);
}

// Task 23: rebuild ONLY a text BG plane's TLUT (see the identical index-0
// transparency rule inside gxBakeBgPlane -- kept in sync with it, not a
// reimplementation) without touching pc.texData (the CI8 index texture),
// which is kept current by gxInvalidateStaleCaches (patched or dropped).
static void gxRebuildBgPlaneTlut(GxBgPlaneCache &pc, u8 tlutSlot)
{
	GBA_ST_FX(s_gbaStBgTlut);
	u16 *tlut = (u16 *)pc.tlutData;
	for (int e = 0; e < 256; ++e) {
		bool transparentEntry = pc.cfgColorMode ? (e == 0) : ((e & 0xF) == 0);
		tlut[e] = transparentEntry ? kTransparentTexel : gxOpaqueTexel(gxBgPalColor(e));
	}
	DCFlushRange(pc.tlutData, 256 * sizeof(u16));
	GX_InitTlutObj(&pc.tlutObj, pc.tlutData, GX_TL_RGB5A3, 256);
	gxLoadTlut(&pc.tlutObj, tlutSlot);
}

// Re-decodes, straight into the swizzled CI8 texture, only the map entries of a valid plane whose
// entry bytes or tile bytes were written this frame (page granularity, gxVramSpanDirty). Every other
// texel is a function of unwritten bytes, so the result is byte-identical to a full gxBakeBgPlane()
// from the same config; the TLUT is untouched (palette writes: tlutStale). Tiles are tested per
// 256-byte VRAM page (a tile never straddles one), map entries per 32-entry row segment (64 bytes,
// one page); with no tile written only the written segments are read. Each rewritten tile flushes
// its own two cache lines (gxPutBgTile).
static void gxPatchBgPlane(GxBgPlaneCache &pc)
{
	GBA_ST_FX(s_gbaStBgPatch);
	const u32 tileBytes = pc.cfgColorMode ? 64 : 32;
	const int mapWtiles = pc.mapWpx / 8, mapHtiles = pc.mapHpx / 8;
	const int tilesPerPage = 256 / (int)tileBytes;
	bool tileDirty[1024];
	bool anyTile = false;
	for (int t = 0; t < 1024; t += tilesPerPage) {
		const bool d = gxVramSpanDirty(pc.cfgCharBase + t * tileBytes, 256);
		memset(tileDirty + t, d, tilesPerPage);
		anyTile |= d;
	}
#ifdef GBA_MUTATE_BGPATCH
	memset(tileDirty, 0, sizeof tileDirty);   // fixture check (tools/gba-refcheck/bgpatch.s): tile writes missed
	anyTile = false;
#endif
	u8 *tex = (u8 *)pc.texData;
	for (int ty = 0; ty < mapHtiles; ++ty) {
		for (int bx = 0; bx < mapWtiles; bx += 32) {
			const u32 segAddr = gxBgMapEntryAddr(pc.cfgMapBase, mapWtiles, bx, ty);
			const bool segDirty = gxVramSpanDirty(segAddr, 64);
			if (!segDirty && !anyTile)
				continue;
			for (int i = 0; i < 32; ++i) {
				const u16 entry = T1ReadWord(MMU.GBA_VRAM, gxVramAddr(segAddr + i * 2));
				if (!tileDirty[entry & 0x3FF] && !segDirty)
					continue;
				u8 t[64];
				gxDecodeBgTile(pc.cfgCharBase, pc.cfgColorMode, entry, t);
				u8 *b0 = gxPutBgTile(tex, pc.mapWpx, bx + i, ty, t);
				DCFlushRange(b0, 32);
				DCFlushRange(b0 + pc.mapWpx * 4, 32);
			}
		}
	}
}

// True if s_bgPlane[pi] is not valid or its tile/map layout changed since the
// last bake into this slot, i.e. gxBakeBgPlane(pi, cnt) needs to run for it this
// frame. Dependency writes were already applied by gxInvalidateStaleCaches()
// this frame (texels patched, or `valid` cleared). Task 23: a palette-only
// write leaves the index texture as is and only rebuilds the TLUT here
// (cheap: 512 bytes).
static bool gxBgPlaneNeedsRebake(int pi, const GxBgLayout &li)
{
	GxBgPlaneCache &pc = s_bgPlane[pi];
	int mapWpx = li.mapWtiles * 8, mapHpx = li.mapHtiles * 8;

	bool sameConfig = pc.valid &&
		pc.cfgCharBase == li.charBase && pc.cfgMapBase == li.mapBase &&
		pc.cfgColorMode == li.colorMode &&
		pc.mapWpx == (u16)mapWpx && pc.mapHpx == (u16)mapHpx;
	if (!sameConfig)
		return true;
	if (pc.tlutStale) {
		gxRebuildBgPlaneTlut(pc, gxBgTlutSlot(pi));
		pc.tlutStale = false;
	}
	return false;
}

// Task 21: VRAM dependency test from the affine plane's cached fingerprint (palette: as
// gxBgPlaneVramDirty; the affine TLUT is also a pure function of the BG palette bank).
static bool gxAffineBgPlaneVramDirty(const GxAffineBgPlaneCache &pc)
{
	if (gxVramSpanDirty(pc.cfgCharBase, 256u * 64))
		return true;
	u32 mapTiles = (u32)pc.mapPx / 8;
	return gxVramSpanDirty(pc.cfgMapBase, mapTiles * mapTiles);
}

// As gxPatchBgPlane, for an affine plane: re-decodes only the map entries whose entry byte or
// 8bpp tile was written, into the bordered swizzled CI8 texture (gxBakeAffineBgPlane's layout).
// The border/padding is index 0 and never written, so the result equals a full bake. Each rewritten
// tile flushes the block rows it touches (the border offset makes it straddle blocks).
static void gxPatchAffineBgPlane(GxAffineBgPlaneCache &pc)
{
	GBA_ST_FX(s_gbaStBgPatch);
	bool tileDirty[256];
	for (int t = 0; t < 256; ++t)
		tileDirty[t] = gxVramSpanDirty(pc.cfgCharBase + t * 64, 64);
#ifdef GBA_MUTATE_BGPATCH
	memset(tileDirty, 0, sizeof tileDirty);
#endif
	const int mapTiles = pc.mapPx / 8, bufPx = pc.bufPx, borderOff = pc.wrap ? 0 : 1;
	const GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
	const int blocksPerRow = bufPx / blk.texelsWide, bytesPerBlock = blk.texelsWide * blk.texelsTall;
	u8 *tex = (u8 *)pc.texData;
	for (int ty = 0; ty < mapTiles; ++ty) {
		const u32 rowAddr = pc.cfgMapBase + ty * mapTiles;
		const bool rowDirty = gxVramSpanDirty(rowAddr, mapTiles);
		for (int tx = 0; tx < mapTiles; ++tx) {
			const u8 tileNum = T1ReadByte(MMU.GBA_VRAM, gxVramAddr(rowAddr + tx));
			if (!tileDirty[tileNum] && !(rowDirty && gxVramSpanDirty(rowAddr + tx, 1)))
				continue;
			const u32 tileAddr = pc.cfgCharBase + tileNum * 64;
			for (int suby = 0; suby < 8; ++suby) {
				const int y = ty * 8 + suby + borderOff;
				for (int subx = 0; subx < 8; ++subx) {
					const int x = tx * 8 + subx + borderOff;
					tex[((y / blk.texelsTall) * blocksPerRow + x / blk.texelsWide) * bytesPerBlock +
					    (y % blk.texelsTall) * blk.texelsWide + x % blk.texelsWide] =
						T1ReadByte(MMU.GBA_VRAM, gxVramAddr(tileAddr + suby * 8 + subx));
				}
			}
			const int x0 = tx * 8 + borderOff, y0 = ty * 8 + borderOff;
			const int bx0 = x0 / blk.texelsWide, bx1 = (x0 + 7) / blk.texelsWide;
			for (int by = y0 / blk.texelsTall; by <= (y0 + 7) / blk.texelsTall; ++by)
				DCFlushRange(tex + (by * blocksPerRow + bx0) * bytesPerBlock, (u32)(bx1 - bx0 + 1) * bytesPerBlock);
		}
	}
}

// Task 23: rebuild ONLY an affine BG plane's TLUT -- see gxRebuildBgPlaneTlut's
// identical rationale. Mirrors gxBakeAffineBgPlane's TLUT-build block exactly.
static void gxRebuildAffineBgTlut(GxAffineBgPlaneCache &pc, u8 tlutSlot)
{
	GBA_ST_FX(s_gbaStBgTlut);
	u16 *tlut = (u16 *)pc.tlutData;
	for (int e = 0; e < 256; ++e)
		tlut[e] = (e == 0) ? kTransparentTexel : gxOpaqueTexel(gxBgPalColor(e));
	DCFlushRange(pc.tlutData, 256 * sizeof(u16));
	GX_InitTlutObj(&pc.tlutObj, pc.tlutData, GX_TL_RGB5A3, 256);
	gxLoadTlut(&pc.tlutObj, tlutSlot);
}

// True if s_affBgPlane[pi] is stale and gxBakeAffineBgPlane(pi, cnt)
// needs to run for it this frame. `pi`: (bg - 2) + 2 * slot. Dependency writes were already
// applied by gxInvalidateStaleCaches() (texels patched, or `valid` cleared); a palette change
// only rebuilds the TLUT, as gxBgPlaneNeedsRebake() above.
static bool gxAffineBgPlaneNeedsRebake(int pi, u16 cnt)
{
	GxAffineBgPlaneCache &pc = s_affBgPlane[pi];
	u32 charBase = ((cnt >> 2) & 3) * 0x4000;
	u32 mapBase = ((cnt >> 8) & 0x1F) * 0x800;
	int sizeSel = (cnt >> 14) & 3;
	int mapTiles = 16 << sizeSel;
	int mapPx = mapTiles * 8;
	bool wrap = (cnt >> 13) & 1;

	// pc.wrap changing also changes the baked buffer's border layout (see
	// gxBakeAffineBgPlane), not just which VRAM bytes it depends on, so it
	// must be part of the config fingerprint too, same as pc.mapPx.
	bool sameConfig = pc.valid &&
		pc.cfgCharBase == charBase && pc.cfgMapBase == mapBase &&
		pc.mapPx == (u16)mapPx && pc.wrap == wrap;
	if (!sameConfig)
		return true;
	if (pc.tlutStale) {
		gxRebuildAffineBgTlut(pc, gxAffineBgTlutSlot(pi));
		pc.tlutStale = false;
	}
	return false;
}

// Effect TLUTs (gxFxTlutLoad), before the frame: drops every kept TLUT whose palette entries changed.
// 0x10-0x12: the BG half (gxFxTlutForRule); 0x20+n: OBJ bank n, 0x30: the OBJ half (gxObjFxTlutLoad);
// 0x38: the backdrop (colour in the key). The written pages are compared with s_fxPal, the palette
// the kept TLUTs were built from, so a rewrite with the same colours (a whole-palette copy every
// VBlank) or of an entry no TLUT shows drops nothing: BG entry 0 (the backdrop) and OBJ entry 0 are
// transparent in every rule. Every palette write marks its page dirty, so clean pages equal s_fxPal.
static u16 s_fxPal[512];
static void gxFxTlutInvalidate()
{
#ifndef GBA_MUTATE_FXTLUTKEEP   // mutation: kept TLUTs never rebuilt on palette writes (palfx must then differ)
	const GxDirtyBitmap &bm = g_gbaFramePlan.palette;
	bool bgChanged = false;
	u32 objBanks = 0;   // bit n: OBJ bank n changed
	const int pe = (int)bm.pageSize() / 2;   // entries per page (0: untracked, compare them all)
	for (int e = 0; e < 512; ++e) {
		if (pe && !bm.isPageDirty((u32)(e / pe))) {
			e += pe - 1;   // skip the rest of the page
			continue;
		}
		const u16 c = T1ReadWord(MMU.GBA_PALETTE, e * 2);
		if (c == s_fxPal[e])
			continue;
		s_fxPal[e] = c;
		if (e < 256)
			bgChanged |= e != 0;
		else if (e != 256)
			objBanks |= 1u << ((e - 256) >> 4);
	}
	if (!bgChanged && !objBanks)
		return;
	for (int i = 0; i < kFxTluts; ++i) {
		const u32 layer = (u32)(s_fxTlutKey[i] >> 40);
		if ((layer >= 0x10 && layer < 0x20) ? bgChanged : layer == 0x30 ? objBanks != 0 : (layer >= 0x20 && layer < 0x30 && ((objBanks >> (layer & 15)) & 1)))
			s_fxTlutKey[i] = 0;
	}
#endif
}

// BG planes (text and affine, both slots): the BG palette entries their TLUTs were built from, so a
// palette write that changes no entry a plane TLUT shows (the backdrop, entry 0, rewritten every frame;
// a same-colour copy every VBlank) leaves every TLUT alone. Every palette write marks its page dirty, so
// clean pages equal s_bgPlanePal (reset / state load mark the whole palette dirty).
static u16 s_bgPlanePal[256];
// Returns bit 0: an entry e with (e & 15) != 0 changed (4bpp text TLUTs show those), bit 1: an entry
// e != 0 changed (8bpp text and affine TLUTs).
static int gxBgPlanePalInvalidate()
{
	const GxDirtyBitmap &bm = g_gbaFramePlan.palette;
	int chg = 0;
	const int pe = (int)bm.pageSize() / 2;   // entries per page (0: untracked, compare them all)
	for (int e = 0; e < 256; ++e) {
		if (pe && !bm.isPageDirty((u32)(e / pe))) {
			e += pe - 1;
			continue;
		}
		const u16 c = T1ReadWord(MMU.GBA_PALETTE, e * 2);
		if (c == s_bgPlanePal[e])
			continue;
		s_bgPlanePal[e] = c;
		if (e != 0)
			chg |= ((e & 15) ? 1 : 0) | 2;
	}
#ifdef GBA_MUTATE_PLANEKEEP
	chg = 0;
#endif
	return chg;
}

// A plane drawn within this many frames is patched in place on a VRAM write; an older one is dropped
// (re-baked if drawn again), so dormant planes cost nothing while tiles stream.
static const u32 kPlanePatchAge = 8;
static u32 s_planeFrame;   // gxGbaRenderFrame calls (GxBgPlaneCache::lastUse)

// ---------------------------------------------------------------------
// not-drawn cache invalidation.
//
// g_gbaFramePlan.beginFrame() clears the VRAM/palette dirty bitmaps every
// frame, and the per-texture rebake gates above only run for a layer that is
// enabled / a sprite that is visible THIS frame. A dependency byte written
// while a BG is disabled, an OBJ is parked / off-screen, DISPCNT hides the
// OBJ layer, or a bitmap layer is not the active mode was therefore lost
// with the bitmap, and the cache kept `valid` with its old fingerprint and
// showed stale texels the frame the layer came back. This is Engine B's rule
// (GX_DSB_DROP_IF_STALE, task 10): every frame, before anything can bail or
// skip, evaluate every VALID cache's dependency test against the frame's
// dirty bitmaps and drop the ones that were written. Only invalidates (a
// cheap page-bitmap probe per valid texture, skipped entirely on a frame with
// no VRAM/palette write); the re-bake happens lazily through the normal gates
// when the layer is next drawn, so a texture that is never drawn again is
// never re-baked. The OAM half of an OBJ gate reads OAM fresh at draw time
// (fingerprint compare), so it needs no invalidation. Also run for drawn
// textures: their gate reaches the same answer, and it keeps one code path.
// Effect-scratch (task 2) textures are transient per-draw bakes with no
// cache, so there is nothing to invalidate for them. The bitmap layers keep
// the coarse whole-VRAM/palette dependency (tasks 4/5 left them alone).
// ---------------------------------------------------------------------
static void gxInvalidateStaleCaches()
{
	++s_planeFrame;
	if (g_gbaFramePlan.vram.anyDirty())
		s_winObjStale = true;   // the OBJ window mask reads OBJ tiles (wrapping 1D addresses reach BG VRAM)
	if (!g_gbaFramePlan.vram.anyDirty() && !g_gbaFramePlan.palette.anyDirty())
		return;
	if (s_backdropValid && gxRangeDirty(g_gbaFramePlan.palette, 0, 2))
		s_backdropValid = false;
	if (g_gbaFramePlan.palette.anyDirty())
		gxFxTlutInvalidate();
	// BG planes (every slot, text and affine): a palette change marks the TLUT stale (rebuilt before the
	// plane is next drawn, gx*BgPlaneNeedsRebake); a VRAM write into a plane's char/map range patches
	// the plane in place (gxPatch*BgPlane: only the written map entries / tiles) if it was drawn
	// recently (kPlanePatchAge), else drops it. The patch reads the plane's own config, so it is exact
	// whatever BGxCNT says now. Patching happens here, before the frame's GX work and after the
	// previous GX frame's drain (its fence, gxCopyBackWait, + GX_InvalidateTexAll), so no queued draw can still read
	// the texels it rewrites (HW hazard #6). Software mode / GBA_FORCE_CPU only drop.
#ifdef GBA_FORCE_CPU
	const bool patch = false;
#else
	const bool patch = !gxRenderModeIsSoftware();
#endif
	const int palChg = g_gbaFramePlan.palette.anyDirty() ? gxBgPlanePalInvalidate() : 0;
	const bool vramAny = g_gbaFramePlan.vram.anyDirty();
	for (int i = 0; i < 8; ++i) {
		GxBgPlaneCache &pc = s_bgPlane[i];
		if (!pc.valid)
			continue;
		if (palChg & (pc.cfgColorMode ? 2 : 1))
			pc.tlutStale = true;
		if (!vramAny || !gxBgPlaneVramDirty(pc))
			continue;
#ifdef GBA_MUTATE_PLANEKEEP   // mutation: written planes are kept unpatched (bgenable/bgpatch/palfx must differ)
		continue;
#endif
		if (patch && s_planeFrame - pc.lastUse <= kPlanePatchAge)
			gxPatchBgPlane(pc);
		else
			pc.valid = false;
	}
	for (int i = 0; i < 4; ++i) {
		GxAffineBgPlaneCache &pc = s_affBgPlane[i];
		if (!pc.valid)
			continue;
		if (palChg & 2)
			pc.tlutStale = true;
		if (!vramAny || !gxAffineBgPlaneVramDirty(pc))
			continue;
#ifdef GBA_MUTATE_PLANEKEEP
		continue;
#endif
		if (patch && s_planeFrame - pc.lastUse <= kPlanePatchAge)
			gxPatchAffineBgPlane(pc);
		else
			pc.valid = false;
	}
	for (int i = 0; i < 128; ++i)
		if (s_objTex[i].valid && gxObjSlotDepsDirty(s_objTex[i]))
			s_objTex[i].valid = false;
	s_bmpValid = false;
	s_bmpValidCI = false;
}

// Decodes one sprite's texW x texH source pixels into a (texW+4)x(texH+4)
// buffer with a 1-texel transparent border (see kObjTexBufMaxPx) -- baked
// the same way regardless of d.affine so both draw paths share one bake
// function; only affine sampling ever actually reaches the border.
static void gxBakeObjTexture(u16 dispcnt, const GxObjDraw &d)
{
	u32 oamOff = d.oamIndex * 8;
	u16 a0 = T1ReadWord(MMU.GBA_OAM, oamOff);
	u16 a2 = T1ReadWord(MMU.GBA_OAM, oamOff + 4);
	bool colorMode = (a0 >> 13) & 1;
	int tileNum = a2 & 0x3FF;
	int palNum = (a2 >> 12) & 0xF;
	bool oneDim = (dispcnt >> 6) & 1;

	int w = d.texW, h = d.texH;

	// the OBJ bake
	// bakes raw palette-index texels (CI4 for 4bpp, CI8 for 8bpp) instead
	// of pre-resolved RGB5A3 colors, uploaded via GX_InitTexObjCI with a
	// TLUT built from this sprite's own live GBA OBJ-palette bytes -- see
	// gx_gba_render.h's "Native CI4/CI8" section. Unlike text BG, a sprite
	// has exactly ONE fixed palNum (an OAM field, not per-texel), so a
	// plain CI4 TLUT (this sprite's own 16-color sub-bank) is exact here,
	// no combined-index trick needed.
	//
	// Buffer padding: +8, not +4 -- CI4's block shape is 8x8 and CI8's is
	// 8x4 (gx_texformat.h), both wider than RGB5A3's 4x4 that the old +4
	// padding was sized for; w/h+4 isn't guaranteed to be a multiple of 8
	// the way w/h+8 is (w/h themselves always are, being whole 8px OBJ
	// tiles). One padding scheme covers both CI4 and CI8 uniformly.
	int bufW = gxObjBufDim(w), bufH = gxObjBufDim(h);
	// Zero the whole buffer first (index 0 == transparent via the TLUT
	// below), same rationale as gxBakeAffineBgPlane's identical choice --
	// covers the real 1-texel border AND the extra unused padding beyond
	// it in one pass, rather than a border-only loop leaving the padding
	// as stale scratch-buffer content.
	memset(s_objBakeIdxScratch, 0, (size_t)bufW * bufH);
	for (int texy = 0; texy < h; ++texy) {
		for (int texx = 0; texx < w; ++texx) {
			const u8 v = T1ReadByte(MMU.GBA_VRAM, gxObjTexelAddr(oneDim, colorMode, tileNum, w, texx, texy));
			const u8 idx = colorMode ? v : (texx & 1) ? (v >> 4) : (v & 0xF);
			s_objBakeIdxScratch[(texy + 1) * bufW + (texx + 1)] = idx;
		}
	}

	GxObjTexSlot &slot = s_objTex[d.oamIndex];
	GXTexFmt fmt = colorMode ? GXTEXFMT_CI8 : GXTEXFMT_CI4;
	GXBlockShape blk = gxBlockShape(fmt);
	if (colorMode)
		gxSwizzle8bpp(s_objBakeIdxScratch, (u8 *)slot.texData, blk.texelsWide, blk.texelsTall, bufW, bufH);
	else
		gxSwizzle4bpp(s_objBakeIdxScratch, (u8 *)slot.texData, blk.texelsWide, blk.texelsTall, bufW, bufH);
	u32 texBytes = colorMode ? (u32)bufW * bufH : (u32)(bufW * bufH) / 2;
	DCFlushRange(slot.texData, texBytes);

	// Index-0 transparency, and the sprite's own dedicated sub-palette for
	// 4bpp (see gx_gba_render.h): a sprite's tile texels use idx!=0 as
	// their opacity test, so TLUT entry 0 (this sprite's own palNum*16+0
	// for 4bpp, or OBJ-palette-bank index 0 for 8bpp) must be forced
	// alpha=0 regardless of its real stored RGB -- also what keeps the
	// affine border-clamp technique (border/padding filled with raw index
	// 0 above) working under CI4/CI8.
	u16 *tlut = (u16 *)slot.tlutData;
	int entries = colorMode ? 256 : 16;
	if (colorMode) {
		for (int e = 0; e < 256; ++e)
			tlut[e] = (e == 0) ? kTransparentTexel : gxOpaqueTexel(gxObjPalColor(e));
	} else {
		for (int e = 0; e < 16; ++e)
			tlut[e] = (e == 0) ? kTransparentTexel : gxOpaqueTexel(gxObjPalColor(palNum * 16 + e));
	}
	DCFlushRange(slot.tlutData, (u32)entries * sizeof(u16));
	GX_InitTlutObj(&slot.tlutObj, slot.tlutData, GX_TL_RGB5A3, entries);
	// Not loaded into TMEM here -- s_objTex[] slots all share ONE hardware
	// TLUT name (kObjTlutSlot); the actual GX_LoadTlut() happens at DRAW
	// time (gxDrawObjLayerWindowed), immediately before this slot's
	// texture is bound, since another sprite's draw in between would
	// otherwise have overwritten the shared slot's TMEM contents.
	// NOTE: fmt (GXTexFmt, this file's own local block-shape enum) is NOT
	// the same numbering as GX's own GX_TF_CI4/GX_TF_CI8 macros -- fmt is
	// only ever used for gxBlockShape() above; the actual GX API call
	// needs the real hardware format constant.
	GX_InitTexObjCI(&slot.texObj, slot.texData, bufW, bufH, colorMode ? GX_TF_CI8 : GX_TF_CI4, GX_CLAMP, GX_CLAMP, GX_FALSE, kObjTlutSlot);
	GX_InitTexObjFilterMode(&slot.texObj, GX_NEAR, GX_NEAR); // task 19: GX_LINEAR bleeds (see kGbaGxSamplePoint)

	// Record the config this bake was built from (task 4's rebake-gate
	// fingerprint -- see gxObjNeedsRebake above).
	slot.valid = true;
	slot.oneDim = oneDim;
	slot.colorMode = colorMode;
	slot.tileNum = (u16)tileNum;
	slot.palNum = (u8)palNum;
	slot.texW = d.texW;
	slot.texH = d.texH;
	slot.bufW = (u16)bufW;
	slot.bufH = (u16)bufH;
}

// Modes 3/5 are direct colour with no transparent value (GBATEK: "not supporting a 'transparent' BG
// color"; mode 5 outside 160x128 is simply not drawn). Mode 4's palette index 0 is transparent
// (GBATEK: "Color 0 (backdrop) is transparent, and OBJs may be displayed behind the bitmap"), same
// as gba_ppu.cpp's sampleBitmapBg2.
#ifndef GBA_MUTATE_BMP0   // mutation: mode-4 index 0 opaque in the plain and effect TLUTs (bmpfx must differ)
#define GX_BMP4_OPAQUE(idx) ((idx) != 0)
#else
#define GX_BMP4_OPAQUE(idx) true
#endif
static void gxBakeBitmapMode(int mode, u16 dispcnt, const GxTexelEffectParams &fx = kTexelEffectNone, bool toEffectScratch = false)
{
	u32 page = ((dispcnt >> 4) & 1) ? 0xA000 : 0;

	if (toEffectScratch) {
		u16 *dst = s_bgBakeScratch;
		if (mode == 3) {
			for (int i = 0; i < GBA_SCREEN_W * GBA_SCREEN_H; ++i)
				dst[i] = gxTexel(T1ReadWord(MMU.GBA_VRAM, i * 2), true, fx);
		} else if (mode == 4) {
			for (int i = 0; i < GBA_SCREEN_W * GBA_SCREEN_H; ++i) {
				u8 idx = T1ReadByte(MMU.GBA_VRAM, page + i);
				dst[i] = gxTexel(gxBgPalColor(idx), GX_BMP4_OPAQUE(idx), fx);
			}
		} else { // mode 5: 160x128, rest of the buffer stays whatever it last held
			const int W = 160, H = 128;
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					dst[y * GBA_SCREEN_W + x] = gxTexel(T1ReadWord(MMU.GBA_VRAM, page + (y * W + x) * 2), true, fx);
		}
		gxUploadEffectTex(s_bgBakeScratch, GBA_SCREEN_W, GBA_SCREEN_H, GX_CLAMP);
		return;
	}

	if (mode == 4) {
		// mode 4 (8bpp palette-indexed bitmap
		// BG2, GBATEK) is a clean CI8 candidate -- direct idx 0-255 into
		// the whole BG palette bank, same as affine BG, no per-tile
		// palette indirection; entry 0 transparent like the affine BG's.
		for (int i = 0; i < GBA_SCREEN_W * GBA_SCREEN_H; ++i)
			s_bmpBakeIdxScratch[i] = T1ReadByte(MMU.GBA_VRAM, page + i);
		GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
		gxSwizzle8bpp(s_bmpBakeIdxScratch, (u8 *)s_bmpTexDataCI, blk.texelsWide, blk.texelsTall, GBA_SCREEN_W, GBA_SCREEN_H);
		DCFlushRange(s_bmpTexDataCI, GBA_SCREEN_W * GBA_SCREEN_H);

		u16 *tlut = (u16 *)s_bmpTlutData;
		for (int e = 0; e < 256; ++e)
			tlut[e] = gxTexel(gxBgPalColor(e), GX_BMP4_OPAQUE(e), kTexelEffectNone);
		DCFlushRange(s_bmpTlutData, 256 * sizeof(u16));
		GX_InitTlutObj(&s_bmpTlutObj, s_bmpTlutData, GX_TL_RGB5A3, 256);
		gxLoadTlut(&s_bmpTlutObj, kBmpTlutSlot);
		GX_InitTexObjCI(&s_bmpTexObjCI, s_bmpTexDataCI, GBA_SCREEN_W, GBA_SCREEN_H, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, kBmpTlutSlot);
		GX_InitTexObjFilterMode(&s_bmpTexObjCI, GX_NEAR, GX_NEAR); // task 19: GX_LINEAR bleeds (see kGbaGxSamplePoint)
		s_bmpValidCI = true;
		s_bmpCfgMode = mode; s_bmpCfgPage = (mode != 3) && ((dispcnt >> 4) & 1);
		s_bmpValid = false; // stale/unused RGB5A3 buffer for this mode -- mode-exclusive, but keep the flags honest
		return;
	}

	// Modes 3/5: direct 16bpp truecolor, unchanged RGB5A3 path -- see
	// docs/ARCHITECTURE.md ("Bitmap-mode direct-color BG...
	// no palette involved") and gx_gba_render.h.
	u16 *dst = (u16 *)s_bmpTexData;
	if (mode == 3) {
		for (int i = 0; i < GBA_SCREEN_W * GBA_SCREEN_H; ++i)
			dst[i] = gxTexel(T1ReadWord(MMU.GBA_VRAM, i * 2), true, fx);
	} else { // mode 5: 160x128, rest of the buffer stays whatever it last held
		const int W = 160, H = 128;
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
				dst[y * GBA_SCREEN_W + x] = gxTexel(T1ReadWord(MMU.GBA_VRAM, page + (y * W + x) * 2), true, fx);
	}
	GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
	gxSwizzle16bpp((u16 *)s_bmpTexData, s_bgBakeScratch, blk.texelsWide, blk.texelsTall, GBA_SCREEN_W, GBA_SCREEN_H);
	memcpy(s_bmpTexData, s_bgBakeScratch, GBA_SCREEN_W * GBA_SCREEN_H * sizeof(u16));
	DCFlushRange(s_bmpTexData, GBA_SCREEN_W * GBA_SCREEN_H * sizeof(u16));
	GX_InitTexObj(&s_bmpTexObj, s_bmpTexData, GBA_SCREEN_W, GBA_SCREEN_H, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_bmpTexObj, GX_NEAR, GX_NEAR); // task 19: GX_LINEAR bleeds (see kGbaGxSamplePoint)
	s_bmpValid = true;
	s_bmpCfgMode = mode; s_bmpCfgPage = (mode != 3) && ((dispcnt >> 4) & 1);
	s_bmpValidCI = false;
}

// ---------------------------------------------------------------------
// Stage 4: per-band draw
// ---------------------------------------------------------------------
// Task 19: affine sample-point compensation. GX (Dolphin, and the console GPU
// it reproduces) samples quad pixel (x,y) at UV(x+t, y+t), t ~= 7/12 (host
// GPU snaps it to an 8-bit sub-pixel grid: 149/256 is what makes the DS
// Engine B affine paths byte-exact on this host -- see task 8 /
// gx_ds_engineb_render.cpp kGxSamplePoint), whereas the CPU PPU
// (sampleAffineBg / renderObjLine) samples texel floor(num/256) with
// num = X0 + x*pA + y*pB exactly AT the integer pixel. A corner UV is
// therefore emitted as
//     (num + 0.5 - t*(dA + dB)) / 256
// where dA/dB are the per-x / per-y steps: the -t*(dA+dB) cancels the
// sample-point offset, and the +0.5 (half of one 1/256 step, since every
// CPU numerator is an integer multiple of 1/256 texel) centres the sample
// inside the texel's 1/256 cell so a 1-ULP host-GPU error cannot flip the
// floor. Only affine paths need this: the non-affine quads advance exactly
// one texel per pixel, so any 0<=t<1 selects the right texel.
// Steps coarser than 1/256 get a wider margin, exactly as the DS's
// gxDsBAffineCorner / gxAffineMargin (see there): with g the largest power of
// two (up to 256) dividing dA and dB, every pixel's numerator is the corner's
// modulo g, so the +0.5 becomes an offset centred in the g-wide window inside
// the right texel for any sample point from Dolphin's Software Renderer's
// (0.495, UVs truncated to 1/128 texel) to 149/256, clamped to keep 0.5 of
// margin at 149/256 where the window is too narrow. Real hardware does not
// hold the 1/512-texel margin: a 1:1 affine BG or sprite drew 1 px right and
// down in the Software Renderer.
static const double kGbaGxSamplePoint = 149.0 / 256.0;
static const double kGbaGxSamplePointLo = 0.495;
static inline f32 gxGbaAffineCorner(s32 num, s32 dA, s32 dB)
{
	const s32 b = dA | dB | 256, g = b & -b;
	const double e = (kGbaGxSamplePointLo - kGbaGxSamplePoint) * ((double)dA + (double)dB);
	const double lo = (e < 0.0 ? e : 0.0) - 2.0, hi = e > 0.0 ? e : 0.0;
	const double f = (double)(num & (g - 1));
	double m = ((double)g - lo - hi) * 0.5 - f;
	if (m < 0.5 - f) m = 0.5 - f;
	if (m > (double)g - 0.5 - f) m = (double)g - 0.5 - f;
	return (f32)(((double)num + m - kGbaGxSamplePoint * ((double)dA + (double)dB)) / 256.0);
}

// Texel coordinate (not yet border-offset/normalized) an affine OBJ's
// screen-space box position (col,row), box-relative, maps back to in source
// texture space -- exact port of renderObjLine()'s (gba_ppu.cpp) per-pixel
// inverse-affine formula. Linear in (col,row), so calling this at a box's 4
// corners and letting GX interpolate the resulting UVs reproduces the same
// per-pixel mapping the CPU path computes one pixel at a time.
static void gxAffineObjTexCorner(const GxObjDraw &d, s32 col, s32 row, f32 *tx, f32 *ty)
{
	s32 cx = d.boxW / 2, cy = d.boxH / 2;
	s32 relx = col - cx, rely = row - cy;
	// CPU: origx = (relx*pa + rely*pb) >> 8, texel = origx + texW/2. The
	// fractional part of (num/256) is what the GX sample sees, so emit the
	// compensated corner (gxGbaAffineCorner) rather than the floored value.
	*tx = gxGbaAffineCorner(relx * d.pa + rely * d.pb, d.pa, d.pb) + (f32)(d.texW / 2);
	*ty = gxGbaAffineCorner(relx * d.pc + rely * d.pd, d.pc, d.pd) + (f32)(d.texH / 2);
}

// Single-sprite draw, shared by the windowed OBJ path (gxDrawObjLayerWindowed)
// with an explicit texture (the sprite's own persistent CI4/CI8 cache, or
// its per-frame RGB5A3 effect slot) and that texture's actual
// buffer size -- these now differ (bufW/bufH
// passed in, not always texW/texH+4) since the persistent cache uses a
// wider CI4/CI8 block-alignment pad (+8) than the effect-scratch RGB5A3
// texture still does (+4) -- see GxObjTexSlot::bufW/bufH and
// gxBakeObjTexture's padding note.
static void gxDrawOneObj(const GxObjDraw &d, GXTexObj *tex, f32 bufW, f32 bufH)
{
	if (d.affine) {
		f32 tx0, ty0, tx1, ty1, tx2, ty2, tx3, ty3;
		gxAffineObjTexCorner(d, 0, 0, &tx0, &ty0);
		gxAffineObjTexCorner(d, d.boxW, 0, &tx1, &ty1);
		gxAffineObjTexCorner(d, d.boxW, d.boxH, &tx2, &ty2);
		gxAffineObjTexCorner(d, 0, d.boxH, &tx3, &ty3);
		gxDrawQuadFree(tex, d.x, d.y, d.x + d.boxW, d.y + d.boxH,
		               (tx0 + 1) / bufW, (ty0 + 1) / bufH,
		               (tx1 + 1) / bufW, (ty1 + 1) / bufH,
		               (tx2 + 1) / bufW, (ty2 + 1) / bufH,
		               (tx3 + 1) / bufW, (ty3 + 1) / bufH);
	} else {
		f32 u0 = 1.0f / bufW, u1 = (f32)(d.texW + 1) / bufW;
		f32 v0 = 1.0f / bufH, v1 = (f32)(d.texH + 1) / bufH;
		f32 s0 = d.hflip ? u1 : u0, s1 = d.hflip ? u0 : u1;
		f32 t0 = d.vflip ? v1 : v0, t1 = d.vflip ? v0 : v1;
		gxDrawQuad(tex, d.x, d.y, d.x + d.boxW, d.y + d.boxH, s0, t0, s1, t1);
	}
}

// Text BG mosaic (BGxCNT bit6 with a nonzero MOSAIC BG size): gba_ppu.cpp's sampleTextBg snaps the
// screen sample point to (x - x%H, line - line%V), then samples the map with that line's own scroll.
// The plane is already baked (CI8), so the frame's mosaic'd lines are gathered from it on the CPU into
// one texture per BG: row y holds line y's ceil(240/H) block samples, one texel per block, built for
// every band before the first draw (never rewritten while the GPU may still read it). Drawn with
// u = x / (H * kMosTexW): GX samples pixel x at x + t (0 < t < 1, see kGbaGxSamplePoint), so the
// texel is floor((x + t) / H) == x / H exactly, and v selects row y. Shares the plane's TLUT slot.
// Affine BGs and the bitmap BG2 do the same from VRAM (gxBuildAffineMosaicTex, gxBuildBitmapMosaicTex).
// Brighten/darken of a mosaic BG: the CI8 mosaic textures draw through the effect TLUT or the per-line
// lookup like the planes (the texel is the TLUT entry of the same index); modes 3/5 through s_mosTex16Fx,
// whose rows hold each line's faded colours. A mosaic BG as an alpha 1st target composes (never the
// GxFast single pass). Sprites with the OBJ mosaic bit draw from per-sprite textures (gxBuildObjMosaicTex).
// (kMosTexW/kMosTexH, s_mosTex: declared with the other caches, near gxGbaRenderInit)

// A bitmap BG2 that is not shown 1:1 (its matrix or reference point on some line) is drawn from the same
// per-line texture, whole frame, sampled with each line's own matrix: s_bmpWarp (gxBmpWarpCheck).
static bool s_bmpWarp;

static inline bool gxBandBgMosaic(const GxGbaBandRegs &r, int bg)
{
	return (((r.bgcnt[bg] >> 6) & 1) && (r.mosaic & 0xFF) != 0) || (s_bmpWarp && bg == 2);
}

// The bitmap BG2's mosaic block size in band r.
static inline void gxBmpMosaicSize(const GxGbaBandRegs &r, int &h, int &v)
{
	const bool on = (r.bgcnt[2] >> 6) & 1;
	h = on ? (r.mosaic & 0xF) + 1 : 1;
	v = on ? ((r.mosaic >> 4) & 0xF) + 1 : 1;
}

// sampleBitmapBg2's bitmap pixel for screen pixel (col, line), col on its mosaic block's first column.
static inline bool gxBmpSource(int mode, int line, int v, int col, int &sx, int &sy)
{
	const GxGbaAffLine &a = g_gbaAffLines[line];
	const int k = line % v;
	sx = (a.x[0] - k * a.pb[0] + col * a.pa[0]) >> 8;
	sy = (a.y[0] - k * a.pd[0] + col * a.pc[0]) >> 8;
	return sx >= 0 && sy >= 0 && sx < (mode == 5 ? 160 : GBA_SCREEN_W) && sy < (mode == 5 ? 128 : GBA_SCREEN_H);
}

// wide: the RGB5A3 texture (bitmap modes 3/5) instead of BG `bg`'s CI8 one; fx: its effect twin too
static bool gxMosaicAlloc(int bg, bool wide = false, bool fx = false)
{
	if (wide) {
		if (!s_mosTex16)
			s_mosTex16 = (u16 *)memalign(32, kMosTexW * kMosTexH * sizeof(u16));
		if (fx && !s_mosTex16Fx)
			s_mosTex16Fx = (u16 *)memalign(32, kMosTexW * kMosTexH * sizeof(u16));
		return s_mosTex16 != nullptr && (!fx || s_mosTex16Fx != nullptr);
	}
	if (!s_mosTex[bg].texData)
		s_mosTex[bg].texData = (u8 *)memalign(32, kMosTexW * kMosTexH);
	return s_mosTex[bg].texData != nullptr;
}

static void gxBuildMosaicTex(int bg, int bandCount, const int *y0s, const int *y1s)
{
	GxMosaicTex &mt = s_mosTex[bg];
	u8 *lin = s_bgBakeIdxScratch;               // free once this frame's bakes are done
	memset(lin, 0, kMosTexW * GBA_SCREEN_H);
	for (int b = 0; b < bandCount; ++b) {
		const GxGbaBandRegs &r = s_bandRegs[b];
		if (!gxBandBgMosaic(r, bg) || !((r.dispcnt >> (8 + bg)) & 1)) continue;
		const GxBgPlaneCache &pc = s_bgPlane[bg + 4 * s_bandPlane[b][bg]];   // the band's own plane
		if (!pc.valid) continue;
		const u8 *src = (const u8 *)pc.texData;     // CI8, 8x4 blocks
		const int srcBlocksPerRow = pc.mapWpx / 8;
		const int h = (r.mosaic & 0xF) + 1, v = ((r.mosaic >> 4) & 0xF) + 1;
		for (int y = y0s[b]; y < y1s[b]; ++y) {
#ifndef GBA_MUTATE_MOSAIC   // mutation: no vertical snap (the refcheck mosaic fixtures must then differ)
			const int sline = y - y % v;
#else
			const int sline = y;
#endif
			const GxGbaScrollLine &sc = g_gbaScrollLines[y];   // the line's own scroll, as sampleTextBg
			const int py = (sline + sc.vofs[bg]) & (pc.mapHpx - 1);
			const u8 *srow = src + (py >> 2) * srcBlocksPerRow * 32 + (py & 3) * 8;
			u8 *drow = lin + y * kMosTexW;
			for (int i = 0, sx = 0; sx < GBA_SCREEN_W; ++i, sx += h) {
				const int px = (sx + sc.hofs[bg]) & (pc.mapWpx - 1);
				drow[i] = srow[(px >> 3) * 32 + (px & 7)];
			}
		}
	}
	GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
	gxSwizzle8bpp(lin, mt.texData, blk.texelsWide, blk.texelsTall, kMosTexW, GBA_SCREEN_H);
	DCFlushRange(mt.texData, kMosTexW * GBA_SCREEN_H);
	for (int k = 0; k < 2; ++k) {
		GX_InitTexObjCI(&mt.texObj[k], mt.texData, kMosTexW, kMosTexH, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, gxBgTlutSlot(bg + 4 * k));
		GX_InitTexObjFilterMode(&mt.texObj[k], GX_NEAR, GX_NEAR);
	}
}

// Affine BG mosaic (sampleAffineBg): line y samples block i at screen x = i*H with the line's own
// matrix and its reference point stepped back by (y % V) * (PB, PD) (mGBA's rule, see there), each
// band with its own BGxCNT, from VRAM (frame-final, as the plane bake). Index 0 outside a no-wrap map.
// Shares the affine plane slot's TLUT (entry 0 transparent).
static void gxBuildAffineMosaicTex(int bg, int bandCount, const int *y0s, const int *y1s)
{
	GxMosaicTex &mt = s_mosTex[bg];
	const int which = bg - 2;
	u8 *lin = s_bgBakeIdxScratch;               // free once this frame's bakes are done
	memset(lin, 0, kMosTexW * GBA_SCREEN_H);
	for (int b = 0; b < bandCount; ++b) {
		const GxGbaBandRegs &r = s_bandRegs[b];
		if (!gxBandBgMosaic(r, bg) || !((r.dispcnt >> (8 + bg)) & 1)) continue;
		if (!s_affBgPlane[which + 2 * s_bandPlane[b][bg]].valid) continue;   // draws nothing, as the plain draw
		const u16 cnt = r.bgcnt[bg];
		const u32 charBase = ((cnt >> 2) & 3) * 0x4000, mapBase = ((cnt >> 8) & 0x1F) * 0x800;
		const int sizeTiles = 16 << ((cnt >> 14) & 3), sizePx = sizeTiles * 8;
		const bool wrap = (cnt >> 13) & 1;
		const int h = (r.mosaic & 0xF) + 1, v = ((r.mosaic >> 4) & 0xF) + 1;
		for (int y = y0s[b]; y < y1s[b]; ++y) {
			const GxGbaAffLine &a = g_gbaAffLines[y];
#ifndef GBA_MUTATE_AFFMOSAIC   // mutation: no vertical step-back / snap (affmosaic must then differ)
			const int k = y % v;
#else
			const int k = 0;
#endif
			const s32 ox = a.x[which] - k * a.pb[which], oy = a.y[which] - k * a.pd[which];
			u8 *drow = lin + y * kMosTexW;
			for (int i = 0, sx = 0; sx < GBA_SCREEN_W; ++i, sx += h) {
				int px = (ox + sx * a.pa[which]) >> 8, py = (oy + sx * a.pc[which]) >> 8;
				if (wrap) { px &= sizePx - 1; py &= sizePx - 1; }
				else if (px < 0 || py < 0 || px >= sizePx || py >= sizePx) continue;
				const u8 tile = T1ReadByte(MMU.GBA_VRAM, gxVramAddr(mapBase + (py >> 3) * sizeTiles + (px >> 3)));
				drow[i] = T1ReadByte(MMU.GBA_VRAM, gxVramAddr(charBase + tile * 64 + (py & 7) * 8 + (px & 7)));
			}
		}
	}
	GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
	gxSwizzle8bpp(lin, mt.texData, blk.texelsWide, blk.texelsTall, kMosTexW, GBA_SCREEN_H);
	DCFlushRange(mt.texData, kMosTexW * GBA_SCREEN_H);
	for (int k = 0; k < 2; ++k) {
		GX_InitTexObjCI(&mt.texObj[k], mt.texData, kMosTexW, kMosTexH, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, gxAffineBgTlutSlot(which + 2 * k));
		GX_InitTexObjFilterMode(&mt.texObj[k], GX_NEAR, GX_NEAR);
	}
}

// Bitmap BG2 with a mosaic or a matrix (sampleBitmapBg2):
// mode 4 CI8 through kBmpTlutSlot (s_mosTex[2]), modes 3/5 RGB5A3 (s_mosTex16, transparent outside
// mode 5's 160x128), from VRAM with the frame's page like gxBakeBitmapMode. Modes 3/5 with a band
// that fades BG2 (s_bandBmpFx, gxMosaicPlan) also get s_mosTex16Fx: the same texels through each
// band's gxTexel effect (rows of other bands transparent, never drawn).
static GxTexelEffectParams s_bandBmpFx[GX_GBA_LINES];
static bool s_bmpMosFxAny;
static void gxBuildBitmapMosaicTex(int mode, u16 dispcnt, int bandCount, const int *y0s, const int *y1s)
{
	const u32 page = (mode != 3 && ((dispcnt >> 4) & 1)) ? 0xA000 : 0;
	u8 *lin8 = s_bgBakeIdxScratch;
	u16 *lin16 = s_bgBakeScratch;               // both free once this frame's bakes are done
	if (mode == 4) memset(lin8, 0, kMosTexW * GBA_SCREEN_H);
	else memset(lin16, 0, kMosTexW * GBA_SCREEN_H * sizeof(u16));
	for (int b = 0; b < bandCount; ++b) {
		const GxGbaBandRegs &r = s_bandRegs[b];
		if (!gxBandBgMosaic(r, 2) || !((r.dispcnt >> 10) & 1)) continue;
		int h, v;
		gxBmpMosaicSize(r, h, v);
#ifdef GBA_MUTATE_AFFMOSAIC
		v = 1;
#endif
		for (int y = y0s[b]; y < y1s[b]; ++y)
			for (int i = 0, col = 0; col < GBA_SCREEN_W; ++i, col += h) {
				int sx, sy;
				if (!gxBmpSource(mode, y, v, col, sx, sy)) continue;
				if (mode == 4)
					lin8[y * kMosTexW + i] = T1ReadByte(MMU.GBA_VRAM, page + sy * GBA_SCREEN_W + sx);
				else
					lin16[y * kMosTexW + i] = gxOpaqueTexel(T1ReadWord(MMU.GBA_VRAM, page + (sy * (mode == 5 ? 160 : GBA_SCREEN_W) + sx) * 2));
			}
	}
	if (mode == 4) {
		GxMosaicTex &mt = s_mosTex[2];
		GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
		gxSwizzle8bpp(lin8, mt.texData, blk.texelsWide, blk.texelsTall, kMosTexW, GBA_SCREEN_H);
		DCFlushRange(mt.texData, kMosTexW * GBA_SCREEN_H);
		GX_InitTexObjCI(&mt.texObj[0], mt.texData, kMosTexW, kMosTexH, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, kBmpTlutSlot);
		GX_InitTexObjFilterMode(&mt.texObj[0], GX_NEAR, GX_NEAR);
	} else {
		GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
		gxSwizzle16bpp(lin16, s_mosTex16, blk.texelsWide, blk.texelsTall, kMosTexW, GBA_SCREEN_H);
		DCFlushRange(s_mosTex16, kMosTexW * GBA_SCREEN_H * sizeof(u16));
		GX_InitTexObj(&s_mosTex16Obj, s_mosTex16, kMosTexW, kMosTexH, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_mosTex16Obj, GX_NEAR, GX_NEAR);
		if (!s_bmpMosFxAny)
			return;
		memset(lin16, 0, kMosTexW * GBA_SCREEN_H * sizeof(u16));   // kTransparentTexel
		for (int b = 0; b < bandCount; ++b) {
			const GxGbaBandRegs &r = s_bandRegs[b];
			const GxTexelEffectParams &fx = s_bandBmpFx[b];
			if (fx.mode == GXTEXEFFECT_NONE || !gxBandBgMosaic(r, 2) || !((r.dispcnt >> 10) & 1)) continue;
			int h, v;
			gxBmpMosaicSize(r, h, v);
#ifdef GBA_MUTATE_AFFMOSAIC
			v = 1;
#endif
			for (int y = y0s[b]; y < y1s[b]; ++y)
				for (int i = 0, col = 0; col < GBA_SCREEN_W; ++i, col += h) {
					int sx, sy;
					if (gxBmpSource(mode, y, v, col, sx, sy))
						lin16[y * kMosTexW + i] = gxTexel(T1ReadWord(MMU.GBA_VRAM, page + (sy * (mode == 5 ? 160 : GBA_SCREEN_W) + sx) * 2), true, fx);
				}
		}
		gxSwizzle16bpp(lin16, s_mosTex16Fx, blk.texelsWide, blk.texelsTall, kMosTexW, GBA_SCREEN_H);
		DCFlushRange(s_mosTex16Fx, kMosTexW * GBA_SCREEN_H * sizeof(u16));
		GX_InitTexObj(&s_mosTex16FxObj, s_mosTex16Fx, kMosTexW, kMosTexH, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_mosTex16FxObj, GX_NEAR, GX_NEAR);
	}
}

// OBJ mosaic: renderObjLine's (gba_ppu.cpp) mosaic sprite on one line, duplicated like the other CPU-reference
// helpers: row[sx - x0] = the colour index sprite d draws at screen x (0: nothing) with the line's MOSAIC
// OBJ sizes mosH / mosV. See renderObjLine for the rules (mGBA's): row snap clamped into the box; columns
// snapped and clamped (regular) or held from each block start (affine, objAffineMosaicStart before the
// first one); the sprite widened to the end of its last block.
static bool gxObjAffineMosaicStart(int x, int boxW, int boxH, int w, int h, int row, s32 pa, s32 pb, s32 pc, s32 pd, int &outX)
{
	const int inX = outX - x;
	s32 xAcc = pa * (inX - 1 - boxW / 2) + pb * (row - boxH / 2) + (w << 7);
	s32 yAcc = pc * (inX - 1 - boxW / 2) + pd * (row - boxH / 2) + (h << 7);
	s32 n = 0;
	if (pa) {
		if ((xAcc >> 8) < 0) n = (-xAcc - 1) / pa;
		else if ((xAcc >> 8) >= w) n = ((w << 8) - xAcc) / pa;
		xAcc += pa * n; yAcc += pc * n; outX += n;
	}
	if (pc) {
		n = 0;
		if ((yAcc >> 8) < 0) n = (-yAcc - 1) / pc;
		else if ((yAcc >> 8) >= h) n = ((h << 8) - yAcc) / pc;
		outX += n;
	}
	return outX >= 0;
}

// put(sx, index): every texel the sprite has on the line, transparent ones (index 0) too, at screen columns [xa, xb).
template <typename F>
static inline void gxObjRowTexels(const GxObjDraw &d, bool oneDim, bool colorMode, int tileNum, int line, int mosH, int mosV, int xa, int xb, F put)
{
	const int x = d.x, w = d.texW, h = d.texH, boxW = d.boxW, boxH = d.boxH;
	int sampleRow = line - (line % mosV) - d.y;
	if (sampleRow < 0) sampleRow = 0;
	if (sampleRow >= boxH) sampleRow = boxH - 1;
	int colBegin = 0, colEnd = boxW;
#ifndef GBA_MUTATE_OBJMOSAIC   // mutation: no widening to the end of the last block (mosfx must then differ)
	int end = x + boxW;
	if (d.affine && end > GBA_SCREEN_W) end = GBA_SCREEN_W;
	if (end > 0 && end % mosH && !(d.affine && end == GBA_SCREEN_W)) end += mosH - end % mosH;
	colEnd = end - x;
#endif
	if (mosH > 1 && d.affine) {
		int outX = x >= 0 ? x : 0;
		if (!gxObjAffineMosaicStart(x, boxW, boxH, w, h, sampleRow, d.pa, d.pb, d.pc, d.pd, outX) || outX >= x + colEnd) return;
		colBegin = outX - x;
	}
	const int colHold = colBegin;
	if (colBegin < xa - x) colBegin = xa - x;
	if (colEnd > xb - x) colEnd = xb - x;
	for (int col = colBegin; col < colEnd; ++col) {
		const int sx = x + col;
		int sampleCol = col;
		if (mosH > 1) {
			const int snapped = sx - (sx % mosH) - x;
			if (d.affine) sampleCol = snapped >= colHold ? snapped : colHold - 1;
			else sampleCol = snapped < 0 ? 0 : snapped >= w ? w - 1 : snapped;
		}
		int texx, texy;
		if (d.affine) {
			const s32 relx = sampleCol - boxW / 2, rely = sampleRow - boxH / 2;
			texx = ((relx * d.pa + rely * d.pb) >> 8) + w / 2;
			texy = ((relx * d.pc + rely * d.pd) >> 8) + h / 2;
			if (texx < 0 || texy < 0 || texx >= w || texy >= h) continue;
		} else {
			texx = d.hflip ? (w - 1 - sampleCol) : sampleCol;
			texy = d.vflip ? (h - 1 - sampleRow) : sampleRow;
		}
		const u8 v = T1ReadByte(MMU.GBA_VRAM, gxObjTexelAddr(oneDim, colorMode, tileNum, w, texx, texy));
		put(sx, colorMode ? v : (u8)((texx & 1) ? (v >> 4) : (v & 0xF)));
	}
}

static void gxObjMosaicRow(const GxObjDraw &d, bool oneDim, bool colorMode, int tileNum, int line, int mosH, int mosV, int x0, u8 *row)
{
	gxObjRowTexels(d, oneDim, colorMode, tileNum, line, mosH, mosV, 0, GBA_SCREEN_W, [&](int sx, u8 v) { row[sx - x0] = v; });
}

// Before the lock: the screen rect (widened by up to 15 columns) and pool space of every visible sprite
// with the mosaic bit (frames where some band has an OBJ mosaic size). False: no memory (the frame bails).
static bool gxObjMosaicPlan()
{
	u32 total = 0;
	for (int i = 0; i < s_objDrawCount; ++i) {
		const GxObjDraw &d = s_objDraws[i];
		if (!((T1ReadWord(MMU.GBA_OAM, d.oamIndex * 8) >> 12) & 1)) continue;
		GxObjMosTex &m = s_objMos[d.oamIndex];
		const int x0 = d.x > 0 ? d.x : 0, y0 = d.y > 0 ? d.y : 0;
		const int x1 = d.x + d.boxW + 15 < GBA_SCREEN_W ? d.x + d.boxW + 15 : GBA_SCREEN_W;
		const int y1 = d.y + d.boxH < GBA_SCREEN_H ? d.y + d.boxH : GBA_SCREEN_H;
		m.x0 = (s16)x0; m.y0 = (s16)y0; m.w = (u16)(x1 - x0); m.h = (u16)(y1 - y0);
		m.tw = (u16)((m.w + 7) & ~7); m.th = (u16)((m.h + 3) & ~3);   // CI8 8x4 blocks: tw * th is a multiple of 32
		m.off = total;
		total += (u32)m.tw * m.th;
		s_objMosOn[d.oamIndex] = true;
	}
	if (total > s_objMosPoolSz) {   // the previous GX frame drained: nothing reads the old pool
		free(s_objMosPool);
		s_objMosPoolSz = (total + 0x3FFF) & ~0x3FFFu;
		s_objMosPool = (u8 *)memalign(32, s_objMosPoolSz);
		if (!s_objMosPool) { s_objMosPoolSz = 0; return false; }
	}
	return true;
}

// In the bake block (before the frame's first draw, after the previous frame's drain): every planned sprite's
// texture, each row through its line's MOSAIC (s_lineMosaic), CI8 through the sprite's TLUT slot.
static void gxBuildObjMosaicTex(u16 dispcnt)
{
	const bool oneDim = (dispcnt >> 6) & 1;
	u8 *lin = s_bgBakeIdxScratch;               // free once this frame's bakes are done
	GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
	for (int i = 0; i < s_objDrawCount; ++i) {
		const GxObjDraw &d = s_objDraws[i];
		if (!s_objMosOn[d.oamIndex]) continue;
		GxObjMosTex &m = s_objMos[d.oamIndex];
		const u16 a0 = T1ReadWord(MMU.GBA_OAM, d.oamIndex * 8), a2 = T1ReadWord(MMU.GBA_OAM, d.oamIndex * 8 + 4);
		memset(lin, 0, (size_t)m.tw * m.th);
		for (int r = 0; r < m.h; ++r) {
			const int line = m.y0 + r;
			const u16 mos = s_lineMosaic[line];
			gxObjMosaicRow(d, oneDim, (a0 >> 13) & 1, a2 & 0x3FF, line, ((mos >> 8) & 0xF) + 1, ((mos >> 12) & 0xF) + 1, m.x0, lin + r * m.tw);
		}
		u8 *tex = s_objMosPool + m.off;
		gxSwizzle8bpp(lin, tex, blk.texelsWide, blk.texelsTall, m.tw, m.th);
		DCFlushRange(tex, (u32)m.tw * m.th);
		GX_InitTexObjCI(&m.texObj, tex, m.tw, m.th, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, kObjTlutSlot);
		GX_InitTexObjFilterMode(&m.texObj, GX_NEAR, GX_NEAR);
	}
}

// The OBJ priority hand-over (renderObjLine): a transparent pixel of sprite T gives its priority and semi-transparency to
// the pixel of a sprite L already there, when T has the better priority and the higher OAM index. The painter's stack
// has no such pixels: L's texels under T's holes are drawn once more, last in the tier they are lifted into, from a CI8
// texture of L's indices as on screen, through L's TLUT. Nothing has to be taken away: a sprite that would cover the
// lifted pixel had won it. Only pairs whose lift can be seen are looked at (a BG between the two tiers, a third sprite
// between them, or a different semi-transparency); T's box is then scanned with every sprite in it, as renderObjLine.
struct GxObjLift { GXTexObj texObj; s16 x0, y0; u16 w, h, tw, th; u8 oamIndex, prio; bool semi; };
static const int kObjLiftMax = 48;
static const u32 kObjLiftPoolSz = 64 * 1024;
static GxObjLift s_objLift[kObjLiftMax];
static int s_objLiftCount;
static u32 s_objLiftUsed;
#ifdef GBA_GX_STATS
static u32 s_gbaStLiftCand, s_gbaStLiftScan, s_gbaStLifted;   // sprites T with a pair that shows, texels scanned, textures drawn
#endif

static inline bool gxFxLineLayerDrawn(int bit, int mode, u16 dispcnt);

// First column right of the sprite (a mosaic one goes on to the end of its last block).
static inline int gxObjRight(const GxObjDraw &d)
{
	return d.x + d.boxW + ((T1ReadWord(MMU.GBA_OAM, d.oamIndex * 8) >> 12) & 1 ? 15 : 0);
}

// The sprites over the rectangle [x0, x1) x [y0, y1). False: out of space.
static bool gxObjLiftScan(u16 dispcnt, int x0, int y0, int x1, int y1)
{
	const bool oneDim = (dispcnt >> 6) & 1;
	const int first = s_objLiftCount, w = x1 - x0;
	const u32 tw = (w + 7) & ~7, th = (y1 - y0 + 3) & ~3, bytes = tw * th;
	u8 in[256];
	int n = 0;
	for (int i = 0; i < s_objDrawCount; ++i) {
		const GxObjDraw &d = s_objDraws[i];
		if (d.x < x1 && gxObjRight(d) > x0 && d.y < y1 && d.y + d.boxH > y0) in[n++] = (u8)i;
	}
	// a pixel: 0 none, else bits 0-7 colour index, 8-15 OAM index, 16-17 priority, 18 semi-transparent, 19 lifted
	u32 row[144];   // (a double-size sprite with a mosaic)
	for (int y = y0; y < y1; ++y) {
		memset(row, 0, w * sizeof(u32));
		u32 lifted = 0;
		for (int k = 0; k < n; ++k) {
			const GxObjDraw &d = s_objDraws[in[k]];
			if (y < d.y || y >= d.y + d.boxH) continue;
			const u16 a0 = T1ReadWord(MMU.GBA_OAM, d.oamIndex * 8), a2 = T1ReadWord(MMU.GBA_OAM, d.oamIndex * 8 + 4);
			const u16 mos = (a0 >> 12) & 1 ? s_lineMosaic[y] : 0;
			const u32 prio = (u32)d.priority << 16, flags = prio | (d.semiTransparent ? 0x40000u : 0), own = flags | (u32)d.oamIndex << 8;
			gxObjRowTexels(d, oneDim, (a0 >> 13) & 1, a2 & 0x3FF, y, ((mos >> 8) & 0xF) + 1, ((mos >> 12) & 0xF) + 1, x0, x1, [&](int sx, u8 v) {
				u32 &p = row[sx - x0];
				if (p && (p & 0x30000) <= prio) return;
				if (v) p = own | v;
				else if (p) { p = (p & 0xFFFF) | flags | 0x80000; lifted = 1; }
			});
		}
		if (!lifted) continue;
		const u32 rowOff = ((u32)(y - y0) >> 2) * tw * 4 + ((y - y0) & 3) * 8;
		GxObjLift *m = nullptr;
		u32 mKey = 0;
		u8 *tex = nullptr;
		for (int x = 0; x < w; ++x) {
			const u32 p = row[x], key = p & 0xFFF00;
			if (!(p & 0x80000)) continue;
			if (key != mKey) {
				int i = first;
				while (i < s_objLiftCount && (s_objLift[i].oamIndex != ((p >> 8) & 0xFF) || s_objLift[i].prio != ((p >> 16) & 3) || s_objLift[i].semi != (((p >> 18) & 1) != 0))) ++i;
				m = &s_objLift[i];
				if (i == s_objLiftCount) {
					if (i == kObjLiftMax || s_objLiftUsed + bytes > kObjLiftPoolSz) return false;
					if (!s_objLiftPool && !(s_objLiftPool = (u8 *)memalign(32, kObjLiftPoolSz))) return false;
					m->x0 = (s16)x0; m->y0 = (s16)y0; m->w = (u16)w; m->h = (u16)(y1 - y0); m->tw = (u16)tw; m->th = (u16)th;
					m->oamIndex = (u8)(p >> 8); m->prio = (p >> 16) & 3; m->semi = (p >> 18) & 1;
					u8 *t = s_objLiftPool + s_objLiftUsed;   // the previous GX frame drained: nothing reads it
					memset(t, 0, bytes);
					GX_InitTexObjCI(&m->texObj, t, tw, th, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, kObjTlutSlot);
					GX_InitTexObjFilterMode(&m->texObj, GX_NEAR, GX_NEAR);
					s_objLiftUsed += bytes;
					++s_objLiftCount;
				}
				mKey = key;
				tex = s_objLiftPool + s_objLiftUsed - (u32)(s_objLiftCount - (m - s_objLift)) * bytes + rowOff;   // this scan's are the last ones
			}
			tex[(x >> 3) * 32 + (x & 7)] = (u8)p;
		}
	}
	return true;
}

// Before the lock, after gxMosaicPlan (s_lineMosaic). False: more than s_objLift holds, the frame bails.
static bool __attribute__((noinline)) gxObjLiftPlan(int mode, u16 dispcnt, int bandCount)
{
	s_objLiftCount = 0;
	s_objLiftUsed = 0;
#ifdef GBA_MUTATE_OBJLIFT   // mutation: no hand-over (blendhdma must then differ)
	return true;
#endif
	int worst = 0, bgPrio = -1;   // the worst priority so far; the priorities of the enabled BGs, one bit each
	for (int t = 0; t < s_objDrawCount; ++t) {
		const GxObjDraw &d = s_objDraws[t];
		if (d.priority >= worst) { worst = d.priority; continue; }
		if (bgPrio < 0) {
			bgPrio = 0;
			for (int b = 0; b < bandCount; ++b)
				for (int bg = 0; bg < 4; ++bg)
					if (gxFxLineLayerDrawn(bg, mode, s_bandRegs[b].dispcnt)) bgPrio |= 1 << (s_bandRegs[b].bgcnt[bg] & 3);
		}
		const int tx1 = gxObjRight(d), ty1 = d.y + d.boxH;
		int x0 = GBA_SCREEN_W, y0 = GBA_SCREEN_H, x1 = 0, y1 = 0;
		for (int l = 0; l < t; ++l) {
			const GxObjDraw &o = s_objDraws[l];
			if (o.priority <= d.priority || o.x >= tx1 || o.y >= ty1 || o.y + o.boxH <= d.y || gxObjRight(o) <= d.x) continue;
			bool seen = o.semiTransparent != d.semiTransparent || (bgPrio & ((1 << o.priority) - (1 << d.priority)));
			for (int k = t + 1; k < s_objDrawCount && !seen; ++k) {
				const GxObjDraw &c = s_objDraws[k];
				seen = c.priority >= d.priority && c.priority < o.priority && c.x < tx1 && gxObjRight(c) > d.x && c.y < ty1 && c.y + c.boxH > d.y;
			}
			if (!seen) continue;
			const int ox1 = gxObjRight(o), oy1 = o.y + o.boxH;
			if (o.x < x0) x0 = o.x;
			if (o.y < y0) y0 = o.y;
			if (ox1 > x1) x1 = ox1;
			if (oy1 > y1) y1 = oy1;
		}
		if (x0 < d.x) x0 = d.x;
		if (y0 < d.y) y0 = d.y;
		if (x1 > tx1) x1 = tx1;
		if (y1 > ty1) y1 = ty1;
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 > GBA_SCREEN_W) x1 = GBA_SCREEN_W;
		if (y1 > GBA_SCREEN_H) y1 = GBA_SCREEN_H;
		if (x0 >= x1 || y0 >= y1) continue;
#ifdef GBA_GX_STATS
		++s_gbaStLiftCand; s_gbaStLiftScan += (x1 - x0) * (y1 - y0);
#endif
		if (!gxObjLiftScan(dispcnt, x0, y0, x1, y1)) return false;
	}
	if (s_objLiftUsed)
		DCFlushRange(s_objLiftPool, s_objLiftUsed);
#ifdef GBA_GX_STATS
	s_gbaStLifted += s_objLiftCount;
#endif
	return true;
}

// `slot`: the plane slot the band draws this BG from (s_bandPlane).
static void gxDrawBgQuad(int bg, int slot, const GxGbaBandRegs &r, int y0, int y1, GXTexObj *texOverride = nullptr)
{
	GxBgPlaneCache &pc = s_bgPlane[bg + 4 * slot];
	if (!pc.valid) return;
	if (gxBandBgMosaic(r, bg)) {   // texOverride: over the mosaic texture's data (effect TLUT / line lookup)
		const f32 h = (f32)((r.mosaic & 0xF) + 1);
		gxDrawQuad(texOverride ? texOverride : &s_mosTex[bg].texObj[slot], 0, (f32)y0, GBA_SCREEN_W, (f32)y1,
		           0, (f32)y0 / kMosTexH, (f32)GBA_SCREEN_W / (h * kMosTexW), (f32)y1 / kMosTexH);
		return;
	}
	// One quad per run of lines with the same scroll (per line, g_gbaScrollLines), all in one draw.
	int ys[GBA_SCREEN_H + 1], n = 0;
	for (int y = y0; y < y1; ++y) {
		const GxGbaScrollLine &a = g_gbaScrollLines[y];
#ifndef GBA_MUTATE_SCROLLLINE   // mutation: one quad per band at its first line's scroll (scrollhdma must then differ)
		if (y == y0 || ((a.hofs[bg] ^ g_gbaScrollLines[y - 1].hofs[bg]) | (a.vofs[bg] ^ g_gbaScrollLines[y - 1].vofs[bg])) & 0x1FF)
#else
		(void)a;
		if (y == y0)
#endif
			ys[n++] = y;
	}
	ys[n] = y1;
	gxPassState();
	GX_LoadTexObj(texOverride ? texOverride : &pc.texObj, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, (u16)(4 * n));
	for (int i = 0; i < n; ++i) {
		const GxGbaScrollLine &sc = g_gbaScrollLines[ys[i]];
		const f32 qy0 = (f32)ys[i], qy1 = (f32)ys[i + 1];
		const f32 s0 = (f32)(sc.hofs[bg] & 0x1FF) / pc.mapWpx;
		const f32 s1 = s0 + (f32)GBA_SCREEN_W / pc.mapWpx;
		const f32 t0 = (f32)((sc.vofs[bg] & 0x1FF) + ys[i]) / pc.mapHpx;
		const f32 t1 = (f32)((sc.vofs[bg] & 0x1FF) + ys[i + 1]) / pc.mapHpx;
		GX_Position2f32(0, qy0);             GX_TexCoord2f32(s0, t0);
		GX_Position2f32(GBA_SCREEN_W, qy0);  GX_TexCoord2f32(s1, t0);
		GX_Position2f32(GBA_SCREEN_W, qy1);  GX_TexCoord2f32(s1, t1);
		GX_Position2f32(0, qy1);             GX_TexCoord2f32(s0, t1);
	}
	GX_End();
}

// which: 0=BG2, 1=BG3; pi: its plane, which + 2 * slot. The band's lines [y0,y1) are drawn as one quad per run of lines with the same
// matrix whose reference point advanced by exactly PB/PD (g_gbaAffLines; a Mode-7 floor is one quad per
// line, a static rotation one per band). A run's screen rect (0,ya)-(GBA_SCREEN_W,yb) maps through the
// affine transform anchored at line ya's reference point to a parallelogram in texture space;
// computing that mapping at the 4 rect corners and letting GX interpolate reproduces
// sampleAffineBg()'s per-pixel formula (gba_ppu.cpp) exactly, since it's linear in (x, y-ya).
static void gxDrawAffineBgQuad(int which, int pi, const GxGbaBandRegs &r, int y0, int y1, GXTexObj *texOverride = nullptr)
{
	GxAffineBgPlaneCache &pc = s_affBgPlane[pi];
	if (!pc.valid) return;
	if (gxBandBgMosaic(r, which + 2)) {   // texOverride: over the mosaic texture's data (effect TLUT / line lookup)
		const f32 h = (f32)((r.mosaic & 0xF) + 1);
		gxDrawQuad(texOverride ? texOverride : &s_mosTex[which + 2].texObj[pi >> 1], 0, (f32)y0, GBA_SCREEN_W, (f32)y1,
		           0, (f32)y0 / kMosTexH, (f32)GBA_SCREEN_W / (h * kMosTexW), (f32)y1 / kMosTexH);
		return;
	}

	int ys[GBA_SCREEN_H + 1], n = 0;
	for (int y = y0; y < y1; ++y) {
#ifndef GBA_MUTATE_AFFLINE   // mutation: one quad per band from its first line's parameters (affhdma must then differ)
		const GxGbaAffLine &a = g_gbaAffLines[y], &p = g_gbaAffLines[y > 0 ? y - 1 : 0];
		if (y == y0 || a.pa[which] != p.pa[which] || a.pb[which] != p.pb[which] || a.pc[which] != p.pc[which] ||
		    a.pd[which] != p.pd[which] || a.x[which] != p.x[which] + p.pb[which] || a.y[which] != p.y[which] + p.pd[which])
#else
		if (y == y0)
#endif
			ys[n++] = y;
	}
	ys[n] = y1;

	const f32 norm = (f32)pc.bufPx;
	const f32 off = pc.wrap ? 0.0f : 1.0f;
	const s32 period = (s32)pc.mapPx << 8;
	gxPassState();
	GX_LoadTexObj(texOverride ? texOverride : &pc.texObj, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, (u16)(4 * n));
	for (int i = 0; i < n; ++i) {
		const GxGbaAffLine &a = g_gbaAffLines[ys[i]];
		const s32 pa = a.pa[which], pb = a.pb[which], pcMat = a.pc[which], pd = a.pd[which];
		s32 X0 = a.x[which], Y0 = a.y[which];
		if (pc.wrap) {   // whole periods: keeps the corners small (f32 precision on far-out Mode-7 reference points)
			X0 %= period; if (X0 < 0) X0 += period;
			Y0 %= period; if (Y0 < 0) Y0 += period;
		}
		const s32 W = GBA_SCREEN_W, H = ys[i + 1] - ys[i];

		// Corner numerators exactly as sampleAffineBg (gba_ppu.cpp) accumulates
		// them; compensated for GX's sample point (see gxGbaAffineCorner).
		f32 tx0 = gxGbaAffineCorner(X0, pa, pb),                       ty0 = gxGbaAffineCorner(Y0, pcMat, pd);
		f32 tx1 = gxGbaAffineCorner(X0 + W * pa, pa, pb),              ty1 = gxGbaAffineCorner(Y0 + W * pcMat, pcMat, pd);
		f32 tx2 = gxGbaAffineCorner(X0 + W * pa + H * pb, pa, pb),     ty2 = gxGbaAffineCorner(Y0 + W * pcMat + H * pd, pcMat, pd);
		f32 tx3 = gxGbaAffineCorner(X0 + H * pb, pa, pb),              ty3 = gxGbaAffineCorner(Y0 + H * pd, pcMat, pd);

		f32 uu[4] = { (tx0 + off) / norm, (tx1 + off) / norm, (tx2 + off) / norm, (tx3 + off) / norm };
		f32 vv[4] = { (ty0 + off) / norm, (ty1 + off) / norm, (ty2 + off) / norm, (ty3 + off) / norm };
		if (pc.wrap) {
			// Task 25: the host GPU samples negative GX_REPEAT texcoords inexactly (see the DS twin,
			// gxDsBDrawAffineBgQuad). Lift by whole periods so every corner is >= 0: exact when wrapping.
			f32 mu = uu[0], mv = vv[0];
			for (int k = 1; k < 4; ++k) { if (uu[k] < mu) mu = uu[k]; if (vv[k] < mv) mv = vv[k]; }
			const f32 su = mu < 0.0f ? ceilf(-mu) : 0.0f, sv = mv < 0.0f ? ceilf(-mv) : 0.0f;
			for (int k = 0; k < 4; ++k) { uu[k] += su; vv[k] += sv; }
		}
		const f32 qy0 = (f32)ys[i], qy1 = (f32)ys[i + 1];
		GX_Position2f32(0, qy0);             GX_TexCoord2f32(uu[0], vv[0]);
		GX_Position2f32(GBA_SCREEN_W, qy0);  GX_TexCoord2f32(uu[1], vv[1]);
		GX_Position2f32(GBA_SCREEN_W, qy1);  GX_TexCoord2f32(uu[2], vv[2]);
		GX_Position2f32(0, qy1);             GX_TexCoord2f32(uu[3], vv[3]);
	}
	GX_End();
}

// ---------------------------------------------------------------------
// Blend classification (BLDCNT/BLDALPHA/BLDY): see gx_gba_render.h's
// "Blend" section. Layer bit indices match gba_ppu.cpp's Layer/BLDCNT
// convention: BG0=0, BG1=1, BG2=2, BG3=3, OBJ=4, backdrop=5 -- so a BG's
// own loop index doubles as its bit here.
// ---------------------------------------------------------------------
struct GxBandBlendPlan {
	int effect;            // BLDCNT bits 6-7: 0 none, 1 alpha, 2 brighten, 3 darken
	int target1, target2;  // BLDCNT bits 0-5 / 8-13
	int eva, evb, evy;      // BLDALPHA EVA/EVB (EVB only for the exact compose), BLDY EVY, 16ths, clamped 0-16
	bool alphaNativeOk;     // precondition holds for effect==1 this band (see header); irrelevant for effect!=1
	int activeMask;         // active layer bits this band (BG0-3, OBJ, backdrop)
	bool anySemi;           // effect==1 only: a visible semi-transparent sprite exists this frame
	bool semiBlend;         // effect!=1 only: a semi-transparent sprite on the band may lie over a 2nd target
	                        // (composePixel blends it whatever the effect / window bit); set by gxGbaRenderFrame
};

#ifdef GBA_GX_STATS
static u32 g_gbaStLastBld[4];   // -DGBA_GX_STATS: the last alpha band's BLDCNT/BLDALPHA/active mask/DISPCNT
#endif

// `mode`/`dispcnt` are the frame-global values (DISPCNT's mode field and
// enable bits are treated as frame-static everywhere else in this file --
// see gxGbaRenderFrame's `mode`/`dispcnt` locals and the per-band BG loop
// that already reuses them instead of r.dispcnt's own mode bits); only the
// blend registers themselves and the per-BG/OBJ *enable* bits are read
// from the per-band snapshot `r`, consistent with how every other band
// register is treated.
static GxBandBlendPlan gxComputeBandBlendPlan(int mode, u16 dispcnt, const GxGbaBandRegs &r)
{
	GxBandBlendPlan p;
	p.effect = (r.bldcnt >> 6) & 3;
	p.target1 = r.bldcnt & 0x3F;
	p.target2 = (r.bldcnt >> 8) & 0x3F;
	int eva = r.bldalpha & 0x1F; if (eva > 16) eva = 16;
	int evb = (r.bldalpha >> 8) & 0x1F; if (evb > 16) evb = 16;
	p.eva = eva;
	p.evb = evb;
	p.activeMask = 0;
	p.anySemi = false;
	p.semiBlend = false;
	p.evy = r.bldy & 0x1F; if (p.evy > 16) p.evy = 16;
	p.alphaNativeOk = true;

	int activeMask = 0;
	for (int bg = 0; bg < 4; ++bg) {
		bool active;
		if (mode >= 3) {
			active = (bg == 2) && ((r.dispcnt >> 10) & 1);
		} else {
			active = (r.dispcnt >> (8 + bg)) & 1;
			if (mode == 1 && bg == 3) active = false;
			if (mode == 2 && (bg == 0 || bg == 1)) active = false;
		}
		if (active) activeMask |= (1 << bg);
	}
	if (((r.dispcnt >> 12) & 1) && s_objDrawCount > 0) activeMask |= (1 << 4);
	activeMask |= (1 << 5); // backdrop is always present as the bottom layer
	p.activeMask = activeMask;
	if (p.effect != 1)
		return p; // brighten/darken/none never need the precondition

	bool anySemiTransparent = false;
	for (int i = 0; i < s_objDrawCount; ++i)
		if (s_objDraws[i].semiTransparent) { anySemiTransparent = true; break; }
	p.anySemi = anySemiTransparent;

	bool anyTarget1Active = (p.target1 & activeMask) != 0;
	if (!anyTarget1Active && !anySemiTransparent)
		return p; // nothing actually blends this band -- trivially fine

	// GBATEK: "I = MIN(31, I1st*EVA + I2nd*EVB)" -- GX_BL_SRCALPHA/
	// INVSRCALPHA's fixed dst factor (1-srcAlpha) only reproduces this
	// when EVB == 16-EVA (the standard translucency case); independent,
	// non-complementary coefficients are a real but rare, out-of-scope
	// GBA usage (see header).
#ifdef GBA_GX_STATS
	g_gbaStLastBld[0] = r.bldcnt; g_gbaStLastBld[1] = r.bldalpha; g_gbaStLastBld[2] = (u32)activeMask | (anySemiTransparent ? 0x100 : 0); g_gbaStLastBld[3] = r.dispcnt;
#endif
	// The single pass is inexact (RGB5A3 3-bit alpha, 4-bit RGB, GX blend rounding vs. GBATEK's
	// floor): GxFast only. GxAccurate takes the exact compose for every band that blends.
#ifndef GBA_MUTATE_A1P
	if (!gxRenderModeIsFast()) { p.alphaNativeOk = false; return p; }
#endif
	if (eva + evb != 16) { p.alphaNativeOk = false; return p; }

	// Conservative-but-safe precondition (see header's "Blend" section):
	// every layer that's active this band must be a BLDCNT 2nd-target,
	// since with a single painter's-algorithm GX pass there's no way to
	// make hardware blending conditional on which specific layer produced
	// the destination pixel a target-1 draw blends against.
	if ((activeMask & ~p.target2) != 0)
		p.alphaNativeOk = false;
	// ... and exactly one 1st-target layer, a BG: a 1st-target layer under it (another BG, or a sprite
	// under a blending sprite) is already blended in the EFB, where the CPU blends against it plain
	// (alphax phase 2: up to 31/31 off). Such bands compose in GxFast too.
	int t1 = p.target1 & activeMask & 0x1F;
	if (anySemiTransparent && (activeMask & 0x10))
		t1 |= 0x10;
	if ((t1 & (t1 - 1)) || (t1 & 0x10))
		p.alphaNativeOk = false;
	return p;
}

// Resolves layer `bit`'s bake-time texel effect from this band's blend
// plan. Returns GXTEXEFFECT_NONE for a layer that isn't BLDCNT 1st-target
// this band, or when effect==1 and the frame-level alpha-blend
// precondition failed (gxGbaRenderFrame() already bails the whole frame
// before this is ever reached in that case -- this branch is defensive,
// not a real path).
static GxTexelEffectParams gxResolveLayerEffect(int bit, const GxBandBlendPlan &bp)
{
	if (bp.effect == 0 || !((bp.target1 >> bit) & 1))
		return kTexelEffectNone;
	if (bp.effect == 1)
		return bp.alphaNativeOk ? GxTexelEffectParams{ GXTEXEFFECT_ALPHA, bp.eva, 0 } : kTexelEffectNone;
	return GxTexelEffectParams{ bp.effect == 2 ? GXTEXEFFECT_BRIGHTEN : GXTEXEFFECT_DARKEN, 0, bp.evy };
}

// The backdrop as a brighten/darken 1st target (BLDCNT bit 5, effect 2/3): composePixel fades it
// wherever it is the top pixel and the window effect bit is set. EVY 0 is the plain colour.
static inline GxTexelEffectParams gxBackdropEffect(const GxBandBlendPlan &bp)
{
	if (bp.effect < 2 || !((bp.target1 >> 5) & 1) || bp.evy == 0)
		return kTexelEffectNone;
	return gxResolveLayerEffect(5, bp);
}

// The faded backdrop: a 1x1 CI8 texel through a 16-entry effect TLUT of the one colour (the same
// RGB5A3 texel an effect-slot bake held, but a per-line BLDY ramp no longer fills the 16 effect
// slots and drains the GPU mid-frame). Key layer 0x38 (0x30 is the 8bpp OBJ fade's).
static GXTexObj *gxBackdropEffectTex(const GxTexelEffectParams &fx)
{
	const u16 c = gxBgPalColor(0);
	gxFxTlutLoad(gxEffectKey(0x38, c, fx), [&](u16 *t) {
		for (int e = 0; e < 16; ++e)
			t[e] = gxTexel(c, true, fx);
	}, kFxTlutSlot, 16);
	return &s_bdFxTexObj;
}

// Over the band's plain backdrop: the faded one where the window effect bit is set (window table 16).
static void gxDrawBackdropEffect(const GxBandBlendPlan &bp)
{
	const GxTexelEffectParams fx = gxBackdropEffect(bp);
	if (fx.mode == GXTEXEFFECT_NONE)
		return;
	GXTexObj *tex = gxBackdropEffectTex(fx);
	if (!tex)
		return;
	s_passLayer = 5;
	gxForWindowSel(5, true, [&](bool on) {
		if (on) gxDrawQuad(tex, 0, 0, GBA_SCREEN_W, GBA_SCREEN_H, 0, 0, 1, 1);
	});
}

// A tiled BG's effect draws through an effect TLUT over the band's persistent CI8 plane (gxFxTlutLoad;
// every band's BGxCNT config has its own plane, gxAssignPlanes). Mode 4's bitmap takes the TLUT too.

// The effect TLUT's opacity rule: 0 4bpp text (index & 15 != 0), 1 8bpp text / affine (index != 0),
// 2 bitmap mode 4 (GX_BMP4_OPAQUE: index != 0). Equal (rule, effect) share one TLUT across layers.
static void gxFxRuleBuild(u16 *t, int rule, const GxTexelEffectParams &fx)
{
	for (int e = 0; e < 256; ++e)
		t[e] = gxTexel(gxBgPalColor(e), rule == 2 ? GX_BMP4_OPAQUE(e) : rule == 1 ? e != 0 : (e & 0xF) != 0, fx);
}

static void gxFxTlutForRule(int rule, const GxTexelEffectParams &fx)
{
	gxFxTlutLoad(gxEffectKey(0x10 + rule, 0, fx), [&](u16 *t) { gxFxRuleBuild(t, rule, fx); });
}

// The fade a band's sprites take in the top pass (gxDrawObjLayerWindowed).
static inline GxTexelEffectParams gxObjBandFx(const GxBandBlendPlan &bp)
{
	return (bp.effect >= 2 && bp.evy > 0) ? gxResolveLayerEffect(4, bp) : kTexelEffectNone;
}

// Per draw band, the top pass's effect of each layer as one code (equal codes, equal draws):
// [0-3] the BGs' gxResolveLayerEffect, [4] the sprites' fade + semiBlend, [5] gxBackdropEffect.
static u16 s_bandFx[GX_GBA_LINES][6];
static inline u16 gxFxCode(const GxTexelEffectParams &f) { return (u16)((f.mode << 12) | (f.eva << 6) | f.evy); }
static inline bool gxFxCodeAlpha(u16 c) { return (c >> 12 & 3) == GXTEXEFFECT_ALPHA; }

static void gxBandFxCodes(int bandCount, const GxBandBlendPlan *bp)
{
	for (int b = 0; b < bandCount; ++b) {
		for (int bit = 0; bit < 4; ++bit)
			s_bandFx[b][bit] = gxFxCode(gxResolveLayerEffect(bit, bp[b]));
		s_bandFx[b][4] = (u16)(gxFxCode(gxObjBandFx(bp[b])) | (bp[b].semiBlend ? 0x8000 : 0));
		s_bandFx[b][5] = gxFxCode(gxBackdropEffect(bp[b]));
	}
}

// ---------------------------------------------------------------------
// Per-line effects in one draw. A top-pass run (gxDrawRuns) may join bands whose brighten/darken
// differs (a per-line BLDY / BLDCNT ramp: blendhdma's 160 bands): a CI8 layer whose effect varies
// over the run draws once through an indirect lookup. The indirect stage reads the layer's CI8 data
// as I8 (s_fxIdxObj, same texcoord as the plane draw) and adds the index, in texels, to the s
// coordinate of TEV stage 0, which samples the layer's line texture s_fxLineTex[bg]: 256 x 160
// RGB5A3 whose row y is a copy of the effect TLUT of line y's band (gxFxRuleBuild through the TLUT
// pool, also for an unfaded line), at (index + 0.5, y + 0.5) (TEXCOORD2 from the screen position).
// A BG whose rows over the run equal a lower BG's draws through that BG's texture (s_runLineTex).
// So every texel is the one the band's own TLUT draw gives, bit for bit (both decode the same RGB5A3
// value). The backdrop's fade varies through s_fxLineTex[4] (4 x 160: the faded colour, or transparent
// on an unfaded line) drawn as one quad; sprites draw per sub-run of equal fade (gxDrawObjRunLines).
// HW: rows are written only in the bake block (after the previous frame's drain and
// GX_InvalidateTexAll, before this frame's first draw), each written block row flushed; a row is
// rewritten only when its source TLUT build (s_fxTlutSerial) changed.
// ---------------------------------------------------------------------

// s_fxIdxObj over a CI8 layer's data: the indirect stage's index.
static GXTexObj *gxFxIdxTex(void *data, int w, int h, u8 wrap)
{
	GX_InitTexObj(&s_fxIdxObj, data, w, h, GX_TF_I8, wrap, wrap, GX_FALSE);
	GX_InitTexObjFilterMode(&s_fxIdxObj, GX_NEAR, GX_NEAR);
	return &s_fxIdxObj;
}

// TEV stage 0 through line texture `layer` (the draw loads s_fxIdxObj into GX_TEXMAP0), or back to
// the plain stage (layer < 0). gxFxLineBuild loaded the frame's matrices and TEXCOORD2.
static void gxFxLineStage(int layer)
{
	if (layer >= 0) {
		GX_LoadTexObj(&s_fxLineObj[layer], GX_TEXMAP2);
		GX_SetNumTexGens(3);
		GX_SetNumIndStages(1);
		GX_SetIndTexOrder(GX_INDTEXSTAGE0, GX_TEXCOORD0, GX_TEXMAP0);
		GX_SetIndTexCoordScale(GX_INDTEXSTAGE0, GX_ITS_1, GX_ITS_1);
		GX_SetTevIndirect(GX_TEVSTAGE0, GX_INDTEXSTAGE0, GX_ITF_8, GX_ITB_NONE, GX_ITM_0, GX_ITW_OFF, GX_ITW_OFF, GX_FALSE, GX_FALSE, GX_ITBA_OFF);
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD2, GX_TEXMAP2, GX_COLORNULL);
	} else {
		GX_SetTevDirect(GX_TEVSTAGE0);
		GX_SetNumIndStages(0);
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
		GX_SetNumTexGens(s_winOn ? 2 : 1);
	}
}

// Once per frame with a lookup draw, before the first draw: TEXCOORD2 = (0.5 / 256, y / 160) from the
// position, and ITM_0 = 0.5 * 2^1: the I8 index in texels (as the DS fog's depth lookup).
static void gxFxLineFrameState()
{
	static const Mtx kLineUv = { { 0, 0, 0, 0.5f / kFxLineW }, { 0, 1.0f / GBA_SCREEN_H, 0, 0 }, { 0, 0, 1, 0 } };
	GX_LoadTexMtxImm(const_cast<f32 (*)[4]>(kLineUv), GX_TEXMTX8, GX_MTX2x4);
	GX_SetTexCoordGen(GX_TEXCOORD2, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX8);
	if (!s_winOn)
		GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	f32 m[2][3] = { { 0.5f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f } };
	GX_SetIndTexMatrix(GX_ITM_0, m, 1);
}

// Copies TLUT pool buffer `buf` into row y of layer `layer`'s line texture (RGB5A3 4x4 blocks: the
// row is 4 texels of each of the 64 blocks of block row y / 4). False: the row already holds it.
static bool gxFxLineRow(int layer, int y, int buf)
{
	if (s_fxLineSrc[layer][y] == s_fxTlutSerial[buf])
		return false;
	s_fxLineSrc[layer][y] = s_fxTlutSerial[buf];
	const u16 *t = s_fxTlutData + buf * 256;
	u16 *d = s_fxLineTex[layer] + (y >> 2) * (kFxLineW * 4) + (y & 3) * 4;
	for (int i = 0; i < kFxLineW / 4; ++i)   // 8-byte aligned (32-byte buffers): word copies, not a byte loop
		__builtin_memcpy(__builtin_assume_aligned(d + i * 16, 8), __builtin_assume_aligned(t + i * 4, 8), 8);
	return true;
}

// The band draws BG `bit` (layer bits 0-3; the bitmap is BG2).
static inline bool gxFxLineLayerDrawn(int bit, int mode, u16 dispcnt)
{
	if (mode >= 3)
		return bit == 2 && ((dispcnt >> 10) & 1);
	if ((mode == 1 && bit == 3) || (mode == 2 && bit < 2))
		return false;
	return (dispcnt >> (8 + bit)) & 1;
}

// Layer `bit` (0-3 BGs, 5 backdrop) may draw effect codes fa and fb of two bands in one run.
static inline bool gxFxLineOk(int bit, int mode, u16 fa, u16 fb)
{
	if (gxFxCodeAlpha(fa) || gxFxCodeAlpha(fb))
		return false;   // the GxFast single pass's alpha TLUT
	if (bit == 5)
		return s_fxLineTex[4] != nullptr;
	return s_fxLineTex[bit] && (mode < 3 || (mode == 4 && s_bmpValidCI));
}

// Before the lock: the line texture of every layer whose effect differs between two adjacent bands
// (kept across frames). A failed allocation keeps that layer's bands in separate runs.
static void __attribute__((noinline)) gxFxLineReserve(int mode, int bandCount)
{
	for (int b = 1; b < bandCount; ++b) {
		for (int l = 0; l < 5; ++l) {
			if (s_fxLineTex[l]) continue;
			const int k = l < 4 ? l : 5;
			if (s_bandFx[b][k] == s_bandFx[b - 1][k] || (l < 4 && !gxFxLineLayerDrawn(l, mode, s_bandRegs[b].dispcnt)))
				continue;
			const int w = l < 4 ? kFxLineW : kFxLineBdW;
			s_fxLineTex[l] = (u16 *)memalign(32, w * GBA_SCREEN_H * sizeof(u16));
			if (!s_fxLineTex[l]) continue;
			if (l < 4) memset(s_fxLineSrc[l], 0, sizeof(s_fxLineSrc[l]));
			GX_InitTexObj(&s_fxLineObj[l], s_fxLineTex[l], w, GBA_SCREEN_H, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
			GX_InitTexObjFilterMode(&s_fxLineObj[l], GX_NEAR, GX_NEAR);
		}
	}
}

// The faded backdrop of a run whose fade varies: one quad of the backdrop line texture (window table 16).
static void gxDrawBackdropLine()
{
	s_passLayer = 5;
	gxForWindowSel(5, true, [&](bool on) {
		if (on) gxDrawQuad(&s_fxLineObj[4], 0, 0, GBA_SCREEN_W, GBA_SCREEN_H, 0, 0, 1, 1);
	});
}

// Before the lock: every effect texture the frame's draw loop can bake (a superset: OBJ bakes are
// counted per band they overlap, whatever the window), sized and keyed like the bake sites, then
// gxEffectReserve. False when the pool cannot get memory: the frame bails.
static bool gxEffectReserveFrame(int mode, bool tiled, u16 dispcnt, int bandCount, const GxBandBlendPlan *blendPlan,
                                 const int *outStarts, const int *outEnds)
{
	u64 keys[kEffectSlots];
	int nKeys = 0;
	u32 maxNeed = 0;
	auto add = [&](u64 key, u32 bytes) {
		if (bytes > maxNeed) maxNeed = bytes;
		for (int i = 0; i < nKeys; ++i)
			if (keys[i] == key) return;
		if (nKeys < kEffectSlots) keys[nKeys++] = key;
	};
	for (int b = 0; b < bandCount; ++b) {
		const GxGbaBandRegs &r = s_bandRegs[b];
		const GxBandBlendPlan &bp = blendPlan[b];
		if (!tiled && ((r.dispcnt >> 10) & 1) && !gxBandBgMosaic(r, 2)) {   // tiled BGs: effect TLUTs only; mosaic: s_mosTex16Fx
			const GxTexelEffectParams fx = gxResolveLayerEffect(2, bp);
			if (fx.mode != GXTEXEFFECT_NONE && mode != 4)
				add(gxEffectKey(4, dispcnt, fx), GBA_SCREEN_W * GBA_SCREEN_H * sizeof(u16));
		}
	}
	return gxEffectReserve(maxNeed, nKeys);
}

// ---------------------------------------------------------------------
// Windows (WIN0/WIN1): draws one layer's slice of one band through the
// per-line window texture (gxForWindowSel) -- see gx_gba_render.h's
// "Windows" section; with an effect texture the window-effect-on pixels
// draw from it and the rest from the plain texture ("Blend" section).
// ---------------------------------------------------------------------
static void gxDrawBgLayerWindowed(int bg, int slot, const GxGbaBandRegs &r, int y0, int y1, GXTexObj *effTex)
{
	const bool line = effTex == &s_fxIdxObj;   // through the line lookup (gxFxLineStage)
	gxForWindowSel(bg, effTex != nullptr, [&](bool fx) {
		if (fx && line) gxFxLineStage(s_fxLineUse);
		gxDrawBgQuad(bg, slot, r, y0, y1, fx ? effTex : nullptr);
		if (fx && line) gxFxLineStage(-1);
	});
}

static void gxDrawAffineBgLayerWindowed(int which, int pi, const GxGbaBandRegs &r, int bgBit, int y0, int y1, GXTexObj *effTex)
{
	const bool line = effTex == &s_fxIdxObj;
	gxForWindowSel(bgBit, effTex != nullptr, [&](bool fx) {
		if (fx && line) gxFxLineStage(s_fxLineUse);
		gxDrawAffineBgQuad(which, pi, r, y0, y1, fx ? effTex : nullptr);
		if (fx && line) gxFxLineStage(-1);
	});
}

// Bitmap-mode (3/4/5) BG2 layer: the single full-screen bitmap quad
// (clipped to 160x128 for mode 5) instead of a tile-plane quad; a mosaic band
// draws the per-line mosaic texture (gxBuildBitmapMosaicTex) at the band's H (effTex then over its data).
static void gxDrawBitmapLayerWindowed(int mode, const GxGbaBandRegs &r, GXTexObj *baseTex, GXTexObj *effTex)
{
	const int bgBit = 2; // bitmap-mode content is always "BG2" for BLDCNT/window purposes
	int h = (mode == 5) ? 128 : GBA_SCREEN_H;
	int w = (mode == 5) ? 160 : GBA_SCREEN_W;
	f32 s1 = (f32)w / GBA_SCREEN_W, t1 = (f32)h / GBA_SCREEN_H;
	if (gxBandBgMosaic(r, 2)) {
		baseTex = mode == 4 ? &s_mosTex[2].texObj[0] : &s_mosTex16Obj;
		w = GBA_SCREEN_W; h = GBA_SCREEN_H;
		int mh, mv;
		gxBmpMosaicSize(r, mh, mv);
		s1 = (f32)GBA_SCREEN_W / (mh * kMosTexW); t1 = (f32)GBA_SCREEN_H / kMosTexH;
	}
	const bool line = effTex == &s_fxIdxObj;
	gxForWindowSel(bgBit, effTex != nullptr, [&](bool fx) {
		if (fx && line) gxFxLineStage(s_fxLineUse);
		gxDrawQuad(fx && effTex ? effTex : baseTex, 0, 0, (f32)w, (f32)h, 0, 0, s1, t1);
		if (fx && line) gxFxLineStage(-1);
	});
}

// The faded TLUT of a sprite (BLDCNT OBJ 1st target, effect 2/3) into kObjTlutSlot: the plain TLUT's
// entries through gxTexel's fade (entry 0 transparent), so the sprite's CI4/CI8 texture draws faded.
// Keyed by (4bpp palette / 8bpp, effect, EVY): sprites sharing a palette share it.
static void gxObjFxTlutLoad(const GxObjTexSlot &slot, const GxTexelEffectParams &fx)
{
	const int base = slot.colorMode ? 0 : slot.palNum * 16, n = slot.colorMode ? 256 : 16;
	gxFxTlutLoad(gxEffectKey(0x20 + (slot.colorMode ? 16 : slot.palNum), 0, fx), [&](u16 *t) {
		for (int e = 0; e < n; ++e)
			t[e] = gxTexel(gxObjPalColor(base + e), e != 0, fx);
	}, kObjTlutSlot, n);
}

// OBJ layer for one priority tier of one band. Sprites never draw an alpha effect: an OBJ alpha
// 1st target (BLDCNT's OBJ bit, or a semi-transparent sprite, which forces alpha) always fails the
// single pass's precondition, so such frames compose (gxComputeBandBlendPlan). Brighten/darken of
// an OBJ 1st target draws the top pass's effect-bit pixels through a faded TLUT (gxObjFxTlutLoad),
// except a semi-transparent sprite on a composing semiBlend band: it draws plain, and gxComposeAlpha
// blends it where a 2nd target lies under it and fades it elsewhere (composePixel blends a semi OBJ
// over a 2nd target unfaded).
static void gxDrawObjLayerWindowed(int prio, int y0, int y1, const GxBandBlendPlan &bp)
{
	const GxTexelEffectParams fx = s_pass == kPassTop ? gxObjBandFx(bp) : kTexelEffectNone;
	// Highest OAM index first: within a priority tier the lowest index is in front (renderObjLine
	// keeps the first opaque sprite unless a later one has a strictly better priority).
	for (int i = s_objDrawCount - 1; i >= 0; --i) {
		const GxObjDraw &d = s_objDraws[i];
		if (d.priority != prio) continue;
		if (d.y >= y1 || d.y + d.boxH <= y0) continue;

		GxObjTexSlot &slot = s_objTex[d.oamIndex];
		s_passObjSemi = d.semiTransparent;
#ifndef GBA_MUTATE_OBJFADE   // mutation: sprites never fade (objfade must then differ)
		const bool fade = fx.mode != GXTEXEFFECT_NONE && !(d.semiTransparent && bp.semiBlend && s_cmp);
#else
		const bool fade = false;
#endif
		gxForWindowSel(4, fade, [&](bool on) {
			// reload the shared OBJ TLUT slot from this sprite's own tlutData immediately before
			// binding its texture -- every persistent-cache OBJ draw does this (not just on a
			// rebake), since another sprite's draw in between may have overwritten kObjTlutSlot's
			// TMEM contents with a different sprite's palette. See GxObjTexSlot's comment.
			if (fade && on)
				gxObjFxTlutLoad(slot, fx);
			else
				gxLoadTlut(&slot.tlutObj, kObjTlutSlot);
			if (s_objMosOn[d.oamIndex]) {   // the mosaic sprite as drawn on screen, 1:1 (gxBuildObjMosaicTex)
				const GxObjMosTex &m = s_objMos[d.oamIndex];
				gxDrawQuad(const_cast<GXTexObj *>(&m.texObj), m.x0, m.y0, m.x0 + m.w, m.y0 + m.h, 0, 0, (f32)m.w / m.tw, (f32)m.h / m.th);
			} else {
				gxDrawOneObj(d, &slot.texObj, (f32)slot.bufW, (f32)slot.bufH);
			}
		});
	}
	// Pixels lifted into this tier: over all its sprites (none of them won there, see gxObjLiftPlan).
	for (int i = 0; i < s_objLiftCount; ++i) {
		GxObjLift &m = s_objLift[i];
		if (m.prio != prio || m.y0 >= y1 || m.y0 + m.h <= y0) continue;
		GxObjTexSlot &slot = s_objTex[m.oamIndex];
		s_passObjSemi = m.semi;
#ifndef GBA_MUTATE_OBJFADE
		const bool fade = fx.mode != GXTEXEFFECT_NONE && !(m.semi && bp.semiBlend && s_cmp);
#else
		const bool fade = false;
#endif
		gxForWindowSel(4, fade, [&](bool on) {
			if (fade && on)
				gxObjFxTlutLoad(slot, fx);
			else
				gxLoadTlut(&slot.tlutObj, kObjTlutSlot);
			gxDrawQuad(&m.texObj, m.x0, m.y0, m.x0 + m.w, m.y0 + m.h, 0, 0, (f32)m.w / m.tw, (f32)m.h / m.th);
		});
	}
}

static bool gxComposeAlloc()
{
	if (s_cmpUnderMask)
		return true;
	s_cmpSz16 = GX_GetTexBufferSize(GBA_SCREEN_W, GBA_SCREEN_H, GX_TF_RGB5A3, GX_FALSE, 0);
	s_cmpSz8 = GX_GetTexBufferSize(GBA_SCREEN_W, GBA_SCREEN_H, GX_TF_I8, GX_FALSE, 0);
	if (!s_cmpUnder) s_cmpUnder = memalign(32, s_cmpSz16);
	if (!s_cmpTopZ) s_cmpTopZ = memalign(32, s_cmpSz8);
	if (s_cmpUnder && s_cmpTopZ) s_cmpUnderMask = memalign(32, s_cmpSz8);
	return s_cmpUnderMask != nullptr;
}

// gba_ppu.cpp's blendAlpha (GBATEK "I = MIN(31, I1st*EVA + I2nd*EVB)"), duplicated like the other
// CPU-reference helpers above.
static inline u16 gxBlendAlpha(u16 c1, u16 c2, int eva, int evb)
{
	int r = ((c1 & 0x1F) * eva + (c2 & 0x1F) * evb) / 16; if (r > 31) r = 31;
	int g = (((c1 >> 5) & 0x1F) * eva + ((c2 >> 5) & 0x1F) * evb) / 16; if (g > 31) g = 31;
	int b = (((c1 >> 10) & 0x1F) * eva + ((c2 >> 10) & 0x1F) * evb) / 16; if (b > 31) b = 31;
	return (u16)((b << 10) | (g << 5) | r);
}

static void gxBmpWarpCheck(bool tiled, int bandCount, const int *y0s, const int *y1s)
{
	s_bmpWarp = false;
	for (int b = 0; b < bandCount && !tiled && !s_bmpWarp; ++b)
		for (int y = y0s[b]; y < y1s[b] && ((s_bandRegs[b].dispcnt >> 10) & 1); ++y) {
			const GxGbaAffLine &a = g_gbaAffLines[y];
			if (a.x[0] != 0 || a.y[0] != y * 256 || a.pa[0] != 256 || a.pc[0] != 0) { s_bmpWarp = true; break; }
		}
}

// Mosaic (see gxBuildMosaicTex): returns the BGs that draw from their per-line mosaic texture
// (text, affine and bitmap BGs), or -1 to bail (no memory). Every draw band is checked, also in the
// bitmap modes. Fills s_lineMosaic, s_bandBmpFx (modes 3/5 effect texture) and the OBJ mosaic plan
// (gxObjMosaicPlan) for frames where some band has an OBJ mosaic size.
// Kept out of line: inlined into gxGbaRenderFrame it cost Minish ~0.3 ms/frame (Dolphin) in codegen.
static int __attribute__((noinline)) gxMosaicPlan(int mode, bool tiled, int bandCount, const int *y0s, const int *y1s,
                                                  const GxBandBlendPlan *blendPlan)
{
	int bgs = 0;
	bool objMos = false;
	s_bmpMosFxAny = false;
	memset(s_objMosOn, 0, sizeof(s_objMosOn));
	for (int b = 0; b < bandCount; ++b) {
		const GxGbaBandRegs &r = s_bandRegs[b];
		for (int y = y0s[b]; y < y1s[b]; ++y)
			s_lineMosaic[y] = r.mosaic;
		if (r.mosaic & 0xFF00) objMos = true;
		if (!(r.mosaic & 0xFF) && !s_bmpWarp) continue;
		for (int bg = 0; bg < 4; ++bg) {
			if (!((r.dispcnt >> (8 + bg)) & 1) || !gxBandBgMosaic(r, bg)) continue;
			if (!tiled && bg != 2) continue;
			if (mode == 1 && bg == 3) continue;
			if (mode == 2 && (bg == 0 || bg == 1)) continue;
			const GxTexelEffectParams fx = gxResolveLayerEffect(bg, blendPlan[b]);
			if (fx.mode == GXTEXEFFECT_ALPHA)
				return -1;   // not reached: such a band composes (gxGbaRenderFrame)
			const bool wide = !tiled && mode != 4, fx16 = wide && fx.mode != GXTEXEFFECT_NONE;
			if (!gxMosaicAlloc(bg, wide, fx16))
				return -1;
			if (fx16) {
				s_bandBmpFx[b] = fx;
				s_bmpMosFxAny = true;
			} else if (wide) {
				s_bandBmpFx[b] = kTexelEffectNone;
			}
			bgs |= 1 << bg;
		}
	}
	if (objMos && !gxObjMosaicPlan())
		return -1;
	return bgs;
}

// CPU half of the compose: s_copyBackBuf holds the top pass. In every effect-1 band, a pixel whose top
// code (Z8 copy, see gxCmpCode) is a BLDCNT 1st target with the window effect bit set, over a 2nd
// target (the under mask), becomes the GBATEK blend of top and under (composePixel's effect-1 branch);
// in every band, so does a semi-transparent sprite over a 2nd target, effect bit or not (the top pass
// draws sprites plain and the under pass draws no effect, so neither colour is faded, as composePixel);
// one not over a 2nd target is faded here in a brighten/darken band with BLDCNT's OBJ bit and the
// effect bit (the top pass draws it plain there, see gxDrawObjLayerWindowed). A backdrop top never blends (nothing lies under it; the
// under copies are not drawn there). The blended pixels are written back into s_copyBackBuf (opaque,
// so the lazy readback gets them back exactly), which the direct present shows. Reads the copies in their tiled layouts (RGB5A3 4x4, Z8/R8 8x4).
// Rows above yMin are CPU output (gbaPpuLazyCpuRows) and are left alone.
static void gxComposeAlpha(const GxBandBlendPlan *bp, int bands, const int *y0s, const int *y1s, int yMin)
{
	u16 *top = (u16 *)s_copyBackBuf;
	const u16 *under = (const u16 *)s_cmpUnder;
	const u8 *mz = (const u8 *)s_cmpTopZ, *mb = (const u8 *)s_cmpUnderMask;
	for (int b = 0; b < bands; ++b) {
		if (bp[b].effect != 1 && !bp[b].semiBlend)
			continue;
		// blends[code]: the top code is a 1st target with the effect bit (effect-1 bands), or a
		// semi-transparent sprite, effect bit or not (codes 0-23, see gxCmpCode)
		bool blends[24];
		for (int c = 0; c < 24; ++c) {
			const int slot = c >> 2, bit = slot == 5 ? 4 : slot;
			blends[c] = (slot == 5 && (c & 1)) || (bp[b].effect == 1 && slot != 4 && (c & 2) && ((bp[b].target1 >> bit) & 1));
		}
#ifdef GBA_MUTATE_CMPSEMI   // mutation: semi-transparent sprites don't force alpha (alpha2 must then differ)
		for (int c = kCmpObjCode0; c < 24; ++c) blends[c] = (c & 2) && ((bp[b].target1 >> 4) & 1);
#endif
		// fades[code]: a semi-transparent sprite with the effect bit not over a 2nd target, in a
		// brighten/darken band with BLDCNT's OBJ 1st-target bit (drawn plain, see gxDrawObjLayerWindowed)
		bool fades[24];
		const bool objFade = bp[b].effect >= 2 && ((bp[b].target1 >> 4) & 1) && bp[b].evy > 0;
		for (int c = 0; c < 24; ++c)
			fades[c] = objFade && c >= kCmpObjCode0 && (c & 3) == 3;
#ifdef GBA_MUTATE_OBJFADE
		for (int c = 0; c < 24; ++c) fades[c] = false;
#endif
		const int eva = bp[b].eva, evb = bp[b].evb, evy = bp[b].evy;
		const bool toWhite = bp[b].effect == 2;
		for (int y = y0s[b] > yMin ? y0s[b] : yMin; y < y1s[b]; ++y) {
			const u8 *mzRow = mz + (y >> 2) * (GBA_SCREEN_W / 8) * 32 + (y & 3) * 8;
			const u8 *mbRow = mb + (y >> 2) * (GBA_SCREEN_W / 8) * 32 + (y & 3) * 8;
			const int row16 = (y >> 2) * (GBA_SCREEN_W / 4) * 16 + (y & 3) * 4;
			for (int x = 0; x < GBA_SCREEN_W; ++x) {
				const int i8 = (x >> 3) * 32 + (x & 7);
				const int code = mzRow[i8] >> 2;
				if (code >= 24)
					continue;
				const bool blend = (mbRow[i8] & 0x80) && blends[code];
				if (!blend && !fades[code])
					continue;
				const int i16 = row16 + (x >> 2) * 16 + (x & 3);
				const u16 t = gxRgb5a3ToGbaBgr555(top[i16]);
				const u16 c = blend ? gxBlendAlpha(t, gxRgb5a3ToGbaBgr555(under[i16]), eva, evb) : gxBlendFade(t, evy, toWhite);
				top[i16] = gxOpaqueTexel(c);
			}
		}
	}
	DCFlushRange(s_copyBackBuf, s_cmpSz16);
}

// GBA_screen rows [cpuRows, 160) from the unswizzled copy. Two opaque texels per 32-bit word (the
// normal case, see gxRgb5a3ToGbaBgr555: only the R/B fields swap); anything else per texel. Kept out
// of line with its own word loop: inlined into gxGbaRenderFrame, the per-texel loop's codegen swung
// by ~0.6 ms/frame (Dolphin, Minish) with unrelated edits to that function.
static void __attribute__((noinline)) gxCopyBackToScreen(int cpuRows)
{
	const int i0 = cpuRows * GBA_SCREEN_W, n = GBA_SCREEN_W * GBA_SCREEN_H;
	if ((((uintptr_t)GBA_screen | (uintptr_t)s_copyBackLinear) & 3) == 0) {   // i0 is even (240 per row)
		const u32 *src = (const u32 *)(s_copyBackLinear + i0);
		u32 *dst = (u32 *)(GBA_screen + i0);
		for (int k = 0; k < (n - i0) / 2; ++k) {
			const u32 v = src[k];
			if ((v & 0x80008000u) == 0x80008000u)
				dst[k] = ((v & 0x001F001Fu) << 10) | (v & 0x03E003E0u) | ((v >> 10) & 0x001F001Fu);
			else
				dst[k] = ((u32)gxRgb5a3ToGbaBgr555((u16)(v >> 16)) << 16) | gxRgb5a3ToGbaBgr555((u16)v);   // big-endian: high half = lower index
		}
		return;
	}
	for (int i = i0; i < n; ++i)
		GBA_screen[i] = gxRgb5a3ToGbaBgr555(s_copyBackLinear[i]);
}

void gxGbaReadbackScreen()
{
	if (!g_gbaScreenPending)
		return;
	g_gbaScreenPending = false;
	gxCopyBackWait();
	GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
	gxUnswizzle16bpp((const u16 *)s_copyBackBuf, s_copyBackLinear, blk.texelsWide, blk.texelsTall, GBA_SCREEN_W, GBA_SCREEN_H);
	gxCopyBackToScreen(s_pendingCpuRows);
}

bool gxGbaRenderReady()
{
#if defined(GBA_FORCE_CPU) && !defined(DSLZ_FORCE_LAZY)
	return false;
#else
	return s_initDone && vidmutex != LWP_MUTEX_NULL;
#endif
}

#ifdef GBA_GX_STATS
#include "../harness/harness_profile.h"
// -DGBA_GX_STATS: per-frame outcome counters (bail reason / handled / composed), emitted every 60 frames
static u32 s_gbaStBail[16], s_gbaStFrames;
static const char *const kGbaStName[16] = { "sw", "lazy", "objwin", "mosaic", "mode", "affsz", "alpha", "handled", "fblank", "init", "alpha2l", "composed", "bandovf", "fxmem", "objlift", "bgcfg" };
static bool gxGbaStat(int k, bool r)
{
	++s_gbaStBail[k];
	if ((++s_gbaStFrames % 60) == 0) {
		char buf[256]; int n = 0;
		for (int i = 0; i < 16; ++i) n += snprintf(buf + n, sizeof(buf) - n, " %s=%u", kGbaStName[i], (unsigned)s_gbaStBail[i]);
		harness_profile_emitf("gbagx n=%u%s a1p=%u bld=%04x alpha=%04x act=%03x dc=%04x objs=%d bgbake=%u affbake=%u bgpatch=%u bgtlut=%u fxline=%u fxbake=%u fxdrain=%u fxtlut=%u liftcand=%u liftscan=%u lifted=%u", (unsigned)s_gbaStFrames, buf, (unsigned)s_gbaStA1p,
		                      (unsigned)g_gbaStLastBld[0], (unsigned)g_gbaStLastBld[1], (unsigned)g_gbaStLastBld[2], (unsigned)g_gbaStLastBld[3], s_objDrawCount,
		                      (unsigned)s_gbaStBgBake, (unsigned)s_gbaStAffBake, (unsigned)s_gbaStBgPatch, (unsigned)s_gbaStBgTlut, (unsigned)s_gbaStFxLine,
		                      (unsigned)s_gbaStFxBake, (unsigned)s_gbaStFxDrain, (unsigned)s_gbaStFxTlut,
		                      (unsigned)s_gbaStLiftCand, (unsigned)s_gbaStLiftScan, (unsigned)s_gbaStLifted);
	}
	return r;
}
#define GBA_ST(k, r) return gxGbaStat(k, r)
#else
#define GBA_ST(k, r) return r
#endif

// Splits register bands [rs[i], re[i]) into the draw bands s_bandRegs / outS / outE at every line whose
// blend registers (the bits the CPU reads) differ from the line above. At most one band per line.
static int gxSplitBlendRuns(int regBands, const int *rs, const int *re, int *outS, int *outE)
{
	int n = 0;
	for (int b = 0; b < regBands; ++b) {
		const GxGbaBandRegs &src = g_gbaBandRegs[b];
		for (int y = rs[b]; y < re[b] && n < GX_GBA_LINES;) {
			const GxGbaBlendLine &bl = g_gbaBlendLines[y];
			int e = y + 1;
#ifndef GBA_MUTATE_BLDLINE   // mutation: one blend per register band, from its first line (blendhdma must then differ)
			for (; e < re[b]; ++e) {
				const GxGbaBlendLine &o = g_gbaBlendLines[e];
				if (((o.bldcnt ^ bl.bldcnt) & 0x3FFF) | ((o.bldalpha ^ bl.bldalpha) & 0x1F1F) | ((o.bldy ^ bl.bldy) & 0x1F))
					break;
			}
#else
			e = re[b];
#endif
			GxGbaBandRegs &r = s_bandRegs[n];
			r = src;
			r.bldcnt = bl.bldcnt; r.bldalpha = bl.bldalpha; r.bldy = bl.bldy;
			outS[n] = y; outE[n++] = e;
			y = e;
		}
	}
	return n;
}

// Plane slots: each BG the frame's draw bands enable is baked once per distinct BGxCNT config
// (gxPlaneCfg) those bands draw it with -- a BG enabled only above or below a split, or whose char/map
// base, colour mode, size or wrap changes between bands, draws its own band's config, as the CPU reads
// BGxCNT per line. At most two configs per BG (slot 0 s_bgPlane[bg] / s_affBgPlane[bg - 2], slot 1 at
// +4 / +2); a config already held by a slot's valid plane keeps that slot, so a frame-to-frame
// repeating split re-bakes nothing. Fills s_bandPlane and the per-slot BGxCNT to bake (cnt[slot][bg],
// 0 if unused). False (the frame bails `bgcfg`) for a third config or no memory for a slot-1 plane.
static bool gxAssignPlanes(int mode, int bandCount, u16 cnt[2][4], bool used[2][4])
{
	for (int bg = 0; bg < 4; ++bg) {
		used[0][bg] = used[1][bg] = false;
		if ((mode == 1 && bg == 3) || (mode == 2 && bg < 2)) continue;
		const bool affine = (mode == 2) ? bg >= 2 : (mode == 1 && bg == 2);
		u16 cfg[2], full[2];
		int n = 0;
		for (int b = 0; b < bandCount; ++b) {
			const GxGbaBandRegs &r = s_bandRegs[b];
#ifdef GBA_MUTATE_BGPLANE   // mutation: one plane per BG from the frame-end BGxCNT, gated by the frame-end DISPCNT (HEAD)
			const u16 dc = T1ReadWord(MMU.GBA_IOREG, IO_DISPCNT), c = T1ReadWord(MMU.GBA_IOREG, IO_BG0CNT + bg * 2);
			if (!((dc >> (8 + bg)) & 1) || !((r.dispcnt >> (8 + bg)) & 1)) { s_bandPlane[b][bg] = 0; continue; }
#else
			const u16 c = r.bgcnt[bg];
			if (!((r.dispcnt >> (8 + bg)) & 1)) { s_bandPlane[b][bg] = 0; continue; }
#endif
			const u16 k = gxPlaneCfg(affine, c);
			int i = 0;
			while (i < n && cfg[i] != k) ++i;
			if (i == n) {
				if (n == 2) return false;
				cfg[n] = k; full[n++] = c;
			}
			s_bandPlane[b][bg] = (u8)i;   // config index, mapped to a slot below
		}
		if (n == 0) continue;
		auto holds = [&](int slot, u16 k) {
			if (affine) { const GxAffineBgPlaneCache &pc = s_affBgPlane[bg - 2 + 2 * slot]; return pc.valid && pc.cfgKey == k; }
			const GxBgPlaneCache &pc = s_bgPlane[bg + 4 * slot]; return pc.valid && pc.cfgKey == k;
		};
		// config i goes to slot i ^ swap
		const int swap = (n == 2) ? (holds(0, cfg[1]) || holds(1, cfg[0])) : (holds(1, cfg[0]) && !holds(0, cfg[0]));
		for (int i = 0; i < n; ++i) {
			used[i ^ swap][bg] = true;
			cnt[i ^ swap][bg] = full[i];
		}
		for (int b = 0; b < bandCount; ++b)
			s_bandPlane[b][bg] ^= (u8)swap;
		if (used[1][bg] && !affine && !s_bgPlane[bg + 4].texData) {
			s_bgPlane[bg + 4].texData = memalign(32, (u32)kBgPlaneMaxPx * kBgPlaneMaxPx);   // CI8
			if (!s_bgPlane[bg + 4].texData) return false;
		}
	}
	return true;
}

// Draw runs of one pass: adjacent bands whose draws in that pass are the same (layer registers and
// planes, and the blend-plan fields the pass reads: the top pass's per-layer effects, the under-mask
// pass's 2nd targets, nothing for the under pass) are drawn once over their joined lines. Exact: the
// same quads, textures, TLUTs and Z codes under a taller scissor; scroll, affine, window and mosaic
// rows come from the per-line tables whatever the split. In the top pass a layer's brighten/darken
// may also differ: a CI8 layer then draws through its line lookup and the backdrop through its line
// texture (gxFxLineBuild), and sprites draw per sub-run of equal fade (gxDrawObjRunLines), so a
// per-line BLDY / BLDCNT ramp no longer costs a draw set per line (blendhdma: 160 bands, 1-2 runs).
static int s_runBand[GX_GBA_LINES], s_runY0[GX_GBA_LINES], s_runY1[GX_GBA_LINES];

static bool gxBandDrawsEqual(int pass, int mode, int a, int b, const GxBandBlendPlan *bp)
{
	const GxGbaBandRegs &ra = s_bandRegs[a], &rb = s_bandRegs[b];
	if (ra.dispcnt != rb.dispcnt || ra.mosaic != rb.mosaic || memcmp(ra.bgcnt, rb.bgcnt, sizeof(ra.bgcnt)))
		return false;
	if (mode < 3 && memcmp(s_bandPlane[a], s_bandPlane[b], sizeof(s_bandPlane[a])))
		return false;
#ifdef GBA_MUTATE_BANDRUNS   // mutation: runs ignore the blend plan (blendhdma must then differ)
	return true;
#endif
	const GxBandBlendPlan &pa = bp[a], &pb = bp[b];
	if (pass == kPassUnder)
		return true;
	if (pass == kPassUnderMask)
		return pa.target2 == pb.target2;
	const u16 *fa = s_bandFx[a], *fb = s_bandFx[b];
	for (int bit = 0; bit < 4; ++bit)   // sprites: sub-runs (gxDrawObjRunLines)
		if (fa[bit] != fb[bit] && gxFxLineLayerDrawn(bit, mode, ra.dispcnt) && !gxFxLineOk(bit, mode, fa[bit], fb[bit]))
			return false;
	return fa[5] == fb[5] || gxFxLineOk(5, mode, fa[5], fb[5]);
}

static int gxDrawRuns(int pass, int mode, int bandCount, const int *y0s, const int *y1s, const GxBandBlendPlan *bp)
{
	int n = 0;
	for (int b = 0; b < bandCount; ++b) {
		if (n > 0 && s_runY1[n - 1] == y0s[b] && gxBandDrawsEqual(pass, mode, s_runBand[n - 1], b, bp)) {
			s_runY1[n - 1] = y1s[b];
			continue;
		}
		s_runBand[n] = b; s_runY0[n] = y0s[b]; s_runY1[n] = y1s[b];
		++n;
	}
	return n;
}

static u8 s_bandFxBuf[GX_GBA_LINES][4];   // gxFxLineBuild: the TLUT pool buffer of each lookup layer per band


// In the bake block (no draw queued yet this frame): the top pass's runs, s_runLine per run, and the
// line texture rows of every layer whose effect varies over a run (see gxFxLineStage). Returns the
// run count (s_runBand / s_runY0 / s_runY1 hold the top pass's runs).
static int __attribute__((noinline)) gxFxLineBuild(int mode, int bandCount, const int *y0s, const int *y1s, const GxBandBlendPlan *bp)
{
	const int runCount = gxDrawRuns(kPassTop, mode, bandCount, y0s, y1s, bp);
	int lo[5], hi[5];
	for (int l = 0; l < 5; ++l) { lo[l] = GBA_SCREEN_H; hi[l] = -1; }
	bool any = false;
	for (int run = 0; run < runCount; ++run) {
		const int b0 = s_runBand[run], b1 = run + 1 < runCount ? s_runBand[run + 1] : bandCount;
		const u16 dc = s_bandRegs[b0].dispcnt;
		int mask = 0;
		for (int b = b0 + 1; b < b1; ++b) {
			const u16 *fa = s_bandFx[b0], *fb = s_bandFx[b];
			for (int bit = 0; bit < 4; ++bit)
				if (fa[bit] != fb[bit] && gxFxLineLayerDrawn(bit, mode, dc) && gxFxLineOk(bit, mode, fa[bit], fb[bit]))
					mask |= 1 << bit;
			if (fa[4] != fb[4])
				mask |= 0x10;
			if (fa[5] != fb[5] && gxFxLineOk(5, mode, fa[5], fb[5]))
				mask |= 0x20;
		}
		s_runLine[run] = (u8)mask;
#ifdef GBA_GX_STATS
		for (int l = 0; l < 6; ++l) s_gbaStFxLine += (mask >> l) & (l != 4);
#endif
		if (!(mask & 0x2F))
			continue;
		any = true;
		// each band's TLUT buffer per lookup layer; a layer whose buffers equal a lower layer's on every
		// band of the run draws through that layer's texture (same rows), so its rows are not written
		for (int b = b0; b < b1; ++b) {
#ifndef GBA_MUTATE_FXLINE   // mutation: every row of a run takes its first band's effect (blendhdma must then differ)
			const GxBandBlendPlan &p = bp[b];
#else
			const GxBandBlendPlan &p = bp[b0];
#endif
			for (int bit = 0; bit < 4; ++bit) {
				if (!((mask >> bit) & 1)) continue;
				int rule = 2;   // the effect TLUT's opacity rule (gxFxTlutForRule)
				if (mode < 3) {
					const int slot = s_bandPlane[b][bit];
					rule = ((mode == 2 && bit >= 2) || (mode == 1 && bit == 2)) ? 1 : s_bgPlane[bit + 4 * slot].cfgColorMode ? 1 : 0;
				}
				const GxTexelEffectParams fx = gxResolveLayerEffect(bit, p);
				const int buf = gxFxTlutFind(gxEffectKey(0x10 + rule, 0, fx), [&](u16 *t) { gxFxRuleBuild(t, rule, fx); }, 256);
				s_fxTlutStamp[buf] = s_fxTlutEpoch;   // in use: no later find of this frame may rebuild it before its rows are copied
				s_bandFxBuf[b][bit] = (u8)buf;
			}
		}
		int texOf = 0;
		for (int bit = 0; bit < 4; ++bit) {
			if (!((mask >> bit) & 1)) continue;
			int t = 0;
			for (; t < bit; ++t) {
				if (!((mask >> t) & 1) || ((texOf >> (2 * t)) & 3) != t) continue;
				int b = b0;
				while (b < b1 && s_bandFxBuf[b][t] == s_bandFxBuf[b][bit]) ++b;
				if (b == b1) break;
			}
			texOf |= t << (2 * bit);
			if (t != bit) continue;
			for (int b = b0; b < b1; ++b)
				for (int y = y0s[b]; y < y1s[b]; ++y)
					if (gxFxLineRow(bit, y, s_bandFxBuf[b][bit])) {
						if (y < lo[bit]) lo[bit] = y;
						hi[bit] = y;
					}
		}
		s_runLineTex[run] = (u8)texOf;
		for (int b = b0; b < b1; ++b) {
#ifndef GBA_MUTATE_FXLINE
			const GxBandBlendPlan &p = bp[b];
#else
			const GxBandBlendPlan &p = bp[b0];
#endif
			if (mask & 0x20) {
				const GxTexelEffectParams fx = gxBackdropEffect(p);
				const u16 v = fx.mode == GXTEXEFFECT_NONE ? kTransparentTexel : gxTexel(gxBgPalColor(0), true, fx);
				for (int y = y0s[b]; y < y1s[b]; ++y) {
					u16 *d = s_fxLineTex[4] + (y >> 2) * (kFxLineBdW * 4) + (y & 3) * 4;
					d[0] = d[1] = d[2] = d[3] = v;
				}
				if (y0s[b] < lo[4]) lo[4] = y0s[b];
				hi[4] = y1s[b] - 1;
			}
		}
	}
	for (int l = 0; l < 5; ++l) {
		if (hi[l] < 0) continue;
		const int w = l < 4 ? kFxLineW : kFxLineBdW;
		DCFlushRange(s_fxLineTex[l] + (lo[l] >> 2) * w * 4, (u32)((hi[l] >> 2) - (lo[l] >> 2) + 1) * w * 4 * sizeof(u16));
	}
	if (any)
		gxFxLineFrameState();
	return runCount;
}

// Sprites of tier `prio` over top-pass run [b0, b1) (lines [y0, y1)) whose bands' sprite fades differ:
// one gxDrawObjLayerWindowed per sub-run of bands with the same fade, scissored to it.
static void gxDrawObjRunLines(int prio, int b0, int b1, const int *y0s, const int *y1s, const GxBandBlendPlan *bp, int y0, int y1)
{
	for (int b = b0; b < b1;) {
		int e = b + 1;
		while (e < b1 && s_bandFx[e][4] == s_bandFx[b][4]) ++e;
		GX_SetScissor(0, y0s[b], GBA_SCREEN_W, y1s[e - 1] - y0s[b]);
		gxDrawObjLayerWindowed(prio, y0s[b], y1s[e - 1], bp[b]);
		b = e;
	}
	GX_SetScissor(0, y0, GBA_SCREEN_W, y1 - y0);
}

bool gxGbaRenderFrame()
{
	// See s_lastFrameNative's comment: reset unconditionally here, only
	// set true right before the real draw path's final `return true` below,
	// so every bail (including the forced-blank early return, which never
	// touches s_copyBackBuf) leaves it correctly false.
	s_lastFrameNative = false;
	// The previous GX frame's GPU work must be done before any texture below is rewritten.
	gxCopyBackWait();
	// s_copyBackBuf is about to be redrawn. Every path below leaves GBA_screen whole for this frame
	// (CPU lines resolve the previous frame first, see gbaPpuResolveScreen), so the previous one is dropped.
	g_gbaScreenPending = false;

	if (!s_initDone)
		GBA_ST(9, false);

	// Queue item 21: must precede every bail / early return below, since the
	// dirty bitmaps are cleared next frame whether or not this one rendered.
	gxInvalidateStaleCaches();
	// Item 13j: the dirty bitmaps are cleared here, once this frame has consumed them (they used to
	// be cleared by gbaPpuBeginFrame(); this call now runs at the end of the VISIBLE lines, so the
	// VBlank period's writes must survive into the next frame's trace).
	struct DirtyClear {
		~DirtyClear() { g_gbaFramePlan.vram.clear(); g_gbaFramePlan.palette.clear(); g_gbaFramePlan.oam.clear(); }
	} dirtyClear;

#ifdef GBA_FORCE_CPU
	return false;   // test hook: the CPU compositor renders every frame (reference build)
#endif
	// docs/ARCHITECTURE.md "three runtime-switchable render modes": Software mode
	// bails before any GX work, uniformly, same effect as GBA_FORCE_CPU above but
	// selectable at runtime. Must precede everything below -- no GX state may be touched.
	if (gxRenderModeIsSoftware())
		GBA_ST(0, false);
	// Queue item 13j: an exactness bail latched by gba_ppu.cpp's per-line hook (out-of-scope state
	// seen mid-frame).
	if (gbaPpuLazyForceBail())
		GBA_ST(1, false);
	// A VRAM / palette / OAM write landed after line cpuRows-1 had passed: rows [0, cpuRows) were
	// rendered by the CPU with the pre-write data and stay; GX (frame-final data) draws the rest.
	// Splits that leave GX only a thin strip bail instead (the CPU is nearly done with the frame).
	const int cpuRows = gbaPpuLazyCpuRows();
	if (cpuRows > GBA_SCREEN_H - 32)
		GBA_ST(1, false);

	// WIN0/WIN1/OBJ window (gxWinPrepare) and BLDCNT/BLDALPHA/BLDY are implemented natively below
	// (gxDraw*LayerWindowed / gxResolveLayerEffect), so neither GXHOT_OBJWIN nor GXHOT_BLEND forces
	// a bail here; the per-band alpha-blend precondition check below decides blend per frame, and
	// mosaic is checked per band (gxMosaicPlan).

	u16 dispcnt = T1ReadWord(MMU.GBA_IOREG, IO_DISPCNT);
	int mode = dispcnt & 7;
	if (mode > 5)
		GBA_ST(4, false); // prohibited DISPCNT mode value; shouldn't occur on real ROMs

	if ((dispcnt >> 7) & 1) { // forced blank: no GX needed at all
		for (int i = 0; i < GBA_SCREEN_W * GBA_SCREEN_H; ++i)
			GBA_screen[i] = 0x7FFF;
		GBA_ST(8, true);
	}

	if (!gxCollectVisibleObj(dispcnt))
		return false;

	bool tiled = (mode == 0 || mode == 1 || mode == 2);

	// More layout-register changes than the band list holds (per-line scroll by HBlank DMA, ...):
	// the bands no longer describe the frame.
	if (g_gbaFramePlan.bands.overflowed())
		GBA_ST(12, false);
	// Windows (per line, see gxWinPrepare)
	if (!gxWinPrepare())
		GBA_ST(9, false);

	// Draw bands: the register bands (bitmap modes too: BG2 enable / BG2CNT priority per band) split
	// into blend runs.
	static int outStarts[GX_GBA_LINES], outEnds[GX_GBA_LINES];
	int bandCount;
	{
		int rs[GxBandTracker::kMaxBands], re[GxBandTracker::kMaxBands];
		const int regBands = g_gbaFramePlan.bands.finalize(GBA_SCREEN_H, rs, re);
		bandCount = gxSplitBlendRuns(regBands, rs, re, outStarts, outEnds);
	}

	// Blend precondition (see gx_gba_render.h's "Blend" section /
	// gxComputeBandBlendPlan): computed for every band up front, before
	// any GX drawing happens, so an unsatisfiable band bails the *whole*
	// frame to the CPU compositor cleanly -- nothing has been copied back
	// into GBA_screen yet at this point (that only happens at the very
	// end of this function), so an early return here is always safe,
	// never a partially-drawn frame.
	gxBmpWarpCheck(tiled, bandCount, outStarts, outEnds);
	static GxBandBlendPlan blendPlan[GX_GBA_LINES];
	bool compose = false;
	const int blendBandCount = bandCount;
	for (int b = 0; b < blendBandCount; ++b) {
		const GxGbaBandRegs &r = s_bandRegs[b];
		blendPlan[b] = gxComputeBandBlendPlan(mode, dispcnt, r);
		// Task 19: non-wrapping 1024px affine map cannot fit a pow2 bordered
		// texture in GX's 1024 limit -> CPU fallback (see kAffineBgPlaneMaxPx).
		if (mode == 1 || mode == 2) {
			if ((r.dispcnt & (1 << 10)) && gxAffinePlaneUnsupported(r.bgcnt[2])) GBA_ST(5, false);
			if (mode == 2 && (r.dispcnt & (1 << 11)) && gxAffinePlaneUnsupported(r.bgcnt[3])) GBA_ST(5, false);
		}
		// a mosaic BG as the alpha 1st target composes: never the GxFast single pass (inexact) over a mosaic texture
		for (int bg = 0; bg < 4 && blendPlan[b].effect == 1 && blendPlan[b].alphaNativeOk; ++bg)
			if (((blendPlan[b].target1 >> bg) & 1) && gxFxLineLayerDrawn(bg, mode, r.dispcnt) && gxBandBgMosaic(r, bg))
				blendPlan[b].alphaNativeOk = false;
		if (blendPlan[b].effect == 1 && !blendPlan[b].alphaNativeOk)
			compose = true;
		// A semi-transparent sprite alpha-blends with a 2nd target under it in every effect mode
		// (composePixel): an effect 0/2/3 band with such a sprite on its lines composes too.
		GxBandBlendPlan &bp = blendPlan[b];
		if (bp.effect != 1 && ((r.dispcnt >> 12) & 1) && (bp.target2 & bp.activeMask & 0x2F)) {
			for (int i = 0; i < s_objDrawCount && !bp.semiBlend; ++i)
				bp.semiBlend = s_objDraws[i].semiTransparent && s_objDraws[i].y < outEnds[b] && s_objDraws[i].y + s_objDraws[i].boxH > outStarts[b];
#ifndef GBA_MUTATE_SEMIFX   // mutation: semi sprites blend only in alpha bands (HEAD's rule; semiobj must then differ)
			compose |= bp.semiBlend;
#endif
		}
	}
#ifdef GBA_GX_STATS
	bool stA1p = false;
	for (int b = 0; b < blendBandCount && !compose; ++b)
		if (blendPlan[b].effect == 1 && ((blendPlan[b].target1 & blendPlan[b].activeMask) || blendPlan[b].anySemi))
			stA1p = true;
#endif

	// Exact alpha compose (see s_pass): taken when some band's alpha blend fails the single-pass
	// precondition. Every effect==1 band then composes on the CPU (alphaNativeOk forced off, so the
	// top pass draws no SRCALPHA effect anywhere), whatever its 1st-target layers.
	if (compose) {
		// the Z8 code copy decodes an RGB8_Z24 EFB; main.cpp runs RGB565_Z16 with anti-aliasing
		if ((rmode && rmode->aa) || !gxComposeAlloc())
			GBA_ST(6, false);
		for (int b = 0; b < blendBandCount; ++b)
			blendPlan[b].alphaNativeOk = false;
	}

	// Mosaic (see gxMosaicPlan)
	int mosaicBgs = gxMosaicPlan(mode, tiled, bandCount, outStarts, outEnds, blendPlan);
	if (mosaicBgs < 0)
		GBA_ST(3, false);

	if (!gxObjLiftPlan(mode, dispcnt, bandCount))
		GBA_ST(14, false);

	// Tiled BG planes per (BG, BGxCNT config) the bands draw (see gxAssignPlanes)
	u16 planeCnt[2][4];
	bool planeUsed[2][4];
	if (tiled && !gxAssignPlanes(mode, bandCount, planeCnt, planeUsed))
		GBA_ST(15, false);

	// `dirty`: still used below to gate bitmap-mode (DISPCNT mode 3/4/5)
	// baking -- out of this task's scope (this task is
	// backdrop + BG-plane precision specifically; bitmap mode keeps the
	// coarse gate, documented in gx_gba_render.h). Backdrop and the four
	// tiled-mode BG planes below now use their own per-target fine-grained
	// gates instead of this aggregate.
	bool dirty = g_gbaFramePlan.vram.anyDirty() || g_gbaFramePlan.palette.anyDirty();

	// Effect textures: every slot the frame may bake into is allocated now, not under the lock.
	if (!gxEffectReserveFrame(mode, tiled, dispcnt, bandCount, blendPlan, outStarts, outEnds))
		GBA_ST(13, false);
	// Line textures for effects that vary inside a top-pass run (gxFxLineBuild).
	gxBandFxCodes(bandCount, blendPlan);
	gxFxLineReserve(mode, bandCount);

	// ---- GX sequence, under vidmutex (task 12) --------------------------
	// draw_thread (main.cpp) shares this GX FIFO from another LWP thread and
	// only re-loads its position matrix per frame; viewport/scissor/projection/
	// Z-mode/EFB-copy registers are set once by InitVideo(). So this whole
	// sequence (state setup -> draws -> GX_CopyTex -> fence) is held
	// under vidmutex, and GxRestorePresentState() hands the FIFO back in
	// draw_thread's expected state before unlock. vidmutex is NOT recursive
	// (LWP_MutexInit(&m,false)); this function is never called with it held
	// (gbaPpuEndFrame() runs before Draw() takes it, same thread), and every
	// bail `return` in this function is above this lock -- there is no return
	// between here and the unlock at the end.
	if (vidmutex == LWP_MUTEX_NULL)
		return false;
	LWP_MutexLock(vidmutex);

	gxSetup2DState();
	gxEffectFrameBegin();   // the previous frame's GPU work is done (gxCopyBackWait at the top; GX_InvalidateTexAll below)
	if (s_winOn)
		gxWinStageOn();
	GX_SetViewport(0, 0, GBA_SCREEN_W, GBA_SCREEN_H, 0, 1);
	GX_SetScissor(0, 0, GBA_SCREEN_W, GBA_SCREEN_H);
	GX_SetTexCopySrc(0, 0, GBA_SCREEN_W, GBA_SCREEN_H);

	if (gxBackdropNeedsRebake())
		gxBakeBackdrop();

	// Task 4: per-sprite re-bake gate, deliberately
	// NOT gated by the coarse `dirty` aggregate above -- a sprite is
	// (re)baked exactly when gxObjNeedsRebake() says its own dependencies
	// (OAM fields, or the VRAM/palette bytes they point at) actually
	// changed, independent of whether some unrelated VRAM/palette byte
	// changed elsewhere this frame. This also correctly picks up an
	// OAM-only change (e.g. a reassigned tile index with no VRAM/palette
	// write at all this frame) that the old `dirty`-gated loop would have
	// missed entirely.
	for (int i = 0; i < s_objDrawCount; ++i) {
		const GxObjDraw &d = s_objDraws[i];
		if (gxObjNeedsRebake(dispcnt, d))
			gxBakeObjTexture(dispcnt, d);
	}

	bool bmpOn = false;   // some band enables the bitmap (BG2)
	for (int b = 0; b < bandCount && !tiled; ++b)
		bmpOn |= (s_bandRegs[b].dispcnt >> 10) & 1;
	if (tiled) {
		// per-BG-plane re-bake gate, replacing
		// the old `if (dirty) { bake all 4 enabled planes }` block -- each
		// plane is now (re)baked exactly when its own gx{,Affine}BgPlane
		// NeedsRebake() says its tile/map layout changed or its actual
		// dependency bytes (VRAM char/map range, BG palette bank) were
		// written, independent of unrelated VRAM/palette writes elsewhere
		// (e.g. another BG's tiles, or OBJ VRAM/palette) this frame. See
		// the comment block above gxBackdropNeedsRebake() for the exact
		// per-plane dependency-range design.
		// Every plane some band draws, from that band's BGxCNT (gxAssignPlanes).
		for (int bg = 0; bg < 4; ++bg) {
			bool affineCapable = (mode == 2) ? (bg == 2 || bg == 3) : (mode == 1 ? bg == 2 : false);
			for (int k = 0; k < 2; ++k) {
				if (!planeUsed[k][bg]) continue;
				const u16 cnt = planeCnt[k][bg];
				if (affineCapable) {
					if (gxAffineBgPlaneNeedsRebake(bg - 2 + 2 * k, cnt))
						gxBakeAffineBgPlane(bg - 2 + 2 * k, cnt);
					s_affBgPlane[bg - 2 + 2 * k].lastUse = s_planeFrame;
				} else {
					GxBgLayout li = gxBgLayoutFromCnt(cnt);
					if (gxBgPlaneNeedsRebake(bg + 4 * k, li))
						gxBakeBgPlane(bg + 4 * k, cnt);
					s_bgPlane[bg + 4 * k].lastUse = s_planeFrame;
				}
			}
		}
	} else {
		// Item 21: a bitmap layer is only drawn (and baked) while DISPCNT
		// BG2 is enabled on some band (the CPU's sampler gates on bit10 per line).
		// Re-bake when there is no cache for THIS mode/page (a dirty write
		// while another mode / BG2-off dropped it, or a mode/page switch
		// with no VRAM write) or on any dirty write.
		const bool bmpPage = (mode == 3) ? false : (((dispcnt >> 4) & 1) != 0);
		const bool bmpHave = (mode == 4 ? s_bmpValidCI : s_bmpValid) && s_bmpCfgMode == mode && s_bmpCfgPage == bmpPage;
		if (bmpOn && (dirty || !bmpHave))
			gxBakeBitmapMode(mode, dispcnt);
	}

	for (int bg = 0; bg < 4; ++bg) {
		if (!((mosaicBgs >> bg) & 1)) continue;
		if (!tiled)
			gxBuildBitmapMosaicTex(mode, dispcnt, bandCount, outStarts, outEnds);
		else if ((mode == 2 && bg >= 2) || (mode == 1 && bg == 2))
			gxBuildAffineMosaicTex(bg, bandCount, outStarts, outEnds);
		else
			gxBuildMosaicTex(bg, bandCount, outStarts, outEnds);
	}
	gxBuildObjMosaicTex(dispcnt);

	// The top pass's runs and their line textures (rows written before the first draw).
	const int topRuns = gxFxLineBuild(mode, bandCount, outStarts, outEnds, blendPlan);

	// 1:1 copy: the filter in force is the display copy's (GxRestorePresentState), whose
	// vertical deflicker taps would blend each row with its neighbours.
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);

	// One pass normally; the three compose passes (see s_pass) otherwise. Bakes stay above: only the
	// top pass needs an effect texture (the under/mask passes are only read where the band blends
	// alpha, whose layers draw no effect, and an effect bake keeps the base texture's alpha).
	const int passCount = compose ? 3 : 1;
	s_cmp = compose;
	if (compose) {
		GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
		GX_SetZCompLoc(GX_FALSE);
	}
	for (int pass = 0; pass < passCount; ++pass) {
		s_pass = pass;
		s_cmpZLoaded = -1;
		if (pass == kPassUnderMask) {
			GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C0);
			GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
			GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
			GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		}
		GX_SetScissor(0, 0, GBA_SCREEN_W, GBA_SCREEN_H);
		s_passLayer = 5; s_passFx = true; s_passT2 = compose ? blendPlan[0].target2 : 0;
		gxWinTlut(kWinAll);
		gxDrawQuad(&s_backdropTexObj, 0, 0, GBA_SCREEN_W, GBA_SCREEN_H, 0, 0, 1, 1);

		const int runCount = pass == kPassTop ? topRuns : gxDrawRuns(pass, mode, bandCount, outStarts, outEnds, blendPlan);
		if (tiled) {
			for (int run = 0; run < runCount; ++run) {
				const int b = s_runBand[run], y0 = s_runY0[run], y1 = s_runY1[run];
				const GxGbaBandRegs &r = s_bandRegs[b];
				const GxBandBlendPlan &bp = blendPlan[b];
				const int line = pass == kPassTop ? s_runLine[run] : 0, bEnd = run + 1 < runCount ? s_runBand[run + 1] : bandCount;
				s_passT2 = bp.target2; s_passFx = true;
				gxWinBand(y0, y1);
				GX_SetScissor(0, y0, GBA_SCREEN_W, y1 - y0);
				if (pass == kPassUnderMask) {   // the backdrop's 2nd-target bit is per band
					s_passLayer = 5;
					gxWinTlut(kWinAll);
					gxDrawQuad(&s_backdropTexObj, 0, 0, GBA_SCREEN_W, GBA_SCREEN_H, 0, 0, 1, 1);
				}
				if (line & 0x20)
					gxDrawBackdropLine();
				else if (pass == kPassTop)
					gxDrawBackdropEffect(bp);
				for (int prio = 3; prio >= 0; --prio) {
					for (int bg = 3; bg >= 0; --bg) {
						if (!((r.dispcnt >> (8 + bg)) & 1)) continue;
						if (mode == 1 && bg == 3) continue;
						if (mode == 2 && (bg == 0 || bg == 1)) continue;
						if ((r.bgcnt[bg] & 3) != prio) continue;
						bool affineCapable = (mode == 2) ? (bg == 2 || bg == 3) : (mode == 1 ? bg == 2 : false);
						const int slot = s_bandPlane[b][bg];

						GxTexelEffectParams fx = gxResolveLayerEffect(bg, bp);
						GXTexObj *effTex = nullptr;
						const bool mosBg = gxBandBgMosaic(r, bg);   // the effect draws over the mosaic texture's data
#ifdef GBA_MUTATE_MOSFX   // mutation: a mosaic BG draws unfaded (mosfx must then differ)
						if (mosBg) fx = kTexelEffectNone;
						if (!mosBg)
#endif
						if ((line >> bg) & 1) {
							// the effect varies over the run: the plane's indices through the line lookup
							s_fxLineUse = (s_runLineTex[run] >> (2 * bg)) & 3;
							if (mosBg) {
								effTex = gxFxIdxTex(s_mosTex[bg].texData, kMosTexW, kMosTexH, GX_CLAMP);
							} else if (affineCapable) {
								const GxAffineBgPlaneCache &pc = s_affBgPlane[bg - 2 + 2 * slot];
								if (pc.valid) effTex = gxFxIdxTex(pc.texData, pc.bufPx, pc.bufPx, pc.wrap ? GX_REPEAT : GX_CLAMP);
							} else {
								const GxBgPlaneCache &pc = s_bgPlane[bg + 4 * slot];
								if (pc.valid) effTex = gxFxIdxTex(pc.texData, pc.mapWpx, pc.mapHpx, GX_REPEAT);
							}
						} else if (fx.mode != GXTEXEFFECT_NONE && pass == kPassTop) {
							// the band's plane through an effect TLUT (an invalid plane draws nothing)
							if (mosBg) {
								gxFxTlutForRule(affineCapable || s_bgPlane[bg + 4 * slot].cfgColorMode ? 1 : 0, fx);
								effTex = gxFxCiTex(s_mosTex[bg].texData, kMosTexW, kMosTexH, GX_CLAMP);
							} else if (affineCapable) {
								const GxAffineBgPlaneCache &pc = s_affBgPlane[bg - 2 + 2 * slot];
								if (pc.valid) {
									gxFxTlutForRule(1, fx);
									effTex = gxFxCiTex(pc.texData, pc.bufPx, pc.bufPx, pc.wrap ? GX_REPEAT : GX_CLAMP);
								}
							} else {
								const GxBgPlaneCache &pc = s_bgPlane[bg + 4 * slot];
								if (pc.valid) {
									gxFxTlutForRule(pc.cfgColorMode ? 1 : 0, fx);
									effTex = gxFxCiTex(pc.texData, pc.mapWpx, pc.mapHpx, GX_REPEAT);
								}
							}
						}
						s_passLayer = bg;
						if (affineCapable)
							gxDrawAffineBgLayerWindowed(bg - 2, bg - 2 + 2 * slot, r, bg, y0, y1, effTex);
						else
							gxDrawBgLayerWindowed(bg, slot, r, y0, y1, effTex);
					}
					if ((r.dispcnt >> 12) & 1) {
						s_passLayer = 4;
						if (line & 0x10)
							gxDrawObjRunLines(prio, b, bEnd, outStarts, outEnds, blendPlan, y0, y1);
						else
							gxDrawObjLayerWindowed(prio, y0, y1, bp);
					}
				}
			}
		} else {
			for (int run = 0; run < runCount; ++run) {
				const int b = s_runBand[run], y0 = s_runY0[run], y1 = s_runY1[run];
				const GxGbaBandRegs &r = s_bandRegs[b];
				const GxBandBlendPlan &bp = blendPlan[b];
				const int line = pass == kPassTop ? s_runLine[run] : 0, bEnd = run + 1 < runCount ? s_runBand[run + 1] : bandCount;
				s_passT2 = bp.target2; s_passFx = true;
				gxWinBand(y0, y1);
				GX_SetScissor(0, y0, GBA_SCREEN_W, y1 - y0);
				if (pass == kPassUnderMask && run > 0) {   // the backdrop's 2nd-target bit is per band
					s_passLayer = 5;
					gxWinTlut(kWinAll);
					gxDrawQuad(&s_backdropTexObj, 0, 0, GBA_SCREEN_W, GBA_SCREEN_H, 0, 0, 1, 1);
				}
				if (line & 0x20)
					gxDrawBackdropLine();
				else if (pass == kPassTop)
					gxDrawBackdropEffect(bp);

				// the bitmap is BG2 at the band's BG2CNT priority: the OBJ tiers behind it first, a tied
				// tier after it (an OBJ wins over a BG of the same priority), as in the tiled loop
#ifndef GBA_MUTATE_BMPPRIO   // mutation: bitmap under every OBJ tier (bmpprio must then differ)
				const int bmpPrio = r.bgcnt[2] & 3;
#else
				const int bmpPrio = 3;
#endif
				for (int prio = 3; prio >= 0; --prio) {
					if (prio == bmpPrio && ((r.dispcnt >> 10) & 1) && (s_bmpValid || s_bmpValidCI)) {
						GxTexelEffectParams fx = gxResolveLayerEffect(2, bp); // bitmap BG2 == layer bit 2
						GXTexObj *effTex = nullptr;
						// a mosaic band: the effect over the mosaic texture's data (mode 4) or s_mosTex16Fx
						const bool mosBg = gxBandBgMosaic(r, 2);
						void *ciData = mosBg ? (void *)s_mosTex[2].texData : s_bmpTexDataCI;
						const int ciW = mosBg ? kMosTexW : GBA_SCREEN_W, ciH = mosBg ? kMosTexH : GBA_SCREEN_H;
#ifdef GBA_MUTATE_MOSFX
						if (mosBg) fx = kTexelEffectNone;
						if (!mosBg)
#endif
						if (line & 4) {   // the effect varies over the run (mode 4 only, gxFxLineOk)
							s_fxLineUse = 2;
							effTex = gxFxIdxTex(ciData, ciW, ciH, GX_CLAMP);
						} else if (fx.mode != GXTEXEFFECT_NONE && pass == kPassTop && mode == 4 && s_bmpValidCI) {
							gxFxTlutForRule(2, fx);
							effTex = gxFxCiTex(ciData, ciW, ciH, GX_CLAMP);
						} else if (fx.mode != GXTEXEFFECT_NONE && pass == kPassTop && mosBg) {
							effTex = &s_mosTex16FxObj;
						} else if (fx.mode != GXTEXEFFECT_NONE && pass == kPassTop) {
							effTex = gxEffectTexLookup(gxEffectKey(4, dispcnt, fx));
							if (!effTex) {
								gxBakeBitmapMode(mode, dispcnt, fx, true);
								effTex = s_effectBaked;
							}
						}
						// mode 4's CI8 texture object
						// (s_bmpTexObjCI) already has its TLUT permanently dedicated
						// (kBmpTlutSlot, reloaded only when gxBakeBitmapMode() actually
						// rebakes it) -- no per-draw GX_LoadTlut needed here, unlike OBJ.
						GXTexObj *baseTex = (mode == 4 && s_bmpValidCI) ? &s_bmpTexObjCI : &s_bmpTexObj;
						s_passLayer = 2;
						gxDrawBitmapLayerWindowed(mode, r, baseTex, effTex);
					}
					if ((r.dispcnt >> 12) & 1) {
						s_passLayer = 4;
						if (line & 0x10)
							gxDrawObjRunLines(prio, b, bEnd, outStarts, outEnds, blendPlan, y0, y1);
						else
							gxDrawObjLayerWindowed(prio, y0, y1, bp);
					}
				}
			}
		}

		if (compose) {
			// Each pass leaves the EFB for the next; the last one clears it (see below).
			const bool mask = pass == kPassUnderMask;
			GX_SetTexCopyDst(GBA_SCREEN_W, GBA_SCREEN_H, mask ? GX_CTF_R8 : GX_TF_RGB5A3, GX_FALSE);
			void *dst = pass == kPassTop ? s_copyBackBuf : pass == kPassUnder ? s_cmpUnder : s_cmpUnderMask;
			GX_CopyTex(dst, pass == passCount - 1 ? GX_TRUE : GX_FALSE);
			GX_PixModeSync();
			if (pass == kPassTop) {   // the top's layer codes
				GX_SetTexCopyDst(GBA_SCREEN_W, GBA_SCREEN_H, GX_TF_Z8, GX_FALSE);
				GX_CopyTex(s_cmpTopZ, GX_FALSE);
				GX_PixModeSync();
			}
		}
	}
	s_pass = kPassTop;
	s_cmp = false;

	if (compose) {
		GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
		GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
		GX_SetZCompLoc(GX_TRUE);
		Mtx mv;
		guMtxIdentity(mv);
		GX_LoadPosMtxImm(mv, GX_PNMTX0);
		s_copyFence = gxFenceIssue();
		gxCopyBackWait();   // the copies must land before the CPU compose reads them
		DCInvalidateRange(s_cmpUnder, s_cmpSz16);
		DCInvalidateRange(s_cmpTopZ, s_cmpSz8);
		DCInvalidateRange(s_cmpUnderMask, s_cmpSz8);
	} else {
		GX_SetTexCopyDst(GBA_SCREEN_W, GBA_SCREEN_H, GX_TF_RGB5A3, GX_FALSE);
		// clear=GX_TRUE: wipe the 240x160 EFB corner this pass just drew into
		// (using InitVideo()'s GX_SetCopyClear colour) after the readback. The
		// EFB is otherwise never cleared between this pass and draw_thread's
		// present, so without it the raw GBA image ghosts in the EFB's top-left
		// corner underneath the presented screens (seen in the live window).
		GX_CopyTex(s_copyBackBuf, GX_TRUE);
		GX_PixModeSync();
		s_copyFence = gxFenceIssue();   // waited for by the first CPU reader / writer (gxCopyBackWait)
	}
	GX_InvalidateTexAll();

	// Undo gxSetup2DState() + the copy src/dst above before draw_thread's
	// next present pass can observe them.
	GxRestorePresentState();
	LWP_MutexUnlock(vidmutex);

	if (compose)
		gxComposeAlpha(blendPlan, bandCount, outStarts, outEnds, cpuRows);
	if (cpuRows > 0) {
		gxCopyBackWait();   // the cpuRows writes must not race the copy
		// the CPU rows go into the copy too, which the direct present shows (same tiled layout as gxComposeAlpha)
		u16 *top = (u16 *)s_copyBackBuf;
		for (int y = 0; y < cpuRows; ++y) {
			const u16 *src = GBA_screen + y * GBA_SCREEN_W;
			const int row16 = (y >> 2) * (GBA_SCREEN_W / 4) * 16 + (y & 3) * 4;
			for (int x = 0; x < GBA_SCREEN_W; ++x)
				top[row16 + (x >> 2) * 16 + (x & 3)] = gxOpaqueTexel(src[x]);
		}
		DCFlushRange(s_copyBackBuf, (u32)((cpuRows + 3) >> 2) * (GBA_SCREEN_W / 4) * 16 * sizeof(u16));   // whole 4-row block-rows
	}

	// GBA_screen rows [cpuRows, 160) are read back from s_copyBackBuf only on demand (gxGbaReadbackScreen).
	s_pendingCpuRows = cpuRows;
	g_gbaScreenPending = true;

	// s_copyBackBuf (still RGB5A3-swizzled, pre-unswizzle) stays valid for
	// gxGbaBlitNativeTop() until the next gxGbaRenderFrame() call overwrites
	// it next frame -- main.cpp's Draw() (same thread, called immediately
	// after gbaPpuEndFrame() within DSExec()) consumes it before that
	// happens, so there's no lifetime hazard here.
	s_lastFrameNative = true;

#ifdef GBA_GX_STATS
	if (stA1p) ++s_gbaStA1p;
#endif
	GBA_ST(compose ? 11 : 7, true);
}

bool gxGbaBlitNativeTop(void *dst256x192Rgb5a3)
{
	if (!s_lastFrameNative || !s_copyBackBuf)
		return false;
	gxCopyBackWait();

	// Block-row memcpy, not a per-pixel loop: both GBA_SCREEN_W (240) and
	// GBA_SCREEN_H (160) are multiples of the RGB5A3 block shape (4x4), so
	// each 4x4 texel block is self-contained in both the 240-wide source
	// and 256-wide destination block-tiled layouts (gx_swizzle.cpp's
	// gxBlockAddress: blockIndex = blockY*(width/blockW) + blockX, blocks
	// stored contiguously within a block-row) -- copying whole block-rows
	// reproduces the swizzled data exactly with no unswizzle/reswizzle
	// needed. Destination block-columns 60-63 (texels 240-255) and
	// block-rows 40-47 (texels 160-191) are never written here, by design
	// -- see this function's header comment.
	GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
	const int bytesPerBlock = blk.texelsWide * blk.texelsTall * (int)sizeof(u16);
	const int blocksPerRowSrc = GBA_SCREEN_W / blk.texelsWide;
	const int blocksPerRowDst = 256 / blk.texelsWide;
	const int blockRows = GBA_SCREEN_H / blk.texelsTall;
	const u8 *src = (const u8 *)s_copyBackBuf;
	u8 *dst = (u8 *)dst256x192Rgb5a3;
	const size_t rowBytes = (size_t)blocksPerRowSrc * bytesPerBlock;
	for (int by = 0; by < blockRows; ++by) {
		memcpy(dst + (size_t)by * blocksPerRowDst * bytesPerBlock,
		       src + (size_t)by * rowBytes,
		       rowBytes);
	}
	return true;
}
