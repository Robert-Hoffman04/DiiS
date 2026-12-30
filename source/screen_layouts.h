// The DS screen layouts (FrontEnd.h screen_layout; main.cpp do_screen_layout()). game.ini and the autotest have the numbers: new ones go last.
#ifndef DIIS_SCREEN_LAYOUTS_H
#define DIIS_SCREEN_LAYOUTS_H

#include <stdint.h>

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

// Which layouts the "next layout" button goes through: game.ini's layouts_off (LibGameSettings::layoutsOff), a bit for each one that is
// left out. Bit i: normal layout i, bit 16 + i: 240p layout i, i as in game.ini's layout / layout240. n: how many the list has.
static inline uint32_t layoutBit(int i, bool tv240) { return 1u << (i + (tv240 ? 16 : 0)); }
static inline uint32_t layoutBits(int n, bool tv240) { return ((1u << n) - 1) << (tv240 ? 16 : 0); }
// All of them left out (a damaged file; the menu does not do it) is none left out.
static inline bool layoutIn(uint32_t off, int i, int n, bool tv240)
{
	return !(off & layoutBit(i, tv240)) || !(~off & layoutBits(n, tv240));
}
static inline int layoutNext(uint32_t off, int i, int n, bool tv240)
{
	for (int k = 1; k < n; k++)
		if (layoutIn(off, (i + k) % n, n, tv240)) return (i + k) % n;
	return i;
}
// False: it is the last one that is in.
static inline bool layoutToggle(uint32_t &off, int i, int n, bool tv240)
{
	const uint32_t all = layoutBits(n, tv240), now = (off & all) == all ? off & ~all : off, then = now ^ layoutBit(i, tv240);
	if ((then & all) == all) return false;
	off = then;
	return true;
}

#endif
