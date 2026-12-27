/*
    gx_ds_enginea_render.h - DS Engine A (main screen) instance of the GX 2D
    compositor, queue item 13 phase 1.

    THE CODE IS SHARED WITH ENGINE B: source/gx/gx_ds_engine_impl.inc is compiled once as
    Engine B (gx_ds_engineb_render.cpp) and once as Engine A (gx_ds_enginea_render.cpp).
    The durable write-up of the compositor itself (Stage 0 band trace, read-set dirty
    gating, CI4/CI8+TLUT, windows / effects / MASTER_BRIGHT, the exact-vs-near-exact
    rules) is gx_ds_engineb_render.h and applies to Engine A verbatim; this header
    documents only what is different for Engine A.

    Queue item 13j: Engine A's CPU lines are deferred exactly like Engine B's (see the
    "Task 13j" bullet in gx_ds_engineb_render.h). Engine-A-specific parts: a capture armed at
    a line's hook (or the DISPCAPCNT enable bit set) is an out-of-scope state, so the line
    renders eagerly and the capture unit runs on real composited lines (GxFast keeps a
    Source-A-screen capture on GX and captures from the GX copy at frame end: Task
    gxfast-capture, gxDsACaptureOnGx); a DISPCAPCNT /
    DISPCNT / MASTER_BRIGHT / BLDCNT ... write is a register barrier; the 3D layer input
    (gfx3d_convertedScreen) only changes at VBlank end, so it needs no barrier.
*/
#ifndef GX_DS_ENGINEA_RENDER_H
#define GX_DS_ENGINEA_RENDER_H

#include "../types.h"
#include "gx_frameplan.h"
#include "gx_ds_engineb_render.h"   // GxDsBBandRegs (shared band-register snapshot type)

extern GxFramePlan g_dsAFramePlan;
extern GxDsBBandRegs g_dsABandRegs[GX_DSB_MAX_BAND_REGS];

bool gxDsEngineARenderInit();
void gxDsEngineARenderShutdown();
bool gxDsEngineAScanline(int line);   // true = CPU pass for this line deferred (queue item 13j)
bool gxDsEngineARenderFrame();
void gxDsEngineAMarkWrite(u32 adr, u32 size);
void gxDsEngineAMarkVram(u32 lcdcOffset, u32 size);
void gxDsEngineAInvalidateAll();

// 3D-frame skipping (skip3d.h). At VBlank end: may the next frame show the 3D image the last one
// did? Only if the last frame was composited on GX with the current 3D frame in it, nothing captured
// and the screens didn't swap for a few frames (a game that alternates them captures its 3D), and
// the 3D layer is where it was. gxDsEngineARenderFrame() checks the same again on the finished
// frame, and releases the held 3D frame (gfx3d_skipRelease) if something changed.
bool gxDsEngineA3dHoldOk();
bool gxDsEngineA3dHidden();   // the 3D is on the screen the layout does not show, and no capture is armed
extern u32 g_gxDsCapAge;   // Engine A frames since DISPCAPCNT last armed a capture

#endif // GX_DS_ENGINEA_RENDER_H
