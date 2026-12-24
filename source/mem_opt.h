/****************************************************************************
 * DiiS - mem_opt.h
 *
 * Runtime switches for changes that only move CPU memory stalls: same results,
 * same emulated timeline, whatever the mask (docs/ARCHITECTURE.md "CPU memory
 * stalls"). Dolphin models no caches, so each one is A/B'd on a real Wii: an
 * autotest playlist line's 8th field or harness PKT_CTRL "memopt <mask>".
 *
 *   MO_L2FETCH64  the L2 fetches 64-byte lines instead of 32-byte sectors, with
 *                 dual castout buffers and miss-under-miss (libogc L2Enhance()).
 *                 One way: the 750CL manual forbids turning these HID4 features
 *                 off again, so it stays on until the console resets.
 *   MO_LANEPF     the 3D stream lane's draw touches its vertices ahead (dcbt).
 *   MO_PADSKIP    the 3D layer texture's padding rows are cleared and flushed once
 *                 per buffer, not on every alpha frame.
 *   MO_LANEMEM1   the 3D stream lane's vertices and runs live in MEM1 (its misses cost a
 *                 third of MEM2's) instead of the heap's MEM2 part. The ~690 KB are
 *                 reserved at boot (moReserveMem1()) in builds that can turn it on; what
 *                 they push into MEM2 is cold (I/O register pages, BIOS, firmware).
 ***************************************************************************/
#ifndef DIIS_MEM_OPT_H
#define DIIS_MEM_OPT_H

#include "types.h"

enum {
	MO_L2FETCH64 = 1,
	MO_LANEPF    = 2,
	MO_PADSKIP   = 4,
	MO_LANEMEM1  = 8,
	MO_ALL       = 15,
};

// The mask a build starts with (until the real-Wii A/B: none).
#ifndef DIIS_MEMOPT
#define DIIS_MEMOPT 0
#endif

// Whether moReserveMem1() takes the MO_LANEMEM1 memory: builds whose mask can change at run time.
#if defined(DIIS_AUTO_PLAYLIST) || defined(DIIS_HARNESS) || (DIIS_MEMOPT & 8)
#define MO_MEM1_RESERVE 1
#endif

// MO_LANEPF's distance in bytes.
#ifndef MO_LANEPF_DIST
#define MO_LANEPF_DIST 64
#endif

extern u32 g_memOpt;      // MO_*
extern u32 g_moLanePf;    // bytes gxDs3dLaneDraw touches ahead of a vertex; 0: the vertex itself (off)

// Called by MMU_Alloc() straight after DS main RAM (which must win the MEM1 it needs): bytes of
// MEM1 for the lane, 32-byte aligned, or none if they are not left. moMem1() hands it out once per
// slot (0, 1: the two regular lists), NULL without it.
void moReserveMem1();
u8 *moMem1(int slot, u32 bytes);

void moRequest(u32 mask);   // main thread, between frames; MO_L2FETCH64 can only be added

#endif // DIIS_MEM_OPT_H
