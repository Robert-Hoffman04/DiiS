/****************************************************************************
 * DiiS - perf_zones.h
 *
 * A tiny wall-clock "where does the frame go" accountant, built for
 * optimization work on the trace JIT. It splits each emulated frame's CPU
 * time between a fixed set of zones (interpreter / JIT execute / JIT build /
 * geometry engine / 3D render / the GX 3D and 2D passes piece by piece / SPU /
 * GX present / sequencer / other) and -DDIIS_BENCH's frame loop dumps the
 * running totals to sd:/perf/<rom>_perfzones.log. tools/benchmark/pztable.py prints them.
 *
 * Model: a single "current zone" plus one save slot per call site. pzSet(z)
 * only reads the Wii timebase when the zone actually *changes*, so a run of a
 * million consecutive same-zone dispatches costs one branch each, not a
 * timebase read each. Nesting is handled by the caller saving pzGet() before
 * pzSet() and restoring it after (see PzScope, and jitCompileTrace()).
 *
 * Entirely compiled out unless -DDIIS_PERFZONES is defined (the benchmark's
 * `profile` mode sets it; see tools/benchmark/). Zero cost, zero symbols
 * otherwise. -DDIIS_PERFZONES_PMC (on top) also banks the CPU's hardware
 * performance counters per zone (cycles / instructions / cache misses).
 ***************************************************************************/
#ifndef DIIS_PERF_ZONES_H
#define DIIS_PERF_ZONES_H

#include "types.h"

enum PerfZone {
	PZ_OTHER = 0,     // sequencer, DMA, MMU housekeeping, IRQ dispatch, glue
	PZ_ARM9_INTERP,   // armcpu_exec<ARMCPU_ARM9>()  (interpreter fallback)
	PZ_ARM9_JIT,      // unused since open-items 2a: the JIT dispatcher books to sched (see PZ_SCHED)
	PZ_ARM9_BUILD,    // jitCompileTrace() for the ARM9 cache
	PZ_ARM7_INTERP,   // armcpu_exec<ARMCPU_ARM7>()
	PZ_ARM7_JIT,      // unused since 2a, as PZ_ARM9_JIT
	PZ_ARM7_BUILD,    // jitCompileTrace() for the ARM7 cache
	PZ_GPU_GE,        // gfx3d_execute3D() - geometry-engine command FIFO
	PZ_GPU_RENDER,    // gpu3D->NDS_3D_Render() - software rasterizer (the GX readback that resolves a deferred raster is a_3drb)
	PZ_GPU_2D,        // hblank 2D residual: DS Stage-0 scanline hooks (CPU lines are a_cpu/b_cpu); GBA PPU
	PZ_SPU,           // SPU_Emulate_core()
	PZ_DRAW,          // Draw() residual - VI present / vidmutex (convert+present split out below)
	PZ_DMA,           // DmaController::exec() - all 8 channels (was folded into 'other')
	PZ_DRAW_CONVERT,  // Draw() 4x4-swizzle RGB15_REVERSE of both screens + DCFlushRange
	PZ_DRAW_PRESENT,  // draw_thread() GX present - quad draw calls / TEV / scissor
	// Task profile / Task pzones: finer split of gpu_2d / the GX passes (every
	// significant GX-rewrite cost is its own zone; see tools/benchmark/pztable.py).
	PZ_2DA_CPU,       // GPU_RenderLine(Main) at hblank + Engine A lazy-flush replays
	PZ_2DB_CPU,       // GPU_RenderLine(Sub)  at hblank + Engine B lazy-flush replays
	PZ_2DA_GX,        // gxDsEngineARenderFrame() residual: plan, gates, band draw submission
	PZ_2DB_GX,        // gxDsEngineBRenderFrame() residual
	PZ_2DA_BAKE_BG,   // Engine A BG plane bakes + TLUT-only rebuilds
	PZ_2DA_BAKE_OBJ,  // Engine A OBJ bakes + TLUT-only rebuilds
	PZ_2DB_BAKE_BG,
	PZ_2DB_BAKE_OBJ,
	PZ_2D_BAKE_BD,    // backdrop bakes (both engines)
	PZ_2D_READBACK,   // GPU_screen readback of a GX copy: lazy present resolve + eager MASTER_BRIGHT fallback
	PZ_GX_WAIT,       // GX_DrawDone() in the compositor (GPU drain, Dolphin-timed)
	PZ_GX_FENCE,      // Task gpu-overlap: residual deferred-fence wait (gx_fence.h) before the CPU reuses a GPU-read buffer
	PZ_VIDLOCK,       // LWP_MutexLock(vidmutex) wait in the compositor
	PZ_GX3D_REC,      // gxDs3dRenderFast() recording (or unrecorded) pass
	PZ_GX3D_REPLAY,   // gxDs3dRenderFast() display-list replay
	PZ_GX3D_ACC,      // gxDs3dRenderAccurate()
	PZ_GX3D_PREP,     // gxDs3dGeomFramePrepare() at VBlank end (gate + plan), textures split out
	PZ_GX3D_TEX,      // gxDs3dPrepareTextures() texture conversion / upload
	PZ_GX3D_GATE,     // gxDs3dGeomFrameSupported() line-191 gate
	PZ_2DA_3DSCAN,    // gxDsA3dScan(): CPU 3D layer scan (line holes / alpha)
	PZ_2DA_3DTEX,     // gxDsA3dEnsureTex(): the CPU 3D layer's texture bake
	PZ_EFB_COPY,      // compositor EFB->texture copy + present-state restore
	PZ_MBRIGHT,       // gxDsPresentMasterBright() GPU MASTER_BRIGHT pass
	PZ_2DA_3DGEOMTEX, // gxDsA3dRenderGeomTex(): GX 3D pass drawn to a texture (a3 bake)
	PZ_2DA_3DRB,      // gxDsEngineA3dReadback(): GX 3D pass drawn off-screen for the 3D layer (alpha frames: GPU texture copies; else readback + decode); its recording is g3rec
	PZ_SCHED,         // NDS_exec() loop: IRQ dispatch, findNext(), hstart/hblank glue, armInnerLoop() residual,
	                  // and (2a) the JIT dispatchers around the trampoline: block lookup, quota, pipeline
	                  // re-prime -- unzoned so a dispatch costs 2 zone switches (j*_exec in/out), not 4
	PZ_HOST,          // frame-loop glue outside NDS_exec()/Draw(): input, harness, bench tick
	// JIT split: *_exec is time inside ExecuteJITTrace() (compiled code +
	// trampoline); the slow-memory C calls and in-block interpreter fallbacks
	// made from compiled code are split out of it.
	PZ_JIT9_EXEC,     // ARM9 compiled code + trampoline
	PZ_JIT9_M_IO,     // ARM9 slowRead/slowWrite: I/O (0x04, not GX FIFO ports)
	PZ_JIT9_M_GXFIFO, // ARM9 slowRead/slowWrite: GX command ports 0x04000400-0x040005FF
	PZ_JIT9_M_VRAM,   // ARM9 slowRead/slowWrite: VRAM (0x06)
	PZ_JIT9_M_PALOBJ, // ARM9 slowRead/slowWrite: palette / OAM (0x05, 0x07)
	PZ_JIT9_M_WRAM,   // ARM9 slowRead/slowWrite: shared WRAM (0x03)
	PZ_JIT9_M_OTHER,  // ARM9 slowRead/slowWrite: anything else (ITCM stores, main RAM straddles, BIOS, slot-2)
	PZ_JIT9_FB,       // ARM9 in-block interpreter fallback (jitInterpFallback)
	PZ_JIT7_EXEC,     // ARM7 compiled code + trampoline
	PZ_JIT7_MEM,      // ARM7 slowRead/slowWrite (all regions)
	PZ_JIT7_FB,       // ARM7 in-block interpreter fallback
	PZ_COUNT
};

#ifdef DIIS_PERFZONES

// running totals since the last pzHarvest(), in Wii-timebase ticks
extern u64 g_pzAcc[PZ_COUNT];
// count of transitions *into* each zone since the last pzHarvest()
extern u64 g_pzHits[PZ_COUNT];

#ifdef DIIS_PERFRUN
// Zones that a measuring pass turns on (perf_run.h): off, a zone switch is one nop.
#include "perf_run.h"
extern PerfZone g_pzCur;
extern u8 g_pzMap[PZ_COUNT];             // the zone each one books to, 0xFF: the zone around it
void pzSetNow(PerfZone z) __attribute__((noinline, cold));
static inline PerfZone pzGet(void)       { return g_pzCur; }
static inline void     pzSet(PerfZone z) { if (__builtin_expect(prKey<PRK_ZONES>(), 0) && g_pzMap[z] != 0xFF) pzSetNow(z); }
// Only the n zones of `only` (NULL: all) switch from now on; time in the others stays with the zone
// around them. pzRunHarvest(): { ticks, hits, pmc1..4 } per zone since the last call.
void pzRunStart(const u8 *only, u32 n);
void pzRunHarvest(u32 (*out)[6]);
#else
PerfZone pzGet(void);
void     pzSet(PerfZone z);           // bank elapsed to the old zone iff z changed
#endif

// snapshot the totals into caller storage and zero them; also banks the
// in-flight interval so the snapshot is complete up to the call.
void pzHarvest(u64 out_ticks[PZ_COUNT], u64 out_hits[PZ_COUNT]);

const char* pzName(int z);

#ifdef DIIS_PERFZONES_PMC
// Task hw-measure: Broadway performance-monitor counts per zone, banked at the same
// zone switches as the timebase (see perf_zones.cpp for the event sets). PMC1..PMC4
// deltas since the last block row; the event set rotates every block.
extern u64 g_pzPmc[PZ_COUNT][4];
#endif

// -DDIIS_BENCH frame loop calls this once per emulated frame; every 60th
// call it appends a CSV row (ticks, converted to us) to sd:/perf/<rom>_perfzones.log.
#ifdef DIIS_PERFRUN
static inline void pzFrameTick(void) {}
#else
void pzFrameTick(void);
#endif

// RAII zone switch that restores the previous zone on scope exit. Used at
// call sites that are entered from more than one parent zone (the GPU/SPU/
// Draw hooks, which run from the sequencer with an ARM zone still current).
struct PzScope {
	PerfZone prev;
#ifdef DIIS_PERFRUN
	explicit PzScope(PerfZone z) : prev(PZ_COUNT)
	{
		if (__builtin_expect(prKey<PRK_ZONES>(), 0) && g_pzMap[z] != 0xFF) { prev = g_pzCur; pzSetNow(z); }
	}
	~PzScope() { if (__builtin_expect(prKey<PRK_ZONES>(), 0) && prev != PZ_COUNT) pzSetNow(prev); }
#else
	explicit PzScope(PerfZone z) : prev(pzGet()) { pzSet(z); }
	~PzScope() { pzSet(prev); }
#endif
};
#define PZ_CONCAT_(a, b) a##b
#define PZ_CONCAT(a, b)  PZ_CONCAT_(a, b)
#define PZ_SCOPE(z)      PzScope PZ_CONCAT(pz_scope_, __LINE__)(z)

// Task profile: which kind of 3D frame this emulated frame was (bits, OR'd by the 3D code);
// pzFrameTick() buckets each frame's zone time by it. 1 GxFast record, 2 GxFast replay,
// 4 CPU raster ran, 8 GxAccurate pass.
extern u32 g_pzFrameCls;
#define PZ_SUB_SCOPE(z)  PZ_SCOPE(z)
#define PZ_SUB_CLS(b)    (g_pzFrameCls |= (b))

#else  // !DIIS_PERFZONES

static inline PerfZone pzGet(void)        { return PZ_OTHER; }
static inline void     pzSet(PerfZone)    {}
static inline void     pzFrameTick(void)  {}
#define PZ_SCOPE(z)     ((void)0)

#endif // DIIS_PERFZONES

#ifndef PZ_SUB_SCOPE
#define PZ_SUB_SCOPE(z)  ((void)0)
#define PZ_SUB_CLS(b)    ((void)0)
#endif

#endif // DIIS_PERF_ZONES_H
