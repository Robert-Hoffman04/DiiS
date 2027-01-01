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

#include "addons.h"
#include "emufile.h"
#include <string>
#include <string.h>
#include <strings.h>

//this is the currently-configured cflash mode
ADDON_CFLASH_MODE CFlash_Mode;

//this is the currently-configured path (directory or filename) for cflash.
//it should be viewed as a parameter for the above.
std::string CFlash_Path;

char GBAgameName[MAX_PATH];

extern ADDONINTERFACE addonNone;
extern ADDONINTERFACE addonCFlash;
extern ADDONINTERFACE addonRumblePak;
extern ADDONINTERFACE addonGBAgame;
extern ADDONINTERFACE addonGuitarGrip;
extern ADDONINTERFACE addonExpMemory;
extern ADDONINTERFACE addonExtController;
extern ADDONINTERFACE addonSlideController;

const AddonDevice addonTable[] = {
	// A Compact Flash adapter without a card, which is what DiiS has always had in here: reads 0 everywhere.
	{ "None", "None", "", &addonCFlash },
	{ "ControllerPak", "Controller Pak", "Sticks for games made for it", &addonExtController },
	{ "MemoryExpansion", "Memory Pak", "8 MB for the DS Browser", &addonExpMemory },
	{ "RumblePak", "Rumble Pak", "Rumble for games made for it", &addonRumblePak },
	{ "SlideController", "Slide Controller", "Slide Adventure: Mag Kid", &addonSlideController },
	// Not offered: see docs/ARCHITECTURE.md "Slot-2 accessories" for what each lacks.
	{ "GuitarGrip", NULL, "", &addonGuitarGrip },
	{ "GBAGame", NULL, "", &addonGBAgame },
	{ "Empty", NULL, "", &addonNone },		// reads 0xFF: the test builds
};
const int addonCount = sizeof(addonTable) / sizeof(addonTable[0]);

ADDONINTERFACE	addon = addonCFlash;		// (addonTable[ADDON_DEFAULT])
int				addon_index = ADDON_DEFAULT;

bool addonsInit()
{
	return addon.init();
}

void addonsClose()
{
	addon.close();
}

void addonsReset()
{
	addon.reset();
}

int addonsFind(const char *key)
{
	for (int i = 0; i < addonCount; i++)
		if (!strcasecmp(addonTable[i].key, key)) return i;
	return ADDON_DEFAULT;
}

int addonsOffered(const char *key)
{
	const int i = addonsFind(key);
	return addonTable[i].label ? i : ADDON_DEFAULT;
}

bool addonsChangePak(const char *key)
{
	const int i = addonsFind(key);
	if (i == addon_index) return true;
	addon.close();
	addon = *addonTable[i].dev;
	addon_index = i;
	return addon.init();
}

// The device's name, a 0, its own bytes.
void addonsSavestate(EMUFILE *os)
{
	const char *key = addonTable[addon_index].key;
	os->fwrite(key, strlen(key) + 1);
	if (addon.savestate) addon.savestate(os);
}

bool addonsLoadstate(EMUFILE *is, int size)
{
	char key[32] = "";
	for (u32 n = 0; size > 0; n++) {
		const int c = is->fgetc();
		size--;
		if (n < sizeof(key) - 1) key[n] = (char)c;
		if (c <= 0) break;
	}
	key[sizeof(key) - 1] = 0;
	if (addon.loadstate && !strcasecmp(key, addonTable[addon_index].key)) return addon.loadstate(is, size);
	while (size-- > 0) is->fgetc();
	return !is->fail();
}
