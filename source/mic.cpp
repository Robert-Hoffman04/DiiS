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

#ifndef WIN32

#include "types.h"
#include "mic.h"
#include "readwrite.h"
#include "emufile.h"
#include "input/wiiinput_mic.h"

// The DS microphone hangs on the AUX input of the touch screen controller (a TSC2046; GBATEK "DS
// Touch Screen Controller"). A button blows into it; a USB microphone or a Wii Speak (input/wiiinput_mic.h) is heard too.

extern u64 nds_timer;
enum { TICKS_MS = 67028, FULL = 1 << 15 };   // nds_timer runs at 67.03 MHz
enum { ATTACK_MS = 30, RELEASE_MS = 90 };

static bool s_blow;             // the button
static s32 s_level;             // 0..FULL: how hard it blows right now
static u64 s_time;              // when s_level was that
static u32 s_rng = 1;
static s32 s_low;               // the noise's bass
static u16 s_conv;              // the last conversion, 12 bits
static u8 s_pos;                // bytes of it asked for so far

BOOL Mic_Init()
{
	return TRUE;
}

void Mic_Reset()
{
	wiiinputMicOpen();   // looks for a microphone, if none is running
	s_level = 0;
	s_time = 0;
	s_rng = 1;
	s_low = 0;
	s_conv = 0;
	s_pos = 0;
}

void Mic_DeInit()
{
	wiiinputMicClose();
}

void Mic_Blow(bool on) { s_blow = on; }

// Silence is the middle of the range. Blowing is loud white noise with extra bass that reaches the ends of the range
// now and then, as breath does on a real one: any single sample is far from the middle, whatever
// the rate a game samples at. It follows the emulated time only. While the button blows, that is what a game hears; when it
// does not, a USB microphone or Wii Speak is heard, if there is one.
u16 Mic_Sample()
{
	const u16 heard = wiiinputMicLive() ? wiiinputMicSample(nds_timer) : 0x800;   // (it keeps up with the time while blown)
	const u64 dt = nds_timer - s_time;
	s_time = nds_timer;
	const s32 step = dt >= (u64)RELEASE_MS * TICKS_MS ? FULL
	               : (s32)(dt * FULL / ((s_blow ? ATTACK_MS : RELEASE_MS) * TICKS_MS));
	s_level += s_blow ? step : -step;
	if (s_level > FULL) s_level = FULL;
	if (s_level < 0) s_level = 0;
	if (!s_level) { s_low = 0; return heard; }

	s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
	const s32 white = (s32)(s_rng >> 20) - 0x800;      // -2048..2047
	s_low += (white * 16 - s_low) >> 3;                // 1/16
	s32 x = ((white + s_low * 5 / 32) * (s_level >> 3)) >> 12;
	if (x > 0x7FF) x = 0x7FF;
	if (x < -0x800) x = -0x800;
	return (u16)(0x800 + x);
}

// One byte to the controller while its channel is AUX, and the byte that comes back. A command (bit
// 7) starts a conversion; the next two bytes read it: 0 and bits 11..5, then bits 4..0 and 000. A
// command sent with the second one overlaps. Bit 3 asks for 8 bits (the low four read 0).
u8 Mic_Transfer(u8 val)
{
	const u8 out = s_pos == 1 ? s_conv >> 5 : s_pos == 2 ? (s_conv << 3) & 0xFF : 0;
	if (val & 0x80)
	{
		s_conv = Mic_Sample();
		if (val & 8) s_conv &= 0xFF0;
		s_pos = 1;
	}
	else if (s_pos < 3) s_pos++;
	return out;
}

void mic_savestate(EMUFILE* os)
{
	write32le(1, os);
	write32le(s_level, os);
	write32le((u32)s_time, os);
	write32le((u32)(s_time >> 32), os);
	write32le(s_rng, os);
	write32le(s_low, os);
	write32le(s_conv | s_pos << 16, os);
}

bool mic_loadstate(EMUFILE* is, int size)
{
	u32 v = 0, a[6];
	int done = 0;
	Mic_Reset();
	if (size >= 4 && read32le(&v, is)) done = 4;
	if (v == 1 && size >= 28)                          // (older states: -1, nothing behind it)
	{
		for (int i = 0; i < 6; i++) read32le(&a[i], is);
		done = 28;
		s_level = a[0]; s_time = a[1] | (u64)a[2] << 32; s_rng = a[3] ? a[3] : 1; s_low = a[4];
		s_conv = a[5] & 0xFFF; s_pos = a[5] >> 16 & 3;
	}
	is->fseek(size - done, SEEK_CUR);
	return true;
}

#endif
