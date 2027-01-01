/****************************************************************************
 * DiiS - mem_opt.cpp   (see mem_opt.h)
 ***************************************************************************/
#include "mem_opt.h"
#include "MMU.h"
#include "xfb.h"
#include <ogc/cache.h>
#include <ogc/system.h>
#include <ogc/machine/processor.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

u32 g_memOpt = 0;
u32 g_moLanePf = 0;

static const u32 kMem1End = 0x81800000u;
static const u32 kXfbBytes = 2 * XFB_W * 480 * 2;
static u8 *s_ds, *s_lane;
static u32 s_laneBytes;
static s32 s_spare;   // MEM1 left behind the block and the XFBs at boot

static bool inMem1(const void *p, u32 bytes) { return (u32)p >= 0x80000000u && (u32)p + bytes <= kMem1End; }

void moBoot()
{
	// memalign takes up to 64 KB more than it returns, and newlib's malloc asks sbrk for whole
	// requests even when its free top chunk covers part of them; a request past MEM1's end moves
	// sbrk to MEM2 for good. kSlack covers that slack behind the block.
	const u32 kSlack = 0x10000 + 0x4000;
	const u32 base = ((u32)sbrk(0) + 8 + 0xFFFF) & ~0xFFFFu;
	u32 lane = 0;
#ifdef MO_MEM1_RESERVE
	if (base + MO_DS_BYTES + MO_LANE_BYTES + kXfbBytes + kSlack <= kMem1End) lane = MO_LANE_BYTES;
	else if (base + MO_DS_BYTES + MO_LANE_RING_BYTES + kXfbBytes + kSlack <= kMem1End) lane = MO_LANE_RING_BYTES;
#endif
	s_spare = (s32)(kMem1End - kSlack - kXfbBytes - lane - MO_DS_BYTES - base);
	u8 *const p = (u8 *)memalign(0x10000, MO_DS_BYTES + lane);
	if (inMem1(p, MO_DS_BYTES + lane)) {
		s_ds = p;
		if (lane) { s_lane = p + MO_DS_BYTES; s_laneBytes = lane; }
	} else
		free(p);
#ifdef DIIS_AUTO_PLAYLIST
	moRequest(DIIS_MEMOPT & ~MO_L2FETCH64);
#else
	moRequest(DIIS_MEMOPT);
#endif
}

u8 *moDsMem() { return s_ds; }

u8 *moLaneMem() { return s_lane; }

u32 moLaneBytes() { return s_laneBytes; }

u8 *moMem2(u32 bytes)
{
#ifdef HW_RVL
	if ((u32)sbrk(0) < 0x90000000u) {   // malloc starts on arena 2 later, behind this
		u32 level;
		_CPU_ISR_Disable(level);
		const u32 lo = ((u32)SYS_GetArena2Lo() + 31) & ~31u, hi = lo + ((bytes + 31) & ~31u);
		const bool ok = hi <= (u32)SYS_GetArena2Hi();
		if (ok) SYS_SetArena2Lo((void *)hi);
		_CPU_ISR_Restore(level);
		return ok ? (u8 *)lo : NULL;
	}
#endif
	return (u8 *)memalign(32, bytes);
}

bool moBootInfo(char *buf, int len)
{
	extern char __bss_end[];
	const bool ds = inMem1(MMU.MAIN_MEM, 0x400000) && inMem1(MMU.ARM9_ITCM, 0x8000) && inMem1(MMU.ARM9_DTCM, 0x4000);
	const bool x = inMem1(MEM_K1_TO_K0(xfb[0]), kXfbBytes / 2) && inMem1(MEM_K1_TO_K0(xfb[1]), kXfbBytes / 2);
	const bool lane = s_lane || !(DIIS_MEMOPT & MO_LANEMEM1);
	const bool ok = ds && x && lane && inMem1(__bss_end, 0);   // (__bss_end: the JIT's arenas and tables are static)
	snprintf(buf, len, "%s static_end=%08x main_ram=%08x itcm=%08x dtcm=%08x lane=%08x xfb=%08x,%08x spare=%d tail=%u",
	         ok ? "ok" : !ds ? "ERROR DS memory not in MEM1" : !x ? "ERROR XFB not in MEM1" : "ERROR no room for the lane",
	         (unsigned)(u32)__bss_end, (unsigned)(u32)MMU.MAIN_MEM, (unsigned)(u32)MMU.ARM9_ITCM, (unsigned)(u32)MMU.ARM9_DTCM,
	         (unsigned)(u32)s_lane, (unsigned)(u32)xfb[0], (unsigned)(u32)xfb[1], (int)s_spare, (unsigned)SYS_GetArena1Size());
	return ok;
}

void moRequest(u32 mask)
{
	mask &= MO_ALL;
#ifdef HW_RVL
	// Flushes MEM1 / MEM2 out of the caches, invalidates the L2 and sets HID4 with interrupts off.
	if ((mask & MO_L2FETCH64) && !(g_memOpt & MO_L2FETCH64)) L2Enhance();
#endif
	g_memOpt = mask | (g_memOpt & MO_L2FETCH64);
	g_moLanePf = (mask & MO_LANEPF) ? MO_LANEPF_DIST : 0;
}
