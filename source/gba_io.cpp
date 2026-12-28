/*  Copyright (C) 2026 DiiS team

    This file is part of DiiS

    DiiS is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DiiS is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DiiS; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#include "gba_io.h"
#include "gba_ppu.h"
#include "gba_timers.h"
#include "gba_keypad.h"
#include "gba_dma.h"
#include "gba_apu.h"
#include "gba_irq.h"
#include "gba_timing.h"
#include "NDSSystem.h"
#include "MMU.h"
#include "readwrite.h"
#include <string.h>

enum {
	IO_SOUND_LO = 0x60, IO_SOUND_HI = 0xA7,
	IO_DMA_LO = 0xB0, IO_DMA_HI = 0xDF,
	IO_TM0CNT_L = 0x100, IO_TM3CNT_H = 0x10E,
	IO_SIODATA = 0x120, IO_SIOCNT = 0x128, IO_SIOSEND = 0x12A,
	IO_KEYINPUT = 0x130, IO_KEYCNT = 0x132,
	IO_RCNT = 0x134, IO_JOYCNT = 0x140, IO_JOYSTAT = 0x158,
	IO_WAITCNT = 0x204
};

static inline bool inSoundRange(u32 off) { return off >= IO_SOUND_LO && off <= IO_SOUND_HI; }
static inline bool inDmaRange(u32 off)   { return off >= IO_DMA_LO && off <= IO_DMA_HI; }
static inline bool inTimerRange(u32 off) { return off >= IO_TM0CNT_L && off <= IO_TM3CNT_H; }

// What a read of each register returns: its readable bits, or the open bus (s_readOpen) where it is
// write-only or not there (GBATEK; checked against the "I/O read" page of the mGBA test suite). Registers not listed read 0.
static u16 s_readMask[0x200];        // by halfword
static bool s_readOpen[0x200];
static u32 s_sioLeft = 0;            // cycles until the running serial transfer ends, see sioWrite16()

void gbaIoReset()
{
	struct Range { u16 first, last, mask; };
	static const Range r[] = {
		{ 0x000, 0x000, 0xFFF7 }, { 0x002, 0x002, 0x0001 }, { 0x004, 0x006, 0xFFFF },
		{ 0x008, 0x00A, 0xDFFF }, { 0x00C, 0x00E, 0xFFFF }, { 0x048, 0x04A, 0x3F3F },
		{ 0x050, 0x050, 0x3FFF }, { 0x052, 0x052, 0x1F1F },
		{ 0x060, 0x060, 0x007F }, { 0x062, 0x062, 0xFFC0 }, { 0x064, 0x064, 0x4000 }, { 0x068, 0x068, 0xFFC0 },
		{ 0x06C, 0x06C, 0x4000 }, { 0x070, 0x070, 0x00E0 }, { 0x072, 0x072, 0xE000 }, { 0x074, 0x074, 0x4000 },
		{ 0x078, 0x078, 0xFF00 }, { 0x07C, 0x07C, 0x40FF }, { 0x080, 0x080, 0xFF77 }, { 0x082, 0x082, 0x770F },
		{ 0x084, 0x084, 0x008F }, { 0x088, 0x088, 0xC3FE }, { 0x090, 0x09E, 0xFFFF },
		{ 0x0BA, 0x0BA, 0xF7E0 }, { 0x0C6, 0x0C6, 0xF7E0 }, { 0x0D2, 0x0D2, 0xF7E0 }, { 0x0DE, 0x0DE, 0xFFE0 },
		{ 0x100, 0x100, 0xFFFF }, { 0x102, 0x102, 0x00C7 }, { 0x104, 0x104, 0xFFFF }, { 0x106, 0x106, 0x00C7 },
		{ 0x108, 0x108, 0xFFFF }, { 0x10A, 0x10A, 0x00C7 }, { 0x10C, 0x10C, 0xFFFF }, { 0x10E, 0x10E, 0x00C7 },
		{ 0x120, 0x12A, 0xFFFF }, { 0x130, 0x130, 0x03FF }, { 0x132, 0x132, 0xC3FF }, { 0x134, 0x134, 0xC1FF },
		{ 0x140, 0x140, 0x0047 }, { 0x150, 0x156, 0xFFFF }, { 0x158, 0x158, 0x003A },
		{ 0x200, 0x202, 0x3FFF }, { 0x204, 0x204, 0x5FFF }, { 0x208, 0x208, 0x0001 }, { 0x300, 0x300, 0x0001 },
	};
	static const Range open[] = {
		{ 0x010, 0x046, 0 }, { 0x04C, 0x04E, 0 }, { 0x054, 0x05E, 0 }, { 0x08C, 0x08E, 0 }, { 0x0A0, 0x0B6, 0 },
		{ 0x0BC, 0x0C2, 0 }, { 0x0C8, 0x0CE, 0 }, { 0x0D4, 0x0DA, 0 }, { 0x0E0, 0x0FE, 0 }, { 0x110, 0x11E, 0 },
		{ 0x12C, 0x12E, 0 }, { 0x138, 0x13E, 0 }, { 0x144, 0x14E, 0 }, { 0x15C, 0x1FE, 0 }, { 0x20C, 0x2FE, 0 }, { 0x304, 0x3FE, 0 },
	};
	memset(s_readMask, 0, sizeof(s_readMask));
	memset(s_readOpen, 0, sizeof(s_readOpen));
	for (const Range& e : r)    for (int o = e.first; o <= e.last; o += 2) s_readMask[o >> 1] = e.mask;
	for (const Range& e : open) for (int o = e.first; o <= e.last; o += 2) s_readOpen[o >> 1] = true;
	s_sioLeft = 0;
}

u16 gbaIoRead16(u32 offset)
{
	const u32 i = (offset & 0x3FF) >> 1;
	if (s_readOpen[i]) return (u16)(gbaOpenBus() >> ((offset & 2) * 8));
	if (i - 0x80 < 8) gbaTimersSync();
	return T1ReadWord_guaranteedAligned(MMU.GBA_IOREG, i << 1) & s_readMask[i];
}

//--- the serial port with nothing plugged in
//
// Games look for a link cable, a second console or the wireless adapter through it, so a transfer has to end
// the way it does on a real console on its own: the lines are pulled up. In the normal modes the console that
// drives the clock shifts in ones and gets its IRQ; with an external clock none ever comes. In multiplayer mode
// the console finds itself a child, which cannot start a transfer.

static void sioWrite16(u32 offset, u16 val)
{
	const u16 rcnt = T1ReadWord(MMU.GBA_IOREG, IO_RCNT);
	if (offset == IO_RCNT)
	{
		// the terminals (bits 0-3) are the console's to set only in GPIO mode, and there only as outputs
		const u16 out = (val & 0x8000) && !(val & 0x4000) ? (val >> 4) & 0xF : 0;
		T1WriteWord(MMU.GBA_IOREG, IO_RCNT, (u16)((val & 0xC1F0) | (val & out) | (rcnt & 0xF & ~out)));
		return;
	}
	if (offset == IO_JOYCNT)         // bits 0-2 are flags, cleared by writing them
	{
		const u16 cur = T1ReadWord(MMU.GBA_IOREG, IO_JOYCNT);
		T1WriteWord(MMU.GBA_IOREG, IO_JOYCNT, (u16)((cur & 7 & ~val) | (val & 0x40)));
		return;
	}
	if (offset != IO_SIOCNT) { T1WriteWord(MMU.GBA_IOREG, offset, val); return; }

	const int mode = (val >> 12) & 3;
	if (mode < 2)                    // normal, 8 or 32 bits
	{
		val |= 0x0004;               // SI is high
		if ((val & 0x0080) && !s_sioLeft && (val & 0x0001))
			s_sioLeft = (mode ? 32 : 8) * ((val & 2) ? 8 : 64);
		if (!(val & 0x0080)) s_sioLeft = 0;
	}
	else
	{
		s_sioLeft = 0;
		if (mode == 2) val = (u16)((val & 0xFF03) | 0x000C);
		else val = (u16)((val & 0xFF8F) | 0x0020);   // UART: nothing received, everything sent
	}
	T1WriteWord(MMU.GBA_IOREG, IO_SIOCNT, val);
}

void gbaSioStep(int cycles)
{
	if (!s_sioLeft) return;
	if (s_sioLeft > (u32)cycles) { s_sioLeft -= cycles; return; }
	s_sioLeft = 0;
	const u16 cnt = T1ReadWord(MMU.GBA_IOREG, IO_SIOCNT);
	if (cnt & 0x1000) T1WriteLong(MMU.GBA_IOREG, IO_SIODATA, 0xFFFFFFFF);
	else              T1WriteWord(MMU.GBA_IOREG, IO_SIOSEND, 0x00FF);
	T1WriteWord(MMU.GBA_IOREG, IO_SIOCNT, (u16)(cnt & ~0x0080));
	if (cnt & 0x4000) gbaRequestIrq(1 << 7);
}

u32& gbaSioLeft() { return s_sioLeft; }

// A state of an older version, saved during a transfer: it ends at the next step.
void gbaSioLoaded()
{
	const u16 cnt = T1ReadWord(MMU.GBA_IOREG, IO_SIOCNT);
	s_sioLeft = (cnt & 0x2081) == 0x0081 ? 1 : 0;
}

static inline bool inSioRange(u32 off) { return off >= IO_SIODATA && off < IO_JOYSTAT + 2; }

// WAITCNT-driven cartridge bus timing.
GbaCartTiming gbaCartTiming;

void gbaWaitcntRecompute(u16 waitcnt)
{
	// GBATEK WAITCNT (0x04000204):
	//   0-1   SRAM Wait Control          (0..3 = 4,3,2,8 cycles)
	//   2-3   WS0 First (N) Access       (0..3 = 4,3,2,8 cycles)
	//   4     WS0 Second (S) Access      (0..1 = 2,1 cycles)
	//   5-6   WS1 First (N) Access       (0..3 = 4,3,2,8 cycles)
	//   7     WS1 Second (S) Access      (0..1 = 4,1 cycles)
	//   8-9   WS2 First (N) Access       (0..3 = 4,3,2,8 cycles)
	//   10    WS2 Second (S) Access      (0..1 = 8,1 cycles)
	//   14    prefetch buffer (gba_timing.h); 11-13, 15: PHI clock, GBA-CGB flag
	static const u8 firstAccessTable[4] = { 4, 3, 2, 8 };
	static const u8 ws0SecondTable[2]   = { 2, 1 };
	static const u8 ws1SecondTable[2]   = { 4, 1 };
	static const u8 ws2SecondTable[2]   = { 8, 1 };

	gbaCartTiming.sram    = firstAccessTable[waitcnt & 0x3];
	gbaCartTiming.romN[0] = firstAccessTable[(waitcnt >> 2) & 0x3];
	gbaCartTiming.romS[0] = ws0SecondTable[(waitcnt >> 4) & 0x1];
	gbaCartTiming.romN[1] = firstAccessTable[(waitcnt >> 5) & 0x3];
	gbaCartTiming.romS[1] = ws1SecondTable[(waitcnt >> 7) & 0x1];
	gbaCartTiming.romN[2] = firstAccessTable[(waitcnt >> 8) & 0x3];
	gbaCartTiming.romS[2] = ws2SecondTable[(waitcnt >> 10) & 0x1];
	gbaTimingRecompute(waitcnt);
}

void gbaWaitcntReset()
{
	gbaWaitcntRecompute(0x0000); // real hardware's post-reset WAITCNT value
}

u32 gbaCartRomAccessCycles(int region, int bits, bool sequential)
{
	if (bits <= 16)
		return sequential ? gbaCartTiming.romS[region] : gbaCartTiming.romN[region];
	// 32-bit cartridge access = two sequential 16-bit bus transfers
	// (GBATEK-documented): if the 32-bit access itself is sequential with
	// the previous bus access, both halves are S cycles; otherwise the
	// first half is N and the second (now following the first) is S.
	return sequential ? (u32)(2 * gbaCartTiming.romS[region])
	                  : (u32)(gbaCartTiming.romN[region] + gbaCartTiming.romS[region]);
}

u32 gbaSramAccessCycles()
{
	return gbaCartTiming.sram;
}

// After a store that may have reached IE or IME: see gbaIrqTakeable().
static inline void irqWindowCheck(u32 offset)
{
	if (((offset & ~1u) == IO_IE || (offset & ~1u) == IO_IME) && gbaIrqTakeable()) NDS_Reschedule();
}

static void gbaWaitcntWrite16(u16 val)
{
	T1WriteWord(MMU.GBA_IOREG, IO_WAITCNT, val);
	gbaWaitcntRecompute(val);
	if (gbaTiming.flush) NDS_Reschedule();   // gbaRunSegment() drops the code with the old costs
}

void gbaIoWrite8(u32 offset, u8 val)
{
	if (inSoundRange(offset)) { gbaApuIoWrite8(offset, val); return; }
	if (inDmaRange(offset)) { gbaDmaIoWrite8(offset, val); return; }
	if (inTimerRange(offset)) { gbaTimersIoWrite8(offset, val); return; }
	if (inSioRange(offset))
	{
		if ((offset & ~1u) == IO_KEYINPUT) return;                               // read only
		if ((offset & ~1u) == IO_KEYCNT) { gbaKeypadIoWrite8(offset, val); return; }
		const u16 cur = (offset & ~1u) == IO_JOYCNT ? 0 : T1ReadWord(MMU.GBA_IOREG, offset & ~1u);
		sioWrite16(offset & ~1u, (offset & 1) ? (u16)((cur & 0x00FF) | (val << 8)) : (u16)((cur & 0xFF00) | val));
		return;
	}
	if (offset == IO_WAITCNT || offset == IO_WAITCNT + 1)
	{
		u16 cur = T1ReadWord(MMU.GBA_IOREG, IO_WAITCNT);
		u16 merged = (offset == IO_WAITCNT) ? (u16)((cur & 0xFF00) | val) : (u16)((cur & 0x00FF) | (val << 8));
		gbaWaitcntWrite16(merged);
		return;
	}
	gbaPpuIoWrite8(offset, val);
	irqWindowCheck(offset);
}

void gbaIoWrite16(u32 offset, u16 val)
{
	if (inSoundRange(offset)) { gbaApuIoWrite16(offset, val); return; }
	if (inDmaRange(offset)) { gbaDmaIoWrite16(offset, val); return; }
	if (inTimerRange(offset)) { gbaTimersIoWrite16(offset, val); return; }
	if (inSioRange(offset))
	{
		if (offset == IO_KEYCNT) gbaKeypadIoWrite16(val);
		else if (offset != IO_KEYINPUT) sioWrite16(offset, val);
		return;
	}
	if (offset == IO_WAITCNT) { gbaWaitcntWrite16(val); return; }
	gbaPpuIoWrite16(offset, val);
	irqWindowCheck(offset);
}

void gbaIoWrite32(u32 offset, u32 val)
{
	if (inSoundRange(offset)) { gbaApuIoWrite32(offset, val); return; }
	if (inDmaRange(offset)) { gbaDmaIoWrite32(offset, val); return; }
	if (inTimerRange(offset))
	{
		gbaTimersIoWrite16(offset, (u16)val);
		gbaTimersIoWrite16(offset + 2, (u16)(val >> 16));
		return;
	}
	if (inSioRange(offset)) { gbaIoWrite16(offset, (u16)val); gbaIoWrite16(offset + 2, (u16)(val >> 16)); return; }
	if (offset == IO_WAITCNT)
	{
		// High half (0x206-0x207) is unused/PHI-clock-adjacent territory
		// real hardware doesn't expose meaningfully here; only the low
		// 16 bits (the actual WAITCNT register) matter.
		gbaWaitcntWrite16((u16)val);
		return;
	}
	gbaPpuIoWrite32(offset, val);
	irqWindowCheck(offset);
}
