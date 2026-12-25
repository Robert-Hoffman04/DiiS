/*
    gx_hires.h - the 3D picture at twice the resolution (docs/ARCHITECTURE.md "Double 3D resolution").

    GxFast only. Engine A's 3D pass and its composite are drawn at 2x in the directions in which the
    screen layout enlarges the screen by more than 1.5; the 2D layers keep their 1x texels. This module
    holds the setting, the layout's enlargement, the memory check and the guard; the frame's own reasons to stay at
    1x are gxDsAPickScale's (gx_ds_engine_impl.inc).
*/
#ifndef GX_HIRES_H
#define GX_HIRES_H

#include "../types.h"

enum {
	HIRES_OFF   = 0,
	HIRES_AUTO  = 1,   // the user's "Double": 1x for a while when the GPU cannot keep up
	HIRES_FORCE = 2,   // tests: without that guard
};

struct GxHiScale { int x, y; };   // 1 or 2 each

extern int g_gxHiMode;
void gxHiRequest(int mode);                    // any time; the next frame follows
void gxHiSetLayout(int slot, float zx, float zy);   // main.cpp's do_screen_layout: slot 0 top, 1 bottom; 0 = not shown
GxHiScale gxHiWant(int slot);                  // for the engine shown there
// One new 3D picture is about to be drawn; late: the GPU has not finished the last one. After a few late ones
// in a row gxHiWant says 1x for 2 s, doubling up to 32 s if it happens again soon.
void gxHiPicture(bool late);
void gxHiFrame(bool doubled);                  // once per Engine A frame, with what the last one was (log line "hires" every 300)
void gxHiReset();                              // ROM change: the buffers are freed

#endif // GX_HIRES_H
