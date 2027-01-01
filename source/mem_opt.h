/****************************************************************************
 * DiiS - mem_opt.h
 *
 * Runtime switches for changes that only move CPU memory stalls: same results,
 * same emulated timeline, whatever the mask (docs/ARCHITECTURE.md "CPU memory
 * stalls"). All on by default (real Wii: MKDS 27.85 -> 22.98 ms, Spirit Tracks
 * 14.98 -> 13.68, SM64 stage 13.27 -> 11.96). A/B: an autotest playlist line's
 * 8th field or harness PKT_CTRL "memopt <mask>".
 *
 *   MO_L2FETCH64  the L2 fetches 64-byte lines instead of 32-byte sectors, with
 *                 dual castout buffers and miss-under-miss (libogc L2Enhance()).
 *                 One way: the 750CL manual forbids turning these HID4 features
 *                 off again, so it stays on until the console resets. moBoot() turns it
 *                 on before anything else runs; an autotest leaves it to its first entry
 *                 that wants it, so that entries before that one run without.
 *   MO_LANEPF     the 3D stream lane's draw touches its vertices ahead (dcbt).
 *   MO_PADSKIP    the 3D layer texture's padding rows are cleared and flushed once
 *                 per buffer, not on every alpha frame.
 *   MO_LANEMEM1   the 3D stream lane's vertices and runs live in MEM1 (its misses cost a
 *                 third of MEM2's) instead of the heap's MEM2 part. moBoot() reserves the 688 KB.
 *
 * moBoot() also gives DS main RAM, ITCM and DTCM their MEM1 before any other allocation, so
 * no growth of the heap or of the reservation can push them into MEM2.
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

// The mask a build starts with (MO_ALL as a number: the preprocessor reads it below).
#ifndef DIIS_MEMOPT
#define DIIS_MEMOPT 15
#endif

// Whether moBoot() takes the MO_LANEMEM1 memory: builds whose mask can change at run time.
#if defined(DIIS_AUTO_PLAYLIST) || defined(DIIS_HARNESS) || (DIIS_MEMOPT & 8)
#define MO_MEM1_RESERVE 1
#endif

// MO_LANEPF's distance in bytes.
#ifndef MO_LANEPF_DIST
#define MO_LANEPF_DIST 64
#endif

extern u32 g_memOpt;      // MO_*
extern u32 g_moLanePf;    // bytes gxDs3dLaneDraw touches ahead of a vertex; 0: the vertex itself (off)

// First thing in main(): one MEM1 block with DS main RAM, the TCMs and the ARM9 BIOS (moDsMem),
// behind it the lane's memory if both XFBs still fit after it, then the build's mask.
void moBoot();
enum { MO_DS_MAIN = 0, MO_DS_ITCM = 0x400000, MO_DS_BIOS = 0x408000, MO_DS_DTCM = 0x410000, MO_DS_BYTES = 0x414000 };
u8 *moDsMem();                    // 64 KB aligned (as MO_DS_ITCM and MO_DS_DTCM in it), NULL: none, MMU_Alloc() uses the heap
enum { MO_LANE_BYTES = 688 * 1024, MO_LANE_RING_BYTES = 560 * 1024 };
u8 *moLaneMem();                  // the lane's block (gfx3d.cpp: the vertex ring, then the runs of lists 0 / 1), NULL without it
u32 moLaneBytes();                // MO_LANE_BYTES, or MO_LANE_RING_BYTES when only the ring fits MEM1 (a release's static data), or 0
u8 *moMem2(u32 bytes);            // MEM2 that is kept for good, whether or not malloc still has MEM1
// Where it all ended up. False: something that must be in MEM1 is not (or the lane's memory did not fit).
bool moBootInfo(char *buf, int len);

void moRequest(u32 mask);   // main thread, between frames; MO_L2FETCH64 can only be added

#endif // DIIS_MEM_OPT_H
