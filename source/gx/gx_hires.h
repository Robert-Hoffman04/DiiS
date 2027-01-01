/*
    gx_hires.h - the 3D picture at twice the resolution (docs/ARCHITECTURE.md "Double 3D resolution").

    GxFast only. Engine A's 3D pass and its composite are drawn at 2x in the directions in which the
    screen layout enlarges the screen by 1.5 or more; the 2D layers keep their 1x texels. This module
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
// Once per drawn Engine A frame: its slot, EFB pixels per DS pixel (0: a picture of one colour, or drawn by the CPU) and why it
// was not drawn at 2x, NULL if it was or shows no 3D. Kept in g_gxHiStat (all builds) while Double is on and the slot is enlarged.
void gxHiNote(int slot, int px, const char *why);
const char *gxHiWhyNow();                      // the commonest reason, if at least a quarter of the last 64 pictures with 3D were at 1x, else NULL
struct GxHiStat {
	u32 n2, n1, none;                          // pictures at 2x, at 1x, without 3D; from the last change of the setting or the layout
	const char *why;                           // the last 1x picture's reason
	u32 pos;
	const char *ring[64];                      // the last ones with 3D, NULL: 2x (tools: live.py reads it from a running release)
};
extern GxHiStat g_gxHiStat;
bool gxHiCapMem();                             // memory for the 2x captures (1.2 MB) and Engine B's 2x picture (0.8 MB)? The store of compiled code makes way
void gxHiCapMissed();                          // a scene stays at 1x because of that answer: the player is told, once
u32 gxHiRoom();                                // bytes to leave free for the 2x buffers while they are not all made
bool gxHiRefused();                            // Double is on, but there is not enough memory for it
bool gxHiEnlarged();                           // the layout shows a screen large enough for it
bool gxHiEnlarged(int slot);                   // this one is
const char *gxHiRefusedNow();                  // once per game and setting (each of the two refusals): what the player is told, else NULL
void gxHiReset();                              // ROM change: the buffers are freed

#endif // GX_HIRES_H
