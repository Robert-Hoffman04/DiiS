/****************************************************************************
 * DiiS ARM7 JIT
 *
 * jit_cpu_profile.h
 *
 * The CPU-agnostic seam. The vendored VBA-GX trace JIT was welded to one
 * concrete CPU (the GBA's ARM7TDMI) and its memory map. This struct is the
 * single indirection through which the shared machinery (block cache, arena,
 * linker stub, trampoline, trace scanner, differential harness) reaches a
 * particular emulated core.
 *
 *   - ARM7  (isaLevel 4, ARMv4T) : jit_arm7_profile.cpp   -- phase P1
 *   - ARM9  (isaLevel 5, ARMv5TE): jit_arm9_profile.cpp   -- phase P8
 *
 * Only the pieces phases P1-P2 actually need are here; the struct grows as
 * later phases require (inline memory page tables land in P6, etc.).
 ***************************************************************************/

#ifndef DIIS_JIT_CPU_PROFILE_H
#define DIIS_JIT_CPU_PROFILE_H

#include "../types.h"

// -------------------------------------------------------------------------
// jit_cpu_state -- the block-execution context.
//
// LAYOUT IS ABI. jit_trampoline.S loads these fields by hard-coded offset,
// and compiled traces reach back through the pointers. Do not reorder or
// resize without editing jit_trampoline.S in lockstep.
// -------------------------------------------------------------------------
struct jit_cpu_state {
	u32*  gpr;        // +0  guest R[0..15]; the pipeline PC is gpr[15]
	u32*  cpsr;       // +4  guest CPSR word (packed N/Z/C/V in bits 31..28,
	                  //     which is exactly ARM's own flag nibble -- the
	                  //     packed-flag register in jit_ppc_emitter.h uses
	                  //     the same layout, so no bit shuffling is needed)
	u8**  readTable;  // +8  guest read page table; nullptr until phase P6
};

// -------------------------------------------------------------------------
// JitCpuProfile -- one instance per emulated core, built by the per-CPU
// jit_*_profile.cpp and published into jitProfile[] by jitInit().
// -------------------------------------------------------------------------
struct JitCpuProfile {
	jit_cpu_state state;

	// Compile-time guest fetch: the trace scanner reads the guest instruction
	// stream (and folds PC-relative literals) while building a block.
	u32  (*fetch16)(u32 addr);
	u32  (*fetch32)(u32 addr);

	// Runtime guest memory -- the slow path taken for every access until the
	// inline main-RAM/WRAM fast path is emitted in P6. size is 1, 2 or 4.
	u32  (*slowRead)(u32 addr, u32 size);
	void (*slowWrite)(u32 addr, u32 val, u32 size);
	// GBA only: the same, and the cycles of the access (gba_timing.h) go onto the
	// chain's count in the trace frame. By size >> 1; site: gbaTimingSite().
	u32  (*timedRead[3])(u32 addr, u32 site);
	void (*timedWrite[3])(u32 addr, u32 val, u32 site);
	const u8* (*timedReadBlock)(u32 addr, u32 site);   // LDM: where the words are, little-endian
	void (*smcInvalidate)(u32 addr);
	// ARM9 geometry-engine port stores, null on the ARM7 (task jit-ioport):
	// gxWrite32 is slowWrite for an aligned word store to 0x04000400..0x040005CF
	// (GXFIFO port + command ports) outside the DTCM window; gxfifoWriteN is n
	// (<= 16) slowWrite word stores of gxStoreBuf[0..n) to addr, addr + 4, ..,
	// all inside the GXFIFO port 0x04000400..0x0400043F (one block store).
	void (*gxWrite32)(u32 addr, u32 val);
	void (*gxfifoWriteN)(u32 addr, u32 n);
	u32  gxStoreBuf;     // host address of gxfifoWriteN's u32[16]
	// ARM9 IRQ registers and divider / sqrt block, resolved in the thunks (task
	// jit-divio); the DS ARM7 has only
	// irqRegBase (&MMU.reg_IME[1]), for emitIrqStoreRefusal(), the GBA nothing.
	// ioRegBase: host MMU.ARM9_REG (0x04000000 I/O page, little-endian);
	// irqRegBase: host &MMU.reg_IME[0], reg_IE[0] / reg_IF[0] at +8 / +16;
	// reschedFlag: NDS_RescheduleFlagPtr(); waitIrq: host &NDS_ARM9.waitIRQ.
	// ioWrite32 is slowWrite for an aligned word store to DIVDENOM / SQRTPARAM
	// (starts the unit) or REG_IF outside the DTCM window.
	u32  ioRegBase, irqRegBase, reschedFlag, waitIrq;
	bool gbaIrqGuard;    // GBA only: stores call JTH_GBA_STGUARD, which refuses the ones to IME / IE that open an IRQ window
	void (*ioWrite32)(u32 addr, u32 val);

	// Differential-harness store journal (jit_differential.cpp jitDiffJournalNote).
	// Set ONLY in a JIT_DIFFERENTIAL_TESTING build; 0 in every shipping build. An
	// inline store writes MMU.MAIN_MEM / MMU.ARM9_DTCM straight through stwbrx,
	// bypassing the _MMU_write* choke points the comparison journals, so
	// the P16 inline store path emits a call to this before each stwbrx to record
	// the pre-write bytes. When 0 the emitter skips the call entirely.
	void (*journalNote)(int procnum, u32 addr, u32 size);

	// Control -- each of these ends a trace.
	u32  (*swiHandler)(u32 comment);
	bool (*canEnterThumb)(u32 pc);
	bool (*canEnterArm)(u32 pc);

	// Timing -- must reproduce the interpreter's own per-instruction cost.
	// The GBA ARM7 uses these only with its old costs (gbaTiming.on == false).
	u8   (*cyclesForThumb)(u16 opcode);
	u8   (*cyclesForArm)(u32 opcode);
	// Task ph-arm7: exact interpreter cost of an immediate-offset LDR / LDRB
	// (OP_LDR / OP_LDRB: MMU_aluMemAccessCycles(3, ea)) at a compile-time EA.
	// Set on the DS ARM7 and the ARM9 (their timing depends on the address
	// alone); null on the GBA ARM7, which keeps predicated literal loads on the
	// interpreter.
	u32  (*litLoadCycles)(u32 ea, u32 size);

	s32  isaLevel;     // 4 = ARMv4T (ARM7), 5 = ARMv5TE (ARM9)
	u32  smcBankMask;  // bit b set => guest bank (addr>>24)==b can hold JIT code

	// P13 Tier-1 inline memory fast path: host address of the emulated main-RAM
	// backing store (MMU.MAIN_MEM), captured at jitInit (it never moves for the
	// life of an NDS_Init). Non-zero enables the emitter's inline direct access
	// for the (addr & 0x0F000000) == 0x02000000 region -- a runtime region guard
	// plus lwbrx/stwbrx instead of the slowRead/slowWrite C call. The ARM9 also
	// sets this (P16) as the main-RAM host base for its two-region inline guard;
	// see arm9DtcmBase below.
	u32  mainMemBase;

	// P14 cached page descriptors: a flat {hostBase, mask} table, one entry per
	// 1 MB guest page in [pageDescLo, pageDescHi], captured at jitInit. Non-zero
	// pageDescBase enables the emitter's inline load path: a runtime EA whose
	// page index is in the window resolves through this table (hostBase +
	// (EA & mask)) and loads inline with the register cache intact; an EA
	// outside the window bails to the interpreter for that one instruction.
	// The window must contain only pages that are pure RAM (no read/write side
	// effects) and statically mapped for the life of the run. ARM7: [0x20,0x3F]
	// -- main RAM + shared WRAM + ARM7 ERAM, all fixed in this build. Left 0 on
	// the ARM9 (TCM overlays / CP15 relocation).
	u32  pageDescBase;   // host address of JitPageDesc[pageDescHi - pageDescLo + 1]
	u32  pageDescLo;     // inclusive low page index (addr >> 20)
	u32  pageDescHi;     // inclusive high page index

	// P16 (ARM9) inline load path. The ARM9 has one pure-RAM data region (main
	// RAM 0x02xxxxxx, mirrored) plus the CP15-relocatable 16 KB DTCM window that
	// _MMU_*<ARM9> patches on top of it. Non-zero arm9DtcmBase selects a
	// two-region inline guard (main RAM and DTCM both loaded inline; every other
	// region -- I/O, VRAM, palette, OAM, shared WRAM, BIOS -- falls back to the
	// slowRead C call, NOT an interpreter round-trip). arm9DtcmRegionPtr is the
	// address of the live u32 MMU.DTCMRegion; the emitter dereferences it at
	// *emit* time and bakes the current window base as an immediate -- every JIT
	// path that can move it (CP15 DTCM write, savestate load, reset) already
	// flushes jitCacheArm9, so a stale bake can never execute. arm9MainMask
	// mirrors _MMU_MAIN_MEM_MASK; mainMemBase (above) doubles as the main-RAM
	// host base for the ARM9 too. All 0 on the ARM7.
	u32  arm9DtcmBase;
	u32  arm9DtcmRegionPtr;
	u32  arm9DtcmOddPtr;    // &MMU.DTCMOdd: non-zero = no inline access at all, everything through slowRead / slowWrite
	u32  arm9MainMask;
	// Host address of MMU.ARM9_ITCM (32 KB, mirrored over
	// 0x00000000-0x01FFFFFF), a third inline region for ARM9 loads only. The
	// interpreter's ITCM decode has no CP15 dependency, so this pointer is
	// the only thing baked. 0 on the ARM7.
	u32  arm9ItcmBase;
	// Task ph-arm7: host address of MMU.ARM7_ERAM (64 KB, mirrored over
	// 0x03800000-0x03FFFFFF), written inline by the ARM7 store thunks. 0 on the
	// ARM9 and on the GBA ARM7 profile (which never uses the thunks).
	u32  arm7EramBase;

	// Mirrored code regions: guest [lo, hi) repeats (mask + 1) bytes of memory,
	// so a write through one alias must invalidate code compiled at any other.
	// (JITCache::setSmcMirrors). ARM9: ITCM, main RAM, shared WRAM. DS ARM7: main
	// RAM, shared WRAM, its own WRAM. GBA ARM7: EWRAM and IWRAM.
	struct { u32 lo, hi, mask; } smcMirror[4];
	u32  smcMirrorCount;
};

// One cached page descriptor (see JitCpuProfile::pageDescBase). LAYOUT IS ABI:
// the emitter indexes this as an 8-byte stride and loads base at +0, mask at +4.
struct JitPageDesc {
	u32 hostBase;   // host address backing this guest page (0 => not mapped)
	u32 mask;       // in-page offset mask (guest addr & mask), low bits included
};

// Per-core profile slots, indexed the same way DeSmuME indexes its CPUs
// (ARMCPU_ARM9 == 0, ARMCPU_ARM7 == 1). jitInit() publishes one entry per core
// whose JIT is built in; a slot is null when that core's JIT is off.
enum { JIT_ARM9 = 0, JIT_ARM7 = 1 };
extern JitCpuProfile* jitProfile[2];

#endif // DIIS_JIT_CPU_PROFILE_H
