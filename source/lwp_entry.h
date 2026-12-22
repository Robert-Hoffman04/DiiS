/*
    This file is part of DeSmuMEWii

    DeSmuMEWii is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.
*/

// Entry wrapper for every thread that is ever joined:
//   LWP_CreateThread(&t, lwpEntry<thread_fn>, ...)
//
// libogc switches the FPU lazily: SPRG3 is the thread whose registers are in the FPU, and the next
// other thread to use it first saves them into that thread's context (FPSCR, FPRs and paired singles,
// 552 bytes of the KThread). A thread that exits stays the owner, and LWP_JoinThread() frees its
// KThread: the next floating-point instruction anywhere then writes 552 bytes over whatever the
// heap has put there. When that was the KThread of a new thread, the scheduler's thread list was gone
// (the savestate-load hang). So a thread gives the FPU up as the last thing it does.
#ifndef LWP_ENTRY_H
#define LWP_ENTRY_H

#include <gccore.h>
#include <ogc/machine/processor.h>

static inline void lwpReleaseFpu()
{
	u32 level;
	_CPU_ISR_Disable(level);
	if (mfspr(SPRG3) == mfspr(SPRG2)) {	// owner == this thread
		mtspr(SPRG3, 0);
		mtmsr(mfmsr() & ~MSR_FP);	// a later use traps and takes it again
	}
	_CPU_ISR_Restore(level);
}

template<void *(*FN)(void *)> void *lwpEntry(void *arg)
{
	// Not inlined: FN's epilogue may restore FPRs, which must come before the release.
	void *(*volatile fn)(void *) = FN;
	void *ret = fn(arg);
	lwpReleaseFpu();
	return ret;
}

#endif
