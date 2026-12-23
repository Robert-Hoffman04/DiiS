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

#ifndef GBA_APU_H
#define GBA_APU_H

#include "types.h"

class EMUFILE;

// GBA APU: DirectSound (FIFO A/B, SOUNDCNT_H's DMA Sound A/B), the two
// DMA-fed 8-bit PCM channels, and the four PSG channels (square with sweep,
// square, wave, noise: SOUND1..4CNT, wave RAM) through SOUNDCNT_L/H/X.
//
// Output timing: each DirectSound channel's current sample only changes
// when its selected timer overflows (gbaApuOnTimerOverflow, called from
// gba_timers.cpp). gbaApuStep() renders that on the emulated timeline at
// the SPU's sample rate into a ring, which SPU.cpp's isGBA branch in
// SPU_Emulate_user() plays through gbaApuOutput().

void gbaApuReset();

void gbaApuIoWrite8(u32 offset, u8 val);
void gbaApuIoWrite16(u32 offset, u16 val);
void gbaApuIoWrite32(u32 offset, u32 val);

// Called from gba_timers.cpp's overflow(timer): pops one byte from
// whichever FIFO(s) this timer drives per SOUNDCNT_H's timer-select bits
// and latches it as that channel's current output sample; once a FIFO
// drops to half empty (<=16 of its 32 bytes), requests a DMA refill via
// gbaDmaOnFifoTrigger (gba_dma.h).
void gbaApuOnTimerOverflow(int timer);

// gbaTimersStep(): the cycle within the current step at which the next overflow happens, and the
// end of a step of `cycles` GBA cycles (renders its output samples).
void gbaApuSetEventTime(u32 cycle);
void gbaApuStep(u32 cycles);

// Called from gba_dma.cpp's Special-timing DMA fire path (gbaDmaOnFifoTrigger)
// to append exactly one word (4 bytes, one per fifoPush call from that loop)
// to FIFO A (which=0) or FIFO B (which=1).
void gbaApuFifoPushByte(int which, u8 val);

// Called from SPU.cpp's SPU_Emulate_user() (audio thread) instead of the DS
// SPU_MixAudio path when gameInfo.isGBA. Fills numSamples interleaved stereo s16 frames.
void gbaApuOutput(s16* buf, u32 numSamples);

// The current mixed output value, numSamples times (the apusoak probe).
void gbaApuMixAudio(s16* buf, u32 numSamples);

// GBA savestate support: the DirectSound FIFO A/B
// circular-buffer contents/head/count, the last-latched output sample and
// the PSG channels' counters
// -- all private module state with no register backing (SOUNDCNT_H etc.
// are plain register storage already covered by the GBA_IOREG memory
// chunk).
void gbaApuSaveState(EMUFILE* os);
bool gbaApuLoadState(EMUFILE* is, int size);

#endif
