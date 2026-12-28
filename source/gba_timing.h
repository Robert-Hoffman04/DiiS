#ifndef GBA_TIMING_H
#define GBA_TIMING_H

#include "types.h"

// Cycles of the GBA's CPU, for the interpreter and the JIT alike.
//
// Every instruction costs 1 + the wait states of its own fetch (sequential; the cartridge bus is 16 bits
// wide, so an ARM opcode is two accesses). A data access adds its wait states + 2 (load) or + 1 (store);
// the fetch after it is no longer sequential, so code in the cartridge also pays N - S. A multiplication
// adds its 1..6 internal cycles + N - S, a shift by a register 1, a taken branch 2 + N + S at its target.
//
// WAITCNT bit 14, the prefetch buffer: while the CPU is busy elsewhere than on the cartridge bus, up to
// 8 halfwords are read ahead. So the access takes what is left after the fetches that fit into it, and
// the N - S goes away (the next fetches are charged as usual: they are the ones taken off here).
struct GbaStall { u8 left, end; };
struct GbaTiming
{
	u8 data[2][3][4][16];    // [store][size >> 1][code class][address >> 24]: cycles a data access adds; GBA_STALL: without N - S, prefetch works
	u8 spin[4][3][16];       // the same, final, for a load that is the only access of its loop
	u8 next[16];             // each further word of an LDM / STM, by region
	u8 branch[2][256];       // [THUMB][target >> 24]: cycles a taken branch adds
	u8 fetch[2][16];         // [THUMB][pc >> 24]: wait states of a sequential fetch
	u8 nonseq[4];            // N - S by code class: 0 = not in the cartridge, 1..3 = WS0..WS2
	u8 prefetch[4];          // S by code class while the prefetch buffer works, else 0
	u8 pfEnd;                // low byte of the address up to which the prefetch buffer has read
	bool on;                 // off: the DS's flat costs, as before (kGxOldGbaWait)
	bool flush;              // costs in compiled code are out of date: gbaTimingFlush() between two dispatches
	GbaStall stall[4][8][32];   // [code class][halfwords already read][cycles]: what is left of it, and up to where was read
};
extern GbaTiming gbaTiming;

void gbaTimingRecompute(u16 waitcnt);
void gbaTimingSelect(bool on);
void gbaTimingFlush();

inline u32 gbaCodeClass(u32 pc) { const u32 r = pc >> 24; return r >= 0x08 && r <= 0x0D ? (r - 6) >> 1 : 0; }

// ---- data accesses ----
// `site` of an access: bits 0-3 words - 1, 4-5 code class, 6 first access since a branch, 7-14 pc.
#define GBA_SITE_FIRST 0x40
#define GBA_STALL 0x80
inline u32 gbaTimingSite(u32 pc, bool first, u32 words)
{
	return (pc & 0xFF) << 7 | gbaCodeClass(pc) << 4 | (first ? GBA_SITE_FIRST : 0) | (words - 1);
}
// What a stall of `w` cycles (< 32) costs with the prefetch buffer at work.
inline u32 gbaTimingStall(u32 w, u32 site)
{
	const u32 dist = (u8)(gbaTiming.pfEnd - (site >> 7));
	const u32 have = dist < 16 && !(site & GBA_SITE_FIRST) ? dist >> 1 : 0;   // what an earlier stall has left in the buffer
	const GbaStall& s = gbaTiming.stall[(site >> 4) & 3][have][w];
	gbaTiming.pfEnd = s.end + (site >> 7);
	return s.left;
}
u32 gbaTimingWords(u32 addr, u32 site, bool store);   // LDM / STM
// (small on purpose: compiled code comes here for each access)
FORCEINLINE u32 gbaTimingData(u32 addr, u32 size, u32 site, bool store)
{
	if (site & 15) return gbaTimingWords(addr, site, store);
	const u32 d = gbaTiming.data[store][size >> 1][0][(site & 0x30) | ((addr >> 24) & 15)];
	return d & GBA_STALL ? gbaTimingStall(d & ~GBA_STALL, site) : d;
}

// Set while compiled code reads or writes outside of work RAM: the access's site, | GBA_SITE_JIT. Its low PC bits and
// R15 (the last target of a computed branch) give the instruction (gbaOpenBus()); the cycles are in the trace's frame.
#define GBA_SITE_JIT 0x10000
extern u32 gbaJitSite;

// ---- JIT, compile time ---- (these note which cartridge timing ends up in compiled code)
u32 gbaTimingStatic(u32 pc, bool thumb, u32 op);          // without data accesses, multiplier and branch
u32 gbaTimingBranch(u32 target, bool thumb);
u32 gbaTimingLiteral(u32 ea, u32 size);                   // a load from the area `ea` is in, known now: the cartridge, or work RAM by code there
s32 gbaTimingMul(u32 pc);                                 // N - S, or -1: the prefetch buffer hides the multiplier

// ---- interpreter ----
void gbaTimingAccess(u32 addr, u32 bits, bool store);     // a data access of the running instruction
// Cycles of the instruction that has just run; `c` is its handler's count, `executed` false when its condition failed.
// (a BIOS call's count is that of the whole call: bios_gba.cpp)
u32 gbaTimingInsn(u32 op, u32 pc, bool thumb, bool executed, u32 next, bool nextThumb, u32 c);

// CPU cycles until the PPU, the timers and the IRQs have their next turn (gbaRunSegment()), at least 1. For
// an instruction the interpreter runs from armInnerLoop(), as every SWI is.
u32 gbaCyclesLeft();

// CPU cycles of the running segment so far (exact in the interpreter; in compiled code without those of the running block
// that it has not added up yet), for the registers that count on between two turns.
u32 gbaCyclesDone();

#endif
