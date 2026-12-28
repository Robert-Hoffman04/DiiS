/*  Copyright (C) 2012 DeSmuMEWii team

    This file is part of DeSmuMEWii

    DeSmuMEWii is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DeSmuMEWii is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DeSmuMEWii; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

// roadmap #20 (GBA compat), §12.3 step 6: real GBA BIOS SWI table
// (function-level HLE), superseding step 5.5's `swi_tab = NULL` safety net
// now that there's real behaviour to dispatch to instead of a trap.
//
// Most of the "unit ops" here (division, CpuSet/CpuFastSet, BitUnPack, the
// LZ77/RL/Huffman decompressors, the Diff filters, Sqrt, the wait4IRQ-style
// Halt/IntrWait park) are near-verbatim duplicates of the equivalent
// functions in bios.cpp, which are themselves VBA-derived and already
// route every memory access through _MMU_read/write<PROCNUM> -- MMU.isGBA-
// aware since step 4. They're fixed to ARMCPU_ARM7 here (not templated --
// GBA mode never runs on ARM9) and get the small number of GBA-specific
// constants substituted in (SoundBias's register, IntrWait's flag address).
// Duplicated on purpose, not shared by extern, matching the convention this
// plan already used for the JIT's per-profile cycle tables (step 5) --
// keep in sync (or extract) if either file's copy ever changes.
//
// Cross-referenced against mGBA's src/gba/hle-bios.s (MPL 2.0, (c) 2013-
// 2015 Jeffrey Pfau) while designing this file. That file's assembled
// binary isn't usable as a drop-in
// replacement here (several of its SWIs, including Div/Sqrt/ArcTan/LZ77,
// are stubs that depend on an mGBA-internal-only hook and would silently
// leave registers unmodified if executed by a different interpreter). Its
// real, self-contained implementations (SoftReset, Halt, IntrWait/
// VBlankIntrWait, CpuSet, CpuFastSet) and its SWI table ordering were used
// only as a hardware-accuracy reference, not copied.

#include <string.h>
#include <math.h>
#include "armcpu.h"
#include "bios_gba.h"
#include "MMU.h"
#include "gba_ppu.h"
#include "gba_irq.h"
#include "gba_timing.h"
#include "debug.h"
#include "NDSSystem.h"
#ifdef DIIS_JIT
#include "jit/jit.h"
#endif

#define cpu (&NDS_ARM7)

// ----------------------------------------------------------------------
// What a call costs (gba_timing.h). Each handler does its work at once and adds up here the cycles the
// BIOS's own code takes: its accesses by where they go (from the BIOS: no prefetch, no N - S), and a constant
// for the other instructions of each path. Counted from the BIOS and checked against mGBA running it
// (tools/gba-refcheck/biostime.c); mGBA's own replacement for the BIOS lets half of the calls end at once.
// The frame of a call that is not over when the PPU, a timer or an IRQ has its turn: biosEnter().
// ----------------------------------------------------------------------
static u32 s_cost;
static inline u32 ldCost(u32 a, u32 size) { return gbaTiming.data[0][size >> 1][0][(a >> 24) & 15]; }
static inline u32 stCost(u32 a, u32 size) { return gbaTiming.data[1][size >> 1][0][(a >> 24) & 15]; }
static inline u8   rd8 (u32 a)        { s_cost += ldCost(a, 1); return _MMU_read08<ARMCPU_ARM7>(a); }
static inline u16  rd16(u32 a)        { s_cost += ldCost(a, 2); return _MMU_read16<ARMCPU_ARM7>(a); }
static inline u32  rd32(u32 a)        { s_cost += ldCost(a, 4); return _MMU_read32<ARMCPU_ARM7>(a); }
static inline void wr8 (u32 a, u8  v) { s_cost += stCost(a, 1); _MMU_write08<ARMCPU_ARM7>(a, v); }
static inline void wr16(u32 a, u16 v) { s_cost += stCost(a, 2); _MMU_write16<ARMCPU_ARM7>(a, v); }
static inline void wr32(u32 a, u32 v) { s_cost += stCost(a, 4); _MMU_write32<ARMCPU_ARM7>(a, v); }

// The SWI itself, the BIOS's dispatcher, which reads the call's number behind the return address, and the way back.
static u32 callCost()
{
	const u32 r = (cpu->instruct_adr >> 24) & 15, t = cpu->CPSR.bits.T;
	return 48 + gbaTiming.fetch[t][r] + (gbaTiming.data[0][0][0][r] - 2) + (gbaTiming.branch[t][r] - 2);
}

// ----------------------------------------------------------------------
// Unimplemented-SWI logger. Same shape as bios.cpp's bios_nop() -- logs
// once per call rather than silently doing nothing, so a game relying on
// one of these (the Sound driver family) shows up in sd:/*.log instead of just
// misbehaving quietly.
// ----------------------------------------------------------------------
static u32 gba_nop()
{
	LOG("SWI: ARM7(GBA) unimplemented BIOS function %02X used. R0:%08X, R1:%08X, R2:%08X\n",
		(cpu->instruction) & 0x1F, cpu->R[0], cpu->R[1], cpu->R[2]);
	return 3;
}

// ----------------------------------------------------------------------
// 0x00 SoftReset
// ----------------------------------------------------------------------
static u32 gba_SoftReset()
{
	// GBATEK: 0 = back to the cartridge, anything else = to EWRAM (a multiboot program sets it).
	u8 bootFlag = _MMU_read08<ARMCPU_ARM7>(0x03007FFA);

	// GBATEK: SoftReset clears the top 0x200 bytes of IWRAM
	// (0x03007E00-0x03007FFF and mirrors) -- the stack/BIOS-flag region,
	// not all of IWRAM.
	for (u32 a = 0x03007E00; a < 0x03008000; a++)
		_MMU_write08<ARMCPU_ARM7>(a, 0);

	armcpu_switchMode(cpu, SYS);
	for (int i = 0; i < 15; i++)
		cpu->R[i] = 0;
	cpu->R13_usr = cpu->R[13] = 0x03007F00;
	cpu->R14_usr = cpu->R[14] = 0;
	cpu->R13_irq = 0x03007FA0;
	cpu->R14_irq = 0;
	cpu->R13_svc = 0x03007FE0;
	cpu->R14_svc = 0;
	cpu->waitIRQ = FALSE;
	cpu->wirq = FALSE;
	cpu->CPSR.bits.T = 0;
	cpu->CPSR.bits.I = 0;
	cpu->CPSR.bits.F = 0;
	cpu->changeCPSR();

	// Manually re-prime the fetch pipeline (matching bios.cpp's wait4IRQ
	// convention) rather than calling armcpu_init()/armcpu_prefetch() --
	// the outer interpreter loop does its own prefetch immediately after
	// this SWI returns, so priming it here too would double-fetch and
	// skip an instruction of the freshly reset code.
	u32 dest = bootFlag ? 0x02000000 : 0x08000000;
	cpu->R[15] = dest + 8;
	cpu->next_instruction = dest;

	return 26;
}

// ----------------------------------------------------------------------
// 0x01 RegisterRamReset
// ----------------------------------------------------------------------
static u32 gba_RegisterRamReset()
{
	u32 flags = cpu->R[0];

	// GBATEK: always forces blank (DISPCNT = 0x0080) whatever R0 says; mGBA does the same. Through the
	// MMU path so the PPU's own DISPCNT write handling (deferred-line barrier, GX dirty state) sees it.
	_MMU_write16<ARMCPU_ARM7>(0x04000000, 0x0080);

	if (flags & 0x01) memset(MMU.GBA_EWRAM,   0, sizeof(MMU.GBA_EWRAM));
	// Preserve the top 0x200 bytes (stack/SoftReset flag region) --
	// matches real hardware's RegisterRamReset, which spares exactly what
	// SoftReset itself would clear/re-read.
	if (flags & 0x02) memset(MMU.GBA_IWRAM,   0, sizeof(MMU.GBA_IWRAM) - 0x200);
#ifdef DIIS_JIT
	// The memsets bypass the gbaJitSmc() write hook: drop compiled code wholesale
	// (an in-block interpreter fallback sees the arena change and exits).
	if (g_jitOn && (flags & 0x03)) jitCacheArm7.flushCache();
#endif
	if (flags & 0x1C) GBA_LAZY_DATA_BARRIER();   // item 13j: deferred scanlines render before the wipe
	if (flags & 0x04) memset(MMU.GBA_PALETTE, 0, sizeof(MMU.GBA_PALETTE));
	if (flags & 0x08) memset(MMU.GBA_VRAM,    0, sizeof(MMU.GBA_VRAM));
	if (flags & 0x10) memset(MMU.GBA_OAM,     0, sizeof(MMU.GBA_OAM));
	if (flags & 0x1C) gbaPpuMarkAllDirty();   // the GX caches only see MMU-path writes
	const u32 io = 0x04000000;
	auto w16 = [&](u32 reg, u16 v) { _MMU_write16<ARMCPU_ARM7>(io + reg, v); };
	if (flags & 0x20)              // serial port
	{
		w16(0x128, 0); w16(0x134, 0x8000); w16(0x12A, 0); w16(0x140, 7);
		for (u32 r = 0x150; r < 0x158; r += 2) w16(r, 0);
	}
	if (flags & 0x40)              // sound
	{
		w16(0x84, 0x80);           // (its registers take no writes while it is off)
		for (u32 r = 0x60; r < 0x84; r += 2) w16(r, 0);
		w16(0x82, 0x8800);         // empties the FIFOs
		w16(0x84, 0);
		w16(0x88, 0x200);
		for (int bank = 0x40; bank >= 0; bank -= 0x40)
		{
			w16(0x84, 0x80); w16(0x70, bank);
			for (u32 r = 0x90; r < 0xA0; r += 2) w16(r, 0);
		}
		w16(0x84, 0);
	}
	if (flags & 0x80)              // the rest: display, DMA, timers, interrupts
	{
		w16(0x04, 0);
		for (u32 r = 0x08; r < 0x56; r += 2)
			if (r != 0x4E) w16(r, r == 0x20 || r == 0x26 || r == 0x30 || r == 0x36 ? 0x100 : 0);
		for (u32 r = 0xB0; r < 0xE0; r += 2) w16(r, 0);
		for (u32 r = 0x100; r < 0x110; r += 2) w16(r, 0);
		w16(0x200, 0); w16(0x202, 0xFFFF); w16(0x204, 0); w16(0x208, 0);
	}

	// The memories are cleared as by CpuFastSet, 8 words a round.
	s_cost += 137;
	static const struct { u8 region; u16 rounds; } area[5] = { { 2, 0x2000 }, { 3, 0x3F0 }, { 5, 0x20 }, { 6, 0xC00 }, { 7, 0x20 } };
	for (int i = 0; i < 5; i++)
		if (flags >> i & 1) s_cost += 64 + area[i].rounds * (5 + stCost(area[i].region << 24, 4) + 7 * gbaTiming.next[area[i].region]);
	s_cost += (flags & 0x20 ? 154 : 0) + (flags & 0x40 ? 203 : 0) + (flags & 0x80 ? 370 : 0);
	return 1;
}

// ----------------------------------------------------------------------
// 0x02 Halt / 0x03 Stop -- share the same wait4IRQ-style interpreter-level
// park bios.cpp's DS Halt/Sleep already use (not a raw-executed spin loop
// reading real MMIO -- HALTCNT/IE/IF aren't mapped for GBA yet either).
// Real Stop additionally halts sound/timers/serial and wakes on a smaller
// interrupt subset; since no interrupt source exists yet regardless
// (§12.3 step 7), that distinction is inert today and both share this
// body -- flagged here rather than silently merged without comment.
// ----------------------------------------------------------------------
static u32 gba_wait4IRQ()
{
	u32 instructAddr = cpu->instruct_adr;
	if (cpu->wirq)
	{
		if (!cpu->waitIRQ)
		{
			cpu->waitIRQ = 0;
			cpu->wirq = 0;
			return 1;
		}
		cpu->R[15] = instructAddr;
		cpu->next_instruction = instructAddr;
		return 1;
	}
	cpu->waitIRQ = 1;
	cpu->wirq = 1;
	cpu->R[15] = instructAddr;
	cpu->next_instruction = instructAddr;
	return 1;
}

// Halt ends when IE & IF is non-zero, whatever IME and CPSR.I say (they only decide whether the
// handler runs), and does not wait at all when it already is.
static u32 gba_Halt()
{
	if (!cpu->wirq && (T1ReadWord(MMU.GBA_IOREG, 0x200) & T1ReadWord(MMU.GBA_IOREG, 0x202))) return 1;
	_MMU_write08<ARMCPU_ARM7>(0x04000301, 0x00); // HALTCNT
	return gba_wait4IRQ();
}

static u32 gba_Stop()
{
	_MMU_write08<ARMCPU_ARM7>(0x04000301, 0x80); // HALTCNT, stop-mode bit
	return gba_wait4IRQ();
}

// ----------------------------------------------------------------------
// 0x04 IntrWait / 0x05 VBlankIntrWait
// ----------------------------------------------------------------------
static u32 gba_IntrWait()
{
	// Real GBA IntrWait flag variable, 0x03007FF8 (confirmed against
	// mGBA's hle-bios.s, which reaches the same byte via the
	// 0x04000000-8 IWRAM-mirror trick -- both decode to the same offset
	// through this codebase's 0x03-bank & 0x7FFF mirroring, step 4).
	const u32 intrFlagAdr = 0x03007FF8;

	_MMU_write32<ARMCPU_ARM7>(0x04000208, 1); // IME=1

	u32 intr = _MMU_read32<ARMCPU_ARM7>(intrFlagAdr);
	u32 intrFlag = (cpu->R[1] & intr);

	if (intrFlag)
	{
		intr ^= intrFlag;
		_MMU_write32<ARMCPU_ARM7>(intrFlagAdr, intr);
		if (cpu->R[0] == 0 && !cpu->wirq) return 1;   // R0 = 0: a flag that was already set will do
		return gba_wait4IRQ();                        // R0 = 1, first pass: drop it and wait for a new one
	}

	u32 instructAddr = cpu->instruct_adr;
	cpu->R[15] = instructAddr;
	cpu->next_instruction = instructAddr;
	cpu->waitIRQ = 1;
	cpu->wirq = 1;

	return 1;
}

static u32 gba_VBlankIntrWait()
{
	cpu->R[0] = 1;
	cpu->R[1] = 1;
	return gba_IntrWait();
}

// ----------------------------------------------------------------------
// 0x06 Div / 0x07 DivArm / 0x08 Sqrt
// ----------------------------------------------------------------------
// a / b as the BIOS does it, bit by bit: b is doubled until it reaches a / 2, then taken off and halved again.
static u32 divLoops(u32 a, u32 b)
{
	u32 n = 0;
	while (b < a >> 1) { b <<= 1; n++; }
	return 5 * (n + 1) + 8 * (n + (b == a >> 1) + 1) - 4;
}
static u32 divCost(s32 num, s32 dnum) { return 13 + (dnum ? divLoops(abs(num), abs(dnum)) : 0); }

static u32 gba_Div()
{
	s32 num  = (s32)cpu->R[0];
	s32 dnum = (s32)cpu->R[1];
	s_cost += divCost(num, dnum);

	if (dnum == 0)     // the BIOS loops for ever unless |num| < 2; mGBA's way out of it
	{
		cpu->R[0] = num < 0 ? (u32)-1 : 1;
		cpu->R[1] = (u32)num;
		cpu->R[3] = 1;
		return 6;
	}
	if (dnum == -1)    // (0x80000000 / -1 overflows)
	{
		cpu->R[0] = 0u - (u32)num;
		cpu->R[1] = 0;
		cpu->R[3] = num < 0 ? 0u - (u32)num : (u32)num;
		return 6;
	}

	s32 res = num / dnum;
	cpu->R[0] = (u32)res;
	cpu->R[1] = (u32)(num % dnum);
	cpu->R[3] = (u32)abs(res);

	return 6;
}

static u32 gba_DivArm()
{
	// DivArm(denom=R0, num=R1) -- same core division as Div, reversed
	// calling convention (kept by real hardware for compatibility with an
	// older ARM software-division routine).
	u32 t = cpu->R[1];
	cpu->R[1] = cpu->R[0];
	cpu->R[0] = t;
	s_cost += 3;
	return gba_Div();
}

// Newton's method from a power of 2.
static u32 sqrtCost(u32 x)
{
	if (!x) return 52;
	u32 c = 13, b = 1;
	for (u32 u = x; u > b; u >>= 1, b <<= 1) c += 6;
	for (;;)
	{
		c += 10 + divLoops(x, b);
		const u32 next = (b + (b ? x / b : 1)) >> 1;
		if (next >= b) return c;
		b = next;
	}
}

static u32 gba_Sqrt()
{
	s_cost += sqrtCost(cpu->R[0]);
	cpu->R[0] = (u32)sqrt((double)(cpu->R[0]));
	return 1;
}

// ----------------------------------------------------------------------
// 0x09 ArcTan / 0x0A ArcTan2. The polynomial, its rounding and the left-over
// R1 / R3 are the BIOS's own (fixture: tools/gba-refcheck/biosmath.s).
// ----------------------------------------------------------------------
static s32 arcTan(s32 tan)
{
	static const u16 k[7] = { 0x390, 0x91C, 0xFB6, 0x16AA, 0x2081, 0x3651, 0xA2F9 };
	const u32 mag = tan < 0 ? ~tan : tan;                  // its bytes are what the first and the last multiplication take
	s_cost += 49 + 2 * (mag < 0x100 ? 1 : mag < 0x10000 ? 2 : mag < 0x1000000 ? 3 : 4);
	const s32 a = -((s32)((u32)tan * (u32)tan) >> 14);
	s32 b = 0xA9;
	for (int i = 0; i < 7; i++) b = ((s32)((u32)b * (u32)a) >> 14) + k[i];
	cpu->R[1] = (u32)a;
	cpu->R[3] = (u32)b;
	return (s32)((u32)tan * (u32)b) >> 16;
}

static u32 gba_ArcTan()
{
	cpu->R[0] = (u32)arcTan((s32)cpu->R[0]);
	return 40;
}

static u32 gba_ArcTan2()
{
	const s32 x = (s32)cpu->R[0], y = (s32)cpu->R[1];
	s32 r;
	s_cost += y == 0 ? 26 : x == 0 ? 31 : 61;
	if (y == 0)      r = x < 0 ? 0x8000 : 0;
	else if (x == 0) r = y < 0 ? 0xC000 : 0x4000;
	else if (y > 0 ? (x > 0 ? x >= y : -x >= y) : (x > 0 ? x >= -y : -x > -y))   // |x| is the larger: angle from the x axis
		s_cost += divCost((s32)((u32)y << 14), x), r = arcTan((s32)((u32)y << 14) / x) + (x < 0 ? 0x8000 : y < 0 ? 0x10000 : 0);
	else
		s_cost += divCost((s32)((u32)x << 14), y), r = (y < 0 ? 0xC000 : 0x4000) - arcTan((s32)((u32)x << 14) / y);
	cpu->R[0] = (u32)r;
	cpu->R[3] = 0x170;   // a BIOS return address
	return 100;
}

// ----------------------------------------------------------------------
// 0x0E BgAffineSet / 0x0F ObjAffineSet
// ----------------------------------------------------------------------

// sin(2 pi i / 256) in 1.14, truncated towards 0 like the BIOS table.
static s32 affineSin(u32 i)
{
	static s16 t[256];
	if (!t[64])
		for (int k = 0; k < 256; k++)
			t[k] = (s16)((k & 127) ? sin(k * 2.0 * M_PI / 256.0) * 16384.0 : 0.0);
	return t[i & 0xFF];
}

static void affineMatrix(s32 sx, s32 sy, u32 angle, s32 m[4])
{
	const s32 s = affineSin(angle >> 8), c = affineSin((angle >> 8) + 64);
	m[0] = (c * sx) >> 14;
	m[1] = -((s * sx) >> 14);
	m[2] = (s * sy) >> 14;
	m[3] = (c * sy) >> 14;
}

static u32 gba_BgAffineSet()
{
	u32 src = cpu->R[0], dst = cpu->R[1];
	const s32 n = (s32)cpu->R[2];
	s_cost += 26;
	for (s32 i = 0; i < n; i++, src += 20, dst += 16)
	{
		s32 m[4];
		s_cost += 51;
		const u32 ox = rd32(src), oy = rd32(src + 4);
		const s32 cx = (s16)rd16(src + 8), cy = (s16)rd16(src + 10);
		affineMatrix((s16)rd16(src + 12), (s16)rd16(src + 14),
		             rd16(src + 16), m);
		for (int k = 0; k < 4; k++) wr16(dst + k * 2, (u16)m[k]);
		wr32(dst + 8,  ox - (u32)(m[0] * cx) - (u32)(m[1] * cy));
		wr32(dst + 12, oy - (u32)(m[2] * cx) - (u32)(m[3] * cy));
	}
	return n > 0 ? 100 * n : 1;
}

static u32 gba_ObjAffineSet()
{
	u32 src = cpu->R[0], dst = cpu->R[1];
	const s32 n = (s32)cpu->R[2];
	const u32 step = cpu->R[3];
	s_cost += 19;
	for (s32 i = 0; i < n; i++, src += 8)
	{
		s32 m[4];
		s_cost += 41;
		affineMatrix((s16)rd16(src), (s16)rd16(src + 2),
		             rd16(src + 4), m);
		for (int k = 0; k < 4; k++, dst += step) wr16(dst, (u16)m[k]);
	}
	return n > 0 ? 70 * n : 1;
}

// ----------------------------------------------------------------------
// Calls that last. The PPU, the timers and with them the IRQs have their turn twice a line (gbaRunSegment()),
// so a call that is not over by then has to be where an IRQ can interrupt it and return to: at an address of
// the BIOS, in System mode with the caller's I bit, its state on the stacks as the BIOS keeps it (R11, R12,
// LR and SPSR on the Supervisor's, R2 and LR, here for the copies R0 - R3 and LR, on the caller's). The opcode there
// (gbaIrqInstallTrampoline()) comes back to gbaSwiHigh(). Handlers may use the BIOS themselves, and a savestate holds it all.
// A copy goes on from where it was. Any other call has done its work already and only waits, R11 = the cycles left.
// ----------------------------------------------------------------------
static void biosEnter(u32 addr, bool copy)
{
	const u32 ret = cpu->next_instruction;
	const Status_Reg old = cpu->CPSR;
	auto push = [](u32 v) { cpu->R[13] -= 4; _MMU_write32<ARMCPU_ARM7>(cpu->R[13], v); };
	armcpu_switchMode(cpu, SVC);
	if (!cpu->R[13]) cpu->R[13] = 0x03FFFFE0;
	cpu->R[14] = ret;
	cpu->SPSR = old;
	push(ret); push(cpu->R[12]); push(cpu->R[11]); push(old.val);
	armcpu_switchMode(cpu, SYS);
	push(cpu->R[14]);
	if (copy) { push(cpu->R[3]); push(cpu->R[2]); push(cpu->R[1]); push(cpu->R[0]); }
	else push(cpu->R[2]);
	cpu->CPSR.bits.T = 0;
	cpu->changeCPSR();
	cpu->next_instruction = addr;
	cpu->R[15] = addr + 8;
}

static void biosLeave(bool copy)
{
	auto pop = []() { const u32 v = _MMU_read32<ARMCPU_ARM7>(cpu->R[13]); cpu->R[13] += 4; return v; };
	if (copy) { cpu->R[0] = pop(); cpu->R[1] = pop(); }
	cpu->R[2] = pop();
	if (copy) cpu->R[3] = pop();
	cpu->R[14] = pop();
	armcpu_switchMode(cpu, SVC);
	Status_Reg old;
	old.val = pop();
	cpu->R[11] = pop(); cpu->R[12] = pop();
	cpu->R[14] = pop();
	const u32 ret = cpu->R[14];
	cpu->SPSR = old;
	armcpu_switchMode(cpu, old.bits.mode);
	cpu->CPSR = old;
	cpu->changeCPSR();
	cpu->next_instruction = ret;
	cpu->R[15] = ret + (old.bits.T ? 4 : 8);
	gbaBiosLatchSet(BIOS_LATCH_SWI);
}

// A call of `c` cycles whose work is done.
static u32 biosWait(u32 c)
{
	const u32 left = gbaCyclesLeft();
	if (c <= left) return c;
	biosEnter(GBA_BIOS_WAIT, false);
	cpu->R[11] = c - left;
	return left;
}

static u32 biosWaitMore()
{
	const u32 left = gbaCyclesLeft(), c = cpu->R[11];
	if (c <= left) { biosLeave(false); return c; }
	cpu->R[11] = c - left;
	cpu->next_instruction = cpu->instruct_adr;
	cpu->R[15] = cpu->instruct_adr + 8;
	return left;
}

// ----------------------------------------------------------------------
// 0x0B CpuSet / 0x0C CpuFastSet
// ----------------------------------------------------------------------
// `n` units from src to dst; `val` is what a fill stores. The addresses go out as they are: the MMU aligns them, but
// for the save memory, which has a bus of 8 bits.
static void copyUnits(bool fill, bool word, u32 src, u32 dst, u32 n, u32 val)
{
	if (word)
	{
		if (fill) for (; n; n--, dst += 4) _MMU_write32<ARMCPU_ARM7>(dst, val);
		else      for (; n; n--, dst += 4, src += 4) _MMU_write32<ARMCPU_ARM7>(dst, _MMU_read32<ARMCPU_ARM7>(src));
	}
	else if (fill)    for (; n; n--, dst += 2) _MMU_write16<ARMCPU_ARM7>(dst, val);
	else if (src & 1) for (; n; n--, dst += 2, src += 2) _MMU_write16<ARMCPU_ARM7>(dst, _MMU_read16<ARMCPU_ARM7>(src) >> 8);   // LDRH from an odd address: the upper byte alone
	else              for (; n; n--, dst += 2, src += 2) _MMU_write16<ARMCPU_ARM7>(dst, _MMU_read16<ARMCPU_ARM7>(src));
}

// CpuSet and CpuFastSet from where they are: at their start, or (`resumed`) in biosEnter()'s frame with
// R0 / R1 / R2 = source, destination and what is left, R3 = the value of a fill. Copies as much as the
// cycles until the PPU's next turn allow, so what the call writes appears when it does on the GBA.
static u32 copyRun(bool fast, bool resumed)
{
	u32 src = cpu->R[0], dst = cpu->R[1];
	const u32 cnt = cpu->R[2];
	const bool fill = BIT24(cnt), word = fast || BIT26(cnt);
	u32 n = cnt & 0x1FFFFF;
	if (fast) n = (n + 7) & ~7;                    // always whole blocks of 8
	const u32 size = word ? 4 : 2, val = resumed ? cpu->R[3] : !fill ? 0 : word ? _MMU_read32<ARMCPU_ARM7>(src)
	                             : src & 1 ? _MMU_read16<ARMCPU_ARM7>(src) >> 8 : _MMU_read16<ARMCPU_ARM7>(src);
	if (!gbaTiming.on) { copyUnits(fill, word, src, dst, n, val); if (resumed) biosLeave(true); return 1; }

	// A round of its loop, by the areas it is in now (a copy across two is rare); before the loop; after it.
	const u32 end = 25, step = fast ? 8 : 1, st = stCost(dst, size), ld = ldCost(src, size);
	const u32 round = fast ? 5 + st + 7 * gbaTiming.next[(dst >> 24) & 15] + (fill ? 0 : 1 + ld + 7 * gbaTiming.next[(src >> 24) & 15])
	                       : (word ? 6 : 7) + st + (fill ? 0 : 1 + ld);
	u32 c = 0;
	if (!resumed) c = callCost() - end + (!n ? 35 : (fast ? (fill ? 51 : 43) : word ? (fill ? 46 : 47) : fill ? 48 : 49) + (fill ? ld : 0));
	const u32 left = gbaCyclesLeft(), rounds = n / step, now = left > c ? (left - c + round - 1) / round : 0;
	if (now >= rounds)
	{
		copyUnits(fill, word, src, dst, n, val);
		if (resumed) biosLeave(true);
		return c + rounds * round + end;
	}
	n = now * step;
	copyUnits(fill, word, src, dst, n, val);
	if (!resumed) biosEnter(fast ? GBA_BIOS_FASTSET : GBA_BIOS_CPUSET, true);
	else cpu->next_instruction = cpu->instruct_adr, cpu->R[15] = cpu->instruct_adr + 8;
	cpu->R[0] = fill ? src : src + n * size;
	cpu->R[1] = dst + n * size;
	cpu->R[2] = (cnt & ~0x1FFFFFu) | ((fast ? rounds * 8 : cnt & 0x1FFFFF) - n);
	cpu->R[3] = val;
	return c + now * round;
}

// (nothing is copied out of the BIOS area)
static u32 gba_CpuSet()     { return cpu->R[0] & 0x0E000000 ? copyRun(false, false) : gbaTiming.on ? callCost() : 1; }
static u32 gba_CpuFastSet() { return cpu->R[0] & 0x0E000000 ? copyRun(true,  false) : gbaTiming.on ? callCost() : 1; }

// ----------------------------------------------------------------------
// 0x0D GetBiosChecksum
// ----------------------------------------------------------------------
static u32 gba_GetBiosChecksum()
{
	// Real, well-known GBA BIOS checksum constant -- some games sanity-
	// check this against a known-good value before proceeding.
	cpu->R[0] = 0xBAAE187F;
	s_cost += 40957;
	return 1;
}

// ----------------------------------------------------------------------
// 0x10 BitUnPack
// ----------------------------------------------------------------------
static u32 gba_BitUnPack()
{
	u32 source, dest, header, base, d, temp;
	int len, bits, revbits, dataSize, data, bitwritecount, mask, bitcount, addBase;
	u8 b;

	source = cpu->R[0];
	dest = cpu->R[1];
	header = cpu->R[2];

	len = rd16(header);
	bits = rd8(header + 2);
	switch (bits)
	{
		case 1: case 2: case 4: case 8: break;
		default: return 0;
	}
	dataSize = rd8(header + 3);
	switch (dataSize)
	{
		case 1: case 2: case 4: case 8: case 16: case 32: break;
		default: return 0;
	}

	revbits = 8 - bits;
	base = rd32(header + 4);
	s_cost += 66;
	addBase = (base & 0x80000000) ? 1 : 0;
	base &= 0x7fffffff;

	data = 0;
	bitwritecount = 0;
	while (1)
	{
		len -= 1;
		if (len < 0) break;
		mask = 0xff >> revbits;
		b = rd8(source);
		s_cost += 11;
		source++;
		bitcount = 0;
		while (1)
		{
			if (bitcount >= 8) break;
			d = b & mask;
			temp = d >> bitcount;
			s_cost += temp || addBase ? 24 : 22;
			if (temp || addBase) temp += base;   // offset goes on every non-zero unit; on zero units only with bit 31
			data |= temp << bitwritecount;
			bitwritecount += dataSize;
			if (bitwritecount >= 32)
			{
				wr32(dest & ~3, data);
				s_cost++;
				dest += 4;
				data = 0;
				bitwritecount = 0;
			}
			mask <<= bits;
			bitcount += bits;
		}
	}
	return 1;
}

// ----------------------------------------------------------------------
// 0x11 LZ77UnCompWram / 0x12 LZ77UnCompVram
// ----------------------------------------------------------------------
static u32 gba_LZ77UnCompVram()
{
	int i1, i2;
	int byteCount, byteShift;
	u32 writeValue;
	int len;
	u32 source = cpu->R[0];
	u32 dest = cpu->R[1];
	u32 header = rd32(source);
	source += 4;
	s_cost += 44;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	byteCount = 0;
	byteShift = 0;
	writeValue = 0;
	len = header >> 8;

	while (len > 0)
	{
		u8 d = rd8(source++);
		s_cost += 8;
		if (d)
		{
			for (i1 = 0; i1 < 8; i1++)
			{
				if (d & 0x80)
				{
					int length, offset;
					u32 windowOffset;
					u16 data = rd8(source++) << 8;
					data |= rd8(source++);
					length = (data >> 12) + 3;
					s_cost += 22 + ldCost(source, 1);   // (it reads the first byte twice)
					offset = (data & 0x0FFF);
					windowOffset = dest + byteCount - offset - 1;
					for (i2 = 0; i2 < length; i2++)
					{
						writeValue |= (rd8(windowOffset++) << byteShift);
						s_cost += 20;
						byteShift += 8;
						byteCount++;
						if (byteCount == 2)
						{
							wr16(dest, writeValue);
							dest += 2;
							byteCount = 0;
							byteShift = 0;
							writeValue = 0;
						}
						len--;
						if (len == 0) return 0;
					}
				}
				else
				{
					s_cost += 19;
					writeValue |= (rd8(source++) << byteShift);
					byteShift += 8;
					byteCount++;
					if (byteCount == 2)
					{
						wr16(dest, writeValue);
						dest += 2;
						byteCount = 0;
						byteShift = 0;
						writeValue = 0;
					}
					len--;
					if (len == 0) return 0;
				}
				d <<= 1;
			}
		}
		else
		{
			for (i1 = 0; i1 < 8; i1++)
			{
				s_cost += 19;
				writeValue |= (rd8(source++) << byteShift);
				byteShift += 8;
				byteCount++;
				if (byteCount == 2)
				{
					wr16(dest, writeValue);
					dest += 2;
					byteShift = 0;
					byteCount = 0;
					writeValue = 0;
				}
				len--;
				if (len == 0) return 0;
			}
		}
	}
	return 1;
}

static u32 gba_LZ77UnCompWram()
{
	int i1, i2;
	int len;
	u32 source = cpu->R[0];
	u32 dest = cpu->R[1];
	u32 header = rd32(source);
	source += 4;
	s_cost += 34;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	len = header >> 8;

	while (len > 0)
	{
		u8 d = rd8(source++);
		s_cost += 8;
		if (d)
		{
			for (i1 = 0; i1 < 8; i1++)
			{
				if (d & 0x80)
				{
					int length, offset;
					u32 windowOffset;
					u16 data = rd8(source++) << 8;
					data |= rd8(source++);
					length = (data >> 12) + 3;
					s_cost += 19 + ldCost(source, 1);   // (it reads the first byte twice)
					offset = (data & 0x0FFF);
					windowOffset = dest - offset - 1;
					for (i2 = 0; i2 < length; i2++)
					{
						wr8(dest++, rd8(windowOffset++));
						s_cost += 6;
						len--;
						if (len == 0) return 0;
					}
				}
				else
				{
					s_cost += 15;
					wr8(dest++, rd8(source++));
					len--;
					if (len == 0) return 0;
				}
				d <<= 1;
			}
		}
		else
		{
			for (i1 = 0; i1 < 8; i1++)
			{
				s_cost += 15;
				wr8(dest++, rd8(source++));
				len--;
				if (len == 0) return 0;
			}
		}
	}
	return 1;
}

// ----------------------------------------------------------------------
// 0x13 HuffUnComp
// ----------------------------------------------------------------------
static u32 gba_HuffUnComp()
{
	u32 source, dest, writeValue, header, treeStart, mask;
	u32 data;
	u8 treeSize, currentNode, rootNode;
	int byteCount, byteShift, len, pos;
	int writeData;

	source = cpu->R[0] & ~3;
	dest = cpu->R[1];

	header = rd32(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	treeSize = rd8(source++);
	treeStart = source;
	source += ((treeSize + 1) << 1) - 1;

	len = header >> 8;
	mask = 0x80000000;
	data = rd32(source);
	source += 4;

	pos = 0;
	rootNode = rd8(treeStart);
	s_cost += 60;
	currentNode = rootNode;
	writeData = 0;
	byteShift = 0;
	byteCount = 0;
	writeValue = 0;

	if ((header & 0x0F) == 8)
	{
		while (len > 0)
		{
			s_cost += 23 + ldCost(treeStart, 1);
			if (pos == 0) pos = ((currentNode & 0x3F) << 1) + 1;   // root sits at an odd address: (addr & ~1) + off*2 + 2
			else pos += (((currentNode & 0x3F) + 1) << 1);

			if (data & mask)
			{
				if (currentNode & 0x40) writeData = 1;
				currentNode = rd8(treeStart + pos + 1);
			}
			else
			{
				if (currentNode & 0x80) writeData = 1;
				currentNode = rd8(treeStart + pos);
			}

			if (writeData)
			{
				s_cost += 13 + ldCost(treeStart, 1);
				writeValue |= (currentNode << byteShift);
				byteCount++;
				byteShift += 8;
				pos = 0;
				currentNode = rootNode;
				writeData = 0;
				if (byteCount == 4)
				{
					byteCount = 0;
					byteShift = 0;
					wr32(dest & ~3, writeValue);
					writeValue = 0;
					dest += 4;
					len -= 4;
				}
			}
			mask >>= 1;
			if (mask == 0)
			{
				mask = 0x80000000;
				s_cost += 8;
				data = rd32(source);
				source += 4;
			}
		}
	}
	else
	{
		int halfLen = 0;
		int value = 0;
		while (len > 0)
		{
			s_cost += 23 + ldCost(treeStart, 1);
			if (pos == 0) pos = ((currentNode & 0x3F) << 1) + 1;   // root sits at an odd address: (addr & ~1) + off*2 + 2
			else pos += (((currentNode & 0x3F) + 1) << 1);

			if (data & mask)
			{
				if (currentNode & 0x40) writeData = 1;
				currentNode = rd8(treeStart + pos + 1);
			}
			else
			{
				if (currentNode & 0x80) writeData = 1;
				currentNode = rd8(treeStart + pos);
			}

			if (writeData)
			{
				s_cost += 13 + ldCost(treeStart, 1);
				if (halfLen == 0) value |= (currentNode & 0xF);
				else value |= ((currentNode & 0xF) << 4);
				halfLen += 4;
				if (halfLen == 8)
				{
					writeValue |= (value << byteShift);
					byteCount++;
					byteShift += 8;
					halfLen = 0;
					value = 0;
					if (byteCount == 4)
					{
						byteCount = 0;
						byteShift = 0;
						wr32(dest & ~3, writeValue);
						dest += 4;
						writeValue = 0;
						len -= 4;
					}
				}
				pos = 0;
				currentNode = rootNode;
				writeData = 0;
			}
			mask >>= 1;
			if (mask == 0)
			{
				mask = 0x80000000;
				s_cost += 8;
				data = rd32(source);
				source += 4;
			}
		}
	}
	return 1;
}

// ----------------------------------------------------------------------
// 0x14 RLUnCompWram / 0x15 RLUnCompVram
// ----------------------------------------------------------------------
static u32 gba_RLUnCompVram()
{
	int i, len, byteCount, byteShift;
	u32 writeValue;
	u32 source = cpu->R[0];
	u32 dest = cpu->R[1];
	u32 header = rd32(source);
	source += 4;
	s_cost += 36;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	len = header >> 8;
	byteCount = 0;
	byteShift = 0;
	writeValue = 0;

	while (len > 0)
	{
		u8 d = rd8(source++);
		int l = d & 0x7F;
		s_cost += d & 0x80 ? 25 : 19;
		if (d & 0x80)
		{
			u8 data = rd8(source++);
			l += 3;
			for (i = 0; i < l; i++)
			{
				s_cost += 15;
				writeValue |= (data << byteShift);
				byteShift += 8;
				byteCount++;
				if (byteCount == 2)
				{
					wr16(dest, writeValue);
					s_cost++;
					dest += 2;
					byteCount = 0;
					byteShift = 0;
					writeValue = 0;
				}
				len--;
				if (len == 0) return 0;
			}
		}
		else
		{
			l++;
			for (i = 0; i < l; i++)
			{
				s_cost += 14;
				writeValue |= (rd8(source++) << byteShift);
				byteShift += 8;
				byteCount++;
				if (byteCount == 2)
				{
					wr16(dest, writeValue);
					s_cost++;
					dest += 2;
					byteCount = 0;
					byteShift = 0;
					writeValue = 0;
				}
				len--;
				if (len == 0) return 0;
			}
		}
	}
	return 1;
}

static u32 gba_RLUnCompWram()
{
	int i, len;
	u32 source = cpu->R[0];
	u32 dest = cpu->R[1];
	u32 header = rd32(source);
	source += 4;
	s_cost += 36;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	len = header >> 8;

	while (len > 0)
	{
		u8 d = rd8(source++);
		int l = d & 0x7F;
		s_cost += d & 0x80 ? 15 : 11;
		if (d & 0x80)
		{
			u8 data = rd8(source++);
			l += 3;
			for (i = 0; i < l; i++)
			{
				s_cost += 6;
				wr8(dest++, data);
				len--;
				if (len == 0) return 0;
			}
		}
		else
		{
			l++;
			for (i = 0; i < l; i++)
			{
				s_cost += 8;
				wr8(dest++, rd8(source++));
				len--;
				if (len == 0) return 0;
			}
		}
	}
	return 1;
}

// ----------------------------------------------------------------------
// 0x16 Diff8bitUnFilterWram / 0x17 Diff8bitUnFilterVram / 0x18 Diff16bitUnFilter
// Source &~3, 32-bit header, deltas from 0 (mGBA _unFilter). The VRAM variant
// pairs bytes into 16-bit stores; an odd length writes one extra halfword.
// ----------------------------------------------------------------------
static bool gba_UnFilterHeader(u32 &source, int &len)
{
	source = cpu->R[0] & ~3;
	u32 header = rd32(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return false;

	len = header >> 8;
	s_cost += 32;
	return true;
}

static u32 gba_Diff8bitUnFilterWram()
{
	u32 source, dest = cpu->R[1];
	u8 data = 0;
	int len;

	if (!gba_UnFilterHeader(source, len))
		return 0;

	while (len > 0)
	{
		s_cost += 10;
		data += rd8(source++);
		wr8(dest++, data);
		len--;
	}
	return 1;
}

static u32 gba_Diff8bitUnFilterVram()
{
	u32 source, dest = cpu->R[1];
	u8 data = 0;
	u16 half = 0;
	int len;

	if (!gba_UnFilterHeader(source, len))
		return 0;

	while (len > 0)
	{
		s_cost += 15;
		data += rd8(source);
		half = (half >> 8) | (data << 8);
		if (source & 1)
		{
			wr16(dest, half);
			s_cost += 4;
			dest += 2;
			len -= 2;
		}
		source++;
	}
	return 1;
}

static u32 gba_Diff16bitUnFilter()
{
	u32 source, dest = cpu->R[1];
	u16 data = 0;
	int len;

	if (!gba_UnFilterHeader(source, len))
		return 0;

	while (len > 0)
	{
		s_cost += 10;
		data += rd16(source);
		source += 2;
		wr16(dest, data);
		dest += 2;
		len -= 2;
	}
	return 1;
}

// ----------------------------------------------------------------------
// 0x19 SoundBias
// ----------------------------------------------------------------------
static u32 gba_SoundBias()
{
	// Level 0 or 0x200, reached in steps of 2 with R1 loops each.
	const u16 cur = _MMU_read16<ARMCPU_ARM7>(0x04000088), lvl = cur & 0x3FE, to = cpu->R[0] ? 0x200 : 0;
	_MMU_write16<ARMCPU_ARM7>(0x04000088, (u16)((cur & ~0x3FE) | to));
	s_cost += 18 + 62 * ((lvl > to ? lvl - to : to - lvl) / 2);        // (the BIOS waits 8 rounds a step, whatever R1)
	return 1 + (cpu->R[1] & 0xFFFF) * (lvl > to ? lvl - to : to - lvl) / 2;
}

// ----------------------------------------------------------------------
// 0x1F MidiKey2Freq: the sample rate at WaveData +4 for key R1 (plus R2 / 256), 1.0 at key 180
// ----------------------------------------------------------------------
static u32 gba_MidiKey2Freq()
{
	const u32 freq = _MMU_read32<ARMCPU_ARM7>(cpu->R[0] + 4);
	s_cost += 92 + ldCost(cpu->R[0], 4);
	cpu->R[0] = (u32)(freq / pow(2.0, (180.0 - (double)cpu->R[1] - cpu->R[2] / 256.0) / 12.0));
	return 60;
}

// ----------------------------------------------------------------------
// Every call leaves the BIOS's own last opcode on its bus (gbaBiosLatch()).
// The count is that of the whole call, less the 3 the SWI's own handler adds (gbaTimingInsn()).
// ----------------------------------------------------------------------
enum { SWI_ENDS, SWI_WAITS, SWI_HALT, SWI_INTRWAIT, SWI_COPIES };
template<u32 (*F)(), int KIND> static u32 swi()
{
	gbaBiosLatchSet(BIOS_LATCH_SWI);
	if (!gbaTiming.on) return F();
	if (KIND == SWI_COPIES) return F() - 3;
	const u32 call = callCost();               // (F may move the PC)
	if (KIND == SWI_HALT || KIND == SWI_INTRWAIT)
	{
		// Up to where the CPU halts, or IntrWait's next look at its flags; and from there to the end.
		const bool wait = KIND == SWI_INTRWAIT, woken = cpu->wirq;
		F();
		return (cpu->waitIRQ ? (woken ? 23 : wait ? 55 : 30) : call + (woken ? (wait ? 0 : -23) : wait ? 40 : 8)) - 3;
	}
	s_cost = 0;
	F();
	return (KIND == SWI_ENDS ? call + s_cost : biosWait(call + s_cost)) - 3;
}

// ----------------------------------------------------------------------
// 0x20-0x2A, behind the shared SWI handlers' 32-entry table: the sound driver's (unimplemented), MultiBoot and
// HardReset. MultiBoot answers that nobody is on the cable. 0xF0-0xF2 in the BIOS: the calls that last.
// ----------------------------------------------------------------------
static u32 swiHigh(u32 num)
{
	if (num == 0x25) { cpu->R[0] = 1; return 3; }
	if (num == 0x26) { _MMU_write08<ARMCPU_ARM7>(0x03007FFA, 0); return gba_SoftReset(); }
	return gba_nop();
}
u32 gbaSwiHigh(u32 num)
{
	gbaBiosLatchSet(BIOS_LATCH_SWI);
	switch (cpu->instruct_adr)
	{
		case GBA_BIOS_WAIT:    return biosWaitMore() - 3;
		case GBA_BIOS_CPUSET:  return copyRun(false, true) - 3;
		case GBA_BIOS_FASTSET: return copyRun(true, true) - 3;
	}
	if (!gbaTiming.on) return swiHigh(num);
	const u32 call = callCost();
	swiHigh(num);
	return call - 3;
}

// ----------------------------------------------------------------------
// Real GBA SWI table, GBATEK order. See bios_gba.h for why this stops at
// 0x1F (32 entries) instead of the full 0x00-0x2A real BIOS range.
// ----------------------------------------------------------------------
u32 (* ARM7GBA_swi_tab[32])() = {
	swi<gba_SoftReset, SWI_ENDS>,             // 0x00
	swi<gba_RegisterRamReset, SWI_WAITS>,      // 0x01
	swi<gba_Halt, SWI_HALT>,                  // 0x02
	swi<gba_Stop, SWI_HALT>,                  // 0x03
	swi<gba_IntrWait, SWI_INTRWAIT>,              // 0x04
	swi<gba_VBlankIntrWait, SWI_INTRWAIT>,        // 0x05
	swi<gba_Div, SWI_WAITS>,                   // 0x06
	swi<gba_DivArm, SWI_WAITS>,                // 0x07
	swi<gba_Sqrt, SWI_WAITS>,                  // 0x08
	swi<gba_ArcTan, SWI_WAITS>,                // 0x09
	swi<gba_ArcTan2, SWI_WAITS>,               // 0x0A
	swi<gba_CpuSet, SWI_COPIES>,                // 0x0B
	swi<gba_CpuFastSet, SWI_COPIES>,            // 0x0C
	swi<gba_GetBiosChecksum, SWI_WAITS>,       // 0x0D
	swi<gba_BgAffineSet, SWI_WAITS>,           // 0x0E
	swi<gba_ObjAffineSet, SWI_WAITS>,          // 0x0F
	swi<gba_BitUnPack, SWI_WAITS>,             // 0x10
	swi<gba_LZ77UnCompWram, SWI_WAITS>,        // 0x11
	swi<gba_LZ77UnCompVram, SWI_WAITS>,        // 0x12
	swi<gba_HuffUnComp, SWI_WAITS>,            // 0x13
	swi<gba_RLUnCompWram, SWI_WAITS>,          // 0x14
	swi<gba_RLUnCompVram, SWI_WAITS>,          // 0x15
	swi<gba_Diff8bitUnFilterWram, SWI_WAITS>,  // 0x16
	swi<gba_Diff8bitUnFilterVram, SWI_WAITS>,  // 0x17
	swi<gba_Diff16bitUnFilter, SWI_WAITS>,     // 0x18
	swi<gba_SoundBias, SWI_WAITS>,             // 0x19
	swi<gba_nop, SWI_ENDS>,                   // 0x1A SoundDriverInit (unimplemented)
	swi<gba_nop, SWI_ENDS>,                   // 0x1B SoundDriverMode
	swi<gba_nop, SWI_ENDS>,                   // 0x1C SoundDriverMain
	swi<gba_nop, SWI_ENDS>,                   // 0x1D SoundDriverVSync
	swi<gba_nop, SWI_ENDS>,                   // 0x1E SoundChannelClear
	swi<gba_MidiKey2Freq, SWI_WAITS>,     // 0x1F MidiKey2Freq
};
