/****************************************************************************
 * DiiS - xfb.h
 *
 * The display framebuffers (XFBs) are XFB_W = 704 wide, which the VI scans
 * out across the full visible width of a TV line (a 640-wide picture leaves
 * a black bar either side). GX's EFB can't be wider than 640, so everything
 * is still rendered at 640 (rmode) and copied into the middle of the XFB
 * (xfbCopyDst); the XFB_PAD columns either side are filled by the CPU, once
 * per screen, since nothing animates there: black or the screen border in game
 * (screen_border.cpp), the menu's backdrop continued in the menu (gui_draw.cpp).
 *
 * In 240p (docs/240p.md) rmode and viMode have 240 lines. Everything is still laid
 * out on the 640x480 canvas: the viewport makes one line of two, and the XFBs keep their memory.
 *
 * A 16:9 TV gets the same line and shows it 4/3 as wide. What is to keep its shape is drawn 3/4 as
 * wide there (tvWide()): one canvas pixel is 4 wide and 3 high.
 ***************************************************************************/
#ifndef DIIS_XFB_H
#define DIIS_XFB_H

#include <gccore.h>

#define XFB_W 704
#define XFB_PAD ((XFB_W - 640) / 2)   // columns either side of the 640 picture
#define XFB_YUYV_BLACK 0x10801080

extern unsigned int *xfb[2];
extern GXRModeObj viMode;   // rmode, XFB_W wide: what the VI and the XFBs use
extern bool g_tv240;        // the TV gets 240 lines, not interlaced
// Between the normal TV mode and 240p: the picture goes black, both XFBs too. On the emulation thread,
// while draw_thread sleeps (presentPark()) or does not run. Nothing if it is in that mode already.
void tvMode240(bool on);

extern bool g_tv169;        // the TV is 16:9
static inline bool tvWide() { return g_tv169 && !g_tv240; }   // (240p: for 4:3 CRTs)
enum { TV_SHAPE_WII, TV_SHAPE_43, TV_SHAPE_169 };   // WII: as set in the Wii's own settings
void tvSetShape(int shape);   // before a game, or in the library: the next layout follows

// Pictures 1.5x as wide, as sharp as that can be: of two pixels A B come three, A, their mean, B. Two GX_NEAR samples per
// dot, 1/2 pixel apart: s runs WIDE_TAP pixels early in the vertices, a second TEV stage takes the mean with the other sample.
// (1/24 of a dot of it: between GX's pixel centre, 7/12, and 1/2.)
#define WIDE_TAP (0.25f + 1.0f / 36.0f)
void wideTapsBegin(f32 width);   // after stage 0 is set up; width: of the texture, in pixels of the picture
void wideTapsEnd();              // one stage, one texgen again

// "Flicker filter" (the library's and the game's setting): the game's picture, and the menus', are copied to the XFB through it.
extern bool g_flicker;     // the running game's
// The vertical filter of a copy to the XFB. Off: none, each line of the XFB is one line of the EFB. On: 1/4 of the line above and
// of the line below mixed in, so nothing one line high flickers on an interlaced TV. Only around GX_CopyDisp(): texture copies
// go through the same filter.
void xfbCopyFilter(bool on);

// GX_CopyDisp() destination: the XFB's middle 640 columns.
static inline void *xfbCopyDst(int i) { return (u8 *)xfb[i] + XFB_PAD * 2; }

// Fill XFB i's edge columns with one colour (YUYV pair).
void xfbFillEdges(int i, u32 yuyv);

#endif // DIIS_XFB_H
