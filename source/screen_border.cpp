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
static const BorderButton kGba[] = {
	{ { 6, 156, 52, 42 }, BP_SAVE, BA_SAVE_STATE, NULL },
	{ { 582, 156, 52, 42 }, BP_LOAD, BA_LOAD_STATE, NULL },
};
enum { MAX_BUTTONS = 8 };

extern "C" const u8 ds_stacked_shl[], ds_stacked_gap_shl[], ds_side_shl[], ds_top_shl[], ds_bottom_shl[], gba_shl[];
extern "C" const u8 ds_stacked_shl_end[], ds_stacked_gap_shl_end[], ds_side_shl_end[], ds_top_shl_end[], ds_bottom_shl_end[], gba_shl_end[];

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
#undef B

static const BorderLayout *layoutFor(bool gba, int layout)
{
	if (g_tv240 && !gba && layout == SCREEN_HORI_NORMAL) return NULL;   // there the two screens fill the canvas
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
static void begin()
{
	static const GXColor rg = { 255, 255, 0, 255 }, b = { 0, 0, 255, 255 };
	GX_SetNumTevStages(2);
	GX_SetTevSwapModeTable(GX_TEV_SWAP3, GX_CH_RED, GX_CH_ALPHA, GX_CH_BLUE, GX_CH_ALPHA);
	GX_SetTevKColor(GX_KCOLOR3, rg);
	GX_SetTevKColor(GX_KCOLOR2, b);
	for (int i = 0; i < 2; i++) {
		const u8 st = GX_TEVSTAGE0 + i;
		GX_SetTevOrder(st, GX_TEXCOORD0, GX_TEXMAP0 + i, GX_COLORNULL);
		GX_SetTevSwapMode(st, GX_TEV_SWAP0, i ? GX_TEV_SWAP0 : GX_TEV_SWAP3);
		GX_SetTevKColorSel(st, i ? GX_TEV_KCSEL_K2 : GX_TEV_KCSEL_K3);
		GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, i ? GX_CC_CPREV : GX_CC_ZERO);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		gxLoadTlut(&s_lutObj[i], GX_BIGTLUT0 + i);
		GX_LoadTexObj(&s_tex[i], GX_TEXMAP0 + i);
	}
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
}

// Back to the present state (GxRestorePresentState()).
static void end()
{
	GX_SetNumTevStages(1);
	GX_SetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
	GX_SetTevSwapModeTable(GX_TEV_SWAP3, GX_CH_BLUE, GX_CH_BLUE, GX_CH_BLUE, GX_CH_ALPHA);   // GX_Init's
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
}

// Canvas rectangle r from art pixel (sx, sy) on.
static void quad(const BorderRect &r, int sx, int sy)
{
	const f32 s0 = sx / (f32)s_w, t0 = sy / (f32)s_h;
	const f32 s1 = s0 + r.w / (f32)(s_scale * s_w), t1 = t0 + r.h / (f32)(s_scale * s_h);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(r.x, r.y);
		GX_TexCoord2f32(s0, t0);
		GX_Position2f32(r.x, r.y + r.h);
		GX_TexCoord2f32(s0, t1);
		GX_Position2f32(r.x + r.w, r.y + r.h);
		GX_TexCoord2f32(s1, t1);
		GX_Position2f32(r.x + r.w, r.y);
		GX_TexCoord2f32(s1, t0);
	GX_End();
}

static void drawShell(const u8 *btn)
{
	static const BorderRect all = { 0, 0, CANVAS_W, CANVAS_H };
	quad(all, XFB_PAD / s_scale, 0);
	for (int i = 0; i < s_cur->buttons; i++)
		quad(s_cur->btn[i].r, (s_cur->btn[i].pic * 4 + btn[i]) * s_cellW, s_picH);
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
	int x0 = r.x & ~15, y0 = r.y & ~ym, x1 = (r.x + r.w + 15) & ~15, y1 = (r.y + r.h + ym) & ~ym;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > CANVAS_W) x1 = CANVAS_W;
	if (y1 > CANVAS_H) y1 = CANVAS_H;
	if (x1 <= x0 || y1 <= y0) return;
	for (int i = 0; i < 2; i++) {
		const BorderRect &g = s_cur->game[i];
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
			if (b[i] != x.btn[i]) addCopy(s_cur->btn[i].r);
		for (int i = 0; i < x.overs; i++)
			if (!among(x.over[i], over, n)) addCopy(x.over[i].r);
		for (int i = 0; i < n; i++)
			if (!among(over[i], x.over, x.overs)) addCopy(over[i].r);
	}
	x.gen = s_gen;
	memcpy(x.btn, b, sizeof(b));
	memcpy(x.over, over, n * sizeof(*over));
	x.overs = n;
	if (!s_copies) return;

	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	begin();
	if (s_copies < 0) drawShell(b);
	for (int i = 0; i < s_copies; i++) {
		GX_SetScissor(s_copy[i].x, s_copy[i].y / lineRows(), s_copy[i].w, s_copy[i].h / lineRows());
		drawShell(b);
	}
	if (s_copies > 0) GX_SetScissor(0, 0, CANVAS_W, CANVAS_H / lineRows());
	end();
}

static void copyRect(int fb, const BorderRect &r, u8 clear)
{
	const int y = r.y / lineRows(), h = r.h / lineRows();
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
		if (s_cur->game[i].w) copyRect(fb, s_cur->game[i], GX_TRUE);
	GX_SetDispCopySrc(0, 0, CANVAS_W, CANVAS_H / lineRows());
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
		const int y = line * lineRows();
		for (int x = 0; x < XFB_W; x += x == XFB_PAD - 2 ? XFB_W - 2 * XFB_PAD + 2 : 2)
			row[x / 2] = yuyv(s_rgb[texel(x / s_scale, y / s_scale)], s_rgb[texel((x + 1) / s_scale, y / s_scale)], keep);
	}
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
		if (shown && there[i] && contains(l->btn[i].r, x, y)) s_hover = i;
	}
	if (begins) s_pressed = s_hover;
	const BorderAction a = ends && s_pressed >= 0 && s_pressed == s_hover ? l->btn[s_pressed].action : BA_NONE;
	if (!down) s_pressed = -1;
	for (int i = 0; i < l->buttons; i++)
		s_btn[i] = !there[i] ? BS_NONE : i != s_hover ? BS_IDLE : !down ? BS_HOVER : i == s_pressed ? BS_PRESSED : BS_IDLE;
	s_btnLayout = l;
	return a;
}
