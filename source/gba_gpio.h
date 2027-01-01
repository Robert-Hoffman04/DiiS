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

#ifndef GBA_GPIO_H
#define GBA_GPIO_H

#include "types.h"

class EMUFILE;

// GBA cartridge GPIO port (080000C4-080000C9) with the S-3511A real-time
// clock, present when the ROM embeds Nintendo's "SIIRTC_Vnnn" library string.
// The clock shows the console's time. A gyro sensor or a motor on it: gba_motion.h.
bool gbaGpioScan(const u8* p, u32 bytes);         // the string is in this piece of the ROM (word-aligned)
void gbaGpioInit(bool rtc);                       // at ROM load
void gbaGpioReset();

// A CPU write to the cartridge ROM window; `offset` is the window offset.
void gbaGpioWrite16(u32 offset, u16 val);

void gbaGpioSaveState(EMUFILE* os);
bool gbaGpioLoadState(EMUFILE* is);

#endif
