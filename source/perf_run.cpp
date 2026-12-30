/****************************************************************************
 * DiiS - perf_run.cpp   (see perf_run.h)
 *
 * Files written per entry (big-endian u32 words, read by tools/perf-breakdown/):
 *   entry.txt    key=value lines
 *   frames.bin   PrFrame per frame
 *   zones.bin    per frame: PZ_COUNT x { ticks, hits, pmc1..4 }          (why*, zones)
 *   samples.bin  8 words per sample, see prSample()                      (sample)
 *   jitmap.bin   { host, guest pc, length | core << 30 | thumb << 31, samples taken so far } (sample)
 *   ram.bin      DS main RAM, ITCM and ARM7 WRAM after the entry         (sample)
 *   gpu.bin      PrGpuRec per batch                                      (gpu, gpum)
 *   parts.bin    PrPartRec per part of each 3D pass                      (parts)
 ***************************************************************************/
#include "perf_run.h"

#ifdef DIIS_PERFRUN

#include <gccore.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/machine/processor.h>
#include <tuxedo/thread.h>
#include <tuxedo/tick.h>

#include "mem_opt.h"
#include "perf_zones.h"
#include "armcpu.h"
#include "MMU.h"
#include "gx/gx_fence.h"
#ifdef DIIS_JIT
#include "jit/jit.h"
#include "jit/jit_cache.h"
extern u64 g_jitSmcKills;   // jit_cache.cpp
#endif

#ifndef DIIS_PERFRUN_MEM
#define DIIS_PERFRUN_MEM (5 * 1024 * 1024)
#endif
// The sampler's period in time base ticks (60.75 MHz): a prime, 1412.7 Hz, 23.6 samples per DS frame.
#ifndef DIIS_PERFRUN_PERIOD
#define DIIS_PERFRUN_PERIOD 43003
#endif

struct PrFrame {
	u32 ticks;          // from the end of the frame before
	u32 pmc[4];
	u32 insn[2];        // ARM9, ARM7 (JIT code only), 0 in the truth pass
	u32 flags;          // SWAP_BUFFERS flushes | 3D pass class (PZ_SUB_CLS) << 8 | written out (gap) << 31
	u32 wait[PRW_N - 1];
	u32 audReq, audGot; // samples
	u32 state;          // digest of both guest register files: the same frame in every pass
	u32 sdReads, sdMax; // card reads the game waited for, the longest one in ticks (wait[PRW_SD - 1]: all of them)
	u32 jitNew;         // blocks installed, ARM9 | ARM7 << 16
	u32 jitStored;      // .. of them out of the store, not compiled
	u32 jitGone;        // arena pieces given up | whole ARM9 flushes << 8 | ARM7 flushes << 16
	u32 jitKills;       // blocks the game wrote over
};

// Event groups (750CL manual, tables 11-5..11-8: PMC1..PMC4 select encodings).
struct PrEvents { u8 sel[4]; const char *name; };
static const PrEvents k_ev[] = {
	{ {  2, 15, 15,  1 }, "instr,imiss_cyc,ldmiss_cyc,cycles" },              // truth, sample, gpu
	{ {  2,  5,  5,  8 }, "instr,l1i_miss,l1d_miss,mispredict" },             // why1
	{ {  7,  7,  7,  5 }, "l2_hit,l2i_miss,l2d_miss,l2_castout" },            // why2
	{ { 12, 11, 11, 13 }, "disp_stall_cyc,loadstore,fpu,integer" },           // why3
	{ {  4, 13, 17, 14 }, "dispatched,l1_castout,bpu_dep_cyc,bpu_2spec_cyc" },// why4
	{ {  2,  6,  6,  6 }, "instr,itlb_miss,dtlb_miss,dtlb_cyc" },             // why5
	{ {  8, 14, 13, 11 }, "ifetch_ea,system,cacheop_l2hit,sync" },            // why6
	{ {  2, 15, 15,  8 }, "instr,imiss_cyc,ldmiss_cyc,mispredict" },          // zones
};
static const int kWhyN = 6, kEvZones = 7;

u32 g_prInsn[2];
u32 g_prSwaps;
u32 g_prAudReq, g_prAudGot;
u32 g_prGpuOn;
u32 g_prGpuTag;

static KThread *s_main;
static volatile u32 s_wait;             // PRW_* the emulation thread is in
static u32 s_waitTicks[PRW_N];
static volatile u32 s_framesTotal;
static u32 s_sdReads, s_sdMax, s_jitNew, s_jitStored, s_jitGone, s_jitKills;   // PrFrame's

static u8 *s_mem;                       // one block for everything below, allocated once
static bool s_run;                      // an entry is being recorded
static int s_mode, s_arg;
static char s_dir[256], s_tag[64], s_modeName[16], s_summary[256];
static PrFrame *s_frames;
static u32 s_frameN, s_frameCap;
static u32 s_lastTick;
static u32 s_pmcLast[4];
static u32 (*s_zones)[PZ_COUNT][6];
static u32 s_writeErr;
static u32 s_gaps;

// ---- PMC ---------------------------------------------------------------------

static inline void pmcReadAll(u32 *v)
{
	asm volatile("mfspr %0, 953\n\tmfspr %1, 954\n\tmfspr %2, 957\n\tmfspr %3, 958"
	             : "=&r"(v[0]), "=&r"(v[1]), "=&r"(v[2]), "=&r"(v[3]));
}

// Count in every mode, no overflow interrupt.
static void pmcProgram(const u8 *s)
{
	const u32 mmcr0 = ((u32)s[0] << 6) | s[1];
	const u32 mmcr1 = ((u32)s[2] << 27) | ((u32)s[3] << 22);
	asm volatile("mtspr 952, %0" :: "r"(0));
	asm volatile("mtspr 956, %0" :: "r"(mmcr1));
	asm volatile("mtspr 953, %0\n\tmtspr 954, %0\n\tmtspr 957, %0\n\tmtspr 958, %0" :: "r"(0));
	asm volatile("mtspr 952, %0" :: "r"(mmcr0));
}

// ---- static keys -------------------------------------------------------------

extern "C" const PrKeySite __start_pr_keys[], __stop_pr_keys[];

static u32 prKeySet(u32 key, bool on)
{
	u32 n = 0;
	for (const PrKeySite *k = __start_pr_keys; k < __stop_pr_keys; k++) {
		if (k->key != key) continue;
		*k->insn = on ? 0x48000000u | ((k->target - (u32)k->insn) & 0x03FFFFFCu) : 0x60000000u;
		DCStoreRange(k->insn, 4);
		ICInvalidateRange(k->insn, 4);
		n++;
	}
	return n;
}

// ---- files -------------------------------------------------------------------

// What the card must hold when the entry is over (s_out), see prCheckFiles().
static const char *const k_files[] = { "entry.txt", "frames.bin", "zones.bin", "samples.bin", "jitmap.bin", "ram.bin", "gpu.bin", "gpum.bin", "parts.bin" };
static const u32 kFiles = sizeof(k_files) / sizeof(k_files[0]);
static u32 s_out[kFiles];

static u32 *outSize(const char *name)
{
	u32 i = 0;
	while (i < kFiles - 1 && strcmp(k_files[i], name)) i++;
	return &s_out[i];
}

static bool prWrite(const char *name, const void *p, u32 bytes, bool append)
{
	u32 &out = *outSize(name);
	out = append ? out + bytes : bytes;
	char path[320];
	snprintf(path, sizeof(path), "%s%s", s_dir, name);
	FILE *f = fopen(path, append ? "ab" : "wb");
	if (!f) { s_writeErr++; return false; }
	setvbuf(f, NULL, _IONBF, 0);
	const bool ok = fwrite(p, 1, bytes, f) == bytes;
	if (fclose(f) != 0 || !ok) { s_writeErr++; return false; }
	return true;
}

// libfat ignores read and write errors in its directory code: a file whose entry was lost that way
// closes without an error (probably run15's lost mk1/frames.bin). So look each one up; the first one missing or
// short, NULL if none.
static const char *prCheckFiles()
{
	for (u32 i = 0; i < kFiles; i++) {
		if (!s_out[i]) continue;
		char path[320];
		struct stat st;
		snprintf(path, sizeof(path), "%s%s", s_dir, k_files[i]);
		if (stat(path, &st) != 0 || (u32)st.st_size != s_out[i]) return k_files[i];
	}
	return NULL;
}

// ---- waits, threads ------------------------------------------------------------

PrWaitScope::PrWaitScope(u32 why) : prev(s_wait), t0((u32)gettime()) { s_wait = why; }
PrWaitScope::~PrWaitScope()
{
	if (prev == PRW_NONE) {
		const u32 dt = (u32)gettime() - t0;
		s_waitTicks[s_wait] += dt;
		if (s_wait == PRW_SD) { s_sdReads++; if (dt > s_sdMax) s_sdMax = dt; }
	}
	s_wait = prev;
}

// Slot 0 is the emulation thread, 1 libogc's idle thread.
static KThread *s_thr[16];
static const char *s_thrName[16];
static u32 s_thrN = 2;

static u32 thrSlot(KThread *t)
{
	for (u32 i = 0; i < s_thrN; i++)
		if (s_thr[i] == t) return i;
	if (s_thrN == 15) return 15;
	s_thr[s_thrN] = t;
	return s_thrN++;
}

void prThreadIs(const char *name)
{
	u32 level;
	_CPU_ISR_Disable(level);
	// (a thread that ended may leave its KThread's address to the next one)
	s_thrName[thrSlot(KThreadGetSelf())] = name;
	_CPU_ISR_Restore(level);
}

// ---- sampler -------------------------------------------------------------------
// A periodic task on libogc's own timer list (KTickTask), so its sleeps and alarms share the
// decrementer with it as with any other timer. The task runs in the decrementer exception,
// where the interrupted thread's registers are in its KThread context.
// Code that runs with interrupts off is seen at the instruction that turns them on again.

static KTickTask s_task;
static u32 *s_smp;
static u32 s_smpN, s_smpCap, s_smpTotal, s_smpLost;
struct PrJitRec { u32 host, pc, len, at; };
static PrJitRec *s_jit;
static u32 s_jitN, s_jitCap, s_jitTotal, s_jitLost;
static bool s_jitOn;

static inline bool stackOk(u32 p)
{
	return !(p & 3) && (p - 0x80000000u < 0x01800000u || p - 0x90000000u < 0x04000000u);
}

static void prSample(KTickTask *)
{
	KThread *t = KThreadGetSelf();
	if (s_smpN >= s_smpCap) { s_smpLost++; return; }
	u32 *s = s_smp + s_smpN * 8;
	asm volatile("dcbz 0, %0" :: "r"(s) : "memory");
	// The idle thread's own position says nothing: note where the emulation thread is blocked.
	const bool idle = t->prio >= 0x80;
	if (idle) s_thr[1] = t;
	const PPCContext &c = idle ? s_main->ctx : t->ctx;
	const u32 thr = idle ? 1 : t == s_main ? 0 : thrSlot(t);
	s[0] = c.pc;
	s[1] = c.lr;
	u32 fp = c.gpr[1], flags = 0;
	for (int i = 0; i < 3 && stackOk(fp); i++) {
		const u32 *f = (const u32 *)fp;
#ifdef DIIS_JIT
		if (fp == (u32)g_jitTraceFrame) { s[5] = f[112 / 4]; flags = 1; }   // the block that called the thunk
#endif
		const u32 up = f[0];
		if (!stackOk(up) || up <= fp) break;
		s[2 + i] = ((const u32 *)up)[1];
		fp = up;
	}
	s[6] = (s_frameN & 0xFFFF) | s_wait << 16 | thr << 20 | flags << 24;
	s[7] = (u32)gettime();
	s_smpN++;
}

static void samplerStart()
{
	KTickTaskStart(&s_task, prSample, DIIS_PERFRUN_PERIOD, DIIS_PERFRUN_PERIOD);
}

static void samplesOut()
{
	if (s_smpN) prWrite("samples.bin", s_smp, s_smpN * 32, s_smpTotal != 0);
	s_smpTotal += s_smpN;
	s_smpN = 0;
	if (s_jitN) prWrite("jitmap.bin", s_jit, s_jitN * sizeof(PrJitRec), s_jitTotal != 0);
	s_jitTotal += s_jitN;
	s_jitN = 0;
}

static void jitRec(u32 host, u32 pc, u32 len)
{
	if (s_jitN >= s_jitCap) { s_jitLost++; return; }
	PrJitRec &r = s_jit[s_jitN++];
	r.host = host; r.pc = pc; r.len = len; r.at = s_smpTotal + s_smpN;
}

void prJitBlock(const void *host, u32 pc, u32 lenThumb, int core)
{
	if (host) s_jitNew += core ? 0x10000 : 1;
	if (s_jitOn && host) jitRec((u32)host, pc, (lenThumb & 0xBFFFFFFFu) | (u32)core << 30);
}

void prJitRestored(int core) { s_jitStored += core ? 0x10000 : 1; }
void prJitPiece() { s_jitGone++; }

void prJitFlush(int core)
{
	s_jitGone += core ? 0x10000 : 0x100;
	if (s_jitOn) jitRec(0, 0, (u32)core << 30);
}

// ---- GPU -----------------------------------------------------------------------

struct PrGpuRec {
	u32 frameTag;       // frame | tag << 16 | metric set << 24
	u32 begin;          // the CPU's first command
	u32 issue;          // the fence behind the last one
	u32 done;           // the GPU got there (gpu: draw-sync interrupt; gpum: GX_DrawDone)
	u32 token;
	u32 pad[3];
};
struct PrGpuMetrics {
	u32 gp[4];          // the two GP counters of the metric set (set 0: XF / raster clocks, all four)
	u32 pix[6];         // top in / out, bottom in / out, colour out, copy clocks: running totals, a real
	                    // Wii does not clear them on BP 0x57 (the tool takes differences)
	u32 unused[10];
};
static PrGpuRec *s_gpu;
static PrGpuMetrics *s_gpuM;
static u32 s_gpuN, s_gpuCap, s_gpuDone, s_gpuLost, s_gpuBegin;
static u32 s_metSet, s_metWant;
static struct { u8 p0, p1; } const k_met[] = {
	{ 0, 0 },           // GX_InitXfRasMetric: wait_in, wait_out, ras_busy, clocks
	{ GX_PERF0_VERTICES,         GX_PERF1_TEXELS },
	{ GX_PERF0_TRIANGLES,        GX_PERF1_TX_IDLE },
	{ GX_PERF0_TRIANGLES_PASSED, GX_PERF1_TX_MEMSTALL },
	{ GX_PERF0_CLIP_CLKS,        GX_PERF1_TC_CHECK1_2 },
	{ GX_PERF0_XF_XFRM_CLKS,     GX_PERF1_TC_CHECK3_4 },
	{ GX_PERF0_XF_LIT_CLKS,      GX_PERF1_TC_MISS },
	{ GX_PERF0_QUAD_NON0CVG,     GX_PERF1_FIFO_REQ },
	{ GX_PERF0_QUAD_0CVG,        GX_PERF1_CALL_REQ },
	{ GX_PERF0_XF_REGLD_CLKS,    GX_PERF1_VC_MISS_REQ },
	{ GX_PERF0_CLOCKS,           GX_PERF1_CLOCKS },
};
static const u32 kMetN = sizeof(k_met) / sizeof(k_met[0]);   // odd: 3D and in-between frames both meet every set

static vu16 *const s_peReg = (vu16 *)0xCC001000;

static inline void bpWrite(u32 v) { wgPipe->U8 = 0x61; wgPipe->U32 = v; }
static inline void xfWrite(u16 reg, u32 v) { wgPipe->U8 = 0x10; wgPipe->U32 = reg; wgPipe->U32 = v; }

static void metricsClear()
{
	GX_ClearGPMetric();
}

static void metricsSelect(u32 set)
{
	GX_SetGPMetric(GX_PERF0_NONE, GX_PERF1_NONE);
	bpWrite(0x23000000); bpWrite(0x24000000); xfWrite(0x1006, 0);
	if (set == 0) GX_InitXfRasMetric();
	else if (set < kMetN) GX_SetGPMetric(k_met[set].p0, k_met[set].p1);
	s_metSet = set;
}

// Under vidmutex, like every GX command of the emulator.
void prGpuBegin()
{
	if (s_mode == PR_GPUM && s_metSet != s_metWant) metricsSelect(s_metWant);
	s_gpuBegin = (u32)gettime();
}

void prGpuBatchEnd(u16 token)
{
	const u32 issue = (u32)gettime(), tag = g_prGpuTag;
	g_prGpuTag = PRG_OTHER;
	u32 done = 0;
	PrGpuMetrics m;
	if (s_mode == PR_GPUM) {
		{ PR_WAIT(PRW_DRAWDONE); GX_DrawDone(); }
		done = (u32)gettime();
		u32 a = 0, b = 0;
		memset(&m, 0, sizeof(m));
		if (s_metSet == 0) GX_ReadXfRasMetric(&m.gp[0], &m.gp[1], &m.gp[2], &m.gp[3]);
		else { GX_ReadGPMetric(&a, &b); m.gp[0] = a; m.gp[1] = b; }
		for (int i = 0; i < 6; i++) m.pix[i] = (u32)s_peReg[13 + 2 * i] << 16 | s_peReg[12 + 2 * i];
		metricsClear();
	}
	u32 level;
	_CPU_ISR_Disable(level);
	if (s_gpuN < s_gpuCap) {
		PrGpuRec &r = s_gpu[s_gpuN];
		r.frameTag = (s_frameN & 0xFFFF) | tag << 16 | s_metSet << 24;
		r.begin = s_gpuBegin;
		r.issue = issue;
		r.token = token;
		r.done = done;
		if (s_mode == PR_GPUM) s_gpuM[s_gpuN] = m;
		else if (gxFenceReached(token)) r.done = (u32)gettime();   // its interrupt came before the record
		s_gpuN++;
	} else
		s_gpuLost++;
	_CPU_ISR_Restore(level);
	s_gpuBegin = (u32)gettime();
}

// The parts of the 3D pass (mode parts), one record at each border.
struct PrPartRec {
	u32 id;             // pass number << 16 | frame's low 8 bits << 8 | part
	u32 ticks;          // from the last border to an idle GPU, the CPU's writing included
	u32 gp[4];          // XF waits for input, for the rasterizer, rasterizer busy, clocks
	u32 pix[6];         // as PrGpuMetrics (steps, not totals)
	u32 frame;
	u32 copyPx;         // EFB copies: pixels
};
static PrPartRec *s_part;
static u32 s_partN, s_partCap, s_partLost, s_partCur = kPrPartEnd, s_partPass, s_partT, s_partPix[6], s_partCopy, s_partFrames;
static bool s_partSkip;
u32 g_prPartsOn;

static void partPix(u32 *v)
{
	for (int i = 0; i < 6; i++) v[i] = (u32)s_peReg[13 + 2 * i] << 16 | s_peReg[12 + 2 * i];
}

void prPartCopy(u32 px) { s_partCopy += px; }

u32 prPart(u32 part)
{
	const u32 was = s_partCur;
	if (part == kPrPartQuad) part |= was & 31;
	if (was == kPrPartEnd)   // a pass begins: left out when the ones before used more than their share of the buffer
		s_partSkip = s_partN > s_partCap / 16 && (u64)s_partN * s_partFrames > (u64)s_partCap * (s_frameN + 1);
	if (s_partSkip) { s_partCur = part; return was; }
	if (was == kPrPartEnd && s_metSet != 0) metricsSelect(0);
	{ PR_WAIT(PRW_DRAWDONE); GX_DrawDone(); }
	u32 now[6];
	partPix(now);
	if (was != kPrPartEnd) {
		if (s_partN < s_partCap) {
			PrPartRec &r = s_part[s_partN++];
			r.id = s_partPass << 16 | (s_frameN & 0xFF) << 8 | was;
			r.ticks = (u32)gettime() - s_partT;
			GX_ReadXfRasMetric(&r.gp[0], &r.gp[1], &r.gp[2], &r.gp[3]);
			for (int i = 0; i < 6; i++) r.pix[i] = now[i] - s_partPix[i];
			r.frame = s_frameN;
			r.copyPx = s_partCopy;
		} else
			s_partLost++;
	} else
		s_partPass++;
	metricsClear();
	memcpy(s_partPix, now, sizeof(now));
	s_partCopy = 0;
	s_partCur = part;
	s_partT = (u32)gettime();
	return was;
}

void prGpuDone(u16 token)
{
	if (!g_prGpuOn || s_mode != PR_GPU) return;
	const u32 now = (u32)gettime();
	for (; s_gpuDone < s_gpuN && (s16)(u16)(token - (u16)s_gpu[s_gpuDone].token) >= 0; s_gpuDone++)
		if (!s_gpu[s_gpuDone].done) s_gpu[s_gpuDone].done = now;
}

void prGpuMark(u32 what)
{
	g_prGpuTag = what;
	gxFenceIssue();
}

// ---- entries --------------------------------------------------------------------

u32 prFramesDone() { return s_framesTotal; }

void prInit()
{
	s_main = KThreadGetSelf();
	s_thr[0] = s_main;
	s_thrName[0] = "emulation";
	s_thrName[1] = "idle";
}

static void clearCounts()
{
	memset(s_waitTicks, 0, sizeof(s_waitTicks));
	g_prInsn[0] = g_prInsn[1] = g_prSwaps = g_prAudReq = g_prAudGot = 0;
	s_sdReads = s_sdMax = s_jitNew = s_jitStored = s_jitGone = 0;
#ifdef DIIS_JIT
	s_jitKills = (u32)g_jitSmcKills;
#endif
}

bool prParseMode(const char *s, int *mode, int *arg)
{
	static const struct { const char *n; int m; } k[] = {
		{ "truth", PR_TRUTH }, { "sample", PR_SAMPLE }, { "zones", PR_ZONES }, { "gpum", PR_GPUM }, { "gpu", PR_GPU }, { "parts", PR_PARTS },
	};
	*mode = PR_TRUTH; *arg = 0;
	if (!s[0]) return true;
	for (u32 i = 0; i < sizeof(k) / sizeof(k[0]); i++)
		if (!strcmp(s, k[i].n)) { *mode = k[i].m; return true; }
	if (!strncmp(s, "why", 3) && s[3] >= '1' && s[3] <= '0' + kWhyN && !s[4]) {
		*mode = PR_WHY; *arg = s[3] - '0';
		return true;
	}
	return false;
}

// The borders of the why passes: zones that are entered often (JIT code, scheduler, DMA, I/O
// handlers) stay part of "other", so the counter reads cost under 2% of a frame.
static const u8 k_whyZones[] = {
	PZ_OTHER, PZ_GPU_GE, PZ_GPU_2D, PZ_SPU, PZ_DRAW, PZ_2DA_GX, PZ_2DB_GX, PZ_GX3D_REC, PZ_GX3D_REPLAY, PZ_GX3D_PREP, PZ_2DA_3DRB,
};

// Cuts the block up for this entry.
static void layout(u32 frames)
{
	u8 *p = s_mem, *const end = s_mem + DIIS_PERFRUN_MEM;
	auto take = [&](u32 bytes) { u8 *r = p; p += (bytes + 31) & ~31u; return r; };
	const u32 room = (u32)(end - p);
	s_frameCap = frames + 8;
	if (s_frameCap > room / 4 / sizeof(PrFrame)) s_frameCap = room / 4 / sizeof(PrFrame);
	s_frames = (PrFrame *)take(s_frameCap * sizeof(PrFrame));
	s_zones = NULL;
	s_smpCap = s_jitCap = s_gpuCap = s_partCap = 0;
	if (s_mode == PR_WHY || s_mode == PR_ZONES) {
		s_zones = (u32 (*)[PZ_COUNT][6])take(s_frameCap * sizeof(*s_zones));
		if (p > end) { s_zones = NULL; s_writeErr++; }
	} else if (s_mode == PR_SAMPLE) {
		s_jitCap = 60000;
		s_jit = (PrJitRec *)take(s_jitCap * sizeof(PrJitRec));
		s_smpCap = (u32)(end - p) / 32;
		s_smp = (u32 *)p;
	} else if (s_mode == PR_GPU || s_mode == PR_GPUM) {
		const u32 each = sizeof(PrGpuRec) + (s_mode == PR_GPUM ? sizeof(PrGpuMetrics) : 0);
		s_gpuCap = (u32)(end - p - 64) / each;
		s_gpu = (PrGpuRec *)take(s_gpuCap * sizeof(PrGpuRec));
		s_gpuM = (PrGpuMetrics *)p;
	} else if (s_mode == PR_PARTS) {
		s_partCap = (u32)(end - p) / sizeof(PrPartRec);
		s_part = (PrPartRec *)p;
		s_partFrames = frames;
	}
}

void prEntryBegin(const char *tag, const char *dir, const char *modeName, int mode, int arg, u32 frames)
{
	snprintf(s_tag, sizeof(s_tag), "%s", tag);
	snprintf(s_dir, sizeof(s_dir), "%s", dir);
	snprintf(s_modeName, sizeof(s_modeName), "%s", modeName[0] ? modeName : "truth");
	snprintf(s_summary, sizeof(s_summary), "no log (memory)");
	s_run = false;
	memset(s_out, 0, sizeof(s_out));
	s_writeErr = s_gaps = 0;
	s_smpN = s_smpTotal = s_smpLost = s_jitN = s_jitTotal = s_jitLost = 0;
	s_gpuN = s_gpuDone = s_gpuLost = s_partN = s_partLost = s_partPass = s_frameN = 0;
	s_partCur = kPrPartEnd;
	// (not from malloc, which may still be in MEM1: a block this big would strand the rest of it)
	if (!s_mem) s_mem = moMem2(DIIS_PERFRUN_MEM);
	if (!s_mem) return;

	s_mode = mode;
	s_arg = arg;
	layout(frames);
	const PrEvents &ev = k_ev[mode == PR_WHY ? arg : mode == PR_ZONES ? kEvZones : 0];
	pmcProgram(ev.sel);
	memset(s_pmcLast, 0, sizeof(s_pmcLast));
	clearCounts();
	g_pzFrameCls = 0;
	// (the truth pass goes without: every pass runs the same game frames, see PrFrame::state)
	if (mode != PR_TRUTH) prKeySet(PRK_INSN, true);
	if (s_zones) {
		pzRunStart(mode == PR_WHY ? k_whyZones : NULL, sizeof(k_whyZones));
		prKeySet(PRK_ZONES, true);
	}
	s_metSet = kMetN;
	s_metWant = 0;
	g_prGpuOn = s_gpuCap != 0;
	g_prPartsOn = s_partCap != 0;
	s_jitOn = mode == PR_SAMPLE;
	s_run = true;
	s_lastTick = (u32)gettime();
	if (mode == PR_SAMPLE) samplerStart();
}

static u32 stateDigest()
{
	u32 h = 0;
	for (int i = 0; i < 16; i++) h = (h << 5 | h >> 27) + (NDS_ARM9.R[i] ^ (NDS_ARM7.R[i] << 1));
	return h;
}

void prFrameTick()
{
	s_framesTotal = s_framesTotal + 1;
	if (!s_run) return;
	const u32 now = (u32)gettime();
	u32 pmc[4];
	pmcReadAll(pmc);
	if (s_zones) pzRunHarvest(s_frameN < s_frameCap ? s_zones[s_frameN] : NULL);
	if (s_frameN < s_frameCap) {
		PrFrame &f = s_frames[s_frameN];
		f.ticks = now - s_lastTick;
		for (int i = 0; i < 4; i++) f.pmc[i] = pmc[i] - s_pmcLast[i];
		f.insn[0] = g_prInsn[0]; f.insn[1] = g_prInsn[1];
		f.flags = (g_prSwaps & 0xFF) | (g_pzFrameCls & 0xFF) << 8;
		for (int i = 1; i < PRW_N; i++) f.wait[i - 1] = s_waitTicks[i];
		f.audReq = g_prAudReq; f.audGot = g_prAudGot;
		f.state = stateDigest();
		f.sdReads = s_sdReads; f.sdMax = s_sdMax;
		f.jitNew = s_jitNew; f.jitStored = s_jitStored; f.jitGone = s_jitGone;
#ifdef DIIS_JIT
		f.jitKills = (u32)g_jitSmcKills - s_jitKills;
#endif
		s_frameN++;
	}
	for (int i = 0; i < 4; i++) s_pmcLast[i] = pmc[i];
	clearCounts();
	g_pzFrameCls = 0;
	s_lastTick = now;
	s_metWant = s_frameN % kMetN;
	// A long run: empty the buffers between two frames, outside every number.
	if (s_smpCap && (s_smpN > s_smpCap - s_smpCap / 8 || s_jitN > s_jitCap - s_jitCap / 8)) {
		KTickTaskStop(&s_task);
		samplesOut();
		s_gaps++;
		if (s_frameN) s_frames[s_frameN - 1].flags |= 0x80000000u;
		pmcReadAll(s_pmcLast);
		s_lastTick = (u32)gettime();
		samplerStart();
	}
}

// The frame before is marked: the next ones start on an idle GPU, tools/benchmark/perfset/table.py leaves them out too.
void prPause()
{
	if (!s_run) return;
	if (s_frameN) s_frames[s_frameN - 1].flags |= 0x80000000u;
	pmcReadAll(s_pmcLast);
	clearCounts();
	s_lastTick = (u32)gettime();
}

// The results of tools/smc-test (smc.c: count, 0xD07E when done, the magic word, then id, got, want), if it is the game.
static void smcText(FILE *f)
{
	auto rd = [](u32 a) { return T1ReadLong(MMU.MAIN_MEM, a); };
	for (int c = 0; c < 2; c++) {
		const u32 res = c ? 0x381000 : 0x380000, name = c ? 7 : 9, n = rd(res);
		if (rd(res + 4) != 0xD07E || rd(res + 8) != 0x00434D53 + (0x30 + name) * 0x1000000 || n >= 300) continue;
		u32 wrong = 0;
		for (u32 i = 0; i < n; i++) {
			const u32 a = res + 16 + i * 12;
			if (rd(a + 4) == rd(a + 8)) continue;
			wrong++;
			fprintf(f, "smc_arm%u_case_%04x=got %u want %u\n", (unsigned)name, (unsigned)rd(a), (unsigned)rd(a + 4), (unsigned)rd(a + 8));
		}
		fprintf(f, "smc_arm%u=%u checks, %u wrong\n", (unsigned)name, (unsigned)n, (unsigned)wrong);
	}
}

static void entryText(FILE *f)
{
	const PrEvents &ev = k_ev[s_mode == PR_WHY ? s_arg : s_mode == PR_ZONES ? kEvZones : 0];
	fprintf(f, "format=1\ntag=%s\nmode=%s\nframes=%u\nframe_words=%u\nevents=%s\n", s_tag, s_modeName, (unsigned)s_frameN,
	        (unsigned)(sizeof(PrFrame) / 4), ev.name);
	const s32 dol = IOS_Open("/dev/dolphin", 0);
	if (dol >= 0) IOS_Close(dol);
	fprintf(f, "dolphin=%d\n", dol >= 0);
	// Names the build: the tool refuses an .elf whose key table differs.
	u32 h = 2166136261u;
	for (const u32 *k = (const u32 *)__start_pr_keys; k < (const u32 *)__stop_pr_keys; k++) h = (h ^ *k) * 16777619u;
	fprintf(f, "build=%08x\n", (unsigned)h);
	fprintf(f, "waits=fence,drawdone,vidlock,sd,audio\nperiod=%u\nsamples=%u\nsamples_lost=%u\njit=%u\njit_lost=%u\ngaps=%u\n",
	        (unsigned)DIIS_PERFRUN_PERIOD, (unsigned)s_smpTotal, (unsigned)s_smpLost, (unsigned)s_jitTotal, (unsigned)s_jitLost, (unsigned)s_gaps);
	for (u32 i = 0; i < s_thrN; i++) fprintf(f, "thread%u=%s\n", (unsigned)i, s_thrName[i] ? s_thrName[i] : "?");
	fprintf(f, "gpu=%u\ngpu_lost=%u\ngpu_words=%u\ngpu_tags=other,setup3d,3d,copy3d,fade3d,2d_a,2d_b,present\n", (unsigned)s_gpuN, (unsigned)s_gpuLost,
	        (unsigned)((sizeof(PrGpuRec) + (s_mode == PR_GPUM ? sizeof(PrGpuMetrics) : 0)) / 4));
	fprintf(f, "zones=");
	if (s_zones) for (int i = 0; i < PZ_COUNT; i++) fprintf(f, "%s%s", i ? "," : "", pzName(i));
	fprintf(f, "\n");
#ifdef DIIS_JIT
	static const char *const tn[JTH_N] = { "ld_u8", "ld_s8", "ld_u16", "ld_s16", "ld_u32", "ld_u32rot", "st_u8", "st_u16", "st_u32",
	                                       "stslow_u32", "gxfifo_n", "gba_stguard", "smc_store" };
	const JITCache *const jc[2] = { &jitCacheArm9, &jitCacheArm7 };
	for (int c = 0; c < 2; c++) {
		const JITCache &j = *jc[c];
		const char *const n = c ? "arm7" : "arm9";
		if (!j.linkerStubAddress) continue;
		fprintf(f, "arena_%s=%08x,%08x\n", n, (unsigned)j.linkerStubAddress, (unsigned)(c ? JIT_ARENA_SIZE : JIT_ARENA_SIZE_ARM9));
		fprintf(f, "thunk_%s_linker=%08x\nthunk_%s_dyn_thumb=%08x\nthunk_%s_dyn_arm=%08x\n", n, (unsigned)j.linkerStubAddress,
		        n, (unsigned)j.linkerStubDynamicThumbR12Address, n, (unsigned)j.linkerStubDynamicArmR12Address);
		for (int i = 0; i < JTH_N; i++) if (j.memThunk[i]) fprintf(f, "thunk_%s_%s=%08x\n", n, tn[i], (unsigned)j.memThunk[i]);
		for (int i = 0; i < JIW_N; i++) if (j.interworkStub[i]) fprintf(f, "thunk_%s_interwork%d=%08x\n", n, i, (unsigned)j.interworkStub[i]);
		for (int i = 0; i < 4; i++) if (j.fbThunk[i]) fprintf(f, "thunk_%s_fallback%d=%08x\n", n, i, (unsigned)j.fbThunk[i]);
	}
#endif
	smcText(f);
	const struct mallinfo mi = mallinfo();
	fprintf(f, "arena1_free=%u\narena2_free=%u\nheap_free=%u\nwrite_errors=%u\n", (unsigned)SYS_GetArena1Size(),
	        (unsigned)SYS_GetArena2Size(), (unsigned)mi.fordblks, (unsigned)s_writeErr);
}

static void prWriteAll()
{
	prWrite("frames.bin", s_frames, s_frameN * sizeof(PrFrame), false);
	if (s_zones) prWrite("zones.bin", s_zones, s_frameN * sizeof(*s_zones), false);
	if (s_mode == PR_SAMPLE) {
		samplesOut();
		prWrite("ram.bin", MMU.MAIN_MEM, 4 * 1024 * 1024, false);
		prWrite("ram.bin", MMU.ARM9_ITCM, 0x8000, true);
		prWrite("ram.bin", MMU.ARM7_ERAM, 0x10000, true);
		prWrite("ram.bin", MMU.SWIRAM, 0x8000, true);
	}
	if (s_gpuCap) {
		prWrite("gpu.bin", s_gpu, s_gpuN * sizeof(PrGpuRec), false);
		if (s_mode == PR_GPUM) prWrite("gpum.bin", s_gpuM, s_gpuN * sizeof(PrGpuMetrics), false);
	}
	if (s_partCap) prWrite("parts.bin", s_part, s_partN * sizeof(PrPartRec), false);
	char path[320];
	snprintf(path, sizeof(path), "%sentry.txt", s_dir);
	FILE *f = fopen(path, "w");
	if (f) { entryText(f); s_out[0] = (u32)ftell(f); if (fclose(f) != 0) s_writeErr++; }
	else s_writeErr++;
}

void prEntryEnd()
{
	if (!s_run) return;
	KTickTaskStop(&s_task);
	const u64 t0 = gettime();
	prKeySet(PRK_ZONES, false);
	prKeySet(PRK_INSN, false);
	if ((g_prGpuOn && s_mode == PR_GPUM) || g_prPartsOn) {
		extern mutex_t vidmutex;
		LWP_MutexLock(vidmutex);
		metricsSelect(kMetN);
		LWP_MutexUnlock(vidmutex);
	}
	g_prGpuOn = g_prPartsOn = 0;
	s_run = s_jitOn = false;

	// (the files of an earlier try at this entry go away even if the new ones cannot be written)
	for (u32 i = 0; i < kFiles; i++) {
		if ((i == 3 || i == 4) && s_gaps) continue;
		char path[320];
		snprintf(path, sizeof(path), "%s%s", s_dir, k_files[i]);
		remove(path);
	}
	const u32 before = s_writeErr;
	bool again = false;
	const char *bad;
	for (;;) {
		prWriteAll();
		bad = prCheckFiles();
		if ((!bad && s_writeErr == before) || again) break;
		again = true;   // once more (not samples.bin / jitmap.bin, which are appended to)
		s_writeErr = before;
	}
	if (bad) s_writeErr++;
	snprintf(s_summary, sizeof(s_summary), "mode=%s logged=%u samples=%u lost=%u jit=%u gpu=%u write_errors=%u%s%s rewritten=%u write_ms=%u", s_modeName,
	         (unsigned)s_frameN, (unsigned)s_smpTotal, (unsigned)(s_smpLost + s_jitLost + s_gpuLost + s_partLost), (unsigned)s_jitTotal, (unsigned)s_gpuN,
	         (unsigned)s_writeErr, bad ? " missing=" : "", bad ? bad : "", (unsigned)again, (unsigned)ticks_to_millisecs(gettime() - t0));
}

const char *prEntrySummary() { return s_summary; }

// Where the emulation thread is, for the hang watchdog's line.
void prWhere(char *buf, u32 n)
{
	const PPCContext &c = s_main->ctx;
	int len = snprintf(buf, n, "frame=%u wait=%u pc=%08x lr=%08x bt=", (unsigned)s_frameN, (unsigned)s_wait, (unsigned)c.pc, (unsigned)c.lr);
	u32 fp = c.gpr[1];
	for (int i = 0; i < 8 && stackOk(fp) && len > 0 && len < (int)n; i++) {
		const u32 up = *(const u32 *)fp;
		if (!stackOk(up) || up <= fp) break;
		len += snprintf(buf + len, n - len, "%08x ", (unsigned)((const u32 *)up)[1]);
		fp = up;
	}
}

#endif // DIIS_PERFRUN
