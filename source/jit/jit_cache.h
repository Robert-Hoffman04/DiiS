/****************************************************************************
 * Visual Boy Advance GX
 *
 * Daryl Borth 2026
 *
 * JITCache.h
 *
 * Declares the JITCache class and its supporting data structures:
 *   - BasicBlock: the 16-byte-aligned {startPC, length, execute, nextSMC}
 *     record stored per hash bucket. `execute == nullptr` with `length == 0`
 *     represents an as-yet-uncompiled slot; `execute == nullptr` with a
 *     nonzero length represents a deliberately cached "don't JIT this"
 *     fallback stub (as opposed to a genuine cache miss); `nextSMC` is an
 *     intrusive linked-list pointer used only by the SMC registry.
 *   - smcPageFlags[] / smcRegistry[]: the global, 1KB-page-granularity
 *     self-modifying-code tracking tables. A set flag means "at least one
 *     compiled block currently has code living on this page"; the registry
 *     holds the actual intrusive per-page block lists that invalidateSMCTarget()
 *     walks on every guest write to EWRAM/IWRAM.
 *   - JITCache: owns the arena pointer/offset, the block hash table, and
 *     the linker stub addresses (linkerStubAddress/linkerReturnAddress)
 *     that JIT-emitted code branches to directly. getBlock() is the hot-path
 *     inline lookup the interpreter's dispatch loop calls on every THUMB
 *     fetch; the heavier registerBlock()/flushCache()/invalidateSMCTarget()
 *     logic lives in JITCache.cpp.
 *
 * JIT_ARENA_SIZE (1 MB ARM7), JIT_ARENA_SIZE_ARM9 (4 MB), HASH_TABLE_SIZE
 * (65536, indexed by the multiplicative jitHashPC()), and SMC_MAP_SIZE are the
 * tuning constants.
 ***************************************************************************/

#ifndef JIT_CACHE_H
#define JIT_CACHE_H

#include <stddef.h>
#include <string.h>
#include "../types.h"
#include "jit_ppc_emitter.h"
#include "jit_debug.h"

// DiiS port: vendored from VBA-GX (jit/upstream/PROVENANCE.md).
// P1: the hard-coded "code can live in bank 2 / bank 3" SMC test is now driven
// by smcBankMask, set from JitCpuProfile at initialize() time. For the DS ARM7
// the tracked banks happen to be the same nibbles -- 0x02xxxxxx main RAM and
// 0x03xxxxxx WRAM / shared WRAM -- but the ARM9 (and DTCM) will differ.

// Arena sizes. Both arenas are static .bss arrays in MEM1 (jitInitSlot(),
// jit_trace.cpp); -DJIT_ARENA_HEAP memaligns them instead, which lands them in
// MEM2. MEM1 is what bounds the size: with the ARM9 block table and SMC tables
// also in MEM1 .bss (Task jit-tables-mem1) ~460 KB of MEM1 is left after ROM
// load, so neither can grow without moving
// something else out of MEM1 (and DS main RAM cannot go to MEM2 by lowering
// SYS_SetArena2Hi: that crashed on real hardware at ROM select).
// History: the heap arenas were 2 MB ARM7 / 12 MB ARM9 (3 and 6 MB ARM9 had
// thrashed under the old 1-way block table, arenapeak pinned at 99%). With
// the current JIT, SM64DS at 4 MB ARM9 shows ~0 steady-state recompiles on
// hardware (arm9_build ~0 after warm-up), and the MEM1 placement beat the
// 12 MB MEM2 arena by ~4 ms/frame (frame median 27.1 -> 23.0 ms, j9_exec
// 5.19 -> 2.80 ms, j7_exec 3.07 -> 1.77 ms, gpu_ge +0.3 ms). Which pool the
// buffers land in can be checked with a -DJIT_MEM_ACCOUNT build.
#ifndef JIT_ARENA_SIZE
#define JIT_ARENA_SIZE					(1024 * 1024 * 1) // 1 MB (ARM7)
#endif
#ifndef JIT_ARENA_SIZE_ARM9
#define JIT_ARENA_SIZE_ARM9				(1024 * 1024 * 5) // 5 MB (ARM9 is the hot core; avoids MKDS 4 MB thrash)
#endif
// A full ARM9 arena gives up its oldest pieces, 256 KB of addresses each, instead of all of it
// (allocateJITMemory()). The code statistics count on whole flushes, the chain log on an arena in MEM1.
#ifndef JIT_ARENA_PIECES
#if defined(JIT_CODE_STATS) || defined(JIT_ILINE_STATS) || defined(JIT_ARENA_HEAP)
#define JIT_ARENA_PIECES				0
#else
#define JIT_ARENA_PIECES				1
#endif
#endif
#define JIT_PIECE_SHIFT					18
#define JIT_PIECES_MAX					(JIT_ARENA_SIZE_ARM9 / (1 << JIT_PIECE_SHIFT) + 2)
#ifndef JIT_CHAINS_MAX
#define JIT_CHAINS_MAX					16384	// patched branches between blocks that can be undone (4 bytes each, MEM2)
#endif
#define HASH_TABLE_SIZE					65536
#define SMC_MAP_SIZE                    65536 // 64K pages (1KB page granularity across 64MB)

// 2-way set associativity (fallback once the
// hash experiments stalled -- see the JIT_HASH_MULHWU rejection above). Each
// of the HASH_TABLE_SIZE *sets* jitHashPC() indexes now holds two physical
// BasicBlock slots ("ways") instead of one, so two guest PCs that hash to the
// same set no longer have to evict each other every time both are hot --
// physical slot for (set, way) is blockTable[set * BLOCK_TABLE_WAYS + way].
// jitHashPC() itself is UNCHANGED (still returns a plain set index 0..65535);
// only the physical array size and the C-/PPC-side indexing that turns a set
// index into a slot address changed. Doubles the block table's MEM2 footprint
// (1 MiB -> 2 MiB per core).
#define BLOCK_TABLE_WAYS				2
#define BLOCK_TABLE_SLOTS				(HASH_TABLE_SIZE * BLOCK_TABLE_WAYS)

// smcPageFlags[] bits. Compiled stores test the byte inline; anything set sends them to
// jitSmcStore() (jit_trace.cpp), except that the single-store thunks ignore SMC_PAGE_IO.
#define SMC_PAGE_CODE					1	// a block of this cache starts on the page
#define SMC_PAGE_IO						2	// 0x04000000-0x040003FF: a block store / SWP there may open an IRQ window
#define SMC_PAGE_OTHER					4	// ARM9 cache, main RAM: the ARM7 has a block there
#define SMC_PAGE_TAIL					8	// a block that starts on the page below runs into this one
#ifndef JIT_EVICTED_MAX
#define JIT_EVICTED_MAX					128	// blocks out of the block table that chained branches may still reach
#endif

// Block-table index hash. Was ((pc>>1) ^ (pc>>13)) & (HASH_TABLE_SIZE-1): a
// -DJIT_HASH_HISTO capture (SM64DS) showed that shift-xor mix
// collapsing the hot ARM9 working set into ~55 buckets - one bucket alone took
// 2700+ evictions in a single run, so the "collision misses" were a hash
// weakness, not a load-factor / table-size problem. Replaced with a
// multiplicative (Fibonacci) hash: 32-bit product with the golden-ratio
// constant, keep the top HASH_TABLE_SIZE-log2 bits (which depend on every
// input bit). The hand-emitted stub in jit_cache.cpp mirrors this exactly
// (lis/ori/mullw + one rlwinm), so getBlock() and JIT-emitted lookups agree.
//
// -DJIT_HASH_MULHWU: the mullw variant above
// keeps the top bits of the *low* 32 bits of pc*GOLDEN; for SM64DS's tightly
// clustered ARM9 code addresses those top bits are reached only weakly
// through carry, leaving ~14 hot buckets still hard-colliding after the
// mullw switch. mulhwu gives the top 32 bits of the full 64-bit product
// instead - a different, usually stronger bit slice - for the cost of one
// PPC instruction (mulhwu instead of mullw; the downstream rlwinm extract is
// unchanged, same top-N-bits-of-a-32-bit-word shape either way).
#define JIT_HASH_GOLDEN					0x9E3779B1u
#define JIT_HASH_BITS					(__builtin_ctz(HASH_TABLE_SIZE))
static inline u32 jitHashPC(u32 pc) {
#ifdef JIT_HASH_MULHWU
	u32 hi = (u32)(((u64)pc * JIT_HASH_GOLDEN) >> 32);
	return hi >> (32 - JIT_HASH_BITS);
#else
	return (pc * JIT_HASH_GOLDEN) >> (32 - JIT_HASH_BITS);
#endif
}

// -------------------------------------------------------------------------
// ENGINE DEFINITIONS
// -------------------------------------------------------------------------
typedef void (*JITBlockFunc)();

// Shared ARM9 memory-access thunks, one set per cache (jitEmitMemThunks(),
// jit_trace.cpp), emitted after the linker stubs. Each does the complete
// region resolution an inline access site used to carry -- DTCM (window read
// live from MMU.DTCMRegion) -> main RAM -> ITCM (loads) -> slowRead /
// slowWrite -- so a site only inlines the region its base register predicts
// and reaches these from a cold stub at its block's tail. EA in r12; loads
// return the value in r10; stores take the value in r11 and return cr0 EQ
// (done) or NE (SMC refusal: compiled code on the page, nothing written, r12
// still the EA). Clobber r0, r4..r12, CTR, cr0 (r3 is preserved).
// The ARM7 cache (a profile without TCM regions) gets the same set and
// contract without the region resolution: JTH_LD_* = slowRead (+ extension /
// rotate), JTH_ST_* = SMC page test + slowWrite, JTH_STSLOW_U32 = slowWrite.
// JTH_GXFIFO_N (ARM9 only, null on the ARM7): a block store's run of r11 words
// to the GXFIFO port at EA r12, values already in JitCpuProfile::gxStoreBuf.
enum JitMemThunk {
	JTH_LD_U8, JTH_LD_S8, JTH_LD_U16, JTH_LD_S16, JTH_LD_U32, JTH_LD_U32ROT,   // full region resolution
	JTH_ST_U8, JTH_ST_U16, JTH_ST_U32,                                         // full, SMC-guarded
	JTH_STSLOW_U32,                                                            // slowWrite call only
	JTH_GXFIFO_N,                                                              // gxfifoWriteN call only
	JTH_GBA_STGUARD,                                                           // SMC page test + IRQ-window test (emitGbaStoreGuard())
	JTH_SMC_STORE,                                                             // store onto a page with code: see jitSmcStore()
	JTH_GBA_LD,                                                                // the GBA's loads: emitGbaLoadThunks()
	JTH_GBA_LD_PF  = JTH_GBA_LD + 6,                                           // (the same, from the cartridge with the prefetch buffer on)
	JTH_GBA_LDM    = JTH_GBA_LD_PF + 6,
	JTH_GBA_LDM_PF,
	JTH_N
};
// Interworking exits (ARMv5 BX / LDR pc / LDM{pc}, THUMB POP{pc}): bit0 of the
// target picks THUMB (& ~1) or ARM, CPSR.T follows, then the guarded dynamic
// stub of that mode. The per-site code used to carry the whole two-way
// dispatch inline (13 words); it is shared per cache, the site keeps its
// cycle / count adds and a `b` (JitTraceCtx::emitInterworkExit()).
enum JitInterwork {
	JIW_ARM,       // from ARM, ARM target & ~3 (BX, LDM{pc})
	JIW_ARM_LDR,   // from ARM, ARM target & ~1 (LDR pc: OP_LDR keeps bit 1)
	JIW_THUMB,     // from THUMB, ARM target & ~3 (POP{pc})
	JIW_N
};
struct JitCpuProfile;

// Force 16-byte alignment to allow fast PowerPC bit-shifting
struct __attribute__((aligned(16))) BasicBlock {
	u32 startPC;
	// bits 0..30: guest instruction count (0 == uncompiled/killed slot, 1 with
	//   execute==nullptr == deliberate "don't JIT" marker). bit 31: set if the
	//   block was compiled in THUMB mode. ARM7/ARM9 share PC-keyed tables and a
	//   guest address can (across an ITCM/overlay reload) be legitimately
	//   executed in either ISA; a mode-mismatched hit must recompile, not run
	//   the wrong decoder's code. Packed here rather than as a new field to keep
	//   the struct at 16 bytes / the table at 1 MiB.
	u32 length;
	JITBlockFunc execute;
    BasicBlock* nextSMC; // Intrusive pointer for SMC bucket chain

	inline u32  insnCount()     const { return length & 0x7FFFFFFFu; }
	inline bool thumbCompiled() const { return (length & 0x80000000u) != 0; }
	inline u32  byteLength()    const { return insnCount() * (thumbCompiled() ? 2u : 4u); }
};

class JITCache {
	private:
		u32* jitArena;
		size_t arenaOffset;
		size_t arenaSize;   // this cache's arena capacity (ARM7 and ARM9 differ)
		BasicBlock* blockTable;
		BasicBlock** smcRegistry;
		bool isInitialized;
		u32 smcBankMask;   // bit b set => guest bank b holds JIT-tracked code
		// Mirrored code regions (JitCpuProfile::smcMirror). The registry files a
		// block of one under its address in the first copy, and the page flags of
		// every copy are kept the same, so a write through any alias finds it. Only
		// ITCM's first copy (0x00000000-0x00007FFF) has its flags set just for code
		// running there: they are also those of 0x04000000-0x04007FFF, where every
		// I/O store would take the slow way.
		struct SmcMirror { u32 lo, hi, mask; };
		SmcMirror smcMirror[4];
		u32 smcMirrorCount;

		inline const SmcMirror* smcMirrorFor(u32 ea) const {
			for (u32 r = 0; r < smcMirrorCount; r++)
				if (ea - smcMirror[r].lo < smcMirror[r].hi - smcMirror[r].lo) return &smcMirror[r];
			return nullptr;
		}
		inline u32 smcCanon(u32 ea) const {
			const SmcMirror* m = smcMirrorFor(ea);
			return m ? m->lo | (ea & m->mask) : ea;
		}
		// Pieces (JIT_ARENA_PIECES). In front of every block one word: its slot in the
		// block table, its size in 32 bytes << 17, the store generation it is saved
		// in << 29. chains.log holds where the linker stub patched a branch: site
		// (address bits 2-24) << 7 | piece of the target.
		struct { u32 *at, *end, *log; } chains;
		size_t arenaLive;                        // from here on last lap's code; arenaSize in the first lap
		u32    nextPiece;                        // the piece that starts there
		u32    pieceFirst[JIT_PIECES_MAX];       // offset of the first block that starts in the piece, 0 = none
		inline u32 pieceOf(size_t offset) const { return (((u32)jitArena + offset) >> JIT_PIECE_SHIFT) - ((u32)jitArena >> JIT_PIECE_SHIFT); }
		void dropPiece();
		void smcUnlink(BasicBlock* block);
		// Blocks pushed out of their set: other blocks still branch straight to them, so
		// writes have to find them (registerBlock()). A ring; the oldest is killed.
		BasicBlock evicted[JIT_EVICTED_MAX];
		u32        nextEvicted;
		void killBlock(BasicBlock* block);       // its entry leads to the dispatcher from now on

		void smcSetPage(u32 ea, bool on, u8 bit = SMC_PAGE_CODE);   // the flag of the page at ea, in all its copies
		void smcSetTail(u32 pc, u32 bytes, bool on);  // SMC_PAGE_TAIL behind a block, if it runs over the end of its page
		void smcRebuildShared();

		inline bool smcTrackedBank(u32 bank) const {
			return (smcBankMask >> (bank & 31)) & 1u;
		}

	public:
		JITCache();
		~JITCache();

		u32* linkerStubAddress;
		u32* linkerReturnAddress;
		// Exits that found no compiled block for r4: reports JIT_HIT_MISS and falls
		// into linkerReturnAddress. A killed block's entry leads here too.
		u32* linkerMissAddress;
		// A4-P5: guarded dynamic-exit dispatch. BX/LDR-pc/POP{pc}/BLX-style exits
		// have a runtime-computed target (can't self-patch a fixed branch), but
		// each exit site's RESULTING mode is still a compile-time constant (the
		// branch that got here already decided THUMB vs ARM). These two stubs do
		// the same hash-lookup-and-jump as linkerStubAddress but never patch
		// anything, and additionally verify the found block's cached mode bit
		// matches the mode this exit expects before jumping -- a wrong-mode hit
		// (e.g. a hash slot recycled for the other ISA at the same PC) falls
		// through to linkerReturnAddress exactly like any other miss, so this is
		// pure guarded speed-up: worst case is identical to today's unconditional
		// return-to-C, never a wrong-mode jump. See emitDynamicExit().
		// Entry contract (task jit-exitaddi): r4 = target PC; the stub itself
		// sets r29 = r4 + 4 (THUMB) / + 8 (ARM) first. The ...R12 entries sit one
		// word earlier (`mr r4,r12`) for exit sites whose target is in r12 --
		// every BX/LDR-pc/POP{pc} site, so those sites are just one `b`.
		u32* linkerStubDynamicThumbAddress;
		u32* linkerStubDynamicArmAddress;
		u32* linkerStubDynamicThumbR12Address;
		u32* linkerStubDynamicArmR12Address;
		u8* smcPageFlags;          // SMC_PAGE_* per 1 KB page, covering 64 MB
		// Shared SMC-bail tail (both caches): r3/r31/r4 already hold the bail's
		// cycles / instruction count / resume PC and r12 the refused EA; sets
		// out->smcAddress, bailedOut, smcHit and leaves through
		// linkerReturnAddress. The per-site part sits in the block's cold stubs.
		u32* smcTailAddress;
		// Shared quota-yield tail (both caches): r4 already holds the block's
		// start PC (its per-block stub is `lis/ori r4 ; b yieldTail`); sets
		// out->bailedOut = 1 and leaves through linkerReturnAddress, exactly
		// what the old 6-word per-block stub did.
		u32* yieldTailAddress;
		// Memory thunks (see JitMemThunk) for thunkProfile's core; emitted only
		// when it is set (before initialize()), else null.
		const JitCpuProfile* thunkProfile;
		u32* memThunk[JTH_N];
		// Shared interworking exits (jitEmitInterworkStubs(), jit_trace.cpp), see
		// JitInterwork. Entry: r12 = the raw target, r3 / r31 already charged.
		u32* interworkStub[JIW_N];
		// Shared interpreter-fallback thunks (task jit-fbthunk), one per
		// jitInterpFallback{Arm9,Arm7}{Arm,Thumb}: index (arm7 ? 2 : 0) + thumb.
		// Emitted in every cache; see jitEmitFallbackThunks().
		u32* fbThunk[4];
		u32  stubBytes;        // the stubs and thunks at the arena's start
		u32  thunkWords;       // words of SMC tail + memory thunks, for reports

		void initialize(u32* arenaPtr, size_t arenaBytes, BasicBlock* blockPtr,
		                BasicBlock** smcRegPtr, u8* smcFlagsPtr, u32 trackedBankMask);
		void destroy();

		u32* allocateJITMemory(size_t numBytes);
		void rewindJITMemory(size_t numBytes);
		BasicBlock* registerBlock(u32 pc, u32 length, JITBlockFunc execute, bool thumb = true);
		inline size_t getArenaOffset() const { return arenaOffset; }
		// keepStore: only the arena is full; what the code was compiled for has not
		// changed, so jit_store.h may give it back.
		void flushCache(bool keepStore = false);
		// `bytes` written at targetEA (a write hook: 1, 2, 4; at most 36, for a store whose length is not known).
		// Not more than was written: games keep variables right in front of a function.
		void invalidateSMCTarget(u32 targetEA, u32 bytes = 36);
		// True if a write of `bytes` at ea touches the block [start, start + len).
		inline bool smcOverlap(u32 ea, u32 bytes, u32 start, u32 len) const {
			const SmcMirror* m = smcMirrorFor(start);
			if (m && smcMirrorFor(ea) != m) return false;
			return ((ea + bytes - 1 - start) & (m ? m->mask : 0xFFFFFFFFu)) < len + bytes - 1;
		}
		// Takes the profile's mirrored regions; flushes if they change.
		void setSmcMirrors(const JitCpuProfile* profile);
		// Pre-test for invalidateSMCTarget(): true if compiled code may sit on
		// the page of adr or the one below (its trace lookback), at any alias.
		inline bool smcAliasFlagged(u32 adr) const {
			if (!smcPageFlags) return false;
			const SmcMirror* m = smcMirrorFor(adr);
			if (m) adr = (m->hi - 1 - m->mask) | (adr & m->mask);   // the last copy: always flagged
			const u32 page = (adr >> 10) & 0xFFFF;
			return ((smcPageFlags[page] | smcPageFlags[(page - 1) & 0xFFFF]) & SMC_PAGE_CODE) != 0;
		}

#if defined(DIIS_HARNESS) && defined(HARNESS_PROFILE)
		// §3.3 JIT cache-pressure telemetry. One counter set per core; the
		// PROFILER_CACHE_* macros (jit_debug.h) drive these from getBlock() /
		// registerBlock() / flushCache(). installFrame[] shadows blockTable[]
		// with an install sequence number per slot so an eviction can price the
		// displaced block's lifetime (in registrations survived). All of this
		// compiles out of a release / non-HARNESS_PROFILE build -- BasicBlock and
		// the hand-emitted stubs are untouched (counters live on JITCache, whose
		// layout no emitted code depends on).
		struct CacheStats {
			u64 hits;
			u64 coldMisses;        // getBlock miss, slot never populated
			u64 collisionMisses;   // getBlock miss, slot held a different PC
			u64 registrations;     // registerBlock calls
			u64 evictions;         // live executable block displaced by a collision
			u64 evictLifetimeSum;  // sum of install-seq deltas over those evictions
			u64 flushes;
			u64 restored;          // blocks taken back from jit_store.h
			u64 pieces;            // dropPiece() calls
			u32 chainsPeak;        // entries of chains.log at one
		};
		CacheStats profStats;
		u32* installFrame;         // BLOCK_TABLE_SLOTS entries (one per physical
		                           //   way, not per set), or nullptr
#ifdef JIT_HASH_HISTO
		// Step 3 one-off: per-bucket real-eviction tally, to tell a structural
		// hash weakness (a few buckets hogging evictions) from a plain
		// load-factor problem (uniform spread). calloc'd in initialize().
		// Indexed by *set* (not physical way) -- a "bucket" is still one of the
		// HASH_TABLE_SIZE sets jitHashPC() names, now with 2 ways inside it.
		u16* bucketEvict;          // HASH_TABLE_SIZE entries, or nullptr
		u64  samePCEvict;         // Step-5 follow-up: evictions where the outgoing
		                          //   slot held the SAME guest PC as the incoming
		                          //   block (i.e. one PC re-registering over itself
		                          //   -- almost always an ARM<->THUMB ISA flip at a
		                          //   shared address). Distinguishes that from a
		                          //   genuine different-PC hash collision.
#endif
		u32  installSeq;
		u32  arenaPeak;            // §3.3b high-water arenaOffset since last flush
		u32  arenaPeakEver;        // §3.3b high-water across the whole run
		u8   lastHeuristic;        // §3.3 follow-up: edge-trigger the note/warning
		                           //   lines (0=none 1=contention 2=cold 3=arena)

		void profCacheHit();
		void profCacheMiss(u32 slotPC);
		void profCacheEvict(u32 evictedPC, u32 newPC, u32 physIndex);
		void profCacheFlushStart();
		void profEmitReport(const char* tag);
#endif

#ifdef JIT_CORE_COST_HISTO
		// Step 2 of the ARM7-vs-ARM9 execute-cost investigation:
		// per-cache compiled-block-length accounting, sampled at registerBlock()
		// time. Independent of HARNESS_PROFILE. ccBlockLenReport() emits a
		// cumulative line; jitCoreCostEmit() (jit_exec.cpp) calls it per core.
		u64 ccRbCount   = 0;   // registerBlock() with a real compiled block
		u64 ccRbInsnSum = 0;   // sum of insnCount() over those
		u64 ccRbBucket[5] = {0,0,0,0,0};  // 1, 2-4, 5-8, 9-16, 17+ guest insns
		u64 ccRbThumb   = 0;   // of the compiled blocks, how many THUMB
		u64 ccRbDontJit = 0;   // registerBlock(pc, 1, nullptr) "don't JIT" markers
		void ccBlockLenReport(const char* tag);
#endif

		inline BasicBlock* getBlock(u32 pc) {
			if (!isInitialized) return nullptr;
			u32 set = jitHashPC(pc);
			// PROFILER_CACHE_MISS() (jit_debug.h) reads a local named `block` for
			// its cold/collision classification -- way0 stands in for it on a
			// full miss (an arbitrary but stable choice between the two slots
			// actually probed).
			BasicBlock* block = &blockTable[set * BLOCK_TABLE_WAYS];
			if (block->startPC == pc) {
				PROFILER_CACHE_HIT();
				return block;
			}
			BasicBlock* way1 = block + 1;
			if (way1->startPC == pc) {
				PROFILER_CACHE_HIT();
				return way1;
			}
			PROFILER_CACHE_MISS();
			return nullptr;
		}

#ifdef DIIS_JIT_TRACE_FIRST
		// Raw slot peek for edge telemetry (jit_exec.cpp): unlike getBlock() this
		// returns the slot even when a different PC occupies it, so the caller can
		// tell a hash collision from a never-compiled / SMC-killed slot. Returns a
		// zeroed sentinel before initialize().
		// `index` is a set index (jitHashPC()'s return value); peeks way0 only
		// (diagnostic build, not correctness-relevant which way it shows).
		inline const BasicBlock& debugSlot(u32 index) const {
			static const BasicBlock kZero = {};
			if (!blockTable) return kZero;
			return blockTable[(index & (HASH_TABLE_SIZE - 1)) * BLOCK_TABLE_WAYS];
		}
#endif
};

// One cache per emulated core -- ARM7 and ARM9 share guest address ranges
// (main RAM 0x02xxxxxx, BIOS/ITCM 0x00xxxxxx), so blocks cannot share a
// PC-keyed table. Each instance owns its own arena, block hash, SMC registry,
// page-flag map and linker-stub pair.
extern JITCache jitCacheArm7;
extern JITCache jitCacheArm9;

// In-block interpreter fallback (jitInterpFallback()): the address of the
// instruction it runs, and whether that killed a block holding it or flushed the
// cache -- the running block may be stale, so it must be left. Kills of any other
// block don't matter to it (and must not show: which blocks exist is not emulated
// state).
extern u32  g_jitFbPC;
extern bool g_jitFbHit;

// Emits this cache's JitMemThunk set at p (jit_trace.cpp). Called by
// flushCache() when thunkProfile is set.
void jitEmitMemThunks(JITCache& cache, u32*& p);
// Emits the four interpreter-fallback thunks (cache.fbThunk) at p.
void jitEmitFallbackThunks(JITCache& cache, u32*& p);
// Emits the JIW_N interworking exits (cache.interworkStub) at p; needs the
// R12 dynamic linker stubs.
void jitEmitInterworkStubs(JITCache& cache, u32*& p);

// SMC / coherency fan-out helpers. Shared regions (main RAM, shared WRAM) can
// hold code for either core and can be written by either core or by DMA, so a
// write there must invalidate in both caches. Safe to call before jitInit().
void jitInvalidateSMC(u32 addr, u32 bytes);   // -> both caches
void jitFlushAllCaches();          // -> both caches (bulk memory overwrite / reset)

#endif
