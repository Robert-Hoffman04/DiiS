/****************************************************************************
 * DiiS ARM9 JIT
 *
 * jit_arm.cpp
 *
 * ARM (32-bit) emitter table, ARMv4T / ARMv5TE. Runs on the same
 * jit_trace.cpp scanner, register allocator, packed-flag helpers and
 * slow-memory path as jit_thumb.cpp -- it is a second decoder + emitter
 * table, not a new core. Currently wired only into the ARM9 dispatch
 * (jitRunArm9); the ARM7 profile's canEnterArm stays false.
 *
 * Current scope:
 *   B1 - per-instruction predication wrapper; data-processing with an
 *        immediate operand2 (all 16 ALU ops, S bit); B / BL.
 *   B2 - data-processing with a register operand2 shifted by an immediate
 *        (LSL/LSR/ASR/ROR #n, incl. RRX); the shifter-carry semantics match
 *        arm_instructions.cpp's *_IMM macros exactly.
 *   B3  - LDR / STR (word / byte), immediate or register(shift-by-imm) offset,
 *        pre/post-index, writeback, unaligned-word-load rotate; pc-relative
 *        literal folds to a constant EA. cond == AL only (predicated ends the
 *        trace).
 *   B3b - extra load/store: LDRH / STRH / LDRSB / LDRSH (imm8 or unshifted
 *        register offset). LDRD / STRD -> B7. Shares emitLoadStoreTail.
 *   B4  - block data transfer: LDM / STM, all four addressing modes
 *        (IA/IB/DA/DB), optional writeback. pc in the register list makes an
 *        LDM a block terminator with ARMv5 bit0 interworking (the common
 *        function-return shape). The S form without pc (user-bank
 *        transfer) compiles in emitBlockTransferUser(); STM with pc,
 *        LDM{pc}^ (CPSR restore), an empty list, base == pc, and
 *        base-in-list + writeback all end the trace. cond == AL only.
 *   B5  - multiplies: MUL / MLA (32-bit) and UMULL / SMULL / UMLAL / SMLAL
 *        (64-bit), S bit sets N/Z only. PPC mullw + mulhw/mulhwu; the long
 *        accumulate is an addc/adde pair. cond == AL only; pc operands and the
 *        ARM-unpredictable long-form aliasings end the trace.
 *   B6  - misc: BX / BLX reg (block terminator, ARMv5 bit0 interworking, same
 *        shape as LDM{pc}); SWP / SWPB (ordered load+store at [Rn], word form
 *        rotates); MRS Rd,CPSR (= the packed flags word); MSR CPSR/SPSR (a
 *        CPSR mode switch, T flip or USR-mode control write takes the
 *        interpreter fallback at run time). Coprocessor and BKPT end the trace;
 *        ARM7 HLE SWIs compile in place (jitEmitArm7Swi), other SWIs end the
 *        trace. cond == AL only.
 *   B7  - ARMv5TE delta, part 1: CLZ (cntlzw), BLX immediate (NV-space, always
 *        ARM->THUMB), PLD (hint, no-op), LDRD / STRD (register pair, two word
 *        accesses).
 *   B7b - ARMv5TE delta, part 2: QADD / QSUB / QDADD / QDSUB with saturation and
 *        the sticky CPSR.Q flag (bit 27); the SM* signed-halfword DSP multiplies
 *        (SMUL / SMLA / SMLAL / SMULW / SMLAW <x><y>). Q on overflow is set via
 *        PPC add/subf XER[OV]; SMLAL is a 64-bit accumulate (as OP_SMLAL_*).
 *        The B1-B6 PC-writer audit: every pc-writing emitter (data-proc -> pc,
 *        LDR -> pc, extra ld/st -> pc, multiply -> pc, QADD -> pc) ends the
 *        trace; only LDM{pc} (B4) and BX/BLX (B6) compile a pc write, both with
 *        the ARMv5 bit0 interworking branch. LDR{pc} / MOV pc,lr interworking
 *        landed in B7c.
 *   B7c - PC-write interworking: LDR pc,[...] (ARMv5 LDTBit -- bit0 of the
 *        loaded word selects the resume ISA, LDM{pc} shape) and non-S
 *        data-processing writing Rd == 15 (MOV pc,lr / ADD pc,pc,rN -- a plain
 *        ARM-mode jump to the ALU result, no mask, no mode switch, matching
 *        OP_xxx's next_instruction = result path). Both block terminators.
 *        S-form data-proc -> pc (SPSR restore) and predicated PC writes ended
 *        the trace here; later phases compile SUBS/MOVS pc,lr, LDMcc{pc},
 *        LDRcc pc and predicated non-S ALU pc writes (jump tables) natively.
 *   B6b - data-processing with a register operand2 shifted by a register
 *        (LSL/LSR/ASR/ROR by Rs&0xFF, bit4 == 1 && bit7 == 0). Runtime amount,
 *        so the shifter carry needs runtime branches; the value/carry edges at
 *        0, 32, >32 and (ROR) the &0x1F wrap match arm_instructions.cpp's *_REG
 *        macros exactly. Routed through the shared ALU core. Rn/Rm/Rs == pc
 *        (pipeline+12 read) ends the trace.
 * Everything else ends the trace cleanly at that PC (the interpreter takes
 * it) -- never a guess. See jit_thumb.cpp for the shared idioms.
 ***************************************************************************/

#include "jit_trace.h"

#if defined(DIIS_JIT)

#include "jit_ppc_emitter.h"
#include "../NDSSystem.h"
#include "../cp15.h"
#include "../armcpu.h"
#include "../bios.h"

// §16 predicated-branch coverage counters (defined in jit_exec.cpp). Declared at
// file scope so the reference from the anonymous-namespace emitter below resolves
// to the real global, not a namespace-local symbol.
extern u64 g_jitPredBcc7, g_jitPredBcc9;

namespace {

// Materialise a 32-bit constant into host register r (1 or 2 words).
inline void emitLoadImm32(u32*& p, u8 r, u32 v)
{
	if ((s32)(s16)v == (s32)v) { *p++ = PPC_LI(r, v & 0xFFFF); return; }
	*p++ = PPC_LIS(r, v >> 16);
	if (v & 0xFFFF) *p++ = PPC_ORI(r, r, v & 0xFFFF);
}

inline u32 ror32(u32 x, u32 n)
{
	n &= 31;
	return n ? ((x >> n) | (x << (32 - n))) : x;
}

enum { COND_AL = 0xE, COND_NV = 0xF };

// operand2 result: value in PPC_R12, plus what the barrel shifter did to the
// carry flag (only consumed by the logical ALU ops + MOV/MVN when S is set).
enum ShiftCarry { SC_UNCHANGED, SC_KNOWN, SC_INREG };
struct Op2 { ShiftCarry carry; bool known; };   // value: always PPC_R12; carry reg: always PPC_R10

// ------------------------------------------------------------------ B / BL
// cond .. 101 L[24] offset24         target = PC+8 + signext24(offset)<<2
void emitBranch(JitTraceCtx& ctx, u32 op, u8 cond)
{
	u32*& p = ctx.emitPtr;
	const bool isBL   = (op >> 24) & 1;
	const s32  sOff   = (s32)(op << 8) >> 6;           // signext24 << 2
	const u32  target = ctx.currentPC + 8 + (u32)sOff;
	const u32  retLR  = ctx.currentPC + 4;

	ctx.ensureArena();

	if (cond == COND_AL) {
		u32 lockedMask = 0;
		if (isBL) {
			const u8 hLR = ctx.writeReg(14, true, lockedMask);
			emitLoadImm32(p, hLR, retLR);
		}
		ctx.emitStaticExit(target, ctx.instrCount + 1, 3);   // OP_B/OP_BL return 3
		ctx.instrCount++;
		ctx.currentPC += 4;
		ctx.endBlock = true;
		ctx.blockTerminatedEarly = true;
		return;
	}

	// Predicated (cond != AL): compile a taken-exit + cond-false fall-through.
	// Historically (GO-FIX-PH) this bailed to the interpreter -- a compiled
	// version reproducibly corrupted the host heap in sustained PH ARM9 runs and
	// manual review never found the defect. §16 re-opened it, rebuilt on the
	// post-P12 emitter and shaped byte-for-byte like the THUMB F16 conditional
	// branch (jit_thumb.cpp case 26/27), which has soaked clean on ARM9 for 64M+
	// blocks. The pre-P12 taken path did two pointer-based stores (packed flags
	// -> *cpsr, and an out->instructions load/modify/store); both are gone now
	// (flags ride r30, the trampoline writes them once; the count is an addi
	// r31), which is the most likely reason the corruption predates and does not
	// survive P12.
	//
	// This was gated behind -DJIT_ARM_PRED_BRANCH while it was being proven out.
	// Both CPU-correctness gates then cleared with zero new failures: armwrestler
	// (ARM9, §8.2) and arm7wrestler (ARM7, §8.3), plus ~1.3B-instruction ARM9
	// differential/soak coverage (§16). The gate is now removed -- predicated
	// Bcc/BLcc always compile. Both Bcc and BLcc compile here. BLcc's taken path
	// additionally writes guest R14 = retLR: it does so with a *direct* store to
	// the gpr backing slot, emitted after emitDirtyRegisterFlush (which would
	// otherwise re-flush a stale cached R14 over it) and touching only scratch
	// r11 -- so the taken path never mutates the compile-time register cache and
	// the cond-false fall-through keeps compiling with its allocator state
	// untouched, exactly like the register-write-free THUMB F16 path.
	(ctx.cpu.isaLevel >= 5 ? g_jitPredBcc9 : g_jitPredBcc7)++;

	u32* guard = ctx.emitCondSkip(cond);

	// --- taken path: exit the block at `target` (byte-for-byte the THUMB F16 shape) ---
	{
	JIT_STAT_SCOPE(ctx, JCS_EXIT, false);
	ctx.emitAddCycles(ctx.cyclesAccum + 3);             // OP_B_COND / OP_BL taken cost
	if (isBL)                                            // guest R14 = return address
		emitLoadImm32(p, ctx.hostRegFor(14), retLR);    // pinned reg; only the taken path runs this
	ctx.emitResultMetadata(ctx.instrCount + 1, 0);
#if JIT_SPIN_SKIP
	if (!isBL) ctx.emitSpinSkip(target);                // ARM poll loop back-edge (jit_trace.cpp)
#endif
	ctx.emitChainTail(target);
	}

	// --- cond-false falls through: keep compiling the block ---
	ctx.patchCondSkip(guard);
}

// -------------------------------------- operand2 = Rm shifted by a register
// The register-specified shift form (bit4 == 1, bit7 == 0). The shift amount is
// the low byte of Rs, read at runtime, so the shifter carry needs runtime
// branches: the value/carry edges at amount 0, 32, >32 and (ROR) the &0x1F wrap
// reproduce arm_instructions.cpp's LSL/LSR/ASR/ROR _REG macros exactly. Value ->
// PPC_R12; when wantCarry, the shifter carry (0/1) -> PPC_R10. Clobbers R8/R11.
Op2 emitOp2ShiftReg(JitTraceCtx& ctx, u32 op, u8 hRm, u8 hRs, bool wantCarry)
{
	u32*& p = ctx.emitPtr;
	const u8 type = (op >> 5) & 3;   // 0 LSL, 1 LSR, 2 ASR, 3 ROR
	Op2 r = { wantCarry ? SC_INREG : SC_UNCHANGED, false };

	if (wantCarry) ctx.ensureFlagsLoaded();          // force the CPSR load onto the linear path
	*p++ = PPC_RLWINM(PPC_R11, hRs, 0, 24, 31);      // sh = Rs & 0xFF

	if (!wantCarry) {
		switch (type) {
		case 0:      // LSL: sh >= 32 -> 0
		case 1: {    // LSR: sh >= 32 -> 0
			*p++ = PPC_ANDI_(PPC_R8, PPC_R11, 0xE0);
			u32* toZero = p++;                                  // BNE -> zero
			*p++ = (type == 0) ? PPC_SLW(PPC_R12, hRm, PPC_R11)
			                   : PPC_SRW(PPC_R12, hRm, PPC_R11);
			u32* done = p++;                                    // B -> done
			*toZero = PPC_BNE((u32)((p - toZero) * 4));
			*p++ = PPC_LI(PPC_R12, 0);
			*done = PPC_B((u32)((p - done) * 4));
			break;
		}
		case 2: {    // ASR: SRAW covers 0..63 incl. sign-fill >= 32; clamp sh >= 32 -> 31
			*p++ = PPC_ANDI_(PPC_R8, PPC_R11, 0xE0);
			u32* skip = p++;                                    // BEQ -> shift
			*p++ = PPC_LI(PPC_R11, 31);
			*skip = PPC_BEQ((u32)((p - skip) * 4));
			*p++ = PPC_SRAW(PPC_R12, hRm, PPC_R11);
			break;
		}
		default: {   // ROR: (sh & 0x1F) == 0 -> identity, else ROR(Rm, sh & 0x1F)
			*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 27, 31);     // sh & 0x1F
			*p++ = PPC_CMPWI(0, PPC_R11, 0);
			u32* ident = p++;                                   // BEQ -> identity
			*p++ = PPC_SUBFIC(PPC_R8, PPC_R11, 32);             // 32 - k
			*p++ = PPC_RLWNM(PPC_R12, hRm, PPC_R8, 0, 31);      // ROL(Rm, 32-k) == ROR(Rm, k)
			u32* done = p++;                                    // B -> done
			*ident = PPC_BEQ((u32)((p - ident) * 4));
			*p++ = PPC_OR(PPC_R12, hRm, hRm);
			*done = PPC_B((u32)((p - done) * 4));
			break;
		}
		}
		return r;
	}

	// ---- carry-producing (S && logical). sh == 0 -> value = Rm, carry = old C ----
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	u32* nz = p++;                                              // BNE -> nonzero
	*p++ = PPC_OR(PPC_R12, hRm, hRm);
	*p++ = PPC_EXTRACT_FLAG_BIT(PPC_R10, JITF_C);
	u32* d0 = p++;                                              // B -> done
	*nz = PPC_BNE((u32)((p - nz) * 4));

	switch (type) {
	case 0: {    // S_LSL_REG
		*p++ = PPC_CMPWI(0, PPC_R11, 32);
		u32* bGt = p++;                                         // BGT -> above32
		u32* bEq = p++;                                         // BEQ -> eq32
		// 1..31: val = Rm << sh ; c = bit(32-sh) = (Rm >> (32-sh)) & 1
		*p++ = PPC_SLW(PPC_R12, hRm, PPC_R11);
		*p++ = PPC_SUBFIC(PPC_R8, PPC_R11, 32);
		*p++ = PPC_SRW(PPC_R10, hRm, PPC_R8);
		*p++ = PPC_RLWINM(PPC_R10, PPC_R10, 0, 31, 31);
		u32* d1 = p++;                                          // B -> done
		*bEq = PPC_BEQ((u32)((p - bEq) * 4));
		// sh == 32: val = 0 ; c = bit0(Rm)
		*p++ = PPC_LI(PPC_R12, 0);
		*p++ = PPC_RLWINM(PPC_R10, hRm, 0, 31, 31);
		u32* d2 = p++;                                          // B -> done
		*bGt = PPC_BGT((u32)((p - bGt) * 4));
		// sh > 32: val = 0 ; c = 0
		*p++ = PPC_LI(PPC_R12, 0);
		*p++ = PPC_LI(PPC_R10, 0);
		*d1 = PPC_B((u32)((p - d1) * 4));
		*d2 = PPC_B((u32)((p - d2) * 4));
		break;
	}
	case 1: {    // S_LSR_REG
		*p++ = PPC_CMPWI(0, PPC_R11, 32);
		u32* bGt = p++;                                         // BGT -> above32
		u32* bEq = p++;                                         // BEQ -> eq32
		// 1..31: val = Rm >> sh ; c = bit(sh-1)
		*p++ = PPC_SRW(PPC_R12, hRm, PPC_R11);
		*p++ = PPC_ADDI(PPC_R8, PPC_R11, -1);
		*p++ = PPC_SRW(PPC_R10, hRm, PPC_R8);
		*p++ = PPC_RLWINM(PPC_R10, PPC_R10, 0, 31, 31);
		u32* d1 = p++;                                          // B -> done
		*bEq = PPC_BEQ((u32)((p - bEq) * 4));
		// sh == 32: val = 0 ; c = bit31(Rm)
		*p++ = PPC_LI(PPC_R12, 0);
		*p++ = PPC_RLWINM(PPC_R10, hRm, 1, 31, 31);
		u32* d2 = p++;                                          // B -> done
		*bGt = PPC_BGT((u32)((p - bGt) * 4));
		// sh > 32: val = 0 ; c = 0
		*p++ = PPC_LI(PPC_R12, 0);
		*p++ = PPC_LI(PPC_R10, 0);
		*d1 = PPC_B((u32)((p - d1) * 4));
		*d2 = PPC_B((u32)((p - d2) * 4));
		break;
	}
	case 2: {    // S_ASR_REG
		*p++ = PPC_CMPWI(0, PPC_R11, 32);
		u32* bGe = p++;                                         // BGE -> ge32
		// 1..31: val = (s32)Rm >> sh ; c = bit(sh-1)
		*p++ = PPC_SRAW(PPC_R12, hRm, PPC_R11);
		*p++ = PPC_ADDI(PPC_R8, PPC_R11, -1);
		*p++ = PPC_SRW(PPC_R10, hRm, PPC_R8);
		*p++ = PPC_RLWINM(PPC_R10, PPC_R10, 0, 31, 31);
		u32* d1 = p++;                                          // B -> done
		*bGe = PPC_BGE((u32)((p - bGe) * 4));
		// sh >= 32: val = sign-fill ; c = bit31(Rm)
		*p++ = PPC_SRAWI(PPC_R12, hRm, 31);
		*p++ = PPC_RLWINM(PPC_R10, hRm, 1, 31, 31);
		*d1 = PPC_B((u32)((p - d1) * 4));
		break;
	}
	default: {   // S_ROR_REG : sh != 0 here
		// sh5 = sh & 0x1F ; sh5 == 0 -> val = Rm, c = bit31(Rm)
		//                   else     -> val = ROR(Rm, sh5), c = bit(sh5-1)
		*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 27, 31);
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		u32* rot = p++;                                         // BNE -> rot
		*p++ = PPC_OR(PPC_R12, hRm, hRm);
		*p++ = PPC_RLWINM(PPC_R10, hRm, 1, 31, 31);
		u32* d1 = p++;                                          // B -> done
		*rot = PPC_BNE((u32)((p - rot) * 4));
		*p++ = PPC_SUBFIC(PPC_R8, PPC_R11, 32);
		*p++ = PPC_RLWNM(PPC_R12, hRm, PPC_R8, 0, 31);
		*p++ = PPC_ADDI(PPC_R8, PPC_R11, -1);
		*p++ = PPC_SRW(PPC_R10, hRm, PPC_R8);
		*p++ = PPC_RLWINM(PPC_R10, PPC_R10, 0, 31, 31);
		*d1 = PPC_B((u32)((p - d1) * 4));
		break;
	}
	}
	*d0 = PPC_B((u32)((p - d0) * 4));
	return r;
}

// ---------------------------------------------------- operand2 -> PPC_R12
// hRm/hRs are valid only for the register form. Returns the carry state; when
// SC_INREG the carry bit (0/1) is left in PPC_R10.
Op2 emitOp2(JitTraceCtx& ctx, u32 op, bool immForm, u8 hRm, u8 hRs, bool wantCarry)
{
	u32*& p = ctx.emitPtr;
	Op2 r = { SC_UNCHANGED, false };

	if (!immForm && ((op >> 4) & 1))                 // register-specified shift
		return emitOp2ShiftReg(ctx, op, hRm, hRs, wantCarry);

	if (immForm) {
		const u32 rot = ((op >> 8) & 0xF) * 2;
		const u32 k   = ror32(op & 0xFF, rot);
		emitLoadImm32(p, PPC_R12, k);
		if (rot != 0) { r.carry = SC_KNOWN; r.known = (k >> 31) & 1; }
		return r;
	}

	const u8 n    = (op >> 7) & 0x1F;
	const u8 type = (op >> 5) & 3;   // 0 LSL, 1 LSR, 2 ASR, 3 ROR

	switch (type) {
	case 0:  // LSL #n
		if (n == 0) { *p++ = PPC_OR(PPC_R12, hRm, hRm); }       // carry unchanged
		else {
			*p++ = PPC_RLWINM(PPC_R10, hRm, n, 31, 31);          // C = bit(32-n)
			*p++ = PPC_RLWINM(PPC_R12, hRm, n, 0, 31 - n);
			r.carry = SC_INREG;
		}
		break;
	case 1:  // LSR #n   (n==0 == LSR #32)
		if (n == 0) { *p++ = PPC_RLWINM(PPC_R10, hRm, 1, 31, 31); // C = bit31
		              *p++ = PPC_LI(PPC_R12, 0); }
		else { *p++ = PPC_RLWINM(PPC_R10, hRm, (33 - n) & 31, 31, 31); // C = bit(n-1)
		       *p++ = PPC_RLWINM(PPC_R12, hRm, (32 - n) & 31, n, 31); }
		r.carry = SC_INREG;
		break;
	case 2:  // ASR #n   (n==0 == ASR #32)
		if (n == 0) { *p++ = PPC_RLWINM(PPC_R10, hRm, 1, 31, 31); // C = bit31
		              *p++ = PPC_SRAWI(PPC_R12, hRm, 31); }
		else { *p++ = PPC_RLWINM(PPC_R10, hRm, (33 - n) & 31, 31, 31);
		       *p++ = PPC_SRAWI(PPC_R12, hRm, n); }
		r.carry = SC_INREG;
		break;
	default: // ROR #n   (n==0 == RRX)
		if (n == 0) {
			*p++ = PPC_RLWINM(PPC_R11, hRm, 1, 31, 31);          // stash bit0 -> R11
			*p++ = PPC_SRWI(PPC_R12, hRm, 1);
			const u8 fC = ctx.readFlag(JITF_C, PPC_R10);
			*p++ = PPC_RLWIMI(PPC_R12, fC, 31, 0, 0);            // op2 bit31 = old C
			*p++ = PPC_OR(PPC_R10, PPC_R11, PPC_R11);            // C = old bit0
		} else {
			*p++ = PPC_RLWINM(PPC_R10, hRm, (33 - n) & 31, 31, 31);
			*p++ = PPC_RLWINM(PPC_R12, hRm, (32 - n) & 31, 0, 31);
		}
		r.carry = SC_INREG;
		break;
	}
	return r;
}

// --------------------------------------------------- data-processing core
// Shared by the immediate (bit25==1) and register-shifted-by-immediate
// (bit25==0, bit4==0) forms. operand2 is already in PPC_R12 (`o2`).
void emitAlu(JitTraceCtx& ctx, u8 aluOp, bool S, bool testOnly, bool isLogical,
             u8 hRn, u8 hRd, const Op2& o2, u8 opnd = PPC_R12)
{
	u32*& p = ctx.emitPtr;
	const u8 res = testOnly ? PPC_R11 : hRd;

	if (isLogical) {
		switch (aluOp) {
			case 0: case 8:  *p++ = PPC_AND (res, hRn, opnd); break;   // AND / TST
			case 1: case 9:  *p++ = PPC_XOR (res, hRn, opnd); break;   // EOR / TEQ
			case 12:         *p++ = PPC_OR  (res, hRn, opnd); break;   // ORR
			case 14:         *p++ = PPC_ANDC(res, hRn, opnd); break;   // BIC
			case 13:         *p++ = PPC_OR  (res, opnd, opnd); break; // MOV
			case 15:         *p++ = PPC_NOR (res, opnd, opnd); break; // MVN
		}
		if (S) {
			ctx.emitNZ(res);
			if      (o2.carry == SC_KNOWN) ctx.emitFlagConst(JITF_C, o2.known);
			else if (o2.carry == SC_INREG) ctx.emitFlagBit(JITF_C, PPC_R10, 0);
		}
	} else {
		if (aluOp == 5 || aluOp == 6 || aluOp == 7) {       // ADC/SBC/RSC: XER.CA = C
			const u8 fC = ctx.readFlag(JITF_C, PPC_R10);
			*p++ = PPC_ADDIC(PPC_R10, fC, -1);
		}
		switch (aluOp) {
			case 2: case 10: *p++ = PPC_SUBFCO(res, opnd, hRn); break; // SUB / CMP
			case 3:          *p++ = PPC_SUBFCO(res, hRn, opnd); break; // RSB
			case 4: case 11: *p++ = PPC_ADDCO (res, hRn, opnd); break; // ADD / CMN
			case 5:          *p++ = PPC_ADDEO (res, hRn, opnd); break; // ADC
			case 6:          *p++ = PPC_SUBFEO(res, opnd, hRn); break; // SBC
			case 7:          *p++ = PPC_SUBFEO(res, hRn, opnd); break; // RSC
		}
		if (S) {
			ctx.emitCVfromXER(res == PPC_R11 ? PPC_R10 : PPC_R11);
			ctx.emitNZ(res);
		}
	}
}

// Banked-register slots for the inline mode switches of emitMsrCpsrCtl() and
// emitExceptionReturn(), indexed by the 5-bit CPSR mode: bits 0..7 = byte
// offset of the mode's R13 slot (R14 follows it) from &cpu.R[0], bits 8..15 =
// offset of its SPSR slot (0: none, USR/SYS). 0 = not handled inline (FIQ also
// banks R8-R12; invalid modes).
#define JIT_BANK_OFS(r13, spsr) \
	((u32)(offsetof(armcpu_t, r13) - offsetof(armcpu_t, R)) | \
	 ((u32)(offsetof(armcpu_t, spsr) - offsetof(armcpu_t, R)) << 8))
static const u32 s_jitModeBank[32] = {
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	/* 0x10 USR */ (u32)(offsetof(armcpu_t, R13_usr) - offsetof(armcpu_t, R)),
	/* 0x11 FIQ */ 0,
	/* 0x12 IRQ */ JIT_BANK_OFS(R13_irq, SPSR_irq),
	/* 0x13 SVC */ JIT_BANK_OFS(R13_svc, SPSR_svc),
	0, 0, 0,
	/* 0x17 ABT */ JIT_BANK_OFS(R13_abt, SPSR_abt),
	0, 0, 0,
	/* 0x1B UND */ JIT_BANK_OFS(R13_und, SPSR_und),
	0, 0, 0,
	/* 0x1F SYS */ (u32)(offsetof(armcpu_t, R13_usr) - offsetof(armcpu_t, R)),
};
#undef JIT_BANK_OFS

// Exception return tail of a data-processing S-op with Rd == 15 (`SUBS pc,lr,#4`,
// `MOVS pc,lr`): the ALU result is in r12, nothing guest-visible written yet.
// OP_xxxS's PC-write path exactly -- CPSR = SPSR with armcpu_switchMode() to
// SPSR.mode first, changeCPSR() (reschedule request), PC &= ~3 (~1 if SPSR.T).
// The bank swap is emitMsrCpsrCtl()'s, from s_jitModeBank: pinned R13/R14 and
// cpu.SPSR out to the old mode's slots, the new mode's in (skipped when the
// mode does not change, armcpu_switchMode()'s identity). USR/SYS (no SPSR of
// their own, OP_xxxS then reads a stale cpu.SPSR), FIQ and invalid modes on
// either side run the instruction through the interpreter fallback, at run
// time and before anything is written. The exit is jitInterpFallback()'s rule
// for this handler, so emulated timing is unchanged from the fallback it
// replaces: back to the dispatcher if T is set (old T is 0: ARM code), if I
// went 1 -> 0, or if the reschedule is new and the low byte did not change;
// otherwise the guarded ARM dynamic exit. Block terminator.
static void emitExceptionReturn(JitTraceCtx& ctx, u32 op)
{
	u32*& p = ctx.emitPtr;
	const u32 cyc = ctx.cpu.cyclesForArm(op);
	u32* toSlow[2]; int nSlow = 0;

	*p++ = PPC_OR(0, PPC_R12, PPC_R12);                     // r0 = target
	*p++ = PPC_LWZ(PPC_R10, 1, 80);                          // &cpu.R[0]
	*p++ = PPC_LWZ(PPC_R9, PPC_R10, 68);                     // new CPSR = SPSR
	emitLoadImm32(p, PPC_R11, (u32)(uintptr_t)s_jitModeBank);
	*p++ = PPC_RLWINM(PPC_R8, PPC_REG_FLAGS, 2, 25, 29);     // old mode * 4
	*p++ = PPC_LWZX(PPC_R8, PPC_R11, PPC_R8);
	*p++ = PPC_RLWINM(PPC_R12, PPC_R8, 24, 24, 31) | 1;      // old SPSR slot
	toSlow[nSlow++] = p++;                                   // beq: USR/SYS/FIQ/invalid
	*p++ = PPC_XOR(PPC_R12, PPC_R9, PPC_REG_FLAGS);
	*p++ = PPC_ANDI_(PPC_R12, PPC_R12, 0x1F);
	u32* noSwap = p++;                                       // beq: same mode
	*p++ = PPC_RLWINM(PPC_R12, PPC_R9, 2, 25, 29);           // new mode * 4
	*p++ = PPC_LWZX(PPC_R11, PPC_R11, PPC_R12);
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	toSlow[nSlow++] = p++;                                   // beq: new FIQ / invalid
	*p++ = PPC_RLWINM(PPC_R12, PPC_R8, 0, 24, 31);
	*p++ = PPC_ADD(PPC_R12, PPC_R10, PPC_R12);
	*p++ = PPC_STW(ctx.hostRegFor(13), PPC_R12, 0);          // old R13/R14 out
	*p++ = PPC_STW(ctx.hostRegFor(14), PPC_R12, 4);
	*p++ = PPC_RLWINM(PPC_R8, PPC_R8, 24, 24, 31);           // old SPSR slot (non-zero)
	*p++ = PPC_LWZ(PPC_R12, PPC_R10, 68);
	*p++ = PPC_ADD(PPC_R8, PPC_R10, PPC_R8);
	*p++ = PPC_STW(PPC_R12, PPC_R8, 0);
	*p++ = PPC_RLWINM(PPC_R12, PPC_R11, 0, 24, 31);
	*p++ = PPC_ADD(PPC_R12, PPC_R10, PPC_R12);
	*p++ = PPC_LWZ(ctx.hostRegFor(13), PPC_R12, 0);          // new R13/R14 in
	*p++ = PPC_LWZ(ctx.hostRegFor(14), PPC_R12, 4);
	*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 24, 24, 31) | 1;     // new SPSR slot
	*p++ = PPC_BEQ(12);
	*p++ = PPC_LWZX(PPC_R12, PPC_R10, PPC_R11);
	*p++ = PPC_STW(PPC_R12, PPC_R10, 68);
	*noSwap = PPC_BEQ((u32)((p - noSwap) * 4));

	*p++ = PPC_OR(PPC_R8, PPC_REG_FLAGS, PPC_REG_FLAGS);     // old CPSR
	*p++ = PPC_OR(PPC_REG_FLAGS, PPC_R9, PPC_R9);            // CPSR = SPSR
	ctx.flagsDirty = true;
	// changeCPSR(): r11 = reschedule already pending, then request one.
	const u32 fp = (u32)(uintptr_t)NDS_RescheduleFlagPtr();
	const s32 lo = (s32)(s16)(fp & 0xFFFF);
	*p++ = PPC_LIS(PPC_R10, (fp - lo) >> 16);
	*p++ = PPC_LBZ(PPC_R11, PPC_R10, lo);
	*p++ = PPC_LI(PPC_R12, 1);
	*p++ = PPC_STB(PPC_R12, PPC_R10, lo);
	// PC &= 0xFFFFFFFC | (T << 1)
	*p++ = PPC_RLWINM(PPC_R12, PPC_REG_FLAGS, 28, 30, 30);   // T -> bit 1
	*p++ = PPC_AND(PPC_R12, 0, PPC_R12);
	*p++ = PPC_RLWINM(0, 0, 0, 0, 29);
	*p++ = PPC_OR(PPC_R12, 0, PPC_R12);                      // r12 = new PC

	*p++ = PPC_ANDC(PPC_R10, PPC_R8, PPC_REG_FLAGS);
	*p++ = PPC_ANDI_(PPC_R10, PPC_R10, 0x80);                // IRQs unmasked
	u32* toC0 = p++;                                         // bne toC
	*p++ = PPC_ANDI_(PPC_R10, PPC_REG_FLAGS, 0x20);          // T set
	u32* toC1 = p++;                                         // bne toC
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	u32* chain0 = p++;                                       // bne chain: already pending
	*p++ = PPC_XOR(PPC_R10, PPC_R8, PPC_REG_FLAGS);
	*p++ = PPC_ANDI_(PPC_R10, PPC_R10, 0xFF);
	u32* toC2 = p++;                                         // beq toC: low byte unchanged
	*chain0 = PPC_BNE((u32)((p - chain0) * 4));
	ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, cyc, /*targetThumb=*/false);

	*toC0 = PPC_BNE((u32)((p - toC0) * 4));
	*toC1 = PPC_BNE((u32)((p - toC1) * 4));
	*toC2 = PPC_BEQ((u32)((p - toC2) * 4));
	ctx.emitAddCycles(ctx.cyclesAccum + cyc);
	ctx.emitResultMetadata(ctx.instrCount + 1, 0);
	*p++ = PPC_OR(PPC_R4, PPC_R12, PPC_R12);
	{ s32 o = (s32)((u8*)ctx.cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }

	for (int i = 0; i < nSlow; i++)
		*toSlow[i] = PPC_BEQ((u32)((p - toSlow[i]) * 4));
	// The handler always leaves PC != pc + 4 in practice, so the fallback takes
	// its own exit; should it fall through, continue at pc + 4 (its cycles are
	// already in r3).
	ctx.emitInterpFallback(op);
	ctx.emitStaticExit(ctx.currentPC + 4, ctx.instrCount + 1, 0);
}

// Shared tail of emitDataProcToPc() after its exit is emitted. Unpredicated:
// the block ends here. Predicated (guard set): aim the cond skip past the exit
// and keep compiling; the caller's per-instruction add then charges the
// interpreter's cond-false cost (1), not the PC-write path's.
static void endDataProcToPc(JitTraceCtx& ctx, u32 op, u32* guard)
{
	if (guard) {
		ctx.patchCondSkip(guard);
		ctx.cyclesAccum += 1u - ctx.cpu.cyclesForArm(op);
		return;
	}
	ctx.instrCount++;
	ctx.currentPC += 4;
	ctx.endBlock = true;
	ctx.blockTerminatedEarly = true;
}

// ------------------------------------------------- data-processing -> PC (B7c)
// A non-S data-processing op with Rd == 15: OP_xxx's `next_instruction = result`
// path -- a plain ARM-mode jump to the ALU result, with NO word-align and NO
// mode switch (unlike LDR pc / BX). With S (the SPSR -> CPSR exception return)
// the same operand2 paths feed emitExceptionReturn() instead; a predicated
// S-form bails at the dispatch site. Covers `MOV pc,lr`,
// `ADD pc,pc,rN` jump tables and the like -- a real block-length win in
// function-return-heavy ARM code. Block terminator.
//
// The register-form `ADD/SUB pc,pc,Rm{,shift}` jump-table shape is also
// covered, alongside the immediate-operand2 form below: rn==15 is allowed
// through for ADD/SUB (the only aluOps a real jump table uses pc as the base
// for) by materializing currentPC+8 into a scratch host reg (PPC_R9 --
// unused elsewhere in this translation unit, and chosen deliberately to
// survive emitOp2's R8/R11/R12 scratch use) instead of trying to "read" a
// live PC guest register. Rm is still a runtime value (the table index), so
// this is still a dynamic exit, not a static one.
//
// Predicated non-S form (the ARM7 `ADDLS pc,pc,rX,lsl #2` jump table): the
// exit goes inside the cond skip and the block keeps compiling on the
// cond-false path, like a predicated LDRcc pc. No ISA split here (no
// interworking on either ISA level), so the one exit path covers ARM7 and
// ARM9. Every refusal happens before emitCondSkip().
void emitDataProcToPc(JitTraceCtx& ctx, u32 op, bool S, u8 cond = COND_AL)
{
	const bool immForm   = (op >> 25) & 1;
	const u8   aluOp     = (op >> 21) & 0xF;
	const u8   rn        = (op >> 16) & 0xF;
	const u8   rm        = op & 0xF;
	const u8   rs        = (op >> 8) & 0xF;
	const bool ignoresRn = (aluOp == 13 || aluOp == 15);
	const bool isLogical = (aluOp <= 1) || (aluOp >= 12);
	const bool regShift  = !immForm && ((op >> 4) & 1) && !((op >> 7) & 1);
	const bool pcBaseOk  = (aluOp == 2 || aluOp == 4);   // SUB / ADD: real jump-table shapes

	if (!immForm) {
		if (((op >> 4) & 1) && ((op >> 7) & 1)) { ctx.endBlock = true; return; }  // not a DP encoding
		if (rm == 15)                           { ctx.endBlock = true; return; }
		if (!ignoresRn && rn == 15 && !pcBaseOk) { ctx.endBlock = true; return; }
		if (regShift && rs == 15)               { ctx.endBlock = true; return; }
	}
	// S-form (exception return): no pc operand, no register-shifted operand2
	// (cyclesForArm() charges it 2, OP_xxxS's PC-write path 4).
	if (S && ((!ignoresRn && rn == 15) || regShift)) { ctx.endBlock = true; return; }

	const u32 rot = ((op >> 8) & 0xF) * 2;
	const u32 k   = ror32(op & 0xFF, rot);
	const bool predicated = (cond != COND_AL);
	if (predicated && S) { ctx.endBlock = true; return; }
	const bool staticTarget = !S && immForm && (aluOp == 13 || aluOp == 15 ||
	                                            (rn == 15 && (aluOp == 2 || aluOp == 4)));
	if (!staticTarget && immForm && rn == 15 && !ignoresRn) { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32 lockedMask = 0;

	u32* guard = predicated ? ctx.emitCondSkip(cond) : nullptr;

	// compile-time-constant target (MOV/MVN #imm, ADD/SUB pc,#imm) -> static
	// exit so the block can chain to the successor.
	if (staticTarget) {
		u32 val;
		if      (aluOp == 13) val = k;
		else if (aluOp == 15) val = ~k;
		else if (aluOp == 4)  val = ctx.currentPC + 8 + k;
		else                  val = ctx.currentPC + 8 - k;
		ctx.emitStaticExit(val, ctx.instrCount + 1, 3);         // OP_xxx(_,3)
		endDataProcToPc(ctx, op, guard);
		return;
	}

	u8 hRm = 0;
	if (!immForm)   hRm = ctx.readReg(rm, lockedMask);
	u8 hRs = 0;
	if (regShift)   hRs = ctx.readReg(rs, lockedMask);
	u8 hRn = 0;
	if (!ignoresRn) {
		if (rn == 15) {
			// register-form ADD/SUB pc,pc,Rm{,shift} jump table: pc isn't a
			// live host-backed guest register, materialize the constant base
			// directly. Must happen before emitOp2 touches its own scratch
			// (R8/R11/R12) -- PPC_R9 is untouched by every emitOp2* path.
			hRn = PPC_R9;
			emitLoadImm32(ctx.emitPtr, hRn, ctx.currentPC + 8);
		} else {
			hRn = ctx.readReg(rn, lockedMask);
		}
	}

	if (S) ctx.ensureFlagsLoaded();
	const Op2 o2 = emitOp2(ctx, op, immForm, hRm, hRs, /*wantCarry=*/false);
	emitAlu(ctx, aluOp, /*S=*/false, /*testOnly=*/false, isLogical, hRn, PPC_R12, o2);

	// result in PPC_R12 -> exception return (CPSR = SPSR), or a dynamic exit
	// (no mask, no T change: stays ARM)
	if (S) emitExceptionReturn(ctx, op);
	else ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, ctx.cpu.cyclesForArm(op), /*targetThumb=*/false);
	endDataProcToPc(ctx, op, guard);
}

// --------------------------------------------------------- data-processing
// cond .. 00 I opcode[24:21] S[20] Rn[19:16] Rd[15:12] <operand2>
//   opcode: 0 AND 1 EOR 2 SUB 3 RSB 4 ADD 5 ADC 6 SBC 7 RSC
//           8 TST 9 TEQ 10 CMP 11 CMN 12 ORR 13 MOV 14 BIC 15 MVN
void emitDataProc(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool immForm = (op >> 25) & 1;
	const u8   aluOp   = (op >> 21) & 0xF;
	const bool S       = (op >> 20) & 1;
	const u8   rn      = (op >> 16) & 0xF;
	const u8   rd      = (op >> 12) & 0xF;
	const u8   rm      = op & 0xF;                       // register form only
	const bool predicated = (cond != COND_AL);

	const bool testOnly  = (aluOp >= 8 && aluOp <= 11);
	const bool ignoresRn = (aluOp == 13 || aluOp == 15);
	const bool isLogical = (aluOp <= 1) || (aluOp == 8) || (aluOp == 9) || (aluOp >= 12);

	if (testOnly && !S)  { ctx.endBlock = true; return; }   // MRS/MSR reg/imm -> B6
	if (rd == 15) {
		// PC write. The plain non-S form is a straight ARM-mode jump to the
		// ALU result (B7c), predicated or not (a predicated one exits on the
		// taken path only); the S-form (MOVS/SUBS pc,...) also restores CPSR
		// from SPSR -- an exception return (emitExceptionReturn()), AL only.
		// TST/TEQ/CMP/CMN with Rd == 15 write no register: interpreter.
		if ((predicated && S) || (S && testOnly)) { ctx.endBlock = true; return; }
		emitDataProcToPc(ctx, op, S, cond);
		return;
	}

	const bool regShift = !immForm && ((op >> 4) & 1) && !((op >> 7) & 1);
	const u8   rs       = (op >> 8) & 0xF;

	if (!immForm) {
		// bit4 == 1 && bit7 == 1 is the multiply / SWP / (signed|half) load-store
		// / BX / CLZ / QADD encoding space -- routed before here, so a stray one
		// ends the trace. bit4 == 1 && bit7 == 0 is a shift-by-register (B6b).
		if (((op >> 4) & 1) && ((op >> 7) & 1)) { ctx.endBlock = true; return; }
		// shift-by-register reading pc: the interpreter sees pipeline + 12 for a
		// pc operand of a register-shifted instruction. Rare / UNPREDICTABLE -> bail.
		// The shift-by-immediate form reads pc as currentPC + 8 (the interpreter's
		// R[15] during execution), materialized into PPC_R9 below -- `MOV lr,pc`
		// before a BX call and `ADD r12,pc,r12` veneers (ARM7 hot paths).
		if (regShift && (rm == 15 || rs == 15 || (rn == 15 && !ignoresRn))) { ctx.endBlock = true; return; }
	}

	// The immediate form's ADR / MOV / MVN cases fold to a compile-time constant.
	const u32 rot = ((op >> 8) & 0xF) * 2;
	const u32 k   = ror32(op & 0xFF, rot);
	const bool constResult = immForm &&
		((aluOp == 13) || (aluOp == 15) ||
		 (rn == 15 && !S && (aluOp == 4 || aluOp == 2)));
	if (immForm && rn == 15 && !ignoresRn && !constResult) { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	// Pre-allocate every guest register the body touches BEFORE the predication
	// skip (a spill inside the skipped region would write guest memory only on
	// the taken path).
	// A pc operand (register form, shift by immediate) is the constant
	// currentPC + 8 in PPC_R9 -- untouched by emitOp2/emitAlu (see
	// emitDataProcToPc). Loaded before the skip: scratch only, both paths.
	const bool pcOperand = !immForm && (rm == 15 || (rn == 15 && !ignoresRn));
	if (pcOperand) emitLoadImm32(p, PPC_R9, ctx.currentPC + 8);
	u8 hRm = 0;
	if (!immForm) hRm = (rm == 15) ? (u8)PPC_R9 : ctx.readReg(rm, lockedMask);
	u8 hRs = 0;
	if (regShift) hRs = ctx.readReg(rs, lockedMask);
	u8 hRn = 0;
	if (!ignoresRn && rn != 15) hRn = ctx.readReg(rn, lockedMask);
	else if (!ignoresRn && !immForm) hRn = PPC_R9;
	u8 hRd = 0;
	if (!testOnly) hRd = ctx.writeReg(rd, !predicated, lockedMask);

	u32* skip = nullptr;
	if (predicated) {
		skip = ctx.emitCondSkip(cond);
	}

	if (constResult) {
		u32 val;
		if      (aluOp == 13) val = k;
		else if (aluOp == 15) val = ~k;
		else if (aluOp == 4)  val = ctx.currentPC + 8 + k;
		else                  val = ctx.currentPC + 8 - k;
		emitLoadImm32(p, hRd, val);
		if (S) {
			ctx.emitFlagConst(JITF_N, (val >> 31) & 1);
			ctx.emitFlagConst(JITF_Z, val == 0);
			if (rot != 0) ctx.emitFlagConst(JITF_C, (k >> 31) & 1);
		}
		if (skip) ctx.patchCondSkip(skip);
		return;
	}

	// A dead C (dead-flag elimination) needs no shifter carry-out either.
	u32* const o2Start = p;
	const Op2 o2 = emitOp2(ctx, op, immForm, hRm, hRs, S && isLogical && !ctx.flagDead(JITF_C));

	// Peepholes on a one-instruction operand2. `mr r12,Rm` (unshifted
	// register): let the ALU op read Rm in place. `li r12,k` for a non-S
	// ADD/SUB: a single addi of +-k.
	u8 opnd = PPC_R12;
	if (p == o2Start + 1) {
		const u32 w = *o2Start;
		const bool isMr = (w & 0xFC0007FFu) == ((31u << 26) | (444u << 1)) &&
		                  ((w >> 16) & 31) == PPC_R12 && ((w >> 21) & 31) == ((w >> 11) & 31);
		const bool isLi = (w >> 26) == 14 && ((w >> 16) & 31) == 0 && ((w >> 21) & 31) == PPC_R12;
		if (isMr) {
			opnd = (u8)((w >> 21) & 31);
			p = o2Start;
		} else if (isLi && !S && (aluOp == 2 || aluOp == 4) && hRn != 0) {
			const s32 k = (s32)(s16)(w & 0xFFFF);
			if (aluOp == 4 || k != -32768) {
				p = o2Start;
				*p++ = PPC_ADDI(hRd, hRn, aluOp == 4 ? k : -k);
				if (skip) ctx.patchCondSkip(skip);
				return;
			}
		}
	}
	emitAlu(ctx, aluOp, S, testOnly, isLogical, hRn, hRd, o2, opnd);

	if (skip) ctx.patchCondSkip(skip);
}

// The shared load/store tail: EA is already in PPC_R12 (the register every
// access helper and thunk takes it in; the callers compute it there, so no
// `mr r12,r11` per access), the writeback value (if any) in PPC_R10, and the
// store source pre-read into hVal. Stashes them on the host stack, flushes
// state, does the slow C-call access (+ optional word rotate / sign-extend),
// then writes the result and the Rn writeback straight to guest memory --
// writeback committed AFTER the access so a store's SMC guard bail is a clean
// interpreter re-run (no double-writeback).
void emitLoadStoreTail(JitTraceCtx& ctx, u8 hVal, u32 size, bool isLoad,
                       bool signExt, bool wordRotate, bool writeback, u8 rn, u8 rd,
                       u32& lockedMask, bool predicated = false)
{
	u32*& p = ctx.emitPtr;

	// P14: inline RAM load. EA is in the helper's r12; on a descriptor hit,
	// load straight into rd's host register with the register cache intact.
	// rd == rn + writeback is LDR-UNPREDICTABLE and the slow tail's "result
	// last wins" ordering is easier to keep there, so only the non-aliased
	// forms take the fast path. Predicated forms take it too: guest registers
	// are pinned for the whole trace (no register cache), so the caller's BEQ
	// skips the inline sequence wholesale on the cond-false path.
	(void)predicated;
	if (isLoad && ctx.cpu.pageDescBase && !(writeback && rd == rn)) {
		if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104);
		(void)ctx.emitInlineLoad(rd, PPC_R12, size, signExt, wordRotate, lockedMask);
		if (writeback) {
			const u8 hRnW = ctx.writeReg(rn, /*fullOverwrite=*/true, lockedMask);
			*p++ = PPC_LWZ(hRnW, 1, 104);
		}
		return;
	}

	// P16 (ARM9): inline main RAM / DTCM, slowRead C call for every other region
	// (no interpreter round-trip). emitArm9Load does its own pre-guard dirty
	// flush + post-op cache invalidation and commits the writeback itself.
	ctx.memPredict = rn == 13 ? JIT_MEMP_DTCM : JIT_MEMP_MAIN;   // stack base: DTCM, else main RAM
	if (isLoad && ctx.cpu.arm9DtcmBase && !(writeback && rd == rn)) {
		if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104);
		ctx.emitArm9Load(rd, size, signExt, wordRotate, writeback, rn);
		return;
	}

	// P16 (ARM9): inline main RAM / DTCM store (per-page SMC guard + differential
	// journal note), slowWrite C call for every other region. emitArm9Store does
	// its own dirty flush + cache invalidation and commits the writeback.
	if (!isLoad && ctx.cpu.arm9DtcmBase && !(writeback && rd == rn)) {
		if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104); // WB
		ctx.emitArm9Store(size, writeback, rn, hVal);   // value stays in its pinned reg
		return;
	}

	// ARM7: the SMC guard + slowWrite live in the shared ST thunk.
	if (!isLoad && ctx.arm7Thunks()) {
		if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104); // WB
		ctx.emitArm7ThunkStore(hVal, size);
		if (writeback) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);
		return;
	}

	*p++ = PPC_STW(PPC_R12, 1, 96);                 // EA
	if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104); // WB
	if (!isLoad)   *p++ = PPC_STW(hVal,   1, 100);  // store value

	ctx.emitMemPrologue();
	*p++ = PPC_LWZ(PPC_R12, 1, 96);

	if (isLoad) {
		ctx.emitSlowLoad(PPC_R10, PPC_R12, size, signExt);
		if (wordRotate) {                              // ROR(R10, 8*(EA&3))
			*p++ = PPC_LWZ(PPC_R12, 1, 96);
			*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 30, 31); // EA & 3
			*p++ = PPC_LI(PPC_R11, 4);
			*p++ = PPC_SUBF(PPC_R12, PPC_R12, PPC_R11);     // 4 - (EA&3)
			*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 3, 27, 28); // ((4-x)&3)<<3 in {0,24,16,8}
			*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R12, 0, 31);
		}
		ctx.emitMemEpilogue();
		if (writeback) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);   // base writeback (pinned)
		*p++ = PPC_OR(ctx.hostRegFor(rd), PPC_R10, PPC_R10);         // result last: wins if rd == rn
	} else {
		ctx.emitSmcCheckAndBail(PPC_R12);
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		*p++ = PPC_LWZ(PPC_R10, 1, 100);
		ctx.emitSlowStore(PPC_R12, PPC_R10, size);
		ctx.emitMemEpilogue();
		if (writeback) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);
	}
}

// --------------------------------------------------- LDR -> PC interwork (B7c)
// A word LDR with Rd == 15. `valReg` holds the already-rotated loaded word. The
// ARM9 (LDTBit == 1) path of OP_LDR: CPSR.T = bit0(word) ; R15 = word & ~1. Same
// shape as the LDM{...,pc} exit -- bit0 selects the resume ISA, T is set in the
// packed flags on the THUMB path so the C++ resume uses 16-bit pipeline math.
// Block terminator; caller has run the memory epilogue, invalidated the reg
// cache and committed any base writeback. `fallthrough` (a predicated LDRcc
// pc inside its cond skip): emit the exits only and leave the block open for
// the cond-false path, on every ISA level.
void emitLdrPcExit(JitTraceCtx& ctx, u8 valReg, u32 op, bool fallthrough = false)
{
	u32*& p = ctx.emitPtr;
	const u32 term = ctx.cpu.cyclesForArm(op);

	// ARMv4 (ARM7, LDTBit == 0): LDR/LDM to pc is `MOV pc,(value)` -- R15 = value
	// & 0xFFFFFFFC, no interworking, T unchanged (OP_LDR's else branch).
	if (ctx.cpu.isaLevel < 5) {
		*p++ = PPC_OR(PPC_R12, valReg, valReg);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 29);  // word & ~3
		ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/false);
	} else {
		*p++ = PPC_OR(PPC_R12, valReg, valReg);              // capture before any flush
		*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 31, 31);      // R11 = bit0 (mode select)
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		u32* toArm = p++;                                     // BEQ -> stay ARM

		// bit0 == 1: ARM -> THUMB. Set CPSR.T so the resume path fetches 16-bit.
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 30);       // word & ~1
		ctx.ensureFlagsLoaded();
		*p++ = PPC_LI(PPC_R10, 0x20);                         // CPSR.T (bit 5)
		*p++ = PPC_OR(PPC_REG_FLAGS, PPC_REG_FLAGS, PPC_R10);
		ctx.flagsDirty = true;
		ctx.flushDirtyFlags();
		ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/true);

		*toArm = PPC_BEQ((u32)((p - toArm) * 4));
		// bit0 == 0: stay ARM. OP_LDR still masks R15 &= 0xFFFFFFFE.
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 30);       // word & ~1
		ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/false);
	}

	if (!fallthrough) {
		ctx.instrCount++;
		ctx.currentPC += 4;
		ctx.endBlock = true;
		ctx.blockTerminatedEarly = true;
	}
}

// LDR into PC, general (non-literal) form: the load half of emitLoadStoreTail
// (word access, always rotate) but the loaded word interworks instead of being
// written to a GPR slot. EA in PPC_R12, writeback value (if any) in PPC_R10.
void emitLoadPcTail(JitTraceCtx& ctx, bool writeback, u8 rn, u32 op, bool fallthrough = false)
{
	u32*& p = ctx.emitPtr;
	// ARM9: the region-guarded inline load (slowRead off the RAM regions), into
	// guest R15's pinned r29 -- about to be rewritten by the exit anyway. The
	// BIOS IRQ vector `LDR pc,[r0,#-4]` (DTCM) used to be a slowRead every IRQ.
	if (ctx.cpu.arm9DtcmBase) {
		if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104);
		ctx.memPredict = rn == 13 ? JIT_MEMP_DTCM : JIT_MEMP_MAIN;
		ctx.emitArm9Load(15, 4, /*signExt=*/false, /*wordRotate=*/true, writeback, rn);
		emitLdrPcExit(ctx, ctx.hostRegFor(15), op, fallthrough);
		return;
	}
	// DS ARM7: the P14 page-window inline load, slowRead through the LD thunk
	// off the window. ST's 8 kHz mic IRQ ran two of these per sample through
	// slowRead: the BIOS vector `LDR pc,[r0,#-4]` (0x03FFFFFC, ERAM mirror)
	// and the OS handler's return `LDR pc,[sp],#4` (IRQ stack, ERAM).
	if (ctx.arm7Thunks() && ctx.cpu.pageDescBase) {
		u32 lockedMask = 0;
		if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104);
		ctx.emitInlineLoad(15, PPC_R12, 4, /*signExt=*/false, /*wordRotate=*/true, lockedMask);
		if (writeback) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);   // base writeback (pinned)
		emitLdrPcExit(ctx, ctx.hostRegFor(15), op, fallthrough);
		return;
	}
	*p++ = PPC_STW(PPC_R12, 1, 96);                 // EA
	if (writeback) *p++ = PPC_STW(PPC_R10, 1, 104); // WB

	ctx.emitMemPrologue();
	*p++ = PPC_LWZ(PPC_R12, 1, 96);
	ctx.emitSlowLoad(PPC_R10, PPC_R12, 4, false);
	*p++ = PPC_LWZ(PPC_R12, 1, 96);                 // ROR(loaded, 8*(EA&3))
	*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 30, 31);
	*p++ = PPC_LI(PPC_R11, 4);
	*p++ = PPC_SUBF(PPC_R12, PPC_R12, PPC_R11);
	*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 3, 27, 28);
	*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R12, 0, 31);
	ctx.emitMemEpilogue();
	if (writeback) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);   // base writeback (pinned)

	emitLdrPcExit(ctx, PPC_R10, op, fallthrough);
}

// -------------------------------------------------- LDR / STR (word / byte)
// cond 01 I P U B W L Rn Rd <offset>
//   I : 0 imm12 offset, 1 register offset shifted by an immediate (bit4 == 0)
//   P : 1 pre-index, 0 post-index (post always writes back; P0+W1 = LDRT/STRT)
//   U : add / subtract    B : byte / word    W : writeback    L : load / store
// Word loads rotate for an unaligned EA (ROR by 8*(EA&3)) -- matches OP_LDR's
// `ROR(READ32(adr), 8*(adr&3))`. Stores and byte accesses do not.
//
// Predicated (cond != AL): the general Rn/Rd form (no pc operand, no literal
// pool) compiles as an unconditional state flush + a guarded access. The flush
// before the guard makes guest memory coherent on BOTH the taken and the
// cond-false path, so the slow tail's reg-cache invalidation is sound either
// way; the block then continues (no exit -- the Bcc-not-taken-style win). A
// predicated LDR pc exits on the taken path only and the block continues on
// the cond-false one; the predicated pc-relative literal (Rn == 15) LDR pc
// still goes to the interpreter.
void emitSingleDataTransfer(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool predicated = (cond != COND_AL);
	const bool I = (op >> 25) & 1;
	const bool P = (op >> 24) & 1;
	const bool U = (op >> 23) & 1;
	const bool B = (op >> 22) & 1;
	const bool W = (op >> 21) & 1;
	const bool L = (op >> 20) & 1;
	const u8   rn = (op >> 16) & 0xF;
	const u8   rd = (op >> 12) & 0xF;
	const u32  size = B ? 1u : 4u;
	const bool writeback = (!P) || W;

	if (!P && W)              { ctx.endBlock = true; return; }   // LDRT / STRT
	if (rd == 15 && (!L || B)){ ctx.endBlock = true; return; }   // STR pc / LDRB pc -> interp
	if (I && ((op >> 4) & 1)) { ctx.endBlock = true; return; }   // undefined
	if (predicated && rd == 15 && rn == 15) { ctx.endBlock = true; return; } // literal LDRcc pc -> interp
	// LDR pc (word): a block terminator with ARMv5 LDTBit interworking (B7c),
	// handled after EA computation via emitLdrPcExit / emitLoadPcTail.

	u32*& p = ctx.emitPtr;
	const s32 immOff = U ? (s32)(op & 0xFFF) : -(s32)(op & 0xFFF);

	// ---- pc-relative literal: [pc, #imm], I=0 P=1 W=0 -> EA is constant ----
	if (rn == 15) {
		if (I || W || !P) { ctx.endBlock = true; return; }
		const u32 ea = ctx.currentPC + 8 + (u32)immOff;
		ctx.ensureArena();

		// P13 Tier-1: a pc-relative literal LOAD whose (compile-time-constant) EA
		// lands in main RAM. Fold the host address into an immediate and emit one
		// lwbrx / lhbrx / lbzx straight into Rd's cached host register -- no
		// memory prologue, no slowRead C call, no reg-cache flush, no runtime
		// region guard (the region is known now). Both CPUs: the ARM9 profile also
		// sets mainMemBase; its CP15-relocatable TCM windows are checked below.
		// Compile-time EA: main RAM, or (ARM9) ITCM -- the ITCM IRQ stub's literal
		// pool. Not when the ARM9 DTCM window overlays the address (it has
		// priority in _MMU_read*<ARM9>; its base is baked, any move flushes).
		const u32 dtcmR = ctx.cpu.arm9DtcmRegionPtr ? *(const volatile u32*)(uintptr_t)ctx.cpu.arm9DtcmRegionPtr : 1;
		const bool inDtcm = ((dtcmR & 0x3FFFu) == 0) && ((ea & ~0x3FFFu) == dtcmR);
		const bool litMain = ctx.cpu.mainMemBase != 0 && (ea & 0x0F000000u) == 0x02000000u;
		const bool litItcm = ctx.cpu.arm9ItcmBase != 0 && ea < 0x02000000u;
		// Task ph-arm7: ARM7 private WRAM (0x038xxxxx-0x03Fxxxxx, 64 KB mirrored,
		// static ARM7 page table) -- the ARM7 sound/IRQ code's literal pools.
		// Aligned EAs only: _MMU_ARM7_read* reads this region at adr & 0xFFFF
		// without clearing the low bits, so an unaligned one keeps the C call.
#if !defined(JIT_NO_ARM7_WRAM_LIT)
		const bool litEram = ctx.cpu.arm7EramBase != 0 && (ea >> 23) == 0x07u && (ea & (size - 1)) == 0;
		// ARM7 shared WRAM (0x030xxxxx-0x037xxxxx) through the P14 page table --
		// fixed MMU.SWIRAM / mask 0x7FFF on the ARM7 in this build. SM64's ARM7
		// runs from 0x037F8000, so its literal pools (incl. the hot LDRNE in
		// its IRQ path) live here. Aligned EAs only, as above.
		const JitPageDesc* litPd = nullptr;
		if (ctx.cpu.pageDescBase && (ea >> 23) == 0x06u && (ea & (size - 1)) == 0 &&
		    (ea >> 20) >= ctx.cpu.pageDescLo && (ea >> 20) <= ctx.cpu.pageDescHi) {
			litPd = (const JitPageDesc*)(uintptr_t)ctx.cpu.pageDescBase + ((ea >> 20) - ctx.cpu.pageDescLo);
			if (litPd->hostBase == 0) litPd = nullptr;
		}
		const bool litSwram = litPd != nullptr;
#else
		const bool litEram = false;
		const bool litSwram = false;
		const JitPageDesc* litPd = nullptr;
#endif
		const bool litFold = L && rd != 15 && !inDtcm && (litMain || litItcm || litEram || litSwram);
		// Task ph-arm7: a predicated literal load (the ARM7 IRQ code's
		// LDREQ/LDRNE rX,[pc,#imm], SM64's ARM9 game code) folds too when the
		// profile gives its exact interpreter cost: 1 when the condition fails
		// (counted statically), the OP_LDR/OP_LDRB return when it passes (the
		// rest added to r3 inside the guarded body). Without it, the interpreter fallback as before.
#if !defined(JIT_NO_ARM7_PRED_LIT)
		const bool predFold = predicated && litFold && ctx.cpu.litLoadCycles != nullptr;
#else
		const bool predFold = false;
#endif
		if (predicated && !predFold) { ctx.endBlock = true; return; }
		if (litFold) {
			const u32 m = (size == 4) ? 0x3FFFFCu : (size == 2) ? 0x3FFFFEu : 0x3FFFFFu;
			u32 lockedMask = 0;
			const u8 hRd = ctx.writeReg(rd, /*fullOverwrite=*/!predicated, lockedMask);
			u32* guard = predicated ? ctx.emitCondSkip(cond) : nullptr;
			emitLoadImm32(p, PPC_R12, litMain  ? ctx.cpu.mainMemBase + (ea & m)
			                        : litEram  ? ctx.cpu.arm7EramBase + (ea & 0xFFFFu)
			                        : litSwram ? litPd->hostBase + (ea & litPd->mask)
			                                   : ctx.cpu.arm9ItcmBase + (ea & m & 0x7FFFu));
			if (size == 4) {
				*p++ = PPC_LWBRX(hRd, 0, PPC_R12);
				if (ea & 3)                                     // OP_LDR's ROR(word, 8*(adr&3))
					*p++ = PPC_RLWINM(hRd, hRd, (32u - 8u * (ea & 3)) & 31, 0, 31);
			} else if (size == 2) {
				*p++ = PPC_LHBRX(hRd, 0, PPC_R12);
			} else {
				*p++ = PPC_LBZX(hRd, 0, PPC_R12);
			}
			if (guard) {
				const u32 taken = ctx.cpu.litLoadCycles(ea, size);
				if (taken != 1) *p++ = PPC_ADDI(PPC_R3, PPC_R3, (s32)taken - 1);
				ctx.patchCondSkip(guard);
				// jitCompileTrace() adds cyclesForArm(op) after this returns;
				// leave a net 1 (the cond-false cost) in the static sum.
				ctx.cyclesAccum += 1u - (u32)ctx.cpu.cyclesForArm(op);
			}
			return;
		}

		if (!L && ctx.arm7Thunks()) {                       // ARM7: shared ST thunk
			emitLoadImm32(p, PPC_R12, ea);
			ctx.emitArm7ThunkStore(ctx.hostRegFor(rd), size);
			return;
		}
		ctx.emitMemPrologue();
		if (L) {
			emitLoadImm32(p, PPC_R12, ea);
			ctx.emitSlowLoad(PPC_R10, PPC_R12, size, false);
			if (size == 4 && (ea & 3)) {
				const u32 rl = (32u - 8u * (ea & 3)) & 31;
				*p++ = PPC_RLWINM(PPC_R10, PPC_R10, rl, 0, 31);
			}
			ctx.emitMemEpilogue();
			if (rd == 15) { emitLdrPcExit(ctx, PPC_R10, op); return; }   // LDR pc,[pc,#imm]
			*p++ = PPC_OR(ctx.hostRegFor(rd), PPC_R10, PPC_R10);
		} else {
			emitLoadImm32(p, PPC_R12, ea);
			*p++ = PPC_STW(PPC_R12, 1, 96);
			ctx.emitSmcCheckAndBail(PPC_R12);
			*p++ = PPC_LWZ(PPC_R12, 1, 96);
			ctx.emitSlowStore(PPC_R12, ctx.hostRegFor(rd), size);
			ctx.emitMemEpilogue();
		}
		return;
	}

	ctx.ensureArena();
	u32 lockedMask = 0;
	const u8 rm = op & 0xF;
	if (I && rm == 15) { ctx.endBlock = true; return; }

	const u8 hRn = ctx.readReg(rn, lockedMask);
	u8 hRm = 0;
	if (I) hRm = ctx.readReg(rm, lockedMask);
	u8 hVal = 0;
	if (!L) hVal = ctx.readReg(rd, lockedMask);

	// Predicated: eval the condition, BEQ over the access, keep compiling. Under
	// GPR residency every guest register (and the packed flags) is pinned in a
	// host register the whole trace, so the cond-false fall-through and the
	// taken path share the same coherent state with nothing to flush or reload;
	// the guarded access only ever mutates a pinned register, and the BEQ skips
	// it wholesale on the false path.
	u32* guard = nullptr;
	if (predicated) {
		guard = ctx.emitCondSkip(cond);
	}

	// offset -> PPC_R12 (register form); the immediate form folds into ADDI
	if (I) (void)emitOp2(ctx, op, /*immForm=*/false, hRm, /*hRs=*/0, /*wantCarry=*/false);

	// EA (access address) -> R12 ; WB (writeback into Rn) -> R10.
	// register offset in R12: EA = U ? Rn + R12 : Rn - R12  (SUBF rD,rA,rB = rB-rA)
	if (P) {                                   // pre-index
		if      (!I) *p++ = PPC_ADDI(PPC_R12, hRn, immOff);
		else if (U)  *p++ = PPC_ADD (PPC_R12, hRn, PPC_R12);
		else         *p++ = PPC_SUBF(PPC_R12, PPC_R12, hRn);
		if (writeback) *p++ = PPC_OR(PPC_R10, PPC_R12, PPC_R12);
	} else {                                   // post-index (always writes back)
		if      (!I) *p++ = PPC_ADDI(PPC_R10, hRn, immOff);
		else if (U)  *p++ = PPC_ADD (PPC_R10, hRn, PPC_R12);
		else         *p++ = PPC_SUBF(PPC_R10, PPC_R12, hRn);
		*p++ = PPC_OR(PPC_R12, hRn, hRn);      // after the WB: the offset was in r12
	}

	if (rd == 15) {
		emitLoadPcTail(ctx, writeback, rn, op, predicated);
		if (guard) ctx.patchCondSkip(guard);
		return;
	}   // LDR pc (B7c)

	emitLoadStoreTail(ctx, hVal, size, L, /*signExt=*/false,
	                  /*wordRotate=*/(L && size == 4), writeback, rn, rd, lockedMask,
	                  predicated);

	if (guard) ctx.patchCondSkip(guard);
}

// ------------------------------------------------ extra load/store (B3b)
// cond 000 P U I W L Rn Rd hi 1 SH 1 lo   (bits 27..25 == 000, bit7 == 1, bit4 == 1)
//   SH: 01 unsigned halfword, 10 signed byte, 11 signed halfword (00 = SWP)
//   I : 1 immediate offset (imm8 = hi<<4 | lo), 0 register offset (Rm = lo, no shift)
// L=0 SH=10/11 is LDRD/STRD (ARMv5E) -> deferred to B7. No unaligned rotate.
// Predicated (cond != AL): same shape as emitSingleDataTransfer -- unconditional
// pre-guard flush, then a guarded cache-invalidating access, block continues.
void emitExtraDataTransfer(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool predicated = (cond != COND_AL);
	const bool P = (op >> 24) & 1;
	const bool U = (op >> 23) & 1;
	const bool I = (op >> 22) & 1;
	const bool W = (op >> 21) & 1;
	const bool L = (op >> 20) & 1;
	const u8   sh = (op >> 5) & 3;
	const u8   rn = (op >> 16) & 0xF;
	const u8   rd = (op >> 12) & 0xF;
	const bool writeback = (!P) || W;

	const u8 rm = op & 0xF;
	if (!P && W)                     { ctx.endBlock = true; return; }  // translated access
	if (rd == 15 || rn == 15)        { ctx.endBlock = true; return; }
	if (!L && (sh == 2 || sh == 3))  { ctx.endBlock = true; return; }  // LDRD/STRD -> B7
	if (!I && rm == 15)              { ctx.endBlock = true; return; }

	const bool signExt = L && (sh == 2 || sh == 3);
	const u32  size     = (sh == 2) ? 1u : 2u;                  // signed byte : halfword
	const s32  immOff   = (s32)(((op >> 4) & 0xF0) | (op & 0xF));
	const s32  soff     = U ? immOff : -immOff;

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRn = ctx.readReg(rn, lockedMask);
	u8 hRm = 0;
	if (!I) hRm = ctx.readReg(rm, lockedMask);
	u8 hVal = 0;
	if (!L) hVal = ctx.readReg(rd, lockedMask);

	if (predicated && rd == 15) ctx.ensureFlagsLoaded();
	u32* guard = nullptr;
	if (predicated) {
		guard = ctx.emitCondSkip(cond);
	}

	// EA -> R12, WB -> R10 (register offset is unshifted: EA = U ? Rn+Rm : Rn-Rm)
	if (P) {
		if      (I) *p++ = PPC_ADDI(PPC_R12, hRn, soff);
		else if (U) *p++ = PPC_ADD (PPC_R12, hRn, hRm);
		else        *p++ = PPC_SUBF(PPC_R12, hRm, hRn);
		if (writeback) *p++ = PPC_OR(PPC_R10, PPC_R12, PPC_R12);
	} else {
		*p++ = PPC_OR(PPC_R12, hRn, hRn);
		if      (I) *p++ = PPC_ADDI(PPC_R10, hRn, soff);
		else if (U) *p++ = PPC_ADD (PPC_R10, hRn, hRm);
		else        *p++ = PPC_SUBF(PPC_R10, hRm, hRn);
	}

	emitLoadStoreTail(ctx, hVal, size, L, signExt, /*wordRotate=*/false, writeback, rn, rd,
	                  lockedMask, predicated);

	if (guard) ctx.patchCondSkip(guard);
}

// LDM{...,pc} exit: the raw popped pc is stashed at 100(r1), the base
// writeback already committed. Interworks per the core's LDTBit and ends the
// block -- or, with `fallthrough` (LDMcc{..,pc} inside its cond skip), only
// emits the exits so the cond-false path keeps compiling. Shared by the
// inline and the slow LDM paths.
static void emitLdmPcExit(JitTraceCtx& ctx, u32 op, bool fallthrough = false)
{
	u32*& p = ctx.emitPtr;
	const u32 term = ctx.cpu.cyclesForArm(op);

	// ARMv4 (ARM7, LDTBit == 0): `LDM {..,pc}` is MOV pc,(loaded) -- R15 = word &
	// 0xFFFFFFFC, no interworking, T unchanged (OP_LDMIA's else branch).
	if (ctx.cpu.isaLevel < 5) {
		*p++ = PPC_LWZ(PPC_R12, 1, 100);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 29);  // & ~3
		ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/false);
	} else {
		*p++ = PPC_LWZ(PPC_R12, 1, 100);                    // raw popped pc
		*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 31, 31);     // R11 = bit0 (mode select)
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		u32* toArm = p++;                                    // BEQ -> stay ARM (bit0 == 0)

		// bit0 == 1: switch to THUMB -- set CPSR.T so the C++ resume path uses
		// 16-bit fetch/pipeline math (the ARM7 POP{pc} bug: dropping this mode
		// switch misdecodes the target and free-runs).
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 30);      // & ~1
		ctx.ensureFlagsLoaded();
		*p++ = PPC_LI(PPC_R10, 0x20);                        // CPSR.T (bit 5)
		*p++ = PPC_OR(PPC_REG_FLAGS, PPC_REG_FLAGS, PPC_R10);
		ctx.flagsDirty = true;
		ctx.flushDirtyFlags();
		ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/true);

		*toArm = PPC_BEQ((u32)((p - toArm) * 4));
		// bit0 == 0: stay ARM (CPSR.T already 0)
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 29);      // & ~3
		ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/false);
	}

	if (!fallthrough) {
		ctx.instrCount++;
		ctx.currentPC += 4;
		ctx.endBlock = true;
		ctx.blockTerminatedEarly = true;
	}
}

// LDM/STM with the S bit and no pc: the user-bank transfer of an OS context
// save/restore (HeartGold's ARM9 IRQ glue `stmdb r0!,{r2-r14}^`, `ldmdb
// r1,{r0-r14}^`, the SVC `ldmia r0,{r0-r14}^` -- ~3/4 of its ARM9 interpreter
// fallbacks; the ARM7 OS's `stmib r0!,{r2-r14}^` / `ldmia r0,{r0-r14}^` /
// `ldmib r1!,{r0-r14}^` into ARM7 WRAM -- the costliest ARM7 fallbacks in
// SM64DS, HeartGold and Kirby). OP_{LDM,STM}xx2[_W] exactly, for a privileged non-FIQ mode:
// they swap to SYS around the transfer, so r13/r14 move to/from R13_usr /
// R14_usr, r0-r12 are the shared registers, the base is read from the current
// mode and a writeback (STM, rn < 13) lands in the shared register. The two
// armcpu_switchMode() calls leave the current mode's R13/R14/SPSR slots
// refreshed (written here too) and request a reschedule; the exit is
// jitInterpFallback()'s rule for this handler, so emulated timing is unchanged
// from the fallback it replaces: back to the dispatcher if the reschedule is
// new, else continue in-block. USR/SYS (where the handlers do no transfer or
// a plain one), FIQ (banked r8-r12), invalid modes, a run outside one
// main-RAM page or a store onto a page with compiled code take the
// interpreter fallback at run time, before anything is written. The ARM7
// transfers inline only within one 64 KB mirror of its private WRAM
// (0x03800000+, emitArm7UserBlockXfer) and charges the handler's exact count
// for it, alu + n. LDM^ writeback with the base in the list is no writeback
// (the handlers skip it). Writeback with r13/r14 as the base (the handler
// writes the USR copy), other LDM^ writeback and predicated forms stay on the
// compile-time fallback.
static bool emitBlockTransferUser(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool P = (op >> 24) & 1;
	const bool U = (op >> 23) & 1;
	bool       W = (op >> 21) & 1;
	const bool L = (op >> 20) & 1;
	const u8   rn   = (op >> 16) & 0xF;
	const u32  list = op & 0xFFFF;
	const u32  n    = (u32)__builtin_popcount(list);

	const bool arm9 = ctx.cpu.arm9DtcmBase != 0;
	if (cond != COND_AL || !(arm9 || ctx.cpu.arm7EramBase) || n == 0 || rn == 15 || (list & 0x8000u)) return false;
	if (W && L && (list & (1u << rn))) W = false;              // OP_LDMxx2_W: base in list, no writeback
	if (W && (L || rn >= 13 || (list & (1u << rn)))) return false;

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;
	const u32 cyc = ctx.cpu.cyclesForArm(op);
	u32* toSlow[12]; int nSlow = 0;

	ctx.ensureFlagsLoaded();
	const u8 hRn = ctx.readReg(rn, lockedMask);
	const s32 lowOff = U ? (P ? 4 : 0)
	                     : (P ? -(s32)(4 * n) : -(s32)(4 * (n - 1)));
	if (lowOff) *p++ = PPC_ADDI(PPC_R12, hRn, lowOff);
	else        *p++ = PPC_OR  (PPC_R12, hRn, hRn);
	if (W) {
		*p++ = PPC_ADDI(PPC_R10, hRn, U ? (s32)(4 * n) : -(s32)(4 * n));
		*p++ = PPC_STW(PPC_R10, 1, 104);
	}
	emitLoadImm32(p, PPC_R11, (u32)(uintptr_t)s_jitModeBank);
	*p++ = PPC_RLWINM(PPC_R8, PPC_REG_FLAGS, 2, 25, 29);     // mode * 4
	*p++ = PPC_LWZX(PPC_R8, PPC_R11, PPC_R8);
	*p++ = PPC_RLWINM(PPC_R11, PPC_R8, 24, 24, 31) | 1;      // SPSR slot
	toSlow[nSlow++] = p; *p++ = PPC_BEQ(0);                  // USR/SYS/FIQ/invalid
	*p++ = PPC_LWZ(PPC_R10, 1, 80);                          // &cpu.R[0]
	*p++ = PPC_RLWINM(PPC_R8, PPC_R8, 0, 24, 31);
	*p++ = PPC_ADD(PPC_R8, PPC_R10, PPC_R8);
	*p++ = PPC_STW(ctx.hostRegFor(13), PPC_R8, 0);           // current R13/R14/SPSR slots
	*p++ = PPC_STW(ctx.hostRegFor(14), PPC_R8, 4);
	*p++ = PPC_LWZ(PPC_R8, PPC_R10, 68);
	*p++ = PPC_ADD(PPC_R11, PPC_R10, PPC_R11);
	*p++ = PPC_STW(PPC_R8, PPC_R11, 0);

	u8 regs[15]; u32 nn = 0;
	for (int i = 0; i < 15; i++) if (list & (1u << i)) regs[nn++] = (u8)i;
	const s32 usrOfs = (s32)(offsetof(armcpu_t, R13_usr) - offsetof(armcpu_t, R));
	if (arm9) nSlow += ctx.emitArm9UserBlockXfer(regs, nn, L, usrOfs, toSlow + nSlow);
	else      nSlow += ctx.emitArm7UserBlockXfer(regs, nn, L, usrOfs, toSlow + nSlow);
	if (W) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);
	// ARM7 WRAM is 1 cycle per word: the handler returns alu (LDM 2, STM 1) +
	// n, cyclesForArm() assumes main RAM -- r3 carries the difference on both
	// exits. (ARM9 main RAM: cyclesForArm() is already the handler's 4n.)
	if (!arm9) {
		const s32 d = (s32)((L ? 2u : 1u) + n) - (s32)cyc;
		if (d) *p++ = PPC_ADDI(PPC_R3, PPC_R3, d);
	}

	// changeCPSR() (armcpu_switchMode()): r11 = reschedule already pending.
	const u32 fp = (u32)(uintptr_t)NDS_RescheduleFlagPtr();
	const s32 lo = (s32)(s16)(fp & 0xFFFF);
	*p++ = PPC_LIS(PPC_R10, (fp - lo) >> 16);
	*p++ = PPC_LBZ(PPC_R11, PPC_R10, lo);
	*p++ = PPC_LI(PPC_R8, 1);
	*p++ = PPC_STB(PPC_R8, PPC_R10, lo);
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	u32* done = p++;                                         // bne done: already pending
	const u32 next = ctx.currentPC + 4;
	ctx.emitAddCycles(ctx.cyclesAccum + cyc);
	ctx.emitResultMetadata(ctx.instrCount + 1, 0);
	*p++ = PPC_LIS(PPC_R4, next >> 16);
	*p++ = PPC_ORI(PPC_R4, PPC_R4, next & 0xFFFF);
	{ s32 o = (s32)((u8*)ctx.cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }

	for (int k = 0; k < nSlow; k++) *toSlow[k] |= (u32)((p - toSlow[k]) * 4) & 0xFFFC;
	ctx.emitInterpFallback(op);
	// The thunk added the handler's cycles to r3; the scanner also counts
	// this instruction's cyclesForArm() in cyclesAccum -- drop one of them.
	if (cyc) *p++ = PPC_ADDI(PPC_R3, PPC_R3, -(s32)cyc);
	*done = PPC_BNE((u32)((p - done) * 4));
	return true;
}

// ------------------------------------------------ block data transfer (B4)
// cond 100 P U S W L Rn register_list[16]
//   P : 1 pre / 0 post   U : 1 increment / 0 decrement   W : writeback
//   S : user bank (emitBlockTransferUser) / CPSR restore   L : load / store
// The touched addresses are one contiguous ascending block of `n` words no
// matter the direction; the lowest-numbered register always maps to the lowest
// address (register i -> lowAddr + 4*slot). We always walk the list ascending;
// the interpreter walks DA/DB descending (highest address first), so the access
// *order* can differ -- immaterial for RAM (same addresses, same values, same
// final state) and I/O-bank accesses are already flagged untrusted by the
// harness. Word loads do NOT rotate an unaligned base (unlike the single LDR) --
// OP_L_IA
// passes the raw address to READ32 and _MMU_read32 masks it. Writeback value is
// base +/- 4*n regardless of P. `pc` in an LDM list is a BX-style terminator on
// ARMv5 (cpu->LDTBit): loaded_value bit0 selects the resume mode.
// Predicated (cond != AL): the non-pc list compiles as an unconditional
// pre-guard state flush + a guarded slow run (per-word C access + reg-cache
// invalidation), block continues. LDMcc{...,pc} exits on the taken path only;
// the block continues on the cond-false one.
void emitBlockDataTransfer(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool predicated = (cond != COND_AL);
	const bool P = (op >> 24) & 1;
	const bool U = (op >> 23) & 1;
	const bool S = (op >> 22) & 1;
	const bool W = (op >> 21) & 1;
	const bool L = (op >> 20) & 1;
	const u8   rn   = (op >> 16) & 0xF;
	const u32  list = op & 0xFFFF;
	const u32  n    = (u32)__builtin_popcount(list);
	const bool pcInList = (list & 0x8000u) != 0;

	if (S) {                                                          // user-bank / SPSR
		if (!emitBlockTransferUser(ctx, op, cond)) ctx.endBlock = true;
		return;
	}
	if (n == 0)                     { ctx.endBlock = true; return; }  // empty list -> interp
	if (rn == 15)                   { ctx.endBlock = true; return; }  // base = pc, unpredictable
	if (W && !L && (list & (1u << rn))) { ctx.endBlock = true; return; }  // STM base in list + WB -> interp
	if (pcInList && !L)             { ctx.endBlock = true; return; }  // STM{pc} (rare) -> interp
	// LDM base in list + WB, as OP_LDM*_W does it: the written-back base wins
	// when a higher-numbered register follows rn in the list (or, on the ARM9,
	// rn is the only one), the loaded value when rn is the last one.
	const bool doWB = W && !(L && (list & (1u << rn)) && !(list & ~((2u << rn) - 1u))
	                         && !(ctx.cpu.isaLevel >= 5 && list == (1u << rn)));

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRn = ctx.readReg(rn, lockedMask);
	if (predicated && pcInList) ctx.ensureFlagsLoaded();

	// low address of the contiguous block -> slot 96
	//   IA base | IB base+4 | DA base-4*(n-1) | DB base-4*n
	const s32 lowOff = U ? (P ? 4 : 0)
	                     : (P ? -(s32)(4 * n) : -(s32)(4 * (n - 1)));

	// P15/P16: inline LDM (non-pc). One page guard for the whole run, one
	// descriptor resolve, then n sequential lwbrx into the registers' host slots
	// -- no prologue, no per-register C call, register cache intact.
	// LDM{...,pc} keeps the slow path (block-terminator interworking).
	// Predicated (non-pc list): eval the condition and BEQ over the whole access,
	// inline or slow -- guest registers are pinned, so both runtime paths share
	// the same state and nothing needs flushing.
	u32* guard = nullptr;
	if (predicated) {
		guard = ctx.emitCondSkip(cond);
	}
	ctx.memPredict = rn == 13 ? JIT_MEMP_DTCM : JIT_MEMP_MAIN;   // ARM9 region prediction

	// LDM{...,pc} takes it too: the pc word lands in
	// guest R15's pinned host register and is handed to emitLdmPcExit().
	if ((ctx.cpu.pageDescBase || ctx.cpu.arm9DtcmBase) && L) {
		if (lowOff) *p++ = PPC_ADDI(PPC_R12, hRn, lowOff);
		else        *p++ = PPC_OR  (PPC_R12, hRn, hRn);
		if (doWB) {                                        // WB value from hRn, before any spill
			*p++ = PPC_ADDI(PPC_R10, hRn, U ? (s32)(4 * n) : -(s32)(4 * n));
			*p++ = PPC_STW(PPC_R10, 1, 104);
		}
		u8 regs[16]; u32 nn = 0;
		for (int i = 0; i < 16; i++) if (list & (1u << i)) regs[nn++] = (u8)i;
		ctx.emitInlineBlockLoad(regs, nn, PPC_R12, lockedMask);
		if (doWB) {
			const u8 hRnW = ctx.writeReg(rn, /*fullOverwrite=*/true, lockedMask);
			*p++ = PPC_LWZ(hRnW, 1, 104);
		}
		if (pcInList) {
			*p++ = PPC_STW(ctx.hostRegFor(15), 1, 100);                // raw popped pc
			emitLdmPcExit(ctx, op, predicated);
			if (guard) ctx.patchCondSkip(guard);
			return;
		}
		if (guard) ctx.patchCondSkip(guard);
		return;
	}

	// P16 (ARM9): inline STM (non-pc). Same shape as the LDM path -- one region
	// guard for the whole contiguous run, then n sequential stwbrx straight from
	// the gpr slots, with a per-span SMC guard for main RAM and one differential
	// journal note. STM{pc} already returned above; every other region falls back
	// to the per-word slowWrite C loop inside emitArm9BlockStore.
	if (ctx.cpu.arm9DtcmBase && !L) {
		if (lowOff) *p++ = PPC_ADDI(PPC_R12, hRn, lowOff);
		else        *p++ = PPC_OR  (PPC_R12, hRn, hRn);
		if (W) {
			*p++ = PPC_ADDI(PPC_R10, hRn, U ? (s32)(4 * n) : -(s32)(4 * n));
			*p++ = PPC_STW(PPC_R10, 1, 104);
		}
		u8 regs[15]; u32 nn = 0;
		for (int i = 0; i < 15; i++) if (list & (1u << i)) regs[nn++] = (u8)i;
		ctx.emitArm9BlockStore(regs, nn);
		if (W) {
			const u8 hRnW = ctx.writeReg(rn, /*fullOverwrite=*/true, lockedMask);
			*p++ = PPC_LWZ(hRnW, 1, 104);
		}
		if (guard) ctx.patchCondSkip(guard);
		return;
	}

	if (lowOff) *p++ = PPC_ADDI(PPC_R12, hRn, lowOff);
	else        *p++ = PPC_OR  (PPC_R12, hRn, hRn);
	*p++ = PPC_STW(PPC_R12, 1, 96);

	// writeback value (base +/- 4*n) -> slot 104; committed to guest memory only
	// AFTER the access so a store's SMC-guard bail re-runs the whole LDM/STM.
	if (doWB) {
		*p++ = PPC_ADDI(PPC_R12, hRn, U ? (s32)(4 * n) : -(s32)(4 * n));
		*p++ = PPC_STW(PPC_R12, 1, 104);
	}

	// ARM7 STM: the low-EA SMC guard, then one STSLOW thunk call per word (the
	// thunk carries the prologue / slowWrite / epilogue).
	if (!L && ctx.arm7Thunks()) {
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		ctx.emitSmcCheckAndBail(PPC_R12);
		u32 slot = 0;
		for (int i = 0; i < 15; i++) {
			if (!(list & (1u << i))) continue;
			*p++ = PPC_LWZ(PPC_R12, 1, 96);
			if (slot) *p++ = PPC_ADDI(PPC_R12, PPC_R12, (s32)(slot * 4));
			ctx.emitArm7ThunkStoreWord(ctx.hostRegFor(i));
			slot++;
		}
		if (doWB) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);   // base writeback (pinned)
		if (guard) ctx.patchCondSkip(guard);
		return;
	}

	ctx.emitMemPrologue();
	if (!L) { *p++ = PPC_LWZ(PPC_R12, 1, 96); ctx.emitSmcCheckAndBail(PPC_R12); }

	// r0..r14 in ascending order at lowAddr + 4*slot -- pinned regs directly
	u32 slot = 0;
	for (int i = 0; i < 15; i++) {
		if (!(list & (1u << i))) continue;
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		if (slot) *p++ = PPC_ADDI(PPC_R12, PPC_R12, (s32)(slot * 4));
		if (L) ctx.emitSlowLoad(ctx.hostRegFor(i), PPC_R12, 4, false);
		else   ctx.emitSlowStore(PPC_R12, ctx.hostRegFor(i), 4);
		slot++;
	}

	if (!pcInList) {
		ctx.emitMemEpilogue();
		if (doWB) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);   // base writeback (pinned)
		if (guard) ctx.patchCondSkip(guard);
		return;                                 // not a terminator: block continues
	}

	// ---- LDM{...,pc}: load the top word and interwork (ARMv5 LDTBit) ----
	*p++ = PPC_LWZ(PPC_R12, 1, 96);
	if (slot) *p++ = PPC_ADDI(PPC_R12, PPC_R12, (s32)(slot * 4));   // pc slot == n-1
	ctx.emitSlowLoad(PPC_R10, PPC_R12, 4, false);
	*p++ = PPC_STW(PPC_R10, 1, 100);                                // stash raw popped pc
	ctx.emitMemEpilogue();
	if (doWB) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);

	emitLdmPcExit(ctx, op, predicated);
	if (guard) ctx.patchCondSkip(guard);
}

// -------------------------------------------------------------- multiply (B5)
// short : cond 0000 00 A S  Rd   Rn   Rs 1001 Rm      Rd = Rm*Rs (+Rn if A)
// long  : cond 0000 1U A S  RdHi RdLo Rs 1001 Rm      {RdHi:RdLo} = Rm*Rs (+acc)
//   U : 1 signed (SMULL/SMLAL) / 0 unsigned (UMULL/UMLAL) ; A : accumulate
// PPC mullw gives the low 32; mulhw/mulhwu the high 32. The long accumulate is
// addc/adde on the {lo,hi} pair -- matches the interpreter's `RdHi = hiprod +
// RdHi + CarryFrom(loprod, RdLo); RdLo += loprod`. S sets N/Z only (C, V are
// left untouched, as in OP_MUL_S / OP_UMULL_S): short from Rd, long from the
// 64-bit result (Z = both halves zero). Cycle cost is data-dependent on Rs in
// the interpreter; the profile uses a fixed per-form mid estimate.
//
// Bails (end the trace, interpreter takes it): any operand or destination == pc;
// long form with RdHi == RdLo or Rm aliasing either destination (ARM-unpredictable);
// predicated (handled at the dispatch site, cond == AL only).
void emitMultiply(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool predicated = (cond != COND_AL);
	const bool longForm = (op >> 23) & 1;
	const bool sign     = (op >> 22) & 1;   // long form only
	const bool accum    = (op >> 21) & 1;
	const bool S        = (op >> 20) & 1;
	const u8   rs = (op >> 8) & 0xF;
	const u8   rm = op & 0xF;

	if (rm == 15 || rs == 15) { ctx.endBlock = true; return; }

	if (!longForm) {
		const u8 rd = (op >> 16) & 0xF;
		const u8 rn = (op >> 12) & 0xF;      // accumulator operand (MLA)
		if (rd == 15 || (accum && rn == 15)) { ctx.endBlock = true; return; }

		ctx.ensureArena();
		u32*& p = ctx.emitPtr;
		u32 lockedMask = 0;

		const u8 hRm = ctx.readReg(rm, lockedMask);
		const u8 hRs = ctx.readReg(rs, lockedMask);
		u8 hRn = 0;
		if (accum) hRn = ctx.readReg(rn, lockedMask);
		const u8 hRd = ctx.writeReg(rd, !predicated, lockedMask);
		if (S) ctx.ensureFlagsLoaded();

		u32* skip = predicated ? ctx.emitCondSkip(cond) : nullptr;
		*p++ = PPC_MULLW(PPC_R12, hRm, hRs);
		if (accum) *p++ = PPC_ADD(hRd, PPC_R12, hRn);
		else       *p++ = PPC_OR (hRd, PPC_R12, PPC_R12);
		if (S) ctx.emitNZ(hRd);
		if (skip) JitTraceCtx::aimSkip(skip, p);
		return;
	}

	const u8 rdhi = (op >> 16) & 0xF;
	const u8 rdlo = (op >> 12) & 0xF;
	if (rdhi == 15 || rdlo == 15)           { ctx.endBlock = true; return; }
	if (rdhi == rdlo)                       { ctx.endBlock = true; return; }
	if (rm == rdhi || rm == rdlo)           { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRm = ctx.readReg(rm, lockedMask);
	const u8 hRs = ctx.readReg(rs, lockedMask);
	const u8 hLo = ctx.writeReg(rdlo, !accum && !predicated, lockedMask);
	const u8 hHi = ctx.writeReg(rdhi, !accum && !predicated, lockedMask);
	if (S) ctx.ensureFlagsLoaded();

	u32* skip = predicated ? ctx.emitCondSkip(cond) : nullptr;
	*p++ = PPC_MULLW(PPC_R11, hRm, hRs);                        // low 32
	*p++ = sign ? PPC_MULHW(PPC_R12, hRm, hRs)
	            : PPC_MULHWU(PPC_R12, hRm, hRs);                // high 32

	if (accum) {
		*p++ = PPC_ADDCO(hLo, PPC_R11, hLo);                    // RdLo += loprod ; XER[CA]
		// Re-prime XER[CA] via MFXER + ADDIC before consuming it, exactly like
		// every other ADDEO/SUBFEO user in this JIT (emitAlu's ADC/SBC/RSC,
		// jit_thumb.cpp's ADC/SBC) -- raw XER extraction, not the packed guest-
		// flags cache (SMLAL leaves CPSR C/V untouched). A back-to-back
		// ADDCO->ADDEO relying on XER[CA] surviving unaided between two
		// adjacent instructions was found to silently lose the carry (root
		// cause not pinned to PPC vs. Dolphin's own recompiler; this is the
		// same defensive re-materialization every proven-correct caller uses).
		*p++ = PPC_MFXER(PPC_R10);
		*p++ = PPC_RLWINM(PPC_R10, PPC_R10, 3, 31, 31);         // R10 = CA (0/1)
		*p++ = PPC_ADDIC(PPC_R10, PPC_R10, -1);                 // XER[CA] = R10
		*p++ = PPC_ADDEO(hHi, PPC_R12, hHi);                    // RdHi += hiprod + CA
	} else {
		*p++ = PPC_OR(hLo, PPC_R11, PPC_R11);
		*p++ = PPC_OR(hHi, PPC_R12, PPC_R12);
	}

	if (S) {
		*p++ = PPC_OR(PPC_R8, hHi, hLo);                        // Z = (RdHi | RdLo) == 0
		ctx.emitFlagBit(JITF_N, hHi, 1);
		*p++ = PPC_CNTLZW(PPC_R8, PPC_R8);
		ctx.emitFlagBit(JITF_Z, PPC_R8, 27);
	}
	if (skip) JitTraceCtx::aimSkip(skip, p);
}

// ---------------------------------------------------------- BX / BLX reg (B6)
// cond XXXX 0001 0010 1111 1111 1111 00L1 Rm   (L: 0 = BX, 1 = BLX). Block
// terminator with ARMv5 bit0 interworking -- identical shape to LDM{...,pc}
// (B4): bit0 of Rm selects the resume ISA. BLX also writes R14 = the ARM return
// address first.
//
// Predicated (cond != AL): `BXcc lr` -- the conditional return, one of the
// hottest refused opcodes on both cores (TODO item 6) -- compiles as
// taken-dynamic-exit + cond-false fall-through (the block no longer
// terminates at a not-taken BXcc). The taken path is the ordinary dynamic
// dispatch: lr's target block is nearly always resident, so the guarded hash
// hits and the chain continues with no trampoline round-trip. The dispatch
// gates this to isBlx == false && Rm == 14 (originally ARM9/v5-only; widened
// to ARM7 too since predicated execution is an ARMv4T base feature, nothing
// here is v5-specific); other predicated BX/BLX still end the trace.
//
// The state flush is UNCONDITIONAL and sits *before* the predication guard, so
// guest memory is coherent on both the taken exit and the cond-false path, and
// invalidateRegCache() on the fall-through makes later instructions reload from
// it. Do not move the flush inside the taken region: flushDirtyRegisters()
// would clear the compile-time dirty bits while its stores are branched over
// on cond-false, losing a guest reg written before the BXcc and spilled
// later. Same requirement as the predicated LDR/STR family.
void emitBranchExchange(JitTraceCtx& ctx, u32 op, bool isBlx, u8 cond)
{
	const u8 rm = op & 0xF;
	if (rm == 15) { ctx.endBlock = true; return; }          // BX pc: unpredictable

	const bool predicated = (cond != COND_AL);

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRm = ctx.readReg(rm, lockedMask);
	*p++ = PPC_OR(PPC_R12, hRm, hRm);                        // capture target pre-flush

	if (isBlx && !predicated) {
		const u8 hLR = ctx.writeReg(14, true, lockedMask);
		emitLoadImm32(p, hLR, ctx.currentPC + 4);            // OP_BLX_REG: R14 = next_instruction
	}

	// Guest regs + flags are resident; the in-block instructions before this
	// BX (e.g. `AND R0,R0,#x` before `BX lr`) are already live in their pinned
	// registers, and a predicated BXcc's cond-false fall-through shares that
	// same state -- nothing to flush here (this is what the c375880 revert was
	// really about; residency dissolves the hazard).
	u32* guard = nullptr;
	if (predicated) {
		(ctx.cpu.isaLevel >= 5 ? g_jitPredBcc9 : g_jitPredBcc7)++;
		guard = ctx.emitCondSkip(cond);
	}

	const u32 term = ctx.cpu.cyclesForArm(op);
	*p++ = PPC_RLWINM(PPC_R11, PPC_R12, 0, 31, 31);          // R11 = bit0 (mode select)
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	u32* toArm = p++;                                         // BEQ -> stay ARM

	// bit0 == 1: switch to THUMB (set CPSR.T so the C++ resume path uses 16-bit
	// fetch/pipeline math -- the ARM7 POP{pc} bug otherwise).
	*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 30);           // & ~1
	ctx.ensureFlagsLoaded();
	*p++ = PPC_LI(PPC_R10, 0x20);                             // CPSR.T (bit 5)
	*p++ = PPC_OR(PPC_REG_FLAGS, PPC_REG_FLAGS, PPC_R10);
	ctx.flagsDirty = true;
	ctx.flushDirtyFlags();
	ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/true);

	*toArm = PPC_BEQ((u32)((p - toArm) * 4));
	*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 0, 29);           // & ~3 (CPSR.T already 0)
	ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, term, /*targetThumb=*/false);

	if (predicated) {
		ctx.patchCondSkip(guard);            // cond-false: keep compiling
		return;
	}

	ctx.instrCount++;
	ctx.currentPC += 4;
	ctx.endBlock = true;
	ctx.blockTerminatedEarly = true;
}

// --------------------------------------------------------------- SWP/SWPB (B6)
// cond 00010 B 00 Rn Rd 0000 1001 Rm   -- an ordered load-then-store at [Rn]:
//   Rd = ROR(mem[Rn], 8*(Rn&3)) (word) / mem[Rn] (byte) ; mem[Rn] = Rm
// The word form rotates the loaded value exactly like OP_LDR / OP_SWP. Not a
// terminator. The SMC guard runs before either access, so a bail is a clean
// re-run (both accesses redo; RAM idempotent, I/O flagged untrusted).
void emitSwap(JitTraceCtx& ctx, u32 op)
{
	const bool B  = (op >> 22) & 1;
	const u8   rn = (op >> 16) & 0xF;
	const u8   rd = (op >> 12) & 0xF;
	const u8   rm = op & 0xF;
	const u32  size = B ? 1u : 4u;

	if (rn == 15 || rd == 15 || rm == 15) { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRn = ctx.readReg(rn, lockedMask);
	const u8 hRm = ctx.readReg(rm, lockedMask);

	// ARM9 main RAM: inline (B2's LZ decoder stores every output byte with a
	// SWPB -- ~33k C-call pairs a frame while it runs). The rest falls through
	// to the C-call sequence below.
	u32* toSlow[4]; int nSlow = 0; u32* done = nullptr;
	if (ctx.cpu.arm9DtcmBase) {
		*p++ = PPC_OR(PPC_R12, hRn, hRn);
		nSlow = ctx.emitArm9Swap(size, ctx.hostRegFor(rd), hRm, toSlow);
		done = p++;
		for (int k = 0; k < nSlow; k++) *toSlow[k] |= (u32)((p - toSlow[k]) * 4) & 0xFFFC;
	}

	*p++ = PPC_STW(hRn, 1, 96);                              // EA
	*p++ = PPC_STW(hRm, 1, 100);                             // store value

	ctx.emitMemPrologue();
	*p++ = PPC_LWZ(PPC_R12, 1, 96);
	ctx.emitSmcCheckAndBail(PPC_R12);

	*p++ = PPC_LWZ(PPC_R12, 1, 96);
	ctx.emitSlowLoad(PPC_R10, PPC_R12, size, false);
	if (!B) {                                                // ROR(loaded, 8*(EA&3))
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 0, 30, 31);      // EA & 3
		*p++ = PPC_LI(PPC_R11, 4);
		*p++ = PPC_SUBF(PPC_R12, PPC_R12, PPC_R11);          // 4 - (EA&3)
		*p++ = PPC_RLWINM(PPC_R12, PPC_R12, 3, 27, 28);      // ((4-x)&3) << 3
		*p++ = PPC_RLWNM(PPC_R10, PPC_R10, PPC_R12, 0, 31);
	}
	*p++ = PPC_STW(PPC_R10, 1, 104);                         // stash loaded value

	*p++ = PPC_LWZ(PPC_R12, 1, 96);
	*p++ = PPC_LWZ(PPC_R10, 1, 100);
	ctx.emitSlowStore(PPC_R12, PPC_R10, size);

	ctx.emitMemEpilogue();
	*p++ = PPC_LWZ(ctx.hostRegFor(rd), 1, 104);              // Rd = loaded value (pinned)
	if (done) *done = PPC_B((u32)((p - done) * 4));
}

// ------------------------------------------------------------- MRS / MSR (B6)
// MRS Rd, CPSR : cond 00010 0 00 1111 Rd 0000 0000 0000 -- Rd = whole CPSR word.
// PPC_REG_FLAGS holds exactly that (the non-flag bits are unchanged since block
// entry; only BX / MSR touch them and both are handled here). SPSR form -> interp.
void emitMrs(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool predicated = (cond != COND_AL);
	const u8 rd = (op >> 12) & 0xF;
	if (rd == 15) { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRd = ctx.writeReg(rd, !predicated, lockedMask);
	if (!((op >> 22) & 1)) ctx.ensureFlagsLoaded();
	u32* skip = predicated ? ctx.emitCondSkip(cond) : nullptr;
	if ((op >> 22) & 1) {                                    // MRS Rd, SPSR (OP_MRS_SPSR)
		// SPSR is never pinned: cpu.SPSR (&R[0] + 68) is authoritative mid-trace.
		*p++ = PPC_LWZ(PPC_R10, 1, 80);
		*p++ = PPC_LWZ(hRd, PPC_R10, 68);
	} else {
		*p++ = PPC_OR(hRd, PPC_REG_FLAGS, PPC_REG_FLAGS);
	}
	if (skip) JitTraceCtx::aimSkip(skip, p);
}

// MSR CPSR_f, <Rm | #imm> : only the flags byte (field mask == 0b1000, R == 0) is
// compilable -- any control/extension/status byte, or SPSR, ends the trace (mode
// switch + full CPSR reload). Writes bits 31..24 of the operand into the packed
// flags. The interpreter also calls changeCPSR() -> NDS_Reschedule() here; a
// flags-only write can't touch I/F/mode so there is no IRQ-unmask edge -- only a
// scheduler nudge the outer emulation loop performs regularly anyway.
// MSR SPSR_<fields>, <Rm | #imm> -- OP_MSR_SPSR / OP_MSR_SPSR_IMM_VAL exactly:
// the c/x/s bytes only outside USR mode (runtime test on the pinned CPSR), the
// f byte always, then changeCPSR()'s reschedule request (a byte store of 1,
// see NDS_RescheduleFlagPtr()). SPSR is not pinned, so this is a plain
// read-modify-write of cpu.SPSR (&R[0] + 68). The immediate form reproduces
// OP_MSR_SPSR_IMM_VAL's f-byte expression as written -- (SPSR & 0xFF000000) |
// (imm & 0xFF000000), which also clears SPSR bits 0..23 -- so JIT and
// interpreter stay identical.
static void emitMsrSpsr(JitTraceCtx& ctx, u32 op, bool immForm)
{
	u8 rm = 0;
	if (!immForm) { rm = op & 0xF; if (rm == 15) { ctx.endBlock = true; return; } }
	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;
	const u32 fields = (op >> 16) & 0xF;
	u8 src;
	if (immForm) {
		emitLoadImm32(p, PPC_R12, ror32(op & 0xFF, ((op >> 8) & 0xF) * 2));
		src = PPC_R12;
	} else {
		src = ctx.readReg(rm, lockedMask);
	}
	*p++ = PPC_LWZ(PPC_R10, 1, 80);                          // &cpu.R[0]
	*p++ = PPC_LWZ(PPC_R11, PPC_R10, 68);                    // SPSR
	if (fields & 7) {
		ctx.ensureFlagsLoaded();
		*p++ = PPC_RLWINM(PPC_R8, PPC_REG_FLAGS, 0, 27, 31);    // CPSR.mode
		*p++ = PPC_CMPWI(0, PPC_R8, 0x10);                     // USR
		u32* skip = p++;
		if (fields & 1) *p++ = PPC_RLWIMI(PPC_R11, src, 0, 24, 31);
		if (fields & 2) *p++ = PPC_RLWIMI(PPC_R11, src, 0, 16, 23);
		if (fields & 4) *p++ = PPC_RLWIMI(PPC_R11, src, 0, 8, 15);
		*skip = PPC_BEQ((u32)((p - skip) * 4));
	}
	if (fields & 8) {
		if (immForm) *p++ = PPC_RLWINM(PPC_R11, PPC_R11, 0, 0, 7);   // interpreter quirk, see above
		*p++ = PPC_RLWIMI(PPC_R11, src, 0, 0, 7);
	}
	*p++ = PPC_STW(PPC_R11, PPC_R10, 68);

	// changeCPSR(): request a reschedule. If none was pending, return to the
	// dispatcher after this instruction -- exactly what the in-block interpreter
	// fallback did for it (jitInterpFallback()'s "newly requested reschedule,
	// CPSR unchanged" TO_C rule), so emulated timing is unchanged.
	const u32 fp = (u32)(uintptr_t)NDS_RescheduleFlagPtr();
	const s32 lo = (s32)(s16)(fp & 0xFFFF);
	*p++ = PPC_LIS(PPC_R10, (fp - lo) >> 16);
	*p++ = PPC_LBZ(PPC_R11, PPC_R10, lo);
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	*p++ = PPC_LI(PPC_R11, 1);
	*p++ = PPC_STB(PPC_R11, PPC_R10, lo);
	u32* cont = p++;                                         // BNE: already pending
	const u32 next = ctx.currentPC + 4;
	ctx.emitAddCycles(ctx.cyclesAccum + ctx.cpu.cyclesForArm(op));
	ctx.emitResultMetadata(ctx.instrCount + 1, 0);
	*p++ = PPC_LIS(PPC_R4, next >> 16);
	*p++ = PPC_ORI(PPC_R4, PPC_R4, next & 0xFFFF);
	{ s32 o = (s32)((u8*)ctx.cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }
	*cont = PPC_BNE((u32)((p - cont) * 4));
}

// MSR CPSR_<fields>, <Rm | #imm> with any field but flags-only (HeartGold's
// OS_DisableInterrupts / OS_RestoreInterrupts `msr cpsr_c, rN` was ~half of
// all ARM9 interpreter fallbacks). The common case -- a privileged mode, and
// for the c byte the same mode and T bit -- is OP_MSR_CPSR exactly: the bytes
// are inserted into the pinned CPSR (armcpu_switchMode() to the current mode
// is an identity) and changeCPSR() requests a reschedule. What happens next is
// jitInterpFallback()'s exit rule for this handler, so emulated timing is
// unchanged from the fallback it replaces: back to the dispatcher if I went
// 1 -> 0, or if the reschedule is new and the low byte did not change;
// otherwise continue in-block. A mode switch between two non-FIQ modes (old
// mode privileged, no T flip -- HeartGold's IRQ/SWI glue SYS <-> SVC, IRQ ->
// SVC) does armcpu_switchMode()'s bank swap out of line, from the s_jitModeBank
// table: pinned R13/R14 (r27/r28) and cpu.SPSR out to the old mode's slots,
// the new mode's in, then rejoins the same-mode path (its trailing
// changeCPSR() is the one the common path already issues). USR mode, FIQ or
// an invalid mode on either side, or a T flip take the interpreter fallback
// at run time, out of line.
static void emitMsrCpsrCtl(JitTraceCtx& ctx, u32 op, bool immForm, u8 rm)
{
	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;
	const u32 fields = (op >> 16) & 0xF;
	const u32 cyc    = ctx.cpu.cyclesForArm(op);

	ctx.ensureFlagsLoaded();
	// The swap path clobbers r8..r12 and the pinned R13/R14, so the operand
	// must live elsewhere: r0 for an immediate or an R13/R14 source.
	u8 src;
	if (immForm) {
		emitLoadImm32(p, 0, ror32(op & 0xFF, ((op >> 8) & 0xF) * 2));
		src = 0;
	} else {
		src = ctx.readReg(rm, lockedMask);
		if (rm == 13 || rm == 14) { *p++ = PPC_OR(0, src, src); src = 0; }
	}
	u32* toSlow[6]; u32 slowOp[6]; int nSlow = 0;
	u32* toSwap = nullptr;
	if (fields & 7) {
		*p++ = PPC_RLWINM(PPC_R8, PPC_REG_FLAGS, 0, 27, 31);    // CPSR.mode
		*p++ = PPC_CMPWI(0, PPC_R8, 0x10);                     // USR
		slowOp[nSlow] = PPC_BEQ(0); toSlow[nSlow++] = p++;     // beq slow
		if (fields & 1) {
			*p++ = PPC_XOR(PPC_R8, src, PPC_REG_FLAGS);
			*p++ = PPC_ANDI_(PPC_R8, PPC_R8, 0x3F);            // mode or T changes
			toSwap = p++;                                      // bne swap
		}
	}
	u32* const resume = p;
	*p++ = PPC_OR(PPC_R9, PPC_REG_FLAGS, PPC_REG_FLAGS);       // old CPSR
	if (fields & 1) *p++ = PPC_RLWIMI(PPC_REG_FLAGS, src, 0, 24, 31);
	if (fields & 2) *p++ = PPC_RLWIMI(PPC_REG_FLAGS, src, 0, 16, 23);
	if (fields & 4) *p++ = PPC_RLWIMI(PPC_REG_FLAGS, src, 0, 8, 15);
	if (fields & 8) *p++ = PPC_RLWIMI(PPC_REG_FLAGS, src, 0, 0, 7);
	ctx.flagsDirty = true;

	// changeCPSR(): r11 = reschedule already pending, then request one.
	const u32 fp = (u32)(uintptr_t)NDS_RescheduleFlagPtr();
	const s32 lo = (s32)(s16)(fp & 0xFFFF);
	*p++ = PPC_LIS(PPC_R10, (fp - lo) >> 16);
	*p++ = PPC_LBZ(PPC_R11, PPC_R10, lo);
	*p++ = PPC_LI(PPC_R8, 1);
	*p++ = PPC_STB(PPC_R8, PPC_R10, lo);
	u32* toC = nullptr;
	if (fields & 1) {
		*p++ = PPC_ANDC(PPC_R8, PPC_R9, PPC_REG_FLAGS);
		*p++ = PPC_ANDI_(PPC_R8, PPC_R8, 0x80);                // IRQs unmasked
		toC = p++;                                             // bne toC
	}
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	u32* done0 = p++;                                          // bne done: already pending
	*p++ = PPC_XOR(PPC_R8, PPC_R9, PPC_REG_FLAGS);
	*p++ = PPC_ANDI_(PPC_R8, PPC_R8, 0xFF);
	u32* done1 = p++;                                          // bne done: low byte changed

	if (toC) *toC = PPC_BNE((u32)((p - toC) * 4));
	const u32 next = ctx.currentPC + 4;
	ctx.emitAddCycles(ctx.cyclesAccum + cyc);
	ctx.emitResultMetadata(ctx.instrCount + 1, 0);
	*p++ = PPC_LIS(PPC_R4, next >> 16);
	*p++ = PPC_ORI(PPC_R4, PPC_R4, next & 0xFFFF);
	{ s32 o = (s32)((u8*)ctx.cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }

	if (toSwap) {
		// ---- mode switch: armcpu_switchMode(cpu, src & 0x1F) ----
		*toSwap = PPC_BNE((u32)((p - toSwap) * 4));
		*p++ = PPC_ANDI_(PPC_R8, PPC_R8, 0x20);                // T flips
		slowOp[nSlow] = PPC_BNE(0); toSlow[nSlow++] = p++;
		emitLoadImm32(p, PPC_R10, (u32)(uintptr_t)s_jitModeBank);
		*p++ = PPC_RLWINM(PPC_R9, PPC_REG_FLAGS, 2, 25, 29);   // old mode * 4
		*p++ = PPC_LWZX(PPC_R9, PPC_R10, PPC_R9);
		*p++ = PPC_RLWINM(PPC_R11, src, 2, 25, 29);            // new mode * 4
		*p++ = PPC_LWZX(PPC_R11, PPC_R10, PPC_R11);
		*p++ = PPC_CMPWI(0, PPC_R9, 0);
		slowOp[nSlow] = PPC_BEQ(0); toSlow[nSlow++] = p++;     // old FIQ / invalid
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		slowOp[nSlow] = PPC_BEQ(0); toSlow[nSlow++] = p++;     // new FIQ / invalid
		*p++ = PPC_LWZ(PPC_R10, 1, 80);                        // &cpu.R[0]
		*p++ = PPC_RLWINM(PPC_R12, PPC_R9, 0, 24, 31);
		*p++ = PPC_ADD(PPC_R12, PPC_R10, PPC_R12);
		*p++ = PPC_STW(ctx.hostRegFor(13), PPC_R12, 0);        // old R13/R14 out
		*p++ = PPC_STW(ctx.hostRegFor(14), PPC_R12, 4);
		*p++ = PPC_RLWINM(PPC_R9, PPC_R9, 24, 24, 31) | 1;     // old SPSR slot
		*p++ = PPC_BEQ(16);
		*p++ = PPC_LWZ(PPC_R12, PPC_R10, 68);
		*p++ = PPC_ADD(PPC_R9, PPC_R10, PPC_R9);
		*p++ = PPC_STW(PPC_R12, PPC_R9, 0);
		*p++ = PPC_RLWINM(PPC_R12, PPC_R11, 0, 24, 31);
		*p++ = PPC_ADD(PPC_R12, PPC_R10, PPC_R12);
		*p++ = PPC_LWZ(ctx.hostRegFor(13), PPC_R12, 0);        // new R13/R14 in
		*p++ = PPC_LWZ(ctx.hostRegFor(14), PPC_R12, 4);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 24, 24, 31) | 1;   // new SPSR slot
		*p++ = PPC_BEQ(12);
		*p++ = PPC_LWZX(PPC_R12, PPC_R10, PPC_R11);
		*p++ = PPC_STW(PPC_R12, PPC_R10, 68);
		{ s32 o = (s32)((u8*)resume - (u8*)p); *p++ = PPC_B(o); }
	}

	if (nSlow) {
		for (int i = 0; i < nSlow; i++)
			*toSlow[i] = slowOp[i] | (u32)((p - toSlow[i]) * 4);
		ctx.emitInterpFallback(op);
		// The thunk added the handler's cycles to r3; the scanner also counts
		// this instruction's cyclesForArm() in cyclesAccum -- drop one of them.
		if (cyc) *p++ = PPC_ADDI(PPC_R3, PPC_R3, -(s32)cyc);
	}
	*done0 = PPC_BNE((u32)((p - done0) * 4));
	*done1 = PPC_BNE((u32)((p - done1) * 4));
}

void emitMsr(JitTraceCtx& ctx, u32 op, bool immForm)
{
	if ((op >> 22) & 1)            { emitMsrSpsr(ctx, op, immForm); return; }

	u8 rm = 0;
	if (!immForm) { rm = op & 0xF; if (rm == 15) { ctx.endBlock = true; return; } }
	if (((op >> 16) & 0xF) != 0x8) { emitMsrCpsrCtl(ctx, op, immForm, rm); return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	ctx.ensureFlagsLoaded();
	if (immForm) {
		const u32 k = ror32(op & 0xFF, ((op >> 8) & 0xF) * 2);
		emitLoadImm32(p, PPC_R12, k);
		*p++ = PPC_RLWIMI(PPC_REG_FLAGS, PPC_R12, 0, 0, 7);
	} else {
		const u8 hRm = ctx.readReg(rm, lockedMask);
		*p++ = PPC_RLWIMI(PPC_REG_FLAGS, hRm, 0, 0, 7);
	}
	ctx.flagsDirty = true;
}

// ------------------------------------------------------------------ CLZ (B7)
// cond 0001 0110 1111 Rd 1111 0001 Rm -- Rd = count leading zeros of Rm. PPC
// cntlzw is an exact match, cntlzw(0) == 32 included (OP_CLZ's Rm == 0 case).
void emitClz(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool predicated = (cond != COND_AL);
	const u8 rd = (op >> 12) & 0xF;
	const u8 rm = op & 0xF;
	if (rd == 15 || rm == 15) { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;
	const u8 hRm = ctx.readReg(rm, lockedMask);
	const u8 hRd = ctx.writeReg(rd, !predicated, lockedMask);
	u32* skip = predicated ? ctx.emitCondSkip(cond) : nullptr;
	*p++ = PPC_CNTLZW(hRd, hRm);
	if (skip) JitTraceCtx::aimSkip(skip, p);
}

// -------------------------------------------------------- BLX immediate (B7)
// 1111 101H imm24 -- unconditional call with a mandatory ARM->THUMB switch.
// DeSmuME runs it through OP_B (H == 0) / OP_BL (H == 1) with a cond == 0xF
// branch: R14 = currentPC + 4 ; CPSR.T = 1 ; PC = (currentPC + 8 +
// (signext24 << 2) + (H ? 2 : 0)) & ~1. Compile-time-constant THUMB target ->
// load it into a reg, set T, dynamic exit (emitStaticExit would bake in the ARM
// +8 pipeline; the C++ resume path derives the THUMB pipeline from CPSR.T, as
// for LDM{pc}). Block terminator.
void emitBlxImm(JitTraceCtx& ctx, u32 op)
{
	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const s32 sOff   = (s32)(op << 8) >> 6;                  // signext24 << 2
	const u32 h2     = ((op >> 24) & 1) ? 2u : 0u;
	const u32 target = (ctx.currentPC + 8 + (u32)sOff + h2) & ~1u;

	const u8 hLR = ctx.writeReg(14, true, lockedMask);
	emitLoadImm32(p, hLR, ctx.currentPC + 4);

	ctx.ensureFlagsLoaded();
	*p++ = PPC_LI(PPC_R10, 0x20);                            // CPSR.T (bit 5)
	*p++ = PPC_OR(PPC_REG_FLAGS, PPC_REG_FLAGS, PPC_R10);
	ctx.flagsDirty = true;

	emitLoadImm32(p, PPC_R12, target);
	ctx.emitDynamicExit(PPC_R12, ctx.instrCount + 1, 3, /*targetThumb=*/true);   // OP_B / OP_BL return 3

	ctx.instrCount++;
	ctx.currentPC += 4;
	ctx.endBlock = true;
	ctx.blockTerminatedEarly = true;
}

// -------------------------------------------------------- LDRD / STRD (B7)
// cond 000 P U I W 0 Rn Rd xxxx 11 S 1 Rm/imm   (S: 0 LDRD / 1 STRD)
//   I : 1 imm8 (hi<<4 | lo) offset, 0 register offset (Rm, unshifted)
//   P : 1 pre/offset, 0 post (post always writes Rn = Rn +/- index)
//   U : add / subtract     W : writeback (pre-index only; !P && W -> interp)
// Two consecutive word accesses at addr / addr+4 into the pair {Rd, Rd+1}; no
// unaligned rotate (raw READ32/WRITE32 in OP_LDRD_STRD_*). Writeback committed
// after the access (SMC-bail = clean re-run), so bail on any Rn/Rd/Rd+1 aliasing
// that would make ordering observable. Odd Rd / Rd >= 14 / pc base -> interp.
void emitDoubleDataTransfer(JitTraceCtx& ctx, u32 op)
{
	const bool P     = (op >> 24) & 1;
	const bool U     = (op >> 23) & 1;
	const bool I     = (op >> 22) & 1;
	const bool W     = (op >> 21) & 1;
	const bool store = (op >> 5) & 1;
	const u8   rn    = (op >> 16) & 0xF;
	const u8   rd    = (op >> 12) & 0xF;
	const u8   rm    = op & 0xF;
	const bool writeback = (!P) || W;

	if (!P && W)                                  { ctx.endBlock = true; return; }
	if (rd & 1)                                   { ctx.endBlock = true; return; }  // Rd even
	if (rd >= 14)                                 { ctx.endBlock = true; return; }  // Rd+1 == pc / Rd == pc
	if (rn == 15)                                 { ctx.endBlock = true; return; }  // pc base -> interp
	if (!I && rm == 15)                           { ctx.endBlock = true; return; }
	if (writeback && (rn == rd || rn == rd + 1))  { ctx.endBlock = true; return; }
	if (!I && (rm == rd || rm == rd + 1))         { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRn = ctx.readReg(rn, lockedMask);
	u8 hRm = 0;
	if (!I) hRm = ctx.readReg(rm, lockedMask);
	const s32 soff = U ? (s32)(((op >> 4) & 0xF0) | (op & 0xF))
	                   : -(s32)(((op >> 4) & 0xF0) | (op & 0xF));

	// EA -> slot 96 ; writeback value (Rn +/- index) -> slot 104
	if (P) {
		if      (I) *p++ = PPC_ADDI(PPC_R11, hRn, soff);
		else if (U) *p++ = PPC_ADD (PPC_R11, hRn, hRm);
		else        *p++ = PPC_SUBF(PPC_R11, hRm, hRn);
		*p++ = PPC_STW(PPC_R11, 1, 96);
		if (writeback) *p++ = PPC_STW(PPC_R11, 1, 104);
	} else {
		*p++ = PPC_STW(hRn, 1, 96);                          // EA = Rn (post-index)
		if      (I) *p++ = PPC_ADDI(PPC_R11, hRn, soff);
		else if (U) *p++ = PPC_ADD (PPC_R11, hRn, hRm);
		else        *p++ = PPC_SUBF(PPC_R11, hRm, hRn);
		*p++ = PPC_STW(PPC_R11, 1, 104);
	}

	ctx.emitMemPrologue();

	if (store) {
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		ctx.emitSmcCheckAndBail(PPC_R12);
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		ctx.emitSlowStore(PPC_R12, ctx.hostRegFor(rd), 4);
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		*p++ = PPC_ADDI(PPC_R12, PPC_R12, 4);
		ctx.emitSlowStore(PPC_R12, ctx.hostRegFor(rd + 1), 4);
		ctx.emitMemEpilogue();
		if (writeback) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);
	} else {
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		ctx.emitSlowLoad(PPC_R10, PPC_R12, 4, false);
		*p++ = PPC_STW(PPC_R10, 1, 100);                     // stash word 0
		*p++ = PPC_LWZ(PPC_R12, 1, 96);
		*p++ = PPC_ADDI(PPC_R12, PPC_R12, 4);
		ctx.emitSlowLoad(PPC_R10, PPC_R12, 4, false);        // word 1 -> R10
		ctx.emitMemEpilogue();
		*p++ = PPC_OR(ctx.hostRegFor(rd + 1), PPC_R10, PPC_R10);   // Rd+1
		*p++ = PPC_LWZ(ctx.hostRegFor(rd), 1, 100);                // Rd
		if (writeback) *p++ = PPC_LWZ(ctx.hostRegFor(rn), 1, 104);
	}
}

// --------------------------------------------- Q sticky flag helper (B7b)
// CPSR.Q is conventional bit 27 (== IBM/rlwinm bit 4) of the packed CPSR word.
// It is sticky -- only ever set, never cleared here -- so `if (ovfReg bit31)
// Q = 1`. ovfReg holds the saturation/overflow condition as 0/1 in bit 31.
// Emitted as a forward-skip so Q is untouched when there was no overflow.
void emitStickyQ(JitTraceCtx& ctx, u8 ovfReg)
{
	u32*& p = ctx.emitPtr;
	ctx.ensureFlagsLoaded();
	*p++ = PPC_CMPWI(0, ovfReg, 0);
	u32* skip = p++;                                    // BEQ -> no set
	*p++ = PPC_LI(PPC_R8, 1);
	*p++ = PPC_RLWIMI(PPC_REG_FLAGS, PPC_R8, 27, 4, 4); // FLAGS bit 4 (IBM) = CPSR bit 27
	*skip = PPC_BEQ((u32)((p - skip) * 4));
	ctx.flagsDirty = true;
}

// Saturate hRes in place to 0x7FFFFFFF / 0x80000000 by the sign of the raw
// result: 0x80000000 + (hRes >> 31 arithmetically) == the interpreter's
// `0x80000000 - BIT31(res)`. Clobbers R8, R11.
void emitSaturate(u32*& p, u8 hRes)
{
	*p++ = PPC_SRAWI(PPC_R8, hRes, 31);                 // 0 or 0xFFFFFFFF
	*p++ = PPC_LIS(PPC_R11, 0x8000);                    // 0x80000000
	*p++ = PPC_ADD(hRes, PPC_R8, PPC_R11);              // 0x80000000 + (0 | -1)
}

// ----------------------------------------- QADD / QSUB / QDADD / QDSUB (B7b)
// cond 0001 0 D S 0 Rn Rd 0000 0101 Rm   (bits 22..21 = D:S select the four)
//   QADD  Rd = sat(Rn + Rm)         QSUB  Rd = sat(Rm - Rn)
//   QDADD Rd = sat(sat(Rn<<1) + Rm) QDSUB Rd = sat(Rm - sat(Rn<<1))
// Note the operand order: Rn = bits 19..16, Rm = bits 3..0, and QSUB/QDSUB
// compute Rm - (Rn term), not the other way. Q (CPSR bit 27) is set sticky on
// any saturation, including the QD* doubling step. PPC add/subf with OE give
// XER[OV] == the ARM signed overflow/underflow the interpreter's
// SIGNED_OVERFLOW / SIGNED_UNDERFLOW compute. cond == AL only; Rd == 15 (a
// non-interworking word-aligned PC write) -> interp.
void emitQArith(JitTraceCtx& ctx, u32 op, u8 cond)
{
	const bool predicated = (cond != COND_AL);
	const bool doubled = (op >> 22) & 1;
	const bool isSub   = (op >> 21) & 1;
	const u8   rn = (op >> 16) & 0xF;
	const u8   rd = (op >> 12) & 0xF;
	const u8   rm = op & 0xF;
	if (rn == 15 || rd == 15 || rm == 15) { ctx.endBlock = true; return; }

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRn = ctx.readReg(rn, lockedMask);
	const u8 hRm = ctx.readReg(rm, lockedMask);
	const u8 hRd = ctx.writeReg(rd, !predicated, lockedMask);
	ctx.ensureFlagsLoaded();

	u32* skip = predicated ? ctx.emitCondSkip(cond) : nullptr;

	u8 term = hRn;                                      // the Rn-side addend/subtrahend
	if (doubled) {
		// R12 = Rn << 1 ; saturate + Q if the sign changed
		*p++ = PPC_RLWINM(PPC_R12, hRn, 1, 0, 30);
		*p++ = PPC_XOR(PPC_R11, hRn, PPC_R12);
		*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 1, 31, 31); // sign-differs (0/1)
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		u32* noDbl = p++;                               // BEQ -> no doubling saturation
		emitSaturate(p, PPC_R12);
		*p++ = PPC_LI(PPC_R8, 1);
		*p++ = PPC_RLWIMI(PPC_REG_FLAGS, PPC_R8, 27, 4, 4);
		ctx.flagsDirty = true;
		*noDbl = PPC_BEQ((u32)((p - noDbl) * 4));
		term = PPC_R12;
	}

	if (isSub) *p++ = PPC_SUBFCO(hRd, term, hRm);       // Rm - term
	else       *p++ = PPC_ADDCO (hRd, hRm, term);       // Rm + term
	*p++ = PPC_MFXER(PPC_R8);
	*p++ = PPC_RLWINM(PPC_R11, PPC_R8, 2, 31, 31);      // XER[OV] -> 0/1

	// on overflow: replace hRd with the saturated value AND set Q
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	u32* noSat = p++;                                   // BEQ -> keep hRd, Q untouched
	emitSaturate(p, hRd);
	*p++ = PPC_LI(PPC_R8, 1);
	*p++ = PPC_RLWIMI(PPC_REG_FLAGS, PPC_R8, 27, 4, 4);
	*noSat = PPC_BEQ((u32)((p - noSat) * 4));
	ctx.flagsDirty = true;
	if (skip) JitTraceCtx::aimSkip(skip, p);
}

// ---------------- sign-extended half of a register -> dst (B7b DSP muls) ----
inline void emitSHalf(u32*& p, u8 dst, u8 src, bool high)
{
	if (high) *p++ = PPC_SRAWI(dst, src, 16);           // HWORD: (s32)src >> 16
	else      *p++ = PPC_EXTSH(dst, src);               // LWORD: sign-extend low 16
}

// ------------------------ SMUL / SMLA / SMLAL / SMULW / SMLAW  <x><y>  (B7b)
// The ARMv5TE signed 16-bit-halfword multiply family. Encoding (bits 27..20):
//   0x10 SMLA<x><y>   Rd16 = half_x(Rm) * half_y(Rs) + Ra12          Q on ovf
//   0x12 SMLAW<y> / SMULW<y>  (bit5): Rd16 = (half_y(Rs) * Rm) >> 16 (+Ra12)
//   0x14 SMLAL<x><y>  {Rd16:Ra12} += sign_ext_64(half_x(Rm) * half_y(Rs))
//   0x16 SMUL<x><y>   Rd16 = half_x(Rm) * half_y(Rs)
//   x = bit5 (Rm half), y = bit6 (Rs half); 0 = low ("B"), 1 = high ("T").
// half*half fits in 32 bits so PPC mullw's low word is the exact product; the
// SM*W forms need the 48-bit product (mullw + mulhw) shifted right 16. The
// SMLAL accumulate is the full 64-bit add of the sign-extended product, as
// OP_SMLAL_* does.
// cond == AL only; any pc operand / ARM-unpredictable RdHi==RdLo / Rm-aliases-
// Rd(Lo|Hi) -> interp.
void emitDspMul(JitTraceCtx& ctx, u32 op)
{
	const u8   kind = (u8)((op >> 21) & 3);   // 0 SMLA, 1 SMLAW/SMULW, 2 SMLAL, 3 SMUL
	const bool xHigh = (op >> 5) & 1;
	const bool yHigh = (op >> 6) & 1;
	const u8   rm = op & 0xF;                 // bits 3..0
	const u8   rs = (op >> 8) & 0xF;          // bits 11..8
	const u8   ra = (op >> 12) & 0xF;         // bits 15..12  (accumulator / RdLo)
	const u8   rd = (op >> 16) & 0xF;         // bits 19..16  (result / RdHi)
	const bool wide  = (kind == 1);           // SMLAW / SMULW : Rs half * full Rm >> 16
	const bool accW  = wide && !((op >> 5) & 1);   // SMLAW (bit5 == 0) vs SMULW (bit5 == 1)

	if (rm == 15 || rs == 15 || rd == 15) { ctx.endBlock = true; return; }
	const bool hasAcc = (kind == 0) || (kind == 2) || (wide && accW);
	if (hasAcc && ra == 15) { ctx.endBlock = true; return; }
	if (kind == 2) {                          // SMLAL<x><y>
		if (ra == rd || rm == ra || rm == rd) { ctx.endBlock = true; return; }
	}

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	u32 lockedMask = 0;

	const u8 hRm = ctx.readReg(rm, lockedMask);
	const u8 hRs = ctx.readReg(rs, lockedMask);

	if (wide) {
		// tmp = (half_y(Rs) * (s32)Rm) >> 16   -> R11
		emitSHalf(p, PPC_R10, hRs, yHigh);
		*p++ = PPC_MULLW(PPC_R11, PPC_R10, hRm);        // lo 32
		*p++ = PPC_MULHW(PPC_R12, PPC_R10, hRm);        // hi 32 (signed)
		*p++ = PPC_RLWINM(PPC_R11, PPC_R11, 16, 16, 31); // lo >>u 16
		*p++ = PPC_RLWIMI(PPC_R11, PPC_R12, 16, 0, 15);  // | (hi << 16)  -> {hi:lo} >> 16
		if (accW) {                                     // SMLAW: + Ra, Q on signed ovf
			const u8 hRa = ctx.readReg(ra, lockedMask);
			const u8 hRd = ctx.writeReg(rd, true, lockedMask);
			*p++ = PPC_ADDCO(hRd, PPC_R11, hRa);
			*p++ = PPC_MFXER(PPC_R8);
			*p++ = PPC_RLWINM(PPC_R8, PPC_R8, 2, 31, 31);
			emitStickyQ(ctx, PPC_R8);
		} else {                                        // SMULW: just the shifted product
			const u8 hRd = ctx.writeReg(rd, true, lockedMask);
			*p++ = PPC_OR(hRd, PPC_R11, PPC_R11);
		}
		return;
	}

	// half_x(Rm) * half_y(Rs) -> R12  (fits in 32 bits)
	emitSHalf(p, PPC_R11, hRm, xHigh);
	emitSHalf(p, PPC_R12, hRs, yHigh);
	*p++ = PPC_MULLW(PPC_R12, PPC_R11, PPC_R12);        // tmp (32-bit)

	if (kind == 3) {                                    // SMUL<x><y>
		const u8 hRd = ctx.writeReg(rd, true, lockedMask);
		*p++ = PPC_OR(hRd, PPC_R12, PPC_R12);
		return;
	}
	if (kind == 0) {                                    // SMLA<x><y> : + Ra, Q on ovf
		const u8 hRa = ctx.readReg(ra, lockedMask);
		const u8 hRd = ctx.writeReg(rd, true, lockedMask);
		*p++ = PPC_ADDCO(hRd, PPC_R12, hRa);
		*p++ = PPC_MFXER(PPC_R8);
		*p++ = PPC_RLWINM(PPC_R8, PPC_R8, 2, 31, 31);
		emitStickyQ(ctx, PPC_R8);
		return;
	}

	// kind == 2 : SMLAL<x><y> -- 64-bit accumulate, no flags
	//   {RdHi:RdLo} += sign_ext_64(tmp) : RdLo += tmp (CA) ; RdHi += sign(tmp) + CA
	// XER[CA] re-primed via MFXER + ADDIC as in emitMultiply's UMLAL/SMLAL accumulate.
	*p++ = PPC_SRAWI(PPC_R11, PPC_R12, 31);             // R11 = (tmp < 0 ? -1 : 0)
	const u8 hLo = ctx.writeReg(ra, false, lockedMask); // needs old RdLo
	const u8 hHi = ctx.writeReg(rd, false, lockedMask); // needs old RdHi
	*p++ = PPC_ADDCO(hLo, PPC_R12, hLo);                // RdLo += tmp ; XER[CA]
	*p++ = PPC_MFXER(PPC_R10);
	*p++ = PPC_RLWINM(PPC_R10, PPC_R10, 3, 31, 31);     // R10 = CA (0/1)
	*p++ = PPC_ADDIC(PPC_R10, PPC_R10, -1);             // XER[CA] = R10
	*p++ = PPC_ADDEO(hHi, PPC_R11, hHi);                // RdHi += sign(tmp) + CA
}

} // namespace

// MCR p15, 0, Rd, c7, c0, 4 -- wait for interrupt, the ARM9's idle halt (HG
// runs it ~420 times a frame). armcp15_moveARM2CP() -> CP15wait4IRQ() inline:
// refused (nop) in USR mode; first run sets waitIRQ, wirq and IME and repeats
// the instruction; the re-run after the wake-up IRQ (waitIRQ cleared, wirq
// still set) clears wirq and falls through. The halting paths exit back to the
// dispatcher with PC = this instruction, as jitInterpFallback() does whenever
// waitIRQ is set; the other two keep compiling. OP_MCR costs 2.
static void emitWaitForIrq(JitTraceCtx& ctx)
{
	ctx.ensureArena();
	ctx.ensureFlagsLoaded();
	u32*& p = ctx.emitPtr;
	const u32 wa = (u32)(uintptr_t)&NDS_ARM9.waitIRQ;
	const s32 dWirq = (s32)(offsetof(armcpu_t, wirq) - offsetof(armcpu_t, waitIRQ));
	const u32 ime = (u32)(uintptr_t)&MMU.reg_IME[ARMCPU_ARM9];
	const s32 imeLo = (s32)(s16)(ime & 0xFFFF);

	*p++ = PPC_RLWINM(PPC_R8, PPC_REG_FLAGS, 0, 27, 31);    // CPSR.mode
	*p++ = PPC_CMPWI(0, PPC_R8, 0x10);
	u32* usr = p++;                                          // beq: USR, refused
	emitLoadImm32(p, PPC_R10, wa);
	*p++ = PPC_LWZ(PPC_R11, PPC_R10, dWirq);
	*p++ = PPC_CMPWI(0, PPC_R11, 0);
	u32* first = p++;                                        // beq: first run
	*p++ = PPC_LWZ(PPC_R12, PPC_R10, 0);                     // waitIRQ
	*p++ = PPC_CMPWI(0, PPC_R12, 0);
	u32* wait = p++;                                         // bne: still halted, repeat
	*p++ = PPC_STW(PPC_R12, PPC_R10, dWirq);                 // woken: wirq = 0
	u32* done = p++;                                         // b: fall through

	*first = PPC_BEQ((u32)((p - first) * 4));
	*p++ = PPC_LI(PPC_R12, 1);
	*p++ = PPC_STW(PPC_R12, PPC_R10, 0);                     // waitIRQ = 1
	*p++ = PPC_STW(PPC_R12, PPC_R10, dWirq);                 // wirq = 1
	*p++ = PPC_LIS(PPC_R11, (ime - imeLo) >> 16);
	*p++ = PPC_STW(PPC_R12, PPC_R11, imeLo);                 // IME = 1
	*wait = PPC_BNE((u32)((p - wait) * 4));
	ctx.emitAddCycles(ctx.cyclesAccum + ctx.cpu.cyclesForArm(0xEE070F90u));
	ctx.emitResultMetadata(ctx.instrCount + 1, 0);
	emitLoadImm32(p, PPC_R4, ctx.currentPC);
	{ s32 o = (s32)((u8*)ctx.cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }

	*usr  = PPC_BEQ((u32)((p - usr) * 4));
	*done = PPC_B((u32)((p - done) * 4));
}

// ARM7 SWI under the built-in HLE BIOS (swi_tab == ARM7_swi_tab; the ARM7's
// intVector is always 0, so OP_SWI(_THUMB) never takes the exception path):
// the hot ones compiled in place instead of through the interpreter fallback.
// The HLE handler returns 1 for all of them and OP_SWI adds 3 (cost 4).
//   0x1A/0x1B/0x1C  R0 = table[R0] (getSineTab / getPitchTab / getVolumeTab);
//                   an out-of-range index takes the fallback, which leaves R0
//                   and prints, exactly as before.
//   0x06 Halt       wait4IRQ(): first run sets waitIRQ and wirq and repeats the
//                   SWI; the re-run after the wake-up IRQ (waitIRQ cleared,
//                   wirq still set) clears wirq and falls through. The halting
//                   paths exit to the dispatcher with PC = the SWI, as
//                   jitInterpFallback() does whenever waitIRQ is set.
// Returns false for anything else (the caller refuses it -> fallback).
bool jitEmitArm7Swi(JitTraceCtx& ctx, u32 opcode, u32 swinum)
{
	if (ctx.cpu.isaLevel >= 5 || NDS_ARM7.swi_tab != ARM7_swi_tab || swinum >= 0x20) return false;
	u32 n = 0, sz = 0;
	const void* tab = (swinum == 0x06) ? nullptr : bios_arm7SwiTable(swinum, &n, &sz);
	if (swinum != 0x06 && !tab) return false;

	ctx.ensureArena();
	u32*& p = ctx.emitPtr;
	const u32 cost = 4;
	if (tab) {
		u32 lockedMask = 0;
		const u8 hR0 = ctx.writeReg(0, false, lockedMask);
		*p++ = PPC_CMPLI(0, hR0, n);
		u32* slow = p++;                                     // bge: out of range
		emitLoadImm32(p, PPC_R12, (u32)(uintptr_t)tab);
		if (sz == 2) {
			*p++ = PPC_RLWINM(PPC_R11, hR0, 1, 0, 30);
			*p++ = PPC_LHZX(hR0, PPC_R12, PPC_R11);
		} else {
			*p++ = PPC_LBZX(hR0, PPC_R12, hR0);
		}
		u32* done = p++;
		*slow = PPC_BGE((u32)((p - slow) * 4));
		ctx.emitInterpFallback(opcode);                      // never exits (PC unchanged)
		*p++ = PPC_ADDI(PPC_R3, PPC_R3, -(s32)cost);         // its 4 cycles are in cyclesAccum below
		*done = PPC_B((u32)((p - done) * 4));
	} else {
		const u32 wa = (u32)(uintptr_t)&NDS_ARM7.waitIRQ;
		const s32 dWirq = (s32)(offsetof(armcpu_t, wirq) - offsetof(armcpu_t, waitIRQ));
		emitLoadImm32(p, PPC_R10, wa);
		*p++ = PPC_LWZ(PPC_R11, PPC_R10, dWirq);
		*p++ = PPC_CMPWI(0, PPC_R11, 0);
		u32* first = p++;                                    // beq: first run
		*p++ = PPC_LWZ(PPC_R12, PPC_R10, 0);                 // waitIRQ
		*p++ = PPC_CMPWI(0, PPC_R12, 0);
		u32* wait = p++;                                     // bne: still halted, repeat
		*p++ = PPC_STW(PPC_R12, PPC_R10, dWirq);             // woken: wirq = 0
		u32* done = p++;                                     // b: fall through

		*first = PPC_BEQ((u32)((p - first) * 4));
		*p++ = PPC_LI(PPC_R12, 1);
		*p++ = PPC_STW(PPC_R12, PPC_R10, 0);                 // waitIRQ = 1
		*p++ = PPC_STW(PPC_R12, PPC_R10, dWirq);             // wirq = 1
		*wait = PPC_BNE((u32)((p - wait) * 4));
		ctx.emitAddCycles(ctx.cyclesAccum + cost);
		ctx.emitResultMetadata(ctx.instrCount + 1, 0);
		emitLoadImm32(p, PPC_R4, ctx.currentPC);
		{ s32 o = (s32)((u8*)ctx.cache.linkerReturnAddress - (u8*)p); *p++ = PPC_B(o); }

		*done = PPC_B((u32)((p - done) * 4));
	}
	// the scanner adds the profile's per-opcode cost after this returns
	ctx.cyclesAccum += cost - (ctx.thumbMode ? ctx.cpu.cyclesForThumb((u16)opcode) : ctx.cpu.cyclesForArm(opcode));
	return true;
}

void jitArmEmitOne(JitTraceCtx& ctx, u32 op)
{
	const u8 cond = (u8)(op >> 28);
	const bool v5 = (ctx.cpu.isaLevel >= 5);   // ARMv5TE (ARM9); false on ARM7 (ARMv4T)

	if (cond == COND_NV) {
		// ARMv5 unconditional-extension space. Only BLX imm actually executes
		// (DeSmuME: cond == 0xF passes TEST_COND only for CODE == 5 == the 101
		// branch group); PLD is a hint -> emit nothing, block keeps compiling;
		// CPS / SETEND / RFE / SRS / coprocessor-double -> interpreter. On ARMv4T
		// the whole NV space is UNDEFINED -> interpreter.
		if (!v5) { ctx.endBlock = true; return; }
		if ((op & 0x0E000000u) == 0x0A000000u) { emitBlxImm(ctx, op); return; }
		if ((op & 0x0D70F000u) == 0x0550F000u) return;                 // PLD (nop)
		ctx.endBlock = true;
		return;
	}

	// MCR p15, 0, Rd, c7, CRm, op2 -- the ARM9's cache / write-buffer
	// maintenance ops. DeSmuME models no caches, so armcp15_moveARM2CP()
	// ignores all of them except c7,c0,4 (wait for interrupt, emitWaitForIrq()):
	// emit nothing and let the block keep compiling (cost 2, arm9_cyclesForArm).
	// Everything else in coprocessor space ends the block / goes through the
	// fallback.
	if (v5 && cond == COND_AL && (op & 0x0FFF0F10u) == 0x0E070F10u) {
		if ((op & 0x0Fu) == 0 && ((op >> 5) & 7) == 4) emitWaitForIrq(ctx);
		return;
	}

	// MRC p15, 0, Rd, c9, c1, {0,1} -- read the DTCM / ITCM region register (the
	// libnds IRQ dispatcher does this on every IRQ). armcp15_moveCP2ARM() returns
	// the stored register (0 in USR mode, where it refuses); every write to it
	// (MCR c9,c1 -- cp15.cpp) flushes jitCacheArm9, so the value is baked at
	// compile time. OP_MRC costs 4 (arm9_cyclesForArm).
	if (v5 && cond == COND_AL && (op & 0x0FFF0FDFu) == 0x0E190F11u && ((op >> 12) & 0xF) != 15 &&
	    NDS_ARM9.coproc[15]) {
		const armcp15_t* cp = (const armcp15_t*)NDS_ARM9.coproc[15];
		const u32 val = ((op >> 5) & 1) ? cp->ITCMRegion : cp->DTCMRegion;
		ctx.ensureArena();
		u32*& p = ctx.emitPtr;
		u32 lockedMask = 0;
		const u8 hRd = ctx.writeReg((op >> 12) & 0xF, true, lockedMask);
		emitLoadImm32(p, hRd, val);
		if (val) {
			ctx.ensureFlagsLoaded();
			*p++ = PPC_RLWINM(PPC_R8, PPC_REG_FLAGS, 0, 27, 31);    // CPSR.mode
			*p++ = PPC_CMPWI(0, PPC_R8, 0x10);                     // USR -> 0
			*p++ = PPC_BNE(8);
			*p++ = PPC_LI(hRd, 0);
		}
		return;
	}

	// B / BL : bits 27..25 == 101
	if ((op & 0x0E000000u) == 0x0A000000u) { emitBranch(ctx, op, cond); return; }

	// Extra load/store (LDRH/STRH/LDRSB/LDRSH) + LDRD/STRD: bits 27..25 == 000,
	// bit7 & bit4 set, bits 6..5 != 00 (00 = multiply / SWP). LDRD/STRD is the
	// bit20 == 0 && bits6..5 >= 10 corner (B7); the rest is B3b.
	if ((op & 0x0E000000u) == 0 && (op & 0x90u) == 0x90u && (op & 0x60u) != 0) {
		if (((op >> 20) & 1) == 0 && ((op >> 5) & 3) >= 2) {
			if (cond != COND_AL || !v5) { ctx.endBlock = true; return; }   // LDRD/STRD: AL, ARMv5E
			emitDoubleDataTransfer(ctx, op);
		}
		else                             emitExtraDataTransfer(ctx, op, cond);
		return;
	}

	// Miscellaneous (B6/B7/B7b): BX / BLX reg, SWP / SWPB, MRS, MSR, CLZ, the
	// QADD family and the SM* DSP multiplies. All cond == AL only (predicated ->
	// B-later). BKPT still falls through to emitDataProc's testOnly && !S guard.
	if ((op & 0x0FF000F0u) == 0x01600010u) {              // CLZ (B7)
		if (!v5) { ctx.endBlock = true; return; }   // ARMv5 only
		emitClz(ctx, op, cond);
		return;
	}
	if ((op & 0x0F900FF0u) == 0x01000050u) {              // QADD / QSUB / QDADD / QDSUB (B7b)
		if (!v5) { ctx.endBlock = true; return; }   // ARMv5TE only
		emitQArith(ctx, op, cond);
		return;
	}
	if ((op & 0x0F900090u) == 0x01000080u) {              // SM{UL,LA,LAL,ULW,LAW}<x><y> (B7b)
		if (cond != COND_AL || !v5) { ctx.endBlock = true; return; }   // ARMv5TE only
		emitDspMul(ctx, op);
		return;
	}
	if ((op & 0x0FFFFFD0u) == 0x012FFF10u) {              // BX (0x..1) / BLX (0x..3) reg
		const bool isBlx = (op & 0x20u) != 0;
		if (isBlx && !v5) { ctx.endBlock = true; return; }   // BLX reg: ARMv5 only
		// Predicated: `BXcc lr` (the conditional return) gets the taken-exit +
		// cond-false fall-through path on EITHER core -- nothing in
		// emitBranchExchange()'s guarded-dispatch mechanism (emitCondSkip /
		// dynamic exit / CPSR.T bit-0 interworking) is ARMv5-specific;
		// predicated execution applies to every ARM instruction back to
		// ARMv4T. Other predicated BX (polymorphic Rm) and all predicated BLX
		// still bail (isBlx is genuinely ARMv5-only via the check above).
		if (cond != COND_AL && (isBlx || (op & 0xF) != 14)) { ctx.endBlock = true; return; }
		emitBranchExchange(ctx, op, isBlx, cond);
		return;
	}
	if ((op & 0x0FB00FF0u) == 0x01000090u) {              // SWP / SWPB
		if (cond != COND_AL) { ctx.endBlock = true; return; }
		emitSwap(ctx, op);
		return;
	}
	if ((op & 0x0FBF0FFFu) == 0x010F0000u) {              // MRS Rd, CPSR/SPSR
		emitMrs(ctx, op, cond);
		return;
	}
	if ((op & 0x0FB0FFF0u) == 0x0120F000u ||              // MSR CPSR/SPSR, register
	    (op & 0x0FB0F000u) == 0x0320F000u) {              // MSR CPSR/SPSR, immediate
		if (cond != COND_AL) { ctx.endBlock = true; return; }
		emitMsr(ctx, op, (op & 0x02000000u) != 0);
		return;
	}

	// Multiply / multiply-long : bits 27..23 == 0000x, bits 7..4 == 1001
	// (short MUL/MLA: 27..22 == 000000 ; long: 27..23 == 00001). SWP is 27..23
	// == 00010 and handled just above.
	if ((op & 0x0FC000F0u) == 0x00000090u || (op & 0x0F8000F0u) == 0x00800090u) {
		emitMultiply(ctx, op, cond);
		return;
	}

	// Data-processing : bits 27..26 == 00 (bit 25 selects imm vs register op2)
	if ((op & 0x0C000000u) == 0x00000000u) { emitDataProc(ctx, op, cond); return; }

	// LDR / STR single data transfer : bits 27..26 == 01
	if ((op & 0x0C000000u) == 0x04000000u) {
		emitSingleDataTransfer(ctx, op, cond);
		return;
	}

	// LDM / STM block data transfer : bits 27..25 == 100
	if ((op & 0x0E000000u) == 0x08000000u) {
		emitBlockDataTransfer(ctx, op, cond);
		return;
	}

	// SWI (ARM7, cond == AL): jitEmitArm7Swi()
	if ((op & 0x0F000000u) == 0x0F000000u && cond == COND_AL && jitEmitArm7Swi(ctx, op, (op >> 16) & 0xFF))
		return;

	ctx.endBlock = true;   // everything else -> interpreter (later B-groups)
}

#endif // DIIS_JIT
