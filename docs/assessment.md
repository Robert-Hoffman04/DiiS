# DiiS Project Assessment

*Date: 2026-12-17 | Branch: `arm9-jit-infra` | HEAD: `43ffd9e` (60 commits ahead of `redux/arm9-jit-infra`)*

This document summarizes the current state of DiiS, in-progress and planned work, local Dolphin and host test verification, and a prioritized technical assessment of the highest-impact performance optimizations and glitch fixes.

---

## 1. Current State & In-Progress Work

All three host unit test suites (`tools/gx-frameplan-test`, `tools/gx-texconv-test`, `tools/library-test`) build and pass at HEAD `43ffd9e`.

### Confirmed in Dolphin at HEAD (`43ffd9e`)
- **Benchmark speeds (`GX Fast`, `tools/benchmark/results/20261217T070828Z_43ffd9e/report.md`):**
  - SM64DS (gameplay): **89.6 fps** (p95 15.8 ms)
  - LEGO Indiana Jones: **81.5 fps** (p95 21.8 ms)
  - New Super Mario Bros.: **81.2 fps** (p95 15.3 ms)
  - Kirby: Canvas Curse: **77.9 fps** (p95 19.9 ms)
  - Zelda: Spirit Tracks: **58.3 fps** (p95 26.6 ms)
  - Mario Kart DS: **37.9 fps** (p95 33.7 ms) — **new finding:** ARM9 JIT arena peaks at **98% full** (184 evictions, 6 flushes), vs ≤47% in every other tested game.
- **MEM1 headroom (`-DJIT_MEM_ACCOUNT`):** **`SYS_arena1 = 120 KiB`** free after boot (`SYS_arena2 = 38,203 KiB` free in MEM2) — tighter than the ~450–700 KiB noted in `docs/open-items.md`.
- **Cold MEM1 buffers (`-DDSA_RASTERSKIP_STATS -DDSB_STATS`):**
  - CPU 3D rasterizer (`screen`, `screenColor`, `decal_table` = 704 KB) is **0 steady-state frames** in GX Fast (`sm64g`, `st`, `nsmb`: `resolved=0`; `mkds`: `resolved=2` at state load).
  - CPU 2D compositor (`gpuBlendTable555` = 289 KB) has **0 steady-state bails** in GX Fast across `sm64g`, `mkds`, `st`, and `nsmb` (bails occur only right after savestate load).
- **Glitch repro captures (Software vs GX Fast in Dolphin):**
  - **Kirby: Canvas Curse** (`kirby_gameplay.ds0`, frame 400): **Fixed / stale in `BENCHMARKS.md`** — Software and GX Fast are bit-identical (`7fb94cd93b89`) and render cleanly.
  - **NSMB** (`nsmb_gameplay.ds0`, frame 400): **Did not reproduce** — Mario is drawn standing still in both Software and GX Fast.
  - **SM64DS billboard tint** (`sm64_billboard_tint.ds0`, frame 150): Yoshi is tinted green in both modes in Dolphin (hashes differ); real-Wii only as documented.
  - **Phantom Hourglass 3D** (`ph_3d_render_bug.ds0`, frame 200): T-posing Link over water is already baked into the savestate geometry in both modes.
  - **RockWrestler:** Still fails (`FAIL 000R/W` on first test).

A substantial wave of performance and rendering work has landed since `BENCHMARKS.md` (Oct 17, `fdcb4d7`) and the last full multi-game real-Wii run (`e02ef45`, Oct 20). As a result, **HEAD is significantly faster than the published benchmark table**, but most of these changes remain **unverified on real Wii hardware**:

- **3D Alpha Frames on GX (`docs/3d-alpha-gx.md`):** Complete in Dolphin (`aa255d0`, `d6df2e2`), including default-on `gpu` mode and GPU-side `s_3dFx` fade. Pending real-Wii confirmation.
- **Task 44 — High-Impact 2D CPU Fallbacks:** Landed for Spirit Tracks (`objmosaic` when `MOSAIC == 0`, `dfa70e5`), Mario Kart DS (`objwin` via I4 mask, `d708723`), LEGO Indiana Jones (`objbmpblend`, `45e48ea`), and `midframewrite` narrowing (`65f854a`, `1c7197f`). In the partial Oct 20 MKDS real-Wii log (`tools/benchmark/results/hw-logs/0006ab7-pf/AMCE-DEF2/`), Engine A CPU fallback time (`a_cpu`) dropped from 6.31 ms to **0.00 ms**.
- **3D GE Stream Lane & Prefetch:**
  - Prefetching `POLY`/`VERT`/`POLYMTX` (`0006ab7`) cut MKDS real-Wii frame time from **50.51 ms → 37.80 ms (`pf4`) → 33.24 ms (`pf8`)**.
  - **GE Stream Lane** (`b057fd6`–`0b4bea3`) is now default-on in `GxFast`, feeding raw vertices and matrix slots directly to GX hardware transform/clip/cull instead of CPU `SetVertex`. Untested on real Wii.
- **GBA-on-GX Sprint (25+ commits, Oct 21–29):** Per-line window/scroll/affine/fade/mosaic, exact 3-pass alpha compose, lazy readback, persistent BG planes, and effect TLUTs are implemented and tested in Dolphin. Untested on real Wii.
- **Pokémon Black 2 & HeartGold (Nov 1–2):**
  - Black 2 boot hang fixed via ARM9 JIT SMC tracking in bank 1 / ITCM (`29b5f4d`).
  - HeartGold ~97 ms CPU-raster frame spikes fixed via 3D texture cache slot eviction when all 256 slots fill (`43ffd9e`).
- **Documentation drift:** `docs/open-items.md` is the active single source of truth, though a few entries are stale — e.g., item 9 still lists freeing the 2.1 MB fade tables from MEM1, which is already implemented in `source/GPU.cpp` (`GPU_AllocFadeTables()` allocates from `arena2` / MEM2).

---

## 2. Planned Work (Tracked in `docs/open-items.md`)

1. **Waiting on Real Wii Verification:**
   - 3D alpha `gpu` mode + GPU fade, GE stream lane, all GBA GX work, and MEM1 free-margin measurement.
   - Unconfirmed hardware risks: libogc GX shadow-state restoration after display-list replay, CLUT reload order in the master-brightness pass, cache flush before CPU reads of GX copies, gpu-overlap fence assumption, and `GxFast` reliance on bit-identical GX depth-equal.
   - `hw_diag_2d3` SM64 stage run, `3d-percost` A/B builds, GUI Wiimote IR pointer, `usb:/` folder picker mount.
2. **Performance Queue:**
   - SM64DS stage GPU wait (`gxwait` ~4.2 ms; fill-bound), `g3rec` display-list bloat (~45% state-change bytes, 24 B/vertex), GE lighting-cache misses (92% in Phantom Hourglass), ARM9 JIT code density and real conditional execution, ARM7 + scheduler overhead (~5–6 ms/frame in PH/MKDS/ST), and native CI4/CI8 3D textures.
3. **Remaining 2D/3D Fallbacks & Visual Glitches:**
   - 2D bails (`tools/benchmark/results/2d-bails/LIST.md`): `blendunder`, remaining `midframewrite` (MKDS BG VRAM/palette at line 140, LEGO sprite alpha blink, real 2D VRAMCNT remaps), `bandoverflow` (PH B), `dispmode`, `blendobjoverlap`, affine OBJ windows, `objwinfx`, `objwin3d`, saturated `MASTER_BRIGHT` eager CPU lines.
   - Visible bugs: SM64DS billboard tint, HeartGold title Ho-Oh wing draw order, Phantom Hourglass 3D hang (GXSTAT matrix-stack error), NSMB Mario only drawing while animating, Kirby: Canvas Curse broken rendering, Pokémon Black 2 black bottom screen in opening overworld cutscene, and 10 RockWrestler interpreter failures.
4. **GBA Deferred Items:**
   - DMA0 ROM read & HBlank DMA timing, HBlank/VCount IRQs, GBA savestate OOM hang, GBA JIT SMC invalidation on DMA/BIOS writes.

---

## 3. Technical Assessment: Highest-Impact Work

Based on real-Wii Broadway PMC logs (`tools/benchmark/results/hw-logs/e02ef45/`, `0006ab7-pf/`) and static symbol inspection of `diis.elf`:

### A. Performance (Intensive DS Games)

1. **Reclaim ~1.7–2.0 MB of MEM1 `.bss` immediately (Low risk, high enabler)**
   `powerpc-eabi-nm -S --size-sort -r diis.elf` shows several cold or software-only buffers still occupying MEM1 (where only ~450–700 KB is currently free):
   - `_ZL6screen` (384 KB) + `_ZL11screenColor` (192 KB) + `_ZL11decal_table` (128 KB) = **704 KB** of CPU software-rasterizer buffers rarely touched in `GxFast`.
   - `gpuBlendTable555` (`source/GPU.cpp`) = **289 KB** (CPU 2D compositor only).
   - `s_bssSmcRegistry` = **512 KB** (only walked on SMC invalidation/block registration; keeping the 128 KB `s_bssSmcPageFlags` in MEM1 preserves fast-path speed).
   - `_ZL8s_canvas` (150 KB, GUI), `_ZL15extraDirEntries` (128 KB), `GbaTopScreen` (96 KB when in DS mode), and `memb_mem_pool_pbufs` (201 KB lwIP pool if not needed in non-network release builds).

   Moving these to `arena2` (MEM2) via the same `SYS_SetArena2Lo` pattern already used for `fadeInColors`/`fadeOutColors` (note: do **not** lower `SYS_SetArena2Hi`, which crashes on real hardware) frees ~1.7–2.0 MB of MEM1. This gives headroom to pull hot ARM7/3D tables into MEM1 and safely double-buffer present textures.

2. **Attack ARM9 JIT I-Cache Misses (`j9_exec`: 6.5–10.5 ms/frame)**
   Real-Wii Broadway PMC counters show `j9_exec` is heavily **instruction-cache bound**: **29.9%–31.5% of all cycles are I-cache miss stalls** (`L1I/ki ~30`, `L2I/ki ~11`, CPI 1.85–1.99), and `j7_exec` is similar (22%–24% I-miss stalls).
   - **Priority:** Shrink emitted PPC code footprint rather than adding inline fast paths that bloat Broadway's 32 KB L1I / 256 KB L2:
     - Hot/cold split (move slow/fallback tails out-of-line in the JIT arena).
     - Coalesce condition checks across same/inverse-condition runs and reuse `cr0` (`source/jit/jit_arm.cpp`).
     - Keep `addi r29` / dynamic-exit glue in shared stubs rather than duplicated per exit.

3. **3D Pipeline (`g3rec` + `g3prep` + `gpu_ge` + `a_3dtex`: 10–15 ms/frame)**
   - **Native CI4/CI8 + TLUT in the 3D texture cache (`source/gx/gx_ds_3d_render.cpp`):** Currently every 3D texture is expanded to `GX_TF_RGB5A3` or `GX_TF_RGBA8`. Native CI4/CI8 + TLUT cuts texture memory and conversion bandwidth 2–4×, directly targeting HeartGold's `a_3dtex` (3.8 ms/frame) and reducing cache thrashing.
   - **Tune `DSA_GX3D_PFDIST` to 8 (or profile 6–12):** On real Wii MKDS (`0006ab7-pf`), `pf8` beat the current default `pf4` by **4.56 ms/frame** (37.80 ms → 33.24 ms), slashing `g3rec` (6.20 → 4.61 ms) and `g3prep` (3.75 → 2.60 ms), where load-miss stalls were 50%–63% of cycles.
   - **Compact/indexed GX vertex formats in `g3rec`:** Dropping from 24 B/vertex and reducing redundant GX state-change commands (~45% of display-list bytes) reduces both CPU write bandwidth and GPU FIFO traffic.
   - **PH lighting-cache misses (92%)** and validating the GE stream lane on real Wii.

4. **Scheduler & ARM7 Overhead (`j7_exec` + `sched` + `j7_mem` + `j9m_io` ≈ 6–9 ms/frame)**
   - `sched` exhibits **20–24 branch mispredicts/ki** on Broadway, and `j9m_io` / `j7_fb` / `j9_fb` suffer 16%–24% I-miss stalls. Tightening scheduler dispatch cadence, reducing ARM7 IRQ-handler interpreter fallbacks, and moving the ARM7 block table to MEM1 (once MEM1 is freed) should recover multiple ms/frame in PH, ST, MKDS, and HeartGold.

### B. Glitches, Correctness & Hardware Hazards

1. **DS Present Texture TMEM Hazard (High priority for real HW):**
   `TopScreen` / `BottomScreen` / `DsDirectTex` are rewritten by `Draw()` without `GX_InvalidateTexRegion` or double-buffering (unconditional `GX_InvalidateTexAll` would degrade the 3D TMEM-warm path). On real Wii, this can display stale frames. Double-buffering these textures (enabled by MEM1 reclamation) or using targeted `GX_InvalidateTexRegion` fixes it cleanly.
2. **ITCM Mirror Aliasing in ARM9 JIT SMC:**
   `29b5f4d` fixed Pokémon Black 2's boot hang by tracking SMC in bank 1, but the SMC table indexes by virtual address rather than physical 32 KB ITCM offset (`addr & 0x7FFF`), so mirrored ITCM writes can still leave stale JIT blocks in other titles.
3. **High-Visibility Game Glitches Worth Prioritizing:**
   - **HeartGold Ho-Oh title depth/draw-order bug** (repro: `tools/benchmark/results/hgperf/st_title.ds0`, frame 300).
   - **SM64DS billboard tint** (repro: `tools/benchmark/states/sm64_billboard_tint.ds0`, A/B-testable against Software in Dolphin).
   - **NSMB Mario disappearing when stationary & Kirby: Canvas Curse broken rendering** (both noted in `BENCHMARKS.md`).
   - **Phantom Hourglass 3D hang** (GXSTAT matrix-stack error; needs a savestate captured before the hang).
   - **RockWrestler 10 interpreter failures** (blocks ARM9 JIT default-on gate).
   - **Remaining 2D `blendunder` bails** (916 frames in HeartGold) and **saturated `MASTER_BRIGHT` eager CPU lines** (48k lines in SM64DS fades).

---

## 4. Strategy for the 2 Real-Hardware Test Slots

Because the test Wii cannot connect over the network and installs are manual (2 tests total):

1. **HW Test 1 — Consolidated Baseline & Backlog Verification:**
   Build one instrumented SD-logging `.dol` from current HEAD (`43ffd9e`) with:
   ```text
   -DDIIS_PERFZONES -DDIIS_PERFZONES_PMC -DDIIS_GXSTATS -DDSB_STATS -DDSLZ_STATS -DDSA_GXGEOM_TEXSTATS -DDSA_RASTERSKIP_STATS
   ```
   Run an automated multi-scene sweep (covering SM64DS, MKDS, Spirit Tracks, NSMB, HeartGold, and Minish Cap) to simultaneously validate:
   - The GE stream lane (`0b4bea3`),
   - 3D alpha `gpu` mode + GPU fade (`d6df2e2`),
   - Task 44 2D fixes across ST/MKDS/LEGO/Kirby,
   - The entire GBA GX renderer, and
   - Current MEM1 headroom and real-Wii HeartGold/Black 2 timings.

2. **HW Test 2 — Hold in Reserve:**
   Reserve the second install to verify the next batch of high-impact changes (e.g., MEM1 reclamation + DS present TMEM fix + `pf8` / native CI4-CI8 3D textures + any hardware-only regressions surfaced by Test 1).
