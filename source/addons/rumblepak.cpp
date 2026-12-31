/*  Copyright (C) 2009 CrazyMax
	Copyright (C) 2009 DeSmuME team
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

#include "../addons.h"
#include "../ctrlssdl.h"
#include "../mem.h"
#include "../MMU.h"
#include <string.h>

u16 old_val_rumble = 0;

void (*FeedbackON)(BOOL enable) = NULL;

// The motor of the controller in hand: the GameCube controller's, or the Wiimote's (ctrlssdl.cpp).
static void controllerMotor(BOOL enable) { ctrlsRumble(enable != 0); }

static BOOL RumblePak_init(void)
{
	FeedbackON = controllerMotor;
	return (TRUE);
}

static void RumblePak_reset(void)
{
	old_val_rumble = 0;
	if (!FeedbackON) return;
	FeedbackON(false);
}

// (another device is going into the slot, or the game ends: the motor must not stay on)
static void RumblePak_close(void)
{
	old_val_rumble = 0;
	if (FeedbackON) FeedbackON(false);
	FeedbackON = NULL;
}

static void RumblePak_config(void) {}

static void RumblePak_write08(u32 adr, u8 val)
{
}

static void RumblePak_write16(u32 adr, u16 val)
{
	if (!FeedbackON) return;
	
	if (old_val_rumble == val) return;

	old_val_rumble = val;
	// CrazyMax 17/01/2009
	// i don't know how send to feedback (PC) impulse with small latency.
	if (adr == 0x08000000) 
		FeedbackON(val);
	if (adr == 0x08001000) 
		FeedbackON(val);
}

static void RumblePak_write32(u32 adr, u32 val)
{
}

static u8   RumblePak_read08(u32 adr)
{
	return (0xFF);
}

static u16  RumblePak_read16(u32 adr)
{
	u16 val = ( (adr & 0x1FFFF) >> 1 ) & 0xFFFD;
	if (adr == 0x0801FFFE) val = 0x005D;	// hack!!! anybody have docs for RumblePak?

	return ((u16)val); 
}

static u32  RumblePak_read32(u32 adr)
{
	return (0xFFFFFFFF);
}

static void RumblePak_info(char *info)
{
	strcpy(info, "NDS Rumble Pak (need joystick with Feedback)"); 
}

ADDONINTERFACE addonRumblePak = {
				"Rumble Pak",
				RumblePak_init,
				RumblePak_reset,
				RumblePak_close,
				RumblePak_config,
				RumblePak_write08,
				RumblePak_write16,
				RumblePak_write32,
				RumblePak_read08,
				RumblePak_read16,
				RumblePak_read32,
				RumblePak_info};
