/****************************************************************************
 * DiiS JIT
 *
 * jit_store.h -- copies of compiled ARM9 blocks in MEM2
 *
 * A game whose code does not fit the ARM9 arena (GTA Chinatown Wars runs ~10 MB
 * of compiled code, the arena holds 5) fills it every few seconds. The flush that
 * follows used to compile thousands of blocks again from the same bytes, 60-120 ms
 * at a time. From the first such flush on, every compiled block is also copied here,
 * and jitCompileTrace() takes the copy back if the guest code is still the same,
 * byte for byte. That covers blocks lost to a flush, a hash collision, a store next
 * to them or an overlay loaded over them; a changed block is compiled as before.
 *
 * What a block's code depends on besides its own bytes (DTCM window, cp15's TCM
 * registers, the WRAM maps) is changed only together with a JITCache::flushCache()
 * that also empties the store.
 ***************************************************************************/

#ifndef DIIS_JIT_STORE_H
#define DIIS_JIT_STORE_H

#include "jit_cache.h"

// Off where compiled code holds counters or lives in a second copy.
#if !defined(JIT_CODE_STATS) && !defined(JIT_ILINE_STATS) && !defined(JIT_NO_STORE)
#define JIT_STORE 1
#else
#define JIT_STORE 0
#endif

#ifndef JIT_STORE_MAX
#define JIT_STORE_MAX	(12 * 1024 * 1024)	// taken from the heap at the first full arena
#endif
#ifndef JIT_STORE_KEEP
#define JIT_STORE_KEEP	(10 * 1024 * 1024)	// heap left free for everything else
#endif
#define JIT_STORE_MIN	(1024 * 1024)		// not worth it below

void jitStoreOpen();     // the arena is full: allocate, once per game
u32  jitStoreGeneration();   // 1-7, another one each time the store is opened or emptied; 0 = closed
void jitStoreEmpty();
void jitStoreClose();    // gives the memory back
void jitStoreSave(const JITCache& cache, u32 pc, bool thumb, u32 insns, const u32* code, u32 words);
// The block at pc back in the arena and registered, or null.
BasicBlock* jitStoreLoad(JITCache& cache, u32 pc, bool thumb);

#endif
