/*
    gx_rendermode.h - central runtime render-mode switch (docs/ARCHITECTURE.md,
    "Target end state: three runtime-switchable render modes").

    Single small global, not per-engine state: all three GX engine instances (GBA PPU,
    DS Engine A, DS Engine B) read the same mode.

      RenderMode::Software   - every engine's top-level GX entry point bails before any
                                GX work, so the existing CPU compositor (renderScanline() /
                                GPU_RenderLine()) renders every frame, uniformly across all
                                three engines. Runtime equivalent of building with both
                                GBA_FORCE_CPU and DSA_FORCE_CPU/DSB_FORCE_CPU at once -- but
                                those compile-time flags stay as-is (dev/test A/B tools),
                                this is the field-selectable version.
      RenderMode::GxAccurate - DEFAULT. Today's shipped behaviour, unchanged, byte-for-byte:
                                every GX path stays exact-or-bail, falling back to the CPU
                                compositor per-frame/per-layer exactly as it already does.
                                Nothing about this mode's code paths changed by the switch's
                                introduction -- gxRenderModeIsFast() reads false and every
                                gated call site takes its pre-existing bail branch.
      RenderMode::GxFast      - same GX paths, but individually-characterized exact-or-bail
                                gates may loosen to stay on GX instead of bailing to CPU,
                                accepting a small documented error (e.g. task 13d's +-1 LSB
                                translucent-3D-over-2nd-target blend rounding, gated at this
                                switch since this task). Each such loosened case must cite
                                its own log section characterizing exactly what/how much
                                changes -- this switch does not decide which gaps qualify,
                                it only gives them a place to plug in.

    No on-screen UI exists yet (nothing to hook a menu into); for now the only way to
    change this at runtime is the harness PKT_CTRL "rendermode software|accurate|fast"
    command (harness_input.{h,cpp}), intended for test/bench scripts
    (tools/benchmark/capture.py --ctrl-cmd). Real UI wiring is future work.
*/
#ifndef GX_RENDERMODE_H
#define GX_RENDERMODE_H

#include <gctypes.h>

enum class RenderMode {
	Software,   // CPU compositor only, every engine, no GX work at all
	GxAccurate, // default: today's exact-or-bail behaviour, unchanged
	GxFast,     // GX paths stay engaged through individually-characterized inexact cases
};

RenderMode gxRenderMode();
void gxSetRenderMode(RenderMode mode);

// Convenience for call sites that only care about the Fast-vs-not distinction (the vast
// majority of gated call sites: they don't need to distinguish Software from GxAccurate,
// both of which mean "take the exact-or-bail branch").
static inline bool gxRenderModeIsFast()
{
	return gxRenderMode() == RenderMode::GxFast;
}

static inline bool gxRenderModeIsSoftware()
{
	return gxRenderMode() == RenderMode::Software;
}

// docs/3d-alpha-gx.md §5.5: where a GxFast 3D alpha frame's per-line flags come from.
// Wait ("cpu", step 4): GX_DrawDone, then a CPU scan of the A8 copy (exact
// flags). Gpu (step 6): no wait and no scan; every 3D line counts as translucent with holes,
// so the band plan takes the two-pass draw wherever a 2nd target is under the 3D. Always Gpu,
// but for tests: harness PKT_CTRL "alpha3d cpu|gpu", or a build with -DDIIS_FORCE_A3DMODE=0|1 (Wait|Gpu).
enum class A3dMode {
	Wait,   // "cpu"
	Gpu,    // "gpu"
};

A3dMode gxA3dMode();
void gxSetA3dMode(A3dMode mode);

// Hardware A/B switch: GX draws put back to their old form, one bit each, to compare old and new in
// one Wii run. 0 (default) = all fixes on. Set by an autotest playlist line's 7th field or harness
// PKT_CTRL "gxold <mask>", before the game's first frame (a recorded 3D list keeps its form).
enum {
	kGxOldDepthEqual = 1,   // depth-equal polygons without their lane base (gxDs3dDeqMatch)
	kGxOldFogQuad = 2,      // fog quads exactly on the far plane (gxDs3dFogQuadZ)
	kGxOldFogMask = 4,      // translucent polygons without POLYGON_ATTR bit 15 fogged (gxDs3dFogRedrawMask)
	kGxOldLane = 8,         // lane vertices sent by the CPU instead of fetched by GX (gxDs3dLaneDraw)
	kGxOldShadowFull = 16,  // the integer passes of the shadows and of the translucent polygon ID over the whole screen (gxDs3dShadowRects, gxDs3dTagRect)
	kGxOldFogPolys = 32,    // the fog mask from the polygons even when all are unfogged (gxDs3dFogRedrawMask)
	kGxOldFog8 = 64,        // fog looked up by 8 bits of the depth instead of 12 (gxDs3dFogEnsureLut)
	kGxOldEdge = 128,       // no edge marking (gxDs3dEdgePass)
	kGxOldCapture = 256,    // only a capture of the composited screen stays on GX (gxDsACaptureOnGx)
	kGxOldShadowIds = 512,  // the shadows' opaque-ID texture always from a replay of the opaque polygons (gxDs3dShadowPlan)
	kGxOldSwap = 1024,      // a screen swap inside the visible frame falls back to the CPU (gxDsBScanlineOutOfScope)
	kGxOldMosaic = 2048,    // a frame with a mosaicked BG falls back to the CPU (gxDsBMosaicOnGx)
	kGxOldPosOnly = 4096,   // untextured lane runs of the tag passes as positions alone (gxDs3dLaneDraw): MAY HANG A REAL WII
	kGxOldShadowEach = 8192, // every shadow group counted by itself, in one rectangle around all of them (gxDs3dShadowRects)
	kGxOldLateZ = 16384,    // the depth test after texturing in the whole 3D pass (gxDs3dZLoc)
	kGxOldFogRedraw = 32768, // the fog mask always from a pass of its own (gxDs3dIdCodes)
	kGxOldHidden = 65536,   // the DS screen the layout does not show is drawn all the same (gxDsPresentNeed)
	kGxOldHiCap = 131072,   // "3D resolution: Double" keeps no 2x display captures: 3D on both screens at 1x (gxDsAPickScale)
	kGxOldShadowMarks = 262144, // a frame where a shadow crosses overlapping ones of another polygon ID falls back to the CPU (gxDs3dShadowPlan)
	kGxOldGbaWait = 524288, // not a draw: the GBA's CPU without the wait states of its buses and cartridge (gba_timing.h)
	kGxOldCap3d = 1048576,  // a capture of the 3D alone is always read back from a 3D pass of its own (gxDsACaptureOnGx)
	kGxOldEdgeFog = 2097152, // with edge marking, the fog mask from a pass of its own (gxDs3dIdPairs)
	kGxOldEdgeAlpha = 4194304, // the EFB alpha set by a quad after the polygon ID copy, not by its clear, and again after the blends (gxDs3dIdLastCopy, gxDs3dEdgeCopyId)
	kGxOldFlip = 8388608,   // flipped quads of a 2D picture sampled past the texel edge (gxDs3dFlipBias)
	kGxOldObjBlend = 16777216, // sprites blended with EVA+EVB != 16 over others, a 2D blend over a mix of the 3D and other layers, and a sprite behind a blended one with a BG between them fall back to the CPU (gxDsBPlanBand, gxDsBObjBeneathExact)
	kGxOldJitStore = 33554432, // not a draw: a full code arena is compiled again, no copies in MEM2 (jit_store.h)
	kGxOldEdgeRule = 67108864, // edge marking by the order of the polygon IDs alone, on the lower one's pixel (gxDs3dEdgePassOld)
	kGxOldClearId = 134217728, // the rear plane's polygon ID only from the quad on the far plane, which a real Wii does not draw (gxDs3dClearDepth)
	kGxOldPinholes = 268435456, // with edge marking, single undrawn pixels between polygons stay (gxDs3dPinholeFill)
	kGxOldShade = 536870912, // vertex colours always through the rasterizer, linear on the screen (gxDs3dShadeTev)
	kGxOldDeqMargin = 1073741824, // a depth-equal polygon with a part farther from the ground than the DS's margin allows is not cut there (gxDs3dDeqCut)
	kGxOldSolid = 2147483648u, // polygons with a texture of a translucent format but no translucent texel as translucent ones, and a fog pass where nothing is fogged (gxDs3dSolid)
};
u32 gxOldDraws();
void gxSetOldDraws(u32 mask);

#endif // GX_RENDERMODE_H
