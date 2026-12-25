/*  Copyright (C) 2009 DeSmuME Team
    Copyright (C) 2012 DeSmuMEWii team

    This file is part of DeSmuMEWii

    DeSmuMEWii is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DeSmuMEWii is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DeSmuMEWii; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#ifndef MIC_H
#define MIC_H
#include <iostream>
#include "emufile.h"

#ifdef WIN32
static char MicSampleName[256];
bool LoadSample(const char *name);
#endif

extern int MicDisplay;

BOOL Mic_Init();
void Mic_Reset();
void Mic_DeInit();
void Mic_Blow(bool on);          // the button that blows into the microphone
u16 Mic_Sample();                // 12 bits, 0x800 = silence
u8 Mic_Transfer(u8 val);         // SPI byte to / from the touch screen controller, AUX channel

void mic_savestate(EMUFILE* os);
bool mic_loadstate(EMUFILE* is, int size);

#endif
