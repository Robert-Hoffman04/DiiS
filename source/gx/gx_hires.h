/*
    gx_hires.h - the 3D picture at twice the resolution (docs/ARCHITECTURE.md "Double 3D resolution").

    GxFast only. Engine A's 3D pass and its composite are drawn at 2x in the directions in which the
    screen layout enlarges the screen by more than 1.5; the 2D layers keep their 1x texels. This module
    holds the setting, the layout's enlargement and the memory check (once per game). It never goes back to 1x because
    the GPU is slow: speed against sharpness is the user's choice. The frame's own reasons to stay at 1x are gxDsAPickScale's (gx_ds_engine_impl.inc).
*/
#ifndef GX_HIRES_H
#define GX_HIRES_H

#include "../types.h"

enum {
	HIRES_OFF   = 0,
	HIRES_DOUBLE = 1,
};

struct GxHiScale { int x, y; };   // 1 or 2 each

extern int g_gxHiMode;
extern u32 g_gxHiGen;                          // counts changes of the setting and the layout
void gxHiRequest(int mode);                    // any time; the next frame follows
void gxHiSetLayout(int slot, float zx, float zy);   // main.cpp's do_screen_layout: slot 0 top, 1 bottom; 0 = not shown
GxHiScale gxHiWant(int slot);                  // for the engine shown there
void gxHiFrame(bool doubled);                  // once per Engine A frame, with what the last one was (log line "hires" every 300)
bool gxHiCapMem();                             // memory for the 2x captures (1.2 MB) and Engine B's 2x picture (0.8 MB)?
u32 gxHiRoom();                                // bytes to leave free for the 2x buffers while they are not all made
bool gxHiRefused();                            // Double is on, but there is not enough memory for it
bool gxHiEnlarged();                           // the layout shows a screen large enough for it
bool gxHiRefusedNow();                         // once after each refusal: the player is told
void gxHiReset();                              // ROM change: the buffers are freed

#endif // GX_HIRES_H
