/****************************************************************************
 * DiiS ARM9 JIT
 *
 * jit_arm9_profile.cpp
 *
 * Fills a JitCpuProfile for the DS ARM9 (ARMv5TE). Companion to
 * jit_arm7_profile.cpp -- the only file that knows DeSmuME's ARM9 memory map
 * and CPU state layout; everything else in jit/ goes through the profile.
 *
 * A0 (infra split): state pointers, compile-time fetch and the slow
 * guest-memory path are real. canEnterThumb / canEnterArm returned false so the
 * ARM9 JIT compiled nothing.
 *
 * A2 (THUMB front-end): canEnterThumb is a real region check (ITCM / main RAM /
 * shared WRAM / ARM9 BIOS, DTCM window excluded) and arm9_cyclesForThumb
 * reproduces armcpu_exec<ARM9>()'s own per-instruction cost -- unlike the ARM7
 * (data timing mostly disabled) the ARM9 models data-access waitstates
 * (M32 = 2 on the 32-bit bus, main-RAM word = 4, slow-wait up to 16; combined as
 * max(alu, mem) for the 5-stage pipeline -- MMU_timing.h). v1 assumes the common
 * case (cached / main RAM); the hardened harness's per-block cycle compare
 * quantifies the drift.
 ***************************************************************************/

#include "jit.h"

#if defined(DIIS_JIT)

#include "../MMU.h"
#include "../armcpu.h"
#include "../MMU_timing.h"
#include "jit_arm9_region.h"
#include "jit_trace.h"      // JIT_YIELD_NUMBER
#include "../gfx3d.h"
#include "../perf_zones.h"
#include "../NDSSystem.h"   // NDS_RescheduleFlagPtr
#include <cstddef>

#ifdef DIIS_PERFZONES
// perf_zones: which slow-memory zone an ARM9 compiled-code C call lands in.
static inline PerfZone arm9MemZone(u32 addr)
{
	switch (addr >> 24) {
		case 0x03: return PZ_JIT9_M_WRAM;
		case 0x04: return (addr - 0x04000400u) < 0x200u ? PZ_JIT9_M_GXFIFO : PZ_JIT9_M_IO;
		case 0x05: case 0x07: return PZ_JIT9_M_PALOBJ;
		case 0x06: return PZ_JIT9_M_VRAM;
		default:   return PZ_JIT9_M_OTHER;
	}
}
#endif

// --- compile-time guest fetch (trace scanning / literal folding) ------------
// Routes ITCM (addr < 0x02000000) and shared main RAM correctly via the ARM9
// MMU_AT_CODE fast path (MMU.h). DTCM-as-code returns garbage there -- excluded
// by canEnter* once those go live in A2.
static u32 arm9_fetch16(u32 addr) { return _MMU_read16<ARMCPU_ARM9, MMU_AT_CODE>(addr & ~1u); }
static u32 arm9_fetch32(u32 addr) { return _MMU_read32<ARMCPU_ARM9, MMU_AT_CODE>(addr & ~3u); }

// --- runtime guest memory slow path ---------------------------------------
// _MMU_*<ARMCPU_ARM9> handles DTCM (incl. the DTCM-over-main-RAM priority),
// main RAM, shared WRAM, VRAM bank mapping, palette/OAM and I/O.
// The interpreter's READ32/WRITE32/READ16/WRITE16 (MMU.h) align the address
// before the access; the JIT hands these the raw EA (a word load's ROR comes
// from the EA it keeps), so align here the same way. _MMU_*_write32/16 and
// their reads do not align past the main-RAM / DTCM paths -- an unaligned word
// to I/O, ITCM, VRAM or WRAM would land at the unaligned offset.
static u32 arm9_slowRead(u32 addr, u32 size)
{
	addr &= ~(size - 1);
	PZ_SCOPE(arm9MemZone(addr));
	// IME / IE / IF, the divider / sqrt block, ROMCTRL and the card data port skip the
	// generic decode.
	u32 v;
	if (((addr >> 12) == 0x04000 || addr == 0x04100010u) && MMU_ARM9_hotRead(addr, size, &v)) { JIT_DIFF(jitDiffFastRead(ARMCPU_ARM9, addr, v, size);) return v; }
	switch (size) {
		case 1:  return _MMU_read08<ARMCPU_ARM9>(addr);
		case 2:  return _MMU_read16<ARMCPU_ARM9>(addr);
		default: return _MMU_read32<ARMCPU_ARM9>(addr);
	}
}

static FORCEINLINE void arm9_write(u32 addr, u32 val, u32 size)
{
	switch (size) {
		case 1:  _MMU_write08<ARMCPU_ARM9>(addr, (u8)val);  break;
		case 2:  _MMU_write16<ARMCPU_ARM9>(addr, (u16)val); break;
		default: _MMU_write32<ARMCPU_ARM9>(addr, val);      break;
	}
}

// RT_QUOTA (relaxed_timing.h): a divider / sqrt store that reached C (it may have started the
// unit, done in 26-68 cycles) ends the chain, or the game's busy-bit poll spins through the
// longer quota. (Nothing else needs it: DMA stores yield anyway, timers run far longer.)
static FORCEINLINE void arm9_quotaMathStore(u32 addr)
{
	if ((g_rtFlags & RT_QUOTA) && addr - 0x04000280u < 0x40u) jitYieldChain();
}

// A DMA register store (0x040000B0-0x040000DF) that scheduled a DMA
// (DmaController::doSchedule()). The interpreter stops armInnerLoop right after
// the store and the DMA runs before the next instruction; compiled code would
// run on to the end of the chain first. Kirby Canvas Curse maps VRAM F/G to
// LCDC, starts an immediate DMA into it and maps the bank back a few
// instructions later (another block), so every extended-palette upload landed
// unmapped and was dropped. jitYieldChain(): the next block entry yields,
// armInnerLoop sees the reschedule and the DMA runs. Stores that start the
// channel at once never come here with compiled code behind them: the thunks refuse
// them (emitIrqStoreRefusal()), so the DMA runs before the rest of the block too.
static __attribute__((noinline)) void arm9_slowWriteDma(u32 addr, u32 val, u32 size)
{
	arm9_write(addr, val, size);
	if (!MMU_new.dma[ARMCPU_ARM9][(addr - 0x040000B0u) / 12].dmaCheck) return;
	jitYieldChain();
}

static void arm9_slowWrite(u32 addr, u32 val, u32 size)
{
	addr &= ~(size - 1);   // as the interpreter's WRITE32/WRITE16 -- see arm9_slowRead()
	PZ_SCOPE(arm9MemZone(addr));
	// A store that makes an IRQ takeable (GXSTAT / IPCFIFOCNT selecting a condition that holds, a
	// block store to IME / IE) ends the chain; the thunks refuse the single stores to IME / IE
	// that do (emitIrqStoreRefusal()). (cpu.CPSR is current here: the call sequence stores it.)
	// IME / IE / IF, GXFIFO and the divider / sqrt block skip the generic decode.
	JIT_DIFF(if ((addr >> 12) == 0x04000) jitDiffFastBegin(ARMCPU_ARM9, addr, &val, 1, size);)
	if ((addr >> 12) == 0x04000 && MMU_ARM9_hotWrite(addr, val, size)) {
		JIT_DIFF(jitDiffFastEnd();)
		arm9_quotaMathStore(addr);
		if (irqTakeable(ARMCPU_ARM9)) jitYieldChain();
		return;
	}
	JIT_DIFF(jitDiffFastCancel();)
	if (addr - 0x040000B0u < 0x30u) { arm9_slowWriteDma(addr, val, size); return; }
	arm9_write(addr, val, size);
	if (irqTakeable(ARMCPU_ARM9)) jitYieldChain();
}

// Task jit-ioport: the geometry engine's ports, reached straight from the store
// thunks (gxWrite32, JTH_ST_U32) and from a block store's cold stub
// (gxfifoWriteN, JTH_GXFIFO_N) -- see JitCpuProfile. What arm9_slowWrite does
// for these addresses: MMU_ARM9_hotWrite()'s GXFIFO case, and
// _MMU_ARM9_write32()'s command-port case (0x04000440..0x040005CF; nothing
// before it in _MMU_write32 / _MMU_ARM9_write32 acts on them). The thunk has
// sent the DTCM window inline already.
static void arm9_gxWrite32(u32 addr, u32 val)
{
	PZ_SCOPE(PZ_JIT9_M_GXFIFO);
	JIT_DIFF(jitDiffFastBegin(ARMCPU_ARM9, addr, &val, 1, 4);)
	T1WriteLong(MMU.ARM9_REG, addr & 0xFFF, val);
	if (addr < 0x04000440u) gfx3d_sendCommandToFIFO(val);
	else                    gfx3d_sendCommand(addr, val);
	JIT_DIFF(jitDiffFastEnd();)
}

static u32 s_gxStoreBuf[16] __attribute__((aligned(64)));

static void arm9_gxfifoWriteN(u32 addr, u32 n)
{
	PZ_SCOPE(PZ_JIT9_M_GXFIFO);
	if (!MMU_inDTCM_W(addr)) {
		JIT_DIFF(jitDiffFastBegin(ARMCPU_ARM9, addr, s_gxStoreBuf, n, 4);)
		gfx3d_sendCommandWordsToFIFO(addr & 0xFFF, s_gxStoreBuf, n);
		JIT_DIFF(jitDiffFastEnd();)
		return;
	}
	for (u32 k = 0; k < n; k++) arm9_write(addr + 4 * k, s_gxStoreBuf[k], 4);
}

// Task jit-divio: the store thunks keep the IRQ registers and the divider /
// sqrt block off slowWrite (JitCpuProfile::ioRegBase); the stores that start
// the divider / sqrt unit (DIVDENOM / SQRTPARAM words) and REG_IF stores come
// here, aligned and outside the DTCM window: MMU_ARM9_hotWrite() takes all of
// them, as it would from slowWrite.
static void arm9_ioWrite32(u32 addr, u32 val)
{
	PZ_SCOPE(PZ_JIT9_M_IO);
	JIT_DIFF(jitDiffFastBegin(ARMCPU_ARM9, addr, &val, 1, 4);)
	MMU_ARM9_hotWrite(addr, val, 4);
	JIT_DIFF(jitDiffFastEnd();)
	arm9_quotaMathStore(addr);
	if (irqTakeable(ARMCPU_ARM9)) jitYieldChain();   // IF: the GXFIFO condition re-raised it
}

static void arm9_smcInvalidate(u32 addr) { jitCacheArm9.invalidateSMCTarget(addr); }

static u32  arm9_swiHandler(u32 comment) { (void)comment; return 0; }   // A5

// Region rule (ITCM / main RAM / shared WRAM / ARM9 BIOS, DTCM window
// excluded) lives in jit_arm9_region.h, shared with jitRunArm9()'s direct
// (non-indirect) call. canEnterArm honours DIIS_JIT_ARM9_THUMB_ONLY there.
static bool arm9_canEnterThumb(u32 pc) { return jitArm9CanEnter(pc, true);  }
static bool arm9_canEnterArm(u32 pc)   { return jitArm9CanEnter(pc, false); }

// Per-instruction cycle cost -- must reproduce armcpu_exec<ARM9>()'s own return
// (see thumb_instructions.cpp). Code-fetch cycles are off (Fetch() returns 1);
// data accesses go through max(alu, memCycles) (MMU_aluMemCycles<ARM9>). With
// this build's timing flags (ACCOUNT_FOR_NON_SEQUENTIAL_ACCESS /
// ENABLE_CACHE_CONTROLLER_EMULATION off, ACCOUNT_FOR_DATA_TCM_SPEED on) a
// main-RAM access via _MMU_accesstime falls through to MMU_WAIT[0x02] = M16,
// where M32 = 2 for the ARM9 32-bit bus: word = 4, half/byte = 2. v1 assumes
// main RAM (the common case; ITCM/DTCM/WRAM are cheaper, so this over-counts a
// bounded amount, surfaced by the harness's cycle-drift telemetry).
static u8 arm9_cyclesForThumb(u16 op)
{
	// main-RAM data-access costs after the max(alu, mem) combine
	enum { LDW = 4, STW = 4, LDHB = 3, STHB = 2 };

	switch (op >> 12) {
		case 0x4:
			if ((op & 0x0FC0) == 0x0340) return 3;          // MUL (2..5, data-dep; mid)
			if ((op & 0x0400) == 0) {                        // F4 ALU (not hi-reg/BX)
				const u16 aluOp = (op >> 6) & 0xF;
				if (aluOp == 2 || aluOp == 3 || aluOp == 4 || aluOp == 7)
					return 2;                                 // shift by register: 1S+1I
			} else if ((op & 0x0380) == 0x0380) {
				return 4;                                     // F5 BLX (reg): OP_BLX_THUMB
			} else if ((op & 0x0380) == 0x0300) {
				return 3;                                     // F5 BX (reg): OP_BX_THUMB
			}
			return 1;                                        // F4 ALU (rest) / F5 hi-reg
		case 0x5: {                                          // F7/F8 reg-offset ld/st
			switch (op & 0x0E00) {
				case 0x0000: return STW;                     // STR
				case 0x0200: return STHB;                    // STRH
				case 0x0400: return STHB;                    // STRB
				case 0x0600: return LDHB;                    // LDRSB
				case 0x0800: return LDW;                     // LDR
				case 0x0A00: return LDHB;                    // LDRH
				case 0x0C00: return LDHB;                    // LDRB
				default:     return LDHB;                    // LDRSH
			}
		}
		case 0x6: case 0x9:                                  // F9 word / F11 SP word
			return (op & 0x0800) ? LDW : STW;
		case 0x7:                                            // F9 byte
			return (op & 0x0800) ? LDHB : STHB;
		case 0x8:                                            // F10 half
			return (op & 0x0800) ? LDHB : STHB;
		case 0xB: {
			if ((op & 0x0F00) == 0x0000) return 1;           // F13 ADD/SUB SP
			if ((op & 0x0600) == 0x0400) {                   // F14 PUSH/POP
				const u32 regs = __builtin_popcount(op & 0xFF);
				const bool extra = (op & 0x0100) != 0;       // LR (PUSH) / PC (POP)
				if (op & 0x0800) {                           // POP
					if (extra) {                             // POP {..,PC}
						u32 c = 4 * (regs + 1);
						return (u8)(c < 5 ? 5 : c);
					}
					u32 c = 4 * regs;
					return (u8)(c < 2 ? 2 : c);
				}
				u32 c = 4 * (regs + (extra ? 1 : 0));        // PUSH
				const u32 alu = extra ? 4 : 3;
				return (u8)(c < alu ? alu : c);
			}
			return 1;
		}
		case 0xC: {                                          // F15 LDMIA/STMIA
			u32 n = __builtin_popcount(op & 0xFF);
			if (!n) n = 1;
			u32 c = 4 * n;
			const u32 alu = (op & 0x0800) ? 3 : 2;           // LDMIA 3 / STMIA 2
			return (u8)(c < alu ? alu : c);
		}
		case 0xD:                                            // F16 Bcc (not-taken)
			if ((op & 0x0F00) == 0x0F00) return 3;           // SWI (terminator)
			return 1;                                        // taken +3 hardcoded in jit_thumb
		case 0xE:                                            // F18 B / BLX suffix
			return (op & 0x0800) ? 3 : 1;                    // 0xE800 BLX suffix / 0xE000 B
		case 0xF:                                            // F19 BL prefix/suffix
			return 4;
		case 0xA:                                            // F12 ADD PC/SP
			return 1;
		default:                                             // F1/F2/F3
			return 1;
	}
}
// Per-ARM-instruction cycle cost, approximating armcpu_exec<ARM9>()'s return
// (arm_instructions.cpp). B1's opcode set is exact at a flat 1: data-processing
// (imm operand2) returns 1 (OP_*_IMM_VAL -> OP_xxx(1,3), Rd!=15); a predicated
// instruction whose condition fails is 1 cycle (armcpu.cpp: "condition=false:
// 1S cycle"); a NOT-taken conditional branch is 1 (its taken cost, 3, is
// hardcoded at the exit in jit_arm.cpp, matching OP_B/OP_BL). Grows per B-group
// (loads/stores add max(alu,mem); lists scale with the register count).
// Per-ARM-instruction cost, ARM9 max(alu, mem) model. Data-processing = 1
// (OP_xxx(1,3), Rd != 15); a failed predication = 1 (armcpu.cpp "1S cycle"); a
// not-taken conditional branch = 1 (taken cost 3 is hardcoded at the exit,
// matching OP_B/OP_BL). LDR/STR single transfer (bits 27..26 == 01) via
// MMU_aluMemAccessCycles, assuming main RAM (word mem = 4): LDR max(3,4) = 4,
// STR max(2,4) = 4, LDRB max(3,2) = 3, STRB max(2,2) = 2. Same "assume main
// RAM" coarseness as arm9_cyclesForThumb -- a runtime EA penalty (v2) is the
// real fix; the harness cycDrift telemetry tracks the error meanwhile.
static u8 arm9_cyclesForArm(u32 op)
{
	// cond == NV: ARMv5 unconditional space. DeSmuME executes only BLX imm here
	// (a taken branch, cost baked at the JIT exit); everything else is 1S.
	if ((op >> 28) == 0xF) return 1;
	// CLZ (bits 27..20 == 0x16, bits 7..4 == 0x1): OP_CLZ returns 2.
	if ((op & 0x0FF000F0u) == 0x01600010u) return 2;
	// QADD / QSUB / QDADD / QDSUB and the SM* DSP multiplies: all return 2
	// (the Rd == 15 PC-write path, which returns 3, bails in the emitter).
	if ((op & 0x0F900FF0u) == 0x01000050u) return 2;
	if ((op & 0x0F900090u) == 0x01000080u) return 2;
	// MCR (coprocessor register transfer, L=0): OP_MCR returns 2.
	if ((op & 0x0F100010u) == 0x0E000010u) return 2;
	// MRC (L=1): OP_MRC returns 4.
	if ((op & 0x0F100010u) == 0x0E100010u) return 4;

	if (((op >> 26) & 3) == 1) {              // LDR / STR single data transfer
		const bool B = (op >> 22) & 1;
		const bool L = (op >> 20) & 1;
		if (L && !B && ((op >> 12) & 0xFu) == 15) return 5;   // LDR pc: OP_LDR's b (5) path
		if (!B) return 4;                     // word
		return L ? 3 : 2;                     // byte
	}
	// extra load/store LDRH/STRH/LDRSB/LDRSH (000, bit7&bit4, bits6..5 != 0)
	if ((op & 0x0E000000u) == 0 && (op & 0x90u) == 0x90u && (op & 0x60u) != 0) {
		// LDRD/STRD (bit20 == 0, bits6..5 >= 10): two word accesses, ~= 8 (assume
		// main RAM, same coarseness as the LDM 4*n row).
		if (((op >> 20) & 1) == 0 && ((op >> 5) & 3) >= 2) return 8u;
		return ((op >> 20) & 1) ? 3u : 2u;   // load max(3,2)=3 / STRH max(2,2)=2
	}
	// LDM / STM block data transfer (bits 27..25 == 100): MMU_aluMemCycles(2|1, c)
	// with c = sum of per-word access cost. Same "assume main RAM" word = 4 as the
	// single transfer above; c = 4*n dominates the alu term for any non-empty list.
	if ((op & 0x0E000000u) == 0x08000000u) {
		u32 n = (u32)__builtin_popcount(op & 0xFFFFu);
		if (!n) n = 1;
		return (u8)(4u * n);
	}
	// BX / BLX register (misc space) -- OP_BX / OP_BLX_REG return 3.
	if ((op & 0x0FFFFFD0u) == 0x012FFF10u) return 3;
	// SWP / SWPB : MMU_aluMemCycles(4, read + write); "assume main RAM" per-access
	// word = 4, byte = 2 (same coarseness as the single-transfer rows above).
	if ((op & 0x0FB00FF0u) == 0x01000090u) return ((op >> 22) & 1) ? 4u : 8u;
	// Multiply / multiply-long (bits 27..23 == 0000x, bits 7..4 == 1001). The
	// interpreter cost is data-dependent on Rs (short MUL 2..5 / MLA 3..6, long
	// 3..6 non-accum / 4..7 accum) -- a fixed per-form mid estimate here; the
	// harness cycDrift telemetry tracks the error.
	if ((op & 0x0FC000F0u) == 0x00000090u || (op & 0x0F8000F0u) == 0x00800090u) {
		const bool longForm = (op >> 23) & 1;
		const bool accum    = (op >> 21) & 1;
		return (u8)(longForm ? (accum ? 5 : 4) : (accum ? 4 : 3));
	}
	// Data-processing, register operand2 shifted by a register (class 00, bit25 == 0,
	// bit7 == 0, bit4 == 1): OP_xxx_<shift>_REG returns 2 (1S + 1I for the extra
	// shifter cycle). Rd == 15 bails in the emitter. Shift-by-immediate and the
	// immediate operand2 form stay at 1 (handled by the fall-through).
	if (((op >> 26) & 3) == 0 && (op & 0x02000090u) == 0x00000010u) return 2;
	// data-processing (class 00) writing Rd == 15: OP_xxx's b (PC-write) path --
	// 3 for the immediate / shift-by-immediate operand2 forms, 4 when operand2 is
	// shifted by a register. Multiplies / CLZ / QADD / DSP muls / BX / SWP are
	// matched above and returned; MRS/MSR (the 10x0 control space) is excluded so
	// it keeps its flat 1.
	if (((op >> 26) & 3) == 0 && ((op >> 12) & 0xFu) == 15 &&
	    !(((op >> 23) & 3) == 2 && !((op >> 20) & 1))) {
		const bool regShift = (op & 0x02000010u) == 0x00000010u && !((op >> 7) & 1);
		return regShift ? 4u : 3u;
	}
	return 1;
}

// OP_LDR / OP_LDRB's own return for a literal-pool EA (main RAM or ITCM; the
// emitter never folds a DTCM one). ARM9 data timing is a pure function of the
// address and MMU.DTCMRegion in this build (no cache controller, no
// non-sequential tracking), and a DTCM move flushes jitCacheArm9.
static u32 arm9_litLoadCycles(u32 ea, u32 size)
{
	return size == 1 ? MMU_aluMemAccessCycles<ARMCPU_ARM9, 8,  MMU_AD_READ>(3, ea)
	                 : MMU_aluMemAccessCycles<ARMCPU_ARM9, 32, MMU_AD_READ>(3, ea);
}

static JitCpuProfile s_arm9Profile;

void jitArm9WramMirror()
{
	// (nothing mapped: any size does, the window reads as empty)
	const u32 mask = MMU.MMU_MASK[ARMCPU_ARM9][0x30];
	s_arm9Profile.smcMirror[2].lo   = 0x03000000u;               // shared WRAM (WRAMCNT)
	s_arm9Profile.smcMirror[2].hi   = 0x04000000u;
	s_arm9Profile.smcMirror[2].mask = mask < 0x3FFFu ? 0x7FFFu : mask;
}

JitCpuProfile* jitBuildArm9Profile()
{
	s_arm9Profile.state.gpr       = &NDS_ARM9.R[0];
	s_arm9Profile.state.cpsr      = &NDS_ARM9.CPSR.val;
	s_arm9Profile.state.readTable = nullptr;               // inline fast path: post-A3

	s_arm9Profile.fetch16        = arm9_fetch16;
	s_arm9Profile.fetch32        = arm9_fetch32;
	s_arm9Profile.slowRead       = arm9_slowRead;
	s_arm9Profile.slowWrite      = arm9_slowWrite;
	s_arm9Profile.smcInvalidate  = arm9_smcInvalidate;
	s_arm9Profile.gxWrite32      = arm9_gxWrite32;
	s_arm9Profile.gxfifoWriteN   = arm9_gxfifoWriteN;
	s_arm9Profile.gxStoreBuf     = (u32)(uintptr_t)s_gxStoreBuf;

	s_arm9Profile.swiHandler     = arm9_swiHandler;
	s_arm9Profile.canEnterThumb  = arm9_canEnterThumb;
	s_arm9Profile.canEnterArm    = arm9_canEnterArm;
	s_arm9Profile.cyclesForThumb = arm9_cyclesForThumb;
	s_arm9Profile.cyclesForArm   = arm9_cyclesForArm;
	s_arm9Profile.litLoadCycles  = arm9_litLoadCycles;

	s_arm9Profile.isaLevel    = 5;                          // ARMv5TE
	// ARM9 executes from ITCM (mirrored over 0x00000000..0x01FFFFFF: bank 0x00
	// and bank 0x01, where the SDK runs it at 0x01FF8000), main RAM (0x02,
	// shared) and shared WRAM (0x03). DTCM never executes. Without bank 0x01
	// an ITCM block was never registered, so code copied over it ran stale
	// (Pokemon B2's crt0 reuses 0x01FF8000 for two boot handshake routines).
	// The static mask can't track relocatable TCM, so it is
	// backed by a full jitCacheArm9 flush on any CP15 TCM-config write
	// (cp15.cpp) -- a relocated DTCM sharing a tracked bank just costs a
	// wasted empty-bucket walk.
	s_arm9Profile.smcBankMask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3);
	// ITCM is 32 KB repeated over 0x00000000..0x01FFFFFF: a write through any
	// alias reaches code compiled at every other.
	s_arm9Profile.smcMirror[0].lo   = 0x00000000u;
	s_arm9Profile.smcMirror[0].hi   = 0x02000000u;
	s_arm9Profile.smcMirror[0].mask = 0x7FFFu;
	s_arm9Profile.smcMirror[1].lo   = 0x02000000u;               // main RAM
	s_arm9Profile.smcMirror[1].hi   = 0x03000000u;
	s_arm9Profile.smcMirror[1].mask = _MMU_MAIN_MEM_MASK;
	jitArm9WramMirror();
	s_arm9Profile.smcMirrorCount    = 3;

	// P16: two-region inline load guard (main RAM + DTCM inline; every other
	// region via the slowRead C call). MMU.MAIN_MEM / MMU.ARM9_DTCM are allocated
	// by MMU_Init (before jitInit) and never reallocated. MMU.DTCMRegion is read
	// live at emit time (baked per-block); every path that moves it flushes
	// jitCacheArm9. pageDescBase stays 0 -- this path does not use the descriptor
	// table.
	s_arm9Profile.mainMemBase       = (u32)(uintptr_t)MMU.MAIN_MEM;
	s_arm9Profile.arm9MainMask      = _MMU_MAIN_MEM_MASK;
	s_arm9Profile.arm9DtcmBase      = (u32)(uintptr_t)MMU.ARM9_DTCM;
	s_arm9Profile.arm9DtcmRegionPtr = (u32)(uintptr_t)&MMU.DTCMRegion;
	s_arm9Profile.arm9DtcmOddPtr    = (u32)(uintptr_t)&MMU.DTCMOdd;
	// ITCM loads inline too (allocated with MAIN_MEM /
	// ARM9_DTCM, same lifetime). Stores still use slowWrite.
	s_arm9Profile.arm9ItcmBase      = (u32)(uintptr_t)MMU.ARM9_ITCM;

	// Task jit-divio: IME / IE / IF and the divider / sqrt block in the thunks,
	// as MMU_ARM9_hotRead / hotWrite do them (see jitEmitMemThunks). ARM9_REG
	// is a fixed array; MMU_MEM[ARM9][0x40] is it with mask 0xFFFFFF.
	static_assert(offsetof(MMU_struct, reg_IE) == offsetof(MMU_struct, reg_IME) + 8 &&
	              offsetof(MMU_struct, reg_IF) == offsetof(MMU_struct, reg_IME) + 16, "IRQ register layout");
	static_assert(sizeof(NDS_ARM9.waitIRQ) == 4 && sizeof(*NDS_RescheduleFlagPtr()) == 1, "flag widths");
	s_arm9Profile.ioRegBase   = (u32)(uintptr_t)MMU.ARM9_REG;
	s_arm9Profile.irqRegBase  = (u32)(uintptr_t)&MMU.reg_IME[ARMCPU_ARM9];
	s_arm9Profile.reschedFlag = (u32)(uintptr_t)NDS_RescheduleFlagPtr();
	s_arm9Profile.waitIrq     = (u32)(uintptr_t)&NDS_ARM9.waitIRQ;
	s_arm9Profile.ioWrite32   = arm9_ioWrite32;

#if defined(JIT_DIFFERENTIAL_TESTING)
	// P16 inline stores bypass the _MMU_write* choke points; journal them
	// directly. Null (and the call is not emitted) otherwise.
	s_arm9Profile.journalNote = jitDiffJournalNote;
#endif

	return &s_arm9Profile;
}

#endif // DIIS_JIT
