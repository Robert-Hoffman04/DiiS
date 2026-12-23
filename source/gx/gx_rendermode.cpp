// gx_rendermode.cpp - see gx_rendermode.h. Deliberately tiny: one global, one getter,
// one setter. Default must be RenderMode::GxAccurate (docs/ARCHITECTURE.md's
// correctness anchor: with no "rendermode" command ever sent, every build behaves exactly
// as it did before this module existed).
#include "gx_rendermode.h"

#ifdef DIIS_FORCE_RENDERMODE
// Bench/test-only compile-time override: -DDIIS_FORCE_RENDERMODE=2 (0 Software, 1 GxAccurate, 2 GxFast)
static RenderMode s_gxRenderMode = (RenderMode)DIIS_FORCE_RENDERMODE;
#else
static RenderMode s_gxRenderMode = RenderMode::GxAccurate;
#endif

RenderMode gxRenderMode()
{
	return s_gxRenderMode;
}

void gxSetRenderMode(RenderMode mode)
{
	s_gxRenderMode = mode;
}

#ifdef DIIS_FORCE_A3DMODE
// Test-only compile-time default: -DDIIS_FORCE_A3DMODE=0|1 (0 Wait, 1 Gpu); ApplyLibrary
// (main.cpp) leaves it alone, the harness "alpha3d" command still changes it.
static A3dMode s_gxA3dMode = (A3dMode)DIIS_FORCE_A3DMODE;
#else
static A3dMode s_gxA3dMode = A3dMode::Gpu;
#endif

A3dMode gxA3dMode()
{
	return s_gxA3dMode;
}

void gxSetA3dMode(A3dMode mode)
{
	s_gxA3dMode = mode;
}

static u32 s_gxOldDraws = 0;

u32 gxOldDraws()
{
	return s_gxOldDraws;
}

void gxSetOldDraws(u32 mask)
{
	s_gxOldDraws = mask;
}
