/****************************************************************************
 * DiiS - skip3d.h
 *
 * "3D at 30 fps when slow" (docs/ARCHITECTURE.md "Skipping 3D frames"): when
 * the emulator runs behind, a 3D frame can be left undrawn and the previous
 * 3D image shown once more under the new 2D. Nothing emulated depends on it:
 * the geometry engine, the lists' counts and the swaps run as always; only the
 * renderer keeps the last list instead of taking the new one.
 *
 * The new list is HELD at VBlank end (gfx3d.cpp), not dropped: until the GX
 * compositor has shown the previous image, anything that needs the new one
 * (a capture, a CPU line, a VRAM remap, a savestate, a layout change) releases
 * it, and it is drawn as if it had never been held. The next SWAP_BUFFERS
 * drops a list still held; with no swap by the next VBlank end it is drawn
 * then. Two 3D frames in a row are never held. GxFast only.
 ***************************************************************************/
#ifndef DIIS_SKIP3D_H
#define DIIS_SKIP3D_H

#include "types.h"
#include "skip3d_pace.h"

enum {
	SKIP3D_OFF   = 0,
	SKIP3D_AUTO  = 1,   // while behind (Skip3dPace), and only 3D that swaps every display frame
	SKIP3D_FORCE = 2,   // tests: every other 3D frame, whatever the load
};

// -DDIIS_SKIP3D=<mode>: a test build's default (as DIIS_RELAXED, relaxed_timing.h).
#ifndef DIIS_SKIP3D
#define DIIS_SKIP3D 0
#define DIIS_SKIP3D_UNSET 1
#endif

// Why a held list was drawn after all (-DDIIS_SKIP3D_STATS).
enum {
	SKIP3D_R_NOSWAP,    // no newer 3D frame by the next VBlank end
	SKIP3D_R_LINE,      // a CPU line or the capture unit read the 3D output
	SKIP3D_R_REMAP,     // VRAMCNT write
	SKIP3D_R_STATE,     // savestate save
	SKIP3D_R_LAYOUT,    // the compositor: capture armed, or the 3D layer's place changed
	SKIP3D_R_N
};

#ifdef DIIS_SKIP3D_STATS
// Check of the reuse ("skip3d redraw"): a frame that would reuse the previous 3D image prepares and
// draws its kept list again from scratch instead. Every frame must come out the same.
extern bool g_skip3dRedraw;
extern u32 g_skip3dToggle;   // "skip3d toggle <n>": off / force every n frames
#endif

extern int g_skip3dMode;                 // in force for this frame
void skip3dRequest(int mode);            // applied by the next skip3dApplyPending()
void skip3dSetPeriod(u32 us);            // tests: the frame period "behind" is judged against
void skip3dApplyPending();               // top of NDS_exec()
bool skip3dWanted();                     // skipping is on now
void skip3dFrameEnd(bool turbo);         // end of the frame's work, before the frame limiter
void skip3dFrameStart();                 // ... after it
void skip3dPaused(u64 ticks);            // the emulation stood still that long inside a frame

// What the hold / release code reports.
struct Skip3dTimer {                     // CPU time spent on a new 3D image (nests)
	u64 t0; u32 base;
	Skip3dTimer(); ~Skip3dTimer();
};
void skip3dDrawn();                      // a 3D frame was taken for drawing
void skip3dHeld();
void skip3dShown();                      // the compositor showed the old image under this frame's 2D
void skip3dReleased(int why);

#endif // DIIS_SKIP3D_H
