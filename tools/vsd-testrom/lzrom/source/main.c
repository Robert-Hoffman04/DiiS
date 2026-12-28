// SPDX-License-Identifier: CC0-1.0
//
// DEFERRED-CPU-COMPOSITING TRANSITION fixture.
//
// The 2D CPU compositor is skipped on frames the GX path handles and only rendered (late) when a
// barrier / an out-of-scope line / a GX bail asks for it. Every case here changes behaviour
// FRAME BY FRAME (the frame counter f drives it), so a single run contains many transitions in
// both directions: quiet frames GX handles, frames with a mid-frame write, frames that bail. The
// test compares a per-frame hash of the whole output against the forced-CPU build (every frame
// must be byte-identical; the alpha effects are not used).
//
// Both engines always show content: main = 4 text BGs + 4 sprites (bank A BG, bank B OBJ), sub =
// 2 text BGs + 2 sprites (bank C BG, bank I OBJ); bank D = LCD (capture destination), bank E =
// LCD (invisible to both engines: writes there must NOT cost a barrier). The hblank IRQ handler
// performs the per-case mid-frame writes at fixed lines on the frames the case selects.
//
//   0  A: BG0HOFS write at line 96, every 8th frame               reg barrier, GX handles the bands
//   1  A: BG1 mosaic on for lines 100..149, every 6th frame        hook-time out-of-scope (mosaic)
//   2  A: WIN0 enabled lines 60..119, every 5th frame              window bands, GX handles
//   3  A: OBJ window on lines 80..149, every 5th frame             out-of-scope (objwin)
//   4  A: display capture armed mid-frame (line 96, every 4th frame) and in vblank (every 4th, offset 2)
//   5  A: DISPCNT display mode 0 for lines 100..149 (every 6th), mode 2 whole frame (every 6th, offset 3)
//   6  A: palette writes at line 90 (every other frame)
//   7  A: OAM (line 80), BG tile VRAM (line 70), BG map VRAM (line 130) writes on different frames
//   8  A: writes to bank E (invisible LCD VRAM) at lines 50 and 100 every frame  -> no barrier, all GX
//   9  A: VRAMCNT_A remapped to LCD for lines 80..139, every 4th frame
//  10  A: affine BG2 (mode 2): BG2X rewritten at line 100 every 3rd frame, mosaic reg set on others
//  11  A: MASTER_BRIGHT full white lines 0..99 every 4th frame; MOSAIC register set (unused) every 4th offset 2
//  12  B: BG0HOFS write at line 96, every 8th frame
//  13  B: BG1 mosaic on lines 100..149, every 6th frame
//  14  B: WIN0 lines 60..119, every 5th frame
//  15  B: palette (line 90), OAM (line 80), tile VRAM (line 70) writes, rotating
//  16  A+B: HOFS rewritten on EVERY line for 4 frames out of 16 (band overflow) 
//  17  A: DISPCNT BG_Mode 2 -> 0 at line 100, restored at 150, every 6th frame (BG2 affine <-> text)
//  18  A: POWCNT1 screen swap toggled at line 100, every 6th frame
//  19  A: forced blank lines 100..109, every 5th frame
//  20  A: ExBGxPalette_Enable toggled at line 100, every 6th frame
//  21  A: BLDCNT brighten on BG1 lines 40..89 (EVY 8) every 4th frame + alpha on BG3 lines 90..149 every 4th offset 2
//  22  A+B: every engine register written twice in one frame at different lines (A HOFS line 50, B VOFS line 60), every 3rd frame
//  23  A: BG1 tile + palette written in vblank ONLY (line 200), scene changes every 4th frame (dirty gate through GX)
//  24  A: odd frames = WIN0 (rows 0..169) + brighten (bail 'winfade', CPU quirk: the windowed backdrop pass reads the STALE `blend1`
//      left by the previous line's last layer); even frames = plain, BLDCNT with OBJ as 1st target (GX handles).
//      The CPU pass of an odd frame's line 0 therefore depends on the last layer of the previous (GX-handled) frame:
//      the deferred-line 'discard' path must replay that leftover (GPU_DiscardDeferredLines).
//  25  B: BG1CNT (map base + priority) and BLDCNT/BLDY (brighten BG1) rewritten at line 57 EVERY frame, reset in vblank
//      (the SM64DS stage sub-screen pattern; task 2d-bails-1 "register segments": no flush). Per frame (f % 5):
//      0 nothing else (BG1's map base changes too: GX bails 'bgcntchange', the rest of the frame is eager);
//      1 BG1CNT priority only + a second set at line 120 (BG0CNT priority, BLDY: 2 segments, GX handles, exact);
//      2-4 map base change as in 0, and:
//      2 + sub BG palette write at line 130 (data barrier: segments replayed, GX bails midframewrite);
//      3 + BG1 mosaic at line 140 (BG1CNT is a segment, the MOSAIC write flushes them, rest eager);
//      4 BLDY rewritten at 6 lines (more segments than the cap -> the plain flush; fade keys differ -> bail)
//  26  A: the same as 25 on Engine A
//  27  B: on even frames BG1 is disabled at line 80 and its BG1CNT map base changed in the same hblank (BG1 never
//      enabled again that frame; restored in vblank): the per-line 'bgcntchange' check never sees the new value on an
//      enabled line, the frame-end check must still bail (planes are baked from the frame-final BGxCNT).
//  28  B: sub = mode 2 (BG2 affine 128x128 wrap) + BG0/BG1; scroll / affine / window writes mid-frame become
//      register segments (task 2d-bails-2). Per frame (f % 6):
//      0 BG2X (32-bit) + BG2PB at line 57, BG0HOFS at 70, sub palette write at 130 (data barrier: segments
//        replayed on the CPU, GX bails midframewrite);  1 the same without the palette write (GX handles);
//      2 WIN0 on (vblank); BG2Y low/high halves at lines 40/41, WIN0H + WININ + WINOUT at 80, BG2Y (32-bit)
//        at 100, palette at 150;  3 one byte of BG2X at 50 (8-bit: still a flush), BG2PD at 90, BG2X at 91,
//        palette at 130;  4 BG2X rewritten at 7 lines (more segments than the cap), palette at 150;
//      5 BG2PA-PD (32-bit pairs) + BG2X at 60, BG2X again at 61, BG0VOFS at 62 (GX handles).
//  29  mid-frame DISPCNT writes become register segments (task 2d-bails-3). Per frame (f % 6):
//      0 B: same-value DISPCNT (32-bit) at 56, palette at 130 (segments replayed on the CPU);
//      1 B: BG1 off at 60, OBJ off at 80, BG1 on at 100, OBJ on at 120, palette at 150;  2 the same, no palette (GX);
//      3 B: OBJ 1D boundary 32 -> 64 KB at 70 (the sprite tiles move), same-value high half (16-bit) at 90, palette at 140;
//      4 B: 8-bit write of DISPCNT byte 1 (BG0 off; DeSmuME re-derives nothing) at 50, display mode 0 at 90 (out of
//        scope: the pending lines are flushed with their segments), palette at 60;
//      5 A: same-value DISPCNT at 40 (GX), BG2 off at 70, WIN0 on at 100, palette at 150.
//  30  B: OBJ window (task kn-perf: in scope only while empty). A 32x32 window sprite at (70,50), WINOBJ = BG1,
//      WINOUT = BG0|OBJ, WIN0 (150..230 x 100..170) = BG1|OBJ. Per frame (f % 4):
//      0 window sprite with opaque texels (non-empty OBJ window: GX bails objwin);  1 the same sprite on all-zero
//      tiles (empty: GX handles, WINOUT everywhere outside WIN0);  2 as 1, h-flipped and WIN0 off (WINOUT on the
//      whole screen);  3 OBJ window off.
//  31  A+B: OBJ mosaic (task 44). Every sprite has its OAM Mosaic bit set. GPU.cpp mosaics sprites with the MOSAIC
//      register's BG sizes (bits 0-7), so GX handles a frame only while those are 0 on every line. Per frame (f % 4):
//      0 MOSAIC = 0 (GX handles);  1 MOSAIC = 0x3300, OBJ sizes only (no effect in GPU.cpp: GX handles);
//      2 MOSAIC = 0x0033 (sprites in 4x4 blocks: GX bails objmosaic);  3 MOSAIC = 0 until line 100, then 0x0033
//      (mid-frame MOSAIC write: flush, bail).
//  32  A+B: non-empty OBJ window (item 44: the s_owMask texture). A: window sprites OAM 4 (32x32 16-colour, over
//      sprite 1) and 5 (over the WIN0 corner); B: OAM 2 (32x32 16-colour, over sprite 1) and 3 (16x16 256-colour,
//      over the WIN0 corner). WIN0 150..230 x 100..170 = BG1|OBJ; WINOUT = A BG0|BG2|OBJ, B BG0|OBJ; WINOBJ =
//      A BG1|BG3, B BG1. Per frame (f % 4): 0 plain;  1 window sprites h+v-flipped, WIN0 off, brighten (EVY 8,
//      1st target BG1|BG3|OBJ|BD) with the effect on in WINOUT and WINOBJ;  2 as 1 with WIN0 on and the WINOBJ
//      effect off (per-pixel effect: GX bails objwinfx);  3 plain, OBJ off for lines 80..139 (no OBJ window there).
//  33  A+B: bitmap OBJ (item 44). OBJ VRAM from 4 KB up holds hashed direct colour (bit 15 clear on ~1/3 of the
//      texels). Per engine 4 bitmap sprites: 32x32 alpha 7, 32x32 alpha 15, 16x16 alpha 0 (not drawn), 16x16 alpha 3
//      h+v-flipped; all sprites (the 2 / 4 ordinary ones too) at the priority of the lowest BG (A BG1 prio 3, B BG1
//      prio 2), disjoint boxes. Bitmap mapping per (f / 4) % 4: 1D 128 B; 2D 128 px; A 2D 256 px (B 2D 128 px);
//      A 1D 256 B (B 1D 128 B). Per
//      frame (f % 4), BLDALPHA EVA 4 / EVB 12: 0 alpha effect, no 1st target, 2nd target BG1|BD (bitmap sprites
//      blend with their own alpha);  1 the same, 2nd target BG0 only (nothing beneath is a 2nd target: no blend);
//      2 as 0 with OBJ as 1st target (ordinary sprites blend 4/12, bitmap ones still their own alpha: LEGO Indy);
//      3 brighten EVY 8 on OBJ|BG1, 2nd target BG1|BD (bitmap sprites brightened, then blended).
//  34  A+B: mid-frame palette / OAM writes (task midframewrite: snapshot at the first write, compared at the next line).
//      Per frame (f % 4): 0 net-zero writes (a value written and put back in the same hblank): A BG palette at line 89,
//      A OAM 3 attr2 at 119 (sprite rows 110..141), B OBJ palette 14 at 59, B OAM 1 attr2 at 79 + B BG0HOFS (segment),
//      A BG0HOFS at 49 (GX handles both engines);  1 A BG palette 1..15 changed at 89 and put back at 90 (only line 91
//      sees it), B OAM 1 palette bank changed at 84 (lines 85..101; restored by oamUpdate): both bail midframewrite,
//      the pending lines render from the snapshot;  2 A BG palette 12 changed at 69 and a MOSAIC = 0 write in the same
//      hblank (register flush while the snapshot is pending: A bails), B OAM 0 net-zero + BG0HOFS at 99 (B GX);
//      3 nothing (GX).
//  35  A+B: mid-frame VRAMCNT remaps of the 3D banks (task vramcnt; MKDS / PH do this around texture uploads): bank D =
//      texture slot 0, bank E = texture palette (neither feeds a 2D engine). Per frame (f % 4): 0 D -> LCD at line 59,
//      64 bytes written through LCDC, D back at 60; D -> LCD again at 99 / back at 100 by a 16-bit VRAMCNT_C+D write
//      (C rewritten with its own value); E -> LCD at 129, LCDC writes, back at 130 (GX handles both engines);  1 D in LCD
//      for lines 60..139, plus a same-value VRAMCNT_A write at 69 (GX);  2 display capture armed in vblank (source A,
//      to bank D, which is LCD this frame), D -> texture at 80 and back to LCD at 81 (capture target remapped: A bails,
//      the CPU skips line 81's capture);  3 nothing (GX).
//  36  A+B: mid-frame VRAMCNT remaps of the 2D banks (must still bail). Per frame (f % 4): 0 bank A (main BG) -> LCD
//      lines 80..139 (A bails, B GX);  1 bank C (sub BG) -> LCD lines 60..99 (B bails, A GX);  2 bank I (sub OBJ) -> LCD
//      for line 90 (B bails);  3 bank B (main OBJ) -> LCD for line 20 (A bails).
//  37  A+B: display mode 0 (display off: white, then MASTER_BRIGHT; task dispmode). A in BG mode 2 (affine BG2). Per
//      frame (f % 4): 0 both engines mode 0, no MASTER_BRIGHT (white);  1 both mode 0: A darken 5, darken 11 from line
//      80, A BG0HOFS + BG palette written at line 121; B darken 16 (saturated) lines 0..99, brighten 7 from line 100;
//      2 A mode 0 for lines 0..99, mode 1 from line 100 (mixed: bails); B mode 0, darken 8;  3 both mode 1 (GX).
//  38  A+B: affine registers rewritten at every hblank (task nsmb-slow; NSMB's end-of-level scene HDMAs the whole BG3 matrix +
//      reference point), more segments than the 4 full ones, both engines in BG mode 2 with a rotscale BG2. Per frame (f % 6):
//      0 PA-PD, X, Y on every line, no palette write: GX handles the frame;  1 the same, the BG palette changed at line 129
//      (bails: the pending lines render with their own registers);  2 as 1, X only, with a BLDCNT write after it at lines
//      40 / 80 (a compact entry turned into a full one) and one before it at 100;  3 X / Y only on lines 0..90;
//      4 BG0HOFS on every line, X / PB on every 5th, X poked 8-bit (no reload, flushes) at 60;  5 X by two 16-bit writes, BG3 too.
//  39  A+B: random mid-frame VRAM writes (a 32-byte tile, sometimes a map entry) at 1-3 random lines a frame, under 12 random
//      sprites an engine (all sizes, flips, 16 / 256 colours, rot/scale, 1D and 2D mapping, bitmap), BGs scrolled at random. GX
//      keeps the frames whose writes no line above reads and must bail on the others. (The scenes also hit GX / CPU differences that have nothing to do with the writes: see 40.)
//  40  as 39 with the same writes in vblank, so every frame is GX's: GxAccurate may differ from
//      Software in a frame of 39 only where it does in 40.

#include <nds.h>
#include <stdio.h>

#ifndef LZ_CASE
#define LZ_CASE 0
#endif

#define R16(a) (*(volatile u16 *)(a))
#define R32(a) (*(volatile u32 *)(a))
#define A_DISPCNT R32(0x04000000)
#define A_BG0CNT  R16(0x04000008)
#define A_BG1CNT  R16(0x0400000A)
#define A_BG2CNT  R16(0x0400000C)
#define A_BG0HOFS R16(0x04000010)
#define A_BG0VOFS R16(0x04000012)
#define A_BG2X    R32(0x04000028)
#define A_WIN0H   R16(0x04000040)
#define A_WIN0V   R16(0x04000044)
#define A_WININ   R16(0x04000048)
#define A_WINOUT  R16(0x0400004A)
#define A_MOSAIC  R16(0x0400004C)
#define A_BLDCNT  R16(0x04000050)
#define A_BLDALPHA R16(0x04000052)
#define A_BLDY    R16(0x04000054)
#define A_DISPCAPCNT R32(0x04000064)
#define A_MBRIGHT R16(0x0400006C)
#define B_DISPCNT R32(0x04001000)
#define B_MBRIGHT R16(0x0400106C)
#define B_BG0HOFS R16(0x04001010)
#define B_BG0VOFS R16(0x04001012)
#define B_WIN0H   R16(0x04001040)
#define B_WIN0V   R16(0x04001044)
#define B_WININ   R16(0x04001048)
#define B_WINOUT  R16(0x0400104A)
#define B_MOSAIC  R16(0x0400104C)
#define B_BG1CNT  R16(0x0400100A)
#define B_BG0CNT  R16(0x04001008)
#define B_BLDCNT  R16(0x04001050)
#define B_BLDY    R16(0x04001054)
#define B_BG2CNT  R16(0x0400100C)
#define B_BG2PA   R16(0x04001020)
#define B_BG2PB   R16(0x04001022)
#define B_BG2PC   R16(0x04001024)
#define B_BG2PD   R16(0x04001026)
#define B_BG2X    R32(0x04001028)
#define B_BG2Y    R32(0x0400102C)
#define R_POWCNT1 R16(0x04000304)
#define R_VRAMCNT_A (*(volatile u8 *)0x04000240)
#define R8(a) (*(volatile u8 *)(a))

#define L_BG0 1
#define L_BG1 2
#define L_BG2 4
#define L_BG3 8
#define L_OBJ 16
#define L_BD  32

#define VRAM_A_BASE ((u8 *)0x06000000)
#define VRAM_C_BASE ((u8 *)0x06200000)

static volatile int f;   // frame counter (advanced once per vblank in main)

static u8 hashb(int a, int b) { u32 h = (u32)a * 2654435761u ^ (u32)b * 40503u; h ^= h >> 13; h *= 0x5bd1e995; return (u8)(h >> 11); }

static void fillTiles4(u8 *dst, int nTiles, int seed)
{
	for (int t = 0; t < nTiles; t++)
		for (int y = 0; y < 8; y++)
			for (int x = 0; x < 4; x++) {
				u8 lo = hashb(t + seed * 977, y * 8 + x * 2) % 16, hi = hashb(t + seed * 977, y * 8 + x * 2 + 1) % 16;
				if (lo < 11) lo = 0;
				if (hi < 11) hi = 0;
				if (t == 0) lo = hi = 0;
				dst[t * 32 + y * 4 + x] = (u8)(lo | (hi << 4));
			}
}

static void fillMap(u16 *m, int seed)
{
	for (int i = 0; i < 32 * 32; i++)
		m[i] = (u16)((hashb(i, 31 + seed) % 64) | (((hashb(i, 77 + seed)) & 3) << 10) | (((hashb(i, 5 + seed)) & 15) << 12));
}

// affine BG2 (mode 1, 256x256 8bpp): one tile-map byte per 8x8 tile, tiles = 256-colour
static void setupAffine(void)
{
	u8 *tiles = VRAM_A_BASE + 0x10000;   // char block 4 (64KB..) : 64 tiles of 64 bytes
	for (int t = 0; t < 64; t++)
		for (int i = 0; i < 64; i++)
			tiles[t * 64 + i] = (u8)(((hashb(t, i) % 6) == 0) ? 0 : (1 + (hashb(t, i + 100) % 200)));
	u8 *map = VRAM_A_BASE + 0xE000;     // screen block 28 (0xE000): 16x16 tile map (128x128 px)
	for (int i = 0; i < 16 * 16; i++) map[i] = (u8)(hashb(i, 3) % 64);
}

static void setupEngines(void)
{
	// main: banks A (BG) / B (OBJ); sub: C (BG) / I (OBJ); D, E = LCD
	vramSetBankA(VRAM_A_MAIN_BG);
	vramSetBankB(VRAM_B_MAIN_SPRITE);
	vramSetBankC(VRAM_C_SUB_BG);
	vramSetBankI(VRAM_I_SUB_SPRITE);
	vramSetBankD(VRAM_D_LCD);
	vramSetBankE(VRAM_E_LCD);
	for (int i = 0; i < 0x20000; i++) VRAM_A_BASE[i] = 0;
	for (int i = 0; i < 0x20000; i++) VRAM_C_BASE[i] = 0;
	for (int i = 0; i < 256; i++) {
		BG_PALETTE[i]         = RGB15((i * 5 + 9) & 31, (i * 11 + 4) & 31, (i * 7 + 17) & 31);
		SPRITE_PALETTE[i]     = RGB15((i * 13 + 3) & 31, (i * 3 + 20) & 31, (i * 9 + 1) & 31);
		BG_PALETTE_SUB[i]     = RGB15((i * 3 + 5) & 31, (i * 9 + 14) & 31, (i * 5 + 2) & 31);
		SPRITE_PALETTE_SUB[i] = RGB15((i * 7 + 11) & 31, (i * 5 + 8) & 31, (i * 13 + 6) & 31);
	}
	BG_PALETTE[0] = RGB15(6, 21, 13);
	BG_PALETTE_SUB[0] = RGB15(20, 6, 9);
	// main: char blocks 0..2 (16KB), maps at screen blocks 24..27
	fillTiles4(VRAM_A_BASE + 0x0000, 64, 1);
	fillTiles4(VRAM_A_BASE + 0x4000, 64, 2);
	fillTiles4(VRAM_A_BASE + 0x8000, 64, 3);
	for (int b = 0; b < 4; b++) fillMap((u16 *)(VRAM_A_BASE + 0xC000 + b * 0x800), b);
	A_BG0CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(27) | BG_TILE_BASE(0) | BG_PRIORITY(1);
	REG_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(24) | BG_TILE_BASE(1) | BG_PRIORITY(3);
	REG_BG2CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(25) | BG_TILE_BASE(2) | BG_PRIORITY(2);
	REG_BG3CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(26) | BG_TILE_BASE(0) | BG_PRIORITY(0);
#if LZ_CASE == 10 || LZ_CASE == 17 || LZ_CASE == 38
	setupAffine();
#endif
	// sub: char blocks 0..1, maps at screen blocks 24, 25
	fillTiles4(VRAM_C_BASE + 0x0000, 64, 5);
	fillTiles4(VRAM_C_BASE + 0x4000, 64, 6);
	fillMap((u16 *)(VRAM_C_BASE + 0xC000), 7);
	fillMap((u16 *)(VRAM_C_BASE + 0xC800), 8);
	REG_BG0CNT_SUB = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(24) | BG_TILE_BASE(0) | BG_PRIORITY(1);
	REG_BG1CNT_SUB = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(25) | BG_TILE_BASE(1) | BG_PRIORITY(2);
#if LZ_CASE == 28 || LZ_CASE == 38
	// sub BG2 rotscale: 128x128 map (16x16 tiles, screen block 28 = 0xE000), 256-colour tiles at char block 4
	{
		u8 *tiles = VRAM_C_BASE + 0x10000;
		for (int t = 0; t < 64; t++)
			for (int i = 0; i < 64; i++)
				tiles[t * 64 + i] = (u8)(((hashb(t, i + 7) % 6) == 0) ? 0 : (1 + (hashb(t, i + 300) % 200)));
		u8 *map = VRAM_C_BASE + 0xE000;
		for (int i = 0; i < 16 * 16; i++) map[i] = (u8)(hashb(i, 9) % 64);
	}
	B_BG2CNT = BG_RS_16x16 | BG_MAP_BASE(28) | BG_TILE_BASE(4) | BG_WRAP_ON | BG_PRIORITY(2);
#endif
}

static u16 *gfxA, *gfxB;
static void setupObjs(void)
{
	oamInit(&oamMain, SpriteMapping_1D_32, false);
	oamInit(&oamSub, SpriteMapping_1D_32, false);
	gfxA = oamAllocateGfx(&oamMain, SpriteSize_32x32, SpriteColorFormat_16Color);
	fillTiles4((u8 *)gfxA, 16, 9);
	gfxB = oamAllocateGfx(&oamSub, SpriteSize_32x32, SpriteColorFormat_16Color);
	fillTiles4((u8 *)gfxB, 16, 12);
	static const int px[4] = { 8, 100, 180, 30 };
	static const int py[4] = { 10, 20, 8, 110 };
	for (int i = 0; i < 4; i++)
		oamSet(&oamMain, i, px[i], py[i], (i & 1) ? 2 : 0, i & 7, SpriteSize_32x32, SpriteColorFormat_16Color, gfxA, -1, false, false, false, false, false);
	for (int i = 4; i < 128; i++) oamMain.oamMemory[i].isHidden = true;
	for (int i = 0; i < 2; i++)
		oamSet(&oamSub, i, 20 + i * 90, 30 + i * 40, i & 1, i & 7, SpriteSize_32x32, SpriteColorFormat_16Color, gfxB, -1, false, false, false, false, false);
	for (int i = 2; i < 128; i++) oamSub.oamMemory[i].isHidden = true;
}
#if LZ_CASE == 32
static u16 *gfxB8;   // 16x16 256-colour window sprite (sub)
#endif
#if LZ_CASE == 33
// raw bitmap-OBJ OAM entry: attr0 = y | mode 3 | square, attr1 = x | flips | size, attr2 = tile | prio | alpha
static void bmpObj(OamState *o, int i, int x, int y, int sz, int tile, int prio, int alpha, bool fl)
{
	o->oamMemory[i].attribute[0] = (u16)((y & 0xFF) | (3u << 10));
	o->oamMemory[i].attribute[1] = (u16)((x & 0x1FF) | (fl ? (3u << 12) : 0) | ((u16)sz << 14));
	o->oamMemory[i].attribute[2] = (u16)(tile | (prio << 10) | (alpha << 12));
}
static void fillBmp(u16 *dst, int n, int seed)
{
	for (int i = 0; i < n; i++)
		dst[i] = (u16)(((hashb(i, seed) % 3) ? 0x8000 : 0) | (hashb(i, seed + 1) & 0x7F) << 8 | hashb(i, seed + 2));
}
#endif
#if LZ_CASE == 30
static u16 *gfxBz;   // all-zero (transparent) 32x32 16-colour tiles for the empty window sprite
#endif

// ---- per-case hblank handler: writes at fixed lines (the write lands for the NEXT line) ----
static int vc(void) { return REG_VCOUNT; }
// direct hardware OAM write (libnds' oamMemory is only a RAM shadow copied at vblank): entry attr1.X
static void hwOamX(u32 base, int idx, int x) { volatile u16 *a = (volatile u16 *)(base + idx * 8 + 2); *a = (u16)((*a & 0xFE00) | (x & 0x1FF)); }

#if LZ_CASE == 39 || LZ_CASE == 40
static u32 rnd(u32 a, u32 b) { u32 x = a * 0x9E3779B1u ^ b * 0x85EBCA77u; x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12; x *= 0x297A2D39u; return x ^ (x >> 15); }
static void randomWrite(int ff, int k)
{
	const u32 w = rnd(ff, k * 8 + 1), sub = (w & 1) ? 0x200000 : 0;
	volatile u16 *d;
	if (w & 2) d = (volatile u16 *)(0x06400000 + sub + (rnd(ff, k * 8 + 2) % (sub ? 512 : 1024)) * 32);
	else if (w & 0x1C) d = (volatile u16 *)(0x06000000 + sub + (rnd(ff, k * 8 + 2) % 3) * 0x4000 + (rnd(ff, k * 8 + 3) % 64) * 32);
	else { ((volatile u16 *)(0x0600C000 + sub))[rnd(ff, k * 8 + 2) % 0x800] = (u16)(w >> 8 & 0x3F); return; }
	for (int i = 0; i < 16; i++) d[i] = (u16)rnd(ff, 100 + i);
}
static void randomScene(int ff)   // in vblank
{
	for (int e = 0; e < 2; e++) {
		volatile u16 *o = (volatile u16 *)(0x07000000 + e * 0x400);
		const u32 m = rnd(ff, 40 + e);
		for (int i = 0; i < 128; i++) {
			if (i >= 12) { o[i * 4] = 0x200; continue; }
			const u32 a = rnd(ff, 1000 + e * 500 + i), b = rnd(ff, 2000 + e * 500 + i);
			const u32 bmp = (a & 0xF0000) == 0 ? 3u << 10 : 0, rs = bmp ? 0 : (a >> 20 & 7) == 0 ? 1u << 8 : (a >> 20 & 7) == 1 ? 3u << 8 : 0;
			const u32 shape = (a >> 24) % 3;
			o[i * 4] = (u16)((a & 0xFF) | rs | bmp | (!bmp && (a & 0x800000) ? 1u << 13 : 0) | shape << 14);
			o[i * 4 + 1] = (u16)((b & 0xFF) | (rs ? 0 : (b >> 8 & 3) << 12) | (b >> 10 & 3) << 14);
			o[i * 4 + 2] = (u16)((b >> 12 & (e ? 0xFF : 0x1FF)) | (b >> 21 & 3) << 10 | (b >> 23 & 15) << 12);
		}
		o[3] = (u16)(180 + (m & 127)); o[7] = (u16)(m >> 7 & 63); o[11] = (u16)-(m >> 13 & 63); o[15] = (u16)(180 + (m >> 19 & 127));
		R32(0x04000000 + e * 0x1000) = (R32(0x04000000 + e * 0x1000) & ~0x70u) | ((m >> 26 & 7) << 4);
		for (int i = 0; i < 4; i++) R32(0x04000010 + e * 0x1000 + i * 4) = rnd(ff, 60 + e * 4 + i) & 0x01FF01FF;
	}
}
#endif

static void hb(void)
{
	const int L = vc(), ff = f;
#if LZ_CASE == 0
	if ((ff & 7) == 3 && L == 95) A_BG0HOFS = 100;      // (reset in vblank by main)
#elif LZ_CASE == 1
	if ((ff % 6) == 2) { if (L == 99) { A_BG1CNT |= BG_MOSAIC_ON; A_MOSAIC = 0x0033; } else if (L == 149) { A_BG1CNT &= ~BG_MOSAIC_ON; A_MOSAIC = 0; } }
#elif LZ_CASE == 2
	if ((ff % 5) == 1) { if (L == 59) A_DISPCNT |= (1u << 13); else if (L == 119) A_DISPCNT &= ~(1u << 13); }
#elif LZ_CASE == 3
	if ((ff % 5) == 1) { if (L == 79) A_DISPCNT |= (1u << 15); else if (L == 149) A_DISPCNT &= ~(1u << 15); }
#elif LZ_CASE == 31
	if ((ff & 3) == 3 && L == 99) { A_MOSAIC = 0x0033; B_MOSAIC = 0x0033; }   // (reset in vblank by main)
#elif LZ_CASE == 32
	if ((ff & 3) == 3) {
		if (L == 79) { A_DISPCNT &= ~(1u << 12); B_DISPCNT &= ~(1u << 12); }
		else if (L == 139) { A_DISPCNT |= (1u << 12); B_DISPCNT |= (1u << 12); }
	}
#elif LZ_CASE == 4
	if ((ff & 3) == 0 && L == 95) A_DISPCAPCNT = (1u << 31) | (0u << 29) | (3u << 20) | (0u << 18) | (3u << 16) | 16;
#elif LZ_CASE == 5
	if ((ff % 6) == 2) { if (L == 99) A_DISPCNT &= ~(3u << 16); else if (L == 149) A_DISPCNT |= (1u << 16); }
#elif LZ_CASE == 6
	if ((ff & 1) == 0 && L == 89) { for (int i = 1; i < 16; i++) BG_PALETTE[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
#elif LZ_CASE == 7
	if ((ff & 3) == 1 && L == 79) { hwOamX(0x07000000, 1, 40 + (ff & 15)); }
	if ((ff & 3) == 2 && L == 69) { for (int i = 0; i < 32; i++) VRAM_A_BASE[0x4000 + 32 * 5 + i] ^= 0xFF; }
	if ((ff & 3) == 3 && L == 129) { ((u16 *)(VRAM_A_BASE + 0xC000))[40] = (u16)(hashb(ff, 1) % 64); }
#elif LZ_CASE == 8
	if (L == 49 || L == 99) { for (int i = 0; i < 16; i++) ((volatile u16 *)0x06880000)[i] = (u16)(ff * 7 + i + L); }
#elif LZ_CASE == 9
	if ((ff & 3) == 0) { if (L == 79) R_VRAMCNT_A = 0x80; /* bank A -> LCD (MST 0) */ else if (L == 139) R_VRAMCNT_A = 0x81; /* main BG, offset 0 */ }
#elif LZ_CASE == 10
	if ((ff % 3) == 1 && L == 99) A_BG2X = 40 * 256 + (ff & 255);
	if ((ff % 3) == 2 && L == 40) A_MOSAIC = 0x0011;
	if ((ff % 3) == 2 && L == 41) A_MOSAIC = 0;
#elif LZ_CASE == 11
	if ((ff & 3) == 1 && L == 99) A_MBRIGHT = 0;     // white (set in vblank) for lines 0..99
	if ((ff & 3) == 3 && L == 5) A_MOSAIC = 0;       // (MOSAIC register nonzero with no layer using it, set in vblank, cleared at line 6)
#elif LZ_CASE == 12
	if ((ff & 7) == 3 && L == 95) B_BG0HOFS = 100;
#elif LZ_CASE == 13
	if ((ff % 6) == 2) { if (L == 99) { B_BG1CNT |= BG_MOSAIC_ON; B_MOSAIC = 0x0033; } else if (L == 149) { B_BG1CNT &= ~BG_MOSAIC_ON; B_MOSAIC = 0; } }
#elif LZ_CASE == 14
	if ((ff % 5) == 1) { if (L == 59) B_DISPCNT |= (1u << 13); else if (L == 119) B_DISPCNT &= ~(1u << 13); }
#elif LZ_CASE == 15
	if ((ff % 3) == 0 && L == 89) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
	if ((ff % 3) == 1 && L == 79) { hwOamX(0x07000400, 0, 30 + (ff & 15)); }
	if ((ff % 3) == 2 && L == 69) { for (int i = 0; i < 32; i++) VRAM_C_BASE[0x4000 + 32 * 5 + i] ^= 0xFF; }
#elif LZ_CASE == 16
	if ((ff & 15) >= 8 && (ff & 15) < 12 && L < 191) { A_BG0HOFS = (u16)(L * 3); B_BG0VOFS = (u16)(L * 2); }
#elif LZ_CASE == 17
	if ((ff % 6) == 2) { if (L == 99) A_DISPCNT = (A_DISPCNT & ~7u) | 0u; else if (L == 149) A_DISPCNT = (A_DISPCNT & ~7u) | 2u; }
#elif LZ_CASE == 18
	if ((ff % 6) == 1) { if (L == 99) R_POWCNT1 ^= (1u << 15); else if (L == 149) R_POWCNT1 ^= (1u << 15); }
#elif LZ_CASE == 19
	if ((ff % 5) == 0) { if (L == 99) A_DISPCNT |= (1u << 7); else if (L == 109) A_DISPCNT &= ~(1u << 7); }
#elif LZ_CASE == 20
	if ((ff % 6) == 2) { if (L == 99) A_DISPCNT ^= (1u << 30); else if (L == 149) A_DISPCNT ^= (1u << 30); }
#elif LZ_CASE == 21
	if ((ff & 3) == 0) { if (L == 39) { A_BLDCNT = (2 << 6) | L_BG1; A_BLDY = 8; } else if (L == 89) A_BLDCNT = 0; }
	if ((ff & 3) == 2) { if (L == 89) { A_BLDCNT = (1 << 6) | L_BG3 | ((L_BG1 | L_BD) << 8); A_BLDALPHA = 9 | (7 << 8); } else if (L == 149) A_BLDCNT = 0; }
#elif LZ_CASE == 25 || LZ_CASE == 26
	{
#if LZ_CASE == 25
		volatile u16 *cnt0 = &B_BG0CNT, *cnt1 = &B_BG1CNT, *bld = &B_BLDCNT, *bldy = &B_BLDY, *mos = &B_MOSAIC;
		volatile u16 *pal = BG_PALETTE_SUB;
		const u16 map1 = BG_MAP_BASE(24), map1b = BG_MAP_BASE(25), map0 = BG_MAP_BASE(24);   // map1b = BG1's own
#else
		volatile u16 *cnt0 = &A_BG0CNT, *cnt1 = &A_BG1CNT, *bld = &A_BLDCNT, *bldy = &A_BLDY, *mos = &A_MOSAIC;
		volatile u16 *pal = BG_PALETTE;
		const u16 map1 = BG_MAP_BASE(25), map1b = BG_MAP_BASE(24), map0 = BG_MAP_BASE(27);   // map1b = BG1's own
#endif
		const int v = ff % 5;
		if (L == 56) {
#ifndef LZ_NOCNT
			*cnt1 = BG_32x32 | BG_COLOR_16 | (v == 1 ? map1b : map1) | BG_TILE_BASE(1) | BG_PRIORITY(0);
#endif
			if (v == 1) R32((u32)bld) = (2 << 6) | L_BG1;   // 32-bit BLDCNT+BLDALPHA, like SM64DS
			else *bld = (2 << 6) | L_BG1;
			*bldy = 8;
		}
		if (v == 1 && L == 119) { *cnt0 = BG_32x32 | BG_COLOR_16 | map0 | BG_TILE_BASE(0) | BG_PRIORITY(3); *bldy = 8; }
#ifndef LZ_NOPAL
		if (v == 2 && L == 129) { for (int i = 1; i < 16; i++) pal[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
#endif
		if (v == 3 && L == 139) { *cnt1 = BG_32x32 | BG_COLOR_16 | map1b | BG_TILE_BASE(1) | BG_PRIORITY(0) | BG_MOSAIC_ON; *mos = 0x0033; }
		if (v == 4 && (L == 19 || L == 39 || L == 59 || L == 79 || L == 99 || L == 119)) *bldy = (u16)(L / 10);
	}
#elif LZ_CASE == 27
	if ((ff & 1) == 0 && L == 79) {
		B_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(24) | BG_TILE_BASE(1) | BG_PRIORITY(2);
		B_DISPCNT &= ~(1u << 9);
	}
#elif LZ_CASE == 28
	{
		const int v = ff % 6;
		if (v <= 1) {
			if (L == 56) { B_BG2X = (u32)((20 + (ff & 63)) * 256); B_BG2PB = (u16)(40 + (ff & 7)); }
			if (L == 69) B_BG0HOFS = 37;
			if (v == 0 && L == 129) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		} else if (v == 2) {
			if (L == 39) R16(0x0400102C) = (u16)(0x80 + (ff & 0xFF));
			if (L == 40) R16(0x0400102E) = 0;
			if (L == 79) { B_WIN0H = (30 << 8) | 200; B_WININ = L_BG2 | L_OBJ; B_WINOUT = L_BG0 | L_BG1; }
			if (L == 99) B_BG2Y = (u32)(-12 * 256);
			if (L == 149) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		} else if (v == 3) {
			if (L == 49) *(volatile u8 *)0x04001029 = (u8)(5 + (ff & 3));
			if (L == 89) B_BG2PD = 300;
			if (L == 90) B_BG2X = (u32)(7 * 256 + ff);
			if (L == 129) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		} else if (v == 4) {
			if (L == 19 || L == 29 || L == 39 || L == 49 || L == 59 || L == 69 || L == 79) B_BG2X = (u32)(L * 64);
			if (L == 149) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		} else {
			if (L == 59) { R32(0x04001020) = (u32)(230 | (25u << 16)); R32(0x04001024) = (u32)((u16)-25 | (240u << 16)); B_BG2X = (u32)(3 * 256); }
			if (L == 60) B_BG2X = (u32)(9 * 256 + ff);
			if (L == 61) B_BG0VOFS = 11;
		}
	}
#elif LZ_CASE == 29
	{
		const int v = ff % 6;
		const u32 bd = B_DISPCNT;
		if (v == 0) {
			if (L == 55) B_DISPCNT = bd;
			if (L == 129) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		} else if (v <= 2) {
			if (L == 59) B_DISPCNT = bd & ~(1u << 9);
			if (L == 79) B_DISPCNT = bd & ~(1u << 12);
			if (L == 99) B_DISPCNT = bd | (1u << 9);
			if (L == 119) B_DISPCNT = bd | (1u << 12);
			if (v == 1 && L == 149) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		} else if (v == 3) {
			if (L == 69) B_DISPCNT = (bd & ~(3u << 20)) | (1u << 20);
			if (L == 89) R16(0x04001002) = R16(0x04001002);
			if (L == 139) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		} else if (v == 4) {
			if (L == 49) *(volatile u8 *)0x04001001 = (u8)((bd >> 8) & ~1u);
			if (L == 59) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
			if (L == 89) B_DISPCNT = bd & ~(3u << 16);
		} else {
			const u32 ad = A_DISPCNT;
			if (L == 39) A_DISPCNT = ad;
			if (L == 69) A_DISPCNT = ad & ~(1u << 10);
			if (L == 99) A_DISPCNT = ad | (1u << 13);
			if (L == 149) { for (int i = 1; i < 16; i++) BG_PALETTE[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
		}
	}
#elif LZ_CASE == 34
	{
		const int v = ff & 3;
		volatile u16 *oA = (volatile u16 *)0x07000000, *oB = (volatile u16 *)0x07000400;
		if (v == 0) {
			if (L == 49) A_BG0HOFS = 21;
			if (L == 89) { const u16 c = BG_PALETTE[13]; BG_PALETTE[13] = (u16)(c ^ 0x7FFF); BG_PALETTE[13] = c; }
			if (L == 119) { const u16 a = oA[3 * 4 + 2]; oA[3 * 4 + 2] = (u16)(a ^ 0xF000); oA[3 * 4 + 2] = a; }
			if (L == 59) { const u16 c = SPRITE_PALETTE_SUB[14]; SPRITE_PALETTE_SUB[14] = (u16)(c ^ 0x7FFF); SPRITE_PALETTE_SUB[14] = c; }
			if (L == 79) { const u16 a = oB[1 * 4 + 2]; oB[1 * 4 + 2] = (u16)(a ^ 0xF000); oB[1 * 4 + 2] = a; B_BG0HOFS = 9; }
		} else if (v == 1) {
			if (L == 89) { for (int i = 1; i < 16; i++) BG_PALETTE[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); }
			if (L == 90) { for (int i = 1; i < 16; i++) BG_PALETTE[i] = RGB15((i * 5 + 9) & 31, (i * 11 + 4) & 31, (i * 7 + 17) & 31); }
			if (L == 84) oB[1 * 4 + 2] ^= 0xF000;
		} else if (v == 2) {
			if (L == 69) { BG_PALETTE[12] ^= 0x7FFF; A_MOSAIC = 0; }
			if (L == 99) { const u16 a = oB[0 * 4 + 2]; oB[0 * 4 + 2] = (u16)(a ^ 0xF000); oB[0 * 4 + 2] = a; B_BG0HOFS = 5; }
		}
	}
#elif LZ_CASE == 35
	{
		const int v = ff & 3;
		volatile u16 *lcdD = (volatile u16 *)0x06860000, *lcdE = (volatile u16 *)0x06880000;
		if (v == 0) {
			if (L == 59) { R8(0x04000243) = 0x80; for (int i = 0; i < 32; i++) lcdD[(ff & 63) * 32 + i] = (u16)(ff * 5 + i); }
			if (L == 60) R8(0x04000243) = 0x83;
			if (L == 99) { R16(0x04000242) = 0x84 | (0x80 << 8); lcdD[0x4000 + (ff & 255)] = (u16)ff; }
			if (L == 100) R16(0x04000242) = 0x84 | (0x83 << 8);
			if (L == 129) { R8(0x04000244) = 0x80; for (int i = 0; i < 16; i++) lcdE[(ff & 31) * 16 + i] = (u16)(ff + i * 3); }
			if (L == 130) R8(0x04000244) = 0x83;
		} else if (v == 1) {
			if (L == 59) R8(0x04000243) = 0x80;
			if (L == 69) R_VRAMCNT_A = 0x81;
			if (L == 139) R8(0x04000243) = 0x83;
		} else if (v == 2) {
			if (L == 80) R8(0x04000243) = 0x83;
			if (L == 81) R8(0x04000243) = 0x80;
		}
	}
#elif LZ_CASE == 36
	{
		const int v = ff & 3;
		if (v == 0) { if (L == 79) R_VRAMCNT_A = 0x80; else if (L == 139) R_VRAMCNT_A = 0x81; }
		if (v == 1) { if (L == 59) R8(0x04000242) = 0x80; else if (L == 99) R8(0x04000242) = 0x84; }
		if (v == 2) { if (L == 89) R8(0x04000249) = 0x80; else if (L == 90) R8(0x04000249) = 0x82; }
		if (v == 3) { if (L == 19) R8(0x04000241) = 0x80; else if (L == 20) R8(0x04000241) = 0x82; }
	}
#elif LZ_CASE == 37
	{
		const int v = ff & 3;
		if (v == 1) {
			if (L == 79) A_MBRIGHT = (2u << 14) | 11;
			if (L == 99) B_MBRIGHT = (1u << 14) | 7;
			if (L == 120) { A_BG0HOFS = 50; BG_PALETTE[2] = RGB15(ff & 31, 3, 9); }
		}
		if (v == 2 && L == 99) A_DISPCNT |= (1u << 16);
	}
#elif LZ_CASE == 38
	if (L < 191) {
		const int v = ff % 6;
		for (u32 e = 0x04000000; e <= 0x04001000; e += 0x1000) {
			const s32 x = (s32)((12 + (hashb(L >> 2, 5) & 15)) * 256 + ff), y = (s32)((9 + L) * 256 - (L * L) + (ff & 31) * 64);
			if (v <= 1) {
				R32(e + 0x20) = (u32)(200 + (L & 63)) | (30u << 16);
				R32(e + 0x24) = (u32)(u16)(-30 + (L & 7)) | ((u32)(220 + (L & 15)) << 16);
				R32(e + 0x28) = (u32)x; R32(e + 0x2C) = (u32)y;
			} else if (v == 2) {
				if (L == 100) R16(e + 0x50) = 0;
				R32(e + 0x28) = (u32)x;
				if (L == 40) R16(e + 0x50) = (3u << 6) | L_BG0;
				if (L == 80) R16(e + 0x50) = (2u << 6) | L_BG1 | L_BG2;
			} else if (v == 3) {
				if (L <= 90) { R32(e + 0x28) = (u32)x; R32(e + 0x2C) = (u32)y; }
			} else if (v == 4) {
				R16(e + 0x10) = (u16)(L * 3 + ff);
				if (L % 5 == 0) { R32(e + 0x28) = (u32)x; R16(e + 0x22) = (u16)(L - 60); }
				if (L == 60) R8(e + 0x29) = (u8)(5 + (ff & 3));
			} else {
				R16(e + 0x28) = (u16)x; R16(e + 0x2A) = (u16)((u32)x >> 16);
				R32(e + 0x38) = (u32)y;
			}
		}
		if (v != 0 && L == 129) for (int i = 1; i < 16; i++) { BG_PALETTE[i] = RGB15((i * 2 + ff) & 31, (i * 3) & 31, 31 - i); BG_PALETTE_SUB[i] = RGB15((i * 2 + ff) & 31, 31 - i, (i * 3) & 31); }
	}
#elif LZ_CASE == 39
	for (int k = 0; k < 1 + ff % 3; k++)
		if (L == 2 + (int)(rnd(ff, k * 8) % 185)) randomWrite(ff, k);
#elif LZ_CASE == 22
	if ((ff % 3) == 0) { if (L == 49) A_BG0HOFS = 33; else if (L == 149) A_BG0HOFS = 0; if (L == 59) B_BG0VOFS = 17; else if (L == 159) B_BG0VOFS = 0; }
#endif
	(void)L; (void)ff;
}

int main(void)
{
	irqEnable(IRQ_VBLANK);
	setupEngines();
	setupObjs();
	u32 dcnt = MODE_0_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D;
#if LZ_CASE == 10 || LZ_CASE == 17 || LZ_CASE == 37 || LZ_CASE == 38
	// affine BG2 in mode 2 (BG2 = 256-colour rotscale, 16x16 tile map): replaces BG2's text form
	dcnt = MODE_2_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D;
#endif
	videoSetMode(dcnt);
#if LZ_CASE == 28 || LZ_CASE == 38
	videoSetModeSub(MODE_2_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D);
#else
	videoSetModeSub(MODE_0_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D);
#endif
#if LZ_CASE == 10 || LZ_CASE == 17 || LZ_CASE == 37 || LZ_CASE == 38
	// BG2 as rotscale: 128x128 map (16x16 tiles) from screen base block 28, char base block 4, wrap
	REG_BG2CNT = BG_RS_16x16 | BG_MAP_BASE(28) | BG_TILE_BASE(4) | BG_WRAP_ON | BG_PRIORITY(2);
	REG_BG2PA = 200; REG_BG2PB = 30; REG_BG2PC = -30; REG_BG2PD = 220;
	A_BG2X = 12 * 256; REG_BG2Y = 9 * 256;
#endif
#if LZ_CASE == 4
	// nothing armed yet; the hblank handler arms mid-frame, main arms in vblank on other frames
#endif
#if LZ_CASE == 20
	// extended BG palettes on bank E as main BG ext palette? bank E is LCD here: keep the bit toggle meaningful with an empty slot
#endif
#if LZ_CASE == 31
	for (int i = 0; i < 4; i++) oamMain.oamMemory[i].isMosaic = true;
	for (int i = 0; i < 2; i++) oamSub.oamMemory[i].isMosaic = true;
#endif
#if LZ_CASE == 32
	gfxB8 = oamAllocateGfx(&oamSub, SpriteSize_16x16, SpriteColorFormat_256Color);
	for (int i = 0; i < 16 * 16 / 2; i++) {   // (VRAM takes no 8-bit writes)
		const u8 lo = (hashb(2 * i, 51) % 3) ? 0 : (u8)(1 + hashb(2 * i, 52) % 250);
		const u8 hi = (hashb(2 * i + 1, 51) % 3) ? 0 : (u8)(1 + hashb(2 * i + 1, 52) % 250);
		gfxB8[i] = (u16)(lo | (hi << 8));
	}
#endif
#if LZ_CASE == 33
	fillBmp((u16 *)0x06401000, (32768 - 4096) / 2, 61);   // bank B (main OBJ), 4 KB..32 KB
	fillBmp((u16 *)0x06601000, (16384 - 4096) / 2, 71);   // bank I (sub OBJ), 4 KB..16 KB
	A_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(24) | BG_TILE_BASE(1) | BG_PRIORITY(3);
	B_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(25) | BG_TILE_BASE(1) | BG_PRIORITY(2);
	for (int i = 0; i < 4; i++) oamMain.oamMemory[i].priority = OBJPRIORITY_3;
	for (int i = 0; i < 2; i++) oamSub.oamMemory[i].priority = OBJPRIORITY_2;
#endif
#if LZ_CASE == 39 || LZ_CASE == 40
	for (int i = 0; i < 0x4000; i++) ((volatile u16 *)0x06400000)[i] = (u16)rnd(i, 7);
	for (int i = 0; i < 0x2000; i++) ((volatile u16 *)0x06600000)[i] = (u16)rnd(i, 8);
#endif
#if LZ_CASE == 35
	R8(0x04000243) = 0x83;   // D = texture slot 0
	R8(0x04000244) = 0x83;   // E = texture palette
#endif
#if LZ_CASE == 30
	gfxBz = oamAllocateGfx(&oamSub, SpriteSize_32x32, SpriteColorFormat_16Color);
	for (int i = 0; i < 32 * 32 / 4; i++) gfxBz[i] = 0;
#endif
	irqSet(IRQ_HBLANK, hb);
	irqEnable(IRQ_HBLANK);
	for (;;) {
		swiWaitForVBlank();
		f++;
#if LZ_CASE == 0 || LZ_CASE == 16
		A_BG0HOFS = 0;
#endif
#if LZ_CASE == 12
		B_BG0HOFS = 0;
#endif
#if LZ_CASE == 34
		A_BG0HOFS = 0; B_BG0HOFS = 0;
		BG_PALETTE[12] = RGB15((12 * 5 + 9) & 31, (12 * 11 + 4) & 31, (12 * 7 + 17) & 31);
#endif
#if LZ_CASE == 16
		B_BG0VOFS = 0;
#endif
#if LZ_CASE == 25
		B_BG0CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(24) | BG_TILE_BASE(0) | BG_PRIORITY(1);
		B_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(25) | BG_TILE_BASE(1) | BG_PRIORITY(2);
		B_BLDCNT = 0; B_BLDY = 0; B_MOSAIC = 0;
		if ((f % 5) == 3) { for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 3 + 5) & 31, (i * 9 + 14) & 31, (i * 5 + 2) & 31); }
#endif
#if LZ_CASE == 28
		B_BG2PA = 200; B_BG2PB = 30; B_BG2PC = (u16)-30; B_BG2PD = 220;
		B_BG2X = 12 * 256; B_BG2Y = 9 * 256;
		B_BG0HOFS = 0; B_BG0VOFS = 0;
		B_WIN0H = (16 << 8) | 240; B_WIN0V = (8 << 8) | 180; B_WININ = L_BG0 | L_BG2 | L_OBJ; B_WINOUT = L_BG1 | L_BG2;
		if ((f % 6) == 2) B_DISPCNT |= (1u << 13); else B_DISPCNT &= ~(1u << 13);
#endif
#if LZ_CASE == 38
		for (u32 e = 0x04000000; e <= 0x04001000; e += 0x1000) {
			R32(e + 0x20) = 200u | (30u << 16); R32(e + 0x24) = (u32)(u16)-30 | (220u << 16);
			R32(e + 0x28) = 12 * 256; R32(e + 0x2C) = 9 * 256; R32(e + 0x38) = 0;
			R16(e + 0x10) = 0; R16(e + 0x50) = 0; R16(e + 0x54) = 7;
		}
		for (int i = 1; i < 16; i++) { BG_PALETTE_SUB[i] = RGB15((i * 3 + 5) & 31, (i * 9 + 14) & 31, (i * 5 + 2) & 31); BG_PALETTE[i] = RGB15((i * 5 + 9) & 31, (i * 11 + 4) & 31, (i * 7 + 17) & 31); }
#endif
#if LZ_CASE == 29
		videoSetMode(dcnt);
		videoSetModeSub(MODE_0_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D);
		A_WIN0H = (40 << 8) | 200; A_WIN0V = (20 << 8) | 170; A_WININ = L_BG0 | L_OBJ; A_WINOUT = L_BG1 | L_BG3;
		for (int i = 1; i < 16; i++) BG_PALETTE_SUB[i] = RGB15((i * 3 + 5) & 31, (i * 9 + 14) & 31, (i * 5 + 2) & 31);
		for (int i = 1; i < 16; i++) BG_PALETTE[i] = RGB15((i * 5 + 9) & 31, (i * 11 + 4) & 31, (i * 7 + 17) & 31);
#endif
#if LZ_CASE == 30
		{
			const int ph = f % 4;
			B_WIN0H = (150 << 8) | 230; B_WIN0V = (100 << 8) | 170;
			B_WININ = L_BG1 | L_OBJ; B_WINOUT = (u16)((L_BG1 << 8) | L_BG0 | L_OBJ);
			u32 d = B_DISPCNT & ~((1u << 13) | (1u << 15));
			if (ph != 2) d |= (1u << 13);
			if (ph != 3) d |= (1u << 15);
			B_DISPCNT = d;
			oamSet(&oamSub, 2, 70, 50, 0, 0, SpriteSize_32x32, SpriteColorFormat_16Color, ph == 0 ? gfxB : gfxBz, -1, false, false, ph == 2, false, false);
			oamSub.oamMemory[2].blendMode = OBJMODE_WINDOWED;
		}
#endif
#if LZ_CASE == 32
		{
			const int ph = f % 4;
			const bool fx = (ph == 1 || ph == 2), fl = fx;
			A_WIN0H = (150 << 8) | 230; A_WIN0V = (100 << 8) | 170; B_WIN0H = (150 << 8) | 230; B_WIN0V = (100 << 8) | 170;
			A_WININ = L_BG1 | L_OBJ; B_WININ = L_BG1 | L_OBJ;
			const u16 objFx = (ph == 1) ? (1u << 13) : 0;
			A_WINOUT = (u16)(((L_BG1 | L_BG3) << 8) | objFx | L_BG0 | L_BG2 | L_OBJ | (1u << 5));
			B_WINOUT = (u16)((L_BG1 << 8) | objFx | L_BG0 | L_OBJ | (1u << 5));
			A_BLDCNT = fx ? (u16)((2 << 6) | L_BG1 | L_BG3 | L_OBJ | L_BD) : 0; A_BLDY = 8;
			B_BLDCNT = fx ? (u16)((2 << 6) | L_BG1 | L_OBJ | L_BD) : 0; B_BLDY = 8;
			u32 da = (A_DISPCNT | (1u << 15) | (1u << 12)) & ~(1u << 13), db = (B_DISPCNT | (1u << 15) | (1u << 12)) & ~(1u << 13);
			if (ph != 1) { da |= (1u << 13); db |= (1u << 13); }
			A_DISPCNT = da; B_DISPCNT = db;
			oamSet(&oamMain, 4, 90, 12, 0, 0, SpriteSize_32x32, SpriteColorFormat_16Color, gfxA, -1, false, false, fl, fl, false);
			oamSet(&oamMain, 5, 160, 92, 0, 0, SpriteSize_32x32, SpriteColorFormat_16Color, gfxA, -1, false, false, fl, false, false);
			oamMain.oamMemory[4].blendMode = OBJMODE_WINDOWED; oamMain.oamMemory[5].blendMode = OBJMODE_WINDOWED;
			oamSet(&oamSub, 2, 96, 56, 0, 0, SpriteSize_32x32, SpriteColorFormat_16Color, gfxB, -1, false, false, fl, fl, false);
			oamSet(&oamSub, 3, 140, 92, 0, 0, SpriteSize_16x16, SpriteColorFormat_256Color, gfxB8, -1, false, false, false, fl, false);
			oamSub.oamMemory[2].blendMode = OBJMODE_WINDOWED; oamSub.oamMemory[3].blendMode = OBJMODE_WINDOWED;
		}
#endif
#if LZ_CASE == 33
		{
			const int ph = f % 4, m = (f / 4) % 4;
			static const u16 bld[4] = { (1 << 6) | ((L_BG1 | L_BD) << 8), (1 << 6) | (L_BG0 << 8),
			                            (1 << 6) | L_OBJ | ((L_BG1 | L_BD) << 8), (2 << 6) | L_OBJ | L_BG1 | ((L_BG1 | L_BD) << 8) };
			A_BLDCNT = bld[ph]; B_BLDCNT = bld[ph];
			A_BLDALPHA = 4 | (12 << 8); R16(0x04001052) = 4 | (12 << 8);
			A_BLDY = 8; B_BLDY = 8;
			// DISPCNT bits 5-6 (bitmap OBJ mapping), A bit 22 (1D boundary 256 B)
			static const u32 mapA[4] = { (4u << 4), 0, (2u << 4), (4u << 4) | (1u << 22) }, mapB[4] = { (4u << 4), 0, 0, (4u << 4) };
			A_DISPCNT = (A_DISPCNT & ~((6u << 4) | (1u << 22))) | mapA[m];
			B_DISPCNT = (B_DISPCNT & ~((6u << 4) | (1u << 22))) | mapB[m];
			bmpObj(&oamMain, 4, 70, 140, 2, 0x20, 3, 7, false);
			bmpObj(&oamMain, 5, 110, 140, 2, 0x24, 3, 15, false);
			bmpObj(&oamMain, 6, 160, 150, 1, 0x28, 3, 0, false);
			bmpObj(&oamMain, 7, 200, 140, 1, 0x29, 3, 3, true);
			bmpObj(&oamSub, 2, 150, 20, 2, 0x20, 2, 7, false);
			bmpObj(&oamSub, 3, 200, 20, 2, 0x24, 2, 15, false);
			bmpObj(&oamSub, 4, 150, 100, 1, 0x28, 2, 0, false);
			bmpObj(&oamSub, 5, 190, 110, 1, 0x29, 2, 3, true);
		}
#endif
#if LZ_CASE == 31
		{
			static const u16 mos[4] = { 0x0000, 0x3300, 0x0033, 0x0000 };
			A_MOSAIC = mos[f & 3]; B_MOSAIC = mos[f & 3];
		}
#endif
#if LZ_CASE == 27
		B_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(25) | BG_TILE_BASE(1) | BG_PRIORITY(2);
		B_DISPCNT |= (1u << 9);
#endif
#if LZ_CASE == 26
		A_BG0CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(27) | BG_TILE_BASE(0) | BG_PRIORITY(1);
		A_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(24) | BG_TILE_BASE(1) | BG_PRIORITY(3);
		A_BLDCNT = 0; A_BLDY = 0; A_MOSAIC = 0;
		if ((f % 5) == 3) { for (int i = 1; i < 16; i++) BG_PALETTE[i] = RGB15((i * 5 + 9) & 31, (i * 11 + 4) & 31, (i * 7 + 17) & 31); }
#endif
#if LZ_CASE == 11
		if ((f & 3) == 1) A_MBRIGHT = (1u << 14) | 16;
		if ((f & 3) == 3) A_MOSAIC = 0x0022;
#endif
#if LZ_CASE == 24
		if (f & 1) {
			A_DISPCNT |= (1u << 13);
			A_WIN0H = (0 << 8) | 255; A_WIN0V = (0 << 8) | 170;
			A_WININ = 0x3F; A_WINOUT = 0x1F;
			A_BLDCNT = (2 << 6) | L_BG1; A_BLDY = 6;
		} else {
			A_DISPCNT &= ~(1u << 13);
			A_BLDCNT = L_OBJ; A_BLDY = 0;
		}
#endif
#if LZ_CASE == 35
		if ((f & 3) == 2) { R8(0x04000243) = 0x80; A_DISPCAPCNT = (1u << 31) | (3u << 20) | (3u << 16) | 16; }
		else R8(0x04000243) = 0x83;
#endif
#if LZ_CASE == 4
		if ((f & 3) == 2) A_DISPCAPCNT = (1u << 31) | (0u << 29) | (3u << 20) | (0u << 18) | (3u << 16) | 16;
#endif
#if LZ_CASE == 5
		if ((f % 6) == 3) A_DISPCNT = (A_DISPCNT & ~(3u << 16)) | (2u << 16) | (0u << 18);
		else if ((f % 6) == 4) A_DISPCNT = (A_DISPCNT & ~(3u << 16)) | (1u << 16);
#endif
#if LZ_CASE == 37
		{
			const int v = f & 3;
			A_BG0HOFS = 0;
			A_DISPCNT = (A_DISPCNT & ~(3u << 16)) | (v == 3 ? (1u << 16) : 0);
			B_DISPCNT = (B_DISPCNT & ~(1u << 16)) | (v == 3 ? (1u << 16) : 0);
			A_MBRIGHT = (v == 1) ? (u16)((2u << 14) | 5) : 0;
			B_MBRIGHT = (v == 1) ? (u16)((2u << 14) | 16) : (v == 2) ? (u16)((2u << 14) | 8) : 0;
		}
#endif
#if LZ_CASE == 23
		if ((f & 3) == 0) { for (int i = 0; i < 32; i++) VRAM_A_BASE[0x4000 + 32 * 7 + i] = (u8)hashb(f, i); BG_PALETTE[3] = RGB15(f & 31, 10, 20); }
#endif
		oamUpdate(&oamMain);
		oamUpdate(&oamSub);
#if LZ_CASE == 39 || LZ_CASE == 40
		randomScene(f);   // (over libnds' OAM)
#endif
#if LZ_CASE == 40
		for (int k = 0; k < 1 + f % 3; k++) randomWrite(f, k);
#endif
	}
	return 0;
}
