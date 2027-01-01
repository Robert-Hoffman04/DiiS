// SPDX-License-Identifier: CC0-1.0
//
// DS Engine A (main screen) 3D-LAYER / DISPCNT / CAPTURE fixture for the GX 2D compositor
// (source/gx/gx_ds_engine_impl.inc built as Engine A).
//
// Static scenes (the 3D list is re-submitted identically every frame, so a capture at any
// frame past boot is byte-stable), one per build (-DA3_CASE=N), A/B-compared GX vs
// forced-CPU (-DDSA_FORCE_CPU). The sub engine shows a flat backdrop.
// Main-engine layers (4bpp noisy text BGs with ~35% transparent texels, like fxrom):
//   BG0 = the 3D layer (BG0CNT priority given per case, default 1)
//   BG1 = priority 3   BEHIND the 3D           BG2 = priority 2   behind the 3D
//   BG3 = priority 0   IN FRONT of the 3D      + 4 sprites, 32x32, priority 0 / 2
// 3D scene (default): a large opaque gradient triangle pair, a smaller triangle in front, and
// a clear colour with alpha 0 (holes -> the 2D layers behind show through) unless the case
// says "cover" (clear colour alpha 31 = the 3D layer covers every pixel).
//
//   0  cover: BG3 alpha-blend 1st target over 3D only (BLDCNT t2 = BG0), EVA 10 / EVB 6
//      (SM64DS's in-game configuration)                              -> engaged, native alpha
//   1  holes, no effects                                              -> engaged
//   2  holes, BG0HOFS = 37                                            -> engaged (two spans)
//   3  holes, BG0HOFS = 300 (> 256)                                   -> engaged
//   4  holes, BG0HOFS 0 -> 100 at line 96 (HBlank IRQ)                -> engaged, 2 bands
//   5  translucent polygons (alpha 12), no 2nd targets                -> engaged (drawn opaque, as the CPU does)
//   6  translucent polygons + BLDCNT 2nd targets BG1|BG2|BD           -> BAIL 3dtrans
//   7  cover, brighten (BG0 1st target, EVY 8)                        -> engaged, faded 3D
//   8  holes, brighten BG0 + 2nd target = backdrop only               -> BAIL 3dfade
//   9  holes, brighten BG0 + 2nd targets BG1|BG2|OBJ|BD (all beneath) -> engaged, 3D NOT faded
//  10  holes, WIN0 (BG0|OBJ inside, BG1|BG2|BG3 outside)              -> engaged
//  11  holes, alpha effect with BG0 as 1st target (never applied to 3D)-> engaged
//  12  fog + edge marking + antialiasing in the 3D scene               -> engaged
//  13  holes, MASTER_BRIGHT down 8                                    -> engaged
//  14  3D at priority 3, BG1 priority 3 (same tier), BG2 priority 0   -> engaged (tier order)
//  15  DISPCNT BG0_3D cleared at line 96 (BG0 is then a text BG)      -> engaged, 2 bands
//  16  holes, POWCNT DISPSWAP (main engine on the BOTTOM screen)      -> engaged, offset swapped
//  17  holes, display capture armed every frame (dest bank C)         -> BAIL capture
//  18  DISPCNT display mode 2 (VRAM framebuffer, bank C)              -> BAIL dispmode
//  19  DISPCNT display mode 0 (white)                                 -> BAIL dispmode
//  20  holes, semi-transparent sprite over 3D, 2nd targets BG0|BD     -> BAIL blendunder
//  21  cover, BG3 alpha over 3D + a semi-transparent sprite (2nd = BG0|BG3) -> engaged (both native)
//  22  holes, BG1 (lowest priority) alpha, 2nd targets BG2|BD (control: nothing but the backdrop beneath BG1) -> engaged
//  23  DISPCNT display mode 3 (FIFO)                                  -> BAIL dispmode
//  24  mosaic on BG1                                                  -> BAIL mosaic
//  25  same as case 6 (BLDCNT 2nd targets BG1|BG2|BD, priorities/config identical) but the 3D
//      list is never submitted (BG0's 3D slot stays enabled in DISPCNT/BG0CNT, fully transparent
//      every pixel) -- isolates whether BG1-3's own GX draw is correct in this exact
//      window-region/2nd-target config with the 3D layer contributing nothing (task
//      13d-blendleaklead's next lead / this task, "13d-bg13only")
//  26  same as case 6's BLDCNT/priorities but DISPCNT BG0_3D is off entirely (BG0 is a plain text
//      BG, not routed through the 3D-layer/mask3d path at all) -- the other half of the "test it
//      both ways" instruction
//  27  item 13e minimal fixture: ONE flat-coloured opaque untextured triangle (no per-vertex
//      colour variation, no quad, no second polygon), Z-buffer mode (glFlush WITHOUT
//      GL_WBUFFERING -- every other case in this file uses W-buffering). Deliberately simpler
//      than case 0: this is the true first byte-exact target for the GX geometry pass
//      (task 13e / docs/ARCHITECTURE.md's "suggested first
//      fixture"), proving vertex placement + depth before any texturing/lighting/translucency
//      plumbing is layered on. holes (clear alpha 0), no effects -> engaged like case 1.
//  28  item 13e-precision fixture (Task 13e-precision): FOUR flat-coloured
//      opaque untextured triangles, Z-buffer mode, an extra X-axis rotation stacked on the usual
//      27-degree Y rotation (genuinely off-axis, not aligned to either screen axis), spanning a
//      wide depth range (near/steeply-oblique, far/small, and a long thin sliver placed close to
//      the left frustum edge) -- built specifically to stress GxFast's real-GX-matrix-hardware
//      transform against the CPU fixed-point reference, since case 27's single small axis-aligned
//      triangle was proven too simple to expose any drift. Also exercises multi-polygon submission
//      (item 13e-slice's known gap: only ever tested with N=1). holes (clear alpha 0), no effects.
//  29  item 13f fog fixture (see the case body).
//  30  textured polygons: four textured quads + one textured
//      triangle, every opaque format (I4 colour-0 transparent, direct 16bpp with alpha-bit holes,
//      4x4 compressed in all four modes, I8, I2), clamp / repeat / repeat+flip / flip-only,
//      white vertex colour, Z-buffer mode, perspective tilt, isolated like 27/28.
//  31  case 30 with arbitrary per-vertex (Gouraud) colours: modulate precision (GxFast only).
//  32  case 28 in W-buffer mode (GL_WBUFFERING): intersecting untextured geometry, W depth.
//  33  case 30 in W-buffer mode: textured + intersecting, W depth (GxFast; GxAccurate bails).
//  34  translucent polygons: cover (clear alpha 31), blending +
//      alpha test (ref 5) on, one opaque Gouraud quad submitted between translucent ones (sorting),
//      untextured translucent triangles with depth-write (POLYGON_ATTR bit 11) on and off crossing
//      each other and the opaque quad in depth, an A3I5 quad of alpha 31 without depth write
//      (opaque texels write depth, translucent ones don't), an A5I3 quad of alpha 20 with depth
//      write, a direct-colour quad of alpha 16; all translucent IDs distinct. Z-buffer, manual sort.
//  35  case 34 in W-buffer mode.
//  36  case 34 plus two overlapping translucent quads with the SAME polygon ID (the second is
//      dropped where the first drew): GxFast bails `transid`.
//  37  diagnostic: case 34's opaque quad alone with four different vertex colours (a Gouraud
//      quad; the DS interpolates quads natively, GX splits them into two triangles).
//  38  clipped polygons: identity modelview, a textured floor
//      quad (direct, repeat) from behind the eye (w < 0) to beyond the far plane, also crossing
//      the left and bottom planes; a textured 4x4 quad (clamp) crossing the near, right and top
//      planes; a large flat untextured triangle crossing far, right, top and bottom, behind the
//      near floor and in front of the far floor (intersects it in depth). White/flat colours (GxAccurate's scope). Z-buffer.
//  39  case 38 in W-buffer mode.
//  40  case 38 with Gouraud colours on every vertex (GxFast: clipper-interpolated colours).
//  41-45  cases 1, 0, 11, 10, 2 in Z-buffer mode (3D below BG3/sprites: the GX pass as a texture).
//  46  translucent polygon-ID rule (the GxFast tag pass): case 34's setup with same-ID runs only.
//      Run of ID 21: a far triangle partly behind an opaque quad, a NEARER overlapping one with
//      depth write (dropped where the first drew, drawn where the first failed depth), an A5I3
//      quad (alpha-0 texels neither draw nor stamp); then ID 22 on top of them; then ID 21 again,
//      disjoint from its first run (two overlapping quads); then ID 23, a 300-triangle fan whose
//      k-th triangle only wins the sliver it adds (tags past 255).
//  47  toon shading: POLYGON_ATTR mode 2, Z-buffer, isolated like 30.
//      A toon table of arbitrary entries except 0 (0,31,31) and 31 (31,0,31); untextured toon
//      triangle + quad (flat red, Gouraud green/blue, which toon ignores) crossing a modulate
//      Gouraud triangle in depth; two textured toon quads (I8 repeat+flip at index 31, direct
//      at index 0: entries with 0/31 channels, GxAccurate's texcolor scope).
//  48  case 47 with the textured quads at indexes 20/9 (arbitrary entries): GxFast only.
//  49  case 47 in highlight mode (DISP3DCNT bit 1) without the textured quads (untextured
//      highlight = toon on the CPU rasterizer) -> engaged; 50: with them -> BAIL toon.
//  51  shadow volumes (POLYGON_ATTR mode 3), SM64DS's
//      layout: a box of mask polygons (ID 0, back faces) then the same box as draw polygons
//      (front faces, alpha 15), straddling an opaque floor (ID 1) and an opaque block (ID 3).
//      Cover, blending on, Z-buffer, manual sort, isolated like 30. GxFast engaged.
//  52  counter > 1 and carried between groups: masks of two overlapping boxes, the draws of
//      the first (ID 5), then the draws of the second (ID 6, overlapping the first's: GX
//      splits them into a group of their own that sees the leftover counter); a translucent
//      triangle; then a third box (masks + draws, ID 7) over the first.
//  53  receivers with the draw's polygon ID: the floor's left half has ID 5 = the draw's ID
//      (the shadow must be rejected there, opaque-ID texture), the right half ID 1.
//  54  shadow colour: draws of alpha 24 with Gouraud vertex colours, depth write (bit 11),
//      an A5I3 texture set (ignored by shadow shading), then a translucent quad inside the volume.
//  55  bail control: masks of two boxes, then the draws of both in ONE run with overlapping
//      outlines -> GxFast BAILs `shadow`.
//  58  depth-equal decals (POLYGON_ATTR bit 14, Task gxfast-depthequal), W-buffer: an opaque
//      base plane (two triangles), an opaque occluder in front of part of it, then decals
//      tessellated differently from the base: an opaque flat quad on the plane, two opaque quads
//      0.03 off it (one nearer, one farther: rejected everywhere), all three past the base's top
//      edge, an A5I3 alpha-31 quad partly behind the occluder, and an alpha-16 quad overhanging
//      the base's right edge (the CPU rejects the overhangs). A second base quad redrawn with
//      its exact vertices as an opaque decal, then an A5I3 alpha-31 one (multi-pass texturing).
//      Cover, blending on, manual sort, isolated like 30. GxAccurate bails, GxFast engaged.
//  59  case 58 in Z-buffer mode.
//  60  alpha-31 polygons inside tagged runs (Task tidwhy-a31): case 34's setup. Run of ID 21: a
//      far triangle, an A5I3 alpha-31 quad nearer (half its texels a == 31), a triangle behind
//      that quad and one in front of it, both over the first (GxFast: two segments). ID 25: the
//      same with a bit-11 alpha-31 quad, then a second alpha-31 quad and a triangle behind it
//      (three segments). ID 23 / 24 / 23: the second ID-23 run carried, starting with an
//      alpha-31 quad over the first, then a triangle over both (carry + segment).
//  61  case 60's ID-21 run cut after its alpha-31 quad (a two-pass polygon in a tagged run;
//      -DDSA_GXGEOM_MUTATE_TWOPASSTEV drops its 0 < a < 31 texels).
//  62  rear-plane clear image (DISP3DCNT bit 14, Task clearimage) under case 28's four triangles:
//      colour from bank A as texture slot 2 (a gradient with alpha-0 blocks: holes), depth from bank
//      B as slot 3 (a ramp across the triangles' depth range, blocks at depth 0 that hide every
//      polygon and at 0x7FFF that hide none, the fog bit on odd columns: fog is off). GxFast engaged.
//  63  case 62 with CLRIMAGE_OFFSET x 83 / y 45 (the image wraps at 256 in both axes).
//  64  case 34 (translucent polygons, blending) over an all-opaque clear image, scrolled x 200 / y 7.
//  65-72  fog edge cases (Task fog-edge; GxFast). 65: case 29 (holes, fog alpha 24) with BLDCNT 2nd
//      target = backdrop, so the fogged 3D alpha shows. 66: 65 alpha-only (DISP3DCNT bit 6).
//      67: 65 with a fogged rear plane (CLEAR_COLOR bit 15, clear alpha 0). 68: case 29 cover
//      (clear alpha 31) with a fogged rear plane, fog alpha 31. 69: 68 with fog alpha 10 + 2nd
//      target backdrop. 70: case 62 (clear image) with fog, fog alpha 31, the fog bit on the
//      opaque odd-column texels only, fogged triangles. 71: case 64 with fog (fog bit on odd
//      columns, every polygon fogged). 72: case 62 with fog and the fog bit on alpha-0 texels too -> GxFast BAIL fog.
//  73-76  decal shading (POLYGON_ATTR mode 1, Task decal; GxFast). 73: case 31 (every opaque format, Gouraud
//      colours) as decal: colour-0 / alpha-bit holes show the vertex colour. 74: case 34 with every polygon decal
//      (untextured ones = material colour; A3I5 alpha 31 no depth write: all texels opaque; A5I3 alpha 20; direct
//      alpha 16) and Gouraud colours on the textured quads. 75: 74 with only the textured quads decal (decal /
//      modulate switching). 76: case 46 (tagged same-ID runs, the A5I3 quad's alpha-0 texels now draw and stamp) all decal.
//  77-83  shadow edge cases (Task shadow-cases; GxFast), case 51's scene. 77: masks and draws opaque (alpha 31, y-sorted
//      among the opaque polygons; the draws write colour, depth and ID 5). 78: opaque masks (alpha 31), translucent draws
//      (alpha 15). 79: invisible opaque masks (alpha 0), opaque draws with the block's ID 3 (rejected on it: the opaque-ID
//      pass in the opaque list). 80: depth-equal (bit 14): box masks, then a floor replica (the floor's own vertices) as
//      an EQUAL draw (ID 5); then a floor-replica EQUAL mask and an EQUAL red draw over it (rejected wherever the mask
//      counted). 81: masks + an off-screen draw inside a tagged ID-21 run (two overlapping triangles), the box's draws
//      after the run (was `shwhy` 1). 82: two marked runs (overlapping same-ID draws of two volumes each, IDs 5 and 6) on
//      disjoint parts of the screen (was `shwhy` 12). 83: 82 with the second pair over the first (was a
//      GxFast bail; now the first run's marks are taken out of the counter there, task N20).
//  98  shadows of several IDs through each other (Task N20, Mario Kart DS's fake item box): one group with two marked runs and
//      a single draw across both, then a marked run of two groups of which only the second meets an earlier run, then a single
//      volume over everything. GxFast engaged.
//  104  shadows over plain translucent polygons of their own ID (Task mkds-shpre, Mario Kart DS: the karts' shadow
//      sprites, then a thwomp's shadow volume, all ID 63): flat quads on the floor (ID 63; one textured with alpha-0
//      holes, two over each other), then two volumes of ID 63 whose draws overlap (the quads must not be darkened),
//      then an ID-6 volume over some of them (must darken them). GxFast engaged.
//  105  shadow volumes of one ID over each other with other polygons between (Task mkds-shchain, Mario Kart DS's mission
//      bosses): three volumes of ID 3, each over the one before (no pixel darkened twice), flat ID-61 quads between
//      them, away from the overlaps, two depth-writing ID-3 quads (bit 11) over each other under the third volume, partly
//      over the second (Task mkds-shchain: must not be darkened either), and an ID-6 volume beside them. GxFast engaged.
//  84-89  translucent polygons whose 3D alpha stays < 31 (Task trans-blendclear; GxFast), BLDCNT 2nd target = backdrop
//      so that alpha shows. 84: case 34 over a clear of alpha 0 (magenta: first fragments are written, not blended).
//      85: case 34 over a clear of alpha 12. 86: case 34 with blending off (DISP3DCNT bit 3). 87: 86 over a clear of
//      alpha 0. 88: case 46 (tagged same-ID runs) over a clear of alpha 0. 89: case 64 with the image's holes.
//  99-101  translucent polygons over a fogged rear plane whose alpha stays < 31 (Diddy Kong Racing DS; GxFast), case 34, 2nd
//      target backdrop. 99: clear alpha 0, fog alpha 31, every polygon fogged. 100: clear alpha 12, fog alpha 10, every
//      polygon fogged. 101: 99 with no polygon fogged.
//  102  case 56 with the left half's polygons writing depth (POLYGON_ATTR bit 11): a depth writer in a carried range
//      (Diddy Kong Racing DS; was GxFast BAIL transid).
//  103  solid textures (Fantasy Aquarium, N37): A3I5/A5I3 quads of alpha 31 whose texels are all of alpha 31, or 31 and 0, sent
//      between translucent polygons of the same and of other IDs, in front of and behind them; fog on, but nothing fogged.
//  90-93  matrices GxFast can't fold into GX's (Task gate-remaining). 90: case 31 with the clip matrix loaded as the
//      modelview and an identity projection (non-affine modelview bottom row; depth still affine in w). 91: 90 with
//      depth += x/32 (depth not affine in w). 92: 90 in W-buffer mode. 93: case 28 plus an opaque and a translucent
//      triangle with a vertex exactly at the eye (clip (0, 0, 0, 0), not clipped).
//  94-95  3D brighten/darken while the 3D layer is drawn as a texture (Task a3dtex-slow; BG3 in front). 94: holes,
//      darken BG0 EVY 6, no 2nd targets. 95: cover, darken BG0 and BG3 EVY 11.
//  96-97  windows + brighten/darken (Task winfade). With windows on, GPU.cpp fades the 3D layer wherever the
//      region's effect bit is set, BG0 1st target or not, and the backdrop by the previous line's stale blend1.
//      96: holes, WIN0 + darken EVY 9, 1st targets BG2|OBJ (not BG0), effect inside WIN0 only.
//      97: cover, WIN0 + WIN1 + brighten EVY 7, 1st target BG3 only, effect in WIN1 and outside.

#include <nds.h>
#include <stdio.h>
#include <math.h>

#ifndef A3_CASE
#define A3_CASE 0
#endif
// 32/33: cases 28/30 with GL_WBUFFERING (W-buffer depth mode).
#define A3_WBUF 0
// 73-76: decal (see the header). A3_PMODE: POLYGON_ATTR mode bits of textured polygons, A3_PMODEU untextured.
#define A3_PMODE 0
#define A3_PMODEU 0
#if A3_CASE >= 73 && A3_CASE <= 76
#undef A3_PMODE
#define A3_PMODE (1u << 4)
#if A3_CASE != 75
#undef A3_PMODEU
#define A3_PMODEU (1u << 4)
#endif
#if A3_CASE == 73
#undef A3_CASE
#define A3_CASE 31
#elif A3_CASE == 76
#undef A3_CASE
#define A3_CASE 46
#else
#undef A3_CASE
#define A3_CASE 34
#endif
#endif
// 90-93: unfoldable matrices / a vertex at the eye (see the header). A3_MTX: 1 fold, 2 fold + x depth, 3 eye.
#define A3_MTX 0
#if A3_CASE >= 90 && A3_CASE <= 93
#undef A3_MTX
#if A3_CASE == 91
#define A3_MTX 2
#elif A3_CASE == 93
#define A3_MTX 3
#else
#define A3_MTX 1
#endif
#if A3_CASE == 92
#undef A3_WBUF
#define A3_WBUF GL_WBUFFERING
#endif
#undef A3_CASE
#if A3_MTX == 3
#define A3_CASE 28
#else
#define A3_CASE 31
#endif
#endif
// 99-101: the same with a fogged rear plane (see the header). A3_TCFOG: case - 98.
#define A3_TCFOG 0
#if A3_CASE >= 99 && A3_CASE <= 101
#undef A3_TCFOG
#if A3_CASE == 99
#define A3_TCFOG 1
#elif A3_CASE == 100
#define A3_TCFOG 2
#else
#define A3_TCFOG 3
#endif
#undef A3_CASE
#define A3_CASE 34
#endif
// 84-89: translucent polygons whose 3D alpha stays < 31 (see the header). A3_TRANSBC: case - 83.
#define A3_TRANSBC 0
#if A3_CASE >= 84 && A3_CASE <= 89
#undef A3_TRANSBC
#if A3_CASE == 84
#define A3_TRANSBC 1
#elif A3_CASE == 85
#define A3_TRANSBC 2
#elif A3_CASE == 86
#define A3_TRANSBC 3
#elif A3_CASE == 87
#define A3_TRANSBC 4
#elif A3_CASE == 88
#define A3_TRANSBC 5
#else
#define A3_TRANSBC 6
#endif
#undef A3_CASE
#if A3_TRANSBC == 5
#define A3_CASE 46
#elif A3_TRANSBC == 6
#define A3_CASE 64
#else
#define A3_CASE 34
#endif
#endif
#if A3_CASE == 35
#undef A3_WBUF
#define A3_WBUF GL_WBUFFERING
#undef A3_CASE
#define A3_CASE 34
#endif
#define A3_SAMEID 0
#define A3_QUADPROBE 0
#if A3_CASE == 37
#undef A3_QUADPROBE
#define A3_QUADPROBE 1
#undef A3_CASE
#define A3_CASE 34
#endif
#define A3_TAGRUN 0
#if A3_CASE == 46
#undef A3_TAGRUN
#define A3_TAGRUN 1
#undef A3_CASE
#define A3_CASE 34
#endif
// 56: interleaved same-ID runs (Task gxfast-transid): the translucent-ID stamp carried
// across runs of other IDs, alpha-31 A5I3 polygons in a tagged run and in a carried range.
#define A3_CARRY 0
#define A3_CARRYZ 0
#if A3_CASE == 102
#undef A3_CARRYZ
#define A3_CARRYZ T_ZW
#undef A3_CASE
#define A3_CASE 56
#endif
#if A3_CASE == 56
#undef A3_CARRY
#define A3_CARRY 1
#undef A3_CASE
#define A3_CASE 34
#endif
// 60: alpha-31 polygons overlapped inside tagged runs (Task tidwhy-a31).
#define A3_A31RUN 0
// 103: solid textures of translucent formats (see the header).
#define A3_SOLID 0
#if A3_CASE == 103
#undef A3_SOLID
#define A3_SOLID 1
#undef A3_CASE
#define A3_CASE 34
#endif
#if A3_CASE == 60 || A3_CASE == 61
#undef A3_A31RUN
#if A3_CASE == 61
#define A3_A31RUN 2
#else
#define A3_A31RUN 1
#endif
#undef A3_CASE
#define A3_CASE 34
#endif
#if A3_CASE == 36
#undef A3_SAMEID
#define A3_SAMEID 1
#undef A3_CASE
#define A3_CASE 34
#endif
#define A3_DECAL 0
#if A3_CASE == 58 || A3_CASE == 59
#undef A3_DECAL
#define A3_DECAL 1
#if A3_CASE == 58
#undef A3_WBUF
#define A3_WBUF GL_WBUFFERING
#endif
#undef A3_CASE
#define A3_CASE 34
#endif
#define A3_CLIPGOURAUD 0
// 65-72: fog edge cases (see the header). A3_FOGEDGE: the variant (1-8); A3_PFOG: POLY_FOG on case 28's triangles.
#define A3_FOGEDGE 0
#if A3_TCFOG == 1 || A3_TCFOG == 2
#define A3_PFOG POLY_FOG
#else
#define A3_PFOG 0
#endif
#if A3_CASE >= 65 && A3_CASE <= 72
#undef A3_FOGEDGE
#if A3_CASE == 65
#define A3_FOGEDGE 1
#elif A3_CASE == 66
#define A3_FOGEDGE 2
#elif A3_CASE == 67
#define A3_FOGEDGE 3
#elif A3_CASE == 68
#define A3_FOGEDGE 4
#elif A3_CASE == 69
#define A3_FOGEDGE 5
#elif A3_CASE == 70
#define A3_FOGEDGE 6
#elif A3_CASE == 71
#define A3_FOGEDGE 7
#else
#define A3_FOGEDGE 8
#endif
#undef A3_CASE
#if A3_FOGEDGE <= 5
#define A3_CASE 29
#elif A3_FOGEDGE == 7
#undef A3_PFOG
#define A3_PFOG POLY_FOG
#define A3_CASE 64
#else
#undef A3_PFOG
#define A3_PFOG POLY_FOG
#define A3_CASE 62
#endif
#endif
// 62-64: rear-plane clear image (see the header). A3_CLRIMG: 1 plain, 2 scrolled, 3 opaque + scrolled.
#define A3_CLRIMG 0
#if A3_CASE >= 62 && A3_CASE <= 64
#undef A3_CLRIMG
#if A3_CASE == 62
#define A3_CLRIMG 1
#elif A3_CASE == 63
#define A3_CLRIMG 2
#else
#define A3_CLRIMG 3
#endif
#undef A3_CASE
#if A3_CLRIMG == 3
#define A3_CASE 34
#else
#define A3_CASE 28
#endif
#endif
// 47-50: toon/highlight (see the header). A3_TOONIDX: the two textured quads' toon indexes
// (-1: no textured quads). A3_HILITE: DISP3DCNT highlight mode.
#define A3_TOONIDX 31, 0
#define A3_HILITE 0
// 51-55: shadow volumes (see the header). A3_SHADOW: the variant (1-5).
#define A3_SHADOW 0
#if (A3_CASE >= 51 && A3_CASE <= 55) || (A3_CASE >= 77 && A3_CASE <= 83) || A3_CASE == 98 || A3_CASE == 104 || A3_CASE == 105
#undef A3_SHADOW
#if A3_CASE == 77
#define A3_SHADOW 6
#elif A3_CASE == 78
#define A3_SHADOW 7
#elif A3_CASE == 79
#define A3_SHADOW 8
#elif A3_CASE == 80
#define A3_SHADOW 9
#elif A3_CASE == 81
#define A3_SHADOW 10
#elif A3_CASE == 82
#define A3_SHADOW 11
#elif A3_CASE == 83
#define A3_SHADOW 12
#elif A3_CASE == 98
#define A3_SHADOW 13
#elif A3_CASE == 104
#define A3_SHADOW 14
#elif A3_CASE == 105
#define A3_SHADOW 15
#elif A3_CASE == 51
#define A3_SHADOW 1
#elif A3_CASE == 52
#define A3_SHADOW 2
#elif A3_CASE == 53
#define A3_SHADOW 3
#elif A3_CASE == 54
#define A3_SHADOW 4
#else
#define A3_SHADOW 5
#endif
#undef A3_CASE
#define A3_CASE 51
#endif
#if A3_CASE >= 47 && A3_CASE <= 50
#if A3_CASE == 48
#undef A3_TOONIDX
#define A3_TOONIDX 20, 9
#elif A3_CASE == 49
#undef A3_TOONIDX
#define A3_TOONIDX -1, -1
#endif
#if A3_CASE >= 49
#undef A3_HILITE
#define A3_HILITE 1
#endif
#undef A3_CASE
#define A3_CASE 47
#endif
#if A3_CASE == 39 || A3_CASE == 40
#if A3_CASE == 39
#undef A3_WBUF
#define A3_WBUF GL_WBUFFERING
#else
#undef A3_CLIPGOURAUD
#define A3_CLIPGOURAUD 1
#endif
#undef A3_CASE
#define A3_CASE 38
#endif
#if A3_CASE == 32 || A3_CASE == 33
#undef A3_WBUF
#define A3_WBUF GL_WBUFFERING
#if A3_CASE == 32
#undef A3_CASE
#define A3_CASE 28
#else
#undef A3_CASE
#define A3_CASE 30
#endif
#endif

// 41-45: cases 1/0/11/10/2 in Z-buffer mode ("3D at its real
// priority": BG3 and sprites sit above BG0/3D, so the GX pass is drawn to a texture; Z-buffer so
// GxAccurate takes them too). 41 holes; 42 cover + BG3 alpha over 3D; 43 3D as alpha 1st target
// over BG1/backdrop; 44 WIN0; 45 BG0HOFS 37.
#define A3_ZBUF 0
#if A3_CASE >= 41 && A3_CASE <= 45
#undef A3_ZBUF
#define A3_ZBUF 1
#if A3_CASE == 41
#undef A3_CASE
#define A3_CASE 1
#elif A3_CASE == 42
#undef A3_CASE
#define A3_CASE 0
#elif A3_CASE == 43
#undef A3_CASE
#define A3_CASE 11
#elif A3_CASE == 44
#undef A3_CASE
#define A3_CASE 10
#else
#undef A3_CASE
#define A3_CASE 2
#endif
#endif

#define R16(a) (*(volatile u16 *)(a))
#define R32(a) (*(volatile u32 *)(a))
#define M_DISPCNT R32(0x04000000)
#define M_BG0CNT  R16(0x04000008)
#define M_BG0HOFS R16(0x04000010)
#define M_WIN0H   R16(0x04000040)
#define M_WIN0V   R16(0x04000044)
#define M_WIN1H   R16(0x04000042)
#define M_WIN1V   R16(0x04000046)
#define M_WININ   R16(0x04000048)
#define M_WINOUT  R16(0x0400004A)
#define M_MOSAIC  R16(0x0400004C)
#define M_BLDCNT  R16(0x04000050)
#define M_BLDALPHA R16(0x04000052)
#define M_BLDY    R16(0x04000054)
#define M_DISPCAPCNT R32(0x04000064)
#define M_MBRIGHT R16(0x0400006C)

#define L_BG0 1
#define L_BG1 2
#define L_BG2 4
#define L_BG3 8
#define L_OBJ 16
#define L_BD  32

#define VRAMA ((u8 *)0x06000000)

static u8 hashb(int a, int b) { u32 h = (u32)a * 2654435761u ^ (u32)b * 40503u; h ^= h >> 13; h *= 0x5bd1e995; return (u8)(h >> 11); }

static void fillTiles4(u8 *dst, int nTiles, int seed)
{
	for (int t = 0; t < nTiles; t++)
		for (int y = 0; y < 8; y++)
			for (int x = 0; x < 4; x++) {
				u8 lo = hashb(t + seed * 977, y * 8 + x * 2) % 16, hi = hashb(t + seed * 977, y * 8 + x * 2 + 1) % 16;
				if (lo < 11) lo = 0;
				if (hi < 11) hi = 0;
				if (t == 0) lo = hi = 0;
				dst[t * 32 + y * 4 + x] = (u8)(lo | (hi << 4));
			}
}

static void setup2D(int bg0Prio, int bg1Prio, int bg2Prio, int bg3Prio)
{
	vramSetBankA(VRAM_A_MAIN_BG);
	vramSetBankB(VRAM_B_MAIN_SPRITE);
	for (int i = 0; i < 0x20000; i++) VRAMA[i] = 0;
	for (int i = 0; i < 256; i++) {
		BG_PALETTE[i]     = RGB15((i * 5 + 9) & 31, (i * 11 + 4) & 31, (i * 7 + 17) & 31);
		SPRITE_PALETTE[i] = RGB15((i * 13 + 3) & 31, (i * 3 + 20) & 31, (i * 9 + 1) & 31);
	}
	BG_PALETTE[0] = RGB15(6, 21, 13); // backdrop
	// tiles: char blocks 0..2 (16KB each: BG3+BG0-text / BG1 / BG2), maps at screen blocks 24..27 (2KB each, 0xC000..)
	fillTiles4(VRAMA + 0x0000, 64, 1);
	fillTiles4(VRAMA + 0x4000, 64, 2);
	fillTiles4(VRAMA + 0x8000, 64, 3);
	for (int b = 0; b < 4; b++) {
		u16 *m = (u16 *)(VRAMA + 0xC000 + b * 0x800);
		for (int i = 0; i < 32 * 32; i++)
			m[i] = (u16)((hashb(i, 31 + b) % 64) | (((hashb(i, 77 + b)) & 3) << 10) | (((hashb(i, 5 + b)) & 15) << 12));
	}
	// BG0's text form (used only when a case turns the 3D bit off for part of the frame)
	M_BG0CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(27) | BG_TILE_BASE(0) | BG_PRIORITY(bg0Prio);
	REG_BG1CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(24) | BG_TILE_BASE(1) | BG_PRIORITY(bg1Prio);
	REG_BG2CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(25) | BG_TILE_BASE(2) | BG_PRIORITY(bg2Prio);
	REG_BG3CNT = BG_32x32 | BG_COLOR_16 | BG_MAP_BASE(26) | BG_TILE_BASE(0) | BG_PRIORITY(bg3Prio);
}

static u16 *gfxA;
static void setupObjs(int semiMask)
{
	oamInit(&oamMain, SpriteMapping_1D_32, false);
	gfxA = oamAllocateGfx(&oamMain, SpriteSize_32x32, SpriteColorFormat_16Color);
	fillTiles4((u8 *)gfxA, 16, 9);
	static const int px[4] = { 8, 100, 180, 30 };
	static const int py[4] = { 10, 20, 8, 110 };
	for (int i = 0; i < 4; i++) {
		oamSet(&oamMain, i, px[i], py[i], (i & 1) ? 2 : 0, i & 7, SpriteSize_32x32, SpriteColorFormat_16Color, gfxA, -1, false, false, false, false, false);
		if (semiMask & (1 << i)) oamMain.oamMemory[i].blendMode = OBJMODE_BLENDED;
	}
	for (int i = 4; i < 128; i++) oamMain.oamMemory[i].isHidden = true;
}

#if A3_CASE == 30 || A3_CASE == 31 || A3_CASE == 38 || A3_CASE == 47
// Textured-polygon fixture ("Textured polygons"): every
// opaque texture format, noisy texels so any texel mis-selection shows, colour-0 and
// alpha-bit holes, clamp / repeat / flip, Z-buffer mode with one overlapping triangle.
// Textures are written straight to LCDC VRAM and selected with raw TEXIMAGE_PARAM /
// PLTT_BASE writes (libnds's allocator left every texture blank on DeSmuME).
// Bank C = texture slot 0, bank D = slot 1 (4x4 index data), bank E = palettes.
#define TEXP(addr, sz, tz, fmt) ((u32)((addr) >> 3) | ((u32)(sz) << 20) | ((u32)(tz) << 23) | ((u32)(fmt) << 26))
#define T_RS (1u << 16)
#define T_RT (1u << 17)
#define T_FS (1u << 18)
#define T_FT (1u << 19)
#define T_C0 (1u << 29)
static const u32 texI4   = TEXP(0x1000, 2, 2, 3) | T_C0;                        // 32x32 I4, colour 0 transparent, clamp
static const u32 texRGBA = TEXP(0x2000, 1, 1, 7) | T_RS | T_RT;                 // 16x16 direct, alpha-bit holes, repeat
static const u32 tex4x4  = TEXP(0x0000, 2, 2, 5);                               // 32x32 4x4-compressed, all 4 modes, clamp
static const u32 texI8   = TEXP(0x3000, 1, 2, 4) | T_RS | T_RT | T_FS | T_FT;   // 16x32 I8, repeat + flip
static const u32 texI2   = TEXP(0x4000, 0, 0, 2) | T_RS | T_FT;                 // 8x8 I2, repeat S, flip-only T (= clamp)
static const u32 palMain = 0x0000 >> 4, palI2 = 0x1000 >> 3;

static void texSetup(void)
{
	vramSetBankC(VRAM_C_LCD);
	vramSetBankD(VRAM_D_LCD);
	vramSetBankE(VRAM_E_LCD);
	u8 *c = (u8 *)VRAM_C, *d = (u8 *)VRAM_D;
	u16 *e = (u16 *)VRAM_E;
	for (int i = 0; i < 256; i++) e[i] = RGB15(hashb(i, 3) & 31, hashb(i, 4) & 31, hashb(i, 5) & 31);
	for (int i = 0; i < 4; i++) e[0x800 + i] = RGB15(hashb(i, 6) & 31, hashb(i, 7) & 31, hashb(i, 8) & 31);
	for (int i = 0; i < 64 * 4; i++) c[i] = hashb(i, 31);                                   // 4x4 texels
	for (int i = 0; i < 64; i++) ((u16 *)d)[i] = (u16)(((i & 3) << 14) | ((i * 3) & 0x7F));  // mode, pal offset
	for (int i = 0; i < 32 * 32 / 2; i++) c[0x1000 + i] = hashb(i, 11);
	for (int i = 0; i < 16 * 16; i++)
		((u16 *)(c + 0x2000))[i] = (u16)((hashb(i, 21) | (hashb(i, 22) << 8)) & 0x7FFF) | ((hashb(i, 23) & 3) ? 0x8000 : 0);
	for (int i = 0; i < 16 * 32; i++) c[0x3000 + i] = hashb(i, 41);
	for (int i = 0; i < 8 * 8 / 4; i++) c[0x4000 + i] = hashb(i, 51);
	vramSetBankC(VRAM_C_TEXTURE_SLOT0);
	vramSetBankD(VRAM_D_TEXTURE_SLOT1);
	vramSetBankE(VRAM_E_TEX_PALETTE);
}

static int vcol;
static void tcol(void)
{
#if A3_CASE == 31 || A3_CLIPGOURAUD
	++vcol;
	glColor3b(hashb(vcol, 61), hashb(vcol, 62), hashb(vcol, 63));   // Gouraud, arbitrary colours
#else
	glColor3b(255, 255, 255);
#endif
}

static void texQuad(u32 tex, float x0, float y0, float x1, float y1, float z, int s0, int t0, int s1, int t1)
{
	GFX_TEX_FORMAT = tex;
	GFX_PAL_FORMAT = palMain;
	glBegin(GL_QUADS);
		tcol(); glTexCoord2t16(inttot16(s0), inttot16(t0)); glVertex3f(x0, y1, z);
		tcol(); glTexCoord2t16(inttot16(s0), inttot16(t1)); glVertex3f(x0, y0, z);
		tcol(); glTexCoord2t16(inttot16(s1), inttot16(t1)); glVertex3f(x1, y0, z);
		tcol(); glTexCoord2t16(inttot16(s1), inttot16(t0)); glVertex3f(x1, y1, z);
	glEnd();
}

#if A3_MTX == 1 || A3_MTX == 2
// 90-92: the current clip matrix as the modelview, identity projection (91: depth += x/32).
static void a3MtxFold(void)
{
	int clip[16];
	glGetFixed(GL_GET_MATRIX_CLIP, clip);
#if A3_MTX == 2
	for (int c = 0; c < 4; ++c) clip[4 * c + 2] += clip[4 * c + 0] / 32;
#endif
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadMatrix4x4((const m4x4 *)clip);
}
#endif

static void texScene(void)
{
	vcol = 0;
	glRotatef(10.0f, 1.0f, 0.0f, 0.0f);
#if A3_MTX == 1 || A3_MTX == 2
	a3MtxFold();
#endif
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1) | A3_PMODE);
	texQuad(texI4,   -1.5f,  0.05f, -0.05f, 1.0f, 0.0f,   0,   0, 32, 32);   // clamp, 1 texel ~ 1.5 px
	texQuad(texRGBA,  0.05f, 0.05f,  1.5f,  1.0f, 0.0f,   0,   0, 40, 28);   // repeat
	texQuad(tex4x4,  -1.5f, -1.0f,  -0.05f, -0.05f, 0.0f, -3,  -2, 35, 36);  // clamp beyond both edges
	texQuad(texI8,    0.05f, -1.0f,  1.5f, -0.05f, 0.0f, -16, -8, 40, 56);  // repeat + mirror
	// in front, crossing all four quads' depth (tilted in z): depth test between textured polys
	GFX_TEX_FORMAT = texI2;
	GFX_PAL_FORMAT = palI2;
	glBegin(GL_TRIANGLES);
		tcol(); glTexCoord2t16(inttot16(0),  inttot16(-4)); glVertex3f(-0.6f,  0.6f, 0.3f);
		tcol(); glTexCoord2t16(inttot16(0),  inttot16(12)); glVertex3f(-0.6f, -0.6f, -0.3f);
		tcol(); glTexCoord2t16(inttot16(29), inttot16(4));  glVertex3f( 0.8f,  0.0f, 0.3f);
	glEnd();
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);   // Z-buffer mode (W-buffer for case 33)
}

#if A3_CASE == 47
// Toon fixture (case 47-50). A vertex's toon index is its 5-bit red (the 6-bit colour's r >> 1).
#define TOONR(i) ((i) << 3)
static void toonTexQuad(u32 tex, int idx, float x0, float y0, float x1, float y1, float z, int s1, int t1)
{
	GFX_TEX_FORMAT = tex;
	GFX_PAL_FORMAT = palMain;
	glBegin(GL_QUADS);
		glColor3b(TOONR(idx), 255, 0);   glTexCoord2t16(inttot16(0),  inttot16(0));  glVertex3f(x0, y1, z);
		glColor3b(TOONR(idx), 0, 255);   glTexCoord2t16(inttot16(0),  inttot16(t1)); glVertex3f(x0, y0, z);
		glColor3b(TOONR(idx), 90, 90);   glTexCoord2t16(inttot16(s1), inttot16(t1)); glVertex3f(x1, y0, z);
		glColor3b(TOONR(idx), 200, 40);  glTexCoord2t16(inttot16(s1), inttot16(0));  glVertex3f(x1, y1, z);
	glEnd();
}

static void toonScene(void)
{
	static const int tidx[2] = { A3_TOONIDX };
	glRotatef(10.0f, 1.0f, 0.0f, 0.0f);
	const u32 toon = (2u << 4);   // POLYGON_ATTR mode 2
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1) | toon);
	if (tidx[0] >= 0) {
		toonTexQuad(texI8,   tidx[0], -1.5f, 0.05f, -0.05f, 1.0f, 0.0f, 40, 56);
		toonTexQuad(texRGBA, tidx[1],  0.05f, 0.05f, 1.5f,  1.0f, 0.0f, 40, 28);
	}
	GFX_TEX_FORMAT = 0;
	glBegin(GL_TRIANGLES);
		glColor3b(TOONR(5), 0, 0);     glVertex3f(-1.4f, -0.1f,  0.3f);
		glColor3b(TOONR(5), 90, 200);  glVertex3f(-1.4f, -1.0f, -0.3f);
		glColor3b(TOONR(5), 255, 30);  glVertex3f( 0.2f, -0.5f,  0.3f);
	glEnd();
	glBegin(GL_QUADS);
		glColor3b(TOONR(17), 10, 250); glVertex3f(0.1f, -0.1f, -0.2f);
		glColor3b(TOONR(17), 250, 10); glVertex3f(0.1f, -1.0f,  0.2f);
		glColor3b(TOONR(17), 128, 0);  glVertex3f(1.5f, -1.0f,  0.2f);
		glColor3b(TOONR(17), 0, 128);  glVertex3f(1.5f, -0.1f, -0.2f);
	glEnd();
	// a flat modulate triangle through both, in depth (flat: a perspective Gouraud triangle
	// is itself up to 1 step off in GxAccurate, found by this fixture's first version)
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(2));
	glBegin(GL_TRIANGLES);
		glColor3b(255, 40, 40);  glVertex3f(-0.8f, -0.3f, -0.4f);
		glColor3b(255, 40, 40);  glVertex3f( 0.9f, -0.9f,  0.4f);
		glColor3b(255, 40, 40);  glVertex3f( 0.9f, -0.2f,  0.0f);
	glEnd();
	glFlush(GL_TRANS_MANUALSORT);   // Z-buffer mode
}

static void toonSetup(void)
{
	for (int i = 0; i < 32; i++)
		((vu16 *)0x04000380)[i] = RGB15(hashb(i, 71) & 31, hashb(i, 72) & 31, hashb(i, 73) & 31);
	((vu16 *)0x04000380)[0] = RGB15(0, 31, 31);
	((vu16 *)0x04000380)[31] = RGB15(31, 0, 31);
	if (A3_HILITE) glEnable(GL_TOON_HIGHLIGHT);   // DISP3DCNT bit 1
}
#endif

#define CV(x, y, z) glVertex3f((x) / 8.0f, (y) / 8.0f, (z) / 8.0f)
// Clipped-polygon fixture (case 38-40, see the header). Eye space: identity modelview under
// gluPerspective(70, 4:3, 0.1, 40), so near is z = -0.1, far z = -40, and |x| <= 0.93|z|,
// |y| <= 0.70|z| is inside.
static void clipScene(void)
{
	vcol = 0;
	glLoadIdentity();
	glScalef(8.0f, 8.0f, 8.0f);   // vertices are 4.12 (|v| < 8): CV() divides by 8
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1));
	// floor: behind the eye (z = +0.3, w < 0) to beyond far (z = -45); left and bottom planes
	GFX_TEX_FORMAT = texRGBA;
	GFX_PAL_FORMAT = palMain;
	glBegin(GL_QUADS);
		tcol(); glTexCoord2t16(inttot16(0),  inttot16(0));   CV(-2.5f, -0.6f,  0.3f);
		tcol(); glTexCoord2t16(inttot16(48), inttot16(0));   CV( 0.6f, -0.6f,  0.3f);
		tcol(); glTexCoord2t16(inttot16(48), inttot16(720)); CV( 0.6f, -0.6f, -45.0f);
		tcol(); glTexCoord2t16(inttot16(0),  inttot16(720)); CV(-2.5f, -0.6f, -45.0f);
	glEnd();
	// wall: crosses the near plane (z = -0.05), the right and top planes; clamp beyond edges
	GFX_TEX_FORMAT = tex4x4;
	glBegin(GL_QUADS);
		tcol(); glTexCoord2t16(inttot16(-3), inttot16(36)); CV(0.2f, -0.2f, -2.0f);
		tcol(); glTexCoord2t16(inttot16(-3), inttot16(-2)); CV(0.2f,  1.5f, -2.0f);
		tcol(); glTexCoord2t16(inttot16(35), inttot16(-2)); CV(2.0f,  1.5f, -0.05f);
		tcol(); glTexCoord2t16(inttot16(35), inttot16(36)); CV(2.0f, -0.2f, -0.05f);
	glEnd();
	// big untextured triangle: beyond far (top-left), outside right + top, outside bottom
	GFX_TEX_FORMAT = 0;
	glBegin(GL_TRIANGLES);
#if A3_CLIPGOURAUD
		glColor3b(240, 60, 30);  CV(-30.0f, 20.0f, -60.0f);
		glColor3b(30, 200, 90);  CV( 40.0f, 25.0f, -30.0f);
		glColor3b(60, 70, 250);  CV(  2.0f,-20.0f,  -8.0f);
#else
		glColor3b(200, 150, 40); CV(-30.0f, 20.0f, -60.0f);
		glColor3b(200, 150, 40); CV( 40.0f, 25.0f, -30.0f);
		glColor3b(200, 150, 40); CV(  2.0f,-20.0f,  -8.0f);
#endif
	glEnd();
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);   // Z-buffer mode (W-buffer for case 39)
}
#endif

#if A3_CASE == 34 || A3_CASE == 51
// Translucent-polygon fixture (see the header, cases 34-36). Textures straight to LCDC VRAM
// like case 30: bank C = texture slot 0, bank E = palettes.
#define TEXP(addr, sz, tz, fmt) ((u32)((addr) >> 3) | ((u32)(sz) << 20) | ((u32)(tz) << 23) | ((u32)(fmt) << 26))
#define T_ZW (1u << 11)   // POLYGON_ATTR: translucent polygons update depth
static const u32 texA3I5 = TEXP(0x0000, 1, 1, 1) | (1u << 16) | (1u << 17);   // 16x16, repeat
static const u32 texA5I3 = TEXP(0x0400, 1, 1, 6);                              // 16x16, clamp
static const u32 texDir  = TEXP(0x0800, 1, 1, 7);                              // 16x16 direct, alpha-bit holes
static const u32 texA5I3h = TEXP(0x0C00, 1, 1, 6);                             // 16x16 A5I3, half its texels a == 31

static void texSetup34(void)
{
	vramSetBankC(VRAM_C_LCD);
	vramSetBankE(VRAM_E_LCD);
	u8 *c = (u8 *)VRAM_C;
	u16 *e = (u16 *)VRAM_E;
	for (int i = 0; i < 32; i++) e[i] = RGB15(hashb(i, 13) & 31, hashb(i, 14) & 31, hashb(i, 15) & 31);
	for (int i = 0; i < 256; i++) c[0x0000 + i] = (u8)((hashb(i, 71) & 31) | ((hashb(i, 72) & 7) << 5));   // A3I5
	for (int i = 0; i < 256; i++) c[0x0400 + i] = (u8)((hashb(i, 73) & 7) | ((hashb(i, 74) & 31) << 3));   // A5I3
	for (int i = 0; i < 256; i++)
		((u16 *)(c + 0x0800))[i] = (u16)((hashb(i, 75) | (hashb(i, 76) << 8)) & 0x7FFF) | ((hashb(i, 77) & 3) ? 0x8000 : 0);
#if A3_SOLID
	for (int i = 0; i < 256; i++) c[0x0C00 + i] = (u8)((hashb(i, 78) & 7) | ((((i >> 2) ^ (i >> 6)) & 1) ? 31 << 3 : 0));   // 4x4-texel checker of holes
	for (int i = 0; i < 256; i++) c[0x1000 + i] = (u8)((hashb(i, 79) & 31) | (7 << 5));   // A3I5, no holes
#endif
#if A3_A31RUN
	for (int i = 0; i < 256; i++)   // 2x2-texel checker of a == 31 / a in 4..27
		c[0x0C00 + i] = (u8)((hashb(i, 78) & 7) | ((((i >> 1) ^ (i >> 5)) & 1) ? 31 << 3 : (4 + hashb(i, 79) % 24) << 3));
#endif
	vramSetBankC(VRAM_C_TEXTURE_SLOT0);
	vramSetBankE(VRAM_E_TEX_PALETTE);
}

static void tQuad(u32 tex, float x0, float y0, float x1, float y1, float zl, float zr, int s1, int t1)
{
	GFX_TEX_FORMAT = tex;
	GFX_PAL_FORMAT = 0;
	glBegin(GL_QUADS);
#if A3_PMODE
		// planar colours (c3 = c0 - c1 + c2): GX's two-triangle split of a Gouraud quad (case 37) stays out of it
		glColor3b(200, 200, 40);  glTexCoord2t16(inttot16(0),  inttot16(0));  glVertex3f(x0, y1, zl);
		glColor3b(40, 120, 80);   glTexCoord2t16(inttot16(0),  inttot16(t1)); glVertex3f(x0, y0, zl);
		glColor3b(80, 60, 220);   glTexCoord2t16(inttot16(s1), inttot16(t1)); glVertex3f(x1, y0, zr);
		glColor3b(240, 140, 180); glTexCoord2t16(inttot16(s1), inttot16(0));  glVertex3f(x1, y1, zr);
#else
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(0),  inttot16(0));  glVertex3f(x0, y1, zl);
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(0),  inttot16(t1)); glVertex3f(x0, y0, zl);
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(s1), inttot16(t1)); glVertex3f(x1, y0, zr);
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(s1), inttot16(0));  glVertex3f(x1, y1, zr);
#endif
	glEnd();
}

#if A3_TAGRUN || A3_CARRY || A3_A31RUN || A3_SOLID
static void tagTri(float x0, float y0, float x1, float y1, float x2, float y2, float z, int r, int g, int b)
{
	glBegin(GL_TRIANGLES);
		glColor3b(r, g, b);         glVertex3f(x0, y0, z);
		glColor3b(g, b, r);         glVertex3f(x1, y1, z);
		glColor3b(b, r, g);         glVertex3f(x2, y2, z);
	glEnd();
}

static void tagScene(void)
{
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1) | A3_PMODEU);
	glBegin(GL_QUADS);
		glColor3b(200, 190, 70); glVertex3f(-1.4f,  0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-1.4f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f,  0.9f, 0.0f);
	glEnd();
	// run of ID 21
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(21) | A3_PMODEU);
	tagTri(-1.2f, 0.8f, -1.2f, -0.6f, 0.6f, 0.1f, -0.2f, 250, 40, 40);
	glPolyFmt(POLY_ALPHA(20) | POLY_CULL_NONE | POLY_ID(21) | T_ZW | A3_PMODEU);
	tagTri(-0.9f, 0.3f, 0.9f, 0.9f, 0.5f, -0.7f, 0.4f, 40, 250, 120);
	glPolyFmt(POLY_ALPHA(20) | POLY_CULL_NONE | POLY_ID(21) | A3_PMODE);
	tQuad(texA5I3, -0.6f, -0.8f, 0.8f, 0.5f, 0.2f, 0.3f, 16, 16);
	GFX_TEX_FORMAT = 0;
	// ID 22 over it
	glPolyFmt(POLY_ALPHA(14) | POLY_CULL_NONE | POLY_ID(22) | A3_PMODEU);
	tagTri(-0.5f, 0.6f, -0.3f, -0.5f, 0.4f, 0.0f, 0.5f, 60, 60, 250);
	// ID 21 again, disjoint from its first run
	glPolyFmt(POLY_ALPHA(18) | POLY_CULL_NONE | POLY_ID(21) | A3_PMODEU);
	tagTri(1.15f, 0.9f, 1.15f, -0.2f, 1.45f, 0.4f, 0.1f, 250, 250, 40);
	tagTri(1.15f, 0.6f, 1.45f, -0.5f, 1.45f, 0.9f, 0.3f, 250, 120, 250);
	// ID 23: 300-triangle fan
	glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(23) | A3_PMODEU);
	for (int k = 0; k < 300; k++) {
		const float a = k * 1.2f * 3.14159265f / 180.0f, b = a + 25.0f * 3.14159265f / 180.0f;
		const float cx = 0.9f, cy = -0.6f, r = 0.35f;
		const int cr = (k * 7) & 255, cg = (k * 13) & 255, cb = (k * 29) & 255;
		glBegin(GL_TRIANGLES);
			glColor3b(cr, cg, cb); glVertex3f(cx, cy, 0.45f);
			glColor3b(cr, cg, cb); glVertex3f(cx + r * cosf(a), cy + r * sinf(a), 0.45f);
			glColor3b(cr, cg, cb); glVertex3f(cx + r * cosf(b), cy + r * sinf(b), 0.45f);
		glEnd();
	}
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
}
#endif

#if A3_CARRY
static void carryScene(void)
{
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1));
	glBegin(GL_QUADS);
		glColor3b(200, 190, 70); glVertex3f(-1.4f,  0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-1.4f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f,  0.9f, 0.0f);
	glEnd();
	// left: ID 21 / 22 interleaved like SM64DS particle layers. P1 (21); Q1 (22) crossing
	// the opaque quad's depth (its hidden part restamps nothing); P2 (21): drawn only where
	// Q1 stamped 22 after P1, or P1 never was; Q2 (22) carries over P2's stamps.
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(21) | A3_CARRYZ);
	tagTri(-1.3f, 0.8f, -1.3f, -0.4f, -0.1f, 0.2f, 0.2f, 250, 40, 40);
	glPolyFmt(POLY_ALPHA(14) | POLY_CULL_NONE | POLY_ID(22) | A3_CARRYZ);
	tagTri(-1.0f, 0.9f, -0.9f, -0.6f, 0.0f, 0.5f, -0.1f, 40, 250, 120);
	glPolyFmt(POLY_ALPHA(18) | POLY_CULL_NONE | POLY_ID(21) | A3_CARRYZ);
	tagTri(-1.25f, 0.1f, -0.2f, -0.8f, -0.3f, 0.85f, 0.3f, 60, 60, 250);
	glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(22) | A3_CARRYZ);
	tagTri(-1.35f, -0.2f, -0.4f, -0.9f, -0.6f, 0.4f, 0.35f, 250, 250, 40);
	// right top: ID 23 alpha-31 A5I3 quad (a == 31 texels: opaque writes, no stamp), ID 24
	// over it, then ID 23 again over both (its carried range starts at the alpha-31 quad)
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(23));
	tQuad(texA5I3, 0.15f, 0.1f, 1.0f, 0.9f, 0.2f, 0.25f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(15) | POLY_CULL_NONE | POLY_ID(24));
	tagTri(0.5f, 0.95f, 0.6f, 0.0f, 1.4f, 0.5f, 0.3f, 250, 120, 250);
	glPolyFmt(POLY_ALPHA(17) | POLY_CULL_NONE | POLY_ID(23));
	tagTri(0.1f, 0.6f, 1.35f, 0.85f, 0.9f, 0.05f, 0.4f, 120, 250, 250);
	// right bottom: ID 25 tagged run ending in an alpha-31 A5I3 quad over its first two
	glPolyFmt(POLY_ALPHA(13) | POLY_CULL_NONE | POLY_ID(25));
	tagTri(0.2f, -0.1f, 0.3f, -0.9f, 1.2f, -0.4f, 0.1f, 250, 40, 160);
	tagTri(0.6f, -0.05f, 0.5f, -0.95f, 1.4f, -0.2f, 0.15f, 40, 160, 250);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(25));
	tQuad(texA5I3, 0.4f, -0.8f, 1.1f, -0.2f, 0.3f, 0.3f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(19) | POLY_CULL_NONE | POLY_ID(26));
	tagTri(0.3f, -0.3f, 1.3f, -0.6f, 0.7f, -0.98f, 0.5f, 160, 250, 40);
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
}
#endif

#if A3_A31RUN
static void a31Scene(void)
{
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1));
	glBegin(GL_QUADS);
		glColor3b(200, 190, 70); glVertex3f(-1.4f,  0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-1.4f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f,  0.9f, 0.0f);
	glEnd();
	// left, ID 21: R (far), P (alpha-31 A5I3, nearer), T1 behind P (fails at P's a == 31
	// texels, rejected where R stamped), T2 in front of all (drawn only over P's a == 31 texels
	// that nothing stamped, and where nothing else drew)
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(21));
	tagTri(-1.3f, 0.8f, -1.3f, -0.5f, -0.4f, 0.1f, 0.1f, 250, 40, 40);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(21));
	tQuad(texA5I3h, -1.0f, -0.6f, -0.1f, 0.6f, 0.2f, 0.2f, 16, 16);
	GFX_TEX_FORMAT = 0;
#if A3_A31RUN == 2   // case 61
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
	return;
#endif
	glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(21));
	tagTri(-1.2f, -0.8f, -0.3f, -0.7f, -0.6f, 0.9f, 0.15f, 40, 250, 120);
	glPolyFmt(POLY_ALPHA(18) | POLY_CULL_NONE | POLY_ID(21));
	tagTri(-1.35f, 0.3f, 0.0f, 0.5f, -0.5f, -0.9f, 0.35f, 60, 60, 250);
	// right top, ID 25: U, V (alpha-31 A5I3, bit 11), W behind V; then X (alpha-31 A5I3)
	// over W, and Y behind X
	glPolyFmt(POLY_ALPHA(13) | POLY_CULL_NONE | POLY_ID(25));
	tagTri(0.1f, 0.9f, 0.2f, 0.1f, 1.1f, 0.5f, 0.1f, 250, 40, 160);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(25) | T_ZW);
	tQuad(texA5I3h, 0.3f, 0.2f, 0.9f, 0.85f, 0.2f, 0.25f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(19) | POLY_CULL_NONE | POLY_ID(25));
	tagTri(0.15f, 0.4f, 1.3f, 0.95f, 0.8f, 0.05f, 0.15f, 40, 160, 250);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(25));
	tQuad(texA5I3h, 0.7f, 0.3f, 1.35f, 0.75f, 0.3f, 0.3f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(15) | POLY_CULL_NONE | POLY_ID(25));
	tagTri(0.6f, 0.9f, 1.45f, 0.6f, 1.0f, 0.15f, 0.25f, 250, 250, 40);
	// right bottom: ID 23 A, ID 24 B, then ID 23 again (carried from A): C (alpha-31 A5I3)
	// over A, D in front of both
	glPolyFmt(POLY_ALPHA(14) | POLY_CULL_NONE | POLY_ID(23));
	tagTri(0.1f, -0.1f, 0.2f, -0.9f, 1.0f, -0.5f, 0.1f, 250, 120, 40);
	glPolyFmt(POLY_ALPHA(17) | POLY_CULL_NONE | POLY_ID(24));
	tagTri(0.9f, -0.05f, 1.45f, -0.3f, 1.2f, -0.95f, 0.2f, 120, 250, 250);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(23));
	tQuad(texA5I3h, 0.35f, -0.85f, 1.2f, -0.2f, 0.2f, 0.25f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(20) | POLY_CULL_NONE | POLY_ID(23));
	tagTri(0.05f, -0.4f, 1.4f, -0.15f, 0.8f, -0.98f, 0.4f, 160, 250, 40);
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
}
#endif

#if A3_SOLID
static const u32 texSolid = TEXP(0x1000, 1, 1, 1) | (1u << 16) | (1u << 17);   // 16x16 A3I5, repeat, every texel a == 31
static void solidScene(void)
{
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1));
	glBegin(GL_QUADS);
		glColor3b(200, 190, 70); glVertex3f(-1.4f,  0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-1.4f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f, -0.9f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-0.6f,  0.9f, 0.0f);
	glEnd();
	// left: R (ID 21), a solid quad with holes of the same ID in front of it, T1 behind the quad (fails at its texels,
	// rejected where R stamped), T2 in front of all (blends over the quad's texels, not where R's stamp stays: in the holes)
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(21));
	tagTri(-1.3f, 0.8f, -1.3f, -0.5f, -0.4f, 0.1f, 0.1f, 250, 40, 40);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(21));
	tQuad(texA5I3h, -1.0f, -0.6f, -0.1f, 0.6f, 0.2f, 0.2f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(21));
	tagTri(-1.2f, -0.8f, -0.3f, -0.7f, -0.6f, 0.9f, 0.15f, 40, 250, 120);
	glPolyFmt(POLY_ALPHA(18) | POLY_CULL_NONE | POLY_ID(21));
	tagTri(-1.35f, 0.3f, 0.0f, 0.5f, -0.5f, -0.9f, 0.35f, 60, 60, 250);
	// right top: a translucent triangle nearest of all, then a solid quad behind it: the quad covers it all the same
	// (translucent polygons without bit 11 leave no depth); a translucent one with bit 11, which the next quad does not cover
	glPolyFmt(POLY_ALPHA(15) | POLY_CULL_NONE | POLY_ID(24));
	tagTri(0.1f, 0.9f, 0.2f, 0.1f, 1.1f, 0.5f, 0.6f, 250, 40, 160);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(23));
	tQuad(texSolid, 0.3f, 0.35f, 0.8f, 0.85f, 0.2f, 0.25f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(19) | POLY_CULL_NONE | POLY_ID(25) | T_ZW);
	tagTri(0.6f, 0.9f, 1.45f, 0.6f, 1.0f, 0.15f, 0.5f, 250, 250, 40);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(23));
	tQuad(texSolid, 0.7f, 0.2f, 1.3f, 0.7f, 0.3f, 0.3f, 24, 24);
	GFX_TEX_FORMAT = 0;
	// right bottom: two crossing solid quads, one ID run of translucent ones before, between and after them
	glPolyFmt(POLY_ALPHA(14) | POLY_CULL_NONE | POLY_ID(26));
	tagTri(0.1f, -0.1f, 0.2f, -0.9f, 1.0f, -0.5f, 0.1f, 250, 120, 40);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(26));
	tQuad(texSolid, 0.35f, -0.85f, 1.0f, -0.2f, 0.1f, 0.4f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(17) | POLY_CULL_NONE | POLY_ID(26));
	tagTri(0.5f, -0.05f, 1.45f, -0.3f, 0.8f, -0.95f, 0.3f, 120, 250, 250);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(27));
	tQuad(texA5I3h, 0.7f, -0.7f, 1.35f, -0.1f, 0.35f, 0.15f, 16, 16);
	GFX_TEX_FORMAT = 0;
	glPolyFmt(POLY_ALPHA(20) | POLY_CULL_NONE | POLY_ID(26));
	tagTri(0.05f, -0.4f, 1.4f, -0.15f, 0.8f, -0.98f, 0.45f, 160, 250, 40);
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
}
#endif

#if A3_DECAL
// Cases 58/59 (see the header). The base plane z = 0.25x - 0.2y + 0.1; off: offset along z.
#define T_DEQ (1u << 14)   // POLYGON_ATTR: depth test EQUAL
static float dPlane(float x, float y) { return 0.25f * x - 0.2f * y + 0.1f; }
static void dQuad(u32 tex, float x0, float y0, float x1, float y1, float off, int r, int g, int b)
{
	GFX_TEX_FORMAT = tex;
	GFX_PAL_FORMAT = 0;
	glBegin(GL_QUADS);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(0),  inttot16(0));  glVertex3f(x0, y1, dPlane(x0, y1) + off);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(0),  inttot16(16)); glVertex3f(x0, y0, dPlane(x0, y0) + off);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(16), inttot16(16)); glVertex3f(x1, y0, dPlane(x1, y0) + off);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(16), inttot16(0));  glVertex3f(x1, y1, dPlane(x1, y1) + off);
	glEnd();
}

static void qQuad(u32 tex, int r, int g, int b)
{
	GFX_TEX_FORMAT = tex;
	GFX_PAL_FORMAT = 0;
	glBegin(GL_QUADS);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(0),  inttot16(0));  glVertex3f(1.0f, -0.1f, 0.3f);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(0),  inttot16(16)); glVertex3f(1.0f, -0.6f, 0.2f);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(16), inttot16(16)); glVertex3f(1.4f, -0.6f, 0.4f);
		glColor3b(r, g, b); glTexCoord2t16(inttot16(16), inttot16(0));  glVertex3f(1.4f, -0.1f, 0.5f);
	glEnd();
}

static void decalScene(void)
{
	GFX_TEX_FORMAT = 0;
	// base, as two triangles along the other diagonal from the decals' quads
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1));
	glBegin(GL_TRIANGLES);
		glColor3b(90, 140, 200); glVertex3f(-1.3f,  0.8f, dPlane(-1.3f,  0.8f));
		glColor3b(90, 140, 200); glVertex3f( 0.9f,  0.8f, dPlane( 0.9f,  0.8f));
		glColor3b(90, 140, 200); glVertex3f(-1.3f, -0.9f, dPlane(-1.3f, -0.9f));
		glColor3b(90, 140, 200); glVertex3f( 0.9f,  0.8f, dPlane( 0.9f,  0.8f));
		glColor3b(90, 140, 200); glVertex3f( 0.9f, -0.9f, dPlane( 0.9f, -0.9f));
		glColor3b(90, 140, 200); glVertex3f(-1.3f, -0.9f, dPlane(-1.3f, -0.9f));
	glEnd();
	// occluder, in front of the base
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(3));
	dQuad(0, -0.2f, -0.9f, 0.3f, 0.0f, 0.5f, 200, 190, 70);
	// a second base off to the right, then two decals with its exact vertices (a multi-pass
	// redraw): an opaque one, and an A5I3 alpha-31 one over that
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(4));
	qQuad(0, 140, 140, 140);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(13) | T_DEQ);
	qQuad(0, 240, 150, 40);
	// opaque decals reaching past the base's top edge (the DS sorts opaque polygons by their
	// top, so they come after the base): on the plane; 0.03 nearer; 0.03 farther
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(12) | T_DEQ);
	dQuad(0, -1.2f, 0.45f, -0.75f, 1.0f, 0.0f, 230, 60, 60);
	dQuad(0, -0.65f, 0.45f, -0.4f, 0.95f, 0.03f, 60, 230, 60);
	dQuad(0, -0.3f, 0.45f, -0.05f, 0.95f, -0.03f, 60, 230, 60);
	// translucent decals: A5I3 alpha 31 partly behind the occluder; alpha 16 over the right edge
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(10) | T_DEQ);
	dQuad(texA5I3, -0.4f, -0.6f, 0.6f, 0.1f, 0.0f, 255, 255, 255);
	glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(11) | T_DEQ);
	dQuad(0, 0.5f, 0.3f, 1.3f, 0.7f, 0.0f, 250, 250, 60);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(14) | T_DEQ);
	qQuad(texA5I3, 255, 255, 255);
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
}
#endif

static void transScene(void)
{
#if A3_DECAL
	decalScene();
	return;
#endif
	glRotatef(10.0f, 1.0f, 0.0f, 0.0f);
#if A3_TAGRUN
	tagScene();
	return;
#endif
#if A3_CARRY
	carryScene();
	return;
#endif
#if A3_SOLID
	solidScene();
	return;
#endif
#if A3_A31RUN
	a31Scene();
	return;
#endif
	// A: translucent, alpha 12, no depth write, crossing the opaque quad's depth
	GFX_TEX_FORMAT = 0;
#if !A3_QUADPROBE
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(10) | A3_PFOG | A3_PMODEU);
	glBegin(GL_TRIANGLES);
		glColor3b(250, 40, 40);  glVertex3f(-1.2f,  0.9f,  0.3f);
		glColor3b(40, 250, 40);  glVertex3f(-1.2f, -0.9f, -0.3f);
		glColor3b(40, 40, 250);  glVertex3f( 0.9f,  0.0f,  0.3f);
	glEnd();
#endif
	// opaque quad (list position 2; drawn first by the rasterizer's sort). Flat colour: a
	// 4-colour Gouraud quad is not reproduced by GX's two-triangle split (case 37).
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1) | A3_PFOG | A3_PMODEU);
	glBegin(GL_QUADS);
#if A3_QUADPROBE
		glColor3b(200, 200, 60); glVertex3f(-1.4f,  0.6f, 0.0f);
		glColor3b(60, 200, 200); glVertex3f(-1.4f, -0.7f, 0.0f);
		glColor3b(200, 60, 200); glVertex3f( 0.2f, -0.7f, 0.0f);
		glColor3b(220, 220, 220); glVertex3f( 0.2f,  0.6f, 0.0f);
	glEnd();
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
	return;
#else
		glColor3b(200, 190, 70); glVertex3f(-1.4f,  0.6f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f(-1.4f, -0.7f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f( 0.2f, -0.7f, 0.0f);
		glColor3b(200, 190, 70); glVertex3f( 0.2f,  0.6f, 0.0f);
	glEnd();
#endif
	// B: translucent, alpha 20, depth write on, in front of A on the right
	glPolyFmt(POLY_ALPHA(20) | POLY_CULL_NONE | POLY_ID(11) | T_ZW | A3_PFOG | A3_PMODEU);
	glBegin(GL_TRIANGLES);
		glColor3b(250, 250, 40); glVertex3f(-0.2f,  0.8f, 0.5f);
		glColor3b(40, 250, 250); glVertex3f(-0.2f, -0.5f, 0.5f);
		glColor3b(250, 40, 250); glVertex3f( 1.3f,  0.2f, 0.4f);
	glEnd();
	// C: translucent, alpha 16, no depth write, behind B (rejected where B wrote depth) and
	// partly behind A (blended over it, A wrote no depth)
	glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(12) | A3_PFOG | A3_PMODEU);
	glBegin(GL_TRIANGLES);
		glColor3b(120, 250, 120); glVertex3f(-1.0f,  0.3f, 0.15f);
		glColor3b(250, 120, 60);  glVertex3f( 1.2f,  0.9f, 0.15f);
		glColor3b(60, 120, 250);  glVertex3f( 0.8f, -0.6f, 0.15f);
	glEnd();
	// A3I5, alpha 31, no depth write: opaque texels (alpha 7) write colour + depth
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(13) | A3_PFOG | A3_PMODE);
	tQuad(texA3I5, 0.1f, -1.0f, 1.4f, -0.1f, 0.2f, 0.25f, 24, 24);
	// A5I3, alpha 20, depth write on
	glPolyFmt(POLY_ALPHA(20) | POLY_CULL_NONE | POLY_ID(14) | T_ZW | A3_PFOG | A3_PMODE);
	tQuad(texA5I3, 0.3f, -0.3f, 1.45f, 0.95f, -0.2f, 0.35f, 16, 16);
	// direct colour (opaque format), polygon alpha 16
	glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(15) | A3_PFOG | A3_PMODE);
	tQuad(texDir, -1.45f, -1.0f, -0.2f, -0.2f, 0.35f, 0.1f, 16, 16);
#if A3_SAMEID
	// two overlapping translucent quads, same ID 20: the second is dropped where the first drew
	glPolyFmt(POLY_ALPHA(10) | POLY_CULL_NONE | POLY_ID(20) | A3_PFOG);
	GFX_TEX_FORMAT = 0;
	glBegin(GL_QUADS);
		glColor3b(255, 255, 255); glVertex3f(-1.3f, 1.0f, 0.45f);
		glColor3b(255, 255, 255); glVertex3f(-1.3f, 0.2f, 0.45f);
		glColor3b(255, 255, 255); glVertex3f(-0.3f, 0.2f, 0.45f);
		glColor3b(255, 255, 255); glVertex3f(-0.3f, 1.0f, 0.45f);
		glColor3b(40, 40, 40);    glVertex3f(-0.8f, 0.7f, 0.45f);
		glColor3b(40, 40, 40);    glVertex3f(-0.8f, -0.1f, 0.45f);
		glColor3b(40, 40, 40);    glVertex3f( 0.2f, -0.1f, 0.45f);
		glColor3b(40, 40, 40);    glVertex3f( 0.2f, 0.7f, 0.45f);
	glEnd();
#endif
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);
}
#endif

#if A3_CASE == 51
// Shadow-volume fixture (see the header, cases 51-55). Boxes as six quads wound CCW from
// outside; masks show back faces (POLY_CULL_FRONT), draws front faces.
static void box(float x0, float y0, float z0, float x1, float y1, float z1, int r, int g, int b)
{
	static const float f[6][4][3] = {
		{ { 0, 0, 1 }, { 1, 0, 1 }, { 1, 1, 1 }, { 0, 1, 1 } },   // +z
		{ { 1, 0, 0 }, { 0, 0, 0 }, { 0, 1, 0 }, { 1, 1, 0 } },   // -z
		{ { 1, 0, 1 }, { 1, 0, 0 }, { 1, 1, 0 }, { 1, 1, 1 } },   // +x
		{ { 0, 0, 0 }, { 0, 0, 1 }, { 0, 1, 1 }, { 0, 1, 0 } },   // -x
		{ { 0, 1, 1 }, { 1, 1, 1 }, { 1, 1, 0 }, { 0, 1, 0 } },   // +y
		{ { 0, 0, 0 }, { 1, 0, 0 }, { 1, 0, 1 }, { 0, 0, 1 } },   // -y
	};
	glBegin(GL_QUADS);
	for (int k = 0; k < 6; k++)
		for (int j = 0; j < 4; j++) {
#if A3_SHADOW == 4
			glColor3b((r + 60 * j) & 255, (g + 90 * k) & 255, (b + 40 * (j + k)) & 255);
#else
			glColor3b(r, g, b);
#endif
			glVertex3f(f[k][j][0] ? x1 : x0, f[k][j][1] ? y1 : y0, f[k][j][2] ? z1 : z0);
		}
	glEnd();
}

static void opaqueQuad(float x0, float z0, float x1, float z1, float y, int id, int r, int g, int b)
{
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(id));
	glBegin(GL_QUADS);
		glColor3b(r, g, b); glVertex3f(x0, y, z1);
		glColor3b(r, g, b); glVertex3f(x1, y, z1);
		glColor3b(r, g, b); glVertex3f(x1, y, z0);
		glColor3b(r, g, b); glVertex3f(x0, y, z0);
	glEnd();
}

#ifdef A3_NOSHADOW
// control build (not in build_enga.sh): the volumes as invisible alpha-0 polygons
#define SH_ATTR(a, cull, id) glPolyFmt(POLY_ALPHA(0) | POLY_CULL_NONE)
#else
#define SH_ATTR(a, cull, id) glPolyFmt(POLY_ALPHA(a) | (cull) | POLY_ID(id) | POLY_SHADOW)
#endif
#define SH_MASK(a) SH_ATTR(a, POLY_CULL_FRONT, 0)
#define SH_DRAW(a, id) SH_ATTR(a, POLY_CULL_BACK, id)

static void shadowScene(void)
{
	glRotateX(35.0f);
	GFX_TEX_FORMAT = 0;
	// floor (split in two for case 53) and an opaque block standing on it
#if A3_SHADOW == 3
	opaqueQuad(-1.6f, -1.2f, 0.0f, 1.2f, -0.5f, 5, 170, 170, 150);
	opaqueQuad( 0.0f, -1.2f, 1.6f, 1.2f, -0.5f, 1, 150, 170, 170);
#else
	opaqueQuad(-1.6f, -1.2f, 1.6f, 1.2f, -0.5f, 1, 170, 170, 150);
#endif
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_BACK | POLY_ID(3));
	box(0.15f, -0.5f, -0.35f, 0.55f, 0.1f, 0.05f, 60, 200, 90);
	// volume 1: over the floor and the block's left side
#if A3_SHADOW == 5
	SH_MASK(15); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	SH_MASK(15); box(-0.1f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 0, 0, 0);
	SH_DRAW(15, 5); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 20, 20, 40);
	SH_DRAW(15, 5); box(-0.1f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 20, 20, 40);
#elif A3_SHADOW == 2
	SH_MASK(15); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	SH_MASK(15); box(-0.1f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 0, 0, 0);
	SH_DRAW(15, 5); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 20, 20, 40);
	SH_DRAW(12, 6); box(-0.1f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 80, 10, 10);
	// a separate translucent polygon between groups (ends the draw run)
	glPolyFmt(POLY_ALPHA(10) | POLY_CULL_NONE | POLY_ID(9));
	glBegin(GL_TRIANGLES);
		glColor3b(250, 250, 60); glVertex3f(-1.4f, 0.4f, 0.8f);
		glColor3b(250, 250, 60); glVertex3f(-1.0f, 0.4f, 0.8f);
		glColor3b(250, 250, 60); glVertex3f(-1.2f, 0.8f, 0.8f);
	glEnd();
	SH_MASK(15); box(-0.8f, -0.9f, -0.1f, -0.2f, 0.0f, 0.5f, 0, 0, 0);
	SH_DRAW(15, 7); box(-0.8f, -0.9f, -0.1f, -0.2f, 0.0f, 0.5f, 10, 40, 10);
#elif A3_SHADOW == 4
	SH_MASK(15); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	SH_ATTR(24, POLY_CULL_BACK | T_ZW, 5);
	GFX_TEX_FORMAT = texA5I3;
	GFX_PAL_FORMAT = 0;
	box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 30, 60, 200);
	GFX_TEX_FORMAT = 0;
	// translucent quad inside the volume, drawn after it: rejected where the draws shaded
	// (they wrote nearer depth), blended elsewhere
	glPolyFmt(POLY_ALPHA(18) | POLY_CULL_NONE | POLY_ID(8));
	glBegin(GL_QUADS);
		glColor3b(240, 120, 40); glVertex3f(-0.4f,  0.1f, 0.0f);
		glColor3b(240, 120, 40); glVertex3f(-0.4f, -0.6f, 0.0f);
		glColor3b(240, 120, 40); glVertex3f( 0.2f, -0.6f, 0.0f);
		glColor3b(240, 120, 40); glVertex3f( 0.2f,  0.1f, 0.0f);
	glEnd();
#elif A3_SHADOW == 6 || A3_SHADOW == 7 || A3_SHADOW == 8
	// opaque-list masks / draws (alpha 31 or 0: POLY::isTranslucent false)
	SH_MASK(A3_SHADOW == 8 ? 0 : 31); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	SH_DRAW(A3_SHADOW == 7 ? 15 : 31, A3_SHADOW == 8 ? 3 : 5); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 20, 20, 40);
	// a second volume over the block's right side and the floor (y-sorted elsewhere)
	SH_MASK(A3_SHADOW == 8 ? 0 : 31); box(0.3f, -0.9f, -0.6f, 0.9f, 0.3f, -0.1f, 0, 0, 0);
	SH_DRAW(A3_SHADOW == 7 ? 15 : 31, A3_SHADOW == 8 ? 3 : 6); box(0.3f, -0.9f, -0.6f, 0.9f, 0.3f, -0.1f, 60, 10, 10);
#elif A3_SHADOW == 9
#define T_DEQ (1u << 14)
	SH_MASK(15); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	// the floor again, exact vertices, as an EQUAL draw: shades the floor inside the volume
	glPolyFmt(POLY_ALPHA(15) | POLY_CULL_NONE | POLY_ID(5) | POLY_SHADOW | T_DEQ);
	glBegin(GL_QUADS);
		glColor3b(20, 20, 40); glVertex3f(-1.6f, -0.5f, 1.2f);
		glColor3b(20, 20, 40); glVertex3f( 1.6f, -0.5f, 1.2f);
		glColor3b(20, 20, 40); glVertex3f( 1.6f, -0.5f, -1.2f);
		glColor3b(20, 20, 40); glVertex3f(-1.6f, -0.5f, -1.2f);
	glEnd();
	// a floor-replica EQUAL mask, then a red EQUAL draw: rejected wherever the mask counted
	glPolyFmt(POLY_ALPHA(15) | POLY_CULL_NONE | POLY_ID(0) | POLY_SHADOW | T_DEQ);
	glBegin(GL_QUADS);
		glColor3b(0, 0, 0); glVertex3f(-1.6f, -0.5f, 1.2f);
		glColor3b(0, 0, 0); glVertex3f( 1.6f, -0.5f, 1.2f);
		glColor3b(0, 0, 0); glVertex3f( 1.6f, -0.5f, -1.2f);
		glColor3b(0, 0, 0); glVertex3f(-1.6f, -0.5f, -1.2f);
	glEnd();
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(6) | POLY_SHADOW | T_DEQ);
	glBegin(GL_QUADS);
		glColor3b(250, 20, 20); glVertex3f(-1.6f, -0.5f, 1.2f);
		glColor3b(250, 20, 20); glVertex3f( 1.6f, -0.5f, 1.2f);
		glColor3b(250, 20, 20); glVertex3f( 1.6f, -0.5f, -1.2f);
		glColor3b(250, 20, 20); glVertex3f(-1.6f, -0.5f, -1.2f);
	glEnd();
#elif A3_SHADOW == 10
	// tagged ID-21 run: triangle A, the volume's masks + an off-screen draw, triangle B over A
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(21));
	glBegin(GL_TRIANGLES);
		glColor3b(250, 200, 40); glVertex3f(-1.2f, 0.6f, 0.3f);
		glColor3b(250, 200, 40); glVertex3f( 0.4f, 0.6f, 0.3f);
		glColor3b(250, 200, 40); glVertex3f(-0.4f, -0.4f, 0.3f);
	glEnd();
	SH_MASK(15); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	SH_DRAW(15, 5); box(-9.5f, -0.9f, -0.3f, -8.7f, 0.2f, 0.3f, 20, 20, 40);
	glPolyFmt(POLY_ALPHA(12) | POLY_CULL_NONE | POLY_ID(21));
	glBegin(GL_TRIANGLES);
		glColor3b(40, 200, 250); glVertex3f(-0.9f, 0.8f, 0.2f);
		glColor3b(40, 200, 250); glVertex3f( 0.7f, 0.2f, 0.2f);
		glColor3b(40, 200, 250); glVertex3f(-0.6f, -0.6f, 0.2f);
	glEnd();
	SH_DRAW(15, 5); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 20, 20, 40);
#elif A3_SHADOW == 11 || A3_SHADOW == 12
	// two marked runs: overlapping ID-5 draws of two volumes (left), then ID-6 ones (right, or
	// over the left pair for 83)
	SH_MASK(15); box(-1.3f, -0.9f, -0.3f, -0.7f, 0.2f, 0.3f, 0, 0, 0);
	SH_MASK(15); box(-1.0f, -0.9f, -0.5f, -0.4f, 0.3f, 0.1f, 0, 0, 0);
	SH_DRAW(15, 5); box(-1.3f, -0.9f, -0.3f, -0.7f, 0.2f, 0.3f, 20, 20, 40);
	SH_DRAW(15, 5); box(-1.0f, -0.9f, -0.5f, -0.4f, 0.3f, 0.1f, 20, 20, 40);
#if A3_SHADOW == 11
#define SH_DX 1.9f
#else
#define SH_DX 0.2f
#endif
	SH_MASK(15); box(-1.3f + SH_DX, -0.9f, -0.3f, -0.7f + SH_DX, 0.2f, 0.3f, 0, 0, 0);
	SH_MASK(15); box(-1.0f + SH_DX, -0.9f, -0.5f, -0.4f + SH_DX, 0.3f, 0.1f, 0, 0, 0);
	SH_DRAW(12, 6); box(-1.3f + SH_DX, -0.9f, -0.3f, -0.7f + SH_DX, 0.2f, 0.3f, 80, 10, 10);
	SH_DRAW(12, 6); box(-1.0f + SH_DX, -0.9f, -0.5f, -0.4f + SH_DX, 0.3f, 0.1f, 80, 10, 10);
#elif A3_SHADOW == 13
#define SH_BOX(a, id, x0, x1, z0, z1, r, g, b) do { if (id) SH_DRAW(a, id); else SH_MASK(a); box(x0, -0.9f, z0, x1, 0.2f, z1, r, g, b); } while (0)
	// all masks, then IDs 5, 5, 6, 6 and 7
	SH_BOX(15, 0, -1.3f, -0.7f, -0.3f, 0.3f, 0, 0, 0);
	SH_BOX(15, 0, -1.0f, -0.4f, -0.5f, 0.1f, 0, 0, 0);
	SH_BOX(15, 0, -0.8f, -0.1f, 0.0f, 0.5f, 0, 0, 0);
	SH_BOX(15, 0, -0.5f, 0.3f, 0.2f, 0.8f, 0, 0, 0);
	SH_BOX(15, 0, -1.2f, 0.6f, 0.1f, 0.4f, 0, 0, 0);
	SH_BOX(15, 5, -1.3f, -0.7f, -0.3f, 0.3f, 20, 20, 40);
	SH_BOX(15, 5, -1.0f, -0.4f, -0.5f, 0.1f, 20, 20, 40);
	SH_BOX(12, 6, -0.8f, -0.1f, 0.0f, 0.5f, 80, 10, 10);
	SH_BOX(12, 6, -0.5f, 0.3f, 0.2f, 0.8f, 80, 10, 10);
	SH_BOX(10, 7, -1.2f, 0.6f, 0.1f, 0.4f, 10, 80, 10);
	// ID 8: the first volume beside all of it, the second over the first and the ones above
	SH_BOX(14, 0, 0.7f, 1.4f, -0.4f, 0.4f, 0, 0, 0);
	SH_BOX(14, 8, 0.7f, 1.4f, -0.4f, 0.4f, 90, 90, 10);
	SH_BOX(14, 0, -0.9f, 1.1f, -0.2f, 0.25f, 0, 0, 0);
	SH_BOX(14, 8, -0.9f, 1.1f, -0.2f, 0.25f, 90, 90, 10);
	SH_BOX(8, 0, -1.1f, 1.2f, -0.6f, 0.15f, 0, 0, 0);
	SH_BOX(8, 9, -1.1f, 1.2f, -0.6f, 0.15f, 10, 10, 120);
#elif A3_SHADOW == 14
#define SH_SPRITE(x0, z0, x1, z1, r, g, b) do { glBegin(GL_QUADS); \
		glColor3b(r, g, b); glVertex3f(x0, -0.49f, z1); glColor3b(r, g, b); glVertex3f(x1, -0.49f, z1); \
		glColor3b(r, g, b); glVertex3f(x1, -0.49f, z0); glColor3b(r, g, b); glVertex3f(x0, -0.49f, z0); glEnd(); } while (0)
	glPolyFmt(POLY_ALPHA(13) | POLY_CULL_NONE | POLY_ID(63));
	SH_SPRITE(-0.45f, -0.1f, -0.15f, 0.25f, 250, 250, 250);
	SH_SPRITE(-1.4f, 0.3f, -0.9f, 0.7f, 250, 60, 60);
	SH_SPRITE( 0.15f, 0.15f, 0.75f, 0.5f, 60, 250, 250);
	SH_SPRITE(-0.3f, 0.0f, 0.0f, 0.4f, 250, 250, 60);
	GFX_TEX_FORMAT = texDir;   // (alpha-bit holes: no mark there, the shadow shades the floor)
	GFX_PAL_FORMAT = 0;
	glBegin(GL_QUADS);
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(0),  inttot16(0));  glVertex3f(0.0f, -0.49f, 0.0f);
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(16), inttot16(0));  glVertex3f(0.55f, -0.49f, 0.0f);
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(16), inttot16(16)); glVertex3f(0.55f, -0.49f, -0.45f);
		glColor3b(255, 255, 255); glTexCoord2t16(inttot16(0),  inttot16(16)); glVertex3f(0.0f, -0.49f, -0.45f);
	glEnd();
	GFX_TEX_FORMAT = 0;
	SH_MASK(15); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	SH_DRAW(15, 63); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 20, 20, 40);
	SH_MASK(15); box(-0.1f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 0, 0, 0);
	SH_DRAW(15, 63); box(-0.1f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 20, 20, 40);
	SH_MASK(15); box(-1.3f, -0.9f, -0.2f, -0.3f, 0.0f, 0.5f, 0, 0, 0);
	SH_DRAW(20, 6); box(-1.3f, -0.9f, -0.2f, -0.3f, 0.0f, 0.5f, 10, 80, 10);
#elif A3_SHADOW == 15
#define SH_SPRITE(x0, z0, x1, z1, r, g, b) do { glBegin(GL_QUADS); \
		glColor3b(r, g, b); glVertex3f(x0, -0.49f, z1); glColor3b(r, g, b); glVertex3f(x1, -0.49f, z1); \
		glColor3b(r, g, b); glVertex3f(x1, -0.49f, z0); glColor3b(r, g, b); glVertex3f(x0, -0.49f, z0); glEnd(); } while (0)
	SH_MASK(15); box(-0.6f, -0.9f, -0.3f, 0.1f, 0.2f, 0.3f, 0, 0, 0);
	SH_DRAW(15, 3); box(-0.6f, -0.9f, -0.3f, 0.1f, 0.2f, 0.3f, 20, 20, 40);
	glPolyFmt(POLY_ALPHA(13) | POLY_CULL_NONE | POLY_ID(61));
	SH_SPRITE(-1.4f, 0.4f, -1.0f, 0.8f, 250, 60, 60);
	SH_MASK(15); box(-0.2f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 0, 0, 0);
	SH_DRAW(15, 3); box(-0.2f, -0.9f, -0.5f, 0.6f, 0.3f, 0.1f, 20, 20, 40);
	glPolyFmt(POLY_ALPHA(13) | POLY_CULL_NONE | POLY_ID(61));
	SH_SPRITE(1.0f, 0.4f, 1.4f, 0.8f, 60, 250, 250);
	glPolyFmt(POLY_ALPHA(19) | POLY_CULL_NONE | POLY_ID(3) | (1 << 11));
	SH_SPRITE(0.45f, -0.1f, 0.75f, 0.35f, 250, 250, 250);
	SH_SPRITE(0.6f, 0.05f, 0.95f, 0.45f, 250, 250, 60);
	SH_MASK(15); box(0.3f, -0.9f, -0.2f, 1.0f, 0.1f, 0.4f, 0, 0, 0);
	SH_DRAW(15, 3); box(0.3f, -0.9f, -0.2f, 1.0f, 0.1f, 0.4f, 20, 20, 40);
	SH_MASK(15); box(-1.4f, -0.9f, -0.6f, -0.9f, 0.0f, -0.2f, 0, 0, 0);
	SH_DRAW(20, 6); box(-1.4f, -0.9f, -0.6f, -0.9f, 0.0f, -0.2f, 10, 80, 10);
#else
	SH_MASK(15); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 0, 0, 0);
	SH_DRAW(15, 5); box(-0.5f, -0.9f, -0.3f, 0.3f, 0.2f, 0.3f, 20, 20, 40);
#endif
	glFlush(GL_TRANS_MANUALSORT);   // Z-buffer mode
}
#endif

// --- the 3D scene ---
static int polyAlpha = 31;
static void draw3D(void)
{
	glResetMatrixStack();
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	gluPerspective(70, 256.0 / 192.0, 0.1, 40);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glTranslatef(0.0f, 0.0f, -2.4f);
	glRotatef(27.0f, 0.0f, 1.0f, 0.0f);

	glMaterialf(GL_AMBIENT,  RGB15(31, 31, 31));
	glMaterialf(GL_DIFFUSE,  RGB15(31, 31, 31));
	glMaterialf(GL_SPECULAR, RGB15(0, 0, 0));
	glMaterialf(GL_EMISSION, RGB15(0, 0, 0));

#if A3_CASE == 27
	// minimal fixture: one flat opaque untextured triangle, same colour on all three
	// vertices (no Gouraud), Z-buffer depth mode (see glFlush below).
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1));
	glBegin(GL_TRIANGLES);
		glColor3b(200, 80, 40); glVertex3f(-1.0f,  1.0f, 0.0f);
		glColor3b(200, 80, 40); glVertex3f(-1.0f, -1.0f, 0.0f);
		glColor3b(200, 80, 40); glVertex3f( 1.0f, -1.0f, 0.0f);
	glEnd();
	glFlush(GL_TRANS_MANUALSORT);   // no GL_WBUFFERING -- Z-buffer mode
	return;
#endif
#if A3_CASE == 28
	// precision-stress fixture: extra off-axis rotation stacked on the standard 27-degree
	// Y rotation from above (genuinely oblique on two axes at once, not aligned to either
	// screen edge), four flat-coloured opaque triangles spanning a wide depth range.
	glRotatef(15.0f, 1.0f, 0.0f, 0.0f);
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1) | A3_PFOG);
	glBegin(GL_TRIANGLES);
		// 1: near-ish, oblique in depth
		glColor3b(220, 40, 40);
		glVertex3f(-0.9f,  0.55f, -0.5f);
		glVertex3f(-0.9f, -0.55f,  0.35f);
		glVertex3f( 0.9f, -0.55f, -0.1f);
		// 2: far, smaller
		glColor3b(40, 220, 40);
		glVertex3f(-0.3f,  0.25f,  0.9f);
		glVertex3f(-0.3f, -0.25f,  1.05f);
		glVertex3f( 0.3f, -0.25f,  0.95f);
		// 3: long thin sliver placed close to the left frustum edge (NDC x ~ -0.89,
		// verified in Python against this exact projection/modelview before landing
		// on these numbers -- gluPerspective(70, 4:3, 0.1, 40) + translate(-2.4) +
		// rotate(27,Y) + rotate(15,X), worst-case |NDC| ~0.94 on all three vertices
		// of this fixture, comfortable margin below the [-1,1] clip-avoidance check
		// in gxDs3dGeomFrameSupported() while still stressing near-edge precision)
		glColor3b(40, 40, 220);
		glVertex3f(-1.5f,  0.5f,  0.2f);
		glVertex3f(-1.5f, -0.5f,  0.25f);
		glVertex3f(-1.3f,  0.0f, -0.15f);
		// 4: mid triangle, different winding/orientation, depth-overlaps #1
		glColor3b(220, 200, 20);
		glVertex3f( 0.1f,  0.7f, -0.2f);
		glVertex3f( 0.75f, 0.1f,  0.4f);
		glVertex3f( 0.3f, -0.65f, 0.05f);
	glEnd();
#if A3_MTX == 3
	{
		// x' = x, y' = y, z' = -z/2, w' = -z: the object origin is clip (0, 0, 0, 0)
		static const m4x4 eyeP = { { 4096, 0, 0, 0,   0, 4096, 0, 0,   0, 0, -2048, -4096,   0, 0, 0, 0 } };
		glMatrixMode(GL_PROJECTION);
		glLoadMatrix4x4(&eyeP);
		glMatrixMode(GL_MODELVIEW);
		glLoadIdentity();
		glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(2));
		glBegin(GL_TRIANGLES);
			glColor3b(250, 250, 250); glVertex3f( 0.0f,  0.0f,  0.0f);
			glColor3b(250, 120,  20); glVertex3f(-1.0f, -0.5f, -1.0f);
			glColor3b( 20, 120, 250); glVertex3f( 1.0f, -0.5f, -1.0f);
		glEnd();
		glPolyFmt(POLY_ALPHA(16) | POLY_CULL_NONE | POLY_ID(3));
		glBegin(GL_TRIANGLES);
			glColor3b(250, 250, 250); glVertex3f( 0.0f,  0.0f,  0.0f);
			glColor3b(250,  20, 120); glVertex3f(-1.0f,  0.5f, -1.0f);
			glColor3b( 20, 250, 120); glVertex3f( 1.0f,  0.5f, -1.0f);
		glEnd();
	}
#endif
	glFlush(GL_TRANS_MANUALSORT | A3_WBUF);   // Z-buffer mode (W-buffer for case 32)
	return;
#endif
#if A3_CASE == 29
	// item 13f minimal fog fixture: one flat mid-grey quad (under the same unconditional
	// 27-degree Y rotation every case gets), tilted steeply in Z so its
	// near edge (bottom of screen) sits close to the camera and its far edge (top of screen)
	// sits deep in the frustum -- z spans -0.6 (near, same sign convention as case 28's "near"
	// triangles) to 0.9 (far, matching case 28's "far" triangle), covering most of the DS's
	// 15-bit fog index range across the fixture's own visible rows. Flat grey colour so any
	// fog-colour contamination is maximally visible against it (no per-channel colour of its
	// own to mask a wrong blend). POLY_FOG is required per-polygon (glPolyFmt's raw
	// GFX_POLY_FORMAT write has no default fog-enable bit -- found this pass: case 12's
	// own gradient-quad glPolyFmt call is missing it too, so that fixture's fog test
	// coverage was never actually exercising fogged polygons either; not fixed here,
	// out of scope, flagged in the log).
	glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(1) | POLY_FOG);
	glBegin(GL_TRIANGLES);
		glColor3b(180, 180, 180); glVertex3f(-1.4f,  1.0f,  0.9f);
		glColor3b(180, 180, 180); glVertex3f(-1.4f, -1.0f, -0.6f);
		glColor3b(180, 180, 180); glVertex3f( 1.4f, -1.0f, -0.6f);

		glColor3b(180, 180, 180); glVertex3f( 1.4f, -1.0f, -0.6f);
		glColor3b(180, 180, 180); glVertex3f( 1.4f,  1.0f,  0.9f);
		glColor3b(180, 180, 180); glVertex3f(-1.4f,  1.0f,  0.9f);
	glEnd();
	glFlush(GL_TRANS_MANUALSORT);   // no GL_WBUFFERING -- Z-buffer mode
	return;
#endif
#if A3_CASE == 30 || A3_CASE == 31
	texScene();
	return;
#endif
#if A3_CASE == 47
	toonScene();
	return;
#endif
#if A3_CASE == 38
	clipScene();
	return;
#endif
#if A3_CASE == 34
	transScene();
	return;
#endif
#if A3_CASE == 51
	shadowScene();
	return;
#endif
#if A3_ZBUF
	// 41-45: inside the view volume (no clipping) with flat colours, GxAccurate's scope
	glScalef(0.6f, 0.6f, 0.6f);
#define glColor3b(r, g, b) glColor3b(A3_FLAT)
#endif
#if A3_CASE != 25
	// big gradient quad (covers most of the screen), polygon id 1
#define A3_FLAT 200, 80, 40
		glPolyFmt(POLY_ALPHA(polyAlpha) | POLY_CULL_NONE | POLY_ID(1));
	glBegin(GL_TRIANGLES);
		glColor3b(255,   0,   0); glVertex3f(-2.0f,  1.4f, 0.0f);
		glColor3b(  0, 255,   0); glVertex3f(-2.0f, -1.4f, 0.0f);
		glColor3b(  0,   0, 255); glVertex3f( 2.0f, -1.4f, 0.0f);

		glColor3b(  0,   0, 255); glVertex3f( 2.0f, -1.4f, 0.0f);
		glColor3b(255, 255, 255); glVertex3f( 2.0f,  1.4f, 0.0f);
		glColor3b(255,   0,   0); glVertex3f(-2.0f,  1.4f, 0.0f);
	glEnd();
	// a smaller triangle in front, polygon id 2, its own alpha
#undef A3_FLAT
#define A3_FLAT 40, 200, 160
	glPolyFmt(POLY_ALPHA(polyAlpha) | POLY_CULL_NONE | POLY_ID(2));
	glBegin(GL_TRIANGLES);
		glColor3b(255, 255,   0); glVertex3f(-1.4f,  1.1f, 0.4f);
		glColor3b(  0, 255, 255); glVertex3f(-1.4f, -1.7f, 0.4f);
		glColor3b(255,   0, 255); glVertex3f( 1.7f, -0.6f, 0.4f);
	glEnd();
#endif
#undef glColor3b
	// case 25: matrices/material state set up identically above, but zero triangles submitted --
	// BG0's 3D slot is enabled in DISPCNT/BG0CNT and takes part in the frame exactly like every
	// other case, it just never has any content (equivalent to an all-holes, alpha=0 3D layer).
	glFlush(GL_TRANS_MANUALSORT | (A3_ZBUF ? 0 : GL_WBUFFERING));
}

#if A3_CLRIMG
// Bank A = clear colour image (texture slot 2), bank B = clear depth image (slot 3). Only cases
// with BG1-3 and sprites off use it (their tiles/OBJ data lived in A/B).
static void clearImageSetup(void)
{
	vramSetBankA(VRAM_A_LCD);
	vramSetBankB(VRAM_B_LCD);
	u16 *col = (u16 *)0x06800000, *dep = (u16 *)0x06820000;
	for (int y = 0; y < 256; y++)
		for (int x = 0; x < 256; x++) {
			u16 c = RGB15((x >> 3) & 31, (y >> 3) & 31, (((x ^ y) >> 4) & 31) | 4);
			if ((A3_CLRIMG == 3 && A3_TRANSBC != 6) || (((x >> 5) + (y >> 5)) & 3) != 0) c |= 0x8000;   // else a hole
			u32 d = 30900 + x * 4 + y * 2;
			if (((x >> 4) & 7) == 3 && ((y >> 4) & 3) == 1) d = 0;
			if (((x >> 4) & 7) == 6 && ((y >> 4) & 1) == 0) d = 0x7FFF;
			if (d > 0x7FFF) d = 0x7FFF;
			col[y * 256 + x] = c;
			u32 fb = (x & 1) << 15;
			if ((A3_FOGEDGE == 6 || A3_FOGEDGE == 7) && !(c & 0x8000)) fb = 0;   // case 70/71: opaque texels only
			dep[y * 256 + x] = (u16)(d | fb);
		}
	vramSetBankA(VRAM_A_TEXTURE_SLOT2);
	vramSetBankB(VRAM_B_TEXTURE_SLOT3);
#if A3_CLRIMG == 2
	GFX_CLRIMAGE_OFFSET = (45 << 8) | 83;
#elif A3_CLRIMG == 3
	GFX_CLRIMAGE_OFFSET = (7 << 8) | 200;
#endif
	glEnable(GL_CLEAR_BMP);
}
#endif

static int f;
#if A3_CASE == 4
static void hb(void) { if (REG_VCOUNT == 95) M_BG0HOFS = 100; else if (REG_VCOUNT == 261 || REG_VCOUNT == 262) M_BG0HOFS = 0; }
#endif
#if A3_CASE == 15
static void hb(void)
{
	if (REG_VCOUNT == 95) M_DISPCNT &= ~(1u << 3);
	else if (REG_VCOUNT == 261 || REG_VCOUNT == 262) M_DISPCNT |= (1u << 3);
}
#endif

int main(void)
{
	irqEnable(IRQ_VBLANK);
	videoSetModeSub(MODE_0_2D);
	BG_PALETTE_SUB[0] = RGB15(0, 0, 0);

	int bg0Prio = 1, bg1Prio = 3, bg2Prio = 2, bg3Prio = 0;
#if A3_CASE == 14
	bg0Prio = 3; bg1Prio = 3; bg2Prio = 0; bg3Prio = 1;
#endif
	setup2D(bg0Prio, bg1Prio, bg2Prio, bg3Prio);

	int cover = 0, semi = 0;
	u32 dcnt = MODE_0_2D | DISPLAY_BG0_ACTIVE | DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE | DISPLAY_SPR_1D | ENABLE_3D;
	int fog = 0;

#if A3_CASE == 0
	cover = 1;
	M_BLDCNT = (1 << 6) | L_BG3 | (L_BG0 << 8); M_BLDALPHA = 10 | (6 << 8);
#elif A3_CASE == 1 || A3_CASE == 16 || A3_CASE == 17
	;
#elif A3_CASE == 2
	M_BG0HOFS = 37;
#elif A3_CASE == 3
	M_BG0HOFS = 300;
#elif A3_CASE == 4
	irqSet(IRQ_HBLANK, hb); irqEnable(IRQ_HBLANK);
#elif A3_CASE == 5
	polyAlpha = 12;
#elif A3_CASE == 6
	polyAlpha = 12;
	M_BLDCNT = ((L_BG1 | L_BG2 | L_BD) << 8);
#elif A3_CASE == 7
	cover = 1;
	M_BLDCNT = (2 << 6) | L_BG0; M_BLDY = 8;
#elif A3_CASE == 8
	M_BLDCNT = (2 << 6) | L_BG0 | (L_BD << 8); M_BLDY = 8;
#elif A3_CASE == 9
	M_BLDCNT = (2 << 6) | L_BG0 | ((L_BG1 | L_BG2 | L_OBJ | L_BD) << 8); M_BLDY = 8;
#elif A3_CASE == 10
	dcnt |= (1u << 13);
	M_WIN0H = (40 << 8) | 200; M_WIN0V = (30 << 8) | 150;
	M_WININ = (L_BG0 | L_OBJ); M_WINOUT = (L_BG1 | L_BG2 | L_BG3);
#elif A3_CASE == 11
	M_BLDCNT = (1 << 6) | L_BG0 | ((L_BG1 | L_BD) << 8); M_BLDALPHA = 8 | (8 << 8);
#elif A3_CASE == 12
	fog = 1;
#elif A3_CASE == 13
	M_MBRIGHT = (2u << 14) | 8;
#elif A3_CASE == 94
	// Task a3dtex-slow: holes, darken BG0 (EVY 6), no 2nd targets, BG3 in front (3D drawn as a texture)
	M_BLDCNT = (3 << 6) | L_BG0; M_BLDY = 6;
#elif A3_CASE == 95
	// Task a3dtex-slow: cover, darken BG0 and BG3 (same key, EVY 11), BG3 in front
	cover = 1;
	M_BLDCNT = (3 << 6) | L_BG0 | L_BG3; M_BLDY = 11;
#elif A3_CASE == 96
	dcnt |= (1u << 13);
	M_WIN0H = (40 << 8) | 200; M_WIN0V = (30 << 8) | 150;
	M_WININ = (L_BG0 | L_BG2 | L_OBJ | 32); M_WINOUT = (L_BG0 | L_BG1 | L_BG2 | L_BG3 | L_OBJ);
	M_BLDCNT = (3 << 6) | L_BG2 | L_OBJ; M_BLDY = 9;
#elif A3_CASE == 97
	cover = 1;
	dcnt |= (3u << 13);
	M_WIN0H = (20 << 8) | 140; M_WIN0V = (20 << 8) | 120;
	M_WIN1H = (100 << 8) | 230; M_WIN1V = (60 << 8) | 170;
	M_WININ = (L_BG0 | L_BG3 | L_OBJ) | ((L_BG0 | L_BG3 | L_OBJ | 32) << 8);
	M_WINOUT = (L_BG0 | L_BG1 | L_BG3 | L_OBJ | 32);
	M_BLDCNT = (2 << 6) | L_BG3; M_BLDY = 7;
#elif A3_CASE == 14
	;
#elif A3_CASE == 15
	irqSet(IRQ_HBLANK, hb); irqEnable(IRQ_HBLANK);
#elif A3_CASE == 18
	;
#elif A3_CASE == 19
	;
#elif A3_CASE == 20
	semi = 0x0F;
	M_BLDCNT = ((L_BG0 | L_BD) << 8); M_BLDALPHA = 12 | (4 << 8);
#elif A3_CASE == 21
	cover = 1; semi = 0x01;
	M_BLDCNT = (1 << 6) | L_BG3 | ((L_BG0 | L_BG3) << 8); M_BLDALPHA = 10 | (6 << 8);
#elif A3_CASE == 22
	M_BLDCNT = (1 << 6) | L_BG1 | ((L_BG2 | L_BD) << 8); M_BLDALPHA = 10 | (6 << 8);
#elif A3_CASE == 24
	REG_BG1CNT |= BG_MOSAIC_ON; M_MOSAIC = 0x0033;
#elif A3_CASE == 25
	// identical BLDCNT/priority config to case 6, but draw3D() (below) submits zero triangles --
	// BG0's 3D slot stays enabled and takes part in mask3dCfg exactly as case 6 does.
	M_BLDCNT = ((L_BG1 | L_BG2 | L_BD) << 8);
#elif A3_CASE == 26
	// identical BLDCNT/priority config to case 6, but ENABLE_3D is left out of dcnt below -- BG0
	// is a plain text BG (its text-form BG0CNT from setup2D), never routed through the 3D-layer/
	// mask3d path at all.
	M_BLDCNT = ((L_BG1 | L_BG2 | L_BD) << 8);
	dcnt &= ~ENABLE_3D;
#elif A3_CASE == 27
	// Isolate the 3D layer completely: no other BG/OBJ visible, so a GX geometry-pass test
	// draw that composites on top of Engine A's normal 2D bands (rather than going through
	// the full 3D-layer/priority/hole compositing contract those other cases exercise) is
	// still position-correct with nothing else able to occlude it. Backdrop only + BG0/3D.
	dcnt &= ~(DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE);
#elif A3_CASE == 28
	// same isolation as case 27 -- nothing but the backdrop + BG0/3D visible, so the GX
	// overlay draw is position-correct with nothing else able to occlude it.
	dcnt &= ~(DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE);
#elif A3_CASE == 29
	// item 13f minimal fog fixture: same isolation as 27/28 (nothing but backdrop + BG0/3D
	// visible), one flat-shaded opaque untextured quad tilted steeply in Z so its depth
	// sweeps a wide range across the screen -- a real, non-degenerate fog gradient, not a
	// flat all-0/all-max case. holes (clear alpha 0) so the backdrop is visible where the
	// quad doesn't cover, same as case 1/27.
	dcnt &= ~(DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE);
	fog = 1;
#elif A3_CASE == 30 || A3_CASE == 31 || A3_CASE == 38 || A3_CASE == 47
	// textured fixture: same isolation as 27/28 (backdrop + BG0/3D only).
	dcnt &= ~(DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE);
#elif A3_CASE == 34 || A3_CASE == 51
	// translucent fixture: same isolation, clear colour alpha 31 (GxFast's translucent scope).
	cover = 1;
	dcnt &= ~(DISPLAY_BG1_ACTIVE | DISPLAY_BG2_ACTIVE | DISPLAY_BG3_ACTIVE | DISPLAY_SPR_ACTIVE);
#endif

	setupObjs(semi);
	videoSetMode(dcnt);
	M_BG0CNT = (M_BG0CNT & ~3) | bg0Prio;   // (videoSetMode does not touch BGxCNT; kept explicit)

	glInit();
#if A3_CASE == 12
	glEnable(GL_ANTIALIAS | GL_OUTLINE | GL_FOG);
	glSetOutlineColor(0, RGB15(31, 31, 0));
	glSetOutlineColor(1, RGB15(0, 31, 31));
	glFogColor(4, 8, 20, 12);
	glFogShift(3);
	glFogOffset(0x2000);
	for (int i = 0; i < 32; i++) glFogDensity(i, i * 4);
#elif A3_CASE == 29
	// fog-only, simplified from case 12 (no antialiasing/outline -- item 13e's own fixture
	// philosophy: case 27 was deliberately simpler than case 0, this is the same idea for
	// fog). Distinct fog colour (deep blue-green) so a wrong blend is easy to see by eye.
	// fogShift=0 / fogOffset=0 spreads the 32 density control points across the FULL
	// 0..32767 index range (32 * (1024>>0) == 32768) -- found this pass: case 12's own
	// fogShift(3)/fogOffset(0x2000) values only cover a narrow index band, and this
	// fixture's first attempt at similar values saturated to near-max fog across the
	// whole quad (not visibly degenerate by eye, but not the real gradient the task
	// asked for either) -- spanning the whole index space guarantees whatever depth
	// range the quad's vertices actually produce lands inside a real, non-flat slope.
	glEnable(GL_FOG);
	glFogColor(2, 6, 24, 24);
	glFogShift(0);
	glFogOffset(0);
	for (int i = 0; i < 32; i++) glFogDensity(i, i * 4);
#elif A3_CASE == 30 || A3_CASE == 31 || A3_CASE == 38 || A3_CASE == 47
	glEnable(GL_TEXTURE_2D);
	texSetup();
#if A3_CASE == 47
	toonSetup();
#endif
#elif A3_CASE == 34
	glEnable(GL_TEXTURE_2D | GL_BLEND | GL_ALPHA_TEST);
	glAlphaFunc(5);
	texSetup34();
#elif A3_CASE == 51
	glEnable(GL_TEXTURE_2D | GL_BLEND);
	texSetup34();
#else
	glEnable(GL_ANTIALIAS);
#endif
	(void)fog;
#if A3_FOGEDGE == 4 || A3_FOGEDGE == 5
	cover = 1;
#endif
	if (cover) glClearColor(6, 10, 18, 31); else glClearColor(0, 0, 0, 0);
#if A3_TRANSBC
	// Task trans-blendclear: the 3D alpha blends with the backdrop (2nd target); an alpha-0 clear
	// is magenta, so a fragment blended over it instead of written shows.
	if (A3_TRANSBC == 1 || A3_TRANSBC == 4 || A3_TRANSBC == 5) glClearColor(31, 0, 31, 0);
	if (A3_TRANSBC == 2) glClearColor(6, 10, 18, 12);
	if (A3_TRANSBC == 3 || A3_TRANSBC == 4) glDisable(GL_BLEND);
	M_BLDCNT = (L_BD << 8);
#endif
	glClearPolyID(63);
#if A3_SOLID
	glEnable(GL_FOG);   // (no polygon has POLYGON_ATTR bit 15 and the rear plane is not fogged: nothing to see of it)
	glFogShift(0);
	glFogOffset(0);
	for (int i = 0; i < 32; i++) glFogDensity(i, 127);
	glFogColor(31, 0, 31, 31);
#endif
#if A3_FOGEDGE
	// Task fog-edge (cases 65-72): fog colour (2, 6, 24), alpha per case; shift 0 / offset 0 as case 29.
	glEnable(GL_FOG);
	glFogShift(0);
	glFogOffset(0);
	for (int i = 0; i < 32; i++) glFogDensity(i, i * 4);
	glFogColor(2, 6, 24, A3_FOGEDGE == 5 ? 10 : (A3_FOGEDGE <= 3 ? 24 : 31));
#if A3_FOGEDGE == 2
	glEnable(GL_FOG_ONLY_ALPHA);
#endif
#if A3_FOGEDGE <= 3
	M_BLDCNT = (L_BD << 8);   // 3D alpha blends with the backdrop
#elif A3_FOGEDGE == 5
	M_BLDCNT = (L_BD << 8);
#endif
#if A3_FOGEDGE >= 3 && A3_FOGEDGE <= 5
	// the rear plane fogged: CLEAR_COLOR bit 15 (write-only, so the whole value)
	GFX_CLEAR_COLOR = cover ? (6 | (10 << 5) | (18 << 10) | 0x8000 | (31u << 16) | (63u << 24))
	                        : (0x8000 | (63u << 24));
#endif
#endif
#if A3_TCFOG
	glEnable(GL_FOG);
	glFogShift(0);
	glFogOffset(0);
	for (int i = 0; i < 32; i++) glFogDensity(i, i * 3);
	glFogColor(2, 26, 24, A3_TCFOG == 2 ? 10 : 31);
	M_BLDCNT = (L_BD << 8);   // 3D alpha blends with the backdrop
	GFX_CLEAR_COLOR = 28 | (4 << 5) | (8 << 10) | 0x8000 | ((A3_TCFOG == 2 ? 12u : 0u) << 16) | (63u << 24);
#endif
	glClearDepth(0x7FFF);
	glViewport(0, 0, 255, 191);
#if A3_CLRIMG
	clearImageSetup();
#endif

#if A3_CASE == 16
	lcdMainOnBottom();
#endif
#if A3_CASE == 18
	// display mode 2: bank C as a framebuffer full of noise
	vramSetBankC(VRAM_C_LCD);
	for (int i = 0; i < 128 * 1024 / 2; i++) ((u16 *)0x06840000)[i] = (u16)(hashb(i, 1) | (hashb(i, 2) << 8)) & 0x7FFF;
	M_DISPCNT = (M_DISPCNT & ~(3u << 16)) | (2u << 16);
	M_DISPCNT = (M_DISPCNT & ~(3u << 18)) | (2u << 18);   // VRAM_Block = 2 (bank C)
#endif
#if A3_CASE == 19
	M_DISPCNT = (M_DISPCNT & ~(3u << 16)) | (0u << 16);
#endif
#if A3_CASE == 23
	M_DISPCNT = (M_DISPCNT & ~(3u << 16)) | (3u << 16);
#endif
#if A3_CASE == 17
	vramSetBankC(VRAM_C_LCD);
#endif

	printf("");
	for (;;) {
		draw3D();
#if A3_CASE == 17
		// writeBlock 2 (C), 256x192, source A = the composited main screen, EVA 16; re-armed every frame
		M_DISPCAPCNT = (1u << 31) | (0u << 29) | (3u << 20) | (0u << 18) | (2u << 16) | 16;
#endif
		swiWaitForVBlank();
		oamUpdate(&oamMain);
		f++;
	}
	return 0;
}
