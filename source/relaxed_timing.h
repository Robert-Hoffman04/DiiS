/****************************************************************************
 * DiiS - relaxed_timing.h
 *
 * "Relaxed timing" (docs/ARCHITECTURE.md "Scheduler and cycle quotas"): three
 * runtime-switchable changes that let the DS scheduler loop (NDSSystem.cpp
 * NDS_exec() / armInnerLoop()) run fewer, longer iterations. All off = the
 * exact emulated timeline of a build without them. Any on = the same events,
 * in the same order per device, at slightly different cycles.
 *
 *   RT_GEDRAIN   a geometry-engine event executes the whole GXFIFO (up to a
 *                SWAP_BUFFERS) instead of 64 entries per event.
 *   RT_GESYNC    GXFIFO writes that find the geometry engine idle are executed
 *                as soon as the running CPU dispatch / DMA ends, inside the
 *                scheduler iteration, instead of through a sequencer event and
 *                a reschedule.
 *   RT_QUOTA     larger ARM9 cycle quota per JIT dispatch (RT_ARM9_QUOTA); a
 *                store that starts the divider / sqrt unit ends the dispatch,
 *                so busy-bit polls don't spin through it.
 *
 * Set with rtRequest(); NDS_exec() applies it at a frame boundary, so the
 * flags never change while a core runs. Generated JIT code doesn't depend on
 * them (the C helpers it calls and the dispatcher read them), so a change needs
 * no flush. GBA mode is not affected.
 ***************************************************************************/
#ifndef DIIS_RELAXED_TIMING_H
#define DIIS_RELAXED_TIMING_H

#include "types.h"

enum {
	RT_GEDRAIN = 1,
	RT_GESYNC  = 2,
	RT_QUOTA   = 4,
	RT_ALL     = 7,
};

// What the user-facing "Timing: Relaxed" setting turns on.
#ifndef RT_USER_SET
#define RT_USER_SET (RT_GEDRAIN | RT_GESYNC | RT_QUOTA)
#endif

// -DDIIS_RELAXED=<RT_* mask>: the flags a test build starts with (the library build takes them
// from config.ini / game.ini, a harness run from the "relaxed <mask>" command, an autotest
// playlist entry from its 5th field).
#ifndef DIIS_RELAXED
#define DIIS_RELAXED 0
#define DIIS_RELAXED_UNSET 1
#endif

#ifndef RT_ARM9_QUOTA
#define RT_ARM9_QUOTA 1024
#endif

extern u32 g_rtFlags;            // RT_*, fixed for the whole frame
extern s32 g_rtArm9QuotaCap;     // jitDispatchArm9() / jitRunArm9() quota cap
extern u32 g_rtGePending;        // RT_GESYNC: GXFIFO entries wait for the end of this dispatch

void rtRequest(u32 flags);       // applied by rtApplyPending()
void rtSetQuota(s32 cycles);     // RT_QUOTA's cap (test builds; default RT_ARM9_QUOTA)
void rtApplyPending();           // top of NDS_exec()

//--- diagnostics ------------------------------------------------------------
// -DDIIS_RTDIAG: counts and orders everything the flags could disturb (IRQs,
// DMAs, GXFIFO / IPC FIFO streams, event and IRQ lateness) and logs it to
// sd:/rtdiag.log. The hooks compile to nothing otherwise.
#ifdef DIIS_RTDIAG
enum { RTD_EV_DISPCNT, RTD_EV_DIV, RTD_EV_SQRT, RTD_EV_GXFIFO, RTD_EV_DMA0, RTD_EV_TIMER0 = RTD_EV_DMA0 + 8, RTD_EV_N = RTD_EV_TIMER0 + 8 };
bool rtdRaise(int proc, u32 flag);           // setIF() entry; false = mutation: swallow it
void rtdAck(int proc, u32 val);              // IF write, before it takes effect
void rtdIfSync(int proc, u32 before, u32 after);   // validateIF_arm9()
void rtdTaken(int proc);                     // IRQ exception entered
void rtdIrqPoll(u64 t9, u64 t7, bool hw);     // after every dispatch (hw: after execHardware)
void rtdEvent(int ev, u64 due);              // sequencer item triggered
void rtdLoop(bool resched);                  // one scheduler iteration ended
void rtdDispatch9(u32 budget, u32 cycles);
void rtdDma(int proc, int chan, int what, u32 words);   // what: 0 = copy started, 1 = stopped
void rtdGxPushed(u32 n);                     // the last n FIFO entries were just pushed
void rtdGxExec(u32 cmd, u32 param);          // one entry executed
bool rtdGxDrop();                            // mutation: lose this entry
bool rtdGxStall();                           // mutation: the GE doesn't run yet
void rtdGxBusy(u32 bits);                    // a GXSTAT read that only the queued busy bits kept waiting
void rtdGxIrq(int what);                     // GXFIFO IRQ request: 0 = raised, 1 = no-op skipped, 2 = raised by a GXSTAT write
void rtdGxLevel();                           // FIFO level after a push run
void rtdGxRan();                             // ... after a pop run
void rtdIpc(int proc, bool push, u32 val, u32 sizeAfter);
void rtdIpcClear(int proc);
void rtdTimerRead(int proc, int timer, u32 val);   // a guest read of a running timer
void rtdTimerWrite(int proc, int timer, u32 cnt, u32 reload);
void rtdRebase();                            // reset / savestate load
void rtdFrame();                             // end of NDS_exec()
void rtdInput(u16* keypad);                  // scripted input
void rtdCmd(const char* arg);                // harness "rtdiag ..."
void rtdAudio(u32 wanted, u32 got);          // samples played / of them real sound (sndogc.cpp)
#define RTD(x) x
#else
#define RTD(x)
#endif

#endif // DIIS_RELAXED_TIMING_H
