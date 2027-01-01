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

// GBA cartridge GPIO port with the Seiko S-3511A real-time clock (Pokemon
// Ruby / Sapphire / Emerald). Written from GBATEK's "GBA Cart I/O Port
// (GPIO)" and "GBA Cart Real-Time Clock (RTC)" pages.
//
//   080000C4 data (bit 0 SCK, bit 1 SIO, bit 2 CS), 080000C6 direction
//   (1 = GBA drives the pin), 080000C8 bit 0: the registers can be read.
//
// While they can be read, their values are kept in the ROM's first page itself, which never goes, so
// ROM reads need no extra test on any path (interpreter, JIT, DMA).
//
// A transfer: CS high, then one command byte 0110cccr sent bit 7 first (r = 1
// reads), then its data bytes, bit 0 first. The chip takes a bit at the rising
// edge of SCK and puts one out at the falling edge.

#include "gba_gpio.h"
#include "gba_motion.h"
#include "gba_rom.h"
#include "MMU.h"
#include "mem.h"
#include "readwrite.h"
#include "rtc.h"
#include <string.h>
#include <time.h>

enum { GPIO_DATA = 0xC4, GPIO_DIR = 0xC6, GPIO_CNT = 0xC8 };
enum { SCK = 1, SIO = 2, CS = 4 };
enum { RTC_RESET = 0, RTC_STATUS = 1, RTC_DATETIME = 2, RTC_TIME = 3 };   // ccc

static bool s_present = false;       // the port, with
static bool s_rtc = false;           // the clock, or
static bool s_motion = false;        // the devices of gba_motion.cpp
static u8 s_romBytes[6];             // what the ROM holds under the registers
static struct
{
	u8 pins, dir, readable;
	u8 status;                       // bit 6: 24-hour mode (bit 7, power lost, is never set)
	u8 cmd, haveCmd, bits, shift;    // the byte in transfer
	u8 pos, len, data[7];
} s_g;

static void publish()
{
	if (!s_present) return;
	u8* p = gbaRomHeader() + GPIO_DATA;
	if (!s_g.readable) { memcpy(p, s_romBytes, sizeof(s_romBytes)); return; }
	const u8 v[6] = { s_g.pins, 0, s_g.dir, 0, 1, 0 };
	memcpy(p, v, sizeof(v));
}

bool gbaGpioScan(const u8* p, u32 bytes)
{
	static const char id[] = "SIIRTC_V";
	for (u32 i = 0; i + sizeof(id) <= bytes; i += 4)
		if (p[i] == 'S' && memcmp(p + i, id, sizeof(id) - 1) == 0) return true;
	return false;
}

void gbaGpioInit(bool rtc)
{
	s_rtc = rtc;
	s_motion = (gbaMotionInit(gbaRomHeader()) & (GBA_HAS_GYRO | GBA_HAS_RUMBLE)) != 0;
	s_present = s_rtc || s_motion;
	if (s_present) memcpy(s_romBytes, gbaRomHeader() + GPIO_DATA, sizeof(s_romBytes));
}

void gbaGpioReset()
{
	memset(&s_g, 0, sizeof(s_g));
	s_g.status = 0x40;
	gbaMotionReset();
	publish();
}

static u8 bcd(int x) { return (u8)((x / 10) << 4 | (x % 10)); }

static void rtcCommand()
{
	s_g.pos = s_g.len = 0;
	if ((s_g.cmd & 0xF0) != 0x60) return;
	switch ((s_g.cmd >> 1) & 7)
	{
		case RTC_RESET:
			s_g.status = 0;
			break;
		case RTC_STATUS:
			s_g.len = 1;
			s_g.data[0] = s_g.status;
			break;
		case RTC_DATETIME:
		case RTC_TIME:
		{
			time_t now = rtcHostTime();
			const struct tm* t = localtime(&now);
			const u8 hour = rtcHourByte(t->tm_hour, s_g.status & 0x40, 0x80);
			const u8 v[7] = { bcd(t->tm_year % 100), bcd(t->tm_mon + 1), bcd(t->tm_mday), (u8)t->tm_wday,
			                  hour, bcd(t->tm_min), bcd(t->tm_sec) };
			s_g.len = ((s_g.cmd >> 1) & 7) == RTC_TIME ? 3 : 7;
			memcpy(s_g.data, v + 7 - s_g.len, s_g.len);
			break;
		}
	}
}

static void pinsChanged(u8 old)
{
	const u8 now = s_g.pins;
	if (!(now & CS) || !(old & CS))   // idle, or just selected
	{
		s_g.haveCmd = s_g.bits = s_g.shift = 0;
		return;
	}
	const bool reading = s_g.haveCmd && (s_g.cmd & 1);
	if ((old & SCK) && !(now & SCK))
	{
		if (!reading) return;
		const u8 bit = s_g.pos < s_g.len ? (s_g.data[s_g.pos] >> s_g.bits) & 1 : 0;
		if (!(s_g.dir & SIO)) s_g.pins = (u8)((now & ~SIO) | (bit ? SIO : 0));
	}
	else if (!(old & SCK) && (now & SCK))
	{
		if (!reading)
		{
			if (s_g.haveCmd) s_g.shift = (u8)(s_g.shift >> 1 | ((now & SIO) ? 0x80 : 0));
			else             s_g.shift = (u8)(s_g.shift << 1 | ((now & SIO) ? 1 : 0));
		}
		if (++s_g.bits < 8) return;
		s_g.bits = 0;
		if (!s_g.haveCmd) { s_g.cmd = s_g.shift; s_g.haveCmd = 1; rtcCommand(); return; }
		// the clock follows the console's: a date or time written by the game is dropped
		if (!reading && s_g.pos == 0 && ((s_g.cmd >> 1) & 7) == RTC_STATUS) s_g.status = s_g.shift & 0x6A;
		s_g.pos++;
	}
}

void gbaGpioWrite16(u32 offset, u16 val)
{
	if (!s_present) return;
	switch (offset)
	{
		case GPIO_DATA:
		{
			const u8 old = s_g.pins;
			s_g.pins = (u8)((old & ~s_g.dir) | (val & s_g.dir));
			if (s_rtc) pinsChanged(old);
			if (s_motion) s_g.pins = gbaMotionPins(s_g.pins, s_g.dir);
			break;
		}
		case GPIO_DIR: s_g.dir = val & 0xF; break;
		case GPIO_CNT: s_g.readable = val & 1; break;
		default: return;
	}
	publish();
}

// GBA savestate support.
void gbaGpioSaveState(EMUFILE* os)
{
	const bool motion = gbaMotionHas() != 0;
	write32le(motion ? 2 : 1, os); // version (2: gba_motion.cpp at the end, only for the games that have it)
	os->fwrite((char*)&s_g, sizeof(s_g));   // bytes only
	if (motion) gbaMotionSaveState(os);
}

bool gbaGpioLoadState(EMUFILE* is)
{
	u32 version;
	if (!read32le(&version, is) || version < 1 || version > 2) return false;
	if ((u32)is->fread((char*)&s_g, sizeof(s_g)) != sizeof(s_g)) return false;
	if (version < 2) gbaMotionReset();
	else if (!gbaMotionLoadState(is)) return false;
	if (s_g.pos > 7 || s_g.len > 7 || s_g.bits > 7) gbaGpioReset();
	publish();
	return true;
}
