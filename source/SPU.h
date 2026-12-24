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

// The DS sound hardware: 16 channels, 2 capture units, the mixer.
//
// It runs on the emulated timeline: every register write first renders the sound up to its own
// time (nds_timer), so a key-on, a volume step or a capture buffer is right to the sample. The
// samples (one per 1024 cycles of the 33.51 MHz clock) go to spu_out.h's ring; the audio thread
// plays them at the console's rate. Integers only; bit-identical to the reference mixer of
// tools/spu-ref (docs/ARCHITECTURE.md "Sound").

#ifndef _SPU_H_
#define _SPU_H_

#include "types.h"
#include "emufile.h"

#define SNDCORE_DEFAULT         -1
#define SNDCORE_DUMMY           0

struct SoundInterface_struct
{
   int id;
   const char *Name;
   int (*Init)();
   void (*DeInit)();
   void (*MuteAudio)();
   void (*UnMuteAudio)();
};

extern SoundInterface_struct SNDDummy;

int SPU_ChangeSoundCore(int coreid);
int SPU_Init(int coreid);
void SPU_Pause(int pause);
void SPU_Reset(void);
void SPU_DeInit(void);

// ARM7 writes to 0x04000400..0x0400051C
void SPU_WriteByte(u32 addr, u8 val);
void SPU_WriteWord(u32 addr, u16 val);
void SPU_WriteLong(u32 addr, u32 val);

// Once per scanline: renders when a batch is due or a channel has reached its end (the busy bit).
void SPU_Emulate_core(void);

// Before an ARM7 timer interrupt: that is when a game works on the sound it has captured, or writes
// the next part of a stream behind the sample that plays. Renders what is still to do.
void SPU_Sync(void);

void spu_savestate(EMUFILE* os);
bool spu_loadstate(EMUFILE* is, int size);

#ifdef DIIS_SPU_OLD
// The sound as it was up to run 15, for one comparison on the Wii (the autotest's 11th field).
void SPU_SetOld(bool old);
bool SPU_IsOld();
#endif

#endif
