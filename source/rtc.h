/*  Copyright (C) 2006 yopyop
    Copyright 2008 CrazyMax
	Copyright 2008-2009 DeSmuME team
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

#ifndef _RTC_H_
#define _RTC_H_
#include <stdlib.h>
#include <time.h>
#include "types.h"

extern	void rtcInit();
extern	time_t rtcHostTime();   // the clock both RTCs show (fixed with -DDIIS_DETERMINISTIC_RTC)
// The hour byte of both clocks (GBATEK): BCD 00-23, or 00-11 in 12-hour mode (12 o'clock is 00 there). The PM flag, bit 6
// on the DS and bit 7 on the GBA cartridge, is set from noon on in both modes. Weekdays count from 0 = Sunday, as tm_wday.
static inline u8 rtcHourByte(int hour, bool mode24, u8 pmFlag)
{
	const int h = mode24 ? hour : hour % 12;
	return (u8)((hour >= 12 ? pmFlag : 0) | (h / 10) << 4 | (h % 10));
}
extern	u16 rtcRead();
extern	void rtcWrite(u16 val);
#endif
