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
#include "debug.h"
#include "NDSSystem.h"
#ifdef DIIS_JIT
#include "jit/jit.h"
#endif

#define cpu (&NDS_ARM7)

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
static u32 gba_Div()
{
	s32 num  = (s32)cpu->R[0];
	s32 dnum = (s32)cpu->R[1];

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
	return gba_Div();
}

static u32 gba_Sqrt()
{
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
	if (y == 0)      r = x < 0 ? 0x8000 : 0;
	else if (x == 0) r = y < 0 ? 0xC000 : 0x4000;
	else if (y > 0 ? (x > 0 ? x >= y : -x >= y) : (x > 0 ? x >= -y : -x > -y))   // |x| is the larger: angle from the x axis
		r = arcTan((s32)((u32)y << 14) / x) + (x < 0 ? 0x8000 : y < 0 ? 0x10000 : 0);
	else
		r = (y < 0 ? 0xC000 : 0x4000) - arcTan((s32)((u32)x << 14) / y);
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
	for (s32 i = 0; i < n; i++, src += 20, dst += 16)
	{
		s32 m[4];
		const u32 ox = _MMU_read32<ARMCPU_ARM7>(src), oy = _MMU_read32<ARMCPU_ARM7>(src + 4);
		const s32 cx = (s16)_MMU_read16<ARMCPU_ARM7>(src + 8), cy = (s16)_MMU_read16<ARMCPU_ARM7>(src + 10);
		affineMatrix((s16)_MMU_read16<ARMCPU_ARM7>(src + 12), (s16)_MMU_read16<ARMCPU_ARM7>(src + 14),
		             _MMU_read16<ARMCPU_ARM7>(src + 16), m);
		for (int k = 0; k < 4; k++) _MMU_write16<ARMCPU_ARM7>(dst + k * 2, (u16)m[k]);
		_MMU_write32<ARMCPU_ARM7>(dst + 8,  ox - (u32)(m[0] * cx) - (u32)(m[1] * cy));
		_MMU_write32<ARMCPU_ARM7>(dst + 12, oy - (u32)(m[2] * cx) - (u32)(m[3] * cy));
	}
	return n > 0 ? 100 * n : 1;
}

static u32 gba_ObjAffineSet()
{
	u32 src = cpu->R[0], dst = cpu->R[1];
	const s32 n = (s32)cpu->R[2];
	const u32 step = cpu->R[3];
	for (s32 i = 0; i < n; i++, src += 8)
	{
		s32 m[4];
		affineMatrix((s16)_MMU_read16<ARMCPU_ARM7>(src), (s16)_MMU_read16<ARMCPU_ARM7>(src + 2),
		             _MMU_read16<ARMCPU_ARM7>(src + 4), m);
		for (int k = 0; k < 4; k++, dst += step) _MMU_write16<ARMCPU_ARM7>(dst, (u16)m[k]);
	}
	return n > 0 ? 70 * n : 1;
}

// ----------------------------------------------------------------------
// 0x0B CpuSet / 0x0C CpuFastSet
// ----------------------------------------------------------------------
static u32 gba_CpuSet()
{
	u32 src = cpu->R[0];
	u32 dst = cpu->R[1];
	u32 cnt = cpu->R[2];
	if (!(src & 0x0E000000)) return 1;     // nothing is copied out of the BIOS area

	switch (BIT26(cnt))
	{
		case 0:
			if (src & 1)                   // LDRH from an odd address: the upper byte alone
			{
				for (u32 n = cnt & 0x1FFFFF; n; n--, dst += 2, src += BIT24(cnt) ? 0 : 2)
					_MMU_write16<ARMCPU_ARM7>(dst & ~1u, _MMU_read16<ARMCPU_ARM7>(src & ~1u) >> 8);
				break;
			}
			dst &= 0xFFFFFFFE;
			switch (BIT24(cnt))
			{
				case 0:
					cnt &= 0x1FFFFF;
					while (cnt)
					{
						_MMU_write16<ARMCPU_ARM7>(dst, _MMU_read16<ARMCPU_ARM7>(src));
						cnt--;
						dst += 2;
						src += 2;
					}
					break;
				case 1:
				{
					u32 val = _MMU_read16<ARMCPU_ARM7>(src);
					cnt &= 0x1FFFFF;
					while (cnt)
					{
						_MMU_write16<ARMCPU_ARM7>(dst, val);
						cnt--;
						dst += 2;
					}
					break;
				}
			}
			break;
		case 1:
			src &= 0xFFFFFFFC;
			dst &= 0xFFFFFFFC;
			switch (BIT24(cnt))
			{
				case 0:
					cnt &= 0x1FFFFF;
					while (cnt)
					{
						_MMU_write32<ARMCPU_ARM7>(dst, _MMU_read32<ARMCPU_ARM7>(src));
						cnt--;
						dst += 4;
						src += 4;
					}
					break;
				case 1:
				{
					u32 val = _MMU_read32<ARMCPU_ARM7>(src);
					cnt &= 0x1FFFFF;
					while (cnt)
					{
						_MMU_write32<ARMCPU_ARM7>(dst, val);
						cnt--;
						dst += 4;
					}
					break;
				}
			}
			break;
	}
	return 1;
}

static u32 gba_CpuFastSet()
{
	u32 src = cpu->R[0] & 0xFFFFFFFC;
	u32 dst = cpu->R[1] & 0xFFFFFFFC;
	u32 cnt = cpu->R[2];
	if (!(src & 0x0E000000)) return 1;
	const u32 words = ((cnt & 0x1FFFFF) + 7) & ~7;   // always whole blocks of 8

	switch (BIT24(cnt))
	{
		case 0:
			cnt = words;
			while (cnt)
			{
				_MMU_write32<ARMCPU_ARM7>(dst, _MMU_read32<ARMCPU_ARM7>(src));
				cnt--;
				dst += 4;
				src += 4;
			}
			break;
		case 1:
		{
			u32 val = _MMU_read32<ARMCPU_ARM7>(src);
			cnt = words;
			while (cnt)
			{
				_MMU_write32<ARMCPU_ARM7>(dst, val);
				cnt--;
				dst += 4;
			}
			break;
		}
	}
	return 1;
}

// ----------------------------------------------------------------------
// 0x0D GetBiosChecksum
// ----------------------------------------------------------------------
static u32 gba_GetBiosChecksum()
{
	// Real, well-known GBA BIOS checksum constant -- some games sanity-
	// check this against a known-good value before proceeding.
	cpu->R[0] = 0xBAAE187F;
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

	len = _MMU_read16<ARMCPU_ARM7>(header);
	bits = _MMU_read08<ARMCPU_ARM7>(header + 2);
	switch (bits)
	{
		case 1: case 2: case 4: case 8: break;
		default: return 0;
	}
	dataSize = _MMU_read08<ARMCPU_ARM7>(header + 3);
	switch (dataSize)
	{
		case 1: case 2: case 4: case 8: case 16: case 32: break;
		default: return 0;
	}

	revbits = 8 - bits;
	base = _MMU_read32<ARMCPU_ARM7>(header + 4);
	addBase = (base & 0x80000000) ? 1 : 0;
	base &= 0x7fffffff;

	data = 0;
	bitwritecount = 0;
	while (1)
	{
		len -= 1;
		if (len < 0) break;
		mask = 0xff >> revbits;
		b = _MMU_read08<ARMCPU_ARM7>(source);
		source++;
		bitcount = 0;
		while (1)
		{
			if (bitcount >= 8) break;
			d = b & mask;
			temp = d >> bitcount;
			if (temp || addBase) temp += base;   // offset goes on every non-zero unit; on zero units only with bit 31
			data |= temp << bitwritecount;
			bitwritecount += dataSize;
			if (bitwritecount >= 32)
			{
				_MMU_write32<ARMCPU_ARM7>(dest & ~3, data);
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
	u32 header = _MMU_read32<ARMCPU_ARM7>(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	byteCount = 0;
	byteShift = 0;
	writeValue = 0;
	len = header >> 8;

	while (len > 0)
	{
		u8 d = _MMU_read08<ARMCPU_ARM7>(source++);
		if (d)
		{
			for (i1 = 0; i1 < 8; i1++)
			{
				if (d & 0x80)
				{
					int length, offset;
					u32 windowOffset;
					u16 data = _MMU_read08<ARMCPU_ARM7>(source++) << 8;
					data |= _MMU_read08<ARMCPU_ARM7>(source++);
					length = (data >> 12) + 3;
					offset = (data & 0x0FFF);
					windowOffset = dest + byteCount - offset - 1;
					for (i2 = 0; i2 < length; i2++)
					{
						writeValue |= (_MMU_read08<ARMCPU_ARM7>(windowOffset++) << byteShift);
						byteShift += 8;
						byteCount++;
						if (byteCount == 2)
						{
							_MMU_write16<ARMCPU_ARM7>(dest, writeValue);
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
					writeValue |= (_MMU_read08<ARMCPU_ARM7>(source++) << byteShift);
					byteShift += 8;
					byteCount++;
					if (byteCount == 2)
					{
						_MMU_write16<ARMCPU_ARM7>(dest, writeValue);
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
				writeValue |= (_MMU_read08<ARMCPU_ARM7>(source++) << byteShift);
				byteShift += 8;
				byteCount++;
				if (byteCount == 2)
				{
					_MMU_write16<ARMCPU_ARM7>(dest, writeValue);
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
	u32 header = _MMU_read32<ARMCPU_ARM7>(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	len = header >> 8;

	while (len > 0)
	{
		u8 d = _MMU_read08<ARMCPU_ARM7>(source++);
		if (d)
		{
			for (i1 = 0; i1 < 8; i1++)
			{
				if (d & 0x80)
				{
					int length, offset;
					u32 windowOffset;
					u16 data = _MMU_read08<ARMCPU_ARM7>(source++) << 8;
					data |= _MMU_read08<ARMCPU_ARM7>(source++);
					length = (data >> 12) + 3;
					offset = (data & 0x0FFF);
					windowOffset = dest - offset - 1;
					for (i2 = 0; i2 < length; i2++)
					{
						_MMU_write08<ARMCPU_ARM7>(dest++, _MMU_read08<ARMCPU_ARM7>(windowOffset++));
						len--;
						if (len == 0) return 0;
					}
				}
				else
				{
					_MMU_write08<ARMCPU_ARM7>(dest++, _MMU_read08<ARMCPU_ARM7>(source++));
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
				_MMU_write08<ARMCPU_ARM7>(dest++, _MMU_read08<ARMCPU_ARM7>(source++));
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

	header = _MMU_read32<ARMCPU_ARM7>(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	treeSize = _MMU_read08<ARMCPU_ARM7>(source++);
	treeStart = source;
	source += ((treeSize + 1) << 1) - 1;

	len = header >> 8;
	mask = 0x80000000;
	data = _MMU_read32<ARMCPU_ARM7>(source);
	source += 4;

	pos = 0;
	rootNode = _MMU_read08<ARMCPU_ARM7>(treeStart);
	currentNode = rootNode;
	writeData = 0;
	byteShift = 0;
	byteCount = 0;
	writeValue = 0;

	if ((header & 0x0F) == 8)
	{
		while (len > 0)
		{
			if (pos == 0) pos = ((currentNode & 0x3F) << 1) + 1;   // root sits at an odd address: (addr & ~1) + off*2 + 2
			else pos += (((currentNode & 0x3F) + 1) << 1);

			if (data & mask)
			{
				if (currentNode & 0x40) writeData = 1;
				currentNode = _MMU_read08<ARMCPU_ARM7>(treeStart + pos + 1);
			}
			else
			{
				if (currentNode & 0x80) writeData = 1;
				currentNode = _MMU_read08<ARMCPU_ARM7>(treeStart + pos);
			}

			if (writeData)
			{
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
					_MMU_write32<ARMCPU_ARM7>(dest & ~3, writeValue);
					writeValue = 0;
					dest += 4;
					len -= 4;
				}
			}
			mask >>= 1;
			if (mask == 0)
			{
				mask = 0x80000000;
				data = _MMU_read32<ARMCPU_ARM7>(source);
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
			if (pos == 0) pos = ((currentNode & 0x3F) << 1) + 1;   // root sits at an odd address: (addr & ~1) + off*2 + 2
			else pos += (((currentNode & 0x3F) + 1) << 1);

			if (data & mask)
			{
				if (currentNode & 0x40) writeData = 1;
				currentNode = _MMU_read08<ARMCPU_ARM7>(treeStart + pos + 1);
			}
			else
			{
				if (currentNode & 0x80) writeData = 1;
				currentNode = _MMU_read08<ARMCPU_ARM7>(treeStart + pos);
			}

			if (writeData)
			{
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
						_MMU_write32<ARMCPU_ARM7>(dest & ~3, writeValue);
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
				data = _MMU_read32<ARMCPU_ARM7>(source);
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
	u32 header = _MMU_read32<ARMCPU_ARM7>(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	len = header >> 8;
	byteCount = 0;
	byteShift = 0;
	writeValue = 0;

	while (len > 0)
	{
		u8 d = _MMU_read08<ARMCPU_ARM7>(source++);
		int l = d & 0x7F;
		if (d & 0x80)
		{
			u8 data = _MMU_read08<ARMCPU_ARM7>(source++);
			l += 3;
			for (i = 0; i < l; i++)
			{
				writeValue |= (data << byteShift);
				byteShift += 8;
				byteCount++;
				if (byteCount == 2)
				{
					_MMU_write16<ARMCPU_ARM7>(dest, writeValue);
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
				writeValue |= (_MMU_read08<ARMCPU_ARM7>(source++) << byteShift);
				byteShift += 8;
				byteCount++;
				if (byteCount == 2)
				{
					_MMU_write16<ARMCPU_ARM7>(dest, writeValue);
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
	u32 header = _MMU_read32<ARMCPU_ARM7>(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return 0;

	len = header >> 8;

	while (len > 0)
	{
		u8 d = _MMU_read08<ARMCPU_ARM7>(source++);
		int l = d & 0x7F;
		if (d & 0x80)
		{
			u8 data = _MMU_read08<ARMCPU_ARM7>(source++);
			l += 3;
			for (i = 0; i < l; i++)
			{
				_MMU_write08<ARMCPU_ARM7>(dest++, data);
				len--;
				if (len == 0) return 0;
			}
		}
		else
		{
			l++;
			for (i = 0; i < l; i++)
			{
				_MMU_write08<ARMCPU_ARM7>(dest++, _MMU_read08<ARMCPU_ARM7>(source++));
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
	u32 header = _MMU_read32<ARMCPU_ARM7>(source);
	source += 4;

	if (((source & 0xe000000) == 0) ||
		((source + ((header >> 8) & 0x1fffff)) & 0xe000000) == 0)
		return false;

	len = header >> 8;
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
		data += _MMU_read08<ARMCPU_ARM7>(source++);
		_MMU_write08<ARMCPU_ARM7>(dest++, data);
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
		data += _MMU_read08<ARMCPU_ARM7>(source);
		half = (half >> 8) | (data << 8);
		if (source & 1)
		{
			_MMU_write16<ARMCPU_ARM7>(dest, half);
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
		data += _MMU_read16<ARMCPU_ARM7>(source);
		source += 2;
		_MMU_write16<ARMCPU_ARM7>(dest, data);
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
	return 1 + (cpu->R[1] & 0xFFFF) * (lvl > to ? lvl - to : to - lvl) / 2;
}

// ----------------------------------------------------------------------
// 0x1F MidiKey2Freq: the sample rate at WaveData +4 for key R1 (plus R2 / 256), 1.0 at key 180
// ----------------------------------------------------------------------
static u32 gba_MidiKey2Freq()
{
	const u32 freq = _MMU_read32<ARMCPU_ARM7>(cpu->R[0] + 4);
	cpu->R[0] = (u32)(freq / pow(2.0, (180.0 - (double)cpu->R[1] - cpu->R[2] / 256.0) / 12.0));
	return 60;
}

// ----------------------------------------------------------------------
// 0x20-0x2A, behind the shared SWI handlers' 32-entry table: the sound driver's (unimplemented), MultiBoot and
// HardReset. MultiBoot answers that nobody is on the cable.
// ----------------------------------------------------------------------
u32 gbaSwiHigh(u32 num)
{
	gbaBiosLatchSet(BIOS_LATCH_SWI);
	if (num == 0x25) { cpu->R[0] = 1; return 3; }
	if (num == 0x26) { _MMU_write08<ARMCPU_ARM7>(0x03007FFA, 0); return gba_SoftReset(); }
	return gba_nop();
}

// Every call leaves the BIOS's own last opcode on its bus (gbaBiosLatch()).
template<u32 (*F)()> static u32 swi()
{
	gbaBiosLatchSet(BIOS_LATCH_SWI);
	return F();
}

// ----------------------------------------------------------------------
// Real GBA SWI table, GBATEK order. See bios_gba.h for why this stops at
// 0x1F (32 entries) instead of the full 0x00-0x2A real BIOS range.
// ----------------------------------------------------------------------
u32 (* ARM7GBA_swi_tab[32])() = {
	swi<gba_SoftReset>,             // 0x00
	swi<gba_RegisterRamReset>,      // 0x01
	swi<gba_Halt>,                  // 0x02
	swi<gba_Stop>,                  // 0x03
	swi<gba_IntrWait>,              // 0x04
	swi<gba_VBlankIntrWait>,        // 0x05
	swi<gba_Div>,                   // 0x06
	swi<gba_DivArm>,                // 0x07
	swi<gba_Sqrt>,                  // 0x08
	swi<gba_ArcTan>,                // 0x09
	swi<gba_ArcTan2>,               // 0x0A
	swi<gba_CpuSet>,                // 0x0B
	swi<gba_CpuFastSet>,            // 0x0C
	swi<gba_GetBiosChecksum>,       // 0x0D
	swi<gba_BgAffineSet>,           // 0x0E
	swi<gba_ObjAffineSet>,          // 0x0F
	swi<gba_BitUnPack>,             // 0x10
	swi<gba_LZ77UnCompWram>,        // 0x11
	swi<gba_LZ77UnCompVram>,        // 0x12
	swi<gba_HuffUnComp>,            // 0x13
	swi<gba_RLUnCompWram>,          // 0x14
	swi<gba_RLUnCompVram>,          // 0x15
	swi<gba_Diff8bitUnFilterWram>,  // 0x16
	swi<gba_Diff8bitUnFilterVram>,  // 0x17
	swi<gba_Diff16bitUnFilter>,     // 0x18
	swi<gba_SoundBias>,             // 0x19
	swi<gba_nop>,                   // 0x1A SoundDriverInit (unimplemented)
	swi<gba_nop>,                   // 0x1B SoundDriverMode
	swi<gba_nop>,                   // 0x1C SoundDriverMain
	swi<gba_nop>,                   // 0x1D SoundDriverVSync
	swi<gba_nop>,                   // 0x1E SoundChannelClear
	swi<gba_MidiKey2Freq>,     // 0x1F MidiKey2Freq
};
