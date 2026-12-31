/****************************************************************************
 * DiiS - screen_border.cpp   (see screen_border.h)
 ***************************************************************************/
#pragma GCC optimize ("Os")
#include <gccore.h>
#include <string.h>
#include <zlib.h>

#include "screen_border.h"
#include "screen_layouts.h"
#include "mem_opt.h"
#include "xfb.h"
#include "gx/gx_tlut.h"
#include "gx/gx_fence.h"

extern Mtx GXmodelView2D;   // main.cpp

//---------------------------------------------------------------------------
// The layouts and their buttons.
//---------------------------------------------------------------------------
enum { BP_SAVE, BP_LOAD };                       // a button's pictures: the BUTTONS order in tools/borders/pack.py
enum { BS_NONE, BS_IDLE, BS_HOVER, BS_PRESSED }; // the 4 of each, STATES there

struct BorderButton {
	BorderRect r;
	int pic;                 // BP_*
	BorderAction action;
	bool (*visible)();       // NULL: always. Asked every frame, on the emulation thread
};

static const BorderButton kStacked[] = {
	{ { 64, 304, 64, 44 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 512, 304, 64, 44 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
static const BorderButton kStackedGap[] = {
	{ { 64, 322, 64, 44 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 512, 322, 64, 44 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
static const BorderButton kSide[] = {
	{ { 222, 362, 64, 44 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 354, 362, 64, 44 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
static const BorderButton kTop[] = {
	{ { 4, 184, 44, 42 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 592, 184, 44, 42 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
static const BorderButton kBottom[] = {
	{ { 4, 156, 44, 42 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 592, 156, 44, 42 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
static const BorderButton kSideWide[] = {
	{ { 4, 164, 44, 42 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 592, 164, 44, 42 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
static const BorderButton kGba[] = {
	{ { 6, 156, 52, 42 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 582, 156, 52, 42 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
enum { MAX_BUTTONS = 8 };

extern "C" const u8 ds_stacked_shl[], ds_stacked_gap_shl[], ds_side_shl[], ds_side_wide_shl[], ds_top_shl[], ds_bottom_shl[], gba_shl[];
extern "C" const u8 ds_stacked_shl_end[], ds_stacked_gap_shl_end[], ds_side_shl_end[], ds_side_wide_shl_end[], ds_top_shl_end[], ds_bottom_shl_end[], gba_shl_end[];

struct BorderLayout {
	int id;                  // SCREEN_*, -1: GBA games
	const u8 *shl, *end;
	BorderRect game[2];      // where the game is: x and w multiples of 16 (XFB_PAD is one too)
	const BorderButton *btn;
	int buttons;
};
#define B(b) b, (int)(sizeof(b) / sizeof(b[0]))
static const BorderLayout kLayouts[] = {
	{ SCREEN_VERT_NORMAL,    ds_stacked_shl,     ds_stacked_shl_end,     { { 192, 48, 256, 384 } }, B(kStacked) },
	{ SCREEN_VERT_SEPARATED, ds_stacked_gap_shl, ds_stacked_gap_shl_end, { { 192, 32, 256, 192 }, { 192, 256, 256, 192 } }, B(kStackedGap) },
	{ SCREEN_HORI_NORMAL,    ds_side_shl,        ds_side_shl_end,        { { 64, 144, 512, 192 } }, B(kSide) },
	{ SCREEN_MAIN_NORMAL,    ds_top_shl,         ds_top_shl_end,         { { 64, 48, 512, 384 } }, B(kTop) },
	{ SCREEN_SUB_NORMAL,     ds_bottom_shl,      ds_bottom_shl_end,      { { 64, 48, 512, 384 } }, B(kBottom) },
	{ -1,                    gba_shl,            gba_shl_end,            { { 80, 80, 480, 320 } }, B(kGba) },
};
// 16:9: the picture of this one is 360 rows high and drawn 1x by 4/3, as the game in it. All others are squeezed (viewFor()).
static const BorderLayout kSideWideLayout = { SCREEN_HORI_NORMAL, ds_side_wide_shl, ds_side_wide_shl_end, { { 64, 84, 512, 192 } }, B(kSideWide) };
#undef B

// From a picture's pixels (its scale taken in, x from XFB_PAD on: the rectangles of the tables above) to the canvas.
struct BorderView { f32 x0, zx, zy; };
static BorderView viewFor(const BorderLayout *l)
{
	static const BorderView v43 = { 0, 1, 1 }, wide = { 80, 0.75f, 1 }, side = { 0, 1, 4.0f / 3.0f };
	return l == &kSideWideLayout ? side : tvWide() ? wide : v43;
}
static BorderRect onCanvas(const BorderLayout *l, const BorderRect &r)   // whole pixels, grown
{
	if (!tvWide() || !r.w) return r;
	const BorderView v = viewFor(l);
	const f32 e = 0.01f;
	const int x0 = (int)(v.x0 + r.x * v.zx + e), y0 = (int)(r.y * v.zy + e);
	const int x1 = (int)(v.x0 + (r.x + r.w) * v.zx + 1 - e), y1 = (int)((r.y + r.h) * v.zy + 1 - e);
	const BorderRect c = { x0, y0, x1 - x0, y1 - y0 };
	return c;
}
// What is copied for the game: x and w multiples of 16.
static BorderRect gameCopy(const BorderLayout *l, int i)
{
	BorderRect r = onCanvas(l, l->game[i]);
	const int x1 = (r.x + r.w + 15) & ~15;
	r.x &= ~15;
	r.w = x1 - r.x;
	return r;
}

static const BorderLayout *layoutFor(bool gba, int layout)
{
	if (g_tv240 && !gba && layout == SCREEN_HORI_NORMAL) return NULL;   // there the two screens fill the canvas
	if (tvWide() && !gba && layout == SCREEN_HORI_NORMAL) return &kSideWideLayout;
	const int id = gba ? -1 : layout;
	for (size_t i = 0; i < sizeof(kLayouts) / sizeof(kLayouts[0]); i++)
		if (kLayouts[i].id == id)
			return &kLayouts[i];
	return NULL;
}

static bool contains(const BorderRect &r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }
static bool same(const BorderRect &a, const BorderRect &b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

//---------------------------------------------------------------------------
// The picture in memory: CI8, at its own pixel size, the buttons' strip below it.
//---------------------------------------------------------------------------
// 240p has one line for two rows of the canvas. Its layouts have art of 2x2 canvas pixels: one row of it on each line.
static inline int lineRows() { return g_tv240 ? 2 : 1; }

enum { CANVAS_W = 640, CANVAS_H = 480, SHEET_BYTES = XFB_W * (CANVAS_H + 44), HEAD_BYTES = 18 };

static u8 *s_sheet;                      // in MEM2, for good: taken once, it cannot split the games' memory
static volatile int s_want = BORDER_NONE;
static const BorderLayout *s_cur;        // what s_sheet and the palettes hold
static int s_curFinish;
static bool s_shown;                     // the last borderSelect() gave one
static bool s_bad;                       // a picture that cannot be read: no borders
static int s_w, s_h, s_picH, s_scale, s_colours, s_cellW, s_cellH;
static u8 s_rgb[256][3];
static int s_deskRow;                    // of the picture's first column: the plain desk, no shadow of the shell on it
static u16 s_lut[2][256] ATTRIBUTE_ALIGN(32);   // IA8: green and red, blue. No TLUT format holds 8 bits of all three
static GXTlutObj s_lutObj[2];
static GXTexObj s_tex[2];

struct XfbState {                        // what an XFB shows of the shell
	u32 gen, edge;
	u8 btn[MAX_BUTTONS];
	BorderOver over[4];
	int overs;
};
static XfbState s_xfb[2];
static u32 s_gen = 1;                    // changes with everything that needs the whole shell again

void borderBoot()
{
	extern GXRModeObj *rmode;
	if (rmode->efbHeight == CANVAS_H && rmode->xfbHeight == CANVAS_H)   // (so in all modes: init())
		s_sheet = moMem2(SHEET_BYTES);
}

void borderRequest(int finish) { s_want = finish > BORDER_NONE && finish < BORDER_N ? finish : BORDER_NONE; }

bool borderOn(bool gba, int layout) { return s_want != BORDER_NONE && s_sheet && !s_bad && layoutFor(gba, layout); }

void borderInvalidate() { s_gen++; }

static inline int be16(const u8 *p) { return p[0] << 8 | p[1]; }
static inline u8 &texel(int x, int y) { return s_sheet[((y >> 2) * (s_w >> 3) + (x >> 3)) * 32 + (y & 3) * 8 + (x & 7)]; }

static bool loadPicture(const BorderLayout &l)
{
	const u8 *p = l.shl;
	if (memcmp(p, "SHL1", 4)) return false;
	s_w = be16(p + 4); s_h = be16(p + 6); s_picH = be16(p + 8);
	s_scale = p[10]; s_colours = p[11] ? p[11] : 256;
	s_cellW = be16(p + 14); s_cellH = be16(p + 16);
	if (s_w * s_h > SHEET_BYTES || p[12] < BORDER_N - 1) return false;
	p += HEAD_BYTES + s_colours * 3 * p[12];
	z_stream z;
	memset(&z, 0, sizeof(z));
	z.next_in = (Bytef *)p;
	z.avail_in = l.end - p;
	if (inflateInit(&z) != Z_OK) return false;
	u8 row[XFB_W];
	bool ok = true;
	for (int y = 0; y < s_h && ok; y++) {
		z.next_out = row;
		z.avail_out = s_w;
		while (z.avail_out && ok) {
			const int r = inflate(&z, Z_NO_FLUSH);
			ok = r == Z_OK || (r == Z_STREAM_END && !z.avail_out);
		}
		for (int x = 0; x < s_w && ok; x += 8)
			memcpy(&texel(x, y), row + x, 8);
	}
	inflateEnd(&z);
	DCFlushRange(s_sheet, s_w * s_h);
	for (int i = 0; i < 2; i++) {
		GX_InitTexObjCI(&s_tex[i], s_sheet, s_w, s_h, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, GX_BIGTLUT0 + i);
		GX_InitTexObjLOD(&s_tex[i], GX_NEAR, GX_NEAR, 0, 0, 0, GX_FALSE, GX_FALSE, GX_ANISO_1);
	}
	return ok;
}

static void loadPalette(const BorderLayout &l, int finish)
{
	const u8 *p = l.shl + HEAD_BYTES + (finish - 1) * s_colours * 3;
	for (int i = 0; i < s_colours; i++, p += 3) {
		memcpy(s_rgb[i], p, 3);
		s_lut[0][i] = p[1] << 8 | p[0];
		s_lut[1][i] = p[2];
	}
	DCFlushRange(s_lut, sizeof(s_lut));
	int most = -1;
	for (int y = 0; y < s_picH; y++) {
		const u8 *c = s_rgb[texel(0, y)];
		if (c[0] + c[1] + c[2] > most) { most = c[0] + c[1] + c[2]; s_deskRow = y; }
	}
	for (int i = 0; i < 2; i++)
		GX_InitTlutObj(&s_lutObj[i], s_lut[i], GX_TL_IA8, (s_colours + 15) & ~15);
}

bool borderSelect(bool gba, int layout)
{
	const int finish = s_want;
	const BorderLayout *l = finish != BORDER_NONE && s_sheet && !s_bad ? layoutFor(gba, layout) : NULL;
	if ((l != NULL) != s_shown) { s_shown = l != NULL; s_gen++; }
	if (!l || (l == s_cur && finish == s_curFinish)) return l != NULL;
	// The last present has read them: draw_thread waited for that.
	gxRaceCheckPresented(g_gxFencePresent, s_sheet, SHEET_BYTES);
	gxRaceCheckPresented(g_gxFencePresent, s_lut, sizeof(s_lut));
	if (l != s_cur && !loadPicture(*l)) { s_bad = true; s_shown = false; s_cur = NULL; return false; }
	loadPalette(*l, finish);
	s_cur = l;
	s_curFinish = finish;
	s_gen++;
	GX_InvalidateTexAll();
	return true;
}

//---------------------------------------------------------------------------
// Drawing: two TEV stages add up the palettes, red and green first, then blue.
//---------------------------------------------------------------------------
// Squeezed to 3/4 (16:9): the pictures of 2x2 canvas pixels, 1.5 dots each then, as wideTapsBegin() has it, with four stages; the others bilinear.
static BorderView s_view;
static bool s_taps;
static void begin()
{
	s_view = viewFor(s_cur);
	s_taps = s_view.zx != 1 && s_scale == 2;
	const u8 filter = tvWide() && !s_taps ? GX_LINEAR : GX_NEAR;
	static const GXColor rg = { 255, 255, 0, 255 }, b = { 0, 0, 255, 255 };
	const int stages = s_taps ? 4 : 2;
	if (s_taps) {
		Mtx m;
		guMtxTrans(m, 0.5f / s_w, 0.0f, 0.0f);
		GX_LoadTexMtxImm(m, GX_TEXMTX6, GX_MTX2x4);
		GX_SetNumTexGens(2);
		GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX0, GX_TEXMTX6);
	}
	GX_SetNumTevStages(stages);
	GX_SetTevSwapModeTable(GX_TEV_SWAP3, GX_CH_RED, GX_CH_ALPHA, GX_CH_BLUE, GX_CH_ALPHA);
	GX_SetTevKColor(GX_KCOLOR3, rg);
	GX_SetTevKColor(GX_KCOLOR2, b);
	for (int n = 0; n < stages; n++) {
		const u8 st = GX_TEVSTAGE0 + n;
		const int i = n & 1;
		const bool last = n == stages - 1;
		if (n > 1) GX_SetTevDirect(st);
		GX_SetTevOrder(st, n > 1 ? GX_TEXCOORD1 : GX_TEXCOORD0, GX_TEXMAP0 + i, GX_COLORNULL);
		GX_SetTevSwapMode(st, GX_TEV_SWAP0, i ? GX_TEV_SWAP0 : GX_TEV_SWAP3);
		GX_SetTevKColorSel(st, i ? GX_TEV_KCSEL_K2 : GX_TEV_KCSEL_K3);
		GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, n ? GX_CC_CPREV : GX_CC_ZERO);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, s_taps && last ? GX_CS_DIVIDE_2 : GX_CS_SCALE_1, !s_taps || last ? GX_TRUE : GX_FALSE, GX_TEVPREV);   // (sums up to 510)
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		if (n > 1) continue;
		GX_InitTexObjFilterMode(&s_tex[i], filter, filter);
		gxLoadTlut(&s_lutObj[i], GX_BIGTLUT0 + i);
		GX_LoadTexObj(&s_tex[i], GX_TEXMAP0 + i);
	}
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
}

// Back to the present state (GxRestorePresentState()).
static void end()
{
	GX_SetNumTevStages(1);
	if (s_taps) {
		GX_SetNumTexGens(1);
		GX_SetTevSwapMode(GX_TEVSTAGE2, GX_TEV_SWAP0, GX_TEV_SWAP0);
	}
	GX_SetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
	GX_SetTevSwapModeTable(GX_TEV_SWAP3, GX_CH_BLUE, GX_CH_BLUE, GX_CH_BLUE, GX_CH_ALPHA);   // GX_Init's
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
}

// The rectangle x, y, w, h of the tables' pixels from art pixel (sx, sy) on.
static void quad(f32 x, f32 y, f32 w, f32 h, f32 sx, f32 sy)
{
	const BorderView &v = s_view;
	f32 s0 = sx / s_w, t0 = sy / s_h;
	if (s_taps) s0 -= WIDE_TAP / s_w;
	else if (tvWide()) {   // GX's pixel centre is 7/12, not 1/2: no mixing where the scale is 1
		s0 -= 1.0f / (12 * v.zx * s_w);
		t0 -= 1.0f / (12 * v.zy * s_h);
	}
	const f32 s1 = s0 + w / (s_scale * s_w), t1 = t0 + h / (s_scale * s_h);
	const f32 x0 = v.x0 + x * v.zx, y0 = y * v.zy, x1 = v.x0 + (x + w) * v.zx, y1 = (y + h) * v.zy;
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x0, y0);
		GX_TexCoord2f32(s0, t0);
		GX_Position2f32(x0, y1);
		GX_TexCoord2f32(s0, t1);
		GX_Position2f32(x1, y1);
		GX_TexCoord2f32(s1, t1);
		GX_Position2f32(x1, y0);
		GX_TexCoord2f32(s1, t0);
	GX_End();
}

static void drawShell(const u8 *btn)
{
	const f32 x = -s_view.x0 / s_view.zx;
	const f32 w = (f32)CANVAS_W / s_view.zx, h = (f32)CANVAS_H / s_view.zy, last = s_view.zy != 1 ? 1 / s_view.zy : 0;
	quad(x, 0, w, h - last, (XFB_PAD + x) / s_scale, 0);
	if (last) quad(x, h - last, w, last, (XFB_PAD + x) / s_scale, (h - last) / s_scale - 1);   // bilinear down: the buttons' strip would show in the last line
	if (s_view.zx != 1) {   // beside a squeezed picture the desk goes on (from its 4th column out: the shadow's right end came round to there)
		const f32 s = 0.5f / s_w, t = (s_deskRow + 0.5f) / s_h;
		const f32 at[2][2] = { { 0, s_view.x0 + (3 * s_scale - XFB_PAD) * s_view.zx }, { s_view.x0 + (XFB_W - XFB_PAD) * s_view.zx, CANVAS_W } };
		GX_Begin(GX_QUADS, GX_VTXFMT0, 8);
		for (int i = 0; i < 2; i++) {
			GX_Position2f32(at[i][0], 0);
			GX_TexCoord2f32(s, t);
			GX_Position2f32(at[i][0], CANVAS_H);
			GX_TexCoord2f32(s, t);
			GX_Position2f32(at[i][1], CANVAS_H);
			GX_TexCoord2f32(s, t);
			GX_Position2f32(at[i][1], 0);
			GX_TexCoord2f32(s, t);
		}
		GX_End();
	}
	for (int i = 0; i < s_cur->buttons; i++) {
		const BorderRect &r = s_cur->btn[i].r;
		const int in = s_view.zy != 1;   // bilinear down too: without the outermost rows, or what lies above and below in the strip shows
		quad(r.x, r.y + in, r.w, r.h - 2 * in, (s_cur->btn[i].pic * 4 + btn[i]) * s_cellW, s_picH + in);
	}
}

static volatile u8 s_btn[MAX_BUTTONS];   // BS_*, of the layout s_btnLayout
static const BorderLayout *volatile s_btnLayout;

static void buttonStates(u8 *out)
{
	const bool known = s_btnLayout == s_cur;   // (else the first frame of a new layout)
	for (int i = 0; i < MAX_BUTTONS; i++)
		out[i] = known ? s_btn[i] : (u8)BS_IDLE;
}

void borderDrawAll()
{
	u8 b[MAX_BUTTONS];
	buttonStates(b);
	for (int i = 0; i < MAX_BUTTONS; i++)
		if (b[i] != BS_NONE) b[i] = BS_IDLE;
	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);
	begin();
	drawShell(b);
	end();
}

//---------------------------------------------------------------------------
// Presenting. An XFB keeps the shell from one frame to the next: only the game's rectangles are copied to it every
// frame, and what has changed on the shell since that XFB was last drawn.
//---------------------------------------------------------------------------
static BorderRect s_copy[MAX_BUTTONS + 8];
static int s_copies;                     // -1: the whole screen

// r grown to what the copy can do (its target is written in units of 16 pixels, its source in pairs of lines), unless the
// game's copy covers it.
static void addCopy(BorderRect r)
{
	const int ym = 2 * lineRows() - 1;
	if (g_flicker) { r.y -= lineRows(); r.h += 2 * lineRows(); }   // the filter has spread it that far
	int x0 = r.x & ~15, y0 = r.y & ~ym, x1 = (r.x + r.w + 15) & ~15, y1 = (r.y + r.h + ym) & ~ym;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > CANVAS_W) x1 = CANVAS_W;
	if (y1 > CANVAS_H) y1 = CANVAS_H;
	if (x1 <= x0 || y1 <= y0) return;
	for (int i = 0; i < 2; i++) {
		const BorderRect g = gameCopy(s_cur, i);
		if (x0 >= g.x && y0 >= g.y && x1 <= g.x + g.w && y1 <= g.y + g.h) return;
	}
	const BorderRect c = { x0, y0, x1 - x0, y1 - y0 };
	for (int i = 0; i < s_copies; i++)
		if (same(s_copy[i], c)) return;
	s_copy[s_copies++] = c;
}

static bool among(const BorderOver &o, const BorderOver *list, int n)
{
	for (int i = 0; i < n; i++)
		if (same(o.r, list[i].r) && o.stamp == list[i].stamp) return true;
	return false;
}

void borderPresentBegin(int fb, const BorderOver *over, int n)
{
	XfbState &x = s_xfb[fb];
	u8 b[MAX_BUTTONS];
	buttonStates(b);
	s_copies = 0;
	if (x.gen != s_gen)
		s_copies = -1;
	else {
		for (int i = 0; i < s_cur->buttons; i++)
			if (b[i] != x.btn[i]) addCopy(onCanvas(s_cur, s_cur->btn[i].r));
		for (int i = 0; i < x.overs; i++)
			if (!among(x.over[i], over, n)) addCopy(x.over[i].r);
		for (int i = 0; i < n; i++)
			if (!among(over[i], x.over, x.overs)) addCopy(over[i].r);
	}
	x.gen = s_gen;
	memcpy(x.btn, b, sizeof(b));
	memcpy(x.over, over, n * sizeof(*over));
	x.overs = n;
	// 16:9, GBA games: the game's copy is wider than the game, and that much of the shell is needed every frame.
	const BorderRect game = onCanvas(s_cur, s_cur->game[0]), copy = gameCopy(s_cur, 0);
	const bool sides = s_copies >= 0 && game.w != copy.w;
	// "Flicker filter": the copy reads the line above and below each one it writes, so the shell goes a line further than
	// what is copied, and round the game's rectangles, which are copied two lines larger, on every frame.
	const bool strips = g_flicker && s_copies >= 0;
	if (!s_copies && !sides && !strips) return;

	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	begin();
	if (s_copies < 0) drawShell(b);
	for (int i = 0; i < s_copies; i++) {
		int y = s_copy[i].y / lineRows(), h = s_copy[i].h / lineRows();
		if (g_flicker) {
			if (y > 0) y--, h++;
			if (y + h < CANVAS_H / lineRows()) h++;
		}
		GX_SetScissor(s_copy[i].x, y, s_copy[i].w, h);
		drawShell(b);
	}
	for (int i = 0; strips && i < 2; i++) {
		if (!s_cur->game[i].w) continue;
		const BorderRect g = gameCopy(s_cur, i);
		GX_SetScissor(g.x, g.y / lineRows() - 3, g.w, 3);
		drawShell(b);
		GX_SetScissor(g.x, (g.y + g.h) / lineRows(), g.w, 3);
		drawShell(b);
	}
	if (sides) {
		GX_SetScissor(copy.x, copy.y, game.x - copy.x, copy.h);
		drawShell(b);
		GX_SetScissor(game.x + game.w, copy.y, copy.x + copy.w - game.x - game.w, copy.h);
		drawShell(b);
	}
	if (s_copies > 0 || sides || strips) GX_SetScissor(0, 0, CANVAS_W, CANVAS_H / lineRows());
	end();
}

static void copyRect(int fb, const BorderRect &r, u8 clear, int more = 0)
{
	const int y = r.y / lineRows() - more, h = r.h / lineRows() + 2 * more;
	if (g_flicker)   // the filter reads on past the rectangle, as in a copy of the whole screen; only not past the screen
		GX_SetCopyClamp((y == 0 ? GX_CLAMP_TOP : GX_CLAMP_NONE) | (y + h == CANVAS_H / lineRows() ? GX_CLAMP_BOTTOM : GX_CLAMP_NONE));
	GX_SetDispCopySrc(r.x, y, r.w, h);
	GX_CopyDisp((u8 *)xfbCopyDst(fb) + (y * XFB_W + r.x) * 2, clear);
}

void borderPresentCopy(int fb)
{
	if (s_copies < 0) {
		GX_CopyDisp(xfbCopyDst(fb), GX_TRUE);
		return;
	}
	// The clear comes with the last copies: a rectangle may overlap the game's.
	for (int i = 0; i < s_copies; i++)
		copyRect(fb, s_copy[i], GX_FALSE);
	for (int i = 0; i < 2; i++)
		if (s_cur->game[i].w) copyRect(fb, gameCopy(s_cur, i), GX_TRUE, g_flicker ? 2 : 0);
	GX_SetDispCopySrc(0, 0, CANVAS_W, CANVAS_H / lineRows());
	if (g_flicker) GX_SetCopyClamp(GX_CLAMP_TOP | GX_CLAMP_BOTTOM);   // GX_Init's
}

// Two pixels as the XFB copy converts them (BT.601): each its own Y, U and V of their mean.
static u32 yuyv(const u8 *a, const u8 *b, int keep)
{
	int p[2][3], m[3];
	for (int c = 0; c < 3; c++) {
		p[0][c] = a[c] * keep / 255;
		p[1][c] = b[c] * keep / 255;
		m[c] = p[0][c] + p[1][c];
	}
	const u32 y0 = ((66 * p[0][0] + 129 * p[0][1] + 25 * p[0][2] + 128) >> 8) + 16;
	const u32 y1 = ((66 * p[1][0] + 129 * p[1][1] + 25 * p[1][2] + 128) >> 8) + 16;
	const u32 u = ((-38 * m[0] - 74 * m[1] + 112 * m[2] + 256) >> 9) + 128;
	const u32 v = ((112 * m[0] - 94 * m[1] - 18 * m[2] + 256) >> 9) + 128;
	return y0 << 24 | u << 16 | y1 << 8 | v;
}

// The edge columns are the CPU's: the flicker filter's 1/4, 1/2, 1/4 of the lines on them here, or the shell would change
// along the seam. Byte by byte on the YUYV pairs, two at a time.
static void filterEdges(int fb)
{
	const int lines = CANVAS_H / lineRows(), words = XFB_PAD / 2, stride = XFB_W / 2;
	u32 above[XFB_PAD];
	for (int line = 0; line < lines; line++) {
		u32 *row = (u32 *)xfb[fb] + line * stride;
		for (int k = 0; k < 2 * words; k++) {
			const int at = k < words ? k : stride - 2 * words + k;
			const u32 c = row[at], a = line ? above[k] : c, b = line < lines - 1 ? row[at + stride] : c, m = 0x00ff00ff;
			above[k] = c;
			const u32 lo = (a & m) + 2 * (c & m) + (b & m) + 0x00020002;
			const u32 hi = ((a >> 8) & m) + 2 * ((c >> 8) & m) + ((b >> 8) & m) + 0x00020002;
			row[at] = ((lo >> 2) & m) | (((hi >> 2) & m) << 8);
		}
	}
}

void borderEdges(int fb, int keep)
{
	const u32 key = s_gen << 9 | (s_shown ? 256 + keep : 1);
	if (s_xfb[fb].edge == key) return;
	s_xfb[fb].edge = key;
	if (!s_shown) {
		xfbFillEdges(fb, XFB_YUYV_BLACK);
		return;
	}
	for (int line = 0; line < CANVAS_H / lineRows(); line++) {
		u32 *row = (u32 *)xfb[fb] + line * (XFB_W / 2);
		int y = line * lineRows();
		if (tvWide()) {   // as drawShell()
			const BorderView v = viewFor(s_cur);
			if (v.zx != 1) {
				const u8 *c = s_rgb[texel(0, s_deskRow)];
				for (int x = 0; x < XFB_PAD; x += 2) row[x / 2] = row[(XFB_W - XFB_PAD + x) / 2] = yuyv(c, c, keep);
				continue;
			}
			f32 at = (y + 0.5f) / v.zy - 0.5f;
			if (at < 0) at = 0;
			y = (int)at;
			const int y2 = y + 1 < s_picH * s_scale ? y + 1 : y, f = v.zy == 1 ? 0 : (int)((at - y) * 256);
			for (int x = 0; x < XFB_W; x += x == XFB_PAD - 2 ? XFB_W - 2 * XFB_PAD + 2 : 2) {
				u8 c[2][3];
				for (int k = 0; k < 2; k++) {
					const u8 *p = s_rgb[texel((x + k) / s_scale, y / s_scale)], *q = s_rgb[texel((x + k) / s_scale, y2 / s_scale)];
					for (int n = 0; n < 3; n++) c[k][n] = (p[n] * (256 - f) + q[n] * f) >> 8;
				}
				row[x / 2] = yuyv(c[0], c[1], keep);
			}
			continue;
		}
		for (int x = 0; x < XFB_W; x += x == XFB_PAD - 2 ? XFB_W - 2 * XFB_PAD + 2 : 2)
			row[x / 2] = yuyv(s_rgb[texel(x / s_scale, y / s_scale)], s_rgb[texel((x + 1) / s_scale, y / s_scale)], keep);
	}
	if (g_flicker) filterEdges(fb);
}

//---------------------------------------------------------------------------
// The buttons
//---------------------------------------------------------------------------
static int s_hover = -1;
static int s_pressed = -1;               // the button the press began on

bool borderHover() { return s_hover >= 0; }
void borderCancel() { s_pressed = -1; }

BorderAction borderButtons(bool gba, int layout, int x, int y, bool shown, bool down)
{
	static bool wasDown;
	const BorderLayout *l = borderOn(gba, layout) ? layoutFor(gba, layout) : NULL;
	const bool begins = down && !wasDown, ends = !down && wasDown;
	wasDown = down;
	s_hover = -1;
	if (!l || l != s_btnLayout) s_pressed = -1;
	if (!l) return BA_NONE;
	bool there[MAX_BUTTONS];
	for (int i = 0; i < l->buttons; i++) {
		there[i] = !l->btn[i].visible || l->btn[i].visible();
		if (shown && there[i] && contains(onCanvas(l, l->btn[i].r), x, y)) s_hover = i;
	}
	if (begins) s_pressed = s_hover;
	const BorderAction a = ends && s_pressed >= 0 && s_pressed == s_hover ? l->btn[s_pressed].action : BA_NONE;
	if (!down) s_pressed = -1;
	for (int i = 0; i < l->buttons; i++)
		s_btn[i] = !there[i] ? BS_NONE : i != s_hover ? BS_IDLE : !down ? BS_HOVER : i == s_pressed ? BS_PRESSED : BS_IDLE;
	s_btnLayout = l;
	return a;
}
