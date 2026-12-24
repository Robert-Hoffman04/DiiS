/****************************************************************************
 * DiiS ARM7 / ARM9 JIT
 *
 * jit_differential.h
 *
 * Interpreter-vs-JIT comparison of every JIT dispatch, compiled only with
 * -DJIT_DIFFERENTIAL_TESTING. Nothing of the JIT is switched off or replaced
 * for it: the dispatch fast path, the memory thunks with their I/O shortcuts,
 * the IRQ store refusal and the chain yields are the shipped ones.
 *
 * jitDispatchArm9/7() (jit_dispatch.h) bracket each dispatch:
 *
 *  1. The JIT runs first, for real and once. Its RAM stores are journalled;
 *     every access outside RAM is logged as an event (address, size, value, in
 *     order).
 *  2. RAM, the CPU and cp15 go back to the state before the dispatch, and the
 *     interpreter runs the same number of instructions. Its accesses outside RAM
 *     touch no device: a load takes the logged value, a store is checked against
 *     the log.
 *  3. Registers (all banks), CPSR / SPSR, PC, halt state, every RAM byte either
 *     side wrote and the event list are compared; then the JIT's state is put
 *     back and emulation goes on from it.
 *
 * Step 2 checks which access is made with which value. That an I/O shortcut
 * does the same to the device as the generic code is checked at the access
 * itself (jitDiffFastBegin() / End()): the generic path runs first on a saved
 * copy of the registers concerned, geometry commands only recorded, then the
 * shortcut for real.
 *
 * The replay also tells when the interpreter would have taken an IRQ in the
 * middle of a dispatch (irqMissed). Cycle counts are only reported (cycDrift):
 * compiled code assumes main-RAM timing.
 *
 * Every dispatch is counted as compared, or as skipped with its reason: GBA (its
 * memory path has no hooks), log overflow, a memory remap inside the run, or
 * nothing run (the interpreter took the instruction).
 ***************************************************************************/

#ifndef DIIS_JIT_DIFFERENTIAL_H
#define DIIS_JIT_DIFFERENTIAL_H

#include "../types.h"

#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)

// A dispatch of core `proc` (ARMCPU_*) from here to jitDiffEnd(), which gets its
// return value. jitDiffRan() adds the guest instructions of one trace run (or of
// an interpreter step inside the dispatch).
void jitDiffBegin(int proc);
void jitDiffEnd(int proc, u32 cycles);
void jitDiffRan(u32 instructions);

// Hooks of the MMU choke points (_MMU_read* / _MMU_write*, MMU.h), CPU data
// accesses only. Read: true = *val is the result. Write: false = done with.
bool jitDiffRead(int proc, u32 addr, u32 size, u32* val);
bool jitDiffWrite(int proc, u32 addr, u32 val, u32 size);
// An inline RAM store of compiled code is about to happen (JitCpuProfile::journalNote).
void jitDiffJournalNote(int proc, u32 addr, u32 size);

// An I/O access through a JIT shortcut instead of the choke points. A load is
// reported after it, with its value. A store (of n words for the GXFIFO block
// store) is bracketed by Begin / End; Cancel if the shortcut did not take it.
void jitDiffFastRead(int proc, u32 addr, u32 val, u32 size);
void jitDiffFastBegin(int proc, u32 addr, const u32* vals, u32 n, u32 size);
void jitDiffFastEnd();
void jitDiffFastCancel();
// gfx3d_sendCommand*(): true = only recorded, do not execute.
bool jitDiffGx(u32 port, u32 val);
// The same from the ARM9 memory thunks (jitEmitMemThunks()).
void jitDiffThunkRead9(u32 addr, u32 val, u32 size);
void jitDiffThunkBegin9(u32 addr, u32 val, u32 size);

#endif

#endif // DIIS_JIT_DIFFERENTIAL_H
