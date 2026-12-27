/*
    gx_fence.h - non-blocking GPU fences (Task gpu-overlap).

    A fence is a PE draw-sync token (GX_SetDrawSync) pushed into the FIFO after a batch of GX
    work; the GPU writes it to the PE token register once everything before it is through the
    pixel engine (texture reads, display-list reads, EFB copies). The CPU then waits for it
    (gxFenceWait) only right before it next writes or reads something that batch used, instead
    of draining the whole GPU with GX_DrawDone at the end of every compositor pass.

    Rules: issue only where GX FIFO writes are allowed (the emulation thread under vidmutex, or
    draw_thread under vidmutex) so the tokens enter the FIFO in counter order; waiting needs no
    lock (it only reads a PE register). Tokens are never 0, so 0 means "nothing to wait for".
    The residual waits show up as the perf_zones zone `gxfence`.
*/
#ifndef GX_FENCE_H
#define GX_FENCE_H

#include "../types.h"
#include <gccore.h>
#include "gx_race_check.h"   // -DGX_RACE_CHECK (no-op otherwise)
#include "gx_stream_check.h" // -DGX_STREAM_CHECK (no-op otherwise)
#include "../perf_run.h"      // -DDIIS_PERFRUN: GPU batch log (no-op otherwise)

extern u16 g_gxFenceNext;      // next token to issue (0: not initialised yet)
extern u16 g_gxFence3d;        // last batch that read the GX 3D pass's buffers (Engine A / readback)
extern u16 g_gxFencePresent;   // last draw_thread present batch (reads TopTex/BottomTex/GbaTopTex)
#ifdef DIIS_FENCESTATS
// Diagnostic: per call site, waits and how old (CPU time since issue) the token was when waited on.
void gxFenceStatIssue(u16 t);
void gxFenceWaitAt(u16 t, const char *fsFile, int fsLine);
#endif

static inline u16 gxFenceIssue()
{
	if (!g_gxFenceNext) {   // start just past whatever the register holds, so no token reads as done early
		g_gxFenceNext = (u16)(GX_GetDrawSync() + 1);
		if (!g_gxFenceNext) g_gxFenceNext = 1;
	}
	const u16 t = g_gxFenceNext++;
	if (!g_gxFenceNext) g_gxFenceNext = 1;
	GX_SetDrawSync(t);
	GX_Flush();
	gxStreamCheckFence();
	gxRaceCheckFence(t);
#ifdef DIIS_PERFRUN
	if (__builtin_expect(g_prGpuOn, 0)) prGpuBatchEnd(t);
#endif
#ifdef DIIS_FENCESTATS
	gxFenceStatIssue(t);
#endif
	return t;
}

static inline bool gxFenceReached(u16 t)
{
	if (t == 0) return true;
	// Tokens still on their way against how old t is, both counted back from the last one issued. (Comparing t with the
	// register alone called every token 32768 to 65535 behind it pending: something last used 3 minutes ago, at three
	// fences a frame, was waited for without end.) The register is read first: a token issued in between only makes
	// it look later.
	const u16 at = GX_GetDrawSync();
	const u16 last = (u16)(*(volatile u16 *)&g_gxFenceNext - 1);
	return (u16)(last - t) >= (u16)(last - at);
}

// Spins (PE register poll) until t is reached; time spent is zone `gxfence`.
void gxFenceWait(u16 t);
// Same, sleeping between polls (for draw_thread, which must not starve the emulation thread).
void gxFenceWaitSleep(u16 t);
#ifdef DIIS_FENCESTATS
#define gxFenceWait(t) gxFenceWaitAt((t), __FILE__, __LINE__)
#endif

#endif
