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

#ifndef GBA_MOTION_H
#define GBA_MOTION_H

#include "types.h"

class EMUFILE;

// GBA cartridges that feel how they are held, or shake. The game code says which:
//   Yoshi Topsy-Turvy, Koro Koro Puzzle   tilt, X and Y          (0E008000-0E0085FF)
//   WarioWare: Twisted!                   turning (Z), rumble    (GPIO, gba_gpio.cpp)
//   Drill Dozer                           rumble                 (GPIO)
enum { GBA_HAS_TILT = 1, GBA_HAS_GYRO = 2, GBA_HAS_RUMBLE = 4 };

u32 gbaMotionInit(const u8* header);              // at ROM load; what this cartridge has
u32 gbaMotionHas();                               // the same, 0 while a DS game runs
void gbaMotionReset();

// From the controller, once a frame. In g, positive with the right side / the far edge down; in rad/s, positive clockwise.
void gbaMotionInput(float right, float away, float turn);
void gbaMotionPause(bool on);                     // the motor stands still in the menu

u8   gbaTiltRead8(u32 offset);                    // 0xFF without the sensor
void gbaTiltWrite8(u32 offset, u8 val);
u8   gbaMotionPins(u8 pins, u8 dir);              // a write to the GPIO data register: the pins after it

void gbaMotionSaveState(EMUFILE* os);
bool gbaMotionLoadState(EMUFILE* is);

#endif
