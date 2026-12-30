/****************************************************************************
 * Visual Boy Advance GX
 *
 * Daryl Borth 2026
 *
 * JITCache.cpp
 *
 * Implements the JITCache class: the 8MB bump-allocated code arena, the
 * 65536-bucket direct-mapped (no-chaining, colliding-block-evicts) block
 * hash table, and the self-modifying inline-cache "linker stub" that makes
 * block chaining possible.
 *
 *   - allocateJITMemory()/rewindJITMemory(): the raw 32-byte-aligned bump
 *     allocator backing the arena; rewind reclaims a block's unused
 *     worst-case reservation after compilation finishes.
 *   - registerBlock(): installs a freshly compiled (or intentionally
 *     null/"don't JIT this") block into its hash bucket, evicting whatever
 *     was there before and carefully unlinking the evicted block from the
 *     SMC registry first so no dangling pointer is left behind.
 *   - flushCache(): resets the arena and block table, and re-emits the
 *     shared self-modifying linker stub fresh into the arena's start --
 *     every JIT exit branches into this one stub, which re-derives the
 *     hash bucket for the target PC and either patches the caller's branch
 *     directly to the target block (cache hit) or falls through to
 *     ExecuteJITTrace_Return (miss or fallback stub).
 *   - invalidateSMCTarget(): the self-modifying-code guard. Given a write's
 *     target address, walks the intrusive per-page SMC registry
 *     (smcRegistry[]/smcPageFlags[]) for every 1KB page the write could
 *     have touched, and for any block whose instruction range overlaps the
 *     write, surgically patches that block's first native instruction into
 *     an unconditional branch back to the C++ handler and marks it dead �
 *     ensuring the *next* execution attempt (not the current one, which
 *     may already be mid-flight) safely bails instead of running stale
 *     compiled code. Every write path in the emulator (interpreter, DMA,
 *     BIOS-HLE, and the JIT's own inline SMC guards) must route through
 *     this to stay correct.
 ***************************************************************************/

// DiiS port: vendored from VBA-GX (jit/upstream/PROVENANCE.md).
// P0: retargeted includes + build guard. Body unchanged.
#include "jit.h"
#include "jit_store.h"

#if defined(DIIS_JIT)

#include <malloc.h>
#include <ogc/cache.h>
#include "../perf_run.h"
#if defined(DIIS_JIT_TRACE_FIRST) || defined(DIIS_ARM_TIME_SPLIT)
#include <stdio.h>
#endif
#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)
#include <stdlib.h>   // §3.3: installFrame[] shadow array (calloc/free)
#endif

JITCache jitCacheArm7;
JITCache jitCacheArm9;

void jitInvalidateSMC(u32 addr, u32 bytes)
{
	jitCacheArm7.invalidateSMCTarget(addr, bytes);
	jitCacheArm9.invalidateSMCTarget(addr, bytes);
}

void jitFlushAllCaches()
{
	jitCacheArm7.flushCache();
	jitCacheArm9.flushCache();
}

// P5 diagnostic: how often invalidateSMCTarget() is actually called (every
// hooked write to bank 2/3, from any of the P4 call sites -- ARM7/ARM9/DMA)
// vs. how often it actually kills a still-live registered block. Decoupled
// from jit_exec.cpp's own dispatch-count-gated report because most of these
// calls come from ARM9/interpreter write paths that never touch jitRunArm7()
// at all, so g_jitAttempts can stay near zero while this is churning.
u64 g_jitSmcChecks = 0;
u64 g_jitSmcKills  = 0;
u32  g_jitFbPC  = 0;
bool g_jitFbHit = false;

JITCache::JITCache() {
	jitArena = nullptr;
	blockTable = nullptr;
	smcRegistry = nullptr;
	smcPageFlags = nullptr;
	linkerStubAddress = nullptr;
	linkerReturnAddress = nullptr;
	linkerMissAddress = nullptr;
	linkerStubDynamicThumbAddress = nullptr;
	linkerStubDynamicArmAddress = nullptr;
	linkerStubDynamicThumbR12Address = nullptr;
	linkerStubDynamicArmR12Address = nullptr;
	smcTailAddress = nullptr;
	yieldTailAddress = nullptr;
	thunkProfile = nullptr;
	memset(memThunk, 0, sizeof memThunk);
	thunkWords = 0;
	stubBytes = 0;
	arenaOffset = 0;
	arenaSize = 0;
	isInitialized = false;
	smcBankMask = 0;
	memset(smcMirror, 0, sizeof smcMirror);
	smcMirrorCount = 0;
	memset(&chains, 0, sizeof chains);
	arenaLive = 0;
	nextPiece = 0;
	memset(pieceFirst, 0, sizeof pieceFirst);
	memset(evicted, 0, sizeof evicted);
	nextEvicted = 0;
#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)
	installFrame = nullptr;
	installSeq = 0;
	arenaPeak = 0;
	arenaPeakEver = 0;
	lastHeuristic = 0;
	memset(&profStats, 0, sizeof profStats);
#ifdef JIT_HASH_HISTO
	bucketEvict = nullptr;
	samePCEvict = 0;
#endif
#endif
}

JITCache::~JITCache() {
    destroy();
}

void JITCache::initialize(u32* arenaPtr, size_t arenaBytes, BasicBlock* blockPtr,
                          BasicBlock** smcRegPtr, u8* smcFlagsPtr, u32 trackedBankMask) {
	if (isInitialized) return;

	jitArena = arenaPtr;
	arenaSize = arenaBytes;
	blockTable = blockPtr;
	smcRegistry = smcRegPtr;
	smcPageFlags = smcFlagsPtr;
	smcBankMask = trackedBankMask;
	arenaOffset = 0;
#if JIT_ARENA_PIECES
	if (this == &jitCacheArm9) chains.log = (u32*)memalign(32, JIT_CHAINS_MAX * 4);   // (without it: whole flushes)
#endif
#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)
	if (!installFrame)
		installFrame = (u32*)calloc(BLOCK_TABLE_SLOTS, sizeof(u32));
#ifdef JIT_HASH_HISTO
	if (!bucketEvict)
		bucketEvict = (u16*)calloc(HASH_TABLE_SIZE, sizeof(u16));
#endif
	installSeq = 0;
	arenaPeak = 0;
	arenaPeakEver = 0;
	lastHeuristic = 0;
	memset(&profStats, 0, sizeof profStats);
#endif
	flushCache();
	isInitialized = true;
}

void JITCache::destroy() {
	jitArena = nullptr;
	blockTable = nullptr;
	smcRegistry = nullptr;
	smcPageFlags = nullptr;
	arenaOffset = 0;
	arenaSize = 0;
	isInitialized = false;
	free(chains.log);
	memset(&chains, 0, sizeof chains);
#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)
	free(installFrame);
	installFrame = nullptr;
#ifdef JIT_HASH_HISTO
	free(bucketEvict);
	bucketEvict = nullptr;
#endif
#endif
}

u32* JITCache::allocateJITMemory(size_t numBytes) {
	numBytes = (numBytes + 31) & ~31;

	// If this allocation exceeds this cache's arena, start over at its beginning
	if (arenaOffset + numBytes > arenaSize) {
#if JIT_STORE
		if (this == &jitCacheArm9) jitStoreOpen();
#endif
		if (chains.log && chains.at != chains.end) {
			if (arenaOffset < arenaSize) jitArena[arenaOffset / 4 - 1] = 0;   // no block follows
			arenaOffset = arenaLive = stubBytes;
			nextPiece = pieceOf(stubBytes);
		} else flushCache(true);
	}
	while (arenaOffset + numBytes > arenaLive) dropPiece();

	// Grab the current pointer and bump the offset
	u32* allocatedPtr = (u32*)((u8*)jitArena + arenaOffset);
	arenaOffset += numBytes;
	return allocatedPtr;
}

void JITCache::rewindJITMemory(size_t numBytes) {
	// The caller strictly calculates a 32-byte aligned rewind size
	// Wind back the offset to recover unused memory (e.g., from bailing out)
	if (arenaOffset >= numBytes) {
		arenaOffset -= numBytes;
	} else {
		arenaOffset = 0; // Fallback underflow protection
	}
}

// Takes a block out of the SMC registry; before its slot changes.
void JITCache::smcUnlink(BasicBlock* block)
{
	const u32 pc = block->startPC;
	if (!smcTrackedBank((pc >> 24) & 0xFF)) return;
	const u32 page = (smcCanon(pc) >> 10) & 0xFFFF;
	BasicBlock** link = &smcRegistry[page];
	while (*link && *link != block) link = &(*link)->nextSMC;
	if (*link) *link = block->nextSMC;
	if (smcRegistry[page] == nullptr) smcSetPage(pc, false);   // the page's last one
	smcSetTail(pc, block->byteLength(), false);
}

// Gives up the next piece of the arena: its blocks leave the tables, and the branches
// chained to them go back to the linker stub. No compiled code is running: only the
// dispatcher allocates.
void JITCache::dropPiece()
{
	const u32 piece = nextPiece++;
#ifdef DIIS_PERFRUN
	prJitPiece();
#endif
#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)
	profStats.pieces++;
	if (chains.at - chains.log > (s32)profStats.chainsPeak) profStats.chainsPeak = chains.at - chains.log;
#endif
	size_t end = ((((u32)jitArena >> JIT_PIECE_SHIFT) + piece + 1) << JIT_PIECE_SHIFT) - (u32)jitArena;
	if (end > arenaSize) end = arenaSize;

	for (u32 at = pieceFirst[piece]; at && at < end; ) {
		u32* const code = jitArena + at / 4;
		const u32 head = code[-1], bytes = ((head >> 17) & 0xFFF) * 32;
		if (!bytes) break;
		BasicBlock* const b = &blockTable[head & (BLOCK_TABLE_SLOTS - 1)];
		if ((u32*)b->execute == code) {
#if JIT_STORE
			if (head >> 29 != jitStoreGeneration())   // compiled before there was a store
				jitStoreSave(*this, b->startPC, b->thumbCompiled(), b->insnCount(), code, bytes / 4 - 1);
#endif
			smcUnlink(b);
			b->execute = nullptr;   // a miss, as after a kill
			b->length  = 0;
		}
		at += bytes;
	}
	pieceFirst[piece] = 0;
	for (BasicBlock& b : evicted)
		if (b.execute && pieceOf((u32)b.execute - (u32)jitArena) == piece) { smcUnlink(&b); b.execute = nullptr; }

	const u32 base = (u32)jitArena & ~0x01FFFFFFu;   // (the arena lies within 32 MB: MEM1)
	const u32 gone = ((u32)jitArena >> JIT_PIECE_SHIFT) + piece;
	u32* keep = chains.log;
	for (const u32* p = chains.log; p != chains.at; p++) {
		u32* const site = (u32*)(base | *p >> 7 & 0x01FFFFFCu);
		if ((u32)site >> JIT_PIECE_SHIFT == gone) continue;
		if (((*p ^ gone) & 0x7F) != 0) { *keep++ = *p; continue; }
		// Newer code may lie there by now: only a branch into the piece is undone.
		if ((*site & 0xFC000003u) != (18u << 26) || ((u32)site + ((s32)(*site << 6) >> 6)) >> JIT_PIECE_SHIFT != gone) continue;
		*site = PPC_BL((u32)linkerStubAddress - (u32)site);   // the target's PC still follows
		DCStoreRange(site, 4);
		ICInvalidateRange(site, 4);
	}
	chains.at = keep;
	arenaLive = end < arenaSize ? end - 32 : end;   // (the head word of a block at `end` lies in front of it)
}

BasicBlock* JITCache::registerBlock(u32 pc, u32 length, JITBlockFunc execute, bool thumb) {
	u32 set = jitHashPC(pc);
	u32 way0 = set * BLOCK_TABLE_WAYS, way1 = way0 + 1;
	length = (length & 0x7FFFFFFFu) | (thumb ? 0x80000000u : 0u);

	// 2-way slot pick: prefer a way that already holds this exact PC (an
	// ISA-mode flip or a plain recompile -- overwrite in place, no eviction),
	// then an untouched ("cold", length==0) way, else evict one of the two
	// live occupants. Eviction alternates ways via a free-running counter --
	// cheap round-robin, not true LRU, but with 3+ PCs contending for one set
	// it still lets each spend part of its time cached instead of one way
	// permanently starving the other (which "always evict way0" would do).
	static u32 s_evictRR = 0;
	u32 index;
	if      (blockTable[way0].startPC == pc)  index = way0;
	else if (blockTable[way1].startPC == pc)  index = way1;
	else if (blockTable[way0].length == 0)    index = way0;
	else if (blockTable[way1].length == 0)    index = way1;
	else                                       index = (s_evictRR++ & 1) ? way1 : way0;

#ifdef JIT_CORE_COST_HISTO
	{
		u32 n = length & 0x7FFFFFFFu;
		if (execute != nullptr) {
			ccRbCount++; ccRbInsnSum += n;
			ccRbBucket[ n <= 1 ? 0 : n <= 4 ? 1 : n <= 8 ? 2 : n <= 16 ? 3 : 4 ]++;
			if (thumb) ccRbThumb++;
		} else if (n == 1) {
			ccRbDontJit++;    // deliberate "don't JIT" fallback marker
		}
	}
#endif

	u32 evictedPC = blockTable[index].startPC;
	PROFILER_CACHE_EVICT(evictedPC, pc, index);

	BasicBlock* block = &blockTable[index];

	// The outgoing block stays in the SMC registry: chained branches still lead to it.
	if (block->execute != nullptr && block->length > 0 && smcTrackedBank((block->startPC >> 24) & 0xFF)) {
		BasicBlock* const old = &evicted[nextEvicted++ % JIT_EVICTED_MAX];
		if (old->execute) { smcUnlink(old); killBlock(old); }
		BasicBlock** link = &smcRegistry[(smcCanon(block->startPC) >> 10) & 0xFFFF];
		while (*link && *link != block) link = &(*link)->nextSMC;
		*old = *block;
		if (*link) *link = old;
	}

	block->startPC = pc;
	block->length = length;
	block->execute = execute;
	block->nextSMC = nullptr;
#ifdef DIIS_PERFRUN
	prJitBlock((const void*)execute, pc, length, this == &jitCacheArm9 ? 0 : 1);
#endif

	if (chains.log && execute != nullptr) {   // its head word; the last word allocated is the next block's
		const u32 at = (u32)execute - (u32)jitArena, piece = pieceOf(at);
		if (!pieceFirst[piece]) pieceFirst[piece] = at;
		jitArena[at / 4 - 1] = index | (arenaOffset - at) / 32 << 17
#if JIT_STORE
			| jitStoreGeneration() << 29
#endif
			;
	}

	// Register with SMC tracker
	if (execute != nullptr && length > 0) {
		u8 bank = (pc >> 24) & 0xFF;
		if (smcTrackedBank(bank)) {
			const u32 canon = smcCanon(pc);
			const u32 startPage = (canon >> 10) & 0xFFFF;
			if (smcRegistry[startPage] == nullptr || !(smcPageFlags[(pc >> 10) & 0xFFFF] & SMC_PAGE_CODE)) smcSetPage(pc, true);
			// Intrusively push block to registry head
			block->nextSMC = smcRegistry[startPage];
			smcRegistry[startPage] = block;
			smcSetTail(pc, block->byteLength(), true);
		}
	}

	JIT_LOG_CACHE_EVENT(index, pc, evictedPC, arenaOffset, arenaOffset);
	return block;
}

// A4-P5: emit one guarded dynamic-dispatch stub (see jit_cache.h). Same hash
// calc as the static linker stub's steps 1-3 (must match getBlock() exactly),
// plus an extra mode-bit compare, no self-patching, no BL/mflr trick -- every
// visit re-does the lookup fresh since the call site's target genuinely
// varies. `expectThumb` picks which way the mode-bit check must go; the caller
// (emitDynamicExit) already knows this at compile time for every exit site, so
// there is no runtime mode test here, just two fixed-expectation stub bodies.
static u32* emitDynamicLinkerStub(u32*& emitPtr, BasicBlock* blockTable,
                                   u32 maskBegin, u32* linkerMissAddress,
                                   bool expectThumb, u32*& entryR12)
{
	// Task jit-exitaddi: the pipeline-PC write every dynamic exit used to emit
	// inline lives here now. entryR12 = `mr r4,r12` falling into entry.
	entryR12 = emitPtr;
	*emitPtr++ = PPC_OR(PPC_R4, PPC_R12, PPC_R12);
	u32* entry = emitPtr;
	*emitPtr++ = PPC_ADDI(PPC_R29, PPC_R4, expectThumb ? 4 : 8);

	*emitPtr++ = PPC_LIS(PPC_R10, (u32)blockTable >> 16);
	*emitPtr++ = PPC_ORI(PPC_R10, PPC_R10, (u32)blockTable & 0xFFFF);

	// jitHashPC(pc): (pc * golden) >> (32 - hashBits), pre-shifted by 5 to land
	// on way0 of the 32-byte 2-way SET -> RLWINM(x, 32-maskBegin, maskBegin, 26),
	// since maskBegin == 27 - hashBits (see flushCache()). -DJIT_HASH_MULHWU
	// swaps mullw (top bits of the low 32-bit product) for mulhwu (top 32 bits
	// of the full 64-bit product) -- must mirror jit_cache.h's jitHashPC()
	// exactly, same rlwinm extract either way.
	*emitPtr++ = PPC_LIS(PPC_R12, JIT_HASH_GOLDEN >> 16);
	*emitPtr++ = PPC_ORI(PPC_R12, PPC_R12, JIT_HASH_GOLDEN & 0xFFFF);
#ifdef JIT_HASH_MULHWU
	*emitPtr++ = PPC_MULHWU(PPC_R11, PPC_R4, PPC_R12);
#else
	*emitPtr++ = PPC_MULLW(PPC_R11, PPC_R4, PPC_R12);
#endif
	*emitPtr++ = PPC_RLWINM(PPC_R11, PPC_R11, 32 - maskBegin, maskBegin, 26);
	*emitPtr++ = PPC_ADD(PPC_R11, PPC_R10, PPC_R11);   // r11 = way0 address

	// Way0 guard chain. PC mismatch or mode mismatch both fall through to
	// tryWay1 (a mode mismatch here can legitimately mean "this PC's other
	// ISA variant lives in way1", e.g. an ARM<->THUMB flip at a shared
	// address -- letting both coexist is the whole point of 2-way here).
	// Guard 3 (execute==nullptr) is the one definitive miss: PC *and* mode
	// both matched, so this is the authoritative "don't JIT" answer for
	// (pc, expectThumb) and there is no reason to also check way1.
	*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 0);
	*emitPtr++ = PPC_CMPW(0, PPC_R12, PPC_R4);
	u32* missPc0 = emitPtr++;

	*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 4);              // length (thumb bit + count)
	*emitPtr++ = PPC_RLWINM(PPC_R12, PPC_R12, 1, 31, 31);   // isolate bit31 -> 0/1
	*emitPtr++ = PPC_CMPWI(0, PPC_R12, expectThumb ? 1 : 0);
	u32* missMode0 = emitPtr++;

	// hitBody: shared by a way0 hit and a way1 hit (tryWay1 branches back up
	// here once its own PC+mode checks pass) -- r11 points at whichever way
	// matched.
	u32* hitBody = emitPtr;

	*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 8);
	*emitPtr++ = PPC_CMPWI(0, PPC_R12, 0);
	u32* missExec = emitPtr++;

	// Hit: jump straight into the target block's arena code. r29/r4/flags/regs
	// were already set up by emitDynamicExit before branching here -- no
	// self-patch needed, this call site's target is data-dependent.
	*emitPtr++ = PPC_MTCTR(PPC_R12);
	*emitPtr++ = PPC_BCTR();

	// tryWay1: reached only on a way0 PC or mode miss. way1 is always
	// way0 + 16 (one BasicBlock).
	u32* tryWay1 = emitPtr;
	*emitPtr++ = PPC_ADDI(PPC_R11, PPC_R11, 16);
	*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 0);
	*emitPtr++ = PPC_CMPW(0, PPC_R12, PPC_R4);
	u32* missPc1 = emitPtr++;
	*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 4);
	*emitPtr++ = PPC_RLWINM(PPC_R12, PPC_R12, 1, 31, 31);
	*emitPtr++ = PPC_CMPWI(0, PPC_R12, expectThumb ? 1 : 0);
	u32* missMode1 = emitPtr++;
	*emitPtr++ = PPC_B((s32)((u8*)hitBody - (u8*)emitPtr));

	u32* fallback = emitPtr;
	*missPc0   = PPC_BNE((u32)((tryWay1 - missPc0) * 4));
	*missMode0 = PPC_BNE((u32)((tryWay1 - missMode0) * 4));
	*missExec  = PPC_BEQ((u32)((fallback - missExec) * 4));
	*missPc1   = PPC_BNE((u32)((fallback - missPc1) * 4));
	*missMode1 = PPC_BNE((u32)((fallback - missMode1) * 4));
	{ s32 o = (s32)((u8*)linkerMissAddress - (u8*)emitPtr); *emitPtr++ = PPC_B(o); }

	return entry;
}

#ifdef JIT_CODE_STATS
void jitCodeStatsOnFlush(const JITCache* cache);   // jit_trace.cpp
#endif
#ifdef JIT_ILINE_STATS
void jitIlineOnFlush(const JITCache* cache);       // jit_trace.cpp
#endif

void JITCache::flushCache(bool keepStore) {
	PROFILER_CACHE_FLUSH_START();
#ifdef JIT_CODE_STATS
	jitCodeStatsOnFlush(this);
#endif
#ifdef JIT_ILINE_STATS
	jitIlineOnFlush(this);
#endif
	JIT_LOG_CACHE_FLUSH();
#ifdef DIIS_PERFRUN
	prJitFlush(this == &jitCacheArm9 ? 0 : 1);
#endif
	g_jitFbHit = true;   // an interpreter fallback in flight must leave its block

	arenaOffset = 0;
	arenaLive = arenaSize;
	chains.at = chains.log;
	chains.end = chains.log ? chains.log + JIT_CHAINS_MAX : nullptr;
	memset(pieceFirst, 0, sizeof pieceFirst);
	memset(evicted, 0, sizeof evicted);

	// Defensive null-guards (matching the `if (jitArena)` below): flushCache()
	// is now also called from outside jit_trace.cpp's own lifecycle (P4 --
	// MMU_Reset()/savestate-load bulk memory overwrites), so it must tolerate
	// being invoked before initialize() has ever run.
	if (blockTable)   memset(blockTable, 0, BLOCK_TABLE_SLOTS * sizeof(BasicBlock));
	if (smcRegistry)  memset(smcRegistry, 0, SMC_MAP_SIZE * sizeof(BasicBlock*));
	if (smcPageFlags) { memset(smcPageFlags, 0, SMC_MAP_SIZE * sizeof(u8)); smcPageFlags[0] = SMC_PAGE_IO; }
	smcRebuildShared();

	if (jitArena) {
		u32* emitPtr = jitArena;
		linkerStubAddress = emitPtr;

		// 0. Every call site is `bl linkerStub ; .long targetPC`
		// (JitTraceCtx::emitChainTail()): the target PC is the word at LR, the
		// bl itself at LR - 4. r5 keeps LR for the patch in step 6.
		*emitPtr++ = PPC_MFLR(PPC_R5);
		*emitPtr++ = PPC_LWZ(PPC_R4, PPC_R5, 0);

		// 1. Load the Base Address of the blockTable struct array
		*emitPtr++ = PPC_LIS(PPC_R10, (u32)blockTable >> 16);
		*emitPtr++ = PPC_ORI(PPC_R10, PPC_R10, (u32)blockTable & 0xFFFF);

		// 2. Native Hash Calculation -- jitHashPC(pc): multiplicative
		//    (pc * JIT_HASH_GOLDEN) >> (32 - hashBits), then << 5 to land on
		//    way0 of the 32-byte 2-way SET (2 x 16-byte BasicBlock), folded
		//    into the one RLWINM. Way1 is way0 + 16 (see the tryWay1 probe
		//    below) -- jitHashPC() itself is unchanged, still a plain set index.
		u32 hashBits = __builtin_ctz(HASH_TABLE_SIZE); // 8192 = 13, 32768 = 15, 65536 = 16
		u32 maskBegin = 26 - hashBits + 1;            // == 27 - hashBits (stride 32 = 1<<5)

		*emitPtr++ = PPC_LIS(PPC_R12, JIT_HASH_GOLDEN >> 16);
		*emitPtr++ = PPC_ORI(PPC_R12, PPC_R12, JIT_HASH_GOLDEN & 0xFFFF);
#ifdef JIT_HASH_MULHWU
		*emitPtr++ = PPC_MULHWU(PPC_R11, PPC_R4, PPC_R12);
#else
		*emitPtr++ = PPC_MULLW(PPC_R11, PPC_R4, PPC_R12);
#endif
		*emitPtr++ = PPC_RLWINM(PPC_R11, PPC_R11, 32 - maskBegin, maskBegin, 26);
		*emitPtr++ = PPC_ADD(PPC_R11, PPC_R10, PPC_R11);   // r11 = way0 address

		// 3. Miss Guard 1 (way0): PC Collision Check -- on mismatch, probe
		// way1 (tryWay1 below) before giving up.
		*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 0);
		*emitPtr++ = PPC_CMPW(0, PPC_R12, PPC_R4);
		u32* branchToWay1 = emitPtr;
		*emitPtr++ = PPC_BNE(0);

		// hitBody: shared by a way0 hit and a way1 hit (tryWay1 branches back
		// up here once its own PC check passes) -- r11 already points at
		// whichever way matched.
		u32* hitBody = emitPtr;

		// 4. CACHE HIT: Extract Block execution address (execute is at offset 8)
		*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 8);

		// 5. Miss Guard 2: Hard Stop for Fallback Blocks (execute == nullptr).
		// PC matched at this way and it's a deliberate "don't JIT" marker --
		// definitive, no reason to also probe the other way.
		*emitPtr++ = PPC_CMPWI(0, PPC_R12, 0);
		u32* branchFailBlock = emitPtr;
		*emitPtr++ = PPC_BEQ(0);

		// .. nor a block of the other instruction set (r30 = CPSR, T is bit 5).
		*emitPtr++ = PPC_LWZ(PPC_R7, PPC_R11, 4);
		*emitPtr++ = PPC_RLWINM(PPC_R7, PPC_R7, 1, 31, 31);
		*emitPtr++ = PPC_RLWINM(PPC_R8, PPC_REG_FLAGS, 27, 31, 31);
		*emitPtr++ = PPC_CMPW(0, PPC_R7, PPC_R8);
		u32* branchMode = emitPtr++;

		// 6. DIRECT PATCHING (Only runs for valid, executable JIT blocks!)
		// The patch goes into chains.log, or is left out while that is full.
		u32* branchLogFull = nullptr;
		if (chains.log) {
			*emitPtr++ = PPC_LIS(PPC_R6, (u32)&chains >> 16);
			*emitPtr++ = PPC_ORI(PPC_R6, PPC_R6, (u32)&chains & 0xFFFF);
			*emitPtr++ = PPC_LWZ(PPC_R7, PPC_R6, 0);
			*emitPtr++ = PPC_LWZ(PPC_R8, PPC_R6, 4);
			*emitPtr++ = PPC_CMPW(0, PPC_R7, PPC_R8);
			branchLogFull = emitPtr++;
			*emitPtr++ = PPC_ADDI(PPC_R10, PPC_R5, -4);
			*emitPtr++ = PPC_RLWINM(PPC_R9, PPC_R10, 7, 0, 22);
			*emitPtr++ = PPC_RLWIMI(PPC_R9, PPC_R12, 32 - JIT_PIECE_SHIFT, 25, 31);
			*emitPtr++ = PPC_STW(PPC_R9, PPC_R7, 0);
			*emitPtr++ = PPC_ADDI(PPC_R7, PPC_R7, 4);
			*emitPtr++ = PPC_STW(PPC_R7, PPC_R6, 0);
		}
		*emitPtr++ = PPC_ADDI(PPC_R10, PPC_R5, -4);          // the bl site
		*emitPtr++ = PPC_SUBF(PPC_R11, PPC_R10, PPC_R12);
		*emitPtr++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 6, 29);
		*emitPtr++ = PPC_ORIS(PPC_R11, PPC_R11, 0x4800);
		*emitPtr++ = PPC_STW(PPC_R11, PPC_R10, 0);

		// 7. Flush Broadway CPU Cache
		*emitPtr++ = PPC_DCBST(0, PPC_R10);
		*emitPtr++ = PPC_SYNC();
		*emitPtr++ = PPC_ICBI(0, PPC_R10);
		*emitPtr++ = PPC_SYNC();
		*emitPtr++ = PPC_ISYNC();

		// 8. Execute Target Block
		if (branchLogFull) *branchLogFull = PPC_BEQ((u32)((emitPtr - branchLogFull) * 4));
		*emitPtr++ = PPC_MTCTR(PPC_R12);
		*emitPtr++ = PPC_BCTR();

		// tryWay1: way0 missed on PC. r11 still holds way0's address (the
		// patch/jump path above never survives to here on that route -- this
		// is only reached via branchToWay1, before r11 is repurposed as
		// scratch in step 6). way1 is always way0 + 16 (one BasicBlock).
		u32* tryWay1 = emitPtr;
		*emitPtr++ = PPC_ADDI(PPC_R11, PPC_R11, 16);
		*emitPtr++ = PPC_LWZ(PPC_R12, PPC_R11, 0);
		*emitPtr++ = PPC_CMPW(0, PPC_R12, PPC_R4);
		u32* branchMissWay1 = emitPtr;
		*emitPtr++ = PPC_BNE(0);
		*emitPtr++ = PPC_B((s32)((u8*)hitBody - (u8*)emitPtr));

		// 9. CACHE MISS / FALLBACK YIELD TARGET: tell C it was a miss (it goes on
		// in the same dispatch, jitRunRare()), then the plain return.
		u32* missTarget = emitPtr;
		linkerMissAddress = missTarget;

		// Correctly route code collisions and fail blocks out to the C++ handler
		*branchToWay1    = PPC_BNE((u32)((tryWay1 - branchToWay1) * 4));
		*branchFailBlock = PPC_BEQ((u32)((missTarget - branchFailBlock) * 4));
		*branchMode      = PPC_BNE((u32)((missTarget - branchMode) * 4));
		*branchMissWay1  = PPC_BNE((u32)((missTarget - branchMissWay1) * 4));

		*emitPtr++ = PPC_LWZ(PPC_R10, 1, 88);              // JITResult* out
		*emitPtr++ = PPC_LI(PPC_R11, JIT_HIT_MISS);
		*emitPtr++ = PPC_STW(PPC_R11, PPC_R10, 16);        // smcHit
		linkerReturnAddress = emitPtr;
		*emitPtr++ = PPC_LIS(PPC_R12, (u32)&ExecuteJITTrace_Return >> 16);
		*emitPtr++ = PPC_ORI(PPC_R12, PPC_R12, (u32)&ExecuteJITTrace_Return & 0xFFFF);
		*emitPtr++ = PPC_MTCTR(PPC_R12);
		*emitPtr++ = PPC_BCTR();

		// A4-P5: the two guarded dynamic-dispatch stubs, right after the
		// static one (same hash calc inputs still in scope: blockTable,
		// maskBegin, and linkerMissAddress above).
		linkerStubDynamicThumbAddress =
			emitDynamicLinkerStub(emitPtr, blockTable, maskBegin, linkerMissAddress, /*expectThumb=*/true,
			                      linkerStubDynamicThumbR12Address);
		linkerStubDynamicArmAddress =
			emitDynamicLinkerStub(emitPtr, blockTable, maskBegin, linkerMissAddress, /*expectThumb=*/false,
			                      linkerStubDynamicArmR12Address);
		jitEmitInterworkStubs(*this, emitPtr);

		// Shared SMC-bail and quota-yield tails (see jit_cache.h), then the
		// memory thunks.
		u32* const thunkStart = emitPtr;
		smcTailAddress = emitPtr;
		*emitPtr++ = PPC_LWZ(PPC_R10, 1, 88);              // JITResult* out
		*emitPtr++ = PPC_STW(PPC_R12, PPC_R10, 20);        // smcAddress = EA
		*emitPtr++ = PPC_LI(PPC_R11, 1);
		*emitPtr++ = PPC_STW(PPC_R11, PPC_R10, 12);        // bailedOut
		*emitPtr++ = PPC_STW(PPC_R11, PPC_R10, 16);        // smcHit
		*emitPtr = PPC_B((s32)((u8*)linkerReturnAddress - (u8*)emitPtr)); emitPtr++;
		yieldTailAddress = emitPtr;
		*emitPtr++ = PPC_LWZ(PPC_R10, 1, 88);              // JITResult* out
		*emitPtr++ = PPC_LI(PPC_R11, 1);
		*emitPtr++ = PPC_STW(PPC_R11, PPC_R10, 12);        // bailedOut
		*emitPtr = PPC_B((s32)((u8*)linkerReturnAddress - (u8*)emitPtr)); emitPtr++;
		if (thunkProfile) jitEmitMemThunks(*this, emitPtr);
		jitEmitFallbackThunks(*this, emitPtr);
		thunkWords = (u32)(emitPtr - thunkStart);

		arenaOffset = ((emitPtr - jitArena + (chains.log ? 1 : 0)) * sizeof(u32) + 31) & ~31;   // (+ the first block's head word)
		if (arenaOffset != stubBytes) keepStore = false;   // the stored code branches into these
		stubBytes = arenaOffset;

		// Flush the newly generated Linker Stub from D-Cache to I-Cache
		u32 stubSize = (u8*)emitPtr - (u8*)jitArena;
		DCStoreRange((void*)jitArena, stubSize);
		ICInvalidateRange((void*)jitArena, stubSize);
	}
#if JIT_STORE
	if (this == &jitCacheArm9 && !keepStore) jitStoreEmpty();
#endif
	PROFILER_CACHE_FLUSH_END();
}

// Every compiled block opens with the quota guard `cmpwi r3,N ; bge yieldStub`
// (JitTraceCtx::ensureArena(), after the optional JIT_CODE_STATS counter), and
// its yield stub sets r4 = startPC before the shared yield tail. Returns that
// stub, or nullptr if the guard is not found.
static u32* jitBlockYieldStub(u32* code)
{
	for (int i = 0; i < 8; i++) {
		if ((code[i] & 0xFFFF0000u) == (u32)PPC_CMPWI(0, PPC_R3, 0) &&
		    (code[i + 1] & 0xFFFF0003u) == (u32)PPC_BGE(0))
			return code + i + 1 + ((s32)(s16)(code[i + 1] & 0xFFFCu) >> 2);
	}
	return nullptr;
}

// Surgical Trampoline Patch: overwrite the first instruction with a
// branch to the block's own quota-yield stub (r4 = startPC), whose exit
// then reports a miss: the dispatcher recompiles the block and goes
// on. Chained predecessors jump here directly (their
// patched `b`, no linker stub), so r4 is not the resume PC on entry:
// a plain branch to linkerReturn exited with whatever r4 held -- a
// host pointer left by a C call -- as the guest's next PC.
void JITCache::killBlock(BasicBlock* block)
{
	u32* codePtr = (u32*)block->execute;
	u32* exitTo = jitBlockYieldStub(codePtr);
	if (exitTo) {                                  // lis r4 ; ori r4 ; b
		exitTo[2] = PPC_B((s32)((u8*)linkerMissAddress - (u8*)(exitTo + 2)));
		DCStoreRange(exitTo + 2, 4);
		ICInvalidateRange(exitTo + 2, 4);
	} else exitTo = linkerReturnAddress;
	s32 branchOffset = (s32)((u8*)exitTo - (u8*)codePtr);
	*codePtr = PPC_B(branchOffset);

	// Hardware Cache Sync on 4-byte patched instruction
	DCStoreRange(codePtr, 4);
	ICInvalidateRange(codePtr, 4);
	// execute=null + length=0 reads as a genuine miss so the next
	// lookup recompiles (vs. a length-1 "don't JIT" marker).
	block->execute = nullptr;
	block->length = 0;
}

// SMC eviction handler
void JITCache::invalidateSMCTarget(u32 targetEA, u32 bytes) {
	// Reachable from MMU write hooks that can fire before jitInit() (and, with
	// two caches now, via jitInvalidateSMC() even if only one is up).
	if (!isInitialized) return;
	g_jitSmcChecks++;
#ifdef DIIS_JIT_TRACE_FIRST
	{
		static u64 s_lastReport = 0;
		if (g_jitSmcChecks - s_lastReport >= 200000) {
			s_lastReport = g_jitSmcChecks;
			FILE* f = fopen("sd:/jit.log", "a");
			if (f) { fprintf(f, "[jit] smc: %llu checks, %llu kills\n",
			                 (unsigned long long)g_jitSmcChecks,
			                 (unsigned long long)g_jitSmcKills); fclose(f); }
		}
	}
#endif
	// Maximum trace span is (JIT_TRACE_MAX_INSTRUCTIONS+1)*4 bytes (ARM; THUMB is
	// half). Maximum write size is 36 bytes.
	const SmcMirror* const m = smcMirrorFor(targetEA);
	const u32 canon = m ? m->lo | (targetEA & m->mask) : targetEA;
	const u32 back  = (JIT_TRACE_MAX_INSTRUCTIONS + 1) * 4;
	const u32 pages = (((canon & 0x3FFu) + 1024 - back) >> 10) ? 1 : 2;   // back < 1 KB
	const u32 count = pages + (((canon & 0x3FFu) + 36) >> 10);
	{	// nearly every write: no code on any of these pages (flags of the last copy)
		const u32 ea = m ? (m->hi - 1 - m->mask) | (targetEA & m->mask) : targetEA;
		u32 f = smcPageFlags[((ea - back) >> 10) & 0xFFFF] | smcPageFlags[(ea >> 10) & 0xFFFF] | smcPageFlags[((ea + 36) >> 10) & 0xFFFF];
		// (where the window leaves the region, take the walk)
		if (!(f & SMC_PAGE_CODE) && !(m && ((canon & m->mask) < back || (canon & m->mask) + 36 > m->mask))) return;
	}

	for (u32 i = 0; i < count; i++) {
		// The page in the first copy; a run over the region's end wraps, as the memory does.
		u32 pageEA = (canon & ~0x3FFu) + ((i + 1 - pages) << 10);
		if (m) pageEA = m->lo | (pageEA & m->mask);
		const u32 page = (pageEA >> 10) & 0xFFFF;
		BasicBlock* curr = smcRegistry[page];
		BasicBlock* prev = nullptr;

		while (curr) {
			const u32 blockStartPC = curr->startPC, blockBytes = curr->byteLength();

			// Overlap Detection: Write Range vs Block Range
			if (smcOverlap(bytes <= 4 ? targetEA & ~(bytes - 1) : targetEA, bytes, blockStartPC, blockBytes)) {
				if (curr->execute) {
					killBlock(curr);
					g_jitSmcKills++;
					if (g_jitFbPC - blockStartPC < blockBytes) g_jitFbHit = true;
				}

				// Remove block from the SMC bucket linked list
				BasicBlock* next = curr->nextSMC;
				if (prev) {
					prev->nextSMC = next;
				} else {
					smcRegistry[page] = next;
				}
				smcSetTail(blockStartPC, blockBytes, false);
				curr = next;
			} else {
				prev = curr;
				curr = curr->nextSMC;
			}
		}

		// Clear smcPageFlags byte if bucket list is now completely empty
		if (smcRegistry[page] == nullptr && (smcPageFlags[page] & SMC_PAGE_CODE)) smcSetPage(pageEA, false);
	}
}

void JITCache::setSmcMirrors(const JitCpuProfile* profile)
{
	const u32 n = profile ? profile->smcMirrorCount : 0;
	bool same = n == smcMirrorCount;
	for (u32 r = 0; r < n; r++)
		same = same && smcMirror[r].lo == profile->smcMirror[r].lo &&
		       smcMirror[r].hi == profile->smcMirror[r].hi &&
		       smcMirror[r].mask == profile->smcMirror[r].mask;
	if (same) return;
	memset(smcMirror, 0, sizeof smcMirror);
	for (u32 r = 0; r < n; r++) {
		smcMirror[r].lo   = profile->smcMirror[r].lo;
		smcMirror[r].hi   = profile->smcMirror[r].hi;
		smcMirror[r].mask = profile->smcMirror[r].mask;
	}
	smcMirrorCount = n;
	// Blocks registered under the old regions are filed under other pages.
	if (isInitialized) flushCache();
}

void JITCache::smcSetPage(u32 ea, bool on, u8 bit)
{
	const SmcMirror* const m = smcMirrorFor(ea);
	const u32 first = smcCanon(ea) >> 10;
	const u32 step  = m ? (m->mask + 1) >> 10 : 1;
	const u32 end   = m ? m->hi >> 10 : first + 1;
	const bool skipFirst = on && m && m->lo == 0 && ea > m->mask;
	for (u32 p = first + (skipFirst ? step : 0); p < end; p += step) {
		u8& f = smcPageFlags[p & 0xFFFF];
		f = on ? f | bit : f & ~bit;
	}
	// The ARM9's inline main-RAM stores have to see the ARM7's code (the ARM7's
	// main-RAM store thunk reads both caches' flags itself).
	if (this == &jitCacheArm7 && (ea >> 24) == 0x02 && jitCacheArm9.smcPageFlags)
		for (u32 p = first; p < end; p += step) {
			u8& f = jitCacheArm9.smcPageFlags[p & 0xFFFF];
			f = smcPageFlags[p & 0xFFFF] & (SMC_PAGE_CODE | SMC_PAGE_TAIL) ? f | SMC_PAGE_OTHER : f & ~SMC_PAGE_OTHER;
		}
}

// A block is filed under the page it starts on; compiled stores test only the page they write.
void JITCache::smcSetTail(u32 pc, u32 bytes, bool on)
{
	const u32 last = pc + bytes - 1;
	if (!((last ^ pc) >> 10)) return;
	if (!on)
		for (const BasicBlock* b = smcRegistry[(smcCanon(pc) >> 10) & 0xFFFF]; b; b = b->nextSMC)
			if (((b->startPC + b->byteLength() - 1) ^ b->startPC) >> 10) return;   // another one does too
	smcSetPage(last, on, SMC_PAGE_TAIL);
}

// After a flush of either cache: SMC_PAGE_OTHER of the ARM9's flags from the ARM7's.
void JITCache::smcRebuildShared()
{
	u8* const f9 = jitCacheArm9.smcPageFlags;
	const u8* const f7 = jitCacheArm7.smcPageFlags;
	if (!f9) return;
	for (u32 p = 0x02000000u >> 10; p < 0x03000000u >> 10; p++)
		f9[p] = (f9[p] & ~SMC_PAGE_OTHER) | (f7 && (f7[p] & (SMC_PAGE_CODE | SMC_PAGE_TAIL)) ? SMC_PAGE_OTHER : 0);
}

// =========================================================================
// §3.3 JIT cache-pressure telemetry (HARNESS_PROFILE only)
// =========================================================================
#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)

void JITCache::profCacheHit() { profStats.hits++; }

void JITCache::profCacheMiss(u32 slotPC) {
	if (slotPC == 0) profStats.coldMisses++;
	else             profStats.collisionMisses++;
}

// Called from registerBlock() *before* the slot is overwritten. Prices the
// outgoing block's lifetime (registrations survived) when a genuinely live,
// executable block is being displaced by a hash collision -- a "don't JIT"
// marker (execute==null, len>0) or an SMC-killed slot (execute==null, len==0)
// is not a thrash eviction. Then stamps the slot with the current sequence
// number for the block that registerBlock() is about to install.
// physIndex is the *physical* slot registerBlock() already chose (one of the
// set's 2 ways) -- unlike newPC/jitHashPC(), it can't be recomputed here,
// since which way gets evicted depends on registerBlock()'s occupancy-based
// pick, not on newPC alone.
void JITCache::profCacheEvict(u32 evictedPC, u32 newPC, u32 physIndex) {
	profStats.registrations++;
	if ((u32)arenaOffset > arenaPeak)     arenaPeak     = (u32)arenaOffset;  // §3.3b
	if (arenaPeak         > arenaPeakEver) arenaPeakEver = arenaPeak;
	const BasicBlock& ev = blockTable[physIndex];
	if (evictedPC != 0 && ev.execute != nullptr && ev.length > 0) {
		profStats.evictions++;
		if (installFrame)
			profStats.evictLifetimeSum += (installSeq - installFrame[physIndex]);
#ifdef JIT_HASH_HISTO
		u32 set = physIndex / BLOCK_TABLE_WAYS;   // bucketEvict is per-set, not per-way
		if (bucketEvict && bucketEvict[set] != 0xFFFF) bucketEvict[set]++;
		if (evictedPC == newPC) samePCEvict++;
#endif
	}
	if (installFrame) installFrame[physIndex] = ++installSeq;
}

void JITCache::profCacheFlushStart() {
	profStats.flushes++;
	if ((u32)arenaOffset > arenaPeak)     arenaPeak     = (u32)arenaOffset;  // §3.3b
	if (arenaPeak         > arenaPeakEver) arenaPeakEver = arenaPeak;
	arenaPeak = 0;   // per-flush high-water resets with the arena
	if (installFrame) memset(installFrame, 0, BLOCK_TABLE_SLOTS * sizeof(u32));
	installSeq = 0;
}

void JITCache::profEmitReport(const char* tag) {
	const CacheStats& s = profStats;
	u64 misses  = s.coldMisses + s.collisionMisses;
	u64 lookups = s.hits + misses;
	u64 hitPct  = lookups ? s.hits * 100 / lookups : 0;
	u64 lifeAvg = s.evictions ? s.evictLifetimeSum / s.evictions : 0;

	if ((u32)arenaOffset > arenaPeak)     arenaPeak     = (u32)arenaOffset;
	if (arenaPeak         > arenaPeakEver) arenaPeakEver = arenaPeak;
	u32 cap     = arenaSize ? (u32)arenaSize : 1;
	u32 fillPct = (u32)(((u64)arenaOffset * 100) / cap);
	u32 peakPct = (u32)(((u64)arenaPeakEver * 100) / cap);

	harness_profile_emitf(
		"jit cache=%s lookups=%llu hit=%llu%% coldmiss=%llu collmiss=%llu "
		"reg=%llu restored=%llu evict=%llu evictlife_avg=%llu flush=%llu pieces=%llu chainspeak=%u "
		"arena=%u/%u(%u%%) arenapeak=%u(%u%%)",
		tag, (unsigned long long)lookups, (unsigned long long)hitPct,
		(unsigned long long)s.coldMisses, (unsigned long long)s.collisionMisses,
		(unsigned long long)s.registrations, (unsigned long long)s.restored, (unsigned long long)s.evictions,
		(unsigned long long)lifeAvg, (unsigned long long)s.flushes, (unsigned long long)s.pieces, (unsigned)s.chainsPeak,
		(unsigned)arenaOffset, (unsigned)cap, (unsigned)fillPct,
		(unsigned)arenaPeakEver, (unsigned)peakPct);

#ifdef JIT_HASH_HISTO
	if (bucketEvict) {
		u32 occ = 0, mx = 0, mxIdx = 0;
		u32 b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0;   // counts of buckets per band
		u64 ev5 = 0, sumSq = 0;                        // evicts in 16+ band; sum of c^2
		for (u32 i = 0; i < HASH_TABLE_SIZE; i++) {
			u32 c = bucketEvict[i];
			if (!c) continue;
			occ++; if (c > mx) { mx = c; mxIdx = i; } sumSq += (u64)c * c;
			if      (c == 1)  b1++;
			else if (c <= 3)  b2++;
			else if (c <= 7)  b3++;
			else if (c <= 15) b4++;
			else            { b5++; ev5 += c; }
		}
		u64 tot   = s.evictions ? s.evictions : 1;
		u32 meanX100 = occ ? (u32)((u64)tot * 100 / occ) : 0;   // mean evicts per touched bucket
		// dispersion index D = Var/Mean ; ==100 (x100) for a Poisson/uniform
		// spread, >>100 => a few buckets hogging evictions (hash weakness).
		// D = Var/Mean = (sumSq/occ - mean^2)/mean = sumSq/tot - tot/occ
		u32 dispX100 = 0;
		if (occ) {
			u64 t1 = (u64)sumSq * 100 / tot;
			u64 t2 = (u64)tot * 100 / occ;
			dispX100 = (t1 > t2) ? (u32)(t1 - t2) : 0;
		}
		// Worst bucket: current occupant PC + its cached ISA. If samepc_evict is
		// a large fraction of total evictions and tracks the worst bucket's count,
		// the residual thrash is one guest PC flipping ARM<->THUMB at a shared
		// address (no PC-only hash separates the two).
		u32 mxPC    = blockTable ? blockTable[mxIdx].startPC : 0;
		u32 mxThumb = blockTable ? blockTable[mxIdx].thumbCompiled() : 0;

		harness_profile_emitf(
			"jit hashhisto cache=%s evbuckets=%u/%u max=%u meanx100=%u dispx100=%u "
			"b1=%u b2_3=%u b4_7=%u b8_15=%u b16+=%u ev_in_b16+=%llu/%llu "
			"samepc_evict=%llu/%llu worstbucket_pc=0x%08x worstbucket_thumb=%u",
			tag, occ, (unsigned)HASH_TABLE_SIZE, mx, meanX100, dispX100,
			b1, b2, b3, b4, b5,
			(unsigned long long)ev5, (unsigned long long)s.evictions,
			(unsigned long long)samePCEvict, (unsigned long long)s.evictions,
			(unsigned)mxPC, (unsigned)mxThumb);
	}
#endif

	// §3.3 / §3.3b heuristic, three-way and edge-triggered (emit only when the
	// verdict changes, not every report):
	//   1 bucket contention  - many live blocks displacing each other, short
	//     lifetimes, arena NOT full  => table too small / hash mixing bad.
	//   3 arena-capacity thrash - repeated full-cache flushes with the arena
	//     running near full          => real recycling pressure; grow the arena.
	//   2 healthy exploration - misses mostly cold, survivors long-lived.
	u8 verdict = 0;
	if (s.flushes >= 4 && peakPct >= 85 && lookups > 2000)
		verdict = 3;
	else if (s.evictions > 64 && lifeAvg < 8 && peakPct < 75 && lookups > 2000)
		verdict = 1;
	else if (misses > 2000 && s.collisionMisses * 4 < misses && lifeAvg >= 64)
		verdict = 2;

	if (verdict && verdict != lastHeuristic) {
		if (verdict == 3)
			harness_profile_emitf(
				"jit cache=%s WARNING arena-capacity thrash: flush=%llu with "
				"arenapeak=%u%% => recycling pressure, grow JIT_ARENA_SIZE%s",
				tag, (unsigned long long)s.flushes, (unsigned)peakPct,
				tag[3] == '9' ? "_ARM9" : "");
		else if (verdict == 1)
			harness_profile_emitf(
				"jit cache=%s WARNING bucket contention: evict=%llu + short "
				"lifetime (avg=%llu) with arena only %u%% full => widen "
				"HASH_TABLE_SIZE / hash mixing",
				tag, (unsigned long long)s.evictions,
				(unsigned long long)lifeAvg, (unsigned)peakPct);
		else
			harness_profile_emitf(
				"jit cache=%s note: misses mostly cold (coll=%llu/%llu), "
				"survivors long-lived (avg=%llu) => healthy exploration",
				tag, (unsigned long long)s.collisionMisses,
				(unsigned long long)misses, (unsigned long long)lifeAvg);
	}
	lastHeuristic = verdict;
}

#endif // DIIS_HARNESS && HARNESS_PROFILE

#ifdef JIT_CORE_COST_HISTO
void JITCache::ccBlockLenReport(const char* tag) {
	u64 n = ccRbCount ? ccRbCount : 1;
	harness_profile_emitf(
		"jitblocklen cache=%s compiled=%llu dontjit=%llu thumb=%llu avg_insx100=%llu "
		"b1=%llu b2_4=%llu b5_8=%llu b9_16=%llu b17+=%llu",
		tag, (unsigned long long)ccRbCount, (unsigned long long)ccRbDontJit,
		(unsigned long long)ccRbThumb, (unsigned long long)(ccRbInsnSum * 100 / n),
		(unsigned long long)ccRbBucket[0], (unsigned long long)ccRbBucket[1],
		(unsigned long long)ccRbBucket[2], (unsigned long long)ccRbBucket[3],
		(unsigned long long)ccRbBucket[4]);
}
#endif

#endif // DIIS_JIT
