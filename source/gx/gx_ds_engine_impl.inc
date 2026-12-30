// ---------------------------------------------------------------------------
// gx_ds_engine_impl.inc -- the DS 2D GX compositor body, compiled TWICE (queue item
// 13): once as Engine B (gx_ds_engineb_render.cpp,
// GXDS_CORE 1, the original tasks 7-11 code) and once as Engine A
// (gx_ds_enginea_render.cpp, GXDS_CORE 0). The two TUs each get their own copy of
// every file-static below (plane / sprite caches, band plan, dirty gates, TLUT owner
// table, EFB readback buffers), which is what makes "band tracking and read-set
// dirty gating per engine" true by construction; the only symbols the two share are
// the GX hardware itself (EFB, the 16 TLUT names -- Engine B owns GX_TLUT11-15,
// Engine A GX_TLUT6-10 -- and the vidmutex-serialized FIFO) and MMU/GPU state.
// The wrapper defines, before including this file:
//   GXDS_CORE   0 = Engine A (MainScreen, DISPCNT A, BG/OBJ VRAM ABG/AOBJ, ExtPal[0])
//               1 = Engine B (SubScreen,  DISPCNT B, BBG/BOBJ, ExtPal[1])
//   GXDS_API(n) the public entry-point name for `n`
//   GXDS_PLAN / GXDS_REGS   the two exported globals (frame plan, band regs)
//   GXDS_TAG    the harness-profile line prefix ("dsa" / "dsb")
//   GXDS_FORCE_CPU   defined when this engine must always bail (test hook)
// Everything Engine-A-specific (3D layer, capture, DISPCNT char/screen base) is under
// `#if GXDS_CORE == 0`, so the Engine B build is the pre-task-13 code plus a
// mid-frame screen-swap bail.
// ---------------------------------------------------------------------------
#include "gx_ds_engineb_render.h"
#include "gx_ds_enginea_render.h"
#include "gx_color.h"
#include "gx_swizzle.h"
#include "gx_texformat.h"
#include "gx_fallback_log.h"
#include "../GPU.h"
#include "../MMU.h"
#if GXDS_CORE == 0
#include "../skip3d.h"
#include "../mem_opt.h"
#include "../gfx3d.h"    // gfx3d_convertedScreen / g_gfx3dRenderSeq (Engine A's 3D layer input)
#include "gx_ds_3d_render.h"   // task 13e: GX geometry pass
#endif
#include "gx_ds_present.h"     // Task directpresent
#include "gx_hires.h"
#include "gx_fence.h"          // Task gpu-overlap
#include "gx_tlut.h"
#include "../NDSSystem.h"
#include "../perf_zones.h"
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <malloc.h>
#include <string.h>
#include <stdio.h>
#include <algorithm>
#include <stddef.h>
#include "../harness/harness_profile.h"   // sets HARNESS_PROFILE_SINK when the lines go anywhere (no-op stubs otherwise)
// -DDSB_STATS's per-band / per-frame debug dumps (planband, mask3d, transdbg, ...) are
// harness investigation aids; the -DDIIS_GXSTATS hardware log keeps only the
// periodic counter lines (Task hw-measure).
#if defined(DSB_STATS) && !defined(DIIS_GXSTATS)
#define DSB_STATS_DBG 1
#endif
#include "gx_mask.h"
#include "gx_rendermode.h"

// Test hooks (compile-time only, zero cost when undefined):
//  -DDSB_FORCE_CPU : Engine B's RenderFrame always bails, so the CPU compositor
//                    renders every frame. The A/B reference for byte-comparing the GX
//                    path against GPU.cpp. -DDSA_FORCE_CPU is the same for Engine A
//                    (task 13); the two are independent so an A/B build can force
//                    exactly one engine. The remaining hooks apply to both engines.
//  -DDSB_NOCI      : (task 11) every bake uses the pre-task-11 pre-resolved RGB5A3
//                    format instead of native CI4/CI8+TLUT (the always-available
//                    fallback path for multi-slice extended-palette planes), the A/B
//                    reference for the CI conversion and the memory-saving baseline.
//  -DDSB_MUTATE_TLUTSHARE / -DDSB_MUTATE_TLUTNOBIND : (task 11) mutation checks for
//                    the TLUT-clobber hazard. SHARE: every plane and sprite uses ONE
//                    hardware TLUT slot, loaded at bake time only; NOBIND: per-BG /
//                    shared-OBJ slots but loaded at bake time only (no per-draw
//                    ownership check). The clobber fixture must FAIL under both.
//  -DDSB_STATS     : (needs the harness profile sink) counts engaged vs.
//                    bailed frames, the last bail reason and the BG-type mix
//                    of engaged frames, and emits one line per 30 frames.
static const char *s_whyCpu;   // why this frame, or a line of it, is the CPU's (DSB_WHY)
#ifdef DSB_STATS
static const char *s_dsbWhy = "";
static u32 s_dsbOk = 0, s_dsbBail = 0, s_dsbAffOk = 0, s_dsbAffObjOk = 0, s_dsbDispcnt = 0, s_dsbTypes = 0;
// task 9: engaged-frame counts per feature (window / fade / alpha / semi-transparent OBJ / master brightness)
static u32 s_dsbWinOk = 0, s_dsbFadeOk = 0, s_dsbAlphaOk = 0, s_dsbSemiOk = 0, s_dsbMbOk = 0;
static bool s_dsbFrWin, s_dsbFrFade, s_dsbFrAlpha, s_dsbFrSemi, s_dsbFrMb;
// task 13 (Engine A): engaged frames that drew the 3D layer (bails are visible through the
// last-bail-reason string: "3dtrans" / "3dfade" name the 3D-specific ones).
#ifdef DSB_ABCMP
// -DDSB_ABCMP (needs -DDSB_STATS): in-process A/B. By the time RenderFrame() runs, GPU_screen
// still holds what the CPU compositor rendered for this engine's 192 lines, so the GX result
// can be compared against it on the very same emulated frame (no cross-run non-determinism).
// Per engaged frame: exact (identical), alpha (GX >= CPU, every channel delta <= 2: the
// documented alpha-blend near-exactness), bad (anything else). `mn`/`mp` are the extreme
// per-channel 5-bit deltas (GX - CPU) seen over all frames.
static u32 s_abExact, s_abAlpha, s_abBad, s_abFirstBad;
static int s_abMn, s_abMp;
static u16 s_abCpu[256 * 192];
#endif
static u32 s_dsbCapGx;   // Task gxfast-capture: frames whose capture ran on the GX composite (Engine A)
static u32 s_dsbMbSat;   // Task mbsat: frames drawn as constant saturated-MASTER_BRIGHT lines (gxDsBSatFrame)
static u32 s_dsbDispOff; // Task dispmode: display-off frames drawn as constant lines (gxDsBOffFrame)
static u16 s_dsbMosaicOr;      // task 44: OR of every MOSAIC value seen on a traced line (emitted as `mos=`)
static char s_dsbNote[192];   // free-form detail for the last bail (blendunder: the layer/target sets)
static u32 s_dsb3dOk = 0, s_dsb3dEnabled = 0;   // engaged frames drawing the 3D layer / frames with BG0_3D+BG0 enabled (any outcome)
static bool s_dsbFr3d, s_dsb3dSeen;
// bail-reason histogram (why -> frames), emitted as the `<tag>w` line
static struct { const char *why; u32 n; } s_dsbWhyHist[24];
// task 10: bake counters (every real texture bake, per BG plane / per OAM index; the
// *Fx counters are the brighten/darken variants) and, from the SAME run, how many bakes
// the pre-task-10 coarse gate (any Engine-B-visible VRAM write / any palette write /
// any OAM write / bank remap => re-bake every enabled plane and visible sprite) WOULD
// have done, so before/after is measured on identical inputs.
static u32 s_dsbBgBake[4], s_dsbBgFxBake[4], s_dsbObjBake[128], s_dsbObjFxBake[128];
static u32 s_dsbOldBg, s_dsbOldObj, s_dsbStale; // s_dsbStale: -DDSB_VERIFY only (cached texture != fresh bake)
static bool s_dsbOldVramArm; // the old whole-region VRAM flag (BBG/BOBJ page writes + bank H LCDC window)
// task 11: texture memory / format accounting (cumulative bakes, live gauge is computed at emit time)
static u32 s_dsbBakeCi, s_dsbBakeRgb, s_dsbBakeFallback, s_dsbTlutLoads;
static u64 s_dsbBakedBytes, s_dsbBakedBytesRgbEquiv;
static u64 s_dsbBakeTicks;   // emulated-timebase ticks spent inside bakes (Dolphin's PPC timing is approximate: indicative only)
// task 23: palette-only TLUT rebuilds (index texture untouched) counted separately from
// a full bake (s_dsbBakeCi/s_dsbBakeRgb above) -- see gxDsBEnsureBgPlane/gxDsBEnsureObjTex.
static u32 s_dsbTlutOnlyBg, s_dsbTlutOnlyObj;
static u64 s_dsbTlutOnlyTicks;
#define DSB_WHY(s_) do { s_dsbWhy = s_whyCpu = (s_); GXFB(why2d[GXDS_CORE] = (s_)); } while (0)
#else
#define DSB_WHY(s_) do { s_whyCpu = (s_); GXFB(why2d[GXDS_CORE] = (s_)); } while (0)
#endif

// main.cpp: re-applies the one-time GX present state InitVideo() sets up
// (viewport / scissor / projection / Z-mode / EFB-copy src+dst / vertex
// format), which this file's own gxDsBSetup2DState() necessarily clobbers.
// See gx_ds_engineb_render.h's "GX present state" deviation note.
extern void GxRestorePresentState(void);
extern GXRModeObj *rmode;   // main.cpp (EFB pixel format choice)
// main.cpp: the mutex already serializing Draw() (emulation thread) against
// draw_thread (video thread). Held across this file's whole GX sequence so
// draw_thread cannot interleave its present quads into the same FIFO while
// Engine B's frame is being composited.
extern mutex_t vidmutex;

GxFramePlan GXDS_PLAN;
GxDsBBandRegs GXDS_REGS[GX_DSB_MAX_BAND_REGS];

// ---------------------------------------------------------------------
// Per-engine fixed addressing constants, all read back out of the CPU
// reference rather than hardcoded from GBATEK:
//  - BG palette   : MMU.ARM9_VMEM + core*ADDRESS_STEP_1KB  (GPU.cpp's
//                   renderline_textBG / GPU_RenderLine_layer backdrop read)
//  - OBJ palette  : MMU.ARM9_VMEM + 0x200 + core*0x400     (GPU.cpp's
//                   _spriteRender 16/256-colour branches)
//  - OAM          : MMU.ARM9_OAM + core*ADDRESS_STEP_1KB   (GPU_Reset)
// with core == GXDS_CORE (0 = A/main, 1 = B/sub). The names keep their pre-task-13
// "DsB" prefix (they are internal to this file).
// The 2KB palette RAM / OAM dirty bitmaps cover BOTH engines' halves; an engine only
// ever records reads inside its own half, so the other engine's writes never dirty it.
// ---------------------------------------------------------------------
static const u32 kDsBBgPalOff  = (u32)GXDS_CORE * 0x400;
static const u32 kDsBObjPalOff = 0x200 + (u32)GXDS_CORE * 0x400;
static const u32 kDsBOamOff    = (u32)GXDS_CORE * 0x400;
// vram_arm9_map page ranges (16KB pages) that back this engine's BG / OBJ windows.
#if GXDS_CORE == 0
#define GXDS_PG_BG  VRAM_PAGE_ABG
#define GXDS_PG_OBJ VRAM_PAGE_AOBJ
#else
#define GXDS_PG_BG  VRAM_PAGE_BBG
#define GXDS_PG_OBJ VRAM_PAGE_BOBJ
#endif

static const int kDsBScreenW = 256;
static const int kDsBScreenH = 192;
// gx_hires.h: EFB pixels per DS pixel of the pass being issued (gxDsAPickScale; Engine B: gxDsHiCapBind). Quads keep their
// 256x192 coordinates and textures their 0..1 ones; only viewports, scissors, EFB copies and the textures
// those copies fill know the scale. At 2x such textures get memory for 2x in both directions.
static int s_hx = 1, s_hy = 1;
#if GXDS_CORE == 0
static const char *s_why1x;   // why this frame is a 1x one (gxHiNote), NULL: nothing said so
static int s_hiPx;            // EFB pixels per DS pixel of the picture presented, 0: a constant one, or the CPU's
static bool s_hiAny3d;        // it shows the 3D layer
#define HI_WHY(s_) do { s_why1x = (s_); GXFB(why1x = (s_)); } while (0)
#endif
static inline u32 gxDsBScrArea() { return s_hx * s_hy > 1 ? 4 : 1; }
static inline void gxDsBViewport() { GX_SetViewport(0, 0, (f32)(kDsBScreenW * s_hx), (f32)(kDsBScreenH * s_hy), 0, 1); }
static inline void gxDsBScissor(int x, int y, int w, int h) { GX_SetScissor(x * s_hx, y * s_hy, w * s_hx, h * s_hy); }
static inline void gxDsBCopySrc() { GX_SetTexCopySrc(0, 0, kDsBScreenW * s_hx, kDsBScreenH * s_hy); }
static inline void gxDsBCopyDst(u32 fmt) { GX_SetTexCopyDst(kDsBScreenW * s_hx, kDsBScreenH * s_hy, fmt, GX_FALSE); }

// ---------------------------------------------------------------------
// Colour helpers. Local duplicates of gx_gba_render.cpp's, deliberately not
// shared through a header for the same reason that file gives: the CPU
// reference (GPU.cpp here) stays the independently-verified implementation
// this file's output is matched against, not a library it builds on.
// ---------------------------------------------------------------------
// Task 9: DS brighten/darken tables, per 5-bit channel, built with the SAME float
// expression GPU.cpp's GPU_InitFadeColors() uses (`c + (31-c)*i/16` for
// brighten, `c - c*i/16` for darken, truncated by the bitfield store), so a
// baked fade texel is exactly the CPU's fadeInColors/fadeOutColors entry.
// GPU.cpp's tables are per whole 15-bit colour but every channel is independent.
static u8 s_fadeUp[17][32], s_fadeDown[17][32];
static bool s_fadeTablesInit = false;
static void gxDsBInitFadeTables()
{
	if (s_fadeTablesInit) return;
	for (int i = 0; i <= 16; i++) {
		float idiv16 = ((float)i) / 16;
		for (int c = 0; c < 32; c++) {
			s_fadeUp[i][c]   = (u8)(c + ((31 - c) * idiv16));
			s_fadeDown[i][c] = (u8)(c - (c * idiv16));
		}
	}
	s_fadeTablesInit = true;
}
static inline u16 gxDsBFadeColor(u16 c, int mode /*2 up, 3 down*/, int lvl)
{
	const u8 *t = (mode == 2) ? s_fadeUp[lvl] : s_fadeDown[lvl];
	return (u16)(t[c & 31] | (t[(c >> 5) & 31] << 5) | (t[(c >> 10) & 31] << 10));
}
// The fade (if any) the bake currently in progress applies to every opaque texel
// (BLDCNT brighten/darken as a bake-time transform: exact, since the CPU applies
// the fade to the layer's own colour before it is written).
static int s_bakeFadeMode = 0, s_bakeFadeLvl = 0;
static inline u16 gxDsBOpaqueTexel(u16 ndsColor)
{
	if (s_bakeFadeMode)
		ndsColor = gxDsBFadeColor(ndsColor & 0x7FFF, s_bakeFadeMode, s_bakeFadeLvl);
	return gxPackRGB5A3Opaque(gxExtractBGR555(ndsColor));
}
static const u16 kDsBTransparentTexel = 0; // RGB5A3 alpha sub-format, alpha 0

// RGB5A3 -> DS-native X-B5-G5-R5 (GPU_screen's layout, GPU.h). Exact
// inverse of gxPackRGB5A3Opaque for the opaque sub-format; the alpha
// sub-format branch is defensive only (an opaque backdrop quad is always
// drawn first, so no final EFB pixel is ever transparent).
static inline u16 gxDsBRgb5a3ToNds(u16 v)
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

// ---------------------------------------------------------------------
// Stage 0 state
// ---------------------------------------------------------------------
// True as soon as any visible scanline this frame sees Engine-B state this
// file doesn't implement (see the header's scope list). Latched, never
// cleared mid-frame -- a frame that was ever out of scope stays out of
// scope, since Stage 4 replays the whole frame in one pass.
static bool s_frameOutOfScope = true;   // no scanline seen yet == don't render
static bool s_frameSawLine0 = false;
static GxDsBBandRegs s_lastBandRegs;
// DISPCNT.ExBGxPalette_Enable as seen on this frame's line 0 (see
// gxDsBScanlineOutOfScope); reset at every line 0.
static u8 s_frameExtBgPal = 0;
static u8 s_frameExtObjPal = 0;   // task 11: same, for DISPCNT.ExOBJPalette_Enable
static bool s_frameExtBgPalKnown = false;
// Task kn-perf: DISPCNT.WinOBJ_Enable was set on some visible line of this frame; reset at every
// line 0. gxDsBCollectVisibleObj then gathers the non-empty window sprites (item 44).
static bool s_frameObjWin = false;
// Task 44: OR of the MOSAIC register's BG H/V size byte over this frame's lines; reset at every
// line 0. GPU.cpp's sprite mosaic (mosaicSpriteLine) uses those BG sizes, not the OBJ ones
// (bits 8-15, read by nothing), and returns before touching any pixel or mosaicColors.obj when
// both are 0, so an OAM Mosaic bit only needs the CPU on a frame where this is non-zero.
static u8 s_frameMosaicBg = 0;
static s16 s_mosSize = -1;   // the BG sizes (that low byte) the frame's mosaicked text BGs are drawn with, -1 none yet (gxDsBMosaicOn)
// Task 2d-bails-1: BGxCNT of each BG as first seen enabled this frame (bit n of s_frameBgCntKnown),
// minus the priority (band-tracked) and mosaic (own check) bits: the planes are baked from the
// frame-final value, so a mid-frame change of anything else (char / screen base, size, colour
// mode, wrap / ext-palette slot) cannot be replayed.
static u16 s_frameBgCnt[4];
static u8 s_frameBgCntKnown = 0;
// Task 13: screen offset / (Engine A) DISPCNT base blocks as seen on line 0 of this frame.
static u16 s_frameOffset = 0;
static bool s_frameOffsetKnown = false;
static u8 s_lineBot[kDsBScreenH];      // per line: drawn on the bottom screen (NDS_Screen::offset != 0)
static bool s_frameSplit = false;      // POWCNT1's swap bit changed in the visible frame (the copy is read back, each line to its screen)
#if GXDS_CORE == 0
static u8 s_frameBaseBlocks = 0;
static bool s_frameBaseBlocksKnown = false;
#endif
// Task 9: per-scanline MASTER_BRIGHT mode (0 none, 1 up, 2 down) and factor (0..16).
static u8 s_mbMode[192], s_mbFac[192];
// Task mbsat: lines [0, s_mbSatN) of this frame had a saturated MASTER_BRIGHT, on the screen
// offset line 0 had (s_mbSatOff), with the screen shown and (Engine A) no capture enabled; a
// frame where it reaches 192 is drawn as constant lines (gxDsBSatFrame).
static int s_mbSatN = 0;
static u16 s_mbSatOff = 0;
// Task dispmode: line 0 of this frame was in display mode 0 (display off); every later line must
// be too (else "dispmode0"), and the frame is drawn as constant lines (gxDsBOffFrame).
static bool s_frameDispOff = false;
// Task winfade: per scanline, the `blend1` GPU.cpp's WINDOWED backdrop path tests at that line
// (stale state, see gxDsBLineEndBlend1), and the running value the next line will see.
static u8 s_bdB1[192];
static bool s_b1Run = false;

// ---------------------------------------------------------------------
// Queue item 13j: DEFERRED CPU compositing ("lazy lines").
// ---------------------------------------------------------------------
// The CPU compositor (GPU_RenderLine) used to run for every visible line at its hblank
// because whether GX handles the frame is only known at the end of the frame. It is now
// DEFERRED: the per-line hook (GXDS_API(Scanline)) says "this line's CPU render is deferred"
// (returns true) and NDSSystem.cpp skips GPU_RenderLine for it. The deferred lines are
// [s_lzRendered, s_lzSeen). They are rendered later, by the CPU, only if something needs them:
//  - a BARRIER: any write that could change what a pending line would render (an engine
//    register, palette / OAM of this engine, a VRAM page this engine can see, a VRAMCNT / POWCNT
//    remap) flushes the pending lines BEFORE the write lands, so they are rendered with exactly
//    the state they would have had at their own hblank (gxDsLazy*Barrier, called from MMU.cpp /
//    the shared write funnel). Between two barriers the state is constant, so a deferred line
//    rendered late is byte-identical to one rendered at its own hblank;
//  - the trace says the frame can no longer be handled by GX (out-of-scope state seen at line
//    L): the pending lines are flushed and lines L.. render eagerly;
//  - the frame-end GX decision bails: the pending lines are flushed (frame-end state == pending
//    range state, by the barrier rule) and the CPU result stands.
// If GX handles the frame the pending lines are DISCARDED (never rendered) after replaying the
// few persistent side effects a CPU line pass has (GPU_DiscardDeferredLines: affine reference
// point latch/advance, `blend1` leftover, disp FIFO reset, currLine).
// Lines that cannot be deferred exactly (MOSAIC register != 0: it carries per-pixel state across
// lines/frames) are rendered eagerly, in order, after flushing whatever is pending.
// Task mbsat: a saturated MASTER_BRIGHT line whose GPU_RenderLine skips the layer pass (all but
// Engine A's lines 0 / 191 and capture lines: a "skip line") is deferred too, even once the
// frame is out of scope (as long as no layer-pass line is pending): it has no side effect but
// currLine, so it neither advances s_lzAffRun nor counts for GPU_DiscardDeferredLines' layer
// replay (s_lzFullPend / s_lzSkipPend say which kinds the pending range holds).
static bool s_lzOn = false;       // this frame defers its CPU lines
static int s_lzRendered = 0;      // lines [0, s_lzRendered) are CPU-rendered (eager or flushed) this frame
static int s_lzSeen = 0;          // lines [0, s_lzSeen) have passed the hook; pending = [s_lzRendered, s_lzSeen)
static bool s_lzFlushing = false; // re-entrancy guard (a flushed line's capture write hits the barrier again)
static bool s_lzDataHit = false;  // a data write (VRAM/palette/OAM) hit this engine's read set during the frame
static bool s_lzFullPend = false; // task mbsat: a pending line runs the layer pass
static bool s_lzSkipPend = false; // ... a pending line is a saturated-MASTER_BRIGHT skip line
static bool s_lzLastSkip = false; // ... the last deferred line was one
// Task midframewrite: a palette / OAM write does not flush when it lands. The first one since the
// last line hook saves this engine's 1 KB half of that region (the data every pending line was
// deferred with) and later writes before the next hook land freely. At the next hook (or any flush
// before it) the half is compared with its snapshot: equal = the writes put back what was there
// (LEGO Indiana Jones rewrites a bitmap sprite's attr2 alpha 0 -> 15 -> 0 in one hblank on most
// frames), so no line can see them and the frame stays on GX; different = the old midframewrite
// path, with the pending lines rendered from the snapshot (swapped in for the flush, then back).
// Exact: between two hooks no line is rendered and nothing else reads these halves.
static u8 s_lzSnap[2][0x400];     // [0] palette (BG + OBJ), [1] OAM, this engine's half
static u8 s_lzSnapPend = 0;       // bit r: s_lzSnap[r] holds the region as of the last hook
// Task midframewrite-oam: an OAM change found at a hook is not a bail when it only touches attr0-2
// (bytes 0-5; bytes 6-7 are affine parameters other sprites read). Each changed entry is logged as
// an event (the hook's line L: lines < L saw `old`, lines >= L see `nu`). A flush renders every
// pending line with the entry values of its own line. At frame end gxDsLzOamPick chooses, per
// logged entry, the one value E whose GX drawing equals what the lines showed: each value v_m held
// over lines I_m either equals E or has no row in I_m while E has none there either (LEGO Indiana
// Jones blinks a sprite's alpha at line ~187 after its rows 24-39 are drawn: E = the old value).
// The GX pass draws with E swapped into OAM; no E = the old midframewrite bail. Exact: a sprite
// only reaches the lines its rows cover, and these entries feed nothing else.
struct GxDsLzOamEv {
	u8 line, idx;                      // the hook's line L, the OAM entry (0-127)
	u8 old[6], nu[6];                  // attr0-2 before / from line L
};
enum { kLzMaxOamEvs = 32 };
static GxDsLzOamEv s_lzOamEv[kLzMaxOamEvs];
static int s_lzOamEvN = 0;
static u8 s_lzOamSave[kLzMaxOamEvs][6];   // the live values while gxDsLzOamPick's are swapped in
static u8 s_lzOamPickIdx[kLzMaxOamEvs];
static int s_lzOamPickN = 0;
// Task census (GxFast only): a BG / OBJ VRAM write this engine can see, inside the visible frame,
// is a data barrier (flush + the `midframewrite` bail: the lines before it saw the old data, the
// GX pass bakes the frame-final data). In GxFast the writes that all land between two line hooks
// (one burst, after line s_lzVramBurst - 1) land without a flush and the frame stays on GX: the
// lines above the burst then show the post-burst VRAM, i.e. what the next frame shows if nothing
// else changes (Pokemon Black 2's intro DMAs a whole 96 KB direct-colour bitmap BG mid-frame
// every 4th frame). Bounded: only those lines, only that frame, and only when this engine had no
// mid-frame VRAM write in the 2 frames before (so a game that splits the screen with a VRAM
// write at the same line every frame or every other frame stays exact after its first frame), no
// display capture armed and display mode 1 (Engine A). A second burst at another line takes the
// ordinary barrier: the pending lines then render with the first burst's data (same error), the
// rest exact. GxAccurate: always the barrier.
static int s_lzVramBurst = -1;        // the burst's s_lzSeen this frame, -1 none
static u32 s_lzFrameNo = 0;           // line-0 hooks of lazy frames
static u32 s_lzVramHitFrame = 0xFFFFFF00u;   // s_lzFrameNo of the last frame with a mid-frame VRAM write
// Which VRAM the lines already recorded this frame read, in 32-byte granules of MMU.ARM9_LCD. A mid-frame write that
// misses it is no barrier in either render mode: the lines above it look the same with the new data, the lines below
// it see the new data anyway, so the frame-final bake is exact (The Sims 2 unpacks the next frame's sprites into tiles
// no sprite shows yet, and is a line or two late with BG tiles shown further down). Filled only when such a write
// comes, for the lines since the last one, from the band registers and the OAM those lines saw; always a superset
// (whole tiles, whole affine sprites, sprites left or right of the screen, every BG page for an affine / bitmap BG).
static u32 s_lzRead[0xA4000 / 32 / 32];
static u8 s_lzReadBg = 0, s_lzReadObj = 0;   // lines whose BGs / sprites are in it
static bool s_lzReadBad = false;             // not known for this frame
static u32 s_lzReadDc = 0;                   // DISPCNT bits a band does not record, as of line 0
static u64 s_lzReadRows[4];                  // tile rows of each text BG in it, at first column s_lzReadCol
static u16 s_lzReadCol[4];
// Task 2d-bails-1: a write to BGxCNT (IO 0x08-0x0F) or to the colour-effect registers (BLDCNT /
// BLDALPHA / BLDY, 0x50-0x57) does NOT flush. SM64DS's stage sub screen rewrites BLDCNT+BLDALPHA
// and BG2CNT once per game frame around line 55-65, which used to render ~60 deferred lines on the
// CPU every frame (b_cpu ~1 ms/frame on HW) although GX handles the frame (the band tracker
// replays the change). Instead the state the pending lines were deferred with is SAVED -- the raw
// register bytes and every GPU field the writes derive from them (GPU_setBGProp / GPU_setBLDCNT /
// setBLDALPHA / GPU_setBLDY_EVY), copied, not re-derived, so DeSmuME's write quirks (8-bit writes)
// cannot skew it -- with the line it stops applying at. A later flush renders each pending line
// with the state of its own segment and then puts the current state back, so the result is the
// eager one. Exact: those fields are only read by the line pass (DISPCNT, which the derivation
// also reads, and every other write still flush before they land), and GPU_DiscardDeferredLines
// only reads the frame-final state. Bounded: kLzMaxRegSegs writes per frame, then the old flush.
// Task 2d-bails-2: the same for the scroll (0x10-0x1F), affine (0x20-0x3F) and window (0x40-0x4B)
// registers (MOSAIC 0x4C-0x4F still flushes). The affine reference point is a running latch
// (GPU.cpp keeps it in the IO bytes themselves: lineRot/lineExtRot advance it by PB/PD after each
// line, a 16/32-bit BGxX/BGxY write reloads it from affineInfo[]), so the saved BGxX/BGxY bytes are
// only put back where the eager pass would have reloaded them: at the first segment, and at a
// segment that starts at a reload (`reload`); in between the flushed lines advance it themselves.
// 8-bit writes to BGxX/BGxY (DeSmuME pokes the running value without a reload) still flush.
// GPU_DiscardDeferredLines replays the advance from the frame-final latch, so a frame with
// segments puts the latch the eager pass would have left (s_lzAffRun) back after it.
// Task 2d-bails-3: DISPCNT (0x00-0x03) too, with everything GPU_setVideoProp derives from it
// (layer / window enables, display mode + VRAM block, OBJ mapping and boundaries, and through
// GPU_setBGProp the BG types / bases already saved above). A display-mode change to 0/2/3 makes the
// next line out of scope, so the pending (mode 1) lines are flushed there with their own segment.
// The per-line affine advance (gxDsLzAffAdvance) samples LayersEnable / BG_Mode live at each hook,
// so s_lzAffRun follows a mid-frame BG mode / enable change.
struct GxDsLzRegSeg {
	int line;                          // this state applied to pending lines < line
	u8 ioDc[4];                        // IO 0x00-0x03 (DISPCNT)
	// GPU_setVideoProp's outputs (GPU_resortBGs's LayersEnable included)
	BOOL layersEn[5];
	u8 winEn[3];                       // WIN0_ENABLED, WIN1_ENABLED, WINOBJ_ENABLED
	u8 dispMode, vramBlock, sprBoundary, sprBMPBoundary;
	u8 *vramAddr;
	u32 sprEnable;
	int sprMode;                       // GPU::spriteRenderMode
	u8 io[0x48];                       // IO 0x08-0x4F (BGxCNT, BGxHOFS/VOFS, BG2/BG3 affine, WINxH/V, WININ/OUT, MOSAIC)
	u8 ioBld[8];                       // IO 0x50-0x57 (BLDCNT, BLDALPHA, BLDY, unused)
	u32 affInfo[2][2];                 // GPU::affineInfo (the line-0 / write reload source)
	u8 reload;                         // latches reloaded where this segment starts: 1 BG2X, 2 BG2Y, 4 BG3X, 8 BG3Y
	u8 win[16];                        // the window setters' outputs: WIN0H0 .. WINOBJ_SPECIAL
	// GPU_setBGProp's outputs
	u8 prioBGs[NB_PRIORITIES][NB_BG], prioNb[NB_PRIORITIES];
	u32 bmpLarge[4], bmp[4], tile[4], map[4];
	u8 extPalSlot[4];
	u32 size[4][2];
	BGType types[4];
	u8 bgPrio[4];
	// the colour-effect setters' outputs
	u16 bldcnt;
	u8 eva, evb, evy;
	int fnBck, fn3d, fnSpr;
	GPU::TBlendTable *table;
};
enum { kLzMaxRegSegs = 4 };
static GxDsLzRegSeg s_lzSeg[kLzMaxRegSegs];
static int s_lzSegN = 0;
// Task kn-perf / nsmb-slow: a write that only touches the scroll and affine registers (0x10-0x3F; DeSmuME
// derives nothing from them but affineInfo[]) is saved as a compact entry instead: its line, reloads,
// those 48 bytes and affineInfo[]. Its full state is that of the next full segment (or the flush-time
// state) with those values, since only they change between the two (any other write merged into a compact
// entry's line converts it to a full segment first). NSMB rewrites BG1HOFS every line (HDMA), its end-of-level
// scene the whole BG3 matrix and reference point, which used to hit the 4-segment cap and render all
// 192 Engine A lines on the CPU although GX handles the frame.
// s_lzEnt lists every segment in line order; full = index into s_lzSeg, or -1 for a compact one.
struct GxDsLzSegEnt {
	s16 line;
	s8 full;
	u8 reload;
	u8 geo[0x30];                      // IO 0x10-0x3F (compact entries)
	u32 affInfo[2][2];                 // GPU::affineInfo (compact entries)
};
enum { kLzMaxSegEnts = 192 };
static GxDsLzSegEnt s_lzEnt[kLzMaxSegEnts];
static int s_lzEntN = 0;
static u8 s_lzSegReloadPend = 0;   // latches reloaded by absorbed writes since the last segment was saved
static u8 s_lzAffReloadHook = 0;   // ... since the last scanline hook (see gxDsLzAffHook)
static s32 s_lzAffRun[2][2];       // BG2/BG3 latch (x, y) the eager pass would have at line s_lzSeen
extern u32 g_gxDsLazyPend;       // gx_ds_engineb_render.cpp: bit `core` = this engine has pending lines
extern u32 g_gxDsLazyOn;          // bit `core` = this engine is inside a lazy frame (data-write bail window)
#ifdef DSLZ_STATS
static u32 s_lzStFrames, s_lzStDeferredLines, s_lzStFlushRegLines, s_lzStFlushDataLines, s_lzStFlushBailLines,
           s_lzStFlushOosLines, s_lzStDiscardFrames, s_lzStEagerLines, s_lzStBarrierIo, s_lzStBarrierData, s_lzStDataBail, s_lzStRegSeg;
// Task midframewrite: palette / OAM snapshots taken, and how many of them the next hook found unchanged.
static u32 s_lzStSnap, s_lzStSnapSame;
// Task midframewrite-oam: OAM entry changes logged as events, frames GX drew with picked values.
static u32 s_lzStOamEv, s_lzStOamPick;
// Task census: frames whose mid-frame VRAM burst GxFast drew from frame-final VRAM (s_lzVramBurst).
static u32 s_lzStVramBurst;
// Mid-frame VRAM writes no recorded line reads (gxDsLzVramUnseen).
static u32 s_lzStVramUnseen;
// Task 2d-bails-2: register barriers with pending lines by IO offset (0x7C = POWCNT1), and segment-cap hits.
static u32 s_lzStIoOff[0x80], s_lzStIoOffLines[0x80], s_lzStSegCap;
// Task 2d-bails-3: DISPCNT writes with lines pending: count, same-value count, OR of the changed bits.
static u32 s_lzStDcW, s_lzStDcSame, s_lzStDcXor, s_lzStDcPre;
static bool s_lzStDcPend;
#endif

// vram_arm9_map (MMU.h) page ranges that back Engine B's BG and OBJ
// windows. VRAM_ARM9_PAGES is 512 16KB pages covering 0x06000000-0x067FFFFF,
// split by MMU.h's VRAM_PAGE_* constants into ABG[0,128) BBG[128,256)
// AOBJ[256,384) BOBJ[384,512). A VRAMCNT rewrite can repoint those pages
// with no write ever landing in VRAM, so the map itself is part of the
// rebake dependency set.
static u8 s_bankMapCopy[256];
static bool s_bankMapCopyValid = false;

static bool gxDsBBankMapChanged()
{
	u8 cur[256];
	memcpy(cur, vram_arm9_map + GXDS_PG_BG, 128);
	memcpy(cur + 128, vram_arm9_map + GXDS_PG_OBJ, 128);
	// Task 8: Engine B's four extended-BG-palette slot pointers
	// (MMU_VRAMmapControl repoints them on a VRAMCNT_H write).
	static u8 *s_extPalCopy[4];
	bool extChanged = false;
	for (int i = 0; i < 4; ++i)
		if (s_extPalCopy[i] != MMU.ExtPal[GXDS_CORE][i]) { extChanged = true; s_extPalCopy[i] = MMU.ExtPal[GXDS_CORE][i]; }
	// Task 11: the extended OBJ palette pointer (VRAMCNT_I). Only slot [0] is ever read
	// (PaletteIndex*0x200 <= 0x1E00+0x200 < 8KB).
	static u8 *s_extObjPalCopy;
	if (s_extObjPalCopy != MMU.ObjExtPal[GXDS_CORE][0]) { extChanged = true; s_extObjPalCopy = MMU.ObjExtPal[GXDS_CORE][0]; }
	if (s_bankMapCopyValid && !extChanged && memcmp(cur, s_bankMapCopy, sizeof(cur)) == 0)
		return false;
	memcpy(s_bankMapCopy, cur, sizeof(cur));
	s_bankMapCopyValid = true;
	return true;
}

#if GXDS_CORE == 0
// 3D-frame skipping (gxDsEngineA3dHoldOk): the 3D frame the last composited frame showed, where its
// layer was (gxDsA3dLayerSig) and on which screen. Invalid after any frame GX didn't composite.
static struct { bool valid; u32 seq, sig; u8 slot; } s_3dShown;
static u32 s_3dSwapAge;            // frames since Engine A last changed screens
static u32 s_3dGapAge;             // frames since the last one without the 3D layer
u32 g_gxDsCapAge = 0;
static const u32 k3dHoldAge = 8;   // quiet frames wanted since a capture / a screen swap
// Task 13: Engine A's 3D-layer input (see "the 3D layer as a composited input texture" below)
struct GxDsA3dTex {
	GXTexObj texObj;
	void *texData;
	u32 texDataCap;
	bool valid;
	u32 seq;       // g_gfx3dRenderSeq this texture was baked from
	u16 cfgFx;
	u8 sx, sy;     // its scale (gx_hires.h): 256 sx x 256 sy texels; 0: not laid out yet
};
static GxDsA3dTex s_3d, s_3dFx;
// ("3D at its real priority"): the GX geometry pass's own
// output, EFB-copied (RGB5A3, same 256x256 layout as s_3d) and drawn in BG0's slot like s_3d
// when the 3D layer is not frontmost/untargeted (gxDsA3dRenderGeomTex). texData is the copy
// target (memalign'd, never CPU-written after init); only texObj/texData are used.
static GxDsA3dTex s_3dGx;
#ifndef DSA_GXTEX_DIRECTCOPY
// Task gxtex-direct: on hardware the copy goes straight into s_3dGxBack (the buffer nothing
// samples) and the two swap, instead of a staging copy + 96 KB CPU move (gxDsA3dRenderGeomTex).
// s_3dGxDirect: decided once (gxDsA3dEnsureGeomTex): off under Dolphin (/dev/dolphin), whose
// GPU-side copy is not the quantized RAM. s_3dGxPending: the front buffer's copy was queued
// with no wait yet (its one CPU reader, gxDsA3dEnsureGeomTexFx, waits first).
static GxDsA3dTex s_3dGxBack;
static bool s_3dGxDirect, s_3dGxDirectSet, s_3dGxPending;
#endif
static bool s_3dTexMode;   // this frame draws s_3dGx in BG0's slot
// Task a3dgeomtex: what s_3dGx.texData holds, so a repeat frame of the same 3D frame skips the
// pass and its copy (gxDsA3dRenderGeomTex). gen: the replayed recording (gxDs3dFastReplayGen);
// bake: s_3dBakeGen of the s_3d background drawn under it.
static struct { bool valid, holes; u32 gen, bake; } s_3dGxKey;
#ifndef DSA_GXTEX_DIRECTCOPY
// Task sm64s-early: the texture-form pass of a new 3D frame drawn at VBlank end instead
// (gxDsEngineA3dEarlyTex), copied into s_3dEarlyBuf; keyed like s_3dGxKey (gen, bake, holes).
// Want: the last compositor frame was a texture-mode frame (gxDsA3dRenderGeomTex ran).
static struct { bool valid, holes; u32 gen, bake; } s_3dEarly;
static u16 *s_3dEarlyBuf;
static u32 s_3dEarlyArea;
static bool s_3dEarlyWant;
#endif
// Task a3dtex-slow: s_3dGx with the BLDCNT brighten/darken of the bands' fade3d runs applied
// (gxDsA3dEnsureGeomTexFx). seq = s_3dGxSerial of the s_3dGx texels it was made from.
static GxDsA3dTex s_3dGxFx;
static u32 s_3dGxSerial;    // bumped whenever gxDsA3dRenderGeomTex rewrites s_3dGx.texData
static u32 s_3dBakeGen;     // bumped by every gxDsA3dEnsureTex bake (any variant)
static u16 *s_3dLinear;            // 256*192: bit15 = present, low 15 = R6G6B6TORGB15 colour
// docs/3d-alpha-gx.md step 4: the readback of this scan key left s_3dLinear unwritten (mode wait,
// gxDsA3dFlagsFromAlpha); gxDsA3dEnsureTex rebuilds it from s_3d's GPU-copied texels on first use.
static bool s_3dLinearLazy;
// docs/3d-alpha-gx.md step 6 (mode gpu): s_3d's texels are the GPU's straight copy and nothing has
// waited for it; the fence that covers it, waited on before the CPU reads them (gxDsA3dLinearFromTex).
static u16 s_3dTexFence;
// Mode gpu: s_3dFx is faded on the GPU from those unsynced texels instead (gxDsA3dGpuFade, issued
// under vidmutex before the bands); set by gxDsA3dEnsureTex, cleared when issued or by the next frame.
static struct { bool pending; u8 mode, lvl; } s_3dFxGpu;
static u16 *s_3dScratch;
static u32 s_3dScratchArea;        // times 128 KB (gxDsA3dScratch)
static const void *s_3dPadBuf;      // the s_3d.texData whose padding rows are zero in memory (MO_PADSKIP; compared only)
static u8  s_3dLineTrans[192];     // line has a texel with alpha 1..30
static u8  s_3dLineHole[192];      // line has a texel with alpha 0 (the 3D layer does not cover the whole line)
static u32 s_3dScanSeq;             // (g_gfx3dRenderSeq << 1), or (clear generation << 1) | 1 for a clear-only scan (gxDsA3dScan): the key every 3D texture is baked against
static bool s_3dScanValid;
// Task scan-feed: set while gxDsA3dScan resolves the deferred raster, so the GX readback
// (gxDsEngineA3dReadback) does that scan and the s_3d bake itself (gxDsA3dFeed*), keyed s_3dFeedKey.
static bool s_3dFeed;
static u32 s_3dFeedKey;
static u8 s_3dAskX, s_3dAskY;       // the scale the last such scan asked for
// Deferred-raster frames (gfx3d_VBlankEndSignal / gxDsA3dScan): when set, the 3D layer
// is read as a uniform clear-colour texel line instead of gfx3d_convertedScreen.
static bool s_3dClearOnly;
static u8 s_3dClearLine[256 * 4];
// Task clearimage: a clear-only scan of a frame with a rear-plane clear image reads its texels
// (gxDs3dClearImage: 256x192, bit 15 = alpha 31) instead of the uniform line; NULL otherwise.
static const u16 *s_3dClearCi;
static const int k3dW = 256, k3dH = 192;
// The texture is 256 x 256 (rows 192.. transparent padding), NOT 256 x 192: Dolphin's GX_NEAR sampling of a
// non-power-of-two texture through interpolated UVs picks a neighbouring texel on scattered pixels (measured on
// this layer: SM64DS frames with hundreds of one-texel-off pixels at polygon edges; the same fact task 8 found
// for affine planes), while power-of-two heights are byte-exact.
static const int k3dTexH = 256;

// Task 13d: real per-texel alpha (0..31, not collapsed to present/absent) for the
// two-pass translucent-3D-over-mixed-2nd-target technique below. Kept as a separate
// 8-bit (GX_TF_I8, sampled TEXA = I) texture (no quantization loss) rather than trying to
// widen s_3d's RGB5A3 alpha sub-format (only 3 bits / 8 levels there). Built lazily
// -- only when a band actually needs the two-pass draw this frame -- from the same
// gfx3d_convertedScreen buffer gxDsA3dScan() already linearized, keyed the same way
// (g_gfx3dRenderSeq) so it never gets rebuilt more than once per rendered 3D frame.
static void *s_3dAlphaTexData;
static u32 s_3dAlphaTexDataCap;
static u8 s_3dAlphaSx, s_3dAlphaSy;   // its scale
static GXTexObj s_3dAlphaTexObj;
static bool s_3dAlphaValid;
static u8 *s_3dRbAlpha;   // allocated only while gxDsEngineA3dReadback's RGBA8 readback (`rgba` there) is in use
static u32 s_3dAlphaSeq;
// docs/3d-alpha-gx.md step 3: on an alpha frame textured by the readback (gxDsA3dGpuTexCopy), the
// alpha texture is the pass's own A8 EFB copy, sampled as CI8 through an IA8 TLUT that maps the
// EFB's a6 (index >> 2) to the 8-bit weight the CPU build writes for the alpha the readback
// decodes from it: [0] the transalpha encoding, [1] the fog pass's. s_3dAlphaTlutK: which.
static bool s_3dAlphaCi;   // s_3dAlphaTexObj is that CI8 copy (else the CPU-built I8)
static int s_3dAlphaTlutK;
static GXTlutObj s_3dAlphaTlut[2];
static u16 s_3dAlphaTlutData[2][256] ATTRIBUTE_ALIGN(32);
static const u8 k3dAlphaTlutSlot = GX_TLUT4;   // one of the 3D path's GX_TLUT0..5 (5: gx_ds_present)

// Task 13d: the per-pixel "was the EFB pixel beneath BG0's 3D slot produced by a
// BLDCNT 2nd-target layer" mask (gx_mask.h primitive) plus the scratch EFB corner
// it is built in. One mask is (re)built per (band, window-region) that actually
// needs the two-pass draw -- see gxDsBBuildUnder3DMask() below.
static GXMaskTarget s_3dMask;
static bool s_3dMaskInit;
static int s_3dMaskBand = -1, s_3dMaskCfg = -1;   // which (band,cfg) s_3dMask currently holds; reset every frame

#endif
// The scratch EFB corner the per-pixel 2nd-target masks are built in (s_3dMask above, s_buMask):
// beside the (0,0,256,192) main render corner. The masks are 1x at any scale (2D layers only). Beside a
// 256x384 corner there is still room, a 512x192 one has it beneath; under 512x384 only a strip of 96
// rows is left, so there the mask is built in two halves, one after the other (gxDsBMaskPass).
static u16 k3dMaskEfbX = 256, k3dMaskEfbY = 0;
static int s_maskRow0 = 0, s_maskRow1 = kDsBScreenH;   // the rows of this pass
template <typename F> static void gxDsBMaskPass(GXMaskTarget *mt, int y0, int y1, F draw)
{
	if (s_hx == 1 || s_hy == 1) {
		k3dMaskEfbX = s_hx == 1 ? 256 : 0; k3dMaskEfbY = s_hx == 1 ? 0 : kDsBScreenH;
		s_maskRow0 = 0; s_maskRow1 = kDsBScreenH;
		gxMaskBegin(mt, k3dMaskEfbX, k3dMaskEfbY);
		draw();
		gxMaskEnd(mt, k3dMaskEfbX, k3dMaskEfbY);
		return;
	}
	enum { kHalf = kDsBScreenH / 2 };
	k3dMaskEfbX = 0;
	for (int h = 0; h < 2; ++h) {
		s_maskRow0 = h * kHalf; s_maskRow1 = s_maskRow0 + kHalf;
		if (y1 <= s_maskRow0 || y0 >= s_maskRow1) continue;
		k3dMaskEfbY = (u16)(2 * kDsBScreenH - s_maskRow0);
		gxMaskBegin(mt, k3dMaskEfbX, k3dMaskEfbY);
		draw();
		GX_SetTexCopySrc(k3dMaskEfbX, 2 * kDsBScreenH, kDsBScreenW, kHalf);
		gxCopyEfbToTex((u8 *)mt->texData + s_maskRow0 * kDsBScreenW, kDsBScreenW, kHalf, mt->texFmt, true);
	}
}
// A scissor in the scratch corner, cut to the pass's rows. False: nothing of it there.
static bool gxDsBMaskScissor(int x, int y, int w, int h)
{
	const int ya = std::max(y, s_maskRow0), yb = std::min(y + h, s_maskRow1);
	if (yb <= ya) return false;
	GX_SetScissor(k3dMaskEfbX + x, k3dMaskEfbY + ya, w, yb - ya);
	return true;
}

// Palette RAM and OAM are tracked here (pre-MMU_LCDmap address; they are not remapped).
// VRAM is NOT: it is tracked in LCDC space by gxDsEngineBMarkVram() below, fed by
// MMU.cpp AFTER MMU_LCDmap() resolved the write. Under -DDSB_STATS this still
// evaluates the pre-task-10 whole-region VRAM flag so the log can report what the
// coarse gate would have re-baked on identical inputs.
void GXDS_API(MarkWrite)(u32 adr, u32 size)
{
	switch ((adr >> 24) & 0xF) {
	case 5: // palette RAM, 2KB (Engine A 0x000-0x3FF, Engine B 0x400-0x7FF)
		GXDS_PLAN.palette.markRange(adr & 0x7FF, size);
		break;
#ifdef DSB_STATS
	case 6: {
		u32 page = (adr >> 14) & (VRAM_ARM9_PAGES - 1);
		if ((page >= GXDS_PG_BG && page < GXDS_PG_BG + 128) ||
		    (page >= GXDS_PG_OBJ && page < GXDS_PG_OBJ + 128))
			s_dsbOldVramArm = true;
		else if ((adr & 0x00FFFFFF) >= (GXDS_CORE ? 0x898000u : 0x880000u) && (adr & 0x00FFFFFF) < (GXDS_CORE ? 0x8A0000u : 0x898000u))
			s_dsbOldVramArm = true;
		break;
	}
#endif
	case 7: // OAM, 2KB (Engine A 0x000-0x3FF, Engine B 0x400-0x7FF)
		GXDS_PLAN.oam.markRange(adr & 0x7FF, size);
		break;
	default:
		break;
	}
}

// Task 10: VRAM dirtiness in LCDC space. `off` is a byte offset into MMU.ARM9_LCD
// (== the address MMU_LCDmap() returned minus 0x06000000), 1KB pages, 656 of them
// (0xA4000 bytes, inside GxDirtyBitmap::kMaxPages). Every Engine-B bake read goes
// through MMU_gpu_map(), whose result is a pointer into that same array, so a
// dependency recorded as an LCDC range and a write tagged as an LCDC range meet on
// the same bytes regardless of which ARM9 page / mirror / bank remap either used.
// Task kn-perf: the same trace at 64-byte granularity (one 8bpp tile), read only by the partial
// affine re-bake (gxDsBBakeAffineBgPlanePartial); marked and cleared together with GXDS_PLAN.vram.
enum { kDsBVramChunks = 0xA4000 / 64 };
static u32 s_vramChunk[kDsBVramChunks / 32];
void GXDS_API(MarkVram)(u32 off, u32 size)
{
	GXDS_PLAN.vram.markRange(off, size);
	if (size && off < 0xA4000u) {
		u32 c1 = (off + size - 1) >> 6;
		if (c1 >= kDsBVramChunks) c1 = kDsBVramChunks - 1;
		for (u32 c = off >> 6; c <= c1; ++c) s_vramChunk[c >> 5] |= 1u << (c & 31);
	}
}

// Reset / savestate load rewrite VRAM/palette/OAM without a single MMU write.
static bool s_forceRebakeAll = true;
static void gxDsLzReset();
void GXDS_API(InvalidateAll)()
{
	s_forceRebakeAll = true;
	gxDsLzReset();   // task 13j: a reset / savestate load abandons whatever the frame in flight had pending
#if GXDS_CORE == 0
	s_3dShown.valid = false; g_gxDsCapAge = s_3dSwapAge = s_3dGapAge = 0;
	s_3dScanValid = false; s_3d.valid = false; s_3dFx.valid = false; s_3dGxFx.valid = false;   // task 13: reset / savestate load rewrite gfx3d_convertedScreen
#endif
}

// ---------------------------------------------------------------------
// Task 10: bake read-set recording ("what did this texture actually read?")
// ---------------------------------------------------------------------
// The GBA slice derives each plane's/sprite's dependency ranges from its config
// (charBase + 1024 tiles worst case, whole palette bank, ...). Engine B instead
// RECORDS them while it bakes: every VRAM read the bake makes through
// MMU_gpu_map() is a host pointer into MMU.ARM9_LCD, so the bytes it touched are
// marked in a per-texture LCDC-space page bitmap (same 1KB pages as the write-side
// tracker), and every palette-RAM read is marked in a 32-byte-page palette bitmap.
// A texture is stale iff any recorded page was written since -- exact by
// construction (the tiles the tilemap really references, the 16-colour sub-palettes
// really used, the extended-palette slices really used, the physical bytes a sprite
// row really spans even where it runs off the end of a 16KB page), so nothing has to
// be re-derived and cannot drift from the bake. The config fingerprints (BGxCNT /
// OAM fields / VRAMCNT map) still cover everything that is not a memory byte; the
// tilemap bytes themselves are IN the read-set, so a tilemap edit re-bakes.
static const u32 kDsBLcdcBytes = 0xA4000;                       // sizeof(MMU.ARM9_LCD)
static const u32 kDsBVramPages = kDsBLcdcBytes >> 10;           // 656
static const u32 kDsBVramWords = (kDsBVramPages + 31) / 32;     // 21
struct GxDsBDeps {
	u32 vram[kDsBVramWords];  // LCDC 1KB pages read
	u32 pal[2];               // palette RAM 32B pages read (0x800 bytes = 64 pages; Engine B is 0x400-0x7FF)
};
static GxDsBDeps *s_rec;
static u32 s_recLastPage;
static inline void gxDsBRecBegin(GxDsBDeps *d)
{
	memset(d, 0, sizeof(*d));
	s_rec = d;
	s_recLastPage = ~0u;
}
struct GxDsBRecGuard { ~GxDsBRecGuard() { s_rec = NULL; } };
// Record a read of [host, host+len) where host is an MMU_gpu_map()-derived pointer.
// The read may run past the end of the 16KB page host lies in (a sprite row / an
// affine flat offset continues into the PHYSICALLY next LCDC page, exactly as the
// bake's own pointer arithmetic does), so the span is recorded linearly in LCDC space.
static inline void gxDsBRecVram(const void *host, u32 len)
{
	if (!s_rec || !len) return;
	const u32 off = (u32)((const u8 *)host - (const u8 *)MMU.ARM9_LCD);
	if (off >= kDsBLcdcBytes) return;   // blank page past the end: nothing can ever write it
	u32 last = off + len - 1;
	if (last >= kDsBLcdcBytes) last = kDsBLcdcBytes - 1;
	const u32 p0 = off >> 10, p1 = last >> 10;
	if (p0 == p1 && p0 == s_recLastPage) return;
	for (u32 p = p0; p <= p1; ++p)
		s_rec->vram[p >> 5] |= 1u << (p & 31);
	s_recLastPage = p1;
}
static inline void gxDsBRecPal(u32 off, u32 len)
{
	if (!s_rec || !len) return;
	const u32 p0 = off >> 5, p1 = (off + len - 1) >> 5;
	for (u32 p = p0; p <= p1 && p < 64; ++p)
		s_rec->pal[p >> 5] |= 1u << (p & 31);
}
static bool gxDsBDepsDirty(const GxDsBDeps &d)
{
#ifdef DSB_MUTATE_NODEPS
	(void)d; return false;   // mutation test: a dependency gate that never fires (fixtures must FAIL)
#endif
	if (GXDS_PLAN.vram.anyDirty()) {
		for (u32 w = 0; w < kDsBVramWords; ++w)
			for (u32 b = d.vram[w]; b; b &= b - 1)
				if (GXDS_PLAN.vram.isPageDirty((w << 5) + (u32)__builtin_ctz(b)))
					return true;
	}
	if (GXDS_PLAN.palette.anyDirty()) {
		for (u32 w = 0; w < 2; ++w)
			for (u32 b = d.pal[w]; b; b &= b - 1)
				if (GXDS_PLAN.palette.isPageDirty((w << 5) + (u32)__builtin_ctz(b)))
					return true;
	}
	return false;
}

// Task 23: same as gxDsBDepsDirty(), split into its two independent halves so a caller
// can tell "the recorded VRAM read-set is untouched" from "only the recorded palette
// read-set was written" -- the two are already tracked as separate bitmasks in
// GxDsBDeps (vram[]/pal[]), so this is a read-only decomposition of the existing
// dependency test, not new tracking. A palette-only-dirty cache whose format is `ci`
// (task 11) only needs its TLUT rebuilt (see gxDsBRebuildBgTlut/gxDsBRebuildObjTlut),
// not its index texture re-decoded/re-swizzled/re-uploaded, because the TLUT is the
// entire palette dependency: the index texture never encodes colour, only which
// palette entry a texel names (see gx_ds_engineb_render.h "Native CI4/CI8 + TLUT").
static void gxDsBDepsDirtySplit(const GxDsBDeps &d, bool *vramDirty, bool *palDirty)
{
#ifdef DSB_MUTATE_NODEPS
	*vramDirty = false; *palDirty = false; return;
#endif
	*vramDirty = false;
	if (GXDS_PLAN.vram.anyDirty()) {
		for (u32 w = 0; w < kDsBVramWords && !*vramDirty; ++w)
			for (u32 b = d.vram[w]; b; b &= b - 1)
				if (GXDS_PLAN.vram.isPageDirty((w << 5) + (u32)__builtin_ctz(b))) { *vramDirty = true; break; }
	}
	*palDirty = false;
	if (GXDS_PLAN.palette.anyDirty()) {
		for (u32 w = 0; w < 2 && !*palDirty; ++w)
			for (u32 b = d.pal[w]; b; b &= b - 1)
				if (GXDS_PLAN.palette.isPageDirty((w << 5) + (u32)__builtin_ctz(b))) { *palDirty = true; break; }
	}
}

// A cached texture that is NOT being (re)baked this frame -- disabled plane, invisible
// / parked sprite, fade variant not in use -- must still be dropped when its inputs
// changed, because the dirty bitmaps are cleared every frame (see Stage 1 below).
#ifdef DSB_MUTATE_NOINVAL
#define GX_DSB_DROP_IF_STALE(valid_, bank_, deps_) do { } while (0)   // mutation test: the task-9 hygiene removed
#else
#define GX_DSB_DROP_IF_STALE(valid_, bank_, deps_) do { if ((valid_) && ((bank_) || gxDsBDepsDirty(deps_))) (valid_) = false; } while (0)
#endif

// ---------------------------------------------------------------------
// Caches (Stage 1). Since task 11 a texture is native CI4/CI8 + TLUT (`ci`), or
// RGB5A3 with the palette already resolved where a TLUT cannot express the content
// (direct-colour bitmaps, multi-slice extended-palette planes; see the header's
// "Native CI4/CI8 + TLUT"). Buffers are grown on demand rather than
// allocated at their theoretical maximum, since a DS sub screen very
// commonly uses only 256x256 text BGs and a handful of small sprites.
// ---------------------------------------------------------------------
struct GxDsBBgPlaneCache {
	GXTexObj texObj;
	void *texData;
	u32 texDataCap;
	u16 wpx, hpx;
	bool valid;
	// Task gebake: texData is followed by the plane's tilemap entries as of the last CI bake
	// (one u16 per tile, row-major), so a partial re-bake can tell which entries changed.
	bool entriesOk;
	// Last-baked configuration. The coarse VRAM/palette dirty flags below
	// can't see a pure BGxCNT rewrite (new char/screen base, new colour
	// depth, new size selector) that happens to touch no VRAM or palette
	// byte, so the config this bake was built from is compared explicitly,
	// the same way gx_gba_render.cpp's per-plane gate does.
	u32 cfgTileBase, cfgMapBase;
	u8 cfgColorMode, cfgScreenSize;
	// Task 8 (affine / extended-affine / large-8bpp planes):
	u16 bufW, bufH;    // baked texture size: wpx x hpx for text and wrapping
	                   // affine planes; (wpx+4) x (hpx+4) when a 1-texel
	                   // transparent border (+ pad to a 4-texel block) is baked
	u8 cfgType;        // BGType baked (text and each affine flavour differ)
	u8 cfgWrap;        // BGxCNT overflow-wrap bit at bake time (affine only)
	u32 cfgAuxBase;    // BG_bmp_ram / BG_bmp_large_ram at bake time (bitmap-ish types)
	const u8 *cfgExtPal; // extended-palette slot pointer baked in, NULL if the regular palette was used
	u16 cfgFx;         // task 9: (fadeMode << 8) | level baked in; 0 for the plain variant
	GxDsBDeps deps;    // task 10: the VRAM / palette bytes the last bake read
	// task 11: native CI8 + TLUT. ci == false is the RGB5A3 (pre-resolved) form, used for
	// direct-colour planes, multi-slice extended-palette planes and -DDSB_NOCI builds.
	bool ci;
	u32 texBytes;      // bytes of texData actually used by the current bake
	GXTlutObj tlutObj;
	void *tlutData;    // 256 RGB5A3 entries (512B), owned by this cache, rebuilt by every bake
	u16 tlutEntries;
	// task 23: which 16-colour sub-banks (4bpp text, combined index) / which extended-
	// palette 256-colour slice (single-slice ext text / ext AffineExt_256x16) had at
	// least one opaque texel in the LAST full bake -- exactly gxDsBBakeBgPlane's/
	// gxDsBBakeAffineBgPlane's own local `usedPal`, kept around so a palette-only
	// rebuild (index bytes unchanged, so which banks/slice are referenced cannot have
	// changed either) can rebuild the TLUT without re-walking the tilemap. Unused
	// (0) for the plain-8bpp/plain-affine/bitmap cases, which always TLUT the whole
	// 256-entry bank regardless of usedPal -- see gxDsBRebuildBgTlut().
	u32 usedPal;
	// Task gxfast-engb-ph: a non-wrapping direct-colour bitmap whose sampled texels all lie
	// inside the plane is baked without the transparent border, at its own (power-of-two)
	// size, and only rows [bakeRow0, bakeRow1) of it (gxDsBBakeDirectBitmapRows).
	u8 cfgBorderless;
	s16 bakeRow0, bakeRow1;
	// Task ph-capgpu: texObj is a pending display capture's GX copy (texData untouched), valid for
	// this frame only: always re-checked on the next use.
	bool capBound;
};
static GxDsBBgPlaneCache s_bgPlane[4];
static GxDsBBgPlaneCache s_bgPlaneFx[4]; // task 9: brighten/darken variant of each plane (lazily baked)
static const int kDsBBgPlaneMaxPx = 512; // text BG max (BGSize table, GPU.cpp sizeTab row 1)
static u16 *s_bgBakeScratch;
static u32 s_bgBakeScratchCap; // in u16 elements
// Task 8: an affine/bitmap plane can be up to 1024x1024 (+ transparent
// border/pad), far past the 512x512 text-BG maximum this scratch used to be
// sized for, and most sub screens never need it -- so it grows on demand.
static bool gxDsBEnsureBgScratch(u32 elems)
{
	if (elems <= s_bgBakeScratchCap)
		return s_bgBakeScratch != NULL;
	u16 *n = (u16 *)malloc((size_t)elems * sizeof(u16));
	if (!n) return false;
	free(s_bgBakeScratch);
	s_bgBakeScratch = n;
	s_bgBakeScratchCap = elems;
	return true;
}

struct GxDsBObjTexSlot {
	GXTexObj texObj;
	void *texData;
	u32 texDataCap;
	u16 w, h;
	bool valid;
	// Same reasoning as GxDsBBgPlaneCache's config fingerprint: an OAM
	// rewrite that repoints this slot at a different tile/palette (a
	// different sprite reusing the index) must force a re-bake even if the
	// resulting box size happens to be identical.
	u16 cfgTileIndex;
	u8 cfgPalIndex, cfgDepth, cfgOneDim, cfgBoundary;
	// Task 8: an affine sprite is baked with a 1-texel transparent border
	// (padded to the 4x4 RGB5A3 block) and a plain one without, so which of the
	// two this slot currently holds is part of what a re-bake depends on.
	u16 bufW, bufH;
	u8 cfgBordered;
	u8 cfgBmp;         // task gxfast-engb-ph: a bitmap OBJ (cfgOneDim / cfgBoundary then hold its BMP mode / boundary)
	bool capBound;     // task ph-capgpu: texObj is a pending capture's 256x192 copy, this sprite's window at (capX, capY); this frame only
	u8 capX, capY;
	u16 cfgFx;         // task 9: (fadeMode << 8) | level baked in; 0 for the plain variant
	GxDsBDeps deps;    // task 10: the VRAM / palette bytes the last bake read
	// task 11: native CI4 (16-colour) / CI8 (256-colour) + TLUT. ci == false only under -DDSB_NOCI.
	bool ci;
	u32 texBytes;
	const u8 *cfgExtPal; // extended OBJ palette slice baked in (256-colour sprite under ExOBJPalette_Enable), else NULL
	GXTlutObj tlutObj;
	void *tlutData;    // 16 or 256 RGB5A3 entries, owned by this slot
	u16 tlutEntries;
};
static GxDsBObjTexSlot s_objTex[128];
static GxDsBObjTexSlot s_objTexFx[128]; // task 9: brighten/darken variant of each sprite (lazily baked)
static const int kDsBObjMaxPx = 64;
static u16 *s_objBakeScratch;

// Task 9: one 1-texel backdrop per band (the colour can differ per band under
// BLDY fades, and GX draws read texture memory asynchronously, so the texel of an
// earlier band must not be rewritten while its draw is still queued).
static GXTexObj s_backdropTexObj[GX_DSB_MAX_BAND_REGS];
static GXTexObj s_backdropFxTexObj[GX_DSB_MAX_BAND_REGS];   // task winfade: the band's faded backdrop (2nd half of the data)
static void *s_backdropTexData;

static void *s_copyBackBuf;
// Task ph-swapflicker: s_copyBackBuf is one of two buffers. Each copy goes into the one
// draw_thread does not bind (g_gxDsPresentBound), so the screen it shows keeps last frame's
// content until Draw() rebinds; [1] NULL (no memory): one buffer, gx_ds_present.h's hold.
static void *s_copyBackBufs[2];
static void *s_hiBackBufs[2];   // the same two for a 2x frame (512x384), made on first use
static bool gxDsBHiBufs()
{
	for (int i = 0; i < 2; ++i) {
		if (s_hiBackBufs[i]) continue;
		s_hiBackBufs[i] = memalign(32, 4 * kDsBScreenW * kDsBScreenH * 2);
		if (!s_hiBackBufs[i]) return false;
		DCInvalidateRange(s_hiBackBufs[i], 4 * kDsBScreenW * kDsBScreenH * 2);
	}
	return true;
}
// Task ph-swapflicker: not into the buffer draw_thread still shows (on either screen).
static void gxDsBPickCopyBuf()
{
	void *const *const set = s_hx * s_hy > 1 ? s_hiBackBufs : s_copyBackBufs;
	if (s_copyBackBuf != set[0] && s_copyBackBuf != set[1]) s_copyBackBuf = set[0];
	if ((s_copyBackBuf == g_gxDsPresentBound[0] || s_copyBackBuf == g_gxDsPresentBound[1]) && set[1]) {
		void *other = (s_copyBackBuf == set[0]) ? set[1] : set[0];
		if (other != g_gxDsPresentBound[0] && other != g_gxDsPresentBound[1])
			s_copyBackBuf = other;
	}
}
// Task gpu-overlap (gx_fence.h): fence after this engine's last GX batch (its copy); waited on
// before the CPU next rewrites anything that batch read.
static u16 s_fenceTok;
// The compositor's CPU write to something its own last frame's draws read (a plane, a sprite, a TLUT, a backdrop
// texel, the OBJ window mask). s_lastTok: s_fenceTok as the frame found it; 0 once waited for. A frame that
// rewrites none of them does not wait for the GPU at all.
static u16 s_lastTok;
static void gxDsBWaitLast()
{
#ifndef DSB_MUTATE_NOWAITLAST   // mutation: GX_RACE_CHECK must count it
	if (!s_lastTok) return;
	gxFenceWait(s_lastTok);
#endif
	s_lastTok = 0;
}
#if GXDS_CORE == 0
// The compositor's CPU write to something the GX 3D pass reads or writes (s_3d, s_3dFx, the alpha texture,
// s_3dScratch, a new recording). The pass drawn at VBlank end (gxDsEngineA3dEarlyTex) has its own fence,
// g_gxFence3d; a frame that only shows its picture waits for nothing.
static inline void gxDsA3dWaitPass()
{
#ifndef DSA_A3DWAITPASS_MUTATE   // mutation: no wait (GX_RACE_CHECK must count it)
	gxFenceWait(g_gxFence3d);
#endif
}
#endif
static u16 *s_copyBackLinear;


// ---------------------------------------------------------------------
// Task 11: TLUT hardware-slot budget and clobber protection
// ---------------------------------------------------------------------
// GX has 16 normal TLUT names (GX_TLUT0..15, 256 entries each) shared by every user, and
// binds exactly ONE TLUT per texture object, resolved by *name* when the texture is
// loaded. Engine B reserves FIVE names and no more:
//   GX_TLUT12..GX_TLUT15  BG0..BG3 (a plane's plain and brighten/darken variants share
//                         their BG's name; they are never simultaneously "the" texture)
//   GX_TLUT11             every sprite (128 x plain/fade textures -> one shared name)
// leaving GX_TLUT0..10 for Engine A / the 3D path (the GBA slice uses 0..7 but GBA and DS
// are mutually exclusive). Sharing a name is only safe if the TLUT is (re)loaded whenever
// the draw's owner differs from whoever loaded the name last, so every draw goes through
// gxDsBBindTlut(), which tracks the owner of each name and issues GX_LoadTlut on a change.
// The tracking is reset at the start of every Engine B GX sequence, so nothing assumes a
// TLUT survived from an earlier frame (another engine may have loaded the same name in
// between). A TLUT is 512B / 32B, so a reload is cheap; the ownership check keeps the
// common case (one plane drawn several times, one sprite over several window runs)
// down to a single load.
// Task 13: Engine A takes the disjoint set GX_TLUT6..9 = BG0..3, GX_TLUT10 = sprites,
// leaving GX_TLUT0..5 for the 3D path / toon / fog later; Engine B is unchanged.
#if GXDS_CORE == 0
static const u8 kDsBTlutObjSlot = GX_TLUT10;
static inline u8 gxDsBBgTlutSlot(int bg) { return (u8)(GX_TLUT6 + bg); }
#else
static const u8 kDsBTlutObjSlot = GX_TLUT11;
static inline u8 gxDsBBgTlutSlot(int bg) { return (u8)(GX_TLUT12 + bg); }
#endif
static const GXTlutObj *s_tlutOwner[20];
static inline void gxDsBTlutReset() { memset(s_tlutOwner, 0, sizeof(s_tlutOwner)); }
static inline void gxDsBBindTlut(GXTlutObj *obj, u8 slot)
{
#if defined(DSB_MUTATE_TLUTSHARE) || defined(DSB_MUTATE_TLUTNOBIND)
	(void)obj; (void)slot;   // mutation: the TLUT was loaded at bake time only, no per-draw ownership check
#else
	if (s_tlutOwner[slot] == obj) return;
	gxLoadTlut(obj, slot);
	s_tlutOwner[slot] = obj;
#ifdef DSB_STATS
	++s_dsbTlutLoads;
#endif
#endif
}
// The slot a texture bakes its TLUT name for (the mutation builds collapse it to one).
static inline u8 gxDsBBgSlotFor(int bg)
{
#ifdef DSB_MUTATE_TLUTSHARE
	(void)bg; return kDsBTlutObjSlot;
#else
	return gxDsBBgTlutSlot(bg);
#endif
}
static inline u8 gxDsBObjSlotFor() { return kDsBTlutObjSlot; }
static inline void gxDsBMutantLoad(GXTlutObj *obj, u8 slot)
{
#if defined(DSB_MUTATE_TLUTSHARE) || defined(DSB_MUTATE_TLUTNOBIND)
	gxLoadTlut(obj, slot);   // careless: TMEM at `slot` now holds THIS texture's TLUT until the next bake overwrites it
#else
	(void)obj; (void)slot;
#endif
}

static bool s_initDone = false;

bool GXDS_API(RenderInit)()
{
	if (s_initDone)
		return true;

	// Stage 0 dirty-bitmap sizing. Palette and OAM are each a flat 2KB on
	// the DS (MMU.h: ARM9_VMEM[0x800], ARM9_OAM[0x800]); 32-byte pages give
	// 64 pages each, i.e. 16-colour-sub-palette / 4-OAM-entry granularity --
	// the same proportional choice gbaPpuReset() makes for the GBA's 1KB
	// regions. VRAM (task 10) is tracked in LCDC space: 0xA4000 bytes at 1KB
	// pages = 656 pages (inside GxDirtyBitmap::kMaxPages).
	GXDS_PLAN.palette.init(0x800, 32);
	GXDS_PLAN.oam.init(0x800, 32);
	GXDS_PLAN.vram.init(kDsBLcdcBytes, 1024);
	memset(s_vramChunk, 0, sizeof(s_vramChunk));
	GXDS_PLAN.beginFrame();

	if (!gxDsBEnsureBgScratch((u32)kDsBBgPlaneMaxPx * kDsBBgPlaneMaxPx)) return false;
	// An affine OBJ bakes with a 1-texel transparent border padded up to a power
	// of two (see gxDsBBakeObjTexture), so a 64-texel sprite needs 128x128.
	s_objBakeScratch = (u16 *)malloc((u32)(2 * kDsBObjMaxPx) * (2 * kDsBObjMaxPx) * sizeof(u16));
	if (!s_objBakeScratch) return false;

	for (int i = 0; i < 4; ++i) {
		s_bgPlane[i].texData = NULL;
		s_bgPlane[i].texDataCap = 0;
		s_bgPlane[i].valid = false;
		s_bgPlane[i].tlutData = NULL;
		s_bgPlaneFx[i].texData = NULL;
		s_bgPlaneFx[i].texDataCap = 0;
		s_bgPlaneFx[i].valid = false;
		s_bgPlaneFx[i].tlutData = NULL;
	}
	for (int i = 0; i < 128; ++i) {
		s_objTex[i].texData = NULL;
		s_objTex[i].texDataCap = 0;
		s_objTex[i].valid = false;
		s_objTex[i].tlutData = NULL;
		s_objTexFx[i].texData = NULL;
		s_objTexFx[i].texDataCap = 0;
		s_objTexFx[i].valid = false;
		s_objTexFx[i].tlutData = NULL;
	}

	s_backdropTexData = memalign(32, 2 * 32 * GX_DSB_MAX_BAND_REGS); // 32B = GX minimum texture allocation granularity
	if (!s_backdropTexData) return false;
	memset(s_backdropTexData, 0, 2 * 32 * GX_DSB_MAX_BAND_REGS);
	for (int b = 0; b < GX_DSB_MAX_BAND_REGS; ++b) {
		GX_InitTexObj(&s_backdropTexObj[b], (u8 *)s_backdropTexData + 32 * b, 1, 1, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_backdropTexObj[b], GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
		GX_InitTexObj(&s_backdropFxTexObj[b], (u8 *)s_backdropTexData + 32 * (GX_DSB_MAX_BAND_REGS + b), 1, 1, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_backdropFxTexObj[b], GX_NEAR, GX_NEAR);
	}
	gxDsBInitFadeTables();

	u32 copySz = GX_GetTexBufferSize(kDsBScreenW, kDsBScreenH, GX_TF_RGB5A3, GX_FALSE, 0);
	s_copyBackBuf = s_copyBackBufs[0] = memalign(32, copySz);
	if (!s_copyBackBuf) return false;
#ifndef DSP_MUTATE_SWAPFLICKER
	s_copyBackBufs[1] = memalign(32, copySz);
#endif
	// EFB copy targets: no dirty line of the heap's previous user may be written back over them.
	DCInvalidateRange(s_copyBackBufs[0], copySz);
	if (s_copyBackBufs[1]) DCInvalidateRange(s_copyBackBufs[1], copySz);
	s_copyBackLinear = (u16 *)malloc((u32)kDsBScreenW * kDsBScreenH * sizeof(u16));
	if (!s_copyBackLinear) return false;

	s_initDone = true;
	return true;
}

// ---------------------------------------------------------------------
// Stage 0: per-scanline layout snapshot + scope check
// ---------------------------------------------------------------------
// Per-BG affine running-state prediction (see GxDsBBandRegs's affine block).
// The CPU reference (GPU.cpp lineRot/lineExtRot) advances BGxX/BGxY by PB/PD
// after every line it renders the BG on, and re-latches them from
// affineInfo[] at the start of line 0 / on any reference-point register
// write. A frame whose affine BGs simply follow that recurrence is one band;
// a mid-frame reference-point or matrix rewrite (the classic HDMA
// wave/mode-7 effect) breaks the prediction and starts a new affine sub-run
// (task mkds-2dbails: no longer a band boundary -- MKDS Engine B rewrites the
// matrix on every line for ~20 frames, which overflowed the 64-boundary band
// list). The latch of every line is kept in s_affLine and the lines whose
// prediction broke in s_affBreak; gxDsBDrawAffineBgQuad splits a band's affine
// quad at those lines, which draws exactly what one band per sub-run drew.
struct GxDsBAffPred {
	bool valid;
	s32 x, y;
	s16 pa, pb, pc, pd;
};
static GxDsBAffPred s_affPred[2];
struct GxDsBAffLine {
	s32 x[2], y[2];
	s16 pa[2], pb[2], pc[2], pd[2];
};
static GxDsBAffLine s_affLine[kDsBScreenH];   // BG2/BG3 latch + matrix of every traced line
static u8 s_affBreak[kDsBScreenH];            // bit w: BG(2+w)'s prediction broke at this line

static inline bool gxDsBIsAffineType(u8 t)
{
	return t == BGType_Affine || t == BGType_AffineExt_256x16 || t == BGType_AffineExt_256x1 ||
	       t == BGType_AffineExt_Direct || t == BGType_Large8bpp;
}

// A BG the mode does not have (BG0 / 1 / 3 in mode 6: C.O.P. The Recruit) draws nothing, enabled or not. BG0 as the 3D layer is there in every mode.
static inline bool gxDsBIsNoBg(const GPU *gpu, const _DISPCNT &d, int bg)
{
	return gpu->BGTypes[bg] == BGType_Invalid && !(GXDS_CORE == 0 && bg == 0 && d.BG0_3D);
}

// The BG2/BG3 reference-point latch in effect at `line` (s_lzAffRun), both BGs, every in-scope
// line. Line 0: the CPU re-latches BGxX/BGxY from affineInfo[] inside GPU_RenderLine(l==0), which
// runs AFTER this hook, so the live parms->BGxX still holds last frame's accumulated value here.
// Task 13j: with deferred CPU lines parms only advance when a line is really rendered
// (s_lzRendered lines so far; s_lzRendered == 0 means not even the line-0 latch has run), so with
// nothing pending the value is the parms value as of line s_lzRendered plus (line - s_lzRendered)
// steps of PB/PD. With lines pending (task 2d-bails-2: PB/PD and the latch can change inside the
// pending range, see GxDsLzRegSeg) it is the running value gxDsLzAffAdvance kept for every
// deferred line, or the live parms value where an absorbed write reloaded it since the last hook.
static void gxDsLzAffHook(GPU *gpu, int line)
{
	const bool pending = s_lzSeen > s_lzRendered;
	for (int w = 0; w < 2; ++w) {
		const BGxPARMS *p = w ? &gpu->dispx_st->dispx_BG3PARMS : &gpu->dispx_st->dispx_BG2PARMS;
		s32 x, y;
		if (pending) {
			x = s_lzAffRun[w][0]; y = s_lzAffRun[w][1];
#ifndef DSB_MUTATE_LZAFF   // mutation: ignore mid-range reloads (lz_c28 must then differ)
			if (s_lzAffReloadHook & (1u << (2 * w))) x = p->BGxX;
			if (s_lzAffReloadHook & (2u << (2 * w))) y = p->BGxY;
#endif
		} else {
			const bool fromInfo = (line == 0) || (s_lzRendered == 0);
			const u32 steps = (u32)(line - s_lzRendered);
			x = fromInfo ? (s32)gpu->affineInfo[w].x : p->BGxX;
			y = fromInfo ? (s32)gpu->affineInfo[w].y : p->BGxY;
			if (line != 0) {
				x = (s32)((u32)x + steps * (u32)(s32)(s16)LE_TO_LOCAL_16(p->BGxPB));
				y = (s32)((u32)y + steps * (u32)(s32)(s16)LE_TO_LOCAL_16(p->BGxPD));
			}
		}
		s_lzAffRun[w][0] = x; s_lzAffRun[w][1] = y;
	}
	s_lzAffReloadHook = 0;
}

// A line was deferred: advance s_lzAffRun the way its CPU pass would (the GPU_DiscardDeferredLines rule).
static void gxDsLzAffAdvance(GPU *gpu)
{
	for (int layer = 2; layer < 4; ++layer) {
		if (!gpu->LayersEnable[layer]) continue;
		const u8 t = GPU_mode2type[gpu->dispCnt().BG_Mode][layer];
		if (t != BGType_Affine && t != BGType_AffineExt && t != BGType_Large8bpp) continue;
		const BGxPARMS *p = (layer == 2) ? &gpu->dispx_st->dispx_BG2PARMS : &gpu->dispx_st->dispx_BG3PARMS;
		s32 *r = s_lzAffRun[layer - 2];
		r[0] = (s32)((u32)r[0] + (u32)(s32)(s16)LE_TO_LOCAL_16(p->BGxPB));
		r[1] = (s32)((u32)r[1] + (u32)(s32)(s16)LE_TO_LOCAL_16(p->BGxPD));
	}
}

// Fills `r` with the layout state this scanline is about to be drawn with.
// `affChanged` is set when an enabled affine BG's running state differs from
// what the previous line predicted (it is never set on line 0: line 0 is the
// band-0 baseline by definition).
static void gxDsBSnapshotBandRegs(GPU *gpu, GxDsBBandRegs *r, int line, bool *affChanged)
{
	memset(r, 0, sizeof(*r));
	*affChanged = false;
	s_affBreak[line] = 0;
	const _DISPCNT &d = gpu->dispx_st->dispx_DISPCNT.bits;
	r->bgEnable = (u8)((d.BG0_Enable) | (d.BG1_Enable << 1) | (d.BG2_Enable << 2) | (d.BG3_Enable << 3));
	r->objEnable = (u8)d.OBJ_Enable;
#if GXDS_CORE == 0
	r->bg3d = (u8)(d.BG0_3D ? 1 : 0);   // task 13: BG0 is the 3D layer (GPU.cpp: only for core A)
#endif
	for (int i = 0; i < 4; ++i) {
		r->bgPrio[i] = (u8)gpu->dispx_st->dispx_BGxCNT[i].bits.Priority;
		r->bgType[i] = (u8)gpu->BGTypes[i];
		if (gxDsBIsNoBg(gpu, d, i)) r->bgEnable &= (u8)~(1 << i);
		if (gpu->BGTypes[i] == BGType_Text || (i == 0 && r->bg3d)) {   // (the 3D layer scrolls in mode 6 too)
			r->hofs[i] = (u16)gpu->getHOFS(i);
			r->vofs[i] = (u16)gpu->getVOFS(i);
		}
	}
	if (T1ReadWord((u8 *)&gpu->dispx_st->dispx_MISC.MOSAIC, 0) & 0xFF)
		for (int i = r->bg3d ? 1 : 0; i < 4; ++i)
			if (((r->bgEnable >> i) & 1) && r->bgType[i] == (u8)BGType_Text && gpu->dispx_st->dispx_BGxCNT[i].bits.Mosaic_Enable) r->mos |= (u8)(1 << i);
	// Task 9: window / colour-effect state (see GxDsBBandRegs).
	r->bldcnt = (u16)(gpu->BLDCNT & 0x3FFF);
	r->eva = gpu->BLDALPHA_EVA;
	r->evb = gpu->BLDALPHA_EVB;
	{
		const int fx = (r->bldcnt >> 6) & 3;
		r->evy = (fx == 2 || fx == 3) ? gpu->BLDY_EVY : 0;
		if (gpu->WIN0_ENABLED) {
			r->winEn |= 1;
			r->win0h0 = gpu->WIN0H0; r->win0h1 = gpu->WIN0H1; r->win0v0 = gpu->WIN0V0; r->win0v1 = gpu->WIN0V1;
		}
		if (gpu->WIN1_ENABLED) {
			r->winEn |= 2;
			r->win1h0 = gpu->WIN1H0; r->win1h1 = gpu->WIN1H1; r->win1v0 = gpu->WIN1V0; r->win1v1 = gpu->WIN1V1;
		}
		if (gpu->WINOBJ_ENABLED) {
			r->winEn |= 4;   // task kn-perf: an (empty) OBJ window still selects WINOUT
			r->winObj = gpu->WINOBJ & 0x1F;   // item 44: the OBJ window's own region (s_owMask)
		}
		if (r->winEn) {
			r->winIn0 = gpu->WININ0 & 0x1F; r->winIn1 = gpu->WININ1 & 0x1F; r->winOut = gpu->WINOUT & 0x1F;
			r->winSp = (u8)((gpu->WININ0_SPECIAL ? 1 : 0) | (gpu->WININ1_SPECIAL ? 2 : 0) | (gpu->WINOUT_SPECIAL ? 4 : 0) |
			                ((gpu->WINOBJ_ENABLED && gpu->WINOBJ_SPECIAL) ? 8 : 0));
		}
	}
	for (int w = 0; w < 2; ++w) {
		const int bg = w + 2;
		GxDsBAffPred &pr = s_affPred[w];
		if (!((r->bgEnable >> bg) & 1) || !gxDsBIsAffineType(r->bgType[bg])) {
			pr.valid = false;
			continue;
		}
		const BGxPARMS *p = (bg == 2) ? &gpu->dispx_st->dispx_BG2PARMS : &gpu->dispx_st->dispx_BG3PARMS;
		// GPU.cpp reads the matrix through LE_TO_LOCAL_16 (host-endian fixup);
		// BGxX/BGxY are plain host s32 and are read unswapped, as it does.
		s16 pa = (s16)LE_TO_LOCAL_16(p->BGxPA), pb = (s16)LE_TO_LOCAL_16(p->BGxPB);
		s16 pc = (s16)LE_TO_LOCAL_16(p->BGxPC), pd = (s16)LE_TO_LOCAL_16(p->BGxPD);
		// The latch in effect at `line`: gxDsLzAffHook (run just before this).
		const s32 x = s_lzAffRun[w][0], y = s_lzAffRun[w][1];
		r->affX[w] = x; r->affY[w] = y;
		r->affPA[w] = pa; r->affPB[w] = pb; r->affPC[w] = pc; r->affPD[w] = pd;
		GxDsBAffLine &al = s_affLine[line];
		al.x[w] = x; al.y[w] = y; al.pa[w] = pa; al.pb[w] = pb; al.pc[w] = pc; al.pd[w] = pd;
		if (line != 0 && (!pr.valid || pr.x != x || pr.y != y || pr.pa != pa || pr.pb != pb || pr.pc != pc || pr.pd != pd)) {
			*affChanged = true;
			s_affBreak[line] |= (u8)(1u << w);
		}
		pr.valid = true;
		pr.x = (s32)((u32)x + (u32)(s32)pb);
		pr.y = (s32)((u32)y + (u32)(s32)pd);
		pr.pa = pa; pr.pb = pb; pr.pc = pc; pr.pd = pd;
	}
}

#if GXDS_CORE == 0
// Task gxfast-capture: a capture of Source A's screen (capSrc 0, srcA 0: the composited
// BG + OBJ + 3D line before MASTER_BRIGHT; Phantom Hourglass's dual-screen 3D, every frame)
// stays on the GX compositor in GxFast. Its lines are deferred like any other; when the frame
// is handled the capture unit runs at frame end for the discarded lines on the GX composite
// (gxDsACaptureDiscarded), else the flushed CPU lines capture as before. Not exact (the
// composite is GxFast's, and the bank is written at line 191 instead of line by line, so a
// CPU read of the LCDC bank mid-frame sees the old image), so GxAccurate still bails.
// 3D only (LEGO Indiana Jones, a third of whose frames capture), VRAM and the A+B blends are the same:
// the unit runs for the discarded lines at frame end, with the composite where Source A is the screen
// (gxDsACapScreen), the 3D raster (the GX pass's readback, gfx3d_ensureRendered) or VRAM otherwise.
// The display FIFO as Source B still bails: a DMA feeds it line by line.
static inline bool gxDsACaptureOnGx(GPU *gpu)
{
#ifdef DSA_GXGEOM_MUTATE_CAPBAIL
	(void)gpu;
	return false;   // mutation: the old bail on every armed capture
#else
	if (!gxRenderModeIsFast()) return false;
	if (gxOldDraws() & kGxOldCapture) return gpu->dispCapCnt.capSrc == 0 && gpu->dispCapCnt.srcA == 0;
	return gpu->dispCapCnt.capSrc == 0 || gpu->dispCapCnt.srcB == 0;
#endif
}
// The armed capture reads the composited screen.
// One exception: 3D only where the composite is nothing but an opaque 3D layer (gxDsA3dAlone; LEGO Indiana Jones, every
// second frame of its opening) takes the composite, so no second 3D pass is drawn and read back.
static inline bool gxDsACapScreen(GPU *gpu) { return gpu->dispCapCnt.capSrc != 1 && gpu->dispCapCnt.srcA == 0; }
static bool s_capReady;    // this frame's copy (pre-MASTER_BRIGHT) is readable for the capture
static bool s_capTiled;    // ... still in s_capSrc's RGB5A3 blocks (else s_copyBackLinear)
static const void *s_capSrc;   // s_copyBackBuf, or s_capHalfBuf after a 2x frame (gxDsACapHalf)
static int s_capCopySlot = -1;   // task ph-capgpu: GxDsCapSlot this frame's composite was copied into (-1: eager capture)
static int gxDsCapCopySlot();   // (for a capture that takes the composite, before MASTER_BRIGHT)
static int s_hiCapNew = -1;      // GxDsHiCap this frame's 2x composite was copied into
static int gxDsHiCapNew();
static bool gxDsA3dAlone(int bandCount);
#endif

// Everything this file can't reproduce natively. Checked per scanline (not
// once per frame) precisely because a game can turn any of these on
// mid-frame -- a frame-end-only check would silently render the first half
// of such a frame wrong.
// Text BGs through the mosaic on GX (gxDsBMosaicOn): GxFast.
static inline bool gxDsBMosaicOnGx()
{
#ifdef DSB_MUTATE_MOSAICBAIL
	return false;   // mutation: the old bail
#endif
	return gxRenderModeIsFast() && !(gxOldDraws() & kGxOldMosaic);
}

static bool gxDsBScanlineOutOfScope(GPU *gpu)
{
	const _DISPCNT &d = gpu->dispx_st->dispx_DISPCNT.bits;
#ifdef DSB_STATS
	s_dsbDispcnt = gpu->dispx_st->dispx_DISPCNT.val;
	if (GXDS_CORE == 0 && d.BG0_3D && d.BG0_Enable) s_dsb3dSeen = true;
	s_dsbTypes = (u32)gpu->BGTypes[0] | ((u32)gpu->BGTypes[1] << 4) | ((u32)gpu->BGTypes[2] << 8) | ((u32)gpu->BGTypes[3] << 12);
#endif

	if (gpu->dispMode >= 2) { DSB_WHY(gpu->dispMode == 2 ? "dispmode2" : "dispmode3"); return true; }   // VRAM / FIFO display (Engine A only)
	// Task dispmode: display mode 0 (display off). GPU_RenderLine still runs the layer pass (its side
	// effects are the ordinary deferred-line ones, GPU_DiscardDeferredLines), then overwrites the line
	// with white before MASTER_BRIGHT, so a frame of only such lines is constant whatever the layers
	// say (gxDsBOffFrame) and the layer checks below do not apply (ForceBlank is read by nothing in
	// GPU.cpp). A capture reads the layer pass output, so it bails; a mode 0/1 mix bails too.
	if ((gpu->dispMode == 0) != s_frameDispOff) { DSB_WHY("dispmode0"); return true; }
	if (s_frameDispOff) {
		if (s_frameOffsetKnown && GXDS_SCREEN.offset != s_frameOffset) { DSB_WHY("screenswap"); return true; }
		s_frameOffset = GXDS_SCREEN.offset;
		s_frameOffsetKnown = true;
#if GXDS_CORE == 0
		if (gpu->dispCapCnt.enabled || (gpu->dispCapCnt.val & 0x80000000u)) { DSB_WHY("dispmode0"); return true; }
#endif
		if (!CommonSettings.showGpu.screens[GXDS_CORE]) { DSB_WHY("hidden"); return true; }
		return false;
	}
	if (d.ForceBlank) { DSB_WHY("forceblank"); return true; }
	// Task 13: which physical screen this engine's scanlines land on (POWCNT1 DISPSWAP
	// flips MainScreen.offset / SubScreen.offset). The frame is composited in one pass
	// and written at the frame-final offset, so a swap DURING the visible frame (half the
	// lines on each screen in the CPU reference) has the copy read back and its lines written where
	// they belong: Spirit Tracks slides its map from one screen to the other so.
	if (s_frameOffsetKnown && GXDS_SCREEN.offset != s_frameOffset) {
#if !defined(DSB_MUTATE_SWAPBAIL) && !defined(DSB_ABCMP)
		if (gxOldDraws() & kGxOldSwap)
#endif
			{ DSB_WHY("screenswap"); return true; }
		s_frameSplit = true;
	}
	s_frameOffset = GXDS_SCREEN.offset;
	s_frameOffsetKnown = true;
#if GXDS_CORE == 0
	// Task 13: the display-capture unit writes guest VRAM line by line WHILE the frame
	// renders and reads this engine's own composited lines; a bank it writes may be
	// the very bank a BG/OBJ of this or the other engine reads (the classic dual-3D
	// trick). Baking from frame-final VRAM would not reproduce a line-interleaved
	// read/write, and the capture source (Engine A's composite) has to be the CPU's
	// for an exact result.
	// Armed = the register's enable bit (set by the game, latched into `enabled` at line
	// 0 and cleared after line 191) -- either form bails, except in GxFast for a
	// Source-A-screen capture (gxDsACaptureOnGx).
	if ((gpu->dispCapCnt.enabled || (gpu->dispCapCnt.val & 0x80000000u)) && !gxDsACaptureOnGx(gpu)) { DSB_WHY("capture"); return true; }
	// DISPCNT's 64KB character / screen base blocks (Engine A only) move BG_tile_ram /
	// BG_map_ram; those are baked once from the frame-final value, like ExBGxPalette.
	{
		const u8 bb = (u8)((d.CharacBase_Block << 3) | d.ScreenBase_Block);
		if (s_frameBaseBlocksKnown && bb != s_frameBaseBlocks) { DSB_WHY("basechange"); return true; }
		s_frameBaseBlocks = bb;
		s_frameBaseBlocksKnown = true;
	}
#endif
	// Extended BG palettes are IN scope (task 8 -- SM64DS's in-game sub screen needs
	// them; see gxDsBExtPalFor()) and, since task 11, so are extended OBJ palettes
	// (gxDsBObjExtPalFor()). Both flags are baked once from the frame-final state, so a
	// mid-frame toggle can't be replayed.
	if (s_frameExtBgPalKnown && (d.ExBGxPalette_Enable != s_frameExtBgPal || d.ExOBJPalette_Enable != s_frameExtObjPal)) { DSB_WHY("extpalchange"); return true; }
	s_frameExtBgPal = d.ExBGxPalette_Enable;
	s_frameExtObjPal = d.ExOBJPalette_Enable;
	s_frameExtBgPalKnown = true;
	// Task 9: WIN0/WIN1, BLDCNT effects, semi-transparent OBJ and MASTER_BRIGHT are
	// now in scope. A window
	// combined with brighten/darken is in scope since task winfade: GPU.cpp's
	// WINDOWED backdrop path tests `blend1 && windowEffect` where `blend1` is stale
	// state left by whichever layer the PREVIOUS line composited last (not the
	// backdrop's own BLDCNT bit); Stage 0 models it per line (s_bdB1).
	// Task kn-perf: an enabled OBJ window whose window sprites have no opaque texel (Kirby
	// Canvas Curse keeps one transparent 8x16 window sprite up) is exact without the mask:
	// GPU.cpp's sprWin[] stays 0, so renderline_checkWindows only ever reaches WIN0 / WIN1 /
	// WINOUT. Its region is never drawn. Item 44: a non-empty one is the s_owMask texture
	// (gxDsBObjWinBuildMask), consulted where no WIN0/WIN1 claims the pixel.
	if (gpu->WINOBJ_ENABLED) s_frameObjWin = true;
#ifdef DSB_MUTATE_WINFADE   // mutation: the pre-task-winfade bail
	if ((gpu->WIN0_ENABLED || gpu->WIN1_ENABLED) && (((gpu->BLDCNT >> 6) & 3) >= 2)) { DSB_WHY("winfade"); return true; }
#endif
	if (!CommonSettings.showGpu.screens[GXDS_CORE]) { DSB_WHY("hidden"); return true; }

	// Mosaic: only matters when a layer actually enables it. Checked on the
	// BG side here (the OBJ side is checked per sprite in
	// gxDsBCollectVisibleObj, where the OAM Mosaic bit lives).
	for (int bg = 0; bg < 4; ++bg) {
		bool enabled = (bg == 0) ? d.BG0_Enable : (bg == 1) ? d.BG1_Enable :
		               (bg == 2) ? d.BG2_Enable : d.BG3_Enable;
		if (!enabled || gxDsBIsNoBg(gpu, d, bg)) continue;
		const _BGxCNT &cnt = gpu->dispx_st->dispx_BGxCNT[bg].bits;
		if (cnt.Mosaic_Enable && !(GXDS_CORE == 0 && bg == 0 && d.BG0_3D)) {   // (GPU.cpp doesn't mosaic the 3D layer)
			const s16 size = (s16)(T1ReadWord((u8 *)&gpu->dispx_st->dispx_MISC.MOSAIC, 0) & 0xFF);
			if (size && (!gxDsBMosaicOnGx() || gpu->BGTypes[bg] != BGType_Text || (s_mosSize >= 0 && s_mosSize != size))) { DSB_WHY("mosaic"); return true; }
			if (size) s_mosSize = size;
		}
#ifndef DSB_MUTATE_BGCNTCHANGE   // mutation: the pre-task silent frame-final bake (lz_c25/c26 must then differ)
		if (!(GXDS_CORE == 0 && bg == 0 && d.BG0_3D)) {   // BG0 as the 3D layer bakes no plane
			const u16 v = (u16)(T1ReadWord((u8 *)&gpu->dispx_st->dispx_BGxCNT[bg].val, 0) & 0xFFBC);
			if ((s_frameBgCntKnown >> bg) & 1) {
				if (v != s_frameBgCnt[bg]) { DSB_WHY("bgcntchange"); return true; }
			} else {
				s_frameBgCnt[bg] = v;
				s_frameBgCntKnown |= (u8)(1u << bg);
			}
		}
#endif
		// Task 8: text plus every affine flavour is in scope; the 3D layer has no type
		// of its own. Left: the unresolved BGType_AffineExt placeholder.
		const BGType t = gpu->BGTypes[bg];
		if (GXDS_CORE == 0 && bg == 0 && d.BG0_3D) {}
		else if (t != BGType_Text && !gxDsBIsAffineType((u8)t)) { DSB_WHY("bgtype"); return true; }
		// A non-wrapping affine plane is baked with a 1-texel transparent
		// border padded to a power of two, and GX textures top out at 1024
		// texels per side, so a non-wrapping 1024-wide/tall plane cannot
		// carry one (512 + border -> 1024 still fits).
		if (t != BGType_Text && !cnt.PaletteSet_Wrap &&
		    (gpu->BGSize[bg][0] >= 1024 || gpu->BGSize[bg][1] >= 1024)) { DSB_WHY("aff1024nowrap"); return true; }
		// GPU_resortBGs()'s `dispLayers OP enable` idiom inverts visibility
		// for a *hidden* layer; rather than reproduce that debug-only quirk,
		// bail whenever the user has toggled any Engine-B layer off.
		if (!CommonSettings.dispLayers[GXDS_CORE][bg]) { DSB_WHY("hiddenlayer"); return true; }
	}
	if (d.OBJ_Enable && !CommonSettings.dispLayers[GXDS_CORE][4]) { DSB_WHY("hiddenobj"); return true; }

	return false;
}

// Task winfade: the `blend1` GPU_RenderLine_layer leaves behind: the BLDCNT 1st-target bit of
// the last layer it composites (BGs then OBJ, priority 3 down to 0, itemsForPriority[].BGs
// order), or `b1` unchanged if no layer is enabled.
static bool gxDsBLineEndBlend1(const GPU *gpu, bool b1)
{
	if (gpu->LayersEnable[4]) return ((gpu->BLDCNT >> 4) & 1) != 0;   // OBJ always composites last
	if (!(gpu->LayersEnable[0] || gpu->LayersEnable[1] || gpu->LayersEnable[2] || gpu->LayersEnable[3]))
		return b1;
	for (int prio = NB_PRIORITIES - 1; prio >= 0; --prio) {
		const itemsForPriority_t &it = gpu->itemsForPriority[prio];
		for (int i = 0; i < it.nbBGs; ++i)
			if (gpu->LayersEnable[it.BGs[i]]) b1 = ((gpu->BLDCNT >> it.BGs[i]) & 1) != 0;
	}
	return b1;
}

static void gxDsBScanlineTrace(int line)
{
	if (line < 0 || line >= kDsBScreenH)
		return;
	if (gameInfo.isGBA)
		return;

	GPU *gpu = GXDS_SCREEN.gpu;
	if (!gpu)
		return;
	// Lazy first-use init: this is the earliest point in a DS frame that is
	// guaranteed to run after main.cpp's InitVideo()/GX_Init(), and it means
	// the Stage-0 dirty bitmaps are sized before the frame whose bakes will
	// consult them rather than one frame late.
	if (!s_initDone && !GXDS_API(RenderInit)()) {
		s_frameOutOfScope = true;
		return;
	}

	s_lineBot[line] = GXDS_SCREEN.offset != 0;
	if (line == 0) {
		s_frameSplit = false;
		s_frameSawLine0 = true;
		s_frameOutOfScope = false;
		s_affPred[0].valid = s_affPred[1].valid = false;
		s_frameExtBgPalKnown = false;
		s_frameObjWin = false;
		s_frameMosaicBg = 0;
		s_mosSize = -1;
		s_frameOffsetKnown = false;
		s_frameBgCntKnown = 0;
		s_frameDispOff = gpu->dispMode == 0;
#if GXDS_CORE == 0
		s_frameBaseBlocksKnown = false;
#endif
	} else if (!s_frameSawLine0) {
		// Mid-frame entry (e.g. right after a savestate load): no frame-start
		// snapshot exists, so this frame can't be replayed. Next frame's
		// line 0 re-arms it.
		s_frameOutOfScope = true;
		return;
	}

	// Task 9: MASTER_BRIGHT is applied by the CPU reference to every finished
	// scanline (GPU_RenderLine_MasterBrightness), so it is sampled per line here
	// -- exactly what GPU_RenderLine(line) is about to read -- and replayed on
	// the CPU during readback (see gxDsEngineBRenderFrame), which is exact.
	{
		int f = (int)gpu->MasterBrightFactor;
		if (f > 16) f = 16;
		const int m = gpu->MasterBrightMode;
		s_mbMode[line] = (u8)((m == 1 || m == 2) ? m : 0);
		s_mbFac[line] = (u8)((m == 1 || m == 2) ? f : 0);
		if (line == 0) { s_mbSatN = 0; s_mbSatOff = GXDS_SCREEN.offset; }
		if (s_mbSatN == line && f == 16 && (m == 1 || m == 2) && GXDS_SCREEN.offset == s_mbSatOff &&
		    CommonSettings.showGpu.screens[GXDS_CORE] && !(GXDS_CORE == 0 && gpu->dispCapCnt.enabled))
			++s_mbSatN;
	}

	// Task winfade: GPU_RenderLine_layer fills a windowed backdrop BEFORE its layer loop, so the
	// `blend1` it tests there is whatever the previous layer pass left. Line 0 takes the live
	// value (no line of this frame has been composited yet); every line the CPU composites then
	// advances it, deferred or not (same rule GPU_DiscardDeferredLines replays). A saturated
	// MASTER_BRIGHT line skips the layer pass in GPU_RenderLine and leaves it alone.
	{
		if (line == 0) s_b1Run = gpu->blend1;
		s_bdB1[line] = (u8)s_b1Run;
		const int m = gpu->MasterBrightMode;
		const bool mbSkip = gpu->MasterBrightFactor >= 16 && (m == 1 || m == 2) &&
		                    !(GXDS_CORE == 0 && (gpu->dispCapCnt.enabled || line == 0 || line == 191));
		if (!mbSkip) s_b1Run = gxDsBLineEndBlend1(gpu, s_b1Run);
	}

	s_frameMosaicBg |= (u8)T1ReadWord((u8 *)&gpu->dispx_st->dispx_MISC.MOSAIC, 0);   // what GPU_RenderLine(line) reads
#ifdef DSB_STATS
	s_dsbMosaicOr |= T1ReadWord((u8 *)&gpu->dispx_st->dispx_MISC.MOSAIC, 0);
#endif

	if (gxDsBScanlineOutOfScope(gpu)) {
		s_frameOutOfScope = true;
		return;
	}
	if (s_frameOutOfScope)
		return; // already failed this frame; nothing to gain from banding it

	GxDsBBandRegs cur;
	bool affChanged;
	gxDsLzAffHook(gpu, line);
	gxDsBSnapshotBandRegs(gpu, &cur, line, &affChanged);
	if (line == 0) {
		GXDS_REGS[0] = cur;
		s_lastBandRegs = cur;
		return;
	}
	// An affine-only change is an s_affBreak sub-run inside the band, not a boundary.
	(void)affChanged;
	if (memcmp(&cur, &s_lastBandRegs, GX_DSB_BANDREGS_CMP_BYTES) == 0)
		return;

	GXDS_PLAN.bands.recordChangeAtLine(line);
	int bc = GXDS_PLAN.bands.boundaryCount();
	if (bc > 0 && bc < GX_DSB_MAX_BAND_REGS)
		GXDS_REGS[bc] = cur;
	s_lastBandRegs = cur;
}

// ---------------------------------------------------------------------
// Queue item 13j: deferred CPU compositing -- flush / discard / per-line decision.
// (State variables are declared with the other Stage 0 state above.)
// ---------------------------------------------------------------------
#if defined(DS2D_NOLAZY)
#define GXDS_LAZY_COMPILED 0
#else
#define GXDS_LAZY_COMPILED 1
#endif

// Lazy lines only make sense while this engine's GX path could handle the frame at all.
static inline bool gxDsLzAllowed()
{
#if defined(GXDS_FORCE_CPU) && !defined(DSLZ_FORCE_LAZY)
	return false;   // forced-CPU reference builds keep the eager pre-13j behaviour
#else
	return !gameInfo.isGBA && s_initDone && GXDS_SCREEN.gpu && vidmutex != LWP_MUTEX_NULL;
#endif
}

// Task 2d-bails-1: save / restore the segment state of this engine (see GxDsLzRegSeg).
static void gxDsLzSegSave(GxDsLzRegSeg *sg, int line)
{
	const GPU *gpu = GXDS_SCREEN.gpu;
	const u8 *io = MMU.ARM9_REG + GXDS_CORE * 0x1000;
	sg->line = line;
	memcpy(sg->ioDc, io, sizeof(sg->ioDc));
	memcpy(sg->layersEn, gpu->LayersEnable, sizeof(sg->layersEn));
	sg->winEn[0] = gpu->WIN0_ENABLED; sg->winEn[1] = gpu->WIN1_ENABLED; sg->winEn[2] = gpu->WINOBJ_ENABLED;
	sg->dispMode = gpu->dispMode; sg->vramBlock = gpu->vramBlock; sg->vramAddr = gpu->VRAMaddr;
	sg->sprBoundary = gpu->sprBoundary; sg->sprBMPBoundary = gpu->sprBMPBoundary;
	sg->sprEnable = gpu->sprEnable; sg->sprMode = (int)gpu->spriteRenderMode;
	memcpy(sg->io, io + 0x08, sizeof(sg->io));
	memcpy(sg->ioBld, io + 0x50, sizeof(sg->ioBld));
	for (int w = 0; w < 2; ++w) { sg->affInfo[w][0] = gpu->affineInfo[w].x; sg->affInfo[w][1] = gpu->affineInfo[w].y; }
	sg->reload = 0;
	const u8 win[16] = { gpu->WIN0H0, gpu->WIN0H1, gpu->WIN0V0, gpu->WIN0V1, gpu->WIN1H0, gpu->WIN1H1, gpu->WIN1V0, gpu->WIN1V1,
	                     gpu->WININ0, (u8)gpu->WININ0_SPECIAL, gpu->WININ1, (u8)gpu->WININ1_SPECIAL,
	                     gpu->WINOUT, (u8)gpu->WINOUT_SPECIAL, gpu->WINOBJ, (u8)gpu->WINOBJ_SPECIAL };
	memcpy(sg->win, win, sizeof(sg->win));
	for (int p = 0; p < NB_PRIORITIES; ++p) {
		memcpy(sg->prioBGs[p], gpu->itemsForPriority[p].BGs, NB_BG);
		sg->prioNb[p] = gpu->itemsForPriority[p].nbBGs;
	}
	memcpy(sg->bmpLarge, gpu->BG_bmp_large_ram, sizeof(sg->bmpLarge));
	memcpy(sg->bmp, gpu->BG_bmp_ram, sizeof(sg->bmp));
	memcpy(sg->tile, gpu->BG_tile_ram, sizeof(sg->tile));
	memcpy(sg->map, gpu->BG_map_ram, sizeof(sg->map));
	memcpy(sg->extPalSlot, gpu->BGExtPalSlot, sizeof(sg->extPalSlot));
	memcpy(sg->size, gpu->BGSize, sizeof(sg->size));
	memcpy(sg->types, gpu->BGTypes, sizeof(sg->types));
	memcpy(sg->bgPrio, gpu->bgPrio, sizeof(sg->bgPrio));
	sg->bldcnt = gpu->BLDCNT;
	sg->eva = gpu->BLDALPHA_EVA; sg->evb = gpu->BLDALPHA_EVB; sg->evy = gpu->BLDY_EVY;
	sg->fnBck = gpu->setFinalColorBck_funcNum; sg->fn3d = gpu->setFinalColor3d_funcNum; sg->fnSpr = gpu->setFinalColorSpr_funcNum;
	sg->table = gpu->blendTable;
}

// `latch`: which BGxX/BGxY running latches to put back (see GxDsLzRegSeg), bits as `reload`.
static void gxDsLzSegApply(const GxDsLzRegSeg *sg, u32 latch)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	u8 *io = MMU.ARM9_REG + GXDS_CORE * 0x1000;
#ifndef DSB_MUTATE_LZDISPCNT   // mutation: DISPCNT segments keep the current (frame-later) DISPCNT state (lz_c29 must then differ)
	memcpy(io, sg->ioDc, sizeof(sg->ioDc));                        // DISPCNT
	memcpy(gpu->LayersEnable, sg->layersEn, sizeof(sg->layersEn));
	gpu->WIN0_ENABLED = sg->winEn[0]; gpu->WIN1_ENABLED = sg->winEn[1]; gpu->WINOBJ_ENABLED = sg->winEn[2];
	gpu->dispMode = sg->dispMode; gpu->vramBlock = sg->vramBlock; gpu->VRAMaddr = sg->vramAddr;
	gpu->sprBoundary = sg->sprBoundary; gpu->sprBMPBoundary = sg->sprBMPBoundary;
	gpu->sprEnable = sg->sprEnable; gpu->spriteRenderMode = (GPU::SpriteRenderMode)sg->sprMode;
#endif
	memcpy(io + 0x08, sg->io, 0x28 - 0x08);                        // BGxCNT, scroll, BG2PA-PD
	memcpy(io + 0x30, sg->io + (0x30 - 0x08), 8);                  // BG3PA-PD
	memcpy(io + 0x40, sg->io + (0x40 - 0x08), 0x50 - 0x40);        // windows, MOSAIC
	for (int k = 0; k < 4; ++k)                                    // BG2X, BG2Y, BG3X, BG3Y
		if (latch & (1u << k)) {
			const u32 o = (k < 2 ? 0x28 : 0x38) + (k & 1) * 4;
			memcpy(io + o, sg->io + (o - 0x08), 4);
		}
	memcpy(io + 0x50, sg->ioBld, sizeof(sg->ioBld));
	for (int w = 0; w < 2; ++w) { gpu->affineInfo[w].x = sg->affInfo[w][0]; gpu->affineInfo[w].y = sg->affInfo[w][1]; }
	gpu->WIN0H0 = sg->win[0]; gpu->WIN0H1 = sg->win[1]; gpu->WIN0V0 = sg->win[2]; gpu->WIN0V1 = sg->win[3];
	gpu->WIN1H0 = sg->win[4]; gpu->WIN1H1 = sg->win[5]; gpu->WIN1V0 = sg->win[6]; gpu->WIN1V1 = sg->win[7];
	gpu->WININ0 = sg->win[8]; gpu->WININ0_SPECIAL = sg->win[9] != 0; gpu->WININ1 = sg->win[10]; gpu->WININ1_SPECIAL = sg->win[11] != 0;
	gpu->WINOUT = sg->win[12]; gpu->WINOUT_SPECIAL = sg->win[13] != 0; gpu->WINOBJ = sg->win[14]; gpu->WINOBJ_SPECIAL = sg->win[15] != 0;
	gpu->need_update_winh[0] = gpu->need_update_winh[1] = true;   // h_win[] is rebuilt from WINxH0/H1 on the next line
	for (int p = 0; p < NB_PRIORITIES; ++p) {
		memcpy(gpu->itemsForPriority[p].BGs, sg->prioBGs[p], NB_BG);
		gpu->itemsForPriority[p].nbBGs = sg->prioNb[p];
	}
	memcpy(gpu->BG_bmp_large_ram, sg->bmpLarge, sizeof(sg->bmpLarge));
	memcpy(gpu->BG_bmp_ram, sg->bmp, sizeof(sg->bmp));
	memcpy(gpu->BG_tile_ram, sg->tile, sizeof(sg->tile));
	memcpy(gpu->BG_map_ram, sg->map, sizeof(sg->map));
	memcpy(gpu->BGExtPalSlot, sg->extPalSlot, sizeof(sg->extPalSlot));
	memcpy(gpu->BGSize, sg->size, sizeof(sg->size));
	memcpy(gpu->BGTypes, sg->types, sizeof(sg->types));
	memcpy(gpu->bgPrio, sg->bgPrio, sizeof(sg->bgPrio));
	gpu->BLDCNT = sg->bldcnt;
	gpu->BLDALPHA_EVA = sg->eva; gpu->BLDALPHA_EVB = sg->evb; gpu->BLDY_EVY = sg->evy;
	gpu->setFinalColorBck_funcNum = sg->fnBck; gpu->setFinalColor3d_funcNum = sg->fn3d; gpu->setFinalColorSpr_funcNum = sg->fnSpr;
	gpu->blendTable = sg->table;
}

// Task kn-perf / nsmb-slow: a compact entry's own registers, over the full state it borrowed (`latch` as above).
static void gxDsLzEntApply(const GxDsLzSegEnt *e, u32 latch)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	u8 *io = MMU.ARM9_REG + GXDS_CORE * 0x1000;
	memcpy(io + 0x10, e->geo, 0x28 - 0x10);                        // scroll, BG2PA-PD
	memcpy(io + 0x30, e->geo + (0x30 - 0x10), 8);                  // BG3PA-PD
#ifndef DSLZ_MUTATE_AFFENT   // mutation: compact entries keep the borrowed (later) reference points (lz_c38 must then differ)
	for (int k = 0; k < 4; ++k)                                    // BG2X, BG2Y, BG3X, BG3Y
		if (latch & (1u << k)) {
			const u32 o = (k < 2 ? 0x28 : 0x38) + (k & 1) * 4;
			memcpy(io + o, e->geo + (o - 0x10), 4);
		}
	for (int w = 0; w < 2; ++w) { gpu->affineInfo[w].x = e->affInfo[w][0]; gpu->affineInfo[w].y = e->affInfo[w][1]; }
#else
	(void)gpu; (void)latch;
#endif
}

// Task midframewrite: this engine's 1 KB half of the palette (r = 0) / OAM (r = 1).
static inline u8 *gxDsLzSnapBase(int r)
{
	return (r ? MMU.ARM9_OAM : MMU.ARM9_VMEM) + GXDS_CORE * 0x400;
}

// Drops the snapshots whose region holds what it held at the last hook; returns the others.
static u8 gxDsLzSnapChanged()
{
	for (int r = 0; r < 2; ++r)
		if ((s_lzSnapPend & (1u << r)) && memcmp(s_lzSnap[r], gxDsLzSnapBase(r), 0x400) == 0) {
			s_lzSnapPend &= (u8)~(1u << r);
#ifdef DSLZ_STATS
			++s_lzStSnapSame;
#endif
		}
	return s_lzSnapPend;
}

// Exchanges the snapshots in `m` with the live regions (twice = no change).
static void gxDsLzSnapSwap(u8 m)
{
#ifndef DSLZ_MUTATE_SNAPSWAP   // mutation: the pending lines render with the new data (lz_c34 must then differ)
	for (int r = 0; r < 2; ++r) {
		if (!(m & (1u << r))) continue;
		u32 *a = (u32 *)s_lzSnap[r], *b = (u32 *)gxDsLzSnapBase(r);
		for (int i = 0; i < 0x100; ++i) { const u32 t = a[i]; a[i] = b[i]; b[i] = t; }
	}
#else
	(void)m;
#endif
}

// Task midframewrite-oam: whether OAM entry attr0-2 `e` can draw on a line of [lo, hi), by GPU.cpp's
// sprite pass test ((line - Y) & 255 < height, doubled for double-size rot/scale; X ignored).
static bool gxDsLzObjRowsIn(const u8 *e, int lo, int hi)
{
	const u16 a0 = T1ReadWord((u8 *)e, 0), a1 = T1ReadWord((u8 *)e, 2);
	const int rs = (a0 >> 8) & 3;
	if (rs == 2) return false;          // disabled
	const size &ss = sprSizeTab[(a1 >> 14) & 3][(a0 >> 14) & 3];
	const int h = rs == 3 ? ss.y * 2 : ss.y, y = a0 & 0xFF;
	for (int l = lo; l < hi; ++l)
		if (((l - y) & 255) < h) return true;
	return false;
}

// Logs the OAM half's changes since the last hook (s_lzSnap[1] holds the old values) as events at
// line s_lzSeen. false = not loggable (an affine parameter changed, or the log is full).
static bool gxDsLzOamLog()
{
	const u8 *a = s_lzSnap[1], *b = gxDsLzSnapBase(1);
	int n = s_lzOamEvN;
	for (int i = 0; i < 128; ++i) {
		const u8 *o = a + i * 8, *c = b + i * 8;
		if (memcmp(o, c, 8) == 0) continue;
		if (o[6] != c[6] || o[7] != c[7] || n >= kLzMaxOamEvs) return false;
		GxDsLzOamEv &ev = s_lzOamEv[n++];
		ev.line = (u8)s_lzSeen; ev.idx = (u8)i;
		memcpy(ev.old, o, 6); memcpy(ev.nu, c, 6);
	}
#ifdef DSLZ_STATS
	s_lzStOamEv += (u32)(n - s_lzOamEvN);
#endif
	s_lzOamEvN = n;
	return true;
}

// gxDsLzSnapChanged, with a loggable OAM change consumed as events (no bail).
static u8 gxDsLzSnapCheck()
{
	u8 m = gxDsLzSnapChanged();
	if ((m & 2) && gxDsLzOamLog()) {
		s_lzSnapPend &= (u8)~2u;
		m &= (u8)~2u;
	}
	return m;
}

// Flush helpers: put the logged entries back to their values at line `from` (returns the first
// event that line does not see yet), then step them forward as lines render.
static int gxDsLzOamRewind(int from)
{
	u8 *oam = gxDsLzSnapBase(1);
	int k = s_lzOamEvN;
	while (k > 0 && s_lzOamEv[k - 1].line > from) {
		--k;
		memcpy(oam + s_lzOamEv[k].idx * 8, s_lzOamEv[k].old, 6);
	}
	return k;
}
static inline void gxDsLzOamStep(int &k, int y)
{
	u8 *oam = gxDsLzSnapBase(1);
	for (; k < s_lzOamEvN && s_lzOamEv[k].line <= y; ++k)
		memcpy(oam + s_lzOamEv[k].idx * 8, s_lzOamEv[k].nu, 6);
}

// Frame end: picks each logged entry's GX value (see GxDsLzOamEv) and swaps the picks into OAM for
// the GX pass (gxDsLzOamUnpick puts the live values back). No pick for an entry = bail.
static void gxDsLzOamPick()
{
	s_lzOamPickN = 0;
	if (!s_lzOamEvN || s_lzDataHit) return;
	u8 *oam = gxDsLzSnapBase(1);
	u8 pv[kLzMaxOamEvs][6];
	for (int e = 0; e < s_lzOamEvN; ++e) {
		const int idx = s_lzOamEv[e].idx;
		bool dup = false;
		for (int k = 0; k < e && !dup; ++k) dup = s_lzOamEv[k].idx == idx;
		if (dup) continue;
		u8 *live = oam + idx * 8;
		// the values this entry held, v_m over lines [lo, hi): each event's `old`, then the live one
		const u8 *pick = NULL;
		for (int pass = 0; pass < 2; ++pass) {
			int lo = 0;
			for (int k = e; k <= s_lzOamEvN; ++k) {
				if (k < s_lzOamEvN && s_lzOamEv[k].idx != idx) continue;
				const u8 *v = k < s_lzOamEvN ? s_lzOamEv[k].old : live;
				const int hi = k < s_lzOamEvN ? s_lzOamEv[k].line : kDsBScreenH;
				if (pass == 0) {
					if (gxDsLzObjRowsIn(v, lo, hi)) { pick = v; break; }
				} else if (memcmp(v, pick, 6) != 0 && (gxDsLzObjRowsIn(v, lo, hi) || gxDsLzObjRowsIn(pick, lo, hi))) {
					s_lzDataHit = true;   // two different values drawn: the CPU result
					s_lzOamPickN = 0;
					return;
				}
				lo = hi;
			}
			if (!pick) break;
		}
		u8 *dst = pv[s_lzOamPickN];
		if (pick) {
			if (memcmp(pick, live, 6) == 0) continue;
			memcpy(dst, pick, 6);
		} else {
			// no value drew a line: a disabled entry (RotScale 2)
			if (!gxDsLzObjRowsIn(live, 0, kDsBScreenH)) continue;
			memcpy(dst, live, 6);
			T1WriteWord(dst, 0, (u16)((T1ReadWord(dst, 0) & ~0x0300u) | 0x0200u));
		}
		s_lzOamPickIdx[s_lzOamPickN++] = (u8)idx;
	}
#ifndef DSLZ_MUTATE_OAMPICK   // mutation: the GX pass draws the live (frame-final) entries (LEGO frames must differ)
	for (int k = 0; k < s_lzOamPickN; ++k) {
		u8 *live = oam + s_lzOamPickIdx[k] * 8;
		memcpy(s_lzOamSave[k], live, 6);
		memcpy(live, pv[k], 6);
	}
#else
	s_lzOamPickN = 0;
#endif
#ifdef DSLZ_STATS
	if (s_lzOamPickN) ++s_lzStOamPick;
#endif
}
static void gxDsLzOamUnpick()
{
	u8 *oam = gxDsLzSnapBase(1);
	for (int k = 0; k < s_lzOamPickN; ++k)
		memcpy(oam + s_lzOamPickIdx[k] * 8, s_lzOamSave[k], 6);
	s_lzOamPickN = 0;
}

// Renders every pending line on the CPU, in order (exactly the GPU_RenderLine call the eager path
// would have made at that line's hblank, with the state constant since then: see the header
// comment on s_lzOn). `why`: 0 register write, 1 data write, 2 frame-end bail, 3 out-of-scope line.
// A pending line, on the screen it was drawn on when it was deferred (a POWCNT1 write is no barrier).
static void gxDsLzRenderLine(int l)
{
	const auto off = GXDS_SCREEN.offset;
	GXDS_SCREEN.offset = s_lineBot[l] ? kDsBScreenH : 0;
	GPU_RenderLine(&GXDS_SCREEN, (u16)l, false);
	GXDS_SCREEN.offset = off;
}

// The layout does not show one of the screens (gx_ds_present.h g_gxDsNeed): may this engine's picture there be left out now?
// Not Engine A's while a capture is armed (it reads the lines or the 3D) or in display mode 3 (its lines empty the FIFO).
static bool gxDsHides()
{
#ifdef DSB_ABCMP
	return false;
#endif
	if (g_gxDsNeed == 3 || !gxRenderModeIsFast() || !gxDsLzAllowed()) return false;
#if GXDS_CORE == 0
	const GPU *gpu = GXDS_SCREEN.gpu;
	if (gpu->dispCapCnt.enabled || (gpu->dispCapCnt.val & 0x80000000u) || gpu->dispMode == 3) return false;
#endif
	return true;
}
// Lines [l0, l1) all lie on the screen not shown, and may be left out. A mosaic line stays: the lines below it repeat its pixels.
static bool gxDsHiddenLines(int l0, int l1)
{
	if (g_gxDsNeed == 3) return false;
	for (int l = l0; l < l1; ++l)
		if ((g_gxDsNeed >> (s_lineBot[l] ? 1 : 0)) & 1) return false;
	return gxDsHides();
}

static void gxDsLzDiscard();
static void gxDsLzFlush(int why)
{
	if (s_lzFlushing)
		return;
	// Task midframewrite: a palette / OAM half that really changed since the last hook makes the frame
	// bail, and the pending lines (all deferred before the write) render with its snapshot.
	const u8 sw = s_lzSnapPend ? gxDsLzSnapCheck() : 0;
	s_lzSnapPend = 0;
	if (sw) s_lzDataHit = true;
	if (s_lzSeen <= s_lzRendered)
		return;
	// Task mbsat: skip lines read no VRAM / palette / OAM (only MASTER_BRIGHT, DISPCAPCNT, the screen
	// offset: register barriers), so a data write leaves them pending.
	if (why == 1 && !s_lzFullPend)
		return;
	s_lzFlushing = true;
	if (gxDsHiddenLines(s_lzRendered, s_lzSeen) && !s_frameMosaicBg) {   // nobody sees them: only what they leave behind
		gxDsLzDiscard();
		s_lzRendered = s_lzSeen;
		s_lzSegN = 0; s_lzEntN = 0;
		s_lzSegReloadPend = 0; s_lzAffReloadHook = 0;
		s_lzFullPend = s_lzSkipPend = s_lzLastSkip = false;
		g_gxDsLazyPend &= ~(1u << GXDS_CORE);
		s_lzFlushing = false;
		return;
	}
	if (sw) gxDsLzSnapSwap(sw);
	int ek = s_lzOamEvN ? gxDsLzOamRewind(s_lzRendered) : 0;   // task midframewrite-oam
	{
		PZ_SCOPE(PZ_GPU_2D);
		PZ_SUB_SCOPE(GXDS_CORE == 0 ? PZ_2DA_CPU : PZ_2DB_CPU);
		const int n = s_lzSeen - s_lzRendered;
#ifdef DSLZ_STATS
		if (why == 0) s_lzStFlushRegLines += n; else if (why == 1) s_lzStFlushDataLines += n;
		else if (why == 2) s_lzStFlushBailLines += n; else s_lzStFlushOosLines += n;
#endif
		(void)why; (void)n;
		if (s_lzEntN == 0) {
			while (s_lzRendered < s_lzSeen) {
				gxDsLzOamStep(ek, s_lzRendered);
				gxDsLzRenderLine(s_lzRendered);
				++s_lzRendered;
			}
		} else {
			// Task 2d-bails-1: per-segment register state (see GxDsLzRegSeg / GxDsLzSegEnt).
			GxDsLzRegSeg now;
			gxDsLzSegSave(&now, s_lzSeen);
			now.reload = s_lzSegReloadPend;
			// the full state each entry borrows: its own, or the next full segment's / `now` (compact)
			const GxDsLzRegSeg *src[kLzMaxSegEnts];
			for (int k = s_lzEntN - 1; k >= 0; --k)
				src[k] = s_lzEnt[k].full >= 0 ? &s_lzSeg[s_lzEnt[k].full] : (k + 1 < s_lzEntN ? src[k + 1] : &now);
			int si = 0, applied = -1;
			while (s_lzRendered < s_lzSeen) {
				while (si < s_lzEntN && s_lzRendered >= s_lzEnt[si].line) ++si;
				if (si != applied) {
#ifndef DSB_MUTATE_LZSEG   // mutation: render every pending line with the current (frame-later) state
					const GxDsLzRegSeg *sg = si < s_lzEntN ? src[si] : &now;
#ifdef DSB_MUTATE_LZAFF
					const u32 rl = applied < 0 ? 0xFu : 0u;
#else
					const u32 rl = applied < 0 ? 0xFu : si < s_lzEntN ? s_lzEnt[si].reload : now.reload;
#endif
					gxDsLzSegApply(sg, rl);
#ifndef DSLZ_MUTATE_SCRSEG   // mutation: compact entries keep the borrowed (later) scroll / affine bytes
					if (si < s_lzEntN && s_lzEnt[si].full < 0) gxDsLzEntApply(&s_lzEnt[si], rl);
#endif
#endif
					applied = si;
				}
				gxDsLzOamStep(ek, s_lzRendered);
				gxDsLzRenderLine(s_lzRendered);
				++s_lzRendered;
			}
#ifndef DSB_MUTATE_LZSEG
			// the current state (where `now` was not reached, i.e. its range is empty: its reloads too;
			// otherwise it is in place and the latches have advanced from it)
			if (applied != s_lzEntN) gxDsLzSegApply(&now, now.reload);
#endif
			s_lzSegN = 0; s_lzEntN = 0;
		}
	}
	gxDsLzOamStep(ek, kDsBScreenH);
	if (sw) gxDsLzSnapSwap(sw);
	s_lzSegReloadPend = 0; s_lzAffReloadHook = 0;   // nothing pending: the hook reads the live latch
	s_lzFullPend = s_lzSkipPend = s_lzLastSkip = false;
	g_gxDsLazyPend &= ~(1u << GXDS_CORE);
	s_lzFlushing = false;
}

// Barrier entry points (called through gx_ds_engineb_render.cpp's dispatchers, BEFORE the write lands).
void GXDS_API(LazyBarrier)(int data)
{
#if GXDS_LAZY_COMPILED && !defined(DSLZ_MUTATE_NOBARRIER)
	if (s_lzFlushing)
		return;
#ifdef DSLZ_STATS
	if (s_lzSeen > s_lzRendered) { if (data) ++s_lzStBarrierData; else ++s_lzStBarrierIo; }
#endif
#ifndef DSLZ_NODATABAIL
	if (data && s_lzOn)
		s_lzDataHit = true;   // the frame-end GX pass would bake frame-final data: bail (exact CPU result instead)
#endif
	gxDsLzFlush(data ? 1 : 0);
#else
	(void)data;
#endif
}

// Task midframewrite: a palette (region 5) or OAM (region 7) write to this engine's half, before it
// lands. Inside the visible frame it only snapshots the half (see s_lzSnap); otherwise (vblank, no
// lazy frame) it is the ordinary data barrier.
void GXDS_API(LazyDataWrite)(u32 adr)
{
#if GXDS_LAZY_COMPILED && !defined(DSLZ_MUTATE_NOBARRIER)
	if (s_lzFlushing)
		return;
#if !defined(DSLZ_NODATABAIL) && !defined(DSLZ_MUTATE_NOSNAP)
	if (s_lzOn && s_lzSeen < kDsBScreenH) {
		const int r = ((adr >> 24) & 0xF) == 7;
		if (!(s_lzSnapPend & (1u << r))) {
			memcpy(s_lzSnap[r], gxDsLzSnapBase(r), 0x400);
			s_lzSnapPend |= (u8)(1u << r);
#ifdef DSLZ_STATS
			++s_lzStSnap;
#endif
		}
		return;
	}
#endif
	GXDS_API(LazyBarrier)(1);
#else
	(void)adr;
#endif
}

// The bits of DISPCNT that choose the VRAM a layer reads and that a band does not record: BG mode and BG0 3D, OBJ
// mapping, 1D boundaries, base blocks.
static inline u32 gxDsLzReadDc()
{
	return T1ReadLong(MMU.ARM9_REG + GXDS_CORE * 0x1000, 0) & 0x3F70007Fu;
}

static void gxDsLzReadLcd(u32 off, u32 len)
{
	if (off >= sizeof(s_lzRead) * 8 * 32) return;   // unmapped: the blank page
	u32 g1 = (off + len - 1) >> 5;
	if (g1 >= sizeof(s_lzRead) * 8) g1 = sizeof(s_lzRead) * 8 - 1;
	for (u32 g = off >> 5; g <= g1; ++g) s_lzRead[g >> 5] |= 1u << (g & 31);
}

// [va, va + len), len <= 16 KB: the renderers run on past the end of a 16 KB page in LCDC space or look the next page
// up, depending on where they are in a row, so both.
static void gxDsLzReadVa(u32 va, u32 len)
{
	gxDsLzReadLcd((u32)((const u8 *)MMU_gpu_map(va) - MMU.ARM9_LCD), len);
	const u32 in = 0x4000u - (va & 0x3FFFu);
	if (len > in) gxDsLzReadLcd((u32)((const u8 *)MMU_gpu_map(va + in) - MMU.ARM9_LCD), len - in);
}

// What lines [lo, hi) read of OAM entry attr0-2 `e` (GPU.cpp _spriteRender).
static void gxDsLzReadObj(const u8 *e, int lo, int hi)
{
	const u16 a0 = T1ReadWord((u8 *)e, 0);
	const int rs = (a0 >> 8) & 3, y0 = a0 & 0xFF;
	if (rs == 2 || lo >= hi) return;
	const u16 a1 = T1ReadWord((u8 *)e, 2);
	const size &ss = sprSizeTab[(a1 >> 14) & 3][(a0 >> 14) & 3];
	const int h = rs == 3 ? ss.y * 2 : ss.y;
	if (((lo - y0) & 255) >= h && ((y0 - lo) & 255) >= hi - lo) return;
	const GPU *gpu = GXDS_SCREEN.gpu;
	const _DISPCNT &d = gpu->dispx_st->dispx_DISPCNT.bits;
	const u32 tile = T1ReadWord((u8 *)e, 4) & 0x3FF;
	const bool bmp = ((a0 >> 10) & 3) == 3, oneDim = gpu->spriteRenderMode == GPU::SPRITE_1D;
	if (bmp && (rs & 1)) { s_lzReadBad = true; return; }
	const u32 base = gpu->sprMem + (tile << (oneDim ? gpu->sprBoundary : 5)), rowLen = (u32)ss.x * ((a0 & 0x2000) ? 8 : 4);
	const u32 pitch = oneDim ? rowLen : 0x400;
	if (rs & 1) {
		for (int r = 0; r < ss.y / 8; ++r) gxDsLzReadVa(base + r * pitch, rowLen);
		// (the whole sprite hangs on one MMU_gpu_map)
		gxDsLzReadLcd((u32)((const u8 *)MMU_gpu_map(base) - MMU.ARM9_LCD), (ss.y / 8 - 1) * pitch + rowLen);
		return;
	}
	for (int l = lo, last = -1; l < hi; ++l) {
		int y = (l - y0) & 255;
		if (y >= h) continue;
		if (a1 & 0x2000) y = h - 1 - y;   // V flip
		if (bmp) {
			const u32 a = d.OBJ_BMP_mapping ? (tile << gpu->sprBMPBoundary) + y * ss.x * 2 :
			              d.OBJ_BMP_2D_dim  ? ((tile & 0x3E0) * 64 + (tile & 0x1F) * 8 + (y << 8)) * 2 :
			                                  ((tile & 0x3F0) * 64 + (tile & 0x0F) * 8 + (y << 7)) * 2;
			gxDsLzReadVa(gpu->sprMem + a, ss.x * 2);
		} else if (y >> 3 != last) {
			last = y >> 3;
			gxDsLzReadVa(base + last * pitch, rowLen);
		}
	}
}

// Adds what the BGs (cls bit 0) / sprites (bit 1) of the lines up to the last hook read. false = not known.
static bool gxDsLzReadUpdate(u32 cls)
{
	const GPU *gpu = GXDS_SCREEN.gpu;
	const int n = s_lzSeen, bc = GXDS_PLAN.bands.boundaryCount();
	if (s_lzReadBad || !s_frameSawLine0 || s_frameOutOfScope || bc >= GxBandTracker::kMaxBoundaries || gxDsLzReadDc() != s_lzReadDc)
		return false;
	const bool bg = (cls & 1) && s_lzReadBg < n, obj = (cls & 2) && s_lzReadObj < n;
	if (!bg && !obj) return true;
	if (!s_lzReadBg && !s_lzReadObj) {
		memset(s_lzRead, 0, sizeof(s_lzRead));
		memset(s_lzReadRows, 0, sizeof(s_lzReadRows));
	}
	int st[GxBandTracker::kMaxBands], en[GxBandTracker::kMaxBands];
	const int nb = GXDS_PLAN.bands.finalize(n, st, en);
	for (int b = 0; b < nb; ++b) {
		const GxDsBBandRegs &r = GXDS_REGS[b];
		if (bg && en[b] > s_lzReadBg)
			for (int i = 0; i < 4; ++i) {
				if (!((r.bgEnable >> i) & 1) || (i == 0 && r.bg3d)) continue;
				const u16 cnt = T1ReadWord((u8 *)&gpu->dispx_st->dispx_BGxCNT[i].val, 0);
				if (r.bgType[i] != (u8)gpu->BGTypes[i] || (cnt & 0xFFBC) != s_frameBgCnt[i]) return false;
				if (r.bgType[i] != (u8)BGType_Text) {
					if (s_lzReadRows[i]) continue;
					s_lzReadRows[i] = 1;
					for (int p = 0; p < 128; ++p) gxDsLzReadLcd((u32)vram_arm9_map[GXDS_PG_BG + p] << 14, 0x4000);
					continue;
				}
				// renderline_textBG's addressing
				const u16 wm = gpu->BGSize[i][0] - 1, hm = gpu->BGSize[i][1] - 1, col = r.hofs[i] >> 3;
				const u32 tb = (cnt & 0x80) ? 0x40 : 0x20;
				if (s_lzReadCol[i] != col) { s_lzReadRows[i] = 0; s_lzReadCol[i] = col; }
				for (int l = st[b] > s_lzReadBg ? st[b] : s_lzReadBg; l < en[b]; ++l) {
					const u32 row = ((l + r.vofs[i]) & hm) >> 3;
					if ((s_lzReadRows[i] >> row) & 1) continue;
					s_lzReadRows[i] |= 1ull << row;
					u32 map = gpu->BG_map_ram[i] + (row & 31) * 64;
					if (row > 31) map += (u32)ADDRESS_STEP_512B << (cnt >> 14);
					for (u32 c = 0; c < 33; ++c) {
						const u32 t = ((col + c) & (wm >> 3)), va = map + (t & 31) * 2 + (t > 31 ? 32 * 32 * 2 : 0);
						const u8 *const m = (const u8 *)MMU_gpu_map(va);
						gxDsLzReadLcd((u32)(m - MMU.ARM9_LCD), 2);
						gxDsLzReadVa(gpu->BG_tile_ram[i] + (T1ReadWord((u8 *)m, 0) & 0x3FF) * tb, tb);
					}
				}
			}
		if (obj && en[b] > s_lzReadObj && r.objEnable) {
			const int lo = st[b] > s_lzReadObj ? st[b] : s_lzReadObj;
			const u8 *const oam = (s_lzSnapPend & 2) ? s_lzSnap[1] : gxDsLzSnapBase(1);
			for (int i = 0; i < 128; ++i) gxDsLzReadObj(oam + i * 8, lo, en[b]);
			for (int k = 0; k < s_lzOamEvN; ++k)   // the values entries had before they changed
				gxDsLzReadObj(s_lzOamEv[k].old, lo, en[b] < s_lzOamEv[k].line ? en[b] : s_lzOamEv[k].line);
			if (s_lzReadBad) return false;
		}
	}
	if (bg) s_lzReadBg = (u8)n;
	if (obj) s_lzReadObj = (u8)n;
	return true;
}

// Does no line recorded so far read [off, off + size) of LCDC space? cls: the page backs this engine's BGs (bit 0) /
// sprites (bit 1) / extended palettes (bit 2, always taken as read).
static bool gxDsLzVramUnseen(u32 off, u32 size, u32 cls)
{
#ifdef DSLZ_MUTATE_UNSEENOFF   // the old barrier for every write (A-B)
	return false;
#endif
	if ((cls & 4) || !gxDsLzReadUpdate(cls)) return false;
#ifndef DSLZ_MUTATE_UNSEEN   // mutation: every write is unseen (the VRAM fixtures must FAIL)
	for (u32 g = off >> 5; g <= (off + size - 1) >> 5; ++g)
		if (g >= sizeof(s_lzRead) * 8 || ((s_lzRead[g >> 5] >> (g & 31)) & 1)) return false;
#endif
	return true;
}

// Task census: a write to VRAM this engine can see (gxDsLazyVramWrite, before it lands). See
// s_lzVramBurst: GxFast lets one burst per frame land without a flush; anything else is the data
// barrier.
void GXDS_API(LazyVramWrite)(u32 off, u32 size, u32 cls)
{
#if GXDS_LAZY_COMPILED && !defined(DSLZ_MUTATE_NOBARRIER)
	if (s_lzFlushing)
		return;
	if (s_lzOn && s_lzSeen < kDsBScreenH && !s_lzDataHit) {
		if (s_lzVramBurst == s_lzSeen)
			return;   // the same burst
		const GPU *gpu = GXDS_SCREEN.gpu;
		const bool plain = gpu && (GXDS_CORE != 0 || (gpu->dispMode == 1 && !gpu->dispCapCnt.enabled &&
		                                              !(gpu->dispCapCnt.val & 0x80000000u)));
		if (plain && s_lzVramBurst < 0 && gxDsLzVramUnseen(off, size, cls)) {
#ifdef DSLZ_STATS
			++s_lzStVramUnseen;
#endif
			return;
		}
#ifndef DSLZ_MUTATE_VRAMBURST   // mutation: GxAccurate too (lz_c7 / lz_c15 GxAccurate must then FAIL)
		const bool fast = gxRenderModeIsFast();
#else
		const bool fast = true;
#endif
		const bool first = s_lzVramBurst < 0 && s_lzFrameNo - s_lzVramHitFrame >= 3u;
		s_lzVramHitFrame = s_lzFrameNo;
		if (fast && first && plain) {
			s_lzVramBurst = s_lzSeen;
#ifdef DSLZ_STATS
			++s_lzStVramBurst;
#endif
			return;
		}
	}
	GXDS_API(LazyBarrier)(1);
#else
	(void)off; (void)size; (void)cls;
#endif
}

// Task 2d-bails-1: a BGxCNT / colour-effect register write (IO 0x08-0x0F / 0x50-0x57 of this
// engine, called before it lands); task 2d-bails-2: also scroll / affine / window (0x10-0x4B).
// `reload` = the reference-point latches the write reloads (GxDsLzRegSeg::reload bits). Returns
// true when it was absorbed as a new pending-line segment (no flush needed); false = the caller
// takes the ordinary register barrier. `compact`: a scroll / affine write (0x10-0x3F).
bool GXDS_API(LazySegWrite)(u32 reload, bool compact)
{
#if GXDS_LAZY_COMPILED && !defined(DSLZ_MUTATE_NOBARRIER)
	if (s_lzFlushing || s_lzSeen <= s_lzRendered)
		return false;                                  // nothing pending: the barrier is a no-op anyway
	// Task mbsat: GPU_DiscardDeferredLines replays the layer pass leftovers (blend1, currBgNum) from
	// the frame-final state, which is that of the last layer-pass line only if nothing is absorbed
	// after it while skip lines follow it.
	if (s_lzFullPend && s_lzLastSkip)
		return false;
	if (s_lzEntN > 0 && s_lzEnt[s_lzEntN - 1].line == s_lzSeen) {
		GxDsLzSegEnt &e = s_lzEnt[s_lzEntN - 1];
		if (!compact && e.full < 0) {
			// Task kn-perf: any other write after a compact entry's write at the same line: make it a
			// full segment. Only scroll / affine writes have landed since it was saved, so its state is
			// the current one with the saved bytes.
			if (s_lzSegN >= kLzMaxRegSegs) {
#ifdef DSLZ_STATS
				++s_lzStSegCap;
#endif
				return false;
			}
			GxDsLzRegSeg &sg = s_lzSeg[s_lzSegN];
			gxDsLzSegSave(&sg, e.line);
			memcpy(sg.io + (0x10 - 0x08), e.geo, sizeof(e.geo));
			memcpy(sg.affInfo, e.affInfo, sizeof(e.affInfo));
			sg.reload = e.reload;
			e.full = (s8)s_lzSegN++;
		}
		s_lzSegReloadPend |= (u8)reload; s_lzAffReloadHook |= (u8)reload;
		return true;                                   // another write before the next line: the saved state already precedes it
	}
	if (s_lzEntN >= kLzMaxSegEnts || (!compact && s_lzSegN >= kLzMaxRegSegs)) {
#ifdef DSLZ_STATS
		++s_lzStSegCap;
#endif
		return false;
	}
	GxDsLzSegEnt &e = s_lzEnt[s_lzEntN++];
	e.line = (s16)s_lzSeen;
	e.reload = s_lzSegReloadPend;                      // the reloads at its start (the previous write's)
	if (compact) {
		const GPU *gpu = GXDS_SCREEN.gpu;
		e.full = -1;
		memcpy(e.geo, MMU.ARM9_REG + GXDS_CORE * 0x1000 + 0x10, sizeof(e.geo));
		for (int w = 0; w < 2; ++w) { e.affInfo[w][0] = gpu->affineInfo[w].x; e.affInfo[w][1] = gpu->affineInfo[w].y; }
	} else {
		gxDsLzSegSave(&s_lzSeg[s_lzSegN], s_lzSeen);
		s_lzSeg[s_lzSegN].reload = e.reload;
		e.full = (s8)s_lzSegN++;
	}
	s_lzSegReloadPend = (u8)reload; s_lzAffReloadHook |= (u8)reload;
#ifdef DSLZ_STATS
	++s_lzStRegSeg;
#endif
	return true;
#else
	(void)compact;
	return false;
#endif
}

#ifdef DSLZ_STATS
// Task 2d-bails-2: called before a register barrier (off = IO offset & 0x7F, 0x7C = POWCNT1).
void GXDS_API(LazyStatIo)(u32 off)
{
	if (s_lzFlushing || s_lzSeen <= s_lzRendered)
		return;
	++s_lzStIoOff[off & 0x7F];
	s_lzStIoOffLines[off & 0x7F] += (u32)(s_lzSeen - s_lzRendered);
}

// Task 2d-bails-3: a DISPCNT write (before it lands); the next scanline hook compares.
void GXDS_API(LazyStatDc)()
{
	if (s_lzFlushing || s_lzSeen <= s_lzRendered)
		return;
	if (!s_lzStDcPend) s_lzStDcPre = T1ReadLong(MMU.ARM9_REG + GXDS_CORE * 0x1000, 0);
	s_lzStDcPend = true;
	++s_lzStDcW;
}
static void gxDsLzStatDcHook()
{
	if (!s_lzStDcPend) return;
	s_lzStDcPend = false;
	const u32 x = T1ReadLong(MMU.ARM9_REG + GXDS_CORE * 0x1000, 0) ^ s_lzStDcPre;
	if (x == 0) ++s_lzStDcSame; else s_lzStDcXor |= x;
}
#endif

bool GXDS_API(LazyPending)()
{
	return s_lzSeen > s_lzRendered;
}

static void gxDsLzReset()
{
	s_lzOn = false; s_lzRendered = 0; s_lzSeen = 0; s_lzFlushing = false; s_lzDataHit = false; s_lzSegN = 0; s_lzEntN = 0;
	s_lzSnapPend = 0; s_lzOamEvN = 0; s_lzVramBurst = -1;
	s_lzReadBg = s_lzReadObj = 0; s_lzReadBad = false;
	s_lzSegReloadPend = 0; s_lzAffReloadHook = 0;
	s_lzFullPend = s_lzSkipPend = s_lzLastSkip = false;
	g_gxDsLazyPend &= ~(1u << GXDS_CORE);
	g_gxDsLazyOn &= ~(1u << GXDS_CORE);
}

// Frame ended with GX handling it: the pending lines are never rendered; replay the persistent side
// effects the CPU line pass would have had (see GPU_DiscardDeferredLines).
static void gxDsLzDiscard()
{
	if (s_lzSeen <= s_lzRendered)
		return;
#ifdef DSLZ_STATS
	++s_lzStDiscardFrames;
#endif
#ifndef DSLZ_MUTATE_NODISCARD   // mutation check: skip the side-effect replay (lz_c24 must then differ)
	BGxPARMS *pp[2] = { &GXDS_SCREEN.gpu->dispx_st->dispx_BG2PARMS, &GXDS_SCREEN.gpu->dispx_st->dispx_BG3PARMS };
	const s32 live[2][2] = { { pp[0]->BGxX, pp[0]->BGxY }, { pp[1]->BGxX, pp[1]->BGxY } };
	// Task mbsat: skip lines do not advance the latch (s_lzAffRun follows them); a range of skip lines
	// only leaves the live latch (re-latched at line 0), whatever was absorbed.
	const bool segs = s_lzFullPend && (s_lzEntN > 0 || s_lzSegReloadPend != 0 || s_lzSkipPend);
	GPU_DiscardDeferredLines(&GXDS_SCREEN, s_lzRendered, s_lzSeen - 1, s_lzFullPend);
	if (segs) {
		// Task 2d-bails-2: the latch the eager pass would have left (a reload after the last line wins).
		for (int w = 0; w < 2; ++w) {
			pp[w]->BGxX = (s_lzAffReloadHook & (1u << (2 * w))) ? live[w][0] : s_lzAffRun[w][0];
			pp[w]->BGxY = (s_lzAffReloadHook & (2u << (2 * w))) ? live[w][1] : s_lzAffRun[w][1];
		}
	}
#endif
}

// Returns true when this line's CPU render is deferred (NDSSystem.cpp then skips GPU_RenderLine for
// it); false = the caller renders it now, exactly like before task 13j.
bool GXDS_API(Scanline)(int line)
{
#ifdef DSLZ_STATS
	gxDsLzStatDcHook();
#endif
#if GXDS_LAZY_COMPILED
	// Task midframewrite: palette / OAM writes since the last hook that changed the data (else nothing to do).
	if (s_lzSnapPend && gxDsLzSnapCheck())
		gxDsLzFlush(1);
#endif
	if (line == 0)
		gxDsLzReset();
	gxDsBScanlineTrace(line);
	if (line < 0 || line >= kDsBScreenH)
		return false;
#if GXDS_LAZY_COMPILED
	if (line == 0) {
		s_lzOn = gxDsLzAllowed();
		if (s_lzOn) { g_gxDsLazyOn |= (1u << GXDS_CORE); ++s_lzFrameNo; }
		s_lzReadDc = gxDsLzReadDc();
	} else if (gxDsLzReadDc() != s_lzReadDc)
		s_lzReadBad = true;
	if (s_lzOn && line != s_lzSeen) {
		// Lost sync (a hook was skipped): never defer again this frame; whatever is pending stays exact.
		gxDsLzFlush(3);
		s_lzOn = false;
		g_gxDsLazyOn &= ~(1u << GXDS_CORE);
	}
	bool defer = s_lzOn && s_frameSawLine0;
	// Task mbsat: GPU_RenderLine's saturated MASTER_BRIGHT shortcut (no layer pass, a white / black fill).
	bool mbSkip = false;
	if (defer) {
		const GPU *gpu = GXDS_SCREEN.gpu;
		mbSkip = gpu->MasterBrightFactor >= 16 && (gpu->MasterBrightMode == 1 || gpu->MasterBrightMode == 2) &&
		         !(GXDS_CORE == 0 && (gpu->dispCapCnt.enabled || line == 0 || line == 191));
	}
#ifndef DSLZ_MUTATE_IGNOREOOS
	// GX cannot handle this frame any more: the rest is CPU work, done now -- except skip lines, which
	// an all-saturated frame (gxDsBSatFrame) still replaces.
	if (s_frameOutOfScope && !(mbSkip && !s_lzFullPend))
		defer = false;
#endif
	if (defer) {
		GPU *gpu = GXDS_SCREEN.gpu;
		// Lines whose CPU pass has state that outlives it and cannot be replayed cheaply stay eager.
		const u16 mosaic = T1ReadWord((u8 *)&gpu->dispx_st->dispx_MISC.MOSAIC, 0);
		// (the BG mosaic's own state restarts at line 0, and a flush renders its lines in order)
		if (mosaic != 0 && !gxDsBMosaicOnGx())
			defer = false;
	}
	if (defer) {
		++s_lzSeen;
		s_lzLastSkip = mbSkip;
		if (mbSkip) s_lzSkipPend = true;
		else { s_lzFullPend = true; gxDsLzAffAdvance(GXDS_SCREEN.gpu); }
		g_gxDsLazyPend |= (1u << GXDS_CORE);
#ifdef DSLZ_STATS
		++s_lzStDeferredLines;
#endif
		return true;
	}
	gxDsLzFlush(3);
#ifdef DSLZ_STATS
	++s_lzStEagerLines;
#endif
	s_lzRendered = s_lzSeen = line + 1;   // the caller renders `line` right after this returns
	if (s_frameSawLine0 && gxDsHiddenLines(line, line + 1) && !s_frameMosaicBg) {
		const GPU *gpu = GXDS_SCREEN.gpu;
		const bool sat = gpu->MasterBrightFactor >= 16 && (gpu->MasterBrightMode == 1 || gpu->MasterBrightMode == 2) &&
		                 !(GXDS_CORE == 0 && (line == 0 || line == 191));
		GPU_DiscardDeferredLines(&GXDS_SCREEN, line, line, !sat);
		return true;
	}
#else
	(void)line;
#endif
	return false;
}

// Before every EFB copy whose clear ends a pass in the 256x192 corner: a copy clears Z only while Z
// update is on, and gxDsBSetup2DState turns it off, so the 3D pass's depth stayed in the corner until
// draw_thread's next display copy cleared it. The 3D pass seeds its depth itself (gxDs3dClearDepth), which
// hides that in Dolphin all but rarely; on the Wii the quad seems to do nothing (NSMB, run 12: the same list
// drawn again without a clear in between gave an empty image, 359 times of 359), so a 3D frame after a
// dropped present would lose the triangles behind the last frame's depth. This is the state main.cpp's
// display copy clears with. -DDSA_ZCLEARCOPY_OFF: as before; -DDSA_GXGEOM_MUTATE_NOCLEARQUAD:
// gxDs3dClearDepth draws nothing (the output must not change).
static inline void gxDsZClearOnCopy()
{
#ifndef DSA_ZCLEARCOPY_OFF
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
#endif
}

// ---------------------------------------------------------------------
// GX pipeline state for Engine B's own composite pass. Same shape as
// gx_gba_render.cpp's gxSetup2DState(): texture-only TEV replace, alpha
// blend so a transparent texel leaves the destination untouched (exactly
// the CPU compositor's per-pixel opaque/transparent semantics), no depth
// test (painter's algorithm, same draw order GPU_RenderLine_layer uses),
// orthographic projection mapping model (x,y) 1:1 onto EFB pixel (x,y).
// Undone by main.cpp's GxRestorePresentState() once the EFB copy is done.
// ---------------------------------------------------------------------
static void gxDsBSetup2DState()
{
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetColorUpdate(GX_TRUE);
	// Task 13d: EFB dithering (libogc/GX default state, never touched here before)
	// silently perturbs every EFB write by a few LSBs -- invisible for ordinary BG/OBJ
	// colour that only ever gets read back within the already-accepted "near match"
	// alpha tolerance, but fatal for gx_mask.h's mask primitive, which needs an exact
	// binary (0/255) constant colour to round-trip through an EFB write + I8 copy.
	// Off unconditionally: nothing in this pixel-exact-targeting renderer wants noise
	// added to its output.
	GX_SetDither(GX_FALSE);

	GX_SetNumChans(1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetChanMatColor(GX_COLOR0A0, (GXColor){255, 255, 255, 255});

	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);

	GX_SetNumTevStages(1);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);

	Mtx44 proj;
	guOrtho(proj, 0, kDsBScreenH, 0, kDsBScreenW, 0, 1);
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

static void gxDsBDrawQuad(GXTexObj *tex, f32 x0, f32 y0, f32 x1, f32 y1, f32 s0, f32 t0, f32 s1, f32 t1)
{
	GX_LoadTexObj(tex, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x0, y0); GX_TexCoord2f32(s0, t0);
		GX_Position2f32(x1, y0); GX_TexCoord2f32(s1, t0);
		GX_Position2f32(x1, y1); GX_TexCoord2f32(s1, t1);
		GX_Position2f32(x0, y1); GX_TexCoord2f32(s0, t1);
	GX_End();
}

// Same screen rectangle as gxDsBDrawQuad but with an independent UV per corner
// (order: top-left, top-right, bottom-right, bottom-left), which is what an
// affine BG/OBJ needs -- its screen rectangle maps to a rotated/scaled
// parallelogram in texture space. GX interpolates UVs linearly across the quad
// with w == 1, and the affine transform is itself linear in screen (x,y), so
// the 4 corner UVs reproduce GPU.cpp's per-pixel `X += PA` / `Y += PC` walk.
static void gxDsBDrawQuadFree(GXTexObj *tex, f32 x0, f32 y0, f32 x1, f32 y1,
                              f32 u0, f32 v0, f32 u1, f32 v1, f32 u2, f32 v2, f32 u3, f32 v3)
{
	GX_LoadTexObj(tex, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x0, y0); GX_TexCoord2f32(u0, v0);
		GX_Position2f32(x1, y0); GX_TexCoord2f32(u1, v1);
		GX_Position2f32(x1, y1); GX_TexCoord2f32(u2, v2);
		GX_Position2f32(x0, y1); GX_TexCoord2f32(u3, v3);
	GX_End();
}

// The CPU reference samples texel floor(U) where U is the running 8.8 value
// at the pixel's own (integer) position. GX_NEAR samples at the pixel's
// SAMPLE POINT, and the quad's corner UVs are interpolated to there. That
// sample point is NOT the geometric pixel centre 0.5: the console GPU places
// it at 7/12 of a pixel (Dolphin's VertexShaderManager documents this as
// "pixel_center_correction = 7/12 - 0.5" and reproduces it). Found the hard
// way: assuming 0.5 made ~5% of texels of a rotated/scaled BG land one texel
// off in Dolphin; a pure translation or an integer-aligned scale can't see it,
// which is why SM64DS's scrolling clouds were byte-exact even before the fix.
//
// The corners are given the value that makes the interpolated sample at pixel
// (i,r) equal U(i,r) + 1/512 -- half a fixed-point step INTO the correct
// texel (every U the CPU can produce is a multiple of 1/256, so that is the
// maximum-margin choice for arbitrary steps; a 1:1 unrotated BG would
// otherwise sit exactly on texel boundaries; coarser steps get more, below):
//   corner = U(corner) + 1/512 - t*(dA + dB)/256          t = sample point
// `num` is U(corner) as the 8.8 numerator, dA/dB the per-column / per-row
// 8.8 steps. All in double, narrowed once.
//
// t: 149/256 = 0.58203125, NOT the nominal 7/12 = 0.58333. The host GPU snaps
// the sample point to its 8-bit sub-pixel grid, which turns Dolphin's 7/12
// into 0.5 + 21/256; with t = 7/12 the residual error (0.0013 px, x a 2.0
// matrix entry) exceeds the 1/512-texel margin and lattice-edge texels flip
// (measured: a 2x-zoomed BG and a small affine OBJ mismatched with 7/12 and
// were byte-exact with 149/256; see the log's task 8 section). On another
// host GPU or on real hardware the true value may differ by ~0.001 px, which
// can only ever move a texel that sits within ~0.004 of a texel edge.
//
// When the steps are coarser than 1/256 the margin grows. With g the largest power of two (up to
// 256) dividing both dA and dB, every pixel's U in the quad has the corner's fraction modulo g, so
// all of them can take the same offset m and stay inside the correct texel for any m in
// [-(num mod g), g - (num mod g)) (g = 256, whole-texel steps: 1:1, flips, integer zooms, any
// translation: anywhere in the texel). Real hardware does not hold the 1/512 margin: a 1:1 bitmap
// BG sampled one texel up-left, the whole layer moved 1 px right and down (PH's Engine B shows the
// display capture that way on every other frame: the bottom screen's left / bottom edges
// flickered). Dolphin's Software Renderer shows the same: it reads UVs at pixel + 0.495
// (kGxSamplePointLo), truncated to 1/128 texel (2 steps); its OpenGL backend, at 149/256, does
// not. So m is centred in that window for every reader between the two, i.e. for a sample moved
// by anything in [lo, hi] (gxAffineMargin), and, where the window is too narrow for that (steps
// with few trailing zero bits: rotations), clamped to keep the OpenGL backend's own 1/512.
static const double kGxSamplePoint = 149.0 / 256.0;
static const double kGxSamplePointLo = 0.495;
static inline double gxAffineMargin(s32 num, s32 dA, s32 dB)
{
	const s32 b = dA | dB | 256, g = b & -b;
	const double e = (kGxSamplePointLo - kGxSamplePoint) * ((double)dA + (double)dB);
	const double lo = (e < 0.0 ? e : 0.0) - 2.0, hi = e > 0.0 ? e : 0.0;
	const double f = (double)(num & (g - 1));
	double m = ((double)g - lo - hi) * 0.5 - f;
	if (m < 0.5 - f) m = 0.5 - f;
	if (m > (double)g - 0.5 - f) m = (double)g - 0.5 - f;
	return m;
}
static inline f32 gxDsBAffineCorner(s32 num, s32 dA, s32 dB)
{
	return (f32)(((double)num + gxAffineMargin(num, dA, dB) - kGxSamplePoint * ((double)dA + (double)dB)) / 256.0);
}

// ---------------------------------------------------------------------
// Stage 1: bakes
// ---------------------------------------------------------------------
// Smallest power of two >= n. Every affine texture (BG plane or OBJ) is baked
// at a power-of-two size: Dolphin's GX_NEAR sampling of a NON-power-of-two
// texture through an interpolated, sub-texel-exact UV was measured to land
// texels wrongly (a 20-wide texture picked the neighbouring texel on every
// 5th column; 36/132/516-wide ones were off by a small negative bias that
// flips lattice-edge texels), whereas the identical UVs on a 32/64/256-wide
// texture were byte-exact. Exactness of the sample is the whole point of this
// path, so the (transparent) padding is worth the memory.
static inline int gxDsBPopcount(u32 v) { return __builtin_popcount(v); }
static inline int gxDsBPow2Ge(int n)
{
	int p = 1;
	while (p < n) p <<= 1;
	return p;
}

static bool gxDsBEnsureCap(void **buf, u32 *cap, u32 needed)
{
	if (needed <= *cap)
		return *buf != NULL;
	if (*buf) free(*buf);
	*buf = memalign(32, needed);
	*cap = *buf ? needed : 0;
	return *buf != NULL;
}

// One Engine-B text BG plane -> one RGB5A3 texture the size of the BG's full
// tilemap extent (256x256 .. 512x512), so a whole frame of per-band scroll
// is expressible as GX_REPEAT texture-coordinate offsets instead of a
// re-bake per band.
//
// The tilemap/tile addressing below is a direct transcription of GPU.cpp's
// renderline_textBG(), including its two block-offset rules -- a tile row
// past 31 adds `ADDRESS_STEP_512B << ScreenSize` and a tile column past 31
// adds 32*32*2 -- and its exact flip handling (VFlip selects source row
// 7-y, HFlip source column 7-x; the CPU expresses both as reversed
// traversal, which is the same mapping). Every VRAM access goes through
// MMU_gpu_map() so bank mapping/unmapped pages behave identically.
// ---------------------------------------------------------------------
// Task 11: native CI helpers
// ---------------------------------------------------------------------
// Every bake below first writes a linear u16 "palette index" scratch: 0 = transparent
// (palette index 0 of the tile / sprite, or the affine border / padding), otherwise the
// index the CPU reference would look up in the palette it selected (4bpp text:
// palNum*16+idx; 8bpp: idx; extended palette: (palNum<<8)+idx). That one representation
// is then either compacted to CI8/CI4 texels + a TLUT (the normal case) or resolved to
// RGB5A3 through the same palette (the fallback: direct-colour planes never come here;
// multi-slice extended-palette planes and -DDSB_NOCI builds do).
static bool gxDsBEnsureTlut(void **data)
{
	if (!*data) *data = memalign(32, 256 * sizeof(u16));
	return *data != NULL;
}
// tlut[0] transparent; tlut[e] (1 <= e < n) = opaque colour of the palette entry at base+e*2.
static void gxDsBTlutFromPal(u16 *tlut, const u8 *base, int n)
{
	tlut[0] = kDsBTransparentTexel;
	for (int e = 1; e < n; ++e)
		tlut[e] = gxDsBOpaqueTexel(T1ReadWord((void *)base, (u32)e * 2));
}
// Task 23: rebuild ONLY the TLUT of an already-CI, already-valid BG plane cache whose
// recorded VRAM read-set (tilemap + tiles + ext-palette-slice pointer bytes) is clean
// but whose recorded palette read-set was written -- e.g. a palette-fade effect that
// rewrites colours in place without touching a single tile or map byte. The index
// texture (`pc.texData`) is exactly what the last full bake left it as and does not
// need re-decoding, re-swizzling or re-uploading; only the 256-entry RGB5A3 TLUT next
// to it is out of date. Mirrors exactly the TLUT-building block inside
// gxDsBBakeBgPlane()/gxDsBBakeAffineBgPlane() (kept in sync with those, not a
// reimplementation with independent logic) but reads `pc.usedPal`/`pc.cfgExtPal`/
// `pc.cfgColorMode`/`pc.cfgType` (the last full bake's own results) instead of
// re-deriving them from a VRAM walk. Caller has already confirmed `pc.ci` (a
// multi-slice extended-palette plane's RGB5A3 fallback form has no TLUT at all: it
// must always take the full re-resolve path, same as before this task).
static void gxDsBRebuildBgTlut(GxDsBBgPlaneCache &pc, u8 slot)
{
	u8 *const pal = MMU.ARM9_VMEM + kDsBBgPalOff;
	u16 *const tlut = (u16 *)pc.tlutData;
	memset(tlut, 0, 256 * sizeof(u16));
	const bool text4bpp = (pc.cfgType == (u8)BGType_Text) && !pc.cfgColorMode;
	if (text4bpp) {
		for (int pn = 0; pn < 16; ++pn)
			if ((pc.usedPal >> pn) & 1)
				for (int e = 1; e < 16; ++e)
					tlut[pn * 16 + e] = gxDsBOpaqueTexel(T1ReadWord(pal, (u32)(pn * 16 + e) * 2));
	} else if (pc.cfgExtPal) {
		if (pc.usedPal)
			gxDsBTlutFromPal(tlut, pc.cfgExtPal + (u32)__builtin_ctz(pc.usedPal) * 512, 256);
	} else {
		gxDsBTlutFromPal(tlut, pal, 256);
	}
	DCFlushRange(pc.tlutData, 256 * sizeof(u16));
	s_tlutOwner[slot] = NULL;   // force the next gxDsBBindTlut() to reload this name from the new data
}

// Task 23: same idea as gxDsBRebuildBgTlut() for one OBJ slot. An OBJ's TLUT depends
// only on its own fixed (palIndex, depth, extPal-slice) fields -- already the slot's
// own cached fingerprint -- and the current palette bytes, never on the sprite's
// index texture, so this needs no per-sprite "usedPal"-style bookkeeping at all.
static void gxDsBRebuildObjTlut(GxDsBObjTexSlot &slot, u8 tlutSlot)
{
	u8 *const pal = MMU.ARM9_VMEM + kDsBObjPalOff;
	u16 *const tlut = (u16 *)slot.tlutData;
	if (slot.cfgDepth) gxDsBTlutFromPal(tlut, slot.cfgExtPal ? slot.cfgExtPal : pal, 256);
	else gxDsBTlutFromPal(tlut, pal + (u32)slot.cfgPalIndex * 32, 16);
	DCFlushRange(slot.tlutData, (u32)slot.tlutEntries * sizeof(u16));
	s_tlutOwner[tlutSlot] = NULL;
}

// In-place u16 -> u8 compaction (write index i lands at or before read index i).
static void gxDsBCompact8(u16 *buf, u32 n)
{
	u8 *p8 = (u8 *)buf;
	for (u32 i = 0; i < n; ++i) p8[i] = (u8)buf[i];
}
// In-place resolve of an index scratch to RGB5A3 (the fallback / -DDSB_NOCI form).
static void gxDsBResolveScratch(u16 *buf, u32 n, const u8 *pal)
{
	for (u32 i = 0; i < n; ++i) {
		const u16 v = buf[i];
		buf[i] = v ? gxDsBOpaqueTexel(T1ReadWord((void *)pal, (u32)v * 2)) : kDsBTransparentTexel;
	}
}
// Upload `scratch` (w x h palette indices, values < 256 after the caller's slice
// selection) as a CI8 texture object bound to TLUT name `slot`; `tlutData` (256 RGB5A3
// entries) is already filled.
static bool gxDsBUploadCI8(void **texData, u32 *cap, u32 *texBytes, u16 *scratch, int w, int h,
                           GXTexObj *tex, u8 wm, GXTlutObj *tlutObj, void *tlutData, u8 slot)
{
	const u32 needed = (u32)w * h;
	if (!gxDsBEnsureCap(texData, cap, needed))
		return false;
	gxDsBCompact8(scratch, needed);
	GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
	gxSwizzle8bpp((const u8 *)scratch, (u8 *)*texData, blk.texelsWide, blk.texelsTall, w, h);
	DCFlushRange(*texData, needed);
	DCFlushRange(tlutData, 256 * sizeof(u16));
	GX_InitTlutObj(tlutObj, tlutData, GX_TL_RGB5A3, 256);
	GX_InitTexObjCI(tex, *texData, w, h, GX_TF_CI8, wm, wm, GX_FALSE, slot);
	GX_InitTexObjFilterMode(tex, GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
	gxDsBMutantLoad(tlutObj, slot);
	*texBytes = needed;
	return true;
}
#ifdef DSB_STATS
static inline void gxDsBStatBake(bool ci, u32 bytes, u32 rgbEquiv, bool fallback)
{
	if (ci) ++s_dsbBakeCi; else ++s_dsbBakeRgb;
	if (fallback) ++s_dsbBakeFallback;
	s_dsbBakedBytes += bytes;
	s_dsbBakedBytesRgbEquiv += rgbEquiv;
}
#else
#define gxDsBStatBake(a, b, c, d) do { } while (0)
#endif

// The extended BG palette slot a plane samples, or NULL when it uses the
// regular BG palette. Mirrors GPU.cpp exactly: the ext palette only applies
// when DISPCNT.ExBGxPalette_Enable is set AND the plane is a 256-colour text
// BG (renderline_textBG's `if(dispCnt->ExBGxPalette_Enable) pal =
// MMU.ExtPal[core][BGExtPalSlot[num]]`, reached only in the Palette_256
// branch) or a BGType_AffineExt_256x16 plane (extRotBG2). Every other BG kind
// -- 4bpp text, plain affine, 256x1, direct, large-8bpp -- ignores it.
static const u8 *gxDsBExtPalFor(int bg)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	if (!gpu->dispx_st->dispx_DISPCNT.bits.ExBGxPalette_Enable)
		return NULL;
	const BGType t = gpu->BGTypes[bg];
	const bool applies = (t == BGType_Text) ? (gpu->dispx_st->dispx_BGxCNT[bg].bits.Palette_256 != 0)
	                                        : (t == BGType_AffineExt_256x16);
	return applies ? MMU.ExtPal[GXDS_CORE][gpu->BGExtPalSlot[bg]] : NULL;
}

static void gxDsBBakeBgPlaneGeneric(int bg, GxDsBBgPlaneCache &pc)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const _BGxCNT &cnt = gpu->dispx_st->dispx_BGxCNT[bg].bits;
	const int lg = (int)gpu->BGSize[bg][0];
	const int ht = (int)gpu->BGSize[bg][1];
	const u32 tileBase = gpu->BG_tile_ram[bg];
	const u32 mapBase = gpu->BG_map_ram[bg];
	const bool c256 = cnt.Palette_256 != 0;
	const int screenSize = cnt.ScreenSize;
	const u8 *extPal = gxDsBExtPalFor(bg);
	// 256-colour text with ext palettes: index = (tile palNum << 8) + texel
	// (GPU.cpp: `tilePal = pal + ((Palette<<9) & extPalMask)`, 2 bytes/entry).
	u8 *const pal = extPal ? (u8 *)extPal : MMU.ARM9_VMEM + kDsBBgPalOff;
	const int tileBytes = c256 ? 0x40 : 0x20;
	const int rowBytes = c256 ? 8 : 4;

	pc.valid = false;
	pc.entriesOk = false;
	if (lg <= 0 || ht <= 0 || lg > kDsBBgPlaneMaxPx || ht > kDsBBgPlaneMaxPx)
		return;
	if (!gxDsBEnsureBgScratch((u32)lg * ht))
		return;

	// Task 10: record the read-set (see gxDsBDeps). Tiles are recorded once per tile
	// number (a 64-byte tile never straddles a 16KB page, so its rows sit at fixed
	// offsets from its own start); sub-palettes once per palNum.
	gxDsBRecBegin(&pc.deps);
	GxDsBRecGuard recGuard;
	u32 seenTile[32] = { 0 };
	u32 seenPal = 0;
	u32 usedPal = 0;   // task 11: palNums with at least one opaque texel (bit palNum)
	if (c256 && !extPal)
		gxDsBRecPal(kDsBBgPalOff, 512);

	for (int ty = 0; ty < ht / 8; ++ty) {
		u32 rowMap = mapBase + (u32)(ty & 31) * 64;
		if (ty > 31)
			rowMap += (u32)ADDRESS_STEP_512B << screenSize;
		for (int tx = 0; tx < lg / 8; ++tx) {
			u32 mapAddr = rowMap + (u32)((tx & 31) << 1);
			if (tx > 31)
				mapAddr += 32 * 32 * 2;
			const void *const mapHost = MMU_gpu_map(mapAddr);
			gxDsBRecVram(mapHost, 2);
			u16 entry = T1ReadWord((void *)mapHost, 0);
			int tileNum = entry & 0x3FF;
			bool hflip = ((entry >> 10) & 1) != 0;
			bool vflip = ((entry >> 11) & 1) != 0;
			int palNum = (entry >> 12) & 0xF;
			if (!((seenTile[tileNum >> 5] >> (tileNum & 31)) & 1)) {
				seenTile[tileNum >> 5] |= 1u << (tileNum & 31);
				gxDsBRecVram(MMU_gpu_map(tileBase + (u32)tileNum * tileBytes), (u32)tileBytes);
			}
			if (!((seenPal >> palNum) & 1)) {
				seenPal |= 1u << palNum;
				if (extPal) gxDsBRecVram(extPal + (u32)palNum * 512, 512);       // ext slot: 16 palettes x 256 x 2B
				else if (!c256) gxDsBRecPal(kDsBBgPalOff + (u32)palNum * 32, 32); // 4bpp: its own 16-colour sub-palette
			}

			bool anyOpaque = false;
			for (int sy = 0; sy < 8; ++sy) {
				int srcY = vflip ? 7 - sy : sy;
				const u8 *line = (const u8 *)MMU_gpu_map(tileBase + (u32)tileNum * tileBytes + (u32)srcY * rowBytes);
				u16 *out = s_bgBakeScratch + (u32)(ty * 8 + sy) * lg + tx * 8;
				for (int sx = 0; sx < 8; ++sx) {
					int srcX = hflip ? 7 - sx : sx;
					int idx;
					if (c256) {
						idx = line[srcX];
					} else {
						u8 b = line[srcX >> 1];
						idx = (srcX & 1) ? (b >> 4) : (b & 0xF);
					}
					if (!idx) {
						out[sx] = 0;
					} else {
						anyOpaque = true;
						// palette index the CPU reference would look up (== the CI8 combined index for 4bpp)
						out[sx] = (u16)(c256 ? (extPal ? (palNum << 8) + idx : idx) : (palNum * 16 + idx));
					}
				}
			}
			if (anyOpaque) usedPal |= 1u << palNum;
		}
	}

	// Task 11: format decision. 4bpp text (combined index) and 8bpp text on the regular
	// palette are always CI8; 8bpp text on an extended palette is CI8 only if the plane
	// uses a single 256-colour slice (a tile's palNum picks the slice and GX binds one
	// TLUT per texture -- a multi-slice plane falls back to pre-resolved RGB5A3).
	bool ci = true;
	if (extPal && gxDsBPopcount(usedPal) > 1) ci = false;
#ifdef DSB_NOCI
	ci = false;
#endif
	const u32 texels = (u32)lg * ht;
	pc.wpx = (u16)lg;
	pc.hpx = (u16)ht;
	if (ci) {
		if (!gxDsBEnsureTlut(&pc.tlutData))
			return;
		u16 *tlut = (u16 *)pc.tlutData;
		memset(tlut, 0, 256 * sizeof(u16));
		if (!c256) {
			// 4bpp: TLUT entry palNum*16+e for every sub-bank with an opaque texel (the rest are
			// never sampled and stay 0, which keeps the TLUT a pure function of the recorded read-set).
			for (int pn = 0; pn < 16; ++pn)
				if ((usedPal >> pn) & 1)
					for (int e = 1; e < 16; ++e)
						tlut[pn * 16 + e] = gxDsBOpaqueTexel(T1ReadWord(pal, (u32)(pn * 16 + e) * 2));
		} else if (!extPal) {
			gxDsBTlutFromPal(tlut, pal, 256);
		} else if (usedPal) {
			gxDsBTlutFromPal(tlut, extPal + (u32)__builtin_ctz(usedPal) * 512, 256);
		}
		pc.tlutEntries = 256;
		if (!gxDsBUploadCI8(&pc.texData, &pc.texDataCap, &pc.texBytes, s_bgBakeScratch, lg, ht,
		                    &pc.texObj, GX_REPEAT, &pc.tlutObj, pc.tlutData, gxDsBBgSlotFor(bg)))
			return;
	} else {
		gxDsBResolveScratch(s_bgBakeScratch, texels, pal);
		u32 needed = texels * sizeof(u16);
		if (!gxDsBEnsureCap(&pc.texData, &pc.texDataCap, needed))
			return;
		GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
		gxSwizzle16bpp(s_bgBakeScratch, (u16 *)pc.texData, blk.texelsWide, blk.texelsTall, lg, ht);
		DCFlushRange(pc.texData, needed);
		GX_InitTexObj(&pc.texObj, pc.texData, lg, ht, GX_TF_RGB5A3, GX_REPEAT, GX_REPEAT, GX_FALSE);
		// GX_NEAR, not GX_InitTexObj's default GX_LINEAR: this is an emulated
		// 2D framebuffer sampled 1:1, so any bilinear tap mixes a texel with
		// its neighbours instead of reproducing it. Found by A/B rather than
		// by inspection -- see the copy-filter comment in
		// gxDsEngineBRenderFrame() for the measurement that exposed it.
		GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR);
		pc.texBytes = needed;
	}
	pc.ci = ci;
	gxDsBStatBake(ci, pc.texBytes, texels * 2, extPal && !ci);
	pc.bufW = (u16)lg;
	pc.bufH = (u16)ht;
	pc.cfgTileBase = tileBase;
	pc.cfgMapBase = mapBase;
	pc.cfgColorMode = (u8)(c256 ? 1 : 0);
	pc.cfgScreenSize = (u8)screenSize;
	pc.cfgType = (u8)BGType_Text;
	pc.cfgWrap = 0;
	pc.cfgBorderless = 0;
	pc.cfgAuxBase = 0;
	pc.cfgExtPal = extPal;
	pc.cfgFx = (u16)((s_bakeFadeMode << 8) | s_bakeFadeLvl);
	pc.usedPal = usedPal;   // task 23: which sub-banks/slice this bake's index data actually references
	pc.valid = true;
}

// Task gebake: is the LCDC page `host` (an MMU_gpu_map() pointer) written since the last frame?
static inline bool gxDsBHostPageDirty(const void *host)
{
	const u32 off = (u32)((const u8 *)host - (const u8 *)MMU.ARM9_LCD);
	return off < kDsBLcdcBytes && GXDS_PLAN.vram.isPageDirty(off >> 10);
}
// Task kn-perf: some byte of [host, host+len) was written this frame (64-byte chunks, s_vramChunk).
static inline bool gxDsBHostBytesDirty(const void *host, u32 len)
{
	const u32 off = (u32)((const u8 *)host - (const u8 *)MMU.ARM9_LCD);
	if (off >= kDsBLcdcBytes || !GXDS_PLAN.vram.anyDirty()) return false;
	u32 c1 = (off + len - 1) >> 6;
	if (c1 >= kDsBVramChunks) c1 = kDsBVramChunks - 1;
	for (u32 c = off >> 6; c <= c1; ++c)
		if ((s_vramChunk[c >> 5] >> (c & 31)) & 1) return true;
	return false;
}

// Task gebake: gxDsBBakeBgPlaneGeneric() for the case that is always CI8 (a text plane on the
// regular palette, no -DDSB_NOCI): the same decode, but each tile is written straight into
// its final GX CI8 layout (an 8x8 tile is two 8x4 GX blocks) in the plane's own texture
// buffer. The generic path decodes to a u16 scratch, compacts it to u8 and swizzles it
// texel by texel (~19 cycles a texel, the whole 256x256 plane, every bake); this is a byte
// or word copy per tile row. Bytes, TLUT, texobj and read-set are identical to the generic
// bake's.
// PARTIAL: `pc` holds the bake of the same configuration (the caller's fingerprint check
// passed) and only VRAM it read has been written since. Then only the tiles whose map entry
// or tile data sit in a written LCDC page are decoded again (their texels are a pure function
// of those bytes, and the palette number for 4bpp); every other tile's texels are already
// right. The read-set keeps what it had and gains what the decoded tiles read, and usedPal
// keeps its bits (both may then name a little more than the plane uses, which only costs a
// spurious re-bake / an unsampled TLUT entry, as a plane whose map changed to skip a tile
// already could).
static void gxDsBBakeBgPlaneCI(int bg, GxDsBBgPlaneCache &pc, bool partial)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const _BGxCNT &cnt = gpu->dispx_st->dispx_BGxCNT[bg].bits;
	const int lg = (int)gpu->BGSize[bg][0];
	const int ht = (int)gpu->BGSize[bg][1];
	const u32 tileBase = gpu->BG_tile_ram[bg];
	const u32 mapBase = gpu->BG_map_ram[bg];
	const bool c256 = cnt.Palette_256 != 0;
	const int screenSize = cnt.ScreenSize;
	u8 *const pal = MMU.ARM9_VMEM + kDsBBgPalOff;
	const int tileBytes = c256 ? 0x40 : 0x20;
	const int rowBytes = c256 ? 8 : 4;

	pc.valid = false;
	if (lg <= 0 || ht <= 0 || lg > kDsBBgPlaneMaxPx || ht > kDsBBgPlaneMaxPx) {
		pc.entriesOk = false;
		return;
	}
	const u32 texels = (u32)lg * ht;
	const u32 tw = (u32)lg >> 3;          // tiles per row
	{
		// (a buffer that had to grow lost its texels: nothing to update in place)
		const void *const before = pc.texData;
		if (!gxDsBEnsureCap(&pc.texData, &pc.texDataCap, texels + tw * (u32)(ht >> 3) * 2)) {
			pc.entriesOk = false;
			return;
		}
		if (pc.texData != before) { partial = false; pc.entriesOk = false; }
	}
	if (!gxDsBEnsureTlut(&pc.tlutData)) {
		pc.entriesOk = false;
		return;
	}
	const bool useEnt = partial && pc.entriesOk;
	pc.entriesOk = false;   // (until this bake has filled it in)

	// Task 10: record the read-set (see gxDsBDeps), as the generic bake does; a partial bake
	// adds to the previous one instead of starting it over.
	if (partial) {
		s_rec = &pc.deps;
		s_recLastPage = ~0u;
	} else {
		gxDsBRecBegin(&pc.deps);
	}
	GxDsBRecGuard recGuard;
	u32 seenTile[32] = { 0 };
	u32 seenPal = 0;
	u32 usedPal = partial ? pc.usedPal : 0;
	if (c256)
		gxDsBRecPal(kDsBBgPalOff, 512);

	u8 *const dst = (u8 *)pc.texData;
	u16 *const ent = (u16 *)(dst + texels);   // tilemap entries seen by this bake
	const u32 bw = (u32)lg >> 3;          // GX blocks (8 texels wide) per row
	u32 wLo = ~0u, wHi = 0;               // byte range of the texture written

	for (int ty = 0; ty < ht / 8; ++ty) {
		u32 rowMap = mapBase + (u32)(ty & 31) * 64;
		if (ty > 31)
			rowMap += (u32)ADDRESS_STEP_512B << screenSize;
		for (int tx = 0; tx < lg / 8; ++tx) {
			u32 mapAddr = rowMap + (u32)((tx & 31) << 1);
			if (tx > 31)
				mapAddr += 32 * 32 * 2;
			const void *const mapHost = MMU_gpu_map(mapAddr);
			const u16 entry = T1ReadWord((void *)mapHost, 0);
			const int tileNum = entry & 0x3FF;
			const u8 *const tileHost = (const u8 *)MMU_gpu_map(tileBase + (u32)tileNum * tileBytes);
			u16 &prevEntry = ent[(u32)ty * tw + (u32)tx];
			// Partial: this tile is up to date unless its map entry changed (compared with the
			// one the texels were baked from when we have it, else: its map page was written)
			// or its tile data page was written.
			const bool entryUnchanged = useEnt ? (prevEntry == entry) : !gxDsBHostPageDirty(mapHost);
			prevEntry = entry;
			if (partial && entryUnchanged && !gxDsBHostPageDirty(tileHost))
				continue;
			gxDsBRecVram(mapHost, 2);
			const bool hflip = ((entry >> 10) & 1) != 0;
			const bool vflip = ((entry >> 11) & 1) != 0;
			const int palNum = (entry >> 12) & 0xF;
			if (!((seenTile[tileNum >> 5] >> (tileNum & 31)) & 1)) {
				seenTile[tileNum >> 5] |= 1u << (tileNum & 31);
				gxDsBRecVram(tileHost, (u32)tileBytes);
			}
			if (!((seenPal >> palNum) & 1)) {
				seenPal |= 1u << palNum;
				if (!c256) gxDsBRecPal(kDsBBgPalOff + (u32)palNum * 32, 32);   // 4bpp: its own 16-colour sub-palette
			}

			const u32 off0 = ((u32)(2 * ty) * bw + (u32)tx) << 5;   // texel rows 0-3 of the tile
			const u32 off1 = off0 + (bw << 5);                      // texel rows 4-7
			if (off0 < wLo) wLo = off0;
			if (off1 + 32 > wHi) wHi = off1 + 32;
			u8 *const blk0 = dst + off0;
			u8 *const blk1 = dst + off1;
			u32 acc = 0;   // OR of the tile's texels: nonzero == some opaque texel
			for (int sy = 0; sy < 8; ++sy) {
				const int srcY = vflip ? 7 - sy : sy;
				const u8 *line = tileHost + (u32)srcY * rowBytes;
				u8 *out = ((sy < 4) ? blk0 : blk1) + (sy & 3) * 8;
				if (c256) {
					// texel == palette index (0 stays transparent)
					if (!hflip) {
						const u32 a = ((const u32 *)line)[0], b = ((const u32 *)line)[1];
						((u32 *)out)[0] = a; ((u32 *)out)[1] = b;
						acc |= a | b;
					} else {
						for (int sx = 0; sx < 8; ++sx) { const u8 v = line[7 - sx]; out[sx] = v; acc |= v; }
					}
				} else {
					// 4bpp: texel == palNum*16 + nibble (0 stays transparent)
					const u32 pb = (u32)palNum << 4;
					for (int sx = 0; sx < 8; ++sx) {
						const int srcX = hflip ? 7 - sx : sx;
						const u8 b = line[srcX >> 1];
						const u32 nib = (srcX & 1) ? (u32)(b >> 4) : (u32)(b & 0xF);
						const u32 t = nib ? (pb | nib) : 0;
						out[sx] = (u8)t;
						acc |= t;
					}
				}
			}
			if (acc) usedPal |= 1u << palNum;
		}
	}

	// Task 11: format is CI8 (see above): TLUT as the generic bake builds it.
	u16 *tlut = (u16 *)pc.tlutData;
	memset(tlut, 0, 256 * sizeof(u16));
	if (!c256) {
		// 4bpp: TLUT entry palNum*16+e for every sub-bank with an opaque texel (the rest are
		// never sampled and stay 0, which keeps the TLUT a pure function of the recorded read-set).
		for (int pn = 0; pn < 16; ++pn)
			if ((usedPal >> pn) & 1)
				for (int e = 1; e < 16; ++e)
					tlut[pn * 16 + e] = gxDsBOpaqueTexel(T1ReadWord(pal, (u32)(pn * 16 + e) * 2));
	} else {
		gxDsBTlutFromPal(tlut, pal, 256);
	}
	pc.tlutEntries = 256;
	// (gxDsBUploadCI8()'s tail, the texel data being in place already)
	if (partial) {
		if (wLo < wHi) DCFlushRange(dst + wLo, wHi - wLo);
	} else {
		DCFlushRange(pc.texData, texels);
	}
	DCFlushRange(pc.tlutData, 256 * sizeof(u16));
	GX_InitTlutObj(&pc.tlutObj, pc.tlutData, GX_TL_RGB5A3, 256);
	GX_InitTexObjCI(&pc.texObj, pc.texData, lg, ht, GX_TF_CI8, GX_REPEAT, GX_REPEAT, GX_FALSE, gxDsBBgSlotFor(bg));
	GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
	gxDsBMutantLoad(&pc.tlutObj, gxDsBBgSlotFor(bg));
	pc.texBytes = texels;

	pc.wpx = (u16)lg;
	pc.hpx = (u16)ht;
	pc.ci = true;
	gxDsBStatBake(true, pc.texBytes, texels * 2, false);
	pc.bufW = (u16)lg;
	pc.bufH = (u16)ht;
	pc.cfgTileBase = tileBase;
	pc.cfgMapBase = mapBase;
	pc.cfgColorMode = (u8)(c256 ? 1 : 0);
	pc.cfgScreenSize = (u8)screenSize;
	pc.cfgType = (u8)BGType_Text;
	pc.cfgWrap = 0;
	pc.cfgBorderless = 0;
	pc.cfgAuxBase = 0;
	pc.cfgExtPal = NULL;
	pc.cfgFx = (u16)((s_bakeFadeMode << 8) | s_bakeFadeLvl);
	pc.usedPal = usedPal;
	pc.entriesOk = true;
	pc.valid = true;
}

static void gxDsBBakeBgPlane(int bg, GxDsBBgPlaneCache &pc, bool partial = false)
{
#ifndef DSB_NOCI
	{
		// (GX's CI8 block is 8x4 texels; a text plane is a whole number of 8x8 tiles.)
		const GXBlockShape blk = gxBlockShape(GXTEXFMT_CI8);
		GPU *gpu = GXDS_SCREEN.gpu;
		if (blk.texelsWide == 8 && blk.texelsTall == 4 && !gxDsBExtPalFor(bg) &&
		    (gpu->BGSize[bg][0] & 7) == 0 && (gpu->BGSize[bg][1] & 7) == 0) {
			gxDsBBakeBgPlaneCI(bg, pc, partial);
			return;
		}
	}
#endif
	gxDsBBakeBgPlaneGeneric(bg, pc);
}

// Task 8: one affine-flavoured BG plane -> one RGB5A3 texture.
//
// Covers BGType_Affine (1-byte map entries, no flip), BGType_AffineExt_256x16
// (2-byte entries WITH per-tile H/V flip, 8bpp tiles; the entry's palette bits
// only matter with extended palettes, which are out of scope), _256x1 (an
// 8bpp bitmap), _Direct (a 15-bit direct-colour bitmap whose bit 15 is the
// per-pixel opaque flag) and BGType_Large8bpp (a big 8bpp bitmap). Every
// address/decode rule below is transcribed from GPU.cpp's rot_tiled_8bit_entry,
// rot_tiled_16bit_entry, rot_256_map and rot_BMP_map -- NOT from the GBA
// slice: in particular the DS extended-affine map entry is 16-bit TILEENTRY
// layout (TileNum 10 bits, HFlip bit 10, VFlip bit 11), which the GBA's
// 1-byte affine map has no analogue of.
//
// Transparent-border technique (same as gx_gba_render.cpp): when the plane's
// overflow-wrap bit is clear an out-of-map sample must read TRANSPARENT (the
// CPU simply skips such a pixel), so the map is baked inside a 1-texel
// transparent border and sampled GX_CLAMP; when it wraps, the plane is baked
// at exactly its own power-of-two size and sampled GX_REPEAT (== the CPU's
// `& (wh-1)`). The bordered size is padded up to the next power of two (see
// gxDsBPow2Ge for why non-power-of-two affine textures are avoided).
//
// Row/tile address mapping: the CPU calls MMU_gpu_map() once per *pixel* on
// (base + linear offset). Bases are 16KB-aligned (MMU_BBG + n*16KB), a 64-byte
// tile block never straddles a 16KB page, and a bitmap row (<= 1024 bytes,
// row starts at multiples of its own power-of-two length) never does either,
// so mapping once per tile / once per row resolves to exactly the same host
// bytes.
static void gxDsBBakeAffineBgPlane(int bg, GxDsBBgPlaneCache &pc)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const _BGxCNT &cnt = gpu->dispx_st->dispx_BGxCNT[bg].bits;
	const BGType type = gpu->BGTypes[bg];
	const int lg = (int)gpu->BGSize[bg][0];
	const int ht = (int)gpu->BGSize[bg][1];
	const bool wrap = cnt.PaletteSet_Wrap != 0;
	u8 *const pal = MMU.ARM9_VMEM + kDsBBgPalOff;

	pc.valid = false;
	pc.entriesOk = false;
	if (lg <= 0 || ht <= 0 || lg > 1024 || ht > 1024)
		return;
	const int border = wrap ? 0 : 1;
	const int bufW = wrap ? lg : gxDsBPow2Ge(lg + 2);
	const int bufH = wrap ? ht : gxDsBPow2Ge(ht + 2);
	if (bufW > 1024 || bufH > 1024)
		return; // scope check bails these frames; defensive
	// (a tiled plane's map entries, kept behind the texels for gxDsBBakeAffineBgPlanePartial)
	const u32 entries = (type == BGType_Affine || type == BGType_AffineExt_256x16) ? (u32)(lg >> 3) * (ht >> 3) : 0;
	if (!gxDsBEnsureBgScratch((u32)bufW * bufH + entries))
		return;

	gxDsBRecBegin(&pc.deps);   // task 10: read-set (see gxDsBDeps)
	GxDsBRecGuard recGuard;
	u16 *const buf = s_bgBakeScratch;
	if (!wrap)
		memset(buf, 0, (size_t)bufW * bufH * sizeof(u16)); // 0 == transparent (index 0 / RGB5A3 alpha 0)

	// BGType_AffineExt_256x16 with DISPCNT.ExBGxPalette_Enable: the tile's
	// 4-bit palette number selects one of 16 256-entry palettes in the ext
	// slot (rot_tiled_16bit_entry<extPal=true>: `pal[(entry + (Palette<<8))<<1]`).
	const u8 *extPal = gxDsBExtPalFor(bg);
	// The 256-entry regular palette is read by every indexed flavour except an
	// extended-palette 256x16 (and a direct-colour bitmap never touches a palette).
	if (type != BGType_AffineExt_Direct && !(type == BGType_AffineExt_256x16 && extPal))
		gxDsBRecPal(kDsBBgPalOff, 512);
	u32 seenExtPal = 0;
	u32 usedPal = 0;   // task 11: ext-palette slices with an opaque texel

	const u32 tileBase = gpu->BG_tile_ram[bg];
	const u32 mapBase = gpu->BG_map_ram[bg];
	u32 auxBase = 0;
	const bool indexed = (type != BGType_AffineExt_Direct);

	// Task 11: every indexed flavour writes its palette index (0 = transparent) into the
	// scratch; format selection / TLUT / RGB5A3 resolve happen after the walk. (The
	// direct-colour bitmap writes RGB5A3 texels straight away and stays RGB5A3.)
	if (type == BGType_Affine || type == BGType_AffineExt_256x16) {
		const int tw = lg >> 3, th = ht >> 3;
		u16 *ent = buf + (u32)bufW * bufH;
		for (int ty = 0; ty < th; ++ty) {
			for (int tx = 0; tx < tw; ++tx) {
				int tileNum, palNum = 0;
				bool hflip = false, vflip = false;
				if (type == BGType_Affine) {
					const void *const mh = MMU_gpu_map(mapBase + (u32)(tx + ty * tw));
					gxDsBRecVram(mh, 1);
					tileNum = *(const u8 *)mh;
					*ent++ = (u16)tileNum;
				} else {
					const void *const mh = MMU_gpu_map(mapBase + (((u32)(tx + ty * tw)) << 1));
					gxDsBRecVram(mh, 2);
					u16 e = T1ReadWord((void *)mh, 0);
					*ent++ = e;
					tileNum = e & 0x3FF;
					hflip = ((e >> 10) & 1) != 0;
					vflip = ((e >> 11) & 1) != 0;
					palNum = (e >> 12) & 0xF;
				}
				const u8 *tile = (const u8 *)MMU_gpu_map(tileBase + ((u32)tileNum << 6));
				gxDsBRecVram(tile, 64);   // (the recorder de-duplicates consecutive same-page marks)
				if (extPal && !((seenExtPal >> palNum) & 1)) {
					seenExtPal |= 1u << palNum;
					gxDsBRecVram(extPal + (u32)palNum * 512, 512);
				}
				const u16 base = (u16)(extPal ? (palNum << 8) : 0);
				bool anyOpaque = false;
				for (int sy = 0; sy < 8; ++sy) {
					const u8 *row = tile + (vflip ? 7 - sy : sy) * 8;
					u16 *out = buf + (u32)(ty * 8 + sy + border) * bufW + tx * 8 + border;
					for (int sx = 0; sx < 8; ++sx) {
						int idx = row[hflip ? 7 - sx : sx];
						out[sx] = idx ? (u16)(base + idx) : 0;
						anyOpaque |= (idx != 0);
					}
				}
				if (anyOpaque && extPal) usedPal |= 1u << palNum;
			}
		}
	} else if (type == BGType_AffineExt_256x1 || type == BGType_Large8bpp) {
		auxBase = (type == BGType_Large8bpp) ? gpu->BG_bmp_large_ram[bg] : gpu->BG_bmp_ram[bg];
		for (int y = 0; y < ht; ++y) {
			const u8 *row = (const u8 *)MMU_gpu_map(auxBase + (u32)y * lg);
			gxDsBRecVram(row, (u32)lg);
			u16 *out = buf + (u32)(y + border) * bufW + border;
			for (int x = 0; x < lg; ++x)
				out[x] = row[x];
		}
	} else if (type == BGType_AffineExt_Direct) {
		auxBase = gpu->BG_bmp_ram[bg];
		for (int y = 0; y < ht; ++y) {
			void *row = MMU_gpu_map(auxBase + (((u32)y * lg) << 1));
			gxDsBRecVram(row, (u32)lg << 1);
			u16 *out = buf + (u32)(y + border) * bufW + border;
			for (int x = 0; x < lg; ++x) {
				u16 c = T1ReadWord(row, (u32)x << 1);
				out[x] = (c & 0x8000) ? gxDsBOpaqueTexel(c) : kDsBTransparentTexel;
			}
		}
	} else {
		return;
	}

	const bool sliceOk = !(extPal && type == BGType_AffineExt_256x16 && gxDsBPopcount(usedPal) > 1);
	bool ci = indexed && sliceOk;
#ifdef DSB_NOCI
	ci = false;
#endif
	const u32 texels = (u32)bufW * bufH;
	const u8 wm = wrap ? GX_REPEAT : GX_CLAMP;
	if (entries && !gxDsBEnsureCap(&pc.texData, &pc.texDataCap, texels * (ci ? 1 : 2) + entries * 2))
		return;
	if (ci) {
		if (!gxDsBEnsureTlut(&pc.tlutData))
			return;
		u16 *tlut = (u16 *)pc.tlutData;
		memset(tlut, 0, 256 * sizeof(u16));
		if (type == BGType_AffineExt_256x16 && extPal) {
			if (usedPal) gxDsBTlutFromPal(tlut, extPal + (u32)__builtin_ctz(usedPal) * 512, 256);
		} else {
			gxDsBTlutFromPal(tlut, pal, 256);   // index 0 transparent, 1..255 from the regular BG palette bank
		}
		pc.tlutEntries = 256;
		if (!gxDsBUploadCI8(&pc.texData, &pc.texDataCap, &pc.texBytes, buf, bufW, bufH,
		                    &pc.texObj, wm, &pc.tlutObj, pc.tlutData, gxDsBBgSlotFor(bg)))
			return;
	} else {
		if (indexed)
			gxDsBResolveScratch(buf, texels, (type == BGType_AffineExt_256x16 && extPal) ? extPal : pal);
		u32 needed = texels * sizeof(u16);
		if (!gxDsBEnsureCap(&pc.texData, &pc.texDataCap, needed))
			return;
		GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
		gxSwizzle16bpp(buf, (u16 *)pc.texData, blk.texelsWide, blk.texelsTall, bufW, bufH);
		DCFlushRange(pc.texData, needed);
		GX_InitTexObj(&pc.texObj, pc.texData, bufW, bufH, GX_TF_RGB5A3, wm, wm, GX_FALSE);
		GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
		pc.texBytes = needed;
	}
	pc.ci = ci;
	gxDsBStatBake(ci, pc.texBytes, texels * 2, indexed && !ci && !sliceOk);
	pc.wpx = (u16)lg;
	pc.hpx = (u16)ht;
	pc.bufW = (u16)bufW;
	pc.bufH = (u16)bufH;
	pc.cfgTileBase = tileBase;
	pc.cfgMapBase = mapBase;
	pc.cfgColorMode = (u8)(cnt.Palette_256 ? 1 : 0);
	pc.cfgScreenSize = (u8)cnt.ScreenSize;
	pc.cfgType = (u8)type;
	pc.cfgWrap = (u8)(wrap ? 1 : 0);
	pc.cfgAuxBase = auxBase;
	pc.cfgExtPal = extPal;
	pc.cfgFx = (u16)((s_bakeFadeMode << 8) | s_bakeFadeLvl);
	pc.usedPal = usedPal;   // task 23: see gxDsBBakeBgPlane's identical field for the rationale
	pc.cfgBorderless = 0;
	if (entries) {
		memcpy((u8 *)pc.texData + pc.texBytes, buf + texels, entries * 2);
		pc.entriesOk = true;
	}
	pc.valid = true;
}

// Task kn-perf: PARTIAL re-bake of a tiled affine plane (8-bit map, or 256x16 with or without extended
// palettes), CI8 or RGB5A3. `pc` holds the bake of the same configuration (the caller's fingerprint
// check passed) and only memory it read was written since; then only the tiles whose map entry is another
// one than at the last bake, or whose tile data (or, in RGB5A3, palette slice) had a byte written
// (64-byte chunks, s_vramChunk), are decoded again and written into the swizzled texture in place, with
// the full bake's texel rule (index 0 transparent). A CI8 plane also gets its TLUT again. NSMB animates a
// few background tiles every other frame, which used to re-bake its two 512x512 planes (~22 ms each on the
// Wii); Sonic Rush scrolls by writing a map row or column into both planes nearly every frame. The
// read-set and usedPal gain what the decoded tiles read, as in gxDsBBakeBgPlaneCI's partial form. Returns
// false when the cached texture does not have the layout the bake would produce (a CI8 plane that now
// uses a second palette slice): the caller then bakes all of it.
static bool gxDsBBakeAffineBgPlanePartial(int bg, GxDsBBgPlaneCache &pc)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const int lg = pc.wpx, ht = pc.hpx;
	const int border = pc.cfgWrap ? 0 : 1;
	const u32 bufW = pc.bufW;
	const u8 *const extPal = pc.cfgExtPal;
	const bool e16 = pc.cfgType == (u8)BGType_AffineExt_256x16, ci = pc.ci;
	const u32 tileBase = gpu->BG_tile_ram[bg];
	const u32 mapBase = gpu->BG_map_ram[bg];
	if (!pc.valid || !pc.entriesOk || !(e16 || pc.cfgType == (u8)BGType_Affine) || (!ci && !extPal) ||
	    pc.texBytes != bufW * pc.bufH * (ci ? 1 : 2) || (bufW & 7) || (lg & 7) || (ht & 7) || (tileBase & 0x3FFF))
		return false;
	s_rec = &pc.deps;
	s_recLastPage = ~0u;
	GxDsBRecGuard recGuard;
	u8 *const dst8 = (u8 *)pc.texData;
	u16 *const dst = (u16 *)pc.texData;
	u16 *const ent = (u16 *)(dst8 + pc.texBytes);   // map entries as of the last bake
	const int tw = lg >> 3, th = ht >> 3;
	const u32 rowLen = (u32)tw << (e16 ? 1 : 0);
	u32 usedPal = pc.usedPal;
	// Which tile numbers / palette slices had a byte written. A tile is one chunk and VRAM is mapped in
	// 16KB pages of 256 tiles, so the tiles' bits are the chunk bitmap's own words.
	u32 tileDirty[32] = { 0 };
	u32 sliceDirty = 0, anyDirty = 0;
	for (u32 pg = 0; pg < (e16 ? 4u : 1u); ++pg) {
		const u32 off = (u32)((const u8 *)MMU_gpu_map(tileBase + (pg << 14)) - (const u8 *)MMU.ARM9_LCD);
		if (off < kDsBLcdcBytes) memcpy(tileDirty + pg * 8, s_vramChunk + (off >> 11), 32);
	}
	if (!ci)
		for (int pn = 0; pn < 16; ++pn)
			if (gxDsBHostBytesDirty(extPal + (u32)pn * 512, 512)) sliceDirty |= 1u << pn;
#ifdef DSB_MUTATE_AFFPARTIAL   // mutation: only a written map entry re-decodes a tile (missed tile/palette writes)
	memset(tileDirty, 0, sizeof(tileDirty)); sliceDirty = 0;
#endif
	for (u32 w : tileDirty) anyDirty |= w;
	anyDirty |= sliceDirty;
	for (int ty = 0; ty < th; ++ty) {
		// One map row (tw entries, <= 256 bytes) never crosses a 16KB VRAM page: the map base is
		// 2KB-aligned and the row offset a multiple of the row size, so MMU_gpu_map once per row.
		const u8 *const mrow = (const u8 *)MMU_gpu_map(mapBase + (u32)ty * rowLen);
		if (!anyDirty && !gxDsBHostBytesDirty(mrow, rowLen))
			continue;
		u16 *const erow = ent + (u32)ty * tw;
		u32 wLo = ~0u, wHi = 0;   // byte range of the texture written
		for (int tx = 0; tx < tw; ++tx) {
			const u16 e = e16 ? T1ReadWord((void *)mrow, (u32)tx * 2) : mrow[tx];
			const int tileNum = e & 0x3FF;
			const int palNum = (e >> 12) & 0xF;
			if (e == erow[tx] && !((tileDirty[tileNum >> 5] >> (tileNum & 31)) & 1) && !((sliceDirty >> palNum) & 1))
				continue;
			erow[tx] = e;
			const u8 *const tile = (const u8 *)MMU_gpu_map(tileBase + ((u32)tileNum << 6));
			const u8 *const slice = extPal ? extPal + (u32)palNum * 512 : NULL;
			gxDsBRecVram(mrow + (e16 ? tx * 2 : tx), e16 ? 2 : 1);
			gxDsBRecVram(tile, 64);
			if (slice) gxDsBRecVram(slice, 512);
			const bool hflip = ((e >> 10) & 1) != 0;
			const bool vflip = ((e >> 11) & 1) != 0;
			const u32 x0 = (u32)(tx * 8 + border);
			u32 acc = 0;   // OR of the tile's texels: nonzero == some opaque texel
			for (int sy = 0; sy < 8; ++sy) {
				const u8 *row = tile + (vflip ? 7 - sy : sy) * 8;
				const u32 y = (u32)(ty * 8 + sy + border);
				u32 lo, hi;
				if (ci) {   // 8x4 blocks
					const u32 rb = (((y >> 2) * (bufW >> 3)) << 5) + ((y & 3) << 3);
					lo = rb + ((x0 >> 3) << 5) + (x0 & 7);
					hi = rb + (((x0 + 7) >> 3) << 5) + ((x0 + 7) & 7) + 1;
					if (!border && !hflip) {
						const u32 a = ((const u32 *)row)[0], b = ((const u32 *)row)[1];
						((u32 *)(dst8 + lo))[0] = a; ((u32 *)(dst8 + lo))[1] = b;
						acc |= a | b;
					} else for (u32 sx = 0; sx < 8; ++sx) {
						const u32 x = x0 + sx;
						const u8 idx = row[hflip ? 7 - sx : sx];
						dst8[rb + ((x >> 3) << 5) + (x & 7)] = idx;
						acc |= idx;
					}
				} else {    // 4x4 blocks
					const u32 rb = (((y >> 2) * (bufW >> 2)) << 4) + ((y & 3) << 2);
					lo = (rb + ((x0 >> 2) << 4) + (x0 & 3)) * 2;
					hi = (rb + (((x0 + 7) >> 2) << 4) + ((x0 + 7) & 3) + 1) * 2;
					for (u32 sx = 0; sx < 8; ++sx) {
						const u32 x = x0 + sx;
						const int idx = row[hflip ? 7 - sx : sx];
						dst[rb + ((x >> 2) << 4) + (x & 3)] = idx ? gxDsBOpaqueTexel(T1ReadWord((void *)slice, (u32)idx * 2)) : kDsBTransparentTexel;
						acc |= idx;
					}
				}
				if (lo < wLo) wLo = lo;
				if (hi > wHi) wHi = hi;
			}
			if (acc && extPal) {
				if (ci && (usedPal & ~(1u << palNum))) return false;   // a second slice: no longer one TLUT
				usedPal |= 1u << palNum;
			}
		}
		if (wLo < wHi) DCFlushRange(dst8 + wLo, wHi - wLo);
	}
	pc.usedPal = usedPal;
	if (ci) gxDsBRebuildBgTlut(pc, gxDsBBgSlotFor(bg));
	return true;
}

// Task gxfast-engb-ph: rows [*lo, *hi) (4-aligned) of non-wrapping affine BG `bg` that this
// frame's bands sample, or false if some band can sample outside the plane (it then needs the
// transparent border). GPU.cpp's texel for screen column i of band row r is
// ((X0 + i*PA + r*PB) >> 8, (Y0 + i*PC + r*PD) >> 8), linear in (i, r), so the four band corners
// bound it; with all four inside, no running 28-bit ROTOCOORD value in between can wrap either.
static bool gxDsBAffineRowsInside(int bg, int bandCount, const int *bandStarts, const int *bandEnds,
                                  int *lo, int *hi)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const s64 lg = gpu->BGSize[bg][0], ht = gpu->BGSize[bg][1];
	const int w = bg - 2;
	s64 vmin = ht, vmax = -1;
	for (int b = 0; b < bandCount; ++b) {
		const GxDsBBandRegs &r = GXDS_REGS[b];
		if (!((r.bgEnable >> bg) & 1)) continue;
		for (int s0 = bandStarts[b], s1; s0 < bandEnds[b]; s0 = s1) {   // each affine sub-run (s_affBreak)
			for (s1 = s0 + 1; s1 < bandEnds[b] && !((s_affBreak[s1] >> w) & 1); ++s1) {}
			const GxDsBAffLine &al = s_affLine[s0];
			const s64 X0 = (s32)((u32)al.x[w] << 4) >> 4, Y0 = (s32)((u32)al.y[w] << 4) >> 4;
			const s64 rr = s1 - s0 - 1;
			for (int k = 0; k < 4; ++k) {
				const s64 i = (k & 1) ? kDsBScreenW - 1 : 0, ro = (k & 2) ? rr : 0;
				const s64 tx = (X0 + i * al.pa[w] + ro * al.pb[w]) >> 8;
				const s64 ty = (Y0 + i * al.pc[w] + ro * al.pd[w]) >> 8;
				if (tx < 0 || tx >= lg || ty < 0 || ty >= ht) return false;
				if (ty < vmin) vmin = ty;
				if (ty > vmax) vmax = ty;
			}
		}
	}
	if (vmax < 0) return false;
	*lo = (int)(vmin & ~3);
	*hi = (int)((vmax + 4) & ~3);
	return true;
}

static inline void gxDsBDcbz(void *p) { __asm__ volatile("dcbz 0,%0" : : "r"(p) : "memory"); }

// Two little-endian DS direct-colour pixels (s[0..3]) -> their two RGB5A3 texels, first pixel in
// the high half (the big-endian store order): bit 15 clear -> 0 (transparent), else
// gxPackRGB5A3Opaque(gxExtractBGR555(c)), both lanes at once.
static inline u32 gxDsBDirect2(const u8 *s)
{
	const u32 w = __builtin_bswap32(*(const u32 *)s);   // (p1 << 16) | p0
	u32 c = 0x80008000u | ((w & 0x001F001Fu) << 10) | (w & 0x03E003E0u) | ((w >> 10) & 0x001F001Fu);
	c &= ((w >> 15) & 0x00010001u) * 0xFFFFu;
	return (c << 16) | (c >> 16);
}

// Task gxfast-engb-ph: 4 rows of `w` (a multiple of 4) DS direct-colour pixels -> one row of
// w/4 RGB5A3 4x4 tiles at `dst` (32-byte aligned; each tile is one cache line, claimed with
// dcbz rather than read). Same texels as the generic bakes: bit 15 clear = transparent, else
// gxDsBOpaqueTexel (which also applies a brighten/darken variant's fade).
static void gxDsBDirectTileRow(const u8 *const row[4], u8 *dst, int w)
{
	for (int x = 0; x < w; x += 4, dst += 32) {
		gxDsBDcbz(dst);
		if (s_bakeFadeMode) {
			u16 *o = (u16 *)dst;
			for (int k = 0; k < 4; ++k)
				for (int j = 0; j < 4; ++j) {
					const u16 c = T1ReadWord((void *)row[k], (u32)(x + j) << 1);
					o[k * 4 + j] = (c & 0x8000) ? gxDsBOpaqueTexel(c) : kDsBTransparentTexel;
				}
		} else {
			u32 *o = (u32 *)dst;
			for (int k = 0; k < 4; ++k) {
				o[k * 2] = gxDsBDirect2(row[k] + x * 2);
				o[k * 2 + 1] = gxDsBDirect2(row[k] + x * 2 + 4);
			}
		}
	}
}

// Task gxfast-engb-ph: BGType_AffineExt_Direct, non-wrapping, every sample inside the plane
// (gxDsBAffineRowsInside): no border is needed, so the texture is the plane's own lg x ht
// (both powers of two, see gxDsBPow2Ge), and only rows [rowLo, rowHi) are converted. The
// rest of the texture keeps whatever it held: no band samples it (a later frame that needs
// more rows re-bakes, see gxDsBEnsureBgPlane). Converted straight from VRAM into the RGB5A3
// tiles (gxDsBDirectTileRow) instead of the generic bake's bordered 512x512 scratch + swizzle;
// same texels, same once-per-row MMU_gpu_map().
// Task ph-capgpu: per BG, the pending display capture (GxDsCapSlot index) whose GX copy holds
// exactly rows [s_capBindLo, s_capBindHi) of this direct-colour bitmap, set by gxDsCapPrepareFrame
// (which also made sure nothing else this frame reads the slot's bank); -1 = none.
static s8 s_capBind[4] = { -1, -1, -1, -1 };
static s16 s_capBindLo[4], s_capBindHi[4];
static s8 s_hiBind[4] = { -1, -1, -1, -1 };   // ... and the 2x picture of a capture (GxDsHiCap index) it shows, in a 2x frame
#ifdef DSB_STATS
extern u32 g_gxDsCapStat[];
#endif

static void gxDsBBakeDirectBitmapRows(int bg, GxDsBBgPlaneCache &pc, int rowLo, int rowHi)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const _BGxCNT &cnt = gpu->dispx_st->dispx_BGxCNT[bg].bits;
	const int lg = (int)gpu->BGSize[bg][0];
	const int ht = (int)gpu->BGSize[bg][1];
	pc.valid = false;
	pc.entriesOk = false;
	pc.capBound = false;
	const u32 auxBase = gpu->BG_bmp_ram[bg];
	const u32 needed = (u32)lg * ht * sizeof(u16);
	const int cs = s_capBind[bg], hs = s_bakeFadeMode ? -1 : s_hiBind[bg];
	if (hs >= 0) {   // the 2x picture of that capture (gxDsHiCapBind), as the 1x copy below
		const GxDsHiCap &h = g_gxDsHiCap[hs];
		gxDsBRecBegin(&pc.deps);
		gxDsBRecVram(MMU.ARM9_LCD + h.lo + (u32)rowLo * 512, (u32)(rowHi - rowLo) * 512);
		s_rec = NULL;
		GX_InitTexObj(&pc.texObj, h.buf, lg * h.sx, kDsBScreenH * h.sy, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR);
		pc.capBound = true;
		pc.texBytes = needed;
		pc.ci = false;
	} else if (cs >= 0 && !s_bakeFadeMode && g_gxDsCapSlot[cs].pend && rowLo >= s_capBindLo[bg] && rowHi <= s_capBindHi[bg]) {
		// Task ph-capgpu: the capture's 256x192 RGB5A3 copy is byte for byte the first 48 block rows
		// of this 256-wide bake (opaque texels: gxDsACapPair then gxDsBDirect2 is the identity), so
		// it is the texture, at its own 192-row size (bufH; only rows < 192 are sampled).
		const GxDsCapSlot &cap = g_gxDsCapSlot[cs];
		gxDsBRecBegin(&pc.deps);
		gxDsBRecVram(MMU.ARM9_LCD + cap.lo + (u32)rowLo * 512, (u32)(rowHi - rowLo) * 512);
		s_rec = NULL;
		GX_InitTexObj(&pc.texObj, cap.buf, lg, kDsBScreenH, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR);
		pc.capBound = true;
		pc.texBytes = needed;
		pc.ci = false;
#ifdef DSB_STATS
		++g_gxDsCapStat[kGxDsCapWhyN + 2];
#endif
	} else {
	if (!gxDsBEnsureCap(&pc.texData, &pc.texDataCap, needed))
		return;
	gxDsBRecBegin(&pc.deps);
	GxDsBRecGuard recGuard;
	u8 *const first = (u8 *)pc.texData + (u32)rowLo * lg * sizeof(u16);   // block row rowLo/4
	u8 *dst = first;
	for (int y = rowLo; y < rowHi; y += 4, dst += (u32)lg * 8) {
		const u8 *row[4];
		for (int k = 0; k < 4; ++k) {
			row[k] = (const u8 *)MMU_gpu_map(auxBase + (((u32)(y + k) * lg) << 1));
			gxDsBRecVram(row[k], (u32)lg << 1);
		}
		gxDsBDirectTileRow(row, dst, lg);
	}
	DCFlushRange(first, (u32)(dst - first));
	GX_InitTexObj(&pc.texObj, pc.texData, lg, ht, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&pc.texObj, GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
	pc.texBytes = needed;
	pc.ci = false;
	gxDsBStatBake(false, (u32)(dst - first), (u32)(dst - first), false);
	}
	pc.wpx = (u16)lg;
	pc.hpx = (u16)ht;
	pc.bufW = (u16)lg;
	pc.bufH = (u16)(pc.capBound ? kDsBScreenH : ht);
	pc.cfgTileBase = gpu->BG_tile_ram[bg];
	pc.cfgMapBase = gpu->BG_map_ram[bg];
	pc.cfgColorMode = (u8)(cnt.Palette_256 ? 1 : 0);
	pc.cfgScreenSize = (u8)cnt.ScreenSize;
	pc.cfgType = (u8)BGType_AffineExt_Direct;
	pc.cfgWrap = 0;
	pc.cfgAuxBase = auxBase;
	pc.cfgExtPal = gxDsBExtPalFor(bg);
	pc.cfgFx = (u16)((s_bakeFadeMode << 8) | s_bakeFadeLvl);
	pc.usedPal = 0;
	pc.cfgBorderless = 1;
	pc.bakeRow0 = (s16)rowLo;
	pc.bakeRow1 = (s16)rowHi;
	pc.valid = true;
}

// Task ph-capgpu: can [va, va + len) of this engine's BG / OBJ window (MMU_gpu_map wrapping, 16 KB
// pages) land on LCDC pages [p0, p1]? `runOn`: a read mapped in one page may run on into the
// physically next one (sprite rows; BG reads map every row / tile / entry on its own).
static bool gxDsCapVaTouches(u32 va, u32 len, u32 p0, u32 p1, bool runOn = false)
{
	for (u32 a = va & ~0x3FFFu; a < va + len; a += 0x4000u) {
		const u32 lp = vram_arm9_map[(a >> 14) & (VRAM_ARM9_PAGES - 1)];
		if (lp + (runOn ? 1u : 0u) >= p0 && lp <= p1) return true;
	}
	return false;
}

struct GxDsBObjDraw {
	s16 x, y;
	u16 w, h;          // sprite (texture) size
	u16 boxW, boxH;    // on-screen box: == w,h, or 2x for a double-size affine sprite
	bool affine;
	s16 pa, pb, pc, pd; // 8.8 fixed point OAM rot/scale matrix (affine only)
	u8 priority;
	bool hflip, vflip;
	bool semi;       // task 9: OAM Mode == 1 (semi-transparent: blends with the layer beneath)
	bool depth;      // OAM attr0 bit13: 0 = 16-colour, 1 = 256-colour
	bool bmp;        // task gxfast-engb-ph: Mode 3 bitmap OBJ (plain; alpha = palIndex 1..15)
	u8 palIndex;
	u16 tileIndex;
	u8 oamIndex;
};
static GxDsBObjDraw s_objDraws[128];
static int s_objDrawCount;
static int gxDsBObjIndexAt(const GxDsBObjDraw &d, int sx, int sy);

// Item 44: the OBJ window. GPU.cpp's render_sprite_Win ORs every opaque texel of the plain
// Mode-2 sprites of a line into sprWin[] (same addressing as an ordinary sprite, no priority or
// palette), only on lines that draw OBJ (spriteRender runs under LayersEnable[4]), and
// renderline_checkWindows gives a pixel with sprWin set the WINOBJ layers / effect wherever
// WIN0 and WIN1 do not claim it first. The window sprites of the frame (frame-final OAM, as for
// every other sprite) are gathered here and rasterized on the CPU into s_owMask, an I4 256x192
// 0/15 texture; the band plan splits each run outside WIN0/WIN1 into WINOUT (mask's complement)
// and WINOBJ (mask) draws (gxDsBObjWinMaskOn). Exact: the mask is GPU.cpp's sprWin bit for bit,
// sampled 1:1 by a screen-position texgen and TEV-multiplied in as 0 or 255.
static GxDsBObjDraw s_owSpr[128];
static int s_owSprN = 0;
static bool s_owAny = false;            // this frame's mask has a set texel
static GXMaskTarget s_owMask;           // texData: the I4 texels (texFmt unused: never an EFB copy)
static bool s_owMaskInit = false;
static int s_owRow0 = 0, s_owRow1 = 0;  // 8-line tile rows the mask has set texels in, [s_owRow0, s_owRow1)
// maskBg (gxDsBPlanBand): the band's "beneath is a 2nd target" mask for one blending BG, built on
// the GPU by gxDsBBuildBlendUnderMask and applied by the same split as the OBJ window's.
static GXMaskTarget s_buMask;
static bool s_buMaskInit = false;
static GXMaskTarget s_hideMask;    // hideObj (gxDsBPlanBand): the texels of the band's nearer blended sprites
static bool s_hideMaskInit = false;
static bool s_dsbMaskOn = false;   // gxDsBObjWinMaskOn .. Off
static int s_dsbTexGens = 1;   // texgens the current draw wiring needs besides an OBJ-window mask (gxDsBTevAlphaExact: 3)
enum { kOwTileRowBytes = (kDsBScreenW / 8) * 32 };   // I4: 8x8-texel tiles of 32 bytes

// Rasterizes s_owSpr[] into s_owMask (GPU.cpp's sprWin for every line) and sets s_owAny;
// false if the texture cannot be allocated.
// Clears only the tile rows the previous frame set. CPU-side; the GPU's last read of the
// texture (this engine's previous frame) is behind gxDsBWaitLast.
static bool gxDsBObjWinBuildMask()
{
	s_owAny = false;
	if (!s_owSprN && s_owRow0 == s_owRow1) return true;
	if (!s_owMaskInit) {
		const u32 sz = GX_GetTexBufferSize(kDsBScreenW, kDsBScreenH, GX_TF_I4, GX_FALSE, 0);
		s_owMask.texData = memalign(32, sz);
		if (!s_owMask.texData) return false;
		memset(s_owMask.texData, 0, sz);
		DCFlushRange(s_owMask.texData, sz);   // (below only the rows with a sprite are)
		s_owMask.width = kDsBScreenW; s_owMask.height = kDsBScreenH; s_owMask.texFmt = GX_TF_I4;
		GX_InitTexObj(&s_owMask.texObj, s_owMask.texData, kDsBScreenW, kDsBScreenH, GX_TF_I4, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_owMask.texObj, GX_NEAR, GX_NEAR);
		s_owMaskInit = true;
	}
	gxDsBWaitLast();
	u8 *const tex = (u8 *)s_owMask.texData;
	int fl0 = s_owRow0, fl1 = s_owRow1;
	if (s_owRow1 > s_owRow0) memset(tex + s_owRow0 * kOwTileRowBytes, 0, (s_owRow1 - s_owRow0) * kOwTileRowBytes);
	s_owRow0 = s_owRow1 = 0;
	GPU *gpu = GXDS_SCREEN.gpu;
	const bool oneDim = (gpu->spriteRenderMode == GPU::SPRITE_1D);
	int ylo = kDsBScreenH, yhi = 0;
#ifndef DSB_MUTATE_OBJWINEMPTY   // mutation: every window sprite counts as empty (no mask texel)
	for (int i = 0; i < s_owSprN; ++i) {
		const GxDsBObjDraw &d = s_owSpr[i];
		const int rowBytes = d.depth ? 8 : 4;
		const int sx0 = std::max((int)d.x, 0), sx1 = std::min(d.x + (int)d.w, kDsBScreenW);
		const int sy0 = std::max((int)d.y, 0), sy1 = std::min(d.y + (int)d.h, kDsBScreenH);
		for (int sy = sy0; sy < sy1; ++sy) {
			int y = sy - d.y;
			if (d.vflip) y = d.h - 1 - y;
			// gxDsBObjIndexAt's row address (GPU.cpp maps once per sprite row too)
			const u8 *src = oneDim
				? (const u8 *)MMU_gpu_map(gpu->sprMem + ((u32)d.tileIndex << gpu->sprBoundary) + (u32)(y >> 3) * (u32)d.w * rowBytes + (u32)(y & 7) * rowBytes)
				: (const u8 *)MMU_gpu_map(gpu->sprMem + ((u32)d.tileIndex << 5) + ((u32)(y >> 3) << 10) + (u32)(y & 7) * rowBytes);
			u8 *trow = tex + (sy >> 3) * kOwTileRowBytes + (sy & 7) * 4;
			bool set = false;
			for (int sx = sx0; sx < sx1; ++sx) {
				int x = sx - d.x;
				if (d.hflip) x = d.w - 1 - x;
				int v;
				if (d.depth) v = src[(x & 7) + ((x & 0xFFF8) << 3)];
				else { const int x1 = x >> 1; const u8 b = src[(x1 & 3) + ((x1 & 0xFFFC) << 3)]; v = (x & 1) ? (b >> 4) : (b & 0xF); }
				if (!v) continue;
				trow[(sx >> 3) * 32 + ((sx & 7) >> 1)] |= (u8)((sx & 1) ? 0x0F : 0xF0);
				set = true;
			}
			if (set) { if (sy < ylo) ylo = sy; if (sy >= yhi) yhi = sy + 1; }
		}
	}
#endif
	if (yhi > ylo) {
		s_owAny = true;
		s_owRow0 = ylo >> 3; s_owRow1 = (yhi + 7) >> 3;
		if (fl1 <= fl0) { fl0 = s_owRow0; fl1 = s_owRow1; }
		else { fl0 = std::min(fl0, s_owRow0); fl1 = std::max(fl1, s_owRow1); }
	}
	if (fl1 > fl0) DCFlushRange(tex + fl0 * kOwTileRowBytes, (fl1 - fl0) * kOwTileRowBytes);
	return true;
}

// The OBJ-window split of one draw: mm 1 = only where the mask is set (WINOBJ), 2 = only where
// it is not (WINOUT); `mt`: another screen-sized 0/255 mask split the same way (s_buMask).
// `stage` = the TEV stages the draw's own wiring uses (1, 2 for gxDsBTevAlphaAB, kExactStages
// for gxDsBTevAlphaExact); the mask multiplies colour and alpha by 0 or 255 after them, so a
// masked-off texel is alpha 0 under every blend mode this file uses (SRCALPHA or the
// premultiplied ONE).
static void gxDsBObjWinMaskOn(int mm, int stage, GXMaskTarget *mt = &s_owMask)
{
	static const Mtx kScreenToUv = { { 1.0f / kDsBScreenW, 0, 0, 0 }, { 0, 1.0f / kDsBScreenH, 0, 0 }, { 0, 0, 1, 0 } };
	GX_LoadTexMtxImm(const_cast<f32 (*)[4]>(kScreenToUv), GX_TEXMTX9, GX_MTX2x4);
	GX_SetNumTexGens((u8)std::max(2, s_dsbTexGens));
	GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX9);
	if (mm == 1) gxMaskApply(mt, (u8)stage, GX_TEXMAP4, GX_TEXCOORD1);
	else gxMaskApplyInverse(mt, (u8)stage, GX_TEXMAP4, GX_TEXCOORD1);
	GX_SetNumTevStages((u8)(stage + 1));
	s_dsbMaskOn = true;
}
static void gxDsBObjWinMaskOff(int stage)
{
	s_dsbMaskOn = false;
	GX_SetNumTevStages((u8)stage);
	GX_SetNumTexGens((u8)s_dsbTexGens);
}

static bool gxDsBCollectVisibleObj()
{
	u8 *const oam = MMU.ARM9_OAM + kDsBOamOff;
	s_objDrawCount = 0;
	s_owSprN = 0;

	for (int i = 0; i < 128; ++i) {
		u32 off = (u32)i * 8;
		u16 a0 = T1ReadWord(oam, off);
		u16 a1 = T1ReadWord(oam, off + 2);
		u16 a2 = T1ReadWord(oam, off + 4);

		int rotScale = (a0 >> 8) & 3;
		if (rotScale == 2) continue;      // OBJ disabled (GPU.cpp: `RotScale == 2` -> continue)

		int mode = (a0 >> 10) & 3;
		int shape = (a0 >> 14) & 3;
		int sizeSel = (a1 >> 14) & 3;
		const size &ss = sprSizeTab[sizeSel][shape];
		int w = ss.x, h = ss.y;
		if (w <= 0 || h <= 0 || w > kDsBObjMaxPx || h > kDsBObjMaxPx) continue;

		// On-screen box. RotScale == 3 is the double-size rot/scale encoding,
		// whose box is twice the sprite -- accounted for here so the
		// visibility test below is never an under-count for a sprite this
		// pass would have to bail on anyway.
		int boxW = (rotScale == 3) ? w * 2 : w;
		int boxH = (rotScale == 3) ? h * 2 : h;
		if (boxW > 2 * kDsBObjMaxPx || boxH > 2 * kDsBObjMaxPx) continue;

		int sprY = a0 & 0xFF;
		if (sprY >= 192) sprY = (s32)(s8)(u8)sprY;
		int sprX = (s32)((s16)((a1 & 0x1FF) << 7)) >> 7; // sign-extend 9-bit X

		// Visibility is tested BEFORE the scope checks below on purpose: an
		// unused/parked OAM entry routinely holds whatever was last written
		// there (rot/scale bits, a stale Mode, a mosaic bit) while being
		// parked off-screen, and the CPU reference never draws it either. A
		// scope check ordered ahead of this would bail the whole frame on
		// sprites that contribute nothing.
		if (sprX + boxW <= 0 || sprX >= kDsBScreenW) continue;
		if (sprY + boxH <= 0 || sprY >= kDsBScreenH) continue;

		const bool affine = (rotScale & 1) != 0; // 1 or 3 (2 was skipped above)
		// GPU.cpp tests a sprite's rows with `(l - sprY) & 255 < fieldY`, i.e.
		// a box that hangs past line 255 wraps round and ALSO appears at the
		// top of the screen. Only a double-size 64-tall affine sprite can be
		// tall enough to reach that (sprY < 192, boxH <= 128); reproducing the
		// wrap isn't worth a quad split, so bail on it.
		if (sprY >= 0 && sprY + boxH > 256) { DSB_WHY("objwrap"); return false; }
		// Mode 2 (OBJ window) sprites only ever write GPU.cpp's sprWin[]
		// mask, which is read exclusively when WINOBJ_ENABLED (item 44:
		// s_owMask). With the OBJ window off they draw no pixels and take
		// no part in prioTab, so skipping them is exact, not a shortcut.
		// (An AFFINE Mode-2 sprite is different: GPU.cpp's rot/scale branch
		// has no Mode-2 special case and draws its texels as ordinary pixels
		// tagged type 2, a path this file has no model for -> bail.)
		if (mode == 2 && !affine) {
			// Item 44: ... unless the OBJ window is on (s_frameObjWin): then it is a mask sprite.
			if (s_frameObjWin) {
				GxDsBObjDraw &d = s_owSpr[s_owSprN++];
				memset(&d, 0, sizeof(d));
				d.x = (s16)sprX; d.y = (s16)sprY; d.w = (u16)w; d.h = (u16)h;
				d.hflip = ((a1 >> 12) & 1) != 0; d.vflip = ((a1 >> 13) & 1) != 0;
				d.depth = ((a0 >> 13) & 1) != 0;
				d.tileIndex = (u16)(a2 & 0x3FF);
				d.oamIndex = (u8)i;
			}
			continue;
		}
		// Mode 1 (semi-transparent) blends against the layer beneath
		// whenever BLDCNT's 2nd-target bits select it, INDEPENDENTLY of
		// BLDCNT's effect field (GPU.cpp's _master_setFinalOBJColor tests
		// `type == GPU_OBJ_MODE_Transparent` outside the FUNC switch). Task 9
		// brings it in scope: it becomes an alpha-blended draw when the layer
		// beneath is a 2nd target (see gxDsBPlanBand); the rot/scale branch of
		// _spriteRender tags its pixels with spriteInfo->Mode the same way the
		// plain branches tag them (alpha ? 1 : 0), so affine sprites qualify too.
		// An affine Mode 2 (see above) has no model.
		if (mode == 2) { DSB_WHY("objwin"); return false; }
		// Task gxfast-engb-ph: bitmap OBJ (Mode 3, 16-bit direct colour). GPU.cpp skips one whose
		// alpha (the PaletteIndex field) is 0 and draws the rest with bit-15 transparency, tagged
		// type 3; _master_setFinalOBJColor then blends a type-3 pixel over a 2nd-target layer with
		// EVA = alpha + 1, EVB = 15 - alpha, whatever BLDCNT's effect, 1st targets, BLDALPHA or the
		// window effect bit say. At alpha 15 that is (c*16 + b*0) >> 4 = c: an opaque sprite that
		// never blends. Item 44: alpha 1..14 is a semi-transparent sprite with its own EVA/EVB
		// (always summing to 16, so gxDsBTevAlphaExact; see gxDsBPlanBand / gxDsBDrawObjLayer;
		// GxFast only where it really blends: `objbmpalpha`).
		// The affine bitmap path has its own addressing (not modelled).
		if (mode == 3) {
#ifdef DSB_MUTATE_OBJBMP
			DSB_WHY("objbmp"); return false;   // mutation: the pre-task bail on every bitmap OBJ
#endif
			if (((a2 >> 12) & 0xF) == 0) continue;
			if (affine) { DSB_WHY("objbmpaff"); return false; }
		}
		// Task 44: a Mosaic sprite draws unchanged while the MOSAIC BG sizes stay 0 on every line
		// (s_frameMosaicBg; GPU.cpp applies those to sprites). Non-zero sizes have no GX model.
#ifdef DSB_MUTATE_OBJMOSAIC
		(void)0;   // mutation: draw every Mosaic sprite unmosaicked (lz_c31's non-zero phase must then differ)
#else
		if (((a0 >> 12) & 1) && s_frameMosaicBg) { DSB_WHY("objmosaic"); return false; }
#endif

		GxDsBObjDraw &d = s_objDraws[s_objDrawCount++];
		d.x = (s16)sprX;
		d.y = (s16)sprY;
		d.w = (u16)w;
		d.h = (u16)h;
		d.boxW = (u16)boxW;
		d.boxH = (u16)boxH;
		d.affine = affine;
		d.pa = d.pb = d.pc = d.pd = 0;
		if (affine) {
			// Same selector GPU.cpp uses: the 5-bit group is RotScalIndex
			// (attr1 bits 9-11) + HFlip<<3 + VFlip<<4 == attr1 bits 9-13, and
			// group g's matrix lives in the attr3 words of OAM entries
			// 4g..4g+3 (PA, PB, PC, PD).
			u32 bp = (u32)((a1 >> 9) & 0x1F) * 4;
			d.pa = (s16)T1ReadWord(oam, (bp + 0) * 8 + 6);
			d.pb = (s16)T1ReadWord(oam, (bp + 1) * 8 + 6);
			d.pc = (s16)T1ReadWord(oam, (bp + 2) * 8 + 6);
			d.pd = (s16)T1ReadWord(oam, (bp + 3) * 8 + 6);
		}
		d.semi = (mode == 1);
		d.bmp = (mode == 3);
		d.priority = (u8)((a2 >> 10) & 3);
		// For an affine sprite attr1 bits 12/13 are matrix-group bits, not flips.
		d.hflip = !affine && ((a1 >> 12) & 1) != 0;
		d.vflip = !affine && ((a1 >> 13) & 1) != 0;
		d.depth = ((a0 >> 13) & 1) != 0;
		d.palIndex = (u8)((a2 >> 12) & 0xF);
		d.tileIndex = (u16)(a2 & 0x3FF);
		d.oamIndex = (u8)i;
	}
	return true;
}

// Task 11: the extended OBJ palette slice a sprite samples, or NULL for the regular OBJ
// palette. Mirrors GPU.cpp exactly: `if (dispCnt->ExOBJPalette_Enable) pal =
// MMU.ObjExtPal[core][0] + PaletteIndex*0x200` in BOTH the rot/scale and the plain
// 256-colour branches of _spriteRender; the 16-colour branch never looks at the flag
// (it always indexes the regular OBJ palette by `PaletteIndex<<4`). A sprite has ONE
// fixed PaletteIndex, so its slice is a fixed 256-entry palette: no per-tile selection
// problem, unlike an extended BG palette.
static const u8 *gxDsBObjExtPalFor(const GxDsBObjDraw &d)
{
	if (!d.depth || !GXDS_SCREEN.gpu->dispx_st->dispx_DISPCNT.bits.ExOBJPalette_Enable)
		return NULL;
	return MMU.ObjExtPal[GXDS_CORE][0] + (u32)d.palIndex * 0x200;
}

// Task gxfast-engb-ph: a bitmap OBJ's slot fingerprint for the address mode (cfgOneDim) and
// boundary (cfgBoundary): GPU.cpp's bmp_sprite_address() reads DISPCNT's OBJ_BMP_mapping /
// OBJ_BMP_2D_dim and sprBMPBoundary instead of the tile-sprite ones.
static inline u8 gxDsBObjBmpMode(GPU *gpu)
{
	const _DISPCNT &dc = gpu->dispx_st->dispx_DISPCNT.bits;
	return (u8)(dc.OBJ_BMP_mapping ? 2 : dc.OBJ_BMP_2D_dim ? 1 : 0);
}

// Task ph-capgpu: plain bitmap OBJ in 256-wide 2D mapping showing a window of a pending capture:
// GxDsCapSlot index per OAM entry (-1 none) and the window's top-left texel in the capture.
static s8 s_capBindObj[128];
static u8 s_capBindObjX[128], s_capBindObjY[128];
static s8 s_hiBindObj[128];   // GxDsHiCap index likewise, in a 2x frame

// Is sprite `k` nowhere to be seen because an opaque bitmap sprite bound to capture `cap` lies over it? (A captured
// pixel is never transparent. Of two sprites the lower priority value wins, then the lower OAM index.)
static bool gxDsCapHidesObj(int cap, int k)
{
	const GxDsBObjDraw &d = s_objDraws[k];
	const int x0 = d.x > 0 ? d.x : 0, x1 = d.x + d.boxW < kDsBScreenW ? d.x + d.boxW : kDsBScreenW;
	const int y0 = d.y > 0 ? d.y : 0, y1 = d.y + d.boxH < kDsBScreenH ? d.y + d.boxH : kDsBScreenH;
	for (int i = 0; i < k; ++i) {
		const GxDsBObjDraw &c = s_objDraws[i];
		if (s_capBindObj[c.oamIndex] == cap && c.palIndex == 15 && c.priority <= d.priority &&
		    c.x <= x0 && c.y <= y0 && c.x + c.w >= x1 && c.y + c.h >= y1) return true;
	}
	return false;
}

// Task ph-capgpu: before this GX frame reads any VRAM (OBJ window mask, the plan's sprite overlap
// test, bakes; OAM is collected already). A pending capture this engine's windows can see stays
// pending only if every reader of its pages this frame takes it from the copy: one enabled
// direct-colour bitmap BG showing exactly it (256 wide, non-wrapping, sampled rows inside the
// capture's 192, every 16 KB page of those rows mapped onto the capture's own pages) and plain
// bitmap sprites in 256-wide 2D mapping whose whole window lies inside it (Phantom Hourglass
// alternates the two every frame), each binding the copy (gxDsBBakeDirectBitmapRows,
// gxDsBBakeObjBitmap). Any other enabled BG / sprite / extended palette that can reach its pages
// (conservatively: a BG's 32 KB map and 64 KB tile windows and its bitmap, a tile sprite's 32 KB
// from its first tile) converts it, unless it is a sprite wholly behind one of those bitmap sprites: that one is
// taken out of the frame (the games that show a capture as 12 bitmap sprites leave the other 116 OAM entries
// zero, 8x8 sprites at (0,0) whose tile 0 is the capture's first pixels).
static void gxDsCapPrepareFrame(const bool *bgEn, int bandCount, const int *bandStarts, const int *bandEnds)
{
	for (int bg = 0; bg < 4; ++bg) s_capBind[bg] = -1;
	for (int i = 0; i < s_objDrawCount; ++i) s_capBindObj[s_objDraws[i].oamIndex] = -1;
	if (!g_gxDsCapPend) return;
	GPU *gpu = GXDS_SCREEN.gpu;
	const u8 bmode = gxDsBObjBmpMode(gpu);
	bool hidden[128];
	int nHidden = 0;
	memset(hidden, 0, sizeof(hidden));
	for (int i = 0; i < kGxDsCapSlots; ++i) {
		const GxDsCapSlot &cap = g_gxDsCapSlot[i];
		if (!cap.pend || !gxDsCapEngineSees(GXDS_CORE, cap)) continue;
		const u32 p0 = cap.lo >> 14, p1 = (cap.hi - 1) >> 14;
		int bind = -1, lo = 0, hi = 0;
		bool other = false;
		for (int bg = 0; bg < 4 && !other; ++bg) {
			if (!bgEn[bg]) continue;
			const u32 lg = gpu->BGSize[bg][0], ht = gpu->BGSize[bg][1];
			if (bind < 0 && gpu->BGTypes[bg] == BGType_AffineExt_Direct && lg == (u32)kDsBScreenW &&
			    !gpu->dispx_st->dispx_BGxCNT[bg].bits.PaletteSet_Wrap &&
			    gxDsBAffineRowsInside(bg, bandCount, bandStarts, bandEnds, &lo, &hi) && lo >= 0 && hi <= kDsBScreenH) {
				bool same = true;
				for (int y = lo; y < hi && same; y = (y | 31) + 1)
					same = (const u8 *)MMU_gpu_map(gpu->BG_bmp_ram[bg] + (u32)y * 512) == MMU.ARM9_LCD + cap.lo + (u32)y * 512;
				if (same) { bind = bg; continue; }
			}
			other = gxDsCapVaTouches(gpu->BG_map_ram[bg], 0x8000u, p0, p1) || gxDsCapVaTouches(gpu->BG_tile_ram[bg], 0x10000u, p0, p1) ||
			        gxDsCapVaTouches(gpu->BG_bmp_ram[bg], lg * ht * 2, p0, p1) || gxDsCapVaTouches(gpu->BG_bmp_large_ram[bg], lg * ht, p0, p1);
		}
		int nObj = 0;
		for (int k = 0; k < s_objDrawCount && !other; ++k) {
			const GxDsBObjDraw &d = s_objDraws[k];
			if (hidden[k]) continue;
			if (d.bmp && bmode == 1 && !d.affine) {
				const u32 x0 = (u32)(d.tileIndex & 0x1F) * 8, y0 = (u32)((d.tileIndex >> 5) & 0x1F) * 8;
				const u32 base = gpu->sprMem + y0 * 512 + x0 * 2;
				if (x0 + d.w <= (u32)kDsBScreenW && y0 + d.h <= (u32)kDsBScreenH) {
					bool same = true;
					for (u32 y = y0; y < y0 + d.h && same; y = (y | 31) + 1)
						same = (const u8 *)MMU_gpu_map(base + (y - y0) * 512) == MMU.ARM9_LCD + cap.lo + y * 512 + x0 * 2;
					if (same) {
						s_capBindObj[d.oamIndex] = (s8)i;
						s_capBindObjX[d.oamIndex] = (u8)x0;
						s_capBindObjY[d.oamIndex] = (u8)y0;
						++nObj;
						continue;
					}
				}
				other = gxDsCapVaTouches(base, (u32)(d.h - 1) * 512 + d.w * 2, p0, p1, true);
			} else if (d.bmp) {
				other = gxDsCapVaTouches(gpu->sprMem, 0x20000u, p0, p1, true);   // (1D / 128-wide: the whole OBJ window)
			} else {
				other = gxDsCapVaTouches(gpu->sprMem + ((u32)d.tileIndex << (gpu->spriteRenderMode == GPU::SPRITE_1D ? gpu->sprBoundary : 5)), 0x8000u, p0, p1, true);
			}
			if (other && nObj && gxDsCapHidesObj(i, k)) { hidden[k] = true; ++nHidden; other = false; }
		}
		for (int k = 0; k < s_owSprN && !other; ++k)
			other = gxDsCapVaTouches(gpu->sprMem + ((u32)s_owSpr[k].tileIndex << (gpu->spriteRenderMode == GPU::SPRITE_1D ? gpu->sprBoundary : 5)), 0x8000u, p0, p1, true);
		for (int k = 0; k < 5 && !other; ++k) {
			const u8 *p = (k < 4) ? MMU.ExtPal[GXDS_CORE][k] : MMU.ObjExtPal[GXDS_CORE][0];
			const s32 off = (s32)(p - MMU.ARM9_LCD);
			if (p >= MMU.ARM9_LCD && off < 0xA4000 && (u32)off < cap.hi && (u32)off + 8192 > cap.lo) other = true;
		}
#if GXDS_CORE == 0
		if (gpu->dispMode == 2) other = true;
#endif
		if (other) {
			for (int k = 0; k < s_objDrawCount; ++k)
				if (s_capBindObj[s_objDraws[k].oamIndex] == i) s_capBindObj[s_objDraws[k].oamIndex] = -1;
			gxDsCapResolveSlot(i, kGxDsCapWhyFrame);
			continue;
		}
		if (bind >= 0) {
			s_capBind[bind] = (s8)i;
			s_capBindLo[bind] = (s16)lo;
			s_capBindHi[bind] = (s16)hi;
		}
	}
	if (nHidden) {
		int n = 0;
		for (int k = 0; k < s_objDrawCount; ++k)
			if (!hidden[k]) s_objDraws[n++] = s_objDraws[k];
		s_objDrawCount = n;
	}
}

// gx_hires.h: which of this frame's direct-colour bitmap BGs / bitmap sprites show, unscaled and whole texel on whole pixel,
// bytes a 2x picture stands for (GxDsHiCap): s_hiBind, s_hiBindObj. False: none. The same shapes as above, but whatever else
// reads the bank may do so (it gets the DS's bytes).
static int gxDsHiCapAt(u32 va, u32 x0, u32 y0, u32 h)
{
	for (int i = 0; i < kGxDsHiCaps; ++i) {
		const GxDsHiCap &c = g_gxDsHiCap[i];
		if (!c.ok) continue;
		bool same = true;
		for (u32 y = y0; y < y0 + h && same; y = (y | 31) + 1)
			same = (const u8 *)MMU_gpu_map(va + (y - y0) * 512) == MMU.ARM9_LCD + c.lo + y * 512 + x0 * 2;
		if (same) return i;
	}
	return -1;
}
static void gxDsHiCapUnbind()
{
	for (int bg = 0; bg < 4; ++bg) s_hiBind[bg] = -1;
	for (int i = 0; i < s_objDrawCount; ++i) s_hiBindObj[s_objDraws[i].oamIndex] = -1;
}
static bool gxDsHiCapBind(const bool *bgEn, int bandCount, const int *bandStarts, const int *bandEnds)
{
	gxDsHiCapUnbind();
	if (!g_gxDsHiCapN || !g_gxHiMode || !gxRenderModeIsFast() || (gxOldDraws() & kGxOldHiCap)) return false;
	GPU *gpu = GXDS_SCREEN.gpu;
	bool any = false;
	for (int bg = 2; bg < 4; ++bg) {
		int lo, hi;
		if (!bgEn[bg] || gpu->BGTypes[bg] != BGType_AffineExt_Direct || gpu->BGSize[bg][0] != kDsBScreenW ||
		    gpu->dispx_st->dispx_BGxCNT[bg].bits.PaletteSet_Wrap ||
		    !gxDsBAffineRowsInside(bg, bandCount, bandStarts, bandEnds, &lo, &hi) || lo < 0 || hi > kDsBScreenH) continue;
		bool plain = true;
		for (int b = 0; b < bandCount && plain; ++b) {
			if (!((GXDS_REGS[b].bgEnable >> bg) & 1)) continue;
			for (int y = bandStarts[b]; y < bandEnds[b] && plain; ++y) {
				const GxDsBAffLine &al = s_affLine[y];
				const int w = bg - 2;
				plain = al.pa[w] == 256 && al.pd[w] == 256 && !al.pb[w] && !al.pc[w] && !((al.x[w] | al.y[w]) & 0xFF);
			}
		}
		if (plain) s_hiBind[bg] = (s8)gxDsHiCapAt(gpu->BG_bmp_ram[bg] + (u32)lo * 512, 0, lo, hi - lo);
		any |= s_hiBind[bg] >= 0;
	}
	if (gxDsBObjBmpMode(gpu) == 1)
		for (int k = 0; k < s_objDrawCount; ++k) {
			const GxDsBObjDraw &d = s_objDraws[k];
			const u32 x0 = (u32)(d.tileIndex & 0x1F) * 8, y0 = (u32)((d.tileIndex >> 5) & 0x1F) * 8;
			if (!d.bmp || d.affine || x0 + d.w > (u32)kDsBScreenW || y0 + d.h > (u32)kDsBScreenH) continue;
			const int i = gxDsHiCapAt(gpu->sprMem + y0 * 512 + x0 * 2, x0, y0, d.h);
			if (i < 0) continue;
			s_hiBindObj[d.oamIndex] = (s8)i;
			s_capBindObjX[d.oamIndex] = (u8)x0;
			s_capBindObjY[d.oamIndex] = (u8)y0;
			any = true;
		}
	return any;
}

// Task gxfast-engb-ph: one plain (non-affine) alpha-15 bitmap sprite -> one w x h RGB5A3
// texture, unflipped, bit 15 clear = transparent (render_sprite_BMP's `color & 0x8000`). Row
// addressing is bmp_sprite_address() per row: 1D = (TileIndex << sprBMPBoundary) + y*w*2;
// 2D = a 256x256 or 128x512 bitmap whose x/y origin is TileIndex's low/high bits. Like the
// CPU, each row is mapped once and read linearly from there (a 2D row may run past the end
// of its bitmap row into the next one).
static void gxDsBBakeObjBitmap(const GxDsBObjDraw &d, GxDsBObjTexSlot &slot)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const u8 bmode = gxDsBObjBmpMode(gpu);
	const u32 tile = d.tileIndex;
	u32 base, pitch;
	if (bmode == 2) { base = gpu->sprMem + (tile << gpu->sprBMPBoundary); pitch = (u32)d.w * 2; }
	else if (bmode == 1) { base = gpu->sprMem + (((tile & 0x3E0) * 64 + (tile & 0x1F) * 8) << 1); pitch = 512; }
	else { base = gpu->sprMem + (((tile & 0x3F0) * 64 + (tile & 0x0F) * 8) << 1); pitch = 256; }

	const u32 needed = (u32)d.w * d.h * sizeof(u16);
	slot.capBound = false;
	const int cs = s_capBindObj[d.oamIndex], hs = s_bakeFadeMode ? -1 : s_hiBindObj[d.oamIndex];
	if (hs >= 0) {   // the 2x picture of that capture (gxDsHiCapBind)
		const GxDsHiCap &h = g_gxDsHiCap[hs];
		slot.valid = false;
		gxDsBRecBegin(&slot.deps);
		for (int y = 0; y < d.h; ++y)
			gxDsBRecVram(MMU.ARM9_LCD + h.lo + (u32)(s_capBindObjY[d.oamIndex] + y) * 512 + (u32)s_capBindObjX[d.oamIndex] * 2, (u32)d.w * 2);
		s_rec = NULL;
		GX_InitTexObj(&slot.texObj, h.buf, kDsBScreenW * h.sx, kDsBScreenH * h.sy, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&slot.texObj, GX_NEAR, GX_NEAR);
		slot.capBound = true;
		slot.capX = s_capBindObjX[d.oamIndex];
		slot.capY = s_capBindObjY[d.oamIndex];
	} else if (cs >= 0 && !s_bakeFadeMode && g_gxDsCapSlot[cs].pend) {
		// Task ph-capgpu: the window is texels (capX, capY) + (w, h) of the capture's copy, which holds
		// exactly what this bake would write there (see gxDsBBakeDirectBitmapRows); the draw maps its
		// UVs into that window (gxDsBObjUv).
		const GxDsCapSlot &cap = g_gxDsCapSlot[cs];
		slot.valid = false;
		gxDsBRecBegin(&slot.deps);
		for (int y = 0; y < d.h; ++y)
			gxDsBRecVram(MMU.ARM9_LCD + cap.lo + (u32)(s_capBindObjY[d.oamIndex] + y) * 512 + (u32)s_capBindObjX[d.oamIndex] * 2, (u32)d.w * 2);
		s_rec = NULL;
		GX_InitTexObj(&slot.texObj, cap.buf, kDsBScreenW, kDsBScreenH, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&slot.texObj, GX_NEAR, GX_NEAR);
		slot.capBound = true;
		slot.capX = s_capBindObjX[d.oamIndex];
		slot.capY = s_capBindObjY[d.oamIndex];
#ifdef DSB_STATS
		++g_gxDsCapStat[kGxDsCapWhyN + 2];
#endif
	} else {
	if (!gxDsBEnsureCap(&slot.texData, &slot.texDataCap, needed))
		return;
	gxDsBRecBegin(&slot.deps);   // read-set: the rows below, no palette
	GxDsBRecGuard recGuard;
	u8 *dst = (u8 *)slot.texData;
	for (int y = 0; y < d.h; y += 4, dst += (u32)d.w * 8) {
		const u8 *row[4];
		for (int k = 0; k < 4; ++k) {
			row[k] = (const u8 *)MMU_gpu_map(base + (u32)(y + k) * pitch);
			gxDsBRecVram(row[k], (u32)d.w * 2);
		}
		gxDsBDirectTileRow(row, dst, d.w);
	}
	DCFlushRange(slot.texData, needed);
	GX_InitTexObj(&slot.texObj, slot.texData, d.w, d.h, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&slot.texObj, GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
	gxDsBStatBake(false, needed, needed, false);
	}
	slot.texBytes = needed;
	slot.ci = false;
	slot.w = d.w;
	slot.h = d.h;
	slot.bufW = (u16)d.w;
	slot.bufH = (u16)d.h;
	slot.cfgBordered = 0;
	slot.cfgBmp = 1;
	slot.cfgTileIndex = d.tileIndex;
	slot.cfgPalIndex = d.palIndex;
	slot.cfgDepth = (u8)(d.depth ? 1 : 0);
	slot.cfgOneDim = bmode;
	slot.cfgBoundary = gpu->sprBMPBoundary;
	slot.cfgExtPal = gxDsBObjExtPalFor(d);
	slot.cfgFx = (u16)((s_bakeFadeMode << 8) | s_bakeFadeLvl);
	slot.valid = true;
}

// One sprite -> one w x h texture, unflipped (H/V flip is applied at draw time by
// swapping the quad's UVs, which is exactly the reversed traversal
// compute_sprite_vars() performs). Since task 11 it is native CI4 (16-colour, the
// sprite's own sub-palette as a 16-entry TLUT) / CI8 (256-colour, a 256-entry TLUT of the
// regular or extended OBJ palette). Address arithmetic transcribed from GPU.cpp's
// _spriteRender() non-rotozoomed 16/256-colour branches for both SPRITE_1D and
// SPRITE_2D mapping, including the per-row MMU_gpu_map() call the CPU makes (so a row
// that straddles a 16KB VRAM page behaves identically to the reference).
// Task ph-capgpu: a plain sprite's 0/1 UVs -> its window of a bound capture copy (texel centres
// land half a texel inside, as with the sprite's own texture).
static inline void gxDsBObjUv(const GxDsBObjTexSlot &slot, const GxDsBObjDraw &d, f32 &s0, f32 &t0, f32 &s1, f32 &t1)
{
	if (!slot.capBound) return;
	s0 = ((f32)slot.capX + s0 * (f32)d.w) / (f32)kDsBScreenW;
	s1 = ((f32)slot.capX + s1 * (f32)d.w) / (f32)kDsBScreenW;
	t0 = ((f32)slot.capY + t0 * (f32)d.h) / (f32)kDsBScreenH;
	t1 = ((f32)slot.capY + t1 * (f32)d.h) / (f32)kDsBScreenH;
}

static void gxDsBBakeObjTexture(const GxDsBObjDraw &d, GxDsBObjTexSlot &slot)
{
	slot.capBound = false;
	GPU *gpu = GXDS_SCREEN.gpu;
	const bool oneDim = (gpu->spriteRenderMode == GPU::SPRITE_1D);
	const int rowBytes = d.depth ? 8 : 4;
	u8 *const pal = MMU.ARM9_VMEM + kDsBObjPalOff;
	const u8 *const extPal = gxDsBObjExtPalFor(d);

	slot.valid = false;
	if (d.bmp) {
		gxDsBBakeObjBitmap(d, slot);
		return;
	}

	// Task 8: an affine sprite is sampled through an arbitrary matrix, so any
	// sample landing outside the w x h image must read transparent (the CPU
	// simply doesn't draw it). Same trick as the affine BG planes: bake inside
	// a 1-texel transparent border (index 0) and sample GX_CLAMP. The border is padded to
	// a power of two; a plain sprite keeps its exact-size, borderless bake so
	// task 7's output is untouched.
	const bool bordered = d.affine;
	const int off = bordered ? 1 : 0;
	const int bufW = bordered ? gxDsBPow2Ge(d.w + 2) : d.w;
	const int bufH = bordered ? gxDsBPow2Ge(d.h + 2) : d.h;
	if (bordered)
		memset(s_objBakeScratch, 0, (size_t)bufW * bufH * sizeof(u16)); // index 0 == transparent

	// Plain sprites: GPU.cpp resolves MMU_gpu_map() once per ROW (compute_
	// sprite_vars/_spriteRender's per-line `src = MMU_gpu_map(...)`), affine
	// sprites once per SPRITE (one `src = MMU_gpu_map(sprMem + (TileIndex <<
	// block))`, then flat offsets from that host pointer). Reproduce whichever
	// applies so a sprite whose data straddles two non-contiguous 16KB VRAM
	// pages reads the same bytes the reference does.
	const u8 *affBase = NULL;
	if (bordered)
		affBase = (const u8 *)MMU_gpu_map(gpu->sprMem + ((u32)d.tileIndex << (oneDim ? gpu->sprBoundary : 5)));

	// Task 10: read-set (see gxDsBDeps). Each row reads from `src` up to the byte
	// index of its last texel, which is a physical (LCDC-linear) span even where it
	// runs past the 16KB page `src` was mapped in.
	gxDsBRecBegin(&slot.deps);
	GxDsBRecGuard recGuard;
	u32 rowSpan;
	{
		const int xm = d.w - 1;
		if (d.depth) rowSpan = (u32)((xm & 7) + ((xm & 0xFFF8) << 3) + 1);
		else { const int x1 = xm >> 1; rowSpan = (u32)((x1 & 3) + ((x1 & 0xFFFC) << 3) + 1); }
	}
	if (d.depth) {
		if (extPal) gxDsBRecVram(extPal, 512);                          // task 11: the extended-palette slice
		else gxDsBRecPal(kDsBObjPalOff, 512);                           // 256-colour: the whole OBJ palette
	} else gxDsBRecPal(kDsBObjPalOff + (u32)d.palIndex * 32, 32);       // 16-colour: its own sub-palette

	for (int y = 0; y < d.h; ++y) {
		const u8 *src;
		if (oneDim) {
			u32 rel = (u32)(y >> 3) * (u32)d.w * rowBytes + (u32)(y & 7) * rowBytes;
			src = bordered ? affBase + rel
			               : (const u8 *)MMU_gpu_map(gpu->sprMem + ((u32)d.tileIndex << gpu->sprBoundary) + rel);
		} else {
			u32 rel = ((u32)(y >> 3) << 10) + (u32)(y & 7) * rowBytes;
			src = bordered ? affBase + rel
			               : (const u8 *)MMU_gpu_map(gpu->sprMem + ((u32)d.tileIndex << 5) + rel);
		}
		gxDsBRecVram(src, rowSpan);
		u16 *out = s_objBakeScratch + (u32)(y + off) * bufW + off;
		for (int x = 0; x < d.w; ++x) {
			int idx;
			if (d.depth) {
				idx = src[(x & 7) + ((x & 0xFFF8) << 3)];
			} else {
				int x1 = x >> 1;
				u8 b = src[(x1 & 3) + ((x1 & 0xFFFC) << 3)];
				idx = (x & 1) ? (b >> 4) : (b & 0xF);
			}
			out[x] = (u16)idx;   // 0 = transparent; else the index into this sprite's own (sub-)palette
		}
	}

	const u32 texels = (u32)bufW * bufH;
	bool ci = true;
#ifdef DSB_NOCI
	ci = false;
#endif
	slot.w = d.w;
	slot.h = d.h;
	if (ci) {
		if (!gxDsBEnsureTlut(&slot.tlutData))
			return;
		u16 *tlut = (u16 *)slot.tlutData;
		const int entries = d.depth ? 256 : 16;
		// Index-0 transparency, as the CPU tests `color != 0` per texel, is TLUT entry 0; the
		// affine border / padding is raw index 0 and so is transparent through the same entry.
		if (d.depth) gxDsBTlutFromPal(tlut, extPal ? extPal : pal, 256);
		else gxDsBTlutFromPal(tlut, pal + (u32)d.palIndex * 32, 16);
		DCFlushRange(slot.tlutData, (u32)entries * sizeof(u16));
		GX_InitTlutObj(&slot.tlutObj, slot.tlutData, GX_TL_RGB5A3, entries);
		slot.tlutEntries = (u16)entries;
		if (d.depth) {
			if (!gxDsBUploadCI8(&slot.texData, &slot.texDataCap, &slot.texBytes, s_objBakeScratch, bufW, bufH,
			                    &slot.texObj, GX_CLAMP, &slot.tlutObj, slot.tlutData, gxDsBObjSlotFor()))
				return;
		} else {
			const u32 needed = texels / 2;
			if (!gxDsBEnsureCap(&slot.texData, &slot.texDataCap, needed))
				return;
			gxDsBCompact8(s_objBakeScratch, texels);
			GXBlockShape blk = gxBlockShape(GXTEXFMT_CI4);
			gxSwizzle4bpp((const u8 *)s_objBakeScratch, (u8 *)slot.texData, blk.texelsWide, blk.texelsTall, bufW, bufH);
			DCFlushRange(slot.texData, needed);
			GX_InitTexObjCI(&slot.texObj, slot.texData, bufW, bufH, GX_TF_CI4, GX_CLAMP, GX_CLAMP, GX_FALSE, gxDsBObjSlotFor());
			GX_InitTexObjFilterMode(&slot.texObj, GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
			gxDsBMutantLoad(&slot.tlutObj, gxDsBObjSlotFor());
			slot.texBytes = needed;
		}
	} else {
		gxDsBResolveScratch(s_objBakeScratch, texels, d.depth ? (extPal ? extPal : pal) : pal + (u32)d.palIndex * 32);
		u32 needed = texels * sizeof(u16);
		if (!gxDsBEnsureCap(&slot.texData, &slot.texDataCap, needed))
			return;
		GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
		gxSwizzle16bpp(s_objBakeScratch, (u16 *)slot.texData, blk.texelsWide, blk.texelsTall, bufW, bufH);
		DCFlushRange(slot.texData, needed);
		GX_InitTexObj(&slot.texObj, slot.texData, bufW, bufH, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&slot.texObj, GX_NEAR, GX_NEAR); // see gxDsBBakeBgPlane
		slot.texBytes = needed;
	}
	slot.ci = ci;
	gxDsBStatBake(ci, slot.texBytes, texels * 2, false);
	slot.bufW = (u16)bufW;
	slot.bufH = (u16)bufH;
	slot.cfgBordered = (u8)(bordered ? 1 : 0);
	slot.cfgBmp = 0;
	slot.cfgTileIndex = d.tileIndex;
	slot.cfgPalIndex = d.palIndex;
	slot.cfgDepth = (u8)(d.depth ? 1 : 0);
	slot.cfgOneDim = (u8)(oneDim ? 1 : 0);
	slot.cfgBoundary = gpu->sprBoundary;
	slot.cfgExtPal = extPal;
	slot.cfgFx = (u16)((s_bakeFadeMode << 8) | s_bakeFadeLvl);
	slot.valid = true;
}

static void gxDsBBakeBackdrop(int band, int fadeMode, int fadeLvl, bool fxSlot = false)
{
	// GPU_RenderLine_layer(): backdrop colour is BG palette entry 0 of this
	// engine's own 1KB palette half, masked to 15 bits. With no window and a
	// brighten/darken effect whose 1st-target set includes the backdrop
	// (BLDCNT bit 5) the CPU fades it too (case 2/3 of its backdrop switch).
	u16 c = (u16)(T1ReadWord(MMU.ARM9_VMEM, kDsBBgPalOff) & 0x7FFF);
	if (fadeMode) c = gxDsBFadeColor(c, fadeMode, fadeLvl);
	u16 *t = (u16 *)((u8 *)s_backdropTexData + 32 * (fxSlot ? GX_DSB_MAX_BAND_REGS + band : band));
	c = gxPackRGB5A3Opaque(gxExtractBGR555(c));
	if (t[0] == c) return;
	gxDsBWaitLast();
	t[0] = c;
	DCFlushRange(t, 32);
}

#if GXDS_CORE == 0
// ---------------------------------------------------------------------
// Task 13: the 3D layer as a composited input texture (Engine A only)
// ---------------------------------------------------------------------
// The 3D scene is produced by the unchanged CPU software rasterizer (rasterize.cpp,
// including fog / edge marking / antialias / shadow polygons: all of that is already
// inside its output) into gfx3d_convertedScreen, 256x192 x 4 bytes, one buffer per
// rendered frame. GPU_RenderLine_layer reads it per line (gfx3d_GetLineData) when
// BG0_3D is set and BG0 is enabled, and _master_setFinal3dColor turns each texel into
//     present   iff alpha (byte 0) != 0
//     colour    R6G6B6TORGB15(red = byte 3, green = byte 2, blue = byte 1), | 0x8000
//     blended   iff alpha < 31 AND the pixel beneath came from a BLDCNT 2nd-target layer
//               (cfinal = (red6*(a+1) + (c2<<1)*(31-a)) >> 6, per channel, 5-bit result)
//     faded     otherwise, iff BG0 is a 1st target and the effect is brighten/darken
//               (the BLDCNT alpha effect is NOT applied to the 3D layer)
// and the layer is scrolled horizontally by BG0HOFS (pixel k shows 3D column
// (k+hofs)&0x1FF if that is <= 255, else nothing; vertical scroll is ignored).
// So the layer is an ordinary "BG0" plane with two differences, both modelled:
//   - it is baked here as a 256x256 (192 rows used) RGB5A3 texture from the SAME buffer (opaque RGB5A3 =
//     the R6G6B6TORGB15 value, transparent where alpha == 0), plus a brighten/darken
//     variant through the same fade tables as every other plane;
//   - the one thing a texture cannot express exactly is the blend against a 2nd-target
//     layer beneath (its per-channel rounding is not GX's SRC/INVSRC alpha), so a frame
//     with a translucent 3D texel (alpha 1..30) over any possible 2nd target BAILS to the
//     CPU compositor ("3dtrans", gxDsBPlanBand); translucent texels with no 2nd target
//     beneath are drawn opaque, which is exactly what the CPU does.
// Bake gating: the CPU never re-renders the 3D buffer except at VBlank-end when a
// SWAP_BUFFERS was pending (g_gfx3dRenderSeq bumps), so the linear copy, the
// translucency scan and both textures are keyed on that counter (+ the fade key);
// gxDsEngineAInvalidateAll() (reset / savestate load) drops them.
//
// `clearOnly` (the caller has established that this frame's
// 3D is drawn by the GX geometry pass on top, and the software raster is still deferred)
// scans a uniform clear-colour layer instead of gfx3d_convertedScreen, so the raster never
// runs. The deferred raster's buffer is the clear fragment everywhere except under the
// opaque polygons (gxDs3dGeomFrameSupported: no fog, edge marking, clear image or
// translucency), and those are exactly the pixels the geometry overlay then overwrites
// with opaque colour, BG0/3D being frontmost and untargeted (gxDsA3dOverlaySafe). The one
// difference is a pixel the CPU covers and GX does not (edge tie rules): it shows the
// clear colour instead of the CPU's polygon colour (a3_c28: 6 silhouette-edge pixels on
// top of the overlay's own 15; a3_c27: none; see the log's Task 1a-rasterskip section).
// That is a characterized, edge-bounded inexactness, so this is GxFast only: GxAccurate
// keeps the eager raster underneath the overlay. Every other consumer (a bail to the CPU compositor, savestates, capture) goes
// through gfx3d_ensureRendered() and gets the real raster -- since Task P1-6a-flicker, the GX
// pass's readback of it (gxDsEngineA3dReadback) whenever the pass can draw the frame.
//
// Task a3layer: a clear-only layer depends on nothing but the latched clear colour, so it is
// keyed on (clear colour, clear alpha) instead of the render counter: s_3dClearGen only
// advances when those change (or the scan was dropped), and the key (s_3dClearGen << 1) | 1
// keeps the linear copy, the line maps and every texture keyed on s_3dScanSeq across 3D
// frames. SM64DS GxFast otherwise re-scanned and re-baked the same uniform layer on every
// recording frame (~3.4 ms).
// Task clearimage: with a rear-plane clear image (GxFast) the clear-only layer is that image
// (rasterize.cpp's screenColor before any polygon), keyed on its generation the same way.
static bool gxDsA3dScan(bool clearOnly = false)
{
	static u32 s_3dClearGen, s_3dClearCc, s_3dClearCiGen;
	u32 key = (g_gfx3dRenderSeq << 1);
	u32 ciGen = 0;
	const u16 *ci = clearOnly ? gxDs3dClearImage(&ciGen) : NULL;
	// rasterize.cpp SoftRastRender's clearFragmentColor, in gfx3d_convertedScreen's byte
	// order (big-endian FragmentColor: a, b, g, r); Task fog-edge: fogged when the CPU fogs it.
	u8 cf[4];
	if (clearOnly) gxDs3dClearFrag(cf);
	if (clearOnly) {
		u32 cc;   // the bytes the clear line reads
		memcpy(&cc, cf, 4);
		if (!(s_3dScanValid && s_3dClearOnly && s_3dClearCc == cc && s_3dClearCiGen == ciGen)) {
			++s_3dClearGen; s_3dClearCc = cc; s_3dClearCiGen = ciGen;
		}
		key = (s_3dClearGen << 1) | 1u;
	}
	s_3dClearCi = ci;
	if (s_3dScanValid && s_3dScanSeq == key)
		return true;
	if (!s_3dLinear) {
		s_3dLinear = (u16 *)malloc((size_t)k3dW * k3dH * sizeof(u16));
		if (!s_3dLinear) return false;
	}
	s_3dClearOnly = clearOnly;
	if (clearOnly) {
		for (int x = 0; x < k3dW; ++x) memcpy(s_3dClearLine + x * 4, cf, 4);
	} else {
		// Task scan-feed: a GX readback resolving the raster here (GxFast: a frame whose 3D alpha
		// matters, a texture-mode fallback) also writes s_3dLinear, the line flags and s_3d.
		s_3dFeed = true; s_3dFeedKey = key;
		s_3dAskX = (u8)s_hx; s_3dAskY = (u8)s_hy;
		gfx3d_ensureRendered();
		s_3dFeed = false;
		if (s_3dScanValid && s_3dScanSeq == key) return true;
	}
	s_3dLinearLazy = false;
	u16 *o = s_3dLinear;
	for (int y = 0; y < k3dH; ++y) {
		u8 trans = 0, hole = 0;
		if (ci) {
			// RGB15TO6665(col, 31 * (col >> 15)) scanned as below: alpha 0 or 31, the 15 bits as they are
			const u16 *r = ci + (size_t)y * k3dW;
			for (int x = 0; x < k3dW; ++x, ++o) {
				const u16 v = r[x];
				if (!(v & 0x8000)) { *o = 0; hole = 1; } else *o = v;
			}
			s_3dLineTrans[y] = 0;
			s_3dLineHole[y] = hole;
			continue;
		}
		const u8 *c = clearOnly ? s_3dClearLine : gfx3d_convertedScreen + (size_t)y * k3dW * 4;
		for (int x = 0; x < k3dW; ++x, c += 4, ++o) {
			const u8 a = c[0];
			if (a == 0) { *o = 0; hole = 1; continue; }
			if (a < 31) trans = 1;
			const u8 r = c[3], g = c[2], b = c[1];
			*o = (u16)(0x8000 | (r >> 1) | ((g & 0x3E) << 4) | ((b & 0x3E) << 9));
		}
		s_3dLineTrans[y] = trans;
		s_3dLineHole[y] = hole;
	}
	s_3dScanSeq = key;
	s_3dScanValid = true;
#ifdef DSB_STATS_DBG
	if (!clearOnly) {
		u32 nonzeroA = 0;
		const u8 *cc = gfx3d_convertedScreen;
		for (int i = 0; i < k3dW * k3dH; ++i, cc += 4) if (cc[0]) ++nonzeroA;
		harness_profile_emitf(GXDS_TAG "scandbg nonzeroA=%u total=%d", nonzeroA, k3dW * k3dH);
	}
#endif
	return true;
}

// The staging buffer, 256x256 RGB5A3 times `area`. Every user of it is behind the last 3D pass's fence.
static bool gxDsA3dScratch(u32 area = 1)
{
	if (s_3dScratch && s_3dScratchArea >= area) return true;
	gxDsA3dWaitPass();
	free(s_3dScratch);
	s_3dScratch = (u16 *)memalign(32, (size_t)k3dW * k3dTexH * sizeof(u16) * area);
	s_3dScratchArea = s_3dScratch ? area : 0;
	return s_3dScratch != NULL;
}

// Points t's texture object at its texels, 256 sx x 256 sy RGB5A3.
static void gxDsA3dTexObj(GxDsA3dTex &t, int sx, int sy)
{
	GX_InitTexObj(&t.texObj, t.texData, k3dW * sx, k3dTexH * sy, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&t.texObj, GX_NEAR, GX_NEAR);
	t.sx = (u8)sx; t.sy = (u8)sy;
}

// A 3D-layer texture the CPU rewrites in place (s_3dGx, s_3dGxFx, s_3d/s_3dFx, the alpha texture)
// gets a new stamp in its never-sampled padding rows (192..255) every rewrite. Dolphin's default
// texture cache accuracy hashes only sampled 8-byte words (128 or 512 per texture, evenly spaced
// from the start: every 1 KB or 256 B of a 16bpp layer, 512 B or 128 B of the I8 one) and kept
// serving the previous upload while the change missed every sample: New Super Mario Bros. showed
// Mario frozen in whatever pose last happened to cover one. One 8-byte word per 128 B of padding
// is in every such sample set; a 16bpp texel stays transparent (RGB5A3 alpha 0, top 4 bits clear).
// Nothing samples rows 192.. (the bands' v stops at 192/256), so the picture is unchanged.
// Dolphin-only artifact (real hardware rereads RAM), so it costs hardware nothing unless
// built with -DDSA_GXTEX_DOLPHINSTAMP.
#ifdef DSA_GXTEX_DOLPHINSTAMP
static u32 s_3dPadStamp;
#endif
static void gxDsA3dStampPad(void *texData, u32 texelBytes, u32 area = 1)
{
	texelBytes *= area;   // (the padding starts at 3/4 at any scale)
#ifndef DSA_GXTEX_DOLPHINSTAMP
	(void)texData; (void)texelBytes;
#else
	const u16 lo = (u16)(++s_3dPadStamp & 0x0FFF), hi = (u16)((s_3dPadStamp >> 12) & 0x0FFF);
	u8 *p = (u8 *)texData + (u32)k3dW * k3dH * texelBytes;
	u8 *const end = (u8 *)texData + (u32)k3dW * k3dTexH * texelBytes;
	for (; p < end; p += 128) {
		gxDsBDcbz(p);   // the rest of the line stays zero padding
		u16 *w = (u16 *)p;
		w[0] = lo; w[1] = hi; w[2] = lo; w[3] = hi;
		__asm__ volatile("dcbf 0,%0" : : "r"(p) : "memory");
		gxRaceCheckStore(p);
	}
	__asm__ volatile("sync" : : : "memory");
#endif
}

// docs/3d-alpha-gx.md step 4: s_3dLinear for a scan whose readback left it unwritten
// (s_3dLinearLazy), from s_3d's texels, which that readback copied from the EFB (gxDsA3dGpuTexCopy)
// and keyed to the same scan (gxDsA3dFeedEnd; s_3d is valid whenever the scan is). They are
// gxDsA3dFeedBlock's texels from s_3dLinear bit for bit (step 3's verify build): a present texel
// is the opaque RGB5A3 pack of its 15 bits, a hole has the top bit clear and stays 0.
// Mode gpu (step 6): the copy went straight into s_3d with no wait, so this waits for it first.
static void gxDsA3dLinearFromTex(u16 *lin)
{
	const u16 *t = (const u16 *)s_3d.texData;
	if (s_3dTexFence) {
#ifdef DSA_RASTERSKIP_STATS
		const u64 t0 = gettime();
#endif
		gxFenceWait(s_3dTexFence);
		s_3dTexFence = 0;
		DCInvalidateRange(s_3d.texData, (u32)k3dW * k3dH * sizeof(u16) * s_3d.sx * s_3d.sy);   // the GPU wrote it
#ifdef DSA_RASTERSKIP_STATS
		++g_gxDs3dAlphaStats.syncN;
		g_gxDs3dAlphaStats.syncUs += ticks_to_microsecs(gettime() - t0);
#endif
	}
#ifdef DSA_GXTEX_DIRECTCOPY
	DCInvalidateRange(s_3d.texData, (u32)k3dW * k3dH * sizeof(u16));   // the GPU wrote it
#endif
	if (s_3d.sx * s_3d.sy > 1) {   // a 2x picture: every other texel
		const u32 stride = (u32)(k3dW * s_3d.sx) >> 2;   // 4x4 blocks a row
		for (int y = 0; y < k3dH; ++y)
			for (int x = 0; x < k3dW; ++x) {
				const u32 tx = (u32)x * s_3d.sx, ty = (u32)y * s_3d.sy;
				const u16 g = t[((ty >> 2) * stride + (tx >> 2)) * 16 + (ty & 3) * 4 + (tx & 3)];
				lin[y * k3dW + x] = (g & 0x8000) ? (u16)(0x8000 | ((g >> 10) & 0x1F) | (g & 0x03E0) | ((g & 0x1F) << 10)) : 0;
			}
		return;
	}
	for (int by = 0; by < k3dH; by += 4)
		for (int bx = 0; bx < k3dW; bx += 4)
			for (int y = by; y < by + 4; ++y) {
				u16 *o = lin + (size_t)y * k3dW + bx;
				for (int x = 0; x < 4; ++x, ++t) {
					const u16 g = *t;
					o[x] = (g & 0x8000) ? (u16)(0x8000 | ((g >> 10) & 0x1F) | (g & 0x03E0) | ((g & 0x1F) << 10)) : 0;
				}
			}
}

// Bake (or reuse) one variant. `fadeMode`/`fadeLvl` as for every other plane (0/0 = plain).
static void gxDsA3dEnsureTex(GxDsA3dTex &t, int fadeMode, int fadeLvl)
{
	const u16 fx = (u16)((fadeMode << 8) | fadeLvl);
	if (t.valid && t.seq == s_3dScanSeq && t.cfgFx == fx)
		return;
	t.valid = false;
#ifndef DSA_A3DGPUFX_OFF
	const bool onGpu = &t == &s_3dFx && s_3dTexFence && fadeMode && s_3dScratch;
#else
	const bool onGpu = false;
#endif
	const int sx = onGpu ? s_3d.sx : 1, sy = onGpu ? s_3d.sy : 1;   // (what the CPU bakes is 1x)
	const u32 needed = (u32)k3dW * k3dTexH * sizeof(u16), area = sx * sy > 1 ? 4 : 1;
	const u32 cap0 = t.texDataCap;
	if (cap0 && cap0 < needed * area) gxDsA3dWaitPass();   // (freed)
	if (!gxDsBEnsureCap(&t.texData, &t.texDataCap, needed * area))
		return;
#ifndef DSA_A3DGPUFX_OFF
	if (onGpu) {
		// Mode gpu: s_3d's texels are an unsynced GPU copy, so the fade is done on the GPU
		// (gxDsA3dGpuFade) rather than waiting for them; valid once that is issued.
		if (!gxDsA3dScratch(area)) return;
		if (cap0 < needed * area || t.sx != sx || t.sy != sy) {
			gxDsA3dWaitPass();
			const u32 padBytes = (u32)k3dW * (k3dTexH - k3dH) * sizeof(u16) * sx * sy;
			u8 *const pad = (u8 *)t.texData + needed * sx * sy - padBytes;
			memset(pad, 0, padBytes);   // padding rows: transparent (never copied into)
			DCFlushRange(pad, padBytes);
			t.sx = (u8)sx; t.sy = (u8)sy;
		}
		s_3dFxGpu.pending = true; s_3dFxGpu.mode = (u8)fadeMode; s_3dFxGpu.lvl = (u8)fadeLvl;
		return;
	}
#else
	(void)cap0;
#endif
	gxDsA3dWaitPass();
	if (!gxDsA3dScratch()) return;   // 32-aligned: also gxDsA3dRenderGeomTex's copy target
	memset(s_3dScratch + (size_t)k3dW * k3dH, 0, (size_t)k3dW * (k3dTexH - k3dH) * sizeof(u16));   // padding rows: transparent
	if (s_3dLinearLazy) { gxDsA3dLinearFromTex(s_3dLinear); s_3dLinearLazy = false; }
	s_bakeFadeMode = fadeMode; s_bakeFadeLvl = fadeLvl;
	for (int i = 0; i < k3dW * k3dH; ++i) {
		const u16 v = s_3dLinear[i];
		s_3dScratch[i] = (v & 0x8000) ? gxDsBOpaqueTexel((u16)(v & 0x7FFF)) : kDsBTransparentTexel;
	}
	s_bakeFadeMode = 0; s_bakeFadeLvl = 0;
	GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
	gxSwizzle16bpp(s_3dScratch, (u16 *)t.texData, blk.texelsWide, blk.texelsTall, k3dW, k3dTexH);
	DCFlushRange(t.texData, needed);
	gxDsA3dStampPad(t.texData, sizeof(u16));
	gxDsA3dTexObj(t, 1, 1);
	t.seq = s_3dScanSeq;
	t.cfgFx = fx;
	t.valid = true;
	++s_3dBakeGen;
}

// One band [y0,y1) of the 3D layer, horizontally scrolled by `hofs` (0..511): pixel k
// shows column q = (k+hofs)&511 when q < 256. That is at most two screen spans (q runs
// 0..255 for k in [0, 256-hofs) when hofs < 256 and again from k = 512-hofs when
// hofs > 256), each a plain 1:1 quad.
static void gxDsA3dDrawBand(const GxDsA3dTex &t, int hofs, int y0, int y1)
{
	GXTexObj *tex = const_cast<GXTexObj *>(&t.texObj);
	const f32 v0 = (f32)y0 / (f32)k3dTexH, v1 = (f32)y1 / (f32)k3dTexH;
	if (hofs < 256) {
		const int xe = 256 - hofs;              // screen [0, xe) shows columns [hofs, 256)
		gxDsBDrawQuad(tex, 0, (f32)y0, (f32)xe, (f32)y1, (f32)hofs / 256.0f, v0, 1.0f, v1);
	}
	if (hofs > 256) {
		const int xb = 512 - hofs;              // screen [xb, 256) shows columns [0, hofs-256)
		gxDsBDrawQuad(tex, (f32)xb, (f32)y0, 256.0f, (f32)y1, 0.0f, v0, (f32)(hofs - 256) / 256.0f, v1);
	}
}

// Task 13d: real per-texel alpha (0..31 -> 0..255, no quantization) as a standalone
// GX_TF_I8 texture, same 256x256-with-transparent-padding layout as s_3d/s_3dFx (see
// k3dTexH's comment). Only built when a band's two-pass draw actually needs it
// (gxDsBBuildUnder3DMask / gxDsA3dDrawBandTwoPass below), keyed on the same
// g_gfx3dRenderSeq as everything else derived from gfx3d_convertedScreen.
static void gxDsA3dEnsureAlphaTex()
{
	if (!gxDsA3dScan(s_3dClearOnly)) return;   // same source as this frame's scan
	if (s_3dAlphaValid && s_3dAlphaSeq == s_3dScanSeq)
		return;
#ifdef DSA_RASTERSKIP_STATS
	struct StAtex {
		const u64 t0; const int k;
		StAtex() : t0(gettime()), k(gxDs3dGeomFrameNeedsAlpha()) {}
		~StAtex() { ++g_gxDs3dAlphaStats.atexN[k]; g_gxDs3dAlphaStats.atexUs[k] += ticks_to_microsecs(gettime() - t0); }
	} stAtex;
#endif
	s_3dAlphaValid = false;
	gxDsA3dWaitPass();
	const u32 needed = (u32)k3dW * k3dTexH * sizeof(u8);
	if (!gxDsBEnsureCap(&s_3dAlphaTexData, &s_3dAlphaTexDataCap, needed))
		return;
	if (!gxDsA3dScratch()) return;
	s_3dAlphaSx = s_3dAlphaSy = 1;
	u8 *lin = (u8 *)s_3dScratch;   // reuse the scratch buffer's storage, byte-sized here
	for (int y = 0; y < k3dH; ++y) {
		if (s_3dClearCi) {
			// clear image texels are alpha 31 or 0: (31 + 1) * 255 / 32 = 255
			for (int x = 0; x < k3dW; ++x) lin[y * k3dW + x] = (s_3dClearCi[y * k3dW + x] & 0x8000) ? 255 : 0;
			continue;
		}
		// Same source gxDsA3dScan() read (its key is s_3dScanSeq): the real raster or the clear line.
		const u8 *c = s_3dClearOnly ? s_3dClearLine : gfx3d_convertedScreen + (size_t)y * k3dW * 4;
		for (int x = 0; x < k3dW; ++x, c += 4)
			// CPU blend weight for texel alpha a (1..31, a==0 is "absent", never
			// blended) is (a+1)/32 (GPU.cpp _master_setFinal3dColor:
			// (src*(a+1)+dst*2*(31-a))>>6); GX_BL_SRCALPHA's hardware weight is
			// alpha8/255, so alpha8 = round(255*(a+1)/32) is the matching 8-bit
			// value for a present texel, not a plain 5->8 bit expansion (which
			// targets a/31, not (a+1)/32 -- the two diverge most at small a).
			// a==0 (absent) must stay exactly 0, not (0+1)*255/32 -- the formula
			// only models a present, blendable texel.
			lin[y * k3dW + x] = c[0] ? (u8)(((unsigned)c[0] + 1) * 255 / 32) : 0;
	}
	memset(lin + (size_t)k3dW * k3dH, 0, (size_t)k3dW * (k3dTexH - k3dH));   // padding rows: alpha 0
	GXBlockShape blk = gxBlockShape(GXTEXFMT_I8);
	gxSwizzle8bpp(lin, (u8 *)s_3dAlphaTexData, blk.texelsWide, blk.texelsTall, k3dW, k3dTexH);
	DCFlushRange(s_3dAlphaTexData, needed);
	gxDsA3dStampPad(s_3dAlphaTexData, sizeof(u8));
	// I8, not GX_TF_A8: the latter is a copy-only format that samples as invalid hw format 7.
	GX_InitTexObj(&s_3dAlphaTexObj, s_3dAlphaTexData, k3dW, k3dTexH, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_3dAlphaTexObj, GX_NEAR, GX_NEAR);
	s_3dAlphaCi = false;
	s_3dAlphaSeq = s_3dScanSeq;
	s_3dAlphaValid = true;
#ifdef DSB_STATS_DBG
	{
		u32 nonzero = 0;
		const u8 *ad = (const u8 *)s_3dAlphaTexData;
		for (u32 i = 0; i < needed; ++i) if (ad[i]) ++nonzero;
		harness_profile_emitf(GXDS_TAG "alphatexdbg nonzero=%u needed=%u", nonzero, needed);
	}
#endif
}
#endif // GXDS_CORE == 0

// ---------------------------------------------------------------------
// Task 9: per-band window / colour-effect plan
// ---------------------------------------------------------------------
// Everything below is derived from GPU.cpp, not from the GBA slice:
//  - Painter order is GPU_RenderLine_layer's: backdrop, then priority 3..0,
//    within a tier BG3..BG0 and then that tier's sprites.
//  - A BG pixel is written iff the window test passes for ITS layer bit; the
//    test order is WIN0 > WIN1 > (OBJ window, out of scope) > WINOUT
//    (renderline_checkWindows). The backdrop is always drawn.
//  - BG colour effect (_master_setFinalBGColor): iff the layer is a BLDCNT
//    1st target AND the region's window "effect" bit allows it; brighten/darken
//    recolour the layer's own colour, alpha blends with the pixel ALREADY in the
//    line buffer only if the layer that produced that pixel is a 2nd target,
//    otherwise the pixel is written raw.
//  - OBJ (_master_setFinalOBJColor): same fade rule; a sprite pixel blends with
//    the pixel beneath iff that pixel's layer is a 2nd target AND it is not
//    another sprite (`bg_under != 4`), and only if the sprite is Mode 1
//    (semi-transparent, regardless of BLDCNT's effect/1st-target bits/window
//    effect bit) or the effect is alpha with OBJ as a 1st target.
//  - EVA/EVB are each clamped to 16 and combined per channel as
//    min(31, (a*EVA + b*EVB) >> 4).
//
// GX can only do "blend with whatever is in the EFB" (no per-pixel knowledge of
// which layer produced it -- the EFB carries no alpha, see task 2), so an alpha
// item is drawn natively only when EVERY layer that could lie beneath it in this
// region is a 2nd target (then "blend with dst" == the CPU's rule everywhere),
// or NONE is (then the CPU never blends it and it is an ordinary draw). Mixed
// cases bail the frame, except a BG at EVA 0 / EVB 16 over 2nd targets + the
// backdrop (sinkBg) and a BG over a mixed set (maskBg: drawn twice through a
// per-pixel "beneath is a 2nd target" mask, gxDsBBuildBlendUnderMask).
struct GxDsBCfg { u8 mask; u8 effect; };            // window region: layers drawn, effect allowed
struct GxDsBRun { s16 x0, x1; u8 cfg; };
struct GxDsBSlab { s16 y0, y1; u8 nrun; GxDsBRun run[10]; };
struct GxDsBBandPlan {
	u8 nslab;
	GxDsBSlab slab[10];
	GxDsBCfg cfg[4];       // 0 = outside all windows (or "no windows"), 1 = WIN1, 2 = WIN0, 3 = OBJ window
	u8 cfgUsed;            // bit c: some run uses cfg c (bit 3: objWin)
	bool objWin;           // item 44: every cfg-0 run is split by s_owMask into cfg 0 (outside) and cfg 3 (inside)
	u8 mode, t1, t2, eva, evb, evy;
	u8 fadeBg, fadeObj;    // BGs / OBJ that need their faded variant in this band
	u8 fade3d;             // task 13 (Engine A): the 3D layer needs its faded variant in this band
	u8 fade3dCfg;          // ... per window-region cfg (bit c): drawn faded there
	u8 mask3dCfg;          // task 13d: ... per window-region cfg (bit c): 2nd-target set beneath BG0's
	                       // 3D slot is a MIX in this region -> two-pass mask-and-discard draw instead
	                       // of the single-pass draw (see gxDsBBuildUnder3DMask / the bg==0+r.bg3d branch
	                       // of gxDsBDrawBgLayer)
	u8 blendLive[4];       // per cfg, slot-indexed (BG b -> bit b, OBJ tier p -> bit 4+p): items that really alpha-blend
	u8 blend3d[4];         // per cfg, as blendLive: ... over a layer set that includes the 3D layer as a 2nd target
	                       // (exact all the same: GPU.cpp blends a BG or sprite over it on the 5-bit line; only -DDSB_MUTATE_BLEND3D reads this)
	u8 sinkBg[4];          // per cfg, bit b: BG b is drawn right after the backdrop instead of in its slot (EVA 0 / EVB 16 over a mixed set)
	u8 maskBg[4];          // per cfg, bit b: BG b blends over a mixed set -> blended where the mask says the pixel
	                       // beneath is a 2nd target, plain elsewhere (gxDsBBuildBlendUnderMask)
	u8 maskObj[4];         // per cfg, bit p: the same for the blended sprites of tier p
	u8 hideObj;            // bit p (one at most): tier p's sprites are left out where a nearer blended sprite has a
	                       // texel, a BG lying between the two (s_hideMask)
	u8 tierHas, tierSemi;  // bit p: a sprite / a semi-transparent sprite of priority p touches this band
	u8 tierOrd, tierBmpA;  // item 44: bit p: ... a non-bitmap sprite / a bitmap sprite with alpha 1..14
	bool backdropFade;
	bool backdropWinFade;  // task winfade: windows + brighten/darken -> backdrop faded per line/region (s_bdB1)
	bool windows;
};
static GxDsBBandPlan s_bandPlan[GX_DSB_MAX_BAND_REGS];

// Which pixel columns / rows a DS window covers: GPU.cpp's update_winh() /
// setup_windows(). start > end wraps (inside = [0,end] U [start,255]); start ==
// end is empty. Returns the number of half-open intervals written to iv[].
static int gxDsBWinIv(u8 s, u8 e, int iv[2][2])
{
	if (s > e) { iv[0][0] = 0; iv[0][1] = (int)e + 1; iv[1][0] = s; iv[1][1] = 256; return 2; }
	if (e > s) { iv[0][0] = s; iv[0][1] = e; return 1; }
	return 0;
}
static bool gxDsBInIv(const int iv[2][2], int n, int v)
{
	for (int i = 0; i < n; ++i)
		if (v >= iv[i][0] && v < iv[i][1]) return true;
	return false;
}
static void gxDsBSortUniq(int *a, int &n)
{
	for (int i = 1; i < n; ++i) { int v = a[i], j = i - 1; while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; --j; } a[j + 1] = v; }
	int m = 0;
	for (int i = 0; i < n; ++i) if (m == 0 || a[i] != a[m - 1]) a[m++] = a[i];
	n = m;
}

// Decomposes the band [y0,y1) into disjoint rectangles, each classified with the
// window region (cfg) that wins there. Draw order alone cannot express "layer L
// is off inside WIN1" (an earlier full-band pass of L would still show through),
// so unlike the GBA slice's overdraw scheme every layer is drawn ONLY into the
// rectangles whose region enables it.
static void gxDsBBuildRegions(const GxDsBBandRegs &r, int y0, int y1, GxDsBBandPlan &p)
{
	const bool en[2] = { (r.winEn & 1) != 0, (r.winEn & 2) != 0 };
	int vy[2][2][2], hx[2][2][2], nvy[2] = { 0, 0 }, nhx[2] = { 0, 0 };
	if (en[0]) { nvy[0] = gxDsBWinIv(r.win0v0, r.win0v1, vy[0]); nhx[0] = gxDsBWinIv(r.win0h0, r.win0h1, hx[0]); }
	if (en[1]) { nvy[1] = gxDsBWinIv(r.win1v0, r.win1v1, vy[1]); nhx[1] = gxDsBWinIv(r.win1h0, r.win1h1, hx[1]); }
#ifndef DSB_MUTATE_OBJWINOUT   // mutation: an OBJ window alone does not select WINOUT (lz_c30 must then differ)
	p.windows = en[0] || en[1] || (r.winEn & 4);   // an empty OBJ window: WINOUT everywhere outside WIN0/WIN1
#else
	p.windows = en[0] || en[1];
#endif
	if (!p.windows) {
		p.cfg[0].mask = 0x1F; p.cfg[0].effect = 1;
	} else {
		p.cfg[0].mask = r.winOut;  p.cfg[0].effect = (r.winSp >> 2) & 1;
		p.cfg[1].mask = r.winIn1;  p.cfg[1].effect = (r.winSp >> 1) & 1;
		p.cfg[2].mask = r.winIn0;  p.cfg[2].effect = r.winSp & 1;
	}

	int cuts[12], nc = 0;
	cuts[nc++] = y0; cuts[nc++] = y1;
	for (int w = 0; w < 2; ++w)
		for (int i = 0; i < nvy[w]; ++i)
			for (int e = 0; e < 2; ++e) {
				int v = vy[w][i][e];
				if (v > y0 && v < y1) cuts[nc++] = v;
			}
	gxDsBSortUniq(cuts, nc);

	p.nslab = 0;
	p.cfgUsed = 0;
	for (int k = 0; k + 1 < nc; ++k) {
		GxDsBSlab &sl = p.slab[p.nslab++];
		sl.y0 = (s16)cuts[k]; sl.y1 = (s16)cuts[k + 1]; sl.nrun = 0;
		bool act[2];
		for (int w = 0; w < 2; ++w) act[w] = en[w] && gxDsBInIv(vy[w], nvy[w], sl.y0);
		int xc[12], nx = 0;
		xc[nx++] = 0; xc[nx++] = 256;
		for (int w = 0; w < 2; ++w)
			if (act[w])
				for (int i = 0; i < nhx[w]; ++i)
					for (int e = 0; e < 2; ++e) {
						int v = hx[w][i][e];
						if (v > 0 && v < 256) xc[nx++] = v;
					}
		gxDsBSortUniq(xc, nx);
		for (int j = 0; j + 1 < nx; ++j) {
			int c = (act[0] && gxDsBInIv(hx[0], nhx[0], xc[j])) ? 2 : (act[1] && gxDsBInIv(hx[1], nhx[1], xc[j])) ? 1 : 0;
			if (sl.nrun && sl.run[sl.nrun - 1].cfg == c && sl.run[sl.nrun - 1].x1 == xc[j]) {
				sl.run[sl.nrun - 1].x1 = (s16)xc[j + 1];
			} else {
				GxDsBRun &ru = sl.run[sl.nrun++];
				ru.x0 = (s16)xc[j]; ru.x1 = (s16)xc[j + 1]; ru.cfg = (u8)c;
			}
			p.cfgUsed |= (u8)(1 << c);
		}
	}
	// Item 44: GPU.cpp tests sprWin after WIN0/WIN1 and before WINOUT, i.e. inside the cfg-0 runs
	// only, and sets it only on lines that draw OBJ.
	p.objWin = false;
#ifndef DSB_MUTATE_OBJWINMASK   // mutation: the mask is ignored (WINOUT outside WIN0/WIN1); lz_c32 must differ
	if ((r.winEn & 4) && r.objEnable && s_owAny && (p.cfgUsed & 1)) {
		p.objWin = true;
		p.cfg[3].mask = r.winObj; p.cfg[3].effect = (r.winSp >> 3) & 1;
		p.cfgUsed |= 8;
	}
#endif
}

// What BLDCNT asks of `layer` (0-3 BG, 4 OBJ) in window region `c`.
static inline void gxDsBResolveFx(const GxDsBBandPlan &p, const GxDsBCfg &c, int layer, bool semi, bool &fade, bool &want)
{
	const bool eff = c.effect && ((p.t1 >> layer) & 1);
	fade = eff && p.mode >= 2;
	want = (eff && p.mode == 1) || (layer == 4 && semi);
}

static bool gxDsBBoxOverlap(const GxDsBObjDraw &a, const GxDsBObjDraw &b)
{
	return a.x < b.x + b.boxW && b.x < a.x + a.boxW && a.y < b.y + b.boxH && b.y < a.y + a.boxH;
}

// Task gxfast-perf: raw palette index of a plain (non-affine) sprite's on-screen pixel
// (sx, sy): the same flip / 1D-2D mapping / per-row MMU_gpu_map() reads as
// gxDsBBakeObjTexture. 0 = transparent.
static int gxDsBObjIndexAt(const GxDsBObjDraw &d, int sx, int sy)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const bool oneDim = (gpu->spriteRenderMode == GPU::SPRITE_1D);
	const int rowBytes = d.depth ? 8 : 4;
	int x = sx - d.x, y = sy - d.y;
	if (d.hflip) x = d.w - 1 - x;
	if (d.vflip) y = d.h - 1 - y;
	const u8 *src;
	if (oneDim)
		src = (const u8 *)MMU_gpu_map(gpu->sprMem + ((u32)d.tileIndex << gpu->sprBoundary)
		                              + (u32)(y >> 3) * (u32)d.w * rowBytes + (u32)(y & 7) * rowBytes);
	else
		src = (const u8 *)MMU_gpu_map(gpu->sprMem + ((u32)d.tileIndex << 5) + ((u32)(y >> 3) << 10) + (u32)(y & 7) * rowBytes);
	if (d.depth) return src[(x & 7) + ((x & 0xFFF8) << 3)];
	const int x1 = x >> 1;
	const u8 b = src[(x1 & 3) + ((x1 & 0xFFFC) << 3)];
	return (x & 1) ? (b >> 4) : (b & 0xF);
}

// True if two box-overlapping sprites have an opaque texel on a common on-screen pixel
// of lines [y0,y1). Affine and bitmap sprites: assumed true (not modelled).
static bool gxDsBObjOpaqueOverlap(const GxDsBObjDraw &a, const GxDsBObjDraw &b, int y0, int y1)
{
	if (a.affine || b.affine || a.bmp || b.bmp) return true;
	const int xs = std::max(std::max((int)a.x, (int)b.x), 0);
	const int xe = std::min(std::min(a.x + a.boxW, b.x + b.boxW), kDsBScreenW);
	const int ys = std::max(std::max((int)a.y, (int)b.y), y0);
	const int ye = std::min(std::min(a.y + a.boxH, b.y + b.boxH), y1);
	for (int y = ys; y < ye; ++y)
		for (int x = xs; x < xe; ++x)
			if (gxDsBObjIndexAt(a, x, y) && gxDsBObjIndexAt(b, x, y)) return true;
	return false;
}

// Item 44: whether sprite `d` can alpha-blend with the layer beneath in this band (window effect
// bits aside). A bitmap sprite blends only with its own alpha, which at 15 changes nothing.
static inline bool gxDsBObjBlends(const GxDsBObjDraw &d, const GxDsBBandPlan &p)
{
	if (d.bmp) return d.palIndex < 15;
	return d.semi || (p.mode == 1 && (p.t1 & 0x10));
}

// The exact blend draws a sprite as an opaque texel computed from the copy of the stack beneath
// (gxDsBTevAlphaExact), taken before any sprite of its tier, or before the lower tiers that no BG
// separates from it (gxDsBObjCopyTier): earlier sprites are not in it, and the texel overwrites them, as
// GPU.cpp's sprite-vs-sprite winner does. Whether `a` over the earlier sprite `o` is such a case.
static inline bool gxDsBAlphaExact(const GxDsBBandPlan &p, int c, int slot, int eva);
static inline bool gxDsBAlphaNeedsAB(const GxDsBBandPlan &p);
static bool gxDsBObjBgBetween(const GxDsBBandRegs &r, int prioLo, int prioHi)   // a BG drawn after tier prioHi's sprites, before tier prioLo's
{
	for (int bg = 0; bg < 4; ++bg)
		if (((r.bgEnable >> bg) & 1) && r.bgPrio[bg] >= prioLo && r.bgPrio[bg] < prioHi) return true;
	return false;
}
static inline bool gxDsBOldObjBlend() { return (gxOldDraws() & kGxOldObjBlend) != 0; }
static bool gxDsBObjBeneathExact(const GxDsBBandRegs &r, const GxDsBBandPlan &p, const GxDsBObjDraw &a, const GxDsBObjDraw &o)
{
#ifdef DSB_MUTATE_OBJOVERLAPBAIL   // mutation: the old bail on every such pair
	return false;
#endif
	if (!a.bmp && gxDsBAlphaNeedsAB(p) && gxDsBOldObjBlend()) return false;
	if (o.priority != a.priority && gxDsBObjBgBetween(r, a.priority, o.priority)) return false;
	const int eva = a.bmp ? a.palIndex + 1 : p.eva;
	if (eva >= 16) return true;   // (the plain draw)
	for (int c = 0; c < 4; ++c)
		if (((p.cfgUsed >> c) & 1) && ((p.blendLive[c] >> (4 + a.priority)) & 1) && !gxDsBAlphaExact(p, c, 4 + a.priority, eva)) return false;
	return true;
}

// Builds and validates one band's plan. Returns false (with DSB_WHY set) when
// the band needs something GX can't do exactly -> the whole frame bails.
static bool gxDsBPlanBand(const GxDsBBandRegs &r, int y0, int y1, GxDsBBandPlan &p)
{
	// a mosaic block shows its first line: one split between two bands would need the other's state
	if (r.mos && y0 % ((s_mosSize >> 4) + 1)) { DSB_WHY("mosaic"); return false; }
	p.mode = (u8)((r.bldcnt >> 6) & 3);
	p.t1 = (u8)(r.bldcnt & 0x3F);
	p.t2 = (u8)((r.bldcnt >> 8) & 0x3F);
	p.eva = r.eva; p.evb = r.evb; p.evy = r.evy;
	p.fadeBg = p.fadeObj = 0;
	p.fade3d = 0;
	p.fade3dCfg = 0;
	p.mask3dCfg = 0;
	p.blendLive[0] = p.blendLive[1] = p.blendLive[2] = p.blendLive[3] = 0;
	p.blend3d[0] = p.blend3d[1] = p.blend3d[2] = p.blend3d[3] = 0;
	p.sinkBg[0] = p.sinkBg[1] = p.sinkBg[2] = p.sinkBg[3] = 0;
	p.maskBg[0] = p.maskBg[1] = p.maskBg[2] = p.maskBg[3] = 0;
	p.maskObj[0] = p.maskObj[1] = p.maskObj[2] = p.maskObj[3] = 0;
	p.hideObj = 0;
	p.tierHas = p.tierSemi = p.tierOrd = p.tierBmpA = 0;
	for (int i = 0; i < s_objDrawCount; ++i) {
		const GxDsBObjDraw &d = s_objDraws[i];
		if (d.y >= y1 || d.y + d.boxH <= y0) continue;
		p.tierHas |= (u8)(1 << d.priority);
		if (d.semi) p.tierSemi |= (u8)(1 << d.priority);
		// Item 44: the alpha effect with OBJ as a 1st target blends an ordinary sprite with
		// EVA/EVB but a bitmap sprite only with its own alpha (none at alpha 15), so the tier's
		// effect blend counts only the non-bitmap sprites (gxDsBObjBlends). Fades treat both alike.
		if (!d.bmp) p.tierOrd |= (u8)(1 << d.priority);
		else if (d.palIndex < 15) p.tierBmpA |= (u8)(1 << d.priority);
	}
	gxDsBBuildRegions(r, y0, y1, p);
	p.backdropFade = !p.windows && p.mode >= 2 && (p.t1 & 0x20);
	// Windowed: GPU.cpp ignores BLDCNT bit 5 there and tests the stale `blend1` per line instead
	// (gxDsBDrawBackdropWinFade).
	p.backdropWinFade = p.windows && p.mode >= 2;

	// Item 44: the colour effect is chosen per run, not per pixel; the OBJ window's and WINOUT's
	// must agree wherever an effect is on (semi-transparent OBJ ignore it).
	if (p.objWin && p.mode != 0 && p.cfg[3].effect != p.cfg[0].effect) { DSB_WHY("objwinfx"); return false; }
	bool needOverlapCheck = false, anyLive = false;
	for (int c = 0; c < 4; ++c) {
		if (!((p.cfgUsed >> c) & 1)) continue;
		const GxDsBCfg &cf = p.cfg[c];
		u8 under = 0x20; // the backdrop is always beneath everything
		for (int prio = 3; prio >= 0; --prio) {
			for (int bg = 3; bg >= 0; --bg) {
				if (!((r.bgEnable >> bg) & 1) || r.bgPrio[bg] != prio || !((cf.mask >> bg) & 1)) continue;
				bool fade, want;
				gxDsBResolveFx(p, cf, bg, false, fade, want);
#if GXDS_CORE == 0
				if (bg == 0 && r.bg3d) {
					// Task winfade: _master_setFinal3dColor seeds windowEffect with blend1 (BG0's
					// 1st-target bit) but renderline_checkWindows then overwrites it with the
					// region's effect bit, so with windows on the 3D layer fades wherever the
					// region allows it, 1st target or not.
					if (p.windows) fade = cf.effect && p.mode >= 2;
					// The 3D layer (_master_setFinal3dColor): the alpha EFFECT is never applied to it;
					// over a 2nd-target layer an opaque texel is written UNFADED and a translucent one
					// is blended; over anything else it is faded iff BG0 is a 1st target.
					// `under` is every layer that can lie beneath: none a 2nd target => always faded /
					// never blended; all of them, with no translucent texel => never faded (plain
					// opaque), a single draw suffices; a mix, OR a pure 2nd-target set with a
					// genuinely translucent line, needs a per-pixel choice a single draw mode can't
					// give (task 13d) -> two-pass mask-and-discard draw instead (gxDsBBuildUnder3DMask /
					// the bg==0+r.bg3d branch of gxDsBDrawBgLayer). Pass A (GX_BM_BLEND, masked to the
					// "beneath is 2nd target" pixels, real per-texel alpha) reproduces the blend rule
					// exactly (and degenerates to an exact opaque overwrite where the texel itself is
					// opaque, since srcAlpha=255 there); pass B (the mask's complement) reproduces the
					// "everywhere else" rule, still faded iff `fade` below is set.
					if (under & p.t2) {
						bool trans = false;
						int transLines = 0, holeLines = 0;
						for (int y = y0; y < y1; ++y) {
							if (s_3dLineTrans[y]) { trans = true; ++transLines; }
							if (s_3dLineHole[y]) ++holeLines;
						}
#ifdef DSB_STATS_DBG
						harness_profile_emitf(GXDS_TAG "transdbg under=%02x t2=%02x trans=%d transLines=%d holeLines=%d y0=%d y1=%d scanValid=%d scanSeq=%u renderSeq=%u",
						                       under, p.t2, (int)trans, transLines, holeLines, y0, y1,
						                       (int)s_3dScanValid, s_3dScanSeq, g_gfx3dRenderSeq);
#endif
						// An opaque texel is drawn plainly over a 2nd target and, unless it is faded, over
						// anything else: a mix beneath then needs no mask.
						if (((under & ~p.t2) && (fade || !gxRenderModeIsFast())) || trans) {
							// Task 13d-texfmt / docs/ARCHITECTURE.md "three runtime-switchable
							// render modes": the two-pass draw (gxDsBBuildUnder3DMask /
							// gxDsA3dDrawBandTwoPass) is structurally correct, but NOT exact: a
							// translucent 3D texel over a 2nd target comes out +-1 LSB vs the CPU
							// (GX's /255 SRCALPHA lerp on a 5-bit-quantized source vs the CPU's
							// truncating /32 lerp on 6-bit 3D colour). GxAccurate mode is
							// exact-or-bail, so this stays a bail there (byte-identical to the old
							// default-off DSA_MASK3D_ENABLE build); GxFast accepts the +-1 LSB to
							// stay on GX instead of bailing to CPU. DSA_MASK3D_ENABLE itself is gone
							// -- the two-pass code is always compiled in now, real and tested.
							if (gxRenderModeIsFast()) {
								p.mask3dCfg |= (u8)(1 << c);
							} else {
								if (trans) { DSB_WHY("3dtrans"); return false; }
								DSB_WHY("3dfade"); return false;
							}
						}
						else
							fade = false;
					}
					if (fade) { p.fade3d = 1; p.fade3dCfg |= (u8)(1 << c); }
					// Coverage: where the 3D layer has a texel it overwrites whatever was beneath
					// (bgPixels := 0), so if it covers EVERY pixel of this band (no scroll, no alpha-0
					// texel on any of its lines) nothing drawn before it can show through, and the layers
					// above it blend against the 3D layer alone: `under` restarts at {BG0}. This is what
					// lets SM64DS's BG3-over-3D alpha blend (BLDCNT 2nd target = BG0 only) be native.
					//
					// Task 13d follow-up (2026-09-22, "gx_mask-fix" investigation's second bug):
					// that restart is only sound for the OLD single-pass
					// draw, where a "covered" band really does leave the 3D layer's own drawn colour
					// as the pixel's complete history (an unconditional REPLACE, or an unconditional
					// blend, with no per-pixel split). The two-pass MASKED draw exists precisely
					// because this band's under-stack is a MIX (some 2nd-target, some not --
					// `(under & ~p.t2)` above, the very condition that routed us into mask3dCfg in the
					// first place) -- "covered" says nothing about that mix, only that every pixel has
					// SOME 3D texel. Collapsing `under` to {BG0} here throws away which of BG1..BG3
					// were 2nd-target, so a layer drawn ABOVE BG0 that wants to blend gets its
					// `want && (under & p.t2)` check evaluated against the wrong (collapsed) set --
					// wrongly classified as non-alpha (or alpha) native-blend-eligible -- and ends up
					// drawing with the wrong TEV mode entirely. Root cause of the a3_c6/a3_c8
					// whole-frame corruption this task chased under a "TEV state leak" theory: it
					// is not a leaked GX register, it is this CPU-side plan miscomputing a later
					// layer's blend eligibility. Fix: only take the {BG0} shortcut when this cfg's
					// under-stack was NOT the mixed case mask3dCfg exists for; otherwise keep the
					// full accumulated `under` set (with BG0 added) so later layers see the real
					// 2nd-target membership of everything beneath them.
					bool covered = (r.hofs[0] == 0);
					for (int y = y0; covered && y < y1; ++y)
						if (s_3dLineHole[y]) covered = false;
					const bool mixedUnder = (p.mask3dCfg >> c) & 1;
					under = (covered && !mixedUnder) ? (u8)1 : (u8)(under | 1);
					continue;
				}
#endif
				if (fade) p.fadeBg |= (u8)(1 << bg);
				// EVA 16 / EVB 0: min(31, (c0*16 + c1*0) >> 4) == c0, the plain draw, wherever it lands.
				if (want && p.eva >= 16 && p.evb == 0) want = false;
				if (want && (under & p.t2)) {
#if GXDS_CORE == 0
					// P0-4: a 2D layer alpha-blended over the 3D
					// layer as 2nd target was 1 LSB off the CPU with the EFB /255 lerp (SM64DS letter
					// text, row 162). GxFast now blends it with the exact TEV; GxAccurate still bails.
					if (r.bg3d && (under & p.t2 & 1) && !gxRenderModeIsFast()) { DSB_WHY("3dblend"); return false; }
#endif
					// EVA 0 / EVB 16 makes the blend `dst` exactly (GPU.cpp: min(31, (c0*0 + c1*16) >> 4)),
					// so over a 2nd target the layer leaves the pixel as it was and elsewhere it is drawn
					// plainly. With the backdrop the only non-2nd-target layer beneath, that is the layer
					// drawn directly over the backdrop with everything beneath it drawn over it (HG's
					// text boxes / menus fading in and out). Exact as long as nothing else blends in
					// this region (checked below), no 3D layer is involved and it is the region's only
					// sunk layer (a second one would be drawn over the first even where that is a 2nd target).
					if ((under & ~p.t2) == 0x20 && p.eva == 0 && p.evb == 16 && !r.bg3d && !p.sinkBg[c]) {
						p.sinkBg[c] |= (u8)(1 << bg);
						under |= (u8)(1 << bg);
						continue;
					}
					// A mixed set of 2D layers beneath: blended where the topmost one is a 2nd target, plain
					// elsewhere, by a per-pixel mask of the layers beneath (gxDsBBuildBlendUnderMask). The
					// mask multiplies by exactly 0 or 255, so the plain pixels are exact and the blended
					// ones are the unmasked draw's (gxDsBTevAlphaExact; the inexact premultiplied form for
					// EVA+EVB != 16). GxFast only: it was the +-1 LSB SRCALPHA draw (fx_c6/fxa_c6).
					// The 3D layer counts like any other. Not with the OBJ window split (same mask stage).
					if ((under & ~p.t2) && gxRenderModeIsFast() && !(r.bg3d && (under & 1) && gxDsBOldObjBlend()) && !p.objWin) {
						p.maskBg[c] |= (u8)(1 << bg);
						p.blendLive[c] |= (u8)(1 << bg);
						anyLive = true;
						under |= (u8)(1 << bg);
						continue;
					}
					if (under & ~p.t2) {
						DSB_WHY("blendunder");
#ifdef DSB_STATS
						snprintf(s_dsbNote, sizeof(s_dsbNote), "bu bg=%d under=%02x t1=%02x t2=%02x en=%02x prio=%d%d%d%d 3d=%d obj=%d", bg, under, p.t1, p.t2, r.bgEnable, r.bgPrio[0], r.bgPrio[1], r.bgPrio[2], r.bgPrio[3], r.bg3d, r.objEnable);
#endif
						return false;
					}
					p.blendLive[c] |= (u8)(1 << bg);
					if (r.bg3d && (under & p.t2 & 1)) p.blend3d[c] |= (u8)(1 << bg);
					anyLive = true;
				}
				under |= (u8)(1 << bg);
			}
			if (r.objEnable && ((cf.mask >> 4) & 1) && ((p.tierHas >> prio) & 1)) {
				bool fade, want;
				gxDsBResolveFx(p, cf, 4, false, fade, want);
				if (fade) p.fadeObj = 1;
				// EVA/EVB blends (the effect on a non-bitmap sprite, a semi-transparent one) and the
				// bitmap sprites' own-alpha blends; only the former care about BLDALPHA (blendcoef).
				const bool wantEv = (want && ((p.tierOrd >> prio) & 1)) || ((p.tierSemi >> prio) & 1);
				want = wantEv || ((p.tierBmpA >> prio) & 1);
				const u8 u = (u8)(under & ~0x10); // a sprite never blends with another sprite
				if (want && (u & p.t2)) {
#ifdef DSB_MUTATE_OBJUNDERBAIL   // mutation: the old bail
					const bool canMask = false;
#else
					// a mixed set: per pixel, as maskBg above (sprites themselves never count: GPU.cpp's
					// sprite-vs-sprite winner is the only sprite its pixel sees)
					const bool canMask = gxRenderModeIsFast() && !(r.bg3d && (u & 1) && gxDsBOldObjBlend()) && !p.objWin;
#endif
					if (u & ~p.t2) {
						if (!canMask) {
							DSB_WHY("blendunder");
#ifdef DSB_STATS
							snprintf(s_dsbNote, sizeof(s_dsbNote), "bu obj under=%02x t1=%02x t2=%02x en=%02x prio=%d%d%d%d,%d 3d=%d ev=%d,%d", under, p.t1, p.t2, r.bgEnable, r.bgPrio[0], r.bgPrio[1], r.bgPrio[2], r.bgPrio[3], prio, r.bg3d, p.eva, p.evb);
#endif
							return false;
						}
						p.maskObj[c] |= (u8)(1 << prio);
					}
#if GXDS_CORE == 0
					if (r.bg3d && (u & p.t2 & 1) && !gxRenderModeIsFast()) { DSB_WHY("3dblend"); return false; } // P0-4, as above
#endif
					// Item 44: the own-alpha blend is the same draw as the EVA/EVB one; GxAccurate bails it
					// (it was the SRCALPHA draw, GX-high by one 5-bit step on part of the pixels, lz_c33).
					if (((p.tierBmpA >> prio) & 1) && !gxRenderModeIsFast()) { DSB_WHY("objbmpalpha"); return false; }
					p.blendLive[c] |= (u8)(1 << (4 + prio));
					if (r.bg3d && (u & p.t2 & 1)) p.blend3d[c] |= (u8)(1 << (4 + prio));
					if (wantEv) anyLive = true;
					needOverlapCheck = true;
				}
				under |= 0x10;
			}
		}
	}
	// A sunk BG lies beneath every layer of its region, so any other blend there would see it.
	for (int c = 0; c < 4; ++c)
		if (p.sinkBg[c] && p.blendLive[c]) { DSB_WHY("blendunder"); return false; }
	// Item 44: the two-pass 3D draw has no OBJ-window split (it uses the mask stage itself).
	if (p.objWin && (p.mask3dCfg & 9)) { DSB_WHY("objwin3d"); return false; }
	// Task gxfast-perf: EVA+EVB != 16 has no SRCALPHA/INVSRCALPHA form; GxFast draws it
	// with the two-stage premultiplied blend (gxDsBTevAlphaAB; sprites: gxDsBTevAlphaABCopy), GxAccurate bails.
	if (anyLive && (int)p.eva + (int)p.evb != 16 && !gxRenderModeIsFast()) {
		DSB_WHY("blendcoef");
#ifdef DSB_STATS
		snprintf(s_dsbNote, sizeof(s_dsbNote), "bc eva=%d evb=%d mode=%d t1=%02x t2=%02x live=%02x,%02x,%02x y=%d-%d semi=%02x", p.eva, p.evb, p.mode, p.t1, p.t2, p.blendLive[0], p.blendLive[1], p.blendLive[2], y0, y1, p.tierSemi);
#endif
		return false;
	}
	if (needOverlapCheck) {
		// A blended sprite must sit directly on the BG/backdrop line buffer. The exact blend reads that
		// from a copy taken before the sprites (gxDsBObjBeneathExact); in the other forms painter
		// order would blend it with any sprite drawn earlier under it (the CPU
		// resolves sprite-vs-sprite first and blends only the winner), so any box
		// overlap with another sprite bails.
		for (int i = 0; i < s_objDrawCount; ++i) {
			const GxDsBObjDraw &a = s_objDraws[i];
			if (a.y >= y1 || a.y + a.boxH <= y0) continue;
			if (!gxDsBObjBlends(a, p)) continue;
			for (int j = 0; j < s_objDrawCount; ++j) {
				if (j == i) continue;
				const GxDsBObjDraw &o = s_objDraws[j];
				if (o.y >= y1 || o.y + o.boxH <= y0) continue;
				// Task gxfast-perf (exact): a sprite drawn AFTER `a` (higher priority, or the same
				// tier and a lower OAM index) also wins the CPU's sprite-vs-sprite resolution, so
				// its opaque texels overwrite `a` in both renderers and `a` only shows (and
				// blends with the layer beneath) where it is transparent -- no mismatch. Only a
				// sprite drawn BEFORE `a` would be blended with instead of the BG. GxFast only:
				// in GxAccurate it put these frames on the then +-1 LSB alpha path (SM64DS
				// cutscene: == Software before, 5150 px 1 step after), which stays a bail there.
				if (gxRenderModeIsFast() && (o.priority < a.priority || (o.priority == a.priority && o.oamIndex < a.oamIndex))) continue;
				if (gxDsBObjBeneathExact(r, p, a, o)) continue;
				if (gxDsBBoxOverlap(a, o) && (!gxRenderModeIsFast() || gxDsBObjOpaqueOverlap(a, o, y0, y1))) {
					// A BG lies between them: the copy is taken after `o` was drawn, so `o` is drawn without
					// the pixels it loses. Not where its draw needs the mask stage for something else.
					const u8 ob = (u8)(1 << o.priority);
					if (gxRenderModeIsFast() && !gxDsBOldObjBlend() && o.priority > a.priority && !p.objWin && !(p.hideObj & ~ob) &&
					    !((p.maskObj[0] | p.maskObj[1] | p.maskObj[2] | p.maskObj[3]) & ob)) {
						p.hideObj = ob;
						continue;
					}
					DSB_WHY("blendobjoverlap");
#ifdef DSB_STATS
					snprintf(s_dsbNote, sizeof(s_dsbNote), "bo a=%d(%d,%d %dx%d s%d p%d) o=%d(%d,%d %dx%d s%d p%d) mode=%d t1=%02x t2=%02x eva=%d evb=%d", a.oamIndex, a.x, a.y, a.boxW, a.boxH, a.semi, a.priority, o.oamIndex, o.x, o.y, o.boxW, o.boxH, o.semi, o.priority, p.mode, p.t1, p.t2, p.eva, p.evb);
#endif
					return false;
				}
			}
		}
	}
#if defined(DSB_STATS_DBG) && GXDS_CORE == 0
	// Task 13d-statefix follow-up lead: dump the per-cfg planning outputs
	// (mask3dCfg, blendLive, fade3dCfg/fadeBg/fadeObj) directly, not just the
	// final draw-time `alpha` bool, to check for a planning miscomputation
	// beyond the already-tried `under`-collapse fix
	// (Task 13d-statefix).
	harness_profile_emitf(GXDS_TAG "planband y0=%d y1=%d mask3dCfg=%02x blendLive=%02x,%02x,%02x fade3dCfg=%02x fadeBg=%02x fadeObj=%d t1=%02x t2=%02x mode=%d bg0prio=%d",
	                       y0, y1, p.mask3dCfg, p.blendLive[0], p.blendLive[1], p.blendLive[2],
	                       p.fade3dCfg, p.fadeBg, (int)p.fadeObj, p.t1, p.t2, p.mode, r.bgPrio[0]);
#endif
	return true;
}

// ---------------------------------------------------------------------
// Stage 4: per-band draw
// ---------------------------------------------------------------------
// TEV state. Opaque/plain draws use GX_REPLACE (texel colour + texel alpha).
// An alpha-blended draw keeps the texel colour but replaces its alpha with a
// CONSTANT (the EVA coefficient) wherever the texel is opaque, using the TEV
// compare op: out = (texA > 0) ? A0 : 0. Constant-alpha rather than the RGB5A3
// alpha sub-format because that one only has 3 bits (8 levels) and EVA has 17.
static int s_tevK = -1; // -1: REPLACE; else the constant alpha currently loaded
static void gxDsBTevReplace()
{
	if (s_tevK == -1) return;
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	s_tevK = -1;
}
static inline u8 gxDsBAlphaK(int eva) { return (u8)(eva >= 16 ? 255 : eva * 16); }
static void gxDsBTevAlpha(int k)
{
	if (s_tevK == k) return;
	// s_tevK < 0 covers BOTH -1 (plain REPLACE wiring) and -2 (task 13d's mask
	// build / two-pass 3D draw, which deliberately parks s_tevK at -2 to force
	// a resync here -- see gxDsBTevMaskConst()'s and gxDsA3dDrawBandTwoPass()'s
	// comments). A guard of `== -1` alone missed the -2 case: after a two-pass
	// 3D draw, stage0 is left in pass B's plain-REPLACE wiring (alpha = raw
	// texture alpha, no A8_GT compare), and the next gxDsBTevAlpha() call would
	// take this fast path, update only the GX_TEVREG0 constant, and leave that
	// stale REPLACE alpha wiring in place -- silently breaking constant-alpha
	// blending for the next alpha-blended layer in the band (root cause of the
	// 13d whole-frame corruption even after the mask primitive itself was
	// fixed; gx_mask-fix follow-up).
	if (s_tevK < 0) {
		GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC);
		GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_TEXA, GX_CA_ZERO, GX_CA_A0, GX_CA_ZERO);
		GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	GX_SetTevColor(GX_TEVREG0, (GXColor){ 0, 0, 0, (u8)k });
	s_tevK = k;
}

// Task gxfast-perf, GxFast only (the plan bails "blendcoef" in GxAccurate): EVA+EVB != 16.
// SRCALPHA/INVSRCALPHA can only weight complementarily, so the source is premultiplied
// in the TEV instead and the EFB blend is ONE / INVSRCALPHA:
//   stage 0: colour = texC * texA (0 in a hole), alpha = texA > 0 ? 255 - EVB*16 : 0
//   stage 1: colour = prev * EVA*16 (KONST), alpha = prev
//   EFB:     out = src + dst * (255 - alpha)/255 ~= (c0*EVA + c1*EVB)/16, clamped at 255
// A hole leaves dst untouched (src 0, alpha 0). Error class: the /255 blend, the /256 TEV
// multiply and the 8-bit expansion of both operands vs GPU.cpp's (c0*EVA + c1*EVB) >> 4 on
// 5-bit values -- a few LSB of the 8-bit channel: SM64DS gameplay's sub screen (EVA 4,
// EVB 13) differs from the CPU on 4103 px, 3981 by one 5-bit step and 122 by two. Restored by gxDsBTevAlphaABEnd() right after the draw.
static inline bool gxDsBAlphaNeedsAB(const GxDsBBandPlan &p) { return (int)p.eva + (int)p.evb != 16; }
static void gxDsBTevAlphaAB(int eva, int evb)
{
	const u8 ka = gxDsBAlphaK(eva), kb = gxDsBAlphaK(evb);
	GX_SetNumTevStages(2);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_TEXA, GX_CA_ZERO, GX_CA_A0, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevColor(GX_TEVREG0, (GXColor){ 0, 0, 0, (u8)(255 - kb) });
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevKColor(GX_KCOLOR0, (GXColor){ ka, ka, ka, 255 });
	GX_SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_K0);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_CPREV, GX_CC_KONST, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_ONE, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	s_tevK = -2;   // stage 0 no longer holds either cached wiring
}
static void gxDsBTevAlphaABEnd()
{
	GX_SetNumTevStages(1);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
}

// Exact alpha blend, EVA+EVB = 16 (both modes; nothing 3D beneath, blend3d): GPU.cpp's
// min(31, (c0*EVA + c1*EVB) >> 4) on the 5-bit values, computed in the TEV from the layer's texel
// and the stack beneath copied out of the EFB (gxDsBCopyBeneath, sampled 1:1 through TEXCOORD2).
// The EFB blend stays SRCALPHA/INVSRCALPHA with alpha 255 (texel) or 0 (hole): an exact overwrite
// or no-op. The stages use Dolphin's TEV integer formula
//   out = D + ((A*(256-C') + B*C' + 128) >> 8),  C' = C + (C >> 7)   (scale 1 add; SUB: D - (.. + 127) >> 8;
//   scale 4 shifts the lerp and D left by 2 before the >> 8)
// and never DIVIDE_2, whose rounding is not hardware-verified:
//   S0  x0 = c0 + a   A = 4 (REG0), B = texel 8c0+e (any e 0..7), C' = 32, D = a - 4 (REG2)
//   S1  x1 = c1 + b   the same on the copied EFB colour, D = b - 4 (REG2's alpha)
//   S2  r' = r + m    A = x0, B = x1, C = kC: x0*(256-C') + x1*C' lands r = (c0*EVA + c1*EVB) >> 4
//                     on (..+128) >> 8 for all c0, c1 thanks to the offsets a, b (searched per EVA)
//   S3  8r'           scale 4, A = D = r'
//   S4  8r' - K       SUB of KONST K, unclamped (K = 8m + (m + 14) / 4)
//   S5  8r + (r >> 2) A = 4, B = r', C' = 64, D = S4: the 5->8-bit expansion a texel gets
// Verified exhaustively for every EVA 0..15, c0, c1 and low bits e0, e1 against that formula
// (2^16 cases per EVA); m = 2 mod 4 is what lets S5's A share S0's REG0 = 4.
// No stage writes a register that holds a constant of the draw (REG0, REG2): Dolphin reloads them for every
// pixel, the Wii may not (N76: such a text was all white on the console).
enum { kExactStages = 6 };
static const u8 kExactC[16] = { 251, 239, 223, 207, 191, 175, 159, 143, 126, 112, 96, 80, 64, 48, 32, 16 };
static const u8 kExactA[16] = { 2, 2, 2, 3, 0, 0, 3, 1, 33, 2, 0, 3, 1, 0, 1, 1 };
static const u8 kExactB[16] = { 2, 10, 6, 11, 2, 8, 7, 9, 2, 10, 4, 11, 3, 8, 5, 9 };
static const u8 kExactK[16] = { 20, 86, 53, 86, 20, 53, 53, 53, 152, 53, 20, 53, 20, 20, 20, 20 };
static void *s_blTex = nullptr;   // the copied stack beneath: 256 x (rows) RGB565, times the scale
static u32 s_blTexArea = 0;
static GXTexObj s_blTexObj;
static inline bool gxDsBAlphaExact(const GxDsBBandPlan &p, int c, int slot, int eva)
{
#ifdef DSB_MUTATE_BLEND3D   // mutation: the old constant-alpha EFB blend over the 3D layer
	return eva < 16 && !((p.blend3d[c] >> slot) & 1);
#endif
	return eva < 16;
}
// Copies the band's rows of the EFB's main corner into s_blTex (every layer drawn so far) and points
// TEXMTX8 at it for a screen-position texgen. Rows are copied in whole 4-line tiles.
static bool gxDsBCopyBeneath(int y0, int y1)
{
	if (s_blTexArea < gxDsBScrArea()) {
		gxFenceWait(s_fenceTok);   // the last frame's draws (this frame's copies all have one scale)
		free(s_blTex);
		s_blTexArea = gxDsBScrArea();
		const u32 bytes = (u32)kDsBScreenW * kDsBScreenH * 2 * s_blTexArea;
		s_blTex = memalign(32, bytes);
		if (!s_blTex) { s_blTexArea = 0; return false; }
		DCInvalidateRange(s_blTex, bytes);   // no dirty line of the heap's previous user may land on the copy
	}
	const int ya = y0 & ~3, yb = std::min((y1 + 3) & ~3, (int)kDsBScreenH), h = yb - ya;
	GX_SetTexCopySrc(0, ya * s_hy, kDsBScreenW * s_hx, h * s_hy);
	gxCopyEfbToTex(s_blTex, kDsBScreenW * s_hx, h * s_hy, GX_TF_RGB565, false);
	GX_InitTexObj(&s_blTexObj, s_blTex, kDsBScreenW * s_hx, h * s_hy, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_blTexObj, GX_NEAR, GX_NEAR);
	Mtx m = { { 1.0f / kDsBScreenW, 0, 0, 0 }, { 0, 1.0f / h, 0, -(f32)ya / h }, { 0, 0, 1, 0 } };
	GX_LoadTexMtxImm(m, GX_TEXMTX8, GX_MTX2x4);
	return true;
}
static void gxDsBTevAlphaExact(int eva)
{
	GX_LoadTexObj(&s_blTexObj, GX_TEXMAP5);
	GX_SetNumTexGens(3);
	GX_SetTexCoordGen(GX_TEXCOORD2, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX8);
	s_dsbTexGens = 3;
	const s16 a = (s16)kExactA[eva] - 4, b = (s16)kExactB[eva] - 4;
	GX_SetTevColor(GX_TEVREG0, (GXColor){ 4, 4, 4, 255 });
	GX_SetTevColorS10(GX_TEVREG2, (GXColorS10){ a, a, a, b });
	const u8 kc = kExactC[eva], kk = kExactK[eva];
	GX_SetTevKColor(GX_KCOLOR1, (GXColor){ kc, kc, kc, 255 });
	GX_SetTevKColor(GX_KCOLOR2, (GXColor){ kk, kk, kk, 255 });
	GX_SetNumTevStages(kExactStages);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD2, GX_TEXMAP5, GX_COLORNULL);
	for (int st = GX_TEVSTAGE2; st < GX_TEVSTAGE0 + kExactStages; ++st)
		GX_SetTevOrder(st, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_1_8);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_C0, GX_CC_TEXC, GX_CC_KONST, GX_CC_C2);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_TEXA, GX_CA_ZERO, GX_CA_A0, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_1_8);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_C0, GX_CC_TEXC, GX_CC_KONST, GX_CC_A2);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKColorSel(GX_TEVSTAGE2, GX_TEV_KCSEL_K1);
	GX_SetTevColorIn(GX_TEVSTAGE2, GX_CC_C1, GX_CC_CPREV, GX_CC_KONST, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
	GX_SetTevColorIn(GX_TEVSTAGE3, GX_CC_C1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C1);
	GX_SetTevColorOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_4, GX_FALSE, GX_TEVPREV);
	GX_SetTevKColorSel(GX_TEVSTAGE4, GX_TEV_KCSEL_K2);
	GX_SetTevColorIn(GX_TEVSTAGE4, GX_CC_KONST, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE4, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, GX_TEVPREV);
	GX_SetTevKColorSel(GX_TEVSTAGE5, GX_TEV_KCSEL_1_4);
	GX_SetTevColorIn(GX_TEVSTAGE5, GX_CC_C0, GX_CC_C1, GX_CC_KONST, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE5, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	for (int st = GX_TEVSTAGE1; st < GX_TEVSTAGE0 + kExactStages; ++st) {
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	s_tevK = -2;   // stage 0 no longer holds either cached wiring
}
// The same for a sprite with EVA+EVB != 16 (GxFast): c0 and c1 as above (a = b = 0), then
//   S2, S3  T = c * EV / 2   scale 4: D = c (for EV >= 8) + B = c times C' = 32 * (EV & 7)
//   S4      T0 + T1, clamped: r = min(31, (c0*EVA + c1*EVB) >> 4) in the upper 5 bits
//   S5-S7   r, 8r, 8r + r * 56/256: the lower 3 bits as in a texel (within 1), for copies that round
// C' one less makes an odd EV's half round down. Exact in the integer formula unless EVA and EVB are both odd:
// then at most 3 % of the colour pairs are one 5-bit step off (checked for every EVA, EVB, c0, c1; the
// premultiplied form, gxDsBTevAlphaAB, is off for 38 %, by up to two steps).
enum { kABCopyStages = 8 };
static inline u8 gxDsBHalfEvK(int ev, bool down)
{
	const int c = ev >= 16 ? 256 : 32 * (ev & 7) - (down && (ev & 1) ? 1 : 0);
	return (u8)(c >= 128 ? c - 1 + (c == 128) : c);   // (the TEV adds bit 7 to it; 128 becomes 129, still exact)
}
static void gxDsBTevAlphaABCopy(int eva, int evb)
{
	GX_LoadTexObj(&s_blTexObj, GX_TEXMAP5);
	GX_SetNumTexGens(3);
	GX_SetTexCoordGen(GX_TEXCOORD2, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX8);
	s_dsbTexGens = 3;
	GX_SetTevColor(GX_TEVREG0, (GXColor){ 4, 4, 4, 255 });
	GX_SetTevColorS10(GX_TEVREG2, (GXColorS10){ -4, -4, -4, 0 });
	const u8 ka = gxDsBHalfEvK(eva, !(evb & 1)), kb = gxDsBHalfEvK(evb, true);
	GX_SetTevKColor(GX_KCOLOR1, (GXColor){ ka, ka, ka, 255 });
	GX_SetTevKColor(GX_KCOLOR2, (GXColor){ kb, kb, kb, 255 });
	GX_SetTevKColor(GX_KCOLOR3, (GXColor){ 56, 56, 56, 255 });
	GX_SetNumTevStages(kABCopyStages);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD2, GX_TEXMAP5, GX_COLORNULL);
	for (int st = GX_TEVSTAGE2; st < GX_TEVSTAGE0 + kABCopyStages; ++st)
		GX_SetTevOrder(st, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_1_8);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_C0, GX_CC_TEXC, GX_CC_KONST, GX_CC_C2);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_TEXA, GX_CA_ZERO, GX_CA_A0, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_1_8);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_C0, GX_CC_TEXC, GX_CC_KONST, GX_CC_C2);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKColorSel(GX_TEVSTAGE2, GX_TEV_KCSEL_K1);
	GX_SetTevColorIn(GX_TEVSTAGE2, GX_CC_ZERO, GX_CC_C1, GX_CC_KONST, eva >= 8 ? GX_CC_C1 : GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_4, GX_TRUE, GX_TEVREG1);
	GX_SetTevKColorSel(GX_TEVSTAGE3, GX_TEV_KCSEL_K2);
	GX_SetTevColorIn(GX_TEVSTAGE3, GX_CC_ZERO, GX_CC_CPREV, GX_CC_KONST, evb >= 8 ? GX_CC_CPREV : GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_4, GX_TRUE, GX_TEVPREV);
	GX_SetTevColorIn(GX_TEVSTAGE4, GX_CC_C1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE4, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
	GX_SetTevKColorSel(GX_TEVSTAGE5, GX_TEV_KCSEL_1_8);
	GX_SetTevColorIn(GX_TEVSTAGE5, GX_CC_C0, GX_CC_C1, GX_CC_KONST, GX_CC_C2);
	GX_SetTevColorOp(GX_TEVSTAGE5, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1);
	GX_SetTevColorIn(GX_TEVSTAGE6, GX_CC_C1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C1);
	GX_SetTevColorOp(GX_TEVSTAGE6, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_4, GX_TRUE, GX_TEVPREV);
	GX_SetTevKColorSel(GX_TEVSTAGE7, GX_TEV_KCSEL_K3);
	GX_SetTevColorIn(GX_TEVSTAGE7, GX_CC_ZERO, GX_CC_C1, GX_CC_KONST, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE7, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	for (int st = GX_TEVSTAGE1; st < GX_TEVSTAGE0 + kABCopyStages; ++st) {
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	s_tevK = -2;   // stage 0 no longer holds either cached wiring
}
static void gxDsBTevAlphaExactEnd()   // (of both)
{
	GX_SetNumTevStages(1);
	GX_SetNumTexGens(1);
	s_dsbTexGens = 1;
}

// The BG mosaic (GxFast, text BGs): pixel (x, y) shows the layer's texel for (x - x % h, y - y % v). An
// indirect texture sampled at the screen position holds (x % h, y % v), and its indirect stage takes them off
// stage 0's texture coordinate, whatever the draw's own TEV wiring is. IA4: a nibble v reads as 17 v, times
// 60/1024 = v within 1/16 texel.
static void *s_mosTex = nullptr;
static GXTexObj s_mosTexObj;
static int s_mosTexSize = -1;
static bool gxDsBMosaicOn()
{
	const u32 bytes = GX_GetTexBufferSize(kDsBScreenW, kDsBScreenH, GX_TF_IA4, GX_FALSE, 0);
	if (!s_mosTex) {
		s_mosTex = memalign(32, bytes);
		s_mosTexSize = -1;
		if (!s_mosTex) return false;
		GX_InitTexObj(&s_mosTexObj, s_mosTex, kDsBScreenW, kDsBScreenH, GX_TF_IA4, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_mosTexObj, GX_NEAR, GX_NEAR);
	}
	if (s_mosTexSize != s_mosSize) {
		gxFenceWait(s_fenceTok);   // an earlier frame's draws may still read it
		const int h = (s_mosSize & 15) + 1, v = (s_mosSize >> 4) + 1;
		u8 *d = (u8 *)s_mosTex;   // 8 x 4 tiles, alpha in the high nibble
		for (int by = 0; by < kDsBScreenH; by += 4)
			for (int bx = 0; bx < kDsBScreenW; bx += 8)
				for (int y = by; y < by + 4; ++y)
					for (int x = bx; x < bx + 8; ++x) *d++ = (u8)(((x % h) << 4) | (y % v));
		DCFlushRange(s_mosTex, bytes);
		GX_InvalidateTexAll();
		s_mosTexSize = s_mosSize;
	}
	return true;
}
static void gxDsBMosaicWire()
{
	static const Mtx kScreenToUv = { { 1.0f / kDsBScreenW, 0, 0, 0 }, { 0, 1.0f / kDsBScreenH, 0, 0 }, { 0, 0, 1, 0 } };
	GX_LoadTexMtxImm(const_cast<f32 (*)[4]>(kScreenToUv), GX_TEXMTX7, GX_MTX2x4);
	if (s_dsbTexGens < 2 && !s_dsbMaskOn) GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);   // (unused, but every generator up to 3 runs)
	if (s_dsbTexGens < 3) GX_SetTexCoordGen(GX_TEXCOORD2, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_SetTexCoordGen(GX_TEXCOORD3, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX7);
	GX_SetNumTexGens(4);
	GX_LoadTexObj(&s_mosTexObj, GX_TEXMAP6);
	GX_SetNumIndStages(1);
	GX_SetIndTexOrder(GX_INDTEXSTAGE0, GX_TEXCOORD3, GX_TEXMAP6);
	GX_SetIndTexCoordScale(GX_INDTEXSTAGE0, GX_ITS_1, GX_ITS_1);
	f32 m[2][3] = { { -60.0f / 1024.0f, 0.0f, 0.0f }, { 0.0f, -60.0f / 1024.0f, 0.0f } };   // (s from the alpha, t from the intensity)
	GX_SetIndTexMatrix(GX_ITM_0, m, 0);
	GX_SetTevIndirect(GX_TEVSTAGE0, GX_INDTEXSTAGE0, GX_ITF_8, GX_ITB_NONE, GX_ITM_0, GX_ITW_OFF, GX_ITW_OFF, GX_FALSE, GX_FALSE, GX_ITBA_OFF);
}
static void gxDsBMosaicOff()
{
	GX_SetTevDirect(GX_TEVSTAGE0);
	GX_SetNumIndStages(0);
	GX_SetNumTexGens((u8)(s_dsbMaskOn ? std::max(2, s_dsbTexGens) : s_dsbTexGens));
}

static void gxDsBDrawBgQuad(const GxDsBBgPlaneCache &pcc, const GxDsBBandRegs &r, int bg, int y0, int y1)
{
	GxDsBBgPlaneCache &pc = const_cast<GxDsBBgPlaneCache &>(pcc);
	if (!pc.valid) return;
	f32 s0 = (f32)r.hofs[bg] / pc.wpx;
	f32 s1 = s0 + (f32)kDsBScreenW / pc.wpx;
	f32 t0 = (f32)(r.vofs[bg] + y0) / pc.hpx;
	f32 t1 = (f32)(r.vofs[bg] + y1) / pc.hpx;
	const bool mos = ((r.mos >> bg) & 1) && gxDsBMosaicOn();
	if (mos) gxDsBMosaicWire();
	gxDsBDrawQuad(&pc.texObj, 0, (f32)y0, (f32)kDsBScreenW, (f32)y1, s0, t0, s1, t1);
	if (mos) gxDsBMosaicOff();
}

// Affine BG band draw. Band [y0,y1) starts at reference point (X0,Y0) -- the
// CPU's running latch value at line y0, recorded per band by Stage 0 -- and
// GPU.cpp's per-pixel/per-line walk is
//   U(i, r) = X0 + i*PA + r*PB     V(i, r) = Y0 + i*PC + r*PD   (8.8 fixed)
// with i the screen column and r the line offset within the band; texel =
// (floor(U/256), floor(V/256)), wrapped by `& (size-1)` if BGxCNT's overflow
// bit is set, skipped (transparent) otherwise. The 4 band corners are (i,r) =
// (0,0) (256,0) (256,H) (0,H). A band is drawn as one such quad per affine
// sub-run (s_affBreak: a mid-band reference-point / matrix rewrite), each
// starting from that sub-run's first-line latch (s_affLine).
static void gxDsBDrawAffineSubQuad(GxDsBBgPlaneCache &pc, int bg, int y0, int y1);
static void gxDsBDrawAffineBgQuad(const GxDsBBgPlaneCache &pcc, const GxDsBBandRegs &r, int bg, int y0, int y1)
{
	GxDsBBgPlaneCache &pc = const_cast<GxDsBBgPlaneCache &>(pcc);
	if (!pc.valid) return;
	(void)r;   // == s_affLine[y0] (the band's first-line snapshot)
	const int w = bg - 2;
	for (int s0 = y0, s1; s0 < y1; s0 = s1) {
#ifdef DSB_MUTATE_AFFSUB   // mutation: one quad per band (aff_c6 / afa_c6 must then differ)
		s1 = y1;
#else
		for (s1 = s0 + 1; s1 < y1 && !((s_affBreak[s1] >> w) & 1); ++s1) {}
#endif
		gxDsBDrawAffineSubQuad(pc, bg, s0, s1);
	}
}

static void gxDsBDrawAffineSubQuad(GxDsBBgPlaneCache &pc, int bg, int y0, int y1)
{
	const int w = bg - 2;
	const GxDsBAffLine &al = s_affLine[y0];
	// ROTOCOORD's Integer field is 20 bits above 8 fraction bits (a 28-bit
	// signed fixed-point value); the top 4 bits are ignored by GPU.cpp.
	s32 X0 = (s32)((u32)al.x[w] << 4) >> 4;
	s32 Y0 = (s32)((u32)al.y[w] << 4) >> 4;
	const s32 pa = al.pa[w], pb = al.pb[w], pcm = al.pc[w], pd = al.pd[w];
	if (pc.cfgWrap) {
		// Wrapping: only the position modulo the map size matters, and the
		// wrapped value keeps the float UVs small (GX_REPEAT with a huge
		// coordinate would burn precision). Exact, since the CPU masks the
		// integer part after summing and adding a multiple of the size to the
		// integer part changes nothing.
		X0 = (X0 & 0xFF) | ((((X0 >> 8) & (pc.wpx - 1))) << 8);
		Y0 = (Y0 & 0xFF) | ((((Y0 >> 8) & (pc.hpx - 1))) << 8);
	}
	const s32 W = kDsBScreenW, H = y1 - y0;
	const f32 off = (pc.cfgWrap || pc.cfgBorderless) ? 0.0f : 1.0f; // border texel offset
	const f32 nW = (f32)pc.bufW, nH = (f32)pc.bufH;

	f32 u[4], v[4];
	const s32 ci[4] = { 0, W, W, 0 }, ri[4] = { 0, 0, H, H };
	for (int k = 0; k < 4; ++k) {
		u[k] = (gxDsBAffineCorner(X0 + ci[k] * pa + ri[k] * pb, pa, pb) + off) / nW;
		v[k] = (gxDsBAffineCorner(Y0 + ci[k] * pcm + ri[k] * pd, pcm, pd) + off) / nH;
	}
	if (pc.cfgWrap) {
		// Task 25 (root cause of lz_c10/lz_c17 GX != CPU): the host GPU samples NEGATIVE texture
		// coordinates inexactly under GX_NEAR + GX_REPEAT (measured on Dolphin: with V in
		// [-0.16, 1.4) a sparse set of pixels sitting 2/256 texel below a texel edge picked the
		// next texel; the same UVs shifted by +1 were byte-exact). With wrapping, adding whole
		// texture periods is exact, so lift every corner to >= 0 (interpolation is linear, so the
		// corners bound the whole quad).
		f32 mu = u[0], mv = v[0];
		for (int k = 1; k < 4; ++k) { if (u[k] < mu) mu = u[k]; if (v[k] < mv) mv = v[k]; }
		const f32 su = mu < 0.0f ? ceilf(-mu) : 0.0f, sv = mv < 0.0f ? ceilf(-mv) : 0.0f;
		for (int k = 0; k < 4; ++k) { u[k] += su; v[k] += sv; }
	}
	gxDsBDrawQuadFree(&pc.texObj, 0, (f32)y0, (f32)kDsBScreenW, (f32)y1,
	                  u[0], v[0], u[1], v[1], u[2], v[2], u[3], v[3]);
}

// One affine sprite. Box-relative pixel (col,row) samples texel
//   U = texW/2 + ((col-cx)*PA + (row-cy)*PB)/256 ,  V likewise with PC/PD,
// cx/cy = half the on-screen box -- GPU.cpp's realX/realY start value plus its
// per-pixel `+= dx/dy` (a double-size sprite's box is 2x the texture, which is
// why the centre is the BOX centre while the origin offset is the TEXTURE
// half-size). Texel coordinates are +1 for the baked transparent border.
static void gxDsBDrawAffineObj(const GxDsBObjDraw &d, const GxDsBObjTexSlot &slot)
{
	const s32 cx = d.boxW >> 1, cy = d.boxH >> 1;
	const s32 pa = d.pa, pb = d.pb, pcm = d.pc, pd = d.pd;
	const s32 baseU = (s32)d.w * 128, baseV = (s32)d.h * 128;
	const s32 ci[4] = { 0, d.boxW, d.boxW, 0 }, ri[4] = { 0, 0, d.boxH, d.boxH };
	f32 u[4], v[4];
	for (int k = 0; k < 4; ++k) {
		s32 dc = ci[k] - cx, dr = ri[k] - cy;
		u[k] = (gxDsBAffineCorner(baseU + dc * pa + dr * pb, pa, pb) + 1.0f) / (f32)slot.bufW;
		v[k] = (gxDsBAffineCorner(baseV + dc * pcm + dr * pd, pcm, pd) + 1.0f) / (f32)slot.bufH;
	}
	gxDsBDrawQuadFree(const_cast<GXTexObj *>(&slot.texObj), (f32)d.x, (f32)d.y,
	                  (f32)(d.x + d.boxW), (f32)(d.y + d.boxH),
	                  u[0], v[0], u[1], v[1], u[2], v[2], u[3], v[3]);
}

// One layer (a BG plane) of one band, drawn only into the window rectangles
// whose region enables it, with that region's colour effect applied.
#if GXDS_CORE == 0
// Forward declarations: task 13d's two-pass mask-and-discard draw (defined below,
// after gxDsBDrawObjLayer -- it needs that function, and the BG/OBJ quad helpers
// above, to replay the under-stack) is called from inside gxDsBDrawBgLayer.
static void gxDsBBuildUnder3DMask(int b, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int cfgIdx, int y0, int y1);
static void gxDsA3dDrawBandTwoPass(const GxDsA3dTex &tB, int hofs, int y0, int y1);
#endif

static void gxDsBBuildBlendUnderMask(int b, int bg, int myPrio, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int y0, int y1);

// Item 44: the draws one run needs. A cfg-0 run of a band with the OBJ window split is drawn
// twice, as cfg 0 outside the mask (mv 2) and as cfg 3 inside it (mv 1); otherwise once, as
// its own cfg, unmasked (mv 0). Returns the count.
static inline int gxDsBObjWinSplit(const GxDsBBandPlan &p, const GxDsBRun &ru, u8 cv[2], u8 mv[2])
{
	if (!p.objWin || ru.cfg != 0) { cv[0] = ru.cfg; mv[0] = 0; return 1; }
	cv[0] = 0; mv[0] = 2; cv[1] = 3; mv[1] = 1;
	return 2;
}

// `sunk`: draw only the regions where the plan sinks this BG to just above the backdrop (sinkBg),
// else only the others.
static void gxDsBDrawBgLayer(int b, int bg, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int y0, int y1, bool sunk = false)
{
	if (!sunk && (((p.maskBg[0] | p.maskBg[1] | p.maskBg[2] | p.maskBg[3]) >> bg) & 1)) {
		gxDsBBuildBlendUnderMask(b, bg, r.bgPrio[bg], r, p, y0, y1);
		gxDsBViewport();
	}
	bool copied = false;   // s_blTex holds this band's stack beneath this layer
	for (int si = 0; si < p.nslab; ++si) {
		const GxDsBSlab &sl = p.slab[si];
		for (int ri = 0; ri < sl.nrun; ++ri) {
			const GxDsBRun &ru = sl.run[ri];
			u8 cv[2], mv[2];
			int key[2];
			const int nv = gxDsBObjWinSplit(p, ru, cv, mv);
			for (int v = 0; v < nv; ++v) {
				const GxDsBCfg &cf = p.cfg[cv[v]];
				key[v] = -1;
				if (!((cf.mask >> bg) & 1)) continue;
				if ((((p.sinkBg[cv[v]] >> bg) & 1) != 0) != sunk) continue;
				bool fade, want;
				gxDsBResolveFx(p, cf, bg, false, fade, want);
				key[v] = (bg == 0 && r.bg3d) ? (((p.fade3dCfg >> cv[v]) & 1) | (((p.mask3dCfg >> cv[v]) & 1) << 1))
				                             : ((fade ? 1 : 0) | ((want && ((p.blendLive[cv[v]] >> bg) & 1)) ? 2 : 0));
			}
			const int nd = (nv == 2 && key[0] >= 0 && key[0] == key[1]) ? 1 : nv;   // same draw on both sides: unmasked
			if (nd == 1) mv[0] = 0;
			for (int v = 0; v < nd; ++v) {
				if (key[v] < 0) continue;
				const int c = cv[v], mm = mv[v];
				const GxDsBCfg &cf = p.cfg[c];
				bool fade, want;
				gxDsBResolveFx(p, cf, bg, false, fade, want);
#if GXDS_CORE == 0
				if (bg == 0 && r.bg3d) {   // task 13: the 3D layer (never alpha-blended by BLDCNT)
					if ((p.mask3dCfg >> c) & 1) {   // task 13d: mixed under -> two-pass draw
						// Task 13d-bg13only (2026-09-22) bisection points, inert unless defined,
						// left in place for whoever picks this back up (Task
						// 13d-bg13only): DSA_MASK3D_BISECT_SKIP skips
						// gxDsBBuildUnder3DMask()+gxDsA3dDrawBandTwoPass() entirely (proved bad=0 on
						// a3_c25); DSA_MASK3D_BISECT_SKIP_DRAW keeps the mask build but skips the
						// two-pass draw call (also bad=0 -- mask build is NOT the corruptor);
						// DSA_MASK3D_BISECT_NOPASSA/NOPASSB (in gxDsA3dDrawTwoPassQuad below) isolate
						// pass A as the actual corruptor (pass A alone reproduces the FULL bad=57/60,
						// pass B alone is bad=0); DSA_MASK3D_BISECT_PASSA_NOCOLOR/_NOALPHA (also below)
						// found GX_SetColorUpdate(GX_FALSE) around pass A's own draw call alone makes
						// a3_c25 bad=0 again, even though the real alpha data feeding that draw is
						// independently proven all-zero (scandbg/alphatexdbg stats) -- i.e. pass A's
						// GX_BM_BLEND draw is NOT behaving as the mathematical no-op its own alpha=0
						// implies. None of these are defined by default, so the shipped (gated-off)
						// behaviour is unchanged.
#ifndef DSA_MASK3D_BISECT_SKIP
						if (s_3dMaskBand != b || s_3dMaskCfg != c) {
#ifdef DSA_RASTERSKIP_STATS
							++g_gxDs3dAlphaStats.mkN[gxDs3dGeomFrameNeedsAlpha()];
#endif
							gxDsBBuildUnder3DMask(b, r, p, c, y0, y1);
							s_3dMaskBand = b; s_3dMaskCfg = c;
							gxDsBViewport();
						}
#ifndef DSA_MASK3D_BISECT_SKIP_DRAW
						const bool fxB = (p.fade3dCfg >> c) & 1;
						const GxDsA3dTex &tB = s_3dTexMode ? (fxB ? s_3dGxFx : s_3dGx) : fxB ? s_3dFx : s_3d;
						if (tB.valid) {
#ifdef DSA_RASTERSKIP_STATS
							++g_gxDs3dAlphaStats.tpN[gxDs3dGeomFrameNeedsAlpha()];
#endif
							gxDsBScissor(ru.x0, sl.y0, ru.x1 - ru.x0, sl.y1 - sl.y0);
							gxDsA3dDrawBandTwoPass(tB, (int)r.hofs[0] & 0x1FF, y0, y1);
						}
#endif
#endif
						continue;
					}
					const bool fx3 = (p.fade3dCfg >> c) & 1;
					const GxDsA3dTex &t3 = s_3dTexMode ? (fx3 ? s_3dGxFx : s_3dGx) : fx3 ? s_3dFx : s_3d;
					if (!t3.valid) continue;
					gxDsBTevReplace();
					gxDsBScissor(ru.x0, sl.y0, ru.x1 - ru.x0, sl.y1 - sl.y0);
					if (mm) gxDsBObjWinMaskOn(mm, 1);
					gxDsA3dDrawBand(t3, (int)r.hofs[0] & 0x1FF, y0, y1);
					if (mm) gxDsBObjWinMaskOff(1);
					continue;
				}
#endif
				const bool alpha = want && ((p.blendLive[c] >> bg) & 1);
				const GxDsBBgPlaneCache &pc = fade ? s_bgPlaneFx[bg] : s_bgPlane[bg];
				if (!pc.valid) continue;
				const bool ab = alpha && gxDsBAlphaNeedsAB(p);
				const bool ex = alpha && !ab && gxDsBAlphaExact(p, c, bg, p.eva) && (copied || (copied = gxDsBCopyBeneath(y0, y1)));
				const int ns = ab ? 2 : ex ? (int)kExactStages : 1;
				if (pc.ci) gxDsBBindTlut(const_cast<GXTlutObj *>(&pc.tlutObj), gxDsBBgSlotFor(bg));
				gxDsBScissor(ru.x0, sl.y0, ru.x1 - ru.x0, sl.y1 - sl.y0);
				if (alpha && ((p.maskBg[c] >> bg) & 1)) {
					// maskBg (never with the OBJ window split, mm == 0): plain where the pixel beneath is
					// not a 2nd target, then blended where it is.
					gxDsBTevReplace();
					gxDsBObjWinMaskOn(2, 1, &s_buMask);
					if (r.bgType[bg] == (u8)BGType_Text) gxDsBDrawBgQuad(pc, r, bg, y0, y1);
					else gxDsBDrawAffineBgQuad(pc, r, bg, y0, y1);
					gxDsBObjWinMaskOff(1);
#ifndef DSB_MUTATE_BUMASK   // mutation: no blended pass, plain only where the mask is clear (fx_c6 / fxa_c6 must then differ)
					if (ab) gxDsBTevAlphaAB(p.eva, p.evb);
					else if (ex) gxDsBTevAlphaExact(p.eva); else gxDsBTevAlpha(gxDsBAlphaK(p.eva));
					gxDsBObjWinMaskOn(1, ns, &s_buMask);
					if (r.bgType[bg] == (u8)BGType_Text) gxDsBDrawBgQuad(pc, r, bg, y0, y1);
					else gxDsBDrawAffineBgQuad(pc, r, bg, y0, y1);
					gxDsBObjWinMaskOff(ns);
					if (ab) gxDsBTevAlphaABEnd();
					if (ex) gxDsBTevAlphaExactEnd();
#endif
					continue;
				}
				if (ab) gxDsBTevAlphaAB(p.eva, p.evb);
				else if (ex) gxDsBTevAlphaExact(p.eva);
				else if (alpha) gxDsBTevAlpha(gxDsBAlphaK(p.eva)); else gxDsBTevReplace();
				if (mm) gxDsBObjWinMaskOn(mm, ns);
				if (r.bgType[bg] == (u8)BGType_Text) gxDsBDrawBgQuad(pc, r, bg, y0, y1);
				else gxDsBDrawAffineBgQuad(pc, r, bg, y0, y1);
				if (mm) gxDsBObjWinMaskOff(ns);
				if (ab) gxDsBTevAlphaABEnd();
				if (ex) gxDsBTevAlphaExactEnd();
			}
		}
	}
}

// Task winfade: GPU.cpp's windowed backdrop (___setFinalColorBck<..., WINDOW>) is faded where
// the line's stale `blend1` (s_bdB1) and the window region's effect bit are both set. Drawn over
// the band's plain backdrop quad, per run and per span of lines with blend1 set. Leaves the
// scissor wherever the last quad put it (the caller restores the band's).
static void gxDsBDrawBackdropWinFade(int b, const GxDsBBandPlan &p)
{
	for (int si = 0; si < p.nslab; ++si) {
		const GxDsBSlab &sl = p.slab[si];
		for (int y = sl.y0; y < sl.y1; ) {
			if (!s_bdB1[y]) { ++y; continue; }
			int ye = y + 1;
			while (ye < sl.y1 && s_bdB1[ye]) ++ye;
			for (int ri = 0; ri < sl.nrun; ++ri) {
				const GxDsBRun &ru = sl.run[ri];
				if (!p.cfg[ru.cfg].effect) continue;
				gxDsBScissor(ru.x0, y, ru.x1 - ru.x0, ye - y);
				gxDsBDrawQuad(&s_backdropFxTexObj[b], 0, (f32)y, (f32)kDsBScreenW, (f32)ye, 0, 0, 1, 1);
			}
			y = ye;
		}
	}
}

// One sprite's quad with whatever TEV wiring and scissor are set.
static void gxDsBDrawObjPlain(const GxDsBObjDraw &d, const GxDsBObjTexSlot &slot)
{
	if (d.affine) { gxDsBDrawAffineObj(d, slot); return; }
	f32 s0 = d.hflip ? 1.0f : 0.0f, s1 = d.hflip ? 0.0f : 1.0f;
	f32 t0 = d.vflip ? 1.0f : 0.0f, t1 = d.vflip ? 0.0f : 1.0f;
	gxDsBObjUv(slot, d, s0, t0, s1, t1);
	gxDsBDrawQuad(const_cast<GXTexObj *>(&slot.texObj), (f32)d.x, (f32)d.y,
	              (f32)(d.x + d.w), (f32)(d.y + d.h), s0, t0, s1, t1);
}

static bool s_blObjCopied;   // gxDsBDrawObjLayer's copy is still good: no BG drawn since (the band loop clears it)

// Does a blended sprite follow at tier `prio`, or at a nearer one with no BG between?
static bool gxDsBObjCopyTier(int prio, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int y0, int y1)
{
	for (int q = prio; q >= 0; --q) {
		if (q != prio && gxDsBObjBgBetween(r, q, prio)) return false;
		bool live = false;
		for (int c = 0; c < 4; ++c) live |= ((p.cfgUsed >> c) & 1) && ((p.blendLive[c] >> (4 + q)) & 1);
		if (!live) continue;
		for (int i = 0; i < s_objDrawCount; ++i) {
			const GxDsBObjDraw &d = s_objDraws[i];
			if (d.priority == q && d.y < y1 && d.y + d.boxH > y0 && gxDsBObjBlends(d, p) &&
			    (d.bmp || !gxDsBAlphaNeedsAB(p) || !gxDsBOldObjBlend())) return true;
		}
	}
	return false;
}

static void gxDsBDrawObjLayer(int b, int prio, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int y0, int y1)
{
	// GPU.cpp resolves per-pixel sprite ownership by walking OAM from index
	// 127 down to 0 with a `prio <= prioTab[x]` test, so within one priority
	// tier the LOWER OAM index wins. Painter's algorithm reproduces that by
	// drawing high index first and letting low index overwrite.
	// s_blTex holds this band's stack beneath this tier's sprites, and beneath the earlier ones' where no
	// BG lies between (gxDsBTevAlphaExact): copied before the first of them that a blended one may cover.
	bool &copied = s_blObjCopied;
	if (((p.maskObj[0] | p.maskObj[1] | p.maskObj[2] | p.maskObj[3]) >> prio) & 1) {
		gxDsBBuildBlendUnderMask(b, -1, prio, r, p, y0, y1);
		gxDsBViewport();
	}
	if (!copied && gxDsBObjCopyTier(prio, r, p, y0, y1)) copied = gxDsBCopyBeneath(y0, y1);
	for (int i = s_objDrawCount - 1; i >= 0; --i) {
		const GxDsBObjDraw &d = s_objDraws[i];
		if (d.priority != prio) continue;
		if (d.y >= y1 || d.y + d.boxH <= y0) continue;
		for (int si = 0; si < p.nslab; ++si) {
			const GxDsBSlab &sl = p.slab[si];
			if (d.y >= sl.y1 || d.y + d.boxH <= sl.y0) continue;
			for (int ri = 0; ri < sl.nrun; ++ri) {
				const GxDsBRun &ru = sl.run[ri];
				if (d.x >= ru.x1 || d.x + d.boxW <= ru.x0) continue;
				u8 cv[2], mv[2];
				int key[2];
				const int nv = gxDsBObjWinSplit(p, ru, cv, mv);
				for (int v = 0; v < nv; ++v) {
					const GxDsBCfg &cf = p.cfg[cv[v]];
					key[v] = -1;
					if (!((cf.mask >> 4) & 1)) continue;
					bool fade, want;
					gxDsBResolveFx(p, cf, 4, d.semi, fade, want);
					if (d.bmp) want = d.palIndex < 15;   // item 44: its own alpha only (gxDsBObjBlends)
					key[v] = (fade ? 1 : 0) | ((want && ((p.blendLive[cv[v]] >> (4 + prio)) & 1)) ? 2 : 0);
				}
				const int nd = (nv == 2 && key[0] >= 0 && key[0] == key[1]) ? 1 : nv;   // same draw on both sides: unmasked
				if (nd == 1) mv[0] = 0;
				for (int v = 0; v < nd; ++v) {
					if (key[v] < 0) continue;
					const bool fade = (key[v] & 1) != 0, alpha = (key[v] & 2) != 0;
					const int mm = mv[v];
					const GxDsBObjTexSlot &slot = fade ? s_objTexFx[d.oamIndex] : s_objTex[d.oamIndex];
					if (!slot.valid) continue;
					// Item 44: a bitmap sprite blends with EVA = alpha + 1, EVB = 15 - alpha (sum 16).
#ifdef DSB_MUTATE_OBJBMPALPHA
					const int eva = p.eva;   // mutation: BLDALPHA's EVA instead (lz_c33 must then differ)
#else
					const int eva = d.bmp ? d.palIndex + 1 : p.eva;
#endif
					const bool ab = alpha && !d.bmp && gxDsBAlphaNeedsAB(p);
					const bool ex = alpha && (ab ? !gxDsBOldObjBlend() : gxDsBAlphaExact(p, cv[v], 4 + prio, eva)) && (copied || (copied = gxDsBCopyBeneath(y0, y1)));
					const int ns = ex ? (int)(ab ? kABCopyStages : kExactStages) : ab ? 2 : 1;
					const auto draw = [&]() { gxDsBDrawObjPlain(d, slot); };
					if (slot.ci) gxDsBBindTlut(const_cast<GXTlutObj *>(&slot.tlutObj), gxDsBObjSlotFor());
					gxDsBScissor(ru.x0, sl.y0, ru.x1 - ru.x0, sl.y1 - sl.y0);
					const bool um = alpha && ((p.maskObj[cv[v]] >> prio) & 1);   // (never with the OBJ window split)
					const bool hide = (p.hideObj >> prio) & 1;                   // (never with either)
					if (um) {   // plain where the pixel beneath is not a 2nd target, then blended where it is
						gxDsBTevReplace();
						gxDsBObjWinMaskOn(2, 1, &s_buMask);
						draw();
						gxDsBObjWinMaskOff(1);
					}
					if (ab && ex) gxDsBTevAlphaABCopy(p.eva, p.evb);
					else if (ab) gxDsBTevAlphaAB(p.eva, p.evb);   // (no memory for the copy)
					else if (ex) gxDsBTevAlphaExact(eva);
					else if (alpha) gxDsBTevAlpha(gxDsBAlphaK(eva)); else gxDsBTevReplace();
					if (um) gxDsBObjWinMaskOn(1, ns, &s_buMask);
					if (hide) gxDsBObjWinMaskOn(2, ns, &s_hideMask);
					if (mm) gxDsBObjWinMaskOn(mm, ns);
					draw();
					if (um || hide) gxDsBObjWinMaskOff(ns);
					if (mm) gxDsBObjWinMaskOff(ns);
					if (ab && !ex) gxDsBTevAlphaABEnd();
					if (ex) gxDsBTevAlphaExactEnd();
				}
			}
		}
	}
}

// ---------------------------------------------------------------------
// Per-pixel "the layer beneath is a 2nd target" masks: task 13d's two-pass
// mask-and-discard draw for BG0's 3D slot when the 2nd-target set beneath it
// is a per-pixel mix (or a pure 2nd-target set with a genuinely translucent 3D
// texel) -- see the bg==0+r.bg3d branch of gxDsBPlanBand above for the rule
// this reproduces and why a single draw mode can't do it -- and the same mask
// for a 2D BG or sprite alpha-blending over a mixed set (maskBg, both engines).
// ---------------------------------------------------------------------

// Paints a layer's real shape (holes and all) into the mask scratch corner as
// a flat colour saying whether it is a 2nd target: colour = C0 (255 if t2, else
// 0), alpha = 255 where a texel is present (GX_TEV_COMP_A8_GT, as in
// gxDsBTevAlpha), 0 in holes, so the global SRCALPHA blend overwrites on a
// texel and leaves the lower layer's flag in a hole. The flag lives in colour
// because the EFB (RGB565_Z16 / RGB8_Z24) has no alpha channel; the mask is
// copied out with GX_CTF_R8 (see gx_mask.h). Leaves s_tevK = -2 so the next
// gxDsBTevReplace()/gxDsBTevAlpha() fully reprograms stage0.
static void gxDsBTevMaskConst(bool t2)
{
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C0);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_TEXA, GX_CA_ZERO, GX_CA_A0, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	const u8 v = t2 ? 255 : 0;
	GX_SetTevColor(GX_TEVREG0, (GXColor){ v, v, v, 255 });
	s_tevK = -2;   // neither TevReplace's (-1) nor a TevAlpha k: force a resync next use
}

// Replays exactly the layers gxDsBPlanBand's `under` walk enumerates as lying
// beneath BG0's 3D slot in window-region `cfgIdx` of this band (backdrop, then
// priority 3..0 -- BG3..BG0 then that tier's OBJ -- stopping just before BG0's
// own priority tier's BG0/OBJ, the same stop point `under` is read at), but
// into the mask scratch corner with each layer's real shape (its true holes)
// painted a flat 2nd-target-or-not colour instead of its real colour. Always
// the *plain* (non-fade) texture cache: only presence/absence and the t2 bit
// matter here, and using the already-baked plain cache avoids depending on the
// fade variant being baked too (it may not be, if nothing else in the band
// needs it).
static void gxDsBDrawBgLayerForMask(int bg, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int cfgIdx, int y0, int y1)
{
	const GxDsBCfg &cf = p.cfg[cfgIdx];
	if (!((cf.mask >> bg) & 1)) return;
	const GxDsBBgPlaneCache &pc = s_bgPlane[bg];
#if GXDS_CORE == 0
	// The 3D layer (beneath a sprite or BG, s_buMask): GPU.cpp notes BG0 for every texel it draws, translucent or not.
	const bool is3d = bg == 0 && r.bg3d;
	const GxDsA3dTex &t3 = s_3dTexMode ? s_3dGx : s_3d;
#else
	const bool is3d = false;
#endif
	if (!is3d && !pc.valid) return;
#if GXDS_CORE == 0
	if (is3d && !t3.valid) return;
#endif
	gxDsBTevMaskConst((bool)((p.t2 >> bg) & 1));
	if (!is3d && pc.ci) gxDsBBindTlut(const_cast<GXTlutObj *>(&pc.tlutObj), gxDsBBgSlotFor(bg));
	for (int si = 0; si < p.nslab; ++si) {
		const GxDsBSlab &sl = p.slab[si];
		if (sl.y1 <= y0 || sl.y0 >= y1) continue;
		for (int ri = 0; ri < sl.nrun; ++ri) {
			const GxDsBRun &ru = sl.run[ri];
			if (ru.cfg != cfgIdx) continue;
			if (!gxDsBMaskScissor(ru.x0, sl.y0, ru.x1 - ru.x0, sl.y1 - sl.y0)) continue;
#if GXDS_CORE == 0
			if (is3d) { gxDsA3dDrawBand(t3, (int)r.hofs[0] & 0x1FF, y0, y1); continue; }
#endif
			if (r.bgType[bg] == (u8)BGType_Text) gxDsBDrawBgQuad(pc, r, bg, y0, y1);
			else gxDsBDrawAffineBgQuad(pc, r, bg, y0, y1);
		}
	}
}

static void gxDsBDrawObjLayerForMask(int prio, const GxDsBBandPlan &p, int cfgIdx, int y0, int y1)
{
	const GxDsBCfg &cf = p.cfg[cfgIdx];
	if (!((cf.mask >> 4) & 1)) return;
	for (int i = s_objDrawCount - 1; i >= 0; --i) {
		const GxDsBObjDraw &d = s_objDraws[i];
		if (d.priority != prio) continue;
		if (d.y >= y1 || d.y + d.boxH <= y0) continue;
		bool inCfg = false;
		for (int si = 0; si < p.nslab && !inCfg; ++si) {
			const GxDsBSlab &sl = p.slab[si];
			if (d.y >= sl.y1 || d.y + d.boxH <= sl.y0) continue;
			for (int ri = 0; ri < sl.nrun; ++ri) {
				const GxDsBRun &ru = sl.run[ri];
				if (ru.cfg != cfgIdx) continue;
				if (d.x >= ru.x1 || d.x + d.boxW <= ru.x0) continue;
				inCfg = true; break;
			}
		}
		if (!inCfg) continue;
		const GxDsBObjTexSlot &slot = s_objTex[d.oamIndex];
		if (!slot.valid) continue;
		gxDsBTevMaskConst((bool)((p.t2 >> 4) & 1));
		const bool hide = (p.hideObj >> prio) & 1;
		if (hide) gxDsBObjWinMaskOn(2, 1, &s_hideMask);
		if (slot.ci) gxDsBBindTlut(const_cast<GXTlutObj *>(&slot.tlutObj), gxDsBObjSlotFor());
		for (int si = 0; si < p.nslab; ++si) {
			const GxDsBSlab &sl = p.slab[si];
			if (d.y >= sl.y1 || d.y + d.boxH <= sl.y0) continue;
			for (int ri = 0; ri < sl.nrun; ++ri) {
				const GxDsBRun &ru = sl.run[ri];
				if (ru.cfg != cfgIdx) continue;
				if (d.x >= ru.x1 || d.x + d.boxW <= ru.x0) continue;
				if (!gxDsBMaskScissor(ru.x0, sl.y0, ru.x1 - ru.x0, sl.y1 - sl.y0)) continue;
				gxDsBDrawObjPlain(d, slot);
			}
		}
		if (hide) gxDsBObjWinMaskOff(1);
	}
}

// Builds s_hideMask for band `b` (hideObj): 255 where a blended sprite nearer than the hidden tier has a texel. GPU.cpp
// picks one sprite per pixel before anything is drawn, whatever BGs lie between them. Viewport and scissor as above.
static void gxDsBBuildObjHideMask(int b, const GxDsBBandPlan &p, int y0, int y1)
{
	if (!s_hideMaskInit) {
		s_hideMaskInit = gxMaskTarget_Init(&s_hideMask, kDsBScreenW, kDsBScreenH, GX_CTF_R8);
		if (!s_hideMaskInit) return;
	}
	const int tier = __builtin_ctz(p.hideObj);
	gxDsBMaskPass(&s_hideMask, y0, y1, [&]() {
	gxDsBMaskScissor(0, y0, kDsBScreenW, y1 - y0);
	gxDsBTevMaskConst(false);
	gxDsBDrawQuad(&s_backdropTexObj[b], 0, (f32)y0, (f32)kDsBScreenW, (f32)y1, 0, 0, 1, 1);
	gxDsBTevMaskConst(true);
	for (int i = 0; i < s_objDrawCount; ++i) {
		const GxDsBObjDraw &d = s_objDraws[i];
		const GxDsBObjTexSlot &slot = s_objTex[d.oamIndex];
		if (d.priority >= tier || d.y >= y1 || d.y + d.boxH <= y0 || !slot.valid || !gxDsBObjBlends(d, p)) continue;
		if (slot.ci) gxDsBBindTlut(const_cast<GXTlutObj *>(&slot.tlutObj), gxDsBObjSlotFor());
		gxDsBDrawObjPlain(d, slot);
	}
	});
	s_tevK = -2;   // gxDsBTevMaskConst() left stage 0 in its own wiring
}

// Builds (into s_buMask) the per-pixel "the topmost layer beneath BG `bg` is a 2nd target" mask
// for band `b`, in every window region where the plan blends `bg` through it (maskBg): the
// backdrop, then priority 3 up to bg's own tier (BGs and that tier's OBJ), and in bg's tier only
// the BGs drawn before it (BG3..bg+1) -- exactly the layers gxDsBPlanBand's `under` held when it
// reached `bg`. bg < 0: beneath the sprites of tier myPrio (maskObj), i.e. every BG up to that tier and
// no sprite. No sunk BG among them (the plan bails it). Leaves the viewport
// and scissor on the scratch corner; the caller restores them.
static void gxDsBBuildBlendUnderMask(int b, int bg, int myPrio, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int y0, int y1)
{
	if (!s_buMaskInit) {
		s_buMaskInit = gxMaskTarget_Init(&s_buMask, kDsBScreenW, kDsBScreenH, GX_CTF_R8);
		if (!s_buMaskInit) return;
	}
	gxDsBMaskPass(&s_buMask, y0, y1, [&]() {
	gxDsBTevMaskConst((bool)((p.t2 >> 5) & 1));
	gxDsBMaskScissor(0, y0, kDsBScreenW, y1 - y0);
	gxDsBDrawQuad(&s_backdropTexObj[b], 0, (f32)y0, (f32)kDsBScreenW, (f32)y1, 0, 0, 1, 1);
	for (int c = 0; c < 4; ++c) {
		if (!(((bg < 0 ? p.maskObj[c] >> myPrio : p.maskBg[c] >> bg)) & 1)) continue;
		for (int prio = 3; prio >= myPrio; --prio) {
			for (int k = 3; k >= 0; --k) {
				if (prio == myPrio && k == bg) break;
				if (!((r.bgEnable >> k) & 1) || r.bgPrio[k] != prio) continue;
				gxDsBDrawBgLayerForMask(k, r, p, c, y0, y1);
			}
			if (prio != myPrio && r.objEnable && bg >= 0)
				gxDsBDrawObjLayerForMask(prio, p, c, y0, y1);
		}
	}
	});
	s_tevK = -2;   // gxDsBTevMaskConst() left stage 0 in its own wiring
}

#if GXDS_CORE == 0
// Builds (into s_3dMask) the per-pixel "was the EFB pixel beneath BG0's 3D
// slot produced by a BLDCNT 2nd-target layer" mask for band `b`'s window-region
// `cfgIdx`, by replaying that under-stack into the scratch EFB corner with the
// gx_mask.h primitive. Leaves viewport/scissor pointed at the scratch corner;
// callers restore both before drawing anything else (gxMaskEnd() only undoes
// the copy-src wiring, per its own contract).
static void gxDsBBuildUnder3DMask(int b, const GxDsBBandRegs &r, const GxDsBBandPlan &p, int cfgIdx, int y0, int y1)
{
	if (!s_3dMaskInit) {
		s_3dMaskInit = gxMaskTarget_Init(&s_3dMask, kDsBScreenW, kDsBScreenH, GX_CTF_R8);
		if (!s_3dMaskInit) return;
	}
	gxDsBMaskPass(&s_3dMask, y0, y1, [&]() {
	// Backdrop: always beneath everything, never windowed, never has a hole.
	gxDsBTevMaskConst((bool)((p.t2 >> 5) & 1));
	gxDsBMaskScissor(0, y0, kDsBScreenW, y1 - y0);
	gxDsBDrawQuad(&s_backdropTexObj[b], 0, (f32)y0, (f32)kDsBScreenW, (f32)y1, 0, 0, 1, 1);

	const int bg0Prio = r.bgPrio[0];
	for (int prio = 3; prio >= bg0Prio; --prio) {
		for (int bg = 3; bg >= 0; --bg) {
			if (prio == bg0Prio && bg == 0) break;   // stop at BG0/3D's own slot -- `under` is read just before it
			if (!((r.bgEnable >> bg) & 1) || r.bgPrio[bg] != prio) continue;
			gxDsBDrawBgLayerForMask(bg, r, p, cfgIdx, y0, y1);
		}
		if (prio != bg0Prio && r.objEnable)
			gxDsBDrawObjLayerForMask(prio, p, cfgIdx, y0, y1);
	}

	});
	s_tevK = -2;   // gxDsBTevMaskConst() calls above never kept s_tevK in sync
#ifdef DSB_STATS_DBG
	{
		const u8 *td = (const u8 *)s_3dMask.texData;
		u32 zero = 0, full = 0, other = 0;
		for (u32 i = 0; i < (u32)kDsBScreenW * kDsBScreenH; ++i) {
			u8 v = td[i];
			if (v == 0) ++zero; else if (v == 255) ++full; else ++other;
		}
		harness_profile_emitf(GXDS_TAG "mask3d b=%d cfg=%d bg0prio=%d zero=%u full=%u other=%u t2=%02x",
		                       b, cfgIdx, r.bgPrio[0], zero, full, other, (unsigned)p.t2);
	}
#endif
}

// Adds an explicit second per-vertex UV attribute (GX_VA_TEX1 -> GX_TEXCOORD1,
// identity texgen -- the same pass-through wiring gxDsBSetup2DState() already
// uses for TEXCOORD0/TEX0) for the mask sample: always plain absolute
// screen-pixel/[0,1] UV, independent of whatever scrolled/split UV the 3D
// texture itself is using at TEXCOORD0/TEX0. An explicit attribute rather
// than a GX_TG_POS-derived texgen so this only depends on the same
// vertex-attribute pass-through gxDsBDrawQuad's TEXCOORD0 already relies on
// (proven correct everywhere else in this file), not on a second, untested
// mechanism. Callers must GX_SetNumTexGens(1) and GX_SetVtxDesc(GX_VA_TEX1,
// GX_NONE) back down once done; nothing else in the per-band draw loop
// expects a second texcoord to be live.
static void gxDsBSetupMaskTexCoord1()
{
	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX1, GX_IDENTITY);
	GX_SetVtxDesc(GX_VA_TEX1, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX1, GX_TEX_ST, GX_F32, 0);
}

// Same screen rectangle as gxDsBDrawQuad, but also emits a second UV
// (mask-space, plain absolute screen-pixel/[0,1]) at GX_VA_TEX1/TEXCOORD1.
static void gxDsBDrawQuadMasked(GXTexObj *tex, f32 x0, f32 y0, f32 x1, f32 y1,
                                 f32 s0, f32 t0, f32 s1, f32 t1)
{
	const f32 mu0 = x0 / (f32)kDsBScreenW, mu1 = x1 / (f32)kDsBScreenW;
	const f32 mv0 = y0 / (f32)kDsBScreenH, mv1 = y1 / (f32)kDsBScreenH;
	GX_LoadTexObj(tex, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x0, y0); GX_TexCoord2f32(s0, t0); GX_TexCoord2f32(mu0, mv0);
		GX_Position2f32(x1, y0); GX_TexCoord2f32(s1, t0); GX_TexCoord2f32(mu1, mv0);
		GX_Position2f32(x1, y1); GX_TexCoord2f32(s1, t1); GX_TexCoord2f32(mu1, mv1);
		GX_Position2f32(x0, y1); GX_TexCoord2f32(s0, t1); GX_TexCoord2f32(mu0, mv1);
	GX_End();
}

// The two-pass draw itself: pass A (GX_BM_BLEND, masked to "beneath is a 2nd
// target", real per-texel alpha from s_3dAlphaTexObj) then pass B (the mask's
// complement, plain/fade opaque overwrite, same presence-only alpha the
// existing single-pass gxDsA3dDrawBand uses). Same hofs quad-splitting as
// gxDsA3dDrawBand (called per screen-space sub-quad, up to two).
// In texture mode (s_3dTexMode: every texel opaque or a hole) both the colour and the alpha
// are s_3dGx's, at the frame's scale (gx_hires.h).
static void gxDsA3dDrawTwoPassQuad(const GxDsA3dTex &tB, f32 x0, f32 y0, f32 x1, f32 y1,
                                    f32 s0, f32 t0, f32 s1, f32 t1)
{
	// Pass A: colour = s_3d (never faded -- the CPU never fades a blended 3D
	// texel), alpha = real per-texel alpha (s_3dAlphaTexObj) masked to the
	// "beneath is 2nd target" pixels. GX_BM_BLEND (global, SRCALPHA/INVSRCALPHA)
	// then reproduces the CPU's blend formula for a translucent texel, and
	// degenerates to an exact opaque overwrite for an opaque one (srcAlpha=255).
	// Elsewhere (mask=0, or the 3D texel itself absent) alpha=0 -> no-op, left
	// for pass B.
	GX_SetNumTevStages(3);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);

	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD0, GX_TEXMAP1, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);

	gxMaskApply(&s_3dMask, GX_TEVSTAGE2, GX_TEXMAP2, GX_TEXCOORD1);

	const GxDsA3dTex &tA = s_3dTexMode ? s_3dGx : s_3d;
	GX_LoadTexObj(const_cast<GXTexObj *>(s_3dTexMode ? &tA.texObj : &s_3dAlphaTexObj), GX_TEXMAP1);
#ifndef DSA_MASK3D_BISECT_NOPASSA
#ifdef DSA_MASK3D_BISECT_PASSA_NOCOLOR
	GX_SetColorUpdate(GX_FALSE);
#endif
#ifdef DSA_MASK3D_BISECT_PASSA_NOALPHA
	GX_SetAlphaUpdate(GX_FALSE);
#endif
	gxDsBDrawQuadMasked(const_cast<GXTexObj *>(&tA.texObj), x0, y0, x1, y1, s0, t0, s1, t1);
#ifdef DSA_MASK3D_BISECT_PASSA_NOCOLOR
	GX_SetColorUpdate(GX_TRUE);
#endif
#ifdef DSA_MASK3D_BISECT_PASSA_NOALPHA
	GX_SetAlphaUpdate(GX_TRUE);
#endif
#endif

	// Pass B: colour+presence-alpha = tB (plain or fade, caller's choice), then
	// multiplied by the mask's complement -- everywhere pass A didn't already
	// (correctly) claim.
	GX_SetNumTevStages(2);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	gxMaskApplyInverse(&s_3dMask, GX_TEVSTAGE1, GX_TEXMAP2, GX_TEXCOORD1);
#ifndef DSA_MASK3D_BISECT_NOPASSB
	gxDsBDrawQuadMasked(const_cast<GXTexObj *>(&tB.texObj), x0, y0, x1, y1, s0, t0, s1, t1);
#endif
}

static void gxDsA3dDrawBandTwoPass(const GxDsA3dTex &tB, int hofs, int y0, int y1)
{
	if (!s_3dTexMode) gxDsA3dEnsureAlphaTex();
#ifdef DSB_STATS_DBG
	harness_profile_emitf(GXDS_TAG "mask3ddraw avalid=%d tbvalid=%d s3valid=%d hofs=%d y0=%d y1=%d",
	                       (int)s_3dAlphaValid, (int)tB.valid, (int)s_3d.valid, hofs, y0, y1);
#endif
	if (!tB.valid || !(s_3dTexMode ? s_3dGx.valid : s_3dAlphaValid && s_3d.valid)) return;
	if (!s_3dTexMode && s_3dAlphaCi && s_tlutOwner[k3dAlphaTlutSlot] != &s_3dAlphaTlut[s_3dAlphaTlutK]) {   // step 3: the GPU copy's decode
		gxLoadTlut(&s_3dAlphaTlut[s_3dAlphaTlutK], k3dAlphaTlutSlot);
		s_tlutOwner[k3dAlphaTlutSlot] = &s_3dAlphaTlut[s_3dAlphaTlutK];
	}
	gxDsBSetupMaskTexCoord1();
	const f32 v0 = (f32)y0 / (f32)k3dTexH, v1 = (f32)y1 / (f32)k3dTexH;
	if (hofs < 256) {
		const int xe = 256 - hofs;
		gxDsA3dDrawTwoPassQuad(tB, 0, (f32)y0, (f32)xe, (f32)y1, (f32)hofs / 256.0f, v0, 1.0f, v1);
	}
	if (hofs > 256) {
		const int xb = 512 - hofs;
		gxDsA3dDrawTwoPassQuad(tB, (f32)xb, (f32)y0, 256.0f, (f32)y1, 0.0f, v0, (f32)(hofs - 256) / 256.0f, v1);
	}
	// Restore the single-texgen / single-tev-stage / single-UV baseline
	// gxDsBSetup2DState() established: nothing else in the per-band draw loop
	// expects a second texcoord/texgen or more than one TEV stage to be live.
	GX_SetNumTevStages(1);
	GX_SetNumTexGens(1);
	GX_SetVtxDesc(GX_VA_TEX1, GX_NONE);
	s_tevK = -2;
}

// Task 13d follow-up (2026-09-22, "gx_mask-fix" investigation's second bug):
// pass A's GX_BM_BLEND(SRCALPHA,INVSRCALPHA) blend
// of a GENUINELY translucent 3D texel (real per-texel alpha 1..254, not the
// old code's binary present/absent) mathematically leaves the EFB's OWN alpha
// channel below 255 at that pixel -- out_A = srcA*(srcA/255) + dstA*(1-srcA/255),
// which is < 255 for any dstA==255, 0<srcA<255. Every OTHER alpha-blended draw
// in this renderer (gxDsBTevAlpha's ordinary BG/OBJ blending) gets away with
// the exact same math because something opaque is painted on top of it later
// in painter's-algorithm order, which re-stamps that pixel's alpha back to 255
// (srcA=255 -> out_A = 255*1 + dst*0 = 255) before the frame's single
// GX_CopyTex readback below. BG0's 3D slot has no such guarantee -- it can be
// (and in a3_c6/a3_c8 IS) the topmost thing drawn for a pixel, so its
// sub-255 EFB alpha survives all the way to the copy. GX's own RGB5A3 EFB
// copy format silently drops to half precision (4-4-4 colour + 3-bit alpha,
// bit15=0) for any texel whose EFB alpha isn't 255, instead of the full 5-5-5
// (bit15=1) encoding -- exactly the "flat suspicious constant" symptom
// (dsaabd's gx=001f: small colour components rounding down to 0 in 4-bit).
// Fix: right after the whole frame's 2D/3D draw loop, before the single
// end-of-frame EFB->texture copy, stamp the EFB alpha channel back to a flat
// 255 everywhere (colour update off, so this cannot touch any pixel's colour,
// only its alpha) -- the same "make sure the EFB is fully opaque before this
// copy reads it" invariant every OTHER pixel already gets for free from a
// later opaque draw. Gated with the rest of 13d's two-pass machinery: the
// ordinary single-pass 3D draw and non-3D layers never leave fractional EFB
// alpha as the LAST word on a pixel, so this is a no-op cost the rest of the
// renderer does not need.
static void gxDsA3dStampOpaqueAlpha()
{
#ifdef DSB_STATS_DBG
	// Task 13d-blendleaklead (2026-09-22): confirms this runs every frame
	// (87/90 a3_c8 frames) -- this matters
	// (this pass proved the stamp's own effect on `dsaabd`'s printed value
	// is unmeasurable, not that it never executes).
	harness_profile_emitf(GXDS_TAG "stampalpha");
#endif
	GX_SetColorUpdate(GX_FALSE);
	GX_SetTevColor(GX_TEVREG0, (GXColor){ 0, 0, 0, 255 });
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A0);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(0, 0);                             GX_TexCoord2f32(0, 0);
		GX_Position2f32((f32)kDsBScreenW, 0);               GX_TexCoord2f32(0, 0);
		GX_Position2f32((f32)kDsBScreenW, (f32)kDsBScreenH); GX_TexCoord2f32(0, 0);
		GX_Position2f32(0, (f32)kDsBScreenH);               GX_TexCoord2f32(0, 0);
	GX_End();
	GX_SetColorUpdate(GX_TRUE);
	s_tevK = -2;   // stage0 wiring left non-standard -- force a resync next use
}
#endif // GXDS_CORE == 0

#ifdef DSB_VERIFY
// Test hook: a plane the gate says is still fresh, or one brought up to date in part, is re-baked into a scratch
// copy and compared byte-for-byte; any difference is a missed dependency.
static void gxDsBVerifyBgPlane(int bg, const GxDsBBgPlaneCache &pc, int fadeMode, int fadeLvl, bool affine, int rowLo)
{
	GxDsBBgPlaneCache tmp; memset(&tmp, 0, sizeof(tmp));
	s_bakeFadeMode = fadeMode; s_bakeFadeLvl = fadeLvl;
	if (rowLo >= 0) gxDsBBakeDirectBitmapRows(bg, tmp, pc.bakeRow0, pc.bakeRow1);
	else if (affine) gxDsBBakeAffineBgPlane(bg, tmp); else gxDsBBakeBgPlane(bg, tmp);
	s_bakeFadeMode = 0; s_bakeFadeLvl = 0;
	// (a borderless bitmap only holds its baked rows; partial bakes keep the palette slices the plane no longer
	// uses, so theirs may be RGB5A3 where a new one is CI8, and have more in the TLUT)
	const u32 vOff = (rowLo >= 0) ? (u32)pc.bakeRow0 * pc.bufW * 2 : 0;
	const u32 vLen = (rowLo >= 0) ? (u32)(pc.bakeRow1 - pc.bakeRow0) * pc.bufW * 2 : tmp.texBytes;
	const bool kept = (tmp.usedPal | pc.usedPal) == pc.usedPal && tmp.usedPal != pc.usedPal;
	const bool form = tmp.bufW != pc.bufW || tmp.bufH != pc.bufH || tmp.ci != pc.ci || tmp.texBytes != pc.texBytes;
	const bool texels = !form && memcmp((u8 *)tmp.texData + vOff, (u8 *)pc.texData + vOff, vLen) != 0;
	const bool tlut = !form && tmp.ci && !kept && memcmp(tmp.tlutData, pc.tlutData, 256 * sizeof(u16)) != 0;
	if (tmp.valid && ((form && !(kept && tmp.ci && !pc.ci)) || texels || tlut)) {
		++s_dsbStale;
#ifdef HARNESS_PROFILE_SINK
		harness_profile_emitf(GXDS_TAG " staleplane bg=%d type=%d form=%d texels=%d tlut=%d ci=%d/%d usedPal=%x/%x", bg, pc.cfgType, form, texels, tlut, pc.ci, tmp.ci, (unsigned)pc.usedPal, (unsigned)tmp.usedPal);
#endif
	}
	free(tmp.texData); free(tmp.tlutData);
}
#endif

// Bake-if-stale for one BG plane variant (plain, or the brighten/darken one).
// Stale = never baked / VRAMCNT remap / config fingerprint mismatch / any byte of the
// recorded read-set written since (task 10; replaces the coarse whole-region flags).
// rowLo >= 0 (task gxfast-engb-ph): a direct-colour bitmap that only needs rows [rowLo, rowHi)
// of a borderless bake (gxDsBAffineRowsInside).
static void gxDsBEnsureBgPlane(int bg, GxDsBBgPlaneCache &pc, int fadeMode, int fadeLvl,
                               bool bankChanged, int rowLo = -1, int rowHi = -1)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const _BGxCNT &cnt = gpu->dispx_st->dispx_BGxCNT[bg].bits;
	const BGType type = gpu->BGTypes[bg];
	const bool affine = (type != BGType_Text);
	u32 auxBase = 0;
	if (type == BGType_Large8bpp) auxBase = gpu->BG_bmp_large_ram[bg];
	else if (type == BGType_AffineExt_256x1 || type == BGType_AffineExt_Direct) auxBase = gpu->BG_bmp_ram[bg];
	const u16 fx = (u16)((fadeMode << 8) | fadeLvl);
	bool needBake = !pc.valid || bankChanged || pc.capBound || pc.cfgFx != fx ||
	                pc.wpx != (u16)gpu->BGSize[bg][0] || pc.hpx != (u16)gpu->BGSize[bg][1] ||
	                pc.cfgTileBase != gpu->BG_tile_ram[bg] || pc.cfgMapBase != gpu->BG_map_ram[bg] ||
	                pc.cfgColorMode != (u8)(cnt.Palette_256 ? 1 : 0) ||
	                pc.cfgScreenSize != (u8)cnt.ScreenSize ||
	                pc.cfgType != (u8)type || pc.cfgExtPal != gxDsBExtPalFor(bg) ||
	                (affine && (pc.cfgWrap != (u8)(cnt.PaletteSet_Wrap ? 1 : 0) || pc.cfgAuxBase != auxBase)) ||
	                (affine && pc.cfgBorderless != (u8)(rowLo >= 0 ? 1 : 0)) ||
	                (rowLo >= 0 && (rowLo < pc.bakeRow0 || rowHi > pc.bakeRow1));
	// Task 23: a config-fingerprint-clean, still-valid, CI cache whose recorded VRAM
	// read-set is untouched but whose recorded palette read-set was written needs
	// only its TLUT rebuilt, not a full re-bake (re-decode + re-swizzle + re-upload
	// of the index texture, which cannot have changed: the index texture never
	// encodes colour). A non-CI cache (RGB5A3 fallback: direct-colour or multi-slice
	// extended palette) has no separable TLUT and always takes the full path below,
	// same as before this task.
	// Task gebake: the configuration is unchanged, so a text plane that only saw VRAM writes
	// can be brought up to date tile by tile (gxDsBBakeBgPlaneCI).
	bool partialBake = false;
	if (!needBake) {
		bool vramDirty = false, palDirty = false;
		gxDsBDepsDirtySplit(pc.deps, &vramDirty, &palDirty);
		if (vramDirty) {
			needBake = true;
			// (task kn-perf: an affine plane takes gxDsBBakeAffineBgPlanePartial where it applies)
			partialBake = affine ? ((!palDirty || pc.ci) && rowLo < 0) : pc.ci;
		} else if (palDirty) {
			if (pc.ci) {
#ifdef DSB_STATS
				const u64 t0 = gettime();
#endif
				PZ_SUB_SCOPE(GXDS_CORE == 0 ? PZ_2DA_BAKE_BG : PZ_2DB_BAKE_BG);
				// Task 2d-bails-1: the brighten/darken variant's TLUT holds FADED colours
				// (gxDsBOpaqueTexel applies s_bakeFade*): rebuilt without the fade it showed the
				// plain colours after a palette write until the next full bake (lz_c25 / c26).
#ifndef DSB_MUTATE_TLUTFADE
				s_bakeFadeMode = fadeMode; s_bakeFadeLvl = fadeLvl;
#endif
				gxDsBWaitLast();
				gxDsBRebuildBgTlut(pc, gxDsBBgSlotFor(bg));
				s_bakeFadeMode = 0; s_bakeFadeLvl = 0;
#ifdef DSB_STATS
				s_dsbTlutOnlyTicks += gettime() - t0;
				++s_dsbTlutOnlyBg;
#endif
			} else {
				needBake = true;
			}
		}
	}
#ifdef DSB_VERIFY
	if (!needBake && pc.valid) gxDsBVerifyBgPlane(bg, pc, fadeMode, fadeLvl, affine, rowLo);
#endif
	if (!needBake) return;
	gxDsBWaitLast();
#ifdef DSB_STATS
	if (fadeMode) ++s_dsbBgFxBake[bg]; else ++s_dsbBgBake[bg];
#endif
	s_bakeFadeMode = fadeMode; s_bakeFadeLvl = fadeLvl;
#ifdef DSB_STATS
	const u64 t0 = gettime();
#endif
	PZ_SUB_SCOPE(GXDS_CORE == 0 ? PZ_2DA_BAKE_BG : PZ_2DB_BAKE_BG);
	pc.capBound = false;
	if (rowLo >= 0) gxDsBBakeDirectBitmapRows(bg, pc, rowLo, rowHi);
	else if (affine) { if (!partialBake || !gxDsBBakeAffineBgPlanePartial(bg, pc)) gxDsBBakeAffineBgPlane(bg, pc); }
	else gxDsBBakeBgPlane(bg, pc, partialBake);
#ifdef DSB_VERIFY
	if (partialBake && pc.valid) gxDsBVerifyBgPlane(bg, pc, fadeMode, fadeLvl, affine, rowLo);
#endif
#ifdef DSB_STATS
	s_dsbBakeTicks += gettime() - t0;
#endif
	s_bakeFadeMode = 0; s_bakeFadeLvl = 0;
}

static void gxDsBEnsureObjTex(const GxDsBObjDraw &d, GxDsBObjTexSlot &slot, int fadeMode, int fadeLvl,
                              bool bankChanged)
{
	GPU *gpu = GXDS_SCREEN.gpu;
	const u8 oneDim = d.bmp ? gxDsBObjBmpMode(gpu) : (u8)((gpu->spriteRenderMode == GPU::SPRITE_1D) ? 1 : 0);
	const u8 boundary = d.bmp ? gpu->sprBMPBoundary : gpu->sprBoundary;
	const u16 fx = (u16)((fadeMode << 8) | fadeLvl);
	bool needBake = !slot.valid || bankChanged || slot.capBound || slot.cfgFx != fx ||
	                slot.cfgBmp != (u8)(d.bmp ? 1 : 0) ||
	                slot.w != d.w || slot.h != d.h ||
	                slot.cfgTileIndex != d.tileIndex ||
	                slot.cfgPalIndex != d.palIndex ||
	                slot.cfgDepth != (u8)(d.depth ? 1 : 0) ||
	                slot.cfgOneDim != oneDim ||
	                slot.cfgBoundary != boundary ||
	                slot.cfgExtPal != gxDsBObjExtPalFor(d) ||
	                slot.cfgBordered != (u8)(d.affine ? 1 : 0);
	// Task 23: same palette-only fast path as gxDsBEnsureBgPlane() above.
	if (!needBake) {
		bool vramDirty = false, palDirty = false;
		gxDsBDepsDirtySplit(slot.deps, &vramDirty, &palDirty);
		if (vramDirty) {
			needBake = true;
		} else if (palDirty) {
			if (slot.ci) {
#ifdef DSB_STATS
				const u64 t0 = gettime();
#endif
				PZ_SUB_SCOPE(GXDS_CORE == 0 ? PZ_2DA_BAKE_OBJ : PZ_2DB_BAKE_OBJ);
#ifndef DSB_MUTATE_TLUTFADE   // Task 2d-bails-1: the fade variant's TLUT is faded, as in gxDsBEnsureBgPlane
				s_bakeFadeMode = fadeMode; s_bakeFadeLvl = fadeLvl;
#endif
				gxDsBWaitLast();
				gxDsBRebuildObjTlut(slot, gxDsBObjSlotFor());
				s_bakeFadeMode = 0; s_bakeFadeLvl = 0;
#ifdef DSB_STATS
				s_dsbTlutOnlyTicks += gettime() - t0;
				++s_dsbTlutOnlyObj;
#endif
			} else {
				needBake = true;
			}
		}
	}
#ifdef DSB_VERIFY
	if (!needBake && slot.valid) {
		GxDsBObjTexSlot tmp; memset(&tmp, 0, sizeof(tmp));
		s_bakeFadeMode = fadeMode; s_bakeFadeLvl = fadeLvl;
		gxDsBBakeObjTexture(d, tmp);
		s_bakeFadeMode = 0; s_bakeFadeLvl = 0;
		if (tmp.valid && (tmp.bufW != slot.bufW || tmp.bufH != slot.bufH || tmp.ci != slot.ci || tmp.texBytes != slot.texBytes ||
		                  memcmp(tmp.texData, slot.texData, tmp.texBytes) != 0 ||
		                  (tmp.ci && memcmp(tmp.tlutData, slot.tlutData, (u32)tmp.tlutEntries * sizeof(u16)) != 0)))
			++s_dsbStale;
		free(tmp.texData); free(tmp.tlutData);
	}
#endif
	if (!needBake) return;
	gxDsBWaitLast();
#ifdef DSB_STATS
	if (fadeMode) ++s_dsbObjFxBake[d.oamIndex]; else ++s_dsbObjBake[d.oamIndex];
#endif
	s_bakeFadeMode = fadeMode; s_bakeFadeLvl = fadeLvl;
#ifdef DSB_STATS
	const u64 t0 = gettime();
#endif
	PZ_SUB_SCOPE(GXDS_CORE == 0 ? PZ_2DA_BAKE_OBJ : PZ_2DB_BAKE_OBJ);
	gxDsBBakeObjTexture(d, slot);
#ifdef DSB_STATS
	s_dsbBakeTicks += gettime() - t0;
#endif
	s_bakeFadeMode = 0; s_bakeFadeLvl = 0;
}

#if GXDS_CORE == 0
// Task 13e: the GX geometry pass is drawn after every band, so it is only correct
// where the 3D layer is the frontmost, unmodified layer everywhere: BG0 is the 3D
// layer in every band, unscrolled, nothing (BG1-3 or a sprite of its tier or nearer)
// is drawn after it, no window can hide it, and no colour effect targets it.
static bool gxDsA3dOverlaySafe(int bandCount)
{
	for (int b = 0; b < bandCount; ++b) {
		const GxDsBBandRegs &r = GXDS_REGS[b];
		if (!r.bg3d || !(r.bgEnable & 1) || (r.hofs[0] & 0x1FF) || r.winEn) return false;
		const u8 p0 = r.bgPrio[0];
		for (int bg = 1; bg < 4; ++bg)
			if (((r.bgEnable >> bg) & 1) && r.bgPrio[bg] < p0) return false;
		if (r.objEnable)
			for (int i = 0; i < s_objDrawCount; ++i)
				if (s_objDraws[i].priority <= p0) return false;
		if (((r.bldcnt >> 6) & 3) && (r.bldcnt & 1)) return false;   // BG0/3D is a 1st target
	}
	return true;
}

// gx_hires.h: the scale of the frame (or early 3D pass) about to be drawn, into s_hx / s_hy. 1x for one split between
// the two screens (it is read back). Where a screen shows the 3D itself and a captured picture of it in turn (captures while
// the 3D changes screens or comes and goes: a game with 3D on both screens captures every frame or two), the 2x pictures of the
// captures (GxDsHiCap) keep it at 2x; if some do not get there, the scene stays at 1x (gxDsHiWatch).
// The capture of a 2x frame is made from it (gxDsACapHalf).
static bool s_hiShown;         // the last composited frame was a 2x one
static bool s_hiLatch;         // this scene's screens would go back and forth
static int s_hiCapMem;         // the GxDsHiCap buffers: 0 not looked at, 1 there, -1 no room
static inline bool gxDsADual() { return g_gxDsCapAge < k3dHoldAge && (s_3dSwapAge < k3dHoldAge || s_3dGapAge < k3dHoldAge); }
// Once per frame, with what the last one presented: a screen that fell from 2x to 1x three times within 32 frames of a scene
// with 3D on both screens is not to go on with it. Until such a scene has been over for 64 frames. A picture that would be the
// same at 2x (kGxDsHiNone: a blank screen between two scenes, a fade's end) is neither: it goes on as the one before.
static void gxDsHiWatch()
{
	static u32 hist[2], gen;
	static u8 quiet;
	if (gen != g_gxHiGen) { gen = g_gxHiGen; hist[0] = hist[1] = 0; s_hiLatch = false; if (s_hiCapMem < 0) s_hiCapMem = 0; }
	const bool dual = gxDsADual();
	if (!dual && quiet < 64) ++quiet; else if (dual) quiet = 0;
	if (quiet >= 64) s_hiLatch = false;
	for (int q = 0; q < 2; ++q) {
		hist[q] = (g_gxDsHas >> q) & 1 ? hist[q] << 1 | (g_gxDsHiSet[q] == kGxDsHiNone ? hist[q] & 1 : g_gxDsHiSet[q]) : 0;
		g_gxDsHiSet[q] = kGxDsHi1x;
		if (dual && !s_hiLatch && gxDsBPopcount(~hist[q] & hist[q] >> 1) >= 3) {
			s_hiLatch = true;
			harness_profile_emitf("hires cap latch slot=%d hist=%08x", q, (unsigned)hist[q]);
		}
	}
}
static void gxDsAPickScale()
{
	s_hx = s_hy = 1;
#if !defined(DSA_GXTEX_DIRECTCOPY) && !defined(DSA_GXGEOM_A3DDIAG) && !defined(DSB_ABCMP)
	if (!g_gxHiMode || !gxRenderModeIsFast() || rmode->aa || s_frameSplit) { HI_WHY(s_frameSplit ? "split" : "off"); return; }
	if (((gxOldDraws() & kGxOldHiCap) || s_hiLatch || s_hiCapMem < 0) && gxDsADual()) {
		if (s_hiCapMem < 0) gxHiCapMissed();
		HI_WHY(s_hiCapMem < 0 ? "dualmem" : "dual");
		return;
	}
	const GxHiScale h = gxHiWant(GXDS_SCREEN.offset ? 1 : 0);
	s_hx = h.x; s_hy = h.y;
	if (gxHiRefused()) HI_WHY("memory");
#endif
}

// A display capture of a 2x composite: the DS's memory takes 256x192 pixels, so every other one of the EFB's, which
// are the 2D layers' own and the 3D at the DS's sample points within 1/32 of a pixel. The composite goes into `full`, a
// GxDsHiCap's buffer or s_copyBackBuf (the present copy rewrites it later), is drawn at 1x under the picture, two halves of 96 rows side by side, and copied
// to `dst` as the 1x frame's RGB5A3 copy would be. Before MASTER_BRIGHT. Leaves the 2D state set up.
static void *s_capHalfBuf;     // `dst` for a capture without a GxDsCapSlot
static bool gxDsACapHalfBuf()
{
	if (s_capHalfBuf) return true;
	const u32 cb = (u32)kDsBScreenW * kDsBScreenH * sizeof(u16);
	s_capHalfBuf = memalign(32, cb);
	if (s_capHalfBuf) DCInvalidateRange(s_capHalfBuf, cb);
	return s_capHalfBuf != NULL;
}
static void gxDsACapHalf(void *dst, void *full)
{
	enum { kHalf = kDsBScreenH / 2 };
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDsBCopySrc();
	gxDsBCopyDst(GX_TF_RGB5A3);
	GX_CopyTex(full, GX_FALSE);
	GX_PixModeSync();
	GX_InvalidateTexAll();
	GXTexObj t;
	GX_InitTexObj(&t, full, kDsBScreenW * s_hx, kDsBScreenH * s_hy, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&t, GX_NEAR, GX_NEAR);
	gxDsBSetup2DState();
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	// A pixel's centre lies on the edge between the two texels it covers: half a texel back.
	const f32 ds = s_hx > 1 ? -0.5f / (kDsBScreenW * 2) : 0, dt = s_hy > 1 ? -0.5f / (kDsBScreenH * 2) : 0;
	for (int h = 0; h < 2; ++h) {
		GX_SetViewport((f32)(h * kDsBScreenW), (f32)(2 * kDsBScreenH - h * kHalf), (f32)kDsBScreenW, (f32)kDsBScreenH, 0, 1);
		GX_SetScissor(h * kDsBScreenW, 2 * kDsBScreenH, kDsBScreenW, kHalf);
		gxDsBDrawQuad(&t, 0, 0, (f32)kDsBScreenW, (f32)kDsBScreenH, ds, dt, 1 + ds, 1 + dt);
	}
	GX_SetTexCopyDst(kDsBScreenW, kHalf, GX_TF_RGB5A3, GX_FALSE);
	gxDsZClearOnCopy();
	for (int h = 0; h < 2; ++h) {
		GX_SetTexCopySrc(h * kDsBScreenW, 2 * kDsBScreenH, kDsBScreenW, kHalf);
		GX_CopyTex((u8 *)dst + h * kHalf * kDsBScreenW * sizeof(u16), GX_TRUE);   // clear: it must not ghost under draw_thread
	}
	GX_PixModeSync();
	gxDsBSetup2DState();
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
	s_tevK = -2;
}

// the geometry pass drawn at the 3D layer's real priority.
// Frames that fail gxDsA3dOverlaySafe (a BG/OBJ above BG0, a window, a scroll, BG0 targeted)
// render the pass first into the EFB corner the bands later use, on top of the same BG0
// texture the overlay would have had beneath it (s_3d: the clear colour, or the CPU raster in
// GxAccurate / a resolved frame), copy that out as s_3dGx and draw it in BG0's slot like s_3d.
// Per pixel it is exactly the overlay's BG0 result, so the band plan's rules for s_3d carry
// over, with the scan's per-line flags (s_3dLineTrans/Hole, from the same s_3d source) as the
// layer's: GX polygons only add opaque coverage (translucent ones exist here only with clear
// alpha 31, i.e. no hole anywhere; the rest are gxDs3dGeomFrameNeedsAlpha frames, which never
// take this path), so a line the scan calls covered stays covered. What the texture
// can't carry is the 13d two-pass draw (s_3dAlphaTex from the scan), so the caller drops back
// to s_3d if the plan wants it, or a translucent line. The fade bake (s_3dFx) is applied to the
// copied texels instead in GxFast (s_3dGxFx, Task a3dtex-slow).
// Coverage: the EFB here is RGB8 (or RGB565) with no alpha, which is fine when s_3d has no
// alpha-0 texel (copied alpha is 255); with holes the pass runs in GX_PF_RGBA6_Z24 so the hole
// texels keep alpha 0 through the copy. RGBA6 truncates colour to 6 bits, which keeps the top
// 5 the RGB5A3 copy takes, and no blending happens in that case (translucent polygons need a
// hole-free clear). docs/ARCHITECTURE.md deviation: Stage 3 renders to texture, but the
// target is the Engine A EFB corner itself, copied before the 2D bands overwrite it.
static bool gxDsA3dInitGeomTexBuf(GxDsA3dTex &t)
{
	if (t.texData && t.sx == s_hx && t.sy == s_hy) return true;
	const u32 full = (u32)k3dW * k3dTexH * sizeof(u16), bytes = full * s_hx * s_hy;
	if (t.texData) {
		gxFenceWait(s_fenceTok);
		gxDsA3dWaitPass();
	}
	t.valid = false;
	if (&t == &s_3dGx) s_3dGxKey.valid = false;   // what they held is gone
#ifndef DSA_GXTEX_DIRECTCOPY
	if (&t == &s_3dGxBack) s_3dEarly.valid = false;
#endif
	const void *const was = t.texData;
	if (!gxDsBEnsureCap(&t.texData, &t.texDataCap, full * gxDsBScrArea())) return false;
	// Rows 192.. stay transparent padding (never copied into). In the same memory only they are written: with 3D on both
	// screens and one shown the scale changes every frame.
	const u32 at = t.texData == was ? bytes / 256 * k3dH : 0;
	memset((u8 *)t.texData + at, 0, bytes - at);
	DCFlushRange((u8 *)t.texData + at, bytes - at);
	gxDsA3dTexObj(t, s_hx, s_hy);
	t.valid = true;
	return true;
}

static bool gxDsA3dEnsureGeomTex()
{
	if (!gxDsA3dScratch(gxDsBScrArea())) return false;   // the copy's staging buffer
#ifndef DSA_GXTEX_DIRECTCOPY
	if (!s_3dGxDirectSet) {
		// Task gxtex-direct: Dolphin (which has /dev/dolphin) keeps the staging copy;
		// -DDSA_GXGEOMTEX_DIRECT forces the direct copy there too (verify it with
		// Graphics.Hacks.DisableCopyToVRAM=True), -DDSA_GXGEOMTEX_STAGED forces staging.
		s_3dGxDirectSet = true;
#if defined(DSA_GXGEOMTEX_STAGED) || defined(DSA_GXGEOM_A3DDIAG)
		s_3dGxDirect = false;
#elif defined(DSA_GXGEOMTEX_DIRECT)
		s_3dGxDirect = true;
#else
		const s32 fd = IOS_Open("/dev/dolphin", 0);
		if (fd >= 0) IOS_Close(fd);
		s_3dGxDirect = fd < 0;
#endif
		harness_profile_emitf(GXDS_TAG "geomtex copy=%s", s_3dGxDirect ? "direct" : "staged");
	}
	if (s_3dGxDirect && !gxDsA3dInitGeomTexBuf(s_3dGxBack)) return false;
#endif
	return gxDsA3dInitGeomTexBuf(s_3dGx);
}

#ifndef DSA_GXTEX_DIRECTCOPY
// Task gxtex-direct: the just-copied back buffer becomes the one the bands sample.
static void gxDsA3dFlipGeomTex()
{
	std::swap(s_3dGx, s_3dGxBack);
}
#endif

// The geometry pass itself (overlay and texture forms). Leaves the 2D state set up.
static void gxDsA3dGeomDraw()
{
	PR_GPU_MARK(PRG_SETUP3D);
	gxDs3dSetScale(s_hx, s_hy);
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
	if (gxRenderModeIsFast()) {
		gxDs3dRenderFast();   // includes the GxFast fog pass (gxDs3dApplyFogFast)
	} else {
		gxDs3dRenderAccurate();
	}
	// The 3D pass leaves a perspective projection, a POS+CLR vertex format, Z on and
	// blending off; everything after this (TevReplace, the GxFast alpha stamp, the
	// copy) assumes the 2D pass's state.
	gxDsBViewport();
	gxDsBSetup2DState();
	s_tevK = -2;
	PR_GPU_MARK(PRG_3D);
}

#ifndef DSA_GXTEX_DIRECTCOPY
static inline void gxDsA3dDcbi(const void *p) { __asm__ volatile("dcbi 0,%0" : : "r"(p) : "memory"); }
static inline void gxDsA3dDcbt(const void *p) { __asm__ volatile("dcbt 0,%0" : : "r"(p)); }
static inline void gxDsA3dDcbf(const void *p) { __asm__ volatile("dcbf 0,%0" : : "r"(p) : "memory"); gxRaceCheckStore(p); }

// Task a3dgeomtex: the GX copy's move into the texture (gxDsA3dRenderGeomTex), what
// DCInvalidateRange(src) + memcpy + DCFlushRange(dst) did, one 32-byte line at a time: the
// source line is invalidated (and prefetched kAhead lines early, so the misses overlap the
// copy), the destination claimed with dcbz instead of read for ownership, and pushed out with
// dcbf as soon as it is written. `cb` is a multiple of 32, both buffers 32-byte aligned.
static void gxDsA3dMoveCopy(void *dst, const void *src, u32 cb)
{
	enum { kAhead = 4 };
	const u8 *s = (const u8 *)src, *const end = s + cb;
	u8 *d = (u8 *)dst;
	for (int i = 0; i < kAhead && s + i * 32 < end; ++i) { gxDsA3dDcbi(s + i * 32); gxDsA3dDcbt(s + i * 32); }
	for (; s < end; s += 32, d += 32) {
		const u8 *pf = s + kAhead * 32;
		if (pf < end) { gxDsA3dDcbi(pf); gxDsA3dDcbt(pf); }
		const u32 *si = (const u32 *)s;
		const u32 a0 = si[0], a1 = si[1], a2 = si[2], a3 = si[3], a4 = si[4], a5 = si[5], a6 = si[6], a7 = si[7];
		gxDsBDcbz(d);
		u32 *di = (u32 *)d;
		di[0] = a0; di[1] = a1; di[2] = a2; di[3] = a3; di[4] = a4; di[5] = a5; di[6] = a6; di[7] = a7;
		gxDsA3dDcbf(d);
	}
	__asm__ volatile("sync" : : : "memory");
}
#endif

#if defined(DSA_GXGEOM_A3DDIAG) && !defined(DSA_GXTEX_DIRECTCOPY)
// Task nsmb-flicker (hardware diagnosis, -DDSA_GXGEOM_A3DDIAG): one gxstats line per texture-form
// pass, "a3ddiag seq=<3D frame> op=<opaque texels> h=<FNV-1a of the copied texels>
// lane=<runs>/<polys> polys=<stored> rgba6=<holes> [MISMATCH h2=<...>]". The pass is then drawn a
// second time from its recorded display list (GxFast) and copied again: the same GX stream over
// the same inputs must give the same texels, so MISMATCH means the GPU's result is not a function
// of the stream (something it reads changed or was read mid-write: a CPU/GPU race, a stale cache
// line, a missing pipe sync). The first four mismatches dump both copies (RGB5A3 tiles, 256x192)
// as <rom>_a3dd<seq>r.log / p.log; so does every 30th seq up to ten (r only), for a pixel A/B
// against a Dolphin run of the same state and input (op= per seq likewise: triangles missing on
// hardware only show as a drop there). Costs a second GPU pass and two hashes per 3D frame.
// -DDSA_GXGEOM_MUTATE_A3DDIAG: the second copy gets one texel flipped (the check must fire).
#include "../sd_log_path.h"
static u32 s_a3dDiagDumps, s_a3dDiagSeqDumps;

static u32 gxDsA3dDiagHash(const u16 *tex, u32 *opOut)
{
	const u32 *w = (const u32 *)tex;
	u32 h = 2166136261u, op = 0;
	for (u32 i = 0; i < (u32)k3dW * k3dH / 2; ++i) {
		const u32 v = w[i];
		op += (v >> 31) + ((v >> 15) & 1);
		h = (h ^ v) * 16777619u;
	}
	if (opOut) *opOut = op;
	return h;
}

static void gxDsA3dDiagDump(const u16 *tex, char tag)
{
	char kind[32], path[160];
	snprintf(kind, sizeof kind, "a3dd%u%c", (unsigned)g_gfx3dRenderSeq, tag);
	FILE *f = fopen(sdLogPath(path, sizeof path, kind), "wb");
	if (!f) return;
	fwrite(tex, 1, (u32)k3dW * k3dH * sizeof(u16), f);
	fclose(f);
}

// After gxDsA3dRenderGeomTex's copy reached s_3dGx; the pass's pixel format still in force.
static void gxDsA3dDiagCheck(bool holes)
{
	// NSMB only (game code A2D*), so an autotest build can carry the diagnostic without
	// adding a second GPU pass + GX_DrawDone to every other game's measurements.
	if (memcmp(gameInfo.header.gameCode, "A2D", 3) != 0) return;
	const u32 cb = (u32)k3dW * k3dH * sizeof(u16);
	u32 op;
	const u32 h = gxDsA3dDiagHash((const u16 *)s_3dGx.texData, &op);
	u32 gen, h2 = h;
	if (gxRenderModeIsFast() && gxDs3dFastReplayGen(&gen)) {
		GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
		GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
		s_tevK = -1;
		gxDsA3dDrawBand(s_3d, 0, 0, k3dH);
		gxDsA3dGeomDraw();   // a replay of the list just recorded
		GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
		gxDsBCopySrc();
		gxDsBCopyDst(GX_TF_RGB5A3);
		DCInvalidateRange(s_3dScratch, cb);
		GX_CopyTex(s_3dScratch, GX_FALSE);
		GX_PixModeSync();
		GX_DrawDone();
		DCInvalidateRange(s_3dScratch, cb);
#ifdef DSA_GXGEOM_MUTATE_A3DDIAG
		s_3dScratch[777] ^= 0x8000;
#endif
		h2 = gxDsA3dDiagHash(s_3dScratch, NULL);
	}
	const GeLaneRun *lr;
	const GeLaneVtx *lv;
	const int nlr = gfx3d_laneRuns(gfx3d.polylist, &lr, &lv);
	int lp = 0;
	for (int k = 0; k < nlr; ++k) lp += lr[k].npolys;
	if (h2 != h)
		harness_profile_emitf("a3ddiag seq=%u op=%u h=%08x lane=%d/%d polys=%d rgba6=%d MISMATCH h2=%08x", (unsigned)g_gfx3dRenderSeq,
		                      (unsigned)op, (unsigned)h, nlr, lp, gfx3d.polylist->count, (int)holes, (unsigned)h2);
	else
		harness_profile_emitf("a3ddiag seq=%u op=%u h=%08x lane=%d/%d polys=%d rgba6=%d", (unsigned)g_gfx3dRenderSeq,
		                      (unsigned)op, (unsigned)h, nlr, lp, gfx3d.polylist->count, (int)holes);
	if (h2 != h && s_a3dDiagDumps < 4) {
		++s_a3dDiagDumps;
		gxDsA3dDiagDump((const u16 *)s_3dGx.texData, 'r');
		gxDsA3dDiagDump(s_3dScratch, 'p');
	} else if (g_gfx3dRenderSeq % 30 == 0 && s_a3dDiagSeqDumps < 10) {
		++s_a3dDiagSeqDumps;
		gxDsA3dDiagDump((const u16 *)s_3dGx.texData, 'r');
	}
}
#endif

// Under vidmutex, before the bands. See gxDsA3dEnsureGeomTex's comment.
static void gxDsA3dRenderGeomTex()
{
	bool holes = false;
	for (int y = 0; y < k3dH && !holes; ++y) holes = s_3dLineHole[y] != 0;
#ifdef DSA_GXTEX_MUTATE_RGB8
	holes = false;   // mutation: hole texels come out opaque, must fail a hole fixture
#endif
	// Task a3dgeomtex: a repeat frame of the same 3D frame (GxFast replays the recorded list, so
	// the same GX stream) over the same s_3d background and pixel format writes exactly the
	// texels s_3dGx.texData already holds (nothing else writes it): skip the pass, the copy
	// and its GX_DrawDone. The EFB corner it would have drawn is repainted by the bands anyway.
	const bool rgba6 = holes || gxDs3dGeomFrameIds();
	gxDs3dSetPassRgba6(rgba6, holes ? 0 : 255);   // before the replay check: a recording is keyed on it
	gxDs3dSetScale(s_hx, s_hy);                   // (and on that)
	u32 gen = 0;
	if (s_3dGxKey.valid && gxRenderModeIsFast() && gxDs3dFastReplayGen(&gen) && gen == s_3dGxKey.gen
	    && s_3dGxKey.bake == s_3dBakeGen && s_3d.valid && s_3dGxKey.holes == holes)
		return;
	s_3dGxKey.valid = false;
#ifndef DSA_GXTEX_DIRECTCOPY
	// Task sm64s-early: the same pass already drawn at VBlank end (gxDsEngineA3dEarlyTex), from
	// the same recording over the same s_3d and pixel format, so the same texels. Its copy may
	// still be in flight: on hardware the bands sample it later in the same FIFO, so nothing waits.
	const bool early = s_3dEarly.valid && gxRenderModeIsFast() && gxDs3dFastReplayGen(&gen) && gen == s_3dEarly.gen
	                   && s_3dEarly.bake == s_3dBakeGen && s_3d.valid && s_3dEarly.holes == holes;
	s_3dEarly.valid = false;
	if (early) {
		if (s_3dGxDirect) {
			gxDsA3dFlipGeomTex();   // the early copy went straight into s_3dGxBack
			s_3dGxPending = false;  // (behind g_gxFence3d, not only in the FIFO)
		} else {
			gxDsA3dWaitPass();
			gxDsA3dMoveCopy(s_3dGx.texData, s_3dEarlyBuf, (u32)k3dW * k3dH * sizeof(u16) * s_hx * s_hy);
		}
		gxDsA3dStampPad(s_3dGx.texData, sizeof(u16), s_hx * s_hy);
		s_3dGxKey.valid = true;
		s_3dGxKey.gen = gen; s_3dGxKey.bake = s_3dBakeGen; s_3dGxKey.holes = holes;
		++s_3dGxSerial;
		GX_InvalidateTexAll();
		return;
	}
#endif
	if (rgba6) GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
	// s_3d as the pass's background, alpha included (no blend: an alpha-0 texel writes alpha 0).
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	s_tevK = -1;
	gxDsA3dDrawBand(s_3d, 0, 0, k3dH);
	gxDsA3dGeomDraw();
	// Task gpu-overlap: no GX_DrawDone here; the FIFO runs the copy after the pass anyway.
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDsBCopySrc();
	gxDsBCopyDst(GX_TF_RGB5A3);
	// Dolphin serves a texture overlapping an EFB copy from its own GPU-side copy, which keeps
	// the EFB's 8-bit colour instead of the RGB5A3 quantization (measured: a3_c42 GxAccurate,
	// 1097 px of BG3-over-3D blend off by 1 step against the identical CPU-baked texture). Real
	// hardware reads the quantized RAM, but everything here is verified in Dolphin, so the copy
	// lands in s_3dScratch (free again once s_3d is baked; the s_3dFx bake and 13d, its other
	// users, never run in texture mode) and the CPU moves it into the texture: exact in both, at the
	// cost of a GX_DrawDone and a 96 KB copy. -DDSA_GXTEX_DIRECTCOPY copies straight into the
	// texture instead (right on hardware, not in Dolphin).
	// Task gxtex-direct: on hardware (s_3dGxDirect) the copy goes into s_3dGxBack, which nothing
	// samples any more (the FIFO runs it after every earlier draw that did), and the buffers swap:
	// no wait, no move. The bands sample it later in the same FIFO (GX_InvalidateTexAll below).
#ifdef DSA_GXTEX_DIRECTCOPY
	GX_CopyTex(s_3dGx.texData, GX_FALSE);   // the bands' backdrop quads repaint every pixel
	GX_PixModeSync();
#else
	if (s_3dGxDirect) {
		GX_CopyTex(s_3dGxBack.texData, GX_FALSE);   // the bands' backdrop quads repaint every pixel
		GX_PixModeSync();
		gxDsA3dFlipGeomTex();
		gxDsA3dStampPad(s_3dGx.texData, sizeof(u16), s_hx * s_hy);
		s_3dGxPending = true;
	} else {
		const u32 cb = (u32)k3dW * k3dH * sizeof(u16) * s_hx * s_hy;
		// No dirty bake line may be written back over the copy; its contents are dead (s_3d is
		// baked), so they are dropped rather than written back.
		DCInvalidateRange(s_3dScratch, cb);
		GX_CopyTex(s_3dScratch, GX_FALSE);   // the bands' backdrop quads repaint every pixel
		GX_PixModeSync();
		{ PZ_SUB_SCOPE(PZ_GX_WAIT); PR_WAIT(PRW_DRAWDONE); GX_DrawDone(); }
		gxDsA3dMoveCopy(s_3dGx.texData, s_3dScratch, cb);
		gxDsA3dStampPad(s_3dGx.texData, sizeof(u16), s_hx * s_hy);
#ifdef DSA_GXGEOM_A3DDIAG
		gxDsA3dDiagCheck(holes);
#endif
	}
#endif
	// The repeat-frame key (above): only a replayable GxFast pass has one.
	s_3dGxKey.valid = gxRenderModeIsFast() && gxDs3dFastReplayGen(&s_3dGxKey.gen) && s_3d.valid;
	s_3dGxKey.bake = s_3dBakeGen; s_3dGxKey.holes = holes;
	++s_3dGxSerial;
	if (rgba6) GX_SetPixelFmt(rmode->aa ? GX_PF_RGB565_Z16 : GX_PF_RGB8_Z24, GX_ZC_LINEAR);   // main.cpp InitVideo's choice
	GX_InvalidateTexAll();
}

#if !defined(DSA_GXTEX_DIRECTCOPY) && !defined(DSA_GXTEX_MUTATE_NOFADE)
// Task a3dtex-slow: the brightened/darkened s_3dGx for fade3d runs (GxFast). Under vidmutex,
// after gxDsA3dRenderGeomTex. The old way dropped such frames out of texture mode onto the
// CPU 3D layer: the deferred raster resolved by the readback, a full re-scan and two bakes
// (s_3d, s_3dFx), ~9 ms per frame on hardware during SM64DS's darkened dialog screens.
// Per texel this is what s_3dFx would hold for the same layer: s_3dFx is the fade of the 5-bit
// s_3d texel (gxDsBOpaqueTexel), and an opaque s_3dGx texel is the 5-bit colour the s_3d path
// would show at that pixel (gxDsA3dEnsureGeomTex), so the same per-channel table on it gives
// the same result. Non-opaque texels (holes, alpha 0) stay as they are; s_3dFx bakes them
// transparent too. s_3dGx.texData was written by the CPU (gxDsA3dMoveCopy), so its cached
// view is the copy; the DIRECTCOPY build (GPU-written, not synced) keeps the old fallback.
// Task gxtex-direct: written by the GPU (s_3dGxDirect), so it waits for a copy still queued and
// drops whatever lines of it an earlier read left in the cache.
static void gxDsA3dGpuFadeTex(GxDsA3dTex &src, GxDsA3dTex &t, int mode, int lvl);
static void gxDsA3dEnsureGeomTexFx(int fadeMode, int fadeLvl)
{
	const u16 fx = (u16)((fadeMode << 8) | fadeLvl);
	if (s_3dGxFx.valid && s_3dGxFx.seq == s_3dGxSerial && s_3dGxFx.cfgFx == fx)
		return;
	gxDsBWaitLast();
	if (!gxDsA3dInitGeomTexBuf(s_3dGxFx)) return;   // rows 192.. stay transparent padding (never written)
	s_3dGxFx.valid = false;
	if (s_hx * s_hy > 1) {   // up to four times the texels: the GPU's work (the same texels: gxDsA3dGpuFade)
		gxDsA3dGpuFadeTex(s_3dGx, s_3dGxFx, fadeMode, fadeLvl);
		s_3dGxFx.seq = s_3dGxSerial;
		s_3dGxFx.valid = true;
		return;
	}
	// The opaque RGB5A3 sub-format is 1:R5:G5:B5, three independent 5-bit channels like the
	// NDS colour the fade tables were built for (gxDsBFadeColor), so one table serves all three.
	const u8 *t = (fadeMode == 2) ? s_fadeUp[fadeLvl] : s_fadeDown[fadeLvl];
	if (s_3dGxDirect) {
		if (s_3dGxPending) { PZ_SUB_SCOPE(PZ_GX_WAIT); PR_WAIT(PRW_DRAWDONE); GX_DrawDone(); s_3dGxPending = false; }
		else gxDsA3dWaitPass();   // the early pass's copy
		DCInvalidateRange(s_3dGx.texData, (u32)k3dW * k3dH * sizeof(u16));
	}
	const u32 *src = (const u32 *)s_3dGx.texData;
	u8 *d = (u8 *)s_3dGxFx.texData;
	const u32 cb = (u32)k3dW * k3dH * sizeof(u16);   // rows 0..191; 16 texels per 32-byte line, two per word
	for (u32 off = 0; off < cb; off += 32, d += 32, src += 8) {
		gxDsBDcbz(d);
		u32 *dw = (u32 *)d;
		for (int i = 0; i < 8; ++i) {
			const u32 w = src[i];
			u32 hi = w >> 16, lo = w & 0xFFFF;
			if (hi & 0x8000) hi = 0x8000u | ((u32)t[(hi >> 10) & 31] << 10) | ((u32)t[(hi >> 5) & 31] << 5) | t[hi & 31];
			if (lo & 0x8000) lo = 0x8000u | ((u32)t[(lo >> 10) & 31] << 10) | ((u32)t[(lo >> 5) & 31] << 5) | t[lo & 31];
			dw[i] = (hi << 16) | lo;
		}
		gxDsA3dDcbf(d);
	}
	__asm__ volatile("sync" : : : "memory");
	gxDsA3dStampPad(s_3dGxFx.texData, sizeof(u16));
	s_3dGxFx.seq = s_3dGxSerial;
	s_3dGxFx.cfgFx = fx;
	s_3dGxFx.valid = true;
	GX_InvalidateTexAll();
}
#endif

// Mode gpu (docs/3d-alpha-gx.md §5.3): the s_3dFx gxDsA3dEnsureTex queued (s_3dFxGpu), made on the
// GPU from s_3d's unsynced copy, so a fade frame no longer waits for it (gxDsA3dLinearFromTex).
// Under vidmutex, before the bands (the EFB corner is dead until they repaint it, as for
// gxDsA3dRenderGeomTex). Same scheme as the master-brightness present (gxDsPresentMasterBright):
// s_3d is drawn into the RGBA6 EFB (alpha 255 / 0 at a texel / hole), each colour channel is
// copied out as R8 / G8 / B8, and a three-stage TEV draw samples them as CI8 through a TLUT
// holding the fade table and routes each to its own channel (KONST 255 per channel: exact), with
// the EFB alpha left alone; the RGB5A3 copy of that is s_3dFx. Exact: an index's top 5 bits are
// the s_3d texel's channel (5 -> 8 -> 6 -> 8 bits keeps them), its TLUT entry is that channel's
// s_fadeUp / s_fadeDown value expanded to 8 bits, and the copy keeps the top 5 again: the CPU
// bake's opaque texel bit for bit, and a hole stays alpha 0 (colour unused). Buffers: R8 / G8 in
// s_3dScratch (free in mode gpu: the readback copied straight into s_3d), B8 in s_3dFx's own
// rows 0..95, which the final copy overwrites only after the draw that read them. The TLUT is
// rewritten per call; its last load is behind gxDsBWaitLast.
// -DDSA_A3DGPUFX_OFF: the old CPU bake (waits); -DDSA_A3DGPUFX_VERIFY: GX_DrawDone and every
// texel against that bake; -DDSA_A3DGPUFX_MUTATE_LVL: one fade level less (must be caught).
static u16 s_3dFxTlutData[256] ATTRIBUTE_ALIGN(32);
static GXTlutObj s_3dFxTlut;
static const u8 k3dFxTlutSlot = GX_TLUT3;   // one of the 3D path's GX_TLUT0..5
// `t` is laid out at `src`'s scale; the frame's own scale is put back afterwards.
static void gxDsA3dGpuFadeTex(GxDsA3dTex &src, GxDsA3dTex &t, int mode, int lvl)
{
	gxDsBWaitLast();
#ifdef DSA_A3DGPUFX_MUTATE_LVL
	if (lvl > 0) --lvl;
#endif
	const int hx0 = s_hx, hy0 = s_hy;
	s_hx = src.sx; s_hy = src.sy;
	const u16 tw = (u16)(k3dW * s_hx), th = (u16)(k3dH * s_hy);
	const u32 cb8 = (u32)tw * th, cb16 = cb8 * sizeof(u16);
	u8 *const ch[3] = { (u8 *)s_3dScratch, (u8 *)s_3dScratch + cb8, (u8 *)t.texData };
	const u8 *ft = (mode == 2) ? s_fadeUp[lvl] : s_fadeDown[lvl];
	for (int i = 0; i < 256; ++i) {
		const u16 f = ft[i >> 3];
		s_3dFxTlutData[i] = (u16)(0x8000 | (f << 10) | (f << 5) | f);   // grey opaque RGB5A3
	}
	DCFlushRange(s_3dFxTlutData, sizeof(s_3dFxTlutData));
	GX_InitTlutObj(&s_3dFxTlut, s_3dFxTlutData, GX_TL_RGB5A3, 256);

	GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	gxDsBDrawQuad(&src.texObj, 0, 0, (f32)k3dW, (f32)k3dH, 0.0f, 0.0f, 1.0f, (f32)k3dH / (f32)k3dTexH);
	static const u32 kCopyFmt[3] = { GX_CTF_R8, GX_CTF_G8, GX_CTF_B8 };
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDsBCopySrc();
	GXTexObj tc[3];
	for (int c = 0; c < 3; ++c) {
		gxDsBCopyDst(kCopyFmt[c]);
		DCFlushRange(ch[c], cb8);   // no dirty line may be written back over the copy
		GX_CopyTex(ch[c], GX_FALSE);
		GX_InitTexObjCI(&tc[c], ch[c], tw, th, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, k3dFxTlutSlot);
		GX_InitTexObjFilterMode(&tc[c], GX_NEAR, GX_NEAR);
	}
	GX_PixModeSync();
	GX_InvalidateTexAll();
	gxLoadTlut(&s_3dFxTlut, k3dFxTlutSlot);
	s_tlutOwner[k3dFxTlutSlot] = &s_3dFxTlut;

	GX_SetNumTevStages(3);
	GX_SetTevKColor(GX_KCOLOR0, (GXColor){ 255, 0, 0, 255 });
	GX_SetTevKColor(GX_KCOLOR1, (GXColor){ 0, 255, 0, 255 });
	GX_SetTevKColor(GX_KCOLOR2, (GXColor){ 0, 0, 255, 255 });
	for (int c = 0; c < 3; ++c) {
		const u8 st = (u8)(GX_TEVSTAGE0 + c);
		GX_SetTevOrder(st, GX_TEXCOORD0, (u32)(GX_TEXMAP0 + c), GX_COLORNULL);
		GX_SetTevKColorSel(st, (u8)(GX_TEV_KCSEL_K0 + c));
		GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, c ? GX_CC_CPREV : GX_CC_ZERO);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		if (c) GX_LoadTexObj(&tc[c], (u8)(GX_TEXMAP0 + c));
	}
	GX_SetAlphaUpdate(GX_FALSE);   // keeps the s_3d draw's 255 / 0
	gxDsBDrawQuad(&tc[0], 0, 0, (f32)k3dW, (f32)k3dH, 0.0f, 0.0f, 1.0f, 1.0f);
	GX_SetAlphaUpdate(GX_TRUE);
	gxDsBCopyDst(GX_TF_RGB5A3);
	DCFlushRange(t.texData, cb16);
	GX_CopyTex(t.texData, GX_FALSE);   // the bands' backdrop quads repaint every pixel
	GX_PixModeSync();

	// Back to gxDsBSetup2DState()'s single-stage REPLACE / blend baseline.
	GX_SetNumTevStages(1);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	s_tevK = -2;
	GX_SetPixelFmt(rmode->aa ? GX_PF_RGB565_Z16 : GX_PF_RGB8_Z24, GX_ZC_LINEAR);   // main.cpp InitVideo's choice
	GX_InvalidateTexAll();
	// Any later CPU writer of these buffers waits for this (a bail's readback, the next frame's bakes).
	PR_GPU_TAG(PRG_FADE3D);
	s_fenceTok = g_gxFence3d = gxFenceIssue();
	gxDsA3dStampPad(t.texData, sizeof(u16), s_hx * s_hy);
	gxDsA3dTexObj(t, s_hx, s_hy);
	t.cfgFx = (u16)((mode << 8) | lvl);
	s_hx = hx0; s_hy = hy0;
}

static void gxDsA3dGpuFade()
{
	s_3dFxGpu.pending = false;
	GxDsA3dTex &t = s_3dFx;
	gxDsA3dGpuFadeTex(s_3d, t, s_3dFxGpu.mode, s_3dFxGpu.lvl);
	t.seq = s_3dScanSeq;
	t.cfgFx = (u16)((s_3dFxGpu.mode << 8) | s_3dFxGpu.lvl);
	t.valid = true;
	++s_3dBakeGen;
#ifdef DSA_RASTERSKIP_STATS
	++g_gxDs3dAlphaStats.gfxN;
#endif
#ifdef DSA_A3DGPUFX_VERIFY
	// Every texel against gxDsA3dEnsureTex's CPU bake of the same fade (from s_3d's texels).
	{
		static u32 s_vN, s_vBadN, s_vBad, s_vMax;
		const int mode = s_3dFxGpu.mode, lvl = s_3dFxGpu.lvl;
		const u32 cb8 = (u32)k3dW * k3dH * t.sx * t.sy, cb16 = cb8 * sizeof(u16);
		GX_DrawDone();
		DCInvalidateRange(s_3d.texData, cb16);
		DCInvalidateRange(t.texData, cb16);
		const u16 *src = (const u16 *)s_3d.texData, *dst = (const u16 *)t.texData;
		const u8 *rt = (s_3dFxGpu.mode == 2) ? s_fadeUp[s_3dFxGpu.lvl] : s_fadeDown[s_3dFxGpu.lvl];
		u32 bad = 0, mx = 0;
		for (u32 i = 0; i < cb8; ++i) {
			const u16 g = src[i], d = dst[i];
			if (!(g & 0x8000)) { if (d & 0xF000) { ++bad; mx = 31; } continue; }
			const u16 e = (u16)(0x8000 | (rt[(g >> 10) & 31] << 10) | (rt[(g >> 5) & 31] << 5) | rt[g & 31]);
			if (d == e) continue;
			++bad;
			if (!(d & 0x8000)) { mx = 31; continue; }
			for (int s = 0; s < 15; s += 5) {
				const int dd = (int)((d >> s) & 31) - (int)((e >> s) & 31);
				if ((u32)(dd < 0 ? -dd : dd) > mx) mx = (u32)(dd < 0 ? -dd : dd);
			}
		}
		++s_vN; s_vBadN += bad != 0; s_vBad += bad; if (mx > s_vMax) s_vMax = mx;
		if (bad) harness_profile_emitf("a3dgpufxv bad frame texels=%u maxerr=%u mode=%d lvl=%d", (unsigned)bad, (unsigned)mx, mode, lvl);
		harness_profile_emitf("a3dgpufxv n=%u badframes=%u badtexels=%u maxerr=%u", (unsigned)s_vN, (unsigned)s_vBadN, (unsigned)s_vBad, (unsigned)s_vMax);
	}
#endif
}

// Task scan-feed: gxDsA3dScan + gxDsA3dEnsureTex(s_3d, 0, 0) done by the readback that resolves
// the scan's raster, one 4x4 block at a time right after it lands in gfx3d_convertedScreen (still
// in the cache), writing the texture in its tiled layout instead of through s_3dScratch and
// gxSwizzle16bpp. Same per-pixel arithmetic as those two, so the same bytes. NSMB's world map
// and translucent-polygon level frames (gxDs3dGeomFrameTransAlpha) took this path every frame
// at ~4.6 ms of scan and bake on hardware.
static bool gxDsA3dFeedBegin()
{
	if (!s_3dLinear) s_3dLinear = (u16 *)malloc((size_t)k3dW * k3dH * sizeof(u16));
	if (!s_3dLinear) return false;
	s_3d.valid = false;
	s_3dScanValid = false;
	s_3dLinearLazy = false;
	if (!gxDsBEnsureCap(&s_3d.texData, &s_3d.texDataCap, (u32)k3dW * k3dTexH * sizeof(u16) * gxDsBScrArea()))
		return false;
	memset(s_3dLineTrans, 0, sizeof(s_3dLineTrans));
	memset(s_3dLineHole, 0, sizeof(s_3dLineHole));
	return true;
}

// tex3d: false when the GPU already wrote s_3d's texels (gxDsA3dGpuTexCopy); the linear copy and the
// line flags are still this decode's.
static inline void gxDsA3dFeedBlock(int bx, int by, bool tex3d)
{
	u16 *tex = (u16 *)s_3d.texData + ((by >> 2) * (k3dW >> 2) + (bx >> 2)) * 16;
	if (tex3d) gxDsBDcbz(tex);   // one 4x4 RGB5A3 block is one 32-byte line, all written below
	for (int y = by; y < by + 4; ++y) {
		const u8 *c = gfx3d_convertedScreen + ((size_t)y * k3dW + bx) * 4;
		u16 *lin = s_3dLinear + (size_t)y * k3dW + bx;
		u8 trans = 0, hole = 0;
		for (int x = 0; x < 4; ++x, c += 4, ++tex) {
			const u8 a = c[0];
			if (a == 0) { lin[x] = 0; if (tex3d) *tex = kDsBTransparentTexel; hole = 1; continue; }
			if (a < 31) trans = 1;
			const u16 v = (u16)(0x8000 | (c[3] >> 1) | ((c[2] & 0x3E) << 4) | ((c[1] & 0x3E) << 9));
			lin[x] = v;
			if (tex3d) *tex = gxPackRGB5A3Opaque(gxExtractBGR555(v));   // gxDsBOpaqueTexel, no fade
		}
		s_3dLineTrans[y] |= trans;
		s_3dLineHole[y] |= hole;
	}
}

static void gxDsA3dFeedEnd(bool gpuTex)
{
	const u32 needed = (u32)k3dW * k3dTexH * sizeof(u16) * s_hx * s_hy;
	u16 *const pad = (u16 *)s_3d.texData + (size_t)k3dW * k3dH * s_hx * s_hy;
	const u32 padBytes = (u32)k3dW * (k3dTexH - k3dH) * sizeof(u16) * s_hx * s_hy;
	if (s_3d.sx != s_hx || s_3d.sy != s_hy) s_3dPadBuf = NULL;   // (the rows are elsewhere)
	// MO_PADSKIP (mem_opt.h): every writer of s_3d leaves these rows zero, so one clear per buffer does
	const bool padDone = (g_memOpt & MO_PADSKIP) && s_3dPadBuf == s_3d.texData;
	if (!padDone) memset(pad, 0, padBytes);   // padding rows: transparent
	s_3dPadBuf = s_3d.texData;
	if (!gpuTex) DCFlushRange(s_3d.texData, padDone ? needed - padBytes : needed);
	else if (!padDone) DCFlushRange(pad, padBytes);   // rows 0..191: the GPU copy (gxDsA3dGpuTexCopy)
	gxDsA3dStampPad(s_3d.texData, sizeof(u16), s_hx * s_hy);
	gxDsA3dTexObj(s_3d, s_hx, s_hy);
	s_3d.seq = s_3dFeedKey;
	s_3d.cfgFx = 0;
	s_3d.valid = true;
	++s_3dBakeGen;
	s_3dScanSeq = s_3dFeedKey;
	s_3dScanValid = true;
}

// Task P1-6a-flicker: set while the compositor holds vidmutex (not recursive), so a raster
// resolved from inside that section never tries to take it again (it gets the CPU raster).
static bool s_inVidLock;

// docs/3d-alpha-gx.md step 3 (§5.1): an alpha frame resolved for the scan (s_3dFeed) gets s_3d and
// the alpha texture straight from the pass's RGBA6 EFB instead of the CPU bakes (the feed keeps
// the linear copy and the line flags). Exact against them:
// - alpha: an A8 copy into s_3dAlphaTexData, sampled as CI8 through s_3dAlphaTlut, whose entry for
//   a8 is the CPU build's weight for the alpha the readback decodes from a6 = a8 >> 2 (both
//   encodings; a6 0 and 1 decode to 0, a hole);
// - colour: the RGB5A3 copy keeps 5-bit colour only where the EFB alpha is >= 0xE0 (4-bit below),
//   so a full-screen alpha-only quad first sets the EFB alpha to 255 where that weight is > 0 and
//   to 0 elsewhere (TEV compare on the CI8 copy). The copy is then gxDsA3dFeedBlock's texel bit for
//   bit where the alpha is > 0, and transparent (alpha 0, colour unused) at the holes. Not RGB565:
//   its 6-bit green samples as (g6 << 2) | (g6 >> 4), not RGB5A3's 5-bit expansion, which changes
//   the 3D layer's blends. Like gxDsA3dRenderGeomTex, the colour lands in s_3dScratch and the CPU
//   moves it into s_3d (Dolphin keeps the EFB's 6-bit colour in its GPU-side copy of a texture an
//   EFB copy wrote); -DDSA_GXTEX_DIRECTCOPY copies straight into s_3d.texData.
// Frames whose uncovered pixels decode to something other than the EFB (cover mode with a clear
// image, or with a clear fragment of alpha > 0 that the pass did not fog itself) keep the CPU bakes.
static bool gxDsA3dGpuTexBegin(bool tAlpha)
{
	const u32 needed = (u32)k3dW * k3dTexH * gxDsBScrArea();
	const bool fresh = s_3dAlphaTexDataCap < needed || s_3dAlphaSx != s_hx || s_3dAlphaSy != s_hy;
	if (!gxDsBEnsureCap(&s_3dAlphaTexData, &s_3dAlphaTexDataCap, needed)) return false;
	if (fresh) {
		u8 *const pad = (u8 *)s_3dAlphaTexData + (u32)k3dW * k3dH * s_hx * s_hy;
		const u32 padBytes = (u32)k3dW * (k3dTexH - k3dH) * s_hx * s_hy;
		memset(pad, 0, padBytes);   // padding rows: alpha 0 (never copied into)
		DCFlushRange(pad, padBytes);
	}
	s_3dAlphaSx = (u8)s_hx; s_3dAlphaSy = (u8)s_hy;
	static bool s_tlutInit;
	if (!s_tlutInit) {
		for (int k = 0; k < 2; ++k) {
			for (int i = 0; i < 256; ++i) {
				const int a6 = i >> 2;
				// gxDsEngineA3dReadback's decode (tAlpha, then fog alpha), then gxDsA3dEnsureAlphaTex's weight
				const int a = k == 0 ? (a6 == 63 ? 31 : a6 >= 2 ? (a6 >> 1) - 1 : 0) : a6 >> 1;
				const u8 w = a ? (u8)((unsigned)(a + 1) * 255 / 32) : 0;
				s_3dAlphaTlutData[k][i] = (u16)((w << 8) | w);   // IA8: alpha and intensity both the weight
			}
			GX_InitTlutObj(&s_3dAlphaTlut[k], s_3dAlphaTlutData[k], GX_TL_IA8, 256);
		}
		DCFlushRange(s_3dAlphaTlutData, sizeof(s_3dAlphaTlutData));
		s_tlutInit = true;
	}
	s_3dAlphaValid = false;
	s_3dAlphaTlutK = tAlpha ? 0 : 1;
	return true;
}

// In the readback's GX sequence, right after the pass and its RGBA8 copy (EFB still RGBA6).
// direct (mode gpu, step 6): the colour goes straight into s_3d.texData, so no CPU move and no
// wait; exact on hardware, but Dolphin samples its own 6-bit GPU-side copy (see gxDsA3dRenderGeomTex).
static void gxDsA3dGpuTexCopy(bool direct)
{
	const u32 cb16 = (u32)k3dW * k3dH * sizeof(u16) * s_hx * s_hy;
	gxDsBCopyDst(GX_CTF_A8);
	DCFlushRange(s_3dAlphaTexData, cb16 / 2);
	GX_CopyTex(s_3dAlphaTexData, GX_FALSE);
	GX_PixModeSync();
	GX_InitTexObjCI(&s_3dAlphaTexObj, s_3dAlphaTexData, k3dW * s_hx, k3dTexH * s_hy, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, k3dAlphaTlutSlot);
	GX_InitTexObjFilterMode(&s_3dAlphaTexObj, GX_NEAR, GX_NEAR);
#ifndef DSA_A3DGPU_MUTATE_NOPRES
	// EFB alpha = (weight > 0) ? 255 : 0, colour untouched.
	gxLoadTlut(&s_3dAlphaTlut[s_3dAlphaTlutK], k3dAlphaTlutSlot);
	GX_InvalidateTexAll();
	GX_SetColorUpdate(GX_FALSE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetTevColor(GX_TEVREG0, (GXColor){ 0, 0, 0, 255 });
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_TEXA, GX_CA_ZERO, GX_CA_A0, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	gxDsBDrawQuad(&s_3dAlphaTexObj, 0, 0, (f32)kDsBScreenW, (f32)kDsBScreenH, 0.0f, 0.0f, 1.0f, (f32)k3dH / (f32)k3dTexH);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);   // gxDsBSetup2DState's
	s_tevK = -2;
#endif
	gxDsBCopyDst(GX_TF_RGB5A3);
#ifdef DSA_GXTEX_DIRECTCOPY
	direct = true;
#endif
	void *const dst = direct ? s_3d.texData : (void *)s_3dScratch;
	DCFlushRange(dst, cb16);
	GX_CopyTex(dst, GX_FALSE);
}

// After the readback's decode (GX_DrawDone passed): s_3d's texels into place, the alpha texture keyed.
// direct (mode gpu): no wait happened and the copy is already in s_3d; only the keys are set.
static void gxDsA3dGpuTexEnd(bool direct)
{
#ifndef DSA_GXTEX_DIRECTCOPY
	if (!direct) gxDsA3dMoveCopy(s_3d.texData, s_3dScratch, (u32)k3dW * k3dH * sizeof(u16));   // (gxDsA3dFeedEnd stamps the padding)
#else
	(void)direct;
#endif
	s_3dAlphaCi = true;
	s_3dAlphaSeq = s_3dFeedKey;
	s_3dAlphaValid = true;
#ifdef DSA_A3DGPU_VERIFY
	// Every texel against what the CPU bakes would have written (gxDsA3dFeedBlock's s_3d texel from
	// s_3dLinear, gxDsA3dEnsureAlphaTex's weight from gfx3d_convertedScreen); a hole only needs the
	// GPU texel's alpha to be 0.
	static u32 s_vN, s_vBadN, s_vC, s_vA;
	DCInvalidateRange(s_3dAlphaTexData, (u32)k3dW * k3dH);
#ifdef DSA_GXTEX_DIRECTCOPY
	DCInvalidateRange(s_3d.texData, (u32)k3dW * k3dH * sizeof(u16));
#endif
	u32 bc = 0, ba = 0, first = ~0u;
	const u16 *tex = (const u16 *)s_3d.texData;
	const u8 *at = (const u8 *)s_3dAlphaTexData;
	for (int y = 0; y < k3dH; ++y)
		for (int x = 0; x < k3dW; ++x) {
			const u16 v = s_3dLinear[y * k3dW + x];
			const u16 g = tex[((y >> 2) * (k3dW >> 2) + (x >> 2)) * 16 + (y & 3) * 4 + (x & 3)];
			const bool okc = (v & 0x8000) ? g == gxPackRGB5A3Opaque(gxExtractBGR555(v)) : !(g & 0xF000);
			const u8 c0 = gfx3d_convertedScreen[((size_t)y * k3dW + x) * 4];
			const u8 w = c0 ? (u8)(((unsigned)c0 + 1) * 255 / 32) : 0;
			const u8 a8 = at[((y >> 2) * (k3dW >> 3) + (x >> 3)) * 32 + (y & 3) * 8 + (x & 7)];
			const bool oka = (u8)s_3dAlphaTlutData[s_3dAlphaTlutK][a8] == w;
			if (!okc) ++bc;
			if (!oka) ++ba;
			if ((!okc || !oka) && first == ~0u) first = (u32)(y * k3dW + x);
		}
	++s_vN; s_vC += bc; s_vA += ba; s_vBadN += (bc || ba);
	if (bc || ba)
		harness_profile_emitf("a3dgpuv bad frame cbad=%u abad=%u first=%u,%u", (unsigned)bc, (unsigned)ba,
		                      (unsigned)(first % k3dW), (unsigned)(first / k3dW));
	if ((s_vN & 63) == 1)
		harness_profile_emitf("a3dgpuv n=%u badframes=%u cbad=%u abad=%u", (unsigned)s_vN, (unsigned)s_vBadN, (unsigned)s_vC, (unsigned)s_vA);
#endif
}

// docs/3d-alpha-gx.md step 4 (§5.2, mode "wait"; the setting's "cpu"): the per-line flags of a
// gxDsA3dGpuTexCopy frame from its A8 copy (after the GX_DrawDone; tiled I8, 8x4 blocks of 32
// bytes) instead of the RGBA8 readback's decode. a6 = a8 >> 2 decodes as there (s_3dAlphaTlutK
// 0: transalpha, 1: fog alpha): 0 (a hole, also the cover-mode background, whose fragment
// alpha is 0 on these frames) for a6 < 4 / < 2, 31 for a6 63 / >= 62, a translucent 1..30 between.
static void gxDsA3dFlagsFromAlpha()
{
	DCInvalidateRange(s_3dAlphaTexData, (u32)k3dW * k3dH);
	const u32 holeLim = s_3dAlphaTlutK == 0 ? 16 : 8;
	const u32 opq = s_3dAlphaTlutK == 0 ? 0xFCFCFCFCu : 0xF8F8F8F8u;   // all four bytes decode to 31
	const u32 *w = (const u32 *)s_3dAlphaTexData;
	for (int by = 0; by < k3dH; by += 4) {
		u8 trans[4] = { 0, 0, 0, 0 }, hole[4] = { 0, 0, 0, 0 };
		for (int b = 0; b < k3dW / 8; ++b)
			for (int r = 0; r < 4; ++r)
				for (int j = 0; j < 2; ++j) {
					const u32 v = *w++;
					if ((v & opq) == opq) continue;
					for (int sh = 0; sh < 32; sh += 8) {
						const u32 a8 = (v >> sh) & 0xFF;
						if (a8 < holeLim) hole[r] = 1;
						else if ((a8 & opq & 0xFF) != (opq & 0xFF)) trans[r] = 1;
					}
				}
		for (int r = 0; r < 4; ++r) {
#ifdef DSA_A3DWAIT_MUTATE_NOTRANS
			trans[r] = 0;   // mutation test: translucent texels go unnoticed (the verify build must fail)
#endif
			s_3dLineTrans[by + r] = trans[r];
			s_3dLineHole[by + r] = hole[r];
		}
	}
}

// Task sm64s-early (gx_ds_3d_render.h): the texture-form pass (gxDsA3dRenderGeomTex) of the 3D
// frame VBlank end just latched, drawn now instead of at line 191 of the next frame, so the GPU
// renders it while the CPU emulates that frame. At line 191 the compositor waited for the whole
// pass (GX_DrawDone, zone gxwait: 4.4 ms per 3D frame on a real Wii in SM64DS's slow stage, which
// Dolphin's threaded GPU shows as 0.4). Only after a texture-mode compositor frame (the 2D layout
// rarely changes between two frames) and in GxFast, where the pass is a replayable recording:
// the compositor takes the copy when the recording (gen), the s_3d background (bake) and the
// pixel format (holes) are still those drawn here -- the same GX stream over the same inputs,
// so the same texels, the a3dgeomtex repeat-frame argument -- and otherwise draws the pass
// itself as before (a wasted GPU pass, nothing else). The pass's preamble is the compositor's
// (gxDsBSetup2DState, then the same calls), the EFB corner is left cleared in the present's
// format like gxDsEngineA3dReadback leaves it, and the fence covers the recording, the 3D
// buffers and s_3d (g_gxFence3d: gxDsA3dWaitPass, the next Prepare). It is not
// s_fenceTok, so a frame that only samples its copy, later in the same FIFO, does not wait for it.
// The live 3D state the recording reads (fog table, enables) is sampled at VBlank end, when
// rasterize.cpp renders it too, rather than at line 191.
void gxDsEngineA3dEarlyTex()
{
#if !defined(GXDS_FORCE_CPU) && !defined(DSA_GXTEX_DIRECTCOPY) && !defined(DSA_GXGEOM_A3DDIAG) && !defined(DSA_EARLYTEX_OFF)
	s_3dEarly.valid = false;
	if (!s_3dEarlyWant || !s_initDone || !gxRenderModeIsFast() || s_inVidLock || vidmutex == LWP_MUTEX_NULL) return;
	if (!s_3d.valid || !s_3dGx.texData || !s_3dScratch) return;
	if (!gxDs3dGeomFrameSupported() || gxDs3dGeomFrameNeedsAlpha()) return;   // the compositor's gate (pzGate)
	gxDsAPickScale();
	const u32 cb = (u32)k3dW * k3dH * sizeof(u16) * s_hx * s_hy;
	if (s_3dGxDirect) {
		if (!gxDsA3dInitGeomTexBuf(s_3dGxBack)) { s_3dEarlyWant = false; return; }
	} else if (s_3dEarlyArea < gxDsBScrArea()) {
		gxDsA3dWaitPass();
		free(s_3dEarlyBuf);
		s_3dEarlyArea = gxDsBScrArea();
		s_3dEarlyBuf = (u16 *)memalign(32, (size_t)k3dW * k3dH * sizeof(u16) * s_3dEarlyArea);
		if (!s_3dEarlyBuf) { s_3dEarlyArea = 0; s_3dEarlyWant = false; return; }
	}
	// Task gxtex-direct: on hardware straight into the s_3dGx buffer nothing samples.
	void *const dst = s_3dGxDirect ? s_3dGxBack.texData : (void *)s_3dEarlyBuf;
	PZ_SUB_SCOPE(PZ_2DA_3DGEOMTEX);
	bool holes = false;
	for (int y = 0; y < k3dH && !holes; ++y) holes = s_3dLineHole[y] != 0;
#ifdef DSA_GXTEX_MUTATE_RGB8
	holes = false;
#endif
	gxFenceWait(s_fenceTok);
	gxDsA3dWaitPass();   // (one of the two is the later) the recording below may rewrite s_dl, which the GPU may still read
	{ PR_WAIT(PRW_VIDLOCK); LWP_MutexLock(vidmutex); }
	PR_GPU_BEGIN();
	gxDsBSetup2DState();
	s_tevK = -1;
	const bool rgba6 = holes || gxDs3dGeomFrameIds();
	gxDs3dSetPassRgba6(rgba6, holes ? 0 : 255);
	if (rgba6) GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	s_tevK = -1;
	gxDsA3dDrawBand(s_3d, 0, 0, k3dH);
	gxDsA3dGeomDraw();
	u32 gen = 0;
	const bool keyed = gxDs3dFastReplayGen(&gen);   // false: the recording overflowed (drawn directly)
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDsBCopySrc();
	gxDsBCopyDst(GX_TF_RGB5A3);
	DCInvalidateRange(dst, cb);   // no dirty line may be written back over the copy
	gxDsZClearOnCopy();
	GX_CopyTex(dst, rgba6 ? GX_FALSE : GX_TRUE);   // clear: the corner must not ghost under draw_thread
	GX_PixModeSync();
	if (rgba6) {
		// The RGBA6 pass is cleared by a second copy once the format is back (as the readback's):
		// an I4 copy into s_3dScratch, whose every user rewrites it after gxDsA3dWaitPass (at 2x still smaller).
		GX_SetPixelFmt(rmode->aa ? GX_PF_RGB565_Z16 : GX_PF_RGB8_Z24, GX_ZC_LINEAR);   // main.cpp InitVideo's choice
		const u32 cbClr = (u32)k3dW * k3dH / 2 * s_hx * s_hy;
		gxDsBCopyDst(GX_TF_I4);
		DCFlushRange(s_3dScratch, cbClr);
		gxDsZClearOnCopy();
		GX_CopyTex(s_3dScratch, GX_TRUE);
		GX_PixModeSync();
	}
	PR_GPU_TAG(PRG_COPY3D);
	g_gxFence3d = gxFenceIssue();
	GX_InvalidateTexAll();
	GxRestorePresentState();
	LWP_MutexUnlock(vidmutex);
	s_3dEarly.valid = keyed;
	s_3dEarly.gen = gen; s_3dEarly.bake = s_3dBakeGen; s_3dEarly.holes = holes;
#endif
}

// Task P1-6a-flicker (gx_ds_3d_render.h): a deferred GxFast raster resolved by the GX
// geometry pass instead of rasterize.cpp. Each 3D frame is shown on two 60 Hz frames, and a
// compositor bail (`midframewrite`: SM64DS gameplay, every other frame) used to show the CPU
// raster on one of them and the GX overlay on the other. Rendered like the texture form
// (gxDsA3dRenderGeomTex) over a flat clear-colour background, copied out as RGB5A3 and
// written into gfx3d_convertedScreen in the raster's layout. Per pixel that is what the
// overlay shows: the final copy is RGB5A3 too, so both keep the top 5 bits of the same EFB
// colour, and a translucent frame (clear alpha 31, gxDs3dFrameGate) blends over the clear
// colour in both. Alpha: a polygon pixel is 31 (opaque polygons, or anything over a 31
// clear); with clear alpha < 31 (opaque polygons only) the pass runs in RGBA6 over an
// alpha-0 background, so the copy's opaque bit is the coverage and uncovered pixels get the
// exact clear fragment. Not exact (the GX pass's own GxFast error), so GxFast only; nothing
// else ever defers the raster.
// Task clearimage: with a rear-plane clear image the uncovered pixels are its per-pixel
// fragments (gxDs3dClearImage), so the pass always runs over the alpha-0 background, except
// with translucent polygons (every texel opaque then, gxDs3dFrameGate), which blend over the
// image drawn as the background (gxDs3dClearImageTex).
// docs/3d-alpha-gx.md step 4: a frame the scan resolves with the GPU textures (gpuTex) skips the
// RGBA8 copy and its decode: the line flags come from the A8 copy (gxDsA3dFlagsFromAlpha),
// s_3dLinear is left to gxDsA3dLinearFromTex, and *lazy tells gfx3d_ensureRendered that
// gfx3d_convertedScreen was not written, so the raster stays deferred and its first reader
// (GetLineData, a VRAM remap, a non-VBlank flush, a savestate save) runs this again in full.
// -DDSA_A3DWAIT_OFF: the old full readback; -DDSA_A3DWAIT_VERIFY: both, flags and s_3dLinear compared.
// docs/3d-alpha-gx.md step 6, mode gpu (gxA3dMode, §5.3): such a frame does not wait at all. The
// colour copy goes straight into s_3d (gxDsA3dGpuTexCopy), every line is flagged translucent with
// holes (the band plan then takes the two-pass draw wherever a 2nd target is under the 3D, and
// never treats a band as covered), and s_3dTexFence makes the one CPU reader of the copy
// (gxDsA3dLinearFromTex, for a fade bake) wait for it. -DDSA_A3DGPU_MUTATE_NOTRANS: mode gpu
// flags no line translucent (a mutation; must change the output).
// Would the readback below work now? (gfx3d_vramRemapBarrier. A clear image can still refuse: no.)
bool gxDsEngineA3dReadbackOk()
{
#if defined(GXDS_FORCE_CPU) || defined(DSA_RASTER_NOGXREADBACK) || defined(DSA_REMAP_MUTATE_READBACK)
	return false;
#else
	return gxRenderModeIsFast() && vidmutex != LWP_MUTEX_NULL && !gfx3d.enableClearImage && GXDS_API(RenderInit)() &&
	       gxDs3dGeomFrameSupported() && gxDsA3dScratch();
#endif
}

bool gxDsEngineA3dReadback(bool *lazy)
{
	*lazy = false;
#ifdef GXDS_FORCE_CPU
	return false;
#else
	if (!gxRenderModeIsFast() || s_inVidLock || vidmutex == LWP_MUTEX_NULL) return false;
	if (!GXDS_API(RenderInit)() || !gxDs3dGeomFrameSupported()) return false;
	const u32 cb = (u32)k3dW * k3dH * sizeof(u16);
	if (!gxDsA3dScratch()) return false;
	const u32 cc = gfx3d_rasterClearColor();
	const u8 ca = (u8)((cc >> 16) & 0x1F);
	const u8 c5[3] = { (u8)(cc & 0x1F), (u8)((cc >> 5) & 0x1F), (u8)((cc >> 10) & 0x1F) };   // r, g, b
	const u16 *ci = gxDs3dClearImage(NULL);
	GXTexObj *ciTex = ci && gxDs3dGeomFrameHasTranslucent() ? gxDs3dClearImageTex() : NULL;
	if (ci && gxDs3dGeomFrameHasTranslucent() && !ciTex) return false;
	// Task trans-blendclear: translucent polygons that leave alpha < 31 (gxDs3dGeomFrameTransAlpha)
	// blend over the clear colour of its own alpha, or over alpha 0 (clear alpha 0, the image's
	// holes: cover mode, which the pass pre-fills, gxDs3dTransPrefill).
	const bool tAlpha = gxDs3dGeomFrameTransAlpha();
	const bool cover = ci ? !ciTex || tAlpha : tAlpha ? ca == 0 : ca != 31;
	// Task fog-edge: a frame whose fog pass writes alpha (gxDs3dGeomFrameNeedsAlpha) runs in
	// RGBA6 and is copied as RGBA8 (s_3dRbAlpha): colour = the EFB's 6 bits, alpha = a6 >> 1
	// (the pass writes 2 a' + 1, opaque polygons 63); in cover mode a6 == 0 is uncovered.
	// tAlpha frames: a6 = 2 (a + 1) for 0 < a < 31 (see gxDs3dGeomFrameTransAlpha).
	const bool alphaRb = gxDs3dGeomFrameNeedsAlpha();
	const u32 cb32 = (u32)k3dW * k3dH * 4;
	u8 cfrag[4];   // the uncovered pixels' fragment (fogged on the CPU when the CPU fogs it)
	gxDs3dClearFrag(cfrag);
	const bool fill = cover && (ci || (cfrag[0] && !gxDs3dClearFragInPass()));   // the CPU puts it in
	// The RGBA8 buffer is needed unless this frame takes the GPU textures (mode wait); a frame that
	// will need it allocates it here, before any state is touched, so a failed allocation bails cleanly.
#if defined(DSA_A3DWAIT_OFF) || defined(DSA_A3DWAIT_VERIFY)
	const bool rgbaLikely = alphaRb;
#else
	const bool rgbaLikely = alphaRb && (!s_3dFeed || fill);
#endif
	if (rgbaLikely && !s_3dRbAlpha) s_3dRbAlpha = (u8 *)memalign(32, cb32);
	if (rgbaLikely && !s_3dRbAlpha) return false;
#ifdef DSA_RASTERSKIP_STATS
	const u64 stT0 = gettime();
	u64 stW0 = stT0, stW1 = stT0;
#endif

	// gx_hires.h: the compositor's scale (s_hx, s_hy) only where the texels stay on the GPU, i.e. mode gpu below
#if !defined(DSA_A3DWAIT_OFF) && !defined(DSA_A3DWAIT_VERIFY) && !defined(DSA_A3DGPU_VERIFY)
	const bool hiOk = s_3dFeed && alphaRb && !fill && gxA3dMode() == A3dMode::Gpu;
#else
	const bool hiOk = false;
#endif
	struct ScaleBack {
		const int x, y;
		ScaleBack() : x(s_hx), y(s_hy) {}
		~ScaleBack() { s_hx = x; s_hy = y; }
	} scaleBack;
	if (!hiOk) s_hx = s_hy = 1;
	gxFenceWait(s_fenceTok);   // Task gpu-overlap: the pass below may re-record s_dl, which the GPU may still read
	gxDsA3dWaitPass();
	const bool feed = s_3dFeed && gxDsA3dFeedBegin();   // after the wait: s_3d's texels are rewritten below
	// docs/3d-alpha-gx.md step 3: s_3d and the alpha texture from the EFB (gxDsA3dGpuTexBegin).
	const bool gpuTex = feed && alphaRb && !fill && gxDsA3dGpuTexBegin(tAlpha);
	if (!gpuTex) s_hx = s_hy = 1;   // (no memory for the alpha texture)
#if !defined(DSA_A3DWAIT_OFF) && !defined(DSA_A3DWAIT_VERIFY) && !defined(DSA_A3DGPU_VERIFY)
	const bool gpuMode = gpuTex && gxA3dMode() == A3dMode::Gpu;   // mode gpu (step 6)
#else
	const bool gpuMode = false;
#endif
#ifndef DSA_A3DWAIT_OFF
	const bool wait = gpuTex && !gpuMode;   // mode wait (step 4)
#else
	const bool wait = false;
#endif
#ifdef DSA_A3DWAIT_VERIFY
	const bool rgba = true;
#else
	const bool rgba = !wait && !gpuMode;   // the RGBA8 copy and its decode into gfx3d_convertedScreen
#endif
	// docs/3d-alpha-gx.md §6: mode-wait and mode-gpu frames never touch s_3dRbAlpha (192 KB of MEM1), so it is
	// freed on them and allocated again only when a frame needs the RGBA8 readback (a lazy fill,
	// or a frame the GPU textures can't take).
	if (alphaRb && rgba && !s_3dRbAlpha) s_3dRbAlpha = (u8 *)memalign(32, cb32);
	if (!rgba && s_3dRbAlpha) { free(s_3dRbAlpha); s_3dRbAlpha = NULL; }
	// (GPU-texture setup failed AND this allocation failed: no RGBA8 copy, the frame keeps a stale raster)
	const bool rgbaOk = rgba && s_3dRbAlpha;
	{ PR_WAIT(PRW_VIDLOCK); LWP_MutexLock(vidmutex); }
	PR_GPU_BEGIN();
	gxDsBSetup2DState();
	const bool rgba6 = cover || alphaRb || gxDs3dGeomFrameIds();
	if (rgba6) GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
	gxDs3dSetPassRgba6(rgba6, cover ? 0 : (tAlpha && !ciTex && ca != 31) ? (u8)(8 * (ca + 1)) : 255);
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
	// Background: the clear colour (the overlay's clear-only BG0 texel), or alpha 0 for coverage.
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetNumTexGens(0);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	if (ciTex) {
		gxDsBSetup2DState();   // textured, GX_REPLACE
		GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
		s_tevK = -1;
		GX_InvalidateTexAll();   // gxDs3dClearImageTex may have rewritten it
		gxDsBDrawQuad(ciTex, 0, 0, (f32)kDsBScreenW, (f32)kDsBScreenH, 0.0f, 0.0f, 1.0f, (f32)k3dH / (f32)k3dTexH);
	} else {
		// tAlpha: the clear fragment's 6-bit colour and alpha exactly as the RGBA6 EFB keeps them
		const u8 r = tAlpha ? (u8)(GFX3D_5TO6(c5[0]) << 2) : (u8)((c5[0] << 3) | (c5[0] >> 2)),
		         g = tAlpha ? (u8)(GFX3D_5TO6(c5[1]) << 2) : (u8)((c5[1] << 3) | (c5[1] >> 2)),
		         b = tAlpha ? (u8)(GFX3D_5TO6(c5[2]) << 2) : (u8)((c5[2] << 3) | (c5[2] >> 2)),
		         a = cover ? 0 : (tAlpha && ca != 31) ? (u8)(8 * (ca + 1)) : 255;
		GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
			GX_Position2f32(0, 0);                                   GX_Color4u8(r, g, b, a);
			GX_Position2f32((f32)kDsBScreenW, 0);                    GX_Color4u8(r, g, b, a);
			GX_Position2f32((f32)kDsBScreenW, (f32)kDsBScreenH);     GX_Color4u8(r, g, b, a);
			GX_Position2f32(0, (f32)kDsBScreenH);                    GX_Color4u8(r, g, b, a);
		GX_End();
	}
	gxDsBSetup2DState();
	gxDsA3dGeomDraw();
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDsBCopySrc();
	if (alphaRb) {
		if (rgbaOk) {
			gxDsBCopyDst(GX_TF_RGBA8);
			DCFlushRange(s_3dRbAlpha, cb32);
			GX_CopyTex(s_3dRbAlpha, GX_FALSE);   // cleared by the second copy below
		}
		if (gpuTex) gxDsA3dGpuTexCopy(gpuMode);
		GX_PixModeSync();
#ifdef DSA_RASTERSKIP_STATS
		stW0 = gettime();
#endif
		if (!gpuMode) { PZ_SUB_SCOPE(PZ_GX_WAIT); PR_WAIT(PRW_DRAWDONE); GX_DrawDone(); }
#ifdef DSA_RASTERSKIP_STATS
		stW1 = gettime();
#endif
		if (rgbaOk) DCInvalidateRange(s_3dRbAlpha, cb32);
		// RGBA8, 4x4 texel blocks of 64 bytes: 16 (A, R) pairs, then 16 (G, B) pairs.
		const u8 *t = s_3dRbAlpha;
		for (int by = 0; by < (rgbaOk ? k3dH : 0); by += 4)
			for (int bx = 0; bx < k3dW; bx += 4, t += 64) {
				for (int j = 0; j < 16; ++j) {
					const int y = by + (j >> 2), x = bx + (j & 3);
					u8 *o = gfx3d_convertedScreen + ((size_t)y * k3dW + x) * 4;
					const u8 a6 = t[2 * j] >> 2;
					if (cover && !a6) {
						if (ci) {
							const u16 c = ci[y * k3dW + x];
							o[0] = (c & 0x8000) ? 31 : 0;
							o[1] = (u8)GFX3D_5TO6((c >> 10) & 0x1F);
							o[2] = (u8)GFX3D_5TO6((c >> 5) & 0x1F);
							o[3] = (u8)GFX3D_5TO6(c & 0x1F);
						} else {
							memcpy(o, cfrag, 4);
						}
						continue;
					}
					o[0] = !tAlpha ? a6 >> 1 : a6 == 63 ? 31 : a6 >= 2 ? (a6 >> 1) - 1 : 0;
					o[1] = t[32 + 2 * j + 1] >> 2;
					o[2] = t[32 + 2 * j] >> 2;
					o[3] = t[2 * j + 1] >> 2;
				}
				if (feed) gxDsA3dFeedBlock(bx, by, !gpuTex);
			}
#ifdef DSA_A3DWAIT_VERIFY
		u8 vT[k3dH], vH[k3dH];
		if (wait) { memcpy(vT, s_3dLineTrans, sizeof(vT)); memcpy(vH, s_3dLineHole, sizeof(vH)); }
#endif
		if (wait) gxDsA3dFlagsFromAlpha();
		if (gpuMode) {
#ifndef DSA_A3DGPU_MUTATE_NOTRANS
			memset(s_3dLineTrans, 1, sizeof(s_3dLineTrans));
#endif
			memset(s_3dLineHole, 1, sizeof(s_3dLineHole));
		}
		if (gpuTex) gxDsA3dGpuTexEnd(gpuMode);
#ifdef DSA_A3DWAIT_VERIFY
		if (wait) {
			// The A8 scan's flags against the decode's, and gxDsA3dLinearFromTex against the decoded s_3dLinear.
			static u32 s_wN, s_wBadN, s_wTrans, s_wLinBad;
			static u16 *s_wLin;
			if (!s_wLin) s_wLin = (u16 *)malloc((size_t)k3dW * k3dH * sizeof(u16));
			u32 bf = 0, bl = 0, tl = 0;
			for (int y = 0; y < k3dH; ++y) { bf += vT[y] != s_3dLineTrans[y] || vH[y] != s_3dLineHole[y]; tl += vT[y]; }
			if (s_wLin) {
				gxDsA3dLinearFromTex(s_wLin);
				for (int i = 0; i < k3dW * k3dH; ++i) bl += s_wLin[i] != s_3dLinear[i];
			}
			++s_wN; s_wBadN += (bf || bl); s_wTrans += tl != 0; s_wLinBad += bl;
			if (bf || bl) harness_profile_emitf("a3dwaitv bad frame lines=%u lin=%u", (unsigned)bf, (unsigned)bl);
			if ((s_wN & 63) == 1)
				harness_profile_emitf("a3dwaitv n=%u badframes=%u transframes=%u linbad=%u", (unsigned)s_wN, (unsigned)s_wBadN, (unsigned)s_wTrans, (unsigned)s_wLinBad);
		}
#endif
	} else {
		gxDsBCopyDst(GX_TF_RGB5A3);
		DCFlushRange(s_3dScratch, cb);   // no dirty line may be written back over the copy
		// clear=GX_TRUE as the compositor's own copy (the corner must not ghost under draw_thread);
		// an RGBA6 pass is cleared by a second copy once the format is back.
		gxDsZClearOnCopy();
		GX_CopyTex(s_3dScratch, rgba6 ? GX_FALSE : GX_TRUE);
		GX_PixModeSync();
#ifdef DSA_RASTERSKIP_STATS
		stW0 = gettime();
#endif
		{ PZ_SUB_SCOPE(PZ_GX_WAIT); PR_WAIT(PRW_DRAWDONE); GX_DrawDone(); }
#ifdef DSA_RASTERSKIP_STATS
		stW1 = gettime();
#endif
		DCInvalidateRange(s_3dScratch, cb);
		// RGB5A3, 4x4 texel blocks; out: gfx3d_convertedScreen's (a, b, g, r) bytes, 6-bit colour.
		const u8 *cf = cfrag;
		const u16 *t = s_3dScratch;
		for (int by = 0; by < k3dH; by += 4)
			for (int bx = 0; bx < k3dW; bx += 4) {
				for (int y = by; y < by + 4; ++y) {
					u8 *o = gfx3d_convertedScreen + ((size_t)y * k3dW + bx) * 4;
					for (int x = 0; x < 4; ++x, ++t, o += 4) {
						const u16 v = *t;
						if (!(v & 0x8000)) {
							if (ci) {
								// the clear image's own fragment, RGB15TO6665(col, 31 * (col >> 15))
								const u16 c = ci[y * k3dW + bx + x];
								o[0] = (c & 0x8000) ? 31 : 0;
								o[1] = (u8)GFX3D_5TO6((c >> 10) & 0x1F);
								o[2] = (u8)GFX3D_5TO6((c >> 5) & 0x1F);
								o[3] = (u8)GFX3D_5TO6(c & 0x1F);
							} else {
								memcpy(o, cf, 4);
							}
							continue;
						}
						o[0] = 31;
						o[1] = (u8)GFX3D_5TO6(v & 0x1F);
						o[2] = (u8)GFX3D_5TO6((v >> 5) & 0x1F);
						o[3] = (u8)GFX3D_5TO6((v >> 10) & 0x1F);
					}
				}
				if (feed) gxDsA3dFeedBlock(bx, by, true);
			}
	}
	if (feed) gxDsA3dFeedEnd(gpuTex);
	if (wait || gpuMode) { s_3dLinearLazy = true; *lazy = true; }
#ifdef DSA_RASTERSKIP_STATS
	const u64 stD1 = gettime();
#endif
	if (rgba6) {
		GX_SetPixelFmt(rmode->aa ? GX_PF_RGB565_Z16 : GX_PF_RGB8_Z24, GX_ZC_LINEAR);   // main.cpp InitVideo's choice
		// Only the clear matters (nothing reads this copy's texels; every later user of s_3dScratch
		// rewrites it first), so it is an I4 copy: 24 KB written and flushed instead of 96 KB.
		const u32 cbClr = (u32)k3dW * k3dH / 2 * s_hx * s_hy;
		gxDsBCopyDst(GX_TF_I4);
		DCFlushRange(s_3dScratch, cbClr);
		gxDsZClearOnCopy();
		GX_CopyTex(s_3dScratch, GX_TRUE);
		GX_PixModeSync();
		// Task gpu-overlap: was a GX_DrawDone "before the CPU reuses s_3dScratch"; the only CPU
		// writers of s_3dScratch (gxDsA3dEnsureTex / EnsureAlphaTex) run in the compositor after
		// a wait for g_gxFence3d, so a fence is enough.
	}
	PR_GPU_TAG(PRG_COPY3D);
	s_fenceTok = g_gxFence3d = gxFenceIssue();
	if (feed) s_3dTexFence = gpuMode ? s_fenceTok : 0;   // (a later readback of the same frame leaves s_3d alone)
	GX_InvalidateTexAll();
	GxRestorePresentState();
	LWP_MutexUnlock(vidmutex);
#ifdef DSA_RASTERSKIP_STATS
	{
		GxDs3dAlphaStats &st = g_gxDs3dAlphaStats;
		st.gpuN += gpuMode;
		const int k = alphaRb;
		++st.rbN[k];
		st.rbScan[k] += s_3dFeed;
		st.gtexN += gpuTex;
		st.waitN += wait;
		st.rbUs[k] += ticks_to_microsecs(gettime() - stT0);
		st.rbWaitUs[k] += ticks_to_microsecs(stW1 - stW0);
		st.rbDecUs[k] += ticks_to_microsecs(stD1 - stW1);
	}
#endif
	return true;
#endif
}
#endif

// Task mbsat: every line of the frame had a saturated MASTER_BRIGHT (brighten / darken, factor >= 16;
// s_mbSatN). GPU_RenderLine writes such a line as pure white / black whatever the layers, display
// mode, forced blank, windows or 3D say (Engine A's lines 0 / 191 run the layer pass first, then the
// same fill), so the frame is that constant per line: no bail check, bake, 3D layer or composite is
// needed. One vertex-colour quad per run of equal lines, then the composite's copy and direct
// present. Not with a display capture armed (it reads the composite before MASTER_BRIGHT). Exact in
// every mode: the copy of 255 / 0 is 0x7FFF / 0 as GPU_RenderLine_MasterBrightness writes them.
// Task dispmode: also a display-off frame (gxDsBOffFrame); `lineV` = each line's grey level, an
// 8-bit expansion of a 5-bit value (c << 3 | c >> 2), which the RGB5A3 copy turns back into c.
static bool gxDsBConstFrame(const u8 *lineV, u16 off)
{
	if (!GXDS_SCREEN.gpu || GXDS_SCREEN.offset != off)
		return false;
#if GXDS_CORE == 0
	s_capReady = false;
	s_capCopySlot = -1;
	if (GXDS_SCREEN.gpu->dispCapCnt.enabled || (GXDS_SCREEN.gpu->dispCapCnt.val & 0x80000000u))
		return false;
#endif
	if (!GXDS_API(RenderInit)() || vidmutex == LWP_MUTEX_NULL)
		return false;
	{ PZ_SUB_SCOPE(PZ_VIDLOCK); PR_WAIT(PRW_VIDLOCK); LWP_MutexLock(vidmutex); }
	PR_GPU_BEGIN();
#if GXDS_CORE == 0
	s_inVidLock = true;
#endif
	gxDsBSetup2DState();
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetNumTexGens(0);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	for (int y0 = 0; y0 < kDsBScreenH; ) {
		int y1 = y0 + 1;
		while (y1 < kDsBScreenH && lineV[y1] == lineV[y0]) ++y1;
		const u8 v = lineV[y0];
		GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
			GX_Position2f32(0, (f32)y0);                    GX_Color4u8(v, v, v, 255);
			GX_Position2f32((f32)kDsBScreenW, (f32)y0);     GX_Color4u8(v, v, v, 255);
			GX_Position2f32((f32)kDsBScreenW, (f32)y1);     GX_Color4u8(v, v, v, 255);
			GX_Position2f32(0, (f32)y1);                    GX_Color4u8(v, v, v, 255);
		GX_End();
		y0 = y1;
	}
	s_tevK = -2;   // stage 0 wiring left non-standard -- force a resync next use
	// The composite's copy (see the end of gxDsBRenderFrameImpl).
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDsBCopySrc();
	gxDsBCopyDst(GX_TF_RGB5A3);
	PZ_SUB_SCOPE(PZ_EFB_COPY);
	const int slot = GXDS_SCREEN.offset ? 1 : 0;
	gxDsBPickCopyBuf();
	gxDsPresentReleaseBuffer(s_copyBackBuf, slot);
	gxDsZClearOnCopy();
	GX_CopyTex(s_copyBackBuf, GX_TRUE);
	GX_PixModeSync();
#ifndef DSP_MUTATE_NOINV
	GX_InvalidateTexAll();   // draw_thread presents this buffer next: no texel of its last content may be left in TMEM
#endif
	PR_GPU_TAG(GXDS_CORE == 0 ? PRG_2DA : PRG_2DB);
	s_fenceTok = gxFenceIssue();
	GxRestorePresentState();
#if GXDS_CORE == 0
	s_inVidLock = false;
#endif
	LWP_MutexUnlock(vidmutex);
	gxDsPresentSet(slot, s_copyBackBuf, s_fenceTok);
	g_gxDsHiSet[slot] = kGxDsHiNone;
	return true;
}

static bool gxDsBSatFrame()
{
	u8 v[kDsBScreenH];
	for (int y = 0; y < kDsBScreenH; ++y) v[y] = (s_mbMode[y] == 1) ? 255 : 0;
	return gxDsBConstFrame(v, s_mbSatOff);
}

// Task dispmode: every line of the frame was in display mode 0 (s_frameDispOff, checked per line by
// gxDsBScanlineOutOfScope). GPU_RenderLine writes such a line as white (0x7FFF) and then applies
// MASTER_BRIGHT to it: brighten leaves white, darken by f gives fadeOutColors[f][0x7FFF], the same
// in all three channels (s_fadeDown[f][31]). Exact in every mode.
static bool gxDsBOffFrame()
{
	gxDsBInitFadeTables();
	u8 v[kDsBScreenH];
	for (int y = 0; y < kDsBScreenH; ++y) {
#ifdef DSB_MUTATE_DISPOFF   // mutation: ignore MASTER_BRIGHT (lz_c37 must then differ)
		const int c = 31;
#else
		const int c = (s_mbMode[y] == 2) ? s_fadeDown[s_mbFac[y]][31] : 31;
#endif
		v[y] = (u8)((c << 3) | (c >> 2));
	}
	return gxDsBConstFrame(v, s_frameOffset);
}

#if GXDS_CORE == 0
// Which lines show the 3D layer, and its scroll on them, as a hash (independent of how the frame
// splits into bands for other reasons).
static u32 gxDsA3dLayerSig(int bandCount, const int *bandStarts, const int *bandEnds)
{
	u32 h = 2166136261u;
	int y0 = 0, last = -2;
	for (int b = 0; b <= bandCount; ++b) {
		const GxDsBBandRegs *r = b < bandCount ? &GXDS_REGS[b] : NULL;
		const int k = !r ? -3 : (r->bg3d && (r->bgEnable & 1)) ? (int)r->hofs[0] : -1;
		if (k == last) continue;
		if (last != -2) h = (h ^ (u32)last ^ ((u32)y0 << 12) ^ ((u32)bandEnds[b - 1] << 20)) * 16777619u;
		if (r) y0 = bandStarts[b];
		last = k;
	}
	return h;
}

bool gxDsEngineA3dHoldOk()
{
#ifdef GXDS_FORCE_CPU
	return false;
#else
	GPU *gpu = GXDS_SCREEN.gpu;
	if (!s_3dShown.valid || !gpu || s_3dShown.seq != g_gfx3dRenderSeq || s_3dShown.slot != (GXDS_SCREEN.offset ? 1 : 0) ||
	    g_gxDsCapAge < k3dHoldAge || s_3dSwapAge < k3dHoldAge)
		return false;
	const _DISPCNT &d = gpu->dispx_st->dispx_DISPCNT.bits;
	return gpu->dispMode == 1 && d.BG0_3D && d.BG0_Enable && gxRenderModeIsFast();
#endif
}
#endif

#if GXDS_CORE == 0
// What every Engine A frame counts, drawn or not.
static void gxDsAFrameAges()
{
	s_3dShown.valid = false;   // set again by a frame that gets to the end
	static u8 s_lastSlot;
	const u8 curSlot = GXDS_SCREEN.offset ? 1 : 0;
	if (curSlot != s_lastSlot) s_3dSwapAge = 0; else if (s_3dSwapAge < 255) ++s_3dSwapAge;
	s_lastSlot = curSlot;
	if (g_gxDsCapAge < 255) ++g_gxDsCapAge;
	if (GXDS_SCREEN.gpu && GXDS_SCREEN.gpu->dispMode != 1) s_3dGapAge = 0;   // (such a frame may show the capture)
	if (g_gxHiMode) gxDsHiWatch();
	gxHiFrame(s_hiShown);
	s_hiShown = false;
	s_hx = s_hy = 1;
}

// At VBlank end: the 3D of the coming frame is for nobody as things stand (gfx3d_VBlankEndSignal).
bool gxDsEngineA3dHidden()
{
	return !((g_gxDsNeed >> (GXDS_SCREEN.offset ? 1 : 0)) & 1) && gxDsHides();
}
#endif

// A frame that lay on the screen not shown from its first line to its last: nothing is baked or drawn. The traces of what was
// written stay for the next drawn frame, as after a bail.
static bool gxDsHiddenFrame()
{
	if (!s_frameSawLine0 || !gxDsHiddenLines(0, kDsBScreenH)) return false;
#if GXDS_CORE == 0
	gxDsAFrameAges();
	if (!s_frameOutOfScope && !s_frameDispOff && !s_lzDataHit) {   // (the frames whose bands are looked at)
		bool any3d = false;
		const int n = GXDS_PLAN.bands.boundaryCount();
		for (int b = 0; b <= n && b < GX_DSB_MAX_BAND_REGS; ++b) any3d |= GXDS_REGS[b].bg3d && (GXDS_REGS[b].bgEnable & 1);
		if (!any3d) s_3dGapAge = 0; else if (s_3dGapAge < 255) ++s_3dGapAge;
	}
#endif
	g_gxDsPresentPending[GXDS_SCREEN.offset ? 1 : 0] = NULL;
	GXDS_PLAN.bands.beginFrame();
	s_frameSawLine0 = false;
	s_frameOutOfScope = true;
	return true;
}

static bool gxDsBRenderFrameImpl()
{
#if GXDS_CORE == 0
	const auto shown = s_3dShown;
	gxDsAFrameAges();
#else
	s_hx = s_hy = 1;
#endif
	// Task gpu-overlap: last frame's draws of this engine may still be reading the textures the
	// bakes below rewrite: each of those waits first (gxDsBWaitLast, gxDsA3dWaitPass). Waiting here
	// cost Spirit Tracks' in-between frames 1.2 ms: they come up while the GPU is still busy with the
	// 3D picture of the frame before, and mostly rewrite nothing.
	s_lastTok = s_fenceTok;
	// Whatever happens below, this frame's band trace is finished with here;
	// the next frame re-arms it from its own scanline 0.
	//
	// The VRAM/palette/OAM dirty bitmaps are deliberately NOT part of that
	// unconditional reset: they are cleared only on the success path at the
	// very bottom of this function. Clearing them on a bail would drop the
	// record of writes that no bake has consumed yet, leaving a cached
	// texture stale for the next frame that IS in scope. Retaining them
	// across a bail only ever costs a redundant re-bake later, never a
	// missed one -- the same "when in doubt, widen" rule
	// gx_gba_render.cpp's dependency ranges follow.
	struct BandResetter {
		~BandResetter() {
			GXDS_PLAN.bands.beginFrame();
			s_frameSawLine0 = false;
			s_frameOutOfScope = true;
		}
	} bandResetter;

#ifdef GXDS_FORCE_CPU
	return false;
#endif
	// docs/ARCHITECTURE.md "three runtime-switchable render modes": Software mode
	// bails before any GX work, uniformly across both DS engine instances (this .inc is
	// shared by Engine A and Engine B), same effect as DSA_FORCE_CPU/DSB_FORCE_CPU but
	// selectable at runtime. Must precede everything below -- no GX state may be touched.
	if (gxRenderModeIsSoftware())
		return false;
	if (gameInfo.isGBA)
		return false;
#ifdef DSB_STATS
	bool statsOk = false;
	s_dsbFrWin = s_dsbFrFade = s_dsbFrAlpha = s_dsbFrSemi = s_dsbFrMb = false;
	s_dsbFr3d = false;
	struct StatsEmit {
		bool *ok;
		~StatsEmit() {
			if (*ok) {
				++s_dsbOk;
				s_dsbWinOk += s_dsbFrWin; s_dsbFadeOk += s_dsbFrFade; s_dsbAlphaOk += s_dsbFrAlpha;
				s_dsbSemiOk += s_dsbFrSemi; s_dsbMbOk += s_dsbFrMb;
				s_dsb3dOk += s_dsbFr3d;
			} else {
				++s_dsbBail;
				for (int i = 0; i < 24; ++i) {
					if (!s_dsbWhyHist[i].why) { s_dsbWhyHist[i].why = s_dsbWhy; s_dsbWhyHist[i].n = 1; break; }
					if (!strcmp(s_dsbWhyHist[i].why, s_dsbWhy)) { ++s_dsbWhyHist[i].n; break; }
				}
			}
			if (s_dsb3dSeen) { ++s_dsb3dEnabled; s_dsb3dSeen = false; }
			if (((s_dsbOk + s_dsbBail) % 30) == 0) {
#ifdef HARNESS_PROFILE_SINK
				harness_profile_emitf(GXDS_TAG " n=%u ok=%u bail=%u affbg=%u affobj=%u win=%u fade=%u alpha=%u semi=%u mb=%u d3=%u d3en=%u dispcnt=%08x types=%04x why=%s %s",
				                      (unsigned)(s_dsbOk + s_dsbBail), (unsigned)s_dsbOk, (unsigned)s_dsbBail,
				                      (unsigned)s_dsbAffOk, (unsigned)s_dsbAffObjOk,
				                      (unsigned)s_dsbWinOk, (unsigned)s_dsbFadeOk, (unsigned)s_dsbAlphaOk,
				                      (unsigned)s_dsbSemiOk, (unsigned)s_dsbMbOk, (unsigned)s_dsb3dOk, (unsigned)s_dsb3dEnabled,
				                      (unsigned)s_dsbDispcnt, (unsigned)s_dsbTypes, s_dsbWhy, s_dsbNote);
				{
					char h[192]; int hn = 0;
					for (int i = 0; i < 24 && s_dsbWhyHist[i].why && hn < 150; ++i)
						hn += snprintf(h + hn, sizeof(h) - hn, "%s=%u ", s_dsbWhyHist[i].why, (unsigned)s_dsbWhyHist[i].n);
					harness_profile_emitf(GXDS_TAG "w n=%u capgx=%u mbsat=%u dispoff=%u mos=%04x %s", (unsigned)(s_dsbOk + s_dsbBail), (unsigned)s_dsbCapGx, (unsigned)s_dsbMbSat, (unsigned)s_dsbDispOff, (unsigned)s_dsbMosaicOr, h);
#if GXDS_CORE == 0
					{
						const u32 *c = g_gxDsCapStat;   // task ph-capgpu
						harness_profile_emitf(GXDS_TAG "cap lazy=%u drop=%u bind=%u eager=%u res mmu=%u mark=%u cpu2d=%u frame=%u remap=%u other=%u",
						                      (unsigned)c[kGxDsCapWhyN], (unsigned)c[kGxDsCapWhyN + 1], (unsigned)c[kGxDsCapWhyN + 2], (unsigned)c[kGxDsCapWhyN + 3],
						                      (unsigned)c[kGxDsCapWhyMmu], (unsigned)c[kGxDsCapWhyMark], (unsigned)c[kGxDsCapWhyCpu2d],
						                      (unsigned)c[kGxDsCapWhyFrame], (unsigned)c[kGxDsCapWhyRemap], (unsigned)c[kGxDsCapWhyOther]);
					}
#endif
				}
#ifdef DSB_ABCMP
				harness_profile_emitf(GXDS_TAG "ab n=%u exact=%u alpha=%u bad=%u firstbad=%u mn=%d mp=%d", (unsigned)(s_dsbOk + s_dsbBail),
				                      (unsigned)s_abExact, (unsigned)s_abAlpha, (unsigned)s_abBad, (unsigned)s_abFirstBad, s_abMn, s_abMp);
#endif
				u32 ot = 0, oft = 0;
				for (int i = 0; i < 128; ++i) { ot += s_dsbObjBake[i]; oft += s_dsbObjFxBake[i]; }
				harness_profile_emitf(GXDS_TAG "k n=%u bg=%u/%u/%u/%u fxbg=%u/%u/%u/%u obj=%u fxobj=%u o=%u,%u,%u,%u,%u,%u,%u,%u old_bg=%u old_obj=%u stale=%u",
				                      (unsigned)(s_dsbOk + s_dsbBail),
				                      (unsigned)s_dsbBgBake[0], (unsigned)s_dsbBgBake[1], (unsigned)s_dsbBgBake[2], (unsigned)s_dsbBgBake[3],
				                      (unsigned)s_dsbBgFxBake[0], (unsigned)s_dsbBgFxBake[1], (unsigned)s_dsbBgFxBake[2], (unsigned)s_dsbBgFxBake[3],
				                      (unsigned)ot, (unsigned)oft,
				                      (unsigned)s_dsbObjBake[0], (unsigned)s_dsbObjBake[1], (unsigned)s_dsbObjBake[2], (unsigned)s_dsbObjBake[3],
				                      (unsigned)s_dsbObjBake[4], (unsigned)s_dsbObjBake[5], (unsigned)s_dsbObjBake[6], (unsigned)s_dsbObjBake[7],
				                      (unsigned)s_dsbOldBg, (unsigned)s_dsbOldObj, (unsigned)s_dsbStale);
				{
					// task 11: texture memory. live = every cached texture currently valid, `rgb` = what the
					// same textures would occupy as pre-resolved RGB5A3 (the pre-task-11 form).
					u32 live = 0, rgb = 0, nci = 0, ntex = 0;
					for (int i = 0; i < 4; ++i) {
						const GxDsBBgPlaneCache *c[2] = { &s_bgPlane[i], &s_bgPlaneFx[i] };
						for (int k = 0; k < 2; ++k) if (c[k]->valid) { live += c[k]->texBytes; rgb += (u32)c[k]->bufW * c[k]->bufH * 2; nci += c[k]->ci; ++ntex; }
					}
					for (int i = 0; i < 128; ++i) {
						const GxDsBObjTexSlot *c[2] = { &s_objTex[i], &s_objTexFx[i] };
						for (int k = 0; k < 2; ++k) if (c[k]->valid) { live += c[k]->texBytes; rgb += (u32)c[k]->bufW * c[k]->bufH * 2; nci += c[k]->ci; ++ntex; }
					}
					harness_profile_emitf(GXDS_TAG "m tex=%u ci=%u live=%u rgb5a3equiv=%u bakes_ci=%u bakes_rgb=%u fallback=%u baked_bytes=%u baked_equiv=%u tlutloads=%u bake_us=%u tlut_only_bg=%u tlut_only_obj=%u tlut_only_us=%u",
					                      (unsigned)ntex, (unsigned)nci, (unsigned)live, (unsigned)rgb,
					                      (unsigned)s_dsbBakeCi, (unsigned)s_dsbBakeRgb, (unsigned)s_dsbBakeFallback,
					                      (unsigned)s_dsbBakedBytes, (unsigned)s_dsbBakedBytesRgbEquiv, (unsigned)s_dsbTlutLoads,
					                      (unsigned)ticks_to_microsecs(s_dsbBakeTicks),
					                      (unsigned)s_dsbTlutOnlyBg, (unsigned)s_dsbTlutOnlyObj,
					                      (unsigned)ticks_to_microsecs(s_dsbTlutOnlyTicks));
				}
#endif
			}
		}
	} statsEmit = { &statsOk };
#endif
#ifndef DSB_ABCMP
	// Task mbsat: before every bail check (dispmode, forceblank, midframewrite, bandoverflow, ...).
	if (s_frameSawLine0 && s_mbSatN == kDsBScreenH && gxDsBSatFrame()) {
#ifdef DSB_STATS
		++s_dsbMbSat;
		statsOk = true;
		s_dsbFrMb = true;
#endif
		return true;
	}
#endif
	if (!s_frameSawLine0 || s_frameOutOfScope)
		return false;
#ifndef DSB_ABCMP
	// Task dispmode: before the midframewrite / bgcntchange / capture / band checks (none of which
	// changes a white line); a frame it cannot draw (capture armed since) is the CPU's.
	if (s_frameDispOff) {
		if (!gxDsBOffFrame()) { DSB_WHY("dispmode0"); return false; }
#ifdef DSB_STATS
		++s_dsbDispOff;
		statsOk = true;
#endif
		return true;
	}
#else
	if (s_frameDispOff) { DSB_WHY("dispmode0"); return false; }
#endif
#if GXDS_LAZY_COMPILED && !defined(DSLZ_NODATABAIL)
	// Task 13j: a VRAM / palette / OAM write this engine can see landed while the visible frame was
	// in flight. The eager CPU compositor saw it only on the lines drawn after it; GX bakes the
	// frame-final data for the whole frame. That is the "inherited mid-frame VRAM write limitation"
	// (transient bad frames); the barrier already rendered the earlier lines with the old data, so
	// the exact answer is simply the CPU result.
	if (s_lzDataHit) {
#ifdef DSLZ_STATS
		++s_lzStDataBail;
#endif
		DSB_WHY("midframewrite");
		return false;
	}
#endif
	if (!GXDS_SCREEN.gpu)
		return false;
#ifndef DSB_MUTATE_BGCNTCHANGE
	// Task 2d-bails-1: the per-line `bgcntchange` check only sees enabled lines, so a BG disabled
	// for the rest of the frame can have its BGxCNT changed unseen; the planes bake the
	// frame-final value (lz_c27).
	for (int bg = 0; bg < 4; ++bg)
		if (((s_frameBgCntKnown >> bg) & 1) &&
		    (u16)(T1ReadWord((u8 *)&GXDS_SCREEN.gpu->dispx_st->dispx_BGxCNT[bg].val, 0) & 0xFFBC) != s_frameBgCnt[bg]) {
			DSB_WHY("bgcntchange");
			return false;
		}
#endif
#if GXDS_CORE == 0
	// Task gxfast-capture: the trace let an armed capture through (gxDsACaptureOnGx); re-checked
	// here against a render-mode switch since.
	s_capReady = false;
	const bool capArmed = GXDS_SCREEN.gpu->dispCapCnt.enabled || (GXDS_SCREEN.gpu->dispCapCnt.val & 0x80000000u);
	if (capArmed && !gxDsACaptureOnGx(GXDS_SCREEN.gpu)) { DSB_WHY("capture"); return false; }
	const bool capScreen = capArmed && gxDsACapScreen(GXDS_SCREEN.gpu);
#endif
	if (!GXDS_API(RenderInit)())
		return false;
	if (vidmutex == LWP_MUTEX_NULL)
		return false;

	// A frame with more layout changes than GxBandTracker can record would
	// have its excess boundaries merged into the last band (gx_frameplan.cpp
	// documents that as a safe degrade for the GBA's rarer case). For a DS
	// engine, per-scanline HDMA scroll is common enough that silently
	// merging would mean visibly wrong output, so bail instead.
	if (GXDS_PLAN.bands.boundaryCount() >= GxBandTracker::kMaxBoundaries) {
		DSB_WHY("bandoverflow");
		return false;
	}

	int bandStarts[GxBandTracker::kMaxBands], bandEnds[GxBandTracker::kMaxBands];
	int bandCount = GXDS_PLAN.bands.finalize(kDsBScreenH, bandStarts, bandEnds);

	GPU *gpu = GXDS_SCREEN.gpu;
	bool bgEnabledAnyBand[4] = { false, false, false, false };
	bool objEnabledAnyBand = false;
	bool any3dBand = false;   // task 13: some band draws BG0 as the 3D layer (Engine A)
	(void)any3dBand;
	for (int b = 0; b < bandCount; ++b) {
		for (int bg = 0; bg < 4; ++bg)
			if ((GXDS_REGS[b].bgEnable >> bg) & 1) {
#if GXDS_CORE == 0
				if (bg == 0 && GXDS_REGS[b].bg3d) {
					// BG0 as the 3D layer reads no tile/map/palette memory (GPU_RenderLine_layer
					// `continue`s before modeRender) so it must not bake or dirty-gate a text plane.
					any3dBand = true;
					continue;
				}
#endif
				bgEnabledAnyBand[bg] = true;
				// A plane is baked once, from the frame-final BGxCNT/mode. A
				// BG whose type changed between bands (a mid-frame BG_Mode
				// switch) can't be replayed from that one bake -> bail.
				if (GXDS_REGS[b].bgType[bg] != (u8)gpu->BGTypes[bg]) {
					DSB_WHY("bgtypechange");
					return false;
				}
			}
		if (GXDS_REGS[b].objEnable) objEnabledAnyBand = true;
	}
#if GXDS_CORE == 0
	s_hiAny3d = any3dBand;
	if (!any3dBand) s_3dGapAge = 0; else if (s_3dGapAge < 255) ++s_3dGapAge;
	// 3D-frame skipping: this frame may show the last one's 3D image only in the same place, and
	// only on screen. (The CPU lines and the capture unit release the held frame themselves.)
	const u32 sig3d = any3dBand ? gxDsA3dLayerSig(bandCount, bandStarts, bandEnds) : 0;
#ifdef DIIS_SKIP3D_STATS
	const u32 seqReused = g_gfx3dRenderSeq - (g_skip3dRedraw ? 1 : 0);
#else
	const u32 seqReused = g_gfx3dRenderSeq;
#endif
	if (any3dBand) gfx3d_drawHidden();
	if (any3dBand && gfx3d_skipHeld() &&
	    (capArmed || !gxRenderModeIsFast() || !shown.valid || shown.seq != seqReused || shown.sig != sig3d ||
	     shown.slot != (GXDS_SCREEN.offset ? 1 : 0))) {
		gfx3d_skipRelease(SKIP3D_R_LAYOUT);   // (with its early texture pass)
	}
#endif
	// Task gxfast-engb-ph: OAM is only scanned when some band shows OBJ. GPU.cpp renders no
	// sprite on a line whose DISPCNT OBJ bit is off, so a frame with OBJ off everywhere
	// draws none, whatever OAM holds (PH parks a bitmap-OBJ grid there on its BG frames).
	s_objDrawCount = 0;
	s_owSprN = 0;
	if (objEnabledAnyBand && !gxDsBCollectVisibleObj())
		return false;   // (DSB_WHY: objwrap / objwin / objbmpaff / objmosaic)
	// Task ph-capgpu: pending display captures this frame could read otherwise go to VRAM first.
	gxDsCapPrepareFrame(bgEnabledAnyBand, bandCount, bandStarts, bandEnds);
	const bool hiCap = gxDsHiCapBind(bgEnabledAnyBand, bandCount, bandStarts, bandEnds);
#if GXDS_CORE != 0
	if (hiCap && !rmode->aa && !s_frameSplit) {   // this engine is drawn at 2x for the 2x picture of a capture only
		const GxHiScale h = gxHiWant(GXDS_SCREEN.offset ? 1 : 0);
		if (h.x * h.y > 1 && gxDsBHiBufs()) { s_hx = h.x; s_hy = h.y; }
	}
#endif
	// Item 44: before the plan, which only splits a band by the OBJ window if a texel is set.
	if (!gxDsBObjWinBuildMask()) { DSB_WHY("objwin"); return false; }   // (no memory for the mask)

	// Task 9: plan + validate every band before any GX work or cache mutation,
	// so a bail is always clean. Brighten/darken planes/sprites are baked into a
	// single per-frame variant (one (mode,level) key), so bands needing
	// different fade keys for layers bail.
	u8 fadeBgAny = 0, fadeObjAny = 0;
	bool fade3dAny = false;
	(void)fade3dAny;
	int fadeMode = 0, fadeLvl = 0;
#if GXDS_CORE == 0
	// The 3D layer's translucency map (per line) feeds gxDsBPlanBand's exactness check, so
	// the scan runs first; it is a pure read of gfx3d_convertedScreen (cached on the
	// rasterizer's render counter).
	// decided here, before the scan, because a frame the
	// geometry pass draws scans a clear-colour layer and never runs the deferred raster.
	bool geomPass = false, geomOverlay = false;
	s_3dTexMode = false;
	if (g_gxHiMode && ((any3dBand && gxDs3dGeomFrameSupported()) || hiCap)) {
		gxDsAPickScale();
		if (s_hx * s_hy > 1 && (!gxDsBHiBufs() || (capScreen && !gxDsACapHalfBuf()))) { s_hx = s_hy = 1; HI_WHY("memory"); }
	}
	// An alpha frame's textures were made with the scan, maybe at another scale (setting, layout): again.
	if (any3dBand && s_3dScanValid && !s_3dClearOnly && (s_3dAskX != s_hx || s_3dAskY != s_hy) &&
	    gxRenderModeIsFast() && gxA3dMode() == A3dMode::Gpu && gxDs3dGeomFrameNeedsAlpha() && gfx3d_renderDeferred())
		s_3dScanValid = false;
	bool pzGate;
	{ PZ_SUB_SCOPE(PZ_GX3D_GATE); pzGate = any3dBand && !gxRenderModeIsSoftware() && gxDs3dGeomFrameSupported(); }
	// Task fog-edge: per-pixel 3D alpha (fog alpha != 31) only survives the readback, so such a
	// frame's 3D layer is s_3d from gfx3d_convertedScreen (resolved by gxDsEngineA3dReadback).
	if (pzGate && gxDs3dGeomFrameNeedsAlpha()) pzGate = false;
#ifdef DSA_RASTERSKIP_STATS
	g_gxDs3dAlphaStats.dispN += any3dBand;
	g_gxDs3dAlphaStats.dispA += any3dBand && !gxRenderModeIsSoftware() && gxDs3dGeomFrameSupported() && gxDs3dGeomFrameNeedsAlpha();
#endif
	if (pzGate) {
		geomOverlay = !gxDs3dGeomFrameIds(true) && gxDsA3dOverlaySafe(bandCount);
		// Not frontmost/untargeted: the pass is drawn to a texture in BG0's slot instead
		// (gxDsA3dRenderGeomTex), unless the plan below needs what only s_3d can give.
		s_3dTexMode = !geomOverlay && gxDsA3dEnsureGeomTex();
		geomPass = geomOverlay || s_3dTexMode;
	}
#endif
	for (;;) {
#if GXDS_CORE == 0
		// GxFast only (the raster is only ever deferred in GxFast; the mode check covers a switch since).
		// A frame with translucent polygons (GxFast) always takes the clear-only layer: the GX pass
		// blends them over it, and a raster resolved early (e.g. a bail's GetLineData) has them in already.
		bool pzScanOk;
		{
			PZ_SUB_SCOPE(PZ_2DA_3DSCAN);
			// Task P1-6a-flicker: a raster resolved by the GX readback is this pass's own output,
			// so the overlay still goes over the clear-only layer (same pixels, no re-scan).
			pzScanOk = !any3dBand || gxDsA3dScan(geomPass && gxRenderModeIsFast() &&
			                                     (gfx3d_renderDeferred() || gfx3d_renderedByGx() ||
			                                      gxDs3dGeomFrameHasTranslucent()));
		}
		if (!pzScanOk) { DSB_WHY("3dscan"); return false; }
#endif
		fadeBgAny = fadeObjAny = 0; fade3dAny = false; fadeMode = fadeLvl = 0;
		bool texModeOk = true;
		(void)texModeOk;
		for (int b = 0; b < bandCount; ++b) {
			if (!gxDsBPlanBand(GXDS_REGS[b], bandStarts[b], bandEnds[b], s_bandPlan[b]))
				return false;
			const GxDsBBandPlan &pl = s_bandPlan[b];
#if GXDS_CORE == 0
#if defined(DSA_GXTEX_DIRECTCOPY) || defined(DSA_GXTEX_MUTATE_NOFADE)
			if (pl.fade3d) texModeOk = false;   // mutation / DIRECTCOPY: the old CPU 3D layer fallback
#else
			// Task a3dtex-slow: s_3dGxFx carries the fade (GxFast); GxAccurate keeps s_3dFx.
			if (pl.fade3d && !gxRenderModeIsFast()) texModeOk = false;
#endif
#endif
			if (pl.fadeBg || pl.fadeObj || pl.fade3d) {
				if (fadeMode && (fadeMode != pl.mode || fadeLvl != pl.evy)) { DSB_WHY("fadekeys"); return false; }
				fadeMode = pl.mode; fadeLvl = pl.evy;
				fadeBgAny |= pl.fadeBg; fadeObjAny |= pl.fadeObj;
				if (pl.fade3d) fade3dAny = true;
			}
		}
#if GXDS_CORE == 0
		if (s_3dTexMode)
			for (int y = 0; y < k3dH && texModeOk; ++y) if (s_3dLineTrans[y]) texModeOk = false;
		if (s_3dTexMode && !texModeOk) {
			// s_3dGx can't stand in for s_3d here (see gxDsA3dEnsureGeomTex): plain CPU 3D
			// layer, re-scanned from the real raster if the first scan was clear-only.
			s_3dTexMode = false; geomPass = false;
			continue;
		}
#endif
		break;
	}
#if GXDS_CORE == 0
#ifdef DSA_GXGEOM_DEBUGWHY
	if (any3dBand) harness_profile_emitf("gxds3dmode overlay=%d tex=%d", (int)geomOverlay, (int)s_3dTexMode);
#endif
#endif
	// A fade/alpha item is only ever drawn if its layer is enabled in the band
	// (gxDsBPlanBand walked enabled layers only), so no extra gating is needed.

	// Stage 1 (task 10): per-plane / per-slot dependency gates.
	//
	// A cached texture is stale iff (a) a VRAMCNT remap (or reset / savestate load)
	// changed what the bake's addresses resolve to, (b) its config fingerprint no
	// longer matches the live registers / OAM entry, or (c) a byte of the read-set
	// recorded at its last bake (LCDC-space VRAM pages + palette pages) was written
	// since. The dirty bitmaps are cleared at the end of every successful frame, so
	// EVERY cached texture must be checked every frame, whether or not this frame
	// draws it: a plane/slot that is disabled / invisible / not needing its fade
	// variant this frame would otherwise miss a write made in this interval, keep
	// `valid` and show stale texels when it is next used (task 9 closed that gap
	// coarsely; the same rule is what makes the precise gates safe). Such a texture
	// is INVALIDATED here, and re-baked on demand.
	bool bankChanged = gxDsBBankMapChanged();
#ifdef DSB_MUTATE_NOBANK
	bankChanged = false; s_forceRebakeAll = false;   // mutation test: VRAMCNT remaps go unnoticed (case 2 must FAIL)
#endif
	if (s_forceRebakeAll) { bankChanged = true; s_forceRebakeAll = false; }
#ifdef DSB_STATS
	{
		// What the pre-task-10 whole-region gate would have re-baked this frame.
		const bool oldGate = bankChanged || s_dsbOldVramArm || GXDS_PLAN.palette.anyDirty();
		if (oldGate) for (int bg = 0; bg < 4; ++bg) if (bgEnabledAnyBand[bg]) ++s_dsbOldBg;
		if (objEnabledAnyBand && (oldGate || GXDS_PLAN.oam.anyDirty())) s_dsbOldObj += (u32)s_objDrawCount;
	}
#endif

	for (int b = 0; b < bandCount; ++b) {
		PZ_SUB_SCOPE(PZ_2D_BAKE_BD);
		gxDsBBakeBackdrop(b, s_bandPlan[b].backdropFade ? s_bandPlan[b].mode : 0, s_bandPlan[b].evy);
		if (s_bandPlan[b].backdropWinFade) gxDsBBakeBackdrop(b, s_bandPlan[b].mode, s_bandPlan[b].evy, true);
	}

#if GXDS_CORE == 0
	// Task 13: the 3D layer's textures (see gxDsA3dEnsureTex). Not dirty-gated against 2D VRAM
	// (it reads none); a stale variant (unused this frame) is simply re-keyed on its next use.
	s_3dFxGpu.pending = false;   // (a frame that bailed after queueing it drew nothing with it)
	if (any3dBand) {
		PZ_SUB_SCOPE(PZ_2DA_3DTEX);
		gxDsA3dEnsureTex(s_3d, 0, 0);
		if (!geomPass && s_3d.sx * s_3d.sy == 1) { s_hx = s_hy = 1; if (g_gxHiMode && !s_why1x) HI_WHY("cpu3d"); }   // a 1x 3D layer (the CPU has it): nothing to gain
		if (fade3dAny && !s_3dTexMode) gxDsA3dEnsureTex(s_3dFx, fadeMode, fadeLvl);   // texture mode: s_3dGxFx below
	}
#endif

	if (s_hx * s_hy == 1 && hiCap) gxDsHiCapUnbind();

	// Task ph-capgpu: a bound BG's / sprite's brighten/darken variant bakes from VRAM (nothing else
	// reads the bank).
	for (int bg = 0; bg < 4; ++bg)
		if (s_capBind[bg] >= 0 && ((fadeBgAny >> bg) & 1)) gxDsCapResolveSlot(s_capBind[bg], kGxDsCapWhyFrame);
	if (fadeObjAny)
		for (int i = 0; i < s_objDrawCount; ++i)
			if (s_capBindObj[s_objDraws[i].oamIndex] >= 0) gxDsCapResolveSlot(s_capBindObj[s_objDraws[i].oamIndex], kGxDsCapWhyFrame);
	for (int bg = 0; bg < 4; ++bg) {
		GxDsBBgPlaneCache &pl0 = s_bgPlane[bg], &pl1 = s_bgPlaneFx[bg];
		// Task gxfast-engb-ph: a direct-colour bitmap seen only from inside gets the borderless,
		// visible-rows-only bake (-DDSB_MUTATE_BMPBORDER: always the generic bordered one).
		int rowLo = -1, rowHi = -1;
#ifndef DSB_MUTATE_BMPBORDER
		if (bgEnabledAnyBand[bg] && gpu->BGTypes[bg] == BGType_AffineExt_Direct &&
		    !gpu->dispx_st->dispx_BGxCNT[bg].bits.PaletteSet_Wrap)
			gxDsBAffineRowsInside(bg, bandCount, bandStarts, bandEnds, &rowLo, &rowHi);   // (else both stay -1)
#endif
		if (bgEnabledAnyBand[bg]) gxDsBEnsureBgPlane(bg, pl0, 0, 0, bankChanged, rowLo, rowHi);
		else GX_DSB_DROP_IF_STALE(pl0.valid, bankChanged, pl0.deps);
		if (bgEnabledAnyBand[bg] && ((fadeBgAny >> bg) & 1)) gxDsBEnsureBgPlane(bg, pl1, fadeMode, fadeLvl, bankChanged, rowLo, rowHi);
		else GX_DSB_DROP_IF_STALE(pl1.valid, bankChanged, pl1.deps);
	}
	{
		bool visible[128] = { false };
		if (objEnabledAnyBand) {
			for (int i = 0; i < s_objDrawCount; ++i) {
				const GxDsBObjDraw &d = s_objDraws[i];
				visible[d.oamIndex] = true;
				gxDsBEnsureObjTex(d, s_objTex[d.oamIndex], 0, 0, bankChanged);
				if (fadeObjAny) gxDsBEnsureObjTex(d, s_objTexFx[d.oamIndex], fadeMode, fadeLvl, bankChanged);
				else GX_DSB_DROP_IF_STALE(s_objTexFx[d.oamIndex].valid, bankChanged, s_objTexFx[d.oamIndex].deps);
			}
		}
		for (int i = 0; i < 128; ++i) {
			if (visible[i]) continue;
			GxDsBObjTexSlot &a = s_objTex[i], &f = s_objTexFx[i];
			GX_DSB_DROP_IF_STALE(a.valid, bankChanged, a.deps);
			GX_DSB_DROP_IF_STALE(f.valid, bankChanged, f.deps);
		}
	}

	// ---- Stage 4 + EFB copy, under vidmutex ----------------------------
	// draw_thread (main.cpp) pushes its own present quads into this same GX FIFO
	// from the video thread and is already serialized against Draw() by this
	// mutex; taking it here extends that same contract to cover Engine B's
	// composite pass rather than inventing a new one.
	{ PZ_SUB_SCOPE(PZ_VIDLOCK); PR_WAIT(PRW_VIDLOCK); LWP_MutexLock(vidmutex); }
	PR_GPU_BEGIN();
#if GXDS_CORE == 0
	s_inVidLock = true;
#endif

	gxDsBSetup2DState();
	gxDsBTlutReset();   // task 11: assume nothing about TMEM's TLUT contents from an earlier frame / another engine
	s_tevK = -1;
#if GXDS_CORE == 0
	s_3dMaskBand = -1; s_3dMaskCfg = -1;   // task 13d: this frame's mask cache is empty
#endif
#if GXDS_CORE == 0
	if (s_3dTexMode) { PZ_SUB_SCOPE(PZ_2DA_3DGEOMTEX); gxDsA3dRenderGeomTex(); }   // the pass first, as BG0's texture (s_3dGx)
#ifndef DSA_GXTEX_DIRECTCOPY
	s_3dEarlyWant = s_3dTexMode;   // Task sm64s-early: draw the next 3D frame's pass at VBlank end
#endif
#if !defined(DSA_GXTEX_DIRECTCOPY) && !defined(DSA_GXTEX_MUTATE_NOFADE)
	if (s_3dTexMode && fade3dAny) { PZ_SUB_SCOPE(PZ_2DA_3DTEX); gxDsA3dEnsureGeomTexFx(fadeMode, fadeLvl); }
#endif
	if (s_3dFxGpu.pending) { PZ_SUB_SCOPE(PZ_2DA_3DTEX); gxDsA3dGpuFade(); }   // mode gpu: s_3dFx (gxDsA3dEnsureTex)
#endif
	gxDsBViewport();
	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);

	for (int b = 0; b < bandCount; ++b) {
		const GxDsBBandRegs &r = GXDS_REGS[b];
		const GxDsBBandPlan &pl = s_bandPlan[b];
		const int y0 = bandStarts[b], y1 = bandEnds[b];
		if (pl.hideObj) { gxDsBBuildObjHideMask(b, pl, y0, y1); gxDsBViewport(); }
		gxDsBScissor(0, y0, kDsBScreenW, y1 - y0);
		gxDsBTevReplace();

		// Backdrop first (always drawn, never windowed), then ascending priority
		// (3 = furthest back) with OBJ of a tier drawn above the BGs of that same
		// tier and BG3..BG0 within a tier -- exactly GPU_RenderLine_layer()'s own
		// order (itemsForPriority[].BGs is filled by GPU_resortBGs() walking
		// i = 3..0, and the sprite composite runs after the BG loop).
		gxDsBDrawQuad(&s_backdropTexObj[b], 0, (f32)y0, (f32)kDsBScreenW, (f32)y1, 0, 0, 1, 1);
		if (pl.backdropWinFade) { gxDsBDrawBackdropWinFade(b, pl); gxDsBScissor(0, y0, kDsBScreenW, y1 - y0); }
		// A sunk BG (EVA 0 / EVB 16 over a mixed set, gxDsBPlanBand) goes directly over the backdrop.
		if (const u8 sunk = (u8)(pl.sinkBg[0] | pl.sinkBg[1] | pl.sinkBg[2] | pl.sinkBg[3]))
			for (int bg = 3; bg >= 0; --bg)
				if (((sunk >> bg) & 1) && ((r.bgEnable >> bg) & 1)) gxDsBDrawBgLayer(b, bg, r, pl, y0, y1, true);

		s_blObjCopied = false;
		for (int prio = 3; prio >= 0; --prio) {
			for (int bg = 3; bg >= 0; --bg) {
				if (!((r.bgEnable >> bg) & 1)) continue;
				if (r.bgPrio[bg] != prio) continue;
				gxDsBDrawBgLayer(b, bg, r, pl, y0, y1);
				s_blObjCopied = false;
			}
			if (r.objEnable)
				gxDsBDrawObjLayer(b, prio, r, pl, y0, y1);
		}
	}

#if GXDS_CORE == 0
	// Task 13e: GX geometry pass. Drawn as a direct EFB overlay on top of the finished
	// bands (the CPU-rasterizer 3D texture was already drawn in BG0's slot beneath it),
	// so it only engages when the 3D layer is the frontmost, unmodified thing on screen
	// (gxDsA3dOverlaySafe) and the polylist is in the slice's scope
	// (gxDs3dGeomFrameSupported); otherwise that CPU texture is the 3D layer, as before.
#ifdef DSA_GXGEOM_DEBUGWHY
	harness_profile_emitf("gxds3dgate any3dBand=%d sw=%d", (int)any3dBand, (int)gxRenderModeIsSoftware());
#endif
	if (geomOverlay) {
		gxDs3dSetPassRgba6(false);   // the bands' EFB format
		gxDs3dSetScale(s_hx, s_hy);
		gxDsA3dGeomDraw();
#if defined(DSA_GXGEOM_A3DDIAG) && !defined(DSA_GXTEX_DIRECTCOPY)
		harness_profile_emitf("a3ddiag seq=%u ovl", (unsigned)g_gfx3dRenderSeq);
#endif
#ifdef DSA_GXGEOM_DEBUGWHY
		{
			{ PZ_SUB_SCOPE(PZ_GX_WAIT); PR_WAIT(PRW_DRAWDONE); GX_DrawDone(); }
			GXColor peek;
			GX_PeekARGB(132, 107, &peek);
			harness_profile_emitf("gxds3dPEEK (132,107) argb=%d,%d,%d,%d", peek.a, peek.r, peek.g, peek.b);
			GX_PeekARGB(10, 10, &peek);
			harness_profile_emitf("gxds3dPEEK (10,10) argb=%d,%d,%d,%d", peek.a, peek.r, peek.g, peek.b);
		}
#endif
	}
#endif

	gxDsBTevReplace();

	gxDsBScissor(0, 0, kDsBScreenW, kDsBScreenH);
#if GXDS_CORE == 0
	// Task 13d follow-up: re-opaque the EFB alpha channel before the frame's
	// one EFB->texture copy below -- see gxDsA3dStampOpaqueAlpha()'s comment.
	// Only meaningful (and only needed) when the two-pass mask3d draw actually ran this
	// frame, i.e. GxFast mode; gxDsA3dStampOpaqueAlpha() itself is a no-op cost-wise
	// otherwise but the mode check keeps GxAccurate's GX call sequence byte-identical to
	// the pre-switch DSA_MASK3D_ENABLE-off build.
	if (gxRenderModeIsFast())
		gxDsA3dStampOpaqueAlpha();
#endif
	// Task gpu-overlap: the GX_DrawDone that stood here drained the whole GPU before the copy
	// (the old `gxwait`). The copy is FIFO-ordered after the draws, so the GPU needs no wait;
	// the CPU only needs one before it rewrites something these draws read (next frame's bakes,
	// 3D textures / tag buffers, s_3dScratch) or reads the copy -- the fence issued after the
	// copy below, waited on at those points (gx_fence.h, zone gxfence).
	// Deflicker OFF for this copy. main.cpp's InitVideo() leaves
	// GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE,
	// rmode->vfilter) in force for the TV present; that vertical filter
	// blends each output row with its neighbours, which is right for a
	// 480-line video signal and wrong for an EFB->texture readback of an
	// emulated 256x192 framebuffer that has to come back 1:1.
	// Honest note: toggling this alone changed nothing in the Dolphin A/B
	// that motivated looking at it (Dolphin does not appear to model the
	// copy filter on texture copies), so it is kept as correctness insurance
	// for real hardware rather than as a fix for anything observed here --
	// the pixel difference that A/B actually found was GX_InitTexObj's
	// default GX_LINEAR filtering, fixed at every bake site instead.
	// GxRestorePresentState() puts rmode's real filter back before
	// draw_thread's next GX_CopyDisp().
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	// Task mbright: MASTER_BRIGHT on the GPU (gxDsPresentMasterBright: per-line exact TLUT
	// lookup of the EFB's own channels), so fade frames present directly too.
	bool anyMb = false;
	for (int y = 0; y < kDsBScreenH; ++y)
		if (s_mbMode[y] != 0 && s_mbFac[y] != 0) { anyMb = true; break; }
	bool mbOnGpu = false;
#if GXDS_CORE == 0
	const int slot = GXDS_SCREEN.offset ? 1 : 0;
	const bool capAlone = capArmed && !capScreen && gxDsA3dAlone(bandCount);   // a capture of the 3D alone where the composite is nothing else
	s_capCopySlot = capAlone && !(gxOldDraws() & kGxOldCap3d) ? gxDsCapCopySlot() : -1;   // (-1: its bytes come from the raster, line by line)
	const bool capHalf = (capScreen || s_capCopySlot >= 0) && s_hx * s_hy > 1;   // the capture of a 2x frame
	if (capHalf) {
		gxDsBPickCopyBuf();
		gxDsPresentReleaseBuffer(s_copyBackBuf, slot);
		if (capScreen) s_capCopySlot = gxDsCapCopySlot();
		s_hiCapNew = gxDsHiCapNew();
		gxDsACapHalf(s_capCopySlot >= 0 ? g_gxDsCapSlot[s_capCopySlot].buf : s_capHalfBuf, s_hiCapNew >= 0 ? g_gxDsHiCap[s_hiCapNew].buf : s_copyBackBuf);
	} else if (s_capCopySlot >= 0 || (capAlone && s_hx * s_hy > 1 && (s_hiCapNew = gxDsHiCapNew()) >= 0)) {
		gxDsBCopySrc();
		gxDsBCopyDst(GX_TF_RGB5A3);
		GX_CopyTex(s_capCopySlot >= 0 ? g_gxDsCapSlot[s_capCopySlot].buf : g_gxDsHiCap[s_hiCapNew].buf, GX_FALSE);
	}
	const bool mbKeepPre = capScreen && !capHalf;   // the capture reads the composite before MASTER_BRIGHT: CPU fade below
#else
	const bool mbKeepPre = false;
#endif
	(void)mbKeepPre;
#ifndef DSB_ABCMP
	if (anyMb && !mbKeepPre) {
		mbOnGpu = gxDsPresentMasterBright(s_mbMode, s_mbFac, s_hx, s_hy);
		s_tevK = -2;   // stage0 wiring left non-standard -- force a resync next use
	}
#endif
	gxDsBCopySrc();
	gxDsBCopyDst(GX_TF_RGB5A3);
	// Task directpresent: a GPU_screen slot may still point at last frame's copy (e.g. the
	// other slot after a screen swap); read it back before the copy below overwrites it.
	// Task lazyfix: not this frame's own slot -- every path below rewrites it whole (pending
	// copy or eager readback), so last frame's copy there is dropped unconverted.
	PZ_SUB_SCOPE(PZ_EFB_COPY);   // to the end of the function; the readbacks below re-zone themselves
#if GXDS_CORE != 0
	const int slot = GXDS_SCREEN.offset ? 1 : 0;
#endif
	gxDsBPickCopyBuf();
	gxDsPresentReleaseBuffer(s_copyBackBuf, s_frameSplit ? -1 : slot);
#if GXDS_CORE == 0
	// Task ph-capgpu: a capture that can stay on the GPU gets its own copy of the (pre-MASTER_BRIGHT)
	// composite, which outlives the present buffers (gxDsCapRegister).
	if (capScreen && !capHalf) {
		s_capCopySlot = gxDsCapCopySlot();
		if (s_capCopySlot >= 0) GX_CopyTex(g_gxDsCapSlot[s_capCopySlot].buf, GX_FALSE);
	}
	s_capSrc = capHalf ? s_capHalfBuf : s_copyBackBuf;
#endif
	// clear=GX_TRUE (task 12): wipe the 256x192 EFB corner just drawn into so it
	// does not ghost under draw_thread's present (visible in the live window).
	gxDsZClearOnCopy();
	GX_CopyTex(s_copyBackBuf, GX_TRUE);
	GX_PixModeSync();
#ifndef DSP_MUTATE_NOINV
	GX_InvalidateTexAll();   // draw_thread presents this buffer next: no texel of its last content may be left in TMEM
#endif
	PR_GPU_TAG(GXDS_CORE == 0 ? PRG_2DA : PRG_2DB);
	s_fenceTok = gxFenceIssue();
#if GXDS_CORE == 0
	g_gxFence3d = s_fenceTok;
#endif

	// Put back everything gxDsBSetup2DState() + the copy-src/dst setup above
	// changed, before draw_thread's next present pass can observe it.
	GxRestorePresentState();

#if GXDS_CORE == 0
	s_inVidLock = false;
#endif
	LWP_MutexUnlock(vidmutex);

	// Readback + MASTER_BRIGHT. GPU_RenderLine_MasterBrightness() runs on the
	// finished 15-bit line, so applying the same per-channel tables here (with the
	// per-line mode/factor sampled by Stage 0) is exact -- no GX pass, no rounding.
	// Task directpresent: the readback is deferred (gx_ds_present.h): Draw() presents
	// s_copyBackBuf as is and GPU_screen is converted only if something reads it.
	// Task mbright: MASTER_BRIGHT frames too once the fade is in the copy (mbOnGpu); the
	// old eager CPU path stays only if that pass could not run (no buffers) and for the
	// in-process A/B. The copy is always opaque: the EFB is RGB8_Z24 / RGB565_Z16 here
	// (no alpha, so the copy's alpha is 255), which made the old per-frame scan redundant.
	u16 *dst = (u16 *)(GPU_screen + (u32)GXDS_SCREEN.offset * 512);
	bool linearDone = false;   // s_copyBackLinear holds this frame's copy
#ifndef DSB_ABCMP
	if (!s_frameSplit && (!anyMb || mbOnGpu || s_hx * s_hy > 1)) {   // (a 2x frame has no CPU fade: unfaded without the buffers)
		gxDsPresentSet(slot, s_copyBackBuf, s_fenceTok, s_hx, s_hy);
		if (s_hx * s_hy == 1) {   // without the 3D and without a direct-colour bitmap, which may be a captured picture: the same at 2x
			bool detail = any3dBand;
			for (int bg = 0; bg < 4; ++bg) detail |= bgEnabledAnyBand[bg] && gpu->BGTypes[bg] == BGType_AffineExt_Direct;
			for (int i = 0; i < s_objDrawCount; ++i) detail |= s_objDraws[i].bmp;
			if (!detail) g_gxDsHiSet[slot] = kGxDsHiNone;
		}
#if GXDS_CORE == 0
		s_hiShown = s_hx * s_hy > 1;
		s_hiPx = s_hx * s_hy;
		GXFB(px = s_hiPx);
#endif
	} else
#endif
	{
	PZ_SUB_SCOPE(PZ_2D_READBACK);
	g_gxDsPresentPending[slot] = NULL;
	if (s_frameSplit) gxDsPresentResolveAll();   // the other screen: this engine writes some of its lines only
	gxFenceWait(s_fenceTok);   // Task gpu-overlap: the copy must have landed
	DCInvalidateRange(s_copyBackBuf, (u32)kDsBScreenW * kDsBScreenH * sizeof(u16));
	GXBlockShape blk = gxBlockShape(GXTEXFMT_RGB5A3);
	gxUnswizzle16bpp((const u16 *)s_copyBackBuf, s_copyBackLinear, blk.texelsWide, blk.texelsTall, kDsBScreenW, kDsBScreenH);
	linearDone = true;

#ifdef DSB_ABCMP
	memcpy(s_abCpu, dst, sizeof(s_abCpu));
#endif
	for (int y = 0; y < kDsBScreenH; ++y) {
		const u16 *src = s_copyBackLinear + (u32)y * kDsBScreenW;
		u16 *out = (s_frameSplit ? (u16 *)GPU_screen + (s_lineBot[y] ? kDsBScreenW * kDsBScreenH : 0) : dst) + (u32)y * kDsBScreenW;
		const int mode = mbOnGpu ? 0 : s_mbMode[y], fac = s_mbFac[y];
		if (mode == 0 || fac == 0) {
			for (int x = 0; x < kDsBScreenW; ++x)
				out[x] = gxDsBRgb5a3ToNds(src[x]);
			continue;
		}
		if (fac == 16) {
			const u16 v = (mode == 1) ? 0x7FFF : 0;
			for (int x = 0; x < kDsBScreenW; ++x) out[x] = v;
			continue;
		}
		for (int x = 0; x < kDsBScreenW; ++x)
			out[x] = gxDsBFadeColor(gxDsBRgb5a3ToNds(src[x]) & 0x7FFF, mode + 1 /* 1->2 up, 2->3 down */, fac);
	}
	}

#ifdef DSB_ABCMP
	{
		int fmn = 0, fmp = 0;
		for (int i = 0; i < 256 * 192; ++i) {
			const u16 g = dst[i] & 0x7FFF, c = s_abCpu[i] & 0x7FFF;   // bit 15 is only the CPU compositor's "written" flag
			if (g == c) continue;
			for (int sh = 0; sh < 15; sh += 5) {
				const int d = (int)((g >> sh) & 31) - (int)((c >> sh) & 31);
				if (d < fmn) fmn = d;
				if (d > fmp) fmp = d;
			}
		}
		if (fmn < s_abMn) s_abMn = fmn;
		if (fmp > s_abMp) s_abMp = fmp;
		if (fmn == 0 && fmp == 0) ++s_abExact;
		else if (fmn >= 0 && fmp <= 2) ++s_abAlpha;
		else {
			if (!s_abBad) {
				s_abFirstBad = (u32)(s_dsbOk + s_dsbBail);
				int cnt = 0, shown = 0, bx0 = 999, by0 = 999, bx1 = -1, by1 = -1;
				for (int i = 0; i < 256 * 192; ++i) {
					if ((dst[i] & 0x7FFF) == (s_abCpu[i] & 0x7FFF)) continue;
					++cnt;
					const int x = i & 255, y = i >> 8;
					if (x < bx0) bx0 = x; if (x > bx1) bx1 = x; if (y < by0) by0 = y; if (y > by1) by1 = y;
					if (shown < 10) {
#if GXDS_CORE == 0
						const u16 t3 = s_3dLinear ? s_3dLinear[i] : 0xFFFF;
#else
						const u16 t3 = 0;
#endif
						harness_profile_emitf(GXDS_TAG "abd x=%d y=%d gx=%04x cpu=%04x t3d=%04x", x, y, (unsigned)dst[i], (unsigned)s_abCpu[i], (unsigned)t3);
						++shown;
					}
				}
				harness_profile_emitf(GXDS_TAG "abd frame=%u ndiff=%d bbox=%d,%d,%d,%d bands=%d", (unsigned)s_abFirstBad, cnt, bx0, by0, bx1, by1, bandCount);
			}
			++s_abBad;
		}
	}
#endif
#if GXDS_CORE == 0
	// Task gxfast-capture: the capture source is this copy (the present path above only hands it
	// on, so it is waited for here); the capture itself runs once the CPU lines are known to be
	// discarded, reading the 4x4 blocks directly (or the readback's linear image).
	if (capArmed && !capScreen && s_capCopySlot < 0) {
		s_capReady = true;   // nothing of the composite to read
	} else if (capArmed && s_capCopySlot >= 0) {
		s_capTiled = true;   // task ph-capgpu: the slot's copy; nothing waits for it here
		s_capReady = true;
	} else if (capArmed) {
		if (!linearDone) {
			PZ_SUB_SCOPE(PZ_2D_READBACK);
			gxFenceWait(s_fenceTok);
			DCInvalidateRange((void *)s_capSrc, (u32)kDsBScreenW * kDsBScreenH * sizeof(u16));
		}
		s_capTiled = !linearDone;
		s_capReady = true;
	}
#endif
	(void)linearDone;
	// Success path only (see BandResetter's comment): every write recorded
	// this frame has now been consumed by a bake, so the trace can start
	// clean. Writes landing after this point -- i.e. during lines 192-262's
	// VBlank -- accumulate into the next frame's trace, which is exactly
	// where they belong.
	GXDS_PLAN.vram.clear();
	memset(s_vramChunk, 0, sizeof(s_vramChunk));
	GXDS_PLAN.palette.clear();
	GXDS_PLAN.oam.clear();
#ifdef DSB_STATS
	s_dsbOldVramArm = false;
#endif

#ifdef DSB_STATS
	statsOk = true;
	for (int bg = 0; bg < 4; ++bg)
		if (bgEnabledAnyBand[bg] && gpu->BGTypes[bg] != BGType_Text) { ++s_dsbAffOk; break; }
	for (int i = 0; i < s_objDrawCount; ++i)
		if (s_objDraws[i].affine) { ++s_dsbAffObjOk; break; }
	for (int b = 0; b < bandCount; ++b) {
		const GxDsBBandPlan &pl = s_bandPlan[b];
		if (pl.windows) s_dsbFrWin = true;
		if (pl.fadeBg || pl.fadeObj || pl.backdropFade || pl.backdropWinFade) s_dsbFrFade = true;
		if (pl.blendLive[0] | pl.blendLive[1] | pl.blendLive[2] | pl.blendLive[3]) s_dsbFrAlpha = true;
	}
	for (int i = 0; i < s_objDrawCount; ++i)
		if (s_objDraws[i].semi) { s_dsbFrSemi = true; break; }
	s_dsbFrMb = anyMb;
	s_dsbFr3d = any3dBand;
#endif
	(void)anyMb;
#if GXDS_CORE == 0
	if (any3dBand && gxRenderModeIsFast()) {
		s_3dShown.valid = true; s_3dShown.seq = g_gfx3dRenderSeq; s_3dShown.sig = sig3d; s_3dShown.slot = (u8)slot;
		if (gfx3d_skipHeld()) skip3dShown();
	}
#endif
	return true;
}

#if GXDS_CORE == 0
// Task gxfast-capture: the capture unit for the lines the GX frame replaces (the pending
// range, about to be discarded), fed with the GX composite. Lines rendered on the CPU before a
// barrier already captured themselves. GPU_DispCaptureLine does the line-0 latch and the
// line-191 clear of DISPCAPCNT bit 31, and tags the written VRAM (gxDsMarkVram) like the CPU.
static inline u16 gxDsACapTexel(u16 v)
{
	// The copy is opaque (RGB8/RGB565 EFB): 1 R5 G5 B5 -> 1 B5 G5 R5, stored little-endian as the
	// capture writes it (bit 15 set); the alpha form is defensive only.
	const u16 c = (v & 0x8000) ? (u16)(0x8000 | ((v >> 10) & 0x1F) | (v & 0x03E0) | ((v & 0x1F) << 10)) : (u16)(0x8000 | gxDsBRgb5a3ToNds(v));
	return (u16)LOCAL_TO_LE_16(c);
}
// Task ph-perf: two opaque copy texels (one big-endian word) -> their capture form, stored
// little-endian: 1 R5 G5 B5 -> 1 B5 G5 R5 per halfword, bytes lo(p0) hi(p0) lo(p1) hi(p1).
static inline void gxDsACapPair(u32 *out, u32 a)
{
	const u32 c = 0x80008000u | (a & 0x03E003E0u) | ((a >> 10) & 0x001F001Fu) | ((a & 0x001F001Fu) << 10);
	*out = __builtin_bswap32((c << 16) | (c >> 16));
}
// Task ph-perf: the Source A screen capture of block row `br` (lines br*4 .. +3, clipped to
// [l0, l1)) straight from the tiled copy into VRAM, in block order: each 32-byte block (one
// cache line, 4 texels of 4 lines) is read once, prefetched a few blocks ahead, and every
// 16-pixel run of a VRAM line (one cache line) is claimed with dcbz instead of read for
// ownership. Same bookkeeping as GPU_DispCaptureLine (GPU_DispCaptureLineDst, in line order).
// A block row holding a texel with bit 15 clear (never: the copy is opaque) is redone per texel.
static inline void gxDsACapDcbt(const void *p) { __asm__ volatile("dcbt 0,%0" : : "r"(p)); }
// Block row `br` of the tiled copy `src` (256 texels wide) -> the capture form at dst[0..3] (one
// VRAM line each, NULL = not written), `w` texels per line.
static void gxDsACapBlockRowTo(const void *src, int br, u8 *const dst[4], int w)
{
	enum { kAhead = 4 };
	bool zero[4];
	for (int r = 0; r < 4; ++r) zero[r] = dst[r] && (((uintptr_t)dst[r] & 31) == 0);
	const u32 *blk = (const u32 *)((const u8 *)src + (u32)br * (kDsBScreenW * 8));
	const u32 *const blkEnd = blk + (u32)(w / 4) * 8;
	u32 all = 0x80008000u;
	for (int i = 0; i < kAhead; ++i) gxDsACapDcbt(blk + i * 8);
	for (int x = 0; blk < blkEnd; x += 4, blk += 8) {
		if (blk + kAhead * 8 < blkEnd) gxDsACapDcbt(blk + kAhead * 8);
		for (int r = 0; r < 4; ++r) {
			if (!dst[r]) continue;
			u32 *out = (u32 *)dst[r] + (x >> 1);
			if (zero[r] && !(x & 15)) gxDsBDcbz(out);
			const u32 a = blk[r * 2], b = blk[r * 2 + 1];
			all &= a & b;
			gxDsACapPair(out, a);
			gxDsACapPair(out + 1, b);
		}
	}
	if (all == 0x80008000u) return;
	for (int r = 0; r < 4; ++r) {
		if (!dst[r]) continue;
		const u16 *s = (const u16 *)src + (u32)br * (kDsBScreenW * 4) + (u32)r * 4;
		for (int x = 0; x < w; x += 4, s += 16)
			for (int j = 0; j < 4; ++j) ((u16 *)dst[r])[x + j] = gxDsACapTexel(s[j]);
	}
}
static void gxDsACapBlockRow(const void *src, int br, int l0, int l1, int w)
{
	u8 *dst[4];
	for (int r = 0; r < 4; ++r) {
		const int l = br * 4 + r;
		dst[r] = (l >= l0 && l < l1) ? GPU_DispCaptureLineDst((u16)l) : NULL;
	}
	gxDsACapBlockRowTo(src, br, dst, w);
}

// ---------------------------------------------------------------------------------------------
// Task ph-capgpu: captures left in their GX copy (see gx_ds_engineb_render.h, GxDsCapSlot).
// The frame-end path copies the composite a second time into a free slot's buffer (before the
// clearing present copy, same 256x192 RGB5A3 source rectangle), and gxDsACaptureDiscarded
// registers it instead of converting when the capture writes 192 contiguous 512-byte lines inside
// one bank. Three slots: Phantom Hourglass keeps two pending (the bank Engine B shows this frame
// and the one being captured again), the third takes the next copy before the stale one is dropped.
// ---------------------------------------------------------------------------------------------
GxDsCapSlot g_gxDsCapSlot[kGxDsCapSlots];
u32 g_gxDsCapPend;
static u32 s_capSeq;
static bool s_capRegistering;   // GPU_DispCaptureLineDst's own gxDsMarkVram calls must not resolve
static const u32 kCapBytes = (u32)kDsBScreenW * kDsBScreenH * sizeof(u16);
#ifdef DSB_STATS
u32 g_gxDsCapStat[kGxDsCapWhyN + 4];   // resolves by reason, then lazy / dropped / bound / eager
#endif

void gxDsCapResolveSlot(int i, int why)
{
	GxDsCapSlot &s = g_gxDsCapSlot[i];
	if (!s.pend) return;
	s.pend = false;
	--g_gxDsCapPend;
	PZ_SUB_SCOPE(PZ_2D_READBACK);
	// (16-bit fence tokens wrap: a copy older than a few frames is done, its token may read as not reached)
	if (ticks_to_millisecs(gettime() - s.when) < 200) gxFenceWait((u16)s.tok);
	DCInvalidateRange(s.buf, kCapBytes);
	for (int br = 0; br < kDsBScreenH / 4; ++br) {
		u8 *dst[4];
		for (int r = 0; r < 4; ++r) dst[r] = MMU.ARM9_LCD + s.lo + (u32)(br * 4 + r) * 512;
		gxDsACapBlockRowTo(s.buf, br, dst, kDsBScreenW);
	}
#ifdef DSB_STATS
	++g_gxDsCapStat[why];
#endif
	(void)why;
}

void gxDsCapResolveRange(u32 off, u32 len, int why)
{
	if (s_capRegistering) return;
	for (;;) {   // oldest first: a newer capture overwrites what an older one wrote
		int best = -1;
		for (int i = 0; i < kGxDsCapSlots; ++i) {
			const GxDsCapSlot &s = g_gxDsCapSlot[i];
			if (s.pend && off < s.hi && off + len > s.lo && (best < 0 || s.seq < g_gxDsCapSlot[best].seq)) best = i;
		}
		if (best < 0) return;
		gxDsCapResolveSlot(best, why);
	}
}

void gxDsCapBanksRemapped()
{
	for (int i = 0; i < kGxDsCapSlots; ++i) {
		const GxDsCapSlot &s = g_gxDsCapSlot[i];
		if (!s.pend) continue;
		const VramConfiguration::Purpose p = vramConfiguration.banks[s.lo >> 17].purpose;
		if (p != VramConfiguration::LCDC && p != VramConfiguration::ABG && p != VramConfiguration::BBG &&
		    p != VramConfiguration::AOBJ && p != VramConfiguration::BOBJ)
			gxDsCapResolveRange(s.lo, s.hi - s.lo, kGxDsCapWhyRemap);
	}
	for (int i = 0; i < kGxDsHiCaps; ++i) {
		GxDsHiCap &h = g_gxDsHiCap[i];
		if (!h.ok) continue;
		const VramConfiguration::Purpose p = vramConfiguration.banks[h.lo >> 17].purpose;
		if (p != VramConfiguration::LCDC && p != VramConfiguration::ABG && p != VramConfiguration::BBG &&
		    p != VramConfiguration::AOBJ && p != VramConfiguration::BOBJ && p != VramConfiguration::OFF) { h.ok = false; --g_gxDsHiCapN; }
	}
}

void gxDsCapDropAll()
{
	for (int i = 0; i < kGxDsCapSlots; ++i) g_gxDsCapSlot[i].pend = false;
	g_gxDsCapPend = 0;
	s_capCopySlot = -1;
	for (int i = 0; i < kGxDsHiCaps; ++i) g_gxDsHiCap[i].ok = false;
	g_gxDsHiCapN = 0;
	s_hiCapNew = -1;
}

// Can engine `e`'s 2D windows (BG / OBJ pages, extended palette slots) or Engine A's display
// mode 2 read any byte of `s`? A read may run on into the physically next 16 KB page.
bool gxDsCapEngineSees(int e, const GxDsCapSlot &s)
{
	const u32 p0 = s.lo >> 14, p1 = (s.hi - 1) >> 14;
	const int bg = e ? VRAM_PAGE_BBG : VRAM_PAGE_ABG, obj = e ? VRAM_PAGE_BOBJ : VRAM_PAGE_AOBJ;
	for (int k = 0; k < 128; ++k) {
		const u32 a = vram_arm9_map[bg + k], b = vram_arm9_map[obj + k];
		if ((a + 1 >= p0 && a <= p1) || (b + 1 >= p0 && b <= p1)) return true;
	}
	for (int k = 0; k < 5; ++k) {
		const u8 *p = (k < 4) ? MMU.ExtPal[e][k] : MMU.ObjExtPal[e][0];
		const s32 off = (s32)(p - MMU.ARM9_LCD);
		if (p >= MMU.ARM9_LCD && off < 0xA4000 && (u32)off < s.hi && (u32)off + 8192 > s.lo) return true;
	}
	if (!e && MainScreen.gpu->dispMode == 2 && (u32)MainScreen.gpu->vramBlock == (s.lo >> 17)) return true;
	return false;
}

// gx_hires.h: the 2x pictures of captures.
GxDsHiCap g_gxDsHiCap[kGxDsHiCaps];
u32 g_gxDsHiCapN;
static u32 s_hiCapLo;

void gxDsHiCapWrote(u32 off, u32 len)
{
	for (int i = 0; i < kGxDsHiCaps; ++i) {
		GxDsHiCap &h = g_gxDsHiCap[i];
		if (h.ok && off < h.hi && off + len > h.lo) { h.ok = false; --g_gxDsHiCapN; }
	}
}

// Frame end, a 2x composite whose armed capture takes just it (or the 3D that it is): the buffer to copy it into, -1: none.
// Only a whole 256x192 picture whose lines are all taken from the GX frame.
static int gxDsHiCapNew()
{
	const GPU *gpu = MainScreen.gpu;
	const u32 lo = (u32)gpu->dispCapCnt.writeBlock * 0x20000u + (u32)gpu->dispCapCnt.writeOffset * 0x8000u;
	if ((gxOldDraws() & kGxOldHiCap) || gpu->dispCapCnt.capSrc != 0 || gpu->dispCapCnt.capx != DISPCAPCNT::_256 || gpu->dispCapCnt.capy != kDsBScreenH ||
	    s_lzRendered != 0 || s_lzSeen != kDsBScreenH || gpu->dispCapCnt.writeBlock > 3 ||
	    vramConfiguration.banks[gpu->dispCapCnt.writeBlock].purpose != VramConfiguration::LCDC || (lo & 0x1FFFFu) + kCapBytes > 0x20000u)
		return -1;
	if (!s_hiCapMem) {   // all at once, so that a scene has them all or none
		s_hiCapMem = gxHiCapMem() ? 1 : -1;
		for (int i = 0; i < kGxDsHiCaps && s_hiCapMem > 0; ++i) {
			if (!g_gxDsHiCap[i].buf) g_gxDsHiCap[i].buf = memalign(32, 4 * kCapBytes);   // (there: an earlier try got only some)
			if (g_gxDsHiCap[i].buf) DCInvalidateRange(g_gxDsHiCap[i].buf, 4 * kCapBytes);
			else s_hiCapMem = -1;
		}
	}
	if (s_hiCapMem < 0) return -1;
	int best = 0;
	for (int i = 0; i < kGxDsHiCaps; ++i) {
		if (!g_gxDsHiCap[i].ok) { best = i; break; }
		if (g_gxDsHiCap[i].seq < g_gxDsHiCap[best].seq) best = i;
	}
	GxDsHiCap &h = g_gxDsHiCap[best];
	if (h.ok) { h.ok = false; --g_gxDsHiCapN; }
	h.sx = (u8)s_hx; h.sy = (u8)s_hy;
	s_hiCapLo = lo;
	return best;
}

// After the capture unit's bookkeeping (whose writes drop what stood there before).
static void gxDsHiCapDone()
{
	static u32 seq;
	if (s_hiCapNew < 0) return;
	GxDsHiCap &h = g_gxDsHiCap[s_hiCapNew];
	s_hiCapNew = -1;
	h.lo = s_hiCapLo; h.hi = h.lo + kCapBytes;
	h.seq = ++seq;
	h.ok = true;
	++g_gxDsHiCapN;
}

// Is the composite nothing but the 3D layer, opaque everywhere and unchanged?
static bool gxDsA3dAlone(int bandCount)
{
	const GPU *gpu = MainScreen.gpu;
	if (gpu->dispCapCnt.capSrc != 0 || gpu->dispCapCnt.srcA != 1 || s_objDrawCount) return false;
	for (int b = 0; b < bandCount; ++b) {
		const GxDsBBandRegs &r = GXDS_REGS[b];
		if (!r.bg3d || r.bgEnable != 1 || (r.hofs[0] & 0x1FF) || r.winEn || (((r.bldcnt >> 6) & 3) >= 2 && (r.bldcnt & 1))) return false;   // (alpha blending: by its own alpha, 31)
	}
	for (int y = 0; y < kDsBScreenH; ++y) if (s_3dLineHole[y] || s_3dLineTrans[y]) return false;
	return true;
}

// GPU_RenderLine (gxDsCapCpuLine): the CPU line of engine `core` is about to read VRAM.
void gxDsCapCpuLineSlow(int core)
{
	for (int i = 0; i < kGxDsCapSlots; ++i)
		if (g_gxDsCapSlot[i].pend && gxDsCapEngineSees(core, g_gxDsCapSlot[i]))
			gxDsCapResolveRange(g_gxDsCapSlot[i].lo, g_gxDsCapSlot[i].hi - g_gxDsCapSlot[i].lo, kGxDsCapWhyCpu2d);
}

// Frame end, before the present copy: would this capture be registered lazily (the same tests
// gxDsCapRegister makes on the real line destinations)? Returns the slot to copy into, or -1.
static int gxDsCapCopySlot()
{
#ifdef DSA_CAP_EAGER   // A/B: the eager conversion of every capture (the pre-ph-capgpu path)
	return -1;
#endif
	const GPU *gpu = MainScreen.gpu;
	if (GPU_DispCaptureSourceAWidth() != kDsBScreenW || gpu->dispCapCnt.capy != kDsBScreenH) return -1;
	if (s_lzRendered != 0 || s_lzSeen != kDsBScreenH) return -1;
	if (gpu->dispCapCnt.writeBlock > 3 || vramConfiguration.banks[gpu->dispCapCnt.writeBlock].purpose != VramConfiguration::LCDC) return -1;
	if (((u32)gpu->dispCapCnt.writeOffset * 0x8000u & 0x1FFFFu) + kCapBytes > 0x20000u) return -1;
	int best = -1;
	for (int i = 0; i < kGxDsCapSlots; ++i)
		if (!g_gxDsCapSlot[i].pend) { best = i; break; }
	if (best < 0) {   // all three pending: the oldest goes to VRAM now
		best = 0;
		for (int i = 1; i < kGxDsCapSlots; ++i) if (g_gxDsCapSlot[i].seq < g_gxDsCapSlot[best].seq) best = i;
		gxDsCapResolveRange(g_gxDsCapSlot[best].lo, g_gxDsCapSlot[best].hi - g_gxDsCapSlot[best].lo, kGxDsCapWhyOther);
		if (g_gxDsCapSlot[best].pend) return -1;
	}
	GxDsCapSlot &s = g_gxDsCapSlot[best];
	if (!s.buf) {
		s.buf = memalign(32, kCapBytes);
		if (s.buf) DCInvalidateRange(s.buf, kCapBytes);   // no dirty line may land on the GX copy later
	}
	return s.buf ? best : -1;
}

// The lines the GX frame replaces are [0, 192) (gxDsCapCopySlot). The capture unit's bookkeeping
// runs now, line by line; its destinations are then either one contiguous run (pending, older
// captures it fully covers dropped, partly overlapping ones converted first since they are older)
// or not (converted right away from the slot's copy).
static void gxDsCapRegister(int cs)
{
	GxDsCapSlot &s = g_gxDsCapSlot[cs];
	u8 *dst[kDsBScreenH];
	s_capRegistering = true;
	for (int l = 0; l < kDsBScreenH; ++l) dst[l] = GPU_DispCaptureLineDst((u16)l);
	s_capRegistering = false;
	bool lin = dst[0] != NULL;
	for (int l = 1; l < kDsBScreenH && lin; ++l) lin = dst[l] == dst[0] + (u32)l * 512;
	const u32 lo = lin ? (u32)(dst[0] - MMU.ARM9_LCD) : 0;
	if (lin && (lo >= 0x80000u || (lo & 0x1FFFFu) + kCapBytes > 0x20000u)) lin = false;
	if (!lin) {
		for (int l = 0; l < kDsBScreenH; ++l)
			if (dst[l]) gxDsCapResolveRange((u32)(dst[l] - MMU.ARM9_LCD), 512, kGxDsCapWhyMark);
		gxFenceWait(s_fenceTok);
		DCInvalidateRange(s.buf, kCapBytes);
		for (int br = 0; br < kDsBScreenH / 4; ++br) gxDsACapBlockRowTo(s.buf, br, dst + br * 4, kDsBScreenW);
#ifdef DSB_STATS
		++g_gxDsCapStat[kGxDsCapWhyN + 3];
#endif
		return;
	}
	const u32 hi = lo + kCapBytes;
	for (int i = 0; i < kGxDsCapSlots; ++i) {
		GxDsCapSlot &o = g_gxDsCapSlot[i];
		if (i == cs || !o.pend || o.hi <= lo || o.lo >= hi) continue;
		if (o.lo >= lo && o.hi <= hi) {
			o.pend = false;
			--g_gxDsCapPend;
#ifdef DSB_STATS
			++g_gxDsCapStat[kGxDsCapWhyN + 1];
#endif
		} else {
			gxDsCapResolveRange(o.lo, o.hi - o.lo, kGxDsCapWhyMark);
		}
	}
	s.lo = lo;
	s.hi = hi;
	s.tok = s_fenceTok;
	s.when = gettime();
	s.seq = ++s_capSeq;
	s.pend = true;
	++g_gxDsCapPend;
#ifdef DSB_STATS
	++g_gxDsCapStat[kGxDsCapWhyN];
#endif
}

static void gxDsACaptureDiscarded()
{
	const int cs = s_capCopySlot;
	s_capCopySlot = -1;
	if (!s_capReady) return;
	s_capReady = false;
	s_lzFlushing = true;   // the pending lines are being replaced, never flushed (no own-engine barrier can hit an LCDC bank anyway)
	if (cs >= 0 && s_lzRendered == 0 && s_lzSeen == kDsBScreenH && GPU_DispCaptureSourceAWidth() == kDsBScreenW) {
		gxDsCapRegister(cs);
		s_lzFlushing = false;
#ifdef DSB_STATS
		++s_dsbCapGx;
#endif
		return;
	}
	PZ_SUB_SCOPE(PZ_2D_READBACK);
	if (!gxDsACapScreen(GXDS_SCREEN.gpu)) {
		for (int l = s_lzRendered; l < s_lzSeen; ++l) GPU_DispCaptureLine((u16)l, NULL);
		s_lzFlushing = false;
#ifdef DSB_STATS
		++s_dsbCapGx;
#endif
		return;
	}
	// (an armed slot whose capture changed shape since gxDsCapCopySlot holds the same image)
	const void *src = s_capSrc;
	if (cs >= 0) {
		src = g_gxDsCapSlot[cs].buf;
		gxFenceWait(s_fenceTok);
		DCInvalidateRange(g_gxDsCapSlot[cs].buf, kCapBytes);
	}
	u16 line[256];
#ifndef DSA_CAP_PERLINE   // A/B: the old per-line path
	// Task ph-perf: Source A screen (the common case; DISPCAPCNT cannot change during this loop).
	const int capW = s_capTiled ? GPU_DispCaptureSourceAWidth() : 0;
	if (capW) {
		for (int br = s_lzRendered >> 2; br * 4 < s_lzSeen; ++br)
			gxDsACapBlockRow(src, br, s_lzRendered, s_lzSeen, capW);
		s_lzFlushing = false;
#ifdef DSB_STATS
		++s_dsbCapGx;
		++g_gxDsCapStat[kGxDsCapWhyN + 3];
#endif
		return;
	}
#endif
	for (int l = s_lzRendered; l < s_lzSeen; ++l) {
		if (s_capTiled) {
			// RGB5A3 4x4 blocks, 64 per block row: line l is row (l & 3) of block row l >> 2.
			const u16 *s = (const u16 *)src + (u32)(l >> 2) * (kDsBScreenW * 4) + (u32)(l & 3) * 4;
			for (int x = 0; x < kDsBScreenW; x += 4, s += 16) {
				line[x] = gxDsACapTexel(s[0]); line[x + 1] = gxDsACapTexel(s[1]);
				line[x + 2] = gxDsACapTexel(s[2]); line[x + 3] = gxDsACapTexel(s[3]);
			}
		} else {
			const u16 *s = s_copyBackLinear + (u32)l * kDsBScreenW;
			for (int x = 0; x < kDsBScreenW; ++x) line[x] = gxDsACapTexel(s[x]);
		}
		GPU_DispCaptureLine((u16)l, (const u8 *)line);
	}
	s_lzFlushing = false;
#ifdef DSB_STATS
	++s_dsbCapGx;
	++g_gxDsCapStat[kGxDsCapWhyN + 3];
#endif
}
#endif

bool GXDS_API(RenderFrame)()
{
#if GXDS_LAZY_COMPILED
	if (s_lzSnapPend && gxDsLzSnapCheck())
		gxDsLzFlush(1);
#ifdef DSB_ABCMP
	// The in-process A/B compare needs the CPU compositor's result in GPU_screen before the GX pass
	// overwrites it: replay the pending lines first (this also exercises the deferred-render path
	// on every frame). The discard path is then a no-op, so ABCMP validates GX-vs-CPU, and the
	// forced-lazy replay build (see DSLZ_FORCE_LAZY) validates the deferral itself.
	gxDsLzFlush(2);
#endif
	if (gxDsHiddenFrame()) {
		gxDsLzDiscard();
		gxDsLzReset();
		return true;
	}
	gxDsLzOamPick();
#if GXDS_CORE == 0
	const bool seen = s_frameSawLine0;   // (else a skipped frame)
	s_why1x = NULL; s_hiPx = 0;
	s_hiAny3d = GXDS_SCREEN.gpu && GXDS_SCREEN.gpu->dispx_st->dispx_DISPCNT.bits.BG0_3D && GXDS_SCREEN.gpu->dispx_st->dispx_DISPCNT.bits.BG0_Enable;   // (for a frame that bails early)
#endif
	const bool handled = gxDsBRenderFrameImpl();
#if GXDS_CORE == 0
#ifdef GX_FALLBACK_LOG
	if (g_gxHiMode && !gxHiEnlarged(GXDS_SCREEN.offset ? 1 : 0)) GXFB(why1x = "layout");   // 2x was not wanted there, whoever drew the 3D (gxHiNote skips it)
#endif
	if (seen) gxHiNote(GXDS_SCREEN.offset ? 1 : 0, s_hiPx, !s_hiAny3d ? NULL : !handled ? (s_whyCpu ? s_whyCpu : "cpu") : s_hiPx == 1 ? (s_why1x ? s_why1x : "other") : NULL);
	s_whyCpu = NULL;
#endif
	gxDsLzOamUnpick();
#if GXDS_CORE == 0
	if (handled) { gxDsACaptureDiscarded(); gxDsHiCapDone(); }
	s_hiCapNew = -1;
#endif
	if (handled) gxDsLzDiscard(); else gxDsLzFlush(2);
#ifdef DSLZ_STATS
	++s_lzStFrames;
	if ((s_lzStFrames % 30) == 0) {
#ifdef HARNESS_PROFILE_SINK
		harness_profile_emitf(GXDS_TAG "lz n=%u defer=%u eager=%u disc=%u flushreg=%u flushdata=%u flushbail=%u flushoos=%u barrio=%u barrdata=%u databail=%u regseg=%u snap=%u snapsame=%u oamev=%u oampick=%u vburst=%u vunseen=%u",
		                      (unsigned)s_lzStFrames, (unsigned)s_lzStDeferredLines, (unsigned)s_lzStEagerLines, (unsigned)s_lzStDiscardFrames,
		                      (unsigned)s_lzStFlushRegLines, (unsigned)s_lzStFlushDataLines, (unsigned)s_lzStFlushBailLines, (unsigned)s_lzStFlushOosLines,
		                      (unsigned)s_lzStBarrierIo, (unsigned)s_lzStBarrierData, (unsigned)s_lzStDataBail, (unsigned)s_lzStRegSeg,
		                      (unsigned)s_lzStSnap, (unsigned)s_lzStSnapSame, (unsigned)s_lzStOamEv, (unsigned)s_lzStOamPick, (unsigned)s_lzStVramBurst, (unsigned)s_lzStVramUnseen);
		// Task 2d-bails-2: top register-barrier offsets (offset:barriers/lines) and segment-cap hits.
		char buf[160]; int len = 0;
		u8 used[0x80] = {0};
		for (int k = 0; k < 6; ++k) {
			int best = -1;
			for (int o = 0; o < 0x80; ++o)
				if (!used[o] && s_lzStIoOff[o] && (best < 0 || s_lzStIoOffLines[o] > s_lzStIoOffLines[best])) best = o;
			if (best < 0) break;
			used[best] = 1;
			len += snprintf(buf + len, sizeof(buf) - len, " %02x:%u/%u", best, (unsigned)s_lzStIoOff[best], (unsigned)s_lzStIoOffLines[best]);
		}
		buf[len] = 0;
		harness_profile_emitf(GXDS_TAG "lzio segcap=%u dcw=%u dcsame=%u dcxor=%08x io%s", (unsigned)s_lzStSegCap,
		                      (unsigned)s_lzStDcW, (unsigned)s_lzStDcSame, (unsigned)s_lzStDcXor, buf);
#endif
	}
#endif
	gxDsLzReset();
	return handled;
#else
	return gxDsBRenderFrameImpl();
#endif
}

// ROM change: frees everything the frames above allocated (RenderInit() and the lazy allocations
// make it again) and forgets what the textures held. The caller has drained the GPU (NDS_ReleaseGame).
void GXDS_API(RenderShutdown)()
{
	gxFenceWait(s_fenceTok);   // Task gpu-overlap: the GPU may still read what is freed below
#if GXDS_CORE == 0
	gxDsA3dWaitPass();
#endif
	for (int i = 0; i < 4; ++i) {
		free(s_bgPlane[i].texData); s_bgPlane[i].texData = NULL; s_bgPlane[i].texDataCap = 0; s_bgPlane[i].valid = false;
		free(s_bgPlaneFx[i].texData); s_bgPlaneFx[i].texData = NULL; s_bgPlaneFx[i].texDataCap = 0; s_bgPlaneFx[i].valid = false;
		free(s_bgPlane[i].tlutData); s_bgPlane[i].tlutData = NULL;
		free(s_bgPlaneFx[i].tlutData); s_bgPlaneFx[i].tlutData = NULL;
	}
	for (int i = 0; i < 128; ++i) {
		free(s_objTex[i].texData); s_objTex[i].texData = NULL; s_objTex[i].texDataCap = 0; s_objTex[i].valid = false;
		free(s_objTexFx[i].texData); s_objTexFx[i].texData = NULL; s_objTexFx[i].texDataCap = 0; s_objTexFx[i].valid = false;
		free(s_objTex[i].tlutData); s_objTex[i].tlutData = NULL;
		free(s_objTexFx[i].tlutData); s_objTexFx[i].tlutData = NULL;
	}
	free(s_bgBakeScratch); s_bgBakeScratch = NULL; s_bgBakeScratchCap = 0;
	free(s_objBakeScratch); s_objBakeScratch = NULL;
	free(s_backdropTexData); s_backdropTexData = NULL;
	free(s_copyBackBufs[0]); free(s_copyBackBufs[1]); s_copyBackBufs[0] = s_copyBackBufs[1] = s_copyBackBuf = NULL;
	free(s_hiBackBufs[0]); free(s_hiBackBufs[1]); s_hiBackBufs[0] = s_hiBackBufs[1] = NULL;
	s_hx = s_hy = 1;
#if GXDS_CORE == 0
	free(s_capHalfBuf); s_capHalfBuf = NULL;
	gxHiReset();
#endif
	free(s_copyBackLinear); s_copyBackLinear = NULL;
	free(s_blTex); s_blTex = NULL; s_blTexArea = 0;
	free(s_mosTex); s_mosTex = NULL; s_mosTexSize = -1;
	gxMaskTarget_Free(&s_owMask); s_owMaskInit = false; s_owRow0 = s_owRow1 = 0;
	gxMaskTarget_Free(&s_buMask); s_buMaskInit = false;
	gxMaskTarget_Free(&s_hideMask); s_hideMaskInit = false;
#if GXDS_CORE == 0
	gxDsCapDropAll();   // (the VRAM they stand for belongs to the game that is gone)
	for (int i = 0; i < kGxDsCapSlots; ++i) { free(g_gxDsCapSlot[i].buf); g_gxDsCapSlot[i].buf = NULL; }
	for (int i = 0; i < kGxDsHiCaps; ++i) { free(g_gxDsHiCap[i].buf); g_gxDsHiCap[i].buf = NULL; }
	s_hiCapMem = 0; s_hiLatch = false;
	free(s_3d.texData); s_3d.texData = NULL; s_3d.texDataCap = 0; s_3d.valid = false; s_3dPadBuf = NULL;
	free(s_3dFx.texData); s_3dFx.texData = NULL; s_3dFx.texDataCap = 0; s_3dFx.valid = false;
	free(s_3dLinear); s_3dLinear = NULL; free(s_3dScratch); s_3dScratch = NULL; s_3dScratchArea = 0; s_3dScanValid = false; s_3dLinearLazy = false;
	free(s_3dGx.texData); s_3dGx.texData = NULL; s_3dGx.texDataCap = 0; s_3dGx.valid = false; s_3dGxKey.valid = false;
#ifndef DSA_GXTEX_DIRECTCOPY
	free(s_3dGxBack.texData); s_3dGxBack.texData = NULL; s_3dGxBack.texDataCap = 0; s_3dGxBack.valid = false; s_3dGxPending = false;
	free(s_3dEarlyBuf); s_3dEarlyBuf = NULL; s_3dEarlyArea = 0; s_3dEarly.valid = false; s_3dEarlyWant = false;
#endif
	free(s_3dGxFx.texData); s_3dGxFx.texData = NULL; s_3dGxFx.texDataCap = 0; s_3dGxFx.valid = false;
	free(s_3dAlphaTexData); s_3dAlphaTexData = NULL; s_3dAlphaTexDataCap = 0; s_3dAlphaValid = false;
	free(s_3dRbAlpha); s_3dRbAlpha = NULL;
	gxMaskTarget_Free(&s_3dMask); s_3dMaskInit = false;
	s_3dClearCi = NULL;   // gx_ds_3d_render.cpp's, freed with it
	s_3dFxGpu.pending = false;
#endif
	s_bankMapCopyValid = false;
	s_initDone = false;
}
