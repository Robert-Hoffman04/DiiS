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

// From the emulated sound (DS or GBA, on the emulated timeline) to the 48 kHz the console plays.
//
// The emulation pushes samples into a ring as it goes; the audio thread takes blocks out. At full
// speed the two rates agree but for a trim of at most 0.4 %. When the game runs slower than real
// time, short stretches (8..23 ms) are played twice, joined where the two waveforms are most alike,
// so the pitch stays and nothing is torn; when it runs faster, stretches are left out the same way.

#ifndef SPU_OUT_H
#define SPU_OUT_H

#include "types.h"

#define SPU_OUT_RATE 48000

// Emulation thread.
void spuOutReset();                              // drop what is queued (reset, savestate load, ROM change)
void spuOutSetRate(u32 mHz);                     // of the samples pushed from here on, in 1/1000 Hz
void spuOutPush(const s16 *lr, u32 n);           // n stereo samples
void spuOutPause(bool on);                       // the emulation is paused: fades out, keeps what is queued, and fades in from there

// Audio thread: the next n stereo samples at 48 kHz.
void spuOutPull(s16 *lr, u32 n);

struct SpuOutStats
{
	u32 repeated, skipped;                       // joins made because the game was too slow / too fast
	u32 dry;                                     // blocks without any new sound: silence
	u32 dropped;                                 // samples pushed into a full ring
	u32 fill, fillMin;                           // samples queued after the last block, and the lowest of late
};
extern SpuOutStats g_spuOut;

#endif
