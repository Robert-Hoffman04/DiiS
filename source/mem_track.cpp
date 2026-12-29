/****************************************************************************
 * DiiS - mem_track.cpp   (see mem_track.h)
 ***************************************************************************/
#include "mem_track.h"
#include "MMU.h"
#include "NDSSystem.h"
#include <gccore.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <reent.h>
#ifdef DIIS_JIT
#include "jit/jit_store.h"
#endif

void (*g_memReleasedHook)() = NULL;

void memFreeInfo(u32 *freeBytes, u32 *largest)
{
	*freeBytes = SYS_GetArena2Size() + (u32)mallinfo().fordblks;
	u32 lo = 0, hi = *freeBytes + 1;   // lo fits, hi does not
	while (hi - lo > 4096) {
		const u32 mid = lo + (hi - lo) / 2;
		void *volatile p = malloc(mid);   // (volatile: or GCC drops the pair)
		free(p);
		if (p) lo = mid; else hi = mid;
	}
	*largest = lo;
}

bool memMakeRoom(u32 freeBytes, u32 largest)
{
	u32 fr, big;
	memFreeInfo(&fr, &big);
	if (fr >= freeBytes && big >= largest) return true;
#ifdef DIIS_JIT
	jitStoreClose();   // (only speed: it opens again, as large as there is room then, when the arena is full)
	memFreeInfo(&fr, &big);
#endif
	return fr >= freeBytes && big >= largest;
}

extern "C" void __malloc_lock(struct _reent *);
extern "C" void __malloc_unlock(struct _reent *);

// newlib's chunks lie one after the other: the size at p - 4 with the bit "the one before is in use", the memory at p.
void memHeapMap(void (*out)(const char *fmt, ...))
{
	struct Run { u32 first, last, blocks, bytes, free; } run[40];   // blocks in use, then a free piece
	int n = 0;
	const u32 rom = (u32)gameInfo.romdata, from = rom >= 0x90000000u ? rom : (u32)MMU.ARM9_REG;   // the first game's first block, kept for good
	if (from < 0x90000000u) return;
	memset(run, 0, sizeof(run));
	__malloc_lock(_REENT);
	const u32 end = (u32)sbrk(0);
	u32 p = from;
	while (p < end && n < 40) {
		const u32 size = *(u32 *)(p - 4) & ~3u;
		if (size < 16) break;   // (a fence: something else took memory from the arena behind it)
		const u32 next = p + size;
		const bool top = next + 8 >= end;
		Run &r = run[n];
		if (!top && (*(u32 *)(next - 4) & 1)) {
			if (!r.blocks) r.first = p;
			r.last = p; ++r.blocks; r.bytes += size;
		} else if (top || size >= 64 * 1024) {
			r.free = size + (top ? SYS_GetArena2Size() : 0);
			++n;
		}
		p = next;
		if (top) break;
	}
	__malloc_unlock(_REENT);
	out("HEAP from %08x, read to %08x of %08x", (unsigned)from, (unsigned)p, (unsigned)end);
	for (int i = 0; i < n; ++i) {
		const Run &r = run[i];
		out("HEAP %u blocks in use, %u bytes, then %u free", (unsigned)r.blocks, (unsigned)r.bytes, (unsigned)r.free);
		for (int k = 0; k < (r.blocks > 1 ? 2 : (int)r.blocks); ++k) {
			const u32 *const w = (const u32 *)(k ? r.last : r.first);
			out("HEAP   %s %08x size %u: %08x %08x %08x %08x", k ? "last " : "first", (unsigned)(u32)w, (unsigned)(w[-1] & ~3u), (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3]);
		}
	}
}

#ifdef DIIS_MEMTRACK
#include <ogc/machine/processor.h>
#include <algorithm>

static const u32 MT_SLOTS = 1u << 15;   // open addressing, keyed by the block's address
struct MtRec { void *p; u32 size, ra[3]; };
static MtRec *s_mt;
static u32 s_mtLost;   // blocks the full table could not take

extern "C" {
void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t m);
void *__real_realloc(void *p, size_t n);
void *__real_memalign(size_t a, size_t n);
void __real_free(void *p);
}

static u32 mtHash(void *p) { return ((u32)p >> 3) * 2654435761u >> (32 - 15); }

// The callers of the wrapper's caller chain: every EABI frame keeps its caller's return address
// at 4(back chain).
static __attribute__((noinline)) void mtAdd(void *p, u32 size, u32 ra0, u32 *fp)
{
	if (!p) return;
	u32 level;
	_CPU_ISR_Disable(level);
	if (!s_mt) s_mt = (MtRec *)__real_calloc(MT_SLOTS, sizeof(MtRec));
	u32 i = mtHash(p), n = 0;
	while (s_mt && s_mt[i].p && n < MT_SLOTS) { i = (i + 1) & (MT_SLOTS - 1); ++n; }
	if (!s_mt || n == MT_SLOTS) ++s_mtLost;
	else {
		MtRec &r = s_mt[i];
		r.p = p; r.size = size; r.ra[0] = ra0; r.ra[1] = r.ra[2] = 0;
		fp = (u32 *)fp[0];   // the wrapper's caller's frame
		for (int k = 1; k < 3 && fp && fp[0] > (u32)fp; ++k) { fp = (u32 *)fp[0]; r.ra[k] = fp[1]; }
	}
	_CPU_ISR_Restore(level);
}

static void mtDel(void *p)
{
	if (!p || !s_mt) return;
	u32 level;
	_CPU_ISR_Disable(level);
	u32 i = mtHash(p), n = 0;
	while (s_mt[i].p && s_mt[i].p != p && n < MT_SLOTS) { i = (i + 1) & (MT_SLOTS - 1); ++n; }
	if (s_mt[i].p == p) {
		// Backward-shift deletion: keeps every probe chain unbroken without tombstones.
		for (u32 j = i;;) {
			j = (j + 1) & (MT_SLOTS - 1);
			if (!s_mt[j].p) break;
			const u32 h = mtHash(s_mt[j].p);
			if (((j - h) & (MT_SLOTS - 1)) >= ((j - i) & (MT_SLOTS - 1))) { s_mt[i] = s_mt[j]; i = j; }
		}
		s_mt[i].p = NULL;
	}
	_CPU_ISR_Restore(level);
}

#define MT_RA ((u32)__builtin_return_address(0))
#define MT_FP ((u32 *)__builtin_frame_address(0))
extern "C" {
void *__wrap_malloc(size_t n) { void *p = __real_malloc(n); mtAdd(p, n, MT_RA, MT_FP); return p; }
void *__wrap_calloc(size_t n, size_t m) { void *p = __real_calloc(n, m); mtAdd(p, n * m, MT_RA, MT_FP); return p; }
void *__wrap_memalign(size_t a, size_t n) { void *p = __real_memalign(a, n); mtAdd(p, n, MT_RA, MT_FP); return p; }
void *__wrap_realloc(void *o, size_t n)
{
	void *p = __real_realloc(o, n);
	if (p || !n) mtDel(o);
	mtAdd(p, n, MT_RA, MT_FP);
	return p;
}
void __wrap_free(void *p) { mtDel(p); __real_free(p); }
}

void memTrackDump(FILE *f, u32 minBytes)
{
	static struct Sum { u32 ra[3], bytes, n, lo, hi; } sum[512];
	int ns = 0;
	u32 total = 0, blocks = 0;
	for (u32 i = 0; s_mt && i < MT_SLOTS; ++i) {
		const MtRec r = s_mt[i];
		if (!r.p) continue;
		total += r.size; ++blocks;
		int k = 0;
		while (k < ns && memcmp(sum[k].ra, r.ra, sizeof(r.ra))) ++k;
		if (k == 512) continue;
		if (k == ns) { memcpy(sum[k].ra, r.ra, sizeof(r.ra)); sum[k].bytes = sum[k].n = 0; sum[k].lo = 0xFFFFFFFFu; sum[k].hi = 0; ++ns; }
		sum[k].bytes += r.size; ++sum[k].n;
		if ((u32)r.p < sum[k].lo) sum[k].lo = (u32)r.p;
		if ((u32)r.p > sum[k].hi) sum[k].hi = (u32)r.p;
	}
	// The highest blocks one by one: a small survivor up there is what cuts the free memory in two.
	for (u32 k = 0, below = 0xFFFFFFFFu; k < 64; ++k) {
		MtRec m = {};
		for (u32 i = 0; s_mt && i < MT_SLOTS; ++i)
			if ((u32)s_mt[i].p < below && s_mt[i].p > m.p) m = s_mt[i];
		if (!m.p) break;
		below = (u32)m.p;
		fprintf(f, "%9u top    %08x..%08x %08x %08x %08x\n", (unsigned)m.size, (unsigned)below, (unsigned)below, (unsigned)m.ra[0], (unsigned)m.ra[1], (unsigned)m.ra[2]);
	}
	std::sort(sum, sum + ns, [](const Sum &a, const Sum &b) { return a.bytes > b.bytes; });
	fprintf(f, "live %u bytes, %u blocks, lost %u\n", (unsigned)total, (unsigned)blocks, (unsigned)s_mtLost);
	for (int k = 0; k < ns && sum[k].bytes >= minBytes; ++k)
		fprintf(f, "%9u n=%-4u %08x..%08x %08x %08x %08x\n", (unsigned)sum[k].bytes, (unsigned)sum[k].n, (unsigned)sum[k].lo,
		        (unsigned)sum[k].hi, (unsigned)sum[k].ra[0], (unsigned)sum[k].ra[1], (unsigned)sum[k].ra[2]);
}
#endif
