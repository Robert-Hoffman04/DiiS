/****************************************************************************
 * DiiS - mem_track.h
 *
 * Heap state over a session. One process plays many ROMs, and a GBA ROM needs up
 * to 32 MB in one piece, so nothing a game made may outlive it.
 *
 * memFreeInfo(): total free bytes (never-used arena2 plus the heap's free chunks)
 * and the largest block malloc can still return (probed). The autotest logs both
 * in status.log at the end of every entry and, inside NDS_LoadROM(), once the last
 * game's memory is released ("MEM" lines): the second number must not shrink.
 *
 * memHeapMap(): what splits the free memory, in any build (the autotest: when a game does not load).
 *
 * -DDIIS_MEMTRACK (the Makefile then links malloc & co. through --wrap): every live
 * allocation with its three innermost callers; memTrackDump() lists them summed by
 * caller, biggest first (powerpc-eabi-addr2line -f -e diis.elf).
 ***************************************************************************/
#ifndef DIIS_MEM_TRACK_H
#define DIIS_MEM_TRACK_H

#include "types.h"

void memFreeInfo(u32 *freeBytes, u32 *largest);
// Is that much free, in one piece of `largest`? If not, the store of compiled code (jit_store.h) is given back first.
bool memMakeRoom(u32 freeBytes, u32 largest);

// Map of the heap in MEM2, a line per call of out(): each free piece of 64 KB and more with the blocks in use before it.
void memHeapMap(void (*out)(const char *fmt, ...));

// NDS_LoadROM(): the last game's memory is released, the next one's not yet made.
extern void (*g_memReleasedHook)();

#ifdef DIIS_MEMTRACK
#include <stdio.h>
void memTrackDump(FILE *f, u32 minBytes);   // callers holding >= minBytes
#endif

#endif // DIIS_MEM_TRACK_H
