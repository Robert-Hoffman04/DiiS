/****************************************************************************
 * DiiS JIT
 *
 * jit_store.cpp -- see jit_store.h
 *
 * One ring of records of whole words; a new record overwrites the oldest ones.
 * A record: StoreRec, the guest bytes the block was compiled from, the positions of
 * the branches that leave the block, the code as compiled (a branch that chaining has
 * patched goes back to the linker stub). Those branches all go to the stubs at the arena's start and are kept
 * as offsets from there. Several versions of one address can be present (overlays).
 ***************************************************************************/

#include "jit_store.h"
#include "jit_trace.h"

#if defined(DIIS_JIT)

#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <gccore.h>
#include <ogc/cache.h>
#include "../MMU.h"
#include "../perf_run.h"
#include "../gx/gx_rendermode.h"
#include "../gx/gx_hires.h"

struct StoreRec {
	u32 key;            // pc | thumb
	u32 next;           // hash chain: record position + 1
	u16 insns, guestWords, relocs, words;
	u32 size() const { return sizeof(StoreRec) / 4 + guestWords + (relocs + 1) / 2 + words; }
};

static const u32 kBuckets = 16384;
static u32* s_mem;            // the hash heads, then the ring
static u32* s_ring;
static u32  s_cap;            // in words, like everything below
static u32  s_head, s_tail;   // next record / oldest record
static u32  s_end;            // where the older lap ends, once wrapped
static bool s_wrapped, s_tried;
static u32  s_gen;

static inline StoreRec* rec(u32 at) { return (StoreRec*)(s_ring + at); }
static inline u32* bucket(u32 key)  { return &s_mem[(key * JIT_HASH_GOLDEN) >> 18]; }   // 14 bits

u32 jitStoreGeneration() { return s_mem ? s_gen : 0; }

void jitStoreEmpty()
{
	if (!s_mem) return;
	s_gen = s_gen % 7 + 1;
	memset(s_mem, 0, kBuckets * 4);
	s_head = s_tail = s_end = 0;
	s_wrapped = false;
}

void jitStoreClose()
{
	free(s_mem);
	s_mem = nullptr;
	s_tried = false;
}

void jitStoreOpen()
{
	if (s_tried) return;
	s_tried = true;
	if (gxOldDraws() & kGxOldJitStore) return;
	const s32 room = (s32)SYS_GetArena2Size() + mallinfo().fordblks - JIT_STORE_KEEP - (s32)gxHiRoom();
	for (s32 bytes = room < JIT_STORE_MAX ? room & ~0xFFFF : JIT_STORE_MAX; bytes >= JIT_STORE_MIN; bytes -= 1024 * 1024) {
		s_mem = (u32*)memalign(32, bytes);
		if (!s_mem) continue;      // (in pieces)
		s_ring = s_mem + kBuckets;
		s_cap  = (u32)bytes / 4 - kBuckets;
		jitStoreEmpty();
		return;
	}
}

// Room for a record of n words at the ring's head; the oldest ones make way.
static StoreRec* take(u32 n)
{
	for (;;) {
		if (!s_wrapped) {
			if (s_head + n <= s_cap) break;
			s_end = s_head;
			s_head = 0;
			s_wrapped = true;
		}
		if (s_head + n <= s_tail) break;
		const StoreRec* r = rec(s_tail);
		u32* link = bucket(r->key);
		while (*link != s_tail + 1) link = &rec(*link - 1)->next;
		*link = r->next;
		s_tail += r->size();
		if (s_tail >= s_end) { s_tail = 0; s_wrapped = false; }
	}
	StoreRec* r = rec(s_head);
	s_head += n;
	return r;
}

// The host's copy of the guest code [pc, pc + bytes), or null: only main RAM and ITCM.
static const u8* guestCode(u32 pc, u32 bytes)
{
	const bool main = (pc & 0x0F000000u) == 0x02000000u;
	if (!main && pc >= 0x02000000u) return nullptr;
	const u32 mask = main ? _MMU_MAIN_MEM_MASK : 0x7FFFu, at = pc & mask;
	return at + bytes - 1 <= mask ? (main ? MMU.MAIN_MEM : MMU.ARM9_ITCM) + at : nullptr;
}

void jitStoreSave(const JITCache& cache, u32 pc, bool thumb, u32 insns, const u32* code, u32 words)
{
	if (!s_mem || (pc & (thumb ? 1 : 3))) return;
	const u32 bytes = insns * (thumb ? 2 : 4);
	const u8* const guest = guestCode(pc, bytes);
	if (!guest) return;

	static u16 rel[128];
	u32 nRel = 0;
	const u32 base = (u32)cache.linkerStubAddress;
	for (u32 i = 0; i < words; i++) {
		const u32 op = code[i] >> 26;
		if (op != 18 && op != 16) continue;                                    // b, bc (guest addresses behind a bl never look like one)
		const s32 ofs = op == 18 ? (s32)(code[i] << 6) >> 6 & ~3 : (s32)(s16)(code[i] & 0xFFFC);
		if ((u32)((s32)i + ofs / 4) < words) continue;
		if (op != 18 || (code[i] & 2) || nRel == 128) return;
		const u32 to = (u32)(code + i) + ofs - base;
		if (to >= cache.stubBytes && ((code[i] & 1) || to >= JIT_ARENA_SIZE_ARM9)) return;
		rel[nRel++] = i;
	}

	const u32 guestWords = (bytes + 3) / 4;
	StoreRec* const r = take(sizeof(StoreRec) / 4 + guestWords + (nRel + 1) / 2 + words);
	r->key = pc | (thumb ? 1 : 0);
	r->insns = insns;
	r->guestWords = guestWords;
	r->relocs = nRel;
	r->words = words;
	u32* p = (u32*)(r + 1);
	memcpy(p, guest, bytes);              p += guestWords;
	memcpy(p, rel, nRel * sizeof(u16));   p += (nRel + 1) / 2;
	memcpy(p, code, words * 4);
	for (u32 k = 0; k < nRel; k++) {
		const u32 i = rel[k];
		const u32 to = ((u32)(code + i) + code[i] - base) & 0x03FFFFFCu;
		p[i] = to < cache.stubBytes ? (code[i] & 0xFC000003u) | to : (u32)PPC_BL(0);   // (chained to a block: the linker stub again)
	}
	u32* const head = bucket(r->key);
	r->next = *head;
	*head = (u32)((u32*)r - s_ring) + 1;
}

BasicBlock* jitStoreLoad(JITCache& cache, u32 pc, bool thumb)
{
	if (!s_mem || (pc & (thumb ? 1 : 3))) return nullptr;
	const u32 most = (JIT_BLOCK_RESERVE_WORDS * 4 + 31) & ~31u;
	cache.allocateJITMemory(most);   // now, not below: it may save old blocks over the record found
	cache.rewindJITMemory(most);
	const u32 key = pc | (thumb ? 1 : 0);
	for (u32 at = *bucket(key); at; at = rec(at - 1)->next) {
		const StoreRec* const r = rec(at - 1);
		if (r->key != key) continue;
		const u32 bytes = r->insns * (thumb ? 2 : 4);
		const u32* p = (const u32*)(r + 1);
		if (memcmp(p, guestCode(pc, bytes), bytes)) continue;
		p += r->guestWords;
		const u16* const rel = (const u16*)p;
		p += (r->relocs + 1) / 2;

		u32* const code = cache.allocateJITMemory(r->words * 4);
		const u32 base = (u32)cache.linkerStubAddress, n = r->words * 4;
		for (u32 o = 0; o < n; o += 32) __asm__ volatile("dcbz 0,%0" : : "r"((u8*)code + o) : "memory");   // (whole lines, all written)
		memcpy(code, p, n);
		for (u32 k = 0; k < r->relocs; k++) {
			const u32 i = rel[k];
			code[i] = (code[i] & 0xFC000003u) | ((base + (code[i] & 0x03FFFFFCu) - (u32)(code + i)) & 0x03FFFFFCu);
		}
		DCStoreRange(code, n);
		ICInvalidateRange(code, n);
#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)
		cache.profStats.restored++;
#endif
#ifdef DIIS_PERFRUN
		prJitRestored(&cache == &jitCacheArm9 ? 0 : 1);
#endif
		return cache.registerBlock(pc, r->insns, (JITBlockFunc)code, thumb);
	}
	return nullptr;
}

#endif // DIIS_JIT
