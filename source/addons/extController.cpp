/*  Copyright (C) 2026 DiiS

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

// Extended Controller Pak: a made-up slot-2 accessory for homebrew and modded games, 16-bit registers from 0x08000000, repeated every
// 0x20 bytes. The register map, and what another CPU or an 8-bit access does, are melonDS's (GBACartExtController.cpp).

#include "../addons.h"
#include "../emufile.h"
#include "../readwrite.h"
#include "../ctrlssdl.h"
#include <string.h>

enum { REG_ID = 0x00, REG_TYPE = 0x02, REG_BUTTONS = 0x04, REG_LX = 0x06, REG_LY = 0x08, REG_RX = 0x0A, REG_RY = 0x0C,
	REG_LTRIG = 0x0E, REG_RTRIG = 0x10, REG_RUMBLE = 0x12 };

static ExtPad s_pad;
static u16 s_rumble;		// what the game last wrote

// The DS's keys in the pak's order: A B X Y L R Start Select Up Down Left Right.
static u16 buttons()
{
	static const u8 from[12] = { KEY_A, KEY_B, KEY_X, KEY_Y, KEY_L, KEY_R, KEY_START, KEY_SELECT, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT };
	const u16 keys = get_keypad();
	u16 r = 0;
	for (int i = 0; i < 12; i++)
		if (keys & KEYMASK_(from[i])) r |= 1 << i;
	return r;
}

static BOOL ExtCtrl_init(void) { return (TRUE); }
static void ExtCtrl_stop(void)
{
	s_rumble = 0;
	ctrlsRumble(false);
}
static void ExtCtrl_reset(void)
{
	memset(&s_pad, 0, sizeof(s_pad));
	ExtCtrl_stop();
}
static void ExtCtrl_config(void) {}

static u16 ExtCtrl_read16(u32 adr)
{
	if (adr >= 0x0A000000) return 0xFFFF;		// (no SRAM)
	switch (adr & 0x1E)
	{
		case REG_ID:		return 0xFACE;
		case REG_TYPE:		return s_pad.type;
		case REG_BUTTONS:	return buttons();
		case REG_LX:		return s_pad.lx;
		case REG_LY:		return s_pad.ly;
		case REG_RX:		return s_pad.rx;
		case REG_RY:		return s_pad.ry;
		case REG_LTRIG:		return s_pad.lt;
		case REG_RTRIG:		return s_pad.rt;
	}
	return 0xFFFF;
}
static u8   ExtCtrl_read08(u32 adr) { return ExtCtrl_read16(adr) >> ((adr & 1) * 8); }
static u32  ExtCtrl_read32(u32 adr) { return ExtCtrl_read16(adr) | (ExtCtrl_read16(adr + 2) << 16); }

static void ExtCtrl_write08(u32 adr, u8 val) {}		// (the slot has no 8-bit writes here)
static void ExtCtrl_write16(u32 adr, u16 val)
{
	if (adr >= 0x0A000000 || (adr & 0x1E) != REG_RUMBLE || val == s_rumble) return;
	s_rumble = val;
	ctrlsRumble(val != 0);
}
static void ExtCtrl_write32(u32 adr, u32 val)
{
	ExtCtrl_write16(adr, (u16)val);
	ExtCtrl_write16(adr + 2, val >> 16);
}

static void ExtCtrl_info(char *info) { strcpy(info, "Extended Controller Pak"); }

static void ExtCtrl_input(const ExtPad &pad) { s_pad = pad; }
static void ExtCtrl_pause(bool on) { ctrlsRumble(!on && s_rumble); }

// Without the motor: after loading it is off until the game writes to it again.
static void ExtCtrl_savestate(EMUFILE *os)
{
	const u16 r[] = { s_pad.type, (u16)s_pad.lx, (u16)s_pad.ly, (u16)s_pad.rx, (u16)s_pad.ry, s_pad.lt, s_pad.rt };
	for (u32 i = 0; i < ARRAY_SIZE(r); i++) write16le(r[i], os);
}
static bool ExtCtrl_loadstate(EMUFILE *is, u32 size)
{
	u16 r[7];
	if (size != sizeof(r)) return false;
	for (u32 i = 0; i < ARRAY_SIZE(r); i++)
		if (!read16le(&r[i], is)) return false;
	s_pad.type = r[0];
	s_pad.lx = r[1]; s_pad.ly = r[2]; s_pad.rx = r[3]; s_pad.ry = r[4];
	s_pad.lt = r[5]; s_pad.rt = r[6];
	return true;
}

ADDONINTERFACE addonExtController = {
				"Extended Controller Pak",
				ExtCtrl_init,
				ExtCtrl_reset,
				ExtCtrl_stop,
				ExtCtrl_config,
				ExtCtrl_write08,
				ExtCtrl_write16,
				ExtCtrl_write32,
				ExtCtrl_read08,
				ExtCtrl_read16,
				ExtCtrl_read32,
				ExtCtrl_info,
				true,		// ownerOnly
				true,		// sticks
				ExtCtrl_input,
				ExtCtrl_pause,
				ExtCtrl_savestate,
				ExtCtrl_loadstate};
