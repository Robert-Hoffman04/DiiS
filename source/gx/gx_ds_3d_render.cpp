#include "gx_ds_3d_render.h"
#include "gx_fence.h"   // Task gpu-overlap
#include "gx_tlut.h"
#include "gx_rendermode.h"
#include "gx_fallback_log.h"
#include "gx_swizzle.h"
#include "../gfx3d.h"
#include "../MMU.h"
#include "../texcache.h"
#include "../skip3d.h"
#include "../mem_opt.h"
#include "../NDSSystem.h"   // CommonSettings (gxDs3dClipFast)
#include <stdio.h>
#include <gccore.h>
#include <malloc.h>
#include <math.h>
#include <string.h>
#if defined(DSA_GXGEOM_DEBUGWHY) || defined(DSA_GXGEOM_TEXSTATS) || defined(DSA_GXGEOM_TAGPROF) || defined(DSA_GXGEOM_POLYSTATS) || defined(DSA_GXGEOM_VISCHECK) || defined(GE_LANESTATS) || defined(DIIS_RTDIAG)
#include "../harness/harness.h"
#include "../harness/harness_profile.h"
#endif

#include "../perf_run.h"
#include "../perf_zones.h"   // Task profile/pzones: GX 3D sub-zones (no-op without -DDIIS_PERFZONES)
#ifdef DSA_GXGEOM_TAGPROF
// Task tagcost: CPU time of the recording frame's pieces, averaged per recorded pass.
#include <ogc/lwp_watchdog.h>
enum { kTpPrep, kTpGate, kTpPlan, kTpPlanVerts, kTpPlanShape, kTpDVerts, kTpDShape, kTpDraw, kTpPre, kTpTagDraw, kTpCallRec, kTpCallHit, kTpEmit, kTpSetup, kTpCount };
static u64 s_tp[kTpCount];
static u32 s_tpRec, s_tpHit, s_tpShapes, s_tpPlanPolys, s_tpPlanClip, s_tpDPolys, s_tpDClip, s_tpChain, s_tpRunChk, s_tpSat, s_tpDGone;
#define GXDS3D_TP_BEGIN(v) const u64 v = gettime()
#define GXDS3D_TP_END(k, v) (s_tp[k] += gettime() - (v))
#else
#define GXDS3D_TP_BEGIN(v) do {} while (0)
#define GXDS3D_TP_END(k, v) do {} while (0)
#endif

// Task 3d-percost (measurement only): per recorded 3D pass, what gxDs3dFastPoly did (polygon
// verdicts, GX state changes, emitted vertices, display-list bytes) and, from gfx3d.cpp, the
// geometry engine's command mix for the same 3D frames. "gxds3dps" lines every 32 recordings.
#ifdef DSA_GXGEOM_POLYSTATS
enum { kPsCalls, kPsMain, kPsInvis, kPsCull, kPsClipDrawn, kPsDrawn, kPsQuad, kPsTrans, kPsSlot, kPsMtx, kPsVp,
       kPsDesc, kPsTex, kPsTev, kPsToonTev, kPsToonLut, kPsMixed, kPsVerts, kPsBegins, kPsTagged, kPsList, kPsVList,
       kPsDl, kPsMtxCmp, kPsPasses, kPsClipAway, kPsAnyOut, kPsShade, kPsLnRuns, kPsLnVerts, kPsShRuns, kPsShPolys, kPsShVerts, kPsShSwitch, kPsCount };
static u32 s_ps[kPsCount], s_psRec;
#define GXDS3D_PS(k) (++s_ps[k])
#define GXDS3D_PSN(k, n) (s_ps[k] += (u32)(n))
extern u32 g_gePs[10];   // gfx3d.cpp: cmds, vertices, normals, normal computes, matrix cmds, mtx mult cmds, begins, polys, ge_laneShade's vertices: w looked at, by polygon
#else
#define GXDS3D_PS(k) do {} while (0)
#define GXDS3D_PSN(k, n) do {} while (0)
#endif

// Per pass of the frame (measurement only, "g3pass" lines every 50 recorded passes): GX primitives
// begun, triangles, vertices, FIFO bytes and CPU time. GXDS3D_PASS(k) covers the enclosing block.
#if defined(DSA_GXGEOM_PASSSTATS) || defined(DIIS_PERFRUN)
#include <ogc/lwp_watchdog.h>
enum { kPpOther, kPpLane, kPpOpaque, kPpIdPoly, kPpIdLane, kPpFogPoly, kPpFogLane, kPpPrefill, kPpTag, kPpShCount, kPpShDraw,
       kPpTrans, kPpQuads, kPpFogPost, kPpEdge, kPpCount };   // (tools/perf-breakdown/parts.py has the names too)
#endif
#ifdef DSA_GXGEOM_PASSSTATS
static const char *const kPpNames[kPpCount] = { "other", "lane", "opaque", "idpoly", "idlane", "fogpoly", "foglane", "prefill",
       "tag", "shcount", "shdraw", "trans", "quads", "fogpost", "edge" };
struct GxPpStat { u32 prim, tri, vtx; u64 bytes, ticks; };
static GxPpStat s_pp[kPpCount];
static int s_ppCur = kPpOther;
static u32 s_ppW, s_ppRec;
static u32 s_ppSh[3];   // shadow groups, pixels of their rectangle, of the opaque-ID texture's (gxDs3dShadowRects)
static u32 s_ppTag[2];  // tag runs, pixels of their rectangles (gxDs3dTagRunPrepass)
static u64 s_ppT;
static void gxPpSwitch(int k)
{
	const u32 w = *(vu32 *)0xCC003014 & 0x1FFFFFFF, d = w - s_ppW;   // (the FIFO's or the display list's write pointer)
	const u64 t = gettime();
	s_pp[s_ppCur].bytes += d < 0x100000 ? d : 0;
	s_pp[s_ppCur].ticks += t - s_ppT;
	s_ppW = w; s_ppT = t; s_ppCur = k;
}
static void gxPpPrim(u32 tris, u32 v) { GxPpStat &q = s_pp[s_ppCur]; ++q.prim; q.tri += tris; q.vtx += v; }
struct GxPpScope { int prev; GxPpScope(int k) : prev(s_ppCur) { gxPpSwitch(k); } ~GxPpScope() { gxPpSwitch(prev); } };
#define GXDS3D_PASS(k) GxPpScope ppScope(k)
#define GXDS3D_QPASS() GxPpScope ppScope(kPpQuads)
#define GXDS3D_PRIM(t, v) gxPpPrim((u32)(t), (u32)(v))
#define GXDS3D_COPY(px) do {} while (0)
#elif defined(DIIS_PERFRUN)
// The autotest's "parts" pass (perf_run.h): what the GPU does in each part, a full-screen quad booked apart from
// the rest of its part.
struct GxPpScope {
	u32 prev;
	GxPpScope(u32 k) : prev(kPrPartEnd) { if (__builtin_expect(g_prPartsOn, 0)) prev = prPart(k); }
	~GxPpScope() { if (__builtin_expect(g_prPartsOn, 0)) prPart(prev); }
};
struct GxPpQuadScope {
	u32 prev;
	GxPpQuadScope() : prev(kPrPartEnd) { if (__builtin_expect(g_prPartsOn, 0)) prev = prPart(kPrPartQuad); }
	~GxPpQuadScope() { if (__builtin_expect(g_prPartsOn, 0)) prPart(prev); }
};
#define GXDS3D_PASS(k) GxPpScope ppScope(k)
#define GXDS3D_QPASS() GxPpQuadScope ppScope
#define GXDS3D_PRIM(t, v) do {} while (0)
#define GXDS3D_COPY(px) prPartCopy((u32)(px))
#else
#define GXDS3D_PASS(k) do {} while (0)
#define GXDS3D_QPASS() do {} while (0)
#define GXDS3D_PRIM(t, v) do {} while (0)
#define GXDS3D_COPY(px) do {} while (0)
#endif

extern MMU_struct MMU;
extern GXRModeObj *rmode;   // main.cpp (EFB pixel format choice: the polygon-ID tag pass needs RGB8)

// DS screen dimensions -- duplicated from gx_ds_engine_impl.inc's kDsBScreenW/H (not
// visible from here; both are just the fixed 256x192 DS screen size, not expected to
// ever differ) rather than pulling in that whole translation unit's static state.
static const int kScreenW = 256;
static const int kScreenH = 192;
// gx_hires.h: EFB pixels per DS pixel of the pass (gxDs3dSetScale). Everything is drawn in 256x192 coordinates and
// samples the screen-sized textures with 0..1 ones, so only viewports, scissors, copies and texture sizes know it.
static int s_sx = 1, s_sy = 1;
static int s_scrArea = 1;   // the screen-sized textures' memory: 1, or 4 once a pass ran at 2x
static inline void gxDs3dFullViewport() { GX_SetViewport(0, 0, (f32)(kScreenW * s_sx), (f32)(kScreenH * s_sy), 0, 1); }
static inline u32 gxDs3dScreenBytes(u32 bytesPerTexel) { return (u32)kScreenW * kScreenH * bytesPerTexel * s_scrArea; }
static void gxDs3dScreenTex(GXTexObj *t, void *buf, u32 fmt)
{
	GX_InitTexObj(t, buf, (u16)(kScreenW * s_sx), (u16)(kScreenH * s_sy), fmt, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(t, GX_NEAR, GX_NEAR);
}
// GX samples pixel centres, the DS rasterizer pixel corners (see gxDs3dRenderAccurate).
static const float kGxDs3dSampleOffset = 0.5f;
// GxFast (Task gxfast-toon): the offset goes into the projection, not the viewport
// (gxDs3dFastPoly). A viewport at y + 0.5 lost the 3D layer's first row on every GxFast
// frame (SM64DS and PH: the clear colour showed through): Dolphin clips/scissors to the
// viewport rectangle at whole pixels, so [0.5, 192.5] kept rows 1..191. With an integer
// viewport and the shift in clip space, the clip edge is the screen edge again. (The
// clipper's row-0 top edge, vertices snapped to y = +-w, then runs exactly through row 0's
// pixel centres; Dolphin covers them. 0.5 - 1/16 to sidestep that tie measured worse on PH
// f900, +814 px on sloped edges, so it is not done; unverified on hardware.)
// Mutation -DDSA_GXGEOM_MUTATE_VPOFFSET: the old viewport offset.
//
// GxFast uses 7/16 (kGxDs3dFastSampleOffset), not 0.5. GX interpolates attributes at
// x + ~0.5 (Dolphin's Software Renderer: 0.495, its UVs then truncated to 1/128 texel; its
// OpenGL backend: 7/12), so with 0.5 a texture mapped 1:1 onto pixels (NSMB's 3D blocks and
// objects) is sampled exactly on texel edges, the DS's own sample point: hardware precision
// picked the texel up-left (Software Renderer: NSMB's red blocks 1 px right and down on every
// GxFast frame; the Wii showed objects a pixel off). 7/16 puts the sample 1/16 .. 1/7 px past
// the DS's point. GxFast-only inexactness: coverage moves the same amount (the PH f900
// sloped-edge cost above).
static const float kGxDs3dFastSampleOffset = 7.0f / 16.0f;
// Past the DS's point is the wrong side for a texture that runs backwards: a flipped tile of a 2D
// picture drawn as quads (Mario & Luigi: Bowser's Inside Story's maps: s = 7 .. -1 over 8 px) has the
// DS's samples exactly on whole texels, and each came out one texel further on. Such a quad's texcoords
// are moved back by this many pixels' worth (gxDs3dFlipBias): 1/24 .. 1/8 px on the right side again.
static const float kGxDs3dFlipBias = 3.0f / 16.0f;

static inline u8 gxDs3d6To8Tex(u8 v6) { return (u8)((v6 << 2) | (v6 >> 4)); }

// POLYGON_ATTR shading mode, bits 4-5: 0 modulate, 1 decal, 2 toon/highlight, 3 shadow.
static inline int gxDs3dPolyMode(const POLY &p) { return (int)((p.polyAttr >> 4) & 3); }
// TEXIMAGE_PARAM format, bits 26-28 (see POLY::isTranslucent's own use of this same shift),
// as the shading uses it: a shadow polygon (mode 3) is shaded with its material colour only
// (rasterize.cpp Shader::shade case 3), so it counts as untextured everywhere here. Only
// POLY::isTranslucent (the list sort) still sees its texture format.
static inline int gxDs3dTexFormat(const POLY &p)
{
	return ((p.polyAttr >> 4) & 3) == 3 ? 0 : (int)((p.texParam >> 26) & 7);
}
// Shadow-volume roles (mode 3): polygon ID 0 = mask (stencil only), any other = draw.
static inline int gxDs3dPolyId(const POLY &p) { return (int)((p.polyAttr >> 24) & 0x3F); }
// Textured decal (mode 1; GxFast only, see the decal section): the texel's alpha blends it
// over the vertex colour and the fragment alpha is the polygon's. Untextured decal is
// shaded with the material colour (rasterize.cpp's mode 4), like untextured modulate.
static inline bool gxDs3dDecalTex(const POLY &p) { return gxDs3dPolyMode(p) == 1 && gxDs3dTexFormat(p) != 0; }
static inline bool gxDs3dShadowMask(const POLY &p) { return gxDs3dPolyMode(p) == 3 && gxDs3dPolyId(p) == 0; }
static inline bool gxDs3dShadowDraw(const POLY &p) { return gxDs3dPolyMode(p) == 3 && gxDs3dPolyId(p) != 0; }

// GxFast transform for one polygon. GX_LoadProjectionMtx keeps only 6 entries and
// hard-wires w = -z_in (perspective) or w = 1 (orthographic), and GX's clip-space Z
// range is [-w, 0] where the DS's is [-w, w]. So a general DS projection P can't be
// loaded as-is. Instead P's x, y and w rows are folded into the (affine) position
// matrix together with the modelview, and GX gets a canonical projection that only
// remaps depth: z_gx/w = (z_ds/w - 1)/2, which makes GX's depth equal the DS's
// (nz+1)/2, i.e. the same value gxDs3dRenderAccurate() feeds. Works for any
// P = perspective * affine; anything else is not representable and bails.
//
// W-buffer frames (gfx3d.wbuffer, GxFast only) don't use P's depth row at all: depth is
// gxDs3dWDepthInv(1/w) (see s_wK below), which GX gets from a constant
// z_clip = -K (perspective, depth = z_clip/w + 1 = 1 - K/w) or -K/w (orthographic, w
// constant per polygon). So in W mode any P whose w row is affine is representable.
struct GxDs3dFastXform {
	Mtx pos;
	Mtx44 proj;
	u8 projType;
};

// Task ge-lane: W-buffer depth is s_wC * (1 - K/w) (gxDs3dWDepthInv); s_wC = 1 except in a frame
// with lane runs, where it puts GX's far clip on the lane projection's far plane (gxDs3dWSetup).
static float s_wC = 1.0f;
static bool s_wLane = false;   // this frame's W mapping is the lane's (gxDs3dWSetup)

// DS matrices are column-major: element (row r, col c) = m[4*c + r].
static inline float gxDs3dM(const float *m, int r, int c) { return m[4 * c + r]; }

// Bitwise equality of two 16-float matrices, = memcmp(a, b, 64) == 0 without the libc call
// (Task recordcost: the gate and the draw compare every polygon's two matrices).
static inline bool gxDs3dMtxEq(const float *a, const float *b)
{
	if (a == b) return true;   // Task gespeed: polygons share their POLYLIST's POLYMTX entries
	for (int k = 0; k < 16; ++k) {
		u32 x, y;
		memcpy(&x, a + k, 4); memcpy(&y, b + k, 4);
		if (x != y) return false;
	}
	return true;
}

static bool gxDs3dFastXformBuild(const POLY &p, GxDs3dFastXform &x, bool wbuf, float wK)
{
	const float *P = p.projMatrix, *MV = p.mvMatrix;
	const float eps = 1e-4f;
	if (!gfx3d_mtxAffine(MV)) return false;   // (MV's last row; the lane gate reads it from POLYLIST::mtxKey)

	float M[3][4];
	memset(x.proj, 0, sizeof(x.proj));
	const bool ortho = fabsf(gxDs3dM(P, 3, 0)) <= eps && fabsf(gxDs3dM(P, 3, 1)) <= eps &&
	                   fabsf(gxDs3dM(P, 3, 2)) <= eps;
	if (ortho) {
		const float w = gxDs3dM(P, 3, 3);
		if (fabsf(w) <= eps) return false;
		for (int c = 0; c < 4; ++c) {
			M[0][c] = gxDs3dM(P, 0, c) / w;
			M[1][c] = gxDs3dM(P, 1, c) / w;
			M[2][c] = gxDs3dM(P, 2, c) / w;
		}
		x.proj[0][0] = 1; x.proj[1][1] = 1;
		x.proj[2][2] = 0.5f; x.proj[2][3] = -0.5f;
		if (wbuf) {
			x.proj[2][2] = 0; x.proj[2][3] = s_wC == 1.0f ? -wK / w : (s_wC - 1.0f) - s_wC * wK / w;
			// Task ge-lane: K is the perspective lane runs' near plane, which an orthographic
			// polygon's w need not reach: its depth is clamped to [0, 1] instead of clipped (it
			// stays nearer / farther than everything the perspective ones draw; ties among such
			// polygons are lost). Without the lane K is below every w, as before.
			if (s_wLane) x.proj[2][3] = x.proj[2][3] < -1.0f ? -1.0f : x.proj[2][3] > 0.0f ? 0.0f : x.proj[2][3];
		}
		x.proj[3][3] = 1;
		x.projType = GX_ORTHOGRAPHIC;
	} else if (wbuf) {
		for (int c = 0; c < 4; ++c) {
			M[0][c] = gxDs3dM(P, 0, c);
			M[1][c] = gxDs3dM(P, 1, c);
			M[2][c] = -gxDs3dM(P, 3, c);
		}
		x.proj[0][0] = 1; x.proj[1][1] = 1;
		x.proj[2][3] = -wK;
		if (s_wC != 1.0f) { x.proj[2][2] = 1.0f - s_wC; x.proj[2][3] = -s_wC * wK; }
#ifdef DSA_GXGEOM_MUTATE_WREV
		x.proj[2][2] = 1; x.proj[2][3] = wK;   // mutation: depth K/w, far wins
#endif
		x.proj[3][2] = -1;
		x.projType = GX_PERSPECTIVE;
	} else {
		// P2 must equal alpha*P3 + beta*e_w (depth affine in w).
		int k = 0;
		for (int c = 1; c < 3; ++c)
			if (fabsf(gxDs3dM(P, 3, c)) > fabsf(gxDs3dM(P, 3, k))) k = c;
		const float alpha = gxDs3dM(P, 2, k) / gxDs3dM(P, 3, k);
		float scale = 0;
		for (int c = 0; c < 3; ++c) { const float a = fabsf(gxDs3dM(P, 2, c)); scale = a > scale ? a : scale; }   // fmaxf without the libm call (a NaN is ignored by both)
		for (int c = 0; c < 3; ++c)
			if (fabsf(gxDs3dM(P, 2, c) - alpha * gxDs3dM(P, 3, c)) > eps * (scale > 1.0f ? scale : 1.0f))
				return false;
		const float beta = gxDs3dM(P, 2, 3) - alpha * gxDs3dM(P, 3, 3);
		for (int c = 0; c < 4; ++c) {
			M[0][c] = gxDs3dM(P, 0, c);
			M[1][c] = gxDs3dM(P, 1, c);
			M[2][c] = -gxDs3dM(P, 3, c);   // z_in = -w_ds, so GX's w = -z_in = w_ds
		}
		x.proj[0][0] = 1; x.proj[1][1] = 1;
		x.proj[2][2] = (1.0f - alpha) * 0.5f;
		x.proj[2][3] = beta * 0.5f;
		x.proj[3][2] = -1;
		x.projType = GX_PERSPECTIVE;
	}
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 4; ++c) {
			float s = (c == 3) ? M[r][3] : 0.0f;
			for (int k = 0; k < 3; ++k)
				s += M[r][k] * gxDs3dM(MV, k, c);
			x.pos[r][c] = s;
		}
	return true;
}

// Task gate-remaining: the projection for a polygon whose matrices gxDs3dFastXformBuild can't
// fold (a modelview with a non-affine bottom row, a depth row not affine in w, or the zero
// matrices of polygons loaded from a savestate, which doesn't hold them: SM64DS's first 3D
// frame after a load). gxDs3dFastPoly then draws it from its clip-space vertices like a clipped
// polygon (PNMTX1 = identity: (X, Y, -W) perspective, or (X/W, Y/W, Z/W) orthographic), so only
// the projection depends on it:
//  - W-buffer: depth is 1 - K/w whatever the matrices, the canonical W projection. Exact as
//    any GxFast W-buffer polygon.
//  - Z-buffer, z = alpha w + beta on the polygon's vertices (fitted from them; holds for every
//    representable P, so for the savestate case): the perspective projection of that alpha /
//    beta, as gxDs3dFastXformBuild's. The fit is float: depth within ~1e-6 of it.
//  - Z-buffer, all w equal: orthographic, exact (affine = perspective interpolation then).
//  - otherwise (depth not affine in w on this polygon): orthographic on the divided vertices.
//    Depth and outline are the CPU's (both are linear in screen space), but colours and
//    texcoords are interpolated affinely instead of perspective-correct: this polygon only.
// The clipper's vertices of a clipped polygon are affine combinations of its own, so the same
// fit holds for them.
static void gxDs3dFastXformVerts(const POLY &p, GxDs3dFastXform &x, bool wbuf, float wK)
{
	memset(x.proj, 0, sizeof(x.proj));
	x.proj[0][0] = 1; x.proj[1][1] = 1;
	if (wbuf) {
		x.proj[2][3] = -wK;
		if (s_wC != 1.0f) { x.proj[2][2] = 1.0f - s_wC; x.proj[2][3] = -s_wC * wK; }
		x.proj[3][2] = -1;
		x.projType = GX_PERSPECTIVE;
		return;
	}
	const VERT *v[4];
	int a = 0, b = 0;
	float wmax = 0;
	for (int j = 0; j < p.type; ++j) {
		v[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
		if (v[j]->coord[3] < v[a]->coord[3]) a = j;
		if (v[j]->coord[3] > v[b]->coord[3]) b = j;
		const float aw = fabsf(v[j]->coord[3]);
		wmax = aw > wmax ? aw : wmax;
	}
	const float dw = v[b]->coord[3] - v[a]->coord[3];
	bool persp = false;
	if (dw > 1e-4f * wmax) {
		const float alpha = (v[b]->coord[2] - v[a]->coord[2]) / dw;
		const float beta = v[a]->coord[2] - alpha * v[a]->coord[3];
		persp = true;
		for (int j = 0; j < p.type; ++j)
			persp &= fabsf(v[j]->coord[2] - (alpha * v[j]->coord[3] + beta)) <= 1e-4f * (wmax > 1.0f ? wmax : 1.0f);
		if (persp) {
			x.proj[2][2] = (1.0f - alpha) * 0.5f;
			x.proj[2][3] = beta * 0.5f;
			x.proj[3][2] = -1;
			x.projType = GX_PERSPECTIVE;
		}
	}
	if (!persp) {
		x.proj[2][2] = 0.5f; x.proj[2][3] = -0.5f;
		x.proj[3][3] = 1;
		x.projType = GX_ORTHOGRAPHIC;
	}
}

// ---------------------------------------------------------------------------------
// Textured polygons ("Textured polygons").
//
// Texels come from the CPU rasterizer's own decoder (texcache.cpp, TexFormat_15bpp),
// so every NDS format (I2/I4/I8 paletted, 4x4 compressed, direct 16bpp) yields the
// exact texel values rasterize.cpp samples, and texcache's VRAM-mapping validation is
// shared. Each decoded 6665 texture is re-packed once into a GX RGB5A3 texture
// (opaque texels 1:5:5:5 lossless, transparent ones alpha 0) owned by the small cache
// below. Deviation from docs/ARCHITECTURE.md (native CI4/CI8 + TLUT for
// the paletted formats, TLUT slots 0-5): not needed for exactness and not done in this
// slice; RGB5A3 costs 2 bytes/texel instead of 0.5-1 plus a TLUT.
//
// Snapshot timing: gxDs3dPrepareTextures() runs at VBlank end (gfx3d_VBlankEndSignal),
// the moment the CPU raster samples texture VRAM, and the draw at line 191 uses that
// snapshot. The only way texture/palette content can change in between is a VRAMCNT
// remap (texture-mapped VRAM isn't CPU-writable), which also resolves a deferred raster
// first (gfx3d_vramRemapBarrier), so GX and the CPU raster see the same texels.
// ---------------------------------------------------------------------------------

// Task g3-dcache: the fields gxDs3dTexFind / the texture-ready gate scan per textured
// polygon live in s_texK (16 bytes, two slots per 32-byte line) instead of at the head of
// each 64-byte GxDs3dTex, so a full scan touches a quarter of the lines.
struct GxDs3dTexKey {
	u32 key, pal;          // texParam with the wrap/flip/texgen bits masked, PLTT_BASE
	u32 amode;             // translucent formats: baked alpha mode (gxDs3dTexAMode), else 0
	u32 seq;               // g_gfx3dRenderSeq of the last prepare that used it
};
struct GxDs3dTex {
	u32 amode;             // copy of s_texK[].amode (fixed for the slot's life), for the converters
	TexCacheItem *src;     // texcache item this was converted from; NULL = stale
	void *data;
	struct GxDs3dTlut *lut;   // non-NULL for native CI4/CI8 textures (GX_TLUT0)
	u32 bytes;
	u16 w, h;
	u8 gxFmt;              // GX_TF_CI4 / GX_TF_CI8 / GX_TF_RGB5A3 / GX_TF_RGBA8
	u8 holes;              // a transparent texel (baked alpha: one under 31): 0 not looked for yet, 1 none, 2 some (gxDs3dTexHoles)
	u8 solid;              // baked alpha: 1 all texels 31, 2 all 31 or 0, 0 others or not known (gxDs3dSolid)
	GXTexObj obj;          // wrap modes set per polygon, see gxDs3dBindTex
};
// Mario & Luigi: Bowser's Inside Story draws the lower screen's map as 768 textured quads, each tile a texture of its
// own. So the slots grow with what a frame uses (no frame has more polygons than kTexSlotsMax) and are found by hash.
static const int kTexSlotsMin = 256, kTexSlotsMax = 2048, kTexHash = 1024;
static const u32 kTexBudget = 1536 * 1024;   // heap is tight (Task ssload-hang)
static GxDs3dTex *s_tex = NULL;
static GxDs3dTexKey *s_texK = NULL;
static u16 *s_texNext = NULL;                // the next slot of the same hash + 1, 0: the last
static u16 s_texHead[kTexHash];              // the first one + 1
static int s_texCap = 0;
static int s_texCount = 0;
static u32 s_texBytes = 0;
static u32 s_texPrepSeq = 0xFFFFFFFF;
static bool s_texDirty = false;              // a texture was (re)written since the last draw
static int s_texLastHit = 0;

// texParam bits 0-15 address, 20-28 size/format, 29 colour-0 transparent.
static inline u32 gxDs3dTexKey(u32 texParam) { return texParam & 0x3FF0FFFF; }

// Task mkds-perf: the CPU rewrites or frees a buffer the last GX 3D pass may still be reading
// (s_tex texels / TLUTs, the clear image's textures). g_gxFence3d follows every batch that drew
// the pass (Engine A's compositor and readback). gxDs3dGeomFramePrepare used to wait for it
// up front, which on hardware stalled VBlank end for the GPU's whole Engine A frame
// (zone gxfence, MKDS ~10 ms); now only a frame that actually writes one of them waits.
static inline void gxDs3dGpuReuseWait() { gxFenceWait(g_gxFence3d); }

// ---------------------------------------------------------------------------------
// Translucent polygons, GxFast only.
//
// rasterize.cpp draws them after the opaque ones in gfx3d.indexlist order (gfx3d_doFlush:
// opaque y-sorted, then translucent in list order or y-sorted per sortmode), and per
// fragment of alpha a (5 bits): a == 0 nothing; a < alphaTestRef (alpha test on) nothing;
// a == 31 an opaque write (colour, depth); otherwise, unless the pixel's last translucent
// polygon ID equals this one's, dst = ((a+1)*src + (31-a)*dst) >> 5 in 6-bit channels
// (plain write if dst alpha is 0), alpha max(src, dst), depth only with POLYGON_ATTR bit 11.
// GX reproduces it with a GX_BM_BLEND of source alpha A = gxDs3dGxAlpha(a) = 8*(a+1)
// (255 for 31, so opaque texels replace exactly) over the EFB, which holds exactly the 3D
// layer under the overlay: the clear colour (BG0's clear-only texture, see
// gxDsA3dScan) or an opaque polygon drawn earlier this pass. What is NOT exact, and why
// this is GxFast only: GX blends 8-bit expansions and the output is cut to 5 bits; modelled
// exhaustively over all a/src/dst, 77-82% of results match and the rest are +-1 LSB (5-bit)
// per blend (chained blends can stack that). Scope limits (gate reasons):
//  - Task trans-blendclear: with a clear of alpha 31 and blending on every 3D pixel ends at
//    alpha 31 and the dst-alpha-0 "plain write" can't happen, so the overlay (coverage only)
//    shows the frame. Otherwise (s_transMode) the 3D alpha matters: the pass runs in an RGBA6
//    EFB and is read back (gxDs3dGeomFrameTransAlpha / gxDsEngineA3dReadback), with
//    a6 = 2 (a + 1) for a translucent fragment's alpha (8 (a + 1) truncated). Blending off
//    (kTransBlendOff): GX_BM_NONE, the fragment's colour and alpha replace the pixel's, as
//    rasterize.cpp's alphaBlend does. Blending over a clear of alpha < 31 (kTransDstAlpha):
//    the alpha is max(src, dst) (gxDs3dTransAlphaSub: subtract + add, exact), and pixels
//    that start at alpha 0 (clear alpha 0, or clear-image holes) take their first fragment
//    unblended, which gxDs3dTransPrefill reproduces by pre-filling them with it. Bails
//    (`transclear` / `transblend` as before): GxAccurate; blending off with the fog pass (its
//    alpha LUT assumes 31 under it); kTransDstAlpha with the fog pass over a clear image.
//    Task transclear-fogsh: kTransDstAlpha takes shadow volumes (gxDs3dIntPassBegin) and the
//    fog pass over a uniform rear plane: unfogged, masked to opaque pixels; fogged (Diddy Kong
//    Racing DS), every pixel and its alpha (s_fogClear, gxDs3dApplyFogFast). -DDSA_GXGEOM_MUTATE_TRANSCLEAR /
//    _TRANSBLEND / _TCFOGSH restore the old bails.
//  - the polygon-ID rule has no GX dst compare: runs of same-ID polygons that overlap go
//    through a tag pass (gxDs3dTransIdPlan, gxDs3dTagRunPrepass); overlap with a same-ID
//    polygon of an earlier run carries the ID stamp through that pass. Bails (`transid`):
//    a carried range that writes depth or holds shadow draws, a run polygon overlapping
//    an earlier alpha-31 polygon of its tagged run.
// Fragment alpha: untextured and opaque-format textures -> the polygon alpha as vertex
// alpha (texel alpha is 255 or 0, the TEV multiply by 255 is exact). A3I5/A5I3 -> the
// per-texel modulated alpha (modulate_table[5to6(tA)][5to6(pA)] >> 1), alpha test
// included, baked into a GX RGBA8 texture keyed on the polygon alpha and test ref too
// (RGB5A3 has 3 alpha bits, A5I3 needs 5), drawn with vertex alpha 255. Depth: a polygon
// without bit 11 still writes depth for its a == 31 fragments (only possible for an
// A3I5/A5I3 polygon of alpha 31), so it is drawn twice, alpha == 255 with Z write, then
// 0 < alpha < 255 without.
// ---------------------------------------------------------------------------------
static u32 s_atRef = 0;   // alpha test ref (0 = off), latched at VBlank end with the texels

static inline int gxDs3dPolyAlpha(const POLY &p) { return (int)((p.polyAttr >> 16) & 0x1F); }
static inline bool gxDs3dTexFmtTrans(int fmt) { return fmt == 1 || fmt == 6; }
static inline u8 gxDs3dGxAlpha(int a) { return a >= 31 ? 255 : (a <= 0 ? 0 : (u8)(8 * (a + 1))); }
static const u32 kTexADecal = 0x40000000u;   // amode bit: A3I5/A5I3 with the raw texel alpha (decal)
static inline u32 gxDs3dTexAMode(const POLY &p)
{
	if (!gxDs3dTexFmtTrans(gxDs3dTexFormat(p))) return 0;
	if (gxDs3dPolyMode(p) == 1) return 0x80000000u | kTexADecal;
	return 0x80000000u | (s_atRef << 8) | (u32)gxDs3dPolyAlpha(p);
}

static void gxDs3dTexItemDeleted(TexCacheItem *item)
{
	for (int i = 0; i < s_texCount; ++i)
		if (s_tex[i].src == item) s_tex[i].src = NULL;
}

static void gxDs3dTexStamp()
{
	for (int i = 0; i < s_texCount; ++i)
		if (TexCacheItem *const item = s_tex[i].src)   // (several slots can share one)
			if ((s32)(s_texK[i].seq - item->lastUse) > 0) item->lastUse = s_texK[i].seq;
}

static inline u32 gxDs3dTexHash(u32 key, u32 pal, u32 amode) { return ((key ^ (pal << 13) ^ (amode << 5)) * 0x9E3779B1u) >> 22; }

static int gxDs3dTexFind(u32 key, u32 pal, u32 amode)
{
	if (s_texLastHit < s_texCount && s_texK[s_texLastHit].key == key && s_texK[s_texLastHit].pal == pal &&
	    s_texK[s_texLastHit].amode == amode)
		return s_texLastHit;
	for (int i = s_texHead[gxDs3dTexHash(key, pal, amode)]; i; i = s_texNext[i - 1])
		if (s_texK[i - 1].key == key && s_texK[i - 1].pal == pal && s_texK[i - 1].amode == amode) return s_texLastHit = i - 1;
	return -1;
}

static inline u16 &gxDs3dTexHeadOf(int i) { return s_texHead[gxDs3dTexHash(s_texK[i].key, s_texK[i].pal, s_texK[i].amode)]; }
static void gxDs3dTexLink(int i)
{
	u16 &h = gxDs3dTexHeadOf(i);
	s_texNext[i] = h;
	h = (u16)(i + 1);
}
static void gxDs3dTexUnlink(int i)
{
	u16 *p = &gxDs3dTexHeadOf(i);
	while (*p != i + 1) p = &s_texNext[*p - 1];
	*p = s_texNext[i];
}

// More slots (the first ones too); false: at the limit, or no memory.
static bool gxDs3dTexGrow()
{
	const int cap = s_texCap ? s_texCap * 2 : kTexSlotsMin;
	if (cap > kTexSlotsMax) return false;
	GxDs3dTex *const t = (GxDs3dTex *)memalign(32, cap * sizeof(GxDs3dTex));
	GxDs3dTexKey *const k = (GxDs3dTexKey *)memalign(32, cap * sizeof(GxDs3dTexKey));
	u16 *const n = (u16 *)memalign(32, cap * sizeof(u16));
	if (!t || !k || !n) { free(t); free(k); free(n); return false; }
	if (s_texCount) {
		memcpy(t, s_tex, s_texCount * sizeof(GxDs3dTex));
		memcpy(k, s_texK, s_texCount * sizeof(GxDs3dTexKey));
		memcpy(n, s_texNext, s_texCount * sizeof(u16));
	}
	free(s_tex); free(s_texK); free(s_texNext);
	s_tex = t; s_texK = k; s_texNext = n; s_texCap = cap;
	return true;
}

// The palettes of the CI textures, one copy for all textures that use the same colours: a map's tiles then
// load one TLUT together instead of one each.
struct GxDs3dTlut {
	GxDs3dTlut *next;
	u32 hash;
	u16 count, refs;
	GXTlutObj obj;
	u16 col[] __attribute__((aligned(32)));
};
static GxDs3dTlut *s_lutHead[64];

static GxDs3dTlut *gxDs3dTlutGet(const u8 *palBytes, int count, bool color0Trans)
{
	u16 col[256];
	u32 h = (u32)count;
	for (int i = 0; i < count; ++i) {
		const u16 c = ((const u16 *)palBytes)[i];
		col[i] = i == 0 && color0Trans ? 0 : (u16)(0x8000 | ((c & 0x1F) << 10) | (((c >> 5) & 0x1F) << 5) | ((c >> 10) & 0x1F));
		h = (h ^ col[i]) * 16777619u;
	}
	const u32 bytes = (u32)count * 2;
	GxDs3dTlut *&head = s_lutHead[h >> 26];
	for (GxDs3dTlut *l = head; l; l = l->next)
		if (l->hash == h && l->count == count && !memcmp(l->col, col, bytes)) { ++l->refs; return l; }
	GxDs3dTlut *const l = (GxDs3dTlut *)memalign(32, sizeof(GxDs3dTlut) + ((bytes + 31) & ~31u));   // (a load reads 32 bytes at least)
	if (!l) return NULL;
	gxDs3dGpuReuseWait();   // (it may be memory the last pass read)
	l->next = head; l->hash = h; l->count = (u16)count; l->refs = 1;
	head = l;
	memcpy(l->col, col, bytes);
	DCFlushRange(l->col, bytes);
	GX_InitTlutObj(&l->obj, l->col, GX_TL_RGB5A3, count < 16 ? 16 : count);
	return l;
}

static void gxDs3dTlutPut(GxDs3dTlut *l)
{
	if (!l || --l->refs) return;
	GxDs3dTlut **p = &s_lutHead[l->hash >> 26];
	while (*p != l) p = &(*p)->next;
	*p = l->next;
	gxDs3dGpuReuseWait();
	free(l);
}

static void gxDs3dTexFree(int i)
{
	gxDs3dGpuReuseWait();
	free(s_tex[i].data);
	gxDs3dTlutPut(s_tex[i].lut);
	s_texBytes -= s_tex[i].bytes;
	gxDs3dTexUnlink(i);
	--s_texCount;
	if (i == s_texCount) return;
	gxDs3dTexUnlink(s_texCount);
	s_tex[i] = s_tex[s_texCount];
	s_texK[i] = s_texK[s_texCount];
	gxDs3dTexLink(i);
}

// Frees textures until `need` more bytes and one more slot fit. Slots count too: many small
// textures fill them all well under the byte budget, and nothing else ever frees one
// (HeartGold's overworld: every later frame failed here and fell back to the CPU raster).
// First those neither this frame nor the last one drew, some more slots than needed so that this
// does not run for every new texture; if nearly all slots are in use, there are more of them;
// then whatever this frame has not asked for yet.
static bool gxDs3dTexMakeRoom(u32 need, u32 seq)
{
	if (s_texBytes + need <= kTexBudget && s_texCount < s_texCap) return true;
	const int keep = s_texCap - s_texCap / 8;
	for (int i = s_texCount - 1; i >= 0 && (s_texBytes + need > kTexBudget || s_texCount > keep); --i)
		if (seq - s_texK[i].seq > 1) gxDs3dTexFree(i);
	if (s_texCount >= keep) gxDs3dTexGrow();
	for (int i = s_texCount - 1; i >= 0 && (s_texBytes + need > kTexBudget || s_texCount >= s_texCap); --i)
		if (s_texK[i].seq != seq) gxDs3dTexFree(i);
	return s_texBytes + need <= kTexBudget && s_texCount < s_texCap;
}

static void gxDs3dTexConvert(GxDs3dTex &t, const TexCacheItem *item)
{
	const u32 *src = (const u32 *)item->decoded;   // RGB15TO6665: r bits 0-7, g 8-15, b 16-23, a 24-31
	u16 *dst = (u16 *)t.data;
	const int w = t.w, h = t.h;
	for (int ty = 0; ty < h; ty += 4)
		for (int tx = 0; tx < w; tx += 4) {
			const u32 *row = src + ty * w + tx;
			for (int dy = 0; dy < 4; ++dy, row += w)
				for (int dx = 0; dx < 4; ++dx) {
					const u32 c = row[dx];
					*dst++ = (c >> 24)
						? (u16)(0x8000 | (((c >> 1) & 0x1F) << 10) | (((c >> 9) & 0x1F) << 5) | ((c >> 17) & 0x1F))
						: 0;
				}
		}
	DCFlushRange(t.data, t.bytes);
	s_texDirty = true;
}

static void gxDs3dTexConvertCI2(GxDs3dTex &t, const TexCacheItem *item)
{
	const u8 *src = item->dump.texture;
	u8 *dst = (u8 *)t.data;
	const int w = t.w, h = t.h, stride = w >> 2;
	for (int ty = 0; ty < h; ty += 8)
		for (int tx = 0; tx < stride; tx += 2) {
			const u8 *row = src + ty * stride + tx;
			for (int dy = 0; dy < 8; ++dy, row += stride)
				for (int dx = 0; dx < 2; ++dx) {
					const u8 b = row[dx];
					*dst++ = (u8)(((b & 0x03) << 4) | ((b >> 2) & 0x03));
					*dst++ = (u8)((((b >> 4) & 0x03) << 4) | ((b >> 6) & 0x03));
				}
		}
	DCFlushRange(t.data, t.bytes);
	s_texDirty = true;
}

static void gxDs3dTexConvertCI4(GxDs3dTex &t, const TexCacheItem *item)
{
	const u8 *src = item->dump.texture;
	u8 *dst = (u8 *)t.data;
	const int w = t.w, h = t.h, stride = w >> 1;
	for (int ty = 0; ty < h; ty += 8)
		for (int tx = 0; tx < stride; tx += 4) {
			const u8 *row = src + ty * stride + tx;
			for (int dy = 0; dy < 8; ++dy, row += stride)
				for (int dx = 0; dx < 4; ++dx) {
					const u8 b = row[dx];
					*dst++ = (u8)(((b & 0x0F) << 4) | (b >> 4));
				}
		}
	DCFlushRange(t.data, t.bytes);
	s_texDirty = true;
}

static void gxDs3dTexConvertCI8(GxDs3dTex &t, const TexCacheItem *item)
{
	const u8 *src = item->dump.texture;
	u8 *dst = (u8 *)t.data;
	const int w = t.w, h = t.h;
	for (int ty = 0; ty < h; ty += 4)
		for (int tx = 0; tx < w; tx += 8) {
			const u8 *row = src + ty * w + tx;
			for (int dy = 0; dy < 4; ++dy, row += w, dst += 8)
				memcpy(dst, row, 8);
		}
	DCFlushRange(t.data, t.bytes);
	s_texDirty = true;
}

// A solid texture: a translucent format (A3I5/A5I3) without a texel of alpha 1-30. Fantasy Aquarium's fish and
// many other DS models use A3I5 for its 32 colours alone. Every fragment of such a polygon of alpha 31 is an
// opaque write, which neither tests nor sets the translucent polygon ID and always writes depth, so it is an
// opaque polygon in all but its place in the drawing order: no tag pass (gxDs3dTransIdPlan), one draw instead of two
// (gxDs3dFastPoly), and the stream lane takes it (gxDs3dLateDraw).
static u32 s_solidGen = 0;   // bumped when a slot's answer changes

// A3I5/A5I3 (see the translucent section): GX RGBA8, 4x4 tiles of 32 bytes AR then 32 GB.
// Alpha is the final GX blend alpha of the modulated fragment, 0 where rasterize.cpp
// writes nothing (a == 0 or below the alpha test ref). Decal (kTexADecal): the texel's own
// 5-bit alpha, round(a * 255 / 31), the TEV lerp factor (see the decal section).
static void gxDs3dTexConvertTrans(GxDs3dTex &t, const TexCacheItem *item)
{
	const u32 *src = (const u32 *)item->decoded;
	u8 *dst = (u8 *)t.data;
	const int w = t.w, h = t.h;
	const int p6 = GFX3D_5TO6((int)(t.amode & 0x1F));
	const int ref = (int)((t.amode >> 8) & 0x1F);
	const bool isDecal = (t.amode & kTexADecal) != 0;
	u32 none = 0, part = 0;   // texels of alpha 0, between 0 and 31
	for (int ty = 0; ty < h; ty += 4)
		for (int tx = 0; tx < w; tx += 4, dst += 64) {
			const u32 *row = src + ty * w + tx;
			u8 *ar = dst, *gb = dst + 32;
			for (int dy = 0; dy < 4; ++dy, row += w)
				for (int dx = 0; dx < 4; ++dx, ar += 2, gb += 2) {
					const u32 c = row[dx];
					if (isDecal) ar[0] = (u8)(((c >> 24) * 255 + 15) / 31);
					else {
						const int t6 = GFX3D_5TO6((int)(c >> 24));
						const int a = (((t6 + 1) * (p6 + 1) - 1) >> 6) >> 1;
						ar[0] = (a == 0 || a < ref) ? 0 : gxDs3dGxAlpha(a);
					}
					none += ar[0] == 0; part += (u8)(ar[0] - 1) < 254;
					ar[1] = gxDs3d6To8Tex((u8)(c & 0x3F));
					gb[0] = gxDs3d6To8Tex((u8)((c >> 8) & 0x3F));
					gb[1] = gxDs3d6To8Tex((u8)((c >> 16) & 0x3F));
				}
		}
	const u8 solid = isDecal || part ? 0 : none ? 2 : 1;
	if (solid != t.solid) ++s_solidGen;
	t.solid = solid;
	DCFlushRange(t.data, t.bytes);
	s_texDirty = true;
}

// One textured polygon's texture for gxDs3dPrepareTextures; false: not available (the frame bails).
static bool gxDs3dPrepareTex(u32 texParam, u32 pal, u32 amode, u32 seq)
{
	const u32 key = gxDs3dTexKey(texParam);
	int k = gxDs3dTexFind(key, pal, amode);
	if (k >= 0 && s_texK[k].seq == seq && s_tex[k].src) return true;   // done this frame
	if (k >= 0 && s_tex[k].src && TexCache_StillValid(s_tex[k].src)) { s_texK[k].seq = seq; return true; }
	TexCacheItem *item = TexCache_SetTexture(TexFormat_15bpp, texParam, pal);
	if (!item || !item->decoded) return false;
	item->deleteCallback = gxDs3dTexItemDeleted;
	g_texCacheStamp = gxDs3dTexStamp;
	if (k >= 0 && s_tex[k].src == item) { s_texK[k].seq = seq; return true; }
	const u16 w = (u16)item->sizeX, h = (u16)item->sizeY;
	const bool useCI2 = !amode && item->mode == 2 && item->dump.texture && w >= 8 && h >= 8;
	const bool useCI4 = !amode && item->mode == 3 && item->dump.texture && w >= 8 && h >= 8;
	const bool useCI8 = !amode && item->mode == 4 && item->dump.texture && w >= 8 && h >= 4;
	const u8 gxFmt = amode ? GX_TF_RGBA8 : ((useCI2 || useCI4) ? GX_TF_CI4 : (useCI8 ? GX_TF_CI8 : GX_TF_RGB5A3));
	const u32 bytes = amode ? ((u32)w * h * 4) : ((useCI2 || useCI4) ? ((u32)w * h / 2) : (useCI8 ? ((u32)w * h) : ((u32)w * h * 2)));
	const int palN = useCI2 ? 4 : useCI4 ? 16 : useCI8 ? 256 : 0;
	if (k >= 0 && (s_tex[k].bytes != bytes || s_tex[k].gxFmt != gxFmt)) { gxDs3dTexFree(k); k = -1; }
	GxDs3dTlut *const lut = palN ? gxDs3dTlutGet(item->dump.palette, palN, (texParam & (1u << 29)) != 0) : NULL;
	if (palN && !lut) return false;
	if (k < 0) {
		void *const data = gxDs3dTexMakeRoom(bytes, seq) ? memalign(32, bytes) : NULL;
		if (!data) { gxDs3dTlutPut(lut); return false; }
		k = s_texCount++;
		s_texK[k].key = key; s_texK[k].pal = pal; s_texK[k].amode = amode; s_tex[k].amode = amode;
		s_tex[k].data = data; s_tex[k].bytes = bytes; s_tex[k].gxFmt = gxFmt; s_tex[k].solid = 0;
		gxDs3dTexLink(k);
		s_texBytes += bytes;
	} else gxDs3dTlutPut(s_tex[k].lut);
	s_tex[k].lut = lut;
	GxDs3dTex &t = s_tex[k];
	t.w = w; t.h = h; t.src = item; t.holes = 0; s_texK[k].seq = seq;
	gxDs3dGpuReuseWait();   // (a reused slot's texels; a new one may be memory the pass read)
	if (amode) {
		gxDs3dTexConvertTrans(t, item);
		GX_InitTexObj(&t.obj, t.data, w, h, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	} else if (useCI2) {
		gxDs3dTexConvertCI2(t, item);
		GX_InitTexObjCI(&t.obj, t.data, w, h, GX_TF_CI4, GX_CLAMP, GX_CLAMP, GX_FALSE, GX_TLUT0);
	} else if (useCI4) {
		gxDs3dTexConvertCI4(t, item);
		GX_InitTexObjCI(&t.obj, t.data, w, h, GX_TF_CI4, GX_CLAMP, GX_CLAMP, GX_FALSE, GX_TLUT0);
	} else if (useCI8) {
		gxDs3dTexConvertCI8(t, item);
		GX_InitTexObjCI(&t.obj, t.data, w, h, GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, GX_TLUT0);
	} else {
		gxDs3dTexConvert(t, item);
		GX_InitTexObj(&t.obj, t.data, w, h, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	}
	GX_InitTexObjFilterMode(&t.obj, GX_NEAR, GX_NEAR);
	return true;
}

// Does an opaque-format texture (converted for this frame) have a transparent texel? Looked up on
// demand and kept until the texels are converted again.
static bool gxDs3dTexHoles(u32 texParam, u32 pal)
{
	const int k = gxDs3dTexFind(gxDs3dTexKey(texParam), pal, 0);
	if (k < 0) return true;
	GxDs3dTex &t = s_tex[k];
	if (!t.holes) {
		bool h = false;
		if (t.gxFmt == GX_TF_RGB5A3) {
			const u16 *d = (const u16 *)t.data;
			for (u32 i = 0; i < t.bytes / 2 && !h; ++i) h = d[i] == 0;
		} else if (texParam & (1u << 29)) {
			const u8 *d = (const u8 *)t.data;
			const bool ci8 = t.gxFmt == GX_TF_CI8;
			for (u32 i = 0; i < t.bytes && !h; ++i) h = ci8 ? d[i] == 0 : (d[i] & 0x0F) == 0 || (d[i] & 0xF0) == 0;
		}
		t.holes = h ? 2 : 1;
	}
	return t.holes == 2;
}

// Are at least three of four texels of a translucent-format texture, as baked for this polygon, of alpha 31?
static bool gxDs3dTexSolid(const POLY &p)
{
	const u32 amode = gxDs3dTexAMode(p);
	if (amode & kTexADecal) return true;   // (decal: the polygon's alpha alone)
	const int k = gxDs3dTexFind(gxDs3dTexKey(p.texParam), p.texPalette, amode);
	if (k < 0 || !amode) return false;
	GxDs3dTex &t = s_tex[k];
	if (!t.holes) {
		const u8 *d = (const u8 *)t.data;   // (RGBA8: of each 64 bytes 16 pairs of A and R, then the G and B)
		u32 n = 0;
		for (u32 i = 0; i < t.bytes; i += (i & 63) == 30 ? 34 : 2) n += d[i] == 255;
		t.holes = n * 16 >= t.bytes * 3 ? 1 : 2;   // (four bytes a texel)
	}
	return t.holes == 1;
}

// Is every fragment of p's texture and alpha 31 or 0 (see s_solidGen)? 1 yes, and none is 0; 2 yes; 0 no, or not converted yet.
static int gxDs3dSolid(const POLY &p)
{
	const int fmt = gxDs3dTexFormat(p);
	if (!gxDs3dTexFmtTrans(fmt) || gxDs3dPolyAlpha(p) != 31 || (gxDs3dPolyMode(p) & 1) || (gxOldDraws() & kGxOldSolid)) return 0;
	static struct { u32 key, pal, amode, gen; int count, r; } m = { 0, 0, 0, 0, -1, 0 };
	const u32 key = gxDs3dTexKey(p.texParam), amode = gxDs3dTexAMode(p);
	if (m.key == key && m.pal == p.texPalette && m.amode == amode && m.gen == s_solidGen && m.count == s_texCount) return m.r;
	const int k = gxDs3dTexFind(key, p.texPalette, amode);
	m.key = key; m.pal = p.texPalette; m.amode = amode; m.gen = s_solidGen; m.count = s_texCount;
	return m.r = k < 0 ? 0 : s_tex[k].solid;
}

// The solid textures of alpha-31 polygons for the GE, by TEXIMAGE_PARAM (the palette has no part in it): a guess, as the
// texels can change before the list is drawn (gxDs3dLateTexOk looks again).
u32 g_gxDs3dSolidTex[64];
bool g_gxDs3dSolidLane = false;

// Task rec-prep-opt: the textured polygons' textures in polylist order with consecutive repeats
// left out, collected by the gate's walk (gxDs3dFrameGate), so gxDs3dPrepareTextures doesn't walk
// every POLY again. A repeat of the entry before it is exactly an iteration the per-polygon loop
// skips ("done this frame": nothing ran in between that could drop its source), and an entry keeps
// the first polygon's full texParam (the one TexCache_SetTexture saw). Repeats further apart are
// kept (a texcache eviction in between can make the loop re-fetch them). Valid for the list the
// gate walked to the end (s_texUseList / s_texUseCount); more than kTexUseCap entries: not used.
// -DDSA_GXGEOM_MUTATE_TEXLIST: not built (the per-polygon walk).
struct GxDs3dTexUse { u32 texParam, pal, amode; };
static const int kTexUseCap = 1024;          // 12 KB (.bss); SM64DS stage ~150-250, Bowser's Inside Story 768
static GxDs3dTexUse s_texUse[kTexUseCap];
static int s_texUseN = 0;                    // entries, kTexUseCap + 1 = overflowed
static const void *s_texUseList = NULL;
static int s_texUseCount = -1;

static bool gxDs3dPrepareTexList()
{
	const u32 seq = g_gfx3dRenderSeq;
	s_texPrepSeq = 0xFFFFFFFF;
	const int polycount = gfx3d.polylist->count;
#ifndef DSA_GXGEOM_MUTATE_TEXLIST
	if (s_texUseList == gfx3d.polylist && s_texUseCount == polycount && s_texUseN <= kTexUseCap) {
		for (int e = 0; e < s_texUseN; ++e)
			if (!gxDs3dPrepareTex(s_texUse[e].texParam, s_texUse[e].pal, s_texUse[e].amode, seq)) return false;
		s_texPrepSeq = seq;
		return true;
	}
#endif
	for (int i = 0; i < polycount; ++i) {
		const POLY &p = gfx3d.polylist->list[i];
		if (gxDs3dTexFormat(p) == 0) continue;
		if (!gxDs3dPrepareTex(p.texParam, p.texPalette, gxDs3dTexAMode(p), seq)) return false;
	}
	{
		// Task ge-lane: the lane runs' (mode 0)
		const GeLaneRun *lr;
		const GeLaneVtx *lv;
		const int nlr = gfx3d_laneRuns(gfx3d.polylist, &lr, &lv);
		for (int k = 0; k < nlr; ++k)
			if ((lr[k].texParam >> 26) & 7) {
				POLY p;
				p.polyAttr = lr[k].polyAttr; p.texParam = lr[k].texParam;
				if (!gxDs3dPrepareTex(lr[k].texParam, lr[k].texPalette, gxDs3dTexAMode(p), seq)) return false;
			}
	}
	s_texPrepSeq = seq;
	return true;
}

// The texels are in the slots' own memory by then, so the texture cache's copies can go (a slot
// whose copy went makes it again before it is next drawn: gxDs3dTexItemDeleted). When this fails the
// frame is the CPU rasterizer's, which trims too.
bool gxDs3dPrepareTextures()
{
	PZ_SUB_SCOPE(PZ_GX3D_TEX);
	if (!gxDs3dPrepareTexList()) return false;
	if (s_texUseList == gfx3d.polylist && s_texUseN <= kTexUseCap)
		for (int e = 0; e < s_texUseN; ++e) {
			const u32 a = s_texUse[e].amode, key = gxDs3dTexKey(s_texUse[e].texParam);
			if (!a || (a & kTexADecal) || (a & 0x1F) != 31) continue;
			const int k = gxDs3dTexFind(key, s_texUse[e].pal, a);
			u32 &g = g_gxDs3dSolidTex[gfx3d_solidSlot(key)];
			if (k >= 0 && s_tex[k].solid) g = key;
			else if (g == key) g = 0;
		}
	TexCache_EvictFrame();
	return true;
}

// The CPU modulates in 6 bits, ((tex+1)*(col+1)-1)>>6, then drops to 5; GX's TEV
// multiply of the 8-bit expansions agrees for every texel only at a few colours.
// 0 and 63 are exact whichever way GX rounds the product (checked exhaustively over
// all 32 texel values, for both truncating and +128-rounding TEV), so GxAccurate takes
// a textured polygon only when all its vertices share one colour whose channels are
// 0 or 63 (unlit/white textured geometry). Any other colour is within 1 LSB of the
// 5-bit output (30-36% of texel/colour pairs off by one), GxFast only.
static bool gxDs3dTexColorExact(const POLY &p)
{
	const VERT &v0 = gfx3d.vertlist->list[p.vertIndexes[0]];
	for (int c = 0; c < 3; ++c)
		if (v0.color[c] != 0 && v0.color[c] != 63) return false;
	for (int j = 1; j < p.type; ++j) {
		const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
		if (v.color[0] != v0.color[0] || v.color[1] != v0.color[1] || v.color[2] != v0.color[2])
			return false;
	}
	return true;
}

// ---------------------------------------------------------------------------------
// Toon/highlight shading (POLYGON_ATTR mode 2).
//
// rasterize.cpp's Shader::shade looks the fragment's interpolated vertex red up in the
// toon table, toonTable[r >> 1] (TOON_TABLE's 5-bit entries through GFX3D_5TO6), and:
//  - untextured (toon or highlight alike): outputs that entry, alpha = polygon alpha;
//  - textured, DISP3DCNT bit 1 clear (toon): modulates the texel by the entry, exactly
//    like mode 0 with the entry as the material colour;
//  - textured highlight: modulates by (r, r, r) then adds the entry, saturating in 6 bits.
// The lookup is per fragment, but a polygon whose vertices all share one r >> 1 has one
// entry everywhere (r is interpolated between the vertex values; +0.5 then floor). Such a
// polygon is drawn as a flat-colour polygon of that entry: every colour sent for it
// (vertices, spans, clipped vertices) is replaced by the entry, so the existing modulate
// TEV does the rest. GxAccurate asks for one identical r (no reliance on the rounding at
// a r >> 1 boundary) and, textured, for an entry the texcolor rule allows (0/63 channels).
// GxAccurate bails ("toon") on a per-fragment lookup (Gouraud r across an index boundary)
// and on textured highlight (the 6-bit saturating add is not the 8-bit TEV add of the
// expansions).
//
// GxFast (Task gxfast-toon) draws every mode-2 polygon through the table as a texture
// instead: a 64x4 RGBA8 LUT (s_toonLutTex, TEXMAP7; each entry twice) of the entries' 8-bit expansions,
// nearest-sampled at s = (r + 0.5) / 64 sent as a second texcoord (GX_VA_TEX1). GX's
// perspective-correct texcoord interpolation then gives floor(s * 32) = floor((r + 0.5) / 2)
// = rasterize.cpp's materialColor.r >> 1 per fragment (r perspective-interpolated, +0.5,
// floor). One TEV stage after the others (gxDs3dToonTev): colour = CPREV * LUT, with the
// vertex colour sent white, so it is texel * entry (textured) or the entry (untextured),
// the same TEV multiply as the flat-index path; textured highlight multiplies by the LUT's alpha, the
// grey (r, r, r) of the red (a real Wii would interpolate it linearly as a vertex colour, see
// gxDs3dShadeTev; gxOldDraws() & kGxOldShade: so), and
// adds the entry instead (8-bit clamp, not the 6-bit one: <= 1 6-bit step off). Exact for
// one index per polygon; at an index boundary it can only move by the interpolation's
// rounding. Mutation -DDSA_GXGEOM_MUTATE_TOONBAIL puts back the flat-index-only GxFast.
static struct { u8 rgb[4]; bool on; } s_toon;   // (rgb[3]: pad, gxDs3dSendColor reads it as a word)
#ifdef DSA_GXGEOM_MUTATE_TOONBAIL
static const bool kToonLut = false;
#else
static const bool kToonLut = true;
#endif

static inline void gxDs3dToonEntry(int idx, u8 *rgb)
{
	const u16 e = gfx3d_rasterToon(idx);
	rgb[0] = GFX3D_5TO6(e & 0x1F);
	rgb[1] = GFX3D_5TO6((e >> 5) & 0x1F);
	rgb[2] = GFX3D_5TO6((e >> 10) & 0x1F);
}

// The gate half: whether a mode-2 polygon is drawable (see above).
static bool gxDs3dToonOk(const POLY &p, bool fast)
{
	if (fast && kToonLut) return true;   // the LUT path takes every mode-2 polygon
	const u8 r0 = gfx3d.vertlist->list[p.vertIndexes[0]].color[0];
	for (int j = 1; j < p.type; ++j) {
		const u8 r = gfx3d.vertlist->list[p.vertIndexes[j]].color[0];
		if (fast ? (r >> 1) != (r0 >> 1) : r != r0) return false;
	}
	if (gxDs3dTexFormat(p) == 0) return true;
	if (gfx3d.shading == GFX3D::HIGHLIGHT) return false;
	if (fast) return true;
	u8 rgb[3];
	gxDs3dToonEntry(r0 >> 1, rgb);
	for (int c = 0; c < 3; ++c)
		if (rgb[c] != 0 && rgb[c] != 63) return false;
	return true;
}

// The draw half: called per polygon before any colour is sent for it.
static inline void gxDs3dToonBegin(const POLY &p, bool lut = false)
{
	s_toon.on = !lut && gxDs3dPolyMode(p) == 2;
	if (s_toon.on) gxDs3dToonEntry(gfx3d.vertlist->list[p.vertIndexes[0]].color[0] >> 1, s_toon.rgb);
}

// GxFast's toon LUT (see above): rewritten only when the latched table changes, at the start
// of a recording (gxDs3dRenderFastDraw), after gxDs3dGeomFramePrepare's fence wait.
static void *s_toonLutBuf = nullptr;
static GXTexObj s_toonLutTex;
static u16 s_toonLutKey[32];
static bool s_toonLutValid = false;

static bool gxDs3dToonLutEnsure()
{
	if (!s_toonLutBuf) {
		s_toonLutBuf = memalign(32, 64 * 4 * 4);
		if (!s_toonLutBuf) return false;
		GX_InitTexObj(&s_toonLutTex, s_toonLutBuf, 64, 4, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_toonLutTex, GX_NEAR, GX_NEAR);
		s_toonLutValid = false;
	}
	u16 key[32];
	for (int i = 0; i < 32; ++i) key[i] = gfx3d_rasterToon(i);
	if (s_toonLutValid && !memcmp(key, s_toonLutKey, sizeof(key))) return true;
	memcpy(s_toonLutKey, key, sizeof(key));
	// RGBA8 tiles: 4x4 texels per 64-byte block (32 bytes of AR pairs, then 32 of GB);
	// the 16 blocks cover x = 4b..4b+3, all four rows the same entry.
	u8 *d = (u8 *)s_toonLutBuf;
	for (int i = 0; i < 64; ++i) {
		u8 rgb[3];
		gxDs3dToonEntry(i >> 1, rgb);
		u8 *b = d + (i >> 2) * 64;
		for (int y = 0; y < 4; ++y) {
			const int t = (y * 4 + (i & 3)) * 2;
			b[t] = gxDs3d6To8Tex((u8)i); b[t + 1] = gxDs3d6To8Tex(rgb[0]);
			b[32 + t] = gxDs3d6To8Tex(rgb[1]); b[32 + t + 1] = gxDs3d6To8Tex(rgb[2]);
		}
	}
	DCFlushRange(s_toonLutBuf, 64 * 4 * 4);
	s_texDirty = true;
	s_toonLutValid = true;
	return true;
}

// The LUT stage as TEV stage `stage`, its texcoord (GX_VA_TEX1) as texgen `texgens`.
// hl: textured highlight, CPREV + entry, with grey CPREV * LUT alpha + entry; else CPREV * entry.
static void gxDs3dToonTev(int stage, int texgens, bool hl, bool grey)
{
	const u8 tc = (u8)(GX_TEXCOORD0 + texgens), st = (u8)(GX_TEVSTAGE0 + stage);
	GX_SetNumTexGens(texgens + 1);
	GX_SetTexCoordGen(tc, GX_TG_MTX2x4, GX_TG_TEX1, GX_IDENTITY);
	GX_SetNumTevStages(stage + 1);
	GX_SetTevDirect(st);
	GX_SetTevOrder(st, tc, GX_TEXMAP7, GX_COLORNULL);
	if (grey)    GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_CPREV, GX_CC_TEXA, GX_CC_TEXC);
	else if (hl) GX_SetTevColorIn(st, GX_CC_TEXC, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
	else         GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_TEXC, GX_CC_CPREV, GX_CC_ZERO);
	GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
	GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
}

// ---------------------------------------------------------------------------------
// Decal shading (POLYGON_ATTR mode 1), GxFast only (Task decal).
//
// rasterize.cpp's Shader::shade case 1: per 6-bit channel out = (tex * a + vtx * (31 - a)) >> 5
// with a the texel's 5-bit alpha (decal_table), fragment alpha = polygon alpha; so a texel of
// alpha 0 still draws (the vertex colour), and the texel alpha never reaches the blend, the
// alpha test or the depth/ID rules. Untextured decal is plain material colour (mode 4), drawn
// as untextured modulate. GX: stage 0 = lerp(vertex, texel, texel alpha) with alpha = vertex
// alpha (gxDs3dBindPoly), the texel alpha 0/255 for the RGB5A3 formats and round(a*255/31)
// for A3I5/A5I3 (their own decal texture, kTexADecal); the vertex alpha is the polygon's
// (gxDs3dGxAlpha) even for A3I5/A5I3. Then one stage after the tag stages (the toon LUT's
// slot, toonKey 3, never both) scales by K2 = kDecalScale / 256: the CPU's >> 5 is a 31/32
// of the a/31 lerp. 243, not 248, because TEV rounds each stage (+128) where the CPU floors;
// modelled exhaustively over t, v, a with Dolphin's TEV lerp (results/decal/model.py): 4.3%
// of 5-bit outputs 1 LSB off (none more), against 20% for GxFast modulate. Inexact (TEV
// rounding is HW's), so GxAccurate keeps the `polymode` bail.
static const u8 kDecalScale = 243;

static void gxDs3dDecalTev(int stage, int texgens)
{
	const u8 st = (u8)(GX_TEVSTAGE0 + stage);
	const GXColor k2 = { kDecalScale, kDecalScale, kDecalScale, 0 };
	GX_SetNumTexGens(texgens);
	GX_SetNumTevStages(stage + 1);
	GX_SetTevDirect(st);
	GX_SetTevOrder(st, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevKColor(GX_KCOLOR2, k2);
	GX_SetTevKColorSel(st, GX_TEV_KCSEL_K2);
	GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_CPREV, GX_CC_KONST, GX_CC_ZERO);
	GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
	GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
}

// ---------------------------------------------------------------------------------
// Vertex colours with perspective, GxFast only.
//
// GX interpolates texture coordinates with perspective, but vertex colours linearly on the screen (a real
// Wii and Dolphin's Software Renderer; its OpenGL does both with perspective). The DS does both with
// perspective: in a shaded polygon that comes close to the camera or goes behind it (SM64DS's ground) a real Wii was
// up to 25 % too bright. Polygons where that is more than two of the DS's 63 colour steps (gfx3d_shadeRatio:
// gfx3d.cpp ge_laneShade for the lane's runs, gxDs3dShadeBent for stored polygons) send the colour as two texture
// coordinates, (red, green) and (blue, -), 0-255 (GX_VA_TEX1 and 2; GX_VA_TEX0 always too, GX counts the
// coordinates of a vertex from 0), and white as the vertex colour. Two stages after the
// others look them up in one texture of linear ramps and multiply: C0 = CPREV * (r, g, 0), then
// CPREV * (0, 0, b) + C0. Same positions and matrices, so the same pixels and depths as any other pass.
// Decal (stage 0 = vertex + (texel - vertex) * a) sends black, which leaves texel * a, and adds
// colour * (1 - a), with a from the texture once more. gxOldDraws() & kGxOldShade: vertex colours always.
static const int kShadeW = 64, kShadeH = 16;   // texel x, y = 17 x, 17 y, 0; from x = 32 on 0, 0, 17 (x - 32); bilinear

static GXTexObj *gxDs3dShadeTex()
{
	static u8 px[kShadeW * kShadeH * 4] __attribute__((aligned(32)));
	static GXTexObj obj;
	static bool made = false;
	if (!made) {
		made = true;
		for (int y = 0; y < kShadeH; ++y)
			for (int x = 0; x < kShadeW; ++x) {
				u8 *const b = px + ((y >> 2) * (kShadeW >> 2) + (x >> 2)) * 64 + ((y & 3) * 4 + (x & 3)) * 2;   // (RGBA8 tiles: gxDs3dToonLutEnsure)
				const int k = x < 24 ? x : x < 32 ? 0 : x - 32;   // (a texel more at each end, for the filter)
				const u8 v = (u8)(k > 15 ? 255 : 17 * k);
				b[0] = 255; b[1] = x < 24 ? v : 0;
				b[32] = x < 24 ? (u8)(17 * y) : 0; b[33] = x < 24 ? 0 : v;
			}
		DCFlushRange(px, sizeof(px));
		GX_InitTexObj(&obj, px, kShadeW, kShadeH, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&obj, GX_LINEAR, GX_LINEAR);
	}
	return &obj;
}

// The shade's stages from `stage` on, its two coordinates as texgens `texgens` and the next: 2 stages, decal 3.
static void gxDs3dShadeTev(int stage, int texgens, bool decal)
{
	Mtx m;
	memset(m, 0, sizeof(m));
	m[0][0] = 1.0f / (17 * kShadeW); m[0][3] = 0.5f / kShadeW;
	m[1][1] = 1.0f / (17 * kShadeH); m[1][3] = 0.5f / kShadeH;
	GX_LoadTexMtxImm(m, GX_TEXMTX2, GX_MTX2x4);
	m[0][3] = 32.5f / kShadeW; m[1][1] = 0; m[1][3] = 0.5f;
	GX_LoadTexMtxImm(m, GX_TEXMTX3, GX_MTX2x4);
	GX_LoadTexObj(gxDs3dShadeTex(), GX_TEXMAP3);
	GX_SetNumTexGens(texgens + 2);
	GX_SetNumTevStages(stage + (decal ? 3 : 2));
	if (decal) {   // A0 = the texel's alpha
		const u8 st = (u8)(GX_TEVSTAGE0 + stage++);
		GX_SetTevDirect(st);
		GX_SetTevOrder(st, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
		GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
	}
	for (int k = 0; k < 2; ++k) {
		const u8 st = (u8)(GX_TEVSTAGE0 + stage + k), tc = (u8)(GX_TEXCOORD0 + texgens + k);
		GX_SetTexCoordGen(tc, GX_TG_MTX2x4, k ? GX_TG_TEX2 : GX_TG_TEX1, k ? GX_TEXMTX3 : GX_TEXMTX2);
		GX_SetTevDirect(st);
		GX_SetTevOrder(st, tc, GX_TEXMAP3, GX_COLORNULL);
		if (decal) GX_SetTevColorIn(st, GX_CC_TEXC, GX_CC_ZERO, GX_CC_A0, GX_CC_CPREV);
		else       GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_CPREV, GX_CC_TEXC, k ? GX_CC_C0 : GX_CC_ZERO);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, decal || k ? GX_TEVPREV : GX_TEVREG0);
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
}

// The stages after the tag stages (toonKey).
enum { kPostNone = 0, kPostToon, kPostHighlightOld, kPostDecal, kPostShade, kPostDecalShade, kPostHighlight };
static inline void gxDs3dPostTev(int stage, int texgens, int key)
{
	if (key == kPostShade || key == kPostDecalShade) gxDs3dShadeTev(stage, texgens, key == kPostDecalShade);
	if (key == kPostDecalShade) gxDs3dDecalTev(stage + 3, texgens + 2);
	else if (key == kPostDecal) gxDs3dDecalTev(stage, texgens);
	else if (key != kPostShade) gxDs3dToonTev(stage, texgens, key != kPostToon, key == kPostHighlight);
}

// Whether a stored polygon's colours need them: v its n vertices, clipped (fcolor) or not.
static bool gxDs3dShadeBent(const VERT *const *v, int n, bool clipped)
{
	float lo = v[0]->coord[3], hi = lo;
	for (int j = 1; j < n; ++j) { const float w = v[j]->coord[3]; if (w < lo) lo = w; else if (w > hi) hi = w; }
	if (lo > 0.0f && hi <= lo * kShadeAnyRatio) return false;
	float d = 0;
	for (int c = 0; c < 3; ++c) {
		float a = 1e30f, b = -1e30f;
		for (int j = 0; j < n; ++j) { const float x = clipped ? v[j]->fcolor[c] : (float)v[j]->color[c]; a = x < a ? x : a; b = x > b ? x : b; }
		d = b - a > d ? b - a : d;
	}
	return d > kShadeStep && (lo <= 0.0f || hi > lo * gfx3d_shadeRatio(d));
}

// ---------------------------------------------------------------------------------
// Clipped polygons ("Clipped polygons").
//
// rasterize.cpp draws GFX3D_Clipper's output, not the polygon: Sutherland-Hodgman against
// the six planes (strict |coord| > w test, gfx3d.cpp), new vertices linearly interpolated in
// clip space (coords, texcoords, fcolor), the clipped coordinate snapped to +-w. Both
// producers take that same N-gon (up to MAX_CLIPPED_VERTS) from the same clipper code, so
// the vertices and attributes are the CPU's by construction:
//  - GxAccurate draws a clipped polygon through the span replay (gxDs3dDrawSpansAccurate,
//    textured or not): the CPU's edge walker over the CPU's N-gon. Flat colour only.
//  - GxFast draws it as a GX_TRIANGLEFAN in clip space: identity position matrix, position
//    (X, Y, -W) under the polygon's own canonical projection (gxDs3dFastXformBuild; a
//    clipped vertex still has Z = alpha*W + beta, so the depth row stays valid), or
//    (X, Y, Z)/W for an orthographic P. Unclipped polygons keep the hardware transform.
// Vertices behind the camera (w <= 0) are always outside (near plane), so they no longer
// bail. Only polygons with a vertex outside are clipped; others keep their own vertex
// order (the clipper would rotate it by one, which the existing paths never did).
// ---------------------------------------------------------------------------------
static GFX3D_Clipper s_clipper;
static GFX3D_Clipper::TClippedPoly s_clipOut;

static inline bool gxDs3dVertOutside(const VERT &v)
{
	// x < -w || x > w  ==  fabsf(x) > w for every input, w < 0 / NaN / inf included (one compare
	// and one branch per axis instead of two).
	const float w = v.coord[3];
	return fabsf(v.coord[0]) > w || fabsf(v.coord[1]) > w || fabsf(v.coord[2]) > w;
}

// Task recordcost: the clipper's result for a polygon it clips away entirely, without
// running it (on SM64DS ~1600 of the ~1700 clipped polygons a frame). The clipper runs its
// planes in the order x<-w, x>w, y<-w, y>w, z<-w, z>w (gfx3d.cpp's Stage1..6, same out
// tests as below). Up to the first plane any vertex is outside of, every stage passes the
// vertices through unchanged, so if ALL of them are outside that plane it emits nothing
// and the result is 0 vertices. A later plane is not used: an earlier stage's interpolated
// vertices could round back inside it.
static inline bool gxDs3dClipTrivialReject(const VERT *const *v, int n)
{
	for (int k = 0; k < 6; ++k) {
		const int c = k >> 1;
		int outs = 0;
		for (int j = 0; j < n; ++j) {
			const float w = v[j]->coord[3], x = v[j]->coord[c];
			outs += (k & 1) ? x > w : x < -w;
		}
		if (outs) return outs == n;
	}
	return false;
}

// GFX3D_Clipper::clipPoly() for GxFast, same output vertices in the same order, bit for bit,
// when CommonSettings.GFX3D_HighResolutionInterpolateColor is on (the default; gxDs3dPolyVerts
// falls back to the real clipper otherwise). Sutherland-Hodgman against x<-w, x>w, y<-w, y>w,
// z<-w, z>w in that order, each plane emitting for the segments (v0,v1), (v1,v2) .. (vn-1,v0):
// both in -> v1; leaving -> clipPoint(v0, v1); entering -> clipPoint(v1, v0) then v1
// (gfx3d.cpp ClipperPlane). What it saves over the real one (Task recordcost, ~half of g3rec):
// the in/out tests once per vertex instead of twice, no 52-byte VERT copies between the six
// stages (they pass pointers; only interpolated vertices are built), and a plane none of the
// vertices is outside of costs a rotation of the pointer list (the real stage re-emits every
// vertex, starting from v1, i.e. rotated left by one) instead of a full pass.
struct GxDs3dClipV { float c[4], t[2], f[3]; const VERT *src; };   // clip coords, texcoord, fcolor; src: the vertex-list entry, NULL if interpolated
static const int kClipCap = 24;   // a convex polygon of <= 4 vertices never exceeds MAX_CLIPPED_VERTS (10)

template<int coord, int which>
static inline int gxDs3dClipStage(const GxDs3dClipV *const *in, int n, const GxDs3dClipV **out, GxDs3dClipV *pool, int &np)
{
	bool o[kClipCap];
	bool any = false;
	for (int i = 0; i < n; ++i) {
		o[i] = which == -1 ? in[i]->c[coord] < -in[i]->c[3] : in[i]->c[coord] > in[i]->c[3];
		any |= o[i];
	}
	if (!any) {   // pass-through, rotated left by one (see above)
		for (int i = 0; i + 1 < n; ++i) out[i] = in[i + 1];
		if (n) out[n - 1] = in[0];
		return n;
	}
	int m = 0;
	for (int k = 1; k <= n; ++k) {
		const int i0 = k - 1, i1 = k == n ? 0 : k;
		if (o[i0] && o[i1]) continue;
		if (!o[i0] && !o[i1]) { if (m < kClipCap) out[m++] = in[i1]; continue; }
		// clipPoint(inside, outside): the interpolated vertex on the plane
		const GxDs3dClipV *ins = o[i0] ? in[i1] : in[i0], *outs = o[i0] ? in[i0] : in[i1];
		if (np >= kClipCap * 2 || m + 2 > kClipCap) continue;   // unreachable for a polygon of <= 4 vertices
		float wi = ins->c[3], wo = outs->c[3];
		if (which == -1) { wo = -wo; wi = -wi; }
		const float ci = ins->c[coord], co = outs->c[coord];
		const float t = (ci - wi) / ((wo - wi) - (co - ci));
		GxDs3dClipV &r = pool[np++];
		for (int j = 0; j < 4; ++j) r.c[j] = ins->c[j] + (float)(outs->c[j] - ins->c[j]) * t;
		r.t[0] = ins->t[0] + (float)(outs->t[0] - ins->t[0]) * t;
		r.t[1] = ins->t[1] + (float)(outs->t[1] - ins->t[1]) * t;
		for (int j = 0; j < 3; ++j) r.f[j] = ins->f[j] + (float)(outs->f[j] - ins->f[j]) * t;
		r.c[coord] = which == -1 ? -r.c[3] : r.c[3];   // keep the point on the plane
		r.src = NULL;
		if (o[i0]) { out[m++] = &r; out[m++] = in[i1]; }   // entering: the point, then v1
		else out[m++] = &r;                                // leaving
	}
	return m;
}

// in: the polygon's own vertices (n <= 4, from the vertex list). Fills s_clipOut.clipVerts;
// returns the clipped vertex count, 0 if it has fewer than 3.
static int gxDs3dClipFast(const VERT *const *in, int n)
{
	GxDs3dClipV base[4], pool[kClipCap * 2];
	const GxDs3dClipV *a[kClipCap], *b[kClipCap];
	int np = 0;
	for (int j = 0; j < n; ++j) {
		const VERT &v = *in[j];
		GxDs3dClipV &d = base[j];
		d.c[0] = v.coord[0]; d.c[1] = v.coord[1]; d.c[2] = v.coord[2]; d.c[3] = v.coord[3];
		d.t[0] = v.texcoord[0]; d.t[1] = v.texcoord[1];
		d.f[0] = v.color[0]; d.f[1] = v.color[1]; d.f[2] = v.color[2];   // color_to_float()
		d.src = &v;
		a[j] = &d;
	}
	int m = n;
	m = gxDs3dClipStage<0, -1>(a, m, b, pool, np);
	m = gxDs3dClipStage<0,  1>(b, m, a, pool, np);
	m = gxDs3dClipStage<1, -1>(a, m, b, pool, np);
	m = gxDs3dClipStage<1,  1>(b, m, a, pool, np);
	m = gxDs3dClipStage<2, -1>(a, m, b, pool, np);
	m = gxDs3dClipStage<2,  1>(b, m, a, pool, np);
	if (m < 3) return 0;
	if (m > MAX_CLIPPED_VERTS) m = MAX_CLIPPED_VERTS;
	for (int j = 0; j < m; ++j) {
		const GxDs3dClipV &s = *a[j];
		VERT &d = s_clipOut.clipVerts[j];
		if (s.src) { d = *s.src; d.color_to_float(); }
		else {
			d.coord[0] = s.c[0]; d.coord[1] = s.c[1]; d.coord[2] = s.c[2]; d.coord[3] = s.c[3];
			d.texcoord[0] = s.t[0]; d.texcoord[1] = s.t[1];
			d.fcolor[0] = s.f[0]; d.fcolor[1] = s.f[1]; d.fcolor[2] = s.f[2];   // color: the real clipper leaves it unset too
		}
	}
	s_clipOut.type = m;
	return m;
}

// The polygon as rasterize.cpp draws it, in clip space, as pointers into out[MAX_CLIPPED_VERTS]:
// its own vertices, read in place from the vertex list, when none is outside, else the
// clipper's N-gon (s_clipOut, valid until the next call). Returns the vertex count (< 3:
// clipped away, draws nothing). fcolor is only valid for clipped polygons (the clipper's
// interpolated colour); unclipped consumers read color, which fcolor would equal.
static int gxDs3dPolyVerts(POLY &p, const VERT **out, bool &clipped)
{
	const int n = p.type;
	clipped = false;
	for (int j = 0; j < n; ++j) {
		out[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
		clipped |= gxDs3dVertOutside(*out[j]);
	}
	if (!clipped) return n;
#ifndef DSA_GXGEOM_NOTRIVREJECT
	if (gxDs3dClipTrivialReject(out, n)) return 0;
#endif
#ifndef DSA_GXGEOM_MUTATE_CLIPUV
	if (CommonSettings.GFX3D_HighResolutionInterpolateColor) {
		const int m = gxDs3dClipFast(out, n);
		for (int j = 0; j < m; ++j) out[j] = &s_clipOut.clipVerts[j];
		return m;
	}
#endif
	VERT in[4];
	VERT *pin[4];
	for (int j = 0; j < n; ++j) {
		in[j] = *out[j];
		in[j].color_to_float();   // rasterize.cpp does this to every vertex before clipping
		pin[j] = &in[j];
	}
	if (n == 3) pin[3] = NULL;
	s_clipper.clippedPolys = &s_clipOut;
	s_clipper.clippedPolyCounter = 0;
	s_clipper.clipPoly(&p, pin);
	if (s_clipper.clippedPolyCounter == 0) return 0;
	const int m = s_clipOut.type;
	for (int j = 0; j < m; ++j) {
#ifdef DSA_GXGEOM_MUTATE_CLIPUV
		// mutation: a clipper-made vertex's texcoord one texel off, must fail a3_c38/39
		bool orig = false;
		for (int k = 0; k < n; ++k) orig |= memcmp(in[k].coord, s_clipOut.clipVerts[j].coord, sizeof(in[k].coord)) == 0;
		if (!orig) { s_clipOut.clipVerts[j].texcoord[0] += 1.0f; s_clipOut.clipVerts[j].texcoord[1] += 1.0f; }
#endif
		out[j] = &s_clipOut.clipVerts[j];
	}
	return m;
}

// fmaxf(0, fminf(hi, v)) without the libm calls (Task tagcost: they were most of
// gxDs3dTransShapeBuild's cost). Same value for every input, NaN and +-inf included
// (NaN -> hi); only the sign of a zero result may differ, which no consumer can see.
static inline float gxDs3dClampF(float v, float hi)
{
	v = v < hi ? v : hi;
	return v > 0.0f ? v : 0.0f;
}

// rasterize.cpp's homogeneous divide + viewport + Y flip + screen clamp for x, y.
static inline void gxDs3dScreenXY(const VERT &v, const VIEWPORT &vp, float &x, float &y)
{
	x = (v.coord[0] + v.coord[3]) / (2.0f * v.coord[3]) * (float)vp.width + (float)vp.x;
	y = 192.0f - ((v.coord[1] + v.coord[3]) / (2.0f * v.coord[3]) * (float)vp.height + (float)vp.y);
	x = gxDs3dClampF(x, 256.0f);
	y = gxDs3dClampF(y, 192.0f);
}

// fcolor (0-63, fractional at clipper-made vertices) to 8 bits, = gxDs3d6To8Tex on integers.
static inline u8 gxDs3dF6To8(float f)
{
	f = gxDs3dClampF(f, 63.0f);   // = fmaxf(0, fminf(63, f)) without the two libm calls per component (see gxDs3dClampF)
	const int lo = (int)f;
	const float a = gxDs3d6To8Tex((u8)lo), b = gxDs3d6To8Tex((u8)(lo < 63 ? lo + 1 : 63));
	return (u8)(a + (f - (float)lo) * (b - a) + 0.5f);
}

// Reason codes for gxDs3dFrameGate (first failing gate); names for DEBUGWHY/TEXSTATS.
enum {
	kGateOk = 0, kGateNoList, kGateEmpty, kGateWbuffer, kGateClearImage, kGateEdge, kGateFog,
	kGateTranslucent, kGatePolyMode, kGateTexNotReady, kGateTexColor, kGateType, kGateW, kGateClipColor,
	kGateFastProj, kGateDepthEqual, kGateTransClear, kGateTransBlend, kGateTransId, kGateQuadColor, kGatePolyMtx, kGateToon, kGateShadow,
	kGateLane, kGateCount
};
static const char *const kGateNames[kGateCount] = {
	"OK", "nolist", "empty", "wbuffer", "clearimage", "edge", "fog", "translucent", "polymode",
	"texnotready", "texcolor", "type", "w<=0", "clipcolor", "fastproj", "depthequal", "transclear",
	"transblend", "transid", "quadcolor", "polymtx", "toon", "shadow", "lane"
};

// Set by the last gxDs3dFrameGate: the frame has translucent polygons that will be drawn.
static bool s_gateHasTrans = false;
// Task trans-blendclear (see the translucent section): what the translucent polygons do to the
// 3D alpha. kTransPlain: blending over a clear of alpha 31 (every pixel ends at 31);
// kTransBlendOff: blending off (DISP3DCNT bit 3), each fragment replaces colour and alpha;
// kTransDstAlpha: blending over a clear of alpha < 31 (alpha max per fragment), with
// s_transPrefill when some pixel starts at alpha 0 (clear alpha 0, or a clear image with holes).
enum { kTransPlain = 0, kTransBlendOff, kTransDstAlpha };
static int s_transMode = kTransPlain;
static bool s_transPrefill = false;
// Task gxfast-fog: the frame is fogged (GxFast pass) / has opaque polygons with fog off.
static bool s_gateFog = false, s_gateFogRedraw = false;
static bool s_gateFogOpq = false;   // some opaque polygon has fog on
static bool s_gateFogTr = false;    // s_gateFogRedraw for a translucent polygon's sake
// Task fog-edge (gxDs3dFrameGate's fog block): the fog pass runs / blends colour (not
// alpha-only) / writes per-pixel alpha (fog alpha != 31), and which pixels it fogs:
// kFogMaskGeom those the geometry wrote (GX_GREATER against the clear depth), kFogMaskAll
// every pixel (a fogged uniform rear plane of alpha 31), kFogMaskCi those the geometry wrote
// over a clear image (its per-pixel depths as the reference).
enum { kFogMaskGeom = 0, kFogMaskAll, kFogMaskCi };
static bool s_gateFogPass = false, s_gateFogColor = false, s_gateFogAlpha = false;
static int s_fogMask = kFogMaskGeom;
// A fogged uniform rear plane of alpha < 31: its fragment fogged on the CPU (exact), as
// rasterize.cpp's fragment (a, b, g, r); see gxDs3dClearFrag.
static bool s_clearFragFog = false;
static u8 s_clearFrag[4];
// The same rear plane under translucent polygons (kTransDstAlpha): the fog pass fogs the cleared
// pixels too, and every pixel's alpha.
static bool s_fogClear = false;
static void gxDs3dFogEnsureTable();
static u32 s_fogTableGen = 0;          // bumped by every fog table rebuild (gxDs3dFogEnsureTable)
static inline u32 gxDs3dFogAt(u32 depth24);
// Task gxfast-toon: the frame has mode-2 polygons (GxFast draws them through the toon LUT).
static bool s_gateToon = false;
// Task ge-lane (gxDs3dLaneGate): W-buffer frame, the lane projection's near / far plane (as w;
// 0 without one); the lane runs' polygon IDs (drawn before any other polygon).
static float s_lnNear = 0, s_lnFar = 0;
static bool s_lnPlanes = false;   // the lane's projections have several near / far pairs: [s_lnNear, s_lnFar] holds them all (gxDs3dLanePlanes)
static u64 s_lnIds = 0;
static u64 s_opIdFog, s_opIdUnf;   // polygon IDs of the opaque polygons (lane runs too) with and without fog (GxFast)

// Task 3d-percost: what the GxFast gate found per polylist index, so gxDs3dFastPoly and the record
// loops skip a polygon that draws nothing without loading its POLY or VERT lines again (on Phantom
// Hourglass ~85% of the list is clipped away entirely, and the fog redraw visits every opaque
// polygon a second time). The verdict is a pure function of the polygon and its vertices (the
// same in every pass): kVisCull = clipped away (gxDs3dClipTrivialReject) or culled by its facing
// (gxDs3dFacingVisible on the unclipped outline), kVisDraw = unclipped and drawn, 0 = unknown
// (clipped but not trivially rejected, or polygon alpha 0: those keep the full path). kVisSpecial:
// translucent or shadow (the main loop never skips those); kVisFogRedraw: the fog redraw draws it
// (opaque, POLYGON_ATTR bit 15 clear, not a shadow). Valid for the list the gate passed on
// (s_visKey); -DDSA_GXGEOM_NOVISCACHE: not built (every pass recomputes, as before).
enum { kVisCull = 1, kVisDraw = 2, kVisSpecial = 4, kVisFogRedraw = 8 };
#ifdef DSA_GXGEOM_VISCHECK
// check build: every cached answer recomputed the old way; "gxds3dchk" every 64 gates
static u32 s_chkGates, s_chkPolys, s_chkCode, s_chkCodeBad, s_chkVis, s_chkVisBad;
static u32 s_chkFace, s_chkFaceBad, s_chkTex, s_chkTexBad;   // Task rec-prep-opt: POLY::face, the line-191 texture check
static u32 s_chkLane, s_chkLaneBad;   // Task polyrec: GeLaneKey / POLYLIST::mtxKey against the run and its matrices
#endif
#ifndef DSA_GXGEOM_NOVISCACHE
static u8 s_polyVis[POLYLIST_SIZE];
static struct { const void *list; int count; u32 seq; bool valid; } s_visKey;
#endif

// Task gx3d-prefetch: the per-polygon walks read POLY / VERT / POLYMTX entries the CPU geometry
// engine wrote during the frame, cold in the L1 (real Wii: load-miss stalls are 49-62% of g3prep's
// cycles, 39-43% of g3rec's). A walk touches (dcbt) the POLY entry 2*DSA_GX3D_PFDIST polygons ahead
// and, DSA_GX3D_PFDIST ahead (that POLY line has arrived by then), the vertices / matrix entry it
// names. dcbt never faults and changes no data, so the output is the same. 0: off.
#ifndef DSA_GX3D_PFDIST
#define DSA_GX3D_PFDIST 4
#endif
static const int kPfDist = DSA_GX3D_PFDIST;
enum { kPfPoly = 0, kPfVerts = 1, kPfMtx = 2 };
// every 32-byte line of [p, p + bytes): touches at most 32 bytes apart, from its first byte to its
// last (bytes is a constant, so it unrolls to straight-line dcbt: no loop, no alignment test)
static inline void gxDs3dPfRange(const void *p, u32 bytes)
{
	const char *const c = (const char *)p;
	for (u32 o = 0; o + 32 < bytes; o += 32) __builtin_prefetch(c + o);
	__builtin_prefetch(c + bytes - 1);
}
static const float *s_pfMtx;   // the POLYMTX entry last touched (runs of polygons share one)
static inline void gxDs3dPfData(const POLY &p, int what)
{
	if (what & kPfVerts)
		for (int j = 0; j < p.type; ++j) gxDs3dPfRange(&gfx3d.vertlist->list[p.vertIndexes[j]], sizeof(VERT));
	if ((what & kPfMtx) && p.projMatrix != s_pfMtx) {
		s_pfMtx = p.projMatrix;   // proj is the entry's first member, mv follows it
		gxDs3dPfRange(p.projMatrix, sizeof(POLYMTX));
	}
}
// Step n of a walk over gfx3d.indexlist[.. end). vis (the gate's s_polyVis, or NULL): polygons
// the walk skips without a load are left out, those the main loop skips (kVisCull and not
// kVisSpecial) and, with need, those without all of need's bits.
static inline void gxDs3dPfIdx(int n, int end, int what, const u8 *vis = NULL, u8 need = 0)
{
#if DSA_GX3D_PFDIST > 0
	if (n + 2 * kPfDist < end) {
		const int k = gfx3d.indexlist[n + 2 * kPfDist];
		if (!vis || ((vis[k] & (kVisCull | kVisSpecial)) != kVisCull && (vis[k] & need) == need))
			gxDs3dPfRange(&gfx3d.polylist->list[k], sizeof(POLY));
	}
	if (what && n + kPfDist < end) {
		const int k = gfx3d.indexlist[n + kPfDist];
		if (!vis || ((vis[k] & (kVisCull | kVisSpecial)) != kVisCull && (vis[k] & need) == need))
			gxDs3dPfData(gfx3d.polylist->list[k], what);
	}
#endif
}

// A polygon's screen outline for the polygon-ID check and GxFast culling: rasterize.cpp's
// divide + viewport + clamp (gxDs3dScreenXY) of the vertices it draws (gxDs3dPolyVerts) and
// 28.4 truncation (as gxDs3dDrawSpansAccurate), in 1/16 px units. False if it draws nothing:
// clipped away, or culled by its facing (rasterize.cpp's backface test on the clipped
// outline and PolyAttr::isVisible, as gxDs3dPolyVisible).
struct GxDs3dTransShape { float x[MAX_CLIPPED_VERTS], y[MAX_CLIPPED_VERTS], x0, y0, x1, y1; int n; u8 id; };
static bool gxDs3dTransShapeBuild(const POLY &p, const VERT *const *cv, int n, GxDs3dTransShape &sh)
{
	if (n < 3) return false;
	// A shadow draw polygon shows its front faces whatever bits 6-7 say (PolyAttr::isVisible).
	const int cull = gxDs3dShadowDraw(p) ? 2 : (p.polyAttr >> 6) & 3;
	if (cull == 0) return false;   // neither face is drawn
	VIEWPORT vp;
	vp.decode(p.viewport);
	float fx[MAX_CLIPPED_VERTS], fy[MAX_CLIPPED_VERTS];
	bool atEye = false;   // a vertex with w <= 0 (Task gate-remaining): GxFast draws nothing for it, see gxDs3dFrameGate
	for (int j = 0; j < n; ++j) { gxDs3dScreenXY(*cv[j], vp, fx[j], fy[j]); atEye |= cv[j]->coord[3] <= 0.0f; }
	if (atEye) return false;
	float facing = (fy[0] + fy[n - 1]) * (fx[0] - fx[n - 1]);
	for (int j = 0; j < n - 1; ++j) facing += (fy[j + 1] + fy[j]) * (fx[j + 1] - fx[j]);
	const bool back = facing < 0;
	if ((cull == 1 && !back) || (cull == 2 && back)) return false;
	sh.n = n;
	sh.id = (u8)((p.polyAttr >> 24) & 0x3F);
	sh.x0 = sh.y0 = 1e30f; sh.x1 = sh.y1 = -1e30f;
	for (int j = 0; j < n; ++j) {
		// floorf of a value in [0, 4096] (gxDs3dScreenXY's clamp): a truncating convert.
		sh.x[j] = (float)(int)(16.0f * fx[j]);
		sh.y[j] = (float)(int)(16.0f * fy[j]);
		sh.x0 = sh.x[j] < sh.x0 ? sh.x[j] : sh.x0; sh.x1 = sh.x[j] > sh.x1 ? sh.x[j] : sh.x1;
		sh.y0 = sh.y[j] < sh.y0 ? sh.y[j] : sh.y0; sh.y1 = sh.y[j] > sh.y1 ? sh.y[j] : sh.y1;
	}
	return true;
}

// GxFast's per-polygon "is any face of it drawn" test, same answer as gxDs3dTransShapeBuild()'s
// return value but without its outline (which gxDs3dFastPoly needs only for the shadow boxes).
// TransShapeBuild does four float divides per vertex ((x+w)/(2w), (y+w)/(2w), each once per
// axis) and the divide is unpipelined (~17 cycles on Broadway). Here the facing sign is taken
// from one divide per vertex (r = 0.5/w, then multiplies): those coordinates differ from the
// exact ones by a few 1e-5 px (all within [0,256] x [0,192]), so facing moves by < 1 px^2
// (2 x area, four terms at most), and when |facing| > 4 its sign is certain and equal to the
// exact one; anything closer to zero (and any NaN/inf/w <= 0) falls back to the exact build.
static bool gxDs3dFacingVisible(const POLY &p, const VERT *const *cv, int n)
{
	if (n < 3) return false;
	const int cull = gxDs3dShadowDraw(p) ? 2 : (p.polyAttr >> 6) & 3;
	if (cull == 0) return false;
	if (cull == 3) return true;   // both faces: TransShapeBuild's facing test can't reject
	VIEWPORT vp;
	vp.decode(p.viewport);
	const float vw = (float)vp.width, vh = (float)vp.height, vx = (float)vp.x, vy = (float)vp.y;
	float fx[MAX_CLIPPED_VERTS], fy[MAX_CLIPPED_VERTS];
	bool ok = true;
	for (int j = 0; j < n; ++j) {
		const float w = cv[j]->coord[3];
		ok &= w > 0.0f;
		const float r = 0.5f / w;
		fx[j] = gxDs3dClampF((cv[j]->coord[0] + w) * r * vw + vx, 256.0f);
		fy[j] = gxDs3dClampF(192.0f - ((cv[j]->coord[1] + w) * r * vh + vy), 192.0f);
	}
	float facing = (fy[0] + fy[n - 1]) * (fx[0] - fx[n - 1]);
	for (int j = 0; j < n - 1; ++j) facing += (fy[j + 1] + fy[j]) * (fx[j + 1] - fx[j]);
	if (ok && (facing > 4.0f || facing < -4.0f)) {
		const bool back = facing < 0;
		return !((cull == 1 && !back) || (cull == 2 && back));
	}
	GxDs3dTransShape sh;
	return gxDs3dTransShapeBuild(p, cv, n, sh);
}

// Task rec-prep-opt: gxDs3dFacingVisible's verdict from POLY::face (known: the geometry engine
// found |2 x area| > 4 px^2 on the same outline, so the sign is the exact one).
static inline bool gxDs3dFaceVisible(const POLY &p)
{
	const int cull = gxDs3dShadowDraw(p) ? 2 : (p.polyAttr >> 6) & 3;
	const bool back = p.face & 1;
	return cull == 3 || (cull != 0 && !((cull == 1 && !back) || (cull == 2 && back)));
}

// Separating-axis test on two convex outlines: true if some edge normal of either separates
// them, touching counts as separate. Rasterize.cpp's fill convention gives a pixel on a
// shared edge to one side only, so interior-disjoint outlines share no pixel.
static bool gxDs3dTransShapesDisjoint(const GxDs3dTransShape &a, const GxDs3dTransShape &b)
{
	if (a.x1 <= b.x0 || b.x1 <= a.x0 || a.y1 <= b.y0 || b.y1 <= a.y0) return true;
#ifdef DSA_GXGEOM_TAGPROF
	++s_tpSat;
#endif
	for (int pass = 0; pass < 2; ++pass) {
		const GxDs3dTransShape &e = pass ? b : a;
		for (int j = 0; j < e.n; ++j) {
#ifdef DSA_GXGEOM_MUTATE_SATSEL
			const int k = (j + 1) % e.n;
			const double nx = e.y[k] - e.y[j], ny = e.x[j] - e.x[k];
			double amin = 1e300, amax = -1e300, bmin = 1e300, bmax = -1e300;
			for (int m = 0; m < a.n; ++m) { const double d = nx * a.x[m] + ny * a.y[m]; amin = fmin(amin, d); amax = fmax(amax, d); }
			for (int m = 0; m < b.n; ++m) { const double d = nx * b.x[m] + ny * b.y[m]; bmin = fmin(bmin, d); bmax = fmax(bmax, d); }
#else
			// Task rec-prep-opt: compare-selects instead of the fmin/fmax libm calls (4 per point)
			// and no integer divide. Same answer: a NaN d leaves the bound as it is in both forms
			// (the bounds start finite and never become NaN), and only the sign of a zero bound
			// may differ, which the <= tests below can't see.
			const int k = j + 1 == e.n ? 0 : j + 1;
			const double nx = e.y[k] - e.y[j], ny = e.x[j] - e.x[k];
			double amin = 1e300, amax = -1e300, bmin = 1e300, bmax = -1e300;
			for (int m = 0; m < a.n; ++m) { const double d = nx * a.x[m] + ny * a.y[m]; amin = d < amin ? d : amin; amax = d > amax ? d : amax; }
			for (int m = 0; m < b.n; ++m) { const double d = nx * b.x[m] + ny * b.y[m]; bmin = d < bmin ? d : bmin; bmax = d > bmax ? d : bmax; }
#endif
			if (amax <= bmin || bmax <= amin) return true;
		}
	}
	return false;
}

// Does this translucent polygon draw anything (see gxDs3dRenderFast)? Alpha-0 polygons
// never do; a uniform-alpha one (not A3I5/A5I3, or a decal) is dropped whole by the alpha test.
static bool gxDs3dTransDraws(const POLY &p)
{
	const int a = gxDs3dPolyAlpha(p);
	if (a == 0) return false;
	return (gxDs3dTexFmtTrans(gxDs3dTexFormat(p)) && gxDs3dPolyMode(p) != 1) || a >= (int)s_atRef;
}

// Translucent polygon-ID rule: a translucent fragment (0 < a < 31) is dropped, with no
// colour or depth write, where the pixel's last translucent write had the same polygon ID;
// one that draws stamps its ID (rasterize.cpp; a == 31 fragments neither test nor stamp,
// opaque polygons only set the opaque ID). GX has no destination compare, so GxFast
// reproduces it per "run" (a maximal sequence of consecutive drawing translucent polygons
// in indexlist order with one ID) with a tag pass (see gxDs3dTagRunPrepass): per pixel the
// first polygon of the run whose fragment passes depth and alpha draws, the rest are dropped.
// That is exact for a run as long as nothing before it stamped the same ID on its pixels.
// When a polygon's outline overlaps one of the same ID in an EARLIER run (SM64DS: the
// layers of one particle effect, depth-sorted between other effects' layers), the run
// "carries" the ID state instead (Task gxfast-transid): its prepass also builds a mask of
// the pixels whose last translucent stamp was its own ID, and its draw drops those. A
// fragment that passes depth and alpha leaves the pixel stamped with its polygon's ID
// whether or not the ID rule then rejects it (it is only rejected when the stamp already
// is that ID), so the stamp before the run is the ID of the LAST polygon in [c0, n0)
// (c0 = the earliest overlapping same-ID polygon; nothing earlier stamped the run's ID on
// its pixels) whose fragment there passes depth and alpha. The prepass gets it by drawing
// those polygons in order, no blend, depth test LESS without update against the depth
// before the run, colour 1 for the run's ID and 0 for any other (a shadow draw with its
// group's stencil test, gxDs3dCarryShadowKeep). A range polygon that writes depth
// (POLYGON_ATTR bit 11; Diddy Kong Racing DS) left its own depth there: it is drawn with
// LEQUAL, so it stamps where it was the last to write; what it covered fails, and it stamped
// over that anyway. This returns -1 (bail) when such a polygon is a shadow draw, or when the
// range polygons the carried runs redraw exceed kCarryBudget. A later polygon of a tagged run that overlaps an alpha-31 polygon of it
// (A3I5/A5I3 a == 31 texels: opaque writes, whose depth writes change later run polygons'
// winners) starts a new "segment" of the run (Task tidwhy-a31; was bail `tidwhy` 6): a
// tagged run of its own that chains the ID state from the one before (`chain`, see the loop).
// Runs whose outlines are interior-disjoint (gxDs3dTransShapesDisjoint; mesh neighbours
// sharing an edge) and carry nothing need no tags. Else returns the number of drawing
// translucent polygons and fills s_tagRun/s_tagIdx. Clipped polygons use their clipped outline.
struct GxDs3dTagRun {
	int n0, n1;            // indexlist range
	int x0, y0, x1, y1;    // 1/16 px box (of a run's first segment: around the whole run)
	int count;
	int c0;                // carry: indexlist position the ID-stamp mask is drawn from, -1 none
	bool chain;            // a later segment of the run before it (Task tidwhy-a31)
};
static const int kCarryBudget = 4096;    // range polygons all carried runs of a frame may redraw
static const int kMaxTrans = 2048;       // the DS's own per-frame polygon limit
// Task rec-prep-opt: what the gate's per-polygon walk saw, for the plans after it. gfx3d.indexlist
// holds the opaque polygons first (gfx3d_doFlush's partition on isTranslucent()), so the walk's
// opaque count is the indexlist position of the first translucent one. -1: no completed walk.
static int s_gateNOpq = -1;
static u32 s_gateOpIds[2];               // polygon IDs of the opaque polygons (bits 0-31, 32-63)
static bool s_gateOpShadow = false;      // an opaque-list mode-3 polygon
static u16 s_tagRun[POLYLIST_SIZE];      // per polylist index: tagged run (1-based), 0 = plain draw
static u16 s_tagIdx[POLYLIST_SIZE];      // its 1-based position in that run (the tag it writes)
static GxDs3dTagRun s_tagRuns[kMaxTrans + 1];
static int s_tagRunCount = 0;
static bool s_tagCarryAny = false;       // some run carries (needs s_tagCarryBuf)
static int s_planSoft = 0;               // the plan's drawing polygons that are not solid (gxDs3dSolid)
static int s_lnLate = 0;                 // the frame's late lane runs (gxDs3dLateDraw)
static inline bool gxDs3dLaneLate(u32 texParam) { const u32 f = (texParam >> 26) & 7; return f == 1 || f == 6; }
static bool s_tagCarrySh = false;        // a carried range has shadow draws (gxDs3dCarryShadowKeep)
// Task shadow-gate: runs made only of overlapping shadow draws (no carried range) are not
// tagged; the shadow groups mark the pixels a draw shades in the carried counter instead
// (gxDs3dShadowPrepass), so a later group's draw there is rejected like the CPU's
// translucent-ID rule rejects it. s_shMarkRuns counts them, [s_shMarkN0[k], s_shMarkN1[k]] the
// first kShMarkMax (indexlist ranges, in order; Task shadow-cases: was the last one only).
static const int kShMarkMax = 256;
static int s_shMarkRuns = 0, s_shMarkN0[kShMarkMax], s_shMarkN1[kShMarkMax];
// Task mkds-shpre: a marked run may follow plain translucent polygons of its own ID that its draws
// overlap (Mario Kart DS: the karts' shadow sprites, then a thwomp's or the pendulum's shadow
// volume, all ID 63; was bail `shwhy` 11). The ID has been stamped there, so those polygons mark
// their pixels too, before the run's first group counts (gxDs3dShadowPrepass). s_shMarkPre: the
// indexlist position of the first of them (-1 none), s_shMarkBox their box (1/16 px).
static int s_shMarkPre[kShMarkMax];
static float s_shMarkBox[kShMarkMax][4];
// Task mkds-shchain: a run of shadow draws alone may also overlap earlier such runs of its ID, with other polygons
// between (Mario Kart DS's mission bosses: the boss's shadow volumes, all ID 3, among sprites of ID 63; was bail
// `shwhy` 11). Those runs are marked runs with it (gxDs3dShadowChain). s_shMarkChain: the ID + 1 of a run linked so,
// else 0; the draws of one chain are meant to see each other's marks. s_shChainBox: where they must (1/16 px).
static u8 s_shMarkChain[kShMarkMax];
static float s_shChainBox[4];
static inline void gxDs3dBoxNone(float *b) { b[0] = b[1] = 1e30f; b[2] = b[3] = -1e30f; }
static inline void gxDs3dBoxAdd(float *b, float x0, float y0, float x1, float y1)
{
	b[0] = x0 < b[0] ? x0 : b[0]; b[1] = y0 < b[1] ? y0 : b[1];
	b[2] = x1 > b[2] ? x1 : b[2]; b[3] = y1 > b[3] ? y1 : b[3];
}

// Task tagcost: what the plan found per translucent polygon it visited, so the pass's draws
// of it (the tag pass's and the real one) skip the clipper and gxDs3dTransShapeBuild. For
// a clipped polygon, a copy of the clipper's N-gon in s_planVerts. Valid for the list the
// plan ran on, which is the list the pass draws (gxDs3dGeomFrameSupported's guards), and
// read only for translucent polygons: a frame with any has run the plan over all of them.
struct GxDs3dPlanPoly { u32 vert; u8 n, state; u16 sh; };   // sh: 1-based s_planSh entry (on-screen shapes), 0 = none
enum { kPlanCulled = 1, kPlanInPlace, kPlanPooled };
static u16 s_planSlot[POLYLIST_SIZE];    // per polylist index: 1-based s_planPoly entry, 0 = none
static GxDs3dPlanPoly s_planPoly[kMaxTrans];
static int s_planPolyCount = 0;
static VERT *s_planVerts = nullptr;      // grow-only (~110 KB on SM64DS)
static GxDs3dTransShape s_planSh[kMaxTrans];   // the plan's on-screen shapes, in indexlist order
static u32 s_planVertCap = 0, s_planVertCount = 0;

static void gxDs3dPlanStore(int i, const VERT *const *cv, int nv, bool clipped, bool draws)
{
	s_planSlot[i] = 0;
	if (s_planPolyCount == kMaxTrans) return;
	GxDs3dPlanPoly &e = s_planPoly[s_planPolyCount];
	e.sh = 0;
	if (!draws) e.state = kPlanCulled;
	else if (!clipped) e.state = kPlanInPlace;
	else {
		if (s_planVertCount + (u32)nv > s_planVertCap) {
			const u32 cap = s_planVertCap ? 2 * s_planVertCap : 1024;
			VERT *v = (VERT *)realloc(s_planVerts, cap * sizeof(VERT));
			if (!v) return;   // not cached: the draws compute it
			s_planVerts = v;
			s_planVertCap = cap;
		}
		e.state = kPlanPooled;
		e.vert = s_planVertCount;
		e.n = (u8)nv;
		for (int j = 0; j < nv; ++j) s_planVerts[s_planVertCount++] = *cv[j];
	}
	s_planSlot[i] = (u16)++s_planPolyCount;
}

// Which gxDs3dTransIdPlan bail (TEXSTATS `tidwhy=`): 1 too many translucent polygons, 2 carry
// budget, carried range with 3 a depth-writing (bit 11) shadow draw (any polygon with -DDSA_GXGEOM_MUTATE_CARRYZW), 4 a shadow draw, 5 an
// alpha-31 polygon over an earlier one (only with -DDSA_GXGEOM_MUTATE_R5BAIL, Task transid-r5); 6 a run polygon over the run's
// alpha-31 one (only with -DDSA_GXGEOM_MUTATE_A31RUNBAIL, Task tidwhy-a31), 7 RGB565.
#if defined(DSA_GXGEOM_TEXSTATS) || defined(GX_FALLBACK_LOG)
static int s_tidWhy;
#define GXDS3D_TIDWHY(k) do { s_tidWhy = (k); return -1; } while (0)
#else
#define GXDS3D_TIDWHY(k) return -1
#endif

// A carried range polygon whose depth writes the mask draw cannot follow (see above).
static inline bool gxDs3dCarryBlocks(const POLY &p)
{
#ifdef DSA_GXGEOM_MUTATE_CARRYZW
	return (p.polyAttr >> 11) & 1;   // mutation: the pre-change rule, for A/B
#else
	return ((p.polyAttr >> 11) & 1) && gxDs3dPolyMode(p) == 3;
#endif
}

// May the polygons at indexlist positions n to before end mark their pixels (s_shMarkPre)? Only if
// every fragment of theirs stamps the translucent ID (no alpha 31). The marks are drawn later, against
// the depth the run's draws see: one that writes depth (bit 11; Mario Kart DS, the sand and splash
// sprites under a boss's volumes) is tested less-or-equal there, its own depth being where it was the
// last to write (only its own ID follows it, which writes none there). Not with depth-equal (bit 14)
// or with late lane runs.
static bool gxDs3dShadowPreOk(int n, int end)
{
	for (; n < end; ++n) {
		POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
		if (!p.isTranslucent() || !gxDs3dTransDraws(p) || gxDs3dShadowMask(p)) continue;
		if (gxDs3dPolyAlpha(p) == 31) return false;
#ifdef DSA_GXGEOM_MUTATE_SHPREZW
		if ((p.polyAttr >> 11) & 1) return false;   // mutation: the pre-change rule, for A/B
#else
		if (((p.polyAttr >> 11) & 1) && (((p.polyAttr >> 14) & 1) || s_lnLate)) return false;
#endif
	}
	return true;
}

static inline bool gxDs3dShadowBoxMeet(const float *a, const float *b)
{
	return a[2] >= b[0] && a[0] <= b[2] && a[3] >= b[1] && a[1] <= b[3];
}

// The marked run of the draws at indexlist positions n0..n1, inserted in position order if it is not one; -1 full.
static int gxDs3dShadowMarkAt(int n0, int n1)
{
	int i = s_shMarkRuns;
	if (i > kShMarkMax) return -1;
	while (i && s_shMarkN0[i - 1] > n0) --i;
	if (i && s_shMarkN0[i - 1] == n0) return i - 1;
	if (s_shMarkRuns == kShMarkMax) return -1;
	for (int k = s_shMarkRuns; k > i; --k) {
		s_shMarkN0[k] = s_shMarkN0[k - 1]; s_shMarkN1[k] = s_shMarkN1[k - 1];
		s_shMarkPre[k] = s_shMarkPre[k - 1]; s_shMarkChain[k] = s_shMarkChain[k - 1];
		memcpy(s_shMarkBox[k], s_shMarkBox[k - 1], sizeof(s_shMarkBox[k]));
	}
	s_shMarkN0[i] = n0; s_shMarkN1[i] = n1; s_shMarkPre[i] = -1; s_shMarkChain[i] = 0;
	gxDs3dBoxNone(s_shMarkBox[i]);
	++s_shMarkRuns;
	return i;
}

// Task mkds-shchain: may the open run of shadow draws (shapes runStart to before nt) take the earlier draws of its ID
// that it overlaps as marked? The CPU rejects its draws where theirs left the ID, so every one of those shapes must be
// of a run of shadow draws alone (runFirst: its first shape, -1 not such a run; runEnd: by first shape, its last), and
// no translucent polygon of another ID since the first of them may meet the overlaps: it would leave its own ID there,
// which the marks do not follow (nor a late lane run with translucent texels). The plain run split off in front of this
// one (preFrom: its first shape, -1 none) may be among the overlapped too, if it can mark its pixels: usePre. true:
// the earlier runs and this one are marked, linked.
static bool gxDs3dShadowChain(const GxDs3dTransShape *sh, const int *shN, const u16 *shPoly, const s16 *next, int head,
                              const s16 *runFirst, const s16 *runEnd, int runStart, int nt, int id, const GeLaneRun *lr, int nlr,
                              int preFrom, bool &usePre)
{
	if (gxOldDraws() & kGxOldShadowMarks) return false;
	static u16 first[kShMarkMax];
	int n = 0, kmin = runStart;
	usePre = false;
	float u[4];
	gxDs3dBoxNone(u);
	for (int k = head; k >= 0; k = next[k]) {
		bool hit = false;
		for (int j = runStart; j < nt; ++j) {
			if (sh[k].x1 < sh[j].x0 || sh[k].x0 > sh[j].x1 || sh[k].y1 < sh[j].y0 || sh[k].y0 > sh[j].y1) continue;
			if (gxDs3dTransShapesDisjoint(sh[k], sh[j])) continue;
			hit = true;
			gxDs3dBoxAdd(u, fmaxf(sh[k].x0, sh[j].x0) - 16.0f, fmaxf(sh[k].y0, sh[j].y0) - 16.0f,
			             fminf(sh[k].x1, sh[j].x1) + 16.0f, fminf(sh[k].y1, sh[j].y1) + 16.0f);
		}
		if (!hit) continue;
		kmin = k < kmin ? k : kmin;
		if (runFirst[k] < 0) {
			if (preFrom < 0 || k < preFrom || !(usePre || gxDs3dShadowPreOk(shN[preFrom], shN[runStart]))) return false;
			usePre = true;
			continue;
		}
		int i = 0;
		while (i < n && first[i] != runFirst[k]) ++i;
		if (i < n) continue;
		if (n == kShMarkMax) return false;
		first[n++] = (u16)runFirst[k];
	}
#ifndef DSA_GXGEOM_MUTATE_SHCHAINOVER   // mutation: polygons of other IDs between are not looked at
	for (int k = kmin; k < runStart; ++k) {
		const float b[4] = { sh[k].x0, sh[k].y0, sh[k].x1, sh[k].y1 };
		if (sh[k].id != id && gxDs3dShadowBoxMeet(b, u)) return false;
	}
	for (int k = 0; k < nlr; ++k)
		if (gxDs3dLaneLate(lr[k].texParam) && lr[k].ins > shPoly[kmin] && lr[k].ins <= shPoly[runStart]) return false;
#endif
	for (int i = -1; i < n; ++i) {
		const int a = i < 0 ? runStart : first[i];
		const int m = gxDs3dShadowMarkAt(shN[a], shN[i < 0 ? nt - 1 : runEnd[a]]);
		if (m < 0) return false;
		s_shMarkChain[m] = (u8)(id + 1);
	}
	gxDs3dBoxAdd(s_shChainBox, u[0], u[1], u[2], u[3]);
	return true;
}

// Solid polygons (gxDs3dSolid) are in no run: their fragments have nothing to do with the ID. But they write
// depth, which the tags of an open segment do not see: a polygon of the run over one that came after the run's last
// starts the next segment, like one over an alpha-31 polygon of the run. So does any after a late lane run (gxDs3dLateDraw).
// Returns the drawing translucent polygons, solid ones included.
static int gxDs3dTransIdPlan()
{
	static u16 s_solAt[kMaxTrans];       // the solid ones since the last shape (indexlist positions)
	int solN = 0, nSolid = 0, lk = 0;
	bool solGap = false;                 // more of them than that, or a late run
	const GeLaneRun *lr;
	const GeLaneVtx *lv;
	const int nlr = s_lnLate && gfx3d.sortmode ? gfx3d_laneRuns(gfx3d.polylist, &lr, &lv) : 0;
	GxDs3dTransShape *const s_sh = s_planSh;
	static s16 s_next[kMaxTrans];        // per-ID chains of shapes from closed runs
	static u16 s_shPoly[kMaxTrans];
	static int s_shN[kMaxTrans];
	s16 head[64];
	for (int k = 0; k < 64; ++k) head[k] = -1;
	int nt = 0, runStart = 0, curId = -1, runS0 = -1, carryCost = 0;
	bool runTag = false, runA31 = false;
	static u16 s_runA31[kMaxTrans];      // the open segment's alpha-31 polygons (shape indices)
	int runA31N = 0;
	static u16 s_segAt[kMaxTrans];       // the open run's segment starts after its first (shape indices)
	int segN = 0;
	s_tagRunCount = 0;
	s_tagCarryAny = false;
	s_tagCarrySh = false;
	s_shMarkRuns = 0;
	gxDs3dBoxNone(s_shChainBox);
	static s16 s_runFirst[kMaxTrans], s_runEnd[kMaxTrans];   // closed runs of shadow draws alone (gxDs3dShadowChain)
	bool runAllSh = true;
	int preFrom = -1;   // shape where the plain run split off in front of this one begins (s_shMarkPre)
	s_planPolyCount = 0;
	s_planVertCount = 0;
	const int polycount = gfx3d.polylist->count;
	// Task rec-prep-opt: the opaque polygons in front only `continue` below (their s_tagRun /
	// s_planSlot entries are read for translucent polygons only), so the walk starts at the first
	// translucent one without loading them. -DDSA_GXGEOM_MUTATE_PLANSKIP: from 0, as before.
#ifndef DSA_GXGEOM_MUTATE_PLANSKIP
	const int nStart = s_gateNOpq > 0 ? s_gateNOpq : 0;
#else
	const int nStart = 0;
#endif
	for (int n = nStart; n <= polycount; ++n) {
		POLY *pp = NULL;
		GxDs3dTransShape *sh = NULL;
		if (n < polycount) {
			gxDs3dPfIdx(n, polycount, kPfVerts);   // (translucent from nStart: gxDs3dPolyVerts below)
			const int i = gfx3d.indexlist[n];
			POLY &p = gfx3d.polylist->list[i];
			s_tagRun[i] = 0;
			s_planSlot[i] = 0;
			// shadow masks never read or stamp the translucent ID (rejected before, rasterize.cpp)
			if (!p.isTranslucent() || !gxDs3dTransDraws(p) || gxDs3dShadowMask(p)) continue;
			if (gxDs3dSolid(p)) {
				++nSolid;
				if (nt == runStart) continue;   // (no run is open)
				if (solN < kMaxTrans) s_solAt[solN++] = (u16)n; else solGap = true;
				continue;
			}
			for (; lk < nlr && lr[lk].ins <= i; ++lk) solGap |= gxDs3dLaneLate(lr[lk].texParam);
			if (nt == kMaxTrans) GXDS3D_TIDWHY(1);
			sh = &s_sh[nt];
			const VERT *cv[MAX_CLIPPED_VERTS];
			bool clipped;
			GXDS3D_TP_BEGIN(tpv);
			const int nv = gxDs3dPolyVerts(p, cv, clipped);
			GXDS3D_TP_END(kTpPlanVerts, tpv);
#ifdef DSA_GXGEOM_TAGPROF
			++s_tpPlanPolys; s_tpPlanClip += clipped;
#endif
			GXDS3D_TP_BEGIN(tps);
			const bool shOk = gxDs3dTransShapeBuild(p, cv, nv, *sh);
			GXDS3D_TP_END(kTpPlanShape, tps);
			gxDs3dPlanStore(i, cv, nv, clipped, shOk);
			if (!shOk) continue;
			if (sh->x1 <= 0 || sh->x0 >= 16.0f * kScreenW || sh->y1 <= 0 || sh->y0 >= 16.0f * kScreenH) continue;   // off screen
			pp = &p;
#ifdef DSA_GXGEOM_TAGPROF
			++s_tpShapes;
#endif
			s_shPoly[nt] = (u16)i;
			s_shN[nt] = n;
			if (s_planSlot[i]) s_planPoly[s_planSlot[i] - 1].sh = (u16)(nt + 1);
		}
		// Task shadow-gate: a same-ID polygon after a run of shadow draws starts a run of its
		// own, carried from the draws it overlaps (their stamp: gxDs3dCarryShadowKeep)
#ifdef DSA_GXGEOM_MUTATE_SHMARKOFF
		const bool shEnd = false;   // mutation: the pre-change plan (Task shadow-gate), for A/B
#else
		const bool shEnd = pp && nt > runStart && runAllSh && !gxDs3dShadowDraw(*pp);
#endif
		// Task mkds-shpre: and shadow draws after plain polygons of their ID start one too
#ifdef DSA_GXGEOM_MUTATE_SHMARKOFF
		const bool shStart = false;
#else
		const bool shStart = pp && nt > runStart && !runAllSh && sh->id == curId && gxDs3dShadowDraw(*pp);
#endif
		if (!pp || sh->id != curId || shEnd || shStart) {
			// close the current run [runStart, nt)
#ifndef DSA_GXGEOM_MUTATE_SHMARKOFF
			const bool pre = runTag && runAllSh && runS0 >= 0 && preFrom >= 0 && runS0 >= preFrom && gxDs3dShadowPreOk(s_shN[preFrom], s_shN[runStart]);
			// (Task mkds-shchain: or the earlier draws it overlaps are shadow draws too, and get marked with it)
			bool chainPre = false;
			const bool chain = runTag && runAllSh && runS0 >= 0 && !pre &&
			                   gxDs3dShadowChain(s_sh, s_shN, s_shPoly, s_next, head[curId], s_runFirst, s_runEnd, runStart, nt, curId, lr, nlr,
			                                     preFrom, chainPre);
			if (chain) {
				runTag = false;
				if (chainPre) {   // the current run's marked run (inserted by the chain)
					const int m = gxDs3dShadowMarkAt(s_shN[runStart], s_shN[nt - 1]);
					s_shMarkPre[m] = s_shN[preFrom];
					for (int k = preFrom; k < runStart; ++k) gxDs3dBoxAdd(s_shMarkBox[m], s_sh[k].x0, s_sh[k].y0, s_sh[k].x1, s_sh[k].y1);
				}
			}
			if (runTag && (runS0 < 0 || pre) && runAllSh) {   // shadow draws only: the counter marks them (Task shadow-gate)
				if (s_shMarkRuns < kShMarkMax) {
					s_shMarkChain[s_shMarkRuns] = 0;
					s_shMarkN0[s_shMarkRuns] = s_shN[runStart]; s_shMarkN1[s_shMarkRuns] = s_shN[nt - 1];
					s_shMarkPre[s_shMarkRuns] = pre ? s_shN[preFrom] : -1;
					float *const b = s_shMarkBox[s_shMarkRuns];
					gxDs3dBoxNone(b);
					for (int k = preFrom; pre && k < runStart; ++k) gxDs3dBoxAdd(b, s_sh[k].x0, s_sh[k].y0, s_sh[k].x1, s_sh[k].y1);
				}
				++s_shMarkRuns;
				runTag = false;
			}
#endif
			if (runTag) {
				if (s_tagRunCount + segN >= kMaxTrans) GXDS3D_TIDWHY(1);   // (unreachable: a segment holds >= 1 shape)
				float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
				for (int k = runStart; k < nt; ++k) {
					x0 = fminf(x0, s_sh[k].x0); y0 = fminf(y0, s_sh[k].y0);
					x1 = fmaxf(x1, s_sh[k].x1); y1 = fmaxf(y1, s_sh[k].y1);
				}
				// one tagged run per segment. The first has the whole run's box (it starts the stamp mask for all
				// of them, and its carried range below is the whole run's), the others their own
				const int r0 = s_tagRunCount + 1;
				for (int j = 0; j <= segN; ++j) {
					const int a = j ? s_segAt[j - 1] : runStart, b = j < segN ? s_segAt[j] : nt;
					GxDs3dTagRun &t = s_tagRuns[++s_tagRunCount];
					t.n0 = s_shN[a]; t.n1 = s_shN[b - 1]; t.count = b - a;
					for (int k = a; k < b; ++k) {
						s_tagRun[s_shPoly[k]] = (u16)s_tagRunCount;
						s_tagIdx[s_shPoly[k]] = (u16)(k - a + 1);
					}
					t.x0 = (int)x0; t.y0 = (int)y0; t.x1 = (int)x1; t.y1 = (int)y1;
					if (j) {
						float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
						for (int k = a; k < b; ++k) {
							bx0 = fminf(bx0, s_sh[k].x0); by0 = fminf(by0, s_sh[k].y0);
							bx1 = fmaxf(bx1, s_sh[k].x1); by1 = fmaxf(by1, s_sh[k].y1);
						}
						t.x0 = (int)bx0; t.y0 = (int)by0; t.x1 = (int)bx1; t.y1 = (int)by1;
					}
					t.c0 = -1;
					t.chain = j > 0;
				}
				if (segN) s_tagCarryAny = true;   // the chained segments' masks
				GxDs3dTagRun &r = s_tagRuns[r0];
				if (runS0 >= 0) {
					// The carried range: shapes [runS0, runStart) that meet the run's box. An
					// alpha-31 one's a == 31 fragments neither stamp (left out of the mask
					// draw, rasterize.cpp: opaque fragments leave the translucent ID alone)
					// but write depth. The mask draw (Z LESS, no update) runs against the
					// depth after the whole range, so an EARLIER range polygon behind such a
					// fragment loses its stamp there. Task transid-r5: accepted in GxFast (was
					// bail `tidwhy` 5). It only matters where a run polygon lies in front of
					// that alpha-31 texel while the earlier one lay behind it: the run polygon
					// is then blended where the CPU rejects it by ID.
					r.c0 = s_shN[runS0];
					s_tagCarryAny = true;
					for (int k = runS0; k < runStart; ++k) {
						if (s_sh[k].x1 < x0 || s_sh[k].x0 > x1 || s_sh[k].y1 < y0 || s_sh[k].y0 > y1) continue;
						if (++carryCost > kCarryBudget) GXDS3D_TIDWHY(2);
						bool block = gxDs3dCarryBlocks(gfx3d.polylist->list[s_shPoly[k]]);
#ifdef DSA_GXGEOM_MUTATE_R5BAIL
						// mutation: the pre-change rule (Task transid-r5), for A/B
						if (!block && gxDs3dPolyAlpha(gfx3d.polylist->list[s_shPoly[k]]) == 31)
							for (int j = runS0; j < k && !block; ++j) {
								if (s_sh[j].x1 < x0 || s_sh[j].x0 > x1 || s_sh[j].y1 < y0 || s_sh[j].y0 > y1) continue;
								if (++carryCost > kCarryBudget) GXDS3D_TIDWHY(2);
								block = !gxDs3dTransShapesDisjoint(s_sh[j], s_sh[k]);
							}
#endif
						if (block) {
#ifdef DSA_GXGEOM_TRANSIDDBG
							const POLY &q = gfx3d.polylist->list[s_shPoly[k]];
							harness_profile_emitf("transiddbg carryblock id=%d run=%d..%d c0=%d n=%d attr=%08x tex=%08x runattr=%08x",
							                      curId, r.n0, r.n1, r.c0, s_shN[k], (unsigned)q.polyAttr, (unsigned)q.texParam,
							                      (unsigned)gfx3d.polylist->list[s_shPoly[runStart]].polyAttr);
#endif
							GXDS3D_TIDWHY(gxDs3dCarryBlocks(gfx3d.polylist->list[s_shPoly[k]]) ? 3 : 5);
						}
						if (gxDs3dPolyMode(gfx3d.polylist->list[s_shPoly[k]]) == 3) s_tagCarrySh = true;
					}
				}
			}
			if (nt > runStart) s_runEnd[runStart] = (s16)(nt - 1);
			for (int k = runStart; k < nt; ++k) {
				s_runFirst[k] = runAllSh ? (s16)runStart : -1;
				s_next[k] = head[s_sh[k].id];
				head[s_sh[k].id] = (s16)k;
			}
			if (!pp) break;
			preFrom = shStart ? runStart : -1;
			runStart = nt; curId = sh->id; runTag = false; runA31 = false; runS0 = -1; runA31N = 0; segN = 0; runAllSh = true;
			solN = 0; solGap = false;
		}
		// Same-ID shapes of closed runs (newest first): the earliest one this overlaps starts
		// the run's carried range. Only an earlier one than the current start can move it.
		for (int k = head[sh->id]; k >= 0; k = s_next[k]) {
			if (runS0 >= 0 && k >= runS0) continue;
#ifdef DSA_GXGEOM_TAGPROF
			++s_tpChain;
#endif
			if (!gxDs3dTransShapesDisjoint(s_sh[k], *sh)) {
#ifdef DSA_GXGEOM_TRANSIDDBG
				static u32 s_dbg;
				if ((s_dbg++ & 31) == 0)
					harness_profile_emitf("transiddbg carry id=%d n=%d nv=%d attr=%08x tex=%08x box=%d,%d,%d,%d prev n=%d attr=%08x tex=%08x box=%d,%d,%d,%d ntrans=%d sort=%d",
					                      sh->id, n, sh->n, (unsigned)pp->polyAttr, (unsigned)pp->texParam,
					                      (int)sh->x0 / 16, (int)sh->y0 / 16, (int)sh->x1 / 16, (int)sh->y1 / 16,
					                      s_shN[k], (unsigned)gfx3d.polylist->list[s_shPoly[k]].polyAttr, (unsigned)gfx3d.polylist->list[s_shPoly[k]].texParam,
					                      (int)s_sh[k].x0 / 16, (int)s_sh[k].y0 / 16, (int)s_sh[k].x1 / 16, (int)s_sh[k].y1 / 16, nt,
					                      (int)gfx3d.sortmode);
#endif
				runS0 = k;
			}
		}
#ifdef DSA_GXGEOM_MUTATE_NOCARRY
		if (runS0 >= 0) return -1;   // mutation: the pre-carry plan (bails), for A/B
#endif
		runAllSh &= gxDs3dShadowDraw(*pp);
		if (runS0 >= 0) runTag = true;   // a carried run is drawn through the tag pass
		if (!runTag)
			for (int k = runStart; k < nt; ++k)
#ifdef DSA_GXGEOM_TAGPROF
				if (++s_tpRunChk, !gxDs3dTransShapesDisjoint(s_sh[k], *sh)) { runTag = true; break; }
#else
				if (!gxDs3dTransShapesDisjoint(s_sh[k], *sh)) { runTag = true; break; }
#endif
		// An alpha-31 polygon in a tagged run: its a == 31 fragments (A3I5/A5I3) are opaque
		// writes that neither test nor stamp the ID, drawn untested (gxDs3dFastPoly's pass 0;
		// also with bit 11, which then writes depth in both passes) and left out of the tag
		// pass. Their depth writes change what later run polygons draw, which the tags (taken
		// against the depth before the run) do not see. Task tidwhy-a31: a polygon overlapping
		// one of the open segment starts the next segment (s_segAt), whose tag pass then runs
		// against the depth the CPU's test sees there: the segment before it and its alpha-31
		// fragments are drawn by then, and within a segment no polygon overlaps an earlier
		// alpha-31 one. Its stamp mask is the previous segments' tags (a
		// non-zero tag = a fragment passed depth and alpha: the CPU stamped the ID there),
		// gxDs3dTagChainMask. Exact (no new inexactness).
		for (int k = 0; k < runA31N && !runA31; ++k)
			runA31 = !gxDs3dTransShapesDisjoint(s_sh[s_runA31[k]], *sh);
		runA31 |= solGap;
		for (int k = 0; k < solN && !runA31; ++k) {
			POLY &q = gfx3d.polylist->list[gfx3d.indexlist[s_solAt[k]]];
			const VERT *cv[MAX_CLIPPED_VERTS];
			bool clipped;
			const int nv = gxDs3dPolyVerts(q, cv, clipped);
			GxDs3dTransShape qs;
			runA31 = gxDs3dTransShapeBuild(q, cv, nv, qs) && !gxDs3dTransShapesDisjoint(qs, *sh);
		}
#ifndef DSA_GXGEOM_MUTATE_A31RUNBAIL
		if (runA31) {
			s_segAt[segN++] = (u16)nt;
			runA31N = 0;
			runA31 = false;
			solN = 0; solGap = false;
		}
		if (gxDs3dPolyAlpha(*pp) == 31) s_runA31[runA31N++] = (u16)nt;
#else
		// mutation: the pre-change rule (Task tidwhy-a31), bail `tidwhy` 6
		if (gxDs3dPolyAlpha(*pp) == 31) {
			if ((pp->polyAttr >> 11) & 1) runA31 = true;
			else s_runA31[runA31N++] = (u16)nt;
		}
#endif
#ifdef DSA_GXGEOM_MUTATE_A31BAIL
		runA31 |= runA31N > 0;   // mutation: the pre-change rule (any alpha-31 polygon in a tagged run bails)
#endif
#ifdef DSA_GXGEOM_TRANSIDDBG
		if (runTag && (runA31 || (rmode && rmode->aa)))
			harness_profile_emitf("transiddbg a31 id=%d n=%d attr=%08x tex=%08x run=%d..%d aa=%d carry=%d", sh->id, n, (unsigned)pp->polyAttr,
			                      (unsigned)pp->texParam, s_shN[runStart], n, (int)(rmode && rmode->aa), runS0 >= 0);
#endif
		if (runTag && (runA31 || (rmode && rmode->aa))) GXDS3D_TIDWHY(runA31 ? 6 : 7);
		++nt;
	}
	s_planSoft = nt;
	return nt + nSolid;
}

// ---------------------------------------------------------------------------------
// Shadow volumes (POLYGON_ATTR mode 3), GxFast only.
//
// rasterize.cpp keeps an 8-bit per-pixel stencil counter, zeroed with the frame clear and
// never again. A mode-3 fragment that passes depth (it writes no depth itself):
//  - mask polygon (ID 0): stencil++ (u8, wraps), nothing drawn; before shading, so polygon
//    alpha, alpha test and texture play no part;
//  - draw polygon (ID != 0, front faces only whatever bits 6-7 say): stencil != 0 ->
//    stencil--, rejected; else rejected where the pixel's OPAQUE polygon ID equals its own;
//    else shaded with the interpolated vertex colour (texture ignored) and the polygon
//    alpha, and from there on it is an ordinary translucent fragment (alpha test, the
//    translucent-ID rule, blend, bit-11 depth write).
// GX has no stencil and the EFB (RGB8 with translucent polygons) no spare channel, so the
// counter is kept in the EFB's red channel between the tag pass's save/restore of the colour
// (gxDs3dTagRunPrepass), per "group" = a run of masks and the run of draws after it in
// indexlist order (gxDs3dShadowPrepass):
//  1. save the EFB colour; red := the counter left by earlier groups (texture), or 0;
//  2. draw the masks, colour 1, blend ONE+ONE (saturating add), depth LESS without update;
//     copy red out: s = the counter each draw fragment sees;
//  3. draw the draws, colour 1, GX_BM_SUBTRACT (clamped at 0), same depth test; copy red
//     out if later groups exist (the CPU's max(0, s - 1) per covering draw);
//  4. restore the colour; draw the draws for real, a TEV stage zeroing the alpha where the
//     s texel (sampled at the fragment's screen position, as the tag test) is not 0.
// Exact for the counter as long as each pixel sees at most one draw fragment per group and
// at most 255 mask fragments (no u8 wrap; GX's add saturates instead). With more than 255
// masks in the frame, a 16x16 px grid bounds that (gxDs3dShadowMaskDepthOk). So a draw
// whose outline overlaps an earlier draw of its group starts a new group without masks (a convex volume's front
// faces are interior-disjoint and stay one group); that also keeps a bit-11 depth write of
// one draw from mattering to another of the same group.
// The opaque-ID compare uses a per-pixel opaque-ID texture built once (gxDs3dShadowIdPass),
// ahead of the first group with a draw whose ID an opaque write (opaque polygon, the clear,
// or an alpha-31 fragment of an A3I5/A5I3 polygon of alpha 31) has left before it; every
// later draw tests it. Every depth writer so far that sets the opaque ID -- the opaque
// polygons and those translucent polygons' alpha-31 fragments (alpha compare EQUAL 255;
// SM64DS draws ~30 A5I3 ones ahead of Mario's shadow) -- is redrawn in reverse order with
// depth EQUAL, no update, and its ID + 1 as colour over the clear ID + 1, so each pixel ends
// with the ID of the first fragment that reached its present depth, i.e. the one the LESS
// test let write it. Only polygons whose screen box meets the draws' (s_shBox). It bails
// where that can't hold: a bit-11 translucent depth write before the pass or an
// alpha-31-capable polygon between the pass and the last draw, meeting the draws' box
// (neither is replayed); a draw of alpha 31 itself. Not guarded: a fragment whose depth
// equals CLEAR_DEPTH exactly where nothing wrote would pass EQUAL and take its ID there (the
// CPU and the LESS draw leave the clear ID).
// Gate (`shadow`): GxAccurate (translucent polygons are GxFast only), an RGB565 EFB
// (rmode->aa), > 255 masks on one grid cell, a draw in a tagged translucent-ID run
// (overlapping same-ID draws), the alpha-31 cases. Task shadow-gate: overlapping draws of
// one ID (a translucent-ID run of shadow draws alone) are not a tagged run any more: each
// group adds 128 to the carried counter where its draws shade, so later groups' draws are
// rejected there (gxDs3dShadowPrepass); a same-ID polygon after such draws starts a carried
// run of its own, and shadow draws after plain polygons of their ID that they overlap get those polygons'
// pixels marked too (Task mkds-shpre, s_shMarkPre; was bail 11).
// (Task mkds-shchain: shadow draws over earlier shadow draws of their ID, with other polygons between, make those
// runs and their own marked runs of one chain, gxDs3dShadowChain.)
// The marks stay in the counter, so (Task shadow-cases) a group marks only
// the draws of its marked run. Where a later group's draw outside that run meets a marked draw's outline
// (1 px margin), or one group holds draws of two (Mario Kart DS's fake item box: its volume's layers overlap,
// and a kart's shadow crosses them; was bail `shwhy` 12), the plan is made again with the groups split
// where a marked run begins or ends, and the marks are taken out of the counter there before that group
// counts (strip; for a group in a marked run before the run's first group, in the box of the whole run):
// more than 64 = marked, 128 less, not below 0. Bounded inexactness: 65 or more masks waiting on such a pixel are
// taken for a mark, and a pixel with masks left over at the end of a marked run that also rejected n of
// its draws keeps n too few. gxOldDraws() & kGxOldShadowMarks: the bail.
// Task shadow-cases, also: (1) opaque-list mode-3 polygons (alpha 31, or alpha 0 untextured)
// are y-sorted among the opaque ones; a group is drawn at its own indexlist position anyway,
// and any polygon between a group's masks and draws ends it (opaque ones too: their depth
// writes), so the counter sees the depth buffer the CPU's does. An opaque draw of alpha 31 is
// an opaque write (colour, depth, its ID; the alpha-0 one only counts): drawn as an opaque
// polygon through the mode-3 stages, so a rejected fragment fails the alpha compare before
// its depth write. The ID pass (now possibly in the opaque list) replays it like any opaque
// polygon and leaves masks out; an opaque polygon after the pass and before the last draw
// meeting the draws' box bails (7), except a draw of the last group. A drawing one without
// bit 15 in a frame with the fog redraw (which leaves mode 3 out) bails `shwhy` 8. Fixtures
// a3_c77-c79. (2) depth-equal (bit 14) masks and draws: GX_EQUAL in the count, the stencil
// pass and the draw (GxFast's depth-equal inexactness, see gxDs3dFastPoly), a3_c80. (3) a
// group inside a tagged run's span (was `shwhy` 1: the prepass overwrote the run's tags in
// s_tagLoBuf) keeps s in s_shSBuf; nothing it draws reaches the screen, a3_c81.
// ---------------------------------------------------------------------------------
#if defined(DSA_GXGEOM_SHADOWDBG) || defined(DSA_GXGEOM_TEXSTATS) || defined(GX_FALLBACK_LOG)
// TEXSTATS `shwhy=`: 1-7 gxDs3dShadowPlan (1 only with -DDSA_GXGEOM_MUTATE_SHRUNBAIL), 8 opaque-list draw without fog bit in a
// fog-redraw frame (any opaque-list mode-3 polygon with -DDSA_GXGEOM_MUTATE_SHOPAQUE), 9 GxAccurate, 10 RGB565 EFB, 11 draw in a
// tagged run (4: draw alpha 31), 12 a draw meeting an earlier group's marks outside their run (-DDSA_GXGEOM_MUTATE_SHMARK12: the old rule)
static int s_shWhy;   // which gxDs3dShadowPlan bail (1-based, in source order)
#define GXDS3D_SHWHY(k) (s_shWhy = (k))
#else
#define GXDS3D_SHWHY(k) do {} while (0)
#endif
// indexlist ranges; keep: later groups need its counter; mark (Task shadow-gate): it marks the
// draws of marked run markRun (-1 none); runHead: the tagged run (head segment) last seen before
// it; ownS (Task shadow-cases): that run goes on past it, so s goes to s_shSBuf, not s_tagLoBuf.
// box: the outlines of its draws (1/16 px, empty: x0 > x1). Filled in by gxDs3dShadowRects: end, the group behind
// the section it begins (0: it begins none), level, the count of the section it is in, rect, the pixels of that count.
struct GxDs3dRect { u16 x, y, w, h; };   // a part of the pass's 256x192 (gxDs3dRectOf)
// strip: earlier marked runs' marks are taken out in sbox before it counts, for all of run stripRun (-1: for itself).
struct GxDs3dShGroup { int m0, m1, d0, d1, runHead, markRun, stripRun; bool keep, mark, ownS, strip; float box[4], sbox[4]; int end, level; GxDs3dRect rect; int pre; };   // pre: marked run whose s_shMarkPre polygons it draws, -1 none
static GxDs3dShGroup s_shGroups[kMaxTrans];
static int s_shGroupCount = 0;
static bool s_shOwnS = false;             // some group has ownS
static int s_shIdAt = -1;                 // indexlist position of the opaque-ID pass, -1 none
static bool s_shIdFromA;   // the shadow draws' opaque-ID texture comes from the EFB alpha, not from a replay (gxDs3dShadowPlan)
static bool s_shIdPatch;   // ... with the alpha-31 fragments of the translucent polygons before them drawn into it
static bool s_shIdMust;    // ... and a replay could not give it: the pass must run in RGBA6
static float s_shBox[4];                  // union of the draws' outlines, 1/16 px (x0, y0, x1, y1)

// A polygon's screen box (1/16 px) from its own vertices, 1 px margin (GX transforms them
// itself); unbounded (the whole screen) if a vertex is behind the eye.
static void gxDs3dShadowPolyBox(const POLY &p, float *b)
{
	VIEWPORT vp;
	vp.decode(p.viewport);
	float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
	for (int j = 0; j < p.type; ++j) {
		const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
		if (v.coord[3] <= 0.0f) { x0 = y0 = 0.0f; x1 = (float)kScreenW; y1 = (float)kScreenH; break; }
		float x, y;
		gxDs3dScreenXY(v, vp, x, y);
		x0 = fminf(x0, x); y0 = fminf(y0, y); x1 = fmaxf(x1, x); y1 = fmaxf(y1, y);
	}
	b[0] = 16.0f * x0 - 16.0f; b[1] = 16.0f * y0 - 16.0f; b[2] = 16.0f * x1 + 16.0f; b[3] = 16.0f * y1 + 16.0f;
}

// A translucent polygon that can write alpha-31 fragments (opaque colour, depth and ID).
static inline bool gxDs3dShadowA31(const POLY &p)
{
	return gxDs3dTexFmtTrans(gxDs3dTexFormat(p)) && gxDs3dPolyAlpha(p) == 31;
}

// Task sm64-stage-bail: can any pixel get more than 255 mask fragments (the CPU's u8 counter
// wraps there, GX's saturating add does not)? SM64DS's Bob-omb Battlefield has up to ~360
// masks a frame (one small volume per object, 3-16 groups), which the old frame-wide
// "> 255 masks" bail sent to the CPU rasterizer for seconds at a time (Wii: 53-56 ms
// frames). A mask covers a pixel at most once, and only inside its screen box
// (gxDs3dShadowPolyBox: own vertices, 1 px margin, the whole screen if one is behind the
// eye), so counting per 16x16 px cell the masks whose box meets it bounds every pixel's
// fragments: no cell over 255, no wrap. Exact (only bails), so the plan stays exact for
// the counter. Run only on frames with more than 255 masks. Mutation
// -DDSA_GXGEOM_MUTATE_SHMASK255: the frame-wide bail again.
static bool gxDs3dShadowMaskDepthOk()
{
	enum { kCell = 16, kCw = kScreenW / kCell, kCh = kScreenH / kCell };
	static u16 cnt[kCh][kCw];
	memset(cnt, 0, sizeof(cnt));
	for (int k = 0; k < s_shGroupCount; ++k)
		for (int n = s_shGroups[k].m0; n < s_shGroups[k].m1; ++n) {
			float b[4];
			gxDs3dShadowPolyBox(gfx3d.polylist->list[gfx3d.indexlist[n]], b);
			// 1/16 px -> cells; the box is finite (gxDs3dScreenXY clamps), at most 1 px off screen
			const int x0 = (int)(b[0] * (1.0f / 16.0f)), y0 = (int)(b[1] * (1.0f / 16.0f));
			const int x1 = (int)(b[2] * (1.0f / 16.0f)), y1 = (int)(b[3] * (1.0f / 16.0f));
			const int cx0 = x0 < 0 ? 0 : x0 / kCell, cy0 = y0 < 0 ? 0 : y0 / kCell;
			const int cx1 = x1 >= kScreenW ? kCw - 1 : x1 / kCell, cy1 = y1 >= kScreenH ? kCh - 1 : y1 / kCell;
			for (int cy = cy0; cy <= cy1; ++cy)
				for (int cx = cx0; cx <= cx1; ++cx)
					if (++cnt[cy][cx] > 255) return false;
		}
	return true;
}

// A tagged run's first segment (Task tidwhy-a31).
static inline int gxDs3dTagRunHead(int r)
{
	while (s_tagRuns[r].chain) --r;
	return r;
}

// planOk: gxDs3dTransIdPlan has just run to completion on this list (its s_planSlot entries are
// current for the translucent polygons). splitRuns: groups end where a marked run begins or ends, and other groups' marks
// are stripped; again: false because it needs that.
static bool gxDs3dShadowPlanTry(bool planOk, bool splitRuns, bool &again)
{
	static GxDs3dTransShape s_dsh[kMaxTrans];            // the open group's rebuilt draw shapes
	static const GxDs3dTransShape *s_dshp[kMaxTrans];    // its draws' shapes (s_dsh or s_planSh)
	struct DrawBox { int n, g; float b[4]; bool pre; };   // an on-screen draw's outline box (shwhy 12 check); pre: s_shMarkBox
	static DrawBox s_db[kMaxTrans + kShMarkMax];
	int ndb = 0;
	s_shGroupCount = 0;
	s_shIdAt = -1;
	s_shIdFromA = s_shIdMust = s_shIdPatch = false;
	s_shOwnS = false;
	s_shBox[0] = s_shBox[1] = 1e30f; s_shBox[2] = s_shBox[3] = -1e30f;
#ifdef DSA_GXGEOM_MUTATE_SHMARK12
	if (s_shMarkRuns > 1) { GXDS3D_SHWHY(12); return false; }   // mutation: the pre-change rule, for A/B
#endif
	if (s_shMarkRuns > kShMarkMax) { GXDS3D_SHWHY(12); return false; }
	u64 opIds = (1ull << ((gfx3d_rasterClearColor() >> 24) & 0x3F)) | s_lnIds;   // IDs an opaque write has left so far (Task ge-lane: the lane runs come first)
	// Task shadow-cases: opaque-list draws of alpha 31 write their ID where they shade; a later
	// draw of that ID needs the ID pass only where its outline overlaps one of an earlier group
	// (y-sorting scatters one volume's faces over several groups; a group's own draws are disjoint)
	static const int kOpDrawMax = 256;
	static GxDs3dTransShape s_od[kOpDrawMax];
	int nod = 0, odGrp = 0;   // entries [odGrp, nod) are the open group's
	int masks = 0, nd = 0, lastRun = 0, shRun = 0, lastDraw = -1, mk = 0, drawRun = -1, preRun = -1;   // drawRun: the marked run of the last on-screen draw
	GxDs3dShGroup *g = NULL;              // the open group
	const int polycount = gfx3d.polylist->count;
	// Task rec-prep-opt: without opaque-list mode-3 polygons, each opaque one only adds its ID to
	// opIds below (g and odGrp stay at their starting values): the gate's walk has that OR, so the
	// loop starts at the first translucent polygon. -DDSA_GXGEOM_MUTATE_PLANSKIP: from 0.
	int nStart = 0;
#ifndef DSA_GXGEOM_MUTATE_PLANSKIP
	if (s_gateNOpq > 0 && !s_gateOpShadow) {
		opIds |= ((u64)s_gateOpIds[1] << 32) | s_gateOpIds[0];
		nStart = s_gateNOpq;
	}
#endif
	for (int n = nStart; n < polycount; ++n) {
		gxDs3dPfIdx(n, polycount, kPfPoly);   // (only shadow polygons read vertices)
		const int i = gfx3d.indexlist[n];
		POLY &p = gfx3d.polylist->list[i];
		const bool trans = p.isTranslucent();
		if (gxDs3dPolyMode(p) != 3) {
			g = NULL;   // (opaque ones too: their depth writes come between the masks and the draws)
			odGrp = nod;
			if (!trans) { opIds |= 1ull << gxDs3dPolyId(p); continue; }   // the opaque ones come first
			if (gxDs3dShadowA31(p)) opIds |= 1ull << gxDs3dPolyId(p);
			// a tagged run going on past a group: the prepass would reuse the run's tag buffer
			// (its chained segments too: the next one's mask reads it, Task tidwhy-a31), so
			// those groups keep s in a buffer of their own (Task shadow-cases; nothing a group
			// in a run's span draws reaches the screen: a shadow draw that shades there would
			// have closed the run, or been in it, shwhy 11)
			if (s_tagRun[i]) {
				const int head = gxDs3dTagRunHead(s_tagRun[i]);
				if (shRun && head == gxDs3dTagRunHead(shRun)) {
#ifdef DSA_GXGEOM_MUTATE_SHRUNBAIL
					GXDS3D_SHWHY(1); return false;   // mutation: the pre-change bail, for A/B
#endif
					for (int k = 0; k < s_shGroupCount; ++k)
						if (s_shGroups[k].runHead == head) s_shGroups[k].ownS = true;
					s_shOwnS = true;
				}
				lastRun = s_tagRun[i];
			}
			continue;
		}
		if (gxDs3dShadowMask(p)) {
#ifdef DSA_GXGEOM_MUTATE_SHMASK255
			if (++masks > 255) { GXDS3D_SHWHY(2); return false; }   // mutation: the frame-wide bail, for A/B
#else
			++masks;
#endif
			if (g && g->d1 > g->d0) g = NULL;   // masks after draws start the next group
			if (!g) {
				if (s_shGroupCount == kMaxTrans) { GXDS3D_SHWHY(3); return false; }
				odGrp = nod;
				g = &s_shGroups[s_shGroupCount++];
				g->m0 = g->m1 = g->d0 = g->d1 = n;
				shRun = lastRun;
				g->runHead = shRun ? gxDs3dTagRunHead(shRun) : 0;
				g->ownS = false;
				g->markRun = g->pre = -1;
				g->strip = false;
				gxDs3dBoxNone(g->box);
			}
			g->m1 = g->d0 = g->d1 = n + 1;
			continue;
		}
		#ifdef DSA_GXGEOM_SHADOWDBG
		if (trans && s_tagRun[i]) {
			const GxDs3dTagRun &r = s_tagRuns[s_tagRun[i]];
			char sb[1200]; int sn = 0;
			for (int q = (r.c0 >= 0 ? r.c0 : r.n0); q <= r.n1 && sn < 1100; ++q) {
				POLY &qp = gfx3d.polylist->list[gfx3d.indexlist[q]];
				if (!qp.isTranslucent() || gxDs3dShadowDraw(qp) || !s_tagRun[gfx3d.indexlist[q]]) continue;
				sn += snprintf(sb + sn, sizeof(sb) - sn, " %d:%08x/%08x/t%d", q, (unsigned)qp.polyAttr, (unsigned)qp.texParam, (int)s_tagRun[gfx3d.indexlist[q]]);
			}
			harness_profile_emitf("shdbg11 n=%d run=%d..%d c0=%d cnt=%d%s", n, r.n0, r.n1, r.c0, r.count, sb);
		}
#endif
		// (an opaque-list draw of alpha 31 is an opaque write: Task shadow-cases, see the section)
		if (trans && (gxDs3dPolyAlpha(p) == 31 || s_tagRun[i])) { GXDS3D_SHWHY(s_tagRun[i] ? 11 : 4); return false; }
		if (g && g->d1 == g->d0) nd = 0;        // the group's first draw
		// Task mkds-g3prep: a translucent draw the ID plan visited has its gxDs3dTransShapeBuild
		// result there already (culled, or an on-screen shape in s_planSh); an off-screen one is
		// rebuilt from the plan's clipped vertices. Same function, same input: the same shape.
		GxDs3dTransShape &shb = s_dsh[g ? nd : 0];
		const GxDs3dTransShape *shp = &shb;
		bool shOk;
#ifndef DSA_GXGEOM_NOPLANCACHE
		const int slot = planOk && trans ? s_planSlot[i] : 0;
#else
		const int slot = 0;
#endif
		if (slot && s_planPoly[slot - 1].state == kPlanCulled) shOk = false;
		else if (slot && s_planPoly[slot - 1].sh) { shOk = true; shp = &s_planSh[s_planPoly[slot - 1].sh - 1]; }
		else {
			const VERT *cv[MAX_CLIPPED_VERTS];
			int nv;
			if (slot) {
				const GxDs3dPlanPoly &e = s_planPoly[slot - 1];
				const bool clipped = e.state == kPlanPooled;
				nv = clipped ? e.n : p.type;
				for (int j = 0; j < nv; ++j)
					cv[j] = clipped ? &s_planVerts[e.vert + j] : &gfx3d.vertlist->list[p.vertIndexes[j]];
			} else {
				bool clipped;
				nv = gxDs3dPolyVerts(p, cv, clipped);
			}
			shOk = gxDs3dTransShapeBuild(p, cv, nv, shb);
		}
		const bool onScreen = shOk && shp->x1 > 0 && shp->x0 < 16.0f * kScreenW && shp->y1 > 0 && shp->y0 < 16.0f * kScreenH;
		bool split = false;
		if (splitRuns && onScreen) {
			// (a draw that draws nothing is between two runs, or not, without a difference)
			int m = mk;
			while (m < s_shMarkRuns && n > s_shMarkN1[m]) ++m;
			const int run = m < s_shMarkRuns && n >= s_shMarkN0[m] ? m : -1;
			split = g && nd && run != drawRun;
			drawRun = run;
		}
		for (int k = 0; shOk && g && k < nd && !split; ++k) split = !gxDs3dTransShapesDisjoint(*s_dshp[k], *shp);
		if (split) {
			// overlaps an earlier draw of its group: a group of its own (no masks) from here,
			// which sees the counter those draws left (exactly what the CPU's order gives)
			if (shp == &shb) { s_dsh[0] = shb; shp = &s_dsh[0]; }   // (s_dsh[nd] is reused)
			g = NULL;
		}
		s_dshp[g ? nd : 0] = shp;
		const GxDs3dTransShape &sh = *shp;
#ifdef DSA_GXGEOM_MUTATE_SHMARK12
		// mutation: the pre-change rule (with a marked run, every on-screen draw must be in it)
		if (s_shMarkRuns && onScreen && (n < s_shMarkN0[0] || n > s_shMarkN1[0])) { GXDS3D_SHWHY(12); return false; }
#endif
		if (!g) {
			if (s_shGroupCount == kMaxTrans) { GXDS3D_SHWHY(6); return false; }
			odGrp = nod;
			g = &s_shGroups[s_shGroupCount++];
			g->m0 = g->m1 = g->d0 = g->d1 = n;
			shRun = lastRun;
			g->runHead = shRun ? gxDs3dTagRunHead(shRun) : 0;
			g->ownS = false;
			g->markRun = g->pre = -1;
			g->strip = false;
			gxDs3dBoxNone(g->box);
			nd = 0;
		}
		g->d1 = n + 1;
		// Task shadow-gate: the marked run (gxDs3dTransIdPlan) this draw is in, if any; its group
		// marks the run's draws (Task shadow-cases: one marked run per group)
		while (mk < s_shMarkRuns && n > s_shMarkN1[mk]) ++mk;
		if (mk < s_shMarkRuns && n >= s_shMarkN0[mk] && onScreen) {
			if (g->markRun >= 0 && g->markRun != mk) {
#ifdef DSA_GXGEOM_SHADOWDBG
				harness_profile_emitf("shdbg12 n=%d runs=%d group of two", n, s_shMarkRuns);
#endif
				again = !splitRuns; GXDS3D_SHWHY(12); return false;
			}
			g->markRun = mk;
			// the run's first group: the plain polygons' marks (draws already in the group would see them)
			if (s_shMarkPre[mk] >= 0 && mk != preRun) {
				if (nd) { again = !splitRuns; GXDS3D_SHWHY(12); return false; }
				preRun = g->pre = mk;
				DrawBox &d = s_db[ndb++];
				d.n = s_shMarkN0[mk]; d.g = (int)(g - s_shGroups); d.pre = true;
				const float *const b = s_shMarkBox[mk];
				d.b[0] = b[0] - 16.0f; d.b[1] = b[1] - 16.0f; d.b[2] = b[2] + 16.0f; d.b[3] = b[3] + 16.0f;
			}
		}
		// the first draw an opaque write of its own ID came before: the ID pass goes ahead of its group
		bool needId = (opIds >> gxDs3dPolyId(p)) & 1;
		for (int k = 0; !needId && k < odGrp; ++k)
			needId = s_od[k].id == gxDs3dPolyId(p) && shOk && !gxDs3dTransShapesDisjoint(s_od[k], sh);
		if (s_shIdAt < 0 && needId) s_shIdAt = g->m0;
		lastDraw = n;
		// an opaque-list draw of alpha 31 writes its ID where it shades (alpha 0: nothing)
		if (!trans && gxDs3dPolyAlpha(p) != 0 && shOk) {
			if (nod == kOpDrawMax) { GXDS3D_SHWHY(6); return false; }
			s_od[nod++] = sh;   // (sh.id = its polygon ID)
		}
		if (!shOk) continue;
		++nd;
		gxDs3dBoxAdd(g->box, sh.x0, sh.y0, sh.x1, sh.y1);
		s_shBox[0] = fminf(s_shBox[0], sh.x0); s_shBox[1] = fminf(s_shBox[1], sh.y0);
		s_shBox[2] = fmaxf(s_shBox[2], sh.x1); s_shBox[3] = fmaxf(s_shBox[3], sh.y1);
		if (onScreen && s_shMarkRuns) {
			DrawBox &d = s_db[ndb++];
			d.n = n; d.g = (int)(g - s_shGroups); d.pre = false;
			d.b[0] = sh.x0 - 16.0f; d.b[1] = sh.y0 - 16.0f; d.b[2] = sh.x1 + 16.0f; d.b[3] = sh.y1 + 16.0f;
		}
	}
	if (masks > 255 && !gxDs3dShadowMaskDepthOk()) { GXDS3D_SHWHY(2); return false; }
	// The ID pass replays the depth writers before it: opaque polygons and alpha-31 fragments.
	// Any other depth write where the draws are (bit 11) would leave a pixel no replayed
	// fragment matches; an alpha-31 fragment after it, before a draw, would change an ID it
	// has already taken; so would an opaque polygon (Task shadow-cases: the pass can be in the
	// opaque list), except a draw of the last group (its draws are interior-disjoint).
	// Where the first draw that needs the IDs follows every opaque polygon, the opaque polygons' own draws
	// have left the IDs in the EFB alpha (gxDs3dEdgeId, s_shIdFromA): no replay of them, so a depth write in
	// between does not matter either. The translucent polygons before that draw which may have alpha-31
	// fragments under it are replayed over that ID image (s_shIdPatch; a later fragment's depth write on top
	// of one hides it from the replay: GxFast gap). One after it, before another draw, as below.
	if (s_shIdAt >= 0 && s_gateNOpq >= 0 && s_shIdAt >= s_gateNOpq && !(gxOldDraws() & kGxOldShadowIds) &&
	    !gfx3d.enableClearImage) {   // (its depths are per pixel: gxDs3dEdgeCopyId could not tell what is covered)
		s_shIdFromA = true;
		for (int n = s_gateNOpq; n < lastDraw && s_shIdFromA; ++n) {
			POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
			if (!gxDs3dShadowA31(p)) continue;
			float b[4];
			gxDs3dShadowPolyBox(p, b);
			if (!gxDs3dShadowBoxMeet(b, s_shBox)) continue;
			if (n < s_shIdAt) s_shIdPatch = true; else s_shIdFromA = false;
		}
	}
	if (s_shIdAt >= 0) {
		int lastD0 = 0;
		for (int k = s_shGroupCount - 1; k >= 0; --k)
			if (s_shGroups[k].d1 > s_shGroups[k].d0) { lastD0 = s_shGroups[k].d0; break; }
		// (Task rec-prep-opt: an opaque polygon before the pass is skipped below, so the loop starts
		// at the pass or at the first translucent polygon, whichever comes first)
#ifndef DSA_GXGEOM_MUTATE_PLANSKIP
		const int nFrom = s_gateNOpq < 0 ? 0 : (s_gateNOpq < s_shIdAt ? s_gateNOpq : s_shIdAt);
#else
		const int nFrom = 0;
#endif
		for (int n = nFrom; n < lastDraw; ++n) {
			POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
			const bool before = n < s_shIdAt;
			if (!p.isTranslucent()) {
				if (before || gxDs3dShadowMask(p) || gxDs3dPolyAlpha(p) == 0 || (gxDs3dShadowDraw(p) && n >= lastD0)) continue;
			} else if (before ? !((p.polyAttr >> 11) & 1) || !gxDs3dTransDraws(p) : !gxDs3dShadowA31(p)) continue;
			float b[4];
			gxDs3dShadowPolyBox(p, b);
			if (gxDs3dShadowBoxMeet(b, s_shBox)) {
				if (s_shIdFromA) { s_shIdMust = true; break; }   // the replay would fail: only the alpha has them
				GXDS3D_SHWHY(before ? 5 : 7); return false;
			}
		}
	}
	for (int k = 0; k < s_shGroupCount; ++k) {
		GxDs3dShGroup &gk = s_shGroups[k];
		gk.keep = k + 1 < s_shGroupCount;
		gk.mark = gk.keep && gk.markRun >= 0;
#ifdef DSA_GXGEOM_MUTATE_SHMARK12
		gk.mark = gk.keep && s_shMarkRuns > 0;   // every group marks (the one run's span)
		if (gk.mark) gk.markRun = 0;
#endif
	}
	// Task shadow-cases (was: bail with more than one marked run, or an on-screen draw outside
	// it): the marks stay in the counter, so a draw of a later group that is not in the marked
	// run must not meet the outline (1 px margin) of a marked draw of an earlier group.
	for (int a = 0; a < ndb; ++a) {
		const GxDs3dShGroup &ga = s_shGroups[s_db[a].g];
		const bool pre = s_db[a].pre;   // drawn before its group counts, so that group's other draws see it too
		if (!pre && !ga.mark) continue;
		const int run = ga.markRun;
		if (s_db[a].n < s_shMarkN0[run] || s_db[a].n > s_shMarkN1[run]) continue;   // not marked
		for (int b = a + 1; b < ndb; ++b) {
			if (s_db[b].g < s_db[a].g || (!pre && s_db[b].g == s_db[a].g)) continue;
			if (s_db[b].n >= s_shMarkN0[run] && s_db[b].n <= s_shMarkN1[run]) continue;   // its own run: the marks are meant for it
			if (s_shMarkChain[run]) {   // (nor for a run of the same chain)
				int m = run + 1;
				while (m < s_shMarkRuns && s_db[b].n > s_shMarkN1[m]) ++m;
				if (m < s_shMarkRuns && s_db[b].n >= s_shMarkN0[m] && s_shMarkChain[m] == s_shMarkChain[run]) continue;
			}
			if (gxDs3dShadowBoxMeet(s_db[a].b, s_db[b].b)) {
#ifdef DSA_GXGEOM_SHADOWDBG
				harness_profile_emitf("shdbg12 n=%d meets marked n=%d run=%d", s_db[b].n, s_db[a].n, run);
#endif
				if (!splitRuns) { again = true; GXDS3D_SHWHY(12); return false; }
				// (a run's first group does it for all of the run, before it marks anything itself)
				GxDs3dShGroup *h = &s_shGroups[s_db[b].g];
				const int own = h->markRun;
				if (own >= 0) while (h > s_shGroups && h[-1].d1 > s_shMarkN0[own]) --h;
				h->strip = true;
				h->stripRun = own;
			}
		}
	}
	for (int k = 0; splitRuns && k < s_shGroupCount; ++k) {
		GxDs3dShGroup &h = s_shGroups[k];
		if (!h.strip) continue;
		gxDs3dBoxNone(h.sbox);
		for (int l = k; l < s_shGroupCount && (l == k || (h.stripRun >= 0 && s_shGroups[l].m0 <= s_shMarkN1[h.stripRun])); ++l)
			if (s_shGroups[l].box[0] <= s_shGroups[l].box[2])
				gxDs3dBoxAdd(h.sbox, s_shGroups[l].box[0], s_shGroups[l].box[1], s_shGroups[l].box[2], s_shGroups[l].box[3]);
		// (a strip takes every mark there, a chain's too)
		if (gxDs3dShadowBoxMeet(h.sbox, s_shChainBox)) { GXDS3D_SHWHY(12); return false; }
	}
	return true;
}

static bool gxDs3dShadowPlan(bool planOk)
{
	bool again = false;
	if (gxDs3dShadowPlanTry(planOk, false, again)) return true;
	return again && !(gxOldDraws() & kGxOldShadowMarks) && gxDs3dShadowPlanTry(planOk, true, again);
}

// Task gxfast-transid: shadow draws in a carried range (gxDs3dTransIdPlan) stamp where they
// pass their group's stencil test, so the run's mask draw redraws them with that test,
// against a copy of the group's stencil texture its prepass keeps (s_shKeep: group ->
// slot, -1 none). False (bail) for more than kShKeepMax such groups.
static const int kShKeepMax = 4;
static s8 s_shKeep[kMaxTrans];
static int s_shKeepCount = 0;

// The group (index) whose draws hold indexlist position n, -1 none.
static int gxDs3dShadowGroupOf(int n)
{
	int lo = 0, hi = s_shGroupCount - 1;
	while (lo <= hi) {
		const int m = (lo + hi) >> 1;
		if (n < s_shGroups[m].d0) hi = m - 1;
		else if (n >= s_shGroups[m].d1) lo = m + 1;
		else return m;
	}
	return -1;
}

static bool gxDs3dCarryShadowKeep()
{
	memset(s_shKeep, -1, s_shGroupCount);
	s_shKeepCount = 0;
	for (int r = 1; r <= s_tagRunCount; ++r) {
		const GxDs3dTagRun &run = s_tagRuns[r];
		if (run.c0 < 0) continue;
		for (int n = run.c0; n < run.n0; ++n) {
			const int i = gfx3d.indexlist[n];
			const POLY &q = gfx3d.polylist->list[i];
			if (!gxDs3dShadowDraw(q)) continue;
			if (!s_planSlot[i]) return false;   // (plan cache full) its box is unknown here
			const GxDs3dPlanPoly &e = s_planPoly[s_planSlot[i] - 1];
			if (!e.sh) continue;
			const GxDs3dTransShape &b = s_planSh[e.sh - 1];
			if (b.x1 < run.x0 || b.x0 > run.x1 || b.y1 < run.y0 || b.y0 > run.y1) continue;
			const int g = gxDs3dShadowGroupOf(n);
			if (g < 0) return false;
			if (s_shKeep[g] >= 0) continue;
			if (s_shKeepCount == kShKeepMax) return false;
			s_shKeep[g] = (s8)s_shKeepCount++;
		}
	}
	return true;
}

// ---------------------------------------------------------------------------------
// Rear-plane clear image (DISP3DCNT bit 14; Task clearimage).
// GxFast only.
//
// rasterize.cpp's SoftRastRender replaces the uniform clear fragment's colour, depth and fog
// flag per pixel: colour = texture slot 2's RGB15 at ((y + yofs) & 255) * 256 + ((x + xofs) & 255)
// (CLRIMAGE_OFFSET's two bytes), alpha 31 where its bit 15 is set, else 0; depth =
// gfx3d_extendDepth_15_to_24 of slot 3's low 15 bits at the same address, its bit 15 the fog
// flag. The polygon ID stays CLEAR_COLOR's. Snapshot at VBlank end (gxDs3dGeomFramePrepare),
// where the eager raster reads it, into s_ciColor (the scrolled texels, Engine A's clear-only
// 3D layer and the readback; gxDs3dClearImage) and a Z24X8 texture of the depths, which
// gxDs3dClearDepth() draws with GX_ZT_REPLACE so the EFB starts from the CPU's exact 24-bit
// rear-plane depths. Texture VRAM changes only through a remap or a state load
// (gfx3d_texVramGen), so the snapshot is rebuilt only when that generation, a slot's bank or
// the offset moved: a static clear image costs nothing per frame.
// Not exact: GX's polygon depth against a per-pixel rear plane is the 24-bit compare of
// polygon/polygon intersections (a3_c28), now along every geometry/clear-image crossing, so
// GxAccurate bails (`clearimage`). GxFast bails too on W-buffer frames (the K-relative depth
// mapping, gxDs3dClearZ, would be per texel). Translucent polygons over an image with holes
// (Task trans-blendclear): kTransDstAlpha with the prefill, the image's alpha-0 texels as the
// alpha-0 pixels (gxDs3dClearImageTex).
// Task fog-edge: with fog, the texels whose slot-3 bit 15 is set are fogged on the CPU
// (gxDs3dClearImageFog, exact fog value, colour to 5 bits) into s_ciFog, which then stands in
// for s_ciColor; the fog pass masks against the per-pixel depths (kFogMaskCi). A fogged
// texel whose alpha would leave {0, 31} (an alpha-0 one pushed toward the fog alpha, an opaque
// one toward a fog alpha < 31) has no RGB15 form: `fog`.
// ---------------------------------------------------------------------------------
static u16 *s_ciColor;                 // 256 x 192 scrolled slot-2 texels (rasterize.cpp's clearImage[adr])
static u16 *s_ciDep;                   // the same texels of slot 3 (15-bit depth, bit 15 the fog flag)
static u16 *s_ciFog;                   // s_ciColor with the fogged texels fogged (gxDs3dClearImageFog)
static bool s_ciFogOn;                 // this frame shows s_ciFog
static struct { u32 ciGen, tableGen, fogColor; bool alphaOnly, valid, ok; } s_ciFogKey;
static u32 s_ciFogGen;
static u8 *s_ciZData;                  // 256 x 192 Z24X8 = RGBA8 tiles, R/G/B = depth bits 23-16 / 15-8 / 7-0
static GXTexObj s_ciZTex;
static u16 *s_ciTexData;               // 256 x 256 RGB5A3 of s_ciColor, built on demand (gxDs3dClearImageTex)
static GXTexObj s_ciTexObj;
static u32 s_ciTexGen;
static struct { u32 vramGen; const u8 *c, *d; u16 ofs; bool valid; } s_ciKey;
static u32 s_ciGen = 1;                // bumped by every rebuild; Engine A keys its clear-only layer on it
static u32 s_ciGenNext = 2;            // s_ciGen / s_ciFogGen come from one counter: never equal
static u32 s_ciSeq = 0xFFFFFFFF;       // the g_gfx3dRenderSeq the snapshot is this frame's for
static bool s_ciOpaque;                // no alpha-0 texel

static void gxDs3dClearImageSnap()
{
	s_ciSeq = 0xFFFFFFFF;
	u8 *const cs = MMU.texInfo.textureSlotAddr[2], *const ds = MMU.texInfo.textureSlotAddr[3];
	const u16 ofs = T1ReadWord(MMU.ARM9_REG, 0x356);   // CLRIMAGE_OFFSET
	const u32 vg = gfx3d_texVramGen();
	if (!(s_ciKey.valid && s_ciKey.vramGen == vg && s_ciKey.c == cs && s_ciKey.d == ds && s_ciKey.ofs == ofs)) {
		s_ciKey.valid = false;
		if (!s_ciColor) s_ciColor = (u16 *)memalign(32, kScreenW * kScreenH * sizeof(u16));
		if (!s_ciZData) s_ciZData = (u8 *)memalign(32, kScreenW * kScreenH * 4);
		if (!s_ciDep) s_ciDep = (u16 *)malloc(kScreenW * kScreenH * sizeof(u16));
		if (!s_ciColor || !s_ciZData || !s_ciDep) return;
		gxDs3dGpuReuseWait();   // s_ciZData is a texture of the last pass
		const int xo = ofs & 0xFF, yo = (ofs >> 8) & 0xFF;
		bool opaque = true;
		for (int y = 0; y < kScreenH; ++y) {
			const u32 row = (u32)((y + yo) & 255) << 9;   // bytes
			u16 *co = s_ciColor + y * kScreenW, *dp = s_ciDep + y * kScreenW;
			u8 *zt = s_ciZData + ((y >> 2) * (kScreenW >> 2) << 6) + ((y & 3) << 3);
			for (int x = 0; x < kScreenW; ++x) {
				const u32 a = row + ((u32)((x + xo) & 255) << 1);
				const u16 c = T1ReadWord(cs, a);
				co[x] = c;
				opaque &= (c >> 15) != 0;
				dp[x] = T1ReadWord(ds, a);
				const u32 z = gfx3d_extendDepth_15_to_24(dp[x] & 0x7FFF);
				u8 *t = zt + ((x >> 2) << 6) + ((x & 3) << 1);
				t[0] = 0xFF; t[1] = (u8)(z >> 16); t[32] = (u8)(z >> 8); t[33] = (u8)z;
			}
		}
		DCFlushRange(s_ciZData, kScreenW * kScreenH * 4);
		// RGBA8 is Z24X8's texel layout (GX_TF_Z24X8 = 0x16: the ZTF flag on format 6).
		GX_InitTexObj(&s_ciZTex, s_ciZData, kScreenW, kScreenH, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&s_ciZTex, GX_NEAR, GX_NEAR);
		s_texDirty = true;
		s_ciOpaque = opaque;
		s_ciGen = s_ciGenNext++;
		s_ciKey.vramGen = vg; s_ciKey.c = cs; s_ciKey.d = ds; s_ciKey.ofs = ofs; s_ciKey.valid = true;
	}
	s_ciSeq = g_gfx3dRenderSeq;
}

static inline bool gxDs3dClearImageLive() { return gfx3d.enableClearImage && s_ciSeq == g_gfx3dRenderSeq; }

// Task fog-edge: rasterize.cpp's fog of the clear image's fragments (those with the slot-3 fog
// flag), for gxDs3dFrameGate (fog on, CommonSettings.GFX3D_Fog). Sets s_ciFogOn; false when a
// fogged texel's alpha leaves {0, 31}. Rebuilt only when the image, the fog table, the fog
// colour or the alpha-only bit changed.
static bool gxDs3dClearImageFog()
{
	gxDs3dFogEnsureTable();
	const bool alphaOnly = gfx3d.enableFogAlphaOnly;
	if (!(s_ciFogKey.valid && s_ciFogKey.ciGen == s_ciGen && s_ciFogKey.tableGen == s_fogTableGen &&
	      s_ciFogKey.fogColor == gfx3d.fogColor && s_ciFogKey.alphaOnly == alphaOnly)) {
		s_ciFogKey.valid = false;
		if (!s_ciFog) s_ciFog = (u16 *)malloc(kScreenW * kScreenH * sizeof(u16));
		if (!s_ciFog) return false;
		const u32 fc = gfx3d.fogColor, fa = (fc >> 16) & 0x1F;
		const u32 fr = GFX3D_5TO6(fc & 0x1F), fg = GFX3D_5TO6((fc >> 5) & 0x1F), fb = GFX3D_5TO6((fc >> 10) & 0x1F);
		bool ok = true, any = false;
		for (int i = 0; i < kScreenW * kScreenH && ok; ++i) {
			u16 c = s_ciColor[i];
			const u16 d = s_ciDep[i];
			if (d & 0x8000) {
				const u32 f = gxDs3dFogAt(gfx3d_extendDepth_15_to_24(d & 0x7FFF));
				const u32 a = (c & 0x8000) ? 31 : 0;
				if ((((128 - f) * a + fa * f) >> 7) != a) ok = false;
				if (f && a && !alphaOnly) {
					// 6-bit result, kept to 5 bits (Engine A's layer and the readback read RGB15)
					const u32 r = (((128 - f) * GFX3D_5TO6(c & 0x1F) + fr * f) >> 7) >> 1;
					const u32 g = (((128 - f) * GFX3D_5TO6((c >> 5) & 0x1F) + fg * f) >> 7) >> 1;
					const u32 b = (((128 - f) * GFX3D_5TO6((c >> 10) & 0x1F) + fb * f) >> 7) >> 1;
					const u16 o = (u16)(0x8000 | r | (g << 5) | (b << 10));
					any |= o != c;
					c = o;
				}
			}
			s_ciFog[i] = c;
		}
		s_ciFogKey.ciGen = s_ciGen; s_ciFogKey.tableGen = s_fogTableGen; s_ciFogKey.fogColor = fc;
		s_ciFogKey.alphaOnly = alphaOnly; s_ciFogKey.ok = ok; s_ciFogKey.valid = true;
		s_ciFogOn = ok && any;
		if (s_ciFogOn) s_ciFogGen = s_ciGenNext++;
	}
	return s_ciFogKey.ok;
}

// The image this frame shows: s_ciFog when a fogged frame changed a texel (s_ciFogOn, set by
// this frame's gate), else s_ciColor.
static inline bool gxDs3dClearImageFogged() { return s_ciFogOn && s_gateFog; }

const u16 *gxDs3dClearImage(u32 *gen)
{
	if (!gxDs3dClearImageLive()) return NULL;
	const bool fogged = gxDs3dClearImageFogged();
	if (gen) *gen = fogged ? s_ciFogGen : s_ciGen;
	return fogged ? s_ciFog : s_ciColor;
}

GXTexObj *gxDs3dClearImageTex()
{
	u32 gen;
	const u16 *src = gxDs3dClearImage(&gen);
	if (!src) return NULL;
	if (s_ciTexData && s_ciTexGen == gen) return &s_ciTexObj;
	const u32 bytes = (u32)kScreenW * 256 * sizeof(u16);
	if (!s_ciTexData) {
		s_ciTexData = (u16 *)memalign(32, bytes);
		if (!s_ciTexData) return NULL;
		memset(s_ciTexData, 0, bytes);   // rows 192.. transparent, never sampled
	}
	gxDs3dGpuReuseWait();   // the last pass's background (gxDsEngineA3dReadback)
	for (int y = 0; y < kScreenH; ++y)
		for (int x = 0; x < kScreenW; ++x) {
			const u16 c = src[y * kScreenW + x];
			const u16 o = (c & 0x8000) ? (u16)(0x8000 | ((c & 0x1F) << 10) | (c & 0x3E0) | ((c >> 10) & 0x1F)) : 0;
			s_ciTexData[(((y >> 2) * (kScreenW >> 2) + (x >> 2)) << 4) + ((y & 3) << 2) + (x & 3)] = o;
		}
	DCFlushRange(s_ciTexData, bytes);
	GX_InitTexObj(&s_ciTexObj, s_ciTexData, kScreenW, 256, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_ciTexObj, GX_NEAR, GX_NEAR);
	s_ciTexGen = gen;   // no GX call here: the caller invalidates TMEM under vidmutex
	return &s_ciTexObj;
}

// ---------------------------------------------------------------------------------
// Task ge-lane: the GxFast stream lane (gfx3d.cpp's stream lane section). A lane run's polygons
// are opaque modulate ones with a full-screen viewport, never stored as POLYs: the run is drawn
// from its recorded object-space vertices (s16, exact) with GX's own transform, clipper and
// cull (gxDs3dLaneDraw), as one GX primitive (a triangle strip as a GX strip, a quad strip as GX
// quads) and per-vertex matrix indices for the run's matrices (PNMTX2-9), before the stored
// polygons. What it changes against the stored path:
//  - clipping: GX's (homogeneous, float) instead of GFX3D_Clipper's N-gon, so a clipped edge's
//    pixels and its interpolated colour / texcoord can differ slightly;
//  - culling: GX's, per triangle (POLYGON_ATTR bit 6 alone = GX_CULL_BACK: GX's facing is the
//    DS's mirrored), not the DS's per polygon (a non-planar quad's two halves can differ);
//  - order: the lane runs are drawn first, in submission order, not y-sorted among the stored
//    opaque polygons, so the winner of an exact depth tie can differ;
//  - a skinned polygon's vertices each keep their own matrix (the stored path re-derives them,
//    gxDs3dMixedObj).
// W-buffer frames: GX's clip in z must also be the DS's near and far planes, which for a
// projection with depth affine in w are w = n and w = f. The frame's depth mapping
// becomes C (1 - K/w) with K = n and C putting w = f at depth 1 (gxDs3dWSetup; the stored
// polygons' vertices widen [K, f] if they reach past it). With several near / far pairs K and C
// take the widest range and each run is clipped at its own planes (gxDs3dLanePlanes).
// Frames the pass can't draw this way are refused here (kGateLane: not GxFast, a matrix the
// fold can't take, mixed projections in a run), and gfx3d_VBlankEndSignal then materializes the lane into the list.
// ---------------------------------------------------------------------------------

// Polygon i of a lane run: its vertices (run-relative), in the DS's order (gfx3d.cpp SetVertex).
static inline int gxDs3dLanePolyVerts(int fmt, int i, int *v)
{
	switch (fmt) {
		case 0: v[0] = 3 * i; v[1] = 3 * i + 1; v[2] = 3 * i + 2; return 3;
		case 1: v[0] = 4 * i; v[1] = 4 * i + 1; v[2] = 4 * i + 2; v[3] = 4 * i + 3; return 4;
		case 2: v[0] = (i & 1) ? i + 1 : i; v[1] = (i & 1) ? i : i + 1; v[2] = i + 2; return 3;
		default: v[0] = 2 * i; v[1] = 2 * i + 1; v[2] = 2 * i + 3; v[3] = 2 * i + 2; return 4;
	}
}
// The vertices a run's completed polygons use (a trailing incomplete one's are left out).
static inline int gxDs3dLaneVertCount(const GeLaneRun &r)
{
	const int n = r.npolys;
	switch (r.fmt) {
		case 0: return 3 * n;
		case 1: return 4 * n;
		case 2: return n ? n + 2 : 0;
		default: return n ? 2 * n + 2 : 0;
	}
}
// The projection's depth row as z = alpha w + beta (perspective x affine, gxDs3dFastXformBuild's
// Z-buffer test); false for an orthographic or any other one.
static bool gxDs3dDepthAffine(const float *P, float &alpha, float &beta)
{
	const float eps = 1e-4f;
	if (fabsf(gxDs3dM(P, 3, 0)) <= eps && fabsf(gxDs3dM(P, 3, 1)) <= eps && fabsf(gxDs3dM(P, 3, 2)) <= eps) return false;
	int k = 0;
	for (int c = 1; c < 3; ++c)
		if (fabsf(gxDs3dM(P, 3, c)) > fabsf(gxDs3dM(P, 3, k))) k = c;
	alpha = gxDs3dM(P, 2, k) / gxDs3dM(P, 3, k);
	float scale = 0;
	for (int c = 0; c < 3; ++c) { const float a = fabsf(gxDs3dM(P, 2, c)); scale = a > scale ? a : scale; }
	for (int c = 0; c < 3; ++c)
		if (fabsf(gxDs3dM(P, 2, c) - alpha * gxDs3dM(P, 3, c)) > eps * (scale > 1.0f ? scale : 1.0f))
			return false;
	beta = gxDs3dM(P, 2, 3) - alpha * gxDs3dM(P, 3, 3);
	return true;
}

// Its near and far planes in w (far: INFINITY without one in front, SM64DS: alpha 1). 0, or the gate's refusal.
static int gxDs3dNearFar(const float *P, float &n, float &f)
{
	float a, b;
	if (!gxDs3dDepthAffine(P, a, b)) return 2;
	n = -b / (1.0f + a);
	f = b / (1.0f - a);
	if (!(n > 0.0f)) return 3;
	if (!(f > n) || !(f < 1e30f)) f = INFINITY;
	return 0;
}

// The gate's part for the lane runs (see above): their textures (s_texUse / requireTex as the
// polygon walk), IDs, fog redraw, and whether the pass can draw each one's matrices.
#ifdef GE_LANESTATS
static int s_lnWhy;   // which gxDs3dLaneGate refusal (1-based, in source order)
#define GXDS3D_LNWHY(k) (s_lnWhy = (k), kGateLane)
#else
#define GXDS3D_LNWHY(k) kGateLane
#endif
// Task polyrec: it reads each run's GeLaneKey (16 bytes, not GeLaneRun's 52) and each slot's
// POLYLIST::mtxKey (2 bytes, not POLYMTX's 128). A slot whose projection epoch is the last built
// slot's has its proj bitwise (gxDs3dFastXformBuild's x.proj, the depth-affine test and its near /
// far are functions of proj, wbuf and s_wC, fixed for the call): that slot passed all of them, so
// only the modelview's last row (mtxKey bit 15) is left to check. Same decisions as building every
// slot. -DDSA_GXGEOM_MUTATE_LANEKEY: GeLaneRun and every slot's matrices, as before.
static int gxDs3dLaneGate(const GeLaneRun *lr, int nlr, const GeLaneVtx *lv, bool requireTex, int &texUseN, u64 &ids)
{
	const bool wbuf = gfx3d.wbuffer != 0;
	const POLYMTX *const mtx = gfx3d.polylist->mtx;
	const u16 *const mkey = gfx3d.polylist->mtxKey;
	const GeLaneKey *const lk = gfx3d_laneKeys(gfx3d.polylist);
#ifndef DSA_GXGEOM_MUTATE_LANEKEY
	const GeLaneKey *prev = NULL;
#endif
	int lastSlot = -1;
	u32 lastEpoch = 0xFFFFFFFF;   // the projection epoch lastKey was built from
#ifdef DSA_GXGEOM_VISCHECK
	int lastBuilt = -1;           // (its slot)
#endif
	u32 lastKey[7] = { 0 };
	bool haveNF = false;
	float n0 = 0, f0 = 0, n1 = 0, f1 = 0;   // the first pair, and the range of all
	s_lnPlanes = false;
	for (int k = 0; k < nlr; ++k) {
		s_lnLate += gxDs3dLaneLate(lk[k].texParam);
#ifndef DSA_GXGEOM_MUTATE_LANEKEY
		const GeLaneKey &r = lk[k];
#ifdef DSA_GXGEOM_VISCHECK
		{
			const GeLaneRun &q = lr[k];
			++s_chkLane;
			const bool skipQ = !q.npolys || !((q.polyAttr >> 6) & 3);
			if (skipQ != !((r.polyAttr >> 6) & 3)) ++s_chkLaneBad;
			else if (!skipQ && (r.polyAttr != q.polyAttr || r.texParam != q.texParam || r.texPalette != q.texPalette ||
			                    r.slotLo != q.slotLo || r.slotHi != q.slotHi)) ++s_chkLaneBad;
			for (int sl = q.slotLo; sl <= q.slotHi; ++sl)
				if (((mkey[sl] & 0x8000) == 0) != gfx3d_mtxAffine(mtx[sl].mv)) ++s_chkLaneBad;
		}
#endif
		if (!((r.polyAttr >> 6) & 3)) continue;   // draws nothing (no polygon yet: bits clear)
		// (an object's strips: the texture and the matrices were checked with the last run)
		if (prev && r.texParam == prev->texParam && r.texPalette == prev->texPalette && r.slotLo == prev->slotHi && r.slotHi == r.slotLo) {
			if (r.polyAttr != prev->polyAttr) {
				ids |= 1ull << ((r.polyAttr >> 24) & 0x3F);
				((r.polyAttr & 0x8000) ? s_opIdFog : s_opIdUnf) |= 1ull << ((r.polyAttr >> 24) & 0x3F);
				if (r.polyAttr & 0x8000) s_gateFogOpq = true;
				else if (s_gateFogPass) { s_gateFogRedraw = true; s_gateFogTr |= gxDs3dLaneLate(r.texParam); }
			}
			prev = &r;
			continue;
		}
		prev = &r;
#else
		const GeLaneRun &r = lr[k];
		if (!r.npolys || !((r.polyAttr >> 6) & 3)) continue;   // draws nothing
#endif
		ids |= 1ull << ((r.polyAttr >> 24) & 0x3F);
		((r.polyAttr & 0x8000) ? s_opIdFog : s_opIdUnf) |= 1ull << ((r.polyAttr >> 24) & 0x3F);
		if (r.polyAttr & 0x8000) s_gateFogOpq = true;
		else if (s_gateFogPass) { s_gateFogRedraw = true; s_gateFogTr |= gxDs3dLaneLate(r.texParam); }
		POLY p;
		memset(&p, 0, sizeof(p));
		p.polyAttr = r.polyAttr; p.texParam = r.texParam; p.texPalette = r.texPalette;   // (lane runs: viewport 0xBFFF0000, not read here)
		if (gxDs3dTexFormat(p) != 0) {
			const u32 amode = gxDs3dTexAMode(p);
			if (requireTex) {
				const int t = gxDs3dTexFind(gxDs3dTexKey(p.texParam), p.texPalette, amode);
				if (s_texPrepSeq != g_gfx3dRenderSeq || t < 0 || s_texK[t].seq != s_texPrepSeq)
					return kGateTexNotReady;
			}
			if (texUseN <= kTexUseCap) {   // (as the polygon walk)
				const GxDs3dTexUse *const u = texUseN ? &s_texUse[texUseN - 1] : NULL;
				if (!u || gxDs3dTexKey(u->texParam) != gxDs3dTexKey(p.texParam) || u->pal != p.texPalette || u->amode != amode) {
					if (texUseN < kTexUseCap) { GxDs3dTexUse &e = s_texUse[texUseN]; e.texParam = p.texParam; e.pal = p.texPalette; e.amode = amode; }
					++texUseN;
				}
			}
		}
		u32 runKey[7];
		for (int sl = r.slotLo; sl <= r.slotHi; ++sl) {
#ifndef DSA_GXGEOM_MUTATE_LANEKEY
			if (sl != lastSlot && (mkey[sl] & 0x7FFF) == lastEpoch) {
#ifdef DSA_GXGEOM_VISCHECK
				if (memcmp(mtx[sl].proj, mtx[lastBuilt].proj, sizeof(mtx[sl].proj))) ++s_chkLaneBad;
#endif
				if (mkey[sl] & 0x8000) return GXDS3D_LNWHY(1);   // (gfx3d_mtxAffine: gxDs3dFastXformBuild's first refusal)
				lastSlot = sl;
			}
#endif
			if (sl != lastSlot) {
				lastEpoch = mkey[sl] & 0x7FFF;
#ifdef DSA_GXGEOM_VISCHECK
				lastBuilt = sl;
#endif
				p.projMatrix = mtx[sl].proj; p.mvMatrix = mtx[sl].mv;
				GxDs3dFastXform x;
				if (!gxDs3dFastXformBuild(p, x, wbuf, 1.0f)) return GXDS3D_LNWHY(1);
				if (wbuf && x.projType != GX_ORTHOGRAPHIC) {
					// (an orthographic one has no near / far plane in w: its depth is clamped, see gxDs3dWSetup)
					float nn, ff;
					if (const int why = gxDs3dNearFar(p.projMatrix, nn, ff)) { (void)why; return GXDS3D_LNWHY(why); }
					if (!haveNF) { n0 = n1 = nn; f0 = f1 = ff; haveNF = true; }
					else if (fabsf(nn - n0) > 1e-5f * n0 || (ff == INFINITY) != (f0 == INFINITY) ||
					         (ff != INFINITY && fabsf(ff - f0) > 1e-5f * f0)) {
						// C.O.P. The Recruit: the sky with a far plane of 1024, the city with 256. Each keeps its own (gxDs3dLanePlanes).
						s_lnPlanes = true;
						n1 = nn < n1 ? nn : n1; f1 = ff > f1 ? ff : f1;
					} else { nn = n0; ff = f0; }
					x.proj[2][2] = nn; x.proj[2][3] = ff;   // (for lastKey: a run has one pair)
				}
				{
					const int o = x.projType == GX_ORTHOGRAPHIC ? 3 : 2;
					const float pv[6] = { x.proj[0][0], x.proj[0][o], x.proj[1][1], x.proj[1][o], x.proj[2][2], x.proj[2][3] };
					memcpy(lastKey, pv, sizeof(pv));
					lastKey[6] = x.projType;
				}
				lastSlot = sl;
			}
			// the run's slots must share their projection (W: the canonical one, or one orthographic depth)
			{
				if (sl == r.slotLo) memcpy(runKey, lastKey, sizeof(runKey));
				else if (memcmp(runKey, lastKey, sizeof(runKey))) return GXDS3D_LNWHY(5);
			}
		}
		if (r.slotHi - r.slotLo >= 8) {
			// drawn a polygon at a time (gxDs3dLaneDraw): each one's slots must fit PNMTX2-9
			const GeLaneRun &q = lr[k];
			for (int i = 0; i < q.npolys; ++i) {
				int v[4];
				const int n = gxDs3dLanePolyVerts(q.fmt, i, v);
				int lo = 0xFFFF, hi = 0;
				for (int j = 0; j < n; ++j) {
					const int sl = lv[q.v0 + v[j]].slot;
					lo = sl < lo ? sl : lo; hi = sl > hi ? sl : hi;
				}
				if (hi - lo >= 8) return GXDS3D_LNWHY(6);
			}
		}
	}
	if (wbuf) {
		s_lnNear = n1; s_lnFar = f1;
		if (!haveNF) s_lnNear = s_lnFar = 0;   // (nothing drawn: gxDs3dWSetup keeps the stored polygons' K)
	}
	return kGateOk;
}

static bool s_lateRefused = false;       // the last refusal was for late lane runs alone (gxDs3dLateDraw)
bool gxDs3dLateRefused() { return s_lateRefused; }

// The late runs' textures, now that they are converted: are all solid?
static bool gxDs3dLateTexOk()
{
	if (!s_lnLate) return true;
	const GeLaneRun *lr;
	const GeLaneVtx *lv;
	const int nlr = gfx3d_laneRuns(gfx3d.polylist, &lr, &lv);
	POLY p;
	for (int k = 0; k < nlr; ++k) {
		if (!gxDs3dLaneLate(lr[k].texParam)) continue;
		p.polyAttr = lr[k].polyAttr; p.texParam = lr[k].texParam; p.texPalette = lr[k].texPalette;
		if (!gxDs3dSolid(p)) return false;
	}
	return true;
}

// requireTex: textured polygons need a texture prepared for this frame (false only
// for the VBlank-end call that decides whether to prepare them).
static bool s_gateEdge;                  // the frame's outlines are drawn (gxDs3dEdgePass)
static bool gxDs3dEdgeOn();

static int gxDs3dFrameGate(bool requireTex)
{
	if (!gfx3d.polylist || !gfx3d.vertlist) return kGateNoList;
	const int polycount = gfx3d.polylist->count;
	const GeLaneRun *lr;
	const GeLaneVtx *lv;
	const int nlr = gfx3d_laneRuns(gfx3d.polylist, &lr, &lv);   // Task ge-lane (see its section)
	const bool fast = gxRenderModeIsFast();
	if (polycount <= 0 && !nlr && (!fast || gfx3d.enableClearImage)) return kGateEmpty;   // (fog without a polygon: the rear plane's alone, below)
	if (gfx3d.polylist->mtxOverflow) return kGatePolyMtx;   // POLYMTX pool full: zero matrices (gfx3d.h)
	if (nlr && !fast) return kGateLane;
	// W-buffer mode: GxFast only, drawn with the depth mapping of gxDs3dWDepthInv()
	// (see s_wK). GX's 24-bit D = 1 - K/w buckets w differently from the CPU's
	// floor(4096*w), so near-ties can resolve differently: not exact, GxAccurate bails.
	if (gfx3d.wbuffer && !fast) return kGateWbuffer;
	// Rear-plane clear image (see its section): GxFast, Z-buffer, snapshot taken.
#ifdef DSA_GXGEOM_MUTATE_CLEARIMAGE
	if (gfx3d.enableClearImage) return kGateClearImage;   // mutation: the pre-change bail, for A/B
#elif defined(DSA_GXGEOM_MUTATE_FOGEDGE)
	// mutation (Task fog-edge): the pre-change bail on clear image + fog, for A/B
	if (gfx3d.enableClearImage && (!fast || gfx3d.wbuffer || gfx3d.enableFog || !gxDs3dClearImageLive()))
		return kGateClearImage;
#else
	if (gfx3d.enableClearImage && (!fast || gfx3d.wbuffer || !gxDs3dClearImageLive()))
		return kGateClearImage;
#endif
	// Antialiasing is deliberately not checked: rasterize.cpp never implements it.
	// Edge marking: GxFast draws the outlines from the polygon IDs its pass leaves in the EFB alpha
	// (gxDs3dEdgePass); close to rasterize.cpp's, not exact, so GxAccurate bails.
#ifdef DSA_GXGEOM_MUTATE_EDGEBAIL
	if (gfx3d.enableEdgeMarking) return kGateEdge;     // mutation: the pre-change bail, for A/B
#else
	if (gfx3d.enableEdgeMarking && !fast) return kGateEdge;
#endif
	s_gateEdge = fast && (polycount > 0 || nlr) && gxDs3dEdgeOn();   // (no polygon: the layer beneath may be a loaded state's image, whose alpha the pass must leave)
	s_gateFog = gfx3d.enableFog && CommonSettings.GFX3D_Fog;
	s_gateFogPass = s_gateFogColor = s_gateFogAlpha = false;
	s_fogMask = kFogMaskGeom;
	s_clearFragFog = s_fogClear = false;
	if (gfx3d.enableFog) {
		// Task gxfast-fog: GxFast draws fog as a post-pass (gxDs3dApplyFogFast: the GX depth
		// buffer's top byte looked up in a 256-entry copy of the CPU's fogTable through an
		// indirect stage, blended toward the fog colour on every pixel the geometry wrote).
		// GxAccurate bails (8-bit depth buckets are not the CPU's 15-bit fogIndex).
		// Per-polygon fog-enable bits: pixels whose opaque polygon has none are masked out of
		// the pass (gxDs3dFogRedrawMask); translucent ones are fogged anyway (GxFast gap).
		// Task fog-edge, the rest of rasterize.cpp's fog in GxFast:
		// - alpha-only fog (DISP3DCNT bit 6): the colour blend is skipped.
		// - fog alpha != 31: the pass also writes the CPU's alpha (s_gateFogAlpha, the alpha
		//   LUT), which only an RGBA6 EFB keeps, so these frames are drawn and read back by
		//   gxDsEngineA3dReadback (gxDs3dGeomFrameNeedsAlpha), never as the overlay.
		// - a fogged uniform rear plane (clear colour bit 15): with clear alpha 31 the pass
		//   fogs every pixel (kFogMaskAll: the cleared ones still hold the clear depth, and a
		//   translucent polygon over the clear is fogged as the CPU fogs its blend); with
		//   clear alpha < 31 the cleared pixels are not in the EFB (holes), so the clear
		//   fragment is fogged on the CPU instead (exact; gxDs3dClearFrag, Engine A's layer).
		// - a clear image: its fogged texels are fogged on the CPU (gxDs3dClearImageFog) and
		//   the pass masks per pixel (kFogMaskCi).
		// -DDSA_GXGEOM_MUTATE_FOGEDGE restores the bails on all of these.
#ifdef DSA_GXGEOM_MUTATE_FOGEDGE
#ifdef DSA_GXGEOM_FOGANYALPHA
		// measurement only (a3_c29 uses fog alpha 24): skip the fog-alpha check
		if (!fast || gfx3d.enableFogAlphaOnly ||
#else
		if (!fast || gfx3d.enableFogAlphaOnly || ((gfx3d.fogColor >> 16) & 0x1F) != 31 ||
#endif
		    (gfx3d_rasterClearColor() & 0x8000)) {
			return kGateFog;
		}
#else
		if (!fast) return kGateFog;
		if (s_gateFog) {
			const u32 fa = (gfx3d.fogColor >> 16) & 0x1F;
			s_gateFogColor = !gfx3d.enableFogAlphaOnly;
			s_gateFogAlpha = fa != 31;
			if (gfx3d.enableClearImage) {
				if (!gxDs3dClearImageFog()) return kGateFog;
				s_fogMask = kFogMaskCi;
			} else if (gfx3d_rasterClearColor() & 0x8000) {
				const u32 cc = gfx3d_rasterClearColor(), ca = (cc >> 16) & 0x1F;
				if (ca == 31) {
					s_fogMask = kFogMaskAll;
				} else {
					// rasterize.cpp's clear fragment through its fog loop
					gxDs3dFogEnsureTable();
					const u32 f = gxDs3dFogAt(gfx3d_rasterClearDepth());
					const u32 fc = gfx3d.fogColor;
					const u32 c6[3] = { GFX3D_5TO6((cc >> 10) & 0x1F), GFX3D_5TO6((cc >> 5) & 0x1F), GFX3D_5TO6(cc & 0x1F) };
					const u32 f6[3] = { GFX3D_5TO6((fc >> 10) & 0x1F), GFX3D_5TO6((fc >> 5) & 0x1F), GFX3D_5TO6(fc & 0x1F) };
					s_clearFrag[0] = (u8)(((128 - f) * ca + fa * f) >> 7);
					for (int k = 0; k < 3; ++k)
						s_clearFrag[1 + k] = (u8)(s_gateFogColor ? ((128 - f) * c6[k] + f6[k] * f) >> 7 : c6[k]);
					s_clearFragFog = true;
				}
			}
			// alpha-only with fog alpha 31 leaves every pixel the pass would touch as it is
			s_gateFogPass = s_gateFogColor || s_gateFogAlpha;
		}
#endif
	}
#ifdef DSA_GXGEOM_MUTATE_FOGEDGE
	s_gateFogPass = s_gateFogColor = s_gateFog;
#endif

	bool anyTrans = false, anyShadow = false, fogTr = false;   // fogTr: a translucent polygon may fog a pixel (below)
	s_lnLate = 0;
	g_gxDs3dSolidLane = s_lateRefused = false;
#ifndef DSA_GXGEOM_NOVISCACHE
	s_visKey.valid = false;
#endif
	s_gateHasTrans = false;
	s_transMode = kTransPlain;
	s_transPrefill = false;
	s_gateFogRedraw = false;
	s_gateFogOpq = s_gateFogTr = false;
	s_opIdFog = s_opIdUnf = 0;
	s_gateToon = false;
	s_shGroupCount = 0;
	s_shIdAt = -1;
	// Task rec-prep-opt: the walk's by-products (s_gateNOpq, s_texUse), valid once it completes
	s_gateNOpq = -1;
	s_texUseList = NULL;
	int nOpq = 0, texUseN = 0;
	u32 opIds0 = 0, opIds1 = 0, unfIds0 = 0, unfIds1 = 0, fogIds0 = 0, fogIds1 = 0;
	bool opShadow = false;
#ifdef DSA_GXGEOM_MUTATE_FASTPROJ
	const POLY *lastP = NULL;   // last polygon whose matrices passed fastproj
#endif
	for (int i = 0; i < polycount; ++i) {
#if DSA_GX3D_PFDIST > 0
		// (Task gx3d-prefetch) the vertices only where the walk below reads them: GxAccurate,
		// outcodes not known, or unclipped with the facing not known
		if (i + 2 * kPfDist < polycount) gxDs3dPfRange(&gfx3d.polylist->list[i + 2 * kPfDist], sizeof(POLY));
		if (i + kPfDist < polycount) {
			const POLY &q = gfx3d.polylist->list[i + kPfDist];
			if (!fast || !(q.clipOr & 0x80) || (!(q.clipOr & 0x7F) && !(q.face & 0x80))) gxDs3dPfData(q, kPfVerts);
		}
#endif
		POLY &p = gfx3d.polylist->list[i];   // isTranslucent() is non-const in POLY
		if (!p.isTranslucent()) {
			const u32 id = (u32)gxDs3dPolyId(p);
			++nOpq;
			if (id < 32) opIds0 |= 1u << id; else opIds1 |= 1u << (id - 32);
			opShadow |= gxDs3dPolyMode(p) == 3;
			if (p.polyAttr & 0x8000) { s_gateFogOpq = true; if (id < 32) fogIds0 |= 1u << id; else fogIds1 |= 1u << (id - 32); }
			else if (id < 32) unfIds0 |= 1u << id; else unfIds1 |= 1u << (id - 32);
		}
		// Shadow volumes (see the shadow section): GxFast, RGB8 EFB. Task shadow-cases: opaque-list
		// ones too, except a drawing one without POLYGON_ATTR bit 15 in a frame whose fog
		// redraw puts the unfogged colour back (that redraw leaves mode 3 out).
		// -DDSA_GXGEOM_MUTATE_SHOPAQUE: any opaque-list one bails (shwhy 8), as before.
		if (gxDs3dPolyMode(p) == 3) {
#ifdef DSA_GXGEOM_MUTATE_SHOPAQUE
			const bool opBail = !p.isTranslucent();
#else
			const bool opBail = !p.isTranslucent() && s_gateFogPass && !(p.polyAttr & 0x8000) && gxDs3dShadowDraw(p);
#endif
			if (!fast || opBail || (rmode && rmode->aa)) {
				GXDS3D_SHWHY(!fast ? 9 : opBail ? 8 : 10);
				return kGateShadow;
			}
			anyShadow = true;
		}
		if (s_gateFogPass && !(p.polyAttr & 0x8000) && gxDs3dPolyMode(p) != 3 &&
		    (!p.isTranslucent() || (gxDs3dTransDraws(p) && !(gxOldDraws() & kGxOldFogMask)))) { s_gateFogRedraw = true; s_gateFogTr |= p.isTranslucent(); }
		if (p.isTranslucent()) {
			// GxFast only (see the translucent section): GX's 8-bit blend is +-1 LSB.
			if (!fast) return kGateTranslucent;
			// Task trans-blendclear: a clear of alpha < 31 and blending off are drawn with the
			// 3D alpha kept (s_transMode, after the loop); the mutations restore the bails.
#ifdef DSA_GXGEOM_MUTATE_TRANSCLEAR
			if (gfx3d.enableClearImage ? !s_ciOpaque : ((gfx3d_rasterClearColor() >> 16) & 0x1F) != 31)
				return kGateTransClear;
#endif
#ifdef DSA_GXGEOM_MUTATE_TRANSBLEND
			if (!gfx3d.enableAlphaBlending) return kGateTransBlend;
#endif
			anyTrans = true;
			fogTr |= (p.polyAttr & 0x8000) && gxDs3dShadowA31(p);
		}
		// POLYGON_ATTR bit 14: depth test EQUAL (rasterize.cpp's decalMode). GX_EQUAL on GX's
		// own depth is not the CPU's quantized equality, so GxAccurate bails; GxFast draws it
		// with GX_EQUAL (see the depth-equal note at gxDs3dFastPoly), shadow-mode ones too (Task
		// shadow-cases: masks count and draws test/draw with GX_EQUAL; -DDSA_GXGEOM_MUTATE_SHDEQ: bail).
#ifdef DSA_GXGEOM_MUTATE_DEQBAIL
		if (p.polyAttr & (1 << 14)) return kGateDepthEqual;   // mutation: the pre-change bail, for A/B
#elif defined(DSA_GXGEOM_MUTATE_SHDEQ)
		if ((p.polyAttr & (1 << 14)) && (!fast || gxDs3dPolyMode(p) == 3)) return kGateDepthEqual;
#else
		if ((p.polyAttr & (1 << 14)) && !fast) return kGateDepthEqual;
#endif
		// modulate, toon/highlight (as a flat colour, gxDs3dToonOk), shadow (above) and, GxFast
		// only, decal (its TEV lerp + 31/32 scale is not the CPU's integer table, see the decal
		// section). -DDSA_GXGEOM_MUTATE_DECAL: decal bails in GxFast too.
		const bool toon = gxDs3dPolyMode(p) == 2;
#ifdef DSA_GXGEOM_MUTATE_DECAL
		if (gxDs3dPolyMode(p) == 1) return kGatePolyMode;
#else
		if (gxDs3dPolyMode(p) == 1 && !fast) return kGatePolyMode;
#endif
		if (toon && !gxDs3dToonOk(p, fast)) return kGateToon;
		s_gateToon |= toon;
		if (gxDs3dTexFormat(p) != 0) {
			// Every format goes through texcache's decoder (see the textured section);
			// A3I5/A5I3 (translucent, GxFast only) are baked to RGBA8 per polygon alpha.
			const u32 amode = gxDs3dTexAMode(p);
			if (requireTex) {
				const int k = gxDs3dTexFind(gxDs3dTexKey(p.texParam), p.texPalette, amode);
				if (s_texPrepSeq != g_gfx3dRenderSeq || k < 0 || s_texK[k].seq != s_texPrepSeq)
					return kGateTexNotReady;
			}
#ifndef DSA_GXGEOM_MUTATE_TEXLIST
			if (texUseN <= kTexUseCap) {   // (kTexUseCap + 1: overflowed)
				const GxDs3dTexUse *const u = texUseN ? &s_texUse[texUseN - 1] : NULL;
				if (!u || gxDs3dTexKey(u->texParam) != gxDs3dTexKey(p.texParam) || u->pal != p.texPalette || u->amode != amode) {
					if (texUseN < kTexUseCap) { GxDs3dTexUse &e = s_texUse[texUseN]; e.texParam = p.texParam; e.pal = p.texPalette; e.amode = amode; }
					++texUseN;
				}
			}
#endif
			if (!fast && !toon && !gxDs3dTexColorExact(p)) return kGateTexColor;
		}
		if (p.type != 3 && p.type != 4) return kGateType;
		// The DS interpolates a quad's colours natively along its edges and spans; GX splits
		// GX_QUADS into two triangles. Up to 6 steps apart for four different vertex colours
		// (a3_c37, 4653 px), so GxAccurate takes untextured quads only with one flat colour
		// (textured ones already need it, gxDs3dTexColorExact). GxFast keeps drawing them.
		if (!fast && !toon && p.type == 4 && gxDs3dTexFormat(p) == 0) {
			const VERT &v0 = gfx3d.vertlist->list[p.vertIndexes[0]];
			for (int j = 1; j < 4; ++j) {
				const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
				if (v.color[0] != v0.color[0] || v.color[1] != v0.color[1] || v.color[2] != v0.color[2])
					return kGateQuadColor;
			}
		}

		// Clipping (see the clipped-polygons section): every polygon is taken as the CPU clipper
		// leaves it. A clipped vertex has w >= |x|, |y|, |z|, so w > 0 unless it is degenerate
		// (the polygon passes exactly through the eye). GxAccurate clips here to rule that out;
		// GxFast doesn't (SM64DS clips ~1500 polygons a frame, and the gate runs on every frame):
		// gxDs3dRenderFast skips such a polygon, where the CPU would divide by zero.
		// Task gate-remaining: the same for an UNCLIPPED vertex with w <= 0. Inside the clip
		// volume means -w <= x, y, z <= w, so that is only (+-0, +-0, +-0, +-0): a vertex at the
		// eye. The CPU divides 0 by 0 there (rasterize.cpp: NaN, clamped to the screen corner
		// (256, 192), NaN depth / colour / texcoord over the whole polygon); GxFast draws nothing
		// for it (kVisCull, and gxDs3dTransShapeBuild's w check for the plans), GxAccurate bails.
		// -DDSA_GXGEOM_MUTATE_WEYE: GxFast bails too, as before.
		bool clipped = false;
		const VERT *gv[4];
#if !defined(DSA_GXGEOM_NOCLIPCODES) && !defined(DSA_GXGEOM_NOVISCACHE)
		// Task 3d-percost: the geometry engine's outcodes (POLY::clipOr) answer the vertex tests
		// below without loading the vertices: clipped = some vertex outside (gxDs3dVertOutside),
		// w <= 0 at an unclipped vertex, and gxDs3dClipTrivialReject (all vertices outside the
		// first plane any of them is outside of, in the clipper's plane order = bit order).
		if (fast && (p.clipOr & 0x80)) {
			const u32 o = p.clipOr & 0x3F;
			u8 vis = (gxDs3dPolyMode(p) == 3 || p.isTranslucent()) ? kVisSpecial : ((p.polyAttr & 0x8000) ? 0 : kVisFogRedraw);
			if (!o) {
#ifdef DSA_GXGEOM_MUTATE_WEYE
				if (p.clipOr & 0x40) return kGateW;
#endif
				if (p.clipOr & 0x40) vis |= kVisCull;   // a vertex at the eye (above)
				else if (gxDs3dPolyAlpha(p) != 0) {
#ifndef DSA_GXGEOM_MUTATE_GEFACING
					// Task rec-prep-opt: the facing the geometry engine found, without the vertex loads
					if (p.face & 0x80) {
						vis |= gxDs3dFaceVisible(p) ? kVisDraw : kVisCull;
#ifdef DSA_GXGEOM_VISCHECK
						for (int j = 0; j < p.type; ++j) gv[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
						++s_chkFace;
						if (gxDs3dFaceVisible(p) != gxDs3dFacingVisible(p, gv, p.type)) ++s_chkFaceBad;
#endif
					} else
#endif
					{
						for (int j = 0; j < p.type; ++j) gv[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
						vis |= gxDs3dFacingVisible(p, gv, p.type) ? kVisDraw : kVisCull;
					}
				}
			}
#ifndef DSA_GXGEOM_NOTRIVREJECT
			else if (gxDs3dPolyAlpha(p) != 0 && ((p.clipAnd >> __builtin_ctz(o)) & 1)) vis |= kVisCull;
#endif
			s_polyVis[i] = vis;
			clipped = o != 0;
#ifdef DSA_GXGEOM_VISCHECK
			{
				const VERT *cv2[4];
				bool cl2 = false, w2 = false;
				for (int j = 0; j < p.type; ++j) { cv2[j] = &gfx3d.vertlist->list[p.vertIndexes[j]]; cl2 |= gxDs3dVertOutside(*cv2[j]); w2 |= cv2[j]->coord[3] <= 0.0f; }
				const bool rj2 = cl2 && gxDs3dClipTrivialReject(cv2, p.type);
				const bool rj = o && ((p.clipAnd >> __builtin_ctz(o)) & 1);
				++s_chkCode;
				if (cl2 != clipped || (!cl2 && w2 != ((p.clipOr & 0x40) != 0)) || rj2 != rj) ++s_chkCodeBad;
			}
#endif
		} else
#endif
		{
		for (int j = 0; j < p.type; ++j) {
			gv[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
			clipped |= gxDs3dVertOutside(*gv[j]);
		}
		bool atEye = false;
		if (!clipped) {
			for (int j = 0; j < p.type; ++j)
				atEye |= gv[j]->coord[3] <= 0.0f;
#ifndef DSA_GXGEOM_MUTATE_WEYE
			if (atEye && !fast) return kGateW;
#else
			if (atEye) return kGateW;
#endif
		}
#ifndef DSA_GXGEOM_NOVISCACHE
		if (fast) {
			u8 vis = (gxDs3dPolyMode(p) == 3 || p.isTranslucent()) ? kVisSpecial : ((p.polyAttr & 0x8000) ? 0 : kVisFogRedraw);
			if (atEye) vis |= kVisCull;   // a vertex at the eye (above)
			else if (gxDs3dPolyAlpha(p) != 0) {   // gxDs3dPolyInvisible
				if (!clipped) vis |= gxDs3dFacingVisible(p, gv, p.type) ? kVisDraw : kVisCull;
#ifndef DSA_GXGEOM_NOTRIVREJECT
				else if (gxDs3dClipTrivialReject(gv, p.type)) vis |= kVisCull;
#endif
			}
			s_polyVis[i] = vis;
		}
#endif
		}
		if (clipped && !fast) {
			const VERT *cv[MAX_CLIPPED_VERTS];
			const int n = gxDs3dPolyVerts(p, cv, clipped);
			for (int j = 0; j < n; ++j)
				if (cv[j]->coord[3] <= 0.0f) return kGateW;
			// GxAccurate spans carry one flat colour (textured polygons: gxDs3dTexColorExact).
			if (n >= 3 && !toon && gxDs3dTexFormat(p) == 0) {
				const VERT &v0 = gfx3d.vertlist->list[p.vertIndexes[0]];
				for (int j = 1; j < p.type; ++j) {
					const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
					if (v.color[0] != v0.color[0] || v.color[1] != v0.color[1] || v.color[2] != v0.color[2])
						return kGateClipColor;
				}
			}
		}
		// Task gate-remaining: matrices gxDs3dFastXformBuild can't fold no longer bail (the
		// polygon is drawn from its clip-space vertices, gxDs3dFastXformVerts), so the gate
		// doesn't build them. -DDSA_GXGEOM_MUTATE_FASTPROJ: the old check and bail.
#ifdef DSA_GXGEOM_MUTATE_FASTPROJ
		if (fast && (!lastP || !gxDs3dMtxEq(lastP->mvMatrix, p.mvMatrix) || !gxDs3dMtxEq(lastP->projMatrix, p.projMatrix))) {
			GxDs3dFastXform x;
			if (!gxDs3dFastXformBuild(p, x, gfx3d.wbuffer != 0, 1.0f)) return kGateFastProj;
			lastP = &p;
		}
#endif
	}

	s_lnIds = 0;
	if (nlr) {
		const int lg = gxDs3dLaneGate(lr, nlr, lv, requireTex, texUseN, s_lnIds);
		if (lg != kGateOk) return lg;
	}
	// Fog is on, but no opaque write has POLYGON_ATTR bit 15, neither polygon nor rear plane (Fantasy Aquarium): the DS
	// fogs no pixel then (a translucent fragment can only take the flag away), so no fog pass and no mask of the unfogged.
	if (s_gateFogPass && !s_gateFogOpq && !fogTr && s_fogMask == kFogMaskGeom && !s_clearFragFog && !(gxOldDraws() & kGxOldSolid))
		s_gateFogPass = s_gateFogColor = s_gateFogAlpha = s_gateFogRedraw = s_gateFogTr = false;
	s_gateNOpq = nOpq;
	s_gateOpIds[0] = opIds0; s_gateOpIds[1] = opIds1;
	s_opIdFog |= ((u64)fogIds1 << 32) | fogIds0; s_opIdUnf |= ((u64)unfIds1 << 32) | unfIds0;
	s_gateOpShadow = opShadow;
	s_texUseN = texUseN;
	s_texUseList = gfx3d.polylist;
	s_texUseCount = polycount;

	// Task trans-blendclear (see the translucent section): which 3D alpha the translucent
	// polygons leave. With blending off the fog pass keeps the old bail (its alpha LUT assumes alpha 31 under it).
	s_transMode = kTransPlain;
	s_transPrefill = false;
	if (anyTrans) {
		const bool clearOpaque = gfx3d.enableClearImage ? s_ciOpaque : ((gfx3d_rasterClearColor() >> 16) & 0x1F) == 31;
		if (!gfx3d.enableAlphaBlending) s_transMode = kTransBlendOff;
		else if (!clearOpaque) s_transMode = kTransDstAlpha;
		// Task transclear-fogsh: kTransDstAlpha keeps shadow volumes (their integer passes run in
		// RGB8, gxDs3dIntPassBegin) and the fog pass over an unfogged uniform rear plane
		// (gxDs3dApplyFogFast's alpha mask); -DDSA_GXGEOM_MUTATE_TCFOGSH restores the bails.
#ifdef DSA_GXGEOM_MUTATE_TCFOGSH
		const bool fxBail = s_transMode != kTransPlain && (s_gateFogPass || anyShadow);
#else
		// Blending off keeps shadow volumes the same way (a drawn shadow fragment replaces colour and
		// alpha like any other): nearly half of the 3D frames of Mario Kart DS's menus took the CPU raster for it.
#ifdef DSA_GXGEOM_MUTATE_BLENDOFFSH   // mutation: the old bail
		const bool offBail = s_gateFogPass || anyShadow;
#else
		const bool offBail = s_gateFogPass;
#endif
		const bool fxBail = s_transMode == kTransBlendOff ? offBail :
		                    s_transMode == kTransDstAlpha && s_gateFogPass && gfx3d.enableClearImage;
#endif
		if (fxBail)
			return clearOpaque ? kGateTransBlend : kGateTransClear;
		s_transPrefill = s_transMode == kTransDstAlpha &&
		                 (gfx3d.enableClearImage || ((gfx3d_rasterClearColor() >> 16) & 0x1F) == 0);
	}

	// Translucent polygon-ID rule (gxDs3dTransIdPlan). After the per-polygon loop
	// (Task recordcost merged its two passes over the list; the verdict is the same AND).
	if (anyTrans) {
		GXDS3D_TP_BEGIN(tp0);
		const int nt = gxDs3dTransIdPlan();
		GXDS3D_TP_END(kTpPlan, tp0);
		if (nt < 0) return kGateTransId;
		s_gateHasTrans = nt > 0;
		if (nt > 0 && s_transMode == kTransDstAlpha && s_gateFogPass && s_clearFragFog && CommonSettings.GFX3D_Fog) {
			s_fogClear = true;
			s_fogMask = kFogMaskAll;
		}
	}
	if (!anyTrans) {
		// no plan ran: nothing of an earlier frame's runs may reach the shadow plan or the draw
		s_tagRunCount = 0;
		s_tagCarryAny = s_tagCarrySh = false;
		s_shMarkRuns = 0;
		s_planSoft = 0;
	}
	// Late lane runs (gxDs3dLateDraw): may this frame have some? Not where their opaque writes among the translucent polygons
	// count for a later pass, nor among y-sorted translucent ones. The GE goes by it for the next list.
	{
		const bool late = fast && !s_gateEdge && !anyShadow && !s_gateFogAlpha && !(gxOldDraws() & kGxOldSolid) &&
		                  (!s_planSoft || (gfx3d.sortmode && s_transMode == kTransPlain));
		if (s_lnLate && !late) { s_lateRefused = true; return GXDS3D_LNWHY(7); }
		g_gxDs3dSolidLane = late;
	}
	if (anyShadow && !gxDs3dShadowPlan(anyTrans)) return kGateShadow;   // (anyTrans: the plan ran, nt >= 0)
	s_shKeepCount = 0;
	if (s_tagCarrySh && !gxDs3dCarryShadowKeep()) {
#if defined(DSA_GXGEOM_TEXSTATS) || defined(GX_FALLBACK_LOG)
		s_tidWhy = 4;
#endif
		return kGateTransId;
	}
#ifndef DSA_GXGEOM_NOVISCACHE
	if (fast) {
		s_visKey.list = gfx3d.polylist; s_visKey.count = polycount; s_visKey.seq = g_gfx3dRenderSeq; s_visKey.valid = true;
	}
#ifdef DSA_GXGEOM_VISCHECK
	s_chkPolys += (u32)polycount;
	if ((++s_chkGates & 63) == 0)
		harness_profile_emitf("gxds3dchk gates=%u polys=%u code=%u codebad=%u vis=%u visbad=%u face=%u facebad=%u tex=%u texbad=%u lane=%u lanebad=%u", (unsigned)s_chkGates, (unsigned)s_chkPolys,
		                      (unsigned)s_chkCode, (unsigned)s_chkCodeBad, (unsigned)s_chkVis, (unsigned)s_chkVisBad,
		                      (unsigned)s_chkFace, (unsigned)s_chkFaceBad, (unsigned)s_chkTex, (unsigned)s_chkTexBad,
		                      (unsigned)s_chkLane, (unsigned)s_chkLaneBad);
#endif
#endif

	return kGateOk;
}

bool gxDs3dGeomFrameHasTranslucent() { return s_gateHasTrans; }

bool gxDs3dGeomFrameNeedsAlpha() { return (s_gateFogPass && s_gateFogAlpha) || gxDs3dGeomFrameTransAlpha(); }

bool gxDs3dGeomFrameIds(bool must) { return s_gateEdge || (s_shGroupCount > 0 && (must ? s_shIdMust : s_shIdFromA)); }

bool gxDs3dGeomFrameTransAlpha() { return s_transMode != kTransPlain && s_gateHasTrans; }

#ifdef DSA_RASTERSKIP_STATS
GxDs3dAlphaStats g_gxDs3dAlphaStats;
#endif

bool gxDs3dClearFragInPass() { return s_fogClear; }

bool gxDs3dClearFrag(u8 out[4])
{
	if (s_clearFragFog && s_gateFog) { memcpy(out, s_clearFrag, 4); return true; }
	const u32 cc = gfx3d_rasterClearColor();
	out[0] = (u8)((cc >> 16) & 0x1F); out[1] = (u8)GFX3D_5TO6((cc >> 10) & 0x1F);
	out[2] = (u8)GFX3D_5TO6((cc >> 5) & 0x1F); out[3] = (u8)GFX3D_5TO6(cc & 0x1F);
	return false;
}

// Result of this frame's gxDs3dGeomFramePrepare(). The line-191 call can only be stricter
// (requireTex), so a frame prepare rejected is rejected again without re-running the gate.
static u32 s_prepSeq = 0xFFFFFFFF;
static bool s_prepOk = false;

// Task replay: the line-191 result per 3D frame. Each g_gfx3dRenderSeq is shown on (at
// least) two 60 Hz frames and every gate input is fixed for the seq (the lists and control
// bits latched at flush, the raster latch and texture snapshot taken at VBlank end), so the
// second frame reuses the first one's verdict along with what the gate left behind
// (s_gateHasTrans, the tag-run plan). The list pointer/count guard a flush that swapped the
// lists without a VBlank end bumping the seq (a skipped frame) and a savestate load.
static struct {
	u32 seq;
	const void *list;
	int count;
	bool fast, valid, ok;
} s_suppCache;

// Task tagcost: what this seq's gxDs3dGeomFramePrepare gated, with the same guards as
// s_suppCache. The line-191 gate differs from Prepare's only in requireTex, and all its
// other inputs are fixed for the seq, so when Prepare passed on the same lists it only
// has to check that every textured polygon's texture was prepared (gxDs3dFrameTexReady).
static struct {
	const void *list;
	int count;
	bool fast;
} s_prepKey;

// The requireTex part of gxDs3dFrameGate, for a frame the rest of the gate passed.
// (Task rec-prep-opt: only the mutation and the check build still walk it, see gxDs3dGeomFrameSupported.)
#if defined(DSA_GXGEOM_MUTATE_TEXREADY) || defined(DSA_GXGEOM_VISCHECK)
static int gxDs3dFrameTexReady()
{
	const int polycount = gfx3d.polylist->count;
	for (int i = 0; i < polycount; ++i) {
		const POLY &p = gfx3d.polylist->list[i];
		if (gxDs3dTexFormat(p) == 0) continue;
		const int k = gxDs3dTexFind(gxDs3dTexKey(p.texParam), p.texPalette, gxDs3dTexAMode(p));
		if (s_texPrepSeq != g_gfx3dRenderSeq || k < 0 || s_texK[k].seq != s_texPrepSeq)
			return kGateTexNotReady;
	}
	return kGateOk;
}
#endif

bool gxDs3dGeomFrameSupported()
{
	if (s_prepSeq == g_gfx3dRenderSeq && !s_prepOk) return false;
	const bool fast = gxRenderModeIsFast();
	const int count = gfx3d.polylist ? gfx3d.polylist->count : -1;
	if (s_suppCache.valid && s_suppCache.seq == g_gfx3dRenderSeq && s_suppCache.list == gfx3d.polylist &&
	    s_suppCache.count == count && s_suppCache.fast == fast)
		return s_suppCache.ok;
	GXDS3D_TP_BEGIN(tp0);
#ifdef DSA_GXGEOM_NOPREPREUSE
	const int g = gxDs3dFrameGate(true);
#elif defined(DSA_GXGEOM_MUTATE_TEXREADY)
	const int g = (s_prepSeq == g_gfx3dRenderSeq && s_prepKey.list == gfx3d.polylist && s_prepKey.count == count &&
	               s_prepKey.fast == fast) ? gxDs3dFrameTexReady() : gxDs3dFrameGate(true);
#else
	// Task rec-prep-opt: on that path gxDs3dFrameTexReady can only pass. This seq's Prepare ran the
	// gate and then gxDs3dPrepareTextures on this list and both passed (s_prepOk, checked above),
	// so every textured polygon's slot has seq == s_texPrepSeq == this seq, and nothing but the
	// next Prepare writes s_texK or s_texPrepSeq (gxDs3dTexItemDeleted only clears src, which the
	// check doesn't read; gxDs3dTexAMode's s_atRef is latched by Prepare too). So it isn't walked
	// (every POLY, cold by line 191). -DDSA_GXGEOM_MUTATE_TEXREADY: the walk, as before.
	const bool prepared = s_prepSeq == g_gfx3dRenderSeq && s_prepKey.list == gfx3d.polylist && s_prepKey.count == count &&
	                      s_prepKey.fast == fast;
	const int g = prepared ? kGateOk : gxDs3dFrameGate(true);
#ifdef DSA_GXGEOM_VISCHECK
	if (prepared) { ++s_chkTex; if (gxDs3dFrameTexReady() != kGateOk) ++s_chkTexBad; }
#endif
#endif
	GXDS3D_TP_END(kTpGate, tp0);
#ifdef DSA_GXGEOM_DEBUGWHY
	harness_profile_emitf("gxds3dwhy %s polycount=%d", kGateNames[g], count);
#endif
	s_suppCache.seq = g_gfx3dRenderSeq; s_suppCache.list = gfx3d.polylist; s_suppCache.count = count;
	s_suppCache.fast = fast; s_suppCache.ok = g == kGateOk; s_suppCache.valid = true;
	return g == kGateOk;
}

static void gxDs3dReplayDrop();

#ifdef GX_FALLBACK_LOG
GxFallbackLog g_gxFb;
static struct {
	u32 frames, cpu, first, last, x2, x1, lane, rb, others;
	struct { const char *kind, *what; int n; u32 count; } why[16];
} s_fbSum;
static void gxFbWhy(const char *kind, const char *what, int n)
{
	for (u32 i = 0; i < sizeof(s_fbSum.why) / sizeof(s_fbSum.why[0]); i++) {
		if (s_fbSum.why[i].count && (s_fbSum.why[i].kind != kind || strcmp(s_fbSum.why[i].what, what) || s_fbSum.why[i].n != n)) continue;
		s_fbSum.why[i].kind = kind; s_fbSum.why[i].what = what; s_fbSum.why[i].n = n;
		s_fbSum.why[i].count++;
		return;
	}
	s_fbSum.others++;
}
void gxFallbackSum(char *buf, u32 size)
{
	if (buf) {
		u32 l = snprintf(buf, size, "frames=%u cpu3d=%u(%u-%u) 2x=%u 1x=%u lane=%u rb=%u", (unsigned)s_fbSum.frames, (unsigned)s_fbSum.cpu, (unsigned)s_fbSum.first,
		                 (unsigned)s_fbSum.last, (unsigned)s_fbSum.x2, (unsigned)s_fbSum.x1, (unsigned)s_fbSum.lane, (unsigned)s_fbSum.rb);
		for (u32 i = 0; i < sizeof(s_fbSum.why) / sizeof(s_fbSum.why[0]) && s_fbSum.why[i].count && l < size; i++)
			l += snprintf(buf + l, size - l, " %s%s/%d:%u", s_fbSum.why[i].kind, s_fbSum.why[i].what, s_fbSum.why[i].n, (unsigned)s_fbSum.why[i].count);
		if (s_fbSum.others && l < size) snprintf(buf + l, size - l, " others:%u", (unsigned)s_fbSum.others);
	}
	memset(&s_fbSum, 0, sizeof(s_fbSum));
}
void gxFallbackLogFrame(bool aOnGx)
{
	static u32 n;
	GxFallbackLog &l = g_gxFb;
	const u32 f = s_fbSum.frames++;
	if (l.cpu) {
		if (!s_fbSum.cpu++) s_fbSum.first = f;
		s_fbSum.last = f;
		gxFbWhy("cpu:", l.gate ? l.gate : "-", l.gateN);
	}
	if (!aOnGx) gxFbWhy("2d:", l.why2d[0] ? l.why2d[0] : "-", 0);
	else if (l.px) {
		if (l.px > 1) s_fbSum.x2++; else s_fbSum.x1++;
		if (l.px == 1 && l.why1x && strcmp(l.why1x, "off")) gxFbWhy("1x:", l.why1x, 0);
	}
	s_fbSum.lane += l.lane; s_fbSum.rb += l.rb;
#ifdef DIIS_RTDIAG
	harness_profile_emitf("r3d %u seq=%u gate=%s/%d lane=%d cpu=%d rb=%d a=%s px=%d 1x=%s", (unsigned)n++, (unsigned)g_gfx3dRenderSeq, l.gate ? l.gate : "-",
	                      l.gateN, l.lane, l.cpu, l.rb, aOnGx ? "GX" : l.why2d[0] ? l.why2d[0] : "-", aOnGx ? l.px : 0, l.why1x ? l.why1x : "-");
#endif
	l.lane = l.cpu = l.rb = l.px = 0;
	l.why2d[0] = l.why2d[1] = l.why1x = NULL;
}
#endif

bool gxDs3dGeomFramePrepare()
{
	PZ_SUB_SCOPE(PZ_GX3D_PREP);
	// Task gpu-overlap: this runs outside vidmutex at VBlank end and may rewrite / free buffers
	// the last GX 3D pass read (s_tex, the clear image), which no GX_DrawDone drains any more:
	// each such write waits for g_gxFence3d first (gxDs3dGpuReuseWait). The display list and
	// the pass's own buffers (tag, shadow, fog, toon LUT) are only rewritten by the next
	// recording, which waits for it too (gxDs3dRenderFast).
	gxDs3dReplayDrop();   // a new seq: the recorded pass is dead
	s_suppCache.valid = false;
	s_atRef = gfx3d.enableAlphaTest ? gfx3d.alphaTestRef : 0;
	// the rear-plane clear image, read from VRAM now like the textures (its section)
	s_ciSeq = 0xFFFFFFFF;
#ifdef DSA_GXGEOM_MUTATE_FOGEDGE
	if (gfx3d.enableClearImage && gxRenderModeIsFast() && !gfx3d.wbuffer && !gfx3d.enableFog)
#else
	if (gfx3d.enableClearImage && gxRenderModeIsFast() && !gfx3d.wbuffer)
#endif
		gxDs3dClearImageSnap();
	GXDS3D_TP_BEGIN(tp0);
	const u32 solidGen = s_solidGen;
	const int g = gxDs3dFrameGate(false);
	GXDS3D_TP_END(kTpPrep, tp0);
#ifdef GX_FALLBACK_LOG
	g_gxFb.gate = kGateNames[g];
	g_gxFb.gateN = g == kGateTransId ? s_tidWhy : g == kGateShadow ? s_shWhy : 0;
#endif
#ifdef GE_LANESTATS
	{
		const GeLaneRun *lr;
		const GeLaneVtx *lv;
		if (g != kGateOk && gfx3d_laneRuns(gfx3d.polylist, &lr, &lv)) harness_profile_emitf("gelanegate %s why=%d wbuf=%d", kGateNames[g], g == kGateLane ? s_lnWhy : 0, (int)gfx3d.wbuffer);
	}
#endif
#ifdef DSA_RASTERSKIP_STATS
	{
		// a3dalpha= gate-ok 3D frames / gxDs3dGeomFrameNeedsAlpha ones; trans= gxDs3dGeomFrameTransAlpha
		// by s_transMode (blending off / dst alpha / dst alpha with prefill); fog= fog pass writes
		// alpha (s_gateFogPass && s_gateFogAlpha); both= the two at once. The rest: GxDs3dAlphaStats.
		static u32 s_aSeq, s_aOk, s_aN, s_aTr[3], s_aFog, s_aBoth;
		++s_aSeq;
		if (g == kGateOk) {
			++s_aOk;
			const bool tr = gxDs3dGeomFrameTransAlpha(), fog = s_gateFogPass && s_gateFogAlpha;
			s_aN += tr || fog;
			if (tr) ++s_aTr[s_transMode == kTransBlendOff ? 0 : s_transPrefill ? 2 : 1];
			s_aFog += fog;
			s_aBoth += tr && fog;
		}
		if ((s_aSeq & 63) == 0) {
			const GxDs3dAlphaStats &a = g_gxDs3dAlphaStats;
			harness_profile_emitf("a3dalpha seq=%u ok=%u alpha=%u trans=%u,%u,%u fog=%u both=%u disp=%u,%u rb=%u,%u rbscan=%u,%u rbus=%llu,%llu waitus=%llu,%llu decus=%llu,%llu atex=%u,%u atexus=%llu,%llu gtex=%u wait=%u ss=%u,%u,%u gpu=%u sync=%u syncus=%llu tp=%u,%u mk=%u,%u gfx=%u",
			                      (unsigned)s_aSeq, (unsigned)s_aOk, (unsigned)s_aN, (unsigned)s_aTr[0], (unsigned)s_aTr[1], (unsigned)s_aTr[2],
			                      (unsigned)s_aFog, (unsigned)s_aBoth, (unsigned)a.dispN, (unsigned)a.dispA,
			                      (unsigned)a.rbN[0], (unsigned)a.rbN[1], (unsigned)a.rbScan[0], (unsigned)a.rbScan[1],
			                      (unsigned long long)a.rbUs[0], (unsigned long long)a.rbUs[1],
			                      (unsigned long long)a.rbWaitUs[0], (unsigned long long)a.rbWaitUs[1],
			                      (unsigned long long)a.rbDecUs[0], (unsigned long long)a.rbDecUs[1],
			                      (unsigned)a.atexN[0], (unsigned)a.atexN[1],
			                      (unsigned long long)a.atexUs[0], (unsigned long long)a.atexUs[1], (unsigned)a.gtexN,
			                      (unsigned)a.waitN, (unsigned)a.ssN[0], (unsigned)a.ssN[1], (unsigned)a.ssN[2],
			                      (unsigned)a.gpuN, (unsigned)a.syncN, (unsigned long long)a.syncUs,
			                      (unsigned)a.tpN[0], (unsigned)a.tpN[1], (unsigned)a.mkN[0], (unsigned)a.mkN[1], (unsigned)a.gfxN);
		}
	}
#endif
#ifdef DSA_GXGEOM_TEXSTATS
	// Per-3D-frame first failing gate, plus per-format polygon counts, every 32 frames.
	// transidclash: the ID-rule check on every 3D frame regardless of earlier gates.
	// clippolys: polygons with a vertex outside the clip volume (clipped by the CPU clipper).
	// tagruns: runs needing the tag pass (gxDs3dTransIdPlan), tagmax their largest polygon
	// count, tagarea their summed box area in px, carryruns those that carry the ID stamp.
	static u32 s_gate[kGateCount], s_fmt[8], s_frames, s_tidClash, s_tidPolys, s_clipPolys;
	static u32 s_tagRunsSum, s_tagMax, s_tagArea, s_carryRuns, s_segRuns, s_tidWhyN[8];
	++s_gate[g];
	if (g == kGateTransId) ++s_tidWhyN[s_tidWhy & 7];
	static u32 s_shWhyN[16];
	static u32 s_toonN[6];
	if (g == kGateShadow) ++s_shWhyN[s_shWhy & 15];
	// transalpha= Task trans-blendclear frames: blending off / dst alpha / dst alpha with prefill
	static u32 s_transN[3];
	if (g == kGateOk && gxDs3dGeomFrameTransAlpha()) ++s_transN[s_transMode == kTransBlendOff ? 0 : s_transPrefill ? 2 : 1];
#ifdef DSA_GXGEOM_SHADOWDBG
	if (g == kGateShadow) harness_profile_emitf("shbail why=%d", s_shWhy);
#endif
	++s_frames;
#ifndef DIIS_GXSTATS   // Task hw-measure: the hardware log skips this extra ID-plan pass (it would inflate g3prep)
	if (gfx3d.polylist && gfx3d.vertlist && gfx3d.polylist->count > 0) {
		const int nt = gxDs3dTransIdPlan();
		if (nt < 0) ++s_tidClash; else s_tidPolys += (u32)nt;
		if (nt >= 0)
			for (int r = 1; r <= s_tagRunCount; ++r) {
				const GxDs3dTagRun &t = s_tagRuns[r];
				++s_tagRunsSum;
				if ((u32)t.count > s_tagMax) s_tagMax = (u32)t.count;
				s_tagArea += (u32)(((t.x1 - t.x0) >> 4) * ((t.y1 - t.y0) >> 4));
				s_carryRuns += t.c0 >= 0;
				s_segRuns += t.chain;
			}
	}
#endif
	if (gfx3d.polylist && gfx3d.vertlist)
		for (int i = 0; i < gfx3d.polylist->count; ++i) {
			const POLY &p = gfx3d.polylist->list[i];
			++s_fmt[gxDs3dTexFormat(p)];
			if (gxDs3dPolyMode(p) == 2) {
				// toon= untextured flat/per-fragment index, textured flat/per-fragment, highlight mode, max index span
				int lo = 63, hi = 0;
				for (int j = 0; j < p.type; ++j) {
					const int r = gfx3d.vertlist->list[p.vertIndexes[j]].color[0] >> 1;
					lo = r < lo ? r : lo; hi = r > hi ? r : hi;
				}
				++s_toonN[(gxDs3dTexFormat(p) != 0) * 2 + (hi != lo)];
				s_toonN[4] += gfx3d.shading == GFX3D::HIGHLIGHT;
				if ((u32)(hi - lo) > s_toonN[5]) s_toonN[5] = (u32)(hi - lo);
			}
			bool out = false;
			for (int j = 0; j < p.type; ++j) out |= gxDs3dVertOutside(gfx3d.vertlist->list[p.vertIndexes[j]]);
			s_clipPolys += out;
		}
#ifdef DSA_GXGEOM_SHADOWDBG
	if (gfx3d.polylist && gfx3d.vertlist && (s_frames & 31) == 1) {
		char sb[1024];
		s_shWhy = 0;
		const int shPlan = gxDs3dShadowPlan(false);
		int sn = 0, ops = 0, rs = -1;
		u32 rk = 0xFFFFFFFF;
		u64 opIds = 0;
		for (int n = 0; n <= gfx3d.polylist->count; ++n) {
			u32 k = 0xFFFFFFFE;
			if (n < gfx3d.polylist->count) {
				POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
				if (!p.isTranslucent()) { ++ops; opIds |= 1ull << ((p.polyAttr >> 24) & 0x3F); }
				if (p.isTranslucent())
					k = ((p.polyAttr >> 24) & 0x3F) | (gxDs3dPolyAlpha(p) << 8) | (((p.polyAttr >> 6) & 3) << 16) |
					    (((p.polyAttr >> 11) & 1) << 20) | ((u32)gxDs3dPolyMode(p) << 21) | (((p.texParam >> 26) & 7) << 24) |
					    ((u32)(p.type == 4) << 27);
			}
			if (k != rk) {
				if (rk != 0xFFFFFFFF && rk != 0xFFFFFFFE && sn < 900)
					sn += snprintf(sb + sn, sizeof(sb) - sn, " %d-%d:m%d/%d/a%d/c%d/z%d/f%d/q%d", rs, n - 1, (int)((rk >> 21) & 3), (int)(rk & 63),
					               (int)((rk >> 8) & 31), (int)((rk >> 16) & 3), (int)((rk >> 20) & 1),
					               (int)((rk >> 24) & 7), (int)(rk >> 27));
				rk = k; rs = n;
			}
		}
		harness_profile_emitf("gxds3dshadow box=%d,%d,%d,%d why=%d plan=%d n=%d opaque=%d sortmode=%d clrid=%d opids=%08x%08x alphatest=%d:%d%s",
		                      (int)s_shBox[0] / 16, (int)s_shBox[1] / 16, (int)s_shBox[2] / 16, (int)s_shBox[3] / 16, s_shWhy, shPlan, gfx3d.polylist->count, ops, (int)gfx3d.sortmode, (int)((gfx3d_rasterClearColor() >> 24) & 0x3F),
		                      (unsigned)(opIds >> 32), (unsigned)opIds, (int)gfx3d.enableAlphaTest, (int)gfx3d.alphaTestRef, sb);
	}
#endif
	if ((s_frames & 31) == 0) {
		char buf[256];
		int n = 0;
		for (int k = 0; k < kGateCount; ++k)
			if (s_gate[k]) n += snprintf(buf + n, sizeof(buf) - n, " %s=%u", kGateNames[k], (unsigned)s_gate[k]);
		harness_profile_emitf("gxds3dstats frames=%u fmt=%u,%u,%u,%u,%u,%u,%u,%u texbytes=%u clippolys=%u transidclash=%u transpolys_ok=%u tagruns=%u tagmax=%u tagarea=%u carryruns=%u segruns=%u tidwhy=%u,%u,%u,%u,%u,%u,%u shwhy=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u toon=%u,%u,%u,%u,%u,%u transalpha=%u,%u,%u cc=%08x gates:%s",
		                      (unsigned)s_frames, (unsigned)s_fmt[0], (unsigned)s_fmt[1], (unsigned)s_fmt[2],
		                      (unsigned)s_fmt[3], (unsigned)s_fmt[4], (unsigned)s_fmt[5], (unsigned)s_fmt[6],
		                      (unsigned)s_fmt[7], (unsigned)s_texBytes, (unsigned)s_clipPolys, (unsigned)s_tidClash, (unsigned)s_tidPolys,
		                      (unsigned)s_tagRunsSum, (unsigned)s_tagMax, (unsigned)s_tagArea, (unsigned)s_carryRuns, (unsigned)s_segRuns,
		                      (unsigned)s_tidWhyN[1], (unsigned)s_tidWhyN[2], (unsigned)s_tidWhyN[3], (unsigned)s_tidWhyN[4],
		                      (unsigned)s_tidWhyN[5], (unsigned)s_tidWhyN[6], (unsigned)s_tidWhyN[7],
		                      (unsigned)s_shWhyN[1], (unsigned)s_shWhyN[2], (unsigned)s_shWhyN[3], (unsigned)s_shWhyN[4], (unsigned)s_shWhyN[5],
		                      (unsigned)s_shWhyN[6], (unsigned)s_shWhyN[7], (unsigned)s_shWhyN[8], (unsigned)s_shWhyN[9], (unsigned)s_shWhyN[10], (unsigned)s_shWhyN[11], (unsigned)s_shWhyN[12],
		                      (unsigned)s_toonN[0], (unsigned)s_toonN[1], (unsigned)s_toonN[2], (unsigned)s_toonN[3], (unsigned)s_toonN[4], (unsigned)s_toonN[5],
		                      (unsigned)s_transN[0], (unsigned)s_transN[1], (unsigned)s_transN[2], (unsigned)gfx3d_rasterClearColor(), buf);
	}
#endif
	s_prepSeq = g_gfx3dRenderSeq;
	s_prepOk = g == kGateOk && gxDs3dPrepareTextures();
	if (s_prepOk && !gxDs3dLateTexOk()) { s_lateRefused = true; s_prepOk = false; }
	if (s_prepOk && solidGen != s_solidGen) s_prepOk = gxDs3dFrameGate(false) == kGateOk;   // (its ID plan went by the old texels)
	s_prepKey.list = gfx3d.polylist;
	s_prepKey.count = gfx3d.polylist ? gfx3d.polylist->count : -1;
	s_prepKey.fast = gxRenderModeIsFast();
	return s_prepOk;
}

// Without a transparent texel: formats 2-4 are transparent only through colour 0 (bit 29).
static inline bool gxDs3dLaneOpaqueTex(u32 texParam)
{
	const u32 f = (texParam >> 26) & 7;
	return f >= 2 && f <= 4 && !(texParam & (1u << 29));
}

// Where the depth test sits: before texturing (early) a hidden pixel costs no texel and no TEV stage, but a
// pixel the alpha compare drops afterwards has already left its depth. So it goes there for every draw
// that writes no depth, or whose alpha cannot fail; the others (texels of alpha 0, tag and shadow tests with a
// depth write) keep it behind the texturing, where gxDs3dSetupCommonState puts it.
// gxOldDraws() & kGxOldLateZ: behind it everywhere.
static bool s_zEarly = false;
static inline void gxDs3dZLoc(bool early)
{
	if (early == s_zEarly || (gxOldDraws() & kGxOldLateZ)) return;
	s_zEarly = early;
	GX_SetZCompLoc(early);
}

// Shared vertex-color / no-texture TEV+channel setup for both producers.
static void gxDs3dSetupCommonState()
{
	GX_SetCullMode(GX_CULL_NONE);
	// GX's clipper stays on: it only appeared to reject everything while Z was fed
	// the wrong way round (verified: enabling/disabling it gives identical output on
	// a3_c27/a3_c28 now), and every vertex it gets is in-frustum (polygons crossing the
	// clip volume come pre-clipped by GFX3D_Clipper, see the clipped-polygons section).
	GX_SetClipMode(GX_CLIP_ENABLE);
	// Both producers write depth = (nz+1)/2 * 0xFFFFFF: near 0, far max (the ortho
	// matrix's -z_eye cancels gxDs3dRenderAccurate()'s negation; see
	// gxDs3dFastXformBuild() for Fast). The CPU rasterizer rejects when
	// depth >= dest, i.e. passes on LESS. (The previous pass tried GEQUAL, which is
	// the wrong direction -- that, not the EFB clear, is why draws vanished.)
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
#ifdef DSA_GXGEOM_MUTATE_NOZ
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);   // mutation: depth test must matter on a3_c28
#endif
	GX_SetColorUpdate(GX_TRUE);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetDither(GX_FALSE);

	// Vertex color only (material color already baked per-vertex by the DS geometry
	// engine/SetVertex, opaque scope this pass so alpha is always 255) -- no lighting,
	// no texture, one TEV stage passing the raster color straight through.
	GX_SetNumChans(1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetNumTexGens(0);
	GX_SetNumTevStages(1);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);

	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX1, GX_TEX_ST, GX_F32, 0);   // GxFast toon LUT coordinate, or the shade's
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX2, GX_TEX_ST, GX_F32, 0);

	// Textured polygons: a texel with alpha 0 makes the CPU's modulated fragment alpha 0,
	// which rasterize.cpp drops before the depth write. Alpha compare > 0 with the Z test
	// moved after texturing reproduces that (untextured polys always pass, alpha 255).
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetZCompLoc(GX_FALSE);
	s_zEarly = false;
	if (s_texDirty) {
		GX_InvalidateTexAll();
		s_texDirty = false;
	}
}

// Undoes the state gxDs3dSetupCommonState sets that the 2D pass (gxDsBSetup2DState)
// assumes is at its GX default.
static void gxDs3dRestoreState()
{
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetZCompLoc(GX_TRUE);
}

// Per-polygon texture state. `accurate` feeds texcoords as a projective normal
// (s/w, t/w, 1/w) with an ortho screen-space position, so GX's per-pixel s/q divide
// gives the CPU's perspective-correct u = (u/w)*w; GxFast lets GX's own perspective
// interpolation do it from plain (s, t). Both scale texel units to [0,1] in TEXMTX0.
struct GxDs3dTexState {
	bool textured;
	bool toonLut;   // GxFast toon LUT coordinate (GX_VA_TEX1) in the vertex format
	bool decal;     // stage 0 is the decal lerp (gxDs3dDecalTex), not GX_MODULATE
	bool shade;     // the colour as GX_VA_TEX1 and 2, and GX_VA_TEX0 even without a texture (gxDs3dShadeTev)
	u8 lane;        // Task ge-lane: the lane format (GX_VTXFMT2, per-vertex matrix index; gxDs3dLaneDraw), its attributes GX_DIRECT or GX_INDEX16; 0: not
	bool whiteTex;  // bind the all-opaque stand-in texture, once (gxDs3dLaneDraw)
	bool noClr;     // Task mkds-shcull: no GX_VA_CLR0 (the lane's tag passes, gxDs3dLaneDraw)
	u32 texParam, texPal, amode;
	const GxDs3dTlut *lut;   // the one GX_TLUT0 holds
	u16 mtxW, mtxH;   // Task rec-prep-opt: the texture size GX_TEXMTX0's scale was loaded for (0: none)
};

// What to add to the texcoords of a quad (corners in order: x, y in DS pixels, y down, and s, t in
// texels) for kGxDs3dFlipBias. Only an upright rectangle with s along x and t along y, and only an axis
// that runs backwards between whole texels: any other sample lies on an edge by chance at most, and a
// game that moved its coordinates off the edges itself (15 15/16 .. -1/16) needs nothing.
static bool gxDs3dFlipBias(const float (*q)[4], float &bs, float &bt)
{
	bs = bt = 0;
	const float eps = 1.0f / 64.0f;
	const int px = fabsf(q[1][0] - q[0][0]) < eps ? 1 : 3, py = 4 - px;   // the corners at corner 0's x / y
	if (!(fabsf(q[px][0] - q[0][0]) < eps && fabsf(q[py][0] - q[2][0]) < eps &&
	      fabsf(q[py][1] - q[0][1]) < eps && fabsf(q[px][1] - q[2][1]) < eps)) return false;
	if (q[px][2] != q[0][2] || q[py][2] != q[2][2] || q[py][3] != q[0][3] || q[px][3] != q[2][3]) return false;
	for (int k = 0; k < 2; ++k) {
		const float a = q[0][2 + k], b = q[2][2 + k], d = q[2][k] - q[0][k];
		if (fabsf(d) < eps || (b - a) * d >= 0 || a != (float)(int)a || b != (float)(int)b) continue;
		const float g = fabsf((b - a) / d);   // texels a pixel
		if (g <= 4.0f) (k ? bt : bs) = g * kGxDs3dFlipBias / (float)(k ? s_sy : s_sx);
	}
	return bs != 0 || bt != 0;
}

// GX_TEXMTX0 for the bound texture, with a bias in texels.
static void gxDs3dLoadTexMtx(const GxDs3dTexState &st, float bs, float bt)
{
	Mtx m;
	guMtxScale(m, 1.0f / (f32)st.mtxW, 1.0f / (f32)st.mtxH, 1.0f);
	m[0][3] = bs / (f32)st.mtxW; m[1][3] = bt / (f32)st.mtxH;
	GX_LoadTexMtxImm(m, GX_TEXMTX0, GX_MTX2x4);
}

// A 4x4 texture of opaque white, whatever the coordinate.
static GXTexObj *gxDs3dWhiteTex()
{
	static u8 px[32] __attribute__((aligned(32)));
	static GXTexObj obj;
	if (!px[0]) {
		memset(px, 0xFF, sizeof(px));   // (IA4)
		DCFlushRange(px, sizeof(px));
		GX_InitTexObj(&obj, px, 4, 4, GX_TF_IA4, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&obj, GX_NEAR, GX_NEAR);
	}
	return &obj;
}

static void gxDs3dBindPoly(const POLY &p, bool accurate, GxDs3dTexState &st, bool first, bool toonLut = false, u8 lane = 0,
                           bool noClr = false, bool shade = false)
{
	const bool textured = gxDs3dTexFormat(p) != 0;
	const bool decal = !accurate && gxDs3dDecalTex(p);
	if (first) st.lut = NULL;
	if (first || textured != st.textured || toonLut != st.toonLut || decal != st.decal || lane != st.lane || noClr != st.noClr || shade != st.shade) {
		GXDS3D_PS(kPsDesc);
		GX_ClearVtxDesc();
		if (lane) GX_SetVtxDesc(GX_VA_PTNMTXIDX, GX_DIRECT);
		const u8 how = lane ? lane : GX_DIRECT;
		GX_SetVtxDesc(GX_VA_POS, how);
		if (textured && accurate) GX_SetVtxDesc(GX_VA_NRM, GX_DIRECT);
		if (!noClr) GX_SetVtxDesc(GX_VA_CLR0, how);
		if ((textured && !accurate) || shade) GX_SetVtxDesc(GX_VA_TEX0, how);
		if (toonLut) GX_SetVtxDesc(GX_VA_TEX1, GX_DIRECT);
		if (shade) { GX_SetVtxDesc(GX_VA_TEX1, how); GX_SetVtxDesc(GX_VA_TEX2, how); }
		if (textured) {
			GX_SetNumTexGens(1);
			if (accurate) GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX3x4, GX_TG_NRM, GX_TEXMTX0);
			else          GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_TEXMTX0);
			GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
			if (decal) {
				// colour = lerp(vertex, texel, texel alpha), alpha = vertex (polygon) alpha
				GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_RASC, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO);
				GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
				GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA);
				GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
			} else {
				GX_SetTevOp(GX_TEVSTAGE0, GX_MODULATE);
			}
		} else {
			GX_SetNumTexGens(0);
			GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
			GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
		}
		st.textured = textured;
		st.toonLut = toonLut;
		st.decal = decal;
		st.lane = lane;
		st.noClr = noClr;
		st.shade = shade;
		st.texParam = 0xFFFFFFFF;
	}
	if (st.whiteTex) {
		st.whiteTex = false;
		GX_LoadTexObj(gxDs3dWhiteTex(), GX_TEXMAP0);
		st.texParam = 0xFFFFFFFF;
		return;
	}
	const u32 amode = gxDs3dTexAMode(p);
	if (!textured || (p.texParam == st.texParam && p.texPalette == st.texPal && amode == st.amode)) return;
	GXDS3D_PS(kPsTex);
	const int k = gxDs3dTexFind(gxDs3dTexKey(p.texParam), p.texPalette, amode);
	if (k < 0) return;   // unreachable: gxDs3dFrameGate checked every textured poly
	GxDs3dTex &t = s_tex[k];
	// TEXIMAGE_PARAM bits 16/17 repeat S/T, 18/19 flip S/T (flip without repeat = clamp),
	// the same table as rasterize.cpp's Sampler::dowrap.
	const u8 ws = (p.texParam & (1 << 16)) ? ((p.texParam & (1 << 18)) ? GX_MIRROR : GX_REPEAT) : GX_CLAMP;
	const u8 wt = (p.texParam & (1 << 17)) ? ((p.texParam & (1 << 19)) ? GX_MIRROR : GX_REPEAT) : GX_CLAMP;
	GX_InitTexObjWrapMode(&t.obj, ws, wt);
	if (t.lut && t.lut != st.lut) {
		gxLoadTlut(&t.lut->obj, GX_TLUT0);
		st.lut = t.lut;
	}
	GX_LoadTexObj(&t.obj, GX_TEXMAP0);
	// Task rec-prep-opt: a texture of the same size needs the same scale, which GX_TEXMTX0 still
	// holds (only this function loads it, and st is per pass). -DDSA_GXGEOM_MUTATE_STATEDEDUP: always.
#ifndef DSA_GXGEOM_MUTATE_STATEDEDUP
	if (t.w != st.mtxW || t.h != st.mtxH)
#endif
	{
		Mtx m;
		guMtxScale(m, 1.0f / (f32)t.w, 1.0f / (f32)t.h, 1.0f);
		GX_LoadTexMtxImm(m, GX_TEXMTX0, accurate ? GX_MTX3x4 : GX_MTX2x4);
		st.mtxW = t.w; st.mtxH = t.h;
	}
	st.texParam = p.texParam;
	st.texPal = p.texPalette;
	st.amode = amode;
}

// rasterize.cpp: a polygon alpha of 0 (wireframe on hardware) makes every fragment's
// alpha 0, and those are never written. So it draws nothing; neither do we.
static inline bool gxDs3dPolyInvisible(const POLY &p) { return ((p.polyAttr >> 16) & 0x1F) == 0; }

// Found this pass: VERT::color is the DS geometry engine's native 6-bit-per-channel
// material color (0-63, see gfx3d.h's GFX3D_5TO6/rasterize.cpp's shader.materialColor
// clamp to [0,63]) -- feeding it directly to GX_Color4u8 (which expects 0-255) made
// every triangle render ~4x too dark. Standard 6-to-8-bit bit-replication expansion
// (matches this codebase's other N-bit-to-8-bit conventions, e.g. gfx3d.h's
// material_5bit_to_8bit table for the 5-bit case).
static inline u8 gxDs3d6To8(u8 v6) { return (u8)((v6 << 2) | (v6 >> 4)); }

static inline void gxDs3dSendColor(const VERT &v, u8 alpha = 255)
{
#ifdef DSA_GXGEOM_PROBE
	// Debug: paint each producer a flat marker colour so a capture shows exactly
	// which pixels GX drew (Accurate magenta, Fast cyan).
	(void)v;
	if (gxRenderModeIsFast()) GX_Color4u8(0, 255, 255, 255);
	else                      GX_Color4u8(255, 0, 255, 255);
#else
	const u8 *c = s_toon.on ? s_toon.rgb : v.color;   // gxDs3dToonBegin
#if !defined(DSA_GXGEOM_MUTATE_STATEDEDUP) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	// Task rec-prep-opt: the same four FIFO bytes as one word store; gxDs3d6To8 on the three
	// colour bytes at once (no bit crosses a byte: << 2 keeps 0xFC of each, >> 4 its high nibble)
	u32 w;
	static_assert(offsetof(VERT, mtxEpoch) == offsetof(VERT, color) + 3, "VERT color/mtxEpoch layout");
	memcpy(&w, c, 4);   // (VERT::color + mtxEpoch, or s_toon.rgb + its pad byte: masked off)
	GX_Color1u32(((w << 2) & 0xFCFCFC00u) | ((w >> 4) & 0x0F0F0F00u) | alpha);
#else
	GX_Color4u8(gxDs3d6To8(c[0]), gxDs3d6To8(c[1]), gxDs3d6To8(c[2]), alpha);
#endif
#endif
}

// A vertex's colour (0-63) as gxDs3dShadeTev's coordinates; pad: GX_VA_TEX0 as well, nothing reads it.
static inline void gxDs3dSendShade(float r, float g, float b, bool pad)
{
	const float k = 255.0f / 63.0f;
	if (pad) GX_TexCoord2f32(0, 0);
	GX_TexCoord2f32(r * k, g * k);
	GX_TexCoord2f32(b * k, 0);
}

// A GxFast toon-LUT vertex's colour (see the toon section): white (the LUT stage multiplies),
// or for textured highlight (hl: kGxOldShade) the grey of its red, which stage 0 modulates the texel by.
static inline void gxDs3dToonColor(float r6, bool hl, u8 alpha)
{
	const u8 g = hl ? gxDs3dF6To8(r6) : 255;
#ifndef DSA_GXGEOM_MUTATE_STATEDEDUP
	GX_Color1u32((u32)g * 0x01010100u | alpha);   // (the same bytes, one store)
#else
	GX_Color4u8(g, g, g, alpha);
#endif
}

static void gxDs3dLoadScreenOrtho()
{
	Mtx44 proj;
	guOrtho(proj, 0, (f32)kScreenH, 0, (f32)kScreenW, 0, 1);
	GX_LoadProjectionMtx(proj, GX_ORTHOGRAPHIC);
	Mtx mv;
	guMtxIdentity(mv);
	GX_LoadPosMtxImm(mv, GX_PNMTX0);
	GX_SetCurrentMtx(GX_PNMTX0);
}

// ---------------------------------------------------------------------------------
// W-buffer depth (gfx3d.wbuffer).
// GxFast only.
//
// The CPU tests depth = u32floor(4096*w) per pixel (LESS), with w = 1/invw and invw
// interpolated linearly in screen space. GX has no W buffer: its depth is post-divide
// z/w, interpolated linearly in screen space, so any GX depth is affine in 1/w. GxFast
// gives it D = 1 - K/w (z_clip = -K): strictly increasing in w, so GX picks the same
// winner as the CPU wherever neither side's quantization ties. K is the frame's smallest
// vertex w less 1% (w over a polygon lies between its vertices' w, so D stays in (0,1);
// GX clips at D = 0), which gives D the most resolution. What differs is the tie set:
// the CPU buckets w in steps of 1/4096, GX in steps of w^2/(K*2^24) -- finer than the
// CPU's for w < 64*sqrt(K), coarser beyond. Near-coplanar surfaces far from the camera
// can therefore z-fight on GX where the CPU separates them (and vice versa near it);
// that is the bounded GxFast inexactness, and why GxAccurate bails W-buffer frames.
// The CLEAR_DEPTH compare maps exactly: the CPU fails iff 4096*w >= clearDepth, i.e.
// D >= 1 - 4096*K/clearDepth. Orthographic polygons (w constant) tie everywhere on both
// sides (later fragment fails), which LESS reproduces.
// ---------------------------------------------------------------------------------
static float s_wK = 1.0f;

static void gxDs3dWSetup()
{
	// s_wK is read only by W-buffer frames (gxDs3dFastXformBuild's wbuf branches, gxDs3dClearDepth's
	// wbuffer branch), so the pass over every polygon (with a full clip for each one the near plane
	// cuts) is skipped otherwise.
	s_wC = 1.0f;
	s_wLane = false;
	if (!gfx3d.wbuffer) return;
	{
		// Task ge-lane: GX clips the lane runs in w at [K, K C / (C - 1)] (D = C (1 - K/w) in
		// [0, 1]), which is their near and far planes when no stored polygon (each clipped at its
		// own planes) reaches past them. The 1e-4 margins: GX's float transform of a vertex on a
		// plane (gxDs3dWSetup's 1% below).
		const GeLaneRun *lr;
		const GeLaneVtx *lv;
		if (gfx3d_laneRuns(gfx3d.polylist, &lr, &lv)) {
			// (hi: infinite without a far plane; no perspective lane run: the stored polygons' range)
			float lo = s_lnNear > 0.0f ? s_lnNear : INFINITY, hi = s_lnNear > 0.0f ? s_lnFar : 0.0f;
			// Polygons the near / far planes leave whole can't widen a range that already holds all
			// their vertices (a side plane's cut only makes new ones between two of them), so when
			// it does, only the others are looked at (ge_storedW).
			const POLYLIST &pl = *gfx3d.polylist;
			const bool few = pl.wCutN <= WCUT_MAX && (pl.wMax == 0.0f || (pl.wMin > lo * (1.0f + 1e-5f) && pl.wMax < hi * (1.0f - 1e-5f)));
			const int polycount = few ? pl.wCutN : pl.count;
			for (int k = 0; k < polycount; ++k) {
				POLY &p = gfx3d.polylist->list[few ? pl.wCut[k] : k];
				const float *P = p.projMatrix;   // (an orthographic one's depth is clamped: gxDs3dFastXformBuild)
				if (P[3] == 0.0f && P[7] == 0.0f && P[11] == 0.0f) continue;
				// (its drawn vertices: the clipper's when one is outside, as the outcodes tell)
				bool cut = (p.clipOr & 0x7F) != 0;
				if (!(p.clipOr & 0x80))
					for (int j = 0; j < p.type; ++j) {
						const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
						cut |= gxDs3dVertOutside(v) || v.coord[3] <= 0.0f;
					}
				const VERT *cv[MAX_CLIPPED_VERTS];
				bool clipped = false;
				int n = p.type;
				if (cut) n = gxDs3dPolyVerts(p, cv, clipped);
				else for (int j = 0; j < n; ++j) cv[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
				for (int j = 0; j < (n >= 3 ? n : 0); ++j) {
					const float w = cv[j]->coord[3];
					if (w > 0.0f) { lo = w < lo ? w : lo; hi = w > hi ? w : hi; }
				}
			}
			s_wK = lo != INFINITY ? lo * (1.0f - 1e-4f) : 1.0f;
			if (hi != INFINITY && hi > lo) {
				const float f = hi * (1.0f + 1e-4f);
				s_wC = f / (f - s_wK);
			}
			s_wLane = true;
			return;
		}
	}
	// (Task ge-reject: with the vertex w of the polygons the geometry engine didn't store)
	float k = gfx3d.polylist->dropMinW;
	bool any = k > 0.0f;
	const int polycount = gfx3d.polylist->count;
	for (int i = 0; i < polycount; ++i) {
		POLY &p = gfx3d.polylist->list[i];
		// The vertices it draws. A clipped polygon lies inside its own vertices' hull, so its
		// w >= their min unless the near plane cut it (a vertex with z < -w, which includes
		// every one behind the eye): only then does it need the clipper's own vertices.
		bool nearCut = false;
		for (int j = 0; j < p.type; ++j) {
			const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
			nearCut |= v.coord[2] < -v.coord[3] || v.coord[3] <= 0.0f;
		}
		if (!nearCut) {
			for (int j = 0; j < p.type; ++j) {
				const float w = gfx3d.vertlist->list[p.vertIndexes[j]].coord[3];
				if (!any || w < k) { k = w; any = true; }
			}
			continue;
		}
		const VERT *cv[MAX_CLIPPED_VERTS];
		bool clipped;
		const int n = gxDs3dPolyVerts(p, cv, clipped);
		for (int j = 0; j < (n >= 3 ? n : 0); ++j) {
			const float w = cv[j]->coord[3];
			if (w > 0.0f && (!any || w < k)) { k = w; any = true; }
		}
	}
	// 1% margin: the nearest vertex would otherwise sit exactly on GX's near clip plane
	// (D = 0), and GxFast's own float transform can put it a hair outside.
	s_wK = (any && k > 0) ? k * 0.99f : 1.0f;   // gxDs3dFrameGate guarantees every w > 0
}

// A frame whose lane has several near / far pairs: GX must clip a run at its own planes, and still give the frame's depth
// C (1 - K/w). The run gets a depth mapping of its own planes, c (1 - k/w) in [0, 1] between them, and a viewport that puts
// this range where the frame's has it, d0 to d1 (both are linear in 1/w). False: the frame's own mapping will do.
static bool gxDs3dLanePlanes(const float *P, float &k, float &c, float &d0, float &d1)
{
	float n, f;
	if (!s_lnPlanes || !s_wLane || gxDs3dNearFar(P, n, f)) return false;   // (an orthographic one: its depth is clamped)
	k = n * (1.0f - 1e-4f);   // (margins: gxDs3dWSetup)
	if (k < s_wK) k = s_wK;
	c = 1.0f;
	if (f != INFINITY) { f *= 1.0f + 1e-4f; c = f / (f - k); }
	d0 = s_wC * (1.0f - s_wK / k);
	d1 = d0 + s_wC * s_wK / (c * k);
	if (d1 > 1.0f) d1 = 1.0f;
	return true;
}

#ifdef DSA_GXGEOM_MUTATE_WREV
// mutation: W depth order reversed (far wins), must fail a3_c32/a3_c33
static inline float gxDs3dWDepthInv(float invw) { return invw > 0.0f ? s_wK * invw : 1.0f; }
#else
static inline float gxDs3dWDepthInv(float invw) { return s_wC * (1.0f - s_wK * invw); }
#endif

// Seeds the EFB's Z with the DS CLEAR_DEPTH value (the CPU rasterizer's
// clearFragment.depth), independent of whatever GX_SetCopyClear or the 2D pass left
// there. Needs gxDs3dLoadScreenOrtho() bound; colour untouched.
// The fog quads' depth for a clear depth at z: not nearer the far plane than 16 steps of the 24-bit
// depth. A quad exactly on the plane is inside GX's clip volume by its rule (-w <= z <= 0), and Dolphin
// draws it, but a real Wii draws nothing there (gxDs3dClearDepth), which would be no fog at all. Only geometry
// within those 16 steps of the far plane loses its fog.
static const float kNearFarZ = -(1.0f - 1.0f / 1048576.0f);
static inline float gxDs3dFogQuadZ(float z)
{
	return (z < kNearFarZ && !(gxOldDraws() & kGxOldFogQuad)) ? kNearFarZ : z;
}

// The screen-ortho position z that lands on the CLEAR_DEPTH value in GX's depth buffer.
static float gxDs3dClearZ()
{
	float z = -(float)(gfx3d_rasterClearDepth() & 0xFFFFFF) / 16777215.0f;
	if (gfx3d.wbuffer) {
		const u32 cd = gfx3d_rasterClearDepth() & 0xFFFFFF;
#ifdef DSA_GXGEOM_MUTATE_WREV
		const float d = 1.0f; (void)cd;
#else
		const float d = cd ? gxDs3dWDepthInv(4096.0f / (float)cd) : 0.0f;
#endif
		z = -(d < 0.0f ? 0.0f : d > 1.0f ? 1.0f : d);   // (> 1: past a lane frame's far clip, gxDs3dWSetup)
	}
	return z;
}

// Task clearimage: the rear-plane clear image's per-pixel depths (s_ciZTex) instead; see its
// section. GX_ZT_REPLACE takes the depth from the last TEV stage's texel (the Z compare is
// already after texturing, gxDs3dSetupCommonState); the texel alpha 255 passes its alpha compare.
static void gxDs3dClearDepthImage()
{
	GX_SetColorUpdate(GX_FALSE);
	GX_SetAlphaUpdate(GX_FALSE);
	GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_LoadTexObj(&s_ciZTex, GX_TEXMAP5);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP5, GX_COLORNULL);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
#ifndef DSA_GXGEOM_MUTATE_CIZFLAT
	GX_SetZTexture(GX_ZT_REPLACE, GX_TF_Z24X8, 0);
#endif
	// mutation (-DDSA_GXGEOM_MUTATE_CIZFLAT): no Z texture, the quad's own flat mid-range z instead
	static const float xy[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
	for (int j = 0; j < 4; ++j) {
		GX_Position3f32(xy[j][0] * kScreenW, xy[j][1] * kScreenH, -0.5f);
		GX_TexCoord2f32(xy[j][0], xy[j][1]);
	}
	GX_End();
	GX_SetZTexture(GX_ZT_DISABLE, GX_TF_Z8, 0);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	GX_SetNumTexGens(0);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetAlphaUpdate(GX_TRUE);
#ifdef DSA_GXGEOM_MUTATE_NOZ
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
#else
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
#endif
}

// id >= 0: the quad writes the EFB alpha as well, the rear plane's polygon ID (gxDs3dEdgeId's form); true if done.
// Not on the far plane, where a real Wii draws no quad at all: Phantom Hourglass' rear plane (ID 0, under the sea) kept
// 63 there and the shore got an outline (hw-runs/run19; Dolphin draws the quad, leaving it out gives the same picture).
static bool gxDs3dClearDepth(int id = -1)
{
	if (gfx3d.enableClearImage && gxDs3dClearImageLive()) { gxDs3dClearDepthImage(); return false; }
	const float z = gxDs3dClearZ();
	if (z < kNearFarZ && !(gxOldDraws() & kGxOldClearId)) id = -1;   // (gxDs3dEdgeBegin writes it)
	GX_SetColorUpdate(GX_FALSE);
	GX_SetAlphaUpdate(id >= 0 ? GX_TRUE : GX_FALSE);
	if (id >= 0) GX_SetDstAlpha(GX_ENABLE, (u8)((id << 2) | (id >> 4)));
	GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
#ifndef DSA_GXGEOM_MUTATE_NOCLEARQUAD   // mutation: the quad draws nothing (gxDsZClearOnCopy)
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position3f32(0, 0, z);                           GX_Color4u8(0, 0, 0, 255);
		GX_Position3f32((f32)kScreenW, 0, z);               GX_Color4u8(0, 0, 0, 255);
		GX_Position3f32((f32)kScreenW, (f32)kScreenH, z);   GX_Color4u8(0, 0, 0, 255);
		GX_Position3f32(0, (f32)kScreenH, z);               GX_Color4u8(0, 0, 0, 255);
	GX_End();
#endif
	if (id >= 0) GX_SetDstAlpha(GX_DISABLE, 0);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetAlphaUpdate(GX_TRUE);
#ifdef DSA_GXGEOM_MUTATE_NOZ
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
#else
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
#endif
	return id >= 0;
}

// ---------------------------------------------------------------------------------
// GxAccurate textured polygons: span quads from rasterize.cpp's own edge walker.
//
// Measured on a3_c30: drawing a textured polygon as one GX primitive picks a different
// texel than the CPU on ~3200 px (whole texel-boundary columns). The CPU does not
// evaluate the attribute plane at a fixed sample point: each span linearly stretches the
// attributes at the TRUE left/right edge crossings (edge_fx_fl interpolates in y only)
// over the integer pixels [XStart, XEnd), a per-span sub-pixel offset GX's plane
// interpolation cannot reproduce. So GxAccurate replays the CPU's shape engine
// (rasterize.cpp: iround 28.4 vertices, Ceil28_4 / FloorDivMod DDA, sort_verts,
// shape_engine; same float expressions in the same order) and draws each span as a
// one-row GX quad whose end attributes are the CPU's span-start value and slope,
// pulled back half a pixel because GX samples pixel centres. Coverage is then the
// CPU's exactly (integer span ends), and u/w, v/w, 1/w go through the projective
// NRM texgen so GX's per-pixel s/q is the CPU's (u/w)*(1/(1/w)).
// ---------------------------------------------------------------------------------
struct GxDs3dSpanVert { float x, y, z, u, v, w; };
// GX (and Dolphin, which reproduces it) samples a quad's pixel x at x + 7/12, not x + 1/2
// (gx_ds_engine_impl.inc's kGxSamplePoint, tuned to 149/256 on the 2D engines). With 1/2
// here, a3_c30 kept 444 px on whole columns, every one GX = the CPU's next texel.
static const float kGxDs3dSpanSamplePoint = 149.0f / 256.0f;   // x, y in 28.4 (as rasterize.cpp keeps them)

static inline int gxDs3dCeil28_4(int value)
{
	const int n = value - 1 + 16;
	if (n >= 0) return n / 16;
	int r = -((-n) / 16);
	r -= ((-n) % 16) ? 1 : 0;
	return r;
}

static inline void gxDs3dFloorDivMod(long num, long den, long &fl, long &mod, bool &failure)
{
	if (den <= 0) failure = true;
	if (num >= 0) { fl = num / den; mod = num % den; }
	else {
		fl = -((-num) / den); mod = (-num) % den;
		if (mod) { fl--; mod = den - mod; }
	}
}

struct GxDs3dEdge {
	long X, XStep, Numerator, Denominator, ErrorTerm;
	int Y, Height;
	float curr[4], step[4];   // invw, z, u, v (edge_fx_fl's dx is always 0)

	void init(const GxDs3dSpanVert *top, const GxDs3dSpanVert *bot, bool &failure)
	{
		Y = gxDs3dCeil28_4((int)top->y);
		const int YEnd = gxDs3dCeil28_4((int)bot->y);
		Height = YEnd - Y;
		if (!Height) return;
		const long dN = long(bot->y - top->y);
		const long dM = long(bot->x - top->x);
		const long InitialNumerator = (long)(dM * 16 * Y - dM * top->y + dN * top->x - 1 + dN * 16);
		gxDs3dFloorDivMod(InitialNumerator, dN * 16, X, ErrorTerm, failure);
		gxDs3dFloorDivMod(dM * 16, dN * 16, XStep, Numerator, failure);
		Denominator = dN * 16;
		const float YPrestep = (float)((int)(Y * 16 - top->y)) / 16.0f;
		const float XPrestep = (float)((int)(X * 16 - top->x)) / 16.0f;
		const float dy = 1 / ((float)dN / 16.0f);
		const float t[4] = { 1 / top->w, top->z, top->u, top->v };
		const float b[4] = { 1 / bot->w, bot->z, bot->u, bot->v };
		for (int k = 0; k < 4; ++k) {
			const float dyk = dy * (b[k] - t[k]);
			curr[k] = t[k] + YPrestep * dyk + XPrestep * 0.0f;
			step[k] = XStep * 0.0f + dyk;
		}
	}
	void doStep()
	{
		X += XStep; Y++; Height--;
		for (int k = 0; k < 4; ++k) curr[k] += step[k];
		ErrorTerm += Numerator;
		if (ErrorTerm >= Denominator) { X++; ErrorTerm -= Denominator; }
	}
};

static void gxDs3dEmitSpan(const GxDs3dEdge &l, const GxDs3dEdge &r, const VERT &cv, bool textured)
{
	const int x0 = (int)l.X;
	const int width = (int)(r.X - l.X);
	if (width <= 0 || l.Y < 0 || l.Y > 191) return;   // rasterize.cpp draws nothing either
	const float invWidth = 1.0f / width;
	float a[4], d[4];
	for (int k = 0; k < 4; ++k) {
		d[k] = (r.curr[k] - l.curr[k]) * invWidth;
#ifdef DSA_GXGEOM_MUTATE_TEXSPANSHIFT
		a[k] = l.curr[k];   // mutation: no half-pixel pull-back, must fail a3_c30
#else
		a[k] = l.curr[k] - kGxDs3dSpanSamplePoint * d[k];
#endif
	}
	const float x1 = (float)(x0 + width), y0 = (float)l.Y, y1 = y0 + 1.0f;
	float e[4];
	for (int k = 0; k < 4; ++k) e[k] = a[k] + (float)width * d[k];
	// NRM = (u/w, v/w, 1/w); position z = -z (see gxDs3dRenderAccurate's gxz note).
	// Untextured spans (clipped polygons) have no NRM in the vertex descriptor.
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position3f32((float)x0, y0, -a[1]); if (textured) GX_Normal3f32(a[2], a[3], a[0]); gxDs3dSendColor(cv);
		GX_Position3f32(x1, y0, -e[1]);        if (textured) GX_Normal3f32(e[2], e[3], e[0]); gxDs3dSendColor(cv);
		GX_Position3f32(x1, y1, -e[1]);        if (textured) GX_Normal3f32(e[2], e[3], e[0]); gxDs3dSendColor(cv);
		GX_Position3f32((float)x0, y1, -a[1]); if (textured) GX_Normal3f32(a[2], a[3], a[0]); gxDs3dSendColor(cv);
	GX_End();
}

// rasterize.cpp's backface test and PolyAttr::isVisible (polygon attr bits 6-7: show back /
// front), on the viewport-transformed float coordinates (before the 28.4 conversion).
static bool gxDs3dPolyVisible(const POLY &p, const GxDs3dSpanVert *v, int type, bool &backfacing)
{
	const int n = type - 1;
	float facing = (v[0].y + v[n].y) * (v[0].x - v[n].x)
	             + (v[1].y + v[0].y) * (v[1].x - v[0].x)
	             + (v[2].y + v[1].y) * (v[2].x - v[1].x);
	for (int j = 2; j < n; j++)
		facing += (v[j + 1].y + v[j].y) * (v[j + 1].x - v[j].x);
	backfacing = facing < 0;
	switch ((p.polyAttr >> 6) & 3) {
		case 0: return false;
		case 1: return backfacing;
		case 2: return !backfacing;
		default: return true;
	}
}

// cv/type: the polygon as rasterize.cpp draws it (gxDs3dPolyVerts, clipped or not).
static void gxDs3dDrawSpansAccurate(const POLY &p, const VIEWPORT &vp, const VERT *const *cv, int type, bool textured)
{
	GxDs3dSpanVert sv[MAX_CLIPPED_VERTS];
	for (int j = 0; j < type; ++j) {
		const VERT &v = *cv[j];
		const float w = v.coord[3];
		GxDs3dSpanVert &o = sv[j];
		o.x = (v.coord[0] + w) / (2 * w);
		o.y = (v.coord[1] + w) / (2 * w);
		o.z = (v.coord[2] + w) / (2 * w);
		o.u = v.texcoord[0] / w;
		o.v = v.texcoord[1] / w;
		o.w = w;
		o.x *= vp.width;  o.x += vp.x;
		o.y *= vp.height; o.y += vp.y;
		o.y = 192 - o.y;
		o.x = fmaxf(0.0f, fminf(256.0f, o.x));
		o.y = fmaxf(0.0f, fminf(192.0f, o.y));
	}
	bool backfacing;
	if (!gxDs3dPolyVisible(p, sv, type, backfacing)) return;
	{
		for (int j = 0; j < type; ++j) {
			sv[j].x = (float)(int)(16.0f * sv[j].x);
			sv[j].y = (float)(int)(16.0f * sv[j].y);
		}
		// shape_engine(type, !backfacing): sort_verts reverses when "backwards".
		const GxDs3dSpanVert *verts[MAX_CLIPPED_VERTS];
		for (int j = 0; j < type; ++j) verts[j] = &sv[j];
		if (!backfacing)
			for (int j = 0; j < type / 2; ++j) { const GxDs3dSpanVert *t = verts[j]; verts[j] = verts[type - j - 1]; verts[type - j - 1] = t; }
		for (;;) {
			bool swap = false;
			for (int j = 1; j < type; ++j) if (verts[0]->y > verts[j]->y) { swap = true; break; }
			if (!swap) break;
			for (int j = 1; j < type; ++j) { const GxDs3dSpanVert *t = verts[j - 1]; verts[j - 1] = verts[j]; verts[j] = t; }
		}
		while (verts[0]->y == verts[1]->y && verts[0]->x > verts[1]->x)
			for (int j = 1; j < type; ++j) { const GxDs3dSpanVert *t = verts[j - 1]; verts[j - 1] = verts[j]; verts[j] = t; }

		const VERT &fv = gfx3d.vertlist->list[p.vertIndexes[0]];   // flat colour (gxDs3dTexColorExact / clipcolor gate)
		bool failure = false;
		int lv = type, rv = 0;
		GxDs3dEdge left, right;
		bool stepLeft = true, stepRight = true;
		for (;;) {
			const int _lv = lv == type ? 0 : lv;
			if (stepLeft)  left.init(verts[_lv], verts[lv - 1], failure);
			if (stepRight) right.init(verts[rv], verts[rv + 1], failure);
			stepLeft = stepRight = false;
			if (failure) return;
			int h = left.Height < right.Height ? left.Height : right.Height;
			while (h--) {
				gxDs3dEmitSpan(left, right, fv, textured);
				left.doStep();
				right.doStep();
			}
			if (right.Height == 0) { stepRight = true; rv++; }
			if (left.Height == 0)  { stepLeft = true; lv--; }
			if (lv <= rv + 1) break;
		}
	}
}

// ---------------------------------------------------------------------------------
// GxAccurate: CPU replicates rasterize.cpp's own homogeneous-divide + viewport
// transform exactly (same formulas, same order), so the resulting screen-space
// position is byte-for-byte what the CPU rasterizer would compute for the same
// vertex. GX is fed plain screen-pixel coordinates under the same orthographic
// screen-space projection already used for 2D content elsewhere in this codebase
// (gxDsBSetup2DState's guOrtho(0,kDsBScreenH,0,kDsBScreenW,0,1) pattern) and an
// identity PNMTX -- see gx_ds_3d_render.h's deviation note for why this replaces
// the design doc's original "feed GX a caller-supplied clip-space w" mechanism
// (GX has no such vertex attribute).
// ---------------------------------------------------------------------------------
void gxDs3dRenderAccurate()
{
	PZ_SUB_SCOPE(PZ_GX3D_ACC);
	PZ_SUB_CLS(8);
	gxDs3dSetupCommonState();
	gxDs3dLoadScreenOrtho();
	gxDs3dClearDepth();

	const int polycount = gfx3d.polylist->count;
	GxDs3dTexState st = {};
	bool first = true;
#ifdef DSA_GXGEOM_DEBUGWHY
	harness_profile_emitf("gxds3dACC enter polycount=%d", polycount);
#endif
	for (int n = 0; n < polycount; ++n) {
		gxDs3dPfIdx(n, polycount, kPfVerts);   // (drawn from the clip-space vertices, no matrices)
		const int i = gfx3d.indexlist[n];   // rasterize.cpp's order (gfx3d_doFlush)
		const POLY &p = gfx3d.polylist->list[i];
		VIEWPORT vp;
		vp.decode(p.viewport);
#ifdef DSA_GXGEOM_DEBUGWHY
		harness_profile_emitf("gxds3dACC poly i=%d type=%d vp=%d,%d,%d,%d", i, p.type, vp.x, vp.y, vp.width, vp.height);
#endif

		if (gxDs3dPolyInvisible(p)) continue;
		gxDs3dToonBegin(p);
		const VERT *cv[MAX_CLIPPED_VERTS];
		bool clipped;
		const int nv = gxDs3dPolyVerts(gfx3d.polylist->list[i], cv, clipped);
		if (nv < 3) continue;   // clipped away
		gxDs3dBindPoly(p, true, st, first);
		first = false;
		if (st.textured || clipped) {
			gxDs3dDrawSpansAccurate(p, vp, cv, nv, st.textured);
			continue;
		}
		GX_Begin(p.type == 4 ? GX_QUADS : GX_TRIANGLES, GX_VTXFMT0, p.type);
		for (int j = 0; j < p.type; ++j) {
			const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
			// rasterize.cpp's own formulas, verbatim (see gfx3d.h/rasterize.cpp's
			// clipping+viewport step): homogeneous divide remaps [-1,1] to [0,1],
			// then the polygon's own glViewport rect, then the DS's Y flip
			// (screen row 0 = top; see the .h file / log section for why GX's own
			// clip-space Y convention needs this same flip when GX does the divide
			// itself, which is exactly what makes this an *empirical* confirmation
			// of that finding once the fixture's silhouette lands in the right place).
			float sx = (v.coord[0] + v.coord[3]) / (2.0f * v.coord[3]);
			float sy = (v.coord[1] + v.coord[3]) / (2.0f * v.coord[3]);
			float sz = (v.coord[2] + v.coord[3]) / (2.0f * v.coord[3]);
			sx = sx * (float)vp.width + (float)vp.x;
			sy = sy * (float)vp.height + (float)vp.y;
			sy = 192.0f - sy;
			if (sx < 0.0f) sx = 0.0f; else if (sx > 256.0f) sx = 256.0f;
			if (sy < 0.0f) sy = 0.0f; else if (sy > 192.0f) sy = 192.0f;
			// rasterize.cpp's edge walker (Ceil28_4) samples each pixel at its top-left
			// corner; GX samples at the pixel centre, so shift by +0.5. Deliberately NOT
			// snapped to the CPU's truncated 1/16 grid: measured on a3_c28, that snap
			// makes GX break sample-on-edge ties differently (29 bad px vs 15 unsnapped).
			sx += kGxDs3dSampleOffset;
			sy += kGxDs3dSampleOffset;
			// Found this pass (Task 13e-precision):
			// guOrtho(mt,t,b,l,r,n,f)'s "-z axis" convention (per libogc's own gu.h doc
			// comment) means the visible eye-space Z range for near=0,far=1 is [-1,0],
			// NOT [0,1] -- feeding the DS's natural 0=near/1=far sz straight into
			// GX_Position3f32 (as this function did before this pass) puts every vertex
			// OUTSIDE that visible range, so nothing was ever actually rasterized: the
			// whole geometry-overlay draw was silently a no-op on real Dolphin, verified
			// with a forced full-screen probe triangle (0 pixels visible with positive Z,
			// full coverage with negated Z). Negating maps sz's [0,1] onto exactly the
			// [-1,0] guOrtho expects.
			const float gxz = -sz;

#ifdef DSA_GXGEOM_DEBUGWHY
			harness_profile_emitf("gxds3dACC vtx i=%d j=%d sx=%d sy=%d gxz=%d col=%d,%d,%d",
			                      i, j, (int)sx, (int)sy, (int)(gxz * 1000.0f),
			                      v.color[0], v.color[1], v.color[2]);
#endif
			GX_Position3f32(sx, sy, gxz);
			gxDs3dSendColor(v);
		}
		GX_End();
	}
	gxDs3dRestoreState();
}

// ---------------------------------------------------------------------------------
// GxFast: GX's transform hardware does the multiply + perspective divide against
// VERT::objcoord, using the polygon's own mvMatrix/projMatrix snapshot (a later
// polygon can have different matrices) folded per gxDs3dFastXformBuild(). No Y flip:
// GX and the DS both put NDC y=+1 at the top of the viewport. The DS viewport
// (bottom-left origin) becomes a GX viewport (top-left origin).
//
// Polygon-ID tag pass (gxDs3dTransIdPlan's runs). For a tagged run of ID X (nothing before
// it stamped X on its pixels, the plan guarantees that), rasterize.cpp draws a pixel from
// the FIRST run polygon whose fragment there passes depth (against the depth before the
// run: the only earlier writer at that pixel would be that same first polygon) and alpha
// (0 < a < 31: a == 31 fragments, drawn by pass 0, take no part), and drops every later one.
// So before the run:
//  1. copy the EFB colour out (RGBA8, exact for the RGB8 EFB), clear it to tag 0;
//  2. draw the run in REVERSE order, no blend, depth test LESS without update, writing the
//     polygon's 1-based position as colour (R = low byte, B = high byte), same alpha
//     compare as its real draw: each pixel ends with the lowest winning position;
//  3. copy R and B out as I8 tag textures, draw the saved colour back;
// then draw the run normally, with a TEV stage per tag byte that zeroes the alpha unless
// the tag texel (sampled at the fragment's own screen position: TEXMTX1 maps the position
// the polygon submits to screen pixel centres) equals the polygon's position, so the alpha
// compare drops the fragment's colour and depth exactly where the DS would. Same geometry,
// same state, so coverage and depth results of the two draws are identical. Needs an 8-bit
// R/B EFB (RGB8_Z24): RGB565 (rmode->aa) bails `transid`, RGBA6 only runs with holes, and a
// frame with translucent polygons has none. Buffers (288 KB) live only for the render.
// A carried run (gxDs3dTransIdPlan) first clears to 0 and draws its range [c0, n0) the same
// way in FORWARD order, colour 255 for its own ID, 0 (tag 256) for others, and copies R out
// as the stamp mask (s_tagCarryBuf, 48 KB more, TEXMAP6); its draw's last TEV stage zeroes
// the alpha where the mask is set.
// All of it happens in the run's box alone (gxDs3dTagRect). The segments of a chained run share one mask: segment k
// (c.tagSeg) leaves 254 - k where it is the first to stamp, and its own draws are dropped only where the mask
// holds more than that, a stamp from before it. So a segment touches the pixels of its own polygons and no
// others: the trees of GTA: Chinatown Wars are leaf polygons with soft edges, up to 50 segments a frame, and with
// the whole screen for each of them they were most of what the GPU drew.
// ---------------------------------------------------------------------------------
// Task player-tris: a polygon built across a position/projection matrix command (VERT::
// mtxEpoch differs between its vertices: SM64DS's skinned characters load a bone matrix
// between the vertices of a strip) has only its LAST matrix pair in mvMatrix/projMatrix,
// so redrawing every objcoord through that snapshot puts the earlier vertices in the wrong
// place (limbs drawn as scattered slivers). Their object positions are re-derived for the
// snapshot from the clip coordinates the CPU computed. gxDs3dFastPoly only uses this with an
// affine MV (else the polygon is drawn from clip space), so Q = P*MV maps (obj, 1) to the clip
// coordinate exactly: obj solves the 4x3 system A obj = coord - q3 (A: Q's first three columns,
// q3: its last), by the pseudo-inverse (A^T A)^-1 A^T. Q itself need not be invertible: HG's
// W-buffered title scene uses a P whose depth row equals its w row (Task hg-hooh: inverting Q
// failed there and the wing vertices kept the last bone's objcoord, drawn as long spikes).
// The snapshot's own vertices (the newest epoch) keep their objcoord exactly, so
// depth against neighbouring polygons on the same matrix is
// bit-identical to the unmixed path. Returns false (use objcoord) for an unmixed polygon.
static const float *s_mixInvKey = NULL;
static double s_mixInv[3][4], s_mixQ3[4];
static bool s_mixInvOk = false;
static bool gxDs3dMixedObj(const POLY &p, float out[4][3])
{
	const int n = p.type;
	const VERT *v[4];
	u8 eNew = 0;
	bool mixed = false;
	for (int j = 0; j < n; ++j) {
		v[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
		if (j == 0) eNew = v[0]->mtxEpoch;
		else if (v[j]->mtxEpoch != eNew) {
			mixed = true;
			if ((s8)(u8)(v[j]->mtxEpoch - eNew) > 0) eNew = v[j]->mtxEpoch;
		}
	}
	if (!mixed) return false;
	if (s_mixInvKey != p.mvMatrix) {
		// Q = P * MV (column-major, vec' = Q * vec as MatrixMultVec4x4); A = Q[:, 0..2].
		double q[4][4];
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				double t = 0;
				for (int k = 0; k < 4; ++k) t += (double)p.projMatrix[k * 4 + r] * (double)p.mvMatrix[c * 4 + k];
				q[r][c] = t;
			}
		// [A^T A | I] -> [I | (A^T A)^-1], partial pivoting
		double a[3][6];
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c) {
				double t = 0;
				for (int k = 0; k < 4; ++k) t += q[k][r] * q[k][c];
				a[r][c] = t;
				a[r][3 + c] = r == c;
			}
		double scale = 0;
		for (int r = 0; r < 3; ++r) scale = a[r][r] > scale ? a[r][r] : scale;
		s_mixInvOk = scale > 0;
		for (int c = 0; c < 3 && s_mixInvOk; ++c) {
			int piv = c;
			for (int r = c + 1; r < 3; ++r) if (fabs(a[r][c]) > fabs(a[piv][c])) piv = r;
			if (fabs(a[piv][c]) < 1e-12 * scale) { s_mixInvOk = false; break; }
			if (piv != c) for (int k = 0; k < 6; ++k) { const double t = a[c][k]; a[c][k] = a[piv][k]; a[piv][k] = t; }
			const double d = 1.0 / a[c][c];
			for (int k = 0; k < 6; ++k) a[c][k] *= d;
			for (int r = 0; r < 3; ++r) {
				if (r == c) continue;
				const double f = a[r][c];
				if (f != 0) for (int k = 0; k < 6; ++k) a[r][k] -= f * a[c][k];
			}
		}
		for (int r = 0; r < 3; ++r)
			for (int k = 0; k < 4; ++k) {
				double t = 0;
				for (int c = 0; c < 3; ++c) t += a[r][3 + c] * q[k][c];
				s_mixInv[r][k] = t;
			}
		for (int k = 0; k < 4; ++k) s_mixQ3[k] = q[k][3];
		s_mixInvKey = p.mvMatrix;
	}
	if (!s_mixInvOk) return false;
	for (int j = 0; j < n; ++j) {
		if (v[j]->mtxEpoch == eNew) { out[j][0] = v[j]->objcoord[0]; out[j][1] = v[j]->objcoord[1]; out[j][2] = v[j]->objcoord[2]; continue; }
		const float *cc = v[j]->coord;
		double b[4];
		for (int k = 0; k < 4; ++k) b[k] = (double)cc[k] - s_mixQ3[k];
		for (int r = 0; r < 3; ++r)
			out[j][r] = (float)(s_mixInv[r][0] * b[0] + s_mixInv[r][1] * b[1] + s_mixInv[r][2] * b[2] + s_mixInv[r][3] * b[3]);
	}
	return true;
}

struct GxDs3dFastCtx {
	float lastMv[16], lastProj[16];
	u32 lastVp;
	bool haveLast, first, blendOn, ortho, wbuf;
	bool vtxXf;            // Task gate-remaining: the loaded projection is gxDs3dFastXformVerts' (clip-space draw)
	int curMtx;            // 0: PNMTX0 (the polygon's transform), 1: PNMTX1 (identity, clipped)
	GxDs3dTexState st;
	Mtx pos;               // PNMTX0's matrix (tag texgen)
	VIEWPORT vp;
	int tagMode;           // TEV/texgen set up for: 0 plain, 1 tag write, 2 tag test, 3 shadow test; -1 unknown
	bool tagTextured, tagTwo;
	bool tagCarry;         // the run's tag test also tests the stamp mask (TEXMAP6)
	int tagSeg;            // the segment's number in its run (gxDs3dTagRunPrepass)
	bool carryMask;    // drawing a carried run's stamp mask
	bool shCount;          // shadow prepass: count fragments (colour 1, no alpha/ID rules, see the shadow section)
	bool shTest;           // this polygon is a shadow draw: stencil (and opaque-ID) test
	bool shId;             // the opaque-ID texture is built (gxDs3dShadowIdPass): shadow draws test it
	bool shIdPass;         // drawing that texture: translucent polygons give their alpha-31 fragments only
	bool toonLut;          // the toon LUT is loaded (gxDs3dToonLutEnsure): mode-2 polygons use it
	int toonKey;           // stages installed after the tag stages (kPost*)
	bool zEqBase;          // every polygon draws with GX_EQUAL / no Z write (the fog redraw), not LESS / write
	bool prefill;          // Task trans-blendclear: gxDs3dTransPrefill's draws (every fragment, no Z write)
	bool shIdA;            // that texture holds the ID as the EFB alpha did (id << 2 | id >> 4), not ID + 1
	bool edge;             // the opaque polygons leave their ID in the EFB alpha (gxDs3dEdgeId)
	s8 edgeId;             // the ID GX_SetDstAlpha holds; -1: off
	bool fogMask;          // gxDs3dFogRedrawMask: a translucent polygon's every fragment, in one pass
	bool idSolid;          // gxDs3dEdgeSolidDraws, with fogMask: its alpha-31 fragments alone, no depth write
	const u8 *vis;         // Task 3d-percost: s_polyVis when valid for this list, else NULL
	const float *lastMvP, *lastProjP;   // Task 3d-percost: the POLYMTX entries lastMv/lastProj hold
	u32 projKey[7];        // Task rec-prep-opt: the projection last loaded here (valid while haveLast)
	u32 kVal[4];           // GX_KCOLOR0-3 as last set here (kOk: bit set = still that)
	u8 kOk;
	int bFrom, bTo, bStep; // gxDs3dFastPoly may go on with the polygons at these indexlist positions (gxDs3dBatch); bFrom == bTo: none
	int bTook;             // how many of them it took
	s8 tagMtx;             // GX_TEXMTX1 is gxDs3dTagTexMtx's for the loaded matrices, 0 / 1 = clipped; -1: not
};

// What the opaque polygons write there: the ID itself, or, in a frame without edge marking whose
// fog pass needs the unfogged ones' mask (s_idFog), 32 for a polygon without fog plus the number of its ID among the
// shadow draws' (0: none of them). Then the image also is the fog mask, and gxDs3dFogRedrawMask's pass (the EFB saved,
// cleared, the polygons again, copied, restored) is left out. The mask then follows the polygon that
// wrote the pixel, as on the DS, where that pass took any at the same depth.
// Not where a shadow draw's ID is both with and without fog, or translucent polygons without
// fog must go into the mask. gxOldDraws() & kGxOldFogRedraw: never.
// With edge marking (s_idPair) every pair of an ID and with / without fog that the frame has gets a number, and
// the image is read as a colour-index texture through two palettes: the ID (edges, shadow draws) and "no fog"
// (the fog quads), gxDs3dIdPairViews. Translucent polygons without fog then write kIdNoFog into the EFB
// alpha, which is copied a second time, for the fog alone (gxDs3dFogMarks). Not with more than kIdNoFog
// pairs. gxOldDraws() & kGxOldEdgeFog: never.
enum { kIdNoFog = 63 };
static bool s_idFog = false, s_idPair = false;   // (s_idPair: s_idFog as well)
static u8 s_idNum[64], s_idNumUnf[64];   // (s_idNumUnf, s_idOf, s_idUnf: s_idPair) the number of an ID, without fog,
static u8 s_idOf[64];                    // the ID of a number
static u64 s_idUnf;                      // and the numbers without fog
static inline int gxDs3dIdDraw(u32 attr)
{
	const int id = (attr >> 24) & 0x3F;
	if (s_idPair) return (attr & 0x8000) ? s_idNum[id] : s_idNumUnf[id];
	return s_idFog ? s_idNum[id] | ((attr & 0x8000) ? 0 : 32) : id;
}
// A shadow draw's ID as the opaque polygons of that ID wrote it (s_idPair: as the palette gives it).
static inline int gxDs3dIdTest(int id) { return s_idFog && !s_idPair ? s_idNum[id] | (((s_opIdUnf >> id) & 1) << 5) : id; }

static bool gxDs3dFogRBuffer();

// The translucent polygons that are opaque for the most part, texture and all (HeartGold's windmill, A3I5, 7/8 of the
// texels): on the DS their alpha-31 pixels have their polygon ID, so with edge marking these go into the ID image after
// the opaque polygons (gxDs3dEdgeSolidDraws). One whose texture is mostly something else does not (Phantom Hourglass'
// fairy): the DS marks its polygon's border alone, we would mark the outline of the picture on it.
static const int kEdgeSolidMax = 512;
static u16 s_edgeSolid[kEdgeSolidMax];   // indexlist positions
static int s_edgeSolids = 0;
static void gxDs3dEdgeSolidFind()
{
	s_edgeSolids = 0;
	if (!s_gateEdge || (gxOldDraws() & kGxOldEdgeRule)) return;
	for (int n = s_gateNOpq > 0 ? s_gateNOpq : 0; n < gfx3d.polylist->count && s_edgeSolids < kEdgeSolidMax; ++n) {
		const POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
		if (gxDs3dPolyMode(p) != 3 && gxDs3dShadowA31(p) && gxDs3dTexSolid(p)) s_edgeSolid[s_edgeSolids++] = (u16)n;
	}
}

static void gxDs3dIdPairs()
{
	if ((gxOldDraws() & kGxOldEdgeFog) || (s_gateFogTr && !gxDs3dFogRBuffer())) return;
	u64 ids[2] = { s_opIdFog | 1ull << ((gfx3d_rasterClearColor() >> 24) & 0x3F), s_opIdUnf };
	for (int k = 0; k < s_edgeSolids; ++k) {
		const u32 attr = gfx3d.polylist->list[gfx3d.indexlist[s_edgeSolid[k]]].polyAttr;
		ids[(attr & 0x8000) ? 0 : 1] |= 1ull << ((attr >> 24) & 0x3F);
	}
	int n = 0;
	memset(s_idOf, 0, sizeof(s_idOf));
	s_idUnf = 1ull << kIdNoFog;
	for (int unf = 0; unf < 2; ++unf)
		for (int id = 0; id < 64; ++id) {
			if (!((ids[unf] >> id) & 1)) continue;
			if (n == kIdNoFog) return;
			if (unf) s_idUnf |= 1ull << n;
			s_idOf[n] = (u8)id;
			(unf ? s_idNumUnf : s_idNum)[id] = (u8)n++;
		}
	s_idFog = s_idPair = true;
}

static void gxDs3dIdCodes(bool fogMask)
{
	s_idFog = s_idPair = false;
	if (!fogMask || (gxOldDraws() & kGxOldFogRedraw)) return;
	if (s_gateEdge) { gxDs3dIdPairs(); return; }
	if (s_gateFogTr) return;
	const int clearId = (gfx3d_rasterClearColor() >> 24) & 0x3F;
	const u64 fog = s_opIdFog | 1ull << clearId;
	int n = 0;
	memset(s_idNum, 0, sizeof(s_idNum));
	for (int k = 0; k < s_shGroupCount; ++k)
		for (int q = s_shGroups[k].d0; q < s_shGroups[k].d1; ++q) {
			const int id = gxDs3dPolyId(gfx3d.polylist->list[gfx3d.indexlist[q]]);
			if (s_idNum[id]) continue;
			if (n == 31 || ((fog & s_opIdUnf) >> id) & 1) return;
			s_idNum[id] = (u8)++n;
		}
	s_idFog = true;
}

// Edge marking: the opaque polygons' draws write their ID (6 bits, the RGBA6 EFB's alpha) through
// the pixel engine's constant alpha, which comes after the alpha compare; id (gxDs3dIdDraw) -1: off.
static inline void gxDs3dEdgeId(GxDs3dFastCtx &c, int id)
{
	if (c.edgeId == id) return;
	c.edgeId = (s8)id;
	GX_SetDstAlpha(id >= 0 ? GX_ENABLE : GX_DISABLE, (u8)(id >= 0 ? (id << 2) | (id >> 4) : 0));
}

static inline void gxDs3dKColor(GxDs3dFastCtx &c, int k, u8 r, u8 g, u8 b, u8 a)
{
	const u32 v = ((u32)r << 24) | ((u32)g << 16) | ((u32)b << 8) | a;
	if (((c.kOk >> k) & 1) && c.kVal[k] == v) return;
	c.kOk |= 1 << k;
	c.kVal[k] = v;
	const GXColor col = { r, g, b, a };
	GX_SetTevKColor((u8)(GX_KCOLOR0 + k), col);
}

static void *s_tagSaveBuf = nullptr, *s_tagLoBuf = nullptr, *s_tagHiBuf = nullptr;
static GXTexObj s_tagSaveTex, s_tagLoTex, s_tagHiTex;
static void *s_tagCarryBuf = nullptr;
static GXTexObj s_tagCarryTex;

// Task gxfast-perf: per polylist index, what the main pass's gxDs3dFastPoly found for a
// polygon it ran gxDs3dTransShapeBuild on, so the shadow ID pass (which replays the
// polygons drawn before it) skips the ones that draw nothing and box-tests the rest on
// their outline instead of re-projecting them. Only filled in a frame with a shadow plan
// (s_shRec); grow-only. Task rec-prep-opt: kShBoxNear, the ID pass draws it without a test
// (gxDs3dShadowPolyMayHit already ran in the main pass), and s_shRec ends with the ID pass (no
// later polygon's entry is read); s_shPolyBox / kShBoxDraws only with -DDSA_GXGEOM_MUTATE_SHBOX.
enum { kShBoxUnknown = 0, kShBoxDraws, kShBoxNone, kShBoxNear };
static bool gxDs3dShadowPolyMayHit(const POLY &p);
static bool s_shRec = false;
static u8 *s_shBoxState = nullptr;
static float (*s_shPolyBox)[4] = nullptr;
static int s_shBoxCap = 0;
static bool gxDs3dShBoxAlloc(int n)
{
	if (n > s_shBoxCap) {
#ifdef DSA_GXGEOM_MUTATE_SHBOX
		free(s_shBoxState); free(s_shPolyBox);
		s_shBoxState = (u8 *)malloc(n);
		s_shPolyBox = (float (*)[4])malloc(n * sizeof(float[4]));
		s_shBoxCap = (s_shBoxState && s_shPolyBox) ? n : 0;
		if (!s_shBoxCap) { free(s_shBoxState); free(s_shPolyBox); s_shBoxState = nullptr; s_shPolyBox = nullptr; return false; }
#else
		free(s_shBoxState);
		s_shBoxState = (u8 *)malloc(n);
		s_shBoxCap = s_shBoxState ? n : 0;
		if (!s_shBoxCap) return false;
#endif
	}
	memset(s_shBoxState, kShBoxUnknown, n);
	return true;
}

static bool gxDs3dTagSaveBuffer()   // (alone: the edge pass's depths, gxDs3dEdgePass)
{
	if (s_tagSaveBuf) return true;
	const u32 cb = gxDs3dScreenBytes(4);
	s_tagSaveBuf = memalign(32, cb);
	if (!s_tagSaveBuf) return false;
	// EFB copy targets: no dirty line of the heap's previous user may be written back over them.
	DCInvalidateRange(s_tagSaveBuf, cb);
	gxDs3dScreenTex(&s_tagSaveTex, s_tagSaveBuf, GX_TF_RGBA8);
	return true;
}

static bool gxDs3dTagBuffers()
{
	if (s_tagLoBuf) return true;
	const u32 ib = gxDs3dScreenBytes(1);
	if (!gxDs3dTagSaveBuffer()) return false;
	s_tagLoBuf = memalign(32, ib);
	s_tagHiBuf = memalign(32, ib);
	if (!s_tagLoBuf || !s_tagHiBuf) {
		free(s_tagLoBuf); free(s_tagHiBuf);
		s_tagLoBuf = s_tagHiBuf = nullptr;
		return false;
	}
	DCInvalidateRange(s_tagLoBuf, ib);
	DCInvalidateRange(s_tagHiBuf, ib);
	gxDs3dScreenTex(&s_tagLoTex, s_tagLoBuf, GX_TF_I8);
	gxDs3dScreenTex(&s_tagHiTex, s_tagHiBuf, GX_TF_I8);
	return true;
}

// The carried runs' stamp mask (see the section comment), I8.
static bool gxDs3dTagCarryBuffer()
{
	if (s_tagCarryBuf) return true;
	const u32 ib = gxDs3dScreenBytes(1);
	s_tagCarryBuf = memalign(32, ib);
	if (!s_tagCarryBuf) return false;
	DCInvalidateRange(s_tagCarryBuf, ib);
	gxDs3dScreenTex(&s_tagCarryTex, s_tagCarryBuf, GX_TF_I8);
	return true;
}

// Shadow volumes (see the shadow section): the tag buffers (colour save, s in s_tagLoBuf)
// plus the counter carried between groups and the opaque-ID texture, I8 each (96 KB more).
static void *s_shCntBuf = nullptr, *s_shIdBuf = nullptr;
static GXTexObj s_shCntTex, s_shIdTex;
static void *s_shKeepBuf[kShKeepMax];   // gxDs3dCarryShadowKeep's stencil copies, I8 each
static GXTexObj s_shKeepTex[kShKeepMax];

static void gxDs3dShadowKeepFree()
{
	for (int k = 0; k < kShKeepMax; ++k) { free(s_shKeepBuf[k]); s_shKeepBuf[k] = nullptr; }
}

static bool gxDs3dShadowKeepBuffers(int n)
{
	const u32 ib = gxDs3dScreenBytes(1);
	for (int k = 0; k < n; ++k) {
		if (s_shKeepBuf[k]) continue;
		s_shKeepBuf[k] = memalign(32, ib);
		if (!s_shKeepBuf[k]) { gxDs3dShadowKeepFree(); return false; }
		DCInvalidateRange(s_shKeepBuf[k], ib);
		gxDs3dScreenTex(&s_shKeepTex[k], s_shKeepBuf[k], GX_TF_I8);
	}
	return true;
}

// Task shadow-cases: s of a group inside a tagged run's span (GxDs3dShGroup::ownS), I8,
// allocated the first time a frame needs it.
static void *s_shSBuf = nullptr;
static GXTexObj s_shSTex;

static bool gxDs3dShadowBuffers()
{
	if (!gxDs3dTagBuffers()) return false;
	const u32 ib = gxDs3dScreenBytes(1);
	if (s_shOwnS && !s_shSBuf) {
		s_shSBuf = memalign(32, ib);
		if (!s_shSBuf) return false;
		DCInvalidateRange(s_shSBuf, ib);
		gxDs3dScreenTex(&s_shSTex, s_shSBuf, GX_TF_I8);
	}
	if (s_shCntBuf) return true;
	s_shCntBuf = memalign(32, ib);
	s_shIdBuf = memalign(32, ib);
	if (!s_shCntBuf || !s_shIdBuf) {
		free(s_shCntBuf); free(s_shIdBuf);
		s_shCntBuf = s_shIdBuf = nullptr;
		return false;
	}
	DCInvalidateRange(s_shCntBuf, ib);
	DCInvalidateRange(s_shIdBuf, ib);
	gxDs3dScreenTex(&s_shCntTex, s_shCntBuf, GX_TF_I8);
	gxDs3dScreenTex(&s_shIdTex, s_shIdBuf, GX_TF_I8);
	return true;
}

// Task g3-dcache: the tag / shadow buffers are allocated once (first frame that needs them)
// and kept. They were freed and re-allocated every 3D frame, each time with a GX_DrawDone
// and a DCInvalidateRange over ~192-288 KB (6-9 K dcbi) on the record path. Only the GPU
// reads or writes them (EFB copy targets, texture sources), in FIFO order, so a new
// recording's copies into them can't overtake the previous list's reads.

// TEV stage 1 (and 2) after gxDs3dBindPoly's stage 0, per tagMode (see the section comment).
// Mode 3 (shadow draws, untextured; `two` = test the opaque ID too, see the shadow section).
// Mode 2 with `carry`: one more stage for the stamp mask. Mode 4: mode 3 writing the tag
// colour (K0), a carried run's mask draw of a shadow draw.
static void gxDs3dTagTev(int mode, bool textured, bool two, bool carry = false)
{
	if (mode == 3 || mode == 4) {
		GX_SetNumTexGens(1);
		GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX3x4, GX_TG_POS, GX_TEXMTX1);
		GX_SetNumTevStages(two ? 4 : 2);
		for (int k = 1; k < (two ? 4 : 2); ++k) {
			const u8 stage = (u8)(GX_TEVSTAGE0 + k);
			GX_SetTevOrder(stage, GX_TEXCOORD0, k == 1 ? GX_TEXMAP4 : GX_TEXMAP5, GX_COLORNULL);
			GX_SetTevKAlphaSel(stage, k == 1 ? GX_TEV_KASEL_K2_A : GX_TEV_KASEL_K3_A);
			GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
			GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		}
		if (mode == 4) {
			GX_SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_K0);
			GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST);
		}
		// stage 1: alpha = (stencil texel == 0) ? alpha : 0
		GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_TEXA, GX_CA_KONST, GX_CA_APREV, GX_CA_ZERO);
		GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_COMP_A8_EQ, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		if (two) {
			// alpha = (ID texel != ID + 1) ? alpha : 0, as (texel > K) + (K > texel): TEV has no NE
			GX_SetTevAlphaIn(GX_TEVSTAGE2, GX_CA_TEXA, GX_CA_KONST, GX_CA_APREV, GX_CA_ZERO);
			GX_SetTevAlphaOp(GX_TEVSTAGE2, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
			GX_SetTevAlphaIn(GX_TEVSTAGE3, GX_CA_KONST, GX_CA_TEXA, GX_CA_APREV, GX_CA_A0);
			GX_SetTevAlphaOp(GX_TEVSTAGE3, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		}
		return;
	}
	if (mode == 0) {
		GX_SetNumTevStages(1);
		GX_SetNumTexGens(textured ? 1 : 0);
		return;
	}
	if (mode == 1) {
		GX_SetNumTexGens(textured ? 1 : 0);
		GX_SetNumTevStages(2);
		GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
		GX_SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_K0);
		GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST);
		GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		return;
	}
	const u8 tc = textured ? GX_TEXCOORD1 : GX_TEXCOORD0;
	GX_SetNumTexGens(textured ? 2 : 1);
	GX_SetTexCoordGen(tc, GX_TG_MTX3x4, GX_TG_POS, GX_TEXMTX1);
	GX_SetNumTevStages((two ? 3 : 2) + (carry ? 1 : 0));
	if (carry) {
		// alpha = (stamp mask texel < K3) ? alpha : 0 (gxDs3dTagRunPrepass)
		const u8 stage = two ? GX_TEVSTAGE3 : GX_TEVSTAGE2;
		GX_SetTevOrder(stage, tc, GX_TEXMAP6, GX_COLORNULL);
		GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
		GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevKAlphaSel(stage, GX_TEV_KASEL_K3_A);
		GX_SetTevAlphaIn(stage, GX_CA_KONST, GX_CA_TEXA, GX_CA_APREV, GX_CA_ZERO);
		GX_SetTevAlphaOp(stage, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	for (int k = 0; k < (two ? 2 : 1); ++k) {
		const u8 stage = k ? GX_TEVSTAGE2 : GX_TEVSTAGE1;
		GX_SetTevOrder(stage, tc, k ? GX_TEXMAP2 : GX_TEXMAP1, GX_COLORNULL);
		GX_SetTevKAlphaSel(stage, k ? GX_TEV_KASEL_K1_A : GX_TEV_KASEL_K0_A);
		GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
		GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		// alpha = (tag texel == this polygon's tag byte) ? alpha : 0
		GX_SetTevAlphaIn(stage, GX_CA_TEXA, GX_CA_KONST, GX_CA_APREV, GX_CA_ZERO);
		GX_SetTevAlphaOp(stage, GX_TEV_COMP_A8_EQ, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
}

// TEXMTX1: the position a polygon submits -> (s*q, t*q, q) with s, t its screen pixel centre
// in the 256x192 tag texture (gxDs3dScreenXY's mapping, which GX's viewport, offset by
// kGxDs3dFastSampleOffset, puts within 1/16 px of the pixel centre).
static void gxDs3dTagTexMtx(GxDs3dFastCtx &c, bool clipped)
{
	if (c.tagMtx == (s8)clipped) return;   // (gxDs3dFastPoly: neither the viewport nor the matrices changed since)
	c.tagMtx = clipped;
	float C[3][4];
	memset(C, 0, sizeof(C));
	if (clipped) {
		C[0][0] = 1; C[1][1] = 1;
		if (c.ortho) C[2][3] = 1; else C[2][2] = -1;   // submitted (X, Y, -W) or (X/W, Y/W, Z/W)
	} else {
		for (int k = 0; k < 4; ++k) {
			C[0][k] = c.pos[0][k];
			C[1][k] = c.pos[1][k];
			C[2][k] = c.ortho ? (k == 3 ? 1.0f : 0.0f) : -c.pos[2][k];
		}
	}
	const float hw = 0.5f * (float)c.vp.width, hh = 0.5f * (float)c.vp.height;
	const float ox = (float)c.vp.x + hw + 0.5f / s_sx, oy = (float)(kScreenH - c.vp.y) - hh + 0.5f / s_sy;
	Mtx T;
	for (int k = 0; k < 4; ++k) {
		T[0][k] = (ox * C[2][k] + hw * C[0][k]) / (float)kScreenW;
		T[1][k] = (oy * C[2][k] - hh * C[1][k]) / (float)kScreenH;
		T[2][k] = C[2][k];
	}
	GX_LoadTexMtxImm(T, GX_TEXMTX1, GX_MTX3x4);
}

// Task trans-blendclear, kTransDstAlpha (see the translucent section): one translucent draw as
// three, with the same fragments (Z compare zf, alpha compare and tag stages unchanged): sub 0
// alpha only, GX_BM_SUBTRACT: A = max(Ad - As, 0); sub 1 alpha only, ONE + ONE: A += As, i.e.
// max(Ad, As); sub 2 the colour blend with the polygon's Z write (zwr), alpha kept. Exact in
// the RGBA6 EFB: As = 8 (a + 1) = 4 a6 and the blender's 6-to-8 expansion of Ad adds < 4, so
// neither step carries into the stored 6 bits (an opaque 63 stays 63).
static void gxDs3dTransAlphaSub(int sub, u8 zf, u8 zwr)
{
	if (sub == 0) {
		GX_SetColorUpdate(GX_FALSE);
		GX_SetZMode(GX_TRUE, zf, GX_FALSE);
		GX_SetBlendMode(GX_BM_SUBTRACT, GX_BL_ONE, GX_BL_ONE, GX_LO_CLEAR);
	} else if (sub == 1) {
		GX_SetBlendMode(GX_BM_BLEND, GX_BL_ONE, GX_BL_ONE, GX_LO_CLEAR);
	} else {
		GX_SetColorUpdate(GX_TRUE);
		GX_SetAlphaUpdate(GX_FALSE);
		GX_SetZMode(GX_TRUE, zf, zwr);
		GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	}
}

// Depth-equal polygons (POLYGON_ATTR bit 14) over lane runs. The game sends the same triangles twice:
// an opaque base, then a layer that the DS draws where its depth equals the base's, within a margin
// (+-0x200 of 24 bits, W-buffer +-0xFF; GBATEK). The base is a lane run, clipped by GX from its object
// vertices; the layer is a stored polygon, clipped by GFX3D_Clipper: on a polygon that leaves the
// screen the two depths differ in the last bits, so GX_EQUAL kept the layer on some triangles and
// bands and dropped it on others, changing as the camera moved (Spirit Tracks' sea, which has 12
// triangles far larger than the screen). gxDs3dDeqMatch, after the lane's main pass, finds each
// layer polygon's lane polygon (same object vertices, matrices, viewport; render sides included).
// gxDs3dFastPoly then draws it as the lane does (object vertices, GX clips) and, as the base covers
// everything the layer does, tests GX_LEQUAL with the layer a little nearer (gxDs3dDeqBias), so that
// a different vertex order in the triangle setup can't bring the difference back. A base texture
// with transparent texels leaves holes in the base's depth: GX_EQUAL then, without the bias.
// A layer with other triangles than its base (Phantom Hourglass: Link's round shadow, one quad on the
// sea's big triangles) is looked for by its place instead: gxDs3dDeqCover. Any other draws as before.
enum { kDeqNone = 0, kDeqPath, kDeqBias, kDeqCover, kDeqPart };
static const int kDeqMax = 256;
static struct { POLY *p; s16 v[4][3]; u8 n, how; } s_deq[kDeqMax];
static int s_deqN = 0;
static inline u32 gxDs3dDeqHash(u32 x, u32 y, u32 z) { return ((x * 31 + y) * 31 + z) * 0x9E3779B1u >> 24; }

// How much nearer a kDeqBias polygon is tested, in GX depth: half the DS's margin at its
// farthest vertex, within 2..cap steps of the 24-bit depth (kDeqBias: the measured difference is 1-2 steps).
static float gxDs3dDeqBias(const POLY &p, bool wbuf, float cap)
{
	float steps = 256.0f;
	if (wbuf) {
		float w = 0;
		for (int j = 0; j < p.type; ++j) {
			const float vw = gfx3d.vertlist->list[p.vertIndexes[j]].coord[3];
			w = vw > w ? vw : w;
		}
		// D = C (1 - K/w): dD = C K dw / w^2, dw = 255/4096
		if (w > 0.0f) steps = s_wC * s_wK * (0.5f * 255.0f / 4096.0f * 16777216.0f) / (w * w);
	}
	steps = steps < 2.0f ? 2.0f : steps > cap ? cap : steps;
	return steps / 16777216.0f;
}
static const float kDeqCapBias = 64.0f;
// kDeqCover / kDeqPart: the DS's whole margin.
static inline float gxDs3dDeqCoverBias(const POLY &p, bool wbuf) { return 2.0f * gxDs3dDeqBias(p, wbuf, 1024.0f); }

// Is a layer inside opaque polygons drawn before it that have its depth, within the DS's margin?
// Then GX_LEQUAL with that bias keeps what the DS keeps: nothing of it lies over a hole or past an edge,
// where it would have to be dropped. GX_EQUAL does not do: two depth planes that are the same on paper
// round differently on some rows and columns, which left 1-pixel gaps.
// What of the layer no base covers yet is a list of convex pieces in clip space (x, y, z, w). A base triangle cuts
// its part out of each: in (x, y, w) an edge is a plane through the eye, so nothing is divided and a
// base may reach behind the eye. A layer that is only partly on such a base (kDeqPart) is drawn as the
// parts cut out: at a crease of the ground Phantom Hourglass sends a shadow twice, once in the plane of
// each side, and each quad stands off the ground on the other side.
struct GxDs3dDeqPiece { float v[10][4]; int n; };
// A cave of Phantom Hourglass has 89 layers, most of them slivers: with room for 8 the others lost pixel rows. The large
// tables (about 215 KB, MEM2) are made by the first frame with more than 8 and stay until the game ends.
static const int kDeqPieces = 12, kDeqLayersMin = 8, kDeqPartsMin = 48, kDeqLayersMax = 64, kDeqPartsMax = 512;
struct GxDs3dDeqLayer {
	GxDs3dDeqPiece piece[kDeqPieces];   // not covered yet
	int pieces, e;                      // e: s_deq entry
	float devMax, box[4], d[2];         // box: x / w, y / w (min, max); d: gxDs3dDeqDepth (min, max)
	bool parts;                         // may be drawn in parts
};
static int s_deqParts = 0;
struct GxDs3dDeqPart { GxDs3dDeqPiece g; int e; };
static GxDs3dDeqLayer s_deqLayer0[kDeqLayersMin], *s_deqLayer = s_deqLayer0;
static GxDs3dDeqPart s_deqPart0[kDeqPartsMin], *s_deqPart = s_deqPart0;
static int s_deqLayers = kDeqLayersMin, s_deqPartCap = kDeqPartsMin;
static bool s_deqGrown;   // tried in this game
static void gxDs3dDeqGrow()
{
	if (s_deqGrown) return;
	s_deqGrown = true;
	GxDs3dDeqLayer *const l = (GxDs3dDeqLayer *)malloc(kDeqLayersMax * sizeof(GxDs3dDeqLayer));
	GxDs3dDeqPart *const p = (GxDs3dDeqPart *)malloc(kDeqPartsMax * sizeof(GxDs3dDeqPart));
	if (!l || !p) { free(l); free(p); return; }
	s_deqLayer = l; s_deqLayers = kDeqLayersMax;
	s_deqPart = p; s_deqPartCap = kDeqPartsMax;
}
static void gxDs3dDeqFree()
{
	if (s_deqLayer != s_deqLayer0) { free(s_deqLayer); free(s_deqPart); }
	s_deqLayer = s_deqLayer0; s_deqLayers = kDeqLayersMin;
	s_deqPart = s_deqPart0; s_deqPartCap = kDeqPartsMin;
	s_deqParts = 0;
	s_deqGrown = false;
}
static const int kDeqWork = 16384;   // base polygons looked at in a frame: room for every table of kDeqMax layers (four looks)
static float s_deqDevW, s_deqDevZ;   // depth difference = devW |1 - w ratio| / w (W-buffer) or devZ |dz| / w

// A point's depth as the margin counts it: linear on the screen, and gxDs3dDeqCut's dev(v) / w is the base's minus the layer's.
static inline float gxDs3dDeqDepth(const float *v, float invW) { return (s_deqDevW + s_deqDevZ * v[2]) * invW; }

static void gxDs3dDeqCut(GxDs3dDeqLayer &L, const float (*tri)[4], const POLY &base)
{
	const float *const a = tri[0], *const b = tri[1], *const c = tri[2];
	float e[3][3];   // the edges' planes: b c, c a, a b
	for (int k = 0; k < 3; ++k) {
		const float *const p = tri[(k + 1) % 3], *const q = tri[(k + 2) % 3];
		e[k][0] = p[1] * q[3] - p[3] * q[1];
		e[k][1] = p[3] * q[0] - p[0] * q[3];
		e[k][2] = p[0] * q[1] - p[1] * q[0];
	}
	const float det = a[0] * e[0][0] + a[1] * e[0][1] + a[3] * e[0][2];   // (> 0: front, as gxDs3dFacingVisible)
	const int cull = (base.polyAttr >> 6) & 3;
	if (det == 0.0f || !(cull & (det < 0.0f ? 1 : 2))) return;
	const float sg = det < 0.0f ? -1.0f : 1.0f, inv = 1.0f / det;
	// The depth difference to the base's plane at a point of the layer, times w: linear in the point, so the margin's
	// two ends cut a piece as an edge does. (Phantom Hourglass: Link's shadow floats at the margin, a corner past it.)
	const auto dev = [&](const float *v) {
		float k[3];
		for (int m = 0; m < 3; ++m) k[m] = (v[0] * e[m][0] + v[1] * e[m][1] + v[3] * e[m][2]) * inv;
		return s_deqDevW * (k[0] + k[1] + k[2] - 1.0f) + s_deqDevZ * (k[0] * a[2] + k[1] * b[2] + k[2] * c[2] - v[2]);
	};
	const int planes = gxOldDraws() & kGxOldDeqMargin ? 3 : 5;
	// Bit i: piece i was cut off by this very base and lies outside it. It is not looked at again: rounding can find a sliver of
	// it inside each time, and the loop then never ended (C.O.P. The Recruit froze in its first street).
	u32 outside = 0;
	static_assert(kDeqPieces < 32, "one bit each");
	for (int i = 0; i < L.pieces; ) {
		if ((outside >> i) & 1) { ++i; continue; }
		const int n0 = L.pieces;   // (pieces cut off below: dropped again if this base is none)
		GxDs3dDeqPiece in = L.piece[i];
		bool ok = true;
		for (int k = 0; k < planes && ok; ++k) {
			// 1/50 pixel or less past an edge is not past it
			const float tol = k < 3 ? (fabsf(e[k][0]) + fabsf(e[k][1])) * (0.02f / 128.0f) : 0.001f * L.devMax;
			float d[10];
			bool anyIn = false, anyOut = false;
			for (int j = 0; j < in.n; ++j) {
				const float *const v = in.v[j];
				if (k < 3) d[j] = sg * (v[0] * e[k][0] + v[1] * e[k][1] + v[3] * e[k][2]);
				else d[j] = L.devMax * v[3] + (k == 3 ? 1.0f : -1.0f) * dev(v);
				anyIn |= d[j] > tol * v[3];
				anyOut |= d[j] < -tol * v[3];
			}
			if (!anyIn) { ok = false; break; }
			if (!anyOut) continue;
			if (L.pieces == kDeqPieces || in.n > 8) { ok = false; break; }
			outside |= 1u << L.pieces;
			GxDs3dDeqPiece &out = L.piece[L.pieces++], keep;
			out.n = keep.n = 0;
			for (int j = 0; j < in.n; ++j) {
				const int j1 = j + 1 < in.n ? j + 1 : 0;
				if (d[j] >= 0.0f) memcpy(keep.v[keep.n++], in.v[j], sizeof(in.v[j]));
				if (d[j] <= 0.0f) memcpy(out.v[out.n++], in.v[j], sizeof(in.v[j]));
				if ((d[j] > 0.0f && d[j1] < 0.0f) || (d[j] < 0.0f && d[j1] > 0.0f)) {
					const float t = d[j] / (d[j] - d[j1]);
					for (int m = 0; m < 4; ++m)
						keep.v[keep.n][m] = out.v[out.n][m] = in.v[j][m] + t * (in.v[j1][m] - in.v[j][m]);
					++keep.n; ++out.n;
				}
			}
			in = keep;
		}
		if (planes == 3) for (int j = 0; j < in.n && ok; ++j) ok = fabsf(dev(in.v[j])) <= L.devMax * in.v[j][3];
		ok = ok && !(gxDs3dTexFormat(base) != 0 && gxDs3dTexHoles(base.texParam, base.texPalette));
		if (!ok) { L.pieces = n0; outside &= (1u << n0) - 1; ++i; continue; }
		if (L.parts) {
			if (s_deqParts < s_deqPartCap) { s_deqPart[s_deqParts].g = in; s_deqPart[s_deqParts++].e = L.e; }
			else L.parts = false;
		}
		L.piece[i] = L.piece[--L.pieces];   // covered
		outside = (outside | ((outside >> L.pieces) & 1) << i) & ((1u << L.pieces) - 1);
	}
}

// Outside the box (x / w, y / w) altogether? (A half space in clip space: true behind the eye as well.)
static inline bool gxDs3dDeqMiss(const float (*t)[4], int n, const float *b)
{
	int l = 0, r = 0, d = 0, u = 0;
	for (int j = 0; j < n; ++j) {
		const float w = t[j][3];
		l += t[j][0] < b[0] * w; r += t[j][0] > b[1] * w;
		d += t[j][1] < b[2] * w; u += t[j][1] > b[3] * w;
	}
	return l == n || r == n || d == n || u == n;
}

// A polygon's vertices as an affine frame for the parts cut out of it: its texture coordinates are linear in
// them, its colour is one. False: not so, it can't be drawn in parts.
static bool gxDs3dDeqFrame(const POLY &p, float (*e)[3])
{
	const VERT *v[4];
	for (int j = 0; j < p.type; ++j) v[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
	for (int j = 1; j < p.type; ++j) if (memcmp(v[j]->color, v[0]->color, 3)) return false;
	for (int k = 0; k < 3; ++k) {
		const float *const a = v[(k + 1) % 3]->coord, *const b = v[(k + 2) % 3]->coord;
		e[k][0] = a[1] * b[3] - a[3] * b[1];
		e[k][1] = a[3] * b[0] - a[0] * b[3];
		e[k][2] = a[0] * b[1] - a[1] * b[0];
	}
	const float *const a = v[0]->coord, det = a[0] * e[0][0] + a[1] * e[0][1] + a[3] * e[0][2];
	if (det == 0.0f || gxDs3dPolyMode(p) >= 2) return false;   // (toon: its colour is a texture coordinate)
	for (int k = 0; k < 3; ++k) for (int m = 0; m < 3; ++m) e[k][m] /= det;
	if (p.type == 4) {
		const float *const d = v[3]->coord;
		for (int m = 0; m < 2; ++m) {
			float t = 0;
			for (int k = 0; k < 3; ++k) t += (d[0] * e[k][0] + d[1] * e[k][1] + d[3] * e[k][2]) * v[k]->texcoord[m];
			if (fabsf(t - v[3]->texcoord[m]) > 0.25f) return false;
		}
	}
	return true;
}

// Which layers a base's box can touch: bit k = layer k, by cells of 1/32 along x / w and y / w. min[c]: layers that begin at or
// before cell c, max[c]: that end at or after it. (C.O.P. The Recruit: 69 layers under ~900 bases, 15 ms a frame one by one in Dolphin.)
static const int kDeqCells = 64;
struct GxDs3dDeqAxis { u64 min[kDeqCells], max[kDeqCells]; };
static inline int gxDs3dDeqCell(float x) { x = (x + 1.0f) * (kDeqCells / 2); return x <= 0.0f ? 0 : x >= kDeqCells - 1 ? kDeqCells - 1 : (int)x; }
static void gxDs3dDeqAxisMake(GxDs3dDeqAxis &a, const GxDs3dDeqLayer *l, int nl, int lo)   // lo: 0 = x, 2 = y
{
	memset(&a, 0, sizeof(a));
	for (int k = 0; k < nl; ++k) {
		a.min[gxDs3dDeqCell(l[k].box[lo])] |= 1ull << k;
		a.max[gxDs3dDeqCell(l[k].box[lo + 1])] |= 1ull << k;
	}
	for (int c = 1; c < kDeqCells; ++c) { a.min[c] |= a.min[c - 1]; a.max[kDeqCells - 1 - c] |= a.max[kDeqCells - c]; }
}
static u64 gxDs3dDeqNear(const GxDs3dDeqAxis &ax, const GxDs3dDeqAxis &ay, const float (*t)[4], int n, float *d)   // d: its depth (min, max)
{
	d[0] = 1e30f; d[1] = -1e30f;
	float x0 = 2.0f, x1 = -2.0f, y0 = 2.0f, y1 = -2.0f;
	for (int j = 0; j < n; ++j) {
		if (!(t[j][3] > 1e-6f)) { d[0] = -1e30f; d[1] = 1e30f; return ~0ull; }   // behind the eye: it has no box
		const float i = 1.0f / t[j][3], x = t[j][0] * i, y = t[j][1] * i;
		x0 = x < x0 ? x : x0; x1 = x > x1 ? x : x1;
		y0 = y < y0 ? y : y0; y1 = y > y1 ? y : y1;
		const float z = gxDs3dDeqDepth(t[j], i);
		d[0] = z < d[0] ? z : d[0]; d[1] = z > d[1] ? z : d[1];
	}
	const float e = 1e-4f;   // (rounding: gxDs3dDeqMiss does not divide)
	return ax.min[gxDs3dDeqCell(x1 + e)] & ax.max[gxDs3dDeqCell(x0 - e)] & ay.min[gxDs3dDeqCell(y1 + e)] & ay.max[gxDs3dDeqCell(y0 - e)];
}

// kDeqCover / kDeqPart for the layers without a base of their own triangles: one look at every polygon
// for each table full of them, from layer `from` on. Returns where the next table starts (s_deqN: done).
static int gxDs3dDeqCover(const GeLaneRun *lr, int nlr, const GeLaneVtx *lv, const u8 *vis, int from, int &work)
{
	const bool wbuf = gfx3d.wbuffer != 0;
	s_deqDevW = wbuf ? s_wC * s_wK : 0.0f;
	s_deqDevZ = wbuf ? 0.0f : 0.5f;
	int nl = 0, open = 0;
	float all[4] = { 1e30f, -1e30f, 1e30f, -1e30f };
	int e = from;
	for (; e < s_deqN; ++e) {
		if (s_deq[e].how) continue;
		if (nl == s_deqLayers) {
			if (s_deqGrown) break;
			nl = open = 0;   // (no pointer into the small table stays)
			gxDs3dDeqGrow();
			e = from - 1;
			continue;
		}
		POLY &p = *s_deq[e].p;
		GxDs3dDeqLayer &L = s_deqLayer[nl];
		const VERT *cv[MAX_CLIPPED_VERTS];
		bool clipped;
		const int nv = gxDs3dPolyVerts(p, cv, clipped);
		if (nv < 3 || nv > 8) continue;
		L.box[0] = L.box[2] = L.d[0] = 1e30f; L.box[1] = L.box[3] = L.d[1] = -1e30f;
		bool ok = true;
		for (int j = 0; j < nv && ok; ++j) {
			const float *const v = cv[j]->coord;
			ok = v[3] > 0.0f;
			if (!ok) break;
			memcpy(L.piece[0].v[j], v, sizeof(cv[j]->coord));
			const float x = v[0] / v[3], y = v[1] / v[3];
			L.box[0] = fminf(L.box[0], x); L.box[1] = fmaxf(L.box[1], x);
			L.box[2] = fminf(L.box[2], y); L.box[3] = fmaxf(L.box[3], y);
			const float z = gxDs3dDeqDepth(v, 1.0f / v[3]);
			L.d[0] = fminf(L.d[0], z); L.d[1] = fmaxf(L.d[1], z);
		}
		if (!ok) continue;
		for (int k = 0; k < 4; k += 2) { all[k] = fminf(all[k], L.box[k]); all[k + 1] = fmaxf(all[k + 1], L.box[k + 1]); }
		float fr[3][3];
		L.piece[0].n = nv; L.pieces = 1; L.e = e;
		L.parts = gxDs3dDeqFrame(p, fr);
		L.devMax = 0.95f * gxDs3dDeqCoverBias(p, wbuf);
		++nl; ++open;
	}
	if (!nl) return s_deqN;
	static GxDs3dDeqAxis ax, ay;
	gxDs3dDeqAxisMake(ax, s_deqLayer, nl, 0);
	gxDs3dDeqAxisMake(ay, s_deqLayer, nl, 2);
	static_assert(kDeqLayersMax <= 64, "one bit each");
	u64 live = nl == 64 ? ~0ull : (1ull << nl) - 1;   // layers still to be covered
	float t[4][4], m[4][4];
	const POLYMTX *const mtx = gfx3d.polylist->mtx;
	static int s_first = 0;   // the run that had the last base last time: most likely again
	int slot = -1;
	const auto cut = [&](int n, const POLY &b, u32 viewport) {
		if (gxDs3dDeqMiss(t, n, all)) return;
		float d[2];
		for (u64 near = live & gxDs3dDeqNear(ax, ay, t, n, d); near; near &= near - 1) {
			const int k = __builtin_ctzll(near);
			GxDs3dDeqLayer &L = s_deqLayer[k];
			const float far = 1.01f * L.devMax + 1e-6f;   // the margin is nowhere met: most of what is behind or in front of it
			if (d[0] > L.d[1] + far || d[1] < L.d[0] - far) continue;
			if (s_deq[L.e].p->viewport != viewport || gxDs3dDeqMiss(t, n, L.box)) continue;
			gxDs3dDeqCut(L, t, b);
			if (n == 4 && L.pieces) {   // 0 2 3
				float q[3][4];
				memcpy(q[0], t[0], sizeof(q[0])); memcpy(q[1], t[2], 2 * sizeof(q[0]));
				gxDs3dDeqCut(L, q, b);
			}
			if (!L.pieces) {
				--open; live &= ~(1ull << k);
				for (int i = 0; i < s_deqParts; )   // (drawn whole: its parts make room)
					if (s_deqPart[i].e == L.e) s_deqPart[i] = s_deqPart[--s_deqParts]; else ++i;
			}
		}
	};
	for (int k = 0; k < nlr && open; ++k) {
		const int run = (s_first + k) % nlr;
		const GeLaneRun &r = lr[run];
		if (!((r.polyAttr >> 6) & 3)) continue;
		if ((work -= r.npolys) < 0) break;
		POLY b;
		b.polyAttr = r.polyAttr; b.texParam = r.texParam; b.texPalette = r.texPalette;
		for (int i = 0; i < r.npolys && open; ++i) {
			int vi[4];
			const int n = gxDs3dLanePolyVerts(r.fmt, i, vi);
			for (int j = 0; j < n; ++j) {
				const GeLaneVtx &v = lv[r.v0 + vi[j]];
				if (v.slot != slot) {
					slot = v.slot;
					const float *const P = mtx[slot].proj, *const M = mtx[slot].mv;
					for (int row = 0; row < 4; ++row)
						for (int col = 0; col < 4; ++col)
							m[row][col] = (gxDs3dM(P, row, 0) * gxDs3dM(M, 0, col) + gxDs3dM(P, row, 1) * gxDs3dM(M, 1, col) +
							               gxDs3dM(P, row, 2) * gxDs3dM(M, 2, col) + gxDs3dM(P, row, 3) * gxDs3dM(M, 3, col)) *
							              (col < 3 ? 1.0f / 4096.0f : 1.0f);
				}
				const float x = (s16)v.x, y = (s16)v.y, z = (s16)v.z;
				for (int row = 0; row < 4; ++row) t[j][row] = m[row][0] * x + m[row][1] * y + m[row][2] * z + m[row][3];
			}
			cut(n, b, 0xBFFF0000u);
		}
		if (!open) s_first = run;
	}
	for (int n = 0; n < gfx3d.polylist->count && open && work > 0; ++n) {
		const int i = gfx3d.indexlist[n];
		POLY &q = gfx3d.polylist->list[i];
		if (q.isTranslucent()) break;
		if (q.polyAttr & (1 << 14)) {   // no base; a layer: the ones behind it are drawn after it
			for (int k = 0; k < nl; ++k)
				if (s_deq[s_deqLayer[k].e].p == &q && s_deqLayer[k].pieces) { live &= ~(1ull << k); --open; }
			continue;
		}
		if ((vis && (vis[i] & kVisCull)) || (q.polyAttr & (31 << 16)) != (31 << 16) || gxDs3dPolyMode(q) == 3) continue;
		--work;
		for (int j = 0; j < q.type; ++j) memcpy(t[j], gfx3d.vertlist->list[q.vertIndexes[j]].coord, sizeof(t[j]));
		cut(q.type, q, q.viewport);
	}
	for (int k = 0; k < nl; ++k) {
		const GxDs3dDeqLayer &L = s_deqLayer[k];
		if (!L.pieces) { s_deq[L.e].how = kDeqCover; continue; }
		for (int i = 0; i < s_deqParts && L.parts; ++i)
			if (s_deqPart[i].e == L.e) { s_deq[L.e].how = kDeqPart; break; }
	}
	return e;
}

static void gxDs3dDeqMatch(const u8 *vis)
{
	s_deqN = 0;
	const GeLaneRun *lr;
	const GeLaneVtx *lv;
	const int nlr = gfx3d_laneRuns(gfx3d.polylist, &lr, &lv);
	if (gxOldDraws() & kGxOldDepthEqual) return;
	static s16 head[256], next[kDeqMax * 4];   // chains of 4 * entry + vertex, by vertex hash
	for (int n = 0; n < gfx3d.polylist->count; ++n) {
		POLY &p = gfx3d.polylist->list[n];
		if (!(p.polyAttr & (1 << 14)) || s_deqN == kDeqMax) continue;
		if (!s_deqN) memset(head, 0xFF, sizeof(head));
		const int e = s_deqN;
		s_deq[e].p = &p; s_deq[e].n = (u8)p.type; s_deq[e].how = kDeqNone;
		bool ok = true;
		for (int j = 0; j < p.type && ok; ++j) {
			const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
			ok = v.mtxEpoch == gfx3d.vertlist->list[p.vertIndexes[0]].mtxEpoch;   // (gxDs3dMixedObj)
			for (int k = 0; k < 3; ++k) s_deq[e].v[j][k] = (s16)(s32)(v.objcoord[k] * 4096.0f);   // (4.12: exact)
		}
		for (int j = 0; j < p.type && ok; ++j) {
			const u32 h = gxDs3dDeqHash((u16)s_deq[e].v[j][0], (u16)s_deq[e].v[j][1], (u16)s_deq[e].v[j][2]);
			next[4 * e + j] = head[h]; head[h] = (s16)(4 * e + j);
		}
		++s_deqN;
	}
	if (!s_deqN) return;
	const POLYMTX *const mtx = gfx3d.polylist->mtx;
	for (int k = 0; k < nlr; ++k) {
		const GeLaneRun &r = lr[k];
		const GeLaneVtx *const v = lv + r.v0;
		for (int i = 0; i < r.npolys; ++i) {
			int vi[4];
			const int nv = gxDs3dLanePolyVerts(r.fmt, i, vi);
			const GeLaneVtx &a = v[vi[0]];
			for (int q = head[gxDs3dDeqHash(a.x, a.y, a.z)]; q >= 0; q = next[q]) {
				const int e = q >> 2;
				if (s_deq[e].how || s_deq[e].n != nv) continue;
				const POLY &p = *s_deq[e].p;
				if (((p.polyAttr & ~r.polyAttr) >> 6 & 3) || p.viewport != 0xBFFF0000u) continue;
				bool same = true;
				for (int j = 0; j < nv && same; ++j) {
					const GeLaneVtx &b = v[vi[j]];
					same = false;
					for (int m = 0; m < nv && !same; ++m)
						same = (s16)b.x == s_deq[e].v[m][0] && (s16)b.y == s_deq[e].v[m][1] && (s16)b.z == s_deq[e].v[m][2];
					same = same && gxDs3dMtxEq(mtx[b.slot].mv, p.mvMatrix) && gxDs3dMtxEq(mtx[b.slot].proj, p.projMatrix);
				}
				if (!same) continue;
				POLY t;
				t.texParam = r.texParam;
				s_deq[e].how = gxDs3dLaneLate(r.texParam) || (gxDs3dTexFormat(t) != 0 && gxDs3dTexHoles(r.texParam, r.texPalette)) ? kDeqPath : kDeqBias;
			}
		}
	}
	// (Phantom Hourglass's temple: a hundred layers of wall shading, Link's shadow behind them all.)
	s_deqParts = 0;
	for (int from = 0, work = kDeqWork; from < s_deqN && work > 0; ) from = gxDs3dDeqCover(lr, nlr, lv, vis, from, work);
}

static int gxDs3dDeqHow(const POLY &p, int &entry)
{
	for (int e = 0; e < s_deqN; ++e) if (s_deq[e].p == &p) { entry = e; return s_deq[e].how; }
	return kDeqNone;
}

// A kDeqPart polygon's parts, as gxDs3dFastPoly sends a clipped polygon.
static void gxDs3dDeqDrawParts(const POLY &p, int entry, bool ortho, bool textured, u8 va)
{
	float e[3][3];
	if (!gxDs3dDeqFrame(p, e)) return;   // (it passed before)
	const VERT *v[3];
	for (int k = 0; k < 3; ++k) v[k] = &gfx3d.vertlist->list[p.vertIndexes[k]];
	for (int i = 0; i < s_deqParts; ++i) {
		if (s_deqPart[i].e != entry) continue;
		const GxDs3dDeqPiece &g = s_deqPart[i].g;
		GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT0, g.n);
		for (int j = 0; j < g.n; ++j) {
			const float *const q = g.v[j], w = q[3];
			if (ortho) GX_Position3f32(q[0] / w, q[1] / w, q[2] / w);
			else       GX_Position3f32(q[0], q[1], -w);
			gxDs3dSendColor(*v[0], va);
			if (!textured) continue;
			float t[2] = { 0, 0 };
			for (int k = 0; k < 3; ++k) {
				const float f = q[0] * e[k][0] + q[1] * e[k][1] + w * e[k][2];
				t[0] += f * v[k]->texcoord[0]; t[1] += f * v[k]->texcoord[1];
			}
			GX_TexCoord2f32(t[0], t[1]);
		}
		GX_End();
	}
}

// Depth-equal polygons (POLYGON_ATTR bit 14, GxFast only; Task gxfast-depthequal). The CPU
// passes a fragment iff its quantized depth equals the buffer's (15-bit z, or floor(4096*w)
// in W mode). GxFast draws them with GX_EQUAL on GX's 24-bit depth, without a depth write
// (the CPU's would store the value already there). Measured in Dolphin (a3_c58/c59): a decal
// re-drawn with its base's exact vertices and transform gets bit-identical GX depth, so it
// passes everywhere, as on the CPU; a decal tessellated differently from its base, or off its plane,
// fails almost everywhere on both (the CPU's vertices are 4.12 fixed point, so a different
// tessellation of the same plane lands in another depth bucket on most pixels); the CPU's
// scattered passing pixels there are not reproduced (bounded by the decal's own area).
// A one-sided window (LEQUAL with the depth pulled nearer) was measured too and is worse:
// it also draws such decals in full, plus any part in front of or overhanging the base.
// Phantom Hourglass draws 1-4 A5I3 depth-equal quads per frame in its ship scenes; on the
// CPU none of their fragments passes (all lie behind the buffer). (That CPU test was exact; it has
// the DS's margin now, and so have the polygons with a kDeqBias / kDeqCover base.)
// tag: 0 plain draw; > 0 test this tag (the run's real draw); < 0 write tag -tag (pass 2).
//
// Polygons behind p in the caller's walk (GxDs3dFastCtx::bFrom ..) that p's whole GX state is right for:
// same attributes, texture, viewport and matrices, unclipped and with the gate's or the plan's
// verdict known. They go into p's primitive, in their order; ones that draw nothing are passed over.
// Returns how many to draw (out[], at most cap) and sets c.bTook to the positions done with. Only for a
// polygon drawn in one pass from its own vertices.
static int gxDs3dBatch(GxDs3dFastCtx &c, const POLY &p, bool trans, bool shade, const POLY **out, int cap)
{
	if (!c.vis || (s_shRec && !c.shIdPass)) return 0;   // (s_shRec: every polygon records its box)
	const POLY *const list = gfx3d.polylist->list;
	int cnt = 0, n = c.bFrom;
	for (; n != c.bTo && cnt < cap; n += c.bStep) {
		const int i = gfx3d.indexlist[n];
		const POLY &q = list[i];
		if (q.polyAttr != p.polyAttr || q.mvMatrix != p.mvMatrix || q.projMatrix != p.projMatrix || q.texParam != p.texParam ||
		    q.texPalette != p.texPalette || q.type != p.type || q.viewport != p.viewport) break;
		if (c.shIdPass) {
			const int st = s_shRec ? s_shBoxState[i] : kShBoxUnknown;
			if (st == kShBoxNone) continue;
			if (st != kShBoxNear) break;
		}
#ifndef DSA_GXGEOM_NOPLANCACHE
		const int slot = trans ? s_planSlot[i] : 0;
#else
		const int slot = 0;
#endif
		if (trans && s_tagRun[i]) break;
		if (slot) {
			const u8 state = s_planPoly[slot - 1].state;
			if (state == kPlanCulled) continue;
			if (state == kPlanPooled) break;
		} else {
			if (c.vis[i] & kVisCull) continue;
			if (!(c.vis[i] & kVisDraw)) break;
		}
		const VERT *const v = gfx3d.vertlist->list;
		const u8 ep = v[q.vertIndexes[0]].mtxEpoch;
		if (v[q.vertIndexes[1]].mtxEpoch != ep || v[q.vertIndexes[2]].mtxEpoch != ep || (q.type == 4 && v[q.vertIndexes[3]].mtxEpoch != ep)) break;   // (gxDs3dMixedObj)
		if (!c.shCount && !c.shIdPass && !(gxOldDraws() & kGxOldShade)) {
			const VERT *cv[4];
			for (int j = 0; j < q.type; ++j) cv[j] = &v[q.vertIndexes[j]];
			if (gxDs3dShadeBent(cv, q.type, false) != shade) break;
		}
		out[cnt++] = &q;
	}
	c.bTook = (n - c.bFrom) * c.bStep;
	return cnt;
}

// gxDs3dFlipBias of a stored quad (its own corners: the clipper keeps their texcoord gradient).
static void gxDs3dPolyFlipBias(const GxDs3dFastCtx &c, const POLY &p, float &bs, float &bt)
{
	float q[4][4];
	for (int j = 0; j < 4; ++j) {
		const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
		if (v.coord[3] <= 0.0f) { bs = bt = 0; return; }
		q[j][0] = v.coord[0] / v.coord[3] * 0.5f * c.vp.width;
		q[j][1] = v.coord[1] / v.coord[3] * -0.5f * c.vp.height;
		q[j][2] = v.texcoord[0]; q[j][3] = v.texcoord[1];
	}
	gxDs3dFlipBias(q, bs, bt);
}

static void gxDs3dFastPoly(GxDs3dFastCtx &c, POLY &p, int tag)
{
	GXDS3D_PS(kPsCalls);
	if (gxDs3dPolyInvisible(p) && !c.shCount) { GXDS3D_PS(kPsInvis); return; }   // counted all the same (the stencil comes before shading)
	// Depth-equal (see above; a shadow polygon too, Task shadow-cases: its prepass count is
	// GX_EQUAL as well). The opaque-ID pass and the fog redraw already draw everything
	// GX_EQUAL without a depth write.
	const bool deq = (p.polyAttr & (1 << 14)) && !c.shIdPass && !c.zEqBase;
	const bool toonLut = c.toonLut && gxDs3dPolyMode(p) == 2;
	const bool decal = gxDs3dDecalTex(p);
	const bool trans = p.isTranslucent() && !c.shCount;
	const VERT *cv[MAX_CLIPPED_VERTS];
	bool clipped;
	int nv;
	GXDS3D_TP_BEGIN(tpv);
#ifdef DSA_GXGEOM_NOPLANCACHE
	const int slot = 0;
#else
	const int slot = trans ? s_planSlot[&p - gfx3d.polylist->list] : 0;   // the plan's result (gxDs3dPlanStore)
#endif
	const int vis = c.vis ? (c.vis[&p - gfx3d.polylist->list] & (kVisCull | kVisDraw)) : 0;   // the gate's verdict
	if (slot) {
		const GxDs3dPlanPoly &e = s_planPoly[slot - 1];
		GXDS3D_PS(kPsSlot);
		if (e.state == kPlanCulled) { GXDS3D_PS(kPsCull); return; }
		clipped = e.state == kPlanPooled;
		nv = clipped ? e.n : p.type;
		for (int j = 0; j < nv; ++j)
			cv[j] = clipped ? &s_planVerts[e.vert + j] : &gfx3d.vertlist->list[p.vertIndexes[j]];
	} else if (vis == kVisCull) {
#ifdef DSA_GXGEOM_VISCHECK
		{
			const VERT *cv2[MAX_CLIPPED_VERTS];
			bool cl2;
			const int nv2 = gxDs3dPolyVerts(p, cv2, cl2);
			bool bad = false;
			if (cl2) for (int j = 0; j < nv2; ++j) bad |= cv2[j]->coord[3] <= 0.0f;
			GxDs3dTransShape sh2;
			++s_chkVis;
			if (!bad && gxDs3dTransShapeBuild(p, cv2, nv2, sh2)) ++s_chkVisBad;
		}
#endif
		// what the facing / clip-away return below does, without the vertex loads
		if (s_shRec && !c.shIdPass) s_shBoxState[&p - gfx3d.polylist->list] = kShBoxNone;
		GXDS3D_PS(kPsCull);
		return;
	} else if (vis == kVisDraw) {
#ifdef DSA_GXGEOM_VISCHECK
		{
			const VERT *cv2[MAX_CLIPPED_VERTS];
			bool cl2;
			const int nv2 = gxDs3dPolyVerts(p, cv2, cl2);
			GxDs3dTransShape sh2;
			++s_chkVis;
			if (cl2 || !gxDs3dTransShapeBuild(p, cv2, nv2, sh2)) ++s_chkVisBad;
		}
#endif
		nv = p.type;
		clipped = false;
		for (int j = 0; j < nv; ++j) cv[j] = &gfx3d.vertlist->list[p.vertIndexes[j]];
	} else {
		nv = gxDs3dPolyVerts(p, cv, clipped);
	}
	GXDS3D_TP_END(kTpDVerts, tpv);
	if (clipped) GXDS3D_PS(kPsAnyOut);
	if (nv < 3) GXDS3D_PS(kPsClipAway);
#ifdef DSA_GXGEOM_TAGPROF
	++s_tpDPolys; s_tpDClip += clipped;
	if (clipped && nv < 3) ++s_tpDGone;
#endif
	if (clipped) {   // degenerate (through the eye), see gxDs3dFrameGate
		bool bad = false;
		for (int j = 0; j < nv; ++j) bad |= cv[j]->coord[3] <= 0.0f;
		if (bad) { GXDS3D_PS(kPsCull); return; }
	}
	// Back/front-face culling (POLYGON_ATTR bits 6-7) on the CPU's own (clipped) screen
	// outline; false also when clipped away. Already known for a polygon the plan cached.
	if (!slot) {
		GXDS3D_TP_BEGIN(tps);
#ifndef DSA_GXGEOM_MUTATE_SHBOX
		if (s_shRec && !c.shIdPass) {
			// Task rec-prep-opt: the ID pass needs only whether this polygon can reach s_shBox, and
			// any test that never drops one that can is exact there (see gxDs3dShadowPolyMayHit):
			// that test now, on the vertices this draw just loaded, instead of the exact outline
			// box (gxDs3dTransShapeBuild's four divides per vertex) for the pass to test later.
			const bool shOk = vis == kVisDraw || gxDs3dFacingVisible(p, cv, nv);
			GXDS3D_TP_END(kTpDShape, tps);
			s_shBoxState[&p - gfx3d.polylist->list] = shOk && gxDs3dShadowPolyMayHit(p) ? kShBoxNear : kShBoxNone;
			if (!shOk) { GXDS3D_PS(kPsCull); return; }
		} else if (vis != kVisDraw) {
#else
		if (s_shRec && !c.shIdPass) {
			GxDs3dTransShape shape;
			const bool shOk = gxDs3dTransShapeBuild(p, cv, nv, shape);
			GXDS3D_TP_END(kTpDShape, tps);
			const int i = (int)(&p - gfx3d.polylist->list);
			s_shBoxState[i] = shOk ? kShBoxDraws : kShBoxNone;
			if (shOk) { s_shPolyBox[i][0] = shape.x0; s_shPolyBox[i][1] = shape.y0; s_shPolyBox[i][2] = shape.x1; s_shPolyBox[i][3] = shape.y1; }
			if (!shOk) { GXDS3D_PS(kPsCull); return; }
		} else if (vis != kVisDraw) {
#endif
			// Only the verdict is used (the outline matters for the shadow boxes alone).
			const bool shOk = gxDs3dFacingVisible(p, cv, nv);
			GXDS3D_TP_END(kTpDShape, tps);
			if (!shOk) { GXDS3D_PS(kPsCull); return; }
		}
	}
	gxDs3dToonBegin(p, toonLut);   // (after the culling: it loads vertex 0)
	GXDS3D_TP_BEGIN(tpsu);
	const bool tagWrite = tag < 0, oldShade = (gxOldDraws() & kGxOldShade) != 0;
	const bool shade = !tagWrite && !toonLut && !s_toon.on && !c.shCount && !c.shIdPass && !oldShade && gxDs3dShadeBent(cv, nv, clipped);
	u8 va = 255;
	bool zw = true, twoPass = false;
	int solid = 0;
	if (trans) {
		if (!gxDs3dTransDraws(p)) { GXDS3D_PS(kPsCull); return; }
		GXDS3D_PS(kPsTrans);
		const bool texTrans = gxDs3dTexFmtTrans(gxDs3dTexFormat(p));
		if (!texTrans || decal) va = gxDs3dGxAlpha(gxDs3dPolyAlpha(p));   // (decal: a == 31 only at alpha 31, two-pass as below)
		zw = (p.polyAttr >> 11) & 1;
#ifdef DSA_GXGEOM_MUTATE_TRANSZW
		zw = true;   // mutation: translucent polygons always write depth, must fail a3_c34
#endif
		// (a bit-11 one too in a tagged run: its a == 31 fragments must not test or write the tag)
		twoPass = !c.prefill && !c.fogMask && (!zw || (tag && !c.shIdPass)) && texTrans && gxDs3dPolyAlpha(p) == 31;
		if (twoPass && !tag && !c.shIdPass && s_transMode != kTransDstAlpha && (solid = gxDs3dSolid(p)) != 0) { twoPass = false; zw = true; }   // (pass 0 is all of it)
		if (!c.blendOn) {
			// Task trans-blendclear: blending off, a fragment replaces colour and alpha
			GX_SetBlendMode(s_transMode == kTransBlendOff ? GX_BM_NONE : GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
			c.blendOn = true;
		}
	}

	bool vpNew = false;
	if (!c.haveLast || p.viewport != c.lastVp) {
		GXDS3D_PS(kPsVp);
		c.vp.decode(p.viewport);
		c.tagMtx = -1;
#ifdef DSA_GXGEOM_MUTATE_VPOFFSET
		GX_SetViewport((f32)c.vp.x + kGxDs3dSampleOffset,
		               (f32)(kScreenH - c.vp.y - c.vp.height) + kGxDs3dSampleOffset,
		               (f32)c.vp.width, (f32)c.vp.height, 0, 1);
#else
		GX_SetViewport((f32)(c.vp.x * s_sx), (f32)((kScreenH - c.vp.y - c.vp.height) * s_sy), (f32)(c.vp.width * s_sx), (f32)(c.vp.height * s_sy), 0, 1);
		vpNew = true;   // the projection carries the sample offset in this viewport's NDC units
#endif
		c.lastVp = p.viewport;
	}
	GXDS3D_PS(kPsMtxCmp);
	// Task 3d-percost: the same POLYMTX entry (most consecutive polygons) holds the same values,
	// so the two 16-float compares run only when the pointers differ. -DDSA_GXGEOM_NOMTXPTR: off.
#ifndef DSA_GXGEOM_NOMTXPTR
	const bool samePtr = c.haveLast && !vpNew && p.mvMatrix == c.lastMvP && p.projMatrix == c.lastProjP;
#else
	const bool samePtr = false;
#endif
	if (!samePtr && (!c.haveLast || vpNew || !gxDs3dMtxEq(c.lastMv, p.mvMatrix) || !gxDs3dMtxEq(c.lastProj, p.projMatrix))) {
		GxDs3dFastXform x;
		GXDS3D_PS(kPsMtx);
		// not foldable: this polygon's own projection from its vertices, rebuilt for every such
		// polygon (haveLast stays false), drawn from clip space (Task gate-remaining)
		c.vtxXf = !gxDs3dFastXformBuild(p, x, c.wbuf, s_wK);
		if (c.vtxXf) gxDs3dFastXformVerts(p, x, c.wbuf, s_wK);
		else GX_LoadPosMtxImm(x.pos, GX_PNMTX0);
#ifndef DSA_GXGEOM_MUTATE_VPOFFSET
		{
			// Screen +7/16 (EFB) px right and down (GX y down, NDC y up), as
			// clip-space x += dx*w, y -= dy*w (perspective w = -z_in, orthographic w = 1).
			const float dx = 2.0f * kGxDs3dFastSampleOffset / (float)(c.vp.width * s_sx);
			const float dy = 2.0f * kGxDs3dFastSampleOffset / (float)(c.vp.height * s_sy);
			if (x.projType == GX_ORTHOGRAPHIC) { x.proj[0][3] += dx; x.proj[1][3] -= dy; }
			else                               { x.proj[0][2] -= dx; x.proj[1][2] += dy; }
		}
#endif
#ifndef DSA_GXGEOM_MUTATE_STATEDEDUP
		{
			// Task rec-prep-opt: what GX_LoadProjectionMtx sends (six entries + the type), loaded
			// only if it differs from the last one this function loaded, which GX still holds
			// while haveLast is set (everything else that changes the projection clears it). Most
			// rebuilds change only the modelview. -DDSA_GXGEOM_MUTATE_STATEDEDUP: always loaded.
			const int o = x.projType == GX_ORTHOGRAPHIC ? 3 : 2;
			const float pv[6] = { x.proj[0][0], x.proj[0][o], x.proj[1][1], x.proj[1][o], x.proj[2][2], x.proj[2][3] };
			u32 pk[7];
			memcpy(pk, pv, sizeof(pv));
			pk[6] = x.projType;
			bool same = c.haveLast;
			for (int k = 0; k < 7 && same; ++k) same = pk[k] == c.projKey[k];
			if (!same) {
				GX_LoadProjectionMtx(x.proj, x.projType);
				memcpy(c.projKey, pk, sizeof(pk));
			}
		}
#else
		GX_LoadProjectionMtx(x.proj, x.projType);
#endif
		c.ortho = x.projType == GX_ORTHOGRAPHIC;
		memcpy(c.pos, x.pos, sizeof(c.pos));
		c.tagMtx = -1;

		memcpy(c.lastMv, p.mvMatrix, sizeof(c.lastMv));
		memcpy(c.lastProj, p.projMatrix, sizeof(c.lastProj));
		c.haveLast = !c.vtxXf;
		c.curMtx = -1;
	}
	c.lastMvP = p.mvMatrix; c.lastProjP = p.projMatrix;   // lastMv / lastProj hold their values now
	// Clipped polygons: clip-space positions under PNMTX1 = identity (see the clipped section);
	// so are unclipped ones under gxDs3dFastXformVerts (their colours: VERT::color, not fcolor).
	int deqEntry = -1, deqHow = deq ? gxDs3dDeqHow(p, deqEntry) : kDeqNone;
	if (deqHow < kDeqCover && c.vtxXf) deqHow = kDeqNone;
	if (deqHow == kDeqPath || deqHow == kDeqBias) clipped = false;   // as its lane base: GX clips
	if (deqHow == kDeqPart) clipped = true;   // its parts are clip-space polygons
	const bool deqBias = deqHow >= kDeqBias;
	float lnK, lnC, d0 = 0.0f, d1 = 1.0f;
	const bool lnPl = s_lnPlanes && (deqHow == kDeqPath || deqHow == kDeqBias) && gxDs3dLanePlanes(p.projMatrix, lnK, lnC, d0, d1);   // clipped and mapped as its base
	if (deqBias || lnPl) {
		// the projection just loaded (projKey), with the depth moved nearer; c.haveLast off: reloaded next time
		const bool o = c.ortho;
		float pv[6];
		memcpy(pv, c.projKey, sizeof(pv));
		Mtx44 m;
		memset(m, 0, sizeof(m));
		m[0][0] = pv[0]; m[0][o ? 3 : 2] = pv[1];
		m[1][1] = pv[2]; m[1][o ? 3 : 2] = pv[3];
		m[2][2] = pv[4]; m[2][3] = pv[5];
		float bias = !deqBias ? 0.0f : deqHow == kDeqBias ? gxDs3dDeqBias(p, c.wbuf, kDeqCapBias) : gxDs3dDeqCoverBias(p, c.wbuf);
		if (lnPl) {   // (a lane base: full-screen viewport)
			m[2][2] = 1.0f - lnC; m[2][3] = -lnC * lnK;
			bias /= d1 - d0;
			GX_SetViewport(0, 0, (f32)(kScreenW * s_sx), (f32)(kScreenH * s_sy), d0, d1);
		}
		if (o) { m[2][3] -= bias; m[3][3] = 1; }   // depth = z_clip + 1
		else   { m[2][2] += bias; m[3][2] = -1; }   // depth = z_clip / w + 1, z_clip = m22 (-w) + m23
		GX_LoadProjectionMtx(m, c.projKey[6]);
		c.haveLast = false;
	}
	const u8 deqZ = deqBias ? GX_LEQUAL : GX_EQUAL;
	const bool unclipXf = c.vtxXf && !clipped;
	clipped |= c.vtxXf;
	if (c.curMtx != (int)clipped) {
		GX_SetCurrentMtx(clipped ? GX_PNMTX1 : GX_PNMTX0);
		c.curMtx = clipped;
	}

	const bool textured = gxDs3dTexFormat(p) != 0;
	const bool rebound = c.first || textured != c.st.textured || toonLut != c.st.toonLut || decal != c.st.decal || shade != c.st.shade;
	gxDs3dBindPoly(p, false, c.st, c.first, toonLut, 0, false, shade);
	c.first = false;
	const int mode = c.shTest ? (tagWrite ? 4 : 3) : tag == 0 ? 0 : (tagWrite ? 1 : 2);
	// Toon LUT stage (see the toon section) after the colour-passing stages: plain draws and
	// tag tests; a tag write's colour is its tag, so none there.
	const bool toonHl = toonLut && textured && gfx3d.shading == GFX3D::HIGHLIGHT;
	const int toonKey = mode == 3 ? (shade ? kPostShade : kPostNone) : (mode != 0 && mode != 2) ? kPostNone :
	                    toonLut ? (!toonHl ? kPostToon : oldShade ? kPostHighlightOld : kPostHighlight) :
	                    decal ? (shade ? kPostDecalShade : kPostDecal) : shade ? kPostShade : kPostNone;
	const int toonStage = mode == 0 ? 1 : mode == 3 ? (c.shId ? 4 : 2) : (c.tagTwo ? 3 : 2) + (c.tagCarry ? 1 : 0);
	const int toonGens = mode == 3 ? 1 : (textured ? 1 : 0) + (mode == 2);
	const bool toonGrey = toonKey == kPostHighlightOld;
	const u32 shadeClr = (toonKey == kPostDecalShade ? 0u : 0xFFFFFF00u) | va;
	if (rebound || mode != c.tagMode || (mode && textured != c.tagTextured) || (c.toonKey && !toonKey)) {
		gxDs3dTagTev(mode, textured, mode >= 3 ? c.shId : c.tagTwo, mode == 2 && c.tagCarry);
		GXDS3D_PS(kPsTev);
		c.tagMode = mode;
		c.tagTextured = textured;
		c.toonKey = 0;
	}
	if (toonKey && toonKey != c.toonKey) {
		GXDS3D_PS(kPsToonTev);
		gxDs3dPostTev(toonStage, toonGens, toonKey);
		c.kOk &= ~4;
		c.toonKey = toonKey;
	}
	if (mode >= 3) {
		gxDs3dKColor(c, 2, 0, 0, 0, 0);
		{ const int id = gxDs3dPolyId(p); gxDs3dKColor(c, 3, 0, 0, 0, (u8)(c.shIdA ? (gxDs3dIdTest(id) << 2) | (gxDs3dIdTest(id) >> 4) : id + 1)); }
		if (mode == 4) gxDs3dKColor(c, 0, (u8)(-tag & 255), 0, (u8)(-tag >> 8), 0);
		gxDs3dTagTexMtx(c, clipped);
	} else if (mode) {
		const int t = tagWrite ? -tag : tag;
		gxDs3dKColor(c, 0, (u8)(t & 255), 0, (u8)(t >> 8), (u8)(t & 255));
		gxDs3dKColor(c, 1, 0, 0, 0, (u8)(t >> 8));
		if (mode == 2) {
			if (c.tagCarry) gxDs3dKColor(c, 3, 0, 0, 0, (u8)(255 - c.tagSeg));
			gxDs3dTagTexMtx(c, clipped);
		}
	}
	GXDS3D_TP_END(kTpSetup, tpsu);
	GXDS3D_TP_BEGIN(tpe);
	float mixedBuf[4][3];
	const float (*mixedObj)[3] = (!clipped && gxDs3dMixedObj(p, mixedBuf)) ? mixedBuf : NULL;
	GXDS3D_PS(kPsDrawn);
	if (clipped) GXDS3D_PS(kPsClipDrawn);
	if (p.type == 4) GXDS3D_PS(kPsQuad);
	if (mixedObj) GXDS3D_PS(kPsMixed);
	if (toonLut) GXDS3D_PS(kPsToonLut);
	if (shade) GXDS3D_PS(kPsShade);
	if (tag) GXDS3D_PS(kPsTagged);
	if (deq && !trans) GX_SetZMode(GX_TRUE, deqZ, GX_FALSE);   // (translucent: per pass below)
	// The alpha compare lets every pixel through: no tag / shadow test, and no texel of alpha 0.
	const bool aPass = mode == 0 && !twoPass && (!textured || decal || gxDs3dLaneOpaqueTex(p.texParam) || solid == 1);
	if (!trans) gxDs3dZLoc(aPass || deq || c.shIdPass || c.zEqBase || c.shCount);   // (all but the first: no depth write)
	// (a 2D picture's flipped quads; `flat`: the polygons batched with this one are looked at too)
	const bool flat = c.ortho && c.st.textured && p.type == 4 && !(gxOldDraws() & kGxOldFlip);
	float bs = 0, bt = 0;
	if (flat) gxDs3dPolyFlipBias(c, p, bs, bt);
	enum { kBatch = 64 };
	const POLY *more[kBatch];
	const int nMore = c.bFrom != c.bTo && !clipped && !mixedObj && !twoPass && !deq && (tag == 0 || c.shCount || c.shIdPass) && gxDs3dPolyMode(p) != 2 &&
	                  !(trans && s_transMode == kTransDstAlpha) ? gxDs3dBatch(c, p, trans, shade, more, kBatch) : 0;
	for (int pass = twoPass ? 0 : 1; pass < (c.shIdPass && twoPass ? 1 : 2); ++pass) {   // ID pass: pass 0 only when there is one
		// A tagged run's a == 31 fragments neither stamp (no tag written) nor test the ID
		// (pass 0 without the tag stages; see gxDs3dTransIdPlan).
		if (tagWrite && !c.shIdPass && pass == 0) continue;
		if (mode == 2 && twoPass && toonKey) {
			// pass 0 has no tag stages: the LUT stage moves to stage 1 (over the first tag
			// stage), and pass 1 puts the tag stages back.
			if (pass == 1) gxDs3dTagTev(mode, textured, c.tagTwo, c.tagCarry);
			gxDs3dPostTev(pass == 0 ? 1 : toonStage, toonGens, toonKey);
			c.kOk &= ~4;
		} else if (mode == 2 && twoPass) {
			// Task tidwhy-a31: pass 1 sets the tag stages again, not just the stage count.
			// libogc sizes the texcoords (SU_SSIZE/TSIZE) only for the stages active when it
			// flushes, so pass 0's one-stage flush left the tag coordinate (TEXCOORD1 for a
			// textured polygon) unsized and pass 1 sampled the wrong tag texel: the polygon's
			// 0 < a < 31 texels were dropped (Dolphin, a3_c61). -DDSA_GXGEOM_MUTATE_TWOPASSTEV: the old code.
#ifdef DSA_GXGEOM_MUTATE_TWOPASSTEV
			GX_SetNumTevStages(pass == 0 ? 1 : (c.tagTwo ? 3 : 2) + (c.tagCarry ? 1 : 0));
#else
			if (pass == 0) GX_SetNumTevStages(1);
			else gxDs3dTagTev(mode, textured, c.tagTwo, c.tagCarry);
#endif
		}
		// Task trans-blendclear: over a clear of alpha < 31 the 3D alpha is the max of the
		// fragments' (gxDs3dTransAlphaSub), drawn before the colour; not for the a == 31
		// fragments of pass 0 (an opaque write, alpha 31 either way) or a tag write.
		const bool amax = trans && s_transMode == kTransDstAlpha && !c.prefill && !c.shIdPass && !tagWrite && pass == 1;
		const u8 zf = deq ? deqZ : c.carryMask && zw ? GX_LEQUAL : GX_LESS;   // (its own depth is there already)
		const u8 zwr = (!deq && !tagWrite && !c.idSolid && (pass == 0 || zw)) ? GX_TRUE : GX_FALSE;
		if (trans && c.shIdPass) {
			GX_SetZMode(GX_TRUE, GX_EQUAL, GX_FALSE);
			GX_SetAlphaCompare(GX_EQUAL, 255, GX_AOP_AND, GX_ALWAYS, 0);
		} else if (trans && c.prefill) {
			GX_SetZMode(GX_TRUE, zf, GX_FALSE);
			GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
		} else if (trans) {
			// pass 0: the a == 31 fragments of a non-depth-writing polygon (opaque
			// writes, with depth); pass 1: everything else it draws.
			if (!amax) GX_SetZMode(GX_TRUE, zf, zwr);
			if (pass == 0 || c.idSolid) GX_SetAlphaCompare(GX_EQUAL, 255, GX_AOP_AND, GX_ALWAYS, 0);
			else if (twoPass) GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_LESS, 255);
			else              GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
		}
		if (trans) gxDs3dZLoc(aPass || !zwr || c.shIdPass || c.prefill);
		for (int sub = amax ? 0 : 2; sub < 3; ++sub) {
			if (amax) gxDs3dTransAlphaSub(sub, zf, zwr);
			GXDS3D_PS(kPsBegins);
			GXDS3D_PSN(kPsVerts, clipped ? nv : p.type);
			GXDS3D_PRIM((clipped ? nv : p.type) - 2, clipped ? nv : p.type);
			if (deqHow == kDeqPart) { gxDs3dDeqDrawParts(p, deqEntry, c.ortho, c.st.textured, va); continue; }
			if (clipped) {
				GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT0, nv);
				for (int j = 0; j < nv; ++j) {
					const VERT &v = *cv[j];
					const float w = v.coord[3];
					if (c.ortho) GX_Position3f32(v.coord[0] / w, v.coord[1] / w, v.coord[2] / w);
					else         GX_Position3f32(v.coord[0], v.coord[1], -w);
#ifdef DSA_GXGEOM_PROBE
					gxDs3dSendColor(v, va);
#else
					const float r6 = unclipXf ? (float)v.color[0] : v.fcolor[0];   // (as the unclipped draw below)
					if (shade) GX_Color1u32(shadeClr);
					else if (unclipXf && !toonLut) gxDs3dSendColor(v, va);
					else if (s_toon.on) gxDs3dSendColor(v, va);
					else if (toonLut) gxDs3dToonColor(r6, toonGrey, va);
#ifndef DSA_GXGEOM_MUTATE_STATEDEDUP
					else GX_Color1u32(((u32)gxDs3dF6To8(v.fcolor[0]) << 24) | ((u32)gxDs3dF6To8(v.fcolor[1]) << 16) |
					                  ((u32)gxDs3dF6To8(v.fcolor[2]) << 8) | va);
#else
					else GX_Color4u8(gxDs3dF6To8(v.fcolor[0]), gxDs3dF6To8(v.fcolor[1]), gxDs3dF6To8(v.fcolor[2]), va);
#endif
#endif
					if (c.st.textured) GX_TexCoord2f32(v.texcoord[0] + bs, v.texcoord[1] + bt);
					if (shade) unclipXf ? gxDs3dSendShade(v.color[0], v.color[1], v.color[2], !c.st.textured)
					                    : gxDs3dSendShade(v.fcolor[0], v.fcolor[1], v.fcolor[2], !c.st.textured);
#ifdef DSA_GXGEOM_PROBE
					if (toonLut) GX_TexCoord2f32((v.fcolor[0] + 0.5f) * (1.0f / 64.0f), 0.5f);
#else
					if (toonLut) GX_TexCoord2f32((r6 + 0.5f) * (1.0f / 64.0f), 0.5f);
#endif
				}
				GX_End();
				continue;
			}
			if (nMore) GXDS3D_PRIM(nMore * (p.type - 2), nMore * p.type);
			GX_Begin(p.type == 4 ? GX_QUADS : GX_TRIANGLES, GX_VTXFMT0, (u16)(p.type * (1 + nMore)));
			for (int b = 0; b <= nMore; ++b) {
			if (flat && nMore) gxDs3dPolyFlipBias(c, b ? *more[b - 1] : p, bs, bt);
			for (int j = 0; j < p.type; ++j) {
				const VERT &v = gfx3d.vertlist->list[(b ? *more[b - 1] : p).vertIndexes[j]];
				if (mixedObj) GX_Position3f32(mixedObj[j][0], mixedObj[j][1], mixedObj[j][2]);
				else GX_Position3f32(v.objcoord[0], v.objcoord[1], v.objcoord[2]);
#ifndef DSA_GXGEOM_PROBE
				if (toonLut) gxDs3dToonColor((float)v.color[0], toonGrey, va);
				else if (shade) GX_Color1u32(shadeClr);
				else
#endif
				gxDs3dSendColor(v, va);
				if (c.st.textured) GX_TexCoord2f32(v.texcoord[0] + bs, v.texcoord[1] + bt);
				if (toonLut) GX_TexCoord2f32((float)(v.color[0] + 0.5f) * (1.0f / 64.0f), 0.5f);
				if (shade) gxDs3dSendShade(v.color[0], v.color[1], v.color[2], !c.st.textured);
			}
			}
			GX_End();
		}
		if (amax) GX_SetAlphaUpdate(GX_TRUE);
	}
	if (deq && !trans) GX_SetZMode(GX_TRUE, GX_LESS, c.shCount ? GX_FALSE : GX_TRUE);   // (the shadow prepass's own)
	GXDS3D_TP_END(kTpEmit, tpe);
}

// gxDs3dFastPoly of the polygon at indexlist position n, letting it go on with the ones behind it (step
// +-1) before position end. The caller goes on c.bTook positions further.
static inline void gxDs3dFastPolyRun(GxDs3dFastCtx &c, int n, int end, int step, int tag)
{
	c.bFrom = n + step; c.bTo = end; c.bStep = step; c.bTook = 0;
	gxDs3dFastPoly(c, gfx3d.polylist->list[gfx3d.indexlist[n]], tag);
	c.bFrom = c.bTo;
}

// Task ge-lane: the lane runs (see its section, gxDs3dLaneGate) in one pass of the frame:
// kLaneMain the main pass (before the stored polygons), kLaneId the shadow opaque-ID pass (tag
// = ID + 1, reverse order: the earliest drawn wins a depth tie there, as gxDs3dShadowIdPass's
// reverse walk), kLaneFogMask the fog pass's unfogged mask (tag 1) and kLaneFogRedraw its
// redraw fallback (both: POLYGON_ATTR bit 15 clear only). The caller has set the pass's Z mode
// and alpha compare. Leaves c forcing a full rebind (descriptor, matrices, projection, viewport).
// GX fetches position, colour and texcoord from the GE's records (gfx3d.cpp's vertex ring) as vertex
// arrays: a vertex is its matrix index and one 16-bit index per attribute, and the CPU reads none of
// it unless the run has several matrices. The tag passes take their colour from KONST and their alpha
// from stage 0, texel alpha times the raster alpha, which is 255 for every lane vertex: the channel
// gives that from its material register instead, and a textured run's vertices go without colour (an
// untextured one's keep it, unread: a vertex of a position and nothing else is what the first 3D frames of
// Phantom Hourglass's opening had, and no scene that ever ran on a real Wii: it hung there, perhaps from
// this. gxOldDraws() & kGxOldPosOnly: without it, as before). In the opaque-ID
// pass a texture without transparent texels (gxDs3dLaneOpaqueTex) only contributes an alpha of 255, so
// one white texture stands in for all of them. gxOldDraws() & kGxOldLane: vertices sent inline, every
// texture bound, as before.
enum { kLaneMain = 0, kLaneId, kLaneFogMask, kLaneFogRedraw };
// The position matrices one pass of the lane built, for the others of the same frame (cleared by
// gxDs3dRenderFastDraw): the first kLanePos slots.
enum { kLanePos = 512 };
static Mtx s_lanePos[kLanePos];
static u32 s_lanePosOk[kLanePos / 32];

// n consecutive vertices from index i, all with matrix index m: (m, i[, i][, i]) each, attrs = the
// number of indexed attributes (1-4). `two` holds i in both halves.
static inline void gxDs3dLaneIdx(u32 i, int n, u8 m, int attrs)
{
	u32 two = i * 0x00010001u;
	if (attrs == 4)      do { wgPipe->U8 = m; wgPipe->U32 = two; wgPipe->U32 = two; two += 0x00010001u; } while (--n);
	else if (attrs == 3) do { wgPipe->U8 = m; wgPipe->U32 = two; wgPipe->U16 = (u16)two; two += 0x00010001u; } while (--n);
	else if (attrs == 2) do { wgPipe->U8 = m; wgPipe->U32 = two; two += 0x00010001u; } while (--n);
	else                 do { wgPipe->U8 = m; wgPipe->U16 = (u16)two; two += 0x00010001u; } while (--n);
}

// gxDs3dFlipBias of the lane quad at ring vertices v[o[0..3]], all with the matrix `pos` (its x and y
// rows give -1 .. 1 across the screen under an orthographic projection, gxDs3dFastXformBuild).
static bool gxDs3dLaneFlipBias(const GeLaneVtx *v, const u8 *o, float &bs, float &bt)
{
	bs = bt = 0;
	const u32 sl = v[0].slot;
	if (sl >= kLanePos) return false;
	const Mtx &pos = s_lanePos[sl];
	float q[4][4];
	for (int j = 0; j < 4; ++j) {
		const GeLaneVtx &e = v[o[j]];
		if (e.slot != sl) return false;
		const float x = (float)(s16)e.x, y = (float)(s16)e.y, z = (float)(s16)e.z, k = 1.0f / 4096.0f;
		q[j][0] = ((pos[0][0] * x + pos[0][1] * y + pos[0][2] * z) * k + pos[0][3]) * (0.5f * kScreenW);
		q[j][1] = ((pos[1][0] * x + pos[1][1] * y + pos[1][2] * z) * k + pos[1][3]) * (-0.5f * kScreenH);
		q[j][2] = e.s; q[j][3] = e.t;
	}
	return gxDs3dFlipBias(q, bs, bt);
}

// The quads of a lane run (GX_QUADS or, strip, a quad strip) with a flipped one among them: a texture
// matrix with the bias before each one whose bias is not the last one's. False: none, nothing drawn.
static bool gxDs3dLaneFlipDraw(const GxDs3dFastCtx &c, const GeLaneRun &r, const GeLaneVtx *lv, bool strip, int attrs)
{
	static const u8 kOrder[2][4] = { { 0, 1, 2, 3 }, { 0, 1, 3, 2 } };
	const u8 *const o = kOrder[strip];
	const int step = strip ? 2 : 4;
	float bs, bt;
	int k = 0;
	while (k < r.npolys && !gxDs3dLaneFlipBias(lv + r.v0 + k * step, o, bs, bt)) ++k;
	if (k == r.npolys) return false;
	float ls = 0, lt = 0;
	for (k = 0; k < r.npolys; ++k) {
		const u32 i0 = r.v0 + k * step;
		gxDs3dLaneFlipBias(lv + i0, o, bs, bt);
		if (bs != ls || bt != lt) gxDs3dLoadTexMtx(c.st, bs, bt);
		ls = bs; lt = bt;
		GXDS3D_PRIM(2, 4);
		GX_Begin(GX_QUADS, GX_VTXFMT2, 4);
		for (int j = 0; j < 4; ++j) gxDs3dLaneIdx(i0 + o[j], 1, (u8)(3 * (2 + (lv[i0 + o[j]].slot & 7))), attrs);
		GX_End();
	}
	if (ls != 0 || lt != 0) gxDs3dLoadTexMtx(c.st, 0, 0);
	return true;
}

// The lane's main pass from vertex colours to a shaded run or back, gxDs3dShadeTev's stages, matrices and
// texture still set from the last one: only what differs.
static void gxDs3dLaneShadeFlip(GxDs3dFastCtx &c, bool shade, bool textured, u8 attr)
{
	GX_SetVtxDesc(GX_VA_CLR0, shade ? GX_NONE : attr);
	if (!textured) GX_SetVtxDesc(GX_VA_TEX0, shade ? attr : GX_NONE);
	GX_SetVtxDesc(GX_VA_TEX1, shade ? attr : GX_NONE);
	GX_SetVtxDesc(GX_VA_TEX2, shade ? attr : GX_NONE);
	GX_SetNumTexGens((textured ? 1 : 0) + (shade ? 2 : 0));
	GX_SetNumTevStages(shade ? 3 : 1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, shade ? GX_SRC_REG : GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	c.st.shade = c.st.noClr = shade;
	c.toonKey = shade ? kPostShade : kPostNone;
}

// late: 0 the ordinary runs, 1 the late ones (gxDs3dLateDraw), 2 all; runs [k0, k1), k1 < 0: to the end.
static void gxDs3dLaneDraw(GxDs3dFastCtx &c, int kind, int late = 2, int k0 = 0, int k1 = -1)
{
	const GeLaneRun *lr;
	const GeLaneVtx *lv;
	const int nlr = gfx3d_laneRuns(gfx3d.polylist, &lr, &lv);
	if (!nlr) return;
	if (k1 < 0) k1 = nlr;
	if (late == 2 && !s_lnLate) late = 0;
	if (late == 1 ? !s_lnLate : late == 0 && s_lnLate == nlr) return;
	GXDS3D_PASS(kind == kLaneMain ? kPpLane : kind == kLaneId ? kPpIdLane : kPpFogLane);
	const POLYMTX *const mtx = gfx3d.polylist->mtx;
	const bool inl = (gxOldDraws() & kGxOldLane) != 0;
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_POS, GX_POS_XYZ, GX_S16, 12);   // (VTX_* 4.12: exact)
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_TEX1, GX_TEX_ST, GX_U8, 0);   // (a shaded run's colour once more: gxDs3dShadeTev)
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_TEX2, GX_TEX_ST, GX_U8, 0);
	if (!inl) {
		GX_SetArray(GX_VA_POS, (void *)&lv->x, sizeof(GeLaneVtx));
		GX_SetArray(GX_VA_CLR0, (void *)lv->rgba, sizeof(GeLaneVtx));
		GX_SetArray(GX_VA_TEX0, (void *)&lv->s, sizeof(GeLaneVtx));
		GX_SetArray(GX_VA_TEX1, (void *)&lv->rgba[0], sizeof(GeLaneVtx));
		GX_SetArray(GX_VA_TEX2, (void *)&lv->rgba[2], sizeof(GeLaneVtx));
		GX_InvVtxCache();
#ifdef GX_RACE_CHECK
		for (int k = 0; k < nlr;) {   // (runs lie one behind the other)
			const u32 a = lr[k].v0;
			u32 e = a;
			for (; k < nlr && lr[k].v0 == e; ++k) e += lr[k].nv;
			if (e != a) gxRaceCheckRead(lv + a, (e - a) * sizeof(GeLaneVtx));
		}
#endif
	}
	const u8 attr = inl ? GX_DIRECT : GX_INDEX16;
	gxDs3dFullViewport();   // (lane runs: full-screen viewport only)
	const float dx = 2.0f * kGxDs3dFastSampleOffset / (float)(kScreenW * s_sx), dy = 2.0f * kGxDs3dFastSampleOffset / (float)(kScreenH * s_sy);
	int pn[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };   // the slot in PNMTX2 + i
	u32 projKey[7];
	bool haveProj = false;
	const float *lastP = NULL;   // the projection matrix projKey was built from
	POLY p;
	memset(&p, 0, sizeof(p));
	p.type = 3;
	p.viewport = 0xBFFF0000u;
	const int mode = (kind == kLaneId || kind == kLaneFogMask) ? 1 : 0;
	bool chanReg = mode != 0;           // the channel gives white, not the vertex colour
	const bool clr = mode == 0, bare = (gxOldDraws() & kGxOldPosOnly) != 0;
	const u32 pfDist = g_moLanePf;      // (mem_opt.h)
	if (!clr) {
		GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
		GX_SetChanMatColor(GX_COLOR0A0, (GXColor){ 255, 255, 255, 255 });
	}
	if (kind != kLaneMain) gxDs3dZLoc(true);   // (no depth write)
	const GeLaneRun *last = NULL;       // the run the GX state is set for
	bool white = false;                 // the stand-in texture is bound
	int shadeGens = -1;                 // the shade's stages are set, its coordinates from this texgen on
	int attrs = 0;                      // indexed attributes a vertex sends
	const bool flips = !inl && !(gxOldDraws() & kGxOldFlip);   // look for flipped quads (orthographic runs only)
	const bool edge = c.edge && kind == kLaneMain;
	const u32 attrBits = 0xC0u | (kind == kLaneId || edge ? 0x3Fu << 24 : 0) | (edge && s_idFog ? 0x8000 : 0);   // POLYGON_ATTR bits the pass's state depends on
	for (int kk = k0; kk < k1; ++kk) {
		const GeLaneRun &r = lr[kind == kLaneId ? nlr - 1 - kk : kk];
		if (late != 2 && gxDs3dLaneLate(r.texParam) != (late != 0)) continue;
		const u32 cm = (r.polyAttr >> 6) & 3;
		if (!r.npolys || !cm) continue;   // (render neither side: nothing)
		if ((kind == kLaneFogMask || kind == kLaneFogRedraw) && (r.polyAttr & 0x8000)) continue;
		// (with the last one's texture it goes the last one's way: right for any run, and no state to change)
		const bool shd = kind == kLaneMain && (r.shade || (last && c.st.shade && r.texParam == last->texParam && r.texPalette == last->texPalette));
#ifdef DSA_GXGEOM_POLYSTATS
		if (kind == kLaneMain) {
			const int nv = gxDs3dLaneVertCount(r);
			GXDS3D_PS(kPsLnRuns); GXDS3D_PSN(kPsLnVerts, nv);
			if (shd) { GXDS3D_PS(kPsShRuns); GXDS3D_PSN(kPsShVerts, nv); GXDS3D_PSN(kPsShPolys, r.npolys); }
			if (shd != (last && c.st.shade)) GXDS3D_PS(kPsShSwitch);
		}
#endif
		// Most runs only go on with the last one's state (an object's strips: the same material and
		// matrix): the primitive's header and the vertices are all there is to send.
		if (last && !inl && shd == c.st.shade && r.texParam == last->texParam && r.texPalette == last->texPalette &&
		    !((r.polyAttr ^ last->polyAttr) & attrBits) && r.slotLo == r.slotHi && last->slotLo == r.slotLo &&
		    last->slotHi == r.slotLo && r.fmt != 3 && !(flips && r.fmt == 1 && c.st.textured && projKey[6] == GX_ORTHOGRAPHIC)) {
			const int nv = r.fmt == 2 ? r.npolys + 2 : r.fmt == 0 ? 3 * r.npolys : 4 * r.npolys;
			const u8 prim = r.fmt == 2 ? GX_TRIANGLESTRIP : r.fmt == 0 ? GX_TRIANGLES : GX_QUADS;
			GXDS3D_PRIM(prim == GX_TRIANGLES ? nv / 3 : prim == GX_QUADS ? nv / 2 : nv - 2, nv);
			wgPipe->U8 = (u8)(prim | GX_VTXFMT2);
			wgPipe->U16 = (u16)nv;
			gxDs3dLaneIdx(r.v0, nv, (u8)(3 * (2 + (r.slotLo & 7))), attrs);
			continue;
		}
		if (!last || r.texParam != last->texParam || r.texPalette != last->texPalette || shd != c.st.shade) {
			const bool textured = ((r.texParam >> 26) & 7) != 0;   // (gxDs3dTexFormat: lane runs are mode 0)
			const bool wh = textured && kind == kLaneId && !inl && gxDs3dLaneOpaqueTex(r.texParam);
			if (!wh || !white) {
				p.polyAttr = r.polyAttr; p.texParam = r.texParam; p.texPalette = r.texPalette;
				const bool noClr = shd || (!clr && (textured || bare));
				if (last && kind == kLaneMain && shd != c.st.shade && textured == c.st.textured && shadeGens == (int)textured) {
					gxDs3dLaneShadeFlip(c, shd, textured, attr);
					chanReg = shd;
				}
				if (textured && shadeGens == 0) shadeGens = -1;   // (texgen 0 becomes the texture's)
				const bool rebound = c.first || textured != c.st.textured || c.st.toonLut || c.st.decal || c.st.lane != attr || c.st.noClr != noClr || c.st.shade != shd;
				if (kind == kLaneMain) gxDs3dZLoc(!textured || gxDs3dLaneOpaqueTex(r.texParam) || gxDs3dSolid(p) == 1);
				if (wh) c.st.whiteTex = true;
				gxDs3dBindPoly(p, false, c.st, c.first, false, attr, noClr, shd);
				white = wh;
				c.first = false;
				if (rebound || mode != c.tagMode || (mode && textured != c.tagTextured) || c.toonKey != (shd ? kPostShade : kPostNone)) {
					gxDs3dTagTev(mode, textured, false);
					c.tagMode = mode;
					c.tagTextured = textured;
					c.toonKey = shd ? kPostShade : kPostNone;
					if (shd) { gxDs3dPostTev(1, textured, kPostShade); shadeGens = textured; }
				}
				if (clr && shd != chanReg) {
					chanReg = shd;
					GX_SetChanMatColor(GX_COLOR0A0, (GXColor){ 255, 255, 255, 255 });
					GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, shd ? GX_SRC_REG : GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
				}
			}
		}
		const u32 attrDiff = last ? r.polyAttr ^ last->polyAttr : ~0u;
		if (mode && (attrDiff & (0x3Fu << 24)) && (kind == kLaneId || !last)) {
			const int t = kind == kLaneId ? (int)((r.polyAttr >> 24) & 0x3F) + 1 : 1;   // (as gxDs3dFastPoly's tag write)
			gxDs3dKColor(c, 0, (u8)t, 0, 0, (u8)t);
			gxDs3dKColor(c, 1, 0, 0, 0, 0);
		}
		if (edge) gxDs3dEdgeId(c, gxDs3dIdDraw(r.polyAttr));
		if (attrDiff & 0xC0) GX_SetCullMode(cm == 3 ? GX_CULL_NONE : cm == 1 ? GX_CULL_BACK : GX_CULL_FRONT);
		last = &r;
		// The run's projection (its slots share it, gxDs3dLaneGate), with the +0.5 px sample
		// offset in clip space as gxDs3dFastPoly's. Task mkds-laneproj: x.proj depends on P alone
		// (wbuf, s_wK and s_wC are fixed for the pass), so a run whose P is bitwise the last
		// one's keeps it without the build (MKDS: ~1300 builds a frame, a third of the lane draw).
		if (!haveProj || (mtx[r.slotLo].proj != lastP && !gxDs3dMtxEq(mtx[r.slotLo].proj, lastP))) {
			lastP = mtx[r.slotLo].proj;
			p.projMatrix = mtx[r.slotLo].proj; p.mvMatrix = mtx[r.slotLo].mv;
			GxDs3dFastXform x;
			gxDs3dFastXformBuild(p, x, c.wbuf, s_wK);
			if (x.projType == GX_ORTHOGRAPHIC) { x.proj[0][3] += dx; x.proj[1][3] -= dy; }
			else                               { x.proj[0][2] -= dx; x.proj[1][2] += dy; }
			float k, C, d0 = 0.0f, d1 = 1.0f;
			if (s_lnPlanes && gxDs3dLanePlanes(p.projMatrix, k, C, d0, d1)) { x.proj[2][2] = 1.0f - C; x.proj[2][3] = -C * k; }
			const int o = x.projType == GX_ORTHOGRAPHIC ? 3 : 2;
			const float pv[6] = { x.proj[0][0], x.proj[0][o], x.proj[1][1], x.proj[1][o], x.proj[2][2], x.proj[2][3] };
			u32 pk[7];
			memcpy(pk, pv, sizeof(pv));
			pk[6] = x.projType;
			if (!haveProj || memcmp(pk, projKey, sizeof(pk))) {
				if (s_lnPlanes) GX_SetViewport(0, 0, (f32)(kScreenW * s_sx), (f32)(kScreenH * s_sy), d0, d1);
				GX_LoadProjectionMtx(x.proj, x.projType);
				memcpy(projKey, pk, sizeof(pk));
				haveProj = true;
			}
		}
		lastP = mtx[r.slotLo].proj;
		const GeLaneVtx *const v = lv + r.v0;
		const bool whole = r.slotHi - r.slotLo < 8, tex = c.st.textured;
		attrs = shd ? 4 : 1 + !c.st.noClr + tex;
		static const u8 kQsOff[4] = { 0, 1, 3, 2 };   // (quad strip quad k: 2k + these, gxDs3dLanePolyVerts)
		const int np = whole ? 1 : r.npolys;   // (more than 8 slots: a polygon at a time)
		for (int i = 0; i < np; ++i) {
			int vi[4];
			// (a whole quad strip goes as GX_QUADS, 4 vertices per quad in gxDs3dLanePolyVerts' order:
			// GX splits each along the stored path's diagonal, which a triangle strip would not)
			const bool qs = whole && r.fmt == 3;
			const int nv = qs ? 4 * r.npolys : whole ? gxDs3dLaneVertCount(r) : gxDs3dLanePolyVerts(r.fmt, i, vi);
			int lo = r.slotLo, hi = r.slotHi;
			if (!whole) {
				lo = 0xFFFF; hi = 0;
				for (int j = 0; j < nv; ++j) { const int sl = v[vi[j]].slot; lo = sl < lo ? sl : lo; hi = sl > hi ? sl : hi; }
			}
			for (int sl = lo; sl <= hi; ++sl) {
				if (pn[sl & 7] == sl) continue;
				pn[sl & 7] = sl;
				if (sl < kLanePos && ((s_lanePosOk[sl >> 5] >> (sl & 31)) & 1)) {
					GX_LoadPosMtxImm(s_lanePos[sl], (u32)(3 * (2 + (sl & 7))));
					continue;
				}
				p.projMatrix = mtx[sl].proj; p.mvMatrix = mtx[sl].mv;
				GxDs3dFastXform x;
				gxDs3dFastXformBuild(p, x, c.wbuf, s_wK);
				GX_LoadPosMtxImm(x.pos, (u32)(3 * (2 + (sl & 7))));
				if (sl < kLanePos) { memcpy(s_lanePos[sl], x.pos, sizeof(Mtx)); s_lanePosOk[sl >> 5] |= 1u << (sl & 31); }
			}
			if (whole && (r.fmt & 1) && flips && tex && !white && projKey[6] == GX_ORTHOGRAPHIC &&
			    gxDs3dLaneFlipDraw(c, r, lv, qs, attrs)) continue;
			const u8 prim = whole ? (r.fmt == 0 ? GX_TRIANGLES : r.fmt == 2 ? GX_TRIANGLESTRIP : GX_QUADS) : (nv == 4 ? GX_QUADS : GX_TRIANGLES);
			GXDS3D_PRIM(prim == GX_TRIANGLES ? nv / 3 : prim == GX_QUADS ? nv / 2 : nv - 2, nv);
			GX_Begin(prim, GX_VTXFMT2, (u16)nv);
			if (inl) {
				for (int j = 0; j < nv; ++j) {
					const GeLaneVtx &e = v[qs ? (j >> 2) * 2 + kQsOff[j & 3] : whole ? j : vi[j]];
					__builtin_prefetch((const u8 *)&e + pfDist);   // MO_LANEPF (off: e itself, a hit)
					GX_MatrixIndex1x8((u8)(3 * (2 + (e.slot & 7))));
					GX_Position3s16((s16)e.x, (s16)e.y, (s16)e.z);
					if (!c.st.noClr) { u32 col; memcpy(&col, e.rgba, 4); GX_Color1u32(col); }
					if (tex || shd) GX_TexCoord2f32(e.s, e.t);
					if (shd) { GX_TexCoord2u8(e.rgba[0], e.rgba[1]); GX_TexCoord2u8(e.rgba[2], e.rgba[3]); }
				}
			} else if (whole && !qs) {
				if (lo == hi) gxDs3dLaneIdx(r.v0, nv, (u8)(3 * (2 + (lo & 7))), attrs);
				else for (int j = 0; j < nv; ++j) gxDs3dLaneIdx((u32)r.v0 + j, 1, (u8)(3 * (2 + (v[j].slot & 7))), attrs);
			} else if (qs && lo == hi) {
				const u8 m = (u8)(3 * (2 + (lo & 7)));
				for (int k = 0, i0 = r.v0; k < r.npolys; ++k, i0 += 2) {
					gxDs3dLaneIdx(i0, 2, m, attrs);
					gxDs3dLaneIdx(i0 + 3, 1, m, attrs);
					gxDs3dLaneIdx(i0 + 2, 1, m, attrs);
				}
			} else {
				for (int j = 0; j < nv; ++j) {
					const int k = qs ? (j >> 2) * 2 + kQsOff[j & 3] : vi[j];
					gxDs3dLaneIdx((u32)r.v0 + k, 1, (u8)(3 * (2 + (v[k].slot & 7))), attrs);
				}
			}
			GX_End();
		}
	}
	if (s_lnPlanes) gxDs3dFullViewport();
	GX_SetCullMode(GX_CULL_NONE);
	if (chanReg) GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);   // (the pass's own)
	c.first = true; c.haveLast = false; c.curMtx = -1;
}

// Late lane runs: polygons with a solid texture of a translucent format (gxDs3dSolid). The DS draws them among the
// translucent polygons, and where one of those lies in front of a fish but was sent before it, the fish covers it.
// So with the translucent polygons in the order they were sent (SWAP_BUFFERS bit 0) each of these runs is drawn at its
// place between them (GeLaneRun::ins). In a y-sorted frame there are none unless every translucent polygon is solid: the order
// then only matters for equal depths. The gate has the rest of the conditions (s_lateRefused).
// Draws the runs from k on that were sent before polygon `before`.
static void gxDs3dLateDraw(GxDs3dFastCtx &c, int &k, int before)
{
	const GeLaneRun *lr;
	const GeLaneVtx *lv;
	const int nlr = s_lnLate ? gfx3d_laneRuns(gfx3d.polylist, &lr, &lv) : 0, k0 = k;
	bool any = false;
	for (; k < nlr && lr[k].ins <= before; ++k) any |= gxDs3dLaneLate(lr[k].texParam);
	if (!any) return;
	GX_SetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	c.first = true; c.tagMode = -1; c.blendOn = false;
	gxDs3dLaneDraw(c, kLaneMain, 1, k0, k);
	GX_SetNumTevStages(1);
	c.tagMode = -1; c.kOk = 0;
}

// Task trans-blendclear, s_transPrefill (see the translucent section): before the first
// translucent polygon (indexlist position n0), every translucent polygon in REVERSE order, colour
// only, Z test without write, no ID rule, blended INVDSTALPHA / DSTALPHA: the EFB alpha is 0 or
// 63 here (clear / opaque), so a pixel of alpha 0 ends up with the colour of the first fragment
// the CPU draws there (the earliest one passing the opaque depth: nothing drew there before it,
// so no translucent depth write or ID stamp can have rejected it) and every other pixel keeps
// its colour. The forward draws then blend that fragment over its own colour (a no-op), which
// is the CPU's dst-alpha-0 plain write. Shadow polygons are left out (Task transclear-fogsh):
// masks write no colour, and a draw shades only where a mask failed the depth test, which over
// a pixel nothing drew yet (the clear depth) needs a mask at or past the rear plane (GxFast gap:
// such a draw's pixel is blended over the EFB colour instead of written).
static void gxDs3dTransPrefill(GxDs3dFastCtx &c, int n0)
{
	GXDS3D_PASS(kPpPrefill);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_INVDSTALPHA, GX_BL_DSTALPHA, GX_LO_CLEAR);
	GX_SetAlphaUpdate(GX_FALSE);
	c.blendOn = true;   // blend state owned here
	c.prefill = true;
	for (int n = gfx3d.polylist->count - 1; n >= n0; --n) {
		POLY &q = gfx3d.polylist->list[gfx3d.indexlist[n]];
		if (q.isTranslucent() && gxDs3dPolyMode(q) != 3) gxDs3dFastPoly(c, q, 0);
	}
	c.prefill = false;
	c.blendOn = false;
	GX_SetAlphaUpdate(GX_TRUE);
}

// A full-screen quad at the pass's EFB origin: colour (r, 0, 0), alpha a (tex NULL) or tex, no Z, no blend.
// nearer (a depth as GX_Position takes it, < 0): only where the depth buffer holds something nearer.
// unmark: a texel over 64 has 128 taken off, not below 0 (gxDs3dShadowStrip).
// full: 255 where the texel is not 0.
static void gxDs3dTagScreenQuad(GXTexObj *tex, u8 r = 0, float nearer = 0.0f, u8 a = 255, bool unmark = false, bool full = false)
{
	GXDS3D_QPASS();
	GXDS3D_PRIM(2, 4);
	gxDs3dLoadScreenOrtho();
	gxDs3dFullViewport();
	if (nearer < 0.0f) { gxDs3dZLoc(true); GX_SetZMode(GX_TRUE, GX_GREATER, GX_FALSE); }
	else               GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetNumTevStages(1);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	if (tex) {
		GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
		GX_SetNumTexGens(1);
		GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
		GX_LoadTexObj(tex, GX_TEXMAP3);
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP3, GX_COLORNULL);
		GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
		if (full) {
			GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_TEXC, GX_CC_ZERO, GX_CC_ONE, GX_CC_ZERO);
			GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_COMP_R8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		}
		if (unmark) {   // prev = tex > 1/4 ? 1 : 0; tex - prev * 1/2 (alpha: the texel's)
			GX_SetNumTevStages(2);
			GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_1_4);
			GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_TEXC, GX_CC_KONST, GX_CC_ONE, GX_CC_ZERO);
			GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_COMP_R8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
			GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD0, GX_TEXMAP3, GX_COLORNULL);
			GX_SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_1_2);
			GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_KONST, GX_CC_CPREV, GX_CC_TEXC);
			GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
			GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
			GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		}
	} else {
		GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
		GX_SetNumTexGens(0);
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
		GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
	}
	static const float xy[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
	for (int j = 0; j < 4; ++j) {
		GX_Position3f32(xy[j][0] * kScreenW, xy[j][1] * kScreenH, nearer);
		if (tex) GX_TexCoord2f32(xy[j][0], xy[j][1]);
		else     GX_Color4u8(r, 0, 0, a);
	}
	GX_End();
}

// clear: the planes whose update is on get the copy clear's values.
static void gxDs3dTagCopy(void *dst, u32 fmt, bool clear = false)
{
	GX_SetTexCopySrc(0, 0, kScreenW * s_sx, kScreenH * s_sy);
	GX_SetTexCopyDst(kScreenW * s_sx, kScreenH * s_sy, fmt, GX_FALSE);
	GX_CopyTex(dst, clear ? GX_TRUE : GX_FALSE);
	GXDS3D_COPY(kScreenW * s_sx * kScreenH * s_sy);
}

// A part of the pass's 256x192, on 8x4 px borders (the tiles of the 8-bit copies; two RGBA8 tiles).
// (GxDs3dRect)
static const GxDs3dRect kRectAll = { 0, 0, kScreenW, kScreenH };

// The rectangle over the box b (1/16 px, m px around it).
static GxDs3dRect gxDs3dRectOf(const float *b, float m)
{
	const int x0 = (int)gxDs3dClampF(b[0] * (1.0f / 16.0f) - m, kScreenW - 1) & ~7, y0 = (int)gxDs3dClampF(b[1] * (1.0f / 16.0f) - m, kScreenH - 1) & ~3;
	const int x1 = ((int)gxDs3dClampF(b[2] * (1.0f / 16.0f) + m, kScreenW) + 8) & ~7, y1 = ((int)gxDs3dClampF(b[3] * (1.0f / 16.0f) + m, kScreenH) + 4) & ~3;
	GxDs3dRect q;
	q.x = (u16)x0; q.y = (u16)y0;
	q.w = (u16)((x1 < kScreenW ? x1 : kScreenW) - x0); q.h = (u16)((y1 < kScreenH ? y1 : kScreenH) - y0);
	return q;
}

// gxDs3dTagCopy of q alone: the same texels at the same places of the 256x192 texture (the copy's
// stride is the whole texture's); the rest of it keeps what it held.
// The last fence's token once more after a narrower one (register 0x47 alone: no interrupt): Dolphin writes the copies
// it holds back (DeferEFBCopies) to memory there, and otherwise loses those whose rows interleave with a later one's.
static void gxDs3dTagCopyRect(void *dst, u32 fmt, const GxDs3dRect &q)
{
	const u32 w = kScreenW * s_sx, x = q.x * s_sx, y = q.y * s_sy;
	const u32 off = fmt == GX_TF_RGBA8 ? (y >> 2) * (w >> 2) * 64 + (x >> 2) * 64 : (y >> 2) * (w >> 3) * 32 + (x >> 3) * 32;
	GX_SetTexCopySrc(x, y, q.w * s_sx, q.h * s_sy);
	GX_SetTexCopyDst(w, kScreenH * s_sy, fmt, GX_FALSE);
	GX_CopyTex((u8 *)dst + off, GX_FALSE);
	GXDS3D_COPY(q.w * s_sx * q.h * s_sy);
	if (q.w < kScreenW && g_gxFenceNext) { wgPipe->U8 = 0x61; wgPipe->U32 = 0x47000000u | (u16)(g_gxFenceNext - 1); }
}
static inline void gxDs3dScissor(const GxDs3dRect &q) { GX_SetScissor(q.x * s_sx, q.y * s_sy, q.w * s_sx, q.h * s_sy); }

// The shadow groups' integer passes only touch the pixels their polygons can: s_shIdRect, around the
// draws, for the opaque-ID texture, and a few rectangles per count (gxDs3dShadowPrepass). The EFB is saved,
// cleared, counted in, copied and restored there alone.
// Groups are counted together where that gives the same counts. The ones that follow each other in the
// list (no depth write of another polygon in between) are a section, done as a whole, count by count
// ("level"), each count's draws right behind it. Group b comes behind a group a before it in the list if a's draws
// meet b's draws or masks, and not before it if a's masks meet b's draws. So a pixel under a draw sees the
// masks of all groups up to its own and none of a later one, no draw before it is still to take from its
// counter, and draws that change places have no pixel in common.
// A group's rectangle covers its draws and what of its masks a later group's draws can meet; only then is the
// counter kept (keep), and later counts start with those kept rectangles they meet. The crowded start
// of Mario Kart DS has 23 groups a frame, up to 7 behind each other at one kart; the full-screen quads and
// copies around them were 45 of the 60 screens of pixels the 3D pass drew or copied.
// gxOldDraws() & kGxOldShadowEach: one count per group, all in s_shRect, around every mask and draw of the
// frame; & kGxOldShadowFull: that is the whole screen.
static GxDs3dRect s_shRect, s_shIdRect;
static bool s_shEach;   // the old way: the counter goes from group to group in s_shRect
enum { kShCntMax = 64 };
static GxDs3dRect s_shCntRect[kShCntMax];   // what s_shCntBuf holds, in the order it was copied there
static int s_shCntN;
static void gxDs3dShadowRects()
{
	s_shRect = s_shIdRect = kRectAll;
	enum { kMaxG = kShCntMax };   // (the pairs are looked at)
	s_shEach = (gxOldDraws() & (kGxOldShadowFull | kGxOldShadowEach)) || s_shGroupCount > kMaxG;
	if (s_shEach) for (int k = 0; k < s_shGroupCount; ++k) s_shGroups[k].end = k + 1;
	if (gxOldDraws() & kGxOldShadowFull) return;
	float u[4] = { s_shBox[0], s_shBox[1], s_shBox[2], s_shBox[3] };
	if (u[0] <= u[2] && u[1] <= u[3]) s_shIdRect = gxDs3dRectOf(u, 2.0f);
	if (!s_shEach) {
		static float mb[kMaxG][4], db[kMaxG][4];   // a group's masks, its draws
		for (int k = 0; k < s_shGroupCount; ++k) {
			const GxDs3dShGroup &g = s_shGroups[k];
			gxDs3dBoxNone(mb[k]);
			gxDs3dBoxNone(db[k]);
			for (int n = g.m0; n < g.m1; ++n) {
				float b[4];
				gxDs3dShadowPolyBox(gfx3d.polylist->list[gfx3d.indexlist[n]], b);   // (1 px margin)
				gxDs3dBoxAdd(mb[k], b[0], b[1], b[2], b[3]);
			}
			// (what a group strips of marks counts as its draws: no group before it may still need them there)
			const float *const b = g.strip ? g.sbox : g.box;
			if (b[0] <= b[2]) gxDs3dBoxAdd(db[k], b[0] - 32.0f, b[1] - 32.0f, b[2] + 32.0f, b[3] + 32.0f);
			// (the plain polygons' marks count as its draws too: a later draw of the run looks there)
			if (g.pre >= 0) {
				const float *const m = s_shMarkBox[g.pre];
				gxDs3dBoxAdd(db[k], m[0] - 32.0f, m[1] - 32.0f, m[2] + 32.0f, m[3] + 32.0f);
			}
		}
		for (int k = 0; k < s_shGroupCount;) {
			int e = k + 1;
			s_shGroups[k].level = 0;
#ifndef DSA_GXGEOM_MUTATE_SHNOMERGE
			if (!s_shGroups[k].ownS && !(s_shKeepCount && s_shKeep[k] >= 0))
				for (; e < s_shGroupCount; ++e) {
					GxDs3dShGroup &h = s_shGroups[e];
					if (h.m0 != s_shGroups[e - 1].d1 || h.m0 == s_shIdAt || h.ownS || (s_shKeepCount && s_shKeep[e] >= 0)) break;
					int lv = 0;
#ifndef DSA_GXGEOM_MUTATE_SHMERGE   // mutation: all in one count, whatever they meet
					for (int j = k; j < e; ++j) {
						const int l = s_shGroups[j].level;
						if (l >= lv && (gxDs3dShadowBoxMeet(db[j], db[e]) || gxDs3dShadowBoxMeet(db[j], mb[e]))) lv = l + 1;
						else if (l > lv && gxDs3dShadowBoxMeet(mb[j], db[e])) lv = l;
					}
#endif
					h.level = lv;
				}
#endif
			for (int j = k; j < e; ++j) s_shGroups[j].end = 0;
			s_shGroups[k].end = e;
			k = e;
		}
		for (int j = 0; j < s_shGroupCount; ++j) {
			GxDs3dShGroup &g = s_shGroups[j];
			float q[4] = { db[j][0], db[j][1], db[j][2], db[j][3] }, t[4] = { mb[j][0], mb[j][1], mb[j][2], mb[j][3] };
			gxDs3dBoxAdd(t, q[0], q[1], q[2], q[3]);
			g.keep = false;
			int e = j + 1;
			while (e < s_shGroupCount && !s_shGroups[e].end) ++e;   // (its section's end)
			for (int l = j + 1; l < s_shGroupCount; ++l) {
				const float *const d = db[l];
				if (!gxDs3dShadowBoxMeet(t, d)) continue;
				g.keep |= l >= e || s_shGroups[l].level != g.level;
				gxDs3dBoxAdd(q, fmaxf(t[0], d[0]), fmaxf(t[1], d[1]), fminf(t[2], d[2]), fminf(t[3], d[3]));
			}
			if (q[0] <= q[2] && q[1] <= q[3]) g.rect = gxDs3dRectOf(q, 0.0f);
			else g.rect.w = 0;   // nothing of it can be seen
		}
		s_shCntN = 0;
#ifdef DSA_GXGEOM_PASSSTATS
		s_ppSh[2] += s_shIdRect.w * s_shIdRect.h;
#endif
		return;
	}
	// The masks: most lie inside the draws' box (a volume's other faces), which takes no divide to see
	// (as gxDs3dShadowPolyMayHit, x = (cx + w) / 2w * W + vx).
	for (int k = 0; k < s_shGroupCount; ++k)
		for (int n = s_shGroups[k].m0; n < s_shGroups[k].m1; ++n) {
			const POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
			if (p.viewport == 0xBFFF0000u) {
				bool in = true;
				for (int j = 0; j < p.type; ++j) {
					const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
					const float w = v.coord[3], x = (v.coord[0] + w) * (8.0f * kScreenW), y = (w - v.coord[1]) * (8.0f * kScreenH);
					in &= w > 0.0f && x >= u[0] * w && x <= u[2] * w && y >= u[1] * w && y <= u[3] * w;
				}
				if (in) continue;
			}
			float b[4];
			gxDs3dShadowPolyBox(p, b);
			gxDs3dBoxAdd(u, b[0], b[1], b[2], b[3]);
		}
	if (u[0] <= u[2] && u[1] <= u[3]) s_shRect = gxDs3dRectOf(u, 2.0f);
#ifdef DSA_GXGEOM_PASSSTATS
	s_ppSh[0] += s_shGroupCount; s_ppSh[1] += s_shRect.w * s_shRect.h * s_shGroupCount; s_ppSh[2] += s_shIdRect.w * s_shIdRect.h;
#endif
}

// Task transclear-fogsh: the tag, opaque-ID, shadow-counter and fog-mask passes write integers
// into the colour channels (a tag byte, ID + 1, counter steps of 1), which an RGBA6 EFB
// truncates to 6 bits. When the pass runs in RGBA6 (gxDs3dSetPassRgba6: a
// gxDs3dGeomFrameNeedsAlpha frame or a cover-mode readback, gxDsEngineA3dReadback, and the
// texture form over a layer with holes, gxDsA3dRenderGeomTex), between the RGBA8 save of the
// EFB colour and its restore those passes switch the EFB to RGB8 (same Z24 plane; the passes
// overwrite the whole colour plane first, and the RGBA8 save restores the 6-bit colour and
// alpha exactly). Task nsmb-flicker: keyed on the alpha frames only, the texture form's RGBA6
// pass lost the fog mask's tag 1 on hardware (NSMB's Mario drawn fogged; Dolphin's default
// true-colour EFB kept it). -DDSA_GXGEOM_MUTATE_INTPASS6: left in RGBA6, as before.
static bool s_passRgba6 = false;
static u8 s_passBgA = 255;
void gxDs3dSetPassRgba6(bool on, u8 bgAlpha) { s_passRgba6 = on; s_passBgA = bgAlpha; }

static inline void gxDs3dIntPassBegin()
{
#ifndef DSA_GXGEOM_MUTATE_INTPASS6
	if (s_passRgba6) GX_SetPixelFmt(GX_PF_RGB8_Z24, GX_ZC_LINEAR);
#endif
}

static inline void gxDs3dIntPassEnd()
{
#ifndef DSA_GXGEOM_MUTATE_INTPASS6
	if (s_passRgba6) GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
#endif
}

// Task tidwhy-a31: the stamp mask of a chained run into the EFB's red channel: what it holds
// (s_tagCarryBuf), and v where it holds 0 and the segment's tags (s_tagLoBuf, + s_tagHiBuf past 255 tags) do not.
// A full-screen quad like gxDs3dTagScreenQuad's.
static void gxDs3dTagChainMask(bool two, u8 v)
{
	GXDS3D_QPASS();
	GXDS3D_PRIM(2, 4);
	gxDs3dLoadScreenOrtho();
	gxDs3dFullViewport();
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_LoadTexObj(&s_tagLoTex, GX_TEXMAP1);
	if (two) GX_LoadTexObj(&s_tagHiTex, GX_TEXMAP2);
	GX_LoadTexObj(&s_tagCarryTex, GX_TEXMAP6);
	const GXColor col = { v, 0, 0, 0 };
	GX_SetTevKColor(GX_KCOLOR0, col);
	const int ns = two ? 4 : 3;
	for (int k = 0; k < ns; ++k) {
		const u8 stage = (u8)(GX_TEVSTAGE0 + k), op = k == ns - 1 ? GX_TEV_ADD : k == ns - 2 ? GX_TEV_COMP_R8_EQ : GX_TEV_COMP_R8_GT;
		GX_SetTevOrder(stage, GX_TEXCOORD0, k >= ns - 2 ? GX_TEXMAP6 : k ? GX_TEXMAP2 : GX_TEXMAP1, GX_COLORNULL);
		if (k == ns - 1) {        // mask + (prev ? v : 0)
			GX_SetTevKColorSel(stage, GX_TEV_KCSEL_K0);
			GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_KONST, GX_CC_CPREV, GX_CC_TEXC);
		} else if (k == ns - 2) GX_SetTevColorIn(stage, GX_CC_TEXC, GX_CC_ZERO, GX_CC_CPREV, GX_CC_ZERO);   // mask == 0 ? prev : 0
		else GX_SetTevColorIn(stage, GX_CC_TEXC, GX_CC_ZERO, GX_CC_ONE, k ? GX_CC_CPREV : GX_CC_ZERO);      // prev + (tags > 0 ? 255 : 0), clamped
		GX_SetTevColorOp(stage, op, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
		GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	GX_SetNumTevStages((u8)ns);
	static const float xy[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
	for (int j = 0; j < 4; ++j) {
		GX_Position3f32(xy[j][0] * kScreenW, xy[j][1] * kScreenH, 0);
		GX_TexCoord2f32(xy[j][0], xy[j][1]);
	}
	GX_End();
}

// gxOldDraws() & kGxOldShadowFull: the whole screen for every one.
static GxDs3dRect gxDs3dTagRect(const GxDs3dTagRun &run)
{
	if (gxOldDraws() & kGxOldShadowFull) return kRectAll;
	const float b[4] = { (float)run.x0, (float)run.y0, (float)run.x1, (float)run.y1 };
	return gxDs3dRectOf(b, 2.0f);
}

// Steps 1-3 of the section comment for tagged run r; leaves c forcing a full rebind.
static void gxDs3dTagRunPrepass(GxDs3dFastCtx &c, int r)
{
	const GxDs3dTagRun &run = s_tagRuns[r];
	const bool next = r < s_tagRunCount && s_tagRuns[r + 1].chain;   // another segment follows: it needs the mask
	c.tagSeg = run.chain ? c.tagSeg + 1 : 0;
	const bool again = c.tagSeg > 253;   // out of numbers: what is stamped becomes 255, as a carried range's
	const GxDs3dRect q = gxDs3dTagRect(again ? s_tagRuns[gxDs3dTagRunHead(r)] : run);
	GXDS3D_PASS(kPpTag);
#ifdef DSA_GXGEOM_PASSSTATS
	++s_ppTag[0]; s_ppTag[1] += q.w * q.h;
#endif
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDs3dTagCopyRect(s_tagSaveBuf, GX_TF_RGBA8, q);
	gxDs3dScissor(q);
	gxDs3dIntPassBegin();
	gxDs3dTagScreenQuad(NULL);

	c.first = true; c.haveLast = false; c.curMtx = -1; c.blendOn = false; c.tagMode = -1;
	c.tagTwo = run.count > 255;
	c.tagCarry = run.c0 >= 0 || run.chain;
	GX_SetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	c.blendOn = true;   // i.e. "blend state owned here": gxDs3dFastPoly must not turn it on
	if (again) {
		c.tagSeg = 0;
		GX_PixModeSync();
		GX_InvalidateTexAll();
		gxDs3dTagScreenQuad(&s_tagCarryTex, 0, 0.0f, 255, false, true);
		gxDs3dTagCopyRect(s_tagCarryBuf, GX_CTF_R8, q);
		gxDs3dTagScreenQuad(NULL);
	} else if (!run.chain && !c.tagCarry) {
		if (next) gxDs3dTagCopyRect(s_tagCarryBuf, GX_CTF_R8, q);   // (nothing stamped yet: the zeros just drawn)
	} else if (!run.chain) {
		// The stamp mask: the range in order, the last passing fragment's colour stays.
		c.carryMask = true;
		const int id = gxDs3dPolyId(gfx3d.polylist->list[gfx3d.indexlist[run.n0]]);
		for (int n = run.c0; n < run.n0; ++n) {
			const int i = gfx3d.indexlist[n];
			POLY &pq = gfx3d.polylist->list[i];
			if (!pq.isTranslucent() || gxDs3dShadowMask(pq) || gxDs3dSolid(pq)) continue;   // masks never stamp, nor do solid ones
			const int slot = s_planSlot[i];
			if (slot) {
				const GxDs3dPlanPoly &e = s_planPoly[slot - 1];
				if (!e.sh) continue;   // culled / off screen: no fragment
				const GxDs3dTransShape &b = s_planSh[e.sh - 1];
				if (b.x1 < run.x0 || b.x0 > run.x1 || b.y1 < run.y0 || b.y0 > run.y1) continue;   // never read
			}
			const int tg = gxDs3dPolyId(pq) == id ? -255 : -256;
			if (gxDs3dShadowDraw(pq)) {
				// with its group's stencil (kept by its prepass, gxDs3dCarryShadowKeep)
				const int g = gxDs3dShadowGroupOf(n);
				if (g < 0 || s_shKeep[g] < 0 || !s_shKeepBuf[(int)s_shKeep[g]]) continue;   // (unreachable)
				GX_LoadTexObj(&s_shKeepTex[(int)s_shKeep[g]], GX_TEXMAP4);
				c.shTest = true;
				gxDs3dFastPoly(c, pq, tg);
				c.shTest = false;
				continue;
			}
			gxDs3dFastPoly(c, pq, tg);
		}
		c.carryMask = false;
		gxDs3dTagCopyRect(s_tagCarryBuf, GX_CTF_R8, q);
		gxDs3dTagScreenQuad(NULL);
	}
	if (c.tagCarry) { c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1; }
#ifdef DSA_GXGEOM_MUTATE_TAGFWD
	for (int n = run.n0; n <= run.n1; ++n) {   // mutation: the LAST winning polygon keeps the pixel
#else
	for (int n = run.n1; n >= run.n0; --n) {
#endif
		const int i = gfx3d.indexlist[n];
		if (s_tagRun[i] == r) gxDs3dFastPoly(c, gfx3d.polylist->list[i], -(int)s_tagIdx[i]);
	}
	gxDs3dTagCopyRect(s_tagLoBuf, GX_CTF_R8, q);
	if (c.tagTwo) gxDs3dTagCopyRect(s_tagHiBuf, GX_CTF_B8, q);
	GX_PixModeSync();
	GX_InvalidateTexAll();
	if (next) {
		gxDs3dTagChainMask(c.tagTwo, (u8)(254 - c.tagSeg));
		c.kOk = 0;
		gxDs3dTagCopyRect(s_tagCarryBuf, GX_CTF_R8, q);
		GX_PixModeSync();
		GX_InvalidateTexAll();
	}
	gxDs3dIntPassEnd();
	gxDs3dTagScreenQuad(&s_tagSaveTex);
	gxDs3dScissor(kRectAll);
	GX_LoadTexObj(&s_tagLoTex, GX_TEXMAP1);
	GX_LoadTexObj(&s_tagHiTex, GX_TEXMAP2);
	if (c.tagCarry) GX_LoadTexObj(&s_tagCarryTex, GX_TEXMAP6);

	c.first = true; c.haveLast = false; c.curMtx = -1; c.blendOn = false; c.tagMode = -1;
}

// Shadow volumes, the opaque-ID texture (see the shadow section), at indexlist position s_shIdAt.
// Task gxfast-perf: the ID pass's cull without gxDs3dShadowPolyBox's divides. False only if
// every vertex (all w > 0) lies past one edge of s_shBox widened by 2 px, compared in clip
// space: x = (cx + w) / 2w * W + vx < L  <=>  (cx + w) * W < (L - vx) * 2w. Such a polygon
// (and whatever the clipper makes of it: the hull projects convexly) covers no pixel the
// shadow draws read the ID texture at. Conservative: a polygon drawn needlessly just writes
// its own correct ID outside the box.
static bool gxDs3dShadowPolyMayHit(const POLY &p)
{
	VIEWPORT vp;
	vp.decode(p.viewport);
	const float W = (float)vp.width, H = (float)vp.height;
	const float lx = s_shBox[0] * (1.0f / 16.0f) - 2.0f - (float)vp.x;
	const float rx = s_shBox[2] * (1.0f / 16.0f) + 2.0f - (float)vp.x;
	// y = 192 - ((cy + w) / 2w * H + vy): y < T  <=>  (cy + w) * H > (192 - vy - T) * 2w
	const float ty = (float)kScreenH - (float)vp.y - (s_shBox[1] * (1.0f / 16.0f) - 2.0f);
	const float by = (float)kScreenH - (float)vp.y - (s_shBox[3] * (1.0f / 16.0f) + 2.0f);
	const int n = p.type;
	int l = 0, r = 0, t = 0, b = 0;
	for (int j = 0; j < n; ++j) {
		const VERT &v = gfx3d.vertlist->list[p.vertIndexes[j]];
		const float w = v.coord[3];
		if (!(w > 0.0f)) return true;
		const float sx = (v.coord[0] + w) * W, sy = (v.coord[1] + w) * H, w2 = 2.0f * w;
		l += sx < lx * w2;
		r += sx > rx * w2;
		t += sy > ty * w2;
		b += sy < by * w2;
	}
	return l != n && r != n && t != n && b != n;
}

// base: the opaque polygons' IDs from the EFB alpha (s_shIdFromA, in its id << 2 | id >> 4 form), over
// which only the translucent polygons are drawn.
static void gxDs3dShadowIdPass(GxDs3dFastCtx &c, GXTexObj *base = NULL)
{
	GXDS3D_PASS(kPpIdPoly);
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	const GxDs3dRect &q = s_shIdRect;
	gxDs3dTagCopyRect(s_tagSaveBuf, GX_TF_RGBA8, q);
	gxDs3dScissor(q);
	gxDs3dIntPassBegin();
	if (base) gxDs3dTagScreenQuad(base);
	else gxDs3dTagScreenQuad(NULL, (u8)(((gfx3d_rasterClearColor() >> 24) & 0x3F) + 1));
	c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1;
	c.blendOn = true;   // blend off (the screen quad's), owned here
	GX_SetZMode(GX_TRUE, GX_EQUAL, GX_FALSE);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);   // the opaque draw's (texel alpha 0)
	c.shIdPass = true;
	for (int n = s_shIdAt - 1; n >= (base ? s_gateNOpq : 0); --n) {
		POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
		const bool trans = p.isTranslucent();
		if ((trans && !gxDs3dShadowA31(p)) || gxDs3dShadowMask(p)) continue;   // (opaque-list masks: Task shadow-cases)
		// The main pass's outline of it (1/16 px, truncated: 2 px margin), else the clip-space test.
		const int st = s_shRec ? s_shBoxState[&p - gfx3d.polylist->list] : kShBoxUnknown;
		if (st == kShBoxNone) continue;   // culled / clipped away (or can't reach s_shBox): draws nothing here either
		if (st == kShBoxNear) {
			// (the main pass's gxDs3dShadowPolyMayHit, Task rec-prep-opt)
		} else if (st == kShBoxDraws) {
			const float *b = s_shPolyBox[&p - gfx3d.polylist->list];
			if (b[2] + 32.0f < s_shBox[0] || b[0] - 32.0f > s_shBox[2] || b[3] + 32.0f < s_shBox[1] || b[1] - 32.0f > s_shBox[3]) continue;
		} else if (!gxDs3dShadowPolyMayHit(p)) continue;
		if (!trans) GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);   // after a translucent one's
		const int id = base ? gxDs3dIdTest(gxDs3dPolyId(p)) : gxDs3dPolyId(p);   // (+ 256: a tag of 0 would be a plain draw; only the low byte is written)
		gxDs3dFastPolyRun(c, n, -1, -1, base ? -(256 + ((id << 2) | (id >> 4))) : -(id + 1));
		n -= c.bTook;
	}
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	if (!base) gxDs3dLaneDraw(c, kLaneId);   // Task ge-lane: drawn first in the main pass, so last here
	c.shIdPass = false;
#ifndef DSA_GXGEOM_MUTATE_SHBOX
	s_shRec = false;   // (Task rec-prep-opt: nothing reads a later polygon's entry)
#endif
	gxDs3dTagCopyRect(s_shIdBuf, GX_CTF_R8, q);
	GX_PixModeSync();
	GX_InvalidateTexAll();
	gxDs3dIntPassEnd();
	gxDs3dTagScreenQuad(&s_tagSaveTex);
	gxDs3dScissor(kRectAll);
	GX_LoadTexObj(&s_shIdTex, GX_TEXMAP5);
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);   // (an opaque-list polygon next, Task shadow-cases)
	c.first = true; c.haveLast = false; c.curMtx = -1; c.blendOn = false; c.tagMode = -1;
#ifndef DSA_GXGEOM_MUTATE_SHNOID
	c.shId = true;   // (mutation: no opaque-ID test, must fail a3_c53)
#endif
}

// Task transclear-fogsh: the fog pass's unfogged-pixel mask (s_fogRMask). The CPU leaves a pixel
// unfogged when its last opaque write came from a polygon without POLYGON_ATTR bit 15, whatever
// translucent fragments blend over it later (rasterize.cpp ANDs their flags in). Right after the
// opaque polygons (the depth buffer then holds theirs), those polygons are drawn again with
// GX_EQUAL depth, no Z write, colour 1 over a cleared EFB (an integer pass like the ID pass:
// colour saved and restored), and R is copied out as an I8 mask that gxDs3dApplyFogFast reads.
// It replaces redrawing them over the fogged result, which also overwrote the translucent
// polygons blended over them (Spirit Tracks' sea). Not exact where a later translucent depth
// write moves the surface (as before). Translucent polygons without bit 15 are then drawn into the
// mask as well (from indexlist position n0, against the opaque polygons' depth): the CPU ANDs a
// translucent fragment's fog flag into the pixel's (NSMB's black end-of-level wipe, which the fog
// turned red). Shadow polygons without it stay fogged, and a fogged alpha-31 texel over an unfogged
// translucent polygon doesn't bring the fog back. -DDSA_GXGEOM_MUTATE_FOGREDRAW: the redraw.
static void *s_fogRBuf = nullptr;
static GXTexObj s_fogRTex;
static bool s_fogRMask = false;   // this recording built the mask (gxDs3dApplyFogFast tests it)

static bool gxDs3dFogRBuffer()
{
	if (s_fogRBuf) return true;
	const u32 ib = gxDs3dScreenBytes(1);
	s_fogRBuf = memalign(32, ib);
	if (!s_fogRBuf) return false;
	DCInvalidateRange(s_fogRBuf, ib);
	gxDs3dScreenTex(&s_fogRTex, s_fogRBuf, GX_TF_I8);
	return true;
}

// The translucent polygons without fog (from indexlist position n0), depth test as they draw, no write.
// gxDs3dFastPoly sets their Z mode and alpha compare.
static void gxDs3dFogMaskTrans(GxDs3dFastCtx &c, int n0)
{
	c.fogMask = true;
	for (int n = (gxOldDraws() & kGxOldFogMask) ? gfx3d.polylist->count : n0; n < gfx3d.polylist->count; ++n) {
		POLY &p = gfx3d.polylist->list[gfx3d.indexlist[n]];
		if ((p.polyAttr & 0x8000) || gxDs3dPolyMode(p) == 3 || !p.isTranslucent()) continue;
		gxDs3dFastPoly(c, p, -1);
	}
	c.fogMask = false;
	if (s_lnLate) {   // (the late lane runs without fog, the same way)
		GX_SetZMode(GX_TRUE, GX_LESS, GX_FALSE);
		GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
		c.first = true; c.tagMode = -1;
		gxDs3dLaneDraw(c, kLaneFogMask, 1);
	}
}

static void gxDs3dFogRedrawMask(GxDs3dFastCtx &c, int n0)
{
	GXDS3D_PASS(kPpFogPoly);
	if (!gxDs3dFogRBuffer() || !gxDs3dTagBuffers()) return;
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDs3dTagCopy(s_tagSaveBuf, GX_TF_RGBA8);
	gxDs3dIntPassBegin();
	gxDs3dTagScreenQuad(NULL);
	// No opaque polygon with fog on (NSMB): the mask is every pixel they drew, one quad behind the Z
	// test instead of all of them again (the fog pass itself leaves out what is within gxDs3dFogQuadZ's
	// 16 steps of the clear depth). gxOldDraws() & kGxOldFogPolys: the polygons.
	const bool all = !s_gateFogOpq && s_fogMask == kFogMaskGeom && !(gxOldDraws() & kGxOldFogPolys);
	if (all) gxDs3dTagScreenQuad(NULL, 1, gxDs3dFogQuadZ(gxDs3dClearZ()));
	c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1;
	c.blendOn = true;   // blend off (the screen quad's), owned here
	c.zEqBase = true;
	GX_SetZMode(GX_TRUE, GX_EQUAL, GX_FALSE);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	for (int n = all ? gfx3d.polylist->count : 0; n < gfx3d.polylist->count; ++n) {
		gxDs3dPfIdx(n, gfx3d.polylist->count, kPfVerts | kPfMtx, c.vis, kVisFogRedraw);
		const int i = gfx3d.indexlist[n];
		if (c.vis) {
			if (!(c.vis[i] & kVisFogRedraw)) continue;
			if (c.vis[i] & kVisCull) continue;   // draws nothing
			gxDs3dFastPoly(c, gfx3d.polylist->list[i], -1);
			continue;
		}
		POLY &p = gfx3d.polylist->list[i];
		if ((p.polyAttr & 0x8000) || p.isTranslucent() || gxDs3dPolyMode(p) == 3) continue;
		gxDs3dFastPoly(c, p, -1);
	}
	if (!all) gxDs3dLaneDraw(c, kLaneFogMask, 0);   // Task ge-lane
	c.zEqBase = false;
	gxDs3dFogMaskTrans(c, n0);
	gxDs3dTagCopy(s_fogRBuf, GX_CTF_R8);
	GX_PixModeSync();
	GX_InvalidateTexAll();
	gxDs3dIntPassEnd();
	gxDs3dTagScreenQuad(&s_tagSaveTex);
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	c.first = true; c.haveLast = false; c.curMtx = -1; c.blendOn = false; c.tagMode = -1;
	s_fogRMask = true;
}

static inline bool gxDs3dRectMeet(const GxDs3dRect &a, const GxDs3dRect &b) { return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h; }
static inline bool gxDs3dRectIn(const GxDs3dRect &a, const GxDs3dRect &b) { return a.x >= b.x && a.y >= b.y && a.x + a.w <= b.x + b.w && a.y + a.h <= b.y + b.h; }

static inline int gxDs3dMax3(int a, int b, int c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }
static inline int gxDs3dMin3(int a, int b, int c) { return a < b ? (a < c ? a : c) : (b < c ? b : c); }

// The counter's start in q: 0, or what an earlier count kept.
static void gxDs3dShadowCntStart(const GxDs3dRect &q)
{
	int from = -1;   // the last one that covers q whole
	for (int k = 0; k < s_shCntN; ++k) if (gxDs3dRectIn(q, s_shCntRect[k])) from = k;
	if (from < 0) { gxDs3dScissor(q); gxDs3dTagScreenQuad(NULL); from = 0; }
	for (int k = from; k < s_shCntN; ++k) {
		const GxDs3dRect &h = s_shCntRect[k];
		if (!gxDs3dRectMeet(q, h)) continue;
		const int x0 = h.x > q.x ? h.x : q.x, y0 = h.y > q.y ? h.y : q.y;
		const int x1 = h.x + h.w < q.x + q.w ? h.x + h.w : q.x + q.w, y1 = h.y + h.h < q.y + q.h ? h.y + h.h : q.y + q.h;
		const GxDs3dRect i = { (u16)x0, (u16)y0, (u16)(x1 - x0), (u16)(y1 - y0) };
		gxDs3dScissor(i);
		gxDs3dTagScreenQuad(&s_shCntTex);
	}
}

// Takes the marks of earlier runs out of the counter in the box of group g (GxDs3dShGroup::strip): what
// gxDs3dShadowCntStart drew there again, more than 64 as 128 less. in: the pixels that are saved.
static void gxDs3dShadowStrip(const GxDs3dShGroup &g, const GxDs3dRect &in, bool each)
{
	// (its draws' pixels, a margin of 1 as in the conflict test; not on tile borders: another group's marks may be next to it)
	const int bx0 = (int)gxDs3dClampF(g.sbox[0] * (1.0f / 16.0f) - 1.0f, kScreenW), by0 = (int)gxDs3dClampF(g.sbox[1] * (1.0f / 16.0f) - 1.0f, kScreenH);
	const int bx1 = (int)gxDs3dClampF(g.sbox[2] * (1.0f / 16.0f) + 2.0f, kScreenW), by1 = (int)gxDs3dClampF(g.sbox[3] * (1.0f / 16.0f) + 2.0f, kScreenH);
	for (int k = 0; k < (each ? 1 : s_shCntN); ++k) {
		const GxDs3dRect &h = each ? in : s_shCntRect[k];
		const int x0 = gxDs3dMax3(bx0, in.x, h.x), y0 = gxDs3dMax3(by0, in.y, h.y);
		const int x1 = gxDs3dMin3(bx1, in.x + in.w, h.x + h.w), y1 = gxDs3dMin3(by1, in.y + in.h, h.y + h.h);
		if (x0 >= x1 || y0 >= y1) continue;
		const GxDs3dRect i = { (u16)x0, (u16)y0, (u16)(x1 - x0), (u16)(y1 - y0) };
		gxDs3dScissor(i);
		gxDs3dTagScreenQuad(&s_shCntTex, 0, 0.0f, 255, true);
	}
}

// Steps 1-3 of the shadow section for the groups of one level from group gi to ge (gxDs3dShadowRects); leaves
// c forcing a full rebind. cntValid (s_shEach): an earlier group left a counter in s_shCntBuf.
static void gxDs3dShadowPrepass(GxDs3dFastCtx &c, int gi, int ge, int level, bool &cntValid)
{
	const GxDs3dShGroup &g = s_shGroups[gi];
	// The rectangles, put together where one around both is hardly larger than the two (a rectangle costs
	// three copies and two quads of its own: kGlue pixels' worth, a guess).
	enum { kMaxR = 8, kGlue = 1024 };
	GxDs3dRect q[kMaxR];
	bool qk[kMaxR];   // keep
	int nq = 0;
	bool draws = false, mark = false, keep = false;
	#define SHGROUPS(k) for (int k = gi; k < ge; ++k) if (s_shEach || (s_shGroups[k].level == level && s_shGroups[k].rect.w))
	if (s_shEach) { q[0] = s_shRect; qk[0] = g.keep; nq = 1; }
	SHGROUPS(k) {
		const GxDs3dShGroup &h = s_shGroups[k];
		draws |= h.d1 > h.d0; mark |= h.mark && h.keep; keep |= h.keep;
		if (s_shEach) continue;
		GxDs3dRect a = h.rect;
		bool ak = h.keep;
		for (int i = 0; i < nq;) {
			const int x0 = a.x < q[i].x ? a.x : q[i].x, y0 = a.y < q[i].y ? a.y : q[i].y;
			const int x1 = a.x + a.w > q[i].x + q[i].w ? a.x + a.w : q[i].x + q[i].w, y1 = a.y + a.h > q[i].y + q[i].h ? a.y + a.h : q[i].y + q[i].h;
			if ((x1 - x0) * (y1 - y0) > a.w * a.h + q[i].w * q[i].h + kGlue && nq < kMaxR) { ++i; continue; }
			a.x = (u16)x0; a.y = (u16)y0; a.w = (u16)(x1 - x0); a.h = (u16)(y1 - y0);
			ak |= qk[i];
			--nq;
			q[i] = q[nq]; qk[i] = qk[nq];
			i = 0;
		}
		q[nq] = a; qk[nq++] = ak;
	}
	if (!nq) return;
	GXDS3D_PASS(kPpShCount);
#ifdef DSA_GXGEOM_PASSSTATS
	++s_ppSh[0]; for (int i = 0; i < nq; ++i) s_ppSh[1] += q[i].w * q[i].h;
#endif
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	for (int i = 0; i < nq; ++i) gxDs3dTagCopyRect(s_tagSaveBuf, GX_TF_RGBA8, q[i]);
	gxDs3dIntPassBegin();
	if (!s_shEach) {
		if (s_shCntN) GX_InvalidateTexAll();
		for (int i = 0; i < nq; ++i) gxDs3dShadowCntStart(q[i]);
#ifndef DSA_GXGEOM_MUTATE_SHNOSTRIP   // mutation: the marks stay for everyone
		SHGROUPS(k) if (s_shGroups[k].strip) gxDs3dShadowStrip(s_shGroups[k], s_shGroups[k].rect, false);
#endif
	} else {
		gxDs3dScissor(q[0]);
		if (cntValid) {
			GX_InvalidateTexAll();
			gxDs3dTagScreenQuad(&s_shCntTex);
			if (g.strip) { gxDs3dShadowStrip(g, q[0], true); gxDs3dScissor(q[0]); }
		} else {
			gxDs3dTagScreenQuad(NULL);
		}
	}
	// A group is drawn in the rectangle around its own: what is outside of all is not saved.
	int at = s_shEach ? 0 : -1;
	#define SHSCISSOR(k) do { if (!s_shEach && (at < 0 || !gxDs3dRectIn(s_shGroups[k].rect, q[at]))) { \
		for (at = 0; !gxDs3dRectIn(s_shGroups[k].rect, q[at]);) ++at; gxDs3dScissor(q[at]); } } while (0)
	c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1;
	c.blendOn = true;
	c.shCount = true;
	GX_SetZMode(GX_TRUE, GX_LESS, GX_FALSE);
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_ONE, GX_BL_ONE, GX_LO_CLEAR);
#ifdef DSA_GXGEOM_MUTATE_SHNOMASK
	if (0)   // mutation: masks never count, must fail a3_c51
#endif
	SHGROUPS(k) {
		if (s_shGroups[k].m0 < s_shGroups[k].m1) SHSCISSOR(k);
		for (int n = s_shGroups[k].m0; n < s_shGroups[k].m1; n += 1 + c.bTook) gxDs3dFastPolyRun(c, n, s_shGroups[k].m1, 1, -1);
	}
#ifndef DSA_GXGEOM_MUTATE_SHNOPRE   // mutation: the plain polygons leave no mark
	// Task mkds-shpre: +128 where the plain polygons in front of a marked run pass depth and alpha
	// (their real draws' tests, textures and all): the CPU has stamped their ID there.
	SHGROUPS(k) {
		const int m = s_shGroups[k].pre;
		if (m < 0) continue;
		SHSCISSOR(k);
		for (int n = s_shMarkPre[m]; n < s_shMarkN0[m]; ++n) {
			POLY &pp = gfx3d.polylist->list[gfx3d.indexlist[n]];
			if (!pp.isTranslucent() || gxDs3dShadowMask(pp) || !gxDs3dTransDraws(pp)) continue;
			c.shCount = false;
			c.carryMask = true;   // (a depth-writing one's own depth is there already: less or equal)
			gxDs3dFastPoly(c, pp, -128);
			c.carryMask = false;
			c.shCount = true;
		}
		GX_SetZMode(GX_TRUE, GX_LESS, GX_FALSE);   // (the count's own, as before the loop)
		GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
		c.first = true; c.tagMode = -1;
	}
#endif
	// s: the run's tag buffer, unless a tagged run goes on past this group (ownS)
	GXTexObj *const sTex = g.ownS ? &s_shSTex : &s_tagLoTex;
	if (draws) {
		for (int i = 0; i < nq; ++i) gxDs3dTagCopyRect(g.ownS ? s_shSBuf : s_tagLoBuf, GX_CTF_R8, q[i]);
		if (s_shKeepCount && s_shKeep[gi] >= 0)   // a carried range reads it
			for (int i = 0; i < nq; ++i) gxDs3dTagCopyRect(s_shKeepBuf[(int)s_shKeep[gi]], GX_CTF_R8, q[i]);
		GX_SetBlendMode(GX_BM_SUBTRACT, GX_BL_ONE, GX_BL_ONE, GX_LO_CLEAR);
		SHGROUPS(k) {
			if (!s_shEach && !s_shGroups[k].keep) continue;   // (nobody looks)
			if (s_shGroups[k].d0 < s_shGroups[k].d1) SHSCISSOR(k);
			for (int n = s_shGroups[k].d0; n < s_shGroups[k].d1; n += 1 + c.bTook) gxDs3dFastPolyRun(c, n, s_shGroups[k].d1, 1, -1);
		}
	}
	if (mark && draws) {
		// Task shadow-gate: +128 in the counter where a draw of this group shades (its
		// stencil and opaque-ID tests pass), so later draws of the run are rejected there
		// (the CPU: translucent-ID rule). Inexact only past 127 later masks on such a pixel.
		GX_PixModeSync();
		GX_InvalidateTexAll();
		GX_LoadTexObj(sTex, GX_TEXMAP4);
		GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_CLEAR);
		c.shTest = true;
		SHGROUPS(k) {
			const GxDs3dShGroup &h = s_shGroups[k];
			if (!h.mark || !h.keep) continue;
			SHSCISSOR(k);
			// only the marked run's draws (Task shadow-cases; the span's others shade nothing)
			const int r0 = s_shMarkN0[h.markRun], r1 = s_shMarkN1[h.markRun];
			for (int n = h.d0 > r0 ? h.d0 : r0; n < h.d1 && n <= r1; ++n) {
				POLY &sp = gfx3d.polylist->list[gfx3d.indexlist[n]];
				if (gxDs3dTransDraws(sp)) gxDs3dFastPoly(c, sp, -128);
			}
		}
		c.shTest = false;
	}
	for (int i = 0; i < nq; ++i) {
		if (!qk[i]) continue;
		gxDs3dTagCopyRect(s_shCntBuf, GX_CTF_R8, q[i]);
		if (!s_shEach) s_shCntRect[s_shCntN++] = q[i];   // (at most one a group)
		cntValid = true;
	}
	c.shCount = false;
	GX_PixModeSync();
	GX_InvalidateTexAll();
	gxDs3dIntPassEnd();
	for (int i = 0; i < nq; ++i) {
		if (nq > 1 || at) gxDs3dScissor(q[i]);
		gxDs3dTagScreenQuad(&s_tagSaveTex);
	}
	gxDs3dScissor(kRectAll);
	GX_LoadTexObj(sTex, GX_TEXMAP4);
	// an opaque-list draw sets neither (Task shadow-cases; translucent ones set their own)
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	c.first = true; c.haveLast = false; c.curMtx = -1; c.blendOn = false; c.tagMode = -1;
	#undef SHSCISSOR
	#undef SHGROUPS
}

// Step 4: the draws of indexlist positions n to before end, never in a tagged run (gxDs3dShadowPlan).
static inline void gxDs3dShadowDraws(GxDs3dFastCtx &c, int n, int end)
{
	c.shTest = true;
	GXDS3D_PASS(kPpShDraw);
	for (; n < end; n += 1 + c.bTook) {
		if (c.edge) gxDs3dEdgeId(c, gxDs3dIdDraw(gfx3d.polylist->list[gfx3d.indexlist[n]].polyAttr));
		gxDs3dFastPolyRun(c, n, end, 1, 0);
	}
	c.shTest = false;
}

// A section of groups (gxDs3dShadowRects), from group gi on.
static void gxDs3dShadowSection(GxDs3dFastCtx &c, int gi)
{
	const int e = s_shGroups[gi].end;
	bool cv = false;
	for (int level = 0, left = e - gi; left; ++level) {
		gxDs3dEdgeId(c, -1);
		gxDs3dShadowPrepass(c, gi, e, level, cv);
		for (int k = gi; k < e; ++k) {
			const GxDs3dShGroup &g = s_shGroups[k];
			if (g.level != level) continue;
			--left;
			if (g.rect.w) gxDs3dShadowDraws(c, g.d0, g.d1);
		}
	}
}

#ifdef DSA_GXGEOM_PASSSTATS
// Lane runs by what could be left out ("g3scan", per recorded pass): wholly outside one clip plane, all
// polygons facing away, ID one of the shadow draws', screen box meeting the draws' box; slots; formats.
static void gxPpLaneScan()
{
	static u32 n, runs, vtx, offR, offV, backR, backV, triAll, triBack, triOff, s1R, s1V, s8R, sXR, sXV, tex, fmt[4], shF, idR, idV, bxR, bxV, bothR, bothV, npR, slots, ibR, ibV;
	const GeLaneRun *lr; const GeLaneVtx *lv;
	const int nlr = gfx3d_laneRuns(gfx3d.polylist, &lr, &lv);
	const POLYMTX *const mtx = gfx3d.polylist->mtx;
	u64 dIds = 0;
	const bool sh = s_shGroupCount > 0 && s_shIdAt >= 0;
	if (sh) for (int k = 0; k < s_shGroupCount; ++k) for (int q = s_shGroups[k].d0; q < s_shGroups[k].d1; ++q) dIds |= 1ull << gxDs3dPolyId(gfx3d.polylist->list[gfx3d.indexlist[q]]);
	shF += sh;
	int prev = -1;
	for (int k = 0; k < nlr; ++k) {
		const GeLaneRun &r = lr[k];
		const u32 cm = (r.polyAttr >> 6) & 3;
		if (!r.npolys || !cm) { ++npR; continue; }
		const int nv = gxDs3dLaneVertCount(r);
		++runs; vtx += nv; ++fmt[r.fmt & 3]; tex += ((r.texParam >> 26) & 7) != 0;
		const int ns = r.slotHi - r.slotLo + 1;
		if (ns == 1) { ++s1R; s1V += nv; } else if (ns <= 8) ++s8R; else { ++sXR; sXV += nv; }
		slots += ns - (r.slotLo == prev); prev = r.slotHi;
		static float (*sc)[4]; if (!sc) sc = (float (*)[4])memalign(32, 4096 * 16);
		u32 a = 63; float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f; bool eye = false;
		for (int j = 0; j < nv && j < 4096; ++j) {
			const GeLaneVtx &e = lv[r.v0 + j];
			float o[4] = { (s16)e.x / 4096.0f, (s16)e.y / 4096.0f, (s16)e.z / 4096.0f, 1.0f }, m[4], *c = sc[j];
			const float *M = mtx[e.slot].mv, *P = mtx[e.slot].proj;
			for (int i = 0; i < 4; ++i) m[i] = M[i] * o[0] + M[4 + i] * o[1] + M[8 + i] * o[2] + M[12 + i];
			for (int i = 0; i < 4; ++i) c[i] = P[i] * m[0] + P[4 + i] * m[1] + P[8 + i] * m[2] + P[12 + i] * m[3];
			a &= (c[0] < -c[3]) | (c[0] > c[3]) << 1 | (c[1] < -c[3]) << 2 | (c[1] > c[3]) << 3 | (c[2] < -c[3]) << 4 | (c[2] > c[3]) << 5;
			if (c[3] <= 0) { eye = true; continue; }
			const float x = (c[0] / c[3] + 1) * 128, y = 192 - (c[1] / c[3] + 1) * 96;
			x0 = fminf(x0, x); x1 = fmaxf(x1, x); y0 = fminf(y0, y); y1 = fmaxf(y1, y);
		}
		int nb = 0, nt = 0;
		for (int i = 0; i < r.npolys; ++i) {
			int v[4]; const int n = gxDs3dLanePolyVerts(r.fmt, i, v);
			const float *A = sc[v[0]], *B = sc[v[1]], *C = sc[v[2]];
			const float det = A[0] * (B[1] * C[3] - C[1] * B[3]) - A[1] * (B[0] * C[3] - C[0] * B[3]) + A[3] * (B[0] * C[1] - C[0] * B[1]);
			nt += n - 2;
			if ((cm == 1 && det > 0) || (cm == 2 && det < 0) || det == 0) nb += n - 2;
		}
		triAll += nt; triBack += nb;
		if (a) { ++offR; offV += nv; triOff += nt; }
		else if (nb == nt) { ++backR; backV += nv; }
		if (sh) {
			const bool id = (dIds >> ((r.polyAttr >> 24) & 63)) & 1;
			const bool bx = !a && (eye || (x0 * 16 - 32 <= s_shBox[2] && x1 * 16 + 32 >= s_shBox[0] && y0 * 16 - 32 <= s_shBox[3] && y1 * 16 + 32 >= s_shBox[1]));
			if (id) { ++idR; idV += nv; }
			if (bx) { ++bxR; bxV += nv; }
			if (id && bx) { ++bothR; bothV += nv; }
		}
	}
	(void)ibR; (void)ibV;
	if (++n % 50 == 0) {
		const float d = 0.02f;
		harness_profile_emitf("g3scan rec=%u runs=%.1f vtx=%.0f empty=%.1f off=%.1f/%.0f back=%.1f/%.0f tri=%.0f triback=%.0f trioff=%.0f slot1=%.1f/%.0f slot8=%.1f slotX=%.1f/%.0f newslots=%.1f tex=%.1f fmt=%.1f,%.1f,%.1f,%.1f sh=%.2f id=%.1f/%.0f box=%.1f/%.0f idbox=%.1f/%.0f shbox=%.0f,%.0f,%.0f,%.0f",
		                      (unsigned)n, d * runs, d * vtx, d * npR, d * offR, d * offV, d * backR, d * backV, d * triAll, d * triBack, d * triOff, d * s1R, d * s1V, d * s8R, d * sXR, d * sXV, d * slots, d * tex,
		                      d * fmt[0], d * fmt[1], d * fmt[2], d * fmt[3], d * shF, d * idR, d * idV, d * bxR, d * bxV, d * bothR, d * bothV, s_shBox[0] / 16, s_shBox[1] / 16, s_shBox[2] / 16, s_shBox[3] / 16);
		runs = vtx = offR = offV = backR = backV = triAll = triBack = triOff = s1R = s1V = s8R = sXR = sXV = tex = shF = idR = idV = bxR = bxV = bothR = bothV = npR = slots = 0;
		memset(fmt, 0, sizeof(fmt));
	}
}
static void gxPpFrame()
{
	if (s_ppRec && s_ppRec % 50 == 0) {
		const float d = 1.0f / 50.0f;
		for (int k = 0; k < kPpCount; ++k)
			if (s_pp[k].ticks || s_pp[k].prim)
				harness_profile_emitf("g3pass rec=%u %s prim=%.1f tri=%.0f vtx=%.0f bytes=%.0f us=%.1f", (unsigned)s_ppRec, kPpNames[k], d * s_pp[k].prim, d * s_pp[k].tri,
				                      d * s_pp[k].vtx, d * (float)s_pp[k].bytes, d * (float)ticks_to_nanosecs(s_pp[k].ticks) * 1e-3f);
		harness_profile_emitf("g3rect rec=%u groups=%.1f px=%.0f idpx=%.0f tagruns=%.1f tagpx=%.0f", (unsigned)s_ppRec, d * s_ppSh[0], d * s_ppSh[1], d * s_ppSh[2], d * s_ppTag[0], d * s_ppTag[1]);
		memset(s_pp, 0, sizeof(s_pp)); memset(s_ppSh, 0, sizeof(s_ppSh)); memset(s_ppTag, 0, sizeof(s_ppTag));
	}
	++s_ppRec;
	s_ppW = *(vu32 *)0xCC003014 & 0x1FFFFFFF; s_ppT = gettime(); s_ppCur = kPpOther;
	gxPpLaneScan();
}
#endif

// ---------------------------------------------------------------------------------
// Edge marking (DISP3DCNT bit 5; GxFast), after every polygon and before the fog, as melonDS' ScanlineFinalPass and
// rasterize.cpp: a pixel P takes the edge colour of its own polygon ID (EDGE_COLOR[ID >> 3]) when one of its four
// straight neighbours N has another opaque polygon ID and lies behind it.
// The IDs need no pass of their own: the opaque polygons draw into an RGBA6 EFB with their ID as
// the pixel engine's constant alpha (gxDs3dEdgeId), and the alpha is copied out as an I8 texture before
// the first translucent polygon (gxDs3dEdgeCopyId), then set to what the callers expect: 255 under
// geometry, their background's elsewhere (gxDs3dIdLastCopy). The shadow draws' opaque-ID test reads the same texture where it can
// (s_shIdFromA), instead of the replay of the opaque polygons (gxDs3dShadowIdPass).
// gxDs3dEdgePass is one screen quad: the ID image and a copy of the depths (24 bits) are read at P and at each N
// through shifted coordinates and compared in the TEV, and P's ID looks its colour up in a 256 x 4 table through an
// indirect stage.
// Not exact: the DS marks only pixels on their polygon's border (rasterize.cpp has that flag), so where two polygons
// cut through each other, or a texture has holes, there is a line too many (3% of the marked pixels in HeartGold, 7% in
// Spirit Tracks, 15% in Phantom Hourglass, tools/benchmark/results/n46/rules.py); a texel of alpha 31 of a
// translucent polygon keeps the opaque polygon's ID beneath it (but see gxDs3dEdgeSolidFind); the EFB blend may be off by one step.
// Not with a clear image. gxOldDraws() & kGxOldEdge: no outlines, as before.
// ---------------------------------------------------------------------------------
static void *s_edIdBuf = nullptr, *s_edLutBuf = nullptr;
static GXTexObj s_edIdTex, s_edLutTex;
// s_idPair: the ID image through the palettes, as I8 gives them without: the polygon IDs in the EFB alpha's
// form (id << 2 | id >> 4), and 255 = no fog, 0 = fog. The second is of s_fogRBuf's copy when that has the
// marks. TLUT names: 0 is the polygons' textures', 5 the fades' (gx_ds_present.cpp).
static GXTexObj s_edPairIdTex, s_edPairFogTex;
static u16 s_edPairTlut[2][256] ATTRIBUTE_ALIGN(32);
static inline GXTexObj *gxDs3dEdgeIdTex() { return s_idPair ? &s_edPairIdTex : &s_edIdTex; }

static void gxDs3dIdPairViews(bool marks)
{
	for (int k = 0; k < 256; ++k) {   // (k = number << 2 | number >> 4)
		const int id = s_idOf[k >> 2];
		s_edPairTlut[0][k] = (u16)(((id << 2) | (id >> 4)) * 0x0101);
		s_edPairTlut[1][k] = (s_idUnf >> (k >> 2)) & 1 ? 0xFFFF : 0;
	}
	DCFlushRange(s_edPairTlut, sizeof(s_edPairTlut));
	for (int k = 0; k < 2; ++k) {
		GXTexObj *const t = k ? &s_edPairFogTex : &s_edPairIdTex;
		GXTlutObj lut;
		GX_InitTlutObj(&lut, s_edPairTlut[k], GX_TL_IA8, 256);
		gxLoadTlut(&lut, GX_TLUT1 + k);   // (before the texture's load, which takes the format from it)
		GX_InitTexObjCI(t, k && marks ? s_fogRBuf : s_edIdBuf, (u16)(kScreenW * s_sx), (u16)(kScreenH * s_sy), GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, GX_TLUT1 + k);
		GX_InitTexObjFilterMode(t, GX_NEAR, GX_NEAR);
	}
}

static inline u16 gxDs3dEdgeColor(int k) { return T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x330 + k * 2); }

static bool gxDs3dEdgeOn()
{
	if (!gfx3d.enableEdgeMarking || !CommonSettings.GFX3D_EdgeMark || gfx3d.enableClearImage || (gxOldDraws() & kGxOldEdge)) return false;
	for (int k = 0; k < 8; ++k)
		if (gxDs3dEdgeColor(k) != 0x7FFF) return true;   // (0x7FFF: that group marks nothing, as rasterize.cpp)
	return false;
}

static bool gxDs3dEdgeBuffers()
{
	if (s_edIdBuf && s_edLutBuf) return true;
	const u32 ib = gxDs3dScreenBytes(1), lb = GX_GetTexBufferSize(256, 4, GX_TF_RGBA8, GX_FALSE, 0);
	if (!s_edIdBuf) s_edIdBuf = memalign(32, ib);
	if (!s_edLutBuf) s_edLutBuf = memalign(32, lb);
	if (!s_edIdBuf || !s_edLutBuf) return false;
	DCInvalidateRange(s_edIdBuf, ib);
	gxDs3dScreenTex(&s_edIdTex, s_edIdBuf, GX_TF_I8);
	GX_InitTexObj(&s_edLutTex, s_edLutBuf, 256, 4, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_edLutTex, GX_NEAR, GX_NEAR);
	return true;
}

// A screen quad that writes the EFB alpha alone; nearer as gxDs3dTagScreenQuad's.
static void gxDs3dEdgeAlphaQuad(u8 a, float nearer = 0.0f)
{
	GX_SetColorUpdate(GX_FALSE);
	gxDs3dTagScreenQuad(NULL, 0, nearer, a);
	GX_SetColorUpdate(GX_TRUE);
}

// The rear plane's ID, before any polygon, where gxDs3dClearDepth has not written it (a clear image, a rear plane
// at the far plane).
static void gxDs3dEdgeBegin(int id)
{
	gxDs3dEdgeAlphaQuad((u8)((id << 2) | (id >> 4)));
	gxDs3dSetupCommonState();
	gxDs3dLoadScreenOrtho();
}

// The pass's last copy of the EFB alpha. The copy's own clear sets it to a, in place of a screen quad: a copy clears
// only the planes whose update is on (GX_SetColorUpdate, GX_SetAlphaUpdate, GX_SetZMode), so the colours and the depth
// stay. The clear values go back to main.cpp's, which every other copy that clears relies on.
// gxOldDraws() & kGxOldEdgeAlpha: no clear, gxDs3dEdgeCopyId draws the quad.
static void gxDs3dIdLastCopy(void *dst, u8 a)
{
	if (gxOldDraws() & kGxOldEdgeAlpha) { gxDs3dTagCopy(dst, GX_CTF_A8); return; }
	GX_SetColorUpdate(GX_FALSE);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetCopyClear((GXColor){ 0, 0, 0, a }, GX_MAX_Z24);
	gxDs3dTagCopy(dst, GX_CTF_A8, true);
	GX_SetCopyClear((GXColor){ 0, 0, 0, 0 }, GX_MAX_Z24);
	GX_SetColorUpdate(GX_TRUE);
}

// The translucent polygons without fog into the EFB alpha, which still holds the opaque ones' numbers, and a copy of
// it for the fog quads. The alpha alone, as the pixel engine's constant, like the IDs: no save of
// the colours, no other pixel format.
static void gxDs3dFogMarks(GxDs3dFastCtx &c, int n0, u8 a)
{
	GXDS3D_PASS(kPpFogPoly);
	GX_SetColorUpdate(GX_FALSE);
	GX_SetDstAlpha(GX_ENABLE, (kIdNoFog << 2) | (kIdNoFog >> 4));
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1;
	c.blendOn = true;   // blend off, owned here
	gxDs3dFogMaskTrans(c, n0);
	GX_SetDstAlpha(GX_DISABLE, 0);
	GX_SetColorUpdate(GX_TRUE);
	gxDs3dIdLastCopy(s_fogRBuf, a);
	GX_PixModeSync();
	GX_InvalidateTexAll();
}

// The coordinates of the edge quads: n of them, given with each vertex.
static void gxDs3dEdgeTexGens(int n)
{
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GX_SetNumTexGens(n);
	for (int t = 0; t < n; ++t) {
		GX_SetVtxDesc(GX_VA_TEX0 + t, GX_DIRECT);
		GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_TEX0 + t, GX_TEX_ST, GX_F32, 0);
		GX_SetTexCoordGen(GX_TEXCOORD0 + t, GX_TG_MTX2x4, GX_TG_TEX0 + t, GX_IDENTITY);
	}
}

// Pinholes. Where a corner of one polygon lies on the side of its neighbour (HeartGold's ground tiles), the two sides
// miss each other by a few hundredths of a pixel, and GX (a real Wii more often than Dolphin's OpenGL) leaves a pixel
// between them undrawn: a black dot on the ground, and with edge marking an outline around it. The DS draws the pixels
// of both sides, so it has none. In a frame with edge marking: the rear plane gets the ID kIdPinhole, which no
// polygon may have; after the opaque polygons a pixel still of that ID between four others takes the colour and the
// ID of its left neighbour, from a copy of the EFB. The quad is behind the depth test, so where polygons are it costs
// nothing. Its depth stays the rear plane's. gxOldDraws() & kGxOldPinholes: not done.
enum { kIdPinhole = 63 };
static bool s_pinholes = false;
static inline int gxDs3dIdClear() { return gxDs3dIdDraw((gfx3d_rasterClearColor() & 0x3F000000) | 0x8000); }

static void gxDs3dPinholePlan(bool ids)
{
	s_pinholes = false;
	if (!ids || !s_gateEdge || (gxOldDraws() & kGxOldPinholes)) return;
	if (!s_idPair) {   // (s_idPair: that number is kIdNoFog's, which no opaque polygon gets)
		u64 used = s_opIdFog | s_opIdUnf;
		for (int k = 0; k < s_edgeSolids; ++k) used |= 1ull << gxDs3dPolyId(gfx3d.polylist->list[gfx3d.indexlist[s_edgeSolid[k]]]);
		if ((used >> kIdPinhole) & 1) return;
	}
	// Without an opaque background the geometry's pixels are found by their ID afterwards (gxDs3dEdgeCopyId).
	if (gxDs3dIdClear() != kIdPinhole && s_passBgA != 255 && !(s_gateHasTrans && s_transMode == kTransPlain)) return;
	s_pinholes = gxDs3dTagSaveBuffer();
}

static void gxDs3dPinholeFill(GxDs3dFastCtx &c)
{
	gxDs3dEdgeId(c, -1);
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	gxDs3dTagCopy(s_tagSaveBuf, GX_TF_RGBA8);
	GX_PixModeSync();
	GX_InvalidateTexAll();
	gxDs3dLoadScreenOrtho();
	gxDs3dFullViewport();
	GX_SetCullMode(GX_CULL_NONE);
	const float z = gxDs3dFogQuadZ(gxDs3dClearZ());
	gxDs3dZLoc(true);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetNumChans(0);
	gxDs3dEdgeTexGens(4);
	GX_LoadTexObj(&s_tagSaveTex, GX_TEXMAP3);
	// Colour and alpha of the left neighbour; + 255 for each other one of kIdPinhole, clamped: 255 is dropped.
	GX_SetAlphaCompare(GX_NEQUAL, 255, GX_AOP_AND, GX_ALWAYS, 0);
	static const s8 kDir[4][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 } };
	for (int st = GX_TEVSTAGE0; st < GX_TEVSTAGE0 + 4; ++st) {
		const bool first = st == GX_TEVSTAGE0;
		GX_SetTevOrder(st, GX_TEXCOORD0 + (st - GX_TEVSTAGE0), GX_TEXMAP3, GX_COLORNULL);
		GX_SetTevDirect(st);
		GX_SetTevKAlphaSel(st, GX_TEV_KASEL_1);
		GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, first ? GX_CC_TEXC : GX_CC_CPREV);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		if (first) GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
		else       GX_SetTevAlphaIn(st, GX_CA_TEXA, GX_CA_KONST, GX_CA_KONST, GX_CA_APREV);
		GX_SetTevAlphaOp(st, first ? GX_TEV_ADD : GX_TEV_COMP_A8_EQ, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	GX_SetNumTevStages(4);
	const float w = (float)(kScreenW * s_sx), h = (float)(kScreenH * s_sy);
	// Then the rear plane's own ID to the dropped ones.
	for (int pass = 0; pass < (gxDs3dIdClear() == kIdPinhole ? 1 : 2); ++pass) {
		if (pass) {
			GX_SetAlphaCompare(GX_EQUAL, 255, GX_AOP_AND, GX_ALWAYS, 0);
			GX_SetColorUpdate(GX_FALSE);
			gxDs3dEdgeId(c, gxDs3dIdClear());
		}
		GXDS3D_PRIM(2, 4);
		GX_Begin(GX_QUADS, GX_VTXFMT1, 4);
		for (int j = 0; j < 4; ++j) {
			const int x = j == 1 || j == 2, y = j >= 2;
			GX_Position3f32(x * kScreenW, y * kScreenH, z);
			for (int d = 0; d < 4; ++d) GX_TexCoord2f32(x + kDir[d][0] / w, y + kDir[d][1] / h);
		}
		GX_End();
	}
	gxDs3dEdgeId(c, -1);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetNumTevStages(1);
	GX_SetNumTexGens(0);
	GX_SetNumChans(1);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1;
	c.kOk = 0;
}

// Alpha 255 to the pixels that have a polygon (s_pinholes: a filled one still has the rear plane's depth), by the ID image.
static void gxDs3dPinholeAlpha()
{
	gxDs3dLoadScreenOrtho();
	gxDs3dFullViewport();
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetAlphaCompare(GX_NEQUAL, 255, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetNumChans(0);
	gxDs3dEdgeTexGens(1);
	GX_LoadTexObj(&s_edIdTex, GX_TEXMAP3);
	GX_SetNumTevStages(1);
	GX_SetTevDirect(GX_TEVSTAGE0);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP3, GX_COLORNULL);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	GX_SetColorUpdate(GX_FALSE);
	GX_SetDstAlpha(GX_ENABLE, 255);
	GXDS3D_PRIM(2, 4);
	GX_Begin(GX_QUADS, GX_VTXFMT1, 4);
	for (int j = 0; j < 4; ++j) {
		const int x = j == 1 || j == 2, y = j >= 2;
		GX_Position3f32(x * kScreenW, y * kScreenH, 0);
		GX_TexCoord2f32(x, y);
	}
	GX_End();
	GX_SetDstAlpha(GX_DISABLE, 0);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetNumTexGens(0);
	GX_SetNumChans(1);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
}

// s_edgeSolid into the ID image: the EFB alpha of their alpha-31 texels alone, against the opaque polygons' depth. They
// write none themselves (their own draw, GX_LESS, would then fail), so of two with different IDs the later one stays.
static void gxDs3dEdgeSolidDraws(GxDs3dFastCtx &c)
{
	GXDS3D_PASS(kPpEdge);
	gxDs3dEdgeId(c, -1);
	GX_SetColorUpdate(GX_FALSE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1;
	c.blendOn = true;   // blend off, owned here
	c.fogMask = c.idSolid = true;
	for (int k = 0; k < s_edgeSolids; ++k) {
		POLY &p = gfx3d.polylist->list[gfx3d.indexlist[s_edgeSolid[k]]];
		gxDs3dEdgeId(c, gxDs3dIdDraw(p.polyAttr));
		gxDs3dFastPoly(c, p, -1);
	}
	c.fogMask = c.idSolid = false;
	GX_SetColorUpdate(GX_TRUE);
}

// n0: the first translucent polygon's indexlist position.
// Returns true where the rest of the pass writes alpha 255 alone (GX_SetDstAlpha; the caller turns it off): with
// blending over an opaque clear every pixel ends at 255, so no quad has to put back what the blends would leave.
static bool gxDs3dEdgeCopyId(GxDs3dFastCtx &c, int n0)
{
	const bool old = (gxOldDraws() & kGxOldEdgeAlpha) != 0;
	const bool opaque = !old && s_gateHasTrans && s_transMode == kTransPlain, marks = s_idPair && s_gateFogTr;
	const u8 bg = opaque ? 255 : s_passBgA;
	c.edge = false;
	if (s_edgeSolids) gxDs3dEdgeSolidDraws(c);
	if (s_pinholes) gxDs3dPinholeFill(c);
	gxDs3dEdgeId(c, -1);
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	if (marks) gxDs3dTagCopy(s_edIdBuf, GX_CTF_A8);
	else gxDs3dIdLastCopy(s_edIdBuf, bg);
	GX_PixModeSync();
	GX_InvalidateTexAll();
	if (s_idPair) {
		if (marks) gxDs3dFogMarks(c, n0, bg);
		gxDs3dIdPairViews(s_gateFogTr);
	}
	if (old) gxDs3dEdgeAlphaQuad(bg);
	if (bg != 255 && s_pinholes) gxDs3dPinholeAlpha();
	else if (bg != 255) gxDs3dEdgeAlphaQuad(255, gxDs3dFogQuadZ(gxDs3dClearZ()));
	if (opaque) GX_SetDstAlpha(GX_ENABLE, 255);
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	c.first = true; c.haveLast = false; c.curMtx = -1; c.blendOn = false; c.tagMode = -1;
	return opaque;
}

// 256 x 4 RGBA8, texel = the ID (s_idPair: its number) as the alpha copy gives it (id << 2 | id >> 4): the edge colour,
// alpha 17/32 with the DS's antialiasing, else 1, or 0 where the group marks nothing (rasterize.cpp).
// Without depth the old rule's: the 5-bit colour in its 6-bit scale, alpha 128.
static void gxDs3dEdgeLut(bool depth)
{
	const u8 a = !depth ? 128 : gfx3d.enableAntialiasing ? 135 : 255;
	const auto c8 = [depth](u32 c5) -> u8 { return (u8)(depth ? GFX3D_5TO6(c5) << 2 : c5 << 2); };
	u8 *d = (u8 *)s_edLutBuf;
	for (int b = 0; b < 64; ++b, d += 64)
		for (int j = 0; j < 16; ++j) {
			const u16 col = gxDs3dEdgeColor((s_idPair ? s_idOf[b] : b) >> 3);
			d[2 * j] = col == 0x7FFF ? 0 : a;
			d[2 * j + 1] = c8(col & 0x1F);
			d[32 + 2 * j] = c8((col >> 5) & 0x1F);
			d[32 + 2 * j + 1] = c8((col >> 10) & 0x1F);
		}
	DCFlushRange(s_edLutBuf, 256 * 4 * 4);
}

static void gxDs3dEdgePassDepth()
{
	static const s8 kDir[5][2] = { { 0, 0 }, { 0, -1 }, { -1, 0 }, { 1, 0 }, { 0, 1 } };   // P, then the four N
	gxDs3dEdgeTexGens(6);
	GX_LoadTexObj(&s_tagSaveTex, GX_TEXMAP3);
	// The depth's top byte is the texel's R, but the 24-bit compare counts B highest.
	GX_SetTevSwapModeTable(GX_TEV_SWAP3, GX_CH_BLUE, GX_CH_GREEN, GX_CH_RED, GX_CH_ALPHA);
	// S0: A0 = ID(P). S1: C0 = depth(P), PREV = 0. Then two for each N:
	//   A1 = 1 + (ID(N) == A0 ? 255 : 0), unclamped: its low 8 bits, all that input C takes, are 0 for the same ID (not
	//   as a difference: Dolphin's software renderer rounds x - x to -1);
	//   PREV += depth(N) > C0 ? A1 : 0 (the alpha's 24-bit compare takes the colour's inputs A and B).
	// Last: P's colour from the table, alpha = the table's where PREV > 0.
	GX_SetTevColor(GX_TEVREG2, (GXColor){ 0, 0, 0, 1 });
	const int sCol = GX_TEVSTAGE0 + 10;
	for (int st = GX_TEVSTAGE0; st <= sCol; ++st) {
		const int k = st - GX_TEVSTAGE0;
		const bool z = (k & 1) != 0, last = st == sCol;
		GX_SetTevOrder(st, last ? GX_TEXCOORD5 : GX_TEXCOORD0 + k / 2, last ? GX_TEXMAP1 : z ? GX_TEXMAP3 : GX_TEXMAP0, GX_COLORNULL);
		GX_SetTevDirect(st);
		GX_SetTevSwapMode(st, GX_TEV_SWAP0, z ? GX_TEV_SWAP3 : GX_TEV_SWAP0);
		if (k >= 2 && z) {
			GX_SetTevColorIn(st, GX_CC_TEXC, GX_CC_C0, GX_CC_ZERO, GX_CC_ZERO);
			GX_SetTevColorOp(st, GX_TEV_COMP_BGR24_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
			GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1, GX_CA_APREV);
			GX_SetTevAlphaOp(st, GX_TEV_COMP_BGR24_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
			continue;
		}
		GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, last || z ? GX_CC_TEXC : GX_CC_ZERO);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, z ? GX_TEVREG0 : GX_TEVPREV);
		if (last) {
			GX_SetTevAlphaIn(st, GX_CA_APREV, GX_CA_ZERO, GX_CA_TEXA, GX_CA_ZERO);
			GX_SetTevAlphaOp(st, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		} else if (z) {
			GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
			GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		} else {
			GX_SetTevKAlphaSel(st, GX_TEV_KASEL_1);
			GX_SetTevAlphaIn(st, k ? GX_CA_TEXA : GX_CA_ZERO, k ? GX_CA_A0 : GX_CA_ZERO, k ? GX_CA_KONST : GX_CA_ZERO, k ? GX_CA_A2 : GX_CA_TEXA);
			GX_SetTevAlphaOp(st, k ? GX_TEV_COMP_A8_EQ : GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_FALSE, k ? GX_TEVREG1 : GX_TEVREG0);
		}
	}
	GX_SetTevIndirect(sCol, GX_INDTEXSTAGE0, GX_ITF_8, GX_ITB_NONE, GX_ITM_0, GX_ITW_OFF, GX_ITW_OFF, GX_FALSE, GX_FALSE, GX_ITBA_OFF);
	GX_SetNumTevStages(sCol - GX_TEVSTAGE0 + 1);
	GXDS3D_PRIM(2, 4);
	GX_Begin(GX_QUADS, GX_VTXFMT1, 4);
	for (int j = 0; j < 4; ++j) {
		const float x = (j == 1 || j == 2) ? kScreenW : 0, y = j >= 2 ? kScreenH : 0;
		GX_Position3f32(x, y, 0);
		for (int d = 0; d < 5; ++d) GX_TexCoord2f32((x + kDir[d][0]) / kScreenW, (y + kDir[d][1]) / kScreenH);
		GX_TexCoord2f32(0.5f / 256.0f, 0.5f / 4.0f);   // the table's texel 0
	}
	GX_End();
	for (int st = GX_TEVSTAGE0; st < sCol; ++st) GX_SetTevSwapMode(st, GX_TEV_SWAP0, GX_TEV_SWAP0);
	GX_SetTevSwapModeTable(GX_TEV_SWAP3, GX_CH_BLUE, GX_CH_BLUE, GX_CH_BLUE, GX_CH_ALPHA);   // GX_Init's
	GX_SetTevDirect(sCol);
}

// gxOldDraws() & kGxOldEdgeRule (or no memory for the depths): the rule of DeSmuME's rasterizer, by the order of the
// IDs alone. N's colour, half transparent, goes onto P where ID(N) is greater than ID(P), if it is not also greater on
// N's other side. One quad per direction.
static void gxDs3dEdgePassOld()
{
	gxDs3dEdgeTexGens(4);
	// S0: REG0 = ID(N) - 2, which is under ID(N) and over every lower ID (4 and more apart in the alpha's form; ID 0
	// marks nothing). S1: PREV = REG0 > ID(P) ? 1 : 0. S2: PREV where ID(other side) > REG0, that is >= ID(N).
	// S3: N's colour, alpha = the table's * PREV.
	const int stages = 4, sCol = GX_TEVSTAGE0 + stages - 1;
	for (int st = 0; st < stages; ++st) {
		const bool last = st == stages - 1;
		GX_SetTevOrder(GX_TEVSTAGE0 + st, last ? GX_TEXCOORD3 : st >= 2 ? GX_TEXCOORD2 : GX_TEXCOORD0 + st, last ? GX_TEXMAP1 : GX_TEXMAP0, GX_COLORNULL);
		GX_SetTevDirect(GX_TEVSTAGE0 + st);
		GX_SetTevColorIn(GX_TEVSTAGE0 + st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, last ? GX_CC_TEXC : GX_CC_ZERO);
		GX_SetTevColorOp(GX_TEVSTAGE0 + st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	GX_SetTevKColor(GX_KCOLOR1, (GXColor){ 0, 0, 0, 2 });
	GX_SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_K1_A);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_KONST, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
	GX_SetTevKAlphaSel(GX_TEVSTAGE1, GX_TEV_KASEL_1);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_A0, GX_CA_TEXA, GX_CA_KONST, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE2, GX_CA_TEXA, GX_CA_A0, GX_CA_APREV, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE2, GX_TEV_COMP_A8_GT, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevIndirect(sCol, GX_INDTEXSTAGE0, GX_ITF_8, GX_ITB_NONE, GX_ITM_0, GX_ITW_OFF, GX_ITW_OFF, GX_FALSE, GX_FALSE, GX_ITBA_OFF);
	GX_SetTevAlphaIn(sCol, GX_CA_ZERO, GX_CA_TEXA, GX_CA_APREV, GX_CA_ZERO);
	GX_SetTevAlphaOp(sCol, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetNumTevStages((u8)stages);
	static const s8 kDir[4][2] = { { 0, -1 }, { -1, 0 }, { 1, 0 }, { 0, 1 } };   // N - P, in the order N is scanned
	for (int d = 0; d < 4; ++d) {
		const float dx = kDir[d][0], dy = kDir[d][1];
		GXDS3D_PRIM(2, 4);
		GX_Begin(GX_QUADS, GX_VTXFMT1, 4);
		for (int j = 0; j < 4; ++j) {
			const float x = (j == 1 || j == 2) ? kScreenW : 0, y = j >= 2 ? kScreenH : 0;
			GX_Position3f32(x, y, 0);
			GX_TexCoord2f32((x + dx) / kScreenW, (y + dy) / kScreenH);           // N
			GX_TexCoord2f32(x / kScreenW, y / kScreenH);                         // P
			GX_TexCoord2f32((x + 2 * dx) / kScreenW, (y + 2 * dy) / kScreenH);   // N's other side
			GX_TexCoord2f32(0.5f / 256.0f, 0.5f / 4.0f);                         // the table's texel 0
		}
		GX_End();
	}
	GX_SetTevDirect(sCol);
}

static void gxDs3dEdgePass()
{
	GXDS3D_PASS(kPpEdge);
	const bool depth = !(gxOldDraws() & kGxOldEdgeRule) && gxDs3dTagSaveBuffer();
	if (depth) {   // (into the colours' save buffer: every pass that saves some has put them back)
		GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
		gxDs3dTagCopy(s_tagSaveBuf, GX_TF_Z24X8);
		GX_PixModeSync();
	}
	gxDs3dEdgeLut(depth);
	GX_InvalidateTexAll();
	gxDs3dLoadScreenOrtho();
	gxDs3dFullViewport();
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetAlphaUpdate(GX_FALSE);
	GX_SetNumChans(0);
	GX_LoadTexObj(gxDs3dEdgeIdTex(), GX_TEXMAP0);
	GX_LoadTexObj(&s_edLutTex, GX_TEXMAP1);
	if (s_idPair) GX_LoadTexObj(&s_edIdTex, GX_TEXMAP2);   // (the numbers, for the table)
	GX_SetNumIndStages(1);
	GX_SetIndTexOrder(GX_INDTEXSTAGE0, GX_TEXCOORD0, s_idPair ? GX_TEXMAP2 : GX_TEXMAP0);
	GX_SetIndTexCoordScale(GX_INDTEXSTAGE0, GX_ITS_1, GX_ITS_1);
	f32 im[2][3] = { { 0.5f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f } };   // (as the fog's: + texel texels in s)
	GX_SetIndTexMatrix(GX_ITM_0, im, 1);
	if (depth) gxDs3dEdgePassDepth();
	else gxDs3dEdgePassOld();
	GX_SetNumIndStages(0);
	GX_SetNumTevStages(1);
	GX_SetNumTexGens(0);
	GX_SetNumChans(1);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
}

static void gxDs3dRenderFastDraw()
{
#ifdef DSA_GXGEOM_PASSSTATS
	gxPpFrame();
#endif
	GXDS3D_PASS(kPpOther);
	s_mixInvKey = NULL;   // POLYMTX pointers are reused by later lists
	gxDs3dWSetup();
	// Before the common state: a rewritten LUT sets s_texDirty (heap failure: flat toon).
	const bool toonLut = kToonLut && s_gateToon && gxDs3dToonLutEnsure();
	GxDs3dFastCtx c;
	memset(&c, 0, sizeof(c));
	c.edgeId = -1;
	c.edge = gxDs3dGeomFrameIds() && s_passRgba6 && gxDs3dEdgeBuffers();
	s_fogRMask = false;
#ifdef DSA_GXGEOM_MUTATE_FOGREDRAW
	bool fogMask = false;
#else
	bool fogMask = s_gateFogPass && s_gateFogRedraw && CommonSettings.GFX3D_Fog;
#endif
	s_edgeSolids = 0;
	if (c.edge) gxDs3dEdgeSolidFind();
	gxDs3dIdCodes(c.edge && fogMask);
	if (s_idFog) fogMask = false;
	gxDs3dSetupCommonState();
	gxDs3dLoadScreenOrtho();
	gxDs3dPinholePlan(c.edge);
	const int clearId = s_pinholes ? kIdPinhole : gxDs3dIdClear();
	const bool idClr = gxDs3dClearDepth(c.edge ? clearId : -1);
	if (c.edge && !idClr) gxDs3dEdgeBegin(clearId);
	if (toonLut) GX_LoadTexObj(&s_toonLutTex, GX_TEXMAP7);

	const bool ids = c.edge, edges = ids && s_gateEdge, shIdA = ids && s_shIdFromA;
	bool a255 = false;   // gxDs3dEdgeCopyId's
	c.toonLut = toonLut;
	c.first = true;
	c.curMtx = -1;
	c.tagMode = -1;
	c.tagMtx = -1;
	c.wbuf = gfx3d.wbuffer != 0;
	{
		Mtx id;
		guMtxIdentity(id);
		GX_LoadPosMtxImm(id, GX_PNMTX1);
	}
#ifndef DSA_GXGEOM_NOVISCACHE
	if (s_visKey.valid && s_visKey.list == gfx3d.polylist && s_visKey.count == gfx3d.polylist->count && s_visKey.seq == g_gfx3dRenderSeq)
		c.vis = s_polyVis;
#endif
	int curRun = 0;
	bool tags = s_tagRunCount > 0 && gxDs3dTagBuffers() && (!s_tagCarryAny || gxDs3dTagCarryBuffer());
#ifdef DSA_GXGEOM_MUTATE_TAGOFF
	tags = false;   // mutation: tagged runs drawn plainly (every same-ID layer blends), must fail a3_c36/46
#endif
	// Shadow volumes (see the shadow section). Without the buffers (heap) the draws are left out.
	const bool sh = s_shGroupCount > 0 && gxDs3dShadowBuffers() && (!s_shKeepCount || gxDs3dShadowKeepBuffers(s_shKeepCount));
	if (sh) gxDs3dShadowRects();
	s_shRec = sh && s_shIdAt >= 0 && !shIdA && gxDs3dShBoxAlloc(gfx3d.polylist->count);
	bool shCnt = false;
	int sg = 0;
	bool prefill = s_transPrefill;
	memset(s_lanePosOk, 0, sizeof(s_lanePosOk));
	gxDs3dLaneDraw(c, kLaneMain, 0);   // Task ge-lane: before the stored polygons (see its section)
	int lateK = 0;   // the late runs' next one
	gxDs3dDeqMatch(c.vis);   // (the lane's vertices are still in the cache)
	const int polycount = gfx3d.polylist->count;
	for (int n = 0; n < polycount; ++n) {
		// gfx3d.indexlist: opaque polygons first, then the translucent ones in the order
		// rasterize.cpp draws them (see the translucent section).
		gxDs3dPfIdx(n, polycount, kPfVerts | kPfMtx, c.vis);
		const int i = gfx3d.indexlist[n];
		GXDS3D_PS(kPsMain);
		if (c.vis && (c.vis[i] & (kVisCull | kVisSpecial)) == kVisCull) {
			// an opaque polygon that draws nothing: gxDs3dFastPoly's cull return, without the POLY load
			if (sh && n == s_shIdAt && !shIdA) { gxDs3dEdgeId(c, -1); gxDs3dShadowIdPass(c); }
			if (s_shRec) s_shBoxState[i] = kShBoxNone;
			GXDS3D_PS(kPsCalls); GXDS3D_PS(kPsCull);
			continue;
		}
		POLY &p = gfx3d.polylist->list[i];
		if (c.edge && p.isTranslucent()) {
			a255 = gxDs3dEdgeCopyId(c, n);
			if (shIdA) c.shIdA = true;
		}
		if (fogMask && p.isTranslucent()) { gxDs3dFogRedrawMask(c, n); fogMask = false; }
		if (prefill && p.isTranslucent()) { gxDs3dTransPrefill(c, n); prefill = false; }
		if (s_lnLate && p.isTranslucent()) gxDs3dLateDraw(c, lateK, i);
		if (gxDs3dPolyMode(p) == 3) {   // only in a frame the shadow plan passed
			if (sh && (n == s_shIdAt || (sg < s_shGroupCount && n == s_shGroups[sg].m0))) gxDs3dEdgeId(c, -1);
			if (sh && n == s_shIdAt) {
				if (!shIdA || s_shIdPatch) gxDs3dShadowIdPass(c, shIdA ? gxDs3dEdgeIdTex() : NULL);
				else { GX_LoadTexObj(gxDs3dEdgeIdTex(), GX_TEXMAP5); c.shId = true; }
			}
			if (sh && sg < s_shGroupCount && n == s_shGroups[sg].m0) {
				if (!s_shEach) {
					const int e = s_shGroups[sg].end;
					gxDs3dShadowSection(c, sg);
					sg = e;
					n = s_shGroups[e - 1].d1 - 1;
					continue;
				}
				gxDs3dShadowPrepass(c, sg, sg + 1, 0, shCnt);
				++sg;
			}
			if (!sh || gxDs3dShadowMask(p)) continue;
			const int e = sg > 0 && s_shGroups[sg - 1].d1 > n ? s_shGroups[sg - 1].d1 : n + 1;   // up to the end of its group
			gxDs3dShadowDraws(c, n, e);
			n = e - 1;
			continue;
		}
		if (sh && n == s_shIdAt && !shIdA) { gxDs3dEdgeId(c, -1); gxDs3dShadowIdPass(c); }
		if (c.edge) gxDs3dEdgeId(c, gxDs3dIdDraw(p.polyAttr));
		const int r = (tags && p.isTranslucent()) ? s_tagRun[i] : 0;
		if (r && r != curRun) {
			GXDS3D_TP_BEGIN(tp0);
			gxDs3dTagRunPrepass(c, r);
			GXDS3D_TP_END(kTpPre, tp0);
			curRun = r;
		}
		GXDS3D_TP_BEGIN(tp1);
		GXDS3D_PASS(p.isTranslucent() ? kPpTrans : kPpOpaque);
		if (r) gxDs3dFastPoly(c, p, (int)s_tagIdx[i]);
		else {   // (up to the opaque-ID pass, which comes before that polygon)
			gxDs3dFastPolyRun(c, n, s_shIdAt > n ? s_shIdAt : polycount, 1, 0);
			n += c.bTook;
		}
		if (r) GXDS3D_TP_END(kTpTagDraw, tp1);
	}
	if (c.blendOn) {
		GX_SetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
		GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
	}
	if (c.tagMode > 0) GX_SetNumTevStages(1);
	s_shRec = false;
	if (c.edge) a255 = gxDs3dEdgeCopyId(c, polycount);   // no translucent polygon
	if (fogMask) {   // no translucent polygon
		gxDs3dFogRedrawMask(c, polycount);
		if (c.tagMode > 0) GX_SetNumTevStages(1);
	}
	if (s_lnLate) gxDs3dLateDraw(c, lateK, POLYLIST_SIZE);
	if (a255) GX_SetDstAlpha(GX_DISABLE, 0);
	else if (ids && s_gateHasTrans && s_transMode == kTransPlain) {
		// the blends moved the alpha, which this EFB keeps: opaque everywhere (kTransPlain: over an opaque clear)
		gxDs3dEdgeAlphaQuad(255);
		c.first = true; c.tagMode = -1;
	}
	if (edges) { gxDs3dEdgePass(); c.kOk = 0; c.first = true; c.tagMode = -1; }
	if (s_gateFogPass) {
		// Task gxfast-fog: fog post-pass over everything drawn (part of the recorded list,
		// so replayed frames get it too). The CPU fogs only pixels whose polygon has
		// POLYGON_ATTR bit 15 set: the pass skips those whose visible opaque polygon has it
		// clear (s_fogRMask, gxDs3dFogRedrawMask). Without the mask (heap, or the mutation)
		// such polygons are drawn again over the fogged result with GX_EQUAL depth, which
		// puts their unfogged colour back but loses what blended over them.
		// (Translucent ones without it are in the mask only.)
		{ GXDS3D_PASS(kPpFogPost); gxDs3dApplyFogFast(); }
		c.kOk = 0;
		if (s_gateFogRedraw && !s_fogRMask && !s_idFog) {
			gxDs3dSetupCommonState();
			GX_SetZMode(GX_TRUE, GX_EQUAL, GX_FALSE);
			c.first = true; c.haveLast = false; c.curMtx = -1; c.tagMode = -1; c.blendOn = false;
			c.zEqBase = true;
			for (int n = 0; n < polycount; ++n) {
				gxDs3dPfIdx(n, polycount, kPfVerts | kPfMtx, c.vis, kVisFogRedraw);
				const int i = gfx3d.indexlist[n];
				if (c.vis) {
					if (!(c.vis[i] & kVisFogRedraw)) continue;
					if (c.vis[i] & kVisCull) { GXDS3D_PS(kPsCalls); GXDS3D_PS(kPsCull); continue; }   // draws nothing
					gxDs3dFastPoly(c, gfx3d.polylist->list[i], 0);
					continue;
				}
				POLY &p = gfx3d.polylist->list[i];
				if ((p.polyAttr & 0x8000) || p.isTranslucent() || gxDs3dPolyMode(p) == 3) continue;
				gxDs3dFastPoly(c, p, 0);
			}
			gxDs3dLaneDraw(c, kLaneFogRedraw);   // Task ge-lane
			GX_SetZMode(GX_TRUE, GX_LESS, GX_TRUE);
			if (c.tagMode > 0) GX_SetNumTevStages(1);
		}
	}
	gxDs3dRestoreState();
}

// ---------------------------------------------------------------------------------
// Task replay ("Batch draw calls"): each 3D frame
// (g_gfx3dRenderSeq) is composited on two 60 Hz frames, and the pass's GX stream is a
// pure function of the seq's inputs (lists, latched raster values, the VBlank-end
// texture snapshot, whose buffers only gxDs3dGeomFramePrepare rewrites). So the first
// frame records gxDs3dRenderFastDraw into a GX display list and calls it; later frames
// of the same seq only call it, skipping the per-polygon CPU work. The tag pass's EFB
// copies are in the list, so its three buffers stay allocated until the list is dropped
// (next Prepare, or a re-record). libogc's GX_EndDispList puts its shadow registers back
// to their pre-list values, so the state after the pass is the same on the recording and
// the replaying frames; the caller re-sets everything the 2D pass uses either way.
// Overflow (GX_EndDispList returns 0, nothing reached the GPU): the pass is drawn
// directly and the next recording gets a buffer twice the size, up to kDlMax.
// Task transclear-fogsh: Dolphin doesn't report it (no FIFO wrap flag): a list past the
// buffer's end wrapped to its start and GX_EndDispList returned the wrapped size, so the
// call drew the list's tail only (MKDS's shadow frames, ~410 KB: an empty 3D layer). The last
// 32 bytes hold a sentinel before recording; a list that reached them overflowed too.
// -DDSA_GXGEOM_MUTATE_DLSENTINEL: GX_EndDispList's verdict only.
// ---------------------------------------------------------------------------------
static const u32 kDlMin = 256 * 1024, kDlMax = 1024 * 1024;
static void *s_dl = nullptr;
static u32 s_dlCap = 0, s_dlWant = kDlMin, s_dlSize = 0;
static struct {
	u32 seq;
	const void *list;
	int count;
	bool rgba6;   // the integer passes' pixel-format switches are in the list (gxDs3dIntPassBegin)
	u8 bgA;       // so is the background alpha (gxDs3dEdgeCopyId); the early pass can guess it wrong (last scan's holes)
	u8 sx, sy;    // the scale its viewports and copies were made for
} s_dlKey;            // the last recorded pass (s_dlSize)
static u32 s_dlGen;   // bumped per successful recording (gxDs3dFastReplayGen)

static inline bool gxDs3dDlKeyNow(int count)
{
	return s_dlKey.seq == g_gfx3dRenderSeq && s_dlKey.list == gfx3d.polylist && s_dlKey.count == count && s_dlKey.rgba6 == s_passRgba6 &&
	       s_dlKey.bgA == s_passBgA && s_dlKey.sx == s_sx && s_dlKey.sy == s_sy;
}

// Task a3dgeomtex: would gxDs3dRenderFast() replay its recorded list now? If so, *gen names that
// pass: two passes with the same gen issue the same GX stream (see above).
bool gxDs3dFastReplayGen(u32 *gen)
{
	if (!(s_dlSize && gxDs3dDlKeyNow(gfx3d.polylist->count)))
		return false;
	*gen = s_dlGen;
	return true;
}

// No GX calls: runs at VBlank end outside vidmutex. The GPU may still be reading the list;
// it is only re-recorded behind a wait for the last pass (gxDs3dRenderFast, g_gxFence3d), and
// whatever reuses freed memory as a
// texture invalidates TMEM itself (s_texDirty for ours, and the compositor's
// GX_InvalidateTexAll after every copy).
static void gxDs3dReplayDrop()
{
	s_dlSize = 0;   // the tag buffers stay (see gxDs3dTagBuffers' Task g3-dcache note)
}

#ifdef DSA_GXGEOM_REPLAYSTATS
// Every 64 calls: recorded / replayed / overflowed passes, the last list size and the buffer.
static u32 s_rpRec, s_rpHit, s_rpOver, s_rpCalls;
#define GXDS3D_RPSTAT(x) do { ++(x); if ((++s_rpCalls & 63) == 0) \
	harness_profile_emitf("gxds3dreplay rec=%u hit=%u over=%u size=%u cap=%u", (unsigned)s_rpRec, \
	                      (unsigned)s_rpHit, (unsigned)s_rpOver, (unsigned)s_dlSize, (unsigned)s_dlCap); } while (0)
#else
#define GXDS3D_RPSTAT(x) do {} while (0)
#endif

void gxDs3dRenderFast()
{
	const int count = gfx3d.polylist->count;
#ifdef DIIS_PERFZONES
	const bool pzHit = s_dlSize && gxDs3dDlKeyNow(count);
	PZ_SUB_SCOPE(pzHit ? PZ_GX3D_REPLAY : PZ_GX3D_REC);
	PZ_SUB_CLS(pzHit ? 2 : 1);
#endif
	if (s_dlSize && gxDs3dDlKeyNow(count)) {
		GXDS3D_TP_BEGIN(tp0);
		GX_CallDispList(s_dl, s_dlSize);
#ifdef DSA_GXGEOM_TAGPROF
		GX_DrawDone();
		GXDS3D_TP_END(kTpCallHit, tp0);
		++s_tpHit;
#endif
		GXDS3D_RPSTAT(s_rpHit);
		return;
	}
	s_dlSize = 0;
#ifndef DSA_A3DWAITPASS_MUTATE
	gxDs3dGpuReuseWait();   // the list, the LUTs and the tag buffers of a pass drawn since the caller's wait
#endif
	// (skip3d.h: what drawing a 3D frame costs, next to gfx3d_renderFlushed)
	Skip3dTimer timer;
#ifndef DSA_GXGEOM_NOREPLAY
	if (s_dlCap < s_dlWant) {
		free(s_dl);
		s_dl = memalign(32, s_dlWant);
		s_dlCap = s_dl ? s_dlWant : 0;
		if (s_dl) DCInvalidateRange(s_dl, s_dlCap);
	}
#ifdef DIIS_PERFRUN
	if (s_dl && !g_prPartsOn) {
#else
	if (s_dl) {
#endif
		const bool texDirty = s_texDirty;
		static const u32 kDlSentinel = 0xDEADC0DEu;
		u32 *const tail = (u32 *)((u8 *)s_dl + s_dlCap - 32);
		for (int k = 0; k < 8; ++k) tail[k] = kDlSentinel;
		DCFlushRange(tail, 32);
		GX_BeginDispList(s_dl, s_dlCap);
		GXDS3D_TP_BEGIN(tpd);
		gxDs3dRenderFastDraw();
		GXDS3D_TP_END(kTpDraw, tpd);
		u32 n = GX_EndDispList();
#ifndef DSA_GXGEOM_MUTATE_DLSENTINEL
		DCInvalidateRange(tail, 32);
		for (int k = 0; k < 8; ++k)
			if (tail[k] != kDlSentinel) n = 0;
		if (n + 32 > s_dlCap) n = 0;
#endif
#ifdef DSA_GXGEOM_POLYSTATS
		s_ps[kPsDl] += n; s_ps[kPsList] += (u32)count; s_ps[kPsVList] += (u32)gfx3d.vertlist->count;
		if ((++s_psRec & 31) == 0) {
			const float d = 1.0f / (float)s_psRec;
			harness_profile_emitf("gxds3dps rec=%u per rec: list=%.0f vlist=%.0f main=%.0f calls=%.0f invis=%.0f cull=%.0f drawn=%.0f clipdrawn=%.0f quad=%.0f trans=%.0f slot=%.0f tagged=%.0f mixed=%.0f toonlut=%.0f mtxcmp=%.0f mtx=%.0f vp=%.0f desc=%.0f tex=%.0f tev=%.0f toontev=%.0f anyout=%.0f clipaway=%.0f begins=%.0f verts=%.0f dlbytes=%.0f ge: cmds=%.0f vtx=%.0f nrm=%.0f nrmcomp=%.0f mtxcmd=%.0f mtxmul=%.0f begin=%.0f polys=%.0f",
			                      (unsigned)s_psRec, d * s_ps[kPsList], d * s_ps[kPsVList], d * s_ps[kPsMain], d * s_ps[kPsCalls], d * s_ps[kPsInvis],
			                      d * s_ps[kPsCull], d * s_ps[kPsDrawn], d * s_ps[kPsClipDrawn], d * s_ps[kPsQuad], d * s_ps[kPsTrans], d * s_ps[kPsSlot],
			                      d * s_ps[kPsTagged], d * s_ps[kPsMixed], d * s_ps[kPsToonLut], d * s_ps[kPsMtxCmp], d * s_ps[kPsMtx], d * s_ps[kPsVp],
			                      d * s_ps[kPsDesc], d * s_ps[kPsTex], d * s_ps[kPsTev], d * s_ps[kPsToonTev], d * s_ps[kPsAnyOut], d * s_ps[kPsClipAway], d * s_ps[kPsBegins], d * s_ps[kPsVerts],
			                      d * s_ps[kPsDl], d * g_gePs[0], d * g_gePs[1], d * g_gePs[2], d * g_gePs[3], d * g_gePs[4], d * g_gePs[5], d * g_gePs[6], d * g_gePs[7]);
			harness_profile_emitf("gxds3dshade rec=%u per rec: stored=%.1f of %.1f lane runs=%.1f of %.1f verts=%.1f of %.1f polys=%.1f switches=%.1f ge: w=%.1f bypoly=%.1f", (unsigned)s_psRec, d * s_ps[kPsShade], d * s_ps[kPsDrawn],
			                      d * s_ps[kPsShRuns], d * s_ps[kPsLnRuns], d * s_ps[kPsShVerts], d * s_ps[kPsLnVerts], d * s_ps[kPsShPolys], d * s_ps[kPsShSwitch], d * g_gePs[8], d * g_gePs[9]);
			memset(s_ps, 0, sizeof(s_ps)); memset(g_gePs, 0, sizeof(g_gePs)); s_psRec = 0;
		}
#endif
		if (n) {
			s_dlSize = n;
			s_dlKey.seq = g_gfx3dRenderSeq; s_dlKey.list = gfx3d.polylist; s_dlKey.count = count; s_dlKey.rgba6 = s_passRgba6;
			s_dlKey.bgA = s_passBgA; s_dlKey.sx = (u8)s_sx; s_dlKey.sy = (u8)s_sy; ++s_dlGen;
			GXDS3D_TP_BEGIN(tp0);
			GX_CallDispList(s_dl, s_dlSize);
#ifdef DSA_GXGEOM_TAGPROF
			GX_DrawDone();
			GXDS3D_TP_END(kTpCallRec, tp0);
			if ((++s_tpRec & 31) == 0) {
				const float d = 1.0f / (float)s_tpRec;
				harness_profile_emitf("gxds3dtagprof rec=%u hit=%u us/rec prep=%.0f gate=%.0f plan=%.0f draw=%.0f pre=%.0f tagdraw=%.0f callrec=%.0f callhit=%.0f planverts=%.0f planshape=%.0f dverts=%.0f dshape=%.0f per rec: dpolys=%.0f dclip=%.0f planpolys=%.0f planclip=%.0f shapes=%.0f chain=%.0f runchk=%.0f sat=%.0f emit=%.0f setup=%.0f dgone=%.0f",
				                      (unsigned)s_tpRec, (unsigned)s_tpHit,
				                      d * ticks_to_microsecs(s_tp[kTpPrep]), d * ticks_to_microsecs(s_tp[kTpGate]), d * ticks_to_microsecs(s_tp[kTpPlan]),
				                      d * ticks_to_microsecs(s_tp[kTpDraw]), d * ticks_to_microsecs(s_tp[kTpPre]),
				                      d * ticks_to_microsecs(s_tp[kTpTagDraw]), d * ticks_to_microsecs(s_tp[kTpCallRec]),
				                      s_tpHit ? ticks_to_microsecs(s_tp[kTpCallHit]) / (float)s_tpHit : 0.0f,
				                      d * ticks_to_microsecs(s_tp[kTpPlanVerts]), d * ticks_to_microsecs(s_tp[kTpPlanShape]),
				                      d * ticks_to_microsecs(s_tp[kTpDVerts]), d * ticks_to_microsecs(s_tp[kTpDShape]),
				                      d * s_tpDPolys, d * s_tpDClip, d * s_tpPlanPolys, d * s_tpPlanClip, d * s_tpShapes, d * s_tpChain, d * s_tpRunChk, d * s_tpSat,
				                      d * ticks_to_microsecs(s_tp[kTpEmit]), d * ticks_to_microsecs(s_tp[kTpSetup]), d * s_tpDGone);
			}
#endif
			GXDS3D_RPSTAT(s_rpRec);
			return;
		}
		s_texDirty = texDirty;   // the recorded GX_InvalidateTexAll never ran
		if (s_dlWant < kDlMax) s_dlWant *= 2;
		GXDS3D_RPSTAT(s_rpOver);
	}
#endif
	gxDs3dRenderFastDraw();
}

// ---------------------------------------------------------------------------------
// Task 13f-fog: fog post-process, GxFast only (see gx_ds_3d_render.h's comment on
// gxDs3dApplyFogFast() and docs/ARCHITECTURE.md section 2 for the full precision writeup).
// ---------------------------------------------------------------------------------

// Mirrors rasterize.cpp's own fast fogTable[] build (~line 1268) exactly -- this is the
// CPU's fully-resolved 15-bit-indexed LUT; GX never redoes the density interpolation
// itself, it only samples this already-correct table (downsampled to 8 bits below).
static u8 s_fogTable[32768];

static void gxDs3dFogBuildTable()
{
	const u8 *fogDensity = MMU.MMU_MEM[ARMCPU_ARM9][0x40] + 0x360;
	const int increment = ((1 << 10) >> gfx3d.fogShift);
	const int incrementDivShift = 10 - gfx3d.fogShift;
	u32 fogOffset = gfx3d.fogOffset;
	if (fogOffset > 32768) fogOffset = 32768;
	u32 iMin = ((1u + 1u) << incrementDivShift) + fogOffset + 1u - (u32)increment;
	u32 iMax = ((32u + 1u) << incrementDivShift) + fogOffset + 1u - (u32)increment;
	if (iMin > 32768) iMin = 32768;
	if (iMax > 32768) iMax = 32768;
	if (iMin > iMax) iMin = iMax;   // defensive; CPU asserts this never happens
	memset(s_fogTable, fogDensity[0], iMin);
	for (u32 i = iMin; i < iMax; i++) {
		int num = (int)(i - fogOffset) + (increment - 1);
		int j = (num >> incrementDivShift) - 1;
		if (j < 1) j = 1;
		if (j > 31) j = 31;
		u32 value = (u32)(num & ~(increment - 1)) + fogOffset;
		u32 diff = value - i;
		s_fogTable[i] = (u8)(((u32)diff * fogDensity[j - 1] + (u32)((u32)increment - diff) * fogDensity[j]) >> incrementDivShift);
	}
	memset(s_fogTable + iMax, fogDensity[31], 32768 - iMax);
}

// 256-entry indirect-lookup LUT: texel k holds the blend weight (0-255, i.e. the CPU's
// 0-128 fog value with the 127->128 snap applied, rescaled *2 so it can be fed straight
// to GX's hardware alpha blender instead of a manual TEV lerp -- see gxDs3dApplyFogFast).
// Indexed by the TOP 8 BITS of the GX Z-buffer's 24-bit depth, i.e. one entry per 128
// consecutive real fogIndex values (fogIndex = depth>>9 is 15-bit) -- the precision loss
// docs/ARCHITECTURE.md section 2 characterizes as the real, accepted GxFast error source.
// I8's GX block shape is 8 wide x 4 tall (gx_texformat.h) -- a texture's stored bytes
// are tiled into 8x4 blocks, not row-major linear, so the LUT's actual texture height
// must be a multiple of 4 and its bytes swizzled with gxSwizzle8bpp (found this pass:
// a naive height=1 texture with a flat memcpy silently sampled as all-zero/garbage on
// real Dolphin -- same lesson class as the GX_TF_A8-vs-I8 sample-format trap this
// codebase already learned, just the tiling half of it instead of the format half).
// Four identical rows (v is always 0 at sample time, see gxDs3dApplyFogFast) satisfy
// the block-height requirement without adding a second real dimension of data.
//
// The Z8 copy's 256 steps are not enough in W mode: depth = 1 - K/w puts everything past w = 256 K into the last
// one (Spirit Tracks' title: the far mountains came out in the plain fog colour). So the LUT is 256 x 16:
// column = the depth's top byte, row = the 4 bits below it (a second copy, GX_CTF_Z8M, through a second
// indirect stage). gxOldDraws() & kGxOldFog8: every row the same, as before.
static const int kFogLutH = 16;
static u8 s_fogLut[256 * kFogLutH];
static GXTexObj s_fogLutTex;
static void *s_fogLutTexData = nullptr;
// Task fog-edge: the alpha LUT (fog alpha != 31): texel k = 8 * a' + 4, a' the CPU's
// ((128 - fog) * 31 + fogAlpha * fog) >> 7 for an opaque pixel (every pixel the pass fogs
// starts at alpha 31, see gxDs3dApplyFogFast). The RGBA6 EFB keeps 2 * a' + 1: odd, so a
// fogged pixel of alpha 0 still reads back as covered (gxDsEngineA3dReadback).
static u8 s_fogALut[256 * kFogLutH];
static GXTexObj s_fogALutTex;
static void *s_fogALutTexData = nullptr;
static bool s_fogLutValid = false;
// Cache key: only rebuild the (somewhat expensive, 32768-entry) table when something it
// depends on actually changed -- FOG_TABLE's 32 density bytes, fogOffset or fogShift.
static u8 s_fogKey[32 + 4 + 4];        // the density table inputs (s_fogTable)
static bool s_fogTableValid = false;
static u32 s_fogLutTableGen = 0;       // the table the LUTs were built from
static float s_fogLutWK = -1.0f, s_fogLutWC = 1.0f;   // the depth mapping the LUT was built for
static bool s_fogLutWbuf = false;
static u32 s_fogLutA = 0xFF;           // the fog alpha the alpha LUT was built for

// The CPU's fogTable for this frame's FOG_TABLE / offset / shift (also read on the CPU for
// the rear plane: gxDs3dClearFragBuild, gxDs3dClearImageFog).
static void gxDs3dFogEnsureTable()
{
	u8 key[sizeof(s_fogKey)];
	memcpy(key, MMU.MMU_MEM[ARMCPU_ARM9][0x40] + 0x360, 32);
	memcpy(key + 32, &gfx3d.fogOffset, 4);
	memcpy(key + 36, &gfx3d.fogShift, 4);
	if (s_fogTableValid && memcmp(key, s_fogKey, sizeof(key)) == 0) return;
	gxDs3dFogBuildTable();
	memcpy(s_fogKey, key, sizeof(key));
	s_fogTableValid = true;
	++s_fogTableGen;
}

// rasterize.cpp's per-pixel fog value: fogTable[depth >> 9] with the 127 -> 128 snap.
static inline u32 gxDs3dFogAt(u32 depth24)
{
	const u32 f = s_fogTable[(depth24 & 0xFFFFFF) >> 9];
	return f == 127 ? 128 : f;
}

static void gxDs3dFogLutTex(const u8 *lut, void **data, GXTexObj *obj)
{
	const u32 size = GX_GetTexBufferSize(256, kFogLutH, GX_TF_I8, GX_FALSE, 0);
	if (!*data) *data = memalign(32, size);
	if (!*data) return;
	gxSwizzle8bpp(lut, (u8 *)*data, 8, 4, 256, kFogLutH);
	DCFlushRange(*data, size);
	GX_InitTexObj(obj, *data, 256, kFogLutH, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(obj, GX_NEAR, GX_NEAR);
}

static void gxDs3dFogEnsureLut()
{
	gxDs3dFogEnsureTable();
	const bool wbuf = gfx3d.wbuffer != 0;
	const u32 fogA = (gfx3d.fogColor >> 16) & 0x1F;
	// The LUT maps a GX depth byte to a DS depth, so in W mode it also depends on s_wK
	// (gxDs3dWSetup, per frame); Z mode's mapping is fixed.
	if (s_fogLutValid && s_fogLutTableGen == s_fogTableGen && wbuf == s_fogLutWbuf &&
	    (!wbuf || (s_wK == s_fogLutWK && s_wC == s_fogLutWC)) && fogA == s_fogLutA)
		return;

	// Texel (k, r) = the GX depth bucket D in [n/4096, (n+1)/4096), n = 16 k + r (the top 12 bits of
	// the depth), sampled at its centre and turned into the CPU's fogIndex = depth >> 9:
	//   Z mode: GX D = DS z (gxDs3dFastXformBuild), CPU depth = floor(z*0x7FFF) << 9.
	//   W mode: GX D = 1 - K/w (gxDs3dWDepthInv), CPU depth = floor(4096*w).
	const auto weightAt = [&](float d) {
		u32 idx;
		if (wbuf) {
			const float w = s_wK / (1.0f - d / s_wC);
			const float depth = 4096.0f * w;
			idx = depth >= 16777215.0f ? 32767u : ((u32)depth >> 9);
		} else {
			idx = (u32)(d * 32767.0f);
		}
		if (idx > 32767) idx = 32767;
		const u32 fog = s_fogTable[idx];
		return fog == 127 ? 128u : fog;
	};
	const bool old = (gxOldDraws() & kGxOldFog8) != 0;
	for (int k = 0; k < 256; ++k) {
		// Most columns are flat (before the fog starts, past its end): the ends and the middle say so.
		const u32 f0 = weightAt(((float)k + (old ? 0.5f : 0.5f / kFogLutH)) / 256.0f);
		const bool flat = old || (weightAt(((float)k + 0.5f) / 256.0f) == f0 && weightAt(((float)k + 1.0f - 0.5f / kFogLutH) / 256.0f) == f0);
		for (int r = 0; r < kFogLutH; ++r) {
			const u32 fog = flat ? f0 : weightAt(((float)(k * kFogLutH + r) + 0.5f) / (256.0f * kFogLutH));
			const u32 weight = fog * 2;
			s_fogLut[r * 256 + k] = (u8)(weight > 255 ? 255 : weight);
			s_fogALut[r * 256 + k] = (u8)(8 * (((128 - fog) * 31 + fogA * fog) >> 7) + 4);
		}
	}
	gxDs3dFogLutTex(s_fogLut, &s_fogLutTexData, &s_fogLutTex);
	gxDs3dFogLutTex(s_fogALut, &s_fogALutTexData, &s_fogALutTex);
	s_fogLutTableGen = s_fogTableGen;
	s_fogLutWbuf = wbuf;
	s_fogLutWK = s_wK;
	s_fogLutWC = s_wC;
	s_fogLutA = fogA;
	s_fogLutValid = s_fogLutTexData && s_fogALutTexData;
}

// EFB Z-copy target: top 8 bits of the 24-bit GX Z-buffer, one texel per screen pixel.
// GX_TF_Z8 (0x11) is a "for texture copy" Z format, not one of the CTF_* families the
// gx_mask.h lesson was written about, but the same low-nibble-only trap applies: 0x11's
// low nibble is 0x1 = GX_TF_I8, so the texture object must be told to SAMPLE as GX_TF_I8
// even though the EFB copy itself specifies GX_TF_Z8 as the destination format.
static GXTexObj s_fogZTex, s_fogZMTex;   // the top byte; the middle one
static void *s_fogZTexData = nullptr, *s_fogZMTexData = nullptr;

static void gxDs3dFogCopyZ(u16 w, u16 h)
{
	for (int k = 0; k < 2; ++k) {
		void *&p = k ? s_fogZMTexData : s_fogZTexData;
		if (p) continue;
		const u32 size = gxDs3dScreenBytes(1);
		p = memalign(32, size);
		if (!p) return;
		DCInvalidateRange(p, size);   // (an EFB copy target, as gxDs3dTagBuffers')
	}

	// 1:1 copy: without a tag/shadow prepass the filter in force is the display copy's
	// (GxRestorePresentState, or gxMaskEnd before the geometry overlay).
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	GX_SetTexCopySrc(0, 0, w, h);
	GX_SetTexCopyDst(w, h, GX_TF_Z8, GX_FALSE);
	GX_CopyTex(s_fogZTexData, GX_FALSE);
	GX_SetTexCopyDst(w, h, GX_CTF_Z8M, GX_FALSE);
	GX_CopyTex(s_fogZMTexData, GX_FALSE);
	GXDS3D_COPY(2 * w * h);
	GX_PixModeSync();
	GX_InvalidateTexAll();

	GX_InitTexObj(&s_fogZTex, s_fogZTexData, w, h, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_fogZTex, GX_NEAR, GX_NEAR);
	GX_InitTexObj(&s_fogZMTex, s_fogZMTexData, w, h, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&s_fogZMTex, GX_NEAR, GX_NEAR);
}

// Task transclear-fogsh: the EFB alpha as an I8 mask (GX_CTF_A8: a6 63 -> 255), TEXMAP4.
static GXTexObj s_fogAMaskTex;
static void *s_fogAMaskData = nullptr;

static bool gxDs3dFogCopyAlpha()
{
	if (!s_fogAMaskData) {
		const u32 size = gxDs3dScreenBytes(1);
		s_fogAMaskData = memalign(32, size);
		if (!s_fogAMaskData) return false;
		DCInvalidateRange(s_fogAMaskData, size);
	}
	GX_SetCopyFilter(GX_FALSE, NULL, GX_FALSE, NULL);
	GX_SetTexCopySrc(0, 0, kScreenW * s_sx, kScreenH * s_sy);
	GX_SetTexCopyDst(kScreenW * s_sx, kScreenH * s_sy, GX_CTF_A8, GX_FALSE);
	GX_CopyTex(s_fogAMaskData, GX_FALSE);
	GXDS3D_COPY(kScreenW * s_sx * kScreenH * s_sy);
	GX_PixModeSync();
	GX_InvalidateTexAll();
	gxDs3dScreenTex(&s_fogAMaskTex, s_fogAMaskData, GX_TF_I8);
	return true;
}

// The fog pass's full-screen quad: TEXCOORD0 = screen 0..1 (the Z8 copy, the clear image's
// depths), TEXCOORD1 = the LUT's texel (0, 0) (the indirect offsets add the depth byte, and 1/16 of the next
// one: its low 4 bits stay a fraction of the texel, so the row is entered 1/32 above its top edge).
static void gxDs3dFogQuad(float z)
{
	const f32 lu = 0.5f / 256.0f, lv = 1.0f / 32.0f / (f32)kFogLutH;
	GX_Begin(GX_QUADS, GX_VTXFMT1, 4);
		GX_Position3f32(0, 0, z);
		GX_TexCoord2f32(0.0f, 0.0f); GX_TexCoord2f32(lu, lv);
		GX_Position3f32((f32)kScreenW, 0, z);
		GX_TexCoord2f32(1.0f, 0.0f); GX_TexCoord2f32(lu, lv);
		GX_Position3f32((f32)kScreenW, (f32)kScreenH, z);
		GX_TexCoord2f32(1.0f, 1.0f); GX_TexCoord2f32(lu, lv);
		GX_Position3f32(0, (f32)kScreenH, z);
		GX_TexCoord2f32(0.0f, 1.0f); GX_TexCoord2f32(lu, lv);
	GX_End();
}

// The fog pass's Z mask (s_fogMask, see gxDs3dFrameGate's fog block).
static void gxDs3dFogMaskZ()
{
#ifdef DSA_GXGEOM_MUTATE_FOGNOZMASK
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);   // debug: bypass the geometry Z-mask entirely
#else
	if (s_fogMask == kFogMaskAll) GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	else GX_SetZMode(GX_TRUE, GX_GREATER, GX_FALSE);
#endif
}

// s_fogClear: the EFB alpha a6 (gxDs3dGeomFrameTransAlpha's encoding) as 8 a, the fog pass's alpha
// copy read as CI8. The TLUT name is also gxDsA3dGpuFadeTex's: both load it before each use.
static const u8 kFogATlut = GX_TLUT3;
static u16 s_fogATlutData[256] ATTRIBUTE_ALIGN(32);
static GXTlutObj s_fogATlut;

static void gxDs3dFogAlphaTlut()
{
	static bool init;
	if (!init) {
		for (int i = 0; i < 256; ++i) {
			const int a6 = i >> 2, a = a6 == 63 ? 31 : a6 >= 2 ? (a6 >> 1) - 1 : 0;
			s_fogATlutData[i] = (u16)(8 * a * 0x0101);
		}
		DCFlushRange(s_fogATlutData, sizeof(s_fogATlutData));
		GX_InitTlutObj(&s_fogATlut, s_fogATlutData, GX_TL_IA8, 256);
		init = true;
	}
	gxLoadTlut(&s_fogATlut, kFogATlut);   // (before the texture's load, which takes the format from it)
	GX_InitTexObjCI(&s_fogAMaskTex, s_fogAMaskData, (u16)(kScreenW * s_sx), (u16)(kScreenH * s_sy), GX_TF_CI8, GX_CLAMP, GX_CLAMP, GX_FALSE, kFogATlut);
	GX_InitTexObjFilterMode(&s_fogAMaskTex, GX_NEAR, GX_NEAR);
}

void gxDs3dApplyFogFast()
{
	if (!CommonSettings.GFX3D_Fog) return;   // as rasterize.cpp
	gxDs3dFogEnsureLut();
	if (!s_fogLutValid) return;
	gxDs3dFogCopyZ(kScreenW * s_sx, kScreenH * s_sy);
	if (!s_fogZMTexData) return;

	// gxDs3dRenderFast() leaves whichever per-polygon perspective matrix its last
	// polygon used loaded (GX_PNMTX0 / the projection register) -- this quad is fed
	// plain 0..256/0..192 screen-pixel positions and needs the same identity-PNMTX
	// screen-space ortho gxDs3dRenderAccurate() uses, not whatever GxFast left bound.
	// Found this pass: without this call the quad's positions go through the wrong
	// (arbitrary, per-polygon) transform and land outside the clip volume, so the
	// fog draw was a silent, invisible no-op -- verified via a PEEK probe showing the
	// unfogged raster colour unchanged after this function ran.
	gxDs3dLoadScreenOrtho();
	gxDs3dFullViewport();   // the polygons' own viewports are still bound

	// Mask: only pixels the geometry pass actually wrote get fogged. gxDs3dClearDepth()
	// seeded every pixel in this region to the same reference Z before the geometry draw;
	// any pixel a triangle covered now holds a smaller (nearer) Z than that reference
	// (the geometry pass's own GX_LESS test guarantees this), so comparing the incoming
	// quad's Z (fed the same reference value) GX_GREATER against the buffer catches
	// exactly "something nearer was drawn here" without needing a polygon-ID buffer.
	// (gxDs3dClearZ: the same value in W mode too, where it is K-relative.)
	// Task fog-edge: kFogMaskAll (a fogged uniform rear plane of alpha 31) fogs every pixel,
	// the cleared ones by the clear depth they still hold; kFogMaskCi (a clear image) takes
	// the reference per pixel from the image's own Z texture (GX_ZT_REPLACE in a second TEV
	// stage, the Z compare being after texturing), which is what gxDs3dClearDepthImage seeded.
	const float clearZ = gxDs3dFogQuadZ(gxDs3dClearZ());

	GX_SetNumChans(0);
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetDither(GX_FALSE);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX1, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_TEX1, GX_TEX_ST, GX_F32, 0);
	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX1, GX_IDENTITY);

	// Task transclear-fogsh: with kTransDstAlpha (clear alpha < 31, a rear plane the CPU doesn't
	// fog, gxDs3dFrameGate) the EFB alpha is the CPU's. A pixel below alpha 31 never took an
	// opaque write, so its fog flag is the clear's (0) ANDed with its translucent fragments' and
	// the CPU leaves it alone; every other pixel is at 31, as the LUTs assume. The pass fogs only
	// where the EFB alpha is 63 (aMask: a TEV stage on the alpha copied out here, alpha compare),
	// which also drops the cleared pixels a translucent depth write moved past the Z mask.
	// -DDSA_GXGEOM_MUTATE_FOGAMASK: no mask.
#ifdef DSA_GXGEOM_MUTATE_FOGAMASK
	const bool aMask = false;
#else
	const bool aMask = s_transMode == kTransDstAlpha && s_gateHasTrans && s_fogMask == kFogMaskGeom && gxDs3dFogCopyAlpha();
#endif
	const bool aBlend = s_fogClear && gxDs3dFogCopyAlpha();
	// Task fog-edge: a frame with translucent polygons has blended alpha in the EFB where
	// the mask leaves the pixel alone; the CPU's is 31 there (clear alpha 31, max-blend), so
	// the alpha pass first stamps 31 everywhere (gxDs3dGeomFrameNeedsAlpha frames only).
	if (s_gateFogAlpha && s_gateHasTrans && s_fogMask != kFogMaskAll && s_transMode != kTransDstAlpha) {
		GX_SetNumIndStages(0);
		GX_SetNumTevStages(1);
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
		GX_SetTevDirect(GX_TEVSTAGE0);
		GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO);
		GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_1);
		GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
		GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
		GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
		GX_SetColorUpdate(GX_FALSE);
		GX_SetAlphaUpdate(GX_TRUE);
		gxDs3dFogQuad(clearZ);
	}

	GX_LoadTexObj(&s_fogZTex, GX_TEXMAP0);
	GX_LoadTexObj(&s_fogLutTex, GX_TEXMAP1);
	GX_LoadTexObj(&s_fogALutTex, GX_TEXMAP3);

	GX_LoadTexObj(&s_fogZMTex, GX_TEXMAP6);
	GX_SetNumIndStages(2);
	GX_SetIndTexOrder(GX_INDTEXSTAGE0, GX_TEXCOORD0, GX_TEXMAP0);
	GX_SetIndTexCoordScale(GX_INDTEXSTAGE0, GX_ITS_1, GX_ITS_1);
	GX_SetIndTexOrder(GX_INDTEXSTAGE1, GX_TEXCOORD0, GX_TEXMAP6);
	GX_SetIndTexCoordScale(GX_INDTEXSTAGE1, GX_ITS_1, GX_ITS_1);
	// Task gxfast-fog: the indirect offset is in TEXELS of the stage's texture (GX adds it to
	// the s/t coordinate in its fixed-point texel form, u*width with 7 fraction bits), not in
	// normalized texcoords: offset = M * c * 2^exp texels. The 13f-fog version used
	// M = 0.5, exp = -7 with the signed bias, i.e. (Z8-128)/256 of ONE texel -- less than a
	// texel across the whole depth range, which is why the lookup never varied per pixel.
	// Here M = 0.5, exp = +1, no bias: offset = Z8 texels exactly, added to TEXCOORD1's base
	// (texel 0's centre), so texel k of the 256-wide LUT = depth byte k.
	f32 indMtx[2][3] = { { 0.5f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f } };
	GX_SetIndTexMatrix(GX_ITM_0, indMtx, 1);
	// The row: the middle byte / 16 texels in t, added to stage 0's coordinate in stage 1.
	f32 indMtxM[2][3] = { { 0.0f, 0.0f, 0.0f }, { 0.5f, 0.0f, 0.0f } };
	GX_SetIndTexMatrix(GX_ITM_1, indMtxM, -3);
	GX_SetTevIndirect(GX_TEVSTAGE1, GX_INDTEXSTAGE1, GX_ITF_8, GX_ITB_NONE, GX_ITM_1,
	                   GX_ITW_0, GX_ITW_0, GX_TRUE, GX_FALSE, GX_ITBA_OFF);

#ifdef DSA_GXGEOM_MUTATE_FOGNOINDIRECT
	GX_SetTevIndirect(GX_TEVSTAGE0, GX_INDTEXSTAGE0, GX_ITF_8, GX_ITB_NONE, GX_ITM_OFF,
	                   GX_ITW_OFF, GX_ITW_OFF, GX_FALSE, GX_FALSE, GX_ITBA_OFF);
#else
	GX_SetTevIndirect(GX_TEVSTAGE0, GX_INDTEXSTAGE0, GX_ITF_8, GX_ITB_NONE, GX_ITM_0,
	                   GX_ITW_OFF, GX_ITW_OFF, GX_FALSE, GX_FALSE, GX_ITBA_OFF);
#endif

	GXColor fogGx;
	fogGx.r = (u8)(GFX3D_5TO6(gfx3d.fogColor & 0x1F) << 2);
	fogGx.g = (u8)(GFX3D_5TO6((gfx3d.fogColor >> 5) & 0x1F) << 2);
	fogGx.b = (u8)(GFX3D_5TO6((gfx3d.fogColor >> 10) & 0x1F) << 2);
	fogGx.a = 255;
	GX_SetTevKColor(GX_KCOLOR0, fogGx);
	// Stage 0 only finds the LUT's column (its texel is dropped), stage 1 adds the row and looks up.
	for (int st = GX_TEVSTAGE0; st <= GX_TEVSTAGE1; ++st) {
		GX_SetTevKColorSel(st, GX_TEV_KCSEL_K0);
		GX_SetTevColorIn(st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST);
		GX_SetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
		GX_SetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	// Mask stages after stage 1 (Task transclear-fogsh): alpha = (texel == K) ? alpha : 0, the
	// alpha compare dropping the pixel (a fog weight of 0 leaves it as it is either way; the
	// alpha LUT is >= 4). aMask: the EFB alpha is 255 (opaque); s_fogRMask: the unfogged-polygon
	// mask is 0 (gxDs3dFogRedrawMask, gxDs3dIdPairViews). The clear image's Z stage stays last (GX_SetZTexture
	// takes the last stage's texel).
	int ns = 2;
	for (int k = 0; k < 2; ++k) {
		if (!(k ? s_fogRMask || s_idFog : aMask)) continue;
		const bool idm = k && s_idFog && !s_idPair;   // the opaque IDs' image: 32 and up (of 6 bits) is unfogged
		const u8 stage = (u8)(GX_TEVSTAGE0 + ns++), map = k ? GX_TEXMAP5 : GX_TEXMAP4;
		GX_LoadTexObj(idm ? &s_edIdTex : k ? s_idPair ? &s_edPairFogTex : &s_fogRTex : &s_fogAMaskTex, map);
		GX_SetTevOrder(stage, GX_TEXCOORD0, map, GX_COLORNULL);
		GX_SetTevDirect(stage);
		GX_SetTevKAlphaSel(stage, idm ? GX_TEV_KASEL_1_2 : GX_TEV_KASEL_1);
		GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
		GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(stage, idm ? GX_CA_KONST : GX_CA_TEXA, idm ? GX_CA_TEXA : k ? GX_CA_ZERO : GX_CA_KONST, GX_CA_APREV, GX_CA_ZERO);
		GX_SetTevAlphaOp(stage, idm ? GX_TEV_COMP_A8_GT : GX_TEV_COMP_A8_EQ, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetAlphaCompare(GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0);
	}
	if (s_fogMask == kFogMaskCi) {
		// one more stage passes the result through and samples the clear image's depths
		const u8 stage = (u8)(GX_TEVSTAGE0 + ns++);
		GX_LoadTexObj(&s_ciZTex, GX_TEXMAP2);
		GX_SetTevOrder(stage, GX_TEXCOORD0, GX_TEXMAP2, GX_COLORNULL);
		GX_SetTevDirect(stage);
		GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
		GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetZTexture(GX_ZT_REPLACE, GX_TF_Z24X8, 0);
	}
	GX_SetNumTevStages((u8)ns);
	gxDs3dFogMaskZ();
	gxDs3dZLoc(s_fogMask != kFogMaskCi);   // (no depth write; the clear image's depths come from the last stage)

	if (s_gateFogColor) {
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL);
		GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL);
#ifdef DSA_GXGEOM_MUTATE_FOGCONSTALPHA
		GX_SetTevKAlphaSel(GX_TEVSTAGE1, GX_TEV_KASEL_1_2);   // debug: constant 1/2 alpha, no texture/indirect involved
		GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
#else
		GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
#endif
		GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
		GX_SetColorUpdate(GX_TRUE);
		// The blend's alpha (weight * weight + ...) is not the CPU's; alpha is the pass below.
		GX_SetAlphaUpdate(GX_FALSE);
		gxDs3dFogQuad(clearZ);
	}
	if (aBlend) {
		// s_fogClear: any alpha a under the fog, so a' = ((128 - f) a + fa f) >> 7 per pixel (within 1 of the
		// CPU's), over every pixel: f is 0 where a polygon has no fog, which leaves a as it is.
		// Three stages after the masked weight: x = 8 a', x + 8 (= a6, two bits up), 0 for a' = 0 (a hole).
		gxDs3dFogAlphaTlut();
		GX_LoadTexObj(&s_fogAMaskTex, GX_TEXMAP4);
		GX_SetTevKColor(GX_KCOLOR1, (GXColor){ 0, 0, 0, (u8)(8 * ((gfx3d.fogColor >> 16) & 0x1F)) });
		GX_SetTevKColor(GX_KCOLOR2, (GXColor){ 0, 0, 0, 8 });
		GX_SetTevKColor(GX_KCOLOR3, (GXColor){ 0, 0, 0, 7 });
		if (!s_gateFogColor) {
			GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL);
			GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL);
			GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
		}
		for (int k = 0; k < 3; ++k) {
			const u8 stage = (u8)(GX_TEVSTAGE0 + ns++);
			GX_SetTevOrder(stage, GX_TEXCOORD0, GX_TEXMAP4, GX_COLORNULL);
			GX_SetTevDirect(stage);
			GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
			GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
			GX_SetTevKAlphaSel(stage, k == 0 ? GX_TEV_KASEL_K1_A : k == 1 ? GX_TEV_KASEL_K2_A : GX_TEV_KASEL_K3_A);
			if (k == 0) GX_SetTevAlphaIn(stage, GX_CA_TEXA, GX_CA_KONST, GX_CA_APREV, GX_CA_ZERO);
			else if (k == 1) GX_SetTevAlphaIn(stage, GX_CA_KONST, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
			else GX_SetTevAlphaIn(stage, GX_CA_APREV, GX_CA_KONST, GX_CA_A0, GX_CA_ZERO);
			GX_SetTevAlphaOp(stage, k == 2 ? GX_TEV_COMP_A8_GT : GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, k == 1 ? GX_TEVREG0 : GX_TEVPREV);
		}
		GX_SetNumTevStages((u8)ns);
		GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
		GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
		GX_SetColorUpdate(GX_FALSE);
		GX_SetAlphaUpdate(GX_TRUE);
		gxDs3dFogQuad(clearZ);
		GX_SetColorUpdate(GX_TRUE);
	} else if (s_gateFogAlpha) {
		// Task fog-edge: the CPU blends alpha toward the fog alpha as well. Every pixel the
		// mask passes is at alpha 31 before fog (an opaque polygon, a translucent one over a
		// clear of alpha 31, or that clear), so a' is a function of the depth alone: written
		// straight from the alpha LUT, colour untouched. Only gxDs3dGeomFrameNeedsAlpha frames,
		// whose pass runs in an RGBA6 EFB and is read back (gxDsEngineA3dReadback).
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD1, GX_TEXMAP3, GX_COLORNULL);
		GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP3, GX_COLORNULL);
		GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
		GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
		GX_SetColorUpdate(GX_FALSE);
		GX_SetAlphaUpdate(GX_TRUE);
		gxDs3dFogQuad(clearZ);
		GX_SetColorUpdate(GX_TRUE);
	}
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetTevDirect(GX_TEVSTAGE0);
	GX_SetTevDirect(GX_TEVSTAGE1);
	if (s_fogMask == kFogMaskCi) GX_SetZTexture(GX_ZT_DISABLE, GX_TF_Z8, 0);
	GX_SetNumTevStages(1);

	// Restore what this draw doesn't own the caller relying on (mirrors
	// gxDs3dSetupCommonState's own contract): the next thing to run in
	// gx_ds_engine_impl.inc is gxDsBSetup2DState(), which sets its own num-tex-gens,
	// tev stages, chan count and vertex format from scratch, so nothing further needs
	// resetting here beyond leaving indirect stages at a sane count.
	GX_SetNumIndStages(0);
	GX_SetNumTexGens(1);
}

// The screen-sized buffers of the passes above; each is made again on its next use.
static void gxDs3dScreenBufsFree()
{
	const auto drop = [](auto &p) { free(p); p = nullptr; };
	drop(s_tagSaveBuf); drop(s_tagLoBuf); drop(s_tagHiBuf); drop(s_tagCarryBuf);
	gxDs3dShadowKeepFree();
	drop(s_shSBuf); drop(s_shCntBuf); drop(s_shIdBuf); drop(s_fogRBuf);
	drop(s_edIdBuf);
	drop(s_fogZTexData); drop(s_fogZMTexData); drop(s_fogAMaskData);
	s_dlSize = 0;   // (the recording draws with them)
}

void gxDs3dSetScale(int sx, int sy)
{
	if (sx == s_sx && sy == s_sy) return;
	if (sx * sy > 1 && s_scrArea == 1) {
		gxDs3dGpuReuseWait();
		gxDs3dScreenBufsFree();
		s_scrArea = 4;
	}
	s_sx = sx; s_sy = sy;
	if (s_tagSaveBuf) gxDs3dScreenTex(&s_tagSaveTex, s_tagSaveBuf, GX_TF_RGBA8);
	if (s_tagLoBuf) {
		gxDs3dScreenTex(&s_tagLoTex, s_tagLoBuf, GX_TF_I8);
		gxDs3dScreenTex(&s_tagHiTex, s_tagHiBuf, GX_TF_I8);
	}
	if (s_tagCarryBuf) gxDs3dScreenTex(&s_tagCarryTex, s_tagCarryBuf, GX_TF_I8);
	for (int k = 0; k < kShKeepMax; ++k) if (s_shKeepBuf[k]) gxDs3dScreenTex(&s_shKeepTex[k], s_shKeepBuf[k], GX_TF_I8);
	if (s_shSBuf) gxDs3dScreenTex(&s_shSTex, s_shSBuf, GX_TF_I8);
	if (s_shCntBuf) { gxDs3dScreenTex(&s_shCntTex, s_shCntBuf, GX_TF_I8); gxDs3dScreenTex(&s_shIdTex, s_shIdBuf, GX_TF_I8); }
	if (s_fogRBuf) gxDs3dScreenTex(&s_fogRTex, s_fogRBuf, GX_TF_I8);
	if (s_edIdBuf) gxDs3dScreenTex(&s_edIdTex, s_edIdBuf, GX_TF_I8);
}

// ROM change (NDS_ReleaseGame, GPU drained): frees every buffer made on demand above and forgets
// what they held.
void gxDs3dRenderShutdown()
{
	gxDs3dDeqFree();
	const auto drop = [](auto &p) { free(p); p = nullptr; };
	while (s_texCount) gxDs3dTexFree(s_texCount - 1);
	drop(s_tex); drop(s_texK); drop(s_texNext); s_texCap = 0;
	s_texLastHit = 0; s_texPrepSeq = s_prepSeq = 0xFFFFFFFF; s_prepOk = false;
	s_texUseList = NULL; s_texUseCount = -1; s_visKey.valid = false;
	drop(s_toonLutBuf); s_toonLutValid = false;
	drop(s_planVerts); s_planVertCap = s_planVertCount = 0; s_planPolyCount = 0;
	drop(s_ciColor); drop(s_ciDep); drop(s_ciFog); drop(s_ciZData); drop(s_ciTexData);
	s_ciKey.valid = s_ciFogKey.valid = s_ciFogOn = false; s_ciSeq = 0xFFFFFFFF;
	drop(s_shBoxState); drop(s_shPolyBox); s_shBoxCap = 0;
	gxDs3dScreenBufsFree();
	s_sx = s_sy = s_scrArea = 1;
	drop(s_dl); s_dlCap = s_dlSize = 0; s_dlWant = kDlMin;
	drop(s_fogLutTexData); drop(s_fogALutTexData); s_fogLutValid = false;
	drop(s_edLutBuf);
}
