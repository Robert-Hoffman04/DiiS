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

// GBA cartridges with a tilt sensor, a gyro sensor or a motor. The registers, the bit order and the example values the scales
// come from are GBATEK's ("GBA Cart Tilt Sensor", "GBA Cart Gyro Sensor", "GBA Cart Rumble"); the directions, the gyro's units
// for a turn and the list of games are mGBA's (src/gba/cart/gpio.c, src/gba/overrides.c, src/platform/sdl/sdl-events.c).

#include "gba_motion.h"
#include "NDSSystem.h"
#include "ctrlssdl.h"
#include "readwrite.h"
#include <string.h>

enum { GYRO_START = 1, GYRO_CLK = 2, GYRO_DATA = 4, MOTOR = 8 };   // the GPIO pins

// At rest, and what 1 g adds: half of the range GBATEK measured (2AF-477, 2C3-480).
static const int kTiltX0 = 0x392, kTiltY0 = 0x3A0;
static const float kTiltX = 228.0f, kTiltY = 222.0f;
static const int kGyro0 = 0x6C0;     // at rest
static const float kGyro = 52.0f;    // 1 rad/s

static u32 s_has;
static int s_x, s_y, s_turn;         // the controller, in the sensors' units
static bool s_motor;                 // what the game wants
static struct
{
	u16 x, y;                        // the last sample
	u8 armed;                        // 55h was written
	u8 clk;                          // the clock pin was high
	u16 shift;                       // the gyro's sample on its way out, bit 15 next
} s_m;

u32 gbaMotionInit(const u8* header)
{
	static const struct { char id[4]; u8 has; } kGames[] = {
		{ "KYG", GBA_HAS_TILT }, { "KHP", GBA_HAS_TILT }, { "RZW", GBA_HAS_GYRO | GBA_HAS_RUMBLE }, { "V49", GBA_HAS_RUMBLE },
	};
	s_has = 0;
	for (const auto& g : kGames) if (!memcmp(header + 0xAC, g.id, 3)) s_has = g.has;   // (the fourth letter is the region)
	gbaMotionInput(0, 0, 0);
	return s_has;
}

u32 gbaMotionHas() { return gameInfo.isGBA ? s_has : 0; }

static void setMotor(bool on)
{
	if (on == s_motor) return;
	s_motor = on;
	ctrlsRumble(on);
}

void gbaMotionPause(bool on) { if (s_motor) ctrlsRumble(!on); }

void gbaMotionReset()
{
	setMotor(false);
	memset(&s_m, 0, sizeof(s_m));
	s_m.x = kTiltX0;
	s_m.y = kTiltY0;
}

static int sensor(float v, int lo, int hi) { return v > lo && v < hi ? (int)v : v >= hi ? hi : lo; }   // (NaN: lo)

void gbaMotionInput(float right, float away, float turn)
{
	s_x = sensor(kTiltX0 - right * kTiltX + 0.5f, 0, 0xFFF);
	s_y = sensor(kTiltY0 + away * kTiltY + 0.5f, 0, 0xFFF);
	s_turn = sensor(kGyro0 + turn * kGyro + 0.5f, 1, 0xFFE);   // 000 and FFF would mean that there is no sensor
}

u8 gbaTiltRead8(u32 offset)
{
	if (s_has & GBA_HAS_TILT)
		switch (offset & 0xFF00)
		{
			case 0x8200: return (u8)s_m.x;
			case 0x8300: return (u8)(s_m.x >> 8 | 0x80);   // bit 7: ready, it always is
			case 0x8400: return (u8)s_m.y;
			case 0x8500: return (u8)(s_m.y >> 8);
		}
	return 0xFF;
}

void gbaTiltWrite8(u32 offset, u8 val)
{
	if (!(s_has & GBA_HAS_TILT)) return;
	if ((offset & 0xFF00) == 0x8000) s_m.armed = val == 0x55;
	else if ((offset & 0xFF00) == 0x8100 && val == 0xAA && s_m.armed)
	{
		s_m.armed = 0;
		s_m.x = (u16)s_x;
		s_m.y = (u16)s_y;
	}
}

u8 gbaMotionPins(u8 pins, u8 dir)
{
	if (s_has & GBA_HAS_RUMBLE) setMotor((pins & dir & MOTOR) != 0);
	if (!(s_has & GBA_HAS_GYRO)) return pins;

	// A sample starts while pin 0 is high and puts its first bit out, every falling edge of the clock the next: 4 empty bits,
	// then 12 of data.
	bool out = s_m.clk && !(pins & GYRO_CLK);
	if (pins & GYRO_START) { s_m.shift = (u16)s_turn; out = true; }
	s_m.clk = (pins & GYRO_CLK) != 0;
	if (out)
	{
		if (!(dir & GYRO_DATA)) pins = (u8)((pins & ~GYRO_DATA) | (s_m.shift & 0x8000 ? GYRO_DATA : 0));
		s_m.shift <<= 1;
	}
	return pins;
}

// Without the motor: after loading it is off until the game writes to it again.
void gbaMotionSaveState(EMUFILE* os)
{
	const u16 r[] = { s_m.x, s_m.y, s_m.armed, s_m.clk, s_m.shift };
	for (u16 v : r) write16le(v, os);
}

bool gbaMotionLoadState(EMUFILE* is)
{
	u16 r[5];
	for (u16& v : r) if (!read16le(&v, is)) return false;
	gbaMotionReset();
	s_m.x = r[0] & 0xFFF;
	s_m.y = r[1] & 0xFFF;
	s_m.armed = r[2] != 0;
	s_m.clk = r[3] != 0;
	s_m.shift = r[4];
	return true;
}
