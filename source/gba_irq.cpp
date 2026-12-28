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

// Shared GBA interrupt-delivery HLE. This is not a real
// ARM-level IRQ exception -- GBA mode direct-boots with no BIOS code loaded
// (bios_gba.cpp is function-level HLE, same as the rest of GBA BIOS
// support), so there is no BIOS IRQ vector stub to jump to and no way to
// reach a game's real interrupt-service-routine pointer (0x03007FFC)
// through the normal architectural path. What *does* already exist is
// bios_gba.cpp's Halt/IntrWait HLE (gba_wait4IRQ/gba_IntrWait), which parks
// the CPU (NDS_ARM7.waitIRQ) and wakes it by polling a BIOS-convention flag
// word at 0x03007FF8 -- exactly what the real BIOS's IRQ trampoline would
// have ORed into on return from a real handler. gbaRequestIrq() stands in
// for that trampoline: it raises IF, and if IE/IME both allow the bit(s)
// through, acks them (write-1-to-clear, matching real BIOS behavior) and
// ORs the serviced bits into 0x03007FF8, un-parking the CPU. That is
// enough to unblock the extremely common IntrWait()-paced main loop used
// by essentially every commercial game, but NOT enough for a game that
// installs and relies on a real custom ISR instead of polling through
// Halt/IntrWait -- that still needs a real BIOS IRQ-trampoline HLE
// (installing a vector at 0x18/branching to [0x03007FFC]).
//
// A real ARM-level dispatch (armcpu_irqException() jumping to a hand-
// written trampoline at GBA_BIOS+0x18, calling through [0x03007FFC]) was
// first prototyped and tested live against Minish Cap in an earlier
// session: it reliably corrupted execution within the first second (PC
// drifting into garbage, floods of "Undefined instruction") even when
// gated on the ISR pointer being non-null. That attempt called
// armcpu_irqException() directly from gbaRequestIrq() -- which is itself
// reachable from a register-write handler (gba_dma.cpp's doTransfer(),
// for an immediate-timing DMA with IRQ-on-completion) while armcpu_exec()
// is still on the call stack mid-instruction. Firing a real mode-switch/
// PC-redirect exception in the middle of an in-flight instruction handler
// corrupts armcpu_exec()'s own unconditional post-execute
// armcpu_prefetch() call (it prefetches again, from the *new* IRQ-vector
// PC, immediately after armcpu_irqException() already prefetched once) --
// a real double-prefetch/PC-drift bug, not a trampoline-encoding bug. DS
// mode's equivalent (execHardware_interrupts()) never has this problem:
// it's called only from NDS_exec's own for(;;) loop, strictly between
// armInnerLoop() invocations, never nested inside one.
//
// Fixed by splitting delivery into two phases: gbaRequestIrq() (below)
// still only ever raises IF/ORs the BIOS-convention flag word/un-parks
// the CPU -- safe to call from anywhere, including mid-instruction, same
// as before. The actual armcpu_irqException() call now lives in
// gbaIrqDispatchIfPending() (bottom of this file), which gbaExecFrame()
// (NDSSystem.cpp) calls only at its own per-HDraw/HBlank chunk
// boundaries -- structurally the same position execHardware_interrupts()
// already occupies relative to armInnerLoop on the DS side.
//
// Originally lived inline in gba_ppu.cpp (VBlank-only); pulled out here
// once timers/keypad/DMA needed the exact same delivery mechanism for
// their own IE/IF bits.

#include "gba_irq.h"
#include "bios_gba.h"
#include "MMU.h"
#include "mem.h"
#include "armcpu.h"
#include "NDSSystem.h"
#include <string.h>

enum { IO_IE = 0x200, IO_IF = 0x202, IO_IME = 0x208 };

static inline u16 io16(u32 off) { return T1ReadWord(MMU.GBA_IOREG, off); }
static inline void io16w(u32 off, u16 v) { T1WriteWord(MMU.GBA_IOREG, off, v); }

void gbaRequestIrq(u16 bits)
{
	u16 ifr = (u16)(io16(IO_IF) | bits);
	io16w(IO_IF, ifr);

	u16 ie = io16(IO_IE);
	u16 ime = io16(IO_IME);
	u16 serviced = ie & ifr;
	// Halt ends on IE & IF alone: IME, CPSR.I and what the ISR does play no part.
	if (serviced) NDS_ARM7.waitIRQ = FALSE;
	if (serviced && (ime & 1))
	{
		// Once a real handler is installed, gbaIrqDispatchIfPending() will
		// deliver a genuine ARM exception into it on the next chunk
		// boundary, and it is the GAME's own ISR that must ack IF
		// (write-1-to-clear) and OR the BIOS-convention flag word at
		// 0x03007FF8 -- exactly as it would on real hardware. Pre-acking
		// IF here would make the real ISR observe IF==0 and conclude
		// there's nothing to service, silently skipping its own
		// bookkeeping (this was found live: Minish Cap's ISR never set
		// its own "work pending" flag because this HLE had already
		// zeroed IF out from under it). Only fall back to doing the
		// ack/flags-word HLE ourselves while no real handler exists yet,
		// so Halt/IntrWait-paced code occurring before the game installs
		// its handler still gets unblocked.
		if (T1ReadLong(MMU.GBA_IWRAM, 0x7FFC) == 0)
		{
			io16w(IO_IF, (u16)(ifr & ~serviced)); // BIOS-standard ack (write-1-to-clear)
			u32 flags = T1ReadLong(MMU.GBA_IWRAM, 0x7FF8);
			T1WriteLong(MMU.GBA_IWRAM, 0x7FF8, flags | serviced);
		}
		if (!NDS_ARM7.CPSR.bits.I) NDS_Reschedule();   // raised by a CPU store (immediate DMA): deliver it now
	}
}

// The BIOS's own IRQ entry, at the BIOS's addresses (armcpu->intVector is 0 for the ARM7, so
// armcpu_irqException() jumps to 0x18): a handler finds R0 = 0x04000000 and LR = 0x138 as on hardware.
//   018 b    0x128
//   128 push {r0-r3,r12,lr}
//   12C mov  r0, #0x04000000
//   130 add  lr, pc, #0
//   134 ldr  pc, [r0, #-4]      ; the handler, at the 0x03FFFFFC mirror of 0x03007FFC
//   138 pop  {r0-r3,r12,lr}
//   13C subs pc, lr, #4
// It must not read data from the BIOS: such a read gets gbaBiosLatch().
static const u32 s_entry[6] = { 0xE92D500F, 0xE3A00301, 0xE28FE000, 0xE510F004, 0xE8BD500F, 0xE25EF004 };

static u32 s_biosLatch, s_irqSp;

void gbaIrqInstallTrampoline()
{
	T1WriteLong(MMU.GBA_BIOS, 0x18, 0xEA000042);
	for (int i = 0; i < 6; i++) T1WriteLong(MMU.GBA_BIOS, 0x128 + i * 4, s_entry[i]);
	// where a handler running in a state saved by an older version returns to
	T1WriteLong(MMU.GBA_BIOS, 0x2C, s_entry[4]);
	T1WriteLong(MMU.GBA_BIOS, 0x30, s_entry[5]);
	// where a BIOS call that lasts can be interrupted (bios_gba.cpp)
	T1WriteLong(MMU.GBA_BIOS, GBA_BIOS_WAIT,    0xEFF00000);
	T1WriteLong(MMU.GBA_BIOS, GBA_BIOS_CPUSET,  0xEFF10000);
	T1WriteLong(MMU.GBA_BIOS, GBA_BIOS_FASTSET, 0xEFF20000);
	s_biosLatch = BIOS_LATCH_BOOT;
}

void gbaBiosLatchSet(u32 opcode) { s_biosLatch = opcode; }
u32& gbaBiosLatchSp() { return s_irqSp; }

u32 gbaBiosLatch()
{
	// The return from an IRQ is ordinary code nobody watches: the IRQ stack is back where it was.
	const u32 sp = NDS_ARM7.CPSR.bits.mode == IRQ ? NDS_ARM7.R[13] : NDS_ARM7.R13_irq;
	if (s_biosLatch == BIOS_LATCH_IRQ && sp == s_irqSp) s_biosLatch = BIOS_LATCH_IRQ_DONE;
	return s_biosLatch;
}

bool gbaIrqTakeable()
{
	// CPSR.I: armcpu_irqException's own gate, checked early to avoid touching state for nothing
	return (io16(IO_IE) & io16(IO_IF)) && (io16(IO_IME) & 1) && !NDS_ARM7.CPSR.bits.I;
}

bool gbaIrqDispatchIfPending()
{
	if (!gbaIrqTakeable()) return false;

	// Defensive: only take the real exception if the game has actually
	// registered a handler pointer. On real hardware an enabled-but-
	// unhandled IRQ would still fire and jump through whatever garbage is
	// at 0x03007FFC (matching hardware misbehavior, not a documented
	// simplification we'd want) -- but every commercial game that enables
	// an IRQ source sets this up during init well before that source can
	// fire, so in practice this only guards the narrow window between
	// IE being set and the handler pointer being written.
	if (T1ReadLong(MMU.GBA_IWRAM, 0x7FFC) == 0) return false;

	armcpu_irqException(&NDS_ARM7);
	s_biosLatch = BIOS_LATCH_IRQ;
	s_irqSp = NDS_ARM7.R[13];
	return true;
}
