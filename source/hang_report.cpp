/****************************************************************************
 * DiiS - hang_report.cpp   (see hang_report.h)
 ***************************************************************************/
#include "hang_report.h"
#include "types.h"
#include "armcpu.h"
#include "NDSSystem.h"
#include "gfx3d.h"
#include "lwp_entry.h"
#include "relaxed_timing.h"
#include "skip3d.h"
#include "screen_border.h"
#include "xfb.h"
#include "gx/gx_fence.h"
#include "gx/gx_hires.h"
#include "gx/gx_rendermode.h"
#ifdef DIIS_JIT
#include "jit/jit.h"
#endif
#include <gccore.h>
#include <ogc/machine/processor.h>
#include <tuxedo/thread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern u32 screen_layout;   // FrontEnd.h

volatile u32 g_hangFrame;

static const u32 kSeconds = 5;
static char s_path[96], s_text[6144];
static u32 s_len;
static struct { KThread *t; const char *name; } s_thr[6];
static volatile u32 s_thrN;

static void __attribute__((format(printf, 1, 2))) out(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(s_text + s_len, sizeof(s_text) - s_len, fmt, ap);
	va_end(ap);
	if (n > 0) s_len = s_len + (u32)n < sizeof(s_text) ? s_len + (u32)n : sizeof(s_text) - 1;
}

static bool ramWord(u32 p) { return !(p & 3) && (p - 0x80000000u < 0x01800000u || p - 0x90000000u < 0x04000000u); }

void hangWatchThread(const char *name)
{
	u32 level;
	_CPU_ISR_Disable(level);
	KThread *const t = KThreadGetSelf();
	u32 i = 0;
	while (i < s_thrN && s_thr[i].name != name) ++i;   // (a new thread in the place of one that ended)
	if (i < 6) {
		s_thr[i].t = t; s_thr[i].name = name;
		if (i == s_thrN) s_thrN = i + 1;
	}
	_CPU_ISR_Restore(level);
}

static void threads(int look)
{
	static const char *const kState[] = { "none", "ended", "runs", "waits", "waits for a mutex" };
	for (u32 i = 0; i < s_thrN; ++i) {
		const KThread *const t = s_thr[i].t;
		if (t->state == KTHR_STATE_FINISHED) continue;
		out("%s look %d: %s%s pc=%08x lr=%08x from", s_thr[i].name, look, t->state < 5 ? kState[t->state] : "?", t->suspend ? " (suspended)" : "",
		    (unsigned)t->ctx.pc, (unsigned)t->ctx.lr);
		u32 fp = t->ctx.gpr[1];
		for (int k = 0; k < 10 && ramWord(fp); ++k) {
			const u32 up = *(const u32 *)fp;
			if (!ramWord(up) || up <= fp) break;
			out(" %08x", (unsigned)((const u32 *)up)[1]);
			fp = up;
		}
		out("\n");
	}
}

static u32 cp32(int lo) { static vu16 *const cp = (vu16 *)0xCC000000; return (u32)cp[lo / 2 + 1] << 16 | cp[lo / 2]; }

static void gpu(int look)
{
	const u32 last = (u16)(g_gxFenceNext - 1), at = GX_GetDrawSync();
	// status: bit 0 FIFO over, 1 FIFO low, 2 reader idle, 3 commands idle, 4 breakpoint
	out("gpu look %d: status=%04x control=%04x fence=%u of %u (3D %u, present %u) fifo=%08x..%08x write=%08x read=%08x distance=%u cpu write=%08x\n", look,
	    (unsigned)*(vu16 *)0xCC000000, (unsigned)*(vu16 *)0xCC000002, (unsigned)at, (unsigned)last, (unsigned)g_gxFence3d, (unsigned)g_gxFencePresent,
	    (unsigned)cp32(0x20), (unsigned)cp32(0x24), (unsigned)cp32(0x34), (unsigned)cp32(0x38), (unsigned)cp32(0x30), (unsigned)*(vu32 *)0xCC003014);
}

static void report(u32 frame)
{
	s_len = 0;
	out("DiiS stopped: frame %u has taken %u s. Please keep this file.\nbuilt " __DATE__ " " __TIME__ ", code check %08x\n", (unsigned)(frame / 2), (unsigned)kSeconds, (unsigned)(u32)&hangWatchStart);
	out("game %s %s %s\n", gameInfo.ROMserial, gameInfo.ROMname, gameInfo.isGBA ? "GBA" : "DS");
	out("settings: jit=%d render=%d alpha3d=%d relaxed=%u skip3d=%d double3d=%d layout=%u border=%d 240p=%d\n",
#ifdef DIIS_JIT
	    (int)g_jitOn,
#else
	    0,
#endif
	    (int)gxRenderMode(), (int)gxA3dMode(), (unsigned)g_rtFlags, g_skip3dMode, g_gxHiMode, (unsigned)screen_layout, (int)borderOn(gameInfo.isGBA, (int)screen_layout), (int)g_tv240);
	out("arm9 pc=%08x lr=%08x sp=%08x cpsr=%08x halted=%d; arm7 pc=%08x lr=%08x sp=%08x cpsr=%08x halted=%d; line %u, 3D frame %u\n",
	    (unsigned)NDS_ARM9.instruct_adr, (unsigned)NDS_ARM9.R[14], (unsigned)NDS_ARM9.R[13], (unsigned)NDS_ARM9.CPSR.val, (int)NDS_ARM9.waitIRQ,
	    (unsigned)NDS_ARM7.instruct_adr, (unsigned)NDS_ARM7.R[14], (unsigned)NDS_ARM7.R[13], (unsigned)NDS_ARM7.CPSR.val, (int)NDS_ARM7.waitIRQ,
	    (unsigned)nds.VCount, (unsigned)g_gfx3dRenderSeq);
	out("memory never used: %u in MEM1, %u in MEM2\n", (unsigned)SYS_GetArena1Size(), (unsigned)SYS_GetArena2Size());
	gpu(1); threads(1);
	usleep(300000);
	gpu(2); threads(2);
	// what the GPU read last and has next, 32 bytes a line
	const u32 base = cp32(0x20) & ~31u, end = (cp32(0x24) & ~31u) + 32, rd = cp32(0x38) & ~31u;
	if (base < end && end <= 0x01800000 && rd >= base && rd < end)
		for (int k = -6; k < 4; ++k) {
			u32 a = rd + k * 32;
			if (a < base || a >= end) a += k < 0 ? end - base : base - end;
			const vu32 *const w = (const vu32 *)(a | 0xC0000000u);
			out("%c%08x:", k ? ' ' : '>', (unsigned)a);
			for (int j = 0; j < 8; ++j) out(" %08x", (unsigned)w[j]);
			out("\n");
		}
}

static void save(const char *text, u32 len, const char *mode)
{
	FILE *const f = fopen(s_path, mode);
	if (!f) return;
	fwrite(text, 1, len, f);
	fclose(f);
}

static void *watch(void *)
{
	u32 last = 0, still = 0;
	bool told = false;
	for (;;) {
		sleep(1);
		const u32 n = g_hangFrame;
		if (n != last || !(n & 1)) {
			if (told) {
				char s[64];
				save(s, (u32)snprintf(s, sizeof(s), "It went on after about %u s.\n", (unsigned)still), "a");
				told = false;
			}
			last = n;
			still = 0;
		} else if (++still == kSeconds) {
			report(n);
			save(s_text, s_len, "w");
			told = true;
		}
	}
	return NULL;
}

void hangWatchStart(const char *dir)
{
	static lwp_t t = LWP_THREAD_NULL;   // (its stack stays for good: started before the first game takes its memory)
	hangWatchThread("emulation");
	if (t != LWP_THREAD_NULL) return;
	snprintf(s_path, sizeof(s_path), "%s%scrash.txt", dir, dir[strlen(dir) - 1] == '/' ? "" : "/");
	if (LWP_CreateThread(&t, lwpEntry<watch>, NULL, NULL, 16 * 1024, 80) < 0) t = LWP_THREAD_NULL;
}
