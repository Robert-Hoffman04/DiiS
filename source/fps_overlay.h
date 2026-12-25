// Lightweight on-screen FPS counter, drawn as GX textured quads in the
// top-left corner (outside the centred DS screen area). See fps_overlay.cpp.
#ifndef FPS_OVERLAY_H
#define FPS_OVERLAY_H

// Build the glyph atlas texture. Call once, after GX_Init() and the rest of
// the GX pipeline setup in init().
void FPSOverlay_Init();

// Call exactly once per emulated NDS frame (from DSExec()) to advance the
// rolling frame-rate measurement.
void FPSOverlay_Tick();

// The emulation stood still for that many timebase ticks (the in-game menu).
void FPSOverlay_Paused(unsigned long long ticks);

// Draw the counter. Call from draw_thread() while the video mutex is held,
// after the DS screen quads and before GX_DrawDone().
void FPSOverlay_Draw();

// Autotest builds (-DDIIS_AUTO_PLAYLIST): a text left of the DS screens. Label() between two
// playlist entries (NULL or "": none), LabelDraw() right after Draw().
void FPSOverlay_Label(const char *text);
void FPSOverlay_LabelDraw();

#endif // FPS_OVERLAY_H
