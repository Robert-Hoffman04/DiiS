/****************************************************************************
 * DiiS - perf_run.h
 *
 * The measuring passes of an autotest playlist (docs/ARCHITECTURE.md "Measuring
 * passes"): one dol runs the same scene once per pass, and the pass is the
 * playlist line's 9th field. tools/perf-breakdown/ turns the logs into one report.
 *
 *   (empty) / truth  per frame only: time base, 4 PMC counts, guest instructions,
 *                    waits, audio. As fast as a release build.
 *   sample           truth + a statistical PC sampler on libogc's own timer list
 *   why1 .. why6     truth with another PMC event group, plus the same counts at the
 *                    borders of a few big zones
 *   zones            every perf_zones zone, time and stall counts
 *   gpu              when the CPU issued each GPU batch and when the GPU finished it
 *   gpum             GX performance counters per GPU batch; the GPU is drained at every
 *                    batch end, so its frame times mean nothing
 *   parts            the same counters per part of the 3D pass (gx_ds_3d_render.cpp, GXDS3D_PASS),
 *                    drained at every border of a part; the pass is drawn without its display list
 *
 * Everything goes to RAM and is written after the entry. What the hooks cost while
 * their pass is not running: the ones in per-dispatch code are static keys (one nop,
 * patched into a branch when the pass starts), the rest sit on rare paths. Compiled
 * out unless -DDIIS_PERFRUN.
 ***************************************************************************/
#ifndef DIIS_PERF_RUN_H
#define DIIS_PERF_RUN_H

#include "types.h"

// Why the emulation thread is waiting.
enum PrWait { PRW_NONE = 0, PRW_FENCE, PRW_DRAWDONE, PRW_VIDLOCK, PRW_SD, PRW_AUDIO, PRW_N };
// What a GPU batch is (the GX commands between two marks).
enum PrGpu { PRG_OTHER = 0, PRG_SETUP3D, PRG_3D, PRG_COPY3D, PRG_FADE3D, PRG_2DA, PRG_2DB, PRG_PRESENT, PRG_N };

#ifdef DIIS_PERFRUN
#if !defined(DIIS_PERFZONES) || !defined(DIIS_PERFZONES_PMC)
#error "DIIS_PERFRUN needs DIIS_PERFZONES and DIIS_PERFZONES_PMC"
#endif

enum PrMode { PR_TRUTH, PR_SAMPLE, PR_WHY, PR_ZONES, PR_GPU, PR_GPUM, PR_PARTS };

// ---- static keys -----------------------------------------------------------
// One nop per site; prKeySet() patches every site of a key into a branch to its
// slow path. Sites register themselves in the section pr_keys.
enum { PRK_ZONES = 0, PRK_INSN = 1 };
struct PrKeySite { u32 *insn; u32 target; u32 key; };
template<int KEY> static inline __attribute__((always_inline)) bool prKey()
{
	asm goto("1:\tnop\n\t"
	         ".pushsection pr_keys,\"a\"\n\t"
	         ".balign 4\n\t"
	         ".long 1b, %l[on], %c0\n\t"
	         ".popsection" : : "i"(KEY) : : on);
	return false;
on:
	return true;
}

// ---- main loop -------------------------------------------------------------
void prInit();                                        // once, on the emulation thread
bool prParseMode(const char *s, int *mode, int *arg); // the 9th field; false: unknown (runs as truth)
void prEntryBegin(const char *tag, const char *dir, const char *modeName, int mode, int arg, u32 frames);
void prFrameTick();                                   // after each frame's Draw()
void prPause();                                       // between two frames: the time since the last one does not count
void prEntryEnd();                                    // writes the logs
const char *prEntrySummary();                         // one line for status.log
u32  prFramesDone();                                  // frames since boot (hang watchdog)
void prWhere(char *buf, u32 n);                       // where the emulation thread is

// ---- hooks -----------------------------------------------------------------
extern u32 g_prInsn[2];             // guest instructions run by JIT code since the last frame, ARM9 / ARM7
extern u32 g_prSwaps;               // SWAP_BUFFERS flushes since the last frame
extern u32 g_prAudReq, g_prAudGot;  // samples played / of them neither silence nor played twice
#define PR_INSN(core, n) do { if (__builtin_expect(prKey<PRK_INSN>(), 0)) g_prInsn[core] += (n); } while (0)

struct PrWaitScope {
	const u32 prev, t0;
	explicit PrWaitScope(u32 why);
	~PrWaitScope();
};
#define PR_WAIT(why) PrWaitScope pr_wait_scope_(why)

void prThreadIs(const char *name);  // names the calling thread in the samples

void prJitBlock(const void *host, u32 pc, u32 lenThumb, int core);   // a block was installed
void prJitFlush(int core);
void prJitRestored(int core);        // .. that came from the store (jit_store.cpp), not from the compiler
void prJitPiece();                   // the ARM9's arena gave up a piece

extern u32 g_prGpuOn;
void prGpuBatchEnd(u16 token);      // from gxFenceIssue(): everything since the last mark
void prGpuDone(u16 token);          // draw-sync interrupt
void prGpuMark(u32 what);           // names and closes the batch that ends here (issues a fence)
void prGpuBegin();                  // the GX commands start here
extern u32 g_prPartsOn;
u32  prPart(u32 part);              // the 3D pass goes on with this part (kPrPartEnd: it is over); the one before
void prPartCopy(u32 px);            // an EFB copy of the pass, in EFB pixels
enum { kPrPartQuad = 32, kPrPartEnd = 0xFF };   // kPrPartQuad: the full-screen quads of the part so far
extern u32 g_prGpuTag;
#define PR_GPU_TAG(what)  (g_prGpuTag = (what))
#define PR_GPU_MARK(what) do { if (__builtin_expect(g_prGpuOn, 0)) prGpuMark(what); } while (0)
#define PR_GPU_BEGIN()    do { if (__builtin_expect(g_prGpuOn, 0)) prGpuBegin(); } while (0)

#else // !DIIS_PERFRUN

#define PR_INSN(core, n)            ((void)0)
#define PR_WAIT(why)                ((void)0)
#define PR_GPU_TAG(what)            ((void)0)
#define PR_GPU_MARK(what)           ((void)0)
#define PR_GPU_BEGIN()              ((void)0)
static inline void prThreadIs(const char *) {}

#endif

#endif // DIIS_PERF_RUN_H
