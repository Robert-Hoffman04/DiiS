// Lightweight on-screen FPS counter.
//
// Rendering: a 128x8 RGB5A3 glyph atlas (16 glyphs, 8x8 each) is built once at
// startup and drawn as textured quads with the exact vertex format / TEV setup
// the DS screen quads already use (GX_VTXFMT0: POS_XY + TEX0, TEV REPLACE).
// The text sits at a fixed position in the 640x480 orthographic space, in the
// top-left corner - outside the centred DS display area in every screen layout.
//
// Measurement: FPSOverlay_Tick() is polled once per emulated frame from
// DSExec(); the rate is averaged over ~0.5s windows of the Wii timebase.

#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <stdio.h>
#include <string.h>
#ifdef DIIS_AUTO_PLAYLIST
#include <malloc.h>
#endif

#include "fps_overlay.h"
#include "xfb.h"
#include "gx/gx_race_check.h"   // (no-op without -DGX_RACE_CHECK)

// Loaded by draw_thread(); the un-scaled, un-rotated 2D model-view matrix.
extern Mtx GXmodelView2D;

//---------------------------------------------------------------------------
// Glyph set.  Index -> character:
//   0..9  digits      10 '.'   11 ' '   12 ':'   13 'F'   14 'P'   15 'S'
// Each glyph is 8 rows, MSB = leftmost pixel.
//---------------------------------------------------------------------------
#define GLYPH_COUNT 16
#define GLYPH_W     8
#define GLYPH_H     8
#define ATLAS_W     (GLYPH_COUNT * GLYPH_W)   // 128
#define ATLAS_H     GLYPH_H                   // 8

static const unsigned char s_glyphs[GLYPH_COUNT][GLYPH_H] = {
	{ 0x3C,0x42,0x46,0x4A,0x52,0x42,0x3C,0x00 }, // 0
	{ 0x10,0x30,0x10,0x10,0x10,0x10,0x38,0x00 }, // 1
	{ 0x3C,0x42,0x02,0x0C,0x30,0x40,0x7E,0x00 }, // 2
	{ 0x3C,0x42,0x02,0x1C,0x02,0x42,0x3C,0x00 }, // 3
	{ 0x0C,0x14,0x24,0x44,0x7E,0x04,0x04,0x00 }, // 4
	{ 0x7E,0x40,0x7C,0x02,0x02,0x42,0x3C,0x00 }, // 5
	{ 0x1C,0x20,0x40,0x7C,0x42,0x42,0x3C,0x00 }, // 6
	{ 0x7E,0x02,0x04,0x08,0x10,0x10,0x10,0x00 }, // 7
	{ 0x3C,0x42,0x42,0x3C,0x42,0x42,0x3C,0x00 }, // 8
	{ 0x3C,0x42,0x42,0x3E,0x02,0x04,0x38,0x00 }, // 9
	{ 0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00 }, // .
	{ 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 }, // (space)
	{ 0x00,0x18,0x18,0x00,0x18,0x18,0x00,0x00 }, // :
	{ 0x7E,0x40,0x40,0x7C,0x40,0x40,0x40,0x00 }, // F
	{ 0x7C,0x42,0x42,0x7C,0x40,0x40,0x40,0x00 }, // P
	{ 0x3C,0x42,0x40,0x3C,0x02,0x42,0x3C,0x00 }, // S
};

static int glyph_index(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	switch (c) {
		case '.': return 10;
		case ':': return 12;
		case 'F': return 13;
		case 'P': return 14;
		case 'S': return 15;
		default:  return 11; // space / unknown
	}
}

//---------------------------------------------------------------------------
// Atlas texture (RGB5A3, GX 4x4-tiled).  White opaque texel = 0xFFFF,
// transparent = 0x0000; the pipeline's SRCALPHA/INVSRCALPHA blend does the
// rest, so only the lit pixels show.
//---------------------------------------------------------------------------
static u16      s_atlas[ATLAS_W * ATLAS_H] __attribute__((aligned(32)));
static GXTexObj s_tex;
static bool     s_ready = false;

void FPSOverlay_Init() {
	memset(s_atlas, 0, sizeof(s_atlas));

	const int tilesX = ATLAS_W / 4;
	for (int g = 0; g < GLYPH_COUNT; g++) {
		for (int row = 0; row < GLYPH_H; row++) {
			unsigned char bits = s_glyphs[g][row];
			for (int col = 0; col < GLYPH_W; col++) {
				if (!(bits & (0x80 >> col)))
					continue;
				int x = g * GLYPH_W + col;
				int y = row;
				int tile = (y / 4) * tilesX + (x / 4);
				int idx  = tile * 16 + (y % 4) * 4 + (x % 4);
				s_atlas[idx] = 0xFFFF;
			}
		}
	}

	DCFlushRange(s_atlas, sizeof(s_atlas));
	GX_InitTexObj(&s_tex, s_atlas, ATLAS_W, ATLAS_H, GX_TF_RGB5A3,
	              GX_CLAMP, GX_CLAMP, GX_FALSE);
	s_ready = true;
}

//---------------------------------------------------------------------------
// Rolling frame-rate measurement.
//---------------------------------------------------------------------------
static volatile float s_fps = 0.0f;

static u64 window_start = 0;

void FPSOverlay_Paused(unsigned long long ticks) { if (window_start) window_start += ticks; }

void FPSOverlay_Tick() {
	static u32 frames = 0;

	u64 now = gettime();
	if (window_start == 0)
		window_start = now;

	frames++;

	u32 ms = ticks_to_millisecs(now - window_start);
	if (ms >= 500) {
		s_fps = (float)frames * 1000.0f / (float)ms;
		frames = 0;
		window_start = now;
	}
}

//---------------------------------------------------------------------------
// Draw.
//---------------------------------------------------------------------------
static void draw_glyph(int gi, float x, float y, float w, float h) {
	const float su = 0.5f / ATLAS_W;   // half-texel inset to stop bleed
	const float sv = g_tv240 ? 0.0f : 0.5f / ATLAS_H;   // (240p: one row of the glyph on one line, sampled GX_NEAR)
	float s0 = (float)(gi * GLYPH_W) / ATLAS_W + su;
	float s1 = (float)(gi * GLYPH_W + GLYPH_W) / ATLAS_W - su;
	float t0 = sv;
	float t1 = 1.0f - sv;

	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x,     y);     GX_TexCoord2f32(s0, t0);
		GX_Position2f32(x,     y + h); GX_TexCoord2f32(s0, t1);
		GX_Position2f32(x + w, y + h); GX_TexCoord2f32(s1, t1);
		GX_Position2f32(x + w, y);     GX_TexCoord2f32(s1, t0);
	GX_End();
}

static void fpsText(char *buf, size_t n) {
	float fps = s_fps;
	if (fps < 0.0f)    fps = 0.0f;
	if (fps > 999.0f)  fps = 999.0f;
	int whole  = (int)fps;
	int tenths = (int)((fps - whole) * 10.0f + 0.5f);
	if (tenths > 9) { tenths = 0; whole++; }
	snprintf(buf, n, "FPS %d.%d", whole, tenths);
}

static void drawText(const char *buf, float ox, float oy, float scale) {
	// Un-scaled model-view so our coordinates are raw 640x480 ortho pixels,
	// independent of the DS screen scale/rotation the caller set up.
	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);
	const u8 filter = g_tv240 ? GX_NEAR : GX_LINEAR;
	GX_InitTexObjFilterMode(&s_tex, filter, filter);
	GX_LoadTexObj(&s_tex, GX_TEXMAP0);

	const float gw = GLYPH_W * scale * (tvWide() ? 0.75f : 1.0f);
	const float gh = GLYPH_H * scale;
	float x = ox;
	for (const char *p = buf; *p; p++, x += gw) {
		if (*p == ' ')
			continue;
		draw_glyph(glyph_index(*p), x, oy, gw, gh);
	}
}

void FPSOverlay_Draw() {
	if (!s_ready)
		return;
	char buf[16];
	fpsText(buf, sizeof(buf));
	// Clear of TV overscan: a 480p TV measured hiding ~14 lines at the top.
	if (g_tv240) drawText(buf, 16.0f, 28.0f, 2.0f);   // above the picture, 8 lines
	else drawText(buf, 12.0f, 24.0f, 3.0f);
}

// A dark, slightly transparent plate behind text on a light shell.
static void drawPlate(const BorderRect &r) {
	static u16 texels[16] ATTRIBUTE_ALIGN(32);   // RGB5A3: black, alpha 6 of 7
	static GXTexObj tex;
	if (!texels[0]) {
		for (int i = 0; i < 16; i++) texels[i] = 0x6000;
		DCFlushRange(texels, sizeof(texels));
		GX_InitTexObj(&tex, texels, 4, 4, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	}
	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);
	GX_LoadTexObj(&tex, GX_TEXMAP0);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(r.x, r.y);             GX_TexCoord2f32(0, 0);
		GX_Position2f32(r.x, r.y + r.h);       GX_TexCoord2f32(0, 1);
		GX_Position2f32(r.x + r.w, r.y + r.h); GX_TexCoord2f32(1, 1);
		GX_Position2f32(r.x + r.w, r.y);       GX_TexCoord2f32(1, 0);
	GX_End();
}

static char s_plateText[16];
static BorderOver s_plate;

BorderOver FPSOverlay_Rect() {
	fpsText(s_plateText, sizeof(s_plateText));
	const int len = strlen(s_plateText);
	s_plate.r.x = 16; s_plate.r.y = 22;
	s_plate.r.w = len * GLYPH_W * 2 + 14;
	if (tvWide()) s_plate.r.w = (s_plate.r.w * 3 + 3) / 4;
	 s_plate.r.h = 24;
	s_plate.stamp = 0;
	for (int i = 0; i < len; i++) s_plate.stamp = s_plate.stamp * 31 + s_plateText[i];
	return s_plate;
}

void FPSOverlay_DrawPlate() {
	if (!s_ready)
		return;
	drawPlate(s_plate.r);
	drawText(s_plateText, s_plate.r.x + (tvWide() ? 6 : 8), s_plate.r.y + (g_tv240 ? 4 : 5), 2.0f);   // (240p: from a whole line on)
}

#ifdef DIIS_AUTO_PLAYLIST
//---------------------------------------------------------------------------
// Autotest: what this entry is and what to look for, for the person at the TV.
// Word-wrapped in libogc's 8x16 console font into one texture left of the DS
// screens (x 12..188), below the FPS counter; wide: two rows above the picture,
// right of the counter, for the layouts that leave no room at the left.
//---------------------------------------------------------------------------
extern "C" const u8 console_font_8x16[];
#define LABEL_TEXELS (256 * 256)
static bool s_labelWide;
#define LABEL_W    (s_labelWide ? 512 : 256)
#define LABEL_H    (s_labelWide ? 32 : 256)
#define LABEL_COLS (s_labelWide ? 52 : 22)
#define LABEL_ROWS (LABEL_H / 16)
#define LABEL_X    (s_labelWide ? 208 : 12)
#define LABEL_Y    (s_labelWide ? 16 : 64)     // (a TV hides ~14 lines at the top)
#define LABEL_PAD  (s_labelWide ? 0 : 4)       // (the picture begins right below the second row)
static u16 *s_labelTex;                 // RGB5A3, allocated for the first label
static volatile int s_labelRows;        // 0: none
static volatile bool s_labelNew;
static volatile u32 s_labelStamp;

void FPSOverlay_Label(const char *text, bool wide) {
	s_labelRows = 0;
	s_labelWide = wide;
	if (!text || !text[0]) return;
	if (!s_labelTex) s_labelTex = (u16 *)memalign(32, LABEL_TEXELS * 2);
	if (!s_labelTex) return;
	memset(s_labelTex, 0, LABEL_TEXELS * 2);
	int row = 0, col = 0;
	for (const char *w = text; *w && row < LABEL_ROWS; ) {
		int n = 0;
		while (w[n] && w[n] != ' ') n++;
		if (col && col + n > LABEL_COLS) { col = 0; if (++row == LABEL_ROWS) break; }
		for (int i = 0; i < n && col < LABEL_COLS; i++, col++)
			for (int y = 0; y < 16; y++)
				for (int x = 0; x < 8; x++) {
					if (!(console_font_8x16[(u8)w[i] * 16 + y] & (0x80 >> x))) continue;
					const int px = col * 8 + x, py = row * 16 + y;
					s_labelTex[((py / 4) * (LABEL_W / 4) + px / 4) * 16 + (py % 4) * 4 + px % 4] = 0xFFFF;
				}
		w += n;
		while (*w == ' ') w++;
		col++;
	}
	DCFlushRange(s_labelTex, LABEL_TEXELS * 2);
	s_labelNew = true;
	s_labelStamp = s_labelStamp + 1;
	s_labelRows = row + 1;
}

// Under vidmutex, right after FPSOverlay_Draw() (same state).
BorderOver FPSOverlay_LabelRect() {
	const int rows = s_labelRows;
	const BorderOver o = { { LABEL_X - 6, LABEL_Y - LABEL_PAD, rows ? LABEL_COLS * 8 + 10 : 0, rows * 16 + 2 * LABEL_PAD }, s_labelStamp };
	return o;
}

void FPSOverlay_LabelDraw(bool plate) {
	const int rows = s_labelRows;
	if (!rows) return;
	if (plate) drawPlate(FPSOverlay_LabelRect().r);
	if (s_labelNew) { GX_InvalidateTexAll(); s_labelNew = false; }
	GXTexObj t;
	GX_InitTexObj(&t, s_labelTex, LABEL_W, LABEL_H, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&t, GX_NEAR, GX_NEAR);
	GX_LoadTexObj(&t, GX_TEXMAP0);
	const float w = LABEL_COLS * 8, h = rows * 16, x = LABEL_X, y = LABEL_Y;
	const float s1 = w / LABEL_W, t1 = h / LABEL_H;
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x,     y);     GX_TexCoord2f32(0,  0);
		GX_Position2f32(x,     y + h); GX_TexCoord2f32(0,  t1);
		GX_Position2f32(x + w, y + h); GX_TexCoord2f32(s1, t1);
		GX_Position2f32(x + w, y);     GX_TexCoord2f32(s1, 0);
	GX_End();
}
#endif
