/*
    gx_fallback_log.h - one "r3d" profile line per display frame (-DDIIS_RTDIAG): did the 3D stay on GX and at 2x, and if not, why.
    An autotest (-DDIIS_AUTO_PLAYLIST) adds them up instead: the FALLBACK line of each entry in status.log.
      r3d <frame> seq=<3D frame> gate=<reason>/<n> lane=<n> cpu=<n> rb=<n> a=<GX, or why the CPU composited> px=<EFB pixels per DS pixel> 1x=<why>
    gate: the last answer of gxDs3dGeomFramePrepare (n: s_tidWhy / s_shWhy). Counts since the last line: lane, lists with
    GX-transformed vertices that were refused and gated again with the CPU's; cpu, software rasters; rb, readbacks of the pass.
    Emulation thread only.
*/
#ifndef GX_FALLBACK_LOG_H
#define GX_FALLBACK_LOG_H

#if defined(DIIS_RTDIAG) || defined(DIIS_AUTO_PLAYLIST)
#define GX_FALLBACK_LOG
#include <gctypes.h>
struct GxFallbackLog {
	const char *gate, *why2d[2], *why1x;
	int gateN, lane, cpu, rb, px;
};
extern GxFallbackLog g_gxFb;   // gx_ds_3d_render.cpp
void gxFallbackLogFrame(bool aOnGx);
// The sum of the frames since the last call as text: frames, with a software raster (first-last), pictures drawn at 2x and at 1x,
// lane=, rb=, then <reason>:<frames>. NULL: only starts again.
void gxFallbackSum(char *buf, u32 size);
#define GXFB(x) do { g_gxFb.x; } while (0)
#else
#define GXFB(x) do { } while (0)
#endif

#endif // GX_FALLBACK_LOG_H
