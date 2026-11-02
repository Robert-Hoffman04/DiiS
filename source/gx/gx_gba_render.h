/*
    gx_gba_render.h - Stage 1 (Resource Sync) + Stage 4 (2D Compositing) GX
    implementation for the GBA PPU vertical slice (docs/ARCHITECTURE.md).

    Scope: all DISPCNT display modes (0-5) and both regular and affine OBJ.
    Affine BG (modes 1/2) and affine OBJ are drawn as a single textured quad
    per band/sprite whose 4 corner UVs are computed from the same affine
    formula the CPU reference (gba_ppu.cpp's sampleAffineBg/renderObjLine)
    uses per-pixel -- valid because that formula is linear in screen (x,y),
    so GX's per-pixel UV interpolation across a quad reproduces it exactly.
    Pixels the affine transform maps outside the source texture (common with
    rotation, and always possible with OBJ double-size) must read as fully
    transparent rather than a clamped edge texel: every affine-sampled
    texture (affine BG planes, all OBJ textures) is baked with a 1-texel
    transparent border and addressed with GX_CLAMP, so any UV that would
    fall outside the real content clamps onto that transparent border
    instead of smearing the edge row/column.

    WIN0/WIN1 rectangular windows and
    BLDCNT/BLDALPHA/BLDY blend (alpha-blend, brighten, darken) are now
    implemented natively in this file -- see "Windows" and "Blend" below.
    gxGbaRenderFrame() still returns false (CPU fallback via
    renderScanline(), untouched by this file) for:
     - the DISPCNT mode field's two prohibited encodings (6/7, which
       shouldn't occur on real ROMs);
     - no memory for a mosaic texture. Mosaic is drawn natively: a BG
       from a per-line texture, one texel per mosaic block: text BGs
       gather it out of the baked CI8 plane (gxBuildMosaicTex), affine
       BGs from VRAM with each line's g_gbaAffLines entry stepped back by
       (line % V) * (PB, PD) (gxBuildAffineMosaicTex), the bitmap BG2 from
       VRAM (gxBuildBitmapMosaicTex); MOSAIC is part of the band snapshot.
       Brighten/darken draws those through the effect TLUT / per-line
       lookup (modes 3/5: a faded twin texture); a mosaic alpha 1st target
       composes. A sprite with the OBJ mosaic bit draws from a per-frame
       CI8 texture of its on-screen pixels (gxBuildObjMosaicTex, a port of
       renderObjLine's mGBA rules: edge clamp, affine hold, widening).
     - alpha blend (BLDCNT effect field == 1) never bails: a frame the
       single pass under "Blend" can't draw takes the exact compose, with
       any number of 1st-target layers. Brighten/darken (effect == 2/3)
       are always reproducible natively too.

    ### Windows (WIN0/WIN1)

    Drawn through a per-line window texture, not scissor rectangles: the
    window registers are sampled per visible line (GxGbaWinLine, see
    gba_ppu.cpp's gxIsWindowRegister), so an HBlank-DMA window shape
    (spotlights, wipes) neither splits bands nor makes the CPU render a
    line. gxWinPrepare writes each line's winning WININ/WINOUT byte (bits
    0-5: BG0-3, OBJ, effect; WIN0 > WIN1 > OBJ window > outside,
    GBATEK's X2>240 / X1>X2 clamp; 0x3F where no window is enabled) into
    a 256x256 CI8 texture, rebuilt only when the per-line table changed
    (or, with the OBJ window on, OAM / VRAM). The OBJ window's mask is
    sampled on the CPU per window sprite pixel, a port of gba_ppu.cpp's
    renderObjLine (affine, double-size, vertical mosaic with its edge
    clamp, 4/8bpp, 1D/2D), so it is exact by construction. A second TEV
    stage samples it 1:1 through a screen-position texgen and multiplies
    the layer's alpha by its TLUT entry (0 or 255): one of 15 static
    256-entry tables per (layer bit, effect selector), selector = any /
    effect bit set / effect bit clear. A masked-off texel is therefore
    exactly a transparent one. A layer with an effect texture (or any
    layer in a compose pass, whose Z code carries the effect bit) is
    drawn twice, once per effect state; draws whose table enables no
    window byte present on the band's lines are skipped. Frames without
    any enabled window keep the single-stage path.
    Texture sampling (task 19): EVERY texture this file bakes (text BG,
    affine BG, OBJ, bitmap, effect scratch, backdrop) is GX_NEAR. GX_LINEAR
    had bled neighbouring texels into every tile edge (Dolphin samples ~1/16
    texel off centre). Affine BG/OBJ additionally (a) emit sample-point-
    compensated corner UVs (gxGbaAffineCorner, t=149/256, same technique
    and constant as DS Engine B's gxDsBAffineCorner) because GX samples
    pixel (x,y) at UV(x+t,y+t) while the CPU PPU samples at the integer
    pixel, and (b) use POWER-OF-TWO texture buffers (gxObjBufDim for OBJ,
    gxAffineBufDim for non-wrapping affine planes; wrapping planes are
    already pow2) because non-pow2 textures sample with a small negative
    bias under Dolphin. Consequence: a non-wrapping 1024px affine map
    (needs a 2048 texture) now bails to the CPU compositor
    (gxAffinePlaneUnsupported). Result: byte-identical to the CPU reference
    on all gba-refcheck fixtures incl. rotated/zoomed affinezoom/affinemag/
    affineshrink/affinenowrap. Fixture hashes were re-baselined.

    ### Blend (BLDCNT/BLDALPHA/BLDY)

    Implemented as a *bake-time* texel transform, not per-frame TEV/blend
    state: brighten/darken (BLDY, effect 2/3) recolor a target-1 layer's
    opaque texels toward white/black at bake time (gxApplyTexelEffect,
    reusing the same EVY/16 formula as gba_ppu.cpp's blendFade) -- exactly
    reproducible with no precondition, since Y-effect only ever looks at
    the topmost layer, never what's beneath it. Alpha blend (effect 1)
    instead bakes the target-1 layer's opaque texels with alpha scaled by
    EVA/16 (RGB5A3's alpha sub-format only has 3 bits, so this is a
    documented near-match: EVA/16 is rounded to the nearest of 8 levels,
    and RGB truncates 5->4 bits same as any other alpha-subformat texel --
    see gx_color.h) and lets this file's existing GX_BM_BLEND/SRCALPHA/
    INVSRCALPHA compositing (already used today so a transparent texel
    leaves the destination pixel untouched) do the actual per-pixel blend
    against whatever's already been painted there -- which is only
    guaranteed to equal GBATEK's specific "2nd-target layer directly
    beneath" when *every other active layer this frame (including the
    backdrop) is itself flagged 2nd-target in BLDCNT*, since with a single
    painter's-algorithm pass there's no way to make hardware blending
    conditional on which specific layer produced the destination pixel.
    gxGbaRenderFrame() computes this precondition once per frame
    (gxBlendPlanForFrame) -- along with requiring EVA+EVB==16, the standard
    translucency case that GX_BL_SRCALPHA/INVSRCALPHA's fixed dst factor
    (1-EVA/16) can represent exactly; GBA content that deliberately uses
    independent, non-complementary EVA/EVB coefficients is a rare, real,
    but out-of-scope case -- and bails the whole frame to the CPU
    compositor if it doesn't hold (rather than rendering some layers right
    and others wrong). It also needs exactly one active 1st-target layer,
    a BG (semi-transparent sprites count OBJ as one): a 1st-target layer
    under it (another BG, or a sprite under a blending sprite) would
    already be blended in the EFB. This single pass is GxFast only: its
    error on alphax.gba is up to 3 of 31 per channel (3-bit alpha, 4-bit
    RGB, GX blend rounding vs. GBATEK's floor). GxAccurate composes every
    band that blends (below).

    The backdrop as a brighten/darken 1st target (BLDCNT bit 5, the usual
    fade to black/white): each band draws a 1x1 CI8 texel through a
    16-entry effect TLUT of the faded colour over the plain backdrop,
    through window table 16 (effect bit set) when windows are on
    (gxDrawBackdropEffect). Effect slots (bitmap modes 3/5) are
    allocated before the vidmutex lock (gxEffectReserveFrame); a failed
    allocation bails the frame (`fxmem`).

    A sprite as a brighten/darken 1st target (BLDCNT bit 4) draws its
    effect-bit pixels in the top pass through a faded copy of its TLUT
    (gxObjFxTlutLoad: an effect-TLUT pool entry per 4bpp palette / 8bpp,
    effect and EVY, loaded into the shared OBJ TLUT slot). A semi-
    transparent sprite on a composing band that may blend (semiBlend,
    below) draws plain instead: gxComposeAlpha blends it where a 2nd
    target lies under it and fades it on the CPU elsewhere, as
    composePixel (the blend takes the unfaded colour).

    Exact compose (a frame whose precondition fails, e.g. Minish Cap's
    title: EVA+EVB = 18 and BG2/OBJ/backdrop not 2nd targets under the
    BG0 light rays): the frame is drawn in three passes, each EFB-copied
    (s_pass in the .cpp). The top pass is the plain stack with no alpha
    effect (the CPU's top layer per pixel); every draw also writes a layer
    code into Z (layer, window effect bit, semi-transparent sprite), and Z
    is copied out as Z8. The under pass redraws the stack with Z tested,
    not written: a BG/backdrop draw fails where Z holds its own code, a
    sprite fails where Z holds any OBJ code, which leaves the layer
    directly under each pixel's top (the GBA has one OBJ pixel per x, so
    a sprite is never under a sprite). The mask pass repeats that with
    flat white (TEV C0, texture alpha kept) where the layer is a 2nd
    target. Transparent texels are alpha-compared away so they write no
    Z. The CPU then applies gba_ppu.cpp's blendAlpha where the mask is set
    and the top code is a BLDCNT 1st target with the effect bit (alpha
    bands) or a semi-transparent sprite (any band, any window: a semi OBJ
    over a 2nd target blends whatever the effect, so an effect 0/2/3 band
    with one on its lines and an active 2nd target composes too), and
    writes the result into the direct-present copy (GBA_screen gets it through the lazy readback). Exact (A/B equal to the CPU on every
    frame, alpha2.gba: 2-4 targets, semi sprites over semi sprites,
    windows) whatever the 1st-target set, in a constant three passes.
    The Z8 code copy assumes the RGB8_Z24 EFB: with rmode->aa main.cpp
    runs RGB565_Z16, and a composing frame bails (`alpha`) there.

    BLDCNT/BLDALPHA/BLDY are per line (GxGbaBlendLine, sampled at each
    line's hook like scroll and windows), so a BLDY ramp or a BLDCNT
    toggled by HBlank DMA neither splits register bands nor bails
    `bandovf`. gxGbaRenderFrame splits each register band into runs of
    lines with equal blend registers and draws every run as a band of its
    own (s_bandRegs): its own blend plan, effect textures / TLUTs (keyed
    per effect and EVY, so a BLDY ramp needs at most 17 per layer),
    backdrop fade, scissor and compose table. Each pass then draws
    adjacent bands whose draws in that pass are the same as one run
    (gxDrawRuns: equal layer registers and planes, plus the top pass's
    per-layer effects / the mask pass's 2nd targets). In the top pass a
    brighten/darken that varies between the bands does not split the run:
    a CI8 layer whose effect varies draws once through an indirect lookup
    (its I8 index offsets the s coordinate of a 256 x 160 line texture
    whose row y is a copy of line y's effect TLUT: the TLUT draw's texel,
    bit for bit; gxFxLineBuild / gxFxLineStage), the backdrop through a
    4 x 160 line texture and sprites per sub-run of equal fade, so a
    per-line BLDY / BLDCNT ramp costs one draw per layer (an alpha effect,
    GxFast's single pass, and modes 3/5 still split). Bitmap modes use the same
    register bands (BG2 enable and BG2CNT priority per band; the bitmap
    draws between the OBJ tiers by that priority, as a tiled BG does).
    A tiled BG draws each band from the plane of that band's BGxCNT
    config (gxAssignPlanes: up to two planes per BG, else `bgcfg`), also
    where the frame-end DISPCNT disables it.
    A CI8 layer (text BG, affine BG, mode-4 bitmap) takes its effect
    through a 256-entry effect TLUT over the band's persistent plane
    instead of a baked effect texture (gxFxTlutLoad): the
    texel effect depends on the palette index only, so the result is the
    bake's, and a BLDY ramp costs one 512-byte TLUT per EVY.
    Every effect-1 band of such a frame composes, so it is uniform per
    frame.
    GxAccurate takes this path for every frame with an alpha band that
    blends something; GxFast only where the single pass's precondition
    fails.

    ### Native CI4/CI8

    The BASE (non-effect) persistent-cache bake path
    now uploads raw GBA palette-index texels via GX_InitTexObjCI + a TLUT
    built from the live GBA palette bank at bake time, instead of resolving
    each texel to RGB5A3 at bake time -- see docs/ARCHITECTURE.md
    ("2D BG/OBJ 4bpp/8bpp tiles"). Converted:
     - Affine BG planes (gxBakeAffineBgPlane): always CI8 -- affine map
       entries are a full byte with no per-tile palette selection, direct
       idx 0-255 into the whole 512-byte BG palette bank, exact.
     - OBJ, regular and affine (gxBakeObjTexture): CI4 for 4bpp, CI8 for
       8bpp -- a sprite has exactly one fixed OAM palNum field (not
       per-texel), so CI4's 16-entry TLUT is exact for 4bpp.
     - Text BG planes (gxBakeBgPlane): CI8 for BOTH 4bpp and 8bpp -- a
       deliberate, documented deviation from the task brief's literal
       "4bpp -> CI4" wording. A text BG map entry carries its OWN palNum
       per TILE (bits 12-15), so a single baked plane texture routinely
       spans multiple different 16-color sub-banks; GX binds exactly one
       TLUT per texture object per draw call, so a 16-entry CI4 TLUT could
       only ever represent ONE of those sub-banks correctly. 4bpp text BG
       instead bakes an 8-bit COMBINED index (palNum*16+idx) into CI8 with
       a 256-entry TLUT spanning the whole BG palette bank -- still a real,
       correct bandwidth/TMEM win over RGB5A3 (8 bits/texel vs 16), just not
       CI4's maximal 4-bit win. A per-palette-group multi-draw scheme (see
       docs/ARCHITECTURE.md's "Extended-palette 2D BGs") would
       get the maximal win but is a materially larger change, not attempted
       this pass -- documented follow-up.
     - Bitmap mode 4 (gxBakeBitmapMode, mode==4 only): CI8, direct idx 0-255
       into the whole BG palette bank, same as affine BG, entry 0
       transparent (GBATEK: "Color 0 (backdrop) is transparent, and OBJs
       may be displayed behind the bitmap").

    Left as RGB5A3, deliberately out of this task's scope:
     - Bitmap modes 3/5: direct 16bpp truecolor, not palette-indexed at all
       -- forcing them into a CI format would be a format-mismatch, not a
       conversion.
     - The backdrop (gxBakeBackdrop): a single 1x1 non-tile-indexed texel,
       lowest priority per the task brief; converting a 1-texel texture to
       CI+TLUT has no bandwidth benefit and adds a TLUT slot for no gain.
     - The bake-time-blend path (gxTexel's GXTEXEFFECT_*, see "Blend"
       above): RGB5A3, now only for bitmap modes 3/5 and the backdrop (BG
       planes take effect TLUTs).

    Two correctness subtleties, both load-bearing for this conversion:
     - **Index-0 transparency**: GBA hardware treats palette index 0 WITHIN
       EACH 16-color sub-bank as transparent for a 4bpp tile texel (i.e.
       every combined index that's a multiple of 16, not just combined
       index 0), and plain index 0 as transparent for 8bpp -- every TLUT
       built for a BG/OBJ TILE texture (NOT the backdrop, and NOT mode 4's
       bitmap TLUT -- see above) forces those specific entries' alpha to 0
       regardless of the real RGB stored at that GBA palette slot, matching
       the old `idx != 0` per-texel opacity test this file's gxTexel() call
       sites already used.
     - **Affine border-clamp technique**: affine BG planes and ALL OBJ
       textures still pad a 1-texel transparent border around real content
       (see this header's intro) so out-of-range affine UVs GX_CLAMP onto
       transparency instead of smearing the edge -- under CI4/CI8 the
       border/padding is filled with RAW INDEX 0, which the same TLUT
       (index-0-transparent, see above) resolves to alpha=0, keeping the
       technique exact. Buffer padding widened from the old RGB5A3 scheme's
       +4 (a 1-texel real border rounded up to RGB5A3's 4x4 block multiple)
       to +8 for the persistent CI4/CI8 caches specifically, since CI4's
       block shape is 8x8 and CI8's is 8x4 (gx_texformat.h) -- both wider
       than RGB5A3's 4x4, so +4 (only ever a multiple of 4) isn't guaranteed
       to satisfy either format's alignment the way +8 is (the underlying
       map/sprite dimension is always itself a multiple of 8).

    TLUT hardware-slot assignment (gxBgTlutSlot/kBmpTlutSlot/kObjTlutSlot/
    gxAffineBgTlutSlot, gx_gba_render.cpp): text BG0-3 and affine BG2/BG3
    each get their OWN permanently-dedicated GX_TLUTn name (GX_TLUT0-3 and
    GX_TLUT6/7 respectively) rather than sharing one slot between a BG
    index's text and affine bakes -- deliberately, so a mode switch (text
    <-> affine) can never leave a cache's `valid` flag true while the TMEM
    slot it references was silently overwritten by the other variant's bake
    in between (each cache's own dirty-gate has no visibility into the
    other cache's writes to a shared TMEM slot). Bitmap mode 4 gets its own
    slot (GX_TLUT4). OBJ (128 possible sprites, only 16 GX_TLUTn names
    exist) shares ONE slot (GX_TLUT5), reloaded via GX_LoadTlut immediately
    before every persistent-cache OBJ draw (not just on a rebake) since a
    different sprite's draw in between may have overwritten it -- the index
    TEXTURE data is still cached/reused across frames exactly as task 4
    already does; only the (cheap, 32-512 byte) TLUT reload happens every
    draw. The second (slot-1) planes of text BG0-3 / affine BG2-3
    (gxAssignPlanes) take GX_TLUT10-13 / GX_TLUT14-15, the window mask
    GX_TLUT8 and effect TLUTs GX_TLUT9: all 16 names are used.

    Known limitation, not fixed this pass: a rebake gate (gxObjNeedsRebake/
    gxBgPlaneNeedsRebake/gxAffineBgPlaneNeedsRebake, tasks 4-5) still
    triggers a FULL re-bake (VRAM tile decode AND TLUT rebuild) whenever
    EITHER the tile-index/config dependency OR the palette dependency is
    dirty -- it doesn't distinguish a palette-only change (which, now that
    index and color are decoupled, only needs a cheap TLUT rebuild, no VRAM
    re-decode at all) from a VRAM/config change. This was a deliberate
    choice to keep task 6 additive on top of tasks 4/5's existing
    dirty-gating contract rather than restructuring it into two independent
    triggers -- a real, cheap follow-up win (skip the VRAM decode on a
    palette-only dirty), not attempted here.

    Design choices specific to this GX path (deviations/simplifications from
    an idealized Stage 1/4, documented rather than silent):
     - Stage 1 dirty-gating: OBJ (task 4) and now the backdrop + all four
       BG planes (task 5) use per-target fine-grained gates built on
       gx_frameplan.h's GxDirtyBitmap::isPageDirty() -- see the next bullet
       and the "OBJ textures" bullet below. Bitmap-mode (DISPCNT mode 3/4/5)
       textures are the one remaining consumer of the original coarse
       whole-VRAM-or-palette anyDirty() gate; not narrowed by task 5 (out of
       its BG/backdrop-specific scope) or task 4 (OBJ-specific scope) --
       still correct (never renders stale data), just leaves a cheap win on
       the table for a future task.
     - A BG plane's tile/map layout (char base, map base, size, color depth)
       is baked once per frame using the register value current at bake time
       (i.e. the frame's final value for that register) even though Stage 4
       draws it per-band with that band's own scroll (HOFS/VOFS) snapshot --
       only scroll is treated as varying per-band, not the underlying tile
       data layout. Mid-frame BGxCNT bank-switch tricks are rare and, if hit,
       degrade to slightly stale tile layout for the bands drawn before the
       final value, not a crash. Task 5's per-plane rebake gate
       (gxBgPlaneNeedsRebake/gxAffineBgPlaneNeedsRebake) reads this same
       frame-final register value to decide dirtiness, consistent with what
       gxBakeBgPlane/gxBakeAffineBgPlane themselves bake from -- it inherits
       this simplification rather than working around it.
     - OBJ textures: task 4 closed this gap for OBJ
       specifically -- each OAM index's baked texture (s_objTex[]) now
       carries the OAM fields (tile-index/shape/size/color-mode/
       palette-index) and DISPCNT 1D/2D bit it was baked from, and is only
       re-decoded when gxObjNeedsRebake() finds either those fields
       changed or the exact VRAM tile bytes/palette entries that
       configuration depends on were written (via gx_frameplan.h's
       GxDirtyBitmap::isPageDirty(), not just the coarse anyDirty() the
       bullet above still describes for bitmap-mode planes).
     - BG textures: task 5 closed this gap for the
       backdrop and all four BG planes, replicating task 4's OBJ pattern.
       The backdrop (gxBackdropNeedsRebake) gates on exactly its one
       dependency, BG palette color 0 (2 bytes). Each BG plane
       (gxBgPlaneNeedsRebake for text mode, gxAffineBgPlaneNeedsRebake for
       affine) carries a last-baked fingerprint (char base, map base, color
       depth / map size, and for affine, the overflow-wrap bit -- piggy-
       backing on fields the cache already stored for drawing, e.g.
       mapWpx/mapHpx/mapPx/wrap, rather than duplicating them) and is only
       re-baked when that fingerprint changes or its dependency bytes were
       written. Two deliberate precision/simplicity tradeoffs, both
       documented in detail at gx_gba_render.cpp's gxBackdropNeedsRebake()
       comment block (not repeated in full here):
        - Text BG char-VRAM dependency is a conservative superset --
          [charBase, charBase + 1024*tileBytes), the full range any of the
          map's 10-bit tile indices could reach at the BG's current color
          depth -- not a byte-exact "only the tiles this map actually
          references" range (which would require walking the tilemap
          before baking, at roughly the bake's own cost, just to decide
          whether to bake). Map-VRAM dependency IS exact (gxBakeBgPlane's
          own block addressing always produces one contiguous span).
          Affine BG's dependency ranges are both exact (byte-per-tile map,
          full-byte tile index into an always-8bpp charset).
        - Every BG plane (4bpp text, 8bpp text, and affine) gates on the
          whole 512-byte BG palette bank, not the tightest-possible
          per-map-entry sub-palette -- unlike OBJ, a text BG map entry
          carries its OWN palNum per tile (not one fixed OAM field), so a
          byte-exact version has the same chicken-and-egg map-walk problem
          as the char-VRAM case above. This means multiple BG planes that
          use different sub-palettes still all re-bake together on any BG
          palette write, even one none of them actually reads -- a
          deliberate, documented conservative simplification, not an
          oversight (see tools/gba-refcheck/bgcache.s for the
          synthetic-ROM proof this surfaced during testing).
       HOFS/VOFS (scroll) and, for affine, PA/PB/PC/PD/reference-point are
       deliberately NOT part of any BG fingerprint, for the same reason
       task 4 excludes OBJ's affine matrix: both are read fresh every frame
       via UV/quad math and never affect the baked texture's pixels.
       Per-frame dirty tracking (queue item 21, closed): the dirty bitmaps
       are cleared every frame (GxFramePlan::beginFrame()), and the rebake
       gates above only run for a plane that is enabled / a sprite that is
       visible, so a dependency write made while a plane was disabled, a
       sprite was parked / off-screen / hidden by DISPCNT's OBJ enable, or
       the bitmap layer was inactive used to be lost and the stale cached
       texture shown when it came back. gxInvalidateStaleCaches() (called at
       the very top of gxGbaRenderFrame, before any bail) now evaluates the
       dependency test of EVERY valid cache each frame from its own cached
       fingerprint (backdrop, s_bgPlane[], s_affBgPlane[], s_objTex[],
       bitmap) and clears `valid` on those whose bytes were written; the
       existing gates then re-bake lazily only when the layer is next drawn.
       Exception: BG planes (text and affine, both slots) drawn within
       the last kPlanePatchAge frames are patched in place instead
       (gxPatchBgPlane / gxPatchAffineBgPlane: only the map entries whose
       entry or tile page was written are re-decoded into the CI8 texture,
       from the plane's own config), and a BG palette write that changes an
       entry the plane's TLUT shows (s_bgPlanePal shadow) only marks the
       TLUT for rebuild -- animated tiles rewrite a few pages of a
       256x256+ plane most frames, and games rewrite the backdrop or copy
       an unchanged palette every VBlank. Fixtures: tools/gba-refcheck/
       bgpatch.s, planepatch.s (-DGBA_MUTATE_BGPATCH / -DGBA_MUTATE_PLANEKEEP
       fail them).
       Skipped entirely on a frame with no VRAM/palette write. Same rule as
       DS Engine B's GX_DSB_DROP_IF_STALE. The bitmap layer additionally
       carries a mode/page fingerprint (a mode 3/4/5 or DISPCNT page switch
       with no write must re-bake) and is only baked/drawn while DISPCNT
       BG2 is enabled, like the CPU sampler. Fixtures: tools/gba-refcheck/
       dirtygate.s, dirtybmp.s.
     - Affine BG parameters are per line (GxGbaAffLine), not per band: the
       matrix and the internal reference point are sampled at each visible
       line's hook, so HBlank-DMA / IRQ Mode-7 floors neither split bands nor
       cost CPU lines. The reference point is gba_ppu.cpp's accumulator
       (latched at frame start and on every BGxX/Y write, as on hardware,
       advanced by PB/PD per line), read by the CPU and GX alike.
     - Output still round-trips through the CPU-side GBA_screen buffer (via
       GX_CopyTex) rather than presenting the EFB directly -- Stage 7 (final
       present) hasn't landed yet, so this keeps the existing harness/present
       code (which expects GBA_screen as a plain RGB565-family buffer)
       working unchanged.

       Task 3 narrowed, rather than removed, this gap:
       a genuinely direct EFB->XFB present (skipping GBA_screen entirely)
       was ruled out as unsafe for this task -- gxGbaRenderFrame() runs on
       the emulation thread (called from gbaPpuEndFrame(), itself called
       from DSExec()), while the actual EFB->XFB copy (GX_CopyDisp) and the
       cursor/FPS overlay draws happen on main.cpp's separate draw_thread
       LWP, synchronized only at frame granularity via vidmutex. Two
       independently-configured GX state setups (this file's
       gxSetup2DState() vs. draw_thread's own matrix/TEV/Z state) would
       have to agree on EFB ownership and draw ordering with the cursor/FPS
       overlay layered on top, entirely across that thread boundary, to
       make a same-EFB same-copy scheme safe -- judged too large a
       restructuring (a real frame-boundary handshake between the
       emulation thread and draw_thread doesn't exist today) to fold into
       this task safely. See "Future follow-up" below.

       What task 3 *did* land, still GBA_screen/GPU_screen-preserving (so
       harness_frame.cpp capture and GPU_screen-based savestate blobs are
       unaffected) but removing the double-conversion penalty from the
       actual on-screen present: gxGbaRenderFrame() keeps this frame's
       still-swizzled RGB5A3 GX_CopyTex output around
       (gxGbaBlitNativeTop()); main.cpp's Draw() uses that directly for the
       top-screen present via a block-aligned memcpy instead of re-driving
       it through GBA_screen's BGR555 downconvert + Draw()'s own
       RGB15_REVERSE per-pixel reconversion back up to RGB5A3. GBA_screen
       and GPU_screen are filled from the same copy only on demand (lazy
       readback, g_gbaScreenPending in gba_ppu.h: every reader resolves
       first, so captures, CRCs and savestates see the same pixels). See gxGbaBlitNativeTop()'s own comment below for the full reasoning,
       including why draw_thread and Draw() being already serialized by
       vidmutex is what makes even this narrower change safe.

       Future follow-up (not started): give draw_thread and the emulation
       thread a real per-frame handshake (e.g. draw_thread waits on a
       frame-ready condvar/semaphore posted at the end of
       gbaPpuEndFrame()/GPU_RenderLine(), instead of the current
       free-running "draw_thread renders whatever's currently in
       TopScreen/BottomScreen, whenever vidmutex is free" model) so that a
       true direct-EFB present (this file draws straight into the frame
       draw_thread is about to copy out, cursor/FPS overlay drawn on top of
       it in the same pass, no separate GX_CopyTex/CPU round trip at all)
       becomes safe to build. That's a cross-cutting change to main.cpp's
       threading model, not scoped to this file, and affects DS-mode
       present too -- a separate task.

    Deferred CPU scanlines + GX decision point (item
    13j): gba_ppu.cpp no longer runs renderScanline() at every visible line's
    HDraw end. The lines are DEFERRED and rendered late, by the CPU, only if a
    barrier (a write to a video register / VRAM / palette / OAM, flushed BEFORE
    the write lands), an out-of-scope line (mosaic, OBJ window, forced blank,
    prohibited or changed mode) or a bail of this file's gxGbaRenderFrame()
    needs them; when this file handles the frame they are simply dropped. To
    make that exact the frame decision moved from gbaPpuEndFrame() (after the 68
    VBlank lines) to gbaPpuHDrawEnd(159) (end of the visible lines, like the DS
    engines): it used to bake VBlank-period VRAM/OAM/register writes -- the NEXT
    frame's -- into THIS frame, one frame early relative to the CPU compositor
    (the bgcache "1px scroll phase" fixture caveat). The dirty bitmaps are
    consequently cleared at the end of gxGbaRenderFrame() instead of
    gbaPpuBeginFrame(). An out-of-scope line makes gxGbaRenderFrame() bail
    (gbaPpuLazyForceBail()) so the CPU result -- exact -- stands. A
    VRAM/palette/OAM write while a lazy frame is in flight splits it: the
    write's barrier has CPU-rendered every line before it with the pre-write
    data, so rows [0, gbaPpuLazyCpuRows()) are kept and GX (frame-final data)
    only produces the rows after the frame's LAST such write (a write before
    line 0's hook keeps the whole frame on GX; a split leaving GX fewer than
    32 rows bails). Test hooks:
    -DGBA_FORCE_CPU (always bail), -DGBA_NOLAZY, -DDSLZ_FORCE_LAZY (with
    GBA_FORCE_CPU: always defer + flush), -DDSLZ_STATS, -DDSLZ_FRAMECRC,
    -DGBA_MUTATE_LZROWS (ignore the split: GX overwrites the CPU rows).

    Present-state hygiene: gxGbaRenderFrame()
    holds vidmutex (non-recursive; never called with it held) across its whole
    GX sequence, calls main.cpp's GxRestorePresentState() before unlock, and
    does its EFB->texture copy with clear=GX_TRUE so the raw 240x160 draw does
    not ghost in the EFB corner under draw_thread's present. Without this the
    live window showed only a clipped corner (see the log). Same clear fix
    applied to gx_ds_engineb_render.cpp (deviation from task scope).

    GX-only (libogc), like gx_mask.* -- verified by cross-compilation only,
    not a host-side unit test.
*/
#ifndef GX_GBA_RENDER_H
#define GX_GBA_RENDER_H

#include "../types.h"
#include "gx_frameplan.h"

// Per-band register snapshot the GX path needs to redraw a band with the
// state that was actually in effect when it was recorded, since by the time
// Stage 4 runs (end of frame, see gx_frameplan.h) every register already
// holds its final value for the frame. Populated by gba_ppu.cpp's register
// write funnel (gxOnRegisterWritten) in lockstep with
// g_gbaFramePlan.bands -- entry 0 is the frame-start snapshot, entry N is
// the state recorded at the write that created band-boundary N-1. This
// relies on register writes being recorded in non-decreasing scanline order
// within a frame (true: gba_ppu.cpp calls this from the real-time scanline
// executor, never out of order), so band index from
// GxBandTracker::finalize() lines up with this array's index without a
// separate remapping table -- see gxOnRegisterWritten's comment.
struct GxGbaBandRegs {
	u16 dispcnt;
	u16 bgcnt[4];
	// Blend registers: per line (GxGbaBlendLine), not banded. gxGbaRenderFrame
	// splits each band into runs of lines with equal blend registers and gives
	// each run a copy of its band's entry with these three filled from the
	// line table; the snapshot's own values are unused. The window, scroll and
	// affine registers are not here either: they are per line (GxGbaWinLine,
	// GxGbaScrollLine, GxGbaAffLine).
	u16 bldcnt, bldalpha, bldy;
	u16 mosaic;   // MOSAIC (BG H/V sizes drive the text-BG mosaic texture, gxBuildMosaicTex)
};
static const int GX_GBA_MAX_BAND_REGS = GxBandTracker::kMaxBands;
extern GxGbaBandRegs g_gbaBandRegs[GX_GBA_MAX_BAND_REGS];

// One visible line's window and scroll state, sampled by gba_ppu.cpp at that line's HDraw-end hook
// (the values an on-time render of the line reads). Window and scroll writes do not split bands
// (HBlank DMA rewrites them every line for spotlights, wipes and wavy BGs), so GX draws from these
// per-line tables instead (gxWinPrepare, gxDrawBgQuad), and the deferred CPU lines swap them back in
// (gbaLzFlush).
struct GxGbaWinLine {
	u16 winEn;   // DISPCNT & 0xE000 (WIN0/WIN1/OBJ window enables)
	u16 win0h, win1h, win0v, win1v, winIn, winOut;
	u16 objDc, mosaic;   // with the OBJ window on: DISPCNT & 0x1047 (OBJ enable, 1D mapping, BG mode) and MOSAIC, else 0
};
struct GxGbaScrollLine {
	u16 hofs[4], vofs[4];   // raw BG0-3 HOFS/VOFS (9 bits used)
};
// Affine BG2/BG3 (index 0/1) per line, for Mode-7 floors (PA-PD / BGxX/Y rewritten every line by
// HBlank DMA or an IRQ): x/y is the internal reference point the line renders with (gba_ppu.cpp's
// s_affX/s_affY, 20.8: latched at frame start and on every BGxX/Y write, advanced by PB/PD after each
// line); pa..pd are the line's matrix. GX draws one quad per run of lines whose matrix is equal and
// whose reference point advanced by exactly pb/pd (gxDrawAffineBgQuad).
struct GxGbaAffLine {
	s32 x[2], y[2];
	s16 pa[2], pb[2], pc[2], pd[2];
};
// BLDCNT/BLDALPHA/BLDY per line (gradient fades and per-line transparency by HBlank DMA or a timer IRQ):
// gxGbaRenderFrame draws each run of lines with equal values as its own band (blend plan, effect
// textures, backdrop fade and compose table per run).
struct GxGbaBlendLine {
	u16 bldcnt, bldalpha, bldy;
};
static const int GX_GBA_LINES = 160;
extern GxGbaBlendLine g_gbaBlendLines[GX_GBA_LINES];
extern GxGbaWinLine g_gbaWinLines[GX_GBA_LINES];
extern GxGbaScrollLine g_gbaScrollLines[GX_GBA_LINES];
extern GxGbaAffLine g_gbaAffLines[GX_GBA_LINES];

bool gxGbaRenderInit();
void gxGbaRenderShutdown();

// Attempts the GX Stage 1+4 path for the frame that just finished executing
// (called from gbaPpuEndFrame(), after all of this frame's register/VRAM/OAM
// writes have landed and been traced into g_gbaFramePlan). Returns true if
// it drew and filled GBA_screen (the caller should skip its own CPU
// compositor for this frame); false if the current frame's mode/content
// isn't handled yet, in which case GBA_screen is left untouched and the
// caller must run its CPU fallback for the whole frame.
bool gxGbaRenderFrame();
// Queue item 13j: true once gxGbaRenderInit() succeeded and the present mutex exists, i.e. when
// gxGbaRenderFrame() could handle a frame at all (gates deferred CPU line rendering).
bool gxGbaRenderReady();
// Lazy readback: after a GX-handled frame GBA_screen rows below gbaPpuLazyCpuRows() are stale until
// this runs (gbaPpuResolveScreen calls it; no-op unless g_gbaScreenPending, gba_ppu.h).
void gxGbaReadbackScreen();

// Task 3 (Stage 7 partial present win): when the most
// recent gxGbaRenderFrame() call rendered this frame via the real GX
// draw+GX_CopyTex path (not a CPU-bail return, and not the forced-blank
// early return -- see gxGbaRenderFrame()'s header comment), that call's
// GX_CopyTex output is still sitting in this file's internal scratch
// buffer, already in RGB5A3-swizzled (4x4 texel block) form -- the exact
// format a GX texture object needs, no per-pixel conversion required.
//
// dst256x192Rgb5a3 must point at a 256*192 u16 buffer already holding a
// GX_TF_RGB5A3-swizzled, cleared/transparent (all-zero) border -- this
// function only ever overwrites the top-left [0,240)x[0,160) texel region
// (block-row-aligned memcpy, 4-texel-aligned since GBA_SCREEN_W/H are both
// multiples of 4) to match the same top-left placement
// gbaPpuEndFrame()'s GPU_screen blit already uses, leaving the right
// 16-texel and bottom 32-texel border untouched. Caller (main.cpp's
// InitVideo/Draw()) is responsible for that one-time clear; this function
// never clears anything itself, so it stays a cheap block memcpy with no
// per-frame memset.
//
// Returns false (does nothing to dst) if the last gxGbaRenderFrame() call
// did not render natively this frame -- caller must fall back to its
// regular GPU_screen-based top-screen conversion in that case.
bool gxGbaBlitNativeTop(void *dst256x192Rgb5a3);

#endif // GX_GBA_RENDER_H
