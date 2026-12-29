/*
    gx_ds_3d_render.h - item 13e vertical slice: DS 3D geometry (Stage 3) submitted
    through GX instead of the CPU rasterizer (source/rasterize.cpp).

    See docs/ARCHITECTURE.md for the full survey/design.

    Scope of THIS pass (deliberately narrow -- see the design doc's section 3):
    opaque, untextured, flat- or Gouraud-shaded triangles/quads, Z-buffer mode only,
    no shadows, no fog, no translucency. Exact-or-bail: gxDs3dGeomFrameSupported()
    decides whether the current gfx3d.polylist/vertlist content is in scope; callers
    must check it before using either producer and fall back to the existing CPU path
    otherwise, same discipline as every other GX engine instance in this codebase.

    Two producers, matching the runtime render-mode switch (gx_rendermode.h):
      gxDs3dRenderAccurate() - CPU performs the DS's own homogeneous divide + viewport
                                transform (byte-for-byte the same arithmetic
                                rasterize.cpp's clipper/viewport step already does),
                                GX only rasterizes/interpolates/blends the already-
                                screen-space triangle. This is the byte-exactness
                                anchor for GxAccurate mode.
      gxDs3dRenderFast()      - converts the polygon's own captured mvMatrix/projMatrix
                                (POLY::mvMatrix/projMatrix) to real GX Mtx/Mtx44 and
                                submits VERT::objcoord (object-space) positions,
                                letting GX's own fixed-function transform hardware do
                                the multiply + perspective divide. Offloads the
                                per-vertex transform to GX at the cost of float-
                                rounding drift versus the CPU's fixed-point-accurate
                                reference -- see the log section for the measured
                                drift on the vertical-slice fixture.

    IMPORTANT deviation from the original 3D-pass design: the
    design doc's original GX-Accurate proposal ("submit pre-transformed clip-space
    positions via GX_Position4f32 under an identity PNMTX") is not implementable as
    written -- GX has no 4-component (homogeneous, caller-supplied-w) position vertex
    attribute (libogc's gx.h only defines GX_POS_XY / GX_POS_XYZ, and GX always
    derives clip-space w from its own fixed-function transform, never from per-vertex
    input). GxAccurate therefore does the FULL divide+viewport transform on the CPU
    (exactly mirroring rasterize.cpp) and feeds GX plain 3-component screen-space
    positions under the same orthographic screen-pixel projection already used
    elsewhere in this codebase for 2D content (gxDsBSetup2DState's
    guOrtho(0,kDsBScreenH,0,kDsBScreenW,0,1) pattern) -- GX's role shrinks to pure
    rasterization for this mode, which if anything is a MORE faithful reading of "GX
    only rasterizes, CPU keeps doing the DS-precise math" than the original mechanism
    would have been.

    ADDED 2026-09-22/23 (Task 13e-precision, see the log section): the prior slice's
    "GxAccurate verified byte-exact against CPU" claim on the case_27 fixture was a
    FALSE NEGATIVE -- the overlay draw was never actually visible in the captured
    output at all (proven with a forced full-screen probe triangle: 0 pixels showed
    up), so every prior comparison was silently comparing the CPU-rasterizer's
    pre-existing, already-correct texture-fed 3D layer against itself. Three real bugs
    found and fixed this pass (all in gxDs3dSetupCommonState()/gxDs3dRenderAccurate(),
    see their comments for detail):
      1. Positive Z (the DS's natural 0=near/1=far convention) falls entirely outside
         guOrtho's actual visible eye-space Z range ([-1,0], "-z axis" per libogc's own
         doc comment) -- GxAccurate now negates sz before feeding GX_Position3f32.
      2. (Superseded 2026-09-23, Task 13e-zfast.) The "clipper rejects everything"
         and "Z-test makes draws vanish" findings were one bug: the Z test was tried
         as GEQUAL, but guOrtho's -z_eye cancels the negation, so depth runs
         near=0..far=max and the right test is LESS (the CPU rejects depth >= dest).
         Z test is now on (LESS, depth cleared to gfx3d.clearDepth first) and the
         clipper is back on; a no-Z mutation build must and does get worse on a3_c28.
      3. VERT::color is a 6-bit-per-channel (0-63) DS material color, not 0-255 --
         GX_Color4u8 needs the standard 6-to-8-bit bit-replication expansion
         (gxDs3d6To8()); without it every triangle rendered ~4x too dark.
      4. (2026-09-23) GxFast now draws: GX_LoadProjectionMtx keeps only 6 entries and
         GX's clip Z range is [-w,0], so the DS projection is folded into the
         position matrix and GX gets a depth-only canonical projection (see
         gxDs3dFastXformBuild()); the old Y flip was wrong (GX and DS both put NDC
         +1 at the top). Both producers add a +0.5 px sample offset (GX samples pixel
         centres, the DS rasterizer pixel corners).
      Result (a3_c27 / a3_c28 vs the DSA_FORCE_CPU reference, 98304 px): 0 / 15 bad
      in BOTH modes -- the 15 are 5 diagonal-edge tie pixels and 10 at the triangle
      intersection line (24-bit GX depth vs the CPU's 15-bit quantized depth). So
      GxAccurate is NOT bit-exact on intersecting geometry yet.

    LIVE 2026-09-23 (Task 13e-liveon): the `DSA_GXGEOM_ENABLE` compile flag is gone --
    this file is always compiled in, and `gxDs3dGeomFrameSupported()`'s exact-or-bail
    check plus `gxDsA3dOverlaySafe()` (gx_ds_engine_impl.inc: bails unless BG0/3D is
    unscrolled, frontmost, and unwindowed in every band) are what a real GxAccurate/
    GxFast build now leans on instead of a build-time off-switch. Known consequence of
    turning it on: a3_c28-shaped scenes (opaque untextured triangles whose silhouettes
    intersect on screen) carry the 15/98304-pixel edge/depth-quantization gap above on
    *every* frame in both modes -- this is deliberately shipped, not silently hidden;
    it is the same class of small, characterized, no-known-exact-fix inaccuracy item
    17's Engine B alpha bias already ships by default. Fixing it for real needs
    GxAccurate's depth write to reproduce rasterize.cpp's 15-bit `floor(z*0x7FFF)<<9`
    quantization instead of GX's native 24-bit depth -- not attempted.
    ADDED 2026-09-28 (Task clip): polygons crossing the clip volume are no longer bailed on;
    both producers draw GFX3D_Clipper's own N-gon (see the .cpp's clipped-polygons section).

*/
#ifndef GX_DS_3D_RENDER_H
#define GX_DS_3D_RENDER_H

#include <gctypes.h>

// True iff the current gfx3d.polylist/vertlist content (the just-flushed frame) is
// fully within this pass's supported scope (reason codes: gxDs3dFrameGate in the .cpp):
// all polygons opaque in GxAccurate (GxFast also takes translucent ones, see the .cpp's
// translucent section; both producers walk gfx3d.indexlist), untextured or textured with a texture gxDs3dGeomFramePrepare()
// snapshotted this frame (see below), modulate mode, no wireframe-only concern (alpha-0
// polygons are skipped, as rasterize.cpp writes none of their fragments), Z-buffer mode
// (!gfx3d.wbuffer), no shadow-mode polygons (POLYGON_ATTR mode bits != 3), and the
// polygon/vertex counts are small enough to submit in one GX_Begin/End run per batch
// without exceeding GX's FIFO in a single frame (no real DS scene gets close to that
// limit for opaque-only geometry, but the check is cheap so it's included).
bool gxDs3dGeomFrameSupported();

// Textured polygons: called at VBlank end, when the
// CPU raster samples texture VRAM. True iff the frame is in scope and every texture it
// uses has been snapshotted into a GX RGB5A3 texture (texcache.cpp decoder), which is
// what gxDs3dGeomFrameSupported() later requires of textured polygons. GxAccurate takes
// a textured polygon only with a flat vertex colour whose channels are 0 or 63 (exact
// modulate); GxFast takes any colour (<= 1 LSB of the 5-bit output). Opaque formats
// only (2 I2, 3 I4, 4 I8, 5 4x4, 7 direct) in GxAccurate; GxFast also takes translucent
// polygons (A3I5/A5I3 baked to RGBA8), see the .cpp's translucent section.
bool gxDs3dGeomFramePrepare();

// For the GE (gfx3d.cpp ge_laneAttrOk): may the next list have lane runs of polygons with a texture of a translucent format but no
// translucent texel (gxDs3dLateDraw), and the TEXIMAGE_PARAMs (masked) of such textures the last frames drew.
extern bool g_gxDs3dSolidLane;
extern u32 g_gxDs3dSolidTex[64];
static inline u32 gfx3d_solidSlot(u32 key) { return (key ^ (key >> 6) ^ (key >> 20)) & 63; }
bool gxDs3dLateRefused();   // Prepare refused the last list for such runs alone

// True iff the last gxDs3dGeomFrameSupported() accepted a frame with translucent polygons
// (GxFast only). They are blended over the EFB, so BG0's slot under the overlay must be the
// clear colour, never the CPU raster (which already has them blended in): see gxDsA3dScan.
bool gxDs3dGeomFrameHasTranslucent();
// Task fog-edge: true iff the last accepted frame's fog pass writes per-pixel alpha (fog
// alpha != 31), or (Task trans-blendclear) gxDs3dGeomFrameTransAlpha. Such a frame is drawn
// in an RGBA6 EFB and read back (gxDsEngineA3dReadback), never as the overlay or the
// geometry texture, which carry coverage only.
bool gxDs3dGeomFrameNeedsAlpha();
// Task trans-blendclear: true iff the last accepted frame's translucent polygons leave 3D alpha
// < 31 (a clear of alpha < 31, or blending off). Also gxDs3dGeomFrameNeedsAlpha, but the EFB
// alpha is a6 = 2 (a + 1) for 0 < a < 31 (gxDs3dGxAlpha's 8 (a + 1) truncated), 63 for 31, 0
// for 0, instead of the fog pass's 2 a + 1; the background is the clear fragment's own
// encoding (gxDsEngineA3dReadback).
bool gxDs3dGeomFrameTransAlpha();
// The pass keeps the opaque polygons' IDs in the EFB alpha for a while (edge marking, the shadows' ID
// test): it wants an RGBA6 EFB. must: it cannot do without, so not as the overlay over the 2D bands.
bool gxDs3dGeomFrameIds(bool must = false);
#ifdef DSA_RASTERSKIP_STATS
// docs/3d-alpha-gx.md step 1: the cost of gxDs3dGeomFrameNeedsAlpha frames, emitted with the
// gate counts as `a3dalpha` (gxDs3dGeomFramePrepare). Index 0: other frames, 1: alpha frames.
// rb*: gxDsEngineA3dReadback calls (us: whole call, wait: its GX_DrawDone, dec: the decode
// after it), rbScan those resolved by gxDsA3dScan (the rest: GetLineData, remap, flush,
// savestate); atex*: gxDsA3dEnsureAlphaTex builds; disp*: compositor frames with a 3D band;
// gtexN: readbacks that built s_3d and the alpha texture on the GPU (step 3, gxDsA3dGpuTexCopy);
// waitN: those that took the line flags from the A8 copy and left gfx3d_convertedScreen stale
// (step 4, mode wait); ssN: savestate saves, [0] all, [1] / [2] those that resolved a deferred
// raster of another / an alpha frame (saves.cpp). Step 6: gpuN: readbacks in mode gpu (no wait);
// syncN/syncUs: their s_3d copy waited for by a CPU reader (gxDsA3dLinearFromTex); tpN / mkN:
// two-pass 3D band draws / under-stack mask builds ([1]: on alpha frames). gfxN: s_3dFx fades made on
// the GPU in mode gpu instead (gxDsA3dGpuFade, no sync).
struct GxDs3dAlphaStats {
	u32 rbN[2], rbScan[2], atexN[2], dispN, dispA, gtexN, waitN, ssN[3];
	u64 rbUs[2], rbWaitUs[2], rbDecUs[2], atexUs[2];
	u32 gpuN, syncN, tpN[2], mkN[2], gfxN;
	u64 syncUs;
};
extern GxDs3dAlphaStats g_gxDs3dAlphaStats;
#endif
// Task fog-edge: the uniform rear plane's fragment as the CPU raster leaves it, in
// gfx3d_convertedScreen's byte order (a, b, g, r; 6-bit colour): the clear colour, or, when
// the last accepted frame fogs a rear plane of alpha < 31, that colour fogged on the CPU
// (true then).
bool gxDs3dClearFrag(u8 out[4]);
// The last accepted frame's fog pass fogs the cleared pixels and their alpha itself: what the pass leaves
// in the EFB is final, no pixel needs gxDs3dClearFrag's fragment put in afterwards.
bool gxDs3dClearFragInPass();

// Task clearimage (the .cpp's clear-image section): when this frame's gate took a rear-plane
// clear image (DISP3DCNT bit 14, GxFast), its 256x192 texels as the CPU raster reads them
// (CLRIMAGE_OFFSET applied; bit 15 = alpha 31, else 0) and a generation that changes with
// them (*gen, never 0); NULL otherwise. Valid until the next VBlank end.
const u16 *gxDs3dClearImage(u32 *gen);
// The same as a 256x256 RGB5A3 texture (rows 192.. transparent), built on first use per
// generation (CPU only: the caller invalidates TMEM before drawing it); NULL without a
// clear image or on heap failure.
struct _gx_texobj;
struct _gx_texobj *gxDs3dClearImageTex();

// Draws every opaque polygon in gfx3d.polylist (up to the translucent boundary) into
// whatever EFB region GX_SetViewport/GX_SetScissor currently target, GxAccurate style
// (CPU-transformed screen-space positions, byte-exact anchor). Caller owns all other
// GX state (Z mode, vertex format, blend) -- see the .cpp file's top comment for the
// exact state this function sets up and does NOT restore (caller must restore vertex
// format / Z mode / channel control before any subsequent 2D draw in the same frame).
void gxDs3dRenderAccurate();

// Same polygon walk, GxFast style: converts each polygon's own captured
// mvMatrix/projMatrix to GX Mtx/Mtx44 (baking in the Y-axis flip GX's clip-space
// convention needs relative to the DS's, see the .cpp file), loads them, and submits
// VERT::objcoord object-space positions -- GX's own transform hardware does the
// multiply + perspective divide instead of the CPU.
// Recorded into a display list once per g_gfx3dRenderSeq and replayed on the repeat
// frames (Task replay, see the .cpp; -DDSA_GXGEOM_NOREPLAY draws directly every time).
void gxDs3dRenderFast();
// The EFB pixel format the caller set for the next gxDs3dRenderFast(): true = GX_PF_RGBA6_Z24. Its
// integer passes (tags, IDs, shadow counters, the fog mask) then switch to RGB8 around themselves
// (gxDs3dIntPassBegin); a recording is replayed only under the same value.
void gxDs3dSetPassRgba6(bool on, u8 bgAlpha = 255);   // bgAlpha: what the EFB alpha holds where nothing is drawn
// gx_hires.h: EFB pixels per DS pixel (1 or 2) of the passes from here on, part of a recording's key. The
// caller sizes its own viewport and copy.
void gxDs3dSetScale(int sx, int sy);
// Task a3dgeomtex: true when gxDs3dRenderFast() would replay its recorded list of
// this seq now; *gen then identifies that pass (equal gens: the same GX stream,
// so the same EFB result).
bool gxDs3dFastReplayGen(u32 *gen);
// Fog post-process, GxFast only (Task 13f-fog, made live by Task gxfast-fog).
// Called by gxDs3dRenderFast()'s own draw (so it is in the replayed
// display list) after the geometry: a full-screen quad, EFB-Z-masked (GX_GREATER against the
// CLEAR_DEPTH value gxDs3dClearDepth() seeded, so only pixels the geometry wrote are fogged;
// 2D content showing through a hole never is) and GX-hardware alpha-blended toward
// gfx3d.fogColor. The blend weight is the GX depth buffer's top byte (EFB Z8 copy) looked up
// through one indirect stage in a 256-entry LUT built from the CPU's own fogTable[] for the
// frame's depth mapping (Z or W buffer). gxDs3dGeomFrameSupported()'s fog gate decides which
// fog setups reach it. Task fog-edge: the mask may instead be every pixel (a fogged rear plane
// of alpha 31) or per pixel against a clear image's depths; alpha-only fog skips the colour
// quad, and a fog alpha != 31 adds an alpha-only quad from a second LUT (RGBA6 readback
// frames, gxDs3dGeomFrameNeedsAlpha). Leaves blend mode, Z mode and the vertex format dirty.
void gxDs3dApplyFogFast();

// Task P1-6a-flicker (implemented in Engine A, gx_ds_engine_impl.inc): resolves a deferred
// GxFast raster (gfx3d_ensureRendered) by drawing the geometry pass off-screen and reading it
// back into gfx3d_convertedScreen, so the CPU compositor shows the same 3D as the GX overlay.
// False (the caller runs rasterize.cpp) outside GxFast, when this frame's gate refuses, or
// when called from under vidmutex. *lazy: true when the call (an alpha frame resolved for
// Engine A's scan, docs/3d-alpha-gx.md step 4) did not write gfx3d_convertedScreen; the raster
// then stays deferred and the next gfx3d_ensureRendered calls this again for the full readback.
bool gxDsEngineA3dReadback(bool *lazy);
// It would work for the current 3D frame, so a deferred raster needs no CPU raster (and no texture VRAM) any more.
bool gxDsEngineA3dReadbackOk();

// Task sm64s-early (Engine A, gx_ds_engine_impl.inc): at VBlank end of a deferred GxFast 3D frame,
// after a texture-mode compositor frame, draws the next frame's texture-form 3D pass now so the
// GPU renders it while the CPU emulates the frame; the compositor then only takes its copy.
// Does nothing otherwise (and outside GxFast, under vidmutex, or when the gate refuses).
void gxDsEngineA3dEarlyTex();

// ROM change: frees every buffer the pass made on demand (GPU drained by the caller).
void gxDs3dRenderShutdown();

#endif // GX_DS_3D_RENDER_H
