// The DS screen layouts (FrontEnd.h screen_layout; main.cpp do_screen_layout()). game.ini and the autotest have the numbers: new ones go last.
#ifndef DIIS_SCREEN_LAYOUTS_H
#define DIIS_SCREEN_LAYOUTS_H

enum {
	SCREEN_VERT_NORMAL = 0,
	SCREEN_VERT_SEPARATED,
	SCREEN_HORI_NORMAL,
	SCREEN_VERT_STRETCH,
	SCREEN_HORI_STRETCH,
	SCREEN_MAIN_NORMAL,
	SCREEN_SUB_NORMAL,
	SCREEN_MAIN_STRETCH,
	SCREEN_SUB_STRETCH,
	SCREEN_MAIN_SIDE,      // the top screen large, the other one small to its right
	SCREEN_SUB_SIDE,
	SCREEN_MAIN_INSET,     // ... small over a corner of it
	SCREEN_SUB_INSET,
	SCREEN_MAX
};

// Where a DS screen is on the 640x480 canvas, in its pixels, and canvas pixels per DS pixel.
struct ScreenPlace { int x, y; float sx, sy; };
extern ScreenPlace g_screenPlace[2];   // 0 top, 1 bottom: do_screen_layout(), hidden or not

#endif
