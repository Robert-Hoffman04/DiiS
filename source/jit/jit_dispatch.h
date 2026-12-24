/****************************************************************************
 * DiiS JIT
 *
 * jit_dispatch.h
 *
 * Inline JIT dispatch for armInnerLoop() (NDSSystem.cpp), open-items 2a.
 * jitDispatchArm9()/jitDispatchArm7() run the common case -- the block at the
 * current PC is compiled, runs, and makes progress -- directly in the
 * scheduler loop, with no call frame around the trampoline and no JIT_ARM*_JIT
 * perf zone. Everything else (JIT off, a region the ARM9 JIT doesn't enter, a
 * cache miss / compile, a "don't JIT" marker) goes to the full jitRunArm9() /
 * jitRunArm7() in jit_exec.cpp, which handles it exactly as before; the rare
 * exits after a run (block missing, SMC hit, zero progress) go to jitRunArm*Rare(). Same
 * block, same quota, same returned cycles as the full path, so the emulated
 * timeline does not change.
 *
 * Diagnostic builds (trace/telemetry, cost histograms,
 * the ARM7 profiler) count or check things per dispatch inside the full path,
 * so the fast path is compiled out there and every dispatch takes it.
 ***************************************************************************/

#ifndef DIIS_JIT_DISPATCH_H
#define DIIS_JIT_DISPATCH_H

#include "jit.h"

#if defined(DIIS_JIT)

#include "jit_trace.h"
#include "jit_cache.h"
#include "jit_arm9_region.h"
#include "../armcpu.h"
#include "../perf_zones.h"
#include "../perf_run.h"
#include "../relaxed_timing.h"
#include "../harness/harness.h"

#if defined(DIIS_JIT_TRACE_FIRST) || \
    defined(JIT_CORE_COST_HISTO) || defined(DIIS_ARM7PROF)
  #define JIT_DISPATCH_FAST 0
#else
  #define JIT_DISPATCH_FAST 1
#endif

// Per-dispatch diagnostic polls (harness JIT-cache report, heap canary): one
// tick per dispatch, whichever path takes it.
#if defined(DIIS_HARNESS) && (defined(HARNESS_PROFILE) || defined(HARNESS_CRASH))
void jitDispatchPoll7();
void jitDispatchPoll9();
#else
static inline void jitDispatchPoll7() {}
static inline void jitDispatchPoll9() {}
#endif

// Differential builds: instructions a trace run executed (jit_differential.h).
#if defined(JIT_DIFFERENTIAL_TESTING)
  #define JIT_DIFF_RAN(n) jitDiffRan(n)
#else
  #define JIT_DIFF_RAN(n) ((void)0)
#endif

// The trampoline's context: only gpr and cpsr are read, and they never move.
extern jit_cpu_state g_jitSt7, g_jitSt9;
// Fast-path run results (the trampoline writes cycles/nextPC/instructions; the
// caller zeroes bailedOut/smcHit, see jitResultInit()). Never live across a
// nested dispatch: armInnerLoop is not re-entered from inside a trace.
extern JITResult g_jitRes7, g_jitRes9;

// Rare exits of a fast-path run: code that has to be compiled first (the chain
// then goes on), a refused store, zero progress. Returns what jitRunArm*() would
// have.
u32 jitRunArm7Rare(u32 pc, bool thumb, s32 quota);
u32 jitRunArm9Rare(u32 pc, bool thumb, s32 quota);

// jitYieldChain() ended this run: take its bias out of the cycles. The run stops
// here even if the next block is not compiled.
static __attribute__((noinline)) void jitTakeYieldBias(JITResult& r)
{
	r.cycles -= g_jitYieldBias;
	g_jitYieldBias = 0;
	if (r.smcHit == JIT_HIT_MISS) r.smcHit = 0;
}

// Point the interpreter pipeline at the resume PC. Most exits stay in the
// entry mode, but an inline mode switch (THUMB POP{...,PC}, ARM BX) has already
// updated CPSR.T, so the step comes from the current T bit. The opcode fetch
// into cpu.instruction is deferred to jitSyncPipeline(), which re-checks
// CPSR.T the same way.
static FORCEINLINE void jitPointPipeline(armcpu_t& cpu, u32 npc, int core)
{
	const u32 step = cpu.CPSR.bits.T ? 2u : 4u;
	cpu.instruct_adr     = npc;
	cpu.next_instruction = npc + step;
	cpu.R[15]            = npc + 2 * step;
	g_jitPipeStale[core] = 1;
}

// `budget`: cycles (in the core's own clock) until the next scheduled event,
// as for jitRunArm9(). Returns cycles run, or 0 to interpret one instruction.
static FORCEINLINE u32 jitDispatchArm9Now(s32 budget)
{
#if JIT_DISPATCH_FAST
	armcpu_t& cpu = NDS_ARM9;
	const u32 pc = cpu.instruct_adr;
	const bool thumb = (cpu.CPSR.bits.T != 0);
	BasicBlock* b;
	if (__builtin_expect(jitArm9Enabled && jitArm9CanEnter(pc, thumb)
	                     && (b = jitCacheArm9.getBlock(pc)) != nullptr
	                     && b->execute != nullptr && b->thumbCompiled() == thumb, 1))
	{
		jitDispatchPoll9();
		const s32 quota = jitQuotaClamp(budget, g_rtArm9QuotaCap);
		const u32 start = jitQuotaStart(quota);
		cpu.R[15] = pc + (thumb ? 4 : 8);
		JITResult& r = g_jitRes9;
		r.bailedOut = 0;
		r.smcHit    = 0;
		{ PZ_SCOPE(PZ_JIT9_EXEC); ExecuteJITTrace(b->execute, &r, &g_jitSt9, start); }
		JIT_DIFF_RAN(r.instructions);
		PR_INSN(0, r.instructions);
		r.cycles -= start;
		if (__builtin_expect(g_jitYieldBias != 0, 0)) jitTakeYieldBias(r);
		if (__builtin_expect(r.smcHit != 0 || r.instructions == 0, 0))
			return jitRunArm9Rare(pc, thumb, quota);
		jitPointPipeline(cpu, r.nextPC, JIT_ARM9);
		return r.cycles ? r.cycles : 1;
	}
#endif
	return jitRunArm9(budget);
}

// ARM7 counterpart: no region check (both ARM7 profiles accept every PC).
// Also serves the GBA ARM7 (same cache, profile swapped).
static FORCEINLINE u32 jitDispatchArm7Now(s32 budget)
{
#if JIT_DISPATCH_FAST
	armcpu_t& cpu = NDS_ARM7;
	const u32 pc = cpu.instruct_adr;
	const bool thumb = (cpu.CPSR.bits.T != 0);
	BasicBlock* b;
	if (__builtin_expect(jitArm7Enabled
	                     && (b = jitCacheArm7.getBlock(pc)) != nullptr
	                     && b->execute != nullptr && b->thumbCompiled() == thumb, 1))
	{
		jitDispatchPoll7();
		const s32 quota = jitQuotaClamp(budget, JIT_ARM7_QUOTA_CAP);
		const u32 start = jitQuotaStart(quota);
		cpu.R[15] = pc + (thumb ? 4 : 8);
		JITResult& r = g_jitRes7;
		r.bailedOut = 0;
		r.smcHit    = 0;
		{ PZ_SCOPE(PZ_JIT7_EXEC); ExecuteJITTrace(b->execute, &r, &g_jitSt7, start); }
		JIT_DIFF_RAN(r.instructions);
		PR_INSN(1, r.instructions);
		r.cycles -= start;
		if (__builtin_expect(g_jitYieldBias != 0, 0)) jitTakeYieldBias(r);
		if (__builtin_expect(r.smcHit != 0 || r.instructions == 0, 0))
			return jitRunArm7Rare(pc, thumb, quota);
		jitPointPipeline(cpu, r.nextPC, JIT_ARM7);
		return r.cycles ? r.cycles : 1;
	}
#endif
	return jitRunArm7(budget);
}

// What armInnerLoop() calls. A differential build checks each dispatch against the
// interpreter afterwards (jit_differential.h); the dispatch itself is the same.
#if defined(JIT_DIFFERENTIAL_TESTING)
static inline u32 jitDispatchArm9(s32 budget) { jitDiffBegin(ARMCPU_ARM9); const u32 c = jitDispatchArm9Now(budget); jitDiffEnd(ARMCPU_ARM9, c); return c; }
static inline u32 jitDispatchArm7(s32 budget) { jitDiffBegin(ARMCPU_ARM7); const u32 c = jitDispatchArm7Now(budget); jitDiffEnd(ARMCPU_ARM7, c); return c; }
#else
static FORCEINLINE u32 jitDispatchArm9(s32 budget) { return jitDispatchArm9Now(budget); }
static FORCEINLINE u32 jitDispatchArm7(s32 budget) { return jitDispatchArm7Now(budget); }
#endif

#endif // DIIS_JIT
#endif // DIIS_JIT_DISPATCH_H
