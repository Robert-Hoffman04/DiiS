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

#include "gba_timing.h"
#include "gba_io.h"
#ifdef DIIS_JIT
#include "jit/jit.h"
#endif

GbaTiming gbaTiming;
u32 gbaJitSite;

static u8 s_baked;       // bit n: compiled code holds the costs of WSn
static u16 s_waitcnt;
static struct { u32 cycles, first; bool any, store, branched; } s_acc = { 0, 0, false, false, true };

// What is left of a stall of w cycles, `have` halfwords already read: s cycles per halfword read ahead,
// one more for the first; the buffer holds 8.
static u32 stall(u32 w, u32 have, u32 s, u32& loads)
{
	u32 t = s + 1;
	loads = 1;
	while (t < w && loads < 8 - have) { t += s; loads++; }
	return w > t ? w - t : 0;
}

void gbaTimingRecompute(u16 waitcnt)
{
	GbaTiming& t = gbaTiming;
	const GbaCartTiming& c = gbaCartTiming;
	u8 n16[16] = { 0 }, s16[16] = { 0 }, n32[16] = { 0 }, s32w[16] = { 0 };
	n16[2] = s16[2] = 2; n32[2] = s32w[2] = 5;
	n32[5] = s32w[5] = n32[6] = s32w[6] = 1;
	u32 changed = ((s_waitcnt ^ waitcnt) & 0x4000) ? 7 : 0;
	s_waitcnt = waitcnt;
	for (int i = 0; i < 3; i++) {
		const u32 n = c.romN[i], s = c.romS[i], ns = n > s ? n - s : 0;   // (N < S: WS2 only, where no code runs)
		for (int r = 8 + 2 * i; r < 10 + 2 * i; r++) { n16[r] = n; s16[r] = s; n32[r] = n + 1 + s; s32w[r] = 2 * s + 1; }
		if (t.fetch[1][8 + 2 * i] != s || t.nonseq[i + 1] != ns) changed |= 1u << i;
		t.nonseq[i + 1] = ns;
		const u8 pf = (waitcnt & 0x4000) ? s : 0;
		if (pf && pf != t.prefetch[i + 1])
			for (u32 have = 0, loads; have < 8; have++)
				for (u32 w = 0; w < 32; w++) {
					t.stall[i + 1][have][w].left = stall(w, have, s, loads);
					t.stall[i + 1][have][w].end = 2 * (loads + have - 1);
				}
		t.prefetch[i + 1] = pf;
	}
	n16[14] = s16[14] = n32[14] = s32w[14] = n16[15] = s16[15] = n32[15] = s32w[15] = c.sram;   // 8-bit bus, one access whatever the size

	for (int r = 0; r < 16; r++) {
		t.fetch[0][r] = s32w[r]; t.fetch[1][r] = s16[r];
		t.next[r] = 1 + s32w[r];
		for (int cls = 0; cls < 4; cls++) {
			const u32 extra = t.prefetch[cls] && r < 8 ? GBA_STALL : t.nonseq[cls];
			for (int sz = 0; sz < 3; sz++) {
				const u32 w = sz == 2 ? n32[r] : n16[r];
				t.data[0][sz][cls][r] = w + 2 + extra;
				t.data[1][sz][cls][r] = w + 1 + extra;
			}
		}
	}
	for (int a = 0; a < 256; a++) {
		const int r = a & 15;
		t.branch[0][a] = 2 + n32[r] + s32w[r];
		t.branch[1][a] = 2 + n16[r] + s16[r];
	}
	const u8 pfEnd = t.pfEnd;   // (gbaTimingData() moves it)
	for (u32 cls = 0; cls < 4; cls++)
		for (u32 sz = 0; sz < 3; sz++)
			for (u32 r = 0; r < 16; r++) t.spin[cls][sz][r] = gbaTimingData(r << 24, 1u << sz, cls << 4 | GBA_SITE_FIRST, false);
	t.pfEnd = pfEnd;

	if (t.on && (changed & s_baked)) t.flush = true;
}

void gbaTimingSelect(bool on)
{
	if (on == gbaTiming.on) return;
	gbaTiming.on = on;
	gbaTiming.flush = true;
}

void gbaTimingFlush()
{
	gbaTiming.flush = false;
	s_baked = 0;
#ifdef DIIS_JIT
	jitCacheArm7.flushCache();
#endif
}

static u32 stallAny(u32 w, u32 site)
{
	if (w < 32) return gbaTimingStall(w, site);
	const u32 pc = site >> 7, dist = (u8)(gbaTiming.pfEnd - pc);
	const u32 have = dist < 16 && !(site & GBA_SITE_FIRST) ? dist >> 1 : 0;
	u32 loads;
	const u32 left = stall(w, have, gbaTiming.prefetch[(site >> 4) & 3], loads);
	gbaTiming.pfEnd = pc + 2 * (loads + have - 1);
	return left;
}

u32 gbaTimingWords(u32 addr, u32 site, bool store)
{
	const u32 r = (addr >> 24) & 15, d = gbaTiming.data[store][2][(site >> 4) & 3][r];
	const u32 w = (d & ~GBA_STALL) + (site & 15) * gbaTiming.next[r];
	return d & GBA_STALL ? stallAny(w, site) : w;
}

static inline void baked(u32 pc) { const u32 cls = gbaCodeClass(pc); if (cls) s_baked |= 1u << (cls - 1); }

// A shift by a register: one internal cycle.
static bool shiftByReg(bool thumb, u32 op)
{
	if (thumb) {
		if ((op & 0xFC00) != 0x4000) return false;
		const u32 a = (op >> 6) & 0xF;
		return a == 2 || a == 3 || a == 4 || a == 7;
	}
	return (op & 0x0E000090u) == 0x00000010u && (op & 0x01900000u) != 0x01000000u;   // (not BX, MRS, MSR)
}

u32 gbaTimingStatic(u32 pc, bool thumb, u32 op)
{
	baked(pc);
	const u32 c = 1 + gbaTiming.fetch[thumb][(pc >> 24) & 15];
	if (thumb && (op & 0xF800) == 0xF000) return 2 * c;       // BL: both halves
	return c + (shiftByReg(thumb, op) ? 1 : 0);
}

u32 gbaTimingBranch(u32 target, bool thumb)
{
	baked(target);
	return gbaTiming.branch[thumb][target >> 24];
}

u32 gbaTimingLiteral(u32 ea, u32 size)
{
	baked(ea);
	return gbaTiming.data[0][size >> 1][gbaCodeClass(ea)][(ea >> 24) & 15];
}

s32 gbaTimingMul(u32 pc)
{
	baked(pc);
	const u32 cls = gbaCodeClass(pc);
	return gbaTiming.prefetch[cls] ? -1 : gbaTiming.nonseq[cls];
}

void gbaTimingAccess(u32 addr, u32 bits, bool store)
{
	const u32 r = (addr >> 24) & 15;
	if (s_acc.any && s_acc.store == store) { s_acc.cycles += gbaTiming.next[r]; return; }
	if (s_acc.any) s_acc.cycles += gbaTiming.data[1][bits >> 4][0][r];     // SWP's store
	else { s_acc.cycles = gbaTiming.data[store][bits >> 4][0][r]; s_acc.first = r; }
	s_acc.any = true;
	s_acc.store = store;
}

u32 gbaTimingInsn(u32 op, u32 pc, bool thumb, bool executed, u32 next, bool nextThumb, u32 c)
{
	const GbaTiming& t = gbaTiming;
	const u32 cls = gbaCodeClass(pc);
	u32 total = 1 + t.fetch[thumb][(pc >> 24) & 15];
	if (executed) {
		u32 w = 0;
		bool rom = false;
		if (thumb ? (op >> 8) == 0xDF : ((op >> 24) & 0xF) == 0xF) { s_acc.any = false; s_acc.branched = true; return c; }   // SWI: the BIOS call's own count
		if (s_acc.any) { w = s_acc.cycles; rom = s_acc.first >= 8; }
		else if (thumb ? (op & 0xFFC0) == 0x4340 : (op & 0x0F0000F0u) == 0x00000090u) w = c - 1;                 // MUL: 1..6
		else if (shiftByReg(thumb, op)) total++;
		if (w) {
			if (t.prefetch[cls] && !rom) w = stallAny(w, gbaTimingSite(pc, s_acc.branched, 1));
			else w += t.nonseq[cls];
			total += w;
			s_acc.branched = false;
		}
		if (next != pc + (thumb ? 2 : 4)) { total += t.branch[nextThumb][next >> 24]; s_acc.branched = true; }
	}
	s_acc.any = false;
	return total;
}
