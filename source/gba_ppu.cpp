/*  Copyright (C) 2026 DiiS team

    This file is part of DiiS

    DiiS is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DiiS is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DiiS; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

// GBA PPU. Reference is GBATEK's
// documented register/tile/OBJ layout (cross-checked against mGBA's
// video/*.c behavior where GBATEK was ambiguous, per the
// reference-first rule for the "actual GBA execution/peripheral"
// dimension); this is new code written from that spec, not a port of any
// existing DS or GBA emulator's renderer -- the DS 2D engine (GPU.cpp) is
// architecturally similar but not identical (different register layout,
// no GBA-style single-screen bitmap modes 3-5 on the DS engines, different
// affine-wrap/mosaic details), and mixing GBA-mode paths into it risked
// exactly the aliasing-class bugs the memory-map seam (MMU.cpp) already
// had to fix once.

#include "gba_ppu.h"
#include "MMU.h"
#include "mem.h"
#include "GPU.h"
#include "armcpu.h"
#include "gba_irq.h"
#include "readwrite.h"
#include "perf_zones.h"
#include "gx/gx_gba_render.h"
#if defined(DSLZ_STATS) || defined(DSLZ_FRAMECRC)
#include "harness/harness_profile.h"
#endif
#include <string.h>

u16 GBA_screen[GBA_SCREEN_W * GBA_SCREEN_H];

GxFramePlan g_gbaFramePlan;

// I/O register offsets: see the enum in gba_ppu.h.

static inline u16 io16(u32 off) { return T1ReadWord(MMU.GBA_IOREG, off); }
static inline void io16w(u32 off, u16 v) { T1WriteWord(MMU.GBA_IOREG, off, v); }

// ---------------------------------------------------------------------
// DISPSTAT/VCOUNT: bits 0-2 of DISPSTAT and all of VCOUNT are hardware-
// owned; bits 3-5 (IRQ enables) and 8-15 (VCount-match setting) of
// DISPSTAT are software-writable. gbaPpuHDrawEnd/HBlankEnd keep the
// hardware bits authoritative in the IOREG buffer directly (so a plain
// read through the generic MMU path already sees the right value); writes
// route through gbaPpuIoWrite16/8/32 below to keep software from
// clobbering the hardware bits.
// ---------------------------------------------------------------------
static u16 s_vcount = 0;

// Affine BG (modes 1/2) internal reference-point accumulator -- declared here
// (ahead of its home comment/functions near sampleAffineBg below) so the
// register write funnel can reload it; see that later comment for the
// latch/advance semantics.
static s32 s_affX[2], s_affY[2]; // index 0 = BG2, 1 = BG3, 20.8 fixed point
static void latchAffineX(int which);
static void latchAffineY(int which);

// The per-line history of the above plus the line's PA-PD (g_gbaAffLines,
// gx_gba_render.h) is captured in gbaPpuHDrawEnd just before that line
// renders, i.e. the exact reference point in effect for that line, before
// advanceAffine()'s post-render PB/PD step. GX draws affine BGs from it and a
// late CPU render swaps it in.

// ---------------------------------------------------------------------
// Queue item 13j: DEFERRED CPU scanline compositing.
// ---------------------------------------------------------------------
// renderScanline() used to run for every visible line at its HDraw end because whether the GX path
// (gx_gba_render.cpp) handles the frame is only known at frame end. It is now deferred: a visible
// line is only recorded (s_lzSeen), and the lines [s_lzRendered, s_lzSeen) are rendered later by the
// CPU iff needed:
//  - a BARRIER: any write that can change what a pending line renders (a video register, VRAM,
//    palette, OAM: see MMU.cpp / gbaPpuIoWrite*) flushes the pending lines BEFORE it lands, so they
//    are rendered with the state they would have had at their own HDraw end. Between two barriers
//    the state is constant, so a late render is byte-identical to an on-time one. A video register
//    write does not flush: it keeps the pre-write IO block as a register epoch for the pending
//    lines (s_lzEpRegs), which the flush swaps back in;
//  - an out-of-scope line (OBJ window / prohibited mode / forced blank / a DISPCNT mode
//    change mid-frame, or any DISPCNT bit other than the BG / WIN enables changing): the frame can no longer be GX's, the rest renders eagerly and gxGbaRenderFrame
//    is forced to bail (this also closes an inherited hole: hot flags were frame-end state, so a
//    mid-frame toggle could engage GX on a frame the CPU renders differently);
//  - the frame-end GX pass bails: flush (frame-end state == pending-range state).
// If GX handles the frame the pending lines are dropped. renderScanline() has no state outside
// GBA_screen (the affine reference point advances in gbaPpuHDrawEnd, and the per-line history
// g_gbaAffLines is captured there for every line, so a late render swaps it in).
// A VRAM / palette / OAM write while a lazy frame is in flight splits the frame: GX bakes frame-final
// data whereas the eager compositor saw each write only from the next line on, so the lines before
// the LAST such write (already rendered by the CPU, since the write was a barrier) are kept and GX
// draws only the lines from there on (gbaPpuLazyCpuRows). A write before line 0's hook (a VBlank
// routine running a little past the frame start) is seen by every line and keeps the frame whole.
#ifdef GBA_NOLAZY
#define GBA_LAZY_COMPILED 0
#else
#define GBA_LAZY_COMPILED 1
#endif
bool g_gbaLazyPend = false;
bool g_gbaLazyOn = false;
static bool s_lzOn = false, s_lzOos = false, s_lzFlushing = false;
static int s_lzRendered = 0, s_lzSeen = 0;
static int s_lzDataRows = 0;   // lines [0, s_lzDataRows) were CPU-rendered before the frame's last data write
static int s_lzMode = -1;
static u16 s_lzDc0 = 0;   // DISPCNT as seen on the frame's first hooked line
// Register epochs: a write to a barrier register (gxIsBarrierRegister) no longer flushes the pending
// lines. Instead the IO block 0x00-0x55 as it stood before the write is kept as epoch e, which holds
// for the pending lines [end of epoch e-1, s_lzEpEnd[e]); gbaLzFlush swaps each line's epoch back in
// (then the per-line scroll / affine / window values on top). Lines past the last epoch use the live registers.
// So mid-frame BGxCNT / BLDCNT / DISPCNT / MOSAIC writes only split GX bands and cost no CPU
// lines unless the frame bails. Copy-on-write: nothing is copied on frames without such a write. A
// frame with more than GBA_LZ_MAX_EPOCHS of them falls back to flushing at the write (exact; it will
// have overflowed the band tracker and bails anyway).
#define GBA_LZ_IOBLOCK 0x56
#define GBA_LZ_MAX_EPOCHS 64
static u8 s_lzEpRegs[GBA_LZ_MAX_EPOCHS][GBA_LZ_IOBLOCK];
static int s_lzEpEnd[GBA_LZ_MAX_EPOCHS];
static int s_lzEpCount = 0, s_lzEpCur = 0;
static void gbaLzReset();
#ifdef DSLZ_STATS
static u32 s_lzStFrames, s_lzStDeferred, s_lzStEager, s_lzStDiscard, s_lzStFlushReg, s_lzStFlushData, s_lzStFlushBail, s_lzStBarrIo, s_lzStBarrData, s_lzStDataSplit, s_lzStOos, s_lzStHandled;
#endif

static void setDispstatFlags(bool vblank, bool hblank)
{
	u16 v = io16(IO_DISPSTAT);
	u16 vcountSetting = (v >> 8) & 0xFF;
	bool vcounterMatch = (vcountSetting == s_vcount);
	v = (u16)((v & 0xFFF8) | (vblank ? 1 : 0) | (hblank ? 2 : 0) | (vcounterMatch ? 4 : 0));
	io16w(IO_DISPSTAT, v);
}

// ---------------------------------------------------------------------
// Stage 0 register-write classification (see gx_frameplan.h / gba_ppu.h's
// g_gbaFramePlan). Deliberately conservative: any write that lands inside
// one of these ranges records a band boundary regardless of whether the
// value actually changed (a same-value rewrite is rare and merely costs
// one redundant band split, never a missed one) - see gxIsLayoutRegister's
// range list, which is exactly Stage 4's 2D-compositor state: BG
// mode/size/priority, per-scanline scroll/affine rewrites, windows,
// blend, mosaic, and the master enable bits in DISPCNT.
// ---------------------------------------------------------------------
static bool gxIsLayoutRegister(u32 offset)
{
	if (offset <= 0x001) return true;             // DISPCNT
	if (offset >= 0x008 && offset <= 0x03F) return true; // BG0-3 CNT/HOFS/VOFS/affine
	if (offset >= 0x040 && offset <= 0x04D) return true; // WIN0/1 H/V, WININ/WINOUT, MOSAIC
	if (offset >= 0x050 && offset <= 0x055) return true; // BLDCNT/BLDALPHA/BLDY
	return false;
}

// BG0-3 HOFS/VOFS, BG2/BG3 PA-PD and X/Y, WIN0H/WIN1H/WIN0V/WIN1V/WININ/WINOUT and BLDCNT/BLDALPHA/BLDY
// are kept PER LINE (g_gbaScrollLines / g_gbaAffLines / g_gbaWinLines / g_gbaBlendLines, sampled at each
// visible line's hook) rather than in the band list: a write to one is neither a band boundary nor a
// lazy barrier (the deferred-line flush swaps each line's own values back in, gbaLzFlush), so a window
// shape, a scroll, a Mode-7 matrix or a blend value rewritten every line by HBlank DMA (spotlights,
// wipes, wavy / parallax BGs, perspective floors, gradient fades, per-line transparency) stays one band
// and costs no CPU lines.
static inline bool gxIsLineRegister(u32 offset)
{
	return (offset >= 0x010 && offset <= 0x03F) || (offset >= 0x040 && offset <= 0x04B) || (offset >= 0x050 && offset <= 0x055);
}

// GBATEK: a write to BGxX / BGxY (either half) reloads that internal reference point at once; the
// next line renders from the written value instead of the PB/PD-advanced one.
static inline void gbaAffineRefWritten(u32 offset)
{
	if (offset >= 0x028 && offset <= 0x02F) { if (offset < 0x02C) latchAffineX(0); else latchAffineY(0); }
	else if (offset >= 0x038 && offset <= 0x03F) { if (offset < 0x03C) latchAffineX(1); else latchAffineY(1); }
}
static inline bool gxIsBarrierRegister(u32 offset) { return gxIsLayoutRegister(offset) && !gxIsLineRegister(offset); }

// GXHOT_OBJWIN now means specifically "OBJ window (DISPCNT's WINOBJ enable
// bit) is active this frame", not "any window feature" as it did before.
// WIN0/WIN1 and the OBJ window are all implemented natively in
// gx_gba_render.cpp now (a per-line window texture, exact; the OBJ window's
// sprite-shaped mask is sampled into it on the CPU), so none of them forces
// a CPU-bail. GXHOT_MOSAIC and GXHOT_BLEND keep their original
// "any use of this register group" meaning, but gx_gba_render.cpp no longer
// bails on either flag: it decides mosaic per band from the MOSAIC snapshot
// (text BGs drawn natively, the rest bails) and refines blend down to a real
// per-frame precondition check of its own (gxBlendPlanForFrame).
static void gxUpdateHotFlags()
{
	u16 dispcnt = io16(IO_DISPCNT);
	bool winObj = (dispcnt >> 15) & 1;
	g_gbaFramePlan.setHot(GXHOT_OBJWIN, winObj);
	g_gbaFramePlan.setHot(GXHOT_MOSAIC, io16(IO_MOSAIC) != 0);
	g_gbaFramePlan.setHot(GXHOT_BLEND, (io16(IO_BLDCNT) & 0x3F3F) != 0);
}

// Snapshots the per-band register state gx_gba_render.cpp's Stage 4 needs
// (see gx_gba_render.h's GxGbaBandRegs comment) into g_gbaBandRegs[index].
// Called once at frame start (index 0) and once per band boundary
// thereafter (index == g_gbaFramePlan.bands.boundaryCount() right after
// recordChangeAtLine() runs) -- relies on register writes landing in
// non-decreasing scanline order within a frame, which is guaranteed here
// since this is driven live by the scanline executor, never replayed
// out of order.
static void gxSnapshotBandRegs(GxGbaBandRegs *r)
{
	r->dispcnt = io16(IO_DISPCNT);
	for (int i = 0; i < 4; ++i) {
		r->bgcnt[i] = io16(IO_BG0CNT + i * 2);
	}
	r->bldcnt = io16(IO_BLDCNT);
	r->bldalpha = io16(IO_BLDALPHA);
	r->bldy = io16(IO_BLDY);
	r->mosaic = io16(IO_MOSAIC);
}

// Called from every generic (non DISPSTAT/VCOUNT/IF) register write below,
// after the write has landed, so gxUpdateHotFlags() sees the new value.
static bool s_inHblank = false;   // between gbaPpuHDrawEnd(L) and gbaPpuHBlankEnd(L): line L has already been drawn

static void gxOnRegisterWritten(u32 offset)
{
	gbaAffineRefWritten(offset);
	if (!gxIsBarrierRegister(offset))
		return;   // scroll / window registers: per line (gxIsLineRegister), not banded
	// Item 13j (exactness of the GX path against the CPU compositor): the first line a write can
	// affect is s_vcount while the line is still in HDraw, but s_vcount + 1 once its HDraw end has
	// rendered it (a write in HBlank -- HBlank DMA / IRQ raster effects -- applies from the NEXT line;
	// recording the boundary at s_vcount, as this used to, applied it one line early). A write before
	// line 0 has been drawn (frame start) is not a band boundary at all (bands never split at line
	// 0): it IS the frame's band-0 state, which gbaPpuBeginFrame() had snapshotted before the write.
	const int line = s_vcount + (s_inHblank ? 1 : 0);
	if (line == 0) {
		gxUpdateHotFlags();
		gxSnapshotBandRegs(&g_gbaBandRegs[0]);
		return;
	}
	g_gbaFramePlan.bands.recordChangeAtLine(line);
	gxUpdateHotFlags();
	int bc = g_gbaFramePlan.bands.boundaryCount();
	if (bc > 0 && bc < GX_GBA_MAX_BAND_REGS && !g_gbaFramePlan.bands.overflowed())
		gxSnapshotBandRegs(&g_gbaBandRegs[bc]);
}

void gbaPpuIoWrite8(u32 offset, u8 val)
{
	// Byte-granular writes to DISPSTAT/VCOUNT are rare in practice (both
	// are normally accessed as halfwords); handle them precisely via the
	// 16-bit path for correctness rather than duplicating the masking
	// logic here.
	if (offset == IO_DISPSTAT || offset == IO_DISPSTAT + 1) {
		u16 cur = io16(IO_DISPSTAT);
		u16 merged = (offset == IO_DISPSTAT) ? (u16)((cur & 0xFF00) | val) : (u16)((cur & 0x00FF) | (val << 8));
		gbaPpuIoWrite16(IO_DISPSTAT, merged);
		return;
	}
	if (offset == IO_VCOUNT || offset == IO_VCOUNT + 1)
		return; // VCOUNT is read-only.
	if (offset == IO_IF || offset == IO_IF + 1) {
		u16 cur = io16(IO_IF);
		u16 bit = (offset == IO_IF) ? val : (val << 8);
		io16w(IO_IF, (u16)(cur & ~bit)); // write-1-to-clear, see gbaPpuIoWrite16
		return;
	}
	if (gxIsBarrierRegister(offset)) GBA_LAZY_IO_BARRIER();   // item 13j: flush deferred lines before the write lands
	T1WriteByte(MMU.GBA_IOREG, offset, val);
	gxOnRegisterWritten(offset);
}

void gbaPpuIoWrite16(u32 offset, u16 val)
{
	if (offset == IO_DISPSTAT) {
		u16 hw = io16(IO_DISPSTAT) & 0x0007;
		io16w(IO_DISPSTAT, (u16)(hw | (val & 0xFF38)));
		return;
	}
	if (offset == IO_VCOUNT)
		return; // read-only
	if (offset == IO_IF) {
		// GBATEK: IF is write-1-to-clear, not a plain store -- a bit
		// written as 1 clears that IF bit, a bit written as 0 leaves it
		// alone. This is not optional/cosmetic: the extremely common ISR
		// epilogue idiom "u16 f = REG_IF; ... REG_IF = f;" relies on
		// exactly this semantic to ack only the bits it just read. A
		// plain store here was found live (Minish Cap) to make that idiom
        // a no-op -- REG_IF reads back the same value it just "acked",
		// so gbaIrqDispatchIfPending() sees IE&IF still true on the very
		// next chunk boundary and redelivers the same interrupt forever,
		// starving the game's own main loop of any chance to run.
		io16w(IO_IF, (u16)(io16(IO_IF) & ~val));
		return;
	}
	if (gxIsBarrierRegister(offset)) GBA_LAZY_IO_BARRIER();   // item 13j
	io16w(offset, val);
	gxOnRegisterWritten(offset);
}

void gbaPpuIoWrite32(u32 offset, u32 val)
{
	if (offset == IO_DISPSTAT) {
		gbaPpuIoWrite16(IO_DISPSTAT, (u16)val);
		return; // high half is VCOUNT -- read-only, dropped.
	}
	if (offset == IO_IF) {
		gbaPpuIoWrite16(IO_IF, (u16)val); // high half is IME's low byte, at 0x204 -- out of scope for a 0x202-based 32-bit write on real hardware too (unaligned register straddle), dropped same as DISPSTAT/VCOUNT above.
		return;
	}
	if (offset == IO_IE) {
		// A very common libgba/agbcc-derived idiom writes IE and IF
		// together as one 32-bit store at 0x04000200 (low 16 = IE, high
		// 16 = IF) -- IE's low half is a plain store, IF's high half
		// still needs write-1-to-clear, same as the 16-bit path.
		io16w(IO_IE, (u16)val);
		gbaPpuIoWrite16(IO_IF, (u16)(val >> 16));
		return;
	}
	if (gxIsBarrierRegister(offset) || gxIsBarrierRegister(offset + 2)) GBA_LAZY_IO_BARRIER();   // item 13j
	T1WriteLong(MMU.GBA_IOREG, offset, val);
	gxOnRegisterWritten(offset);
	gxOnRegisterWritten(offset + 2); // a 32-bit store spans two 16-bit registers
}

void gbaPpuReset()
{
	gbaLzReset();
	s_inHblank = false;
	s_vcount = 0;
	g_gbaScreenPending = false;
	memset(GBA_screen, 0, sizeof(GBA_screen));

	// Stage 0 dirty-bitmap sizing (once per GBA-mode boot, not per frame -
	// see gx_frameplan.h). Palette/OAM are both a flat 1KB (MMU.h): 32-byte
	// pages give 32 pages each, i.e. 16-color-palette-bank and
	// 4-OAM-entry granularity - fine enough that one sprite's attribute
	// write doesn't mark every sprite dirty. VRAM's 256-byte pages (96KB /
	// 256 = 384 pages, comfortably under GxDirtyBitmap::kMaxPages) land
	// mid-way between a single tile (32-64 bytes) and the DS bank
	// granularity docs/ARCHITECTURE.md's Stage 0 describes (16KB) -
	// proportional for VRAM two orders of magnitude smaller.
	g_gbaFramePlan.vram.init(sizeof(MMU.GBA_VRAM), 256);
	g_gbaFramePlan.palette.init(sizeof(MMU.GBA_PALETTE), 32);
	g_gbaFramePlan.oam.init(sizeof(MMU.GBA_OAM), 32);
	g_gbaFramePlan.beginFrame();

	if (!gxGbaRenderInit()) gxGbaRenderShutdown();   // no room for all of it: the CPU draws
	gbaPpuMarkAllDirty();
}

void gbaPpuMarkAllDirty()
{
	g_gbaFramePlan.vram.markRange(0, sizeof(MMU.GBA_VRAM));
	g_gbaFramePlan.palette.markRange(0, sizeof(MMU.GBA_PALETTE));
	g_gbaFramePlan.oam.markRange(0, sizeof(MMU.GBA_OAM));
}

// ---------------------------------------------------------------------
// Palette / VRAM / OAM helpers
// ---------------------------------------------------------------------
static inline u16 bgPaletteColor(int idx) { return T1ReadWord(MMU.GBA_PALETTE, idx * 2); }
static inline u16 objPaletteColor(int idx) { return T1ReadWord(MMU.GBA_PALETTE, 0x200 + idx * 2); }

// MMU.GBA_VRAM is 0x18000 (96 KB) bytes -- real hardware mirrors every
// 0x20000 with the last 32 KB of each period re-mirroring the previous
// 32 KB (same quirk gbaDecodeAddr() in MMU.cpp applies for CPU accesses).
// Tile/map addresses computed here are expected to stay well inside the
// real 96 KB, but a bogus tile number from a broken/adversarial ROM could
// walk one off the end -- this keeps every VRAM access in-bounds instead
// of relying on that never happening.
static inline u32 vramAddr(u32 addr)
{
	u32 m = addr & 0x1FFFF;
	if (m >= 0x18000) m -= 0x8000;
	return m;
}

// VRAM offset of texel (texx, texy) of a w-pixel-wide sprite whose OAM tile number is tileNum (the
// byte holding the nibble for 4bpp). GBATEK / mGBA software-obj.c: the tile number counts 32-byte
// units in both depths (an 8bpp tile takes two), from VRAM+0x10000. 1D mapping: the sprite's tiles
// follow each other, w/8 per tile row. 2D mapping: a 32x32 grid of 32-byte slots (a 1 KB row per
// 8 pixel lines), an 8bpp tile two slots wide, bit 0 of an 8bpp tile number ignored, and a tile row
// wraps within its 1 KB grid row. Either way the address wraps within the 32 KB of OBJ VRAM.
static inline u32 objTexelAddr(bool oneDim, bool colorMode, int tileNum, int w, int texx, int texy)
{
	const int tileX = texx >> 3, tileY = texy >> 3, subx = texx & 7, suby = texy & 7;
	const u32 xb = colorMode ? tileX * 64 + subx : tileX * 32 + subx / 2;
	const u32 yb = colorMode ? suby * 8 : suby * 4;
	u32 off;
	if (oneDim) {
		off = (u32)tileNum * 32 + tileY * (w / 8) * (colorMode ? 64 : 32) + xb + yb;
	} else {
		const u32 cb = (u32)(tileNum & ~(int)colorMode) * 32;
		off = (cb & 0x7C00) + tileY * 0x400 + ((cb + xb) & 0x3FF) + yb;
	}
	return 0x10000 + (off & 0x7FFF);
}

struct Pixel { u16 color; bool opaque; int priority; bool semiTransparent; };

// Mosaic block size from a MOSAIC-register nibble field: field value is
// "size - 1" (GBATEK), so a raw 0 means a 1-pixel block, i.e. no snapping.
static inline int mosaicSize(u16 mosaicReg, int shift) { return ((mosaicReg >> shift) & 0xF) + 1; }

// ---------------------------------------------------------------------
// Text-mode background (modes 0/1/2's non-affine BGs).
// ---------------------------------------------------------------------
static Pixel sampleTextBg(int bg, int line, int x)
{
	Pixel out = { 0, false, 0, false };
	u16 cnt = io16(IO_BG0CNT + bg * 2);
	int priority   = cnt & 3;
	u32 charBase   = ((cnt >> 2) & 3) * 0x4000;
	bool colorMode = (cnt >> 7) & 1; // 0=4bpp/16pal, 1=8bpp/256pal
	u32 mapBase    = ((cnt >> 8) & 0x1F) * 0x800;
	int sizeSel    = (cnt >> 14) & 3;
	static const int mapWtiles[4] = { 32, 64, 32, 64 };
	static const int mapHtiles[4] = { 32, 32, 64, 64 };
	int mapWpx = mapWtiles[sizeSel] * 8, mapHpx = mapHtiles[sizeSel] * 8;

	// Mosaic (BGxCNT bit6): snap the *screen* sample coordinate down to the
	// mosaic-cell-aligned coordinate before doing anything else -- GBATEK:
	// "a mosaic-pixel is colorized by the color of the upperleft covered
	// pixel". x/line are always >= 0 here so plain '%' is safe.
	int sx = x, sline = line;
	if ((cnt >> 6) & 1) {
		u16 mos = io16(IO_MOSAIC);
		int hSize = mosaicSize(mos, 0), vSize = mosaicSize(mos, 4);
		sx = x - (x % hSize);
		sline = line - (line % vSize);
	}

	u16 hofs = io16(IO_BG0HOFS + bg * 4) & 0x1FF;
	u16 vofs = io16(IO_BG0HOFS + bg * 4 + 2) & 0x1FF;

	int px = (sx + hofs) % mapWpx;
	int py = (sline + vofs) % mapHpx;
	int tx = px / 8, ty = py / 8;

	// Larger maps are laid out as 32x32-tile screen blocks (0x800 bytes
	// each); pick the right block for this tile's quadrant.
	int blockX = tx / 32, blockY = ty / 32;
	int blockIdx = blockX + blockY * (mapWtiles[sizeSel] / 32);
	u32 entryAddr = mapBase + blockIdx * 0x800 + ((ty % 32) * 32 + (tx % 32)) * 2;
	u16 entry = T1ReadWord(MMU.GBA_VRAM, vramAddr(entryAddr));

	int tileNum = entry & 0x3FF;
	bool hflip = (entry >> 10) & 1;
	bool vflip = (entry >> 11) & 1;
	int palNum = (entry >> 12) & 0xF;

	int subx = px % 8, suby = py % 8;
	if (hflip) subx = 7 - subx;
	if (vflip) suby = 7 - suby;

	int colorIdx;
	if (!colorMode) {
		u32 tileAddr = charBase + tileNum * 32 + suby * 4 + subx / 2;
		if (tileAddr >= 0x10000) return out;   // the BGs do not reach the OBJ tiles
		u8 byte = T1ReadByte(MMU.GBA_VRAM, vramAddr(tileAddr));
		colorIdx = (subx & 1) ? (byte >> 4) : (byte & 0xF);
		if (colorIdx == 0) return out;
		out.color = bgPaletteColor(palNum * 16 + colorIdx);
	} else {
		u32 tileAddr = charBase + tileNum * 64 + suby * 8 + subx;
		if (tileAddr >= 0x10000) return out;
		colorIdx = T1ReadByte(MMU.GBA_VRAM, vramAddr(tileAddr));
		if (colorIdx == 0) return out;
		out.color = bgPaletteColor(colorIdx);
	}
	out.opaque = true;
	out.priority = priority;
	return out;
}

// ---------------------------------------------------------------------
// Affine background (BG2/BG3 in modes 1/2). The internal reference point
// (s_affX/s_affY) is latched at frame start and reloaded on every BGxX/Y
// write (gbaAffineRefWritten), and advanced by PB/PD after each line
// (gbaPpuHDrawEnd), as on hardware.
// ---------------------------------------------------------------------
static inline s32 gbaAffineRefReg(u32 base)
{
	s32 v = (s32)(((u32)io16(base + 2) << 16) | io16(base));
	return (v << 4) >> 4; // sign-extend from 28 bits
}
static void latchAffineX(int which /*0=BG2,1=BG3*/) { s_affX[which] = gbaAffineRefReg(which ? IO_BG3X : IO_BG2X); }
static void latchAffineY(int which) { s_affY[which] = gbaAffineRefReg(which ? IO_BG3Y : IO_BG2Y); }
static void latchAffine(int which)
{
	latchAffineX(which);
	latchAffineY(which);
}

static void advanceAffine(int which)
{
	u32 base = which ? IO_BG3PA : IO_BG2PA;
	s16 pb = (s16)io16(base + 2);
	s16 pd = (s16)io16(base + 6);
	s_affX[which] += pb;
	s_affY[which] += pd;
}

static Pixel sampleAffineBg(int bg /*2 or 3*/, int line, int x)
{
	Pixel out = { 0, false, 0, false };
	int which = bg - 2;
	u16 cnt = io16(IO_BG0CNT + bg * 2);
	int priority = cnt & 3;
	u32 charBase = ((cnt >> 2) & 3) * 0x4000;
	u32 mapBase  = ((cnt >> 8) & 0x1F) * 0x800;
	int sizeSel  = (cnt >> 14) & 3;
	bool wrap    = (cnt >> 13) & 1;
	int sizeTiles = 16 << sizeSel; // 16/32/64/128
	int sizePx = sizeTiles * 8;

	u32 base = which ? IO_BG3PA : IO_BG2PA;
	s16 pa = (s16)io16(base);
	s16 pc = (s16)io16(base + 4);

	// Mosaic (BGxCNT bit6): H-snap is a plain coordinate snap of the
	// screen column fed into the affine formula; V-snap steps the line's
	// own reference point back by (line % V) times the line's own PB/PD
	// (mGBA 0.10.5 BACKGROUND_BITMAP_INIT). That is the block's first line
	// for a static matrix; with PB/PD or BGxX/Y rewritten inside a block
	// (Mode-7 HDMA) it is not that line's recorded point. The hardware has
	// only the current accumulator to work from, so the history is not used.
	s32 originX = s_affX[which], originY = s_affY[which];
	int sx = x;
	if ((cnt >> 6) & 1) {
		u16 mos = io16(IO_MOSAIC);
		int hSize = mosaicSize(mos, 0), vSize = mosaicSize(mos, 4);
		sx = x - (x % hSize);
		const int k = line % vSize;
		originX -= k * (s16)io16(base + 2);
		originY -= k * (s16)io16(base + 6);
	}

	s32 srcX = originX + sx * pa;
	s32 srcY = originY + sx * pc;
	int px = srcX >> 8, py = srcY >> 8;

	if (wrap) {
		px = ((px % sizePx) + sizePx) % sizePx;
		py = ((py % sizePx) + sizePx) % sizePx;
	} else if (px < 0 || py < 0 || px >= sizePx || py >= sizePx) {
		return out;
	}

	int tx = px / 8, ty = py / 8;
	u32 entryAddr = mapBase + (ty * sizeTiles + tx);
	u8 tileNum = T1ReadByte(MMU.GBA_VRAM, vramAddr(entryAddr));
	int subx = px % 8, suby = py % 8;
	u32 tileAddr = charBase + tileNum * 64 + suby * 8 + subx;
	u8 colorIdx = T1ReadByte(MMU.GBA_VRAM, vramAddr(tileAddr));
	if (colorIdx == 0) return out;
	out.color = bgPaletteColor(colorIdx);
	out.opaque = true;
	out.priority = priority;
	return out;
}

// ---------------------------------------------------------------------
// Bitmap-mode BG2 (modes 3/4/5) -- the only BG that exists in those modes. It is an affine BG:
// the same reference point, matrix and mosaic as sampleAffineBg; outside the bitmap nothing is drawn.
// ---------------------------------------------------------------------
static Pixel sampleBitmapBg2(int mode, u16 dispcnt, int line, int x)
{
	Pixel out = { 0, false, 0, false };
	u16 cnt = io16(IO_BG2CNT);
	out.priority = cnt & 3;

	s32 originX = s_affX[0], originY = s_affY[0];
	int col = x;
	if ((cnt >> 6) & 1) {
		u16 mos = io16(IO_MOSAIC);
		int hSize = mosaicSize(mos, 0), k = line % mosaicSize(mos, 4);
		col = x - (x % hSize);
		originX -= k * (s16)io16(IO_BG2PA + 2);
		originY -= k * (s16)io16(IO_BG2PA + 6);
	}
	const int sx = (originX + col * (s16)io16(IO_BG2PA)) >> 8, sline = (originY + col * (s16)io16(IO_BG2PA + 4)) >> 8;
	const int W = mode == 5 ? 160 : GBA_SCREEN_W, H = mode == 5 ? 128 : GBA_SCREEN_H;
	if (mode > 5 || sx < 0 || sline < 0 || sx >= W || sline >= H) return out;

	if (mode == 3) {
		out.color = T1ReadWord(MMU.GBA_VRAM, (sline * GBA_SCREEN_W + sx) * 2);
		out.opaque = true;
	} else if (mode == 4) {
		u32 page = ((dispcnt >> 4) & 1) ? 0xA000 : 0;
		u8 idx = T1ReadByte(MMU.GBA_VRAM, page + sline * GBA_SCREEN_W + sx);
		if (idx) { out.color = bgPaletteColor(idx); out.opaque = true; }
	} else { // mode 5
		u32 page = ((dispcnt >> 4) & 1) ? 0xA000 : 0;
		out.color = T1ReadWord(MMU.GBA_VRAM, page + (sline * W + sx) * 2);
		out.opaque = true;
	}
	return out;
}

// ---------------------------------------------------------------------
// OBJ (sprites)
// ---------------------------------------------------------------------
static const u8 s_objSizeW[4][4] = { {8,16,32,64}, {16,32,32,64}, {8,8,16,32}, {0,0,0,0} };
static const u8 s_objSizeH[4][4] = { {8,16,32,64}, {8,8,16,32}, {16,32,32,64}, {0,0,0,0} };

// mGBA's first drawn pixel of an affine sprite's line (GBAVideoSoftwareRendererPreprocessSprite's
// "clip off early pixels"): from outX (the box's first on-screen pixel) the accumulators of the pixel
// before it are stepped by whole pixels to the texture edge, in x then in y (C integer division).
// Only the affine horizontal mosaic depends on it (the hold before the first block start). False:
// mGBA draws nothing on this line.
static bool objAffineMosaicStart(int x, int boxW, int boxH, int w, int h, int row, s32 pa, s32 pb, s32 pc, s32 pd, int &outX)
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

// `winMask`, if non-null, is filled in for OBJ-window (objMode==2) entries:
// winMask[x] is set true wherever such a sprite's sampled texel is opaque.
// Those entries never touch `out[]` -- they mask, they don't draw (GBATEK).
// Passing null (windows inactive this frame, or DISPCNT's OBJ-window enable
// bit is off) makes objMode==2 entries a no-op, same as before this change.
static void renderObjLine(int line, Pixel out[GBA_SCREEN_W], bool *winMask)
{
	u16 dispcnt = io16(IO_DISPCNT);
	if (!((dispcnt >> 12) & 1)) return; // OBJ disabled
	bool oneDim = (dispcnt >> 6) & 1;
	u16 mosaicReg = io16(IO_MOSAIC);
	int objMosH = mosaicSize(mosaicReg, 8), objMosV = mosaicSize(mosaicReg, 12);

	for (int i = 0; i < 128; i++) {
		u32 oamOff = i * 8;
		u16 a0 = T1ReadWord(MMU.GBA_OAM, oamOff);
		u16 a1 = T1ReadWord(MMU.GBA_OAM, oamOff + 2);
		u16 a2 = T1ReadWord(MMU.GBA_OAM, oamOff + 4);

		bool affine = (a0 >> 8) & 1;
		bool doubleOrDisable = (a0 >> 9) & 1;
		if (!affine && doubleOrDisable) continue; // OBJ disable bit
		int objMode = (a0 >> 10) & 3;
		bool isWindowObj = (objMode == 2);
		if (isWindowObj && !winMask) continue; // OBJ-window feature inactive this frame
		bool semiTransparent = (objMode == 1);
		bool mosaicOn = (a0 >> 12) & 1;
		int shape = (a0 >> 14) & 3;
		if (shape == 3) continue; // prohibited

		int sizeSel = (a1 >> 14) & 3;
		int w = s_objSizeW[shape][sizeSel];
		int h = s_objSizeH[shape][sizeSel];
		if (w == 0) continue;

		int boxW = w, boxH = h;
		if (affine && doubleOrDisable) { boxW *= 2; boxH *= 2; } // double-size affine

		int y = a0 & 0xFF;
		if (y >= 160) y -= 256; // signed
		if (y + boxH > 256 && line < y && !((a0 >> 12) & 1)) y -= 256;   // a tall box goes on at the top (mosaic sprites: not modelled)
		int rowInBox = line - y;
		if (rowInBox < 0 || rowInBox >= boxH) continue;

		int x = a1 & 0x1FF;
		if (x >= 240) x -= 512; // signed

		bool colorMode = (a0 >> 13) & 1; // 0=4bpp,1=8bpp
		int tileNum = a2 & 0x3FF;
		// Bitmap modes 3-5: the bitmap takes VRAM up to 0x14000 and a sprite whose tile number is
		// below 512 is not drawn (GBATEK: only tiles 512-1023 usable; mGBA skips the sprite).
		if ((dispcnt & 7) >= 3 && tileNum < 512) continue;
		int priority = (a2 >> 10) & 3;
		int palNum = (a2 >> 12) & 0xF;

		s32 pa = 256, pb = 0, pc = 0, pd = 256; // identity, 8.8 fixed
		if (affine) {
			int grp = (a1 >> 9) & 0x1F;
			pa = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 6);
			pb = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 14);
			pc = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 22);
			pd = (s16)T1ReadWord(MMU.GBA_OAM, grp * 32 + 30);
		}

		bool hflip = false, vflip = false;
		if (!affine) { hflip = (a1 >> 12) & 1; vflip = (a1 >> 13) & 1; }


		// OBJ mosaic (attribute0 bit12), mGBA 0.10.5's rules (software-obj.c / video-software.c):
		// - vertical: the row of line - line%V (blocks aligned to the screen), clamped into the box
		//   (window sprites too);
		// - horizontal (H > 1, not for OBJ-window sprites): a regular sprite samples column
		//   sx - sx%H - x clamped into [0, w-1]; an affine sprite holds the sample of each block's
		//   first pixel, and before its first block start (a box starting mid-block) the sample of
		//   the pixel left of its first drawn pixel (after mGBA's early clip, objAffineMosaicStart);
		// - a sprite with the bit draws on to the end of its last horizontal block (an affine one
		//   only when its box ends before the screen edge; not a sprite whose box ends left of the
		//   screen: mGBA's negative `condition % mosaicH` widens that one onto the screen).
		// mGBA's per-window-span restart of the affine hold is not modelled (one span per line).
		int sampleRow = rowInBox;
		if (mosaicOn) {
			sampleRow = line - (line % objMosV) - y;
			if (sampleRow < 0) sampleRow = 0;
			if (sampleRow >= boxH) sampleRow = boxH - 1;
		}
		const bool mosH = mosaicOn && !isWindowObj && objMosH > 1;
		int colBegin = 0, colEnd = boxW;
		if (mosaicOn && !isWindowObj) {
			int end = x + boxW;
			if (affine && end > GBA_SCREEN_W) end = GBA_SCREEN_W;
			if (end > 0 && end % objMosH && !(affine && end == GBA_SCREEN_W)) end += objMosH - end % objMosH;
			colEnd = end - x;
		}
		if (mosH && affine) {
			int outX = x >= 0 ? x : 0;
			if (!objAffineMosaicStart(x, boxW, boxH, w, h, sampleRow, pa, pb, pc, pd, outX) || outX >= x + colEnd) continue;
			colBegin = outX - x;
		}

		// A transparent pixel of a sprite in front (better priority, higher OAM index) hands its priority and
		// semi-transparency to the sprite pixel already there (mGBA's rule; GX: gxObjLiftPlan).
		auto handOver = [&](Pixel &p) { p.priority = priority; p.semiTransparent = semiTransparent; };

		for (int col = colBegin; col < colEnd; col++) {
			int sx = x + col;
			if (sx < 0 || sx >= GBA_SCREEN_W) continue;
			if (!isWindowObj && out[sx].opaque && out[sx].priority <= priority) continue;

			int sampleCol = col;
			if (mosH) {
				const int snapped = sx - (sx % objMosH) - x;
				if (affine) {
					sampleCol = snapped >= colBegin ? snapped : colBegin - 1;
				} else {
					sampleCol = snapped < 0 ? 0 : snapped >= w ? w - 1 : snapped;
				}
			}

			int texx, texy;
			if (affine) {
				s32 cx = boxW / 2, cy = boxH / 2;
				s32 relx = sampleCol - cx, rely = sampleRow - cy;
				s32 origx = (relx * pa + rely * pb) >> 8;
				s32 origy = (relx * pc + rely * pd) >> 8;
				texx = origx + w / 2;
				texy = origy + h / 2;
				if (texx < 0 || texy < 0 || texx >= w || texy >= h) continue;
			} else {
				texx = hflip ? (w - 1 - sampleCol) : sampleCol;
				texy = vflip ? (h - 1 - sampleRow) : sampleRow;
			}

			const u32 a = vramAddr(objTexelAddr(oneDim, colorMode, tileNum, w, texx, texy));
			int colorIdx;
			u16 color = 0;
			if (!colorMode) {
				u8 byte = T1ReadByte(MMU.GBA_VRAM, a);
				colorIdx = (texx & 1) ? (byte >> 4) : (byte & 0xF);
				if (colorIdx == 0) { if (!isWindowObj && out[sx].opaque) handOver(out[sx]); continue; }
				color = objPaletteColor(palNum * 16 + colorIdx);
			} else {
				colorIdx = T1ReadByte(MMU.GBA_VRAM, a);
				if (colorIdx == 0) { if (!isWindowObj && out[sx].opaque) handOver(out[sx]); continue; }
				color = objPaletteColor(colorIdx);
			}

			if (isWindowObj) { winMask[sx] = true; continue; }
			out[sx].color = color;
			out[sx].opaque = true;
			out[sx].priority = priority;
			out[sx].semiTransparent = semiTransparent;
		}
	}
}

// ---------------------------------------------------------------------
// Windows (WIN0/WIN1/OBJ window) + color special effects (BLDCNT/
// BLDALPHA/BLDY). GBATEK-accurate semantics:
//  - Precedence WIN0 > WIN1 > OBJ window > outside (GBATEK: "Window 0 is
//    having highest priority, Window 1 medium, and Obj Window lowest
//    priority. Outside of Window is having zero priority.").
//  - Windows are entirely inactive (every BG/OBJ layer and effects always
//    enabled, WININ/WINOUT ignored) unless at least one of DISPCNT's
//    WIN0/WIN1/OBJWIN enable bits is set -- exactly gxUpdateHotFlags()'s
//    GXHOT_OBJWIN condition, so a frame with that flag clear provably hits
//    the plain/no-window path below.
//  - Special effects blend the frontmost visible pixel (if it's a BLDCNT
//    1st-target layer) against the next visible layer down (for alpha
//    blend, only if that layer is a 2nd-target; brighten/darken don't
//    consult a 2nd layer at all -- they fade toward white/black). An OBJ
//    drawn in semi-transparent mode alpha-blends with a 2nd-target layer
//    under it in every effect mode and window (see composePixel).
// ---------------------------------------------------------------------
struct WindowMasks { bool bg[4]; bool obj; bool effect; };

// WIN0H/WIN1H, WIN0V/WIN1V: GBATEK - "Garbage values of X2>240 (Y2>160) or
// X1>X2 (Y1>Y2) are interpreted as X2=240 (Y2=160)."
static inline void windowXRange(u16 winH, int &x1, int &x2)
{
	x1 = (winH >> 8) & 0xFF;
	x2 = winH & 0xFF;
	if (x2 > GBA_SCREEN_W || x1 > x2) x2 = GBA_SCREEN_W;
}
static inline void windowYRange(u16 winV, int &y1, int &y2)
{
	y1 = (winV >> 8) & 0xFF;
	y2 = winV & 0xFF;
	if (y2 > GBA_SCREEN_H || y1 > y2) y2 = GBA_SCREEN_H;
}

// WININ/WINOUT: bits0-3 BG0-3 enable, bit4 OBJ enable, bit5 effect enable,
// for the low byte; WININ's high byte is WIN1's copy of the same layout,
// WINOUT's high byte is OBJ-window's copy.
static inline WindowMasks decodeWinByte(u16 v, int shift)
{
	u8 b = (u8)(v >> shift);
	WindowMasks m;
	for (int i = 0; i < 4; i++) m.bg[i] = (b >> i) & 1;
	m.obj = (b >> 4) & 1;
	m.effect = (b >> 5) & 1;
	return m;
}

static WindowMasks getPixelWindowMasks(int x,
	bool win0On, int w0x1, int w0x2, bool win0YIn,
	bool win1On, int w1x1, int w1x2, bool win1YIn,
	bool winObjOn, const bool *objWinMask, u16 winIn, u16 winOut)
{
	if (win0On && win0YIn && x >= w0x1 && x < w0x2) return decodeWinByte(winIn, 0);
	if (win1On && win1YIn && x >= w1x1 && x < w1x2) return decodeWinByte(winIn, 8);
	if (winObjOn && objWinMask && objWinMask[x]) return decodeWinByte(winOut, 8);
	return decodeWinByte(winOut, 0);
}

static inline u16 packColor(int r, int g, int b) { return (u16)((b << 10) | (g << 5) | r); }
static inline void unpackColor(u16 c, int &r, int &g, int &b) { r = c & 0x1F; g = (c >> 5) & 0x1F; b = (c >> 10) & 0x1F; }

// BLDALPHA: "I = MIN(31, I1st*EVA + I2nd*EVB)" per-channel, EVA/EVB in 16ths.
static u16 blendAlpha(u16 c1, u16 c2, int eva, int evb)
{
	int r1, g1, b1, r2, g2, b2;
	unpackColor(c1, r1, g1, b1);
	unpackColor(c2, r2, g2, b2);
	int r = (r1 * eva + r2 * evb) / 16; if (r > 31) r = 31;
	int g = (g1 * eva + g2 * evb) / 16; if (g > 31) g = 31;
	int b = (b1 * eva + b2 * evb) / 16; if (b > 31) b = 31;
	return packColor(r, g, b);
}
// BLDY: brighten "I = I1st + (31-I1st)*EVY", darken "I = I1st - I1st*EVY".
static u16 blendFade(u16 c, int evy, bool toWhite)
{
	int r, g, b;
	unpackColor(c, r, g, b);
	if (toWhite) { r += ((31 - r) * evy) / 16; g += ((31 - g) * evy) / 16; b += ((31 - b) * evy) / 16; }
	else         { r -= (r * evy) / 16;        g -= (g * evy) / 16;        b -= (b * evy) / 16; }
	if (r < 0) r = 0;
	if (r > 31) r = 31;
	if (g < 0) g = 0;
	if (g > 31) g = 31;
	if (b < 0) b = 0;
	if (b > 31) b = 31;
	return packColor(r, g, b);
}

// Layer bit indices, matching BLDCNT's target1/target2 field layout:
// BG0=0, BG1=1, BG2=2, BG3=3, OBJ=4, backdrop=5.
struct Layer { u16 color; int priority; int bit; bool isObj; bool semiTransparent; };

// Composes the final color for one pixel from its front-to-back visible
// layer list (list[0] is frontmost; callers only push layers that already
// passed that pixel's window BG/OBJ enable check) plus this frame's blend
// config. `count` is always >= 1 -- every caller pushes the backdrop last.
static u16 composePixel(const Layer *list, int count, bool effectEnabled, int effect,
                         int target1, int target2, int eva, int evb, int evy)
{
	const Layer &top = list[0];
	// A semi-transparent OBJ over a 2nd-target pixel alpha-blends with it, whatever BLDCNT's effect and the
	// window's effect bit, with neither colour faded (GBATEK; NanoBoyAdvance merge.cc `force_alpha_blend`;
	// mGBA too, except that it blends against a 2nd target already faded as a brighten/darken 1st target).
	// Otherwise it is an ordinary OBJ pixel: brighten/darken only with BLDCNT's OBJ 1st-target bit (NBA, and
	// mGBA when no layer is a 2nd target; GBATEK's "always 1st target" would fade it regardless).
	if (top.isObj && top.semiTransparent && count >= 2 && ((target2 >> list[1].bit) & 1))
		return blendAlpha(top.color, list[1].color, eva, evb);
	if (!effectEnabled || effect == 0) return top.color;
	bool bldTarget1 = (target1 >> top.bit) & 1;
	if (effect == 1) { // alpha blend
		if (!bldTarget1 || count < 2) return top.color;
		const Layer &sec = list[1];
		if (!((target2 >> sec.bit) & 1)) return top.color; // no valid 2nd target below -> draws normally
		return blendAlpha(top.color, sec.color, eva, evb);
	}
	// effect 2 = brighten, 3 = darken -- top layer only, no 2nd-target lookup
	if (!bldTarget1) return top.color;
	return blendFade(top.color, evy, effect == 2);
}

// ---------------------------------------------------------------------
// Scanline compositor
// ---------------------------------------------------------------------
static void renderScanline(int line)
{
	if (line < 0 || line >= GBA_SCREEN_H) return;
	gbaPpuResolveScreen();   // the previous frame's GX rows (and its CPU rows this line may overwrite) first
	u16 dispcnt = io16(IO_DISPCNT);
	u16 *dst = GBA_screen + line * GBA_SCREEN_W;

	if ((dispcnt >> 7) & 1) { // forced blank: white
		for (int x = 0; x < GBA_SCREEN_W; x++) dst[x] = 0x7FFF;
		return;
	}

	int mode = dispcnt & 7;
	u16 backdrop = bgPaletteColor(0);

	bool win0Dc = (dispcnt >> 13) & 1, win1Dc = (dispcnt >> 14) & 1, winObjDc = (dispcnt >> 15) & 1;
	bool windowsActive = win0Dc || win1Dc || winObjDc; // == GXHOT_OBJWIN's condition

	int w0x1 = 0, w0x2 = GBA_SCREEN_W, w1x1 = 0, w1x2 = GBA_SCREEN_W;
	bool win0YIn = false, win1YIn = false;
	u16 winIn = 0, winOut = 0;
	if (windowsActive) {
		windowXRange(io16(IO_WIN0H), w0x1, w0x2);
		windowXRange(io16(IO_WIN1H), w1x1, w1x2);
		int y1, y2;
		windowYRange(io16(IO_WIN0V), y1, y2); win0YIn = win0Dc && line >= y1 && line < y2;
		windowYRange(io16(IO_WIN1V), y1, y2); win1YIn = win1Dc && line >= y1 && line < y2;
		winIn = io16(IO_WININ);
		winOut = io16(IO_WINOUT);
	}

	bool haveObjWinMask = windowsActive && winObjDc;
	bool objWinMaskArr[GBA_SCREEN_W];
	if (haveObjWinMask) memset(objWinMaskArr, 0, sizeof(objWinMaskArr));

	Pixel obj[GBA_SCREEN_W];
	for (int x = 0; x < GBA_SCREEN_W; x++) obj[x] = Pixel{ 0, false, 0, false };
	renderObjLine(line, obj, haveObjWinMask ? objWinMaskArr : nullptr);

	u16 bldcnt = io16(IO_BLDCNT);
	int effect = (bldcnt >> 6) & 3;
	int target1 = bldcnt & 0x3F, target2 = (bldcnt >> 8) & 0x3F;
	u16 bldalpha = io16(IO_BLDALPHA);
	int eva = bldalpha & 0x1F; if (eva > 16) eva = 16;
	int evb = (bldalpha >> 8) & 0x1F; if (evb > 16) evb = 16;
	int evy = io16(IO_BLDY) & 0x1F; if (evy > 16) evy = 16;

	// Per-BG sample cache: filled for whichever BGs this mode actually has
	// active, using the bitmap sampler for modes 3-5's single BG2 layer and
	// the tiled/affine samplers for modes 0-2 -- this lets the priority-
	// sorted composite loop below treat every mode identically instead of
	// special-casing bitmap modes as a separate, narrower path (which is
	// how this looked before window/blend support: three near-duplicate
	// mode3/4/5 blocks each re-deriving the same obj-vs-bg priority rule).
	static Pixel bgLine[4][GBA_SCREEN_W];
	bool bgActive[4] = { false, false, false, false };
	for (int bg = 0; bg < 4; bg++) {
		bool active;
		if (mode >= 3) {
			active = (bg == 2) && ((dispcnt >> 10) & 1);
		} else {
			active = (dispcnt >> (8 + bg)) & 1;
			if (mode == 1 && bg == 3) active = false; // mode 1 has no BG3
			if (mode == 2 && (bg == 0 || bg == 1)) active = false; // mode 2 has no BG0/BG1
		}
		bgActive[bg] = active;
		if (!active) continue;
		if (mode >= 3) {
			for (int x = 0; x < GBA_SCREEN_W; x++) bgLine[bg][x] = sampleBitmapBg2(mode, dispcnt, line, x);
		} else {
			bool affineCapable = (mode == 2) ? (bg == 2 || bg == 3) : (mode == 1 ? bg == 2 : false);
			for (int x = 0; x < GBA_SCREEN_W; x++)
				bgLine[bg][x] = affineCapable ? sampleAffineBg(bg, line, x) : sampleTextBg(bg, line, x);
		}
	}

	// Composite: for each pixel, build the front-to-back visible layer
	// list (OBJ then BG0..BG3 within each priority tier, matching the
	// original last-write-wins draw order this replaces -- OBJ wins ties
	// against a same-priority BG, and lower-indexed BGs win ties against
	// higher-indexed ones), append the backdrop as the always-present
	// bottom layer, then resolve special effects against the top 1-2.
	for (int x = 0; x < GBA_SCREEN_W; x++) {
		WindowMasks wm;
		if (!windowsActive) {
			wm.bg[0] = wm.bg[1] = wm.bg[2] = wm.bg[3] = true;
			wm.obj = true;
			wm.effect = true;
		} else {
			wm = getPixelWindowMasks(x, win0Dc, w0x1, w0x2, win0YIn, win1Dc, w1x1, w1x2, win1YIn,
			                          winObjDc, haveObjWinMask ? objWinMaskArr : nullptr, winIn, winOut);
		}

		Layer list[6];
		int n = 0;
		for (int prio = 0; prio <= 3; prio++) {
			if (wm.obj && obj[x].opaque && obj[x].priority == prio)
				list[n++] = Layer{ obj[x].color, prio, 4, true, obj[x].semiTransparent };
			for (int bg = 0; bg < 4; bg++) {
				if (!bgActive[bg] || !wm.bg[bg]) continue;
				const Pixel &p = bgLine[bg][x];
				if (p.opaque && p.priority == prio)
					list[n++] = Layer{ p.color, prio, bg, false, false };
			}
		}
		list[n++] = Layer{ backdrop, 4, 5, false, false };

		dst[x] = composePixel(list, n, wm.effect, effect, target1, target2, eva, evb, evy);
	}
}

// ---------------------------------------------------------------------
// Deferred-line machinery (see the block comment near the top of the file)
// ---------------------------------------------------------------------
static void gbaLzFlush(int why /*0 reg, 1 data, 2 bail, 3 oos*/)
{
	if (s_lzFlushing || s_lzSeen <= s_lzRendered)
		return;
	s_lzFlushing = true;
	{
		PZ_SCOPE(PZ_GPU_2D);
#ifdef DSLZ_STATS
		{ const int n = s_lzSeen - s_lzRendered; if (why == 0) s_lzStFlushReg += n; else if (why == 1) s_lzStFlushData += n; else if (why == 2) s_lzStFlushBail += n; }
#endif
		(void)why;
		const s32 sx0 = s_affX[0], sx1 = s_affX[1], sy0 = s_affY[0], sy1 = s_affY[1];
		// the live IO block: the per-line scroll / window values and the register epochs are swapped over it
		u8 live[GBA_LZ_IOBLOCK];
		memcpy(live, MMU.GBA_IOREG, GBA_LZ_IOBLOCK);
		int ep = -2;   // epoch currently swapped in (-1 = the live block)
		while (s_lzRendered < s_lzSeen) {
			const int l = s_lzRendered++;
			// the register epoch this line was seen in (see s_lzEpRegs)
			while (s_lzEpCur < s_lzEpCount && s_lzEpEnd[s_lzEpCur] <= l) ++s_lzEpCur;
			int e = s_lzEpCur < s_lzEpCount ? s_lzEpCur : -1;
#ifdef GBA_MUTATE_REGEPOCH
			e = -1;
#endif
			if (e != ep) { memcpy(MMU.GBA_IOREG, e < 0 ? live : s_lzEpRegs[e], GBA_LZ_IOBLOCK); ep = e; }
			// the reference point and matrix in effect for that line (captured in gbaPpuHDrawEnd before its render)
			const GxGbaAffLine &a = g_gbaAffLines[l];
			for (int i = 0; i < 2; ++i) {
				s_affX[i] = a.x[i]; s_affY[i] = a.y[i];
				const u32 pb = i ? IO_BG3PA : IO_BG2PA;
				io16w(pb, (u16)a.pa[i]); io16w(pb + 2, (u16)a.pb[i]); io16w(pb + 4, (u16)a.pc[i]); io16w(pb + 6, (u16)a.pd[i]);
			}
			const GxGbaWinLine &w = g_gbaWinLines[l];
			io16w(IO_WIN0H, w.win0h); io16w(IO_WIN1H, w.win1h); io16w(IO_WIN0V, w.win0v);
			io16w(IO_WIN1V, w.win1v); io16w(IO_WININ, w.winIn); io16w(IO_WINOUT, w.winOut);
			const GxGbaScrollLine &sc = g_gbaScrollLines[l];
			for (int i = 0; i < 4; ++i) { io16w(IO_BG0HOFS + i * 4, sc.hofs[i]); io16w(IO_BG0HOFS + i * 4 + 2, sc.vofs[i]); }
			const GxGbaBlendLine &bl = g_gbaBlendLines[l];
			io16w(IO_BLDCNT, bl.bldcnt); io16w(IO_BLDALPHA, bl.bldalpha); io16w(IO_BLDY, bl.bldy);
			renderScanline(l);
		}
		s_affX[0] = sx0; s_affX[1] = sx1; s_affY[0] = sy0; s_affY[1] = sy1;
		memcpy(MMU.GBA_IOREG, live, GBA_LZ_IOBLOCK);
	}
	g_gbaLazyPend = false;
	s_lzFlushing = false;
}

void gbaPpuLazyBarrier(int data)
{
#if GBA_LAZY_COMPILED && !defined(DSLZ_MUTATE_NOBARRIER)
	if (s_lzFlushing)
		return;
#ifdef DSLZ_STATS
	if (s_lzSeen > s_lzRendered) { if (data) ++s_lzStBarrData; else ++s_lzStBarrIo; }
#endif
	if (!data) {
		// a register write: keep the pre-write IO block for the pending lines not yet in an epoch
		const int from = s_lzEpCount ? s_lzEpEnd[s_lzEpCount - 1] : 0;
		if (s_lzSeen <= from || s_lzSeen <= s_lzRendered)
			return;   // every pending line already has its epoch
		if (s_lzEpCount < GBA_LZ_MAX_EPOCHS) {
			memcpy(s_lzEpRegs[s_lzEpCount], MMU.GBA_IOREG, GBA_LZ_IOBLOCK);
			s_lzEpEnd[s_lzEpCount++] = s_lzSeen;
			return;
		}
	}
	gbaLzFlush(data ? 1 : 0);
#ifndef DSLZ_NODATABAIL
	// after the flush: every line seen so far is rendered with the pre-write data
	if (data && s_lzOn)
		s_lzDataRows = s_lzSeen;
#endif
#else
	(void)data;
#endif
}

bool gbaPpuLazyForceBail()
{
#if GBA_LAZY_COMPILED
	return s_lzOos;
#else
	return false;
#endif
}

int gbaPpuLazyCpuRows()
{
#if GBA_LAZY_COMPILED && !defined(GBA_MUTATE_LZROWS)
	return s_lzDataRows;
#else
	return 0;
#endif
}

static void gbaLzReset()
{
	s_lzOn = false; s_lzOos = false; s_lzFlushing = false;
	s_lzRendered = 0; s_lzSeen = 0; s_lzMode = -1; s_lzDataRows = 0;
	s_lzEpCount = 0; s_lzEpCur = 0;
	g_gbaLazyPend = false; g_gbaLazyOn = false;
}

// ---------------------------------------------------------------------
// Frame/scanline sequencing hooks (called by NDSSystem.cpp's gbaExecFrame)
// ---------------------------------------------------------------------
void gbaPpuBeginFrame()
{
	gbaLzReset();
#if GBA_LAZY_COMPILED
	s_lzOn = gxGbaRenderReady();
	g_gbaLazyOn = s_lzOn;
#endif
	latchAffine(0);
	latchAffine(1);
	// Item 13j: the frame's GX decision now runs at the END OF THE VISIBLE LINES (gbaPpuFrameDecision,
	// called from gbaPpuHDrawEnd(159)), exactly like the DS engines at line 191, so the VRAM / palette /
	// OAM writes of the VBlank period that follows belong to the NEXT frame's trace. The dirty bitmaps
	// are therefore no longer cleared here; gxGbaRenderFrame() clears them once it has consumed them.
	g_gbaFramePlan.bands.beginFrame();
	g_gbaFramePlan.setHot(GXHOT_OBJWIN, false);
	g_gbaFramePlan.setHot(GXHOT_MOSAIC, false);
	g_gbaFramePlan.setHot(GXHOT_BLEND, false);
	// Re-derive the hot flags from the register state already in effect at
	// frame start, rather than leaving them false until (if ever) a layout
	// register happens to be rewritten this frame. gxOnRegisterWritten()
	// alone only *updates* the flags on a write; without this, a frame with
	// no window/mosaic/blend register writes at all -- the common case
	// once a game has set them up and stops touching them -- would report
	// every hot flag false regardless of whether the feature is still
	// genuinely active, silently letting gxGbaRenderFrame() render (and
	// get it wrong) instead of bailing to the CPU compositor. Mid-frame
	// toggles are still caught live by gxOnRegisterWritten()'s own call.
	gxUpdateHotFlags();
	gxSnapshotBandRegs(&g_gbaBandRegs[0]);
}

static void gbaPpuBlitScreen()
{
	u16 *dst = (u16 *)GPU_screen;
	for (int y = 0; y < GBA_SCREEN_H; y++)
		memcpy(dst + y * 256, GBA_screen + y * GBA_SCREEN_W, GBA_SCREEN_W * sizeof(u16));
}

void gbaPpuResolveScreenImpl()
{
	PZ_SCOPE(PZ_2D_READBACK);
	gxGbaReadbackScreen();
	gbaPpuBlitScreen();
}

void gbaPpuEndFrame()
{
	// Stage 1+4 GX path (gx_gba_render.cpp): the frame's GX decision already ran at the end of the
	// visible lines (gbaPpuFrameDecision, item 13j): if GX handled the frame it overwrote GBA_screen
	// with its own result, superseding what the per-scanline CPU compositor would have written; if it
	// bailed, the (deferred, then flushed) CPU-rendered lines already stand. Either way GBA_screen is final here,
	// except that a GX frame's rows may still be only in its copy buffer (g_gbaScreenPending, lazy readback).

	// Blit into GPU_screen (offset 0 = the "main screen" slot the DS side
	// uses -- see MainScreen.offset in GPU.cpp)
	// so the existing screenshot/harness_frame.cpp capture path (which
	// reads GPU_screen directly, expecting its native X-B5-G5-R5 layout)
	// picks up GBA output with no changes of its own. GBA mode never
	// drives the DS GPU_RenderLine() path (NDS_exec's isGBA branch calls
	// gbaExecFrame() instead of the DS scheduler loop), so nothing else
	// writes GPU_screen's first 160 rows while in GBA mode.
	// A GX-handled frame defers both the readback and this blit to gbaPpuResolveScreen().
	if (!g_gbaScreenPending)
		gbaPpuBlitScreen();
#ifdef DSLZ_FRAMECRC
	{
		static u32 s_fcrcFrame;
#ifdef DSLZ_FRAMECRC_STRIDE   // hash every Nth frame only, so the others keep their readback deferred (lazy readback test)
		if (s_fcrcFrame++ % DSLZ_FRAMECRC_STRIDE) return;
		--s_fcrcFrame;
#endif
		gbaPpuResolveScreen();
		u32 h = 2166136261u;
		for (int i = 0; i < GBA_SCREEN_W * GBA_SCREEN_H; ++i) h = (h ^ (u32)(GBA_screen[i] & 0x7FFF)) * 16777619u;
		harness_profile_emitf("fcrc %u %08x", (unsigned)s_fcrcFrame++, (unsigned)h);
	}
#endif
}

// The frame's GX decision, run once the last visible line (159) has passed the hook, i.e. with every
// register / VRAM / palette / OAM write of the visible frame in and none of the VBlank period's yet.
// (It used to run at gbaPpuEndFrame(), after the 68 VBlank lines: a game that updates VRAM/OAM/registers
// in its VBlank handler then had those NEXT-frame writes baked into THIS frame's GX output, one frame
// early relative to the CPU compositor.) See the deferred-lines block comment near the top of the file.
static void gbaPpuFrameDecision()
{
	// GX pass first: the deferred CPU lines it may supersede are only rendered if it bails.
	const bool handled = gxGbaRenderFrame();
#if GBA_LAZY_COMPILED
	// Item 13j: GX handled the frame -> the deferred lines are dropped; it bailed -> render them now.
#ifdef DSLZ_STATS
	if (s_lzOos) ++s_lzStOos;
	if (s_lzDataRows) ++s_lzStDataSplit;
	if (handled && s_lzSeen > s_lzRendered) ++s_lzStDiscard;
#endif
	if (!handled)
		gbaLzFlush(2);
#ifdef DSLZ_STATS
	++s_lzStFrames;
	if ((s_lzStFrames % 30) == 0)
		harness_profile_emitf("gbalz n=%u handled=%u defer=%u eager=%u disc=%u flushreg=%u flushdata=%u flushbail=%u barrio=%u barrdata=%u datasplit=%u oos=%u",
		                      (unsigned)s_lzStFrames, (unsigned)s_lzStHandled, (unsigned)s_lzStDeferred, (unsigned)s_lzStEager, (unsigned)s_lzStDiscard,
		                      (unsigned)s_lzStFlushReg, (unsigned)s_lzStFlushData, (unsigned)s_lzStFlushBail,
		                      (unsigned)s_lzStBarrIo, (unsigned)s_lzStBarrData, (unsigned)s_lzStDataSplit, (unsigned)s_lzStOos);
#endif
	gbaLzReset();
#else
	(void)handled;
#endif
#ifdef DSLZ_STATS
	if (handled) ++s_lzStHandled;
#endif
}

void gbaPpuHDrawEnd(int line)
{
	// perf_zones: this software scanline compositor (BG sampling + OBJ line
	// render, both per-pixel) is the GBA-mode counterpart of the DS side's
	// GPU_RenderLine() call (NDSSystem.cpp, wrapped in the same PZ_GPU_2D
	// zone) -- until this was added it had no zone of its own and fell into
	// PZ_OTHER by default, which is what made an early perf-zones capture of
	// Minish Cap misleadingly show ~95% "other" instead of naming this as
	// the actual cost.
	// Capture this line's affine reference point and matrix before it renders
	// (and before advanceAffine() below moves it on to the next line) -- see
	// g_gbaAffLines' comment.
	if (line >= 0 && line < GBA_SCREEN_H) {
		GxGbaAffLine &af = g_gbaAffLines[line];
		for (int i = 0; i < 2; ++i) {
			af.x[i] = s_affX[i]; af.y[i] = s_affY[i];
			const u32 pb = i ? IO_BG3PA : IO_BG2PA;
			af.pa[i] = (s16)io16(pb); af.pb[i] = (s16)io16(pb + 2); af.pc[i] = (s16)io16(pb + 4); af.pd[i] = (s16)io16(pb + 6);
		}
		// this line's scroll, window and blend state (see gxIsLineRegister): what an on-time render of it reads
		GxGbaScrollLine &sc = g_gbaScrollLines[line];
		for (int i = 0; i < 4; ++i) { sc.hofs[i] = io16(IO_BG0HOFS + i * 4); sc.vofs[i] = io16(IO_BG0HOFS + i * 4 + 2); }
		GxGbaWinLine &w = g_gbaWinLines[line];
		const u16 dcl = io16(IO_DISPCNT);
		w.winEn = dcl & 0xE000;
		w.win0h = io16(IO_WIN0H); w.win1h = io16(IO_WIN1H); w.win0v = io16(IO_WIN0V);
		w.win1v = io16(IO_WIN1V); w.winIn = io16(IO_WININ); w.winOut = io16(IO_WINOUT);
		const bool ow = (dcl >> 15) & 1;   // the OBJ window mask also reads OBJ enable / mapping / BG mode / MOSAIC
		w.objDc = ow ? (dcl & 0x1047) : 0;
		w.mosaic = ow ? io16(IO_MOSAIC) : 0;
		GxGbaBlendLine &bl = g_gbaBlendLines[line];
		bl.bldcnt = io16(IO_BLDCNT); bl.bldalpha = io16(IO_BLDALPHA); bl.bldy = io16(IO_BLDY);
	}
#if GBA_LAZY_COMPILED
	if (line >= 0 && line < GBA_SCREEN_H) {
		bool defer = false;
		if (s_lzOn && line != s_lzSeen) {
			// lost sync: never defer again this frame (whatever is pending stays exact)
			gbaLzFlush(3);
			s_lzOn = false; g_gbaLazyOn = false;
		}
		if (s_lzOn) {
			// Hook-time out-of-scope detection: state the GX path cannot reproduce (or reproduces from
			// frame-end state only) on this line. Latched; the rest of the frame renders eagerly and GX
			// is forced to bail so the CPU result stands.
			const u16 dc = io16(IO_DISPCNT);
			const int md = dc & 7;
			if (s_lzMode < 0) { s_lzMode = md; s_lzDc0 = dc; }
			// Only the BG enables (bits 8-11) and the WIN0/WIN1 enables (13/14) are replayed per band by the
			// GX path; every other DISPCNT bit (mode, frame select, OBJ mapping, OBJ enable, forced blank,
			// OBJ window enable) is read once from the frame-final value, so a mid-frame change of any of
			// them cannot be reproduced. The OBJ window itself is drawn by GX (gxWinPrepare's mask).
			// MOSAIC is a layout register (barrier + band snapshot), so mosaic is decided per band by GX.
			if (md > 5 || ((dc ^ s_lzDc0) & 0x90FF) || ((dc >> 7) & 1))
				s_lzOos = true;
			defer = !s_lzOos;
#ifdef DSLZ_MUTATE_IGNOREOOS
			defer = true;
#endif
		}
		if (defer) {
			++s_lzSeen;
			g_gbaLazyPend = true;
#ifdef DSLZ_STATS
			++s_lzStDeferred;
#endif
		} else {
			PZ_SCOPE(PZ_GPU_2D);
			gbaLzFlush(3);
#ifdef DSLZ_STATS
			++s_lzStEager;
#endif
			renderScanline(line);
			s_lzRendered = s_lzSeen = line + 1;
		}
	}
#else
	{
		PZ_SCOPE(PZ_GPU_2D);
		renderScanline(line);
	}
#endif
	if (line == GBA_SCREEN_H - 1)
		gbaPpuFrameDecision();
	s_inHblank = true;
	setDispstatFlags(/*vblank*/ line >= GBA_SCREEN_H && line < 227, /*hblank*/ true);   // (not in the last line: GBATEK)
	if (io16(IO_DISPSTAT) & 0x0010) gbaRequestIrq(1 << 1); // HBlank IRQ, on every line (the VBlank ones too)
	if (line < GBA_SCREEN_H) { advanceAffine(0); advanceAffine(1); }
}

// ---------------------------------------------------------------------
// VBlank interrupt (HLE). Delivery mechanics (why this is a BIOS-IRQ-
// trampoline stand-in, not a real ARM-level IRQ exception, and what that
// does/doesn't cover) now live in gba_irq.cpp's gbaRequestIrq(), shared
// with the timer and keypad interrupt sources added alongside it (§4.3);
// this function only decides *whether* VBlank should request bit0, which
// stays PPU-local (it depends on DISPSTAT's VBlank-IRQ-enable bit).
// ---------------------------------------------------------------------
static void gbaFireVBlankIrqIfNeeded()
{
	if (!(io16(IO_DISPSTAT) & 0x0008)) return; // VBlank IRQ not enabled at the LCD level
	gbaRequestIrq(1); // bit0 = VBlank
}

void gbaPpuHBlankEnd(int line)
{
	s_inHblank = false;
	s_vcount = (u16)((line + 1) % 228);
	io16w(IO_VCOUNT, s_vcount);
	setDispstatFlags(/*vblank*/ s_vcount >= GBA_SCREEN_H && s_vcount < 227, /*hblank*/ false);
	if (s_vcount == GBA_SCREEN_H) gbaFireVBlankIrqIfNeeded();
	if ((io16(IO_DISPSTAT) & 0x0024) == 0x0024) gbaRequestIrq(1 << 2); // VCount match IRQ (Minish Cap runs its sound driver from it)
}

// GBA savestate support. See gba_ppu.h's comment.
void gbaPpuSaveState(EMUFILE* os)
{
	write32le(1, os); // version
	write16le(s_vcount, os);
	for (int i = 0; i < 2; i++) write32le((u32)s_affX[i], os);
	for (int i = 0; i < 2; i++) write32le((u32)s_affY[i], os);
}

bool gbaPpuLoadState(EMUFILE* is, int size)
{
	gbaLzReset();   // item 13j: a loaded state abandons any deferred lines
	gbaPpuMarkAllDirty();   // the GVRM/GPAL/GOAM chunks were copied in untracked
	u32 version;
	if (!read32le(&version, is)) return false;
	if (version != 1) return false;

	if (!read16le(&s_vcount, is)) return false;
	for (int i = 0; i < 2; i++) { u32 v; if (!read32le(&v, is)) return false; s_affX[i] = (s32)v; }
	for (int i = 0; i < 2; i++) { u32 v; if (!read32le(&v, is)) return false; s_affY[i] = (s32)v; }
	return true;
}
