/****************************************************************************
 * DiiS - mem_opt.cpp   (see mem_opt.h)
 ***************************************************************************/
#include "mem_opt.h"
#include <ogc/cache.h>
#include <malloc.h>
#include <stdlib.h>
#include <unistd.h>

u32 g_memOpt = 0;
u32 g_moLanePf = 0;

#ifdef MO_MEM1_RESERVE
static const u32 kMem1End = 0x81800000u;
static const u32 kSlotBytes = 344 * 1024;   // 12288 lane vertices (20 B) + 2048 runs (52 B)
static u8 *s_mem1;
#endif

void moReserveMem1()
{
#ifdef MO_MEM1_RESERVE
	if (s_mem1) return;
	// Newlib's malloc asks sbrk for a whole request even when its free top chunk (here ~64 KB of
	// alignment slack behind main RAM) covers part of it, and a request past MEM1's end moves sbrk
	// to MEM2 for good. So: take what fits in front of the end, then grow it into the top chunk.
	const u32 want = 2 * kSlotBytes + 32, brk = (u32)sbrk(0);
	if (brk < 0x80000000u || brk + 16384 > kMem1End) return;
	const u32 fits = kMem1End - brk - 8192;
	u8 *p = (u8 *)malloc(want < fits ? want : fits);
	if (p && want > fits) {
		const u32 top = (u32)mallinfo().keepcost;
		u8 *const q = fits + top >= want + 64 ? (u8 *)realloc(p, want) : NULL;
		if (!q) { free(p); return; }
		p = q;
	}
	if (p && (u32)p + want > kMem1End) { free(p); p = NULL; }
	if (p) { s_mem1 = (u8 *)(((u32)p + 31) & ~31u); }
#endif
}

u8 *moMem1(int slot, u32 bytes)
{
#ifdef MO_MEM1_RESERVE
	if (s_mem1 && slot < 2 && bytes <= kSlotBytes) return s_mem1 + slot * kSlotBytes;
#endif
	(void)slot; (void)bytes;
	return NULL;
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
