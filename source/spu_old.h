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

// The sound up to run 15, for one comparison on the Wii (spu_old.cpp).

#ifndef SPU_OLD_H
#define SPU_OLD_H

#include "types.h"
#include "SPU.h"

extern SoundInterface_struct SNDOld;
void spuOldTables();
void spuOldReset();
void spuOldLine();
void spuOldWrite(u32 addr, u32 size, u32 val);
void spuOldSet(int ch, bool on, double pos, s32 val, int idx, u16 lfsr);

#endif
