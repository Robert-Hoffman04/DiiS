/****************************************************************************
 * DiiS ARM7 JIT
 *
 * jit_trace.cpp -- see jit_trace.h
 *
 * Owns the JIT backing memory + lifecycle, the shared JitTraceCtx helpers
 * (register allocator, packed-flag plumbing, exit metadata) and the trace
 * scanner / block epilogue. Derived from VBA-GX's JITCompiler.cpp
 * (c) Daryl Borth, GPL v2+ -- see jit/upstream/PROVENANCE.md.
 ***************************************************************************/

#include "jit_trace.h"
#include "jit_store.h"
#include "../perf_zones.h"
#include "../MMU.h"           // GBA_IOREG (emitGbaStoreGuard)
#include "../armcpu.h"
#include "../gba_backup.h"
#include "../harness/harness.h"

#if defined(DIIS_JIT)

#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ogc/cache.h>

// The JIT heap canary + "minefield" poison-block checks are heap-corruption
// detection, so they belong with crash reporting: gated on the
// master harness flag (+ HARNESS_CRASH) and sunk through harness_send(
// PKT_CRASH, ...) rather than a hardcoded sd:/jit.log open. Without the flag
// the whole apparatus compiles to nothing and jitCheckCanaries() is a no-op,
// so a release JIT build is untouched.
#if defined(DIIS_HARNESS) && defined(HARNESS_CRASH)
  #define JIT_CANARY_WATCH 1
#endif

#ifdef JIT_CANARY_WATCH
#include <stdio.h>
static const size_t s_jitCanaryPad = 32;
#else
static const size_t s_jitCanaryPad = 0;
#endif

// -DJIT_MEM_ACCOUNT: one-off tuning instrumentation. Prints
// which libogc arena the JIT backing store (arena + block table + SMC tables)
// actually comes out of, and how much of that pool is left afterwards, so a
// table-growth experiment can be sized against real MEM1 headroom rather than
// the assumption that these allocations land in the near-idle MEM2. Not
// defined by any build config; compiles out entirely otherwise.
#ifdef JIT_MEM_ACCOUNT
#include <stdio.h>
#include <ogc/system.h>
#include <ogc/machine/processor.h>
static void jitMemAccountReport(const char* when)
{
	// arena1/arena2 = the still-unclaimed tail of each physical pool (the
	// default malloc heap is carved from arena1 at startup, so this moves
	// only if something calls SYS_SetArenaX). mallinfo = the malloc heap
	// itself: uordblks is live bytes, fordblks free bytes.
	struct mallinfo mi = mallinfo();
	FILE* f = fopen("sd:/jitmem.log", "a");
	if (!f) return;
	fprintf(f, "[jitmem] %-6s  SYS_arena1=%d KiB  SYS_arena2=%d KiB  |  "
	           "malloc: arena=%d KiB  used=%d KiB  free=%d KiB\n",
	        when, SYS_GetArena1Size() >> 10, SYS_GetArena2Size() >> 10,
	        mi.arena >> 10, mi.uordblks >> 10, mi.fordblks >> 10);
	fclose(f);
}
// Steady-state samples, driven from bench_tick() (main.cpp): after the game
// has allocated its textures / audio / etc, so the remaining MEM1 headroom
// is real rather than the value right after boot.
void jitMemAccountTick(u32 frame)
{
	if (frame == 300)  jitMemAccountReport("f300");
	if (frame == 1200) jitMemAccountReport("f1200");
}
#endif

// =========================================================================
// Lifecycle
// =========================================================================
JitCpuProfile* jitProfile[2] = { nullptr, nullptr };

extern JitCpuProfile* jitBuildArm7Profile();      // jit_arm7_profile.cpp
extern JitCpuProfile* jitBuildArm9Profile();      // jit_arm9_profile.cpp
extern JitCpuProfile* jitBuildArm7GBAProfile();   // jit_arm7gba_profile.cpp

// roadmap #20 (GBA compat), §12.3 step 5: the DS and GBA ARM7 profiles both
// live on the one JIT_ARM7 slot (same jitCacheArm7 arena/block table/SMC
// registry -- only one boot mode is ever live at a time). jitInit() builds
// both once; jitSetArm7GBAMode() below just swaps which one jitRunArm7()
// sees via jitProfile[JIT_ARM7], which it already re-reads fresh on every
// call. jitInit() itself cannot gate on gameInfo.isGBA -- it runs exactly
// once, from NDS_Init(), before any ROM is loaded and before that flag can
// ever be meaningfully true.
static JitCpuProfile* s_arm7DsProfile  = nullptr;
static JitCpuProfile* s_arm7GbaProfile = nullptr;
// Which of the two jitRunArm7() should see -- remembered separately from
// jitProfile[JIT_ARM7], which doubles as the "slot allocated" flag and stays
// null until jitEnsureArm7() runs (F1: the ARM7 slot is lazy now too).
static bool           s_arm7GbaMode    = false;
static bool           s_arm7AllocFailed = false;   // jitEnsureArm7() OOM latch

// One backing-store set per core, indexed [JIT_ARM9]=0 / [JIT_ARM7]=1.
static u32*         s_arena[2]        = { nullptr, nullptr };
static BasicBlock*  s_blockTable[2]   = { nullptr, nullptr };
static BasicBlock** s_smcRegistry[2]  = { nullptr, nullptr };
static u8*          s_smcPageFlags[2] = { nullptr, nullptr };
static bool         s_initDone        = false;

// GO-FIX-PH diagnostic: a heap corruption (invalid write inside newlib's
// _malloc_r) surfaces after enough sustained real (non-differential) ARM9
// JIT execution, reproduces with all chaining disabled, and does NOT
// reproduce with the JIT off entirely -- so it's some JIT-owned buffer being
// written past its bounds. None of these four memalign'd allocations are
// ever resized after jitInit(), so if one of them is the culprit the overrun
// has to come from a runtime write, not (only) code generation exceeding its
// reservation (that path already has its own ARENA OVERRUN diagnostic and
// it never fires for this repro). 32-byte canary directly after each real
// allocation, checked periodically; the first mismatch pinpoints which
// buffer and by how much. Trivially removable once the bug is found.
#ifdef JIT_CANARY_WATCH

#define JIT_CANARY_BYTES 32
static u8 s_canaryPattern[JIT_CANARY_BYTES];
struct CanarySlot { void* base; size_t realSize; const char* name; };
static CanarySlot s_canaries[8];
static int s_canaryCount = 0;
static bool s_canaryTripped = false;

// §3.0: heap-corruption trips go out as PKT_CRASH on the harness transport
// (wii_control.py symbolicates and writes crash_N.txt), replacing the old
// hardcoded sd:/jit.log open.
static void jitCanaryEmit(const char* line)
{
	harness_send(HARNESS_PKT_CRASH, line, (u32)strlen(line));
}

static void jitCanaryArm(void* buf, size_t realSize, const char* name)
{
	if (!buf || s_canaryCount >= 8) return;
	memcpy((u8*)buf + realSize, s_canaryPattern, JIT_CANARY_BYTES);
	s_canaries[s_canaryCount++] = { buf, realSize, name };
}

// The buffers are about to be freed (jitShutdown()); the next game arms its own.
static void jitCanaryDisarm()
{
	s_canaryCount = 0;
	s_canaryTripped = false;
}

#ifdef JIT_HEAP_WATCH
// §16 heap minefield: scatter poisoned blocks through the general heap at init
// so a wild host store from JIT codegen (the class of bug behind the predicated
// -Bcc corruption, which smashed newlib _malloc_r state and which the 4 buffer
// canaries above never detected) has a decent chance of landing on a mine we
// can then name. Each mine is filled with a byte derived from its own address.
enum { JIT_MINE_COUNT = 96, JIT_MINE_BYTES = 4096 };
static u8*  s_mines[JIT_MINE_COUNT];
static int  s_mineCount = 0;
static bool s_mineTripped = false;

static u8 jitMineByte(const u8* p, size_t off)
{
	uintptr_t a = (uintptr_t)p + off;
	return (u8)(0xA5 ^ (a >> 4) ^ (a >> 12));
}

static void jitArmMinefield()
{
	if (s_mineCount) return;   // laid by the first game, never freed
	for (int i = 0; i < JIT_MINE_COUNT; i++) {
		u8* m = (u8*)malloc(JIT_MINE_BYTES);
		if (!m) break;
		for (size_t k = 0; k < JIT_MINE_BYTES; k++) m[k] = jitMineByte(m, k);
		s_mines[s_mineCount++] = m;
	}
}

static void jitCheckMinefield()
{
	if (s_mineTripped || s_mineCount == 0) return;
	// One full mine per call, round-robin -- full sweep every s_mineCount calls,
	// cheap enough to run on the 1K-dispatch poll without throttling the soak.
	static u32 rot = 0;
	int i = (int)(rot++ % (u32)s_mineCount);
	const u8* m = s_mines[i];
	for (size_t k = 0; k < JIT_MINE_BYTES; k++) {
		if (m[k] != jitMineByte(m, k)) {
			s_mineTripped = true;
			char buf[256];
			int n = snprintf(buf, sizeof buf,
			        "[jit] !!! HEAP MINE HIT mine=%d base=%p off=%u got=%02x want=%02x ctx:",
			        i, (void*)m, (unsigned)k, m[k], jitMineByte(m, k));
			size_t s = k > 8 ? k - 8 : 0;
			for (size_t j = s; j < s + 24 && j < JIT_MINE_BYTES && n > 0 && n < (int)sizeof buf - 4; j++)
				n += snprintf(buf + n, sizeof buf - n, " %02x", m[j]);
			jitCanaryEmit(buf);
			return;
		}
	}
}
#endif

void jitCheckCanaries()
{
#ifdef JIT_HEAP_WATCH
	jitCheckMinefield();
#endif
	if (s_canaryTripped) return;
	for (int i = 0; i < s_canaryCount; i++) {
		u8* tail = (u8*)s_canaries[i].base + s_canaries[i].realSize;
		if (memcmp(tail, s_canaryPattern, JIT_CANARY_BYTES) != 0) {
			s_canaryTripped = true;
			char buf[256];
			int n = snprintf(buf, sizeof buf,
			        "[jit] !!! CANARY TRIPPED buf=%s base=%p realSize=%u tail=%p bytes:",
			        s_canaries[i].name, s_canaries[i].base,
			        (unsigned)s_canaries[i].realSize, (void*)tail);
			for (int b = 0; b < JIT_CANARY_BYTES && n > 0 && n < (int)sizeof buf - 4; b++)
				n += snprintf(buf + n, sizeof buf - n, " %02x", tail[b]);
			jitCanaryEmit(buf);
			return;
		}
	}
}

#else // !JIT_CANARY_WATCH -- release JIT build: no-op stubs, nothing emitted

static inline void jitCanaryArm(void*, size_t, const char*) {}
static inline void jitCanaryDisarm() {}
void jitCheckCanaries() {}

#endif // JIT_CANARY_WATCH

static void jitFreeSlot(int i)
{
#ifdef JIT_ARENA_HEAP
	free(s_arena[i]);
#endif
	s_arena[i]        = nullptr;
#ifdef JIT_TABLES_HEAP
	free(s_blockTable[i]);
	free(s_smcRegistry[i]);
	free(s_smcPageFlags[i]);
#else
	if (i == JIT_ARM7) free(s_blockTable[i]);   // ARM7 block table is heap (MEM2)
	free(s_smcRegistry[i]);                     // SMC registry is heap (MEM2; cold, only walked on SMC/register)
#endif
	s_blockTable[i]   = nullptr;
	s_smcRegistry[i]  = nullptr;
	s_smcPageFlags[i] = nullptr;
}

void jitShutdown()
{
	jitCacheArm7.destroy();
	jitCacheArm9.destroy();
	jitCanaryDisarm();
	jitFreeSlot(JIT_ARM7);
	jitFreeSlot(JIT_ARM9);
	jitStoreClose();
	jitProfile[JIT_ARM7] = jitProfile[JIT_ARM9] = nullptr;
	s_arm7DsProfile = s_arm7GbaProfile = nullptr;
	s_arm7AllocFailed = false;
	s_initDone = false;
}

static bool jitInitSlot(int i, size_t arenaBytes, JITCache& cache, JitCpuProfile* profile)
{
	// GO-FIX-PH: over-allocate by the canary pad on every buffer so a canary
	// can be armed right after each one's *logical* end -- the size passed to
	// cache.initialize() below is unchanged, so the JIT's own bounds checks
	// (allocateJITMemory() vs arenaSize, etc.) see exactly the same capacity
	// as before. s_jitCanaryPad is 0 unless JIT_CANARY_WATCH (§3.0), so a
	// release build allocates exactly what it always did.
	size_t blockTableBytes  = BLOCK_TABLE_SLOTS * sizeof(BasicBlock);   // 2-way: 2 slots/set
	size_t smcRegistryBytes = SMC_MAP_SIZE * sizeof(BasicBlock*);
	size_t smcFlagsBytes    = SMC_MAP_SIZE;

#ifdef JIT_ARENA_HEAP
	s_arena[i]        = (u32*)        memalign(32, arenaBytes        + s_jitCanaryPad);
#else
	// Code arenas are static .bss arrays, which the dol loader places in MEM1
	// (the heap would put them in MEM2). Hardware A/B (SM64DS GxFast, same
	// 4 MB/1 MB sizes): frame median 27.1 -> 23.0 ms, j9_exec 5.19 -> 2.80 ms,
	// j7_exec 3.07 -> 1.77 ms. The cost is 5 MB of MEM1 held for the whole
	// session, JIT or not (Interpreter mode, GBA). -DJIT_ARENA_HEAP restores
	// the memalign path.
	static u32 s_bssArena9[(JIT_ARENA_SIZE_ARM9 + s_jitCanaryPad) / 4] __attribute__((aligned(32)));
	static u32 s_bssArena7[(JIT_ARENA_SIZE      + s_jitCanaryPad) / 4] __attribute__((aligned(32)));
	s_arena[i] = (i == JIT_ARM9) ? s_bssArena9 : s_bssArena7;
#endif
#ifdef JIT_TABLES_HEAP
	s_blockTable[i]   = (BasicBlock*) memalign(16, blockTableBytes   + s_jitCanaryPad);
	s_smcRegistry[i]  = (BasicBlock**)memalign(32, smcRegistryBytes  + s_jitCanaryPad);
	s_smcPageFlags[i] = (u8*)         memalign(32, smcFlagsBytes     + s_jitCanaryPad);
#else
	// Task jit-tables-mem1: the ARM9 block table (2 MB, probed on every ARM9
	// dispatch) and both cores' SMC registries (256 KB) + page flags (64 KB)
	// are static .bss arrays too, i.e. MEM1. That MEM1 came from moving the
	// 2 x 1.06 MB fade tables to MEM2 (GPU.cpp) plus the arena1 tail the heap
	// never used. The ARM7 block table (2 MB) does not fit as well (MEM1 would
	// be left with < 256 KB) and stays a lazy memalign, i.e. MEM2.
	// -DJIT_TABLES_HEAP restores the old all-memalign path.
	static BasicBlock  s_bssBlockTable9[(BLOCK_TABLE_SLOTS * sizeof(BasicBlock) + s_jitCanaryPad) / sizeof(BasicBlock)] __attribute__((aligned(32)));
	static u8          s_bssSmcPageFlags[2][SMC_MAP_SIZE + s_jitCanaryPad] __attribute__((aligned(32)));
	s_blockTable[i]   = (i == JIT_ARM9) ? s_bssBlockTable9
	                  : (BasicBlock*)memalign(16, blockTableBytes + s_jitCanaryPad);
	s_smcRegistry[i]  = (BasicBlock**)memalign(32, smcRegistryBytes + s_jitCanaryPad);
	s_smcPageFlags[i] = s_bssSmcPageFlags[i];
#endif

	if (!s_arena[i] || !s_blockTable[i] || !s_smcRegistry[i] || !s_smcPageFlags[i])
		return false;

	jitCanaryArm(s_arena[i],        arenaBytes,        i == JIT_ARM9 ? "arm9.arena"   : "arm7.arena");
	jitCanaryArm(s_blockTable[i],   blockTableBytes,    i == JIT_ARM9 ? "arm9.blockTable"  : "arm7.blockTable");
	jitCanaryArm(s_smcRegistry[i],  smcRegistryBytes,   i == JIT_ARM9 ? "arm9.smcRegistry" : "arm7.smcRegistry");
	jitCanaryArm(s_smcPageFlags[i], smcFlagsBytes,      i == JIT_ARM9 ? "arm9.smcPageFlags": "arm7.smcPageFlags");

	// Both caches get their profile's shared memory thunks (ARM9: full region
	// resolution; ARM7: SMC guard + slowWrite); initialize()'s flushCache()
	// emits them. The ARM7 cache is built against the DS profile.
	cache.thunkProfile = profile;
	cache.setSmcMirrors(profile);
	cache.initialize(s_arena[i], arenaBytes, s_blockTable[i], s_smcRegistry[i],
	                 s_smcPageFlags[i], profile->smcBankMask);
	jitProfile[i] = profile;
	return true;
}

void jitInit()
{
	if (s_initDone) return;

#ifdef JIT_CANARY_WATCH
	memset(s_canaryPattern, 0xC5, JIT_CANARY_BYTES);   // GO-FIX-PH: before either slot inits
#endif

#ifdef JIT_MEM_ACCOUNT
	{
		size_t blockTableBytes  = BLOCK_TABLE_SLOTS * sizeof(BasicBlock);   // 2-way: 2 slots/set
		size_t smcTablesBytes   = SMC_MAP_SIZE * (sizeof(BasicBlock*) + 1);
		FILE* f = fopen("sd:/jitmem.log", "a");
		if (f) {
			fprintf(f, "[jitmem] want: arm7 arena=%u KiB  arm9 arena=%u KiB  "
			           "per-core blockTable=%u KiB  smcTables=%u KiB  (HASH_TABLE_SIZE=%u)\n",
			        (unsigned)(JIT_ARENA_SIZE >> 10), (unsigned)(JIT_ARENA_SIZE_ARM9 >> 10),
			        (unsigned)(blockTableBytes >> 10), (unsigned)(smcTablesBytes >> 10),
			        (unsigned)HASH_TABLE_SIZE);
			fclose(f);
		}
	}
	jitMemAccountReport("before");
#endif

	// Neither core's slot is allocated here any more (F1). The ARM9 slot
	// (~2.3 MB heap: 2 MB block table + ~320 KB SMC tables; the 4 MB code arena
	// is a static MEM1 array unless JIT_ARENA_HEAP, see jitInitSlot()) never was
	// -- see jitEnsureArm9() below. A GBA session never calls jitRunArm9() at
	// all (gbaExecFrame() has no ARM9 side, JIT or interpreted -- GBA has no
	// ARM9), so lazy allocation there means this slot simply never gets
	// allocated for a GBA session, leaving that memory free for a GBA cart's
	// own 16+ MB full-ROM buffer (NDSSystem.cpp's GBA branch). The ARM7 slot
	// (the same ~2.3 MB of tables; 1 MB arena) now follows the same rule via
	// jitEnsureArm7(), so a session in Interpreter mode (jit.h's runtime CPU
	// mode) allocates no JIT heap memory at all (the static arenas stay
	// reserved in .bss either way).
	//
	// §12.3 step 5: build both ARM7 profiles up front (struct fill only, no
	// cache/arena work) so jitSetArm7GBAMode() has both ready to swap between
	// whether or not the slot exists yet.
	s_arm7DsProfile  = jitBuildArm7Profile();
	s_arm7GbaProfile = jitBuildArm7GBAProfile();

#if defined(JIT_CANARY_WATCH) && defined(JIT_HEAP_WATCH)
	jitArmMinefield();
#endif
	s_initDone = true;
}

// Lazily allocates the ARM9 slot on first real use (jitRunArm9(), jit_exec.cpp)
// instead of unconditionally in jitInit() -- see that function's comment.
// Idempotent: jitProfile[JIT_ARM9] being non-null already is the "done" state,
// same check jitRunArm9() itself uses. Requires jitInit() to have already run
// (it builds s_arm7DsProfile/s_arm7GbaProfile and sets s_initDone); returns
// false harmlessly if it hasn't, or if this allocation itself fails (OOM --
// jitRunArm9() falls back to the interpreter either way, same as any other
// jitCompileTrace() failure).
void jitArm7WramMirror();   // jit_arm7_profile.cpp
void jitArm9WramMirror();   // jit_arm9_profile.cpp
void jitWramRemapped()
{
	jitArm7WramMirror();
	jitArm9WramMirror();
	if (jitProfile[JIT_ARM7]) jitCacheArm7.setSmcMirrors(jitProfile[JIT_ARM7]);
	if (jitProfile[JIT_ARM9]) jitCacheArm9.setSmcMirrors(jitProfile[JIT_ARM9]);
	jitFlushAllCaches();
}

bool jitEnsureArm9()
{
	if (jitProfile[JIT_ARM9]) return true;
	if (!s_initDone) return false;
	return jitInitSlot(JIT_ARM9, JIT_ARENA_SIZE_ARM9, jitCacheArm9, jitBuildArm9Profile());
}

// ARM7 counterpart of jitEnsureArm9() (F1): called from jitRunArm7() on its
// first real dispatch. The cache is initialised against the DS profile (its
// smcBankMask -- identical to the GBA profile's, banks 2|3 -- is what the
// slot was always set up with, since jitInit() used to allocate it before any
// GBA switch), then whichever profile jitSetArm7GBAMode() last chose is
// published. On an allocation failure the half-allocated buffers are freed,
// the failure is latched (no memalign retry on every ARM7 step) and
// jitRunArm7() keeps returning 0, i.e. the ARM7 stays interpreted.
bool jitEnsureArm7()
{
	if (jitProfile[JIT_ARM7]) return true;
	if (!s_initDone || s_arm7AllocFailed) return false;
#ifdef JIT_MEM_ACCOUNT
	jitMemAccountReport("before-arm7");
#endif
	if (!jitInitSlot(JIT_ARM7, JIT_ARENA_SIZE, jitCacheArm7, s_arm7DsProfile)) {
		jitFreeSlot(JIT_ARM7);
		s_arm7AllocFailed = true;
		return false;
	}
#ifdef JIT_MEM_ACCOUNT
	jitMemAccountReport("after-arm7");
#endif
	jitProfile[JIT_ARM7] = s_arm7GbaMode ? s_arm7GbaProfile : s_arm7DsProfile;
	jitCacheArm7.setSmcMirrors(jitProfile[JIT_ARM7]);
	return true;
}

void jitSetArm7GBAMode(bool enable)
{
	// Guarded: a no-op if jitInit() hasn't run yet or failed (both pointers
	// stay null), so an early NDS_DebugForceGBAMode() call before NDS_Init()
	// can't dereference/publish a null profile.
	if (!s_arm7DsProfile || !s_arm7GbaProfile) return;
	s_arm7GbaMode = enable;
	// Publish now only if the slot already exists; otherwise jitEnsureArm7()
	// publishes the remembered choice when it allocates it.
	if (jitProfile[JIT_ARM7]) {
		jitProfile[JIT_ARM7] = enable ? s_arm7GbaProfile : s_arm7DsProfile;
		jitCacheArm7.setSmcMirrors(jitProfile[JIT_ARM7]);   // GBA EWRAM/IWRAM aliases
	}
}

#ifdef JIT_CODE_STATS
static u32* jitCodeStatsNewRecord(const JITCache& cache);
static void jitCodeStatsDropRecord(const JITCache& cache);
static void jitCodeStatsCommit(const JitTraceCtx& ctx, u32 emittedWords, u32 committedBytes);
static void jitCodeStatsBudgetEnd(const JITCache& cache);
#endif
#ifdef JIT_ILINE_STATS
#include "../harness/harness_profile.h"
static JITBlockFunc jitIlineShadow(JITCache& cache, u32* code, u32 n);
#endif

// =========================================================================
// JitTraceCtx helpers
// =========================================================================
void JitTraceCtx::ensureArena()
{
	if (arenaAllocated) return;
	arenaAllocated = true;

	arenaOffsetStart = cache.getArenaOffset();
	emitPtr = cache.allocateJITMemory(JIT_BLOCK_RESERVE_WORDS * sizeof(u32));
	blockStart = emitPtr;

#ifdef JIT_CODE_STATS
	statCounter = jitCodeStatsNewRecord(cache);
	if (statCounter) {                                   // ++*statCounter (r11/r12 are free at entry)
		const u32 a = (u32)statCounter, ha = (a + 0x8000) >> 16;
		*emitPtr++ = PPC_LIS(PPC_R12, ha);
		*emitPtr++ = PPC_LWZ(PPC_R11, PPC_R12, (s32)(s16)(a & 0xFFFF));
		*emitPtr++ = PPC_ADDI(PPC_R11, PPC_R11, 1);
		*emitPtr++ = PPC_STW(PPC_R11, PPC_R12, (s32)(s16)(a & 0xFFFF));
		statWords[JCS_STATCTR] += 4;
	}
#endif

	// Event quota shield: on entry r3 is the accumulated cycle count across any
	// chained blocks; bail to the yield stub once it crosses the threshold.
	*emitPtr++ = PPC_CMPWI(0, PPC_R3, JIT_YIELD_NUMBER);
	quotaGuard = emitPtr;
	*emitPtr++ = PPC_BGE(0);
}

// ---- packed flags: PPC_REG_FLAGS (r30, P12) holds the whole guest CPSR word --
// r30 is non-volatile and loaded from *cpsr by the trampoline on entry, so the
// flags are already resident on every path -- ensureFlagsLoaded() has nothing to
// emit. It stays a call so the flag helpers read naturally and a future
// lazy-load scheme could slot back in here.
void JitTraceCtx::ensureFlagsLoaded()
{
	flagsLoaded = true;
}

void JitTraceCtx::emitFlagBit(u8 targetBit, u32 srcReg, u8 sh)
{
	if (flagDead(targetBit)) return;
	JIT_STAT_SCOPE(*this, JCS_FLAGS, false);
	ensureFlagsLoaded();
	*emitPtr++ = PPC_MERGE_FLAG_BIT(targetBit, srcReg, sh);
	flagsDirty = true;
}

void JitTraceCtx::emitFlagConst(u8 targetBit, bool value)
{
	if (flagDead(targetBit)) return;
	JIT_STAT_SCOPE(*this, JCS_FLAGS, false);
	ensureFlagsLoaded();
	*emitPtr++ = PPC_LI(PPC_R8, value ? 1 : 0);
	*emitPtr++ = PPC_MERGE_FLAG_BIT(targetBit, PPC_R8, 0);
	flagsDirty = true;
}

u8 JitTraceCtx::readFlag(u8 flagIdx, u32 dstReg)
{
	ensureFlagsLoaded();
	*emitPtr++ = PPC_EXTRACT_FLAG_BIT(dstReg, flagIdx);
	return (u8)dstReg;
}

// P12: the packed flags live in the non-volatile r30 for the whole trace and
// the trampoline stores r30 -> *cpsr on the single shared return path that every
// exit (clean, chained, bailed, quota-yield, SMC) funnels through, so no block
// writes the CPSR word back itself. These stay as no-ops rather than being
// deleted at every call site.
void JitTraceCtx::flushDirtyFlags()  { flagsDirty = false; }
void JitTraceCtx::emitDirtyFlagFlush() {}

void JitTraceCtx::emitNZ(u32 srcReg)
{
	JIT_STAT_SCOPE(*this, JCS_FLAGS, false);
	emitFlagBit(JITF_N, srcReg, 1);
	if (flagDead(JITF_Z)) return;
	*emitPtr++ = PPC_CNTLZW(PPC_R8, srcReg);
	emitFlagBit(JITF_Z, PPC_R8, 27);
}

void JitTraceCtx::emitCVfromXER(u32 scratchReg)
{
	if (cvDead()) return;                        // skips the mfxer too
	JIT_STAT_SCOPE(*this, JCS_FLAGS, false);
	*emitPtr++ = PPC_MFXER(scratchReg);
	emitFlagBit(JITF_C, scratchReg, 3);
	emitFlagBit(JITF_V, scratchReg, 2);
}

// ---- fixed guest-register file --------------------------------------------
// Guest R0..R15 are pinned to host r14..r29 for the whole (possibly chained)
// trace; the trampoline (jit_trampoline.S) loads them from cpu.R[] on entry and
// stores them back on the one landing pad every exit funnels through. There is
// no cache, no eviction and no dirty bit -- readReg/writeReg (jit_trace.h) just
// return the pinned host register, and flushDirtyRegisters / invalidateRegCache
// are no-ops. The few emitters that still need guest state in *memory* mid-block
// (a C call that peeks cpu.R[], the interpreter bail) reload the gpr base from
// stack slot 80(r1).

// ---- guest memory via a C call to JitCpuProfile::slowRead/slowWrite --------
// r3 holds the cross-block cycle accumulator and is PPC-EABI volatile, so it's
// spilled/reloaded around the call. Every guest register (R0..R15 -> r14..r29,
// flags r30, icount r31) is non-volatile and survives the call untouched -- the
// whole point of GPR residency -- so nothing else needs saving here. The guest
// PC is still mirrored to gpr[15] defensively in case a C memory path peeks it;
// r14 is no longer the gpr base, so reload it from the stack slot the trampoline
// stashed.
void JitTraceCtx::emitMemPrologue()
{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, false);
	*emitPtr++ = PPC_LWZ(PPC_R10, 1, 80);        // gpr base
	*emitPtr++ = PPC_STW(PPC_R29, PPC_R10, 15 * 4);   // guest PC -> gpr[15]
	*emitPtr++ = PPC_STW(PPC_REG_FLAGS, PPC_R10, 16 * 4);   // CPSR (irqTakeable() reads I)
	*emitPtr++ = PPC_STW(PPC_R3, 1, 92);         // save cycle accumulator
}

void JitTraceCtx::emitMemEpilogue()
{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, false);
	*emitPtr++ = PPC_LWZ(PPC_R3, 1, 92);
}

u32 JitTraceCtx::gbaSite(u32 words)
{
	const u32 site = gbaTimingSite(currentPC, !gbaPfSeen, words);
	if (!gbaCond) gbaPfSeen = true;
	return site;
}

void JitTraceCtx::emitSlowLoad(u8 destReg, u8 eaReg, u32 size, bool signExtend, u32 words)
{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, false);
	const bool timed = gbaTime && words;
	u32 fn = timed ? (u32)cpu.timedRead[size >> 1] : (u32)cpu.slowRead;
	gbaLoadSize = (u8)size;
	*emitPtr++ = PPC_OR(PPC_R3, eaReg, eaReg);            // arg1 = addr
	*emitPtr++ = PPC_LI(PPC_R4, timed ? (s32)gbaSite(words) : (s32)size);   // arg2 = size, or site
	*emitPtr++ = PPC_LIS(PPC_R12, fn >> 16);
	*emitPtr++ = PPC_ORI(PPC_R12, PPC_R12, fn & 0xFFFF);
	*emitPtr++ = PPC_MTCTR(PPC_R12);
	*emitPtr++ = PPC_BCTRL();
	*emitPtr++ = PPC_OR(destReg, PPC_R3, PPC_R3);
	if (signExtend && size == 1) *emitPtr++ = PPC_EXTSB(destReg, destReg);
	if (signExtend && size == 2) *emitPtr++ = PPC_EXTSH(destReg, destReg);
}

static inline void jitImm32(u32*& p, u8 r, u32 v)
{
	*p++ = PPC_LIS(r, v >> 16);
	if (v & 0xFFFF) *p++ = PPC_ORI(r, r, v & 0xFFFF);
}

bool JitTraceCtx::emitGbaLiteral(u8 rd, u32 ea, u32 size)
{
	const u32 r = ea >> 24, off = ea & 0x01FFFFFF;
	const bool ram = (r == 2 || r == 3) && currentPC >> 24 == r;
	const bool rom = r >= 8 && r <= 0xC && !(off >= 0xC4 && off < 0xCC) && currentPC >> 25 == ea >> 25;   // C4-C9: the clock chip's port
	if (!gbaTime || gbaCond || size == 2 || (!ram && !rom) || gbaEepromAddrHit(ea)) return false;
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	const u8 h = hostRegFor(rd);
	const u32 rot = size == 4 ? (32u - 8u * (ea & 3)) & 31 : 0;
	if (rom) {
		const u32 v = cpu.slowRead(ea, size);
		jitImm32(emitPtr, h, rot ? v << rot | v >> (32 - rot) : v);
	} else {
		jitImm32(emitPtr, PPC_R12, (u32)(uintptr_t)(r == 3 ? MMU.GBA_IWRAM + (ea & 0x7FFF & ~(size - 1)) : MMU.GBA_EWRAM + (ea & 0x3FFFF & ~(size - 1))));
		*emitPtr++ = size == 4 ? PPC_LWBRX(h, 0, PPC_R12) : PPC_LBZX(h, 0, PPC_R12);
		if (rot) *emitPtr++ = PPC_RLWINM(h, h, rot, 0, 31);
	}
	cyclesAccum += gbaTimingLiteral(ea, size);
	(void)gbaSite(1);
	return true;
}

// An odd LDRH / LDRSH on the ARM7TDMI (LDRH_VALUE / LDRSH_VALUE, MMU.h): the half
// rotated by 8, or its high byte sign-extended. Clobbers r12, cr0.
static void emitHalfFix(u32*& p, u8 reg, bool signExtend, s32 eaSlot)
{
	*p++ = PPC_LWZ(PPC_R12, 1, eaSlot);
	*p++ = PPC_ANDI_(PPC_R12, PPC_R12, 1);
	*p++ = PPC_BEQ(8);
	*p++ = signExtend ? PPC_SRAWI(reg, reg, 8) : PPC_RLWINM(reg, reg, 24, 0, 31);
}
void JitTraceCtx::emitUnalignedHalf(u8 destReg, bool signExtend, s32 eaSlot)
{
	if (cpu.isaLevel < 5) emitHalfFix(emitPtr, destReg, signExtend, eaSlot);
}

void JitTraceCtx::emitSlowStore(u8 eaReg, u8 valReg, u32 size, u32 words)
{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, false);
	const bool timed = gbaTime && words;
	u32 fn = timed ? (u32)cpu.timedWrite[size >> 1] : (u32)cpu.slowWrite;
	*emitPtr++ = PPC_OR(PPC_R3, eaReg, eaReg);            // arg1 = addr
	*emitPtr++ = PPC_OR(PPC_R4, valReg, valReg);          // arg2 = value
	*emitPtr++ = PPC_LI(PPC_R5, timed ? (s32)gbaSite(words) : (s32)size);   // arg3 = size, or site
	*emitPtr++ = PPC_LIS(PPC_R12, fn >> 16);
	*emitPtr++ = PPC_ORI(PPC_R12, PPC_R12, fn & 0xFFFF);
	*emitPtr++ = PPC_MTCTR(PPC_R12);
	*emitPtr++ = PPC_BCTRL();
}

// ---- small shared emit helpers ----------------------------------------------
static inline void jitCallC(u32*& p, u32 fn)                   // clobbers r12, CTR, LR
{
	*p++ = PPC_LIS(PPC_R12, fn >> 16);
	*p++ = PPC_ORI(PPC_R12, PPC_R12, fn & 0xFFFF);
	*p++ = PPC_MTCTR(PPC_R12);
	*p++ = PPC_BCTRL();
}
// cr0 <- smcPageFlags[(src >> 10) & 0xFFFF] vs 0 (NE: compiled code lives on
// the page; see SMC_PAGE_*). rIdx / rVal are scratch; rIdx may be src, never r0.
static inline void emitSmcPageTest(u32*& p, u8 src, u8 rIdx, u8 rVal, u32 flags, bool ignoreIo = false)
{
	*p++ = PPC_RLWINM(rIdx, src, 22, 16, 31);
	*p++ = PPC_ADDIS(rIdx, rIdx, (flags + 0x8000) >> 16);
	*p++ = PPC_LBZ(rVal, rIdx, (s32)(s16)(flags & 0xFFFF));
	*p++ = ignoreIo ? PPC_ANDI_(rVal, rVal, 0xFF & ~SMC_PAGE_IO) : PPC_CMPWI(0, rVal, 0);
}
static inline u8 jitAlignBit(u32 size) { return size == 4 ? 29 : size == 2 ? 30 : 31; }

// Store paths, EA in r12: if a compiled block lives on the written 1KB page, a
// cold stub at the block's tail (emitColdStubs()) asks jitSmcStore() whether the
// `bytes` written touch the running block itself. If so it bails (resume PC = this
// instruction) with smcHit set and the caller invalidates; if not the site's store
// goes ahead, its C call kills whatever it hits. Clobbers r4..r7, r10, r11. Does not
// end the block -- the not-taken path continues compiling.
void JitTraceCtx::emitSmcCheckAndBail(u32 bytes)
{
#ifdef JIT_GOFIXPH_NO_SMC
	(void)bytes; return;   // GO-FIX-PH diagnostic: skip the inline SMC guard
#endif
	JIT_STAT_SCOPE(*this, JCS_SMCGUARD, false);
	JitColdStub& s = addCold(JCOLD_SMCCHECK);
	s.n = (u8)bytes;
	if (cpu.gbaIrqGuard) {                                  // GBA: with the IME / IE test
		*emitPtr = PPC_BL((s32)((u8*)cache.memThunk[JTH_GBA_STGUARD] - (u8*)emitPtr)); emitPtr++;
	} else
	emitSmcPageTest(emitPtr, PPC_R12, PPC_R11, PPC_R10, (u32)cache.smcPageFlags);
	s.smc[s.nSmc++] = emitPtr; *emitPtr++ = PPC_BNE(0);    // compiled code on the page
	s.back = emitPtr;
}

// ARM7 store through the cache's ST thunk. See jit_trace.h. A refusal goes to a
// cold JCOLD_SMCSTORE stub (r11 = the value, r12 = the EA); the thunk has done
// nothing on that path but its tests.
void JitTraceCtx::emitArm7ThunkStore(u8 valReg, u32 size)
{
	{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, false);
	if (valReg != PPC_R11) *emitPtr++ = PPC_OR(PPC_R11, valReg, valReg);
	const int t = size == 4 ? JTH_ST_U32 : size == 2 ? JTH_ST_U16 : JTH_ST_U8;
	*emitPtr = PPC_BL((s32)((u8*)cache.memThunk[t] - (u8*)emitPtr)); emitPtr++;
	}
	JIT_STAT_SCOPE(*this, JCS_SMCGUARD, false);
	JitColdStub& s = addCold(JCOLD_SMCSTORE);
	s.n = (u8)size;
	s.smc[s.nSmc++] = emitPtr; *emitPtr++ = PPC_BNE(0);    // refused
	s.back = emitPtr;
}

void JitTraceCtx::emitArm7ThunkStoreWord(u8 valReg)
{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, false);
	if (valReg != PPC_R11) *emitPtr++ = PPC_OR(PPC_R11, valReg, valReg);
	*emitPtr = PPC_BL((s32)((u8*)cache.memThunk[JTH_STSLOW_U32] - (u8*)emitPtr)); emitPtr++;
}

// Differential-harness store journal. See jit_trace.h. eaReg holds the guest
// address; the call records `size` pre-write bytes so jitRunArm*Checked()'s
// interpreter reference run can be rolled back. Compiles to nothing in a
// shipping build (cpu.journalNote == 0). Clobbers the volatile registers
// r3..r12 (and CTR / LR); r3 is saved to and restored from 92(r1).
static void emitJournalCall(u32*& p, const JitCpuProfile& cpu, u8 eaReg, u32 size)
{
	const u32 fn = (u32)cpu.journalNote;
	const s32 procnum = cpu.isaLevel >= 5 ? 0 : 1;   // ARMCPU_ARM9 : ARMCPU_ARM7

	*p++ = PPC_OR(PPC_R4, eaReg, eaReg);              // arg2 = addr (before eaReg is at risk)
	*p++ = PPC_STW(PPC_R3, 1, 92);                    // save cycle accumulator
	*p++ = PPC_LI(PPC_R3, procnum);                   // arg1 = procnum
	*p++ = PPC_LI(PPC_R5, (s32)size);                 // arg3 = size
	*p++ = PPC_LIS(PPC_R12, fn >> 16);
	*p++ = PPC_ORI(PPC_R12, PPC_R12, fn & 0xFFFF);
	*p++ = PPC_MTCTR(PPC_R12);
	*p++ = PPC_BCTRL();
	*p++ = PPC_LWZ(PPC_R3, 1, 92);
}

void JitTraceCtx::emitJournalNote(u8 eaReg, u32 size)
{
	if (!cpu.journalNote) return;
	emitJournalCall(emitPtr, cpu, eaReg, size);
}

// The journal note of an inline ARM9 store (differential builds only), with
// r10 / r11 / r12 (host base, offset, EA) kept across the call.
static void emitJournalKeep(JitTraceCtx& c, u32 size)
{
	if (!c.cpu.journalNote) return;
	u32*& p = c.emitPtr;
	*p++ = PPC_STW(PPC_R10, 1, 108);
	*p++ = PPC_STW(PPC_R11, 1, 120);
	*p++ = PPC_STW(PPC_R12, 1, 124);
	emitJournalCall(p, c.cpu, PPC_R12, size);
	*p++ = PPC_LWZ(PPC_R10, 1, 108);
	*p++ = PPC_LWZ(PPC_R11, 1, 120);
	*p++ = PPC_LWZ(PPC_R12, 1, 124);
}

// P14/P15 shared: guard EA (PPC_R12) against the cached-descriptor page window,
// optionally also that EA + spanBytes stays in the same 1 MB page, then resolve
// the descriptor. On the fall-through (hit) PPC_R10 = hostBase and PPC_R11 =
// (EA & mask) with the low bits cleared to `alignMe` (29 => &~3, 30 => &~1,
// 31 => no clear). EA stays in PPC_R12. Clobbers r10, r11.
//
// A miss no longer bails to the interpreter. Each miss test
// is a forward conditional branch whose target is left open: the placeholder
// word already carries the branch condition (BGT for "page outside the window",
// BNE for "run straddles a 1 MB page") with a zero displacement, and the
// caller ORs the real displacement in (patchMissSlots) once it has emitted its
// slowRead C path -- the same "miss falls to a slow C call, no round trip"
// shape as the ARM9 P16 guard. Returns the number of slots written (1 or 2)
// into missSlots[].
int JitTraceCtx::emitPageResolve(u32 spanBytes, u8 alignMe, u32** missSlots)
{
	JIT_STAT_SCOPE(*this, JCS_MEMGUARD, false);
	u32*& p = emitPtr;
	int nMiss = 0;
	const u32 lo   = cpu.pageDescLo;
	const u32 span = cpu.pageDescHi - cpu.pageDescLo;

	// lo <= (EA >> 20) <= hi. A half load also keeps EA bit 0 on top of the page
	// number: an odd one goes to the slow path (emitHalfFix()).
	if (alignMe == 30) *p++ = PPC_RLWINM(PPC_R10, PPC_R12, 12, 19, 31);
	else               *p++ = PPC_SRWI(PPC_R10, PPC_R12, 20);
	*p++ = PPC_ADDI(PPC_R10, PPC_R10, -(s32)lo);        // page - lo
	*p++ = PPC_CMPLI(0, PPC_R10, span);                 // unsigned > span => out of window
	missSlots[nMiss++] = p;
	*p++ = PPC_BGT(0);                                  // -> caller's slow path

	// whole run in one 1 MB page: (EA + spanBytes) >> 20 == EA >> 20
	if (spanBytes) {
		*p++ = PPC_ADDI(PPC_R11, PPC_R12, (s32)spanBytes);
		*p++ = PPC_SRWI(PPC_R11, PPC_R11, 20);
		*p++ = PPC_SRWI(PPC_R10, PPC_R12, 20);          // reload page (r10 was page-lo)
		*p++ = PPC_CMPW(0, PPC_R10, PPC_R11);
		missSlots[nMiss++] = p;
		*p++ = PPC_BNE(0);                              // -> caller's slow path
		*p++ = PPC_ADDI(PPC_R10, PPC_R10, -(s32)lo);    // back to page - lo
	}

	// descriptor = pageDescBase[(page - lo) * 8] : { hostBase@+0, mask@+4 }
	*p++ = PPC_RLWINM(PPC_R10, PPC_R10, 3, 0, 28);      // (page - lo) * 8
	// The table's low half folds into the two lwz displacements (ha/lo):
	// addis r11, r10, ha ; lwz lo(r11) ; lwz lo+4(r11).
	const s32 descLo = (s32)(s16)(cpu.pageDescBase & 0xFFFF);
	s32 d = 0;
	if ((s32)(s16)cpu.pageDescBase == (s32)cpu.pageDescBase) {
		*p++ = PPC_ADDI(PPC_R11, PPC_R10, (s32)cpu.pageDescBase);
	} else if (descLo <= 0x7FFF - 4) {
		*p++ = PPC_ADDIS(PPC_R11, PPC_R10, (cpu.pageDescBase + 0x8000) >> 16);
		d = descLo;
	} else {
		*p++ = PPC_LIS(PPC_R11, cpu.pageDescBase >> 16);
		if (cpu.pageDescBase & 0xFFFF) *p++ = PPC_ORI(PPC_R11, PPC_R11, cpu.pageDescBase & 0xFFFF);
		*p++ = PPC_ADD(PPC_R11, PPC_R11, PPC_R10);
	}
	*p++ = PPC_LWZ(PPC_R10, PPC_R11, d);                // hostBase
	*p++ = PPC_LWZ(PPC_R11, PPC_R11, d + 4);            // mask
	*p++ = PPC_AND(PPC_R11, PPC_R12, PPC_R11);          // EA & mask (unaligned)
	if (alignMe < 31) *p++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 0, alignMe);
	return nMiss;
}

// Point every emitPageResolve miss branch at `target` (the caller's slow path).
// Each placeholder already holds its condition with a zero displacement.
static void patchMissSlots(u32* const* missSlots, int nMiss, const u32* target)
{
	for (int i = 0; i < nMiss; i++)
		*missSlots[i] |= (u32)((target - missSlots[i]) * 4) & 0xFFFC;
}

// =========================================================================
// P16 ARM9 accesses: predicted region inline, everything else out of line
// =========================================================================
// The old inline guard tested DTCM, main RAM and (loads) ITCM at every site
// and carried the slowRead / slowWrite C call and SMC bail inline -- ~52 PPC
// words per word LDR, ~64 per STR, most of it never executed. A site now
// inlines only the region memPredict names and branches to a cold stub at the
// block's tail for any other address; the stub calls the cache's shared thunk
// (jitEmitMemThunks()), which resolves DTCM -> main RAM -> ITCM -> C call in
// the old order, reading the DTCM window live. The access each address gets
// is unchanged; only where the code sits is.

// The ARM9 region decode baked at emit time (a TCM move flushes the cache).
namespace {
struct Arm9Regions { u32 region; s32 tag; bool odd, reach, inMain, inItcm, narrowMain; u32 mainMb; };
}
static Arm9Regions jitArm9Regions(const JitCpuProfile& cpu)
{
	Arm9Regions g;
	g.region = *(const volatile u32*)(uintptr_t)cpu.arm9DtcmRegionPtr;
	g.odd    = *(const volatile u32*)(uintptr_t)cpu.arm9DtcmOddPtr != 0;
	// _MMU_*<ARM9> compares (addr & ~0x3FFF) == MMU.DTCMRegion against the
	// full value, so a window base with any of bits 0..13 set never matches.
	g.reach  = (g.region & 0x3FFFu) == 0;
	g.tag    = (s32)(g.region >> 14);
	g.inMain = g.reach && (g.region & 0x0F000000u) == 0x02000000u;
	g.inItcm = g.reach && g.region < 0x02000000u;
	g.mainMb = (u32)__builtin_clz(cpu.arm9MainMask);   // top set bit of the mirror mask
	// The window sits in a main-RAM mirror (the SDK's 0x027E0000), not in the
	// RAM's own 0x02000000 + size: a main-RAM site tests that range alone and
	// needs no DTCM exclusion (see emitArm9Predicted()).
	g.narrowMain = g.inMain && g.tag <= 0x7FFF &&
	               (g.region - 0x02000000u) > cpu.arm9MainMask;
	return g;
}

u8 JitTraceCtx::arm9RegionOf(u32 ea) const
{
	const u32 region = *(const volatile u32*)(uintptr_t)cpu.arm9DtcmRegionPtr;
	if ((ea & ~0x3FFFu) == region) return JIT_MEMP_DTCM;
	if ((ea & 0x0F000000u) == 0x02000000u) return JIT_MEMP_MAIN;
	if (ea < 0x02000000u) return JIT_MEMP_ITCM;
	return JIT_MEMP_MAIN;
}

// cr0 EQ <=> the address in src lies in the (baked, reachable) DTCM window.
// Clobbers r10 (and r11 when the tag does not fit a cmpwi immediate).
static void emitDtcmTest(u32*& p, const Arm9Regions& g, u8 src)
{
	if (g.tag <= 0x7FFF) {
		*p++ = PPC_SRWI(PPC_R10, src, 14);
		*p++ = PPC_CMPWI(0, PPC_R10, g.tag);
	} else {
		*p++ = PPC_RLWINM(PPC_R10, src, 0, 0, 17);
		jitImm32(p, PPC_R11, g.region);
		*p++ = PPC_CMPW(0, PPC_R10, PPC_R11);
	}
}

// Inline test for the one region `pred` (JIT_MEMP_*) of an access at EA (r12)
// .. EA + span: DTCM; main RAM, excluding the DTCM window when it overlays
// main RAM (DTCM has priority); ITCM (single constant-EA loads), excluding the
// window when it overlays that range. With span, both ends must be inside (and
// for main RAM, inside one 1 MB page -- the run is <= 60 bytes, so a window
// that misses both ends misses the run). alignTest also sends an unaligned EA
// out (word loads, whose rotate the thunk does); for DTCM and main RAM it is
// folded into the region compare (one rotate keeps the region field and EA
// bits 0..1 side by side). Main RAM then compares the whole top byte, not just
// its low nibble: a 0x12..0xF2 mirror word load goes to the thunk, which reads
// the same main-RAM word. Every way out is a placeholder
// branch in s.miss; on the fall-through r10 = host base, r11 = the EA's offset
// in the region cleared to alignMe. Returns the region emitted.
static int emitArm9Predicted(JitTraceCtx& c, int pred, u8 alignMe, u32 span, bool alignTest, JitColdStub& s)
{
	JIT_STAT_SCOPE(c, JCS_MEMGUARD, false);
	u32*& p = c.emitPtr;
	const Arm9Regions g = jitArm9Regions(c.cpu);
	if (g.odd) {                                                        // MMU.DTCMOdd: the thunk's C path
		s.miss[s.nMiss++] = p; *p++ = PPC_B(0);
		return JIT_MEMP_DTCM;
	}
	if (pred == JIT_MEMP_DTCM && !g.reach) pred = JIT_MEMP_MAIN;
	if (pred == JIT_MEMP_ITCM && span)     pred = JIT_MEMP_MAIN;
	auto miss = [&](u32 w) { s.miss[s.nMiss++] = p; *p++ = w; };
	u32 base; u8 mb;
	if (pred == JIT_MEMP_DTCM) {
		if (alignTest && !span && g.tag <= 0x7FFF) {
			// (EA >> 14) | (EA & 3) << 18 == tag: in the window and aligned
			*p++ = PPC_RLWINM(PPC_R10, PPC_R12, 18, 12, 31);
			*p++ = PPC_CMPWI(0, PPC_R10, g.tag);
			alignTest = false;
		} else if (span) {
			// Both ends in the window <=> (u32)(EA - region) < 0x4000 - span
			// (the window is 16 KB aligned and span < 0x4000, so the
			// difference cannot wrap between the ends): one unsigned compare.
			const u32 neg = 0u - g.region;
			const u32 ha = (neg + 0x8000u) >> 16, lo = neg & 0xFFFFu;
			if (ha) { *p++ = PPC_ADDIS(PPC_R10, PPC_R12, ha); if (lo) *p++ = PPC_ADDI(PPC_R10, PPC_R10, (s32)(s16)lo); }
			else    *p++ = PPC_ADDI(PPC_R10, PPC_R12, (s32)(s16)lo);
			*p++ = PPC_CMPLI(0, PPC_R10, 0x4000u - span);
			miss(PPC_BGE(0));
		} else {
			emitDtcmTest(p, g, PPC_R12);
		}
		if (!span) miss(PPC_BNE(0));
		base = c.cpu.arm9DtcmBase; mb = 18;
	} else if (pred == JIT_MEMP_ITCM) {
		if (g.inItcm) { emitDtcmTest(p, g, PPC_R12); miss(PPC_BEQ(0)); }
		*p++ = PPC_SRWI(PPC_R10, PPC_R12, 25);                      // EA < 0x02000000
		*p++ = PPC_CMPWI(0, PPC_R10, 0);
		miss(PPC_BNE(0));
		base = c.cpu.arm9ItcmBase; mb = 17;
	} else if (g.narrowMain) {
		// The DTCM window lies in a mirror: an EA in 0x02000000 .. + size (mask
		// + 1, a power of two) can't be DTCM. One rotate keeps EA >> log2(size)
		// and, for a word load, EA bits 0..1 above it. Mirrors and the window
		// go out: a single access's stub tries the window inline first
		// (s.dtcmAlt, emitColdStubs()), the thunk does the rest in the old
		// order. A run's 1 MB page test keeps both ends in the range.
		const s32 want = (s32)(0x02000000u >> (32 - g.mainMb));
		if (!span && (s.type == JCOLD_LOAD || s.type == JCOLD_STORE)) {
			s.dtcmAlt = 1; s.altAlign = alignMe; s.altChk = alignTest;
		}
		if (alignTest && !span) {
			*p++ = PPC_RLWINM(PPC_R10, PPC_R12, g.mainMb, 30 - g.mainMb, 31);
			alignTest = false;
		} else {
			*p++ = PPC_RLWINM(PPC_R10, PPC_R12, g.mainMb, 32 - g.mainMb, 31);
		}
		*p++ = PPC_CMPWI(0, PPC_R10, want);
		miss(PPC_BNE(0));
		if (span) {
			*p++ = PPC_SRWI(PPC_R10, PPC_R12, 20);                  // one 1 MB page
			*p++ = PPC_ADDI(PPC_R11, PPC_R12, (s32)span);
			*p++ = PPC_SRWI(PPC_R11, PPC_R11, 20);
			*p++ = PPC_CMPW(0, PPC_R10, PPC_R11);
			miss(PPC_BNE(0));
		}
		base = c.cpu.mainMemBase; mb = (u8)g.mainMb;
	} else {
		// A single access's stub tries the window inline first here too
		// (s.dtcmAlt), wherever the window lies (SM64's 0x023C0000 is inside
		// main RAM itself).
		if (g.reach && !span && (s.type == JCOLD_LOAD || s.type == JCOLD_STORE)) {
			s.dtcmAlt = 1; s.altAlign = alignMe; s.altChk = alignTest;
		}
		if (g.inMain) { emitDtcmTest(p, g, PPC_R12); miss(PPC_BEQ(0)); }
		if (alignTest && !span) {
			*p++ = PPC_RLWINM(PPC_R10, PPC_R12, 8, 22, 31);         // (EA >> 24) | (EA & 3) << 8 == 2
			alignTest = false;
		} else {
			*p++ = PPC_RLWINM(PPC_R10, PPC_R12, 8, 28, 31);         // (EA >> 24) & 0xF == 2
		}
		*p++ = PPC_CMPWI(0, PPC_R10, 2);
		miss(PPC_BNE(0));
		if (span) {
			*p++ = PPC_SRWI(PPC_R10, PPC_R12, 20);                  // one 1 MB page
			*p++ = PPC_ADDI(PPC_R11, PPC_R12, (s32)span);
			*p++ = PPC_SRWI(PPC_R11, PPC_R11, 20);
			*p++ = PPC_CMPW(0, PPC_R10, PPC_R11);
			miss(PPC_BNE(0));
			if (g.inMain) {                                         // ...whose end is not DTCM
				*p++ = PPC_ADDI(PPC_R10, PPC_R12, (s32)span);
				emitDtcmTest(p, g, PPC_R10);
				miss(PPC_BEQ(0));
			}
		}
		base = c.cpu.mainMemBase; mb = (u8)g.mainMb;
	}
	if (alignTest) { *p++ = PPC_ANDI_(0, PPC_R12, 3); miss(PPC_BNE(0)); }
	jitImm32(p, PPC_R10, base);
	*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, mb, alignMe);
	return pred;
}

// dst <- host [rA + rB], byte-swapped, with the access's sign extension.
static void emitLoadOp(u32*& p, u8 dst, u8 rA, u8 rB, u32 size, bool signExt)
{
	if (size == 4) {
		*p++ = PPC_LWBRX(dst, rA, rB);
	} else if (size == 2) {
		*p++ = PPC_LHBRX(dst, rA, rB);
		if (signExt) *p++ = PPC_EXTSH(dst, dst);
	} else {
		*p++ = PPC_LBZX(dst, rA, rB);
		if (signExt) *p++ = PPC_EXTSB(dst, dst);
	}
}
static void emitStoreOp(u32*& p, u8 val, u8 rA, u8 rB, u32 size)
{
	if (size == 4)      *p++ = PPC_STWBRX(val, rA, rB);
	else if (size == 2) *p++ = PPC_STHBRX(val, rA, rB);
	else                *p++ = PPC_STBZX (val, rA, rB);
}
static inline int jitLoadThunk(u32 size, bool signExt, bool wordRotate)
{
	return size == 1 ? (signExt ? JTH_LD_S8 : JTH_LD_U8)
	     : size == 2 ? (signExt ? JTH_LD_S16 : JTH_LD_U16)
	     : (wordRotate ? JTH_LD_U32ROT : JTH_LD_U32);
}

// A single store to IME / IE (r12 = EA, r11 = value) that makes an IRQ takeable is
// refused (blr with cr0 NE, nothing done), like a store onto a code page: the
// site's cold bail ends the run in front of it and the dispatcher interprets it
// (jitIrqStoreStep(), jit_exec.cpp), so the IRQ is taken right after the store
// even if the same block closes the window again (IME = 1; IME = 0). Takeable:
// CPSR.I clear, IME set, IE & IF non-zero with the new value. Byte / half stores
// to IE count as enabling everything: a needless refusal is only slow. Clobbers r9, r10.
//
// So is a half / word store to a DMA control register that starts the channel at once:
// the transfer runs before the next instruction. The SDK's MI_Dma* functions clear channel
// 0's source and destination a few instructions after starting it, in the same block (How to
// Train Your Dragon, The Sims 2: no sprites). Any value with the start bit goes to
// jitSmcRefused(), which looks at the mode.
static void emitIrqStoreRefusal(u32*& p, const JitCpuProfile& cpu, u32 size)
{
	if (size > 1) {
		*p++ = PPC_ADDIS(PPC_R10, PPC_R12, 0xFC00);              // off = EA - DMA0CNT (its upper half)
		*p++ = PPC_ADDI(PPC_R10, PPC_R10, size == 4 ? -0xB8 : -0xBA);
		*p++ = PPC_CMPLI(0, PPC_R10, 0x28);
		u32* notDma = p++;                                        // BGE
		*p++ = PPC_RLWINM(PPC_R10, PPC_R11, size == 4 ? 1 : 17, 31, 31) | 1;
		*p++ = PPC_BNELR();
		*notDma = PPC_BGE((u32)((p - notDma) * 4));
	}
	*p++ = PPC_ADDIS(PPC_R10, PPC_R12, 0xFC00);              // off = EA - 0x04000208
	*p++ = PPC_ADDI(PPC_R10, PPC_R10, -0x208);
	*p++ = PPC_CMPLI(0, PPC_R10, 0x0C);
	u32* out = p++;                                           // BGE: not 0x208..0x213
	*p++ = PPC_ANDI_(PPC_R9, PPC_REG_FLAGS, 0x80);
	u32* masked = p++;                                        // BNE: IRQs masked
	jitImm32(p, PPC_R9, cpu.irqRegBase);
	*p++ = PPC_ANDI_(PPC_R10, PPC_R10, 8);
	u32* toIe = p++;                                          // BNE: IE
	*p++ = PPC_ANDI_(PPC_R10, PPC_R11, 1);
	u32* ime0 = p++;                                          // BEQ: IME = 0
	*p++ = PPC_LWZ(PPC_R10, PPC_R9, 8);                       // IE
	u32* toTest = p++;
	*toIe = PPC_BNE((u32)((p - toIe) * 4));
	*p++ = PPC_LWZ(PPC_R10, PPC_R9, 0);                       // IME
	*p++ = PPC_CMPWI(0, PPC_R10, 0);
	u32* ime1 = p++;                                          // BEQ: IME clear
	*p++ = size == 4 ? PPC_OR(PPC_R10, PPC_R11, PPC_R11) : PPC_LI(PPC_R10, -1);
	*toTest = PPC_B((u32)((p - toTest) * 4));
	*p++ = PPC_LWZ(PPC_R9, PPC_R9, 16);                       // IF
	*p++ = PPC_AND(PPC_R10, PPC_R10, PPC_R9) | 1;
	*p++ = PPC_BNELR();
	*out  = PPC_BGE((u32)((p - out) * 4));
	*ime0 = PPC_BEQ((u32)((p - ime0) * 4));
	*ime1 = PPC_BEQ((u32)((p - ime1) * 4));
	*masked = PPC_BNE((u32)((p - masked) * 4));
}

// The same for the GBA, whose stores are emitted inline: emitSmcCheckAndBail() calls this for its
// page test (r12 = EA; cr0 NE = bail; r10, r11 clobbered). IE / IF / IME are 16-bit little-endian
// at GBA_IOREG + 0x200 / 202 / 208. It doesn't know the value: a store to IME with an enabled IRQ
// pending, or to IE with IME set and any IRQ pending, bails; needlessly at worst.
static void emitGbaStoreGuard(u32*& p, u32 flags)
{
	const u32 regs = (u32)(uintptr_t)&MMU.GBA_IOREG[0x200];
	auto load16 = [&](u8 r, u32 off) { jitImm32(p, r, regs + off); *p++ = PPC_LHBRX(r, 0, r); };
	emitSmcPageTest(p, PPC_R12, PPC_R11, PPC_R10, flags, true);
	*p++ = PPC_BNELR();
	*p++ = PPC_ADDIS(PPC_R11, PPC_R12, 0xFC00);              // off = EA - 0x04000200
	*p++ = PPC_ADDI(PPC_R11, PPC_R11, -0x200);
	*p++ = PPC_CMPLI(0, PPC_R11, 0x0A);
	u32* other = p++;                                         // BGE: not 0x200..0x209
	*p++ = PPC_ANDI_(PPC_R10, PPC_REG_FLAGS, 0x80);
	u32* masked = p++;                                        // BNE: IRQs masked
	*p++ = PPC_ANDI_(PPC_R10, PPC_R11, 8);
	u32* toIme = p++;                                         // BNE: IME
	*p++ = PPC_CMPLI(0, PPC_R11, 2);
	u32* notIe = p++;                                         // BGE: IF / WAITCNT
	load16(PPC_R10, 8);
	*p++ = PPC_ANDI_(PPC_R10, PPC_R10, 1);
	*p++ = PPC_BEQLR();                                       // IME clear
	load16(PPC_R10, 2);
	*p++ = PPC_CMPWI(0, PPC_R10, 0);
	*p++ = PPC_BLR();
	*toIme = PPC_BNE((u32)((p - toIme) * 4));
	load16(PPC_R10, 0);
	load16(PPC_R11, 2);
	*p++ = PPC_AND(PPC_R10, PPC_R10, PPC_R11) | 1;
	*p++ = PPC_BLR();
	*other  = PPC_BGE((u32)((p - other) * 4));
	*masked = PPC_BNE((u32)((p - masked) * 4));
	*notIe  = PPC_BGE((u32)((p - notIe) * 4));
	*p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
	*p++ = PPC_BLR();
}

// True if a store of `bytes` of val to IME / IE makes an IRQ takeable: the C form of
// emitIrqStoreRefusal()'s test, for the DS cores. cpu.CPSR must be current.
static bool irqStoreOpens(int core, u32 ea, u32 val, u32 bytes)
{
	const u32 off = ea - 0x04000208u;
	if (off >= 0x0Cu || (core == JIT_ARM9 ? NDS_ARM9 : NDS_ARM7).CPSR.bits.I) return false;
	u32 ie;
	if (off & 8) { if (!MMU.reg_IME[core]) return false; ie = bytes == 4 ? val : ~0u; }
	else         { if (!(val & 1))         return false; ie = MMU.reg_IE[core]; }
	return (ie & MMU.reg_IF[core]) != 0;
}

// True if [ea, ea + bytes) holds a DMA control register that this store sets to start at once
// (ARM9: immediate, GXFIFO; ARM7: immediate). `known`: val is what it stores.
static bool dmaStoreStarts(int core, u32 ea, u32 val, u32 bytes, bool known)
{
	const u32 from = ea & ~3u;
	if (from - 0x04000080u >= 0x60u) return false;
	for (u32 cnt = 0x040000B8u; cnt < 0x040000E0u; cnt += 12) {
		if (cnt < from || cnt >= ea + bytes) continue;
		if (!known) return true;
		if (bytes == 2) { if (!(ea & 2)) return false; val <<= 16; }
		const u32 mode = val >> 27 & 7;
		return bytes > 1 && val >> 31 && (core == JIT_ARM9 ? mode == 0 || mode == 7 : !(mode & 6));
	}
	return false;
}

// Behind JTH_SMC_STORE: a store onto a page that holds compiled code (or shares its
// page flag: the flags cover 64 MB), or one a thunk refused. Returns non-zero, and
// does nothing, if it touches the running block [start, start + len) itself -- the
// rest of that block may be stale after it -- or opens an IRQ window or starts a DMA; the site then
// leaves the block in front of it. Otherwise does the store (JIT_SMC_CHECK_ONLY: the
// site does), whose write hook kills the blocks it hits, and the block goes on:
// which other blocks are compiled at the moment must not show in the timeline.
//
// `site` is the word behind the call: cycles << 16 | instructions << 10 (both up to the
// store) | JIT_SMC_THUMB | JIT_SMC_CHECK_ONLY | bytes. For a refusal the resume state
// goes to the trace frame, where the thunk picks it up.
#define JIT_SMC_THUMB      0x200
#define JIT_SMC_CHECK_ONLY 0x100
template<int CORE>
static bool jitSmcRefused(u32 ea, u32 val, u32 site, u32 start, u32 len)
{
	const JitCpuProfile& cpu = *jitProfile[CORE];
	const u32 bytes = site & 0xFFu;
	if ((ea >> 24) == 4) {
		if (cpu.gbaIrqGuard) return true;
		if (!(site & JIT_SMC_CHECK_ONLY)) { if (irqStoreOpens(CORE, ea, val, bytes) || dmaStoreStarts(CORE, ea, val, bytes, true)) return true; }
		else if (dmaStoreStarts(CORE, ea, 0, bytes, false)) {
			*(u32*)(g_jitTraceFrame + 124) = 0x040000B8u;
			return true;
		}
		else if (ea < 0x04000214u && ea + bytes > 0x04000208u && MMU.reg_IF[CORE] && !(CORE == JIT_ARM9 ? NDS_ARM9 : NDS_ARM7).CPSR.bits.I) {
			// A block store or SWP over IME / IE, values unknown here: leave it to the
			// interpreter whenever an IRQ is waiting. Reported as a store to IME.
			*(u32*)(g_jitTraceFrame + 124) = 0x04000208u;
			return true;
		}
	}
	return (CORE == JIT_ARM9 ? jitCacheArm9 : jitCacheArm7).smcOverlap(ea, bytes, start, len);
}
template<int CORE>
static u32 jitSmcStore(u32 ea, u32 val, u32 site, u32 start, u32 len)
{
	if (jitSmcRefused<CORE>(ea, val, site, start, len)) {
		const u32 insns = (site >> 10) & 0x3Fu;
		*(u32*)(g_jitTraceFrame + 92) += site >> 16;                                // r3
		*(u32*)(g_jitTraceFrame + 116) = start + insns * (site & JIT_SMC_THUMB ? 2 : 4);   // resume PC
		*(u32*)(g_jitTraceFrame + 120) = insns;
		return 1;
	}
	if (!(site & JIT_SMC_CHECK_ONLY)) jitProfile[CORE]->slowWrite(ea, val, site & 0xFFu);
	return 0;
}

// The GBA's loads, r12 = EA (kept), r4 = gbaTimingSite(): JTH_GBA_LD*: value -> r10. JTH_GBA_LDM*:
// r9 = where the words are, little-endian. Both add the access to r3 as gbaTimingData() does. Work RAM
// is read here (LDM: IWRAM, where the stack is); every other area by the profile's C calls. _PF: the code is
// in the cartridge and the prefetch buffer is on, so what a stall costs depends on gbaTiming.pfEnd. Clobber r4-r11.
static void emitGbaLoadThunks(JITCache& c, u32*& p)
{
	const JitCpuProfile& gba = *jitBuildArm7GBAProfile();
	const u32 pfEnd = (u32)(uintptr_t)&gbaTiming.pfEnd, stall = (u32)(uintptr_t)gbaTiming.stall;
	auto ha = [](u32 a) { return (a + 0x8000) >> 16; };
	auto lo = [](u32 a) { return (s32)(s16)(a & 0xFFFF); };
	// r3 += a stall of w cycles, + r7 / 2 if wReg. gbaTimingStall(), clobbers r5-r8.
	auto charge = [&](bool pf, u32 w, bool wReg) {
		if (!pf) {
			if (wReg) { *p++ = PPC_SRWI(PPC_R7, PPC_R7, 1); *p++ = PPC_ADD(PPC_R3, PPC_R3, PPC_R7); }
			*p++ = PPC_ADDI(PPC_R3, PPC_R3, (s32)w);
			return;
		}
		const u32 tab = stall + w * sizeof(GbaStall);
		if (wReg) *p++ = PPC_OR(PPC_R11, PPC_R7, PPC_R7);
		*p++ = PPC_LIS(PPC_R8, ha(pfEnd));
		*p++ = PPC_LBZ(PPC_R6, PPC_R8, lo(pfEnd));
		*p++ = PPC_RLWINM(PPC_R5, PPC_R4, 25, 24, 31);         // the low byte of the pc
		*p++ = PPC_SUBF(PPC_R6, PPC_R5, PPC_R6);
		*p++ = PPC_RLWINM(PPC_R6, PPC_R6, 0, 24, 31);          // dist
		*p++ = PPC_ANDI_(PPC_R7, PPC_R4, GBA_SITE_FIRST);
		*p++ = PPC_OR(PPC_R6, PPC_R6, PPC_R7);
		*p++ = PPC_CMPLI(0, PPC_R6, 16);
		*p++ = PPC_BLT(8);
		*p++ = PPC_LI(PPC_R6, 0);
		*p++ = PPC_RLWINM(PPC_R6, PPC_R6, 5, 23, 25);          // stall[][dist >> 1]
		*p++ = PPC_RLWINM(PPC_R7, PPC_R4, 5, 21, 22);          // stall[code class]
		*p++ = PPC_ADD(PPC_R6, PPC_R6, PPC_R7);
		if (wReg) *p++ = PPC_ADD(PPC_R6, PPC_R6, PPC_R11);
		*p++ = PPC_ADDIS(PPC_R6, PPC_R6, ha(tab));
		*p++ = PPC_LHZ(PPC_R6, PPC_R6, lo(tab));               // left << 8 | end
		*p++ = PPC_RLWINM(PPC_R7, PPC_R6, 24, 24, 31);
		*p++ = PPC_ADD(PPC_R3, PPC_R3, PPC_R7);
		*p++ = PPC_ADD(PPC_R5, PPC_R5, PPC_R6);
		*p++ = PPC_STB(PPC_R5, PPC_R8, lo(pfEnd));
	};
	auto call = [&](u32 fn) {
		*p++ = PPC_MFLR(0);
		*p++ = PPC_STW(0, 1, 112);
		*p++ = PPC_LWZ(PPC_R10, 1, 80);                        // as emitMemPrologue()
		*p++ = PPC_STW(PPC_R29, PPC_R10, 15 * 4);
		*p++ = PPC_STW(PPC_REG_FLAGS, PPC_R10, 16 * 4);
		*p++ = PPC_STW(PPC_R3, 1, 92);
		*p++ = PPC_STW(PPC_R12, 1, 116);
		*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
		jitCallC(p, fn);
		*p++ = PPC_OR(PPC_R10, PPC_R3, PPC_R3);
		*p++ = PPC_LWZ(PPC_R12, 1, 116);
		*p++ = PPC_LWZ(PPC_R3, 1, 92);
		*p++ = PPC_LWZ(0, 1, 112);
		*p++ = PPC_MTLR(0);
	};
	for (int k = 0; k < 12; k++) {
		const int  kind = JTH_LD_U8 + k % 6;
		const bool pf = k >= 6, sx = kind == JTH_LD_S8 || kind == JTH_LD_S16, rot = kind == JTH_LD_U32ROT;
		const u32  size = kind <= JTH_LD_S8 ? 1 : kind <= JTH_LD_S16 ? 2 : 4;
		auto finish = [&]() {                                  // extension, rotation of an unaligned EA
			if (sx) *p++ = size == 1 ? PPC_EXTSB(PPC_R10, PPC_R10) : PPC_EXTSH(PPC_R10, PPC_R10);
			if (size == 2) {                                   // emitHalfFix()
				*p++ = PPC_ANDI_(PPC_R11, PPC_R12, 1);
				*p++ = PPC_BEQ(8);
				*p++ = sx ? PPC_SRAWI(PPC_R10, PPC_R10, 8) : PPC_RLWINM(PPC_R10, PPC_R10, 24, 0, 31);
			}
			if (rot) {                                         // ROR(r10, 8 * (EA & 3))
				*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 3, 27, 28);
				*p++ = PPC_NEG(PPC_R11, PPC_R11);
				*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R11, 0, 31);
			}
			*p++ = PPC_BLR();
		};
		c.memThunk[JTH_GBA_LD + k] = p;
		*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 8, 24, 31);
		for (int ew = 0; ew < 2; ew++) {
			const u32 base = (u32)(uintptr_t)(ew ? MMU.GBA_EWRAM : MMU.GBA_IWRAM);
			*p++ = PPC_CMPLI(0, PPC_R9, ew ? 2 : 3);
			u32* next = p++;
			*p++ = PPC_RLWINM(PPC_R10, PPC_R12, 0, ew ? 14 : 17, jitAlignBit(size));
			*p++ = PPC_ADDIS(PPC_R10, PPC_R10, ha(base));
			if (size == 1) *p++ = PPC_LBZ(PPC_R10, PPC_R10, lo(base));
			else {
				*p++ = PPC_ADDI(PPC_R10, PPC_R10, lo(base));
				emitLoadOp(p, PPC_R10, 0, PPC_R10, size, false);
			}
			charge(pf, !ew ? 2 : size == 4 ? 7 : 4, false);
			finish();
			*next = PPC_BNE((u32)((p - next) * 4));
		}
		call((u32)(uintptr_t)gba.timedRead[size >> 1]);
		finish();
	}
	for (int k = 0; k < 2; k++) {
		c.memThunk[JTH_GBA_LDM + k] = p;
		*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 8, 24, 31);
		*p++ = PPC_CMPLI(0, PPC_R9, 3);
		u32* out = p++;
		*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 0, 17, 29);
		*p++ = PPC_RLWINM(PPC_R7, PPC_R4, 1, 27, 30);          // 2 * (words - 1): one cycle each
		*p++ = PPC_ADD(PPC_R10, PPC_R9, PPC_R7);
		*p++ = PPC_ADD(PPC_R10, PPC_R10, PPC_R7);
		*p++ = PPC_CMPLI(0, PPC_R10, 0x8000);
		u32* wraps = p++;
		*p++ = PPC_ADDIS(PPC_R9, PPC_R9, ha((u32)(uintptr_t)MMU.GBA_IWRAM));
		*p++ = PPC_ADDI(PPC_R9, PPC_R9, lo((u32)(uintptr_t)MMU.GBA_IWRAM));
		charge(k, 2, true);
		*p++ = PPC_BLR();
		*out   = PPC_BNE((u32)((p - out) * 4));
		*wraps = PPC_BGE((u32)((p - wraps) * 4));
		call((u32)(uintptr_t)gba.timedReadBlock);
		*p++ = PPC_OR(PPC_R9, PPC_R10, PPC_R10);
		*p++ = PPC_BLR();
	}
}

// The shared thunks. See JitMemThunk (jit_cache.h) for the calling contract.
// Their C-call paths do exactly what the old inline slow paths did (guest PC
// -> gpr[15], r3 saved at 92(r1), slowRead / slowWrite, word ROR by 8*(EA&3)),
// with LR at 112(r1) and the EA at 116(r1) across the call.
void jitEmitMemThunks(JITCache& c, u32*& p)
{
	const JitCpuProfile& cpu = *c.thunkProfile;
	const u32 regionPtr = cpu.arm9DtcmRegionPtr;
	const u32 mainMb    = cpu.arm9MainMask ? (u32)__builtin_clz(cpu.arm9MainMask) : 0;
	const u32 flags     = (u32)c.smcPageFlags;
	// MMU.DTCMOdd: DTCM only through slowRead / slowWrite. A change flushes the cache from
	// inside a running block, so the thunks must keep their size: a branch over the first word.
	const bool odd      = cpu.arm9DtcmOddPtr && *(const volatile u32*)(uintptr_t)cpu.arm9DtcmOddPtr;

	// cr0 EQ <=> EA (r12) is in the DTCM window, read live. Clobbers r10, rTmp.
	auto liveDtcmTest = [&](u8 rTmp) {
		*p++ = PPC_LIS(PPC_R10, (regionPtr + 0x8000) >> 16);
		*p++ = PPC_LWZ(PPC_R10, PPC_R10, (s32)(s16)(regionPtr & 0xFFFF));
		*p++ = PPC_RLWINM(rTmp, PPC_R12, 0, 0, 17);
		*p++ = PPC_CMPW(0, rTmp, PPC_R10);
	};
	// The old emitMemPrologue(), plus LR.
	auto callPrologue = [&]() {
		*p++ = PPC_MFLR(0);
		*p++ = PPC_STW(0, 1, 112);
		*p++ = PPC_LWZ(PPC_R10, 1, 80);                    // gpr base
		*p++ = PPC_STW(PPC_R29, PPC_R10, 15 * 4);          // guest PC -> gpr[15]
		*p++ = PPC_STW(PPC_REG_FLAGS, PPC_R10, 16 * 4);    // CPSR (irqTakeable() reads I)
		*p++ = PPC_STW(PPC_R3, 1, 92);                     // cycle accumulator
	};
	auto callEpilogue = [&]() {
		*p++ = PPC_LWZ(PPC_R3, 1, 92);
		*p++ = PPC_LWZ(0, 1, 112);
		*p++ = PPC_MTLR(0);
	};
	// Differential builds: journal the store at r12, keeping r11 / r12 / LR.
	auto journal = [&](u32 size) {
		if (!cpu.journalNote) return;
		*p++ = PPC_MFLR(0);
		*p++ = PPC_STW(0, 1, 112);
		*p++ = PPC_STW(PPC_R11, 1, 120);
		*p++ = PPC_STW(PPC_R12, 1, 124);
		emitJournalCall(p, cpu, PPC_R12, size);
		*p++ = PPC_LWZ(PPC_R11, 1, 120);
		*p++ = PPC_LWZ(PPC_R12, 1, 124);
		*p++ = PPC_LWZ(0, 1, 112);
		*p++ = PPC_MTLR(0);
	};

	// jitSmcStore(): r12 = EA, r11 = value, r6 / r7 = the block's start / byte length, the
	// site word at LR. Returns behind it (r3, r12 kept), or, refused, leaves the trace
	// through the SMC tail.
	c.memThunk[JTH_SMC_STORE] = p;
	callPrologue();
	*p++ = PPC_STW(PPC_R12, 1, 124);
	*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
	*p++ = PPC_OR(PPC_R4, PPC_R11, PPC_R11);
	*p++ = PPC_OR(PPC_R5, 0, 0);                             // r0 = LR (callPrologue)
	*p++ = PPC_LWZ(PPC_R5, PPC_R5, 0);
	jitCallC(p, cpu.isaLevel >= 5 ? (u32)&jitSmcStore<JIT_ARM9> : (u32)&jitSmcStore<JIT_ARM7>);
	*p++ = PPC_CMPWI(0, PPC_R3, 0);
	callEpilogue();
	*p++ = PPC_LWZ(PPC_R12, 1, 124);
	*p++ = PPC_BNE(20);
	*p++ = PPC_MFLR(PPC_R10);
	*p++ = PPC_ADDI(PPC_R10, PPC_R10, 4);
	*p++ = PPC_MTLR(PPC_R10);
	*p++ = PPC_BLR();
	*p++ = PPC_LWZ(PPC_R4, 1, 116);
	*p++ = PPC_LWZ(PPC_R10, 1, 120);
	*p++ = PPC_ADD(PPC_R31, PPC_R31, PPC_R10);
	*p = PPC_B((s32)((u8*)c.smcTailAddress - (u8*)p)); p++;

#if defined(JIT_DIFFERENTIAL_TESTING)
	// The I/O registers resolved in the thunks go past the MMU hooks: report the
	// load (value in r10) / bracket the store. All keep r3 and r10..r12 as said.
	auto keepCall = [&](u32 fn, bool args, u8 valReg, u32 size) {
		callPrologue();
		*p++ = PPC_STW(PPC_R11, 1, 120);
		*p++ = PPC_STW(PPC_R12, 1, 124);
		if (args) {
			*p++ = PPC_OR(PPC_R4, valReg, valReg);
			*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
			*p++ = PPC_LI(PPC_R5, (s32)size);
		}
		jitCallC(p, fn);
		callEpilogue();
		*p++ = PPC_LWZ(PPC_R11, 1, 120);
		*p++ = PPC_LWZ(PPC_R12, 1, 124);
	};
	u32* const diffStoreDone = p;                       // instead of a finished store's blr
	keepCall((u32)&jitDiffFastEnd, false, 0, 0);
	*p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
	*p++ = PPC_BLR();
	u32* diffLoadDone[5] = {};                          // by size: instead of a finished load's blr
	for (u32 size = 2; size <= 4; size += 2) {
		diffLoadDone[size] = p;
		*p++ = PPC_STW(PPC_R10, 1, 108);
		callPrologue();
		*p++ = PPC_LWZ(PPC_R4, 1, 108);
		*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
		*p++ = PPC_LI(PPC_R5, (s32)size);
		jitCallC(p, (u32)&jitDiffThunkRead9);
		callEpilogue();
		*p++ = PPC_LWZ(PPC_R10, 1, 108);
		*p++ = PPC_BLR();
	}
	auto storeDone = [&]() { *p = PPC_B((s32)((u8*)diffStoreDone - (u8*)p)); p++; };
	auto loadDone  = [&](u32 size) { *p = PPC_B((s32)((u8*)diffLoadDone[size] - (u8*)p)); p++; };
#else
	auto storeDone = [&]() { *p++ = PPC_BLR(); };
	auto loadDone  = [&](u32) { *p++ = PPC_BLR(); };
#endif

	if (!cpu.arm9DtcmBase) {
		// ARM7 (no TCM): loads are the old out-of-window slowRead path of
		// emitInlineLoad / emitInlineBlockLoad (reached from their cold stubs),
		// stores the old SMC page test + slowWrite (emitArm7ThunkStore).
		for (int k = JTH_LD_U8; k <= JTH_LD_U32ROT; k++) {
			const u32  size = k <= JTH_LD_S8 ? 1 : k <= JTH_LD_S16 ? 2 : 4;
			const bool sx   = k == JTH_LD_S8 || k == JTH_LD_S16;
			const bool rot  = k == JTH_LD_U32ROT;
			c.memThunk[k] = p;
			callPrologue();
			if (rot || size == 2) *p++ = PPC_STW(PPC_R12, 1, 116);
			*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
			*p++ = PPC_LI(PPC_R4, (s32)size);
			jitCallC(p, (u32)cpu.slowRead);
			*p++ = PPC_OR(PPC_R10, PPC_R3, PPC_R3);
			if (sx && size == 1) *p++ = PPC_EXTSB(PPC_R10, PPC_R10);
			if (sx && size == 2) *p++ = PPC_EXTSH(PPC_R10, PPC_R10);
			if (size == 2) emitHalfFix(p, PPC_R10, sx, 116);
			if (rot) {                                          // ROR(R10, 8 * (EA & 3))
				*p++ = PPC_LWZ(PPC_R12, 1, 116);
				*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 30, 31);
				*p++ = PPC_SUBFIC(PPC_R12, PPC_R12, 4);
				*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 3, 27, 28);
				*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R12, 0, 31);
			}
			callEpilogue();
			*p++ = PPC_BLR();
		}
		for (int k = JTH_ST_U8; k <= JTH_STSLOW_U32; k++) {
			const u32 size = k == JTH_ST_U8 ? 1 : k == JTH_ST_U16 ? 2 : 4;
			c.memThunk[k] = p;
			if (k != JTH_STSLOW_U32) {
				emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R10, flags, true);
				*p++ = PPC_BNELR();
			}
#if !defined(JIT_NO_ARM7_MAIN_STORE)
			// Task st-perf: an ARM7 store into main RAM at 0x02xxxxxx (the
			// SDK mic sampler's 0x027FFF90 words, 134/frame in ST) is written
			// straight to MMU.MAIN_MEM when slowWrite's jitInvalidateSMC()
			// would find nothing to do: _MMU_write* stores at
			// adr & _MMU_MAIN_MEM_MASK (fixed 4 MB) and then
			// invalidateSMCRange() walks pages (EA - 132) >> 10 ..
			// (EA + 36) >> 10 -- at most two, never wrapping for a 0x02 top
			// byte -- in both caches; a page whose flag is clear has an empty
			// registry. Any flagged page (either cache), a not-yet-built
			// ARM9 cache, and every other top byte keep the C call.
			if (cpu.mainMemBase) {
				const u32 flags9Ptr = (u32)(uintptr_t)&jitCacheArm9.smcPageFlags;
				const s32 back = -(s32)((JIT_TRACE_MAX_INSTRUCTIONS + 1) * 4);
				u32* toSlow[6]; int nSlow = 0;
				*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 8, 24, 31);       // EA >> 24
				*p++ = PPC_CMPLI(0, PPC_R9, 0x02);
				toSlow[nSlow++] = p++;                                // BNE: not 0x02xxxxxx
				*p++ = PPC_ADDI(PPC_R9, PPC_R12, back);
				emitSmcPageTest(p, PPC_R9, PPC_R9, PPC_R10, flags);
				toSlow[nSlow++] = p++;                                // BNE: ARM7 code, low page
				*p++ = PPC_ADDI(PPC_R9, PPC_R12, 36);
				emitSmcPageTest(p, PPC_R9, PPC_R9, PPC_R10, flags);
				toSlow[nSlow++] = p++;                                // BNE: ARM7 code, high page
				*p++ = PPC_LIS(PPC_R10, (flags9Ptr + 0x8000) >> 16);
				*p++ = PPC_LWZ(PPC_R10, PPC_R10, (s32)(s16)(flags9Ptr & 0xFFFF));
				*p++ = PPC_CMPWI(0, PPC_R10, 0);
				u32* noArm9 = p++;                                    // BEQ: ARM9 cache not built
				*p++ = PPC_ADDI(PPC_R9, PPC_R12, back);
				*p++ = PPC_RLWINM(PPC_R9, PPC_R9, 22, 16, 31);
				*p++ = PPC_LBZX(PPC_R9, PPC_R10, PPC_R9);
				*p++ = PPC_CMPWI(0, PPC_R9, 0);
				toSlow[nSlow++] = p++;                                // BNE: ARM9 code, low page
				*p++ = PPC_ADDI(PPC_R9, PPC_R12, 36);
				*p++ = PPC_RLWINM(PPC_R9, PPC_R9, 22, 16, 31);
				*p++ = PPC_LBZX(PPC_R9, PPC_R10, PPC_R9);
				*p++ = PPC_CMPWI(0, PPC_R9, 0);
				toSlow[nSlow++] = p++;                                // BNE: ARM9 code, high page
				journal(size);
				jitImm32(p, PPC_R10, cpu.mainMemBase);
				*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 0, 10, jitAlignBit(size));   // EA & 0x3FFFFF, aligned
				emitStoreOp(p, PPC_R11, PPC_R10, PPC_R9, size);
				if (k != JTH_STSLOW_U32) *p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
				*p++ = PPC_BLR();
				*noArm9 = PPC_BEQ((u32)((p - noArm9) * 4));
				for (int i = 0; i < nSlow; i++) *toSlow[i] = PPC_BNE((u32)((p - toSlow[i]) * 4));
				// (falls into the WRAM test, which rejects a 0x02 EA, then the C call)
			}
#endif
#if !defined(JIT_NO_ARM7_WRAM_STORE)
			// Task ph-arm7: an aligned store into ARM7 private WRAM
			// (0x03800000..0x03FFFFFF, 64 KB mirrored) is written straight to
			// MMU.ARM7_ERAM. That is exactly what slowWrite ->
			// _MMU_ARM7_write* -> T1Write*(MMU_MEM[1][0x38..0x3F],
			// adr & 0xFFFF) does (the ARM7 page table for those pages is
			// static), minus its jitInvalidateSMC(): an ARM7 page with ARM7
			// code on it is tested here (STSLOW) or was refused above (ST),
			// and the ARM9 cannot see this memory. Unaligned EAs, every
			// other region, and STSLOW onto a code page keep the C call.
			if (cpu.arm7EramBase) {
				u32* toSlow[3]; int nSlow = 0;
				*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 9, 23, 31);       // EA >> 23
				*p++ = PPC_CMPLI(0, PPC_R9, 0x07);
				toSlow[nSlow++] = p++;                                // BNE: not 0x038..0x03F
				if (size > 1) {
					*p++ = PPC_ANDI_(PPC_R9, PPC_R12, size - 1);
					toSlow[nSlow++] = p++;                            // BNE: unaligned
				}
				if (k == JTH_STSLOW_U32) {                            // block store: per-word SMC test
					emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R10, flags);
					toSlow[nSlow++] = p++;                            // BNE: code on the page
				}
				journal(size);
				jitImm32(p, PPC_R10, cpu.arm7EramBase);
				*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 0, 16, 31);       // EA & 0xFFFF
				emitStoreOp(p, PPC_R11, PPC_R10, PPC_R9, size);
				if (k != JTH_STSLOW_U32) *p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
				*p++ = PPC_BLR();
				for (int i = 0; i < nSlow; i++) *toSlow[i] = PPC_BNE((u32)((p - toSlow[i]) * 4));
			}
#endif
			if (k != JTH_STSLOW_U32 && cpu.irqRegBase) emitIrqStoreRefusal(p, cpu, size);
			callPrologue();
			*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
			*p++ = PPC_OR(PPC_R4, PPC_R11, PPC_R11);
			*p++ = PPC_LI(PPC_R5, (s32)size);
			jitCallC(p, (u32)cpu.slowWrite);
			callEpilogue();
			*p++ = PPC_CMPW(0, PPC_R3, PPC_R3);
			*p++ = PPC_BLR();
		}
		c.memThunk[JTH_GBA_STGUARD] = p;
		emitGbaStoreGuard(p, flags);
		emitGbaLoadThunks(c, p);
		return;
	}

	// ---- loads: value -> r10 ----
	for (int k = JTH_LD_U8; k <= JTH_LD_U32ROT; k++) {
		const u32  size = k <= JTH_LD_S8 ? 1 : k <= JTH_LD_S16 ? 2 : 4;
		const bool sx   = k == JTH_LD_S8 || k == JTH_LD_S16;
		const bool rot  = k == JTH_LD_U32ROT;
		const u8   al   = jitAlignBit(size);
		c.memThunk[k] = p;
		u32* toAcc[2];
		liveDtcmTest(PPC_R11);
		u32* notDtcm = p++;
		jitImm32(p, PPC_R10, cpu.arm9DtcmBase);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 18, al);
		toAcc[0] = p++;
		*notDtcm = PPC_BNE((u32)((p - notDtcm) * 4));
		*p++ = PPC_RLWINM(PPC_R10, PPC_R12, 8, 28, 31);         // main RAM
		*p++ = PPC_CMPWI(0, PPC_R10, 2);
		u32* notMain = p++;
		jitImm32(p, PPC_R10, cpu.mainMemBase);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, mainMb, al);
		toAcc[1] = p++;
		*notMain = PPC_BNE((u32)((p - notMain) * 4));
		*p++ = PPC_SRWI(PPC_R10, PPC_R12, 25);                  // ITCM: EA < 0x02000000
		*p++ = PPC_CMPWI(0, PPC_R10, 0);
		u32* toSlow = p++;
		jitImm32(p, PPC_R10, cpu.arm9ItcmBase);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 17, al);
		for (int i = 0; i < 2; i++) *toAcc[i] = PPC_B((u32)((p - toAcc[i]) * 4));
		emitLoadOp(p, PPC_R10, PPC_R10, PPC_R11, size, sx);
		if (rot) {                                              // ROR by 8x == ROL by (-8x) & 31
			*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 3, 27, 28);
			*p++ = PPC_NEG(PPC_R11, PPC_R11);
			*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R11, 0, 31);
		}
		*p++ = PPC_BLR();
		// slowRead C call
		*toSlow = PPC_BNE((u32)((p - toSlow) * 4));
		if (size > 1 && cpu.ioRegBase) {
			// Task jit-divio: an aligned half / word load from the divider / sqrt
			// block (0x04000280..0x040002BF; plain I/O page reads -- the busy bits
			// are cleared by the sequencer, not on read) or from IME / IE / IF
			// (16-bit: IME only) is what MMU_ARM9_hotRead returns for it. The
			// DTCM window was taken above; an aligned EA needs no rotate.
			u32* toC[5]; int nC = 0;
			*p++ = PPC_ADDIS(PPC_R10, PPC_R12, 0xFC00);              // off = EA - 0x04000200
			*p++ = PPC_ADDI(PPC_R10, PPC_R10, -0x200);
			*p++ = PPC_CMPLI(0, PPC_R10, 0xC0);
			toC[nC++] = p++;                                          // BGE: not 0x200..0x2BF
			*p++ = PPC_ANDI_(PPC_R11, PPC_R12, size - 1);
			toC[nC++] = p++;                                          // BNE: unaligned
			*p++ = PPC_CMPLI(0, PPC_R10, 0x80);
			u32* toIrq = p++;
			jitImm32(p, PPC_R11, cpu.ioRegBase + 0x200);
			emitLoadOp(p, PPC_R10, PPC_R11, PPC_R10, size, sx);
			loadDone(size);
			*toIrq = PPC_BLT((u32)((p - toIrq) * 4));
			for (u32 r = 0; r < (size == 4 ? 3u : 1u); r++) {
				static const u8 regOff[3] = { 0x08, 0x10, 0x14 };    // IME, IE, IF
				*p++ = PPC_CMPLI(0, PPC_R10, regOff[r]);
				u32* next = p++;
				jitImm32(p, PPC_R11, cpu.irqRegBase + (size == 4 ? 8 * r : 2));
				if (size == 4) *p++ = PPC_LWZ(PPC_R10, PPC_R11, 0);
				else {
					*p++ = PPC_LHZX(PPC_R10, 0, PPC_R11);              // (u16)reg_IME
					if (sx) *p++ = PPC_EXTSH(PPC_R10, PPC_R10);
				}
				loadDone(size);
				if (r + 1 < (size == 4 ? 3u : 1u)) *next = PPC_BNE((u32)((p - next) * 4));
				else toC[nC++] = next;
			}
			for (int i = 0; i < nC; i++)
				*toC[i] = (i == 0 ? PPC_BGE(0) : PPC_BNE(0)) | (u32)(((p - toC[i]) * 4) & 0xFFFC);
		}
		if (odd) *c.memThunk[k] = PPC_B((u32)((p - c.memThunk[k]) * 4));
		callPrologue();
		if (rot) *p++ = PPC_STW(PPC_R12, 1, 116);
		*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
		*p++ = PPC_LI(PPC_R4, (s32)size);
		jitCallC(p, (u32)cpu.slowRead);
		*p++ = PPC_OR(PPC_R10, PPC_R3, PPC_R3);
		if (sx && size == 1) *p++ = PPC_EXTSB(PPC_R10, PPC_R10);
		if (sx && size == 2) *p++ = PPC_EXTSH(PPC_R10, PPC_R10);
		if (rot) {                                              // ROR(R10, 8 * (EA & 3))
			*p++ = PPC_LWZ(PPC_R12, 1, 116);
			*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 30, 31);
			*p++ = PPC_SUBFIC(PPC_R12, PPC_R12, 4);
			*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 3, 27, 28);
			*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R12, 0, 31);
		}
		callEpilogue();
		*p++ = PPC_BLR();
	}

	// ---- stores: value in r11; cr0 EQ done / NE SMC refusal ----
	for (int k = JTH_ST_U8; k <= JTH_ST_U32; k++) {
		const u32 size = k == JTH_ST_U8 ? 1 : k == JTH_ST_U16 ? 2 : 4;
		const u8  al   = jitAlignBit(size);
		c.memThunk[k] = p;
		liveDtcmTest(PPC_R9);                                   // DTCM: never holds JIT code
		u32* notDtcm = p++;
		journal(size);
		jitImm32(p, PPC_R10, cpu.arm9DtcmBase);
		*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 0, 18, al);
		emitStoreOp(p, PPC_R11, PPC_R10, PPC_R9, size);
		*p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
		*p++ = PPC_BLR();
		*notDtcm = PPC_BNE((u32)((p - notDtcm) * 4));
		*p++ = PPC_RLWINM(PPC_R10, PPC_R12, 8, 28, 31);         // main RAM, SMC-guarded
		*p++ = PPC_CMPWI(0, PPC_R10, 2);
		u32* toSlow = p++;
		emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R10, flags);
		*p++ = PPC_BNELR();
		journal(size);
		jitImm32(p, PPC_R10, cpu.mainMemBase);
		*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 0, mainMb, al);
		emitStoreOp(p, PPC_R11, PPC_R10, PPC_R9, size);
		*p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
		*p++ = PPC_BLR();
		// SMC guard + slowWrite C call (every other region, ITCM included)
		*toSlow = PPC_BNE((u32)((p - toSlow) * 4));
		if (odd) *c.memThunk[k] = PPC_B((u32)((p - c.memThunk[k]) * 4));
		emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R10, flags, true);
		*p++ = PPC_BNELR();
		if (k == JTH_ST_U32 && cpu.gxWrite32) {
			// Task jit-ioport: an aligned word to the GXFIFO / command ports
			// (0x04000400..0x040005CF; MKDS ~2.4k a frame) calls gxWrite32,
			// which does what slowWrite's I/O decode leads to for them.
			*p++ = PPC_ADDIS(PPC_R10, PPC_R12, 0xFC00);              // EA - 0x04000400
			*p++ = PPC_ADDI(PPC_R10, PPC_R10, -0x400);
			*p++ = PPC_CMPLI(0, PPC_R10, 0x1CC);
			u32* notGx = p++;
			*p++ = PPC_ANDI_(PPC_R9, PPC_R12, 3);
			u32* notGxAl = p++;
			callPrologue();
			*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
			*p++ = PPC_OR(PPC_R4, PPC_R11, PPC_R11);
			jitCallC(p, (u32)cpu.gxWrite32);
			callEpilogue();
			*p++ = PPC_CMPW(0, PPC_R3, PPC_R3);
			*p++ = PPC_BLR();
			*notGx   = PPC_BGT((u32)((p - notGx) * 4));
			*notGxAl = PPC_BNE((u32)((p - notGxAl) * 4));
		}
		if (cpu.irqRegBase) emitIrqStoreRefusal(p, cpu, size);
		if (size > 1 && cpu.ioRegBase) {
			// Task jit-divio: aligned half / word stores to the divider / sqrt
			// block and IME / IE (16-bit: IME only), done here as
			// MMU_ARM9_hotWrite does them: a divider / sqrt store is a plain I/O
			// page write unless it is a 32-bit DIVDENOM / SQRTPARAM word, which
			// starts the unit (execdiv / execsqrt) and, with REG_IF, calls
			// ioWrite32. IME / IE (arm9WriteIME32 / arm9WriteIE32): request a
			// reschedule, update the register, release a CPU halted in waitIRQ
			// when an enabled IRQ is pending. The DTCM window was taken above.
			u32* toC[3]; int nC = 0;
			u32* toCall[3]; int nCall = 0;
			*p++ = PPC_ADDIS(PPC_R10, PPC_R12, 0xFC00);              // off = EA - 0x04000200
			*p++ = PPC_ADDI(PPC_R10, PPC_R10, -0x200);
			*p++ = PPC_CMPLI(0, PPC_R10, 0xC0);
			toC[nC++] = p++;                                          // BGE: not 0x200..0x2BF
			*p++ = PPC_ANDI_(PPC_R9, PPC_R12, size - 1);
			toC[nC++] = p++;                                          // BNE: unaligned
			*p++ = PPC_CMPLI(0, PPC_R10, 0x80);
			u32* toIrq = p++;
			if (size == 4) {
				*p++ = PPC_RLWINM(PPC_R9, PPC_R10, 0, 0, 28);         // off & ~4
				*p++ = PPC_CMPLI(0, PPC_R9, 0x98);                    // DIVDENOM
				toCall[nCall++] = p++;
				*p++ = PPC_CMPLI(0, PPC_R9, 0xB8);                    // SQRTPARAM
				toCall[nCall++] = p++;
			}
#if defined(JIT_DIFFERENTIAL_TESTING)
			*p++ = PPC_STW(PPC_R10, 1, 108);
			keepCall((u32)&jitDiffThunkBegin9, true, PPC_R11, size);
			*p++ = PPC_LWZ(PPC_R10, 1, 108);
#endif
			jitImm32(p, PPC_R9, cpu.ioRegBase + 0x200);
			emitStoreOp(p, PPC_R11, PPC_R9, PPC_R10, size);
			*p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
			storeDone();
			*toIrq = PPC_BLT((u32)((p - toIrq) * 4));
			// IME, then IE (32-bit) -- both end in the waitIRQ release below
#if defined(JIT_DIFFERENTIAL_TESTING)
			*p++ = PPC_STW(PPC_R10, 1, 108);                          // (the C calls below for the rest bracket anew)
			keepCall((u32)&jitDiffThunkBegin9, true, PPC_R11, size);
			*p++ = PPC_LWZ(PPC_R10, 1, 108);
#endif
			*p++ = PPC_CMPLI(0, PPC_R10, 0x08);
			u32* notIme = p++;
			if (size == 2) *p++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 16, 31);
			jitImm32(p, PPC_R9, cpu.ioRegBase + 0x208);
			*p++ = PPC_STWBRX(PPC_R11, 0, PPC_R9);                    // I/O page word = val
			jitImm32(p, PPC_R9, cpu.irqRegBase);
			*p++ = PPC_LWZ(PPC_R10, PPC_R9, 0);                       // old IME
			*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 31, 31);           // new = val & 1
			*p++ = PPC_STW(PPC_R11, PPC_R9, 0);
			*p++ = PPC_CMPWI(0, PPC_R11, 0);
			u32* imeDone0 = p++;                                      // BEQ: new == 0
			*p++ = PPC_CMPW(0, PPC_R10, PPC_R11);
			u32* imeDone1 = p++;                                      // BEQ: unchanged
			u32* toPend = p++;                                        // B: IE & IF test
			u32* ieDone = nullptr;
			if (size == 4) {
				*notIme = PPC_BNE((u32)((p - notIme) * 4));
				*p++ = PPC_CMPLI(0, PPC_R10, 0x10);
				notIme = p++;                                         // BNE: not IE
				jitImm32(p, PPC_R9, cpu.irqRegBase);
				*p++ = PPC_STW(PPC_R11, PPC_R9, 8);                   // IE = val
				*p++ = PPC_LWZ(PPC_R10, PPC_R9, 0);
				*p++ = PPC_CMPWI(0, PPC_R10, 0);
				ieDone = p++;                                         // BEQ: IME clear
				*toPend = PPC_B((u32)((p - toPend) * 4));
				toPend = nullptr;
			}
			if (toPend) *toPend = PPC_B((u32)((p - toPend) * 4));
			*p++ = PPC_LWZ(PPC_R10, PPC_R9, 8);                       // IE & IF pending?
			*p++ = PPC_LWZ(PPC_R11, PPC_R9, 16);
			*p++ = PPC_AND(PPC_R10, PPC_R10, PPC_R11);
			*p++ = PPC_CMPWI(0, PPC_R10, 0);
			u32* pendDone = p++;                                      // BEQ: nothing pending
			jitImm32(p, PPC_R9, cpu.waitIrq);
			*p++ = PPC_LI(PPC_R10, 0);
			*p++ = PPC_STW(PPC_R10, PPC_R9, 0);                       // waitIRQ = FALSE
			u32* const toDone[4] = { imeDone0, imeDone1, ieDone, pendDone };
			for (u32* b : toDone)
				if (b) *b = PPC_BEQ((u32)((p - b) * 4));
			jitImm32(p, PPC_R9, cpu.reschedFlag);                     // NDS_Reschedule()
			*p++ = PPC_LI(PPC_R10, 1);
			*p++ = PPC_STB(PPC_R10, PPC_R9, 0);
			*p++ = PPC_CMPW(0, PPC_R12, PPC_R12);
			storeDone();
			if (size == 4) {
				*notIme = PPC_BNE((u32)((p - notIme) * 4));
				*p++ = PPC_CMPLI(0, PPC_R10, 0x14);                   // IF
				toCall[nCall++] = p++;
			} else {
				toC[nC++] = notIme;
			}
			if (size == 4) {
				u32* skip = p++;                                      // B: C path (rest of 0x200..0x27F)
				for (int i = 0; i < nCall; i++) *toCall[i] = PPC_BEQ((u32)((p - toCall[i]) * 4));
				callPrologue();
				*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
				*p++ = PPC_OR(PPC_R4, PPC_R11, PPC_R11);
				jitCallC(p, (u32)cpu.ioWrite32);
				callEpilogue();
				*p++ = PPC_CMPW(0, PPC_R3, PPC_R3);
				*p++ = PPC_BLR();
				*skip = PPC_B((u32)((p - skip) * 4));
			}
			for (int i = 0; i < nC; i++)
				*toC[i] = (i == 0 ? PPC_BGE(0) : PPC_BNE(0)) | (u32)(((p - toC[i]) * 4) & 0xFFFC);
		}
		callPrologue();
		*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
		*p++ = PPC_OR(PPC_R4, PPC_R11, PPC_R11);
		*p++ = PPC_LI(PPC_R5, (s32)size);
		jitCallC(p, (u32)cpu.slowWrite);
		callEpilogue();
		*p++ = PPC_CMPW(0, PPC_R3, PPC_R3);
		*p++ = PPC_BLR();
	}

	// ---- slowWrite only (block-store slow loop; its SMC tests ran already) ----
	c.memThunk[JTH_STSLOW_U32] = p;
	callPrologue();
	*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
	*p++ = PPC_OR(PPC_R4, PPC_R11, PPC_R11);
	*p++ = PPC_LI(PPC_R5, 4);
	jitCallC(p, (u32)cpu.slowWrite);
	callEpilogue();
	*p++ = PPC_BLR();

	// ---- gxfifoWriteN only (a block store's whole run in the GXFIFO port) ----
	if (cpu.gxfifoWriteN) {
		c.memThunk[JTH_GXFIFO_N] = p;
		callPrologue();
		*p++ = PPC_OR(PPC_R3, PPC_R12, PPC_R12);
		*p++ = PPC_OR(PPC_R4, PPC_R11, PPC_R11);
		jitCallC(p, (u32)cpu.gxfifoWriteN);
		callEpilogue();
		*p++ = PPC_BLR();
	}
}

JitColdStub& JitTraceCtx::addCold(u8 type)
{
	static JitColdStub s_spill;                      // overflow sink (block is then dropped)
	JitColdStub& s = coldCount < JIT_MAX_COLD ? cold[coldCount] : (coldOverflow = true, s_spill);
	coldCount += coldCount < JIT_MAX_COLD;
	memset(&s, 0, sizeof s);
	s.type   = type;
	s.cycles = cyclesAccum;
	s.icount = instrCount;
	s.pc     = currentPC;
	return s;
}

// P16: full ARM9 single load. See jit_trace.h. EA in PPC_R12. Hit: the
// predicted region's test and one indexed load straight into rd's pinned
// register; anything else (or an unaligned rotating word load) goes to the
// cold stub, `bl LD thunk ; mr rd, r10 ; b back`.
void JitTraceCtx::emitArm9Load(u8 rd, u32 size, bool signExt, bool wordRotate, bool writeback, u8 rn)
{
	u32*& p = emitPtr;
	const u8 hRd = hostRegFor(rd);
	const int pred = memPredict;
	memPredict = JIT_MEMP_DTCM;
	JitColdStub& s = addCold(JCOLD_LOAD);
	s.thunk = (u8)jitLoadThunk(size, signExt, wordRotate);
	s.reg   = hRd;
	emitArm9Predicted(*this, pred, jitAlignBit(size), 0, size == 4 && wordRotate, s);
	s.op = p;
	{
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	emitLoadOp(p, hRd, PPC_R10, PPC_R11, size, signExt);
	}
	s.back = p;
	// (the caller excludes rd == rn with writeback)
	if (writeback) *p++ = PPC_LWZ(hostRegFor(rn), 1, 104);
}

// P14: inline RAM load. See jit_trace.h. eaReg == PPC_R12 by contract.
bool JitTraceCtx::emitInlineLoad(u8 rd, u8 eaReg, u32 size, bool signExt, bool wordRotate, u32& lockedMask)
{
	(void)eaReg;                                  // contract: EA is in PPC_R12
	if (cpu.arm9DtcmBase) {                        // P16 ARM9 two-region path
		(void)lockedMask;
		emitArm9Load(rd, size, signExt, wordRotate, /*writeback=*/false, /*rn=*/0);
		return true;
	}
	if (gbaThunks()) {
		JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
		const int t = (gbaCodeClass(currentPC) ? JTH_GBA_LD_PF : JTH_GBA_LD) + jitLoadThunk(size, signExt, wordRotate) - JTH_LD_U8;
		gbaLoadSize = (u8)size;
		*emitPtr++ = PPC_LI(PPC_R4, (s32)gbaSite(1));
		*emitPtr = PPC_BL((s32)((u8*)cache.memThunk[t] - (u8*)emitPtr)); emitPtr++;
		const u8 h = writeReg(rd, /*fullOverwrite=*/true, lockedMask);
		*emitPtr++ = PPC_OR(h, PPC_R10, PPC_R10);
		return true;
	}
	if (!cpu.pageDescBase) return false;
	u32*& p = emitPtr;

	u32* miss[2];
	const int nMiss = emitPageResolve(/*spanBytes=*/0, size == 4 ? 29 : size == 2 ? 30 : 31, miss);

	// Guest registers are pinned (writeReg just names the fixed host slot), so
	// the fast and slow paths below both commit into this one register.
	const u8 hDst = writeReg(rd, /*fullOverwrite=*/true, lockedMask);

	// DS ARM7: the slow path below lives in the cache's LD thunk, reached from
	// a cold stub at the block's tail (`bl LD thunk ; mr rd, r10 ; b back`).
	JitColdStub* cs = nullptr;
	if (arm7Thunks()) {
		cs = &addCold(JCOLD_LOAD);
		cs->thunk = (u8)jitLoadThunk(size, signExt, wordRotate);
		cs->reg   = hDst;
		for (int k = 0; k < nMiss; k++) cs->miss[cs->nMiss++] = miss[k];
	}

	// ---- fast: descriptor hit, inline load ----
	u32* toEnd = nullptr;
	{
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	if (size == 4) {
		*p++ = PPC_LWBRX(hDst, PPC_R10, PPC_R11);
		// ARM OP_LDR rotates an unaligned word: ROR(word, 8 * (EA & 3)). The
		// caller passes wordRotate to match its own slow path exactly (THUMB
		// PC/SP-relative loads have a word-aligned EA and pass false).
		if (wordRotate) {
			*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 3, 27, 28); // 8 * (EA & 3)
			*p++ = PPC_NEG(PPC_R11, PPC_R11);               // ROL by -8x & 31 == ROR by 8x
			*p++ = PPC_RLWNM(hDst, hDst, PPC_R11, 0, 31);
		}
	} else if (size == 2) {
		*p++ = PPC_LHBRX(hDst, PPC_R10, PPC_R11);
		if (signExt) *p++ = PPC_EXTSH(hDst, hDst);
	} else {
		*p++ = PPC_LBZX(hDst, PPC_R10, PPC_R11);
		if (signExt) *p++ = PPC_EXTSB(hDst, hDst);
	}
	if (cs) { cs->back = p; return true; }
	toEnd = p++;                                        // B over the slow path
	}

	// ---- slow: EA outside the RAM page window -- I/O,
	// VRAM, BIOS, GBA slot, open bus. Do the access in place through the
	// profile's slowRead C call and keep running the block; this used to end
	// the whole chain with an interpreter bail that re-ran the instruction.
	// Same semantics as emitLoadStoreTail's slow tail: sign-extend inside
	// emitSlowLoad, then the unaligned-word ROR from the stashed EA. Any base
	// writeback is committed by the caller after we return, and rd == rn with
	// writeback never reaches this helper (the caller keeps that form on its
	// own slow tail), so the ordering is unchanged. Clobbers r10..r12, as the
	// helper's contract already allows.
	patchMissSlots(miss, nMiss, p);
	{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, true);
	*p++ = PPC_STW(PPC_R12, 1, 96);                     // stash EA across the call
	emitMemPrologue();
	emitSlowLoad(PPC_R10, PPC_R12, size, signExt);
	if (wordRotate) {                                   // ROR(R10, 8 * (EA & 3))
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 30, 31);
		*p++ = PPC_SUBFIC(PPC_R12, PPC_R12, 4);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 3, 27, 28);
		*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R12, 0, 31);
	}
	emitMemEpilogue();
	*p++ = PPC_OR(hDst, PPC_R10, PPC_R10);
	}

	*toEnd = PPC_B((u32)((p - toEnd) * 4));
	return true;
}

// P16: ARM9 inline block load. See jit_trace.h. Low EA in PPC_R12 (and still
// there afterwards). Hit: the predicted region covering the whole run, then n
// sequential lwbrx into the pinned registers. Otherwise the cold stub repeats
// the block store's whole-run decision (a run wholly in the DTCM window or in
// main RAM, the other region from the predicted one, loads inline there) and
// loads any other run word by word through the LD thunk, which yields what the
// old whole-run guard's per-word slowRead fallback did (reads have no side
// effects in the inline-able regions, and slowRead resolves DTCM priority
// per word itself).
void JitTraceCtx::emitArm9BlockLoad(const u8* regs, u32 n)
{
	u32*& p = emitPtr;
	int pred = memPredict;
	memPredict = JIT_MEMP_DTCM;
	if (pred == JIT_MEMP_ITCM) pred = JIT_MEMP_MAIN;
	JitColdStub& s = addCold(JCOLD_BLOCKLOAD);
	s.thunk = JTH_LD_U32;
	s.n     = (u8)n;
	s.span  = 4 * (n - 1);
	for (u32 k = 0; k < n; k++) s.regs[k] = hostRegFor(regs[k]);
	emitArm9Predicted(*this, pred, /*alignMe=*/29, 4 * (n - 1), false, s);
	{
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	*p++ = PPC_ADD(PPC_R10, PPC_R10, PPC_R11);                     // r10 = host addr of the low word
	for (u32 k = 0; k < n; k++) {
		*p++ = PPC_LWBRX(hostRegFor(regs[k]), 0, PPC_R10);
		if (k + 1 < n) *p++ = PPC_ADDI(PPC_R10, PPC_R10, 4);
	}
	}
	s.back = p;
}

// P15: inline sequential block load (LDM / POP / LDMIA). See jit_trace.h.
bool JitTraceCtx::emitInlineBlockLoad(const u8* regs, u32 n, u8 eaReg, u32& lockedMask)
{
	(void)eaReg;                                  // contract: low EA is in PPC_R12
	if (cpu.arm9DtcmBase) {                        // P16 ARM9 two-region path
		(void)lockedMask;
		emitArm9BlockLoad(regs, n);
		return true;
	}
	if (gbaThunks()) {
		JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
		*emitPtr++ = PPC_LI(PPC_R4, (s32)gbaSite(n));
		*emitPtr = PPC_BL((s32)((u8*)cache.memThunk[gbaCodeClass(currentPC) ? JTH_GBA_LDM_PF : JTH_GBA_LDM] - (u8*)emitPtr)); emitPtr++;
		for (u32 i = 0; i < n; i++) {                       // r9 = the words
			if (i) *emitPtr++ = PPC_LI(PPC_R10, (s32)(4 * i));
			*emitPtr++ = PPC_LWBRX(hostRegFor(regs[i]), i ? PPC_R9 : 0, i ? PPC_R10 : PPC_R9);
		}
		return true;
	}
	if (!cpu.pageDescBase) return false;
	u32*& p = emitPtr;

	u32* miss[2];
	const int nMiss = emitPageResolve(/*spanBytes=*/4 * (n - 1), /*alignMe=*/29, miss);   // LDM: no unaligned rotate

	// DS ARM7: the per-word slow loop below is a cold JCOLD_BLOCKLOAD stub at
	// the block's tail instead, one LD thunk call per word (same EA reloads,
	// low EA back in r12).
	JitColdStub* cs = nullptr;
	if (arm7Thunks()) {
		cs = &addCold(JCOLD_BLOCKLOAD);
		cs->thunk = JTH_LD_U32;
		cs->n     = (u8)n;
		for (u32 k = 0; k < n; k++) cs->regs[k] = hostRegFor(regs[k]);
		for (int k = 0; k < nMiss; k++) cs->miss[cs->nMiss++] = miss[k];
	}

	// ---- fast: r10 = hostBase, r11 = aligned page offset of the low word ----
	u32* toEnd;
	{
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	for (u32 k = 0; k < n; k++) {
		const u8 hgi = writeReg(regs[k], /*fullOverwrite=*/true, lockedMask);
		*p++ = PPC_LWBRX(hgi, PPC_R10, PPC_R11);
		if (k + 1 < n) *p++ = PPC_ADDI(PPC_R11, PPC_R11, 4);
	}
	if (cs) { cs->back = p; return true; }
	toEnd = p++;                                        // B over the slow path
	}

	// ---- slow: the run is outside the RAM page window or
	// straddles a 1 MB page. Per-word slowRead C loop over the whole run,
	// straight into the pinned registers, and the block continues -- the same
	// shape as emitArm9BlockLoad's slow path (and the unpredicated slow LDM
	// this path originally replaced), where it used to be one interpreter bail
	// for the whole instruction. Each word re-reads the low EA from the stash,
	// so a base register in the list (legal only without writeback) being
	// overwritten mid-run is harmless. The raw low EA goes back into r12 on
	// exit, where the fast path leaves it (THUMB LDMIA derives its writeback
	// from r12). Worst case, ARM LDM with 15 registers: ~9 words per register,
	// ~200 words for the whole instruction including the fast path -- inside
	// JIT_MAX_INSTR_RESERVE_WORDS_ARM; THUMB lists are <= 8 registers, inside
	// JIT_MAX_INSTR_RESERVE_WORDS. The ARM9 block load already emits the same
	// per-word loop for the same list sizes.
	patchMissSlots(miss, nMiss, p);
	{
	JIT_STAT_SCOPE(*this, JCS_MEMSLOW, true);
	*p++ = PPC_STW(PPC_R12, 1, 96);                     // stash low EA
	emitMemPrologue();
	for (u32 k = 0; k < n; k++) {
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		if (k) *p++ = PPC_ADDI(PPC_R12, PPC_R12, (s32)(k * 4));
		emitSlowLoad(hostRegFor(regs[k]), PPC_R12, 4, false);
	}
	emitMemEpilogue();
	*p++ = PPC_LWZ(PPC_R12, 1, 96);                     // restore low EA
	}

	*toEnd = PPC_B((u32)((p - toEnd) * 4));
	return true;
}

// P16: full ARM9 single store. See jit_trace.h. EA in PPC_R12; the value is in
// hVal, a pinned guest register. Hit: the predicted region's test, for main
// RAM the SMC page test (compiled code on the page -> the site's cold SMC
// bail), the journal note in differential builds, one indexed store. Any other
// region: the cold stub, `mr r11, hVal ; bl ST thunk ; beq back`, falling into
// the same bail when the thunk refuses.
void JitTraceCtx::emitArm9Store(u32 size, bool writeback, u8 rn, u8 hVal)
{
	u32*& p = emitPtr;
	int pred = memPredict;
	memPredict = JIT_MEMP_DTCM;
	if (pred == JIT_MEMP_ITCM) pred = JIT_MEMP_MAIN;              // ITCM stores keep slowWrite
	JitColdStub& s = addCold(JCOLD_STORE);
	s.thunk = (u8)(size == 4 ? JTH_ST_U32 : size == 2 ? JTH_ST_U16 : JTH_ST_U8);
	s.reg   = hVal;
	const int region = emitArm9Predicted(*this, pred, jitAlignBit(size), 0, false, s);
	if (region == JIT_MEMP_MAIN) {
		JIT_STAT_SCOPE(*this, JCS_SMCGUARD, false);
		emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R8, (u32)cache.smcPageFlags);
		s.smc[s.nSmc++] = p; *p++ = PPC_BNE(0);
	}
	s.n = (u8)size;
	s.op = p;                                                      // DTCM: no SMC test
	{
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	emitJournalKeep(*this, size);
	emitStoreOp(p, hVal, PPC_R10, PPC_R11, size);
	}
	s.back = p;
	// writeback straight into the pinned base register
	if (writeback) *p++ = PPC_LWZ(hostRegFor(rn), 1, 104);
}

// P16: ARM9 inline block store (STM / PUSH / STMIA, non-pc). See jit_trace.h.
// Low EA in PPC_R12 (and still there afterwards); each source register is read
// straight from its pinned host register. Hit: the predicted region covering
// the whole run (main RAM: SMC test of both ends), one journal note for the span,
// n sequential stwbrx. Everything else: the cold stub repeats the old
// whole-run decision (see emitColdStubs()).
void JitTraceCtx::emitArm9BlockStore(const u8* regs, u32 n)
{
	u32*& p = emitPtr;
	const u32 span = 4 * (n - 1);
	int pred = memPredict;
	memPredict = JIT_MEMP_DTCM;
	if (pred == JIT_MEMP_ITCM) pred = JIT_MEMP_MAIN;
	JitColdStub& s = addCold(JCOLD_BLOCKSTORE);
	s.n    = (u8)n;
	s.span = span;
	for (u32 k = 0; k < n; k++) s.regs[k] = hostRegFor(regs[k]);
	const int region = emitArm9Predicted(*this, pred, /*alignMe=*/29, span, false, s);
	if (region == JIT_MEMP_MAIN) {
		JIT_STAT_SCOPE(*this, JCS_SMCGUARD, false);
		const u32 fp = (u32)cache.smcPageFlags;
		emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R8, fp);              // low end
		s.smc[s.nSmc++] = p; *p++ = PPC_BNE(0);
		if (span) {                                                    // the run may cross a 1 KB page
			*p++ = PPC_ADDI(PPC_R9, PPC_R12, (s32)span);
			emitSmcPageTest(p, PPC_R9, PPC_R9, PPC_R8, fp);
			s.smc[s.nSmc++] = p; *p++ = PPC_BNE(0);
		}
	}
	{
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	*p++ = PPC_ADD(PPC_R10, PPC_R10, PPC_R11);                     // host addr of the low word
	emitJournalKeep(*this, 4 * n);
	for (u32 k = 0; k < n; k++) {
		*p++ = PPC_STWBRX(hostRegFor(regs[k]), 0, PPC_R10);
		if (k + 1 < n) *p++ = PPC_ADDI(PPC_R10, PPC_R10, 4);
	}
	}
	s.back = p;
}

// ARM9 user-bank block transfer (LDM/STM with the S bit, no pc). See
// jit_trace.h. The whole run in one main-RAM page (DTCM excluded), and for a
// store neither span end on a page holding compiled code; anything else is a
// placeholder branch in miss[] -- nothing is written before the last of them.
// Main RAM is a flat 4 cycles per word in MMU_timing.h's DS table, so the
// instruction's cyclesForArm() (4 * n) is the interpreter's count.
int JitTraceCtx::emitArm9UserBlockXfer(const u8* regs, u32 n, bool load, s32 usrOfs, u32** miss)
{
	u32*& p = emitPtr;
	const u32 span = 4 * (n - 1);
	JitColdStub s = {};                                            // collects the miss slots only
	emitArm9Predicted(*this, JIT_MEMP_MAIN, /*alignMe=*/29, span, false, s);
	int nMiss = 0;
	for (u32 k = 0; k < s.nMiss; k++) miss[nMiss++] = s.miss[k];
	if (!load) {
		JIT_STAT_SCOPE(*this, JCS_SMCGUARD, false);
		const u32 fp = (u32)cache.smcPageFlags;
		emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R8, fp);              // low end
		miss[nMiss++] = p; *p++ = PPC_BNE(0);
		if (span) {
			*p++ = PPC_ADDI(PPC_R9, PPC_R12, (s32)span);
			emitSmcPageTest(p, PPC_R9, PPC_R9, PPC_R8, fp);
			miss[nMiss++] = p; *p++ = PPC_BNE(0);
		}
	}
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	*p++ = PPC_ADD(PPC_R10, PPC_R10, PPC_R11);                     // host addr of the low word
	if (!load) emitJournalKeep(*this, 4 * n);
	*p++ = PPC_LWZ(PPC_R9, 1, 80);                                 // &cpu.R[0]
	for (u32 k = 0; k < n; k++) {
		const u8 r = regs[k];
		if (r >= 13) {                                             // R13_usr / R14_usr
			const s32 o = usrOfs + 4 * (r - 13);
			if (load) { *p++ = PPC_LWBRX(PPC_R8, 0, PPC_R10); *p++ = PPC_STW(PPC_R8, PPC_R9, o); }
			else      { *p++ = PPC_LWZ(PPC_R8, PPC_R9, o); *p++ = PPC_STWBRX(PPC_R8, 0, PPC_R10); }
		} else if (load) {
			*p++ = PPC_LWBRX(hostRegFor(r), 0, PPC_R10);
		} else {
			*p++ = PPC_STWBRX(hostRegFor(r), 0, PPC_R10);
		}
		if (k + 1 < n) *p++ = PPC_ADDI(PPC_R10, PPC_R10, 4);
	}
	return nMiss;
}

// ARM9 SWP / SWPB. See jit_trace.h. The same main-RAM decision and SMC page
// test as emitArm9Store; the old value is read before the store, so Rd == Rm
// or Rd == Rn needs no care. An unaligned SWP (rotated load) stays slow.
int JitTraceCtx::emitArm9Swap(u32 size, u8 hRd, u8 hRm, u32** miss)
{
	u32*& p = emitPtr;
	JitColdStub s = {};                                            // collects the miss slots only
	emitArm9Predicted(*this, JIT_MEMP_MAIN, jitAlignBit(size), 0, size == 4, s);
	int nMiss = 0;
	for (u32 k = 0; k < s.nMiss; k++) miss[nMiss++] = s.miss[k];
	{
	JIT_STAT_SCOPE(*this, JCS_SMCGUARD, false);
	emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R8, (u32)cache.smcPageFlags);
	miss[nMiss++] = p; *p++ = PPC_BNE(0);
	}
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	emitJournalKeep(*this, size);
	emitLoadOp(p, PPC_R9, PPC_R10, PPC_R11, size, false);
	emitStoreOp(p, hRm, PPC_R10, PPC_R11, size);
	*p++ = PPC_OR(hRd, PPC_R9, PPC_R9);
	return nMiss;
}

// ARM7 user-bank block transfer. See jit_trace.h. ARM7 private WRAM is what
// slowRead/slowWrite reach through the ARM7's static page table for
// 0x038..0x03F (T1Read/WriteLong(MMU.ARM7_ERAM, adr & 0xFFFC)); the ARM9 cannot
// see it, so a store needs only the ARM7's own SMC page test (as the ARM7 store
// thunks' inline WRAM path). Every other region -- main RAM and shared WRAM
// are visible to the ARM9's code cache -- and a run wrapping the 64 KB mirror
// take a miss branch before anything is written.
int JitTraceCtx::emitArm7UserBlockXfer(const u8* regs, u32 n, bool load, s32 usrOfs, u32** miss)
{
	u32*& p = emitPtr;
	const u32 span = 4 * (n - 1);
	int nMiss = 0;
	{
	JIT_STAT_SCOPE(*this, JCS_MEMGUARD, false);
	*p++ = PPC_RLWINM(PPC_R9, PPC_R12, 9, 23, 31);                 // EA >> 23
	*p++ = PPC_CMPLI(0, PPC_R9, 0x07);
	miss[nMiss++] = p; *p++ = PPC_BNE(0);                          // not 0x038..0x03F
	if (span) {
		*p++ = PPC_ADDI(PPC_R9, PPC_R12, (s32)span);
		*p++ = PPC_XOR(PPC_R9, PPC_R9, PPC_R12);
		*p++ = PPC_RLWINM(PPC_R9, PPC_R9, 16, 16, 31) | 1;         // (EA ^ EA+span) >> 16
		miss[nMiss++] = p; *p++ = PPC_BNE(0);                      // wraps the 64 KB mirror
	}
	}
	if (!load) {
		JIT_STAT_SCOPE(*this, JCS_SMCGUARD, false);
		const u32 fp = (u32)cache.smcPageFlags;
		emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R8, fp);              // low end
		miss[nMiss++] = p; *p++ = PPC_BNE(0);
		if (span) {
			*p++ = PPC_ADDI(PPC_R9, PPC_R12, (s32)span);
			emitSmcPageTest(p, PPC_R9, PPC_R9, PPC_R8, fp);
			miss[nMiss++] = p; *p++ = PPC_BNE(0);
		}
	}
	JIT_STAT_SCOPE(*this, JCS_MEMHIT, false);
	jitImm32(p, PPC_R10, cpu.arm7EramBase);
	*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 16, 29);                // EA & 0xFFFC
	*p++ = PPC_ADD(PPC_R10, PPC_R10, PPC_R11);                     // host addr of the low word
	if (!load) emitJournalKeep(*this, 4 * n);
	*p++ = PPC_LWZ(PPC_R9, 1, 80);                                 // &cpu.R[0]
	for (u32 k = 0; k < n; k++) {
		const u8 r = regs[k];
		if (r >= 13) {                                             // R13_usr / R14_usr
			const s32 o = usrOfs + 4 * (r - 13);
			if (load) { *p++ = PPC_LWBRX(PPC_R8, 0, PPC_R10); *p++ = PPC_STW(PPC_R8, PPC_R9, o); }
			else      { *p++ = PPC_LWZ(PPC_R8, PPC_R9, o); *p++ = PPC_STWBRX(PPC_R8, 0, PPC_R10); }
		} else if (load) {
			*p++ = PPC_LWBRX(hostRegFor(r), 0, PPC_R10);
		} else {
			*p++ = PPC_STWBRX(hostRegFor(r), 0, PPC_R10);
		}
		if (k + 1 < n) *p++ = PPC_ADDI(PPC_R10, PPC_R10, 4);
	}
	return nMiss;
}

// Cold-stub whole-run region decision for an ARM9 block transfer at the low
// EA in r12 .. r12 + span: the whole run in the DTCM window -> r10 / r11 = DTCM
// base / offset and a placeholder b to the caller's access (returned; null
// when the window is unreachable); else the fall-through, for a run in main
// RAM within one 1 MB page that does not end in the window (the caller loads
// r10 / r11 for main RAM: no word of a <= 64-byte run between two non-window
// ends can be in the 16 KB window); every other run is a placeholder branch
// in toSlow (at most 4). Clobbers r10, r11.
static u32* emitColdRunRegion(u32*& p, const Arm9Regions& g, u32 dtcmBase, u32 span, u32** toSlow, int& nSlow)
{
	u32* toAcc = nullptr;
	if (g.odd) { toSlow[nSlow++] = p; *p++ = PPC_B(0); return nullptr; }
	if (g.reach) {
		emitDtcmTest(p, g, PPC_R12);
		u32* notDtcm = p++;
		if (span) {
			*p++ = PPC_ADDI(PPC_R10, PPC_R12, (s32)span);
			emitDtcmTest(p, g, PPC_R10);
			toSlow[nSlow++] = p; *p++ = PPC_BNE(0);
		}
		jitImm32(p, PPC_R10, dtcmBase);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 18, 29);
		toAcc = p++;
		*notDtcm = PPC_BNE((u32)((p - notDtcm) * 4));
	}
	*p++ = PPC_RLWINM(PPC_R10, PPC_R12, 8, 28, 31);
	*p++ = PPC_CMPWI(0, PPC_R10, 2);
	toSlow[nSlow++] = p; *p++ = PPC_BNE(0);
	if (span) {
		*p++ = PPC_SRWI(PPC_R10, PPC_R12, 20);
		*p++ = PPC_ADDI(PPC_R11, PPC_R12, (s32)span);
		*p++ = PPC_SRWI(PPC_R11, PPC_R11, 20);
		*p++ = PPC_CMPW(0, PPC_R10, PPC_R11);
		toSlow[nSlow++] = p; *p++ = PPC_BNE(0);
		if (g.inMain) {
			*p++ = PPC_ADDI(PPC_R10, PPC_R12, (s32)span);
			emitDtcmTest(p, g, PPC_R10);
			toSlow[nSlow++] = p; *p++ = PPC_BEQ(0);
		}
	}
	return toAcc;
}

// Emitted by jitCompileTrace() after the block's last exit (the yield stub):
// every cold stub registered during the scan, with its branch slots aimed at
// it. Fails (sets coldOverflow, the block is then not used) if a slot's
// conditional branch cannot reach -- never for a block within the cut budget.
void JitTraceCtx::emitColdStubs()
{
	u32*& p = emitPtr;
	auto aim = [&](u32* slot) {
		const s32 off = (s32)((p - slot) * 4);
		if (off >= 0x8000) coldOverflow = true;
		*slot |= (u32)off & 0xFFFC;
	};
	auto branchTo = [&](u32 w, const u32* target) {                  // b / beq back into the hot path
		const s32 off = (s32)((target - p) * 4);
		if ((w >> 26) == 16 && off < -0x8000) coldOverflow = true;
		*p = w | ((u32)off & ((w >> 26) == 16 ? 0xFFFCu : 0x3FFFFFCu)); p++;
	};
	auto call = [&](int t) { *p = PPC_BL((s32)((u8*)cache.memThunk[t] - (u8*)p)); p++; };
	const u32 fp = (u32)cache.smcPageFlags;
	// jitSmcStore() for the store of stub s, with this block's range; then on to `next`.
	auto callSelf = [&](const JitColdStub& s, u32 size, const u32* next) {
		JIT_STAT_SCOPE(*this, JCS_SMCBAIL, true);
		*p = PPC_BL((s32)((u8*)smcSelf - (u8*)p)); p++;
		*p++ = (s.cycles << 16) | (s.icount << 10) | (thumbMode ? JIT_SMC_THUMB : 0) | size;
		branchTo(PPC_B(0), next);
	};
	smcSelf = nullptr;

	for (u32 i = 0; i < coldCount; i++) {
		JitColdStub& s = cold[i];
		JIT_STAT_SCOPE(*this, JCS_MEMSLOW, true);
		if (s.type >= JCOLD_STORE && s.type != JCOLD_BLOCKLOAD && !smcSelf) {
			static_assert(JIT_TRACE_MAX_INSTRUCTIONS < 64, "site word");
			smcSelf = p;
			*p++ = PPC_LIS(PPC_R6, startPC >> 16);
			*p++ = PPC_ORI(PPC_R6, PPC_R6, startPC & 0xFFFF);
			*p++ = PPC_LI(PPC_R7, (s32)(instrCount * (thumbMode ? 2 : 4)));
			*p = PPC_B((s32)((u8*)cache.memThunk[JTH_SMC_STORE] - (u8*)p)); p++;
		}
		for (u32 k = 0; k < s.nMiss; k++) aim(s.miss[k]);
		if (s.dtcmAlt) {
			// A main-RAM site's EA in the DTCM window: the predicted DTCM
			// path's base / offset, then back to the site's access op (a store
			// skips the SMC test there, as the thunk does for DTCM).
			const Arm9Regions g = jitArm9Regions(cpu);
			u32* toThunk[2]; int nT = 0;
			emitDtcmTest(p, g, PPC_R12);
			toThunk[nT++] = p++;
			if (s.altChk) { *p++ = PPC_ANDI_(PPC_R10, PPC_R12, 3); toThunk[nT++] = p++; }
			jitImm32(p, PPC_R10, cpu.arm9DtcmBase);
			*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 18, s.altAlign);
			branchTo(PPC_B(0), s.op);
			for (int k = 0; k < nT; k++) *toThunk[k] = PPC_BNE((u32)((p - toThunk[k]) * 4));
		}
		switch (s.type) {
		case JCOLD_LOAD:
			call(s.thunk);
			*p++ = PPC_OR(s.reg, PPC_R10, PPC_R10);
			branchTo(PPC_B(0), s.back);
			break;
		case JCOLD_STORE:
			for (u32 k = 0; k < s.nSmc; k++) aim(s.smc[k]);           // (the thunk tests the page again)
			*p++ = PPC_OR(PPC_R11, s.reg, s.reg);
			call(s.thunk);
			branchTo(PPC_BEQ(0), s.back);                             // NE: refused
			callSelf(s, s.n, s.back);
			break;
		case JCOLD_SMCCHECK:
			for (u32 k = 0; k < s.nSmc; k++) aim(s.smc[k]);
			callSelf(s, JIT_SMC_CHECK_ONLY | s.n, s.back);
			break;
		case JCOLD_SMCSTORE:
			for (u32 k = 0; k < s.nSmc; k++) aim(s.smc[k]);
			callSelf(s, s.n, s.back);
			break;
		case JCOLD_BLOCKLOAD:
			if (cpu.arm9DtcmBase) {
				// ARM9: the block store's whole-run decision -- the whole run
				// in the DTCM window, or in main RAM within one 1 MB page and
				// not ending in the window -> one inline run of loads (what the
				// per-word thunk resolves for each of its words); every other
				// run keeps the per-word loop below.
				const Arm9Regions g = jitArm9Regions(cpu);
				u32* toSlow[4]; int nSlow = 0;
				u32* toLoad = emitColdRunRegion(p, g, cpu.arm9DtcmBase, s.span, toSlow, nSlow);
				jitImm32(p, PPC_R10, cpu.mainMemBase);
				*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, g.mainMb, 29);
				if (toLoad) *toLoad = PPC_B((u32)((p - toLoad) * 4));
				*p++ = PPC_ADD(PPC_R10, PPC_R10, PPC_R11);
				for (u32 k = 0; k < s.n; k++) {
					*p++ = PPC_LWBRX(s.regs[k], 0, PPC_R10);
					if (k + 1 < s.n) *p++ = PPC_ADDI(PPC_R10, PPC_R10, 4);
				}
				branchTo(PPC_B(0), s.back);                               // r12: still the low EA
				for (int k = 0; k < nSlow; k++) aim(toSlow[k]);
			}
			*p++ = PPC_STW(PPC_R12, 1, 96);                           // low EA
			for (u32 k = 0; k < s.n; k++) {
				if (k) {
					*p++ = PPC_LWZ(PPC_R12, 1, 96);
					*p++ = PPC_ADDI(PPC_R12, PPC_R12, (s32)(k * 4));
				}
				call(JTH_LD_U32);
				*p++ = PPC_OR(s.regs[k], PPC_R10, PPC_R10);
			}
			*p++ = PPC_LWZ(PPC_R12, 1, 96);
			branchTo(PPC_B(0), s.back);
			break;
		case JCOLD_BLOCKSTORE: {
			// The old whole-run decision: the whole run in the DTCM window ->
			// inline stores; else in main RAM within one 1 MB page and not
			// ending in DTCM -> SMC test of both ends, inline stores; else SMC
			// test of both ends and a slowWrite per word. Code on either end's
			// page: the slowWrites too, unless the run hits this block (bail).
			const Arm9Regions g = jitArm9Regions(cpu);
			u32* toSlow[4]; int nSlow = 0;
			*p++ = PPC_STW(PPC_R12, 1, 96);                           // low EA
			u32* toStore = emitColdRunRegion(p, g, cpu.arm9DtcmBase, s.span, toSlow, nSlow);
			emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R8, fp);
			s.smc[s.nSmc++] = p; *p++ = PPC_BNE(0);
			if (s.span) {
				*p++ = PPC_ADDI(PPC_R9, PPC_R12, (s32)s.span);
				emitSmcPageTest(p, PPC_R9, PPC_R9, PPC_R8, fp);
				s.smc[s.nSmc++] = p; *p++ = PPC_BNE(0);
			}
			jitImm32(p, PPC_R10, cpu.mainMemBase);
			*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, g.mainMb, 29);
			if (toStore) *toStore = PPC_B((u32)((p - toStore) * 4));
			*p++ = PPC_ADD(PPC_R10, PPC_R10, PPC_R11);
			emitJournalKeep(*this, 4 * s.n);
			for (u32 k = 0; k < s.n; k++) {
				*p++ = PPC_STWBRX(s.regs[k], 0, PPC_R10);
				if (k + 1 < s.n) *p++ = PPC_ADDI(PPC_R10, PPC_R10, 4);
			}
			u32* toDone = p++;
			for (int k = 0; k < nSlow; k++) aim(toSlow[k]);
			emitSmcPageTest(p, PPC_R12, PPC_R9, PPC_R8, fp);
			s.smc[s.nSmc++] = p; *p++ = PPC_BNE(0);
			if (s.span) {
				*p++ = PPC_ADDI(PPC_R9, PPC_R12, (s32)s.span);
				emitSmcPageTest(p, PPC_R9, PPC_R9, PPC_R8, fp);
				s.smc[s.nSmc++] = p; *p++ = PPC_BNE(0);
			}
			u32* const words = p;
			u32* toGxDone = nullptr;
			if (cache.memThunk[JTH_GXFIFO_N] && s.n <= 16) {
				// Task jit-ioport: an aligned run inside the GXFIFO port
				// (0x04000400..0x0400043F; SM64's 3-word STMs, ~520 a frame)
				// is one gxfifoWriteN call, not a slowWrite per word.
				*p++ = PPC_ADDIS(PPC_R10, PPC_R12, 0xFC00);           // EA - 0x04000400
				*p++ = PPC_ADDI(PPC_R10, PPC_R10, -0x400);
				*p++ = PPC_CMPLI(0, PPC_R10, 0x40 - 4 * s.n);
				u32* notGx = p++;
				*p++ = PPC_ANDI_(PPC_R9, PPC_R12, 3);
				u32* notGxAl = p++;
				const u32 buf = cpu.gxStoreBuf;                         // 64-byte aligned: one lis
				*p++ = PPC_LIS(PPC_R10, (buf + 0x8000) >> 16);
				for (u32 k = 0; k < s.n; k++)
					*p++ = PPC_STW(s.regs[k], PPC_R10, (s32)(s16)(buf & 0xFFFF) + (s32)(4 * k));
				*p++ = PPC_LI(PPC_R11, (s32)s.n);
				call(JTH_GXFIFO_N);
				toGxDone = p++;
				*notGx   = PPC_BGT((u32)((p - notGx) * 4));
				*notGxAl = PPC_BNE((u32)((p - notGxAl) * 4));
			}
			for (u32 k = 0; k < s.n; k++) {
				if (k) {
					*p++ = PPC_LWZ(PPC_R12, 1, 96);
					*p++ = PPC_ADDI(PPC_R12, PPC_R12, (s32)(k * 4));
				}
				*p++ = PPC_OR(PPC_R11, s.regs[k], s.regs[k]);
				call(JTH_STSLOW_U32);
			}
			*toDone = PPC_B((u32)((p - toDone) * 4));
			if (toGxDone) *toGxDone = PPC_B((u32)((p - toGxDone) * 4));
			*p++ = PPC_LWZ(PPC_R12, 1, 96);                           // low EA, as the hot path leaves it
			branchTo(PPC_B(0), s.back);
			for (u32 k = 0; k < s.nSmc; k++) aim(s.smc[k]);
			*p++ = PPC_STW(PPC_R12, 1, 96);
			callSelf(s, JIT_SMC_CHECK_ONLY | (4u * s.n), words);
			break;
		}
		default:
			break;
		}
	}
}

void JitTraceCtx::emitResultMetadata(u32 count, u32 bailedOut, u32 smcHit)
{
	// P12: the guest-instruction count lives in the resident r31 accumulator for
	// the whole (possibly chained) trace -- one addi here vs. the old
	// load/add/store round-trip through out->instructions at every block
	// boundary. The trampoline zeroes r31 on entry and writes it back to
	// out->instructions once, on return.
	if (count) *emitPtr++ = PPC_ADDI(PPC_R31, PPC_R31, (s32)count);

	// bailedOut / smcHit are already 0 on a clean exit (every caller memsets the
	// JITResult and no chained block un-clears them -- any bail is terminal), so
	// only the bail paths emit these stores.
	if (bailedOut || smcHit) {
		*emitPtr++ = PPC_LWZ(PPC_R10, 1, 88);           // outResult*
		if (bailedOut) {
			*emitPtr++ = PPC_LI(PPC_R11, bailedOut);
			*emitPtr++ = PPC_STW(PPC_R11, PPC_R10, 12); // bailedOut
		}
		if (smcHit) {
			*emitPtr++ = PPC_LI(PPC_R11, smcHit);
			*emitPtr++ = PPC_STW(PPC_R11, PPC_R10, 16); // smcHit
		}
	}
}

void JitTraceCtx::emitAddCycles(u32 n)
{
	if (n) *emitPtr++ = PPC_ADDI(PPC_R3, PPC_R3, (s32)n);
}

u32 JitTraceCtx::insnCycles(u32 op) const
{
	if (gbaTime) return gbaTimingStatic(currentPC, thumbMode, op);
	return thumbMode ? cpu.cyclesForThumb((u16)op) : cpu.cyclesForArm(op);
}
u32 JitTraceCtx::failCycles() const { return gbaTime ? gbaTimingStatic(currentPC, thumbMode, 0) : 1; }
u32 JitTraceCtx::takenCycles(u32 op, u32 ds, u32 target) const
{
	return gbaTime ? insnCycles(op) + gbaTimingBranch(target, thumbMode) : ds;
}

// The multiplier takes a cycle for each byte of Rs up to its last significant one.
void JitTraceCtx::emitMulCycles(u8 hRs, bool sign, u32 extra)
{
	const s32 ns = gbaTime ? gbaTimingMul(currentPC) : -1;
	if (ns < 0) return;
	if (sign) {
		*emitPtr++ = PPC_SRAWI(PPC_R11, hRs, 31);
		*emitPtr++ = PPC_XOR(PPC_R11, PPC_R11, hRs);
		*emitPtr++ = PPC_ORI(PPC_R11, PPC_R11, 1);
	} else *emitPtr++ = PPC_ORI(PPC_R11, hRs, 1);
	*emitPtr++ = PPC_CNTLZW(PPC_R11, PPC_R11);
	*emitPtr++ = PPC_SRWI(PPC_R11, PPC_R11, 3);
	*emitPtr++ = PPC_SUBF(PPC_R3, PPC_R11, PPC_R3);
	*emitPtr++ = PPC_ADDI(PPC_R3, PPC_R3, (s32)(4 + extra) + ns);
}

void JitTraceCtx::emitGbaBranch(u8 targetReg, int mode)
{
	if (!gbaTime) return;
	const u32 tab = (u32)(uintptr_t)gbaTiming.branch[mode == 1];
	*emitPtr++ = PPC_RLWINM(PPC_R11, targetReg, 8, mode == 2 ? 23 : 24, 31);
	*emitPtr++ = PPC_ADDIS(PPC_R11, PPC_R11, (tab + 0x8000) >> 16);
	*emitPtr++ = PPC_LBZ(PPC_R11, PPC_R11, (s32)(s16)(tab & 0xFFFF));
	*emitPtr++ = PPC_ADD(PPC_R3, PPC_R3, PPC_R11);
}

void JitTraceCtx::registerBailout(u32* branchPtr, JitBailoutCond cond)
{
	if (bailoutCount >= JIT_MAX_BAILOUTS) {
		*branchPtr = 0x7FE00008;   // trap
		endBlock = true;
		return;
	}
	bailouts[bailoutCount].branchPtr    = branchPtr;
	bailouts[bailoutCount].cond         = cond;
	bailouts[bailoutCount].pc           = currentPC;
	bailouts[bailoutCount].cycles       = cyclesAccum;
	bailouts[bailoutCount].instructions = instrCount;
	bailoutCount++;
}

// =========================================================================
// Block exits -- shared by jit_thumb.cpp and jit_arm.cpp
// =========================================================================
void JitTraceCtx::emitChainTail(u32 targetPC)
{
	JIT_STAT_SCOPE(*this, JCS_EXIT, false);
	u32*& p = emitPtr;
#if JIT_ENABLE_CHAINING
	{ s32 o = (s32)((u8*)cache.linkerStubAddress - (u8*)p); *p++ = PPC_BL(o); }
	*p++ = targetPC;                                   // data word, read by the stub via LR
#else
	*p++ = PPC_LIS(PPC_R4, targetPC >> 16);
	*p++ = PPC_ORI(PPC_R4, PPC_R4, targetPC & 0xFFFF);
	{ s32 o = (s32)((u8*)cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }
#endif
}

void JitTraceCtx::emitStaticExit(u32 targetPC, u32 metaCount, u32 termCycles)
{
	JIT_STAT_SCOPE(*this, JCS_EXIT, false);
	emitAddCycles(cyclesAccum + termCycles + (gbaTime ? gbaTimingBranch(targetPC, thumbMode) : 0));
	emitResultMetadata(metaCount, 0);
	emitChainTail(targetPC);
}

void JitTraceCtx::emitDynamicExit(u8 pcReg, u32 metaCount, u32 termCycles, bool targetThumb)
{
	JIT_STAT_SCOPE(*this, JCS_EXIT, false);
	u32*& p = emitPtr;
	emitAddCycles(cyclesAccum + termCycles);
	emitGbaBranch(pcReg, targetThumb);
	emitResultMetadata(metaCount, 0);
	// r29 (guest R15 / pipeline PC) needs the *pipeline* value, not the bare
	// target -- the interpreter-pipeline convention emitStaticExit also follows
	// -- so a guarded-dispatch hit lands in the next block with r29 already
	// correct. It is resident (the i=15 slot of the pinned register file), so
	// no block ever reloads it from memory.
#if JIT_ENABLE_DYNAMIC_CHAINING
	// Task jit-exitaddi: the stub sets r29 (and copies r12 -> r4 at its R12
	// entry), so a site whose target is in r12 is a single `b`.
	{
		u32* stub;
		if (pcReg == PPC_R12) {
			stub = targetThumb ? cache.linkerStubDynamicThumbR12Address : cache.linkerStubDynamicArmR12Address;
		} else {
			if (pcReg != PPC_R4) *p++ = PPC_OR(PPC_R4, pcReg, pcReg);
			stub = targetThumb ? cache.linkerStubDynamicThumbAddress : cache.linkerStubDynamicArmAddress;
		}
		s32 o = (s32)((u8*)stub - (u8*)p);
		*p++ = PPC_B(o);
	}
#else
	*p++ = PPC_ADDI(PPC_R29, pcReg, targetThumb ? 4 : 8);
	*p++ = PPC_OR(PPC_R4, pcReg, pcReg);
	s32 retOff = (s32)((u8*)cache.linkerReturnAddress - (u8*)p);
	*p++ = PPC_B(retOff);
#endif
}

// Shared interworking exits (JitInterwork, jit_cache.h). Each is the two-way
// dispatch the sites used to inline: bit0 -> THUMB (& ~1), else ARM; CPSR.T
// set / cleared when the mode changes; then the exit of that mode, as
// emitDynamicExit() would have taken it from r12.
void jitEmitInterworkStubs(JITCache& c, u32*& p)
{
	auto exitTo = [&](bool thumb) {
#if JIT_ENABLE_DYNAMIC_CHAINING
		u32* stub = thumb ? c.linkerStubDynamicThumbR12Address : c.linkerStubDynamicArmR12Address;
		*p = PPC_B((s32)((u8*)stub - (u8*)p)); p++;
#else
		*p++ = PPC_ADDI(PPC_R29, PPC_R12, thumb ? 4 : 8);
		*p++ = PPC_OR(PPC_R4, PPC_R12, PPC_R12);
		*p = PPC_B((s32)((u8*)c.linkerReturnAddress - (u8*)p)); p++;
#endif
	};
	for (int k = 0; k < JIW_N; k++) {
		c.interworkStub[k] = p;
		*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 31, 31);              // bit0 (mode select)
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		u32* toArm = p++;                                             // BEQ -> ARM target
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 30);               // & ~1
		if (k != JIW_THUMB) {                                         // ARM -> THUMB: set CPSR.T (bit 5)
			*p++ = PPC_LI(PPC_R10, 0x20);
			*p++ = PPC_OR(PPC_REG_FLAGS, PPC_REG_FLAGS, PPC_R10);
		}
		exitTo(true);
		*toArm = PPC_BEQ((u32)((p - toArm) * 4));
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, k == JIW_ARM_LDR ? 30 : 29);
		if (k == JIW_THUMB) {                                         // THUMB -> ARM: clear CPSR.T
			*p++ = PPC_LI(PPC_R10, 0x20);
			*p++ = PPC_ANDC(PPC_REG_FLAGS, PPC_REG_FLAGS, PPC_R10);
		}
		exitTo(false);
	}
}

void JitTraceCtx::emitInterworkExit(int kind, u32 metaCount, u32 termCycles)
{
	JIT_STAT_SCOPE(*this, JCS_EXIT, false);
	emitAddCycles(cyclesAccum + termCycles);
	emitGbaBranch(PPC_R12, 2);
	emitResultMetadata(metaCount, 0);
	*emitPtr = PPC_B((s32)((u8*)cache.interworkStub[kind] - (u8*)emitPtr)); emitPtr++;
	// The inline form's compile-time flag bookkeeping (emits nothing).
	ensureFlagsLoaded();
	flagsDirty = true;
	flushDirtyFlags();
}

// In-block interpreter fallback (JIT_INTERP_FALLBACK, see
// jit_trace.h). The guest register file is only ever in cpu.R[] at trampoline
// boundaries, so the call is bracketed by the same sync the trampoline does:
// one stmw of r14..r31 -> R[0..15], CPSR (r30) and SPSR -- the last is r31's
// instruction count, so SPSR is saved around it exactly like
// ExecuteJITTrace_Return does -- and one lmw back afterwards. Reloading
// *everything* is what makes mode switches work: armcpu_switchMode() swaps the
// banked R8-R14 in cpu.R[] and the lmw picks up whichever bank is now live,
// with the new CPSR in r30. r31 (icount) rides through the lmw in r12.
//
// jitInterpFallback*() (jit_exec.cpp) sets up the interpreter pipeline state,
// runs the handler and returns its cycles | exit flags:
//   0                         -> fall through into the next compiled insn
//   JIT_FALLBACK_EXIT_CHAIN   -> PC redirected, ISA unchanged: exit to
//                                cpu.next_instruction through the guarded
//                                dynamic-chaining stub (same as BX/POP{pc})
//   JIT_FALLBACK_EXIT_TO_C    -> anything the dispatcher must see (T flip,
//                                IRQ unmask, halt, SMC kill / cache flush,
//                                a fresh reschedule request): plain return
// Handler cycles go straight into r3; the instruction counts in r31 on both
// exits (it has executed).
//
// Task jit-fbthunk: everything but the arguments and the exit lives in one
// shared thunk per handler (jitEmitFallbackThunks, called with bl: r5 =
// opcode, r6 = PC). It returns with r3 = cycles + handler cycles, r4 =
// cpu.next_instruction, cr0 EQ <=> fall through, cr1 EQ <=> CHAIN exit.
// Site: 4 argument words + bl + beq + exit tail (~9-11 words, was ~31).
void jitEmitFallbackThunks(JITCache& c, u32*& p)
{
	static const u32 fns[4] = {
		(u32)&jitInterpFallbackArm9Arm, (u32)&jitInterpFallbackArm9Thumb,
		(u32)&jitInterpFallbackArm7Arm, (u32)&jitInterpFallbackArm7Thumb };
	for (int i = 0; i < 4; i++) {
		const u32 fn = fns[i];
		c.fbThunk[i] = p;
		*p++ = PPC_MFLR(0);
		*p++ = PPC_STW(0, 1, 112);                        // LR (same slot as the mem thunks)
		// ---- pinned R0..R15 + CPSR -> cpu.R[] / CPSR ----
		*p++ = PPC_LWZ(PPC_R10, 1, 80);                   // &cpu.R[0]
		*p++ = PPC_LWZ(0, PPC_R10, 17 * 4);               // SPSR (the stmw clobbers it with r31)
		*p++ = PPC_STMW(14, PPC_R10, 0);
		*p++ = PPC_STW(0, PPC_R10, 17 * 4);
		*p++ = PPC_STW(PPC_R3, 1, 92);                    // cycle accumulator
		*p++ = PPC_OR(PPC_R3, PPC_R5, PPC_R5);            // arg1 = opcode
		*p++ = PPC_OR(PPC_R4, PPC_R6, PPC_R6);            // arg2 = its address
		*p++ = PPC_LIS(PPC_R12, fn >> 16);
		*p++ = PPC_ORI(PPC_R12, PPC_R12, fn & 0xFFFF);
		*p++ = PPC_MTCTR(PPC_R12);
		*p++ = PPC_BCTRL();
		// ---- cpu.R[] / CPSR -> pinned registers (possibly a different bank now) ----
		*p++ = PPC_LWZ(PPC_R10, 1, 80);
		*p++ = PPC_OR(PPC_R12, PPC_R31, PPC_R31);         // icount survives the lmw in r12
		*p++ = PPC_LMW(14, PPC_R10, 0);                   // r14..r29 = R0..R15, r30 = CPSR, r31 = SPSR
		*p++ = PPC_OR(PPC_R31, PPC_R12, PPC_R12);
		*p++ = PPC_OR(PPC_R11, PPC_R3, PPC_R3);           // r11 = cycles | exit flags
		*p++ = PPC_LWZ(PPC_R3, 1, 92);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R11, 0, 2, 31);    // handler cycles
		*p++ = PPC_ADD(PPC_R3, PPC_R3, PPC_R12);
		*p++ = PPC_LWZ(PPC_R4, PPC_R10, -4);              // cpu.next_instruction (R[-1])
		*p++ = PPC_LWZ(0, 1, 112);
		*p++ = PPC_MTLR(0);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R11, 2, 30, 31);   // TO_C -> 2, CHAIN -> 1
		*p++ = PPC_CMPWI(1, PPC_R12, 1);                  // cr1 EQ <=> CHAIN
		*p++ = PPC_CMPWI(0, PPC_R12, 0);                  // cr0 EQ <=> continue
		*p++ = PPC_BLR();
	}
}

// Loads a 32-bit constant in one word when it fits a signed 16-bit li.
static inline void emitLoadImm32(u32*& p, u8 r, u32 v)
{
	if ((s32)v >= -0x8000 && (s32)v < 0x8000) { *p++ = PPC_LI(r, (s32)v); return; }
	*p++ = PPC_LIS(r, v >> 16);
	if (v & 0xFFFF) *p++ = PPC_ORI(r, r, v & 0xFFFF);
}

void JitTraceCtx::emitInterpFallback(u32 opcode)
{
	ensureArena();
	JIT_STAT_SCOPE(*this, JCS_FALLBACK, false);
	u32*& p = emitPtr;
	const bool arm9 = (cpu.isaLevel >= 5);
	u32* const thunk = cache.fbThunk[(arm9 ? 0 : 2) + (thumbMode ? 1 : 0)];

	emitLoadImm32(p, PPC_R5, opcode);
	emitLoadImm32(p, PPC_R6, currentPC);
	{ s32 o = (s32)((u8*)thunk - (u8*)p); *p++ = PPC_BL(o); }
	u32* cont = p++;

	// ---- exit: the handler moved PC, or the dispatcher has to look ----
	emitAddCycles(cyclesAccum);
	emitResultMetadata(instrCount + 1, 0);
#if JIT_ENABLE_DYNAMIC_CHAINING
	u32* toC = p++;
	{	// the stub sets r29 = r4 + 4/8 (task jit-exitaddi)
		u32* stub = thumbMode ? cache.linkerStubDynamicThumbAddress : cache.linkerStubDynamicArmAddress;
		s32 o = (s32)((u8*)stub - (u8*)p);
		*p++ = PPC_B(o);
	}
	*toC = PPC_BC(4, 6, (u32)((p - toC) * 4));        // bne cr1 -> return to C
#endif
	{ s32 o = (s32)((u8*)cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }

	*cont = PPC_BEQ((u32)((p - cont) * 4));
}

#ifdef JIT_CODE_STATS
// Compile-time counts per core ([0] ARM9, [1] ARM7): condition tests emitted,
// skips extended over a same-cond successor, inverse-cond `b` reuses.
u64 g_jitCondTests[2], g_jitCondRunSame[2], g_jitCondRunInv[2];
#endif

// Every condition is a test on the packed flags in r30 (N Z C V = PPC bits
// 0..3) that leaves its answer in cr0, then one bc taken when it FAILS:
//   EQ..VC  rlwinm. r11,r30,0,f,f                        eq <=> flag clear
//   HI/LS   rlwinm r11,r30,1,1,1 ; andc. r11,r11,r30      C -> bit 1, & ~Z: ne <=> HI
//   GE/LT   rotlwi r11,r30,3 ; xor. r11,r11,r30           V -> bit 0, ^ N: lt <=> LT
//   GT/LE   rlwinm r11,r30,3,0,0 ; xor r11,r11,r30 ;
//           rlwinm. r11,r11,0,0,1                         bits 0/1 = N^V, Z: ne <=> LE
// Mirrors the CONDITION() table in armcpu.h / arm_instructions.cpp.
u32* JitTraceCtx::emitCondSkip(u8 cond)
{
	JIT_STAT_SCOPE(*this, JCS_PRED, false);
	u32*& p = emitPtr;
	u32* const run = condRunSlot;
	condRunSlot = nullptr;
	condLastCond = cond;
	if (run && condRunOk && !thumbMode && p == condRunEnd && cond < 0xE) {
		if (cond == condRunCond) {                                 // same cond: extend the skip
			condUndoSlot = run;
#ifdef JIT_CODE_STATS
			g_jitCondRunSame[cpu.isaLevel >= 5 ? 0 : 1]++;
#endif
			return condLastSlot = run;
		}
		if (cond == (condRunCond ^ 1)) {                           // inverse: previous body jumps over
			u32* slot = p;
			*p++ = PPC_B(0);
			aimSkip(run, p);
			condUndoSlot = run;
#ifdef JIT_CODE_STATS
			g_jitCondRunInv[cpu.isaLevel >= 5 ? 0 : 1]++;
#endif
			return condLastSlot = slot;
		}
	}
#ifdef JIT_CODE_STATS
	g_jitCondTests[cpu.isaLevel >= 5 ? 0 : 1]++;
#endif
	ensureFlagsLoaded();
	const u32 F = PPC_REG_FLAGS;
	u32 skip;                                                      // taken when cond fails
	switch (cond) {
	case 0x0: case 0x1: case 0x2: case 0x3:
	case 0x4: case 0x5: case 0x6: case 0x7: {
		static const u8 kFlag[4] = { JITF_Z, JITF_C, JITF_N, JITF_V };
		const u8 f = kFlag[cond >> 1];
		*p++ = PPC_RLWINM(PPC_R11, F, 0, f, f) | 1;
		skip = (cond & 1) ? PPC_BNE(0) : PPC_BEQ(0);               // EQ/CS/MI/VS need the flag set
		break;
	}
	case 0x8: case 0x9:                                            // HI  C & ~Z / LS
		*p++ = PPC_RLWINM(PPC_R11, F, 1, JITF_Z, JITF_Z);
		*p++ = PPC_ANDC(PPC_R11, PPC_R11, F) | 1;
		skip = (cond == 0x8) ? PPC_BEQ(0) : PPC_BNE(0);
		break;
	case 0xA: case 0xB:                                            // GE  ~(N ^ V) / LT
		*p++ = PPC_RLWINM(PPC_R11, F, 3, 0, 31);
		*p++ = PPC_XOR(PPC_R11, PPC_R11, F) | 1;
		skip = (cond == 0xA) ? PPC_BLT(0) : PPC_BGE(0);
		break;
	case 0xC: case 0xD:                                            // GT  ~Z & ~(N ^ V) / LE
		*p++ = PPC_RLWINM(PPC_R11, F, 3, 0, 0);
		*p++ = PPC_XOR(PPC_R11, PPC_R11, F);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 0, 1) | 1;
		skip = (cond == 0xC) ? PPC_BNE(0) : PPC_BEQ(0);
		break;
	default:                                                       // AL: never skips
		*p++ = PPC_LI(PPC_R11, 1);
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		skip = PPC_BEQ(0);
		break;
	}
	u32* slot = p;
	*p++ = skip;
	return condLastSlot = slot;
}

// =========================================================================
// Dead-flag elimination (THUMB and ARM)
// =========================================================================
// Nearly every THUMB ALU op sets flags, and most of those values are
// overwritten by the next flag-setting op before anything reads them -- yet
// each one costs a cntlzw/rlwimi pair for N/Z and an mfxer (execution-
// serialising on the 750-class core) plus two rlwimi for C/V. A backward
// liveness pass over the scan window finds, per instruction, the flags whose
// value no later instruction can observe, and the flag helpers skip them.
//
// Soundness rests on the barrier set: any instruction that can read the
// flags, leave the block (branch, bail, SMC guard on a store, interpreter
// fallback that may return to C) or that the front end might refuse (which
// turns it into a fallback) is a barrier -- every flag is live before it, and
// its own flag writes are never elided. Only straight-line ALU ops and loads
// (which never exit: out-of-window loads run slowRead in place) are
// transparent. The window is the block as jitCutLimit() bounds it, so a
// block cut short still materialises every flag its last instructions write.
//
// Classifies one THUMB opcode: returns true for a barrier, else the flags it
// reads / definitely writes (JITF bit masks). A conditional write (LSL #0's C,
// shift-by-register C for amount 0) is not a definite write and so is left
// out, which keeps the flag live through it.
static bool jitThumbFlagClass(u16 op, u8& rd, u8& wr)
{
	const u8 NZ = (1u << JITF_N) | (1u << JITF_Z), C = 1u << JITF_C, ALL = 0xF;
	rd = wr = 0;
	switch (op >> 11) {
	case 0:          wr = NZ | (((op >> 6) & 0x1F) ? C : 0); return false; // LSL imm
	case 1: case 2:  wr = NZ | C;  return false;                  // LSR / ASR imm
	case 3:          wr = ALL;     return false;                  // ADD/SUB reg/imm3
	case 4:          wr = NZ;      return false;                  // MOV imm8
	case 5: case 6: case 7: wr = ALL; return false;               // CMP/ADD/SUB imm8
	case 8:
		if (op & 0x0400) {                                        // F5 hi-reg / BX
			const u8 sub = (op >> 8) & 3;
			if (sub == 3) return true;                            // BX / BLX
			if (sub == 1) { wr = ALL; return false; }             // CMP
			const u8 rdst = (op & 7) | ((op >> 4) & 8);
			return rdst == 15;                                    // ADD/MOV pc: refused
		}
		switch ((op >> 6) & 0xF) {                                // F4 ALU
		case 5: case 6:          rd = C; wr = ALL; return false;  // ADC / SBC
		case 9: case 10: case 11:        wr = ALL; return false;  // NEG / CMP / CMN
		default:                         wr = NZ;  return false;  // logic, MUL, shifts by reg
		}
	case 9:          return false;                                // LDR Rd,[pc,#]
	case 10: case 11:                                             // F7/F8 reg offset
		return (op & 0x0200) ? ((op & 0x0C00) == 0)               //   STRH
		                     : ((op & 0x0800) == 0);              //   STR / STRB
	case 12: case 13: case 14: case 15:                           // F9 word/byte imm
	case 16: case 17: case 18: case 19:                           // F10 half, F11 sp
		return (op & 0x0800) == 0;                                //   stores
	case 20: case 21: return false;                               // ADD Rd, pc/sp
	case 22: case 23:
		if ((op & 0xFF00) == 0xB000) return false;                // ADD sp, #imm
		if ((op & 0xFF00) == 0xBC00 && (op & 0xFF)) return false; // POP {rlist} (no pc)
		return true;                                              // PUSH, POP pc, BKPT, ...
	case 24: case 25: return !(op & 0x0800) || !(op & 0xFF);      // STMIA / empty LDMIA
	default:          return true;                                // Bcc, SWI, B, BL/BLX
	}
}

// ARM counterpart of jitThumbFlagClass(). Transparent: data-processing ops
// the emitter compiles in place (no pc operand or destination -- those are
// refused or exit) and plain LDR/LDRB (no pc destination, the literal form
// only as the emitter accepts it). A predicated instruction reads every flag
// and definitely writes none. S-form logical ops write C only when the
// shifter produces a carry-out for sure (rotated immediate, non-zero
// immediate shift, RRX); a register shift may leave C, so it is no write.
static bool jitArmFlagClass(u32 op, bool /*v5*/, u8& rd, u8& wr)
{
	const u8 NZ = (1u << JITF_N) | (1u << JITF_Z), C = 1u << JITF_C, ALL = 0xF;
	rd = wr = 0;
	const u8 cond = op >> 28;
	if (cond == 0xF) return true;
	const bool al = (cond == 0xE);
	if (!al) rd = ALL;

	if ((op & 0x0C000000u) == 0) {                                // data processing
		const bool immForm = (op >> 25) & 1;
		if (!immForm && ((op >> 4) & 1) && ((op >> 7) & 1)) return true;   // mul / misc space
		const u8 aluOp = (op >> 21) & 0xF;
		const bool S = (op >> 20) & 1;
		const bool testOnly = (aluOp >= 8 && aluOp <= 11);
		if (testOnly && !S) return true;                          // MRS / MSR
		if (((op >> 12) & 0xF) == 15) return true;                // pc destination
		const bool ignoresRn = (aluOp == 13 || aluOp == 15);
		const u8 rn = (op >> 16) & 0xF, rm = op & 0xF, rs = (op >> 8) & 0xF;
		const bool regShift = !immForm && ((op >> 4) & 1);
		if (!ignoresRn && rn == 15) return true;                  // pc operand (ADR folds, but keep it simple)
		if (!immForm && (rm == 15 || (regShift && rs == 15))) return true;
		if (aluOp == 5 || aluOp == 6 || aluOp == 7) rd |= C;      // ADC / SBC / RSC
		const bool rrx = !immForm && !regShift && ((op >> 5) & 3) == 3 && ((op >> 7) & 0x1F) == 0;
		if (rrx) rd |= C;
		if (S && al) {
			const bool isLogical = (aluOp <= 1) || (aluOp == 8) || (aluOp == 9) || (aluOp >= 12);
			if (!isLogical) wr = ALL;
			else {
				bool cOut;
				if (immForm)       cOut = ((op >> 8) & 0xF) != 0;
				else if (regShift) cOut = false;
				else               cOut = rrx || ((op >> 7) & 0x1F) != 0 || ((op >> 5) & 3) != 0;
				wr = NZ | (cOut ? C : 0);
			}
		}
		return false;
	}
	if ((op & 0x0C000000u) == 0x04000000u) {                      // LDR / STR
		if (!((op >> 20) & 1)) return true;                       // store (SMC guard can bail)
		if (((op >> 12) & 0xF) == 15) return true;                // LDR pc
		const bool I = (op >> 25) & 1, P = (op >> 24) & 1, W = (op >> 21) & 1;
		if (!P && W) return true;                                 // LDRT
		if (I && ((op & 0x10) || (op & 0xF) == 15)) return true;
		if (((op >> 16) & 0xF) == 15 && (I || W || !P || !al)) return true;
		return false;
	}
	return true;
}

// dead[i] = flags dead after the i-th instruction from startPC (JITF masks);
// liveIn[i] (optional) = flags live on entry to it. Instructions at or past
// `limit` (the block's cut, jitCutLimit()) are outside the block: everything
// is live there.
static void jitFlagLiveness(const JitCpuProfile& cpu, u32 startPC, bool thumb, u32 limit, u8* dead, u8* liveIn = nullptr)
{
	u8 rd[JIT_TRACE_MAX_INSTRUCTIONS], wr[JIT_TRACE_MAX_INSTRUCTIONS];
	bool bar[JIT_TRACE_MAX_INSTRUCTIONS];
	const bool v5 = cpu.isaLevel >= 5;
	for (u32 i = 0; i < JIT_TRACE_MAX_INSTRUCTIONS; i++) {
		if (i >= limit) { bar[i] = true; continue; }
		bar[i] = thumb ? jitThumbFlagClass((u16)cpu.fetch16(startPC + 2 * i), rd[i], wr[i])
		               : jitArmFlagClass(cpu.fetch32(startPC + 4 * i), v5, rd[i], wr[i]);
	}
	u8 live = 0xF;                                   // everything live past the window
	for (int i = JIT_TRACE_MAX_INSTRUCTIONS - 1; i >= 0; i--) {
		if (bar[i]) { dead[i] = 0; live = 0xF; if (liveIn) liveIn[i] = live; continue; }
		dead[i] = (u8)(0xF & ~live);
		live = (u8)((live & ~wr[i]) | rd[i]);
		if (liveIn) liveIn[i] = live;
	}
}

// Condition runs (emitCondSkip()): can the following instruction reuse this
// one's condition skip? Only for an instruction whose every path either falls
// through to its end with the guest flags untouched or leaves the block:
// data processing without S (not MRS/MSR, no pc destination) and single
// LDR/STR/LDRB/STRB (no pc destination). Everything else -- S-forms, compares,
// multiplies, block transfers, branches, coprocessor -- ends the run.
static bool jitArmCondRunSafe(u32 op)
{
	if ((op >> 28) >= 0xE) return false;                          // only predicated ones open a run
	if (((op >> 12) & 0xF) == 15) return false;                   // pc destination
	if ((op & 0x0C000000u) == 0) {                                // data processing
		const bool immForm = (op >> 25) & 1;
		if (!immForm && ((op >> 4) & 1) && ((op >> 7) & 1)) return false;   // mul / misc space
		if ((op >> 20) & 1) return false;                          // S (incl. CMP/CMN/TST/TEQ)
		const u8 aluOp = (op >> 21) & 0xF;
		return !(aluOp >= 8 && aluOp <= 11);                       // MRS / MSR / BX / CLZ ...
	}
	if ((op & 0x0E000010u) == 0x06000010u) return false;          // media / undefined space
	return (op & 0x0C000000u) == 0x04000000u;                     // LDR / STR
}

// =========================================================================
// THUMB spin-loop detection
// =========================================================================
// A poll loop such as the DMA-busy wait `LDR r3,[r2] / CMP r3,#0 / BLT loop`
// cannot see anything change inside one dispatch: scheduler events (DMA
// progress, IRQs, timers, the ARM7) only run between dispatches, so every
// iteration after the first re-reads the same value and takes the same branch
// until the chain's quota guard trips. Such a loop used to run hundreds of
// times per dispatch, each with a slowRead C call. When the body is provably
// idempotent the taken back-edge instead adds, in one step, the cycles and
// instruction count of all those iterations, so emulated state and timing are
// exactly what running them would have produced.
//
// Idempotent body: 1..4 instructions from {LSL/LSR/ASR imm, ADD/SUB reg/imm3,
// MOV/CMP imm8, the F4 ALU ops except ADC/SBC, one LDR/LDRB/LDRH imm}, then a
// Bcc to the loop head. Every register an instruction reads is either never
// written by the body or already written earlier in the same iteration, and
// the load's base register is never written (so its address is invariant --
// the emitted code still refuses to skip reads of side-effecting ports, see
// jit_thumb.cpp). Returns the loop length including the Bcc, or 0.
static u8 jitThumbSpinLoop(const JitCpuProfile& cpu, u32 startPC, u8& base, s32& imm)
{
	u16 ops[5];
	u32 len = 0;
	for (; len < 5; len++) {
		ops[len] = (u16)cpu.fetch16(startPC + 2 * len);
		if ((ops[len] & 0xF000) == 0xD000) break;
	}
	if (len == 0 || len > 4) return 0;
	const u16 bcc = ops[len];
	const u8 cond = (bcc >> 8) & 0xF;
	if (cond >= 0xE) return 0;
	if (startPC + 2 * len + 4 + ((s32)(s8)(bcc & 0xFF) << 1) != startPC) return 0;

	u16 rd[4], wr[4];
	int loads = 0;
	for (u32 i = 0; i < len; i++) {
		const u16 op = ops[i];
		const u8 r0 = op & 7, r3 = (op >> 3) & 7, r6 = (op >> 6) & 7;
		rd[i] = wr[i] = 0;
		switch (op >> 11) {
		case 0: case 1: case 2: rd[i] = 1 << r3; wr[i] = 1 << r0; break;           // shift imm
		case 3: rd[i] = (1 << r3) | ((op & 0x0400) ? 0 : (1 << r6)); wr[i] = 1 << r0; break;
		case 4: wr[i] = 1 << ((op >> 8) & 7); break;                                  // MOV imm8
		case 5: rd[i] = 1 << ((op >> 8) & 7); break;                                  // CMP imm8
		case 8: {
			if (op & 0x0400) return 0;                                                // hi-reg / BX
			const u8 alu = (op >> 6) & 0xF;
			if (alu == 5 || alu == 6) return 0;                                       // ADC / SBC read C
			rd[i] = (1 << r3) | ((alu == 9 || alu == 15) ? 0 : (1 << r0));
			if (alu != 8 && alu != 10 && alu != 11) wr[i] = 1 << r0;                  // not TST/CMP/CMN
			break;
		}
		case 13: case 15: case 17:                                                    // LDR/LDRB/LDRH imm
			if (loads++) return 0;
			rd[i] = 1 << r3; wr[i] = 1 << r0;
			base = r3;
			imm  = (s32)(((op >> 6) & 0x1F) << ((op >> 11) == 13 ? 2 : (op >> 11) == 17 ? 1 : 0));
			break;
		default: return 0;
		}
	}
	if (loads != 1) return 0;
	u16 all = 0, sofar = 0;
	for (u32 i = 0; i < len; i++) all |= wr[i];
	if (all & (1 << base)) return 0;
	for (u32 i = 0; i < len; i++) {
		if (rd[i] & all & ~sofar) return 0;
		sofar |= wr[i];
	}
	return (u8)(len + 1);
}

// Count-down delay loops: one SUBS Rd,Rd,#k, then BNE, BCS/BHS or BGT back to
// it (the shape of the BIOS and SDK wait loops). Nothing but Rd and the flags
// changes, so the taken back-edge can subtract many iterations at once.
static inline bool jitDelayCond(u32 cond) { return cond == 0x1 || cond == 0x2 || cond == 0xC; }

static u8 jitThumbDelayLoop(const JitCpuProfile& cpu, u32 startPC, u8& reg, s32& cond, u32& step)
{
	const u16 op = (u16)cpu.fetch16(startPC), bcc = (u16)cpu.fetch16(startPC + 2);
	if ((bcc & 0xF000) != 0xD000 || !jitDelayCond((bcc >> 8) & 0xF) || (bcc & 0xFF) != 0xFD) return 0;
	if ((op & 0xF800) == 0x3800) {                                      // SUB Rd,#imm8
		reg = (op >> 8) & 7; step = op & 0xFF;
	} else if ((op & 0xFE00) == 0x1E00 && ((op >> 3) & 7) == (op & 7)) { // SUB Rd,Rd,#imm3
		reg = op & 7; step = (op >> 6) & 7;
	} else return 0;
	if (!step) return 0;
	cond = (bcc >> 8) & 0xF;
	return 2;
}

static u8 jitArmDelayLoop(const JitCpuProfile& cpu, u32 startPC, u8& reg, s32& cond, u32& step)
{
	const u32 op = cpu.fetch32(startPC), br = cpu.fetch32(startPC + 4);
	if ((op & 0xFFF00000u) != 0xE2500000u) return 0;                    // SUBS Rd,Rn,#imm, unconditional
	if ((br & 0x0FFFFFFFu) != 0x0AFFFFFDu || !jitDelayCond(br >> 28)) return 0;
	const u32 rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF;
	const u32 rot = ((op >> 8) & 0xF) * 2, imm = op & 0xFF;
	const u32 k = rot ? ((imm >> rot) | (imm << (32 - rot))) : imm;
	if (rd != rn || rd == 15 || !k || k > 0x7FFF) return 0;             // k: a mulli immediate
	reg = (u8)rd; step = k; cond = br >> 28;
	return 2;
}

// ARM counterpart of jitThumbSpinLoop(): 1..4 unconditional instructions
// from {data-processing without pc operands (not ADC/SBC/RSC, RRX, MRS/MSR,
// or an S-form logical op with a register shift, whose C may be left over from
// the previous iteration), one LDR/LDRB/LDRH/LDRSB/LDRSH with an immediate
// offset and no writeback}, then B<cond> (not BL, not AL) to the loop head.
// Same idempotence rule as the THUMB version. Returns the loop length
// including the branch, or 0.
static u8 jitArmSpinLoop(const JitCpuProfile& cpu, u32 startPC, u8& base, s32& off)
{
	u32 ops[5];
	u32 len = 0;
	for (; len < 5; len++) {
		ops[len] = cpu.fetch32(startPC + 4 * len);
		if ((ops[len] & 0x0E000000u) == 0x0A000000u) break;
	}
	if (len == 0 || len > 4) return 0;
	const u32 br = ops[len];
	if ((br >> 28) >= 0xE || ((br >> 24) & 1)) return 0;             // AL/NV, or BL
	const s32 disp = ((s32)(br << 8)) >> 6;
	if (startPC + 4 * len + 8 + (u32)disp != startPC) return 0;

	u16 rd[4], wr[4];
	int loads = 0;
	for (u32 i = 0; i < len; i++) {
		const u32 op = ops[i];
		if ((op >> 28) != 0xE) return 0;
		const u8 rn = (op >> 16) & 0xF, rdst = (op >> 12) & 0xF, rm = op & 0xF, rs = (op >> 8) & 0xF;
		rd[i] = wr[i] = 0;
		if ((op & 0x0E000090u) == 0x00000090u && (op & 0x60u)) {  // LDRH / LDRSB / LDRSH
			if (!((op >> 20) & 1) || !((op >> 24) & 1) || ((op >> 21) & 1) || !((op >> 22) & 1)) return 0;
			if (rn == 15 || rdst == 15 || loads++) return 0;
			const s32 k = (s32)(((op >> 4) & 0xF0) | (op & 0xF));
			off = ((op >> 23) & 1) ? k : -k;
			base = rn; rd[i] = 1 << rn; wr[i] = 1 << rdst;
			continue;
		}
		if ((op & 0x0C000000u) == 0x04000000u) {                    // LDR / LDRB
			if (!((op >> 20) & 1) || ((op >> 25) & 1) || !((op >> 24) & 1) || ((op >> 21) & 1)) return 0;
			if (rn == 15 || rdst == 15 || loads++) return 0;
			const s32 k = (s32)(op & 0xFFF);
			off = ((op >> 23) & 1) ? k : -k;
			base = rn; rd[i] = 1 << rn; wr[i] = 1 << rdst;
			continue;
		}
		if ((op & 0x0C000000u) != 0) return 0;                     // not data-processing
		const bool immForm = (op >> 25) & 1;
		if (!immForm && ((op >> 4) & 1) && ((op >> 7) & 1)) return 0;
		const u8 aluOp = (op >> 21) & 0xF;
		const bool S = (op >> 20) & 1;
		const bool testOnly = (aluOp >= 8 && aluOp <= 11);
		const bool ignoresRn = (aluOp == 13 || aluOp == 15);
		const bool regShift = !immForm && ((op >> 4) & 1);
		const bool isLogical = (aluOp <= 1) || (aluOp == 8) || (aluOp == 9) || (aluOp >= 12);
		if (testOnly && !S) return 0;
		if (aluOp == 5 || aluOp == 6 || aluOp == 7) return 0;
		if (!immForm && !regShift && ((op >> 5) & 3) == 3 && ((op >> 7) & 0x1F) == 0) return 0;   // RRX
		if (S && isLogical && regShift) return 0;
		if (rdst == 15 || (!ignoresRn && rn == 15)) return 0;
		if (!immForm && (rm == 15 || (regShift && rs == 15))) return 0;
		if (!ignoresRn) rd[i] |= 1 << rn;
		if (!immForm) rd[i] |= 1 << rm;
		if (regShift) rd[i] |= 1 << rs;
		if (!testOnly) wr[i] = 1 << rdst;
	}
	if (loads != 1) return 0;
	u16 all = 0, sofar = 0;
	for (u32 i = 0; i < len; i++) all |= wr[i];
	if (all & (1 << base)) return 0;
	for (u32 i = 0; i < len; i++) {
		if (rd[i] & all & ~sofar) return 0;
		sofar |= wr[i];
	}
	if (off < -32768 || off > 32767) return 0;
	return (u8)(len + 1);
}

// Spin-loop fast-forward (jit*SpinLoop() above). Emitted on the taken path of
// the loop's closing branch, after its cycles and instruction count: r3 then
// holds this iteration's cycles, each further iteration adds c = the loop's
// own cost and one would run while r3 < JIT_YIELD_NUMBER, so add
// n = ceil((Y - r3) / c) iterations' worth of cycles and instructions. The
// self-chained entry guard then yields exactly as the loop would have. Skipped
// (the loop runs normally) when r3 is already at the quota or the load hits a
// port whose read has side effects (0x041xxxxx IPC FIFO / card data) or
// anything at/above 0x08000000 (slot 2).
void JitTraceCtx::emitSpinSkip(u32 targetPC, u32 c)
{
	if (!spinLoopLen || instrCount + 1 != spinLoopLen || targetPC != startPC) return;
	JIT_STAT_SCOPE(*this, JCS_SPIN, false);
	u32*& p = emitPtr;
	if (spinStep) {
		// Skip all but one of the iterations that would still run, and leave
		// that one to set the flags and take the quota or loop exit itself.
		const u8 hReg = hostRegFor(spinBase);
		*p++ = PPC_CMPWI(0, PPC_R3, JIT_YIELD_NUMBER);
		u32* skipQ = p++;                                             // BGE: already at quota
		// Further taken iterations: Rd/k for BCS, (Rd-1)/k for BNE and BGT.
		*p++ = PPC_ADDI(PPC_R12, hReg, spinOff == 0x2 ? 0 : -1);
		if (spinStep != 1) {
			*p++ = PPC_LI(PPC_R11, (s32)spinStep);
			*p++ = PPC_DIVWU(PPC_R12, PPC_R12, PPC_R11);
		}
		*p++ = PPC_CMPLI(0, PPC_R12, 0);
		u32* skipZ = p++;                                             // BEQ: the next one exits
		*p++ = PPC_ADDI(PPC_R12, PPC_R12, -1);
		*p++ = PPC_LI(PPC_R11, JIT_YIELD_NUMBER - 1);
		*p++ = PPC_SUBF(PPC_R11, PPC_R3, PPC_R11);                    // Y - 1 - r3 (>= 0)
		*p++ = PPC_LI(PPC_R10, (s32)c);
		*p++ = PPC_DIVWU(PPC_R11, PPC_R11, PPC_R10);                  // iterations the quota allows, less one
		*p++ = PPC_CMPLW(0, PPC_R12, PPC_R11);
		*p++ = PPC_BC(4, 1, 8);                                       // ble: keep r12
		*p++ = PPC_OR(PPC_R12, PPC_R11, PPC_R11);                     // n = min
		*p++ = PPC_MULLI(PPC_R11, PPC_R12, (s32)spinStep);
		*p++ = PPC_SUBF(hReg, PPC_R11, hReg);                         // Rd -= n * k
		*p++ = PPC_MULLI(PPC_R11, PPC_R12, (s32)c);
		*p++ = PPC_ADD(PPC_R3, PPC_R3, PPC_R11);                      // r3 += n * c
		*p++ = PPC_MULLI(PPC_R11, PPC_R12, (s32)spinLoopLen);
		*p++ = PPC_ADD(PPC_R31, PPC_R31, PPC_R11);                    // icount += n * len
		*skipQ = PPC_BGE((u32)((p - skipQ) * 4));
		*skipZ = PPC_BEQ((u32)((p - skipZ) * 4));
		return;
	}
	*p++ = PPC_ADDI(PPC_R12, hostRegFor(spinBase), spinOff);
	*p++ = PPC_SRWI(PPC_R12, PPC_R12, 20);
	*p++ = PPC_CMPLI(0, PPC_R12, 0x041);
	u32* skipA = p++;                                                 // BEQ: side-effect port
	*p++ = PPC_CMPLI(0, PPC_R12, 0x07F);
	u32* skipB = p++;                                                 // BGT: slot 2 and up
	*p++ = PPC_CMPWI(0, PPC_R3, JIT_YIELD_NUMBER);
	u32* skipC = p++;                                                 // BGE: already at quota
	*p++ = PPC_LI(PPC_R12, JIT_YIELD_NUMBER - 1);
	*p++ = PPC_SUBF(PPC_R12, PPC_R3, PPC_R12);                       // Y - 1 - r3 (>= 0)
	if (gbaTime) {                                                    // + the load, by where it reads
		const u32 tab = (u32)(uintptr_t)gbaTiming.spin[gbaCodeClass(startPC)][gbaLoadSize >> 1];
		*p++ = PPC_ADDI(PPC_R11, hostRegFor(spinBase), spinOff);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 8, 28, 31);
		*p++ = PPC_ADDIS(PPC_R11, PPC_R11, (tab + 0x8000) >> 16);
		*p++ = PPC_LBZ(PPC_R11, PPC_R11, (s32)(s16)(tab & 0xFFFF));
		*p++ = PPC_ADDI(PPC_R11, PPC_R11, (s32)c);
	} else
	*p++ = PPC_LI(PPC_R11, (s32)c);
	*p++ = PPC_DIVWU(PPC_R12, PPC_R12, PPC_R11);                     // n - 1
	*p++ = PPC_ADDI(PPC_R12, PPC_R12, 1);                            // n
	*p++ = PPC_MULLW(PPC_R11, PPC_R12, PPC_R11);
	*p++ = PPC_ADD(PPC_R3, PPC_R3, PPC_R11);                         // r3 += n * c
	*p++ = PPC_MULLI(PPC_R11, PPC_R12, (s32)spinLoopLen);
	*p++ = PPC_ADD(PPC_R31, PPC_R31, PPC_R11);                       // icount += n * len
	*skipA = PPC_BEQ((u32)((p - skipA) * 4));
	*skipB = PPC_BGT((u32)((p - skipB) * 4));
	*skipC = PPC_BGE((u32)((p - skipC) * 4));
}

// =========================================================================
// Guest-side block cut (see JIT_CUT_BUDGET_ARM in jit_trace.h)
// =========================================================================
// Weight of one guest instruction: the PPC words the pre-thunk emitters
// (HEAD 439c262) produced for it, modelled per instruction class from a
// -DJIT_CUT_PROBE capture of every block the gate scenarios compile (SM64DS
// boot + gameplay, the three wrestlers). Only memory-heavy blocks ever come
// near the budget (32 instructions at <= 80 words each never can), so the
// memory classes are modelled closely -- block transfers per register --
// and everything else coarsely. Depends on the opcode and the core only;
// what the emitters actually produce no longer matters.
static u32 jitCutWeightArm(u32 op, bool arm9)
{
	const u32 cond = op >> 28;
	const u32 pred = (cond != 0xE && cond != 0xF) ? 2 : 0;
	if ((op & 0x0E000000u) == 0x0A000000u) return 6;                         // B / BL
	if ((op & 0x0E000000u) == 0x08000000u) {                                  // LDM / STM
		const u32 n  = (u32)__builtin_popcount(op & 0xFFFF);
		const u32 wb = (op >> 21) & 1 ? 3 : 0;
		if ((op >> 20) & 1)
			return (arm9 ? 46 : 24) + 11 * n + wb + ((op >> 15) & 1 ? (arm9 ? 19 : 8) : 0) + pred;
		if (arm9) return (n == 1 ? 75 : 117 + 11 * n) + wb + pred;
		return 24 + 9 * n + wb + pred;
	}
	if ((op & 0x0C000000u) == 0x04000000u) {                                  // LDR / STR
		const bool L = (op >> 20) & 1, B = (op >> 22) & 1;
		const u32 rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF;
		if (rn == 15) return L ? (pred ? 31 : arm9 ? 3 : 14) : 33;
		if (L && rd == 15) return arm9 ? 75 : 30;
		if (L) return (B ? (arm9 ? 39 : 28) : (arm9 ? 54 : 37)) + pred;
		return (arm9 ? 65 : 35) + pred;
	}
	if ((op & 0x0E000090u) == 0x00000090u && (op & 0x60))                    // LDRH / STRH / LDRS*
		return ((op >> 20) & 1 ? (arm9 ? 39 : 29) : (arm9 ? 65 : 35)) + pred;
	return 2 + pred;
}

static u32 jitCutWeightThumb(u16 op, bool arm9)
{
	if ((op & 0xF800) == 0x4800) return arm9 ? 39 : 29;                     // LDR Rd,[PC,#]
	const u32 fmt = op & 0xF000;
	if (fmt >= 0x5000 && fmt <= 0x9000) {                                     // F7..F11 load / store
		const bool L    = (op & 0x0800) != 0;
		const bool word = fmt == 0x5000 ? ((op & 0x0E00) == 0x0000 || (op & 0x0E00) == 0x0800)
		                                : (fmt == 0x6000 || fmt == 0x9000);
		if (!L) return arm9 ? 64 : 35;
		return word ? (arm9 ? 53 : 36) : (arm9 ? 38 : 28);
	}
	if ((op & 0xF600) == 0xB400) {                                            // PUSH / POP
		const bool R = (op >> 8) & 1;
		const u32 n = (u32)__builtin_popcount(op & 0xFF) + (R ? 1 : 0);
		if (op & 0x0800) return arm9 ? (R ? 32 + 13 * n : 31 + 11 * n) : (R ? 25 + 12 * n : 21 + 11 * n);
		return arm9 ? (n == 1 ? 79 : 119 + 11 * n) : 26 + 9 * n;
	}
	if (fmt == 0xC000) {                                                      // LDMIA / STMIA
		const u32 n = (u32)__builtin_popcount(op & 0xFF);
		if (op & 0x0800) return (arm9 ? 31 : 26) + 11 * n;
		return arm9 ? (n == 1 ? 77 : 119 + 11 * n) : 26 + 9 * n;
	}
	return 3;
}

// Number of guest instructions the block starting at startPC may hold: the
// first index at which 2 (the entry guard) plus the weights of the
// instructions before it exceeds the budget, else JIT_TRACE_MAX_INSTRUCTIONS.
// Terminators and the instruction cap still end a block earlier.
static u32 jitCutLimit(const JitCpuProfile& cpu, u32 startPC, bool thumb)
{
	const bool arm9 = cpu.arm9DtcmBase != 0;
	const u32 budget = thumb ? JIT_CUT_BUDGET_THUMB : JIT_CUT_BUDGET_ARM;
	u32 w = 2;
	for (u32 i = 0; i < JIT_TRACE_MAX_INSTRUCTIONS; i++) {
		if (w > budget) return i;
		if (cpu.timedRead[0] && gbaTiming.on && (thumb ? (cpu.fetch16(startPC + 2 * i) & 0xFF00) == 0xDF00
		                                               : (cpu.fetch32(startPC + 4 * i) & 0x0F000000) == 0x0F000000))
			return i;   // a SWI goes to the interpreter by way of armInnerLoop(): gbaCyclesLeft()
		w += thumb ? jitCutWeightThumb((u16)cpu.fetch16(startPC + 2 * i), arm9)
		           : jitCutWeightArm(cpu.fetch32(startPC + 4 * i), arm9);
	}
	return JIT_TRACE_MAX_INSTRUCTIONS;
}

// =========================================================================
// Trace scanner + epilogue
// =========================================================================
BasicBlock* jitCompileTrace(u32 startPC, JITCache& cache, const JitCpuProfile& cpu, bool thumb)
{
	// perf_zones: this whole call is "JIT build" time, carved out of the
	// enclosing ARM9_JIT / ARM7_JIT dispatch interval.
	PZ_SCOPE(cpu.isaLevel >= 5 ? PZ_ARM9_BUILD : PZ_ARM7_BUILD);

#if JIT_STORE
	if (&cache == &jitCacheArm9)
		if (BasicBlock* const b = jitStoreLoad(cache, startPC, thumb)) return b;
#endif

	JitTraceCtx ctx{ cpu, cache };
	ctx.startPC = ctx.currentPC = startPC;
	ctx.thumbMode = thumb;
	ctx.gbaTime = cpu.timedRead[0] && gbaTiming.on;

#if JIT_SPIN_SKIP
	ctx.spinLoopLen = thumb ? jitThumbSpinLoop(cpu, startPC, ctx.spinBase, ctx.spinOff)
	                        : jitArmSpinLoop(cpu, startPC, ctx.spinBase, ctx.spinOff);
	ctx.spinStep = 0;
	if (!ctx.spinLoopLen)
		ctx.spinLoopLen = thumb ? jitThumbDelayLoop(cpu, startPC, ctx.spinBase, ctx.spinOff, ctx.spinStep)
		                        : jitArmDelayLoop(cpu, startPC, ctx.spinBase, ctx.spinOff, ctx.spinStep);
#endif
	// Guest-side length cut, fixed before anything is emitted.
	const u32 cutLimit = jitCutLimit(cpu, startPC, thumb);
#if JIT_FLAG_ELIM
	u8 flagDeadAt[JIT_TRACE_MAX_INSTRUCTIONS], flagLiveIn[JIT_TRACE_MAX_INSTRUCTIONS];
	jitFlagLiveness(cpu, startPC, thumb, cutLimit, flagDeadAt, flagLiveIn);
#endif

	while (!ctx.endBlock && ctx.instrCount < cutLimit) {
		ctx.memPredict = JIT_MEMP_DTCM;
#if JIT_FLAG_ELIM
		// Elision assumes the block runs on to the overwriting instruction; the
		// liveness window above ends at the cut, so it does.
		ctx.deadFlags = 0;
		{
			const u32 idx = (ctx.currentPC - startPC) >> (thumb ? 1 : 2);
			if (idx < JIT_TRACE_MAX_INSTRUCTIONS) ctx.deadFlags = flagDeadAt[idx];
			// CMP+Bcc fusion (THUMB): this is CMP #imm8 / CMP lo,lo, the next
			// instruction a Bcc on a relational condition (not MI/PL/VS/VC,
			// SWI, AL), and no flag is live after that Bcc's fall-through.
			ctx.fuseCmp = false;
			if (thumb && idx + 2 < JIT_TRACE_MAX_INSTRUCTIONS && flagLiveIn[idx + 2] == 0) {
				const u16 op0 = (u16)cpu.fetch16(ctx.currentPC), op1 = (u16)cpu.fetch16(ctx.currentPC + 2);
				const u8 bc = (op1 >> 8) & 0xF;
				ctx.fuseCmp = ((op0 & 0xF800) == 0x2800 || (op0 & 0xFFC0) == 0x4280) &&
				              (op1 & 0xF000) == 0xD000 && bc <= 0xD && (bc < 4 || bc > 7);
			}
		}
#endif

		// Snapshot for the interpreter fallback below: a refusal may come after
		// the emitter already wrote part of a sequence (or registered a deferred
		// bailout pointing into it), so a refused instruction is rewound to
		// exactly here before the fallback call replaces it.
		u32* const emitMark = ctx.arenaAllocated ? ctx.emitPtr : nullptr;
		const u32  bailMark = ctx.bailoutCount;
		const u32  coldMark = ctx.coldCount;
#ifdef JIT_CODE_STATS
		u32 statMark[JCS_N]; memcpy(statMark, ctx.statWords, sizeof statMark);
		const u32 statColdMark = ctx.statCold;
		u32 statColdCatMark[JCS_N]; memcpy(statColdCatMark, ctx.statColdCat, sizeof statColdCatMark);
#endif

		ctx.condUndoSlot = nullptr;
		u32 opcode;
		if (thumb) {
			opcode = (u16)cpu.fetch16(ctx.currentPC);
			jitThumbEmitOne(ctx, (u16)opcode);
			if (!ctx.endBlock) {
				ctx.cyclesAccum += ctx.insnCycles(opcode);
				ctx.instrCount++;
				ctx.currentPC   += 2;
			}
		} else {
			opcode = cpu.fetch32(ctx.currentPC);
			ctx.gbaCond = (opcode >> 28) != 0xE;
			jitArmEmitOne(ctx, opcode);
			ctx.condRunOk = jitArmCondRunSafe(opcode);
			if (!ctx.endBlock) {
				ctx.cyclesAccum += ctx.insnCycles(opcode);
				ctx.instrCount++;
				ctx.currentPC   += 4;
			}
		}

#if JIT_INTERP_FALLBACK
		// endBlock without blockTerminatedEarly == the front end refused this
		// instruction (every terminator sets both and has already counted
		// itself). Instead of ending the block here -- and, at a block's first
		// instruction, caching a "don't JIT" marker -- run it through the
		// interpreter's handler in place and keep scanning. No cyclesAccum
		// term: the handler's own count is added to r3 at run time.
		if (ctx.endBlock && !ctx.blockTerminatedEarly) {
			if (emitMark)                ctx.emitPtr = emitMark;
			else if (ctx.arenaAllocated) ctx.emitPtr = ctx.quotaGuard + 1;   // just past ensureArena()'s guard
#ifdef JIT_CODE_STATS
			{   // the rewound words are gone; keep the entry counter ensureArena() may just have charged
				const u32 ctr = ctx.statWords[JCS_STATCTR];
				memcpy(ctx.statWords, statMark, sizeof statMark);
				ctx.statWords[JCS_STATCTR] = ctr;
				ctx.statCold = statColdMark;
				memcpy(ctx.statColdCat, statColdCatMark, sizeof statColdCatMark);
			}
#endif
			if (ctx.condUndoSlot) JitTraceCtx::aimSkip(ctx.condUndoSlot, ctx.emitPtr);
			ctx.condRunSlot = nullptr;
			ctx.condRunOk = false;
			ctx.bailoutCount = bailMark;
			ctx.coldCount = coldMark;
			ctx.endBlock = false;
			ctx.deadFlags = 0;
			ctx.emitInterpFallback(opcode);
			ctx.instrCount++;
			ctx.currentPC += thumb ? 2 : 4;
		}
#endif
	}

#ifdef JIT_CODE_STATS
	if (!ctx.endBlock && ctx.instrCount >= cutLimit && cutLimit < JIT_TRACE_MAX_INSTRUCTIONS)
		jitCodeStatsBudgetEnd(cache);
#endif

#if JIT_FLAG_ELIM
	// A fused CMP whose Bcc never got emitted (cannot happen by construction:
	// the Bcc always follows and is never refused, and fusion needs the Bcc's
	// successor inside the cut) would leave its flags unwritten -- materialise them.
	if (ctx.fusedCmpValid) {
		ctx.fusedCmpValid = false;
		ctx.deadFlags = 0;
		jitThumbEmitCmpFlags(ctx, ctx.fusedCmpOp);
	}
#endif

	if (ctx.instrCount == 0) {
		// Nothing compilable at startPC -- cache a length-1 fallback so the
		// dispatcher resolves straight to the interpreter next time.
#ifdef DIIS_JIT_TRACE_FIRST
		{
			static u32 s_seen[256]; static u32 s_cnt[256]; static int s_n = 0;
			static u64 s_tot = 0; s_tot++;
			u32 opc = thumb ? (u32)cpu.fetch16(startPC) : cpu.fetch32(startPC);
			int i = 0; for (; i < s_n; i++) if (s_seen[i] == opc) break;
			if (i == s_n && s_n < 256) { s_seen[s_n] = opc; s_cnt[s_n] = 0; s_n++; }
			if (i < 256) s_cnt[i]++;
			if ((s_tot & 0xFF) == 0) {   // TODO item 6: lowered from 0xFFF so a
			                             // short soak actually reaches a dump
				// bubble the top few to the front, then dump
				for (int a = 0; a < s_n; a++)
					for (int b2 = a + 1; b2 < s_n; b2++)
						if (s_cnt[b2] > s_cnt[a]) {
							u32 t = s_cnt[a]; s_cnt[a] = s_cnt[b2]; s_cnt[b2] = t;
							t = s_seen[a]; s_seen[a] = s_seen[b2]; s_seen[b2] = t;
						}
				FILE* f = fopen("sd:/jit.log", "a");
				if (f) {
					fprintf(f, "[jit] dontJIT tot=%llu uniq=%d %s top:",
					        (unsigned long long)s_tot, s_n, thumb ? "T" : "A");
					for (int a = 0; a < s_n && a < 12; a++)
						fprintf(f, " %08x=%u", (unsigned)s_seen[a], (unsigned)s_cnt[a]);
					fprintf(f, "\n");
					fclose(f);
				}
			}
		}
#endif
		// Give back the slot ensureArena() reserved, if the scan got that far,
		// or every marker leaks JIT_BLOCK_RESERVE_WORDS of arena until the next flush.
		if (ctx.arenaAllocated)
			cache.rewindJITMemory((JIT_BLOCK_RESERVE_WORDS * sizeof(u32) + 31) & ~31u);
#ifdef JIT_CODE_STATS
		if (ctx.statCounter) jitCodeStatsDropRecord(cache);
#endif
		return cache.registerBlock(startPC, 1, nullptr, thumb);
	}

	// ---- jump over the deferred bailouts on any fall-through path ----
	u32* branchSkipBailouts = nullptr;
	if (ctx.bailoutCount > 0 && !ctx.blockTerminatedEarly)
		branchSkipBailouts = ctx.emitPtr++;

	for (u32 i = 0; i < ctx.bailoutCount; i++) {
		u32* target = ctx.emitPtr;
		u32  off = (u32)((target - ctx.bailouts[i].branchPtr) * 4);
		switch (ctx.bailouts[i].cond) {
			case JIT_COND_BEQ: *ctx.bailouts[i].branchPtr = PPC_BEQ(off); break;
			case JIT_COND_BNE: *ctx.bailouts[i].branchPtr = PPC_BNE(off); break;
			case JIT_COND_BGE: *ctx.bailouts[i].branchPtr = PPC_BGE(off); break;
			case JIT_COND_BLT: *ctx.bailouts[i].branchPtr = PPC_BLT(off); break;
			case JIT_COND_BLE: *ctx.bailouts[i].branchPtr = PPC_BLE(off); break;
		}
		ctx.emitAddCycles(ctx.bailouts[i].cycles);
		ctx.emitResultMetadata(ctx.bailouts[i].instructions, 1);
		*ctx.emitPtr++ = PPC_LIS(PPC_R4, ctx.bailouts[i].pc >> 16);
		*ctx.emitPtr++ = PPC_ORI(PPC_R4, PPC_R4, ctx.bailouts[i].pc & 0xFFFF);
		s32 ret = (s32)((u8*)cache.linkerReturnAddress - (u8*)ctx.emitPtr);
		*ctx.emitPtr++ = PPC_B(ret);
	}

	if (branchSkipBailouts)
		*branchSkipBailouts = PPC_B((u32)((ctx.emitPtr - branchSkipBailouts) * 4));

	// ---- default epilogue: fall off the end of the block ----
	if (!ctx.blockTerminatedEarly) {
		JIT_STAT_SCOPE(ctx, JCS_EXIT, false);
		ctx.emitAddCycles(ctx.cyclesAccum);
		ctx.emitResultMetadata(ctx.instrCount, 0);

		ctx.emitChainTail(ctx.currentPC);
	}

	// ---- quota-shield yield stub: resume PC, then the shared yield tail ----
	// (bailedOut = 1 and the exit live there; see JITCache::yieldTailAddress.)
	u32* yieldTarget = ctx.emitPtr;
	{
	JIT_STAT_SCOPE(ctx, JCS_YIELD, true);
	*ctx.emitPtr++ = PPC_LIS(PPC_R4, startPC >> 16);
	*ctx.emitPtr++ = PPC_ORI(PPC_R4, PPC_R4, startPC & 0xFFFF);
	s32 yieldOff = (s32)((u8*)cache.yieldTailAddress - (u8*)ctx.emitPtr);
	*ctx.emitPtr++ = PPC_B(yieldOff);
	}
	*ctx.quotaGuard = PPC_BGE((u32)((yieldTarget - ctx.quotaGuard) * 4));

	// ---- cold stubs: memory accesses off their predicted region, SMC bails ----
	ctx.emitColdStubs();
	if (ctx.coldOverflow) {
		// Cannot happen for a block within the cut budget (<= 3 stubs per
		// instruction, conditional branches well inside +-32 KB); if it ever
		// did, the interpreter runs this PC instead of broken code.
		cache.rewindJITMemory((JIT_BLOCK_RESERVE_WORDS * sizeof(u32) + 31) & ~31u);
#ifdef JIT_CODE_STATS
		if (ctx.statCounter) jitCodeStatsDropRecord(cache);
#endif
		return cache.registerBlock(startPC, 1, nullptr, thumb);
	}

	// ---- finalize: rewind unused reservation, sync caches, register ----
	u32 emittedWords = (u32)(ctx.emitPtr - ctx.blockStart);
	u32 actualBytes  = emittedWords * sizeof(u32);
#if JIT_ARENA_PIECES
	if (&cache == &jitCacheArm9) {   // + the next block's head word; a later copy into the store must not find old code behind this
		do { ctx.blockStart[emittedWords] = 0; emittedWords++; } while (emittedWords & 7);
		emittedWords--;
		actualBytes = (emittedWords + 1) * sizeof(u32);
	}
#endif
	u32 committed    = (actualBytes + 31) & ~31u;
	s32 diff         = (s32)(JIT_BLOCK_RESERVE_WORDS * sizeof(u32) - committed);
	u32 rewind       = diff & ~(diff >> 31);

	// Hard invariant: the per-instruction budget check above must guarantee
	// this never goes negative -- a negative diff means this block's code
	// (rewind==0, so arenaOffset stays put) extends past its reserved slot
	// into memory the NEXT allocateJITMemory() call will hand out and
	// overwrite, corrupting this still-registered, still-executable block.
	// Loud and visible rather than a silent arena corruption + eventual wild
	// jump if JIT_MAX_INSTR_RESERVE_WORDS is ever undersized for a new format.
#ifdef DIIS_JIT_TRACE_FIRST
	if (diff < 0) {
		FILE* f = fopen("sd:/jit.log", "a");
		if (f) { fprintf(f, "[jit] !!! ARENA OVERRUN pc=%08x emittedWords=%u over=%d\n",
		                 (unsigned)startPC, (unsigned)emittedWords, (int)-diff); fclose(f); }
	}
#endif

	cache.rewindJITMemory(rewind);
#ifdef JIT_CODE_STATS
	if (ctx.statCounter) jitCodeStatsCommit(ctx, emittedWords, committed);
#endif
	DCStoreRange(ctx.blockStart, actualBytes);
	ICInvalidateRange(ctx.blockStart, actualBytes);
#if JIT_STORE
	if (&cache == &jitCacheArm9) jitStoreSave(cache, startPC, thumb, ctx.instrCount, ctx.blockStart, emittedWords);
#endif

#ifdef JIT_HEAP_WATCH
	// §16: check the buffer canaries on every compile, not just the 1K-dispatch
	// poll -- a corrupting block is most likely to trip one right after it emits.
	jitCheckCanaries();
#endif

#ifdef JIT_ILINE_STATS
	return cache.registerBlock(startPC, ctx.instrCount, jitIlineShadow(cache, ctx.blockStart, emittedWords), thumb);
#else
	return cache.registerBlock(startPC, ctx.instrCount, (JITBlockFunc)ctx.blockStart, thumb);
#endif
}

// =========================================================================
// -DJIT_CODE_STATS: generated-code footprint report (see jit_trace.h)
// =========================================================================
#ifdef JIT_CODE_STATS
namespace {
// One record per compiled block, in compile order since the core's last
// cache flush (a flush discards all code, so it resets the list). The block's
// entry counter is `execs`; the frame scan diffs it against `seen`.
struct JitStatRec {
	u32 execs;          // incremented by the block's own entry code
	u32 seen;           // execs at the previous frame scan
	u32 insns;          // guest instructions compiled
	u16 words;          // emitted words, entry counter excluded
	u16 cold;           // of which in cold scopes
	u16 cat[JCS_N];     // words per category
	u16 hotCat[JCS_N];  // of which outside cold scopes
	u8  inWindow;       // executed in the current report window
	u8  pad[3];
};
enum { JCS_REC_ARM9 = 49152, JCS_REC_ARM7 = 16384, JCS_WINDOW = 60 };
struct JitStatCore {
	JitStatRec* rec; u32 cap, n;
	// cumulative over the run (all compiles, flushed or not)
	u64 blocks, insns, words, pad, cold, cat[JCS_N], flushes, budgetEnds;
	// current window
	u64 fBlocks, fWords, fCold, fEntries, fInsnsRun, frames;
	u64 fHotCat[JCS_N];   // hot words per category of the blocks executed in a frame (summed over frames)
	u64 fExecCat[JCS_N];  // hot words per category x entries (upper bound on fetched words)
	u64 wBlocks, wWords, wLines, wCold, wInsns, wCat[JCS_N];
};
JitStatCore s_jcs[2];
int jcsCore(const JITCache& c) { return &c == &jitCacheArm9 ? JIT_ARM9 : JIT_ARM7; }
}

static u32* jitCodeStatsNewRecord(const JITCache& cache)
{
	JitStatCore& S = s_jcs[jcsCore(cache)];
	if (!S.rec) {
		S.cap = jcsCore(cache) == JIT_ARM9 ? JCS_REC_ARM9 : JCS_REC_ARM7;
		S.rec = (JitStatRec*)calloc(S.cap, sizeof(JitStatRec));
		if (!S.rec) { S.cap = 0; return nullptr; }
	}
	if (S.n >= S.cap) return nullptr;
	JitStatRec& r = S.rec[S.n++];
	memset(&r, 0, sizeof r);
	return &r.execs;
}

static void jitCodeStatsDropRecord(const JITCache& cache)
{
	JitStatCore& S = s_jcs[jcsCore(cache)];
	if (S.n) S.n--;
}

static void jitCodeStatsCommit(const JitTraceCtx& ctx, u32 emittedWords, u32 committedBytes)
{
	JitStatCore& S = s_jcs[jcsCore(ctx.cache)];
	JitStatRec& r = *(JitStatRec*)ctx.statCounter;
	u32 cat[JCS_N]; memcpy(cat, ctx.statWords, sizeof cat);
	cat[JCS_ENTRY] += 2;                                       // ensureArena()'s quota guard
	const u32 words = emittedWords - cat[JCS_STATCTR];
	u32 named = 0;
	for (int i = 0; i < JCS_N; i++) if (i != JCS_OTHER && i != JCS_PAD && i != JCS_STATCTR) named += cat[i];
	cat[JCS_OTHER] = words - named;
	cat[JCS_PAD]   = committedBytes / 4 - emittedWords;
	r.insns = ctx.instrCount; r.words = (u16)words; r.cold = (u16)ctx.statCold;
	for (int i = 0; i < JCS_N; i++) r.cat[i] = (u16)cat[i];
	for (int i = 0; i < JCS_N; i++) r.hotCat[i] = (u16)(cat[i] - ctx.statColdCat[i]);
	r.hotCat[JCS_PAD] = 0;
	S.blocks++; S.insns += ctx.instrCount; S.words += words; S.pad += cat[JCS_PAD]; S.cold += ctx.statCold;
	for (int i = 0; i < JCS_N; i++) S.cat[i] += cat[i];
}

static void jitCodeStatsBudgetEnd(const JITCache& cache)
{
	s_jcs[jcsCore(cache)].budgetEnds++;      // block cut by jitCutLimit(), not the insn cap / a terminator
}

void jitCodeStatsOnFlush(const JITCache* cache)
{
	if (cache != &jitCacheArm9 && cache != &jitCacheArm7) return;
	JitStatCore& S = s_jcs[jcsCore(*cache)];
	S.flushes++;
	S.n = 0;
}

static const char* const k_jcsName[JCS_N] = {
	"entry", "memguard", "memhit", "memslow", "smcguard", "smcbail", "flags", "pred",
	"exit", "yield", "fallback", "spin", "other", "pad", "statctr" };

void jitCodeStatsTick(u32 frame)
{
	for (int c = 0; c < 2; c++) {
		JitStatCore& S = s_jcs[c];
		S.frames++;
		for (u32 i = 0; i < S.n; i++) {
			JitStatRec& r = S.rec[i];
			const u32 d = r.execs - r.seen;
			if (!d) continue;
			r.seen = r.execs;
			S.fBlocks++; S.fWords += r.words; S.fCold += r.cold; S.fEntries += d; S.fInsnsRun += (u64)d * r.insns;
			for (int k = 0; k < JCS_N; k++) { S.fHotCat[k] += r.hotCat[k]; S.fExecCat[k] += (u64)d * r.hotCat[k]; }
			if (!r.inWindow) {
				r.inWindow = 1;
				S.wBlocks++; S.wWords += r.words; S.wLines += (r.words * 4 + 31) / 32; S.wCold += r.cold; S.wInsns += r.insns;
				for (int k = 0; k < JCS_N; k++) S.wCat[k] += r.cat[k];
			}
		}
	}
	if (frame % JCS_WINDOW) return;
	static bool s_init = false;
	FILE* f = fopen("sd:/jitstats.log", s_init ? "a" : "w");
	if (f && !s_init) {
		s_init = true;
		fprintf(f, "# jitstats: arena9=%p (%u KiB) arena7=%p (%u KiB) table9=%p smcflags9=%p dtcmregion=%08x"
		           " sharedstubs9=%u sharedstubs7=%u (bytes: SMC tail + memory thunks) main=%08x dtcm=%08x itcm=%08x"
		           " pagedesc7=%08x\n",
		        (void*)s_arena[JIT_ARM9], (unsigned)(JIT_ARENA_SIZE_ARM9 >> 10),
		        (void*)s_arena[JIT_ARM7], (unsigned)(JIT_ARENA_SIZE >> 10), (void*)s_blockTable[JIT_ARM9],
		        (void*)s_smcPageFlags[JIT_ARM9],
		        jitProfile[JIT_ARM9] ? (unsigned)*(const volatile u32*)(uintptr_t)jitProfile[JIT_ARM9]->arm9DtcmRegionPtr : 0u,
		        (unsigned)jitCacheArm9.thunkWords * 4, (unsigned)jitCacheArm7.thunkWords * 4,
		        jitProfile[JIT_ARM9] ? (unsigned)jitProfile[JIT_ARM9]->mainMemBase : 0u,
		        jitProfile[JIT_ARM9] ? (unsigned)jitProfile[JIT_ARM9]->arm9DtcmBase : 0u,
		        jitProfile[JIT_ARM9] ? (unsigned)jitProfile[JIT_ARM9]->arm9ItcmBase : 0u,
		        jitProfile[JIT_ARM7] ? (unsigned)jitProfile[JIT_ARM7]->pageDescBase : 0u);
	}
	for (int c = 0; c < 2; c++) {
		JitStatCore& S = s_jcs[c];
		const u64 fr = S.frames ? S.frames : 1;
		if (f) {
			fprintf(f, "frame=%u core=%d cum: blocks=%llu insns=%llu bytes=%llu pad=%llu cold=%llu flushes=%llu budgetends=%llu live=%u |",
			        frame, c ? 7 : 9, (unsigned long long)S.blocks, (unsigned long long)S.insns,
			        (unsigned long long)S.words * 4, (unsigned long long)S.pad * 4, (unsigned long long)S.cold * 4,
			        (unsigned long long)S.flushes, (unsigned long long)S.budgetEnds, (unsigned)S.n);
			for (int k = 0; k < JCS_N; k++) if (k != JCS_STATCTR) fprintf(f, " %s=%llu", k_jcsName[k], (unsigned long long)S.cat[k] * 4);
			fprintf(f, "\nframe=%u core=%d perframe: blocks=%llu bytes=%llu hotbytes=%llu entries=%llu insnsrun=%llu"
			           " | window%u: blocks=%llu insns=%llu bytes=%llu lines32=%llu hotbytes=%llu |",
			        frame, c ? 7 : 9, (unsigned long long)(S.fBlocks / fr), (unsigned long long)(S.fWords * 4 / fr),
			        (unsigned long long)((S.fWords - S.fCold) * 4 / fr), (unsigned long long)(S.fEntries / fr),
			        (unsigned long long)(S.fInsnsRun / fr), (unsigned)JCS_WINDOW,
			        (unsigned long long)S.wBlocks, (unsigned long long)S.wInsns, (unsigned long long)S.wWords * 4,
			        (unsigned long long)S.wLines * 32, (unsigned long long)(S.wWords - S.wCold) * 4);
			for (int k = 0; k < JCS_N; k++) if (k != JCS_STATCTR) fprintf(f, " %s=%llu", k_jcsName[k], (unsigned long long)S.wCat[k] * 4);
			fprintf(f, "\nframe=%u core=%d hotcat: per-frame hot bytes |", frame, c ? 7 : 9);
			for (int k = 0; k < JCS_N; k++) if (k != JCS_STATCTR && k != JCS_PAD) fprintf(f, " %s=%llu", k_jcsName[k], (unsigned long long)(S.fHotCat[k] * 4 / fr));
			fprintf(f, "\nframe=%u core=%d execcat: per-frame hot bytes x entries |", frame, c ? 7 : 9);
			for (int k = 0; k < JCS_N; k++) if (k != JCS_STATCTR && k != JCS_PAD) fprintf(f, " %s=%llu", k_jcsName[k], (unsigned long long)(S.fExecCat[k] * 4 / fr));
			fprintf(f, "\nframe=%u core=%d condrun: tests=%llu same=%llu inverse=%llu", frame, c ? 7 : 9,
			        (unsigned long long)g_jitCondTests[c], (unsigned long long)g_jitCondRunSame[c], (unsigned long long)g_jitCondRunInv[c]);
			fprintf(f, "\n");
		}
		S.fBlocks = S.fWords = S.fCold = S.fEntries = S.fInsnsRun = S.frames = 0;
		memset(S.fHotCat, 0, sizeof S.fHotCat); memset(S.fExecCat, 0, sizeof S.fExecCat);
		S.wBlocks = S.wWords = S.wLines = S.wCold = S.wInsns = 0;
		memset(S.wCat, 0, sizeof S.wCat);
		for (u32 i = 0; i < S.n; i++) S.rec[i].inWindow = 0;
	}
	if (f) fclose(f);
}
#endif // JIT_CODE_STATS

// =========================================================================
// -DJIT_ILINE_STATS: executed 32-byte I-line footprint (Dolphin-only diagnostic)
// =========================================================================
// Dolphin models no I-cache, so the footprint is counted in software. Every
// compiled block runs from a probed copy ("shadow") instead of its arena
// code: an 8-word probe precedes each word that starts a 32-byte line of the
// ORIGINAL arena layout and each in-block branch target, and counts an entry
// into that original line in a per-frame map (it spills r12/r11 to 4/108(r1),
// so not with JIT_DIFFERENTIAL_TESTING, whose store journal uses 108).
// Relative branches are re-aimed (in-block ones at the target's probe), the
// data word after `bl linkerStub` is copied unprobed and the quota guard pair
// stays first. Reported per 60 frames as PKT_PROFILE "ILINE": lines/f =
// distinct arena lines the compiled code fetched (in the layout a normal build
// runs), entries/f = line entries (sequential crossings + branches into a
// line). Shared stubs and thunks are not counted. Needs -DJIT_ARENA_HEAP so
// the MEM2 shadow is within `b` range of the arena.
#ifdef JIT_ILINE_STATS
namespace {
struct JitIline {
	u32* shadow; u32 size, used;   // probed copies (bump, reset on flush), words
	u32* map; u32 lines;           // one counter per arena line: entries this frame
	u32 fail;                      // blocks left unprobed (shadow full / out of range)
	u64 acc, accDyn; u32 frames, lo, hi;
};
JitIline s_il[2];
u8  s_ilFlag[JIT_BLOCK_RESERVE_WORDS];   // 1 probe, 2 data word
u32 s_ilPos[JIT_BLOCK_RESERVE_WORDS];    // shadow offset of word i (its probe if any)
}

void jitIlineOnFlush(const JITCache* cache)
{
	s_il[cache == &jitCacheArm9 ? JIT_ARM9 : JIT_ARM7].used = 0;
}

static JITBlockFunc jitIlineShadow(JITCache& cache, u32* code, u32 n)
{
	const int core = &cache == &jitCacheArm9 ? JIT_ARM9 : JIT_ARM7;
	JitIline& S = s_il[core];
	const u32 arenaBytes = core == JIT_ARM9 ? JIT_ARENA_SIZE_ARM9 : JIT_ARENA_SIZE;
	if (!S.map) {
		S.lines = arenaBytes / 32;
		S.map = (u32*)memalign(32, S.lines * 4);
		S.size = arenaBytes / 4 * 7 / 2;
		S.shadow = (u32*)memalign(32, S.size * 4);
		if (!S.map || !S.shadow) { S.size = 0; if (!S.map) S.lines = 0; }
		if (S.map) memset(S.map, 0, S.lines * 4);
		S.lo = ~0u;
	}
	const u32* base = s_arena[core];
	memset(s_ilFlag, 0, n);
	for (u32 i = 0; i < n; i++) {
		const u32 w = code[i];
		// a data word follows `bl linkerStub` and `bl` to the block's own jitSmcStore() stub
		const u32* const t = (const u32*)((u8*)(code + i) + ((s32)(w << 6) >> 6 & ~3));
		if ((w >> 26) == 18 && (w & 3) == 1 && i + 1 < n && (t == cache.linkerStubAddress || (t >= code && t < code + n)))
			s_ilFlag[i + 1] = 2;
	}
	u32 probes = 0;
	for (u32 i = 0; i < n; i++) {
		if (s_ilFlag[i] & 2) continue;
		if (((code + i - base) & 7) == 0) s_ilFlag[i] |= 1;
		const u32 w = code[i], op = w >> 26;
		if ((op != 18 && op != 16) || (w & 2)) continue;
		const s32 off = op == 18 ? ((s32)(w << 6) >> 6) & ~3 : (s32)(s16)(w & 0xFFFC);
		const s32 t = (s32)i + off / 4;
		if (t >= 0 && t < (s32)n && !(s_ilFlag[t] & 2)) s_ilFlag[t] |= 1;
	}
	for (u32 i = 0; i < n; i++) probes += s_ilFlag[i] & 1;
	if (!S.size || S.used + n + 8 * probes > S.size) { S.fail++; return (JITBlockFunc)code; }
	u32* const out = S.shadow + S.used;
	const u32 probeWords = 8;
	// The quota guard pair (cmpwi r3 ; bge yield) stays the first two words:
	// an SMC kill finds the yield stub from it (jitBlockYieldStub()). Their
	// probes go after it.
	const u32 pair = (n >= 2 && (code[0] >> 16) == (PPC_CMPWI(0, PPC_R3, 0) >> 16) &&
	                  (code[1] & 0xFFFF0003u) == PPC_BGE(0)) ? 2 : 0;
	for (u32 i = 0, k = 0; i < n; i++) {
		s_ilPos[i] = k;
		k += 1;
		if (!pair || i >= 2) k += probeWords * (s_ilFlag[i] & 1);
		else if (i == 1)     k += probeWords * ((s_ilFlag[0] & 1) + (s_ilFlag[1] & 1));
	}
	u32* p = out;
	auto probe = [&](u32 i) {
		const u32 a = (u32)&S.map[(code + i - base) >> 3];
		*p++ = PPC_STW(PPC_R12, 1, 4);
		*p++ = PPC_STW(PPC_R11, 1, 108);
		*p++ = PPC_LIS(PPC_R12, (a + 0x8000) >> 16);
		*p++ = PPC_LWZ(PPC_R11, PPC_R12, (s32)(s16)(a & 0xFFFF));
		*p++ = PPC_ADDI(PPC_R11, PPC_R11, 1);
		*p++ = PPC_STW(PPC_R11, PPC_R12, (s32)(s16)(a & 0xFFFF));
		*p++ = PPC_LWZ(PPC_R11, 1, 108);
		*p++ = PPC_LWZ(PPC_R12, 1, 4);
	};
	for (u32 i = 0; i < n; i++) {
		if ((s_ilFlag[i] & 1) && (!pair || i >= 2)) probe(i);
		u32 w = code[i];
		const u32 op = w >> 26;
		if (!(s_ilFlag[i] & 2) && (op == 18 || op == 16) && !(w & 2)) {
			const s32 off = op == 18 ? ((s32)(w << 6) >> 6) & ~3 : (s32)(s16)(w & 0xFFFC);
			const s32 t = (s32)i + off / 4;
			const s32 nOff = (t >= 0 && t < (s32)n) ? (s32)(s_ilPos[t] - (u32)(p - out)) * 4
			                                        : (s32)((u8*)(code + i) + off - (u8*)p);
			if (op == 16 ? (nOff < -0x8000 || nOff > 0x7FFF) : (nOff < -0x2000000 || nOff > 0x1FFFFFF)) {
				S.fail++; return (JITBlockFunc)code;
			}
			w = op == 18 ? (w & ~0x03FFFFFCu) | ((u32)nOff & 0x03FFFFFCu) : (w & ~0xFFFCu) | ((u32)nOff & 0xFFFCu);
		}
		*p++ = w;
		if (pair && i == 1) { if (s_ilFlag[0] & 1) probe(0); if (s_ilFlag[1] & 1) probe(1); }
	}
	S.used += (u32)(p - out);
	DCStoreRange(out, (p - out) * 4);
	ICInvalidateRange(out, (p - out) * 4);
	return (JITBlockFunc)out;
}

void jitIlineTick(u32 frame)
{
	for (int c = 0; c < 2; c++) {
		JitIline& S = s_il[c];
		if (!S.map) continue;
		u32 n = 0, dyn = 0;
		for (u32 i = 0; i < S.lines; i++) { n += S.map[i] != 0; dyn += S.map[i]; }
		memset(S.map, 0, S.lines * 4);
		S.acc += n; S.accDyn += dyn; S.frames++;
		if (n < S.lo) S.lo = n;
		if (n > S.hi) S.hi = n;
		if (frame % 60) continue;
		const u32 fr = S.frames ? S.frames : 1;
		harness_profile_emitf("ILINE frame=%u core=%d lines/f=%u entries/f=%u min=%u max=%u fail=%u shadowKB=%u",
		                      frame, c == JIT_ARM9 ? 9 : 7, (unsigned)(S.acc / fr), (unsigned)(S.accDyn / fr),
		                      (unsigned)S.lo, (unsigned)S.hi, (unsigned)S.fail, (unsigned)(S.used / 256));
		S.acc = S.accDyn = 0; S.frames = 0; S.lo = ~0u; S.hi = 0;
	}
}
#endif // JIT_ILINE_STATS

#endif // DIIS_JIT
