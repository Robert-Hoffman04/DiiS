/****************************************************************************
 * DiiS - hang_report.h
 *
 * When one DS or GBA frame takes longer than 5 s, a file says where: every
 * thread's address and callers (two looks, 0.3 s apart: a loop moves, a wait does
 * not), the GPU's fences, status and FIFO pointers with the last commands it
 * read, both DS CPUs and the settings. It goes to crash.txt in DiiS's folder
 * (sd:/DiiS, or usb:; a test build: sd:/, an autotest: its output folder), over
 * the last one; if the frame ends after all, a line says so. Addresses: powerpc-eabi-addr2line -f -e <the build's elf>.
 *
 * Cost: hangFrameBegin / End are a store each; a thread wakes once a second to
 * compare a counter; 16 KB of stack, 6 KB for the text. The menu, loading a ROM
 * and savestates are outside the two calls and never count.
 *
 * -DDIIS_HANG_TEST=<frame>: that frame waits for a GPU fence never issued.
 ***************************************************************************/
#ifndef DIIS_HANG_REPORT_H
#define DIIS_HANG_REPORT_H

#include "types.h"

extern volatile u32 g_hangFrame;   // odd: inside a frame
static inline void hangFrameBegin() { g_hangFrame = g_hangFrame + 1; }
static inline void hangFrameEnd()   { g_hangFrame = g_hangFrame + 1; }

// Once, from the emulation thread, before its first frame. dir: where crash.txt goes.
void hangWatchStart(const char *dir);
void hangWatchThread(const char *name);   // from a thread: to be listed too

#endif // DIIS_HANG_REPORT_H
