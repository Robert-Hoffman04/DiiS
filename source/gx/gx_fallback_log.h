/*
    gx_fallback_log.h - one "r3d" profile line per display frame (-DDIIS_RTDIAG): did the 3D stay on GX and at 2x, and if not, why.
      r3d <frame> seq=<3D frame> gate=<reason>/<n> lane=<n> cpu=<n> rb=<n> a=<GX, or why the CPU composited> px=<EFB pixels per DS pixel> 1x=<why>
    gate: the last answer of gxDs3dGeomFramePrepare (n: s_tidWhy / s_shWhy). Counts since the last line: lane, lists with
    GX-transformed vertices that were refused and gated again with the CPU's; cpu, software rasters; rb, readbacks of the pass.
    Emulation thread only.
*/
#ifndef GX_FALLBACK_LOG_H
#define GX_FALLBACK_LOG_H

#ifdef DIIS_RTDIAG
#include <gctypes.h>
struct GxFallbackLog {
	const char *gate, *why2d[2], *why1x;
	int gateN, lane, cpu, rb, px;
};
extern GxFallbackLog g_gxFb;   // gx_ds_3d_render.cpp
void gxFallbackLogFrame(bool aOnGx);
#define GXFB(x) do { g_gxFb.x; } while (0)
#else
#define GXFB(x) do { } while (0)
#endif

#endif // GX_FALLBACK_LOG_H
