# run15 example report (Dolphin)

**DOLPHIN DATA. This shows that the tools work. It says nothing about a Wii:** Dolphin has no caches, no stall or instruction counters and a much cheaper CPU model, and its GPU times belong to the PC.

## mkds

### 1. The frame (truth pass)

Frames 200 to 1399 of the entry: **15.77 ms per frame, 63.4 frames per second** (full speed: 16.72 ms, 59.83). The game shows a new 3D picture every 1.00 frames.

| frames | count | mean ms | p50 | p95 | worst |
|---|---:|---:|---:|---:|---:|
| all | 1200 | 15.77 | 15.33 | 22.15 | 29.14 |

Per frame: 11.50 M cycles. No instruction or cache counts: Dolphin does not count them.

Game instructions run by the JIT per frame: ARM9 192506, ARM7 40288.
Sound: the player asked for 908544 samples and got 908544 (0.00% missing, heard as gaps).

### 2. Can the passes be compared?

| pass | ms per frame | against truth | same game frames | problems |
|---|---:|---:|---|---|
| truth | 15.77 | +0.0% | all | none |
| sample | 15.82 | +0.3% | all | none |
| why1 | 16.29 | +3.3% | all | none |
| why2 | 16.28 | +3.2% | all | none |
| why3 | 16.29 | +3.3% | all | none |
| zones | 17.98 | +14.0% | all | none |
| gpu | 15.80 | +0.2% | all | none |
| truth2 | 15.77 | -0.0% | all | none |
| gpum | 16.33 | +3.5% | all | none |

Drift: the second truth pass, run after the others, is -0.01% off the first. Differences below that size mean nothing.

### 3. Where the time goes (sampler)

26811 samples, one every 0.708 ms. Milliseconds are per display frame and scaled to the truth pass (the sampler's own cost, +0.3%, is taken out). A row of n samples is good to about 1/sqrt(n): 100 samples +-10%, 1000 +-3%.

| what | ms | share | cycles / instr. | instr. fetch stall | load stall | mispredicts / 1000 |
|---|---:|---:|---:|---:|---:|---:|
| 3D: geometry engine | 4.27 | 27.1% | - | - | - | - |
| Sound | 2.97 | 18.8% | - | - | - | - |
| 3D: drawing on GX (CPU side) | 2.54 | 16.1% | - | - | - | - |
| Game code: ARM9 (JIT) | 2.22 | 14.1% | - | - | - | - |
| Scheduler and events | 0.84 | 5.3% | - | - | - | - |
| Memory and I/O from game code | 0.82 | 5.2% | - | - | - | - |
| Main loop and controllers | 0.82 | 5.2% | - | - | - | - |
| Game code: ARM7 (JIT) | 0.59 | 3.8% | - | - | - | - |
| 2D: compositor and scanlines | 0.57 | 3.6% | - | - | - | - |
| JIT: compile and dispatch | 0.10 | 0.6% | - | - | - | - |
| Interpreter and BIOS calls | 0.01 | 0.1% | - | - | - | - |
| Present to the TV | 0.01 | 0.0% | - | - | - | - |
| Measuring | 0.00 | 0.0% | - | - | - | - |
| **unexplained** (time no sample stands for) | -0.00 | -0.0% | - | - | - | - |
| **total = truth pass** | 15.77 | 100% | - | - | - | - |

Check: the rows add up to 15.77 ms, the truth pass is 15.77 ms, tolerance 1.0%: **OK**. Of the sampled time 0.0% has no function name.
The four stall columns come from the zones pass and stand for the matching zones, not for the exact rows; "-": not known (Dolphin has no such counters).

#### Functions

| function | part | ms | share | samples | hottest source lines |
|---|---|---:|---:|---:|---|
| SPU_MixAudio | Sound | 2.38 | 15.1% | 4041 | SPU_MixAudio (SPU.cpp:794) 38%, s32floor (SPU.h:56) 21% |
| compiled blocks | Game code: ARM9 (JIT) | 1.72 | 10.9% | 2931 |  |
| gfx3d_execute3D | 3D: geometry engine | 1.29 | 8.2% | 2194 | gfx3d_execute3D (gfx3d.cpp:3051) 23%, gfx3d_execute3D (gfx3d.cpp:3062) 22% |
| gxDs3dLaneDraw | 3D: drawing on GX (CPU side) | 1.00 | 6.3% | 1695 | gxDs3dLaneDraw (gx_ds_3d_render.cpp:4914) 25%, gxDs3dLaneDraw (gx_ds_3d_render.cpp:4917) 17% |
| gfx3d_sendCommandBlockToFIFO | 3D: geometry engine | 0.87 | 5.5% | 1477 | void GXF_Hardware::receiveBlock<true,... (gfx3d.cpp:224) 36%, void GXF_Hardware::receiveBlock<true,... (gfx3d.cpp:228) 32% |
| ge_setVertex | 3D: geometry engine | 0.76 | 4.8% | 1293 | ge_setVertex (gfx3d.cpp:1281) 78%, ge_laneVertex (gfx3d.cpp:1283) 11% |
| Execute | Main loop and controllers | 0.75 | 4.7% | 1270 | void NDS_exec<true> (NDSSystem.cpp:2554) 14%, unsigned long long const& std::min<un... (stl_algobase.h:237) 11% |
| std::pair<int, int> armInnerLoop<true, true, true> | Scheduler and events | 0.69 | 4.4% | 1172 | JITCache::getBlock (jit_cache.h:355) 23%, std::pair<int, int> armInnerLoop<true... (perf_run.h:47) 18% |
| floorf, called by SPU_MixAudio | Sound | 0.54 | 3.4% | 921 |  |
| memory and exit thunks | Game code: ARM9 (JIT) | 0.49 | 3.1% | 830 |  |
| compiled blocks | Game code: ARM7 (JIT) | 0.38 | 2.4% | 643 |  |
| gxDs3dBindPoly | 3D: drawing on GX (CPU side) | 0.27 | 1.7% | 464 | gxDs3dTexFind (gx_ds_3d_render.cpp:409) 38%, gxDs3dBindPoly (gx_ds_3d_render.cpp:98) 27% |
| gfx3d_sendCommandToFIFO | 3D: geometry engine | 0.23 | 1.5% | 390 | GFX_FIFOsend (FIFO.cpp:263) 27%, void GXF_Hardware::receive<false> (gfx3d.cpp:159) 26% |
| gxDs3dFastPoly | 3D: drawing on GX (CPU side) | 0.21 | 1.3% | 358 | gxDs3dFastPoly (gx_ds_3d_render.cpp:4721) 10%, gxDs3dFastPoly (gx_ds_3d_render.cpp:4751) 8% |
| memory and exit thunks | Game code: ARM7 (JIT) | 0.20 | 1.3% | 342 |  |
| gxDsBRenderFrameImpl | 2D: compositor and scanlines | 0.19 | 1.2% | 322 | gxDsBObjWinBuildMask (gx_ds_engine_impl.inc:3403) 34%, gxDsBObjWinBuildMask (gx_ds_engine_impl.inc:3408) 30% |
| SetVertexFull | 3D: geometry engine | 0.17 | 1.1% | 288 | SetVertexFull (gfx3d.cpp:1466) 40%, SetVertexFull (gfx3d.cpp:1401) 26% |
| gxDs3dFrameGate | 3D: drawing on GX (CPU side) | 0.17 | 1.1% | 284 | gxDs3dFrameGate (gx_ds_3d_render.cpp:2828) 11%, gxDs3dLaneGate (gx_ds_3d_render.cpp:2403) 9% |
| gxDs3dClipFast | 3D: drawing on GX (CPU side) | 0.15 | 0.9% | 247 | gxDs3dClipFast (gx_ds_3d_render.cpp:982) 11%, gxDs3dClipFast (gx_ds_3d_render.cpp:976) 9% |
| DmaController::exec | Memory and I/O from game code | 0.13 | 0.8% | 226 | DmaController::exec (MMU.cpp:2327) 12%, _MMU_ARM9_read32 (MMU.cpp:3986) 10% |
| gfx3d_glBegin | 3D: geometry engine | 0.12 | 0.8% | 204 | gfx3d_glBegin (gfx3d.cpp:2550) 57%, gfx3d_glBegin (gfx3d.cpp:2389) 32% |
| Sequencer::execDmaTimers | Scheduler and events | 0.12 | 0.7% | 197 | TSequenceItem_Timer<0, 0>::isTriggered (NDSSystem.cpp:1275) 12%, Sequencer::execDmaTimers (NDSSystem.cpp:2026) 11% |
| gxDsBSnapshotBandRegs | 2D: compositor and scanlines | 0.11 | 0.7% | 193 | gxDsBSnapshotBandRegs (gx_ds_engine_impl.inc:1196) 34%, gxDsBSnapshotBandRegs (gx_ds_engine_impl.inc:1222) 16% |
| ge_lanePolyDone | 3D: geometry engine | 0.10 | 0.6% | 164 | ge_lanePolyDone (gfx3d.cpp:1253) 59%, ge_lanePolyDone (gfx3d.cpp:1228) 21% |
| gfx3d_glNormalCompute | 3D: geometry engine | 0.09 | 0.6% | 159 | gfx3d_glNormalCompute (gfx3d.cpp:2044) 30%, gfx3d_glNormalCompute (gfx3d.cpp:2074) 23% |
| arm9_gxWrite32 | Memory and I/O from game code | 0.09 | 0.6% | 158 | arm9_gxWrite32 (jit_arm9_profile.cpp:145) 72%, NDS_Reschedule (NDSSystem.cpp:1881) 27% |
| GXF_FIFO_handleEvents | 3D: geometry engine | 0.09 | 0.6% | 148 | GXF_FIFO_handleEvents (FIFO.cpp:198) 77%, GXF_FIFO_handleEvents (armcpu.h:260) 11% |
| execsqrt | Memory and I/O from game code | 0.08 | 0.5% | 142 | isqrt (MMU.cpp:86) 72%, execsqrt (MMU.cpp:80) 15% |
| JITCache::invalidateSMCTarget | JIT: compile and dispatch | 0.08 | 0.5% | 132 | JITCache::smcMirrorFor (jit_cache.h:199) 55%, JITCache::invalidateSMCTarget (jit_cache.cpp:652) 45% |
| gxDs3dRenderFastDraw | 3D: drawing on GX (CPU side) | 0.08 | 0.5% | 130 | gxDs3dRenderFastDraw (gx_ds_3d_render.cpp:1174) 16%, gxDs3dRenderFastDraw (gx_ds_3d_render.cpp:1175) 11% |
| gxDs3dTransShapeBuild | 3D: drawing on GX (CPU side) | 0.08 | 0.5% | 129 | gxDs3dTransShapeBuild (gx_ds_3d_render.cpp:1215) 50%, gxDs3dTransShapeBuild (gx_ds_3d_render.cpp:1218) 17% |
| arm9_ioWrite32 | Memory and I/O from game code | 0.07 | 0.5% | 125 | MMU_ARM9_hotWrite (MMU.cpp:3442) 22%, MMU_ARM9_hotWrite (MMU.cpp:3441) 15% |
| _MMU_ARM9_write32 | Memory and I/O from game code | 0.07 | 0.4% | 113 | _MMU_ARM9_write32 (MMU.cpp:3469) 35%, _MMU_ARM9_write32 (MMU.cpp:3840) 31% |
| gxDs3dPolyVerts | 3D: drawing on GX (CPU side) | 0.07 | 0.4% | 111 | gxDs3dClipTrivialReject (gx_ds_3d_render.cpp:907) 31%, gxDs3dPolyVerts (gx_ds_3d_render.cpp:892) 27% |
| __moddi3, called by execdiv | Memory and I/O from game code | 0.06 | 0.4% | 107 |  |
| PPCDCacheFlushAsync, called by gfx3d_ensureRendered | 3D: geometry engine | 0.06 | 0.4% | 105 |  |
| memcmp, called by Execute | Main loop and controllers | 0.06 | 0.4% | 105 |  |
| __divdi3, called by execdiv | Memory and I/O from game code | 0.06 | 0.4% | 104 |  |
| gfx3d_execute | 3D: geometry engine | 0.06 | 0.4% | 103 | gfx3d_execute (gfx3d.cpp:1950) 42%, gfx3d_execute (gfx3d.cpp:2935) 18% |
| gxDs3dPrepareTex | 3D: drawing on GX (CPU side) | 0.06 | 0.4% | 98 | gxDs3dTexFind (gx_ds_3d_render.cpp:409) 92%, gxDs3dPrepareTex (gx_ds_3d_render.cpp:561) 4% |
| gfx3d_glTexCoord | 3D: geometry engine | 0.06 | 0.4% | 94 | gfx3d_glTexCoord (gfx3d.cpp:2312) 100% |
| GXF_Hardware::unpack | 3D: geometry engine | 0.05 | 0.3% | 93 | GXF_Hardware::unpack (gfx3d.cpp:310) 65%, GXF_Hardware::unpack (gfx3d.cpp:328) 25% |
| everything below 0.05 ms |  | 1.48 | 9.4% |  |  |

#### Game functions

The game's own functions by address (found through the BL instructions in its RAM, so a function only called through pointers is counted with the one before it). "helpers" is emulator code called from the function's compiled blocks: I/O registers, GX commands, slow memory.

| function | CPU | code | compiled code, ms | helpers, ms | share | samples |
|---|---|---|---:|---:|---:|---:|
| 0214d044 | ARM9 | ARM | 0.174 | 0.351 | 3.3% | 891 |
| 02147d88 | ARM9 | ARM | 0.031 | 0.112 | 0.9% | 242 |
| 01ff9048 | ARM9 | ARM | 0.064 | 0.065 | 0.8% | 220 |
| 0212f094 | ARM9 | ARM | 0.090 | 0.000 | 0.6% | 153 |
| 01ffdee4 | ARM9 | ARM | 0.079 | 0.005 | 0.5% | 144 |
| 01ffcf7c | ARM9 | ARM | 0.039 | 0.045 | 0.5% | 142 |
| 01ff8424 | ARM9 | ARM | 0.082 | 0.000 | 0.5% | 139 |
| 02039860 | ARM9 | ARM | 0.023 | 0.046 | 0.4% | 118 |
| 02146b80 | ARM9 | ARM | 0.028 | 0.028 | 0.4% | 95 |
| 02147e28 | ARM9 | ARM | 0.054 | 0.000 | 0.3% | 91 |
| 03802034 | ARM7 | ARM | 0.022 | 0.031 | 0.3% | 89 |
| 01ffd900 | ARM9 | ARM | 0.045 | 0.000 | 0.3% | 77 |
| 020224e0 | ARM9 | ARM | 0.045 | 0.000 | 0.3% | 76 |
| 037fe088 | ARM7 | ARM | 0.045 | 0.000 | 0.3% | 76 |
| 0214c7e8 | ARM9 | ARM | 0.022 | 0.022 | 0.3% | 74 |
| 02039828 | ARM9 | ARM | 0.042 | 0.000 | 0.3% | 71 |
| 01ffff38 | ARM9 | ARM | 0.009 | 0.028 | 0.2% | 63 |
| 01ffdb70 | ARM9 | ARM | 0.037 | 0.000 | 0.2% | 63 |
| 01ff8000 | ARM9 | ARM | 0.022 | 0.011 | 0.2% | 56 |
| 037fce24 | ARM7 | ARM | 0.031 | 0.000 | 0.2% | 52 |
| 02147e8c | ARM9 | ARM | 0.006 | 0.023 | 0.2% | 49 |
| 0200fcb4 | ARM9 | ARM | 0.026 | 0.000 | 0.2% | 44 |
| 037fe2e4 | ARM7 | ARM | 0.026 | 0.000 | 0.2% | 44 |
| 021484d0 | ARM9 | ARM | 0.025 | 0.000 | 0.2% | 43 |
| 01ff921c | ARM9 | ARM | 0.025 | 0.000 | 0.2% | 42 |
| 0200ca9c | ARM9 | ARM | 0.023 | 0.000 | 0.1% | 39 |
| 02022656 | ARM9 | ARM | 0.023 | 0.000 | 0.1% | 39 |
| 021482cc | ARM9 | ARM | 0.009 | 0.014 | 0.1% | 39 |
| 0200c894 | ARM9 | ARM | 0.021 | 0.000 | 0.1% | 35 |
| 037f8528 | ARM7 | ARM | 0.018 | 0.002 | 0.1% | 34 |
| 0200cae4 | ARM9 | ARM | 0.019 | 0.000 | 0.1% | 33 |
| 03801de4 | ARM7 | ARM | 0.011 | 0.008 | 0.1% | 32 |
| 01ff9144 | ARM9 | ARM | 0.019 | 0.000 | 0.1% | 32 |
| 037fa278 | ARM7 | ARM | 0.011 | 0.008 | 0.1% | 31 |
| 0214818c | ARM9 | ARM | 0.007 | 0.011 | 0.1% | 30 |
| 037fc094 | ARM7 | ARM | 0.017 | 0.000 | 0.1% | 29 |
| 0214cc04 | ARM9 | ARM | 0.016 | 0.001 | 0.1% | 29 |
| 0214ccd4 | ARM9 | ARM | 0.016 | 0.000 | 0.1% | 28 |
| 037fd484 | ARM7 | ARM | 0.016 | 0.000 | 0.1% | 27 |
| 037fbbd8 | ARM7 | ARM | 0.007 | 0.009 | 0.1% | 27 |
| 409 more functions |  |  | 1.161 | 0.114 | 8.1% | 2167 |

#### What makes the slow frames slow

The slowest 5% of the sampler pass's frames (60 frames, 22.20 ms and up) against the average frame:

| what | average frame, ms | slow frame, ms | difference |
|---|---:|---:|---:|
| 3D: geometry engine | 4.27 | 6.51 | +2.23 |
| Sound | 2.97 | 5.14 | +2.18 |
| 3D: drawing on GX (CPU side) | 2.54 | 4.17 | +1.62 |
| Game code: ARM9 (JIT) | 2.22 | 2.68 | +0.46 |
| Main loop and controllers | 0.82 | 1.12 | +0.29 |
| JIT: compile and dispatch | 0.10 | 0.25 | +0.15 |
| Game code: ARM7 (JIT) | 0.59 | 0.68 | +0.09 |
| Memory and I/O from game code | 0.82 | 0.88 | +0.06 |
| Present to the TV | 0.01 | 0.01 | +0.00 |
| Interpreter and BIOS calls | 0.01 | 0.01 | +0.00 |
| Measuring | 0.00 | 0.00 | -0.00 |
| Scheduler and events | 0.84 | 0.79 | -0.05 |
| 2D: compositor and scanlines | 0.57 | 0.46 | -0.11 |

Threads: emulation 83.9%, audio 16.1%, present 0.0%.

### 4. Waiting (truth pass)

| the emulation thread waits for | ms per frame | p95 | worst | frames with more than 0.05 ms |
|---|---:|---:|---:|---:|
| GPU fence | 0.000 | 0.00 | 0.00 | 0 |
| GPU draw-done | 0.000 | 0.00 | 0.00 | 0 |
| GX lock (present thread) | 0.000 | 0.00 | 0.00 | 0 |
| SD read | 0.000 | 0.00 | 0.00 | 0 |
| audio | 0.000 | 0.00 | 0.00 | 0 |

### 5. CPU events per frame (truth and why passes)

Not available: Dolphin counts only cycles.

### 6. Cross-check: zones

Zone switches cost time themselves (this pass: +14.0%), mostly in the zones with many entries. Milliseconds as measured.

| zone | ms | entries | cycles / instr. | instr. fetch stall | load stall | mispredicts / 1000 |
|---|---:|---:|---:|---:|---:|---:|
| gpu_ge | 3.64 | 796 | - | - | - | - |
| j9_exec | 3.46 | 4807 | - | - | - | - |
| g3rec | 2.49 | 1 | - | - | - | - |
| sched | 2.20 | 4308 | - | - | - | - |
| dma | 1.53 | 406 | - | - | - | - |
| j7_exec | 1.00 | 1665 | - | - | - | - |
| j9m_gxfifo | 0.62 | 1831 | - | - | - | - |
| j9m_io | 0.58 | 931 | - | - | - | - |
| spu | 0.56 | 263 | - | - | - | - |
| gpu_2d | 0.52 | 194 | - | - | - | - |
| g3prep | 0.46 | 2 | - | - | - | - |
| a_gx | 0.29 | 7 | - | - | - | - |
| j7_mem | 0.21 | 1062 | - | - | - | - |
| a_3drb | 0.11 | 2 | - | - | - | - |
| g3tex | 0.09 | 1 | - | - | - | - |
| b_gx | 0.08 | 6 | - | - | - | - |
| b_bakeobj | 0.07 | 2 | - | - | - | - |
| arm9_build | 0.04 | 1 | - | - | - | - |
| sum | 17.98 |  |  |  |  |  |

### 7. The GPU

Time stamps of the running game, nothing drained: a batch starts when the CPU writes its first command (or the batch before it ends) and ends at the GPU's draw-sync interrupt. While the CPU is still writing a batch the GPU may be waiting for commands, so "active" is an upper limit of its work.

| batch | per frame | GPU active, ms per frame | CPU writing it, ms per frame | GPU finishes after the CPU, ms |
|---|---:|---:|---:|---:|
| setup3d | 1.00 | 0.01 | 0.00 | 0.00 |
| 3d | 1.00 | 2.93 | 2.48 | 0.45 |
| copy3d | 1.00 | 0.01 | 0.09 | 0.37 |
| 2d_a | 1.00 | 0.04 | 0.07 | 0.32 |
| 2d_b | 1.00 | 0.03 | 0.05 | 0.23 |
| present | 0.86 | 0.01 | 0.01 | 0.01 |
| **all** | 5.86 | 3.01 | 2.70 |  |

The GPU is active at most 19% of the frame.

The GPU drained after every batch (frame times of this pass mean nothing):

| batch | CPU writing, ms per frame | until the GPU is done, ms per frame |
|---|---:|---:|
| setup3d | 0.01 | 0.01 |
| 3d | 2.49 | 3.01 |
| copy3d | 0.10 | 0.10 |
| 2d_a | 0.06 | 0.06 |
| 2d_b | 0.05 | 0.05 |
| present | 0.01 | 0.01 |

All GPU counters read 0 (Dolphin does not have them).

## st

### 1. The frame (truth pass)

Frames 200 to 1399 of the entry: **10.32 ms per frame, 96.9 frames per second** (full speed: 16.72 ms, 59.83). The game shows a new 3D picture every 2.19 frames.

| frames | count | mean ms | p50 | p95 | worst |
|---|---:|---:|---:|---:|---:|
| all | 1200 | 10.32 | 7.27 | 15.83 | 18.29 |
| new 3D picture drawn | 547 | 15.15 | 15.30 | 16.02 | 18.29 |
| in between | 653 | 6.26 | 6.84 | 7.31 | 7.71 |

Per frame: 7.52 M cycles. No instruction or cache counts: Dolphin does not count them.

Game instructions run by the JIT per frame: ARM9 150438, ARM7 74144.
Sound: the player asked for 594048 samples and got 594048 (0.00% missing, heard as gaps).

### 2. Can the passes be compared?

| pass | ms per frame | against truth | same game frames | problems |
|---|---:|---:|---|---|
| truth | 10.32 | +0.0% | all | none |
| sample | 10.35 | +0.3% | all | none |
| why1 | 10.70 | +3.8% | all | none |
| why2 | 10.70 | +3.8% | all | none |
| why3 | 10.70 | +3.8% | all | none |
| zones | 12.56 | +21.7% | all | none |
| gpu | 10.34 | +0.3% | all | none |
| truth2 | 10.32 | +0.0% | all | none |
| gpum | 10.52 | +2.0% | all | none |

Drift: the second truth pass, run after the others, is +0.02% off the first. Differences below that size mean nothing.

### 3. Where the time goes (sampler)

17543 samples, one every 0.708 ms. Milliseconds are per display frame and scaled to the truth pass (the sampler's own cost, +0.3%, is taken out). A row of n samples is good to about 1/sqrt(n): 100 samples +-10%, 1000 +-3%.

| what | ms | share | new 3D picture, ms | in between, ms | cycles / instr. | instr. fetch stall | load stall | mispredicts / 1000 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Sound | 2.25 | 21.8% | 3.10 | 1.54 | - | - | - | - |
| Game code: ARM9 (JIT) | 1.63 | 15.8% | 2.50 | 0.90 | - | - | - | - |
| 3D: geometry engine | 1.46 | 14.1% | 3.16 | 0.03 | - | - | - | - |
| Game code: ARM7 (JIT) | 1.30 | 12.6% | 1.28 | 1.31 | - | - | - | - |
| 3D: drawing on GX (CPU side) | 1.26 | 12.2% | 2.03 | 0.61 | - | - | - | - |
| Scheduler and events | 0.76 | 7.3% | 1.03 | 0.53 | - | - | - | - |
| Memory and I/O from game code | 0.71 | 6.9% | 0.87 | 0.57 | - | - | - | - |
| Main loop and controllers | 0.69 | 6.7% | 0.88 | 0.53 | - | - | - | - |
| 2D: compositor and scanlines | 0.23 | 2.3% | 0.27 | 0.21 | - | - | - | - |
| Interpreter and BIOS calls | 0.02 | 0.2% | 0.02 | 0.02 | - | - | - | - |
| JIT: compile and dispatch | 0.01 | 0.1% | 0.01 | 0.01 | - | - | - | - |
| Present to the TV | 0.01 | 0.1% | 0.01 | 0.00 | - | - | - | - |
| Measuring | 0.01 | 0.1% | 0.01 | 0.00 | - | - | - | - |
| Library code, caller unknown | 0.00 | 0.0% | 0.00 | 0.00 | - | - | - | - |
| **unexplained** (time no sample stands for) | 0.00 | 0.0% | - | - | - | - | - | - |
| **total = truth pass** | 10.32 | 100% | 15.15 | 6.26 | - | - | - | - |

Check: the rows add up to 10.32 ms, the truth pass is 10.32 ms, tolerance 1.0%: **OK**. Of the sampled time 0.0% has no function name.
The four stall columns come from the zones pass and stand for the matching zones, not for the exact rows; "-": not known (Dolphin has no such counters).

#### Functions

| function | part | ms | share | new 3D picture, ms | in between, ms | samples | hottest source lines |
|---|---|---:|---:|---:|---:|---:|---|
| SPU_MixAudio | Sound | 1.88 | 18.2% | 2.55 | 1.33 | 3201 | SPU_MixAudio (SPU.cpp:794) 39%, s32floor (SPU.h:56) 22% |
| compiled blocks | Game code: ARM9 (JIT) | 1.29 | 12.5% | 1.98 | 0.72 | 2199 |  |
| compiled blocks | Game code: ARM7 (JIT) | 0.84 | 8.2% | 0.82 | 0.86 | 1432 |  |
| std::pair<int, int> armInnerLoop<true, true, true> | Scheduler and events | 0.65 | 6.3% | 0.88 | 0.45 | 1100 | JITCache::getBlock (jit_cache.h:355) 17%, std::pair<int, int> armInnerLoop<true... (perf_run.h:47) 17% |
| Execute | Main loop and controllers | 0.61 | 5.9% | 0.79 | 0.46 | 1038 | unsigned long long const& std::min<un... (stl_algobase.h:237) 14%, void NDS_exec<true> (NDSSystem.cpp:2554) 13% |
| memory and exit thunks | Game code: ARM7 (JIT) | 0.43 | 4.1% | 0.42 | 0.43 | 725 |  |
| gfx3d_execute3D | 3D: geometry engine | 0.39 | 3.8% | 0.85 | 0.00 | 662 | gfx3d_execute3D (gfx3d.cpp:3051) 24%, gfx3d_execute3D (gfx3d.cpp:3062) 22% |
| gxDs3dFastPoly | 3D: drawing on GX (CPU side) | 0.38 | 3.7% | 0.83 | 0.00 | 643 | gxDs3dFastPoly (gx_ds_3d_render.cpp:4729) 11%, gxDs3dFastPoly (gx_ds_3d_render.cpp:1077) 7% |
| floorf, called by SPU_MixAudio | Sound | 0.33 | 3.2% | 0.51 | 0.19 | 568 |  |
| memory and exit thunks | Game code: ARM9 (JIT) | 0.33 | 3.2% | 0.51 | 0.18 | 559 |  |
| SetVertexFull | 3D: geometry engine | 0.23 | 2.2% | 0.50 | 0.00 | 384 | SetVertexFull (gfx3d.cpp:1500) 28%, SetVertexFull (gfx3d.cpp:1401) 26% |
| gfx3d_sendCommandBlockToFIFO | 3D: geometry engine | 0.21 | 2.0% | 0.46 | 0.00 | 354 | void GXF_Hardware::receiveBlock<true,... (gfx3d.cpp:224) 41%, void GXF_Hardware::receiveBlock<true,... (gfx3d.cpp:228) 32% |
| ge_setVertex | 3D: geometry engine | 0.18 | 1.8% | 0.40 | 0.00 | 311 | ge_setVertex (gfx3d.cpp:1281) 76%, ge_setVertex (gfx3d.cpp:1373) 17% |
| gxDs3dLaneDraw | 3D: drawing on GX (CPU side) | 0.18 | 1.8% | 0.40 | 0.00 | 309 | gxDs3dLaneDraw (gx_ds_3d_render.cpp:4914) 44%, gxDs3dLaneDraw (gx_ds_3d_render.cpp:4917) 28% |
| execsqrt | Memory and I/O from game code | 0.14 | 1.3% | 0.21 | 0.07 | 233 | isqrt (MMU.cpp:86) 79%, execsqrt (MMU.cpp:80) 17% |
| arm7_slowWrite | Memory and I/O from game code | 0.11 | 1.0% | 0.10 | 0.11 | 183 | arm7_slowWrite (perf_run.h:47) 36%, arm7_slowWrite (jit_arm7_profile.cpp:65) 24% |
| gxDsBSnapshotBandRegs | 2D: compositor and scanlines | 0.10 | 1.0% | 0.11 | 0.10 | 171 | gxDsBSnapshotBandRegs (gx_ds_engine_impl.inc:1196) 29%, gxDsBSnapshotBandRegs (gx_ds_engine_impl.inc:1183) 23% |
| Sequencer::execDmaTimers | Scheduler and events | 0.09 | 0.9% | 0.13 | 0.06 | 151 | TSequenceItem_Timer<1, 0>::isTriggered (NDSSystem.cpp:1275) 15%, Sequencer::execDmaTimers (NDSSystem.cpp:2026) 11% |
| arm7_slowRead | Memory and I/O from game code | 0.09 | 0.8% | 0.08 | 0.09 | 146 | arm7_slowRead (jit_arm7_profile.cpp:46) 48%, MMU_ARM7_hotRead (MMU.cpp:4553) 24% |
| gfx3d_sendCommandToFIFO | 3D: geometry engine | 0.08 | 0.8% | 0.18 | 0.00 | 143 | void GXF_Hardware::receive<false> (gfx3d.cpp:159) 31%, GFX_FIFOsend (FIFO.cpp:263) 26% |
| gxDs3dTransShapeBuild | 3D: drawing on GX (CPU side) | 0.08 | 0.8% | 0.00 | 0.15 | 141 | gxDs3dTransShapeBuild (gx_ds_3d_render.cpp:1215) 43%, gxDs3dTransShapeBuild (gx_ds_3d_render.cpp:1218) 21% |
| gxDs3dRenderFastDraw | 3D: drawing on GX (CPU side) | 0.07 | 0.7% | 0.16 | 0.00 | 122 | gxDs3dWSetup (gx_ds_3d_render.cpp:3442) 12%, gxDs3dPfData (gx_ds_3d_render.cpp:1174) 12% |
| gxDs3dFrameGate | 3D: drawing on GX (CPU side) | 0.07 | 0.7% | 0.00 | 0.13 | 121 | POLY::isTranslucent (gfx3d.h:174) 16%, gxDs3dFrameGate (gx_ds_3d_render.cpp:2685) 9% |
| gxDs3dBindPoly | 3D: drawing on GX (CPU side) | 0.07 | 0.6% | 0.14 | 0.00 | 112 | gxDs3dBindPoly (gx_ds_3d_render.cpp:98) 36%, gxDs3dTexFind (gx_ds_3d_render.cpp:409) 22% |
| arm9_gxWrite32 | Memory and I/O from game code | 0.06 | 0.6% | 0.14 | 0.00 | 108 | arm9_gxWrite32 (jit_arm9_profile.cpp:145) 49%, NDS_Reschedule (NDSSystem.cpp:1881) 20% |
| gxDs3dClipFast | 3D: drawing on GX (CPU side) | 0.06 | 0.6% | 0.07 | 0.05 | 103 | gxDs3dClipFast (gx_ds_3d_render.cpp:938) 13%, gxDs3dClipStage<0, 1> (gx_ds_3d_render.cpp:945) 7% |
| memcmp, called by Execute | Main loop and controllers | 0.06 | 0.6% | 0.06 | 0.05 | 100 |  |
| gxDs3dTransShapesDisjoint | 3D: drawing on GX (CPU side) | 0.06 | 0.6% | 0.00 | 0.10 | 97 | gxDs3dTransShapesDisjoint (gx_ds_3d_render.cpp:1305) 56%, gxDs3dTransShapesDisjoint (gx_ds_3d_render.cpp:1306) 42% |
| everything below 0.05 ms |  | 1.25 | 12.1% |  |  |  |  |

#### Game functions

The game's own functions by address (found through the BL instructions in its RAM, so a function only called through pointers is counted with the one before it). "helpers" is emulator code called from the function's compiled blocks: I/O registers, GX commands, slow memory.

| function | CPU | code | compiled code, ms | helpers, ms | share | samples |
|---|---|---|---:|---:|---:|---:|
| 03805e90 | ARM7 | ARM | 0.231 | 0.076 | 3.0% | 522 |
| 02028c50 | ARM9 | ARM | 0.070 | 0.131 | 1.9% | 342 |
| 01ffb860 | ARM9 | ARM | 0.049 | 0.086 | 1.3% | 229 |
| 02028c08 | ARM9 | ARM | 0.053 | 0.073 | 1.2% | 214 |
| 03805b80 | ARM7 | ARM | 0.075 | 0.049 | 1.2% | 210 |
| 038059e0 | ARM7 | ARM | 0.123 | 0.000 | 1.2% | 209 |
| 03805ca4 | ARM7 | ARM | 0.036 | 0.053 | 0.9% | 151 |
| 037fc7fc | ARM7 | ARM | 0.079 | 0.000 | 0.8% | 135 |
| 01ff9258 | ARM9 | ARM | 0.021 | 0.057 | 0.8% | 133 |
| 01ffda30 | ARM9 | ARM | 0.065 | 0.000 | 0.6% | 111 |
| 03805784 | ARM7 | ARM | 0.047 | 0.014 | 0.6% | 103 |
| 01ffb644 | ARM9 | ARM | 0.009 | 0.048 | 0.6% | 97 |
| 038036bc | ARM7 | ARM | 0.056 | 0.000 | 0.5% | 96 |
| 038068b8 | ARM7 | ARM | 0.046 | 0.000 | 0.5% | 79 |
| 01ff8e58 | ARM9 | ARM | 0.026 | 0.019 | 0.4% | 78 |
| 03800b98 | ARM7 | ARM | 0.041 | 0.000 | 0.4% | 70 |
| 01ffe0c0 | ARM9 | ARM | 0.041 | 0.000 | 0.4% | 70 |
| 01ffb714 | ARM9 | ARM | 0.041 | 0.000 | 0.4% | 69 |
| 037ff3ac | ARM7 | ARM | 0.039 | 0.000 | 0.4% | 66 |
| 020802cc | ARM9 | ARM | 0.038 | 0.000 | 0.4% | 65 |
| 020c1394 | ARM9 | ARM | 0.019 | 0.014 | 0.3% | 56 |
| 02054b7c | ARM9 | ARM | 0.014 | 0.018 | 0.3% | 54 |
| 01ffe4ec | ARM9 | ARM | 0.031 | 0.000 | 0.3% | 52 |
| 00002dc4 | ARM9 | ARM | 0.031 | 0.000 | 0.3% | 52 |
| 01ffb9cc | ARM9 | ARM | 0.012 | 0.018 | 0.3% | 52 |
| 01ffdf88 | ARM9 | ARM | 0.029 | 0.000 | 0.3% | 50 |
| 0202762c | ARM9 | ARM | 0.029 | 0.000 | 0.3% | 49 |
| 01ffb800 | ARM9 | ARM | 0.008 | 0.021 | 0.3% | 49 |
| 01ffe778 | ARM9 | ARM | 0.028 | 0.000 | 0.3% | 47 |
| 037fecac | ARM7 | ARM | 0.027 | 0.000 | 0.3% | 46 |
| 01ff9b90 | ARM9 | ARM | 0.026 | 0.000 | 0.3% | 45 |
| 037feb50 | ARM7 | ARM | 0.012 | 0.013 | 0.2% | 42 |
| 037fff54 | ARM7 | ARM | 0.023 | 0.000 | 0.2% | 39 |
| 01ffb6e4 | ARM9 | ARM | 0.023 | 0.000 | 0.2% | 39 |
| 02009b18 | ARM9 | ARM | 0.023 | 0.000 | 0.2% | 39 |
| 0200c8cc | ARM9 | ARM | 0.021 | 0.000 | 0.2% | 35 |
| 01ff92a8 | ARM9 | ARM | 0.008 | 0.013 | 0.2% | 35 |
| 01ffb558 | ARM9 | ARM | 0.020 | 0.000 | 0.2% | 34 |
| 03800a7c | ARM7 | ARM | 0.020 | 0.000 | 0.2% | 34 |
| 037fd21c | ARM7 | ARM | 0.011 | 0.008 | 0.2% | 32 |
| 414 more functions |  |  | 1.041 | 0.118 | 11.2% | 1971 |

#### What makes the slow frames slow

The slowest 5% of the sampler pass's frames (60 frames, 15.89 ms and up) against the average frame:

| what | average frame, ms | slow frame, ms | difference |
|---|---:|---:|---:|
| 3D: geometry engine | 1.46 | 3.21 | +1.75 |
| Sound | 2.25 | 3.69 | +1.44 |
| 3D: drawing on GX (CPU side) | 1.26 | 2.07 | +0.81 |
| Game code: ARM9 (JIT) | 1.63 | 2.35 | +0.72 |
| Memory and I/O from game code | 0.71 | 1.07 | +0.36 |
| Scheduler and events | 0.76 | 0.99 | +0.23 |
| Main loop and controllers | 0.69 | 0.86 | +0.17 |
| Game code: ARM7 (JIT) | 1.30 | 1.40 | +0.10 |
| JIT: compile and dispatch | 0.01 | 0.07 | +0.06 |
| 2D: compositor and scanlines | 0.23 | 0.27 | +0.04 |
| Present to the TV | 0.01 | 0.02 | +0.02 |
| Library code, caller unknown | 0.00 | 0.00 | -0.00 |
| Measuring | 0.01 | 0.00 | -0.01 |
| Interpreter and BIOS calls | 0.02 | 0.00 | -0.02 |

Threads: emulation 82.3%, audio 17.7%, present 0.1%.

### 4. Waiting (truth pass)

| the emulation thread waits for | ms per frame | p95 | worst | frames with more than 0.05 ms |
|---|---:|---:|---:|---:|
| GPU fence | 0.000 | 0.00 | 0.00 | 0 |
| GPU draw-done | 0.000 | 0.00 | 0.00 | 0 |
| GX lock (present thread) | 0.000 | 0.00 | 0.00 | 0 |
| SD read | 0.000 | 0.00 | 0.00 | 0 |
| audio | 0.000 | 0.00 | 0.00 | 0 |

### 5. CPU events per frame (truth and why passes)

Not available: Dolphin counts only cycles.

### 6. Cross-check: zones

Zone switches cost time themselves (this pass: +21.7%), mostly in the zones with many entries. Milliseconds as measured.

| zone | ms | entries | cycles / instr. | instr. fetch stall | load stall | mispredicts / 1000 |
|---|---:|---:|---:|---:|---:|---:|
| j9_exec | 2.53 | 3083 | - | - | - | - |
| j7_exec | 2.33 | 4217 | - | - | - | - |
| sched | 1.90 | 3310 | - | - | - | - |
| gpu_ge | 1.38 | 354 | - | - | - | - |
| g3rec | 1.13 | 0 | - | - | - | - |
| j7_mem | 0.54 | 3034 | - | - | - | - |
| spu | 0.52 | 263 | - | - | - | - |
| gpu_2d | 0.51 | 194 | - | - | - | - |
| j9m_io | 0.41 | 513 | - | - | - | - |
| g3prep | 0.37 | 1 | - | - | - | - |
| j9m_gxfifo | 0.33 | 997 | - | - | - | - |
| dma | 0.31 | 95 | - | - | - | - |
| j9m_palobj | 0.13 | 350 | - | - | - | - |
| a_3drb | 0.05 | 1 | - | - | - | - |
| a_gx | 0.04 | 7 | - | - | - | - |
| b_gx | 0.03 | 4 | - | - | - | - |
| sum | 12.56 |  |  |  |  |  |

### 7. The GPU

Time stamps of the running game, nothing drained: a batch starts when the CPU writes its first command (or the batch before it ends) and ends at the GPU's draw-sync interrupt. While the CPU is still writing a batch the GPU may be waiting for commands, so "active" is an upper limit of its work.

| batch | per frame | GPU active, ms per frame | CPU writing it, ms per frame | GPU finishes after the CPU, ms |
|---|---:|---:|---:|---:|
| setup3d | 0.46 | 0.00 | 0.00 | 0.00 |
| 3d | 0.46 | 1.26 | 1.11 | 0.33 |
| copy3d | 0.46 | 0.01 | 0.05 | 0.24 |
| 2d_a | 1.00 | 0.02 | 0.02 | 0.10 |
| 2d_b | 1.00 | 0.01 | 0.01 | 0.09 |
| present | 0.62 | 0.00 | 0.00 | 0.02 |
| **all** | 3.99 | 1.30 | 1.20 |  |

The GPU is active at most 13% of the frame.

The GPU drained after every batch (frame times of this pass mean nothing):

| batch | CPU writing, ms per frame | until the GPU is done, ms per frame |
|---|---:|---:|
| setup3d | 0.00 | 0.00 |
| 3d | 1.13 | 1.31 |
| copy3d | 0.05 | 0.05 |
| 2d_a | 0.01 | 0.02 |
| 2d_b | 0.01 | 0.01 |
| present | 0.00 | 0.01 |

All GPU counters read 0 (Dolphin does not have them).

## All entries

Options: relaxed timing / 3D at 30 fps / old GX draws / memory options. The last column compares with the first plain entry of the same scene, frame by frame.

| entry | pass | options | frames | mean ms | p50 | p95 | fps | cycles / instr. | against the reference, ms |
|---|---|---|---:|---:|---:|---:|---:|---:|---|
| st | truth | 0/0/0/0 | 300 | 10.45 | 7.35 | 16.02 | 95.7 | - | reference |
| st_old | truth | 0/0/1/0 | 300 | 10.40 | 7.35 | 15.94 | 96.1 | - | -0.05 (same frames) |
| wipe_new | truth | 0/0/0/0 | 400 | 11.94 | 8.34 | 24.67 | 83.8 | - | reference |
| wipe_a | truth | 0/0/4/0 | 400 | 11.90 | 8.33 | 24.61 | 84.0 | - | -0.04 (same frames) |
| wipe_b | truth | 0/0/6/0 | 400 | 11.90 | 8.38 | 24.60 | 84.0 | - | -0.04 (same frames) |
| mkds_truth | truth | 0/0/0/0 | 1200 | 15.77 | 15.33 | 22.15 | 63.4 | - | reference |
| mkds_sample | sample | 0/0/0/0 | 1200 | 15.82 | 15.36 | 22.20 | 63.2 | - | +0.04 (same frames) |
| mkds_why1 | why1 | 0/0/0/0 | 1200 | 16.29 | 15.74 | 22.80 | 61.4 | - | +0.52 (same frames) |
| mkds_why2 | why2 | 0/0/0/0 | 1200 | 16.28 | 15.74 | 22.79 | 61.4 | - | +0.51 (same frames) |
| mkds_why3 | why3 | 0/0/0/0 | 1200 | 16.29 | 15.74 | 22.79 | 61.4 | - | +0.51 (same frames) |
| mkds_zones | zones | 0/0/0/0 | 1200 | 17.98 | 17.19 | 24.67 | 55.6 | - | +2.21 (same frames) |
| mkds_gpu | gpu | 0/0/0/0 | 1200 | 15.80 | 15.35 | 22.21 | 63.3 | - | +0.03 (same frames) |
| mkds_truth2 | truth | 0/0/0/0 | 1200 | 15.77 | 15.34 | 22.16 | 63.4 | - | -0.00 (same frames) |
| st_truth | truth | 0/0/0/0 | 1200 | 10.32 | 7.27 | 15.83 | 96.9 | - | -0.00 (same frames) |
| st_sample | sample | 0/0/0/0 | 1200 | 10.35 | 7.29 | 15.89 | 96.6 | - | +0.03 (same frames) |
| st_why1 | why1 | 0/0/0/0 | 1200 | 10.70 | 7.49 | 16.33 | 93.4 | - | +0.39 (same frames) |
| st_why2 | why2 | 0/0/0/0 | 1200 | 10.70 | 7.49 | 16.33 | 93.4 | - | +0.39 (same frames) |
| st_why3 | why3 | 0/0/0/0 | 1200 | 10.70 | 7.49 | 16.33 | 93.4 | - | +0.39 (same frames) |
| st_zones | zones | 0/0/0/0 | 1200 | 12.56 | 8.95 | 19.44 | 79.6 | - | +2.29 (same frames) |
| st_gpu | gpu | 0/0/0/0 | 1200 | 10.34 | 7.29 | 15.87 | 96.7 | - | +0.03 (same frames) |
| st_truth2 | truth | 0/0/0/0 | 1200 | 10.32 | 7.27 | 15.84 | 96.9 | - | +0.00 (same frames) |
| mkds_gpum | gpum | 0/0/0/0 | 1200 | 16.33 | 15.73 | 22.96 | 61.2 | - | +0.55 (same frames) |
| st_gpum | gpum | 0/0/0/0 | 1200 | 10.52 | 7.29 | 16.19 | 95.0 | - | +0.21 (same frames) |
| mk0 | truth | 0/0/0/0 | 200 | 20.08 | 20.08 | 21.96 | 49.8 | - | +0.00 (same frames) |
| mk14 | truth | 0/0/0/14 | 200 | 20.04 | 20.02 | 21.93 | 49.9 | - | -0.04 (same frames) |
| st0 | truth | 0/0/0/0 | 200 | 10.43 | 7.33 | 16.01 | 95.9 | - | -0.01 (same frames) |
| sm0 | truth | 0/0/0/0 | 200 | 9.82 | 13.93 | 15.88 | 101.8 | - | reference |
| mk1 | truth | 0/0/0/1 | 200 | 20.07 | 20.07 | 21.96 | 49.8 | - | -0.01 (same frames) |
| mk15 | truth | 0/0/0/15 | 200 | 20.06 | 20.07 | 21.93 | 49.9 | - | -0.03 (same frames) |
| st15 | truth | 0/0/0/15 | 200 | 10.43 | 7.35 | 16.00 | 95.9 | - | -0.01 (same frames) |
| sm15 | truth | 0/0/0/15 | 200 | 9.83 | 13.93 | 15.91 | 101.7 | - | +0.01 (same frames) |

Milliseconds per frame, by 100 frames from frame 100 on (truth passes):

| entry | 100 | 200 | 300 | 400 | 500 | 600 | 700 | 800 | 900 | 1000 | 1100 | 1200 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| st | 11.6 | 10.5 | 10.4 | 10.5 |  |  |  |  |  |  |  |  |
| st_old | 11.6 | 10.5 | 10.3 | 10.4 |  |  |  |  |  |  |  |  |
| wipe_new | 8.9 | 7.6 | 6.9 | 16.2 | 17.0 |  |  |  |  |  |  |  |
| wipe_a | 8.9 | 7.6 | 6.9 | 16.2 | 16.8 |  |  |  |  |  |  |  |
| wipe_b | 8.9 | 7.6 | 6.9 | 16.2 | 16.8 |  |  |  |  |  |  |  |
| mkds_truth | 16.5 | 20.8 | 19.3 | 19.9 | 21.9 | 19.0 | 16.7 | 13.5 | 12.1 | 11.6 | 11.6 | 11.4 |
| mkds_truth2 | 16.5 | 20.8 | 19.3 | 19.9 | 21.9 | 19.0 | 16.7 | 13.5 | 12.1 | 11.6 | 11.6 | 11.4 |
| st_truth | 11.6 | 10.5 | 10.4 | 10.5 | 10.4 | 10.3 | 10.2 | 9.9 | 10.5 | 10.3 | 10.1 | 10.2 |
| st_truth2 | 11.6 | 10.5 | 10.4 | 10.5 | 10.4 | 10.3 | 10.2 | 9.9 | 10.5 | 10.4 | 10.1 | 10.2 |
| mk0 | 16.5 | 20.8 | 19.3 |  |  |  |  |  |  |  |  |  |
| mk14 | 16.4 | 20.8 | 19.3 |  |  |  |  |  |  |  |  |  |
| st0 | 11.6 | 10.5 | 10.4 |  |  |  |  |  |  |  |  |  |
| sm0 | 10.3 | 9.7 | 9.9 |  |  |  |  |  |  |  |  |  |
| mk1 | 16.5 | 20.8 | 19.3 |  |  |  |  |  |  |  |  |  |
| mk15 | 16.5 | 20.8 | 19.3 |  |  |  |  |  |  |  |  |  |
| st15 | 11.6 | 10.5 | 10.4 |  |  |  |  |  |  |  |  |  |
| sm15 | 10.3 | 9.7 | 9.9 |  |  |  |  |  |  |  |  |  |

