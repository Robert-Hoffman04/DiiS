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

#ifndef __ADDONS_H__
#define __ADDONS_H__

#include "common.h"
#include "types.h"
#include "debug.h"

class EMUFILE;

// A controller's sticks and triggers as a device in slot 2 sees them: taken once a frame with the DS keys (DSExec()), so that
// input recordings and savestates repeat. The numbers are those of the Extended Controller Pak (addons/extController.cpp).
struct ExtPad
{
	u16 type;				// 0 unknown, 2 GameCube, 3 Wiimote, 4 Wiimote + Nunchuk, 5 Classic Controller
	s16 lx, ly, rx, ry;		// -32767..32767, right and down are positive
	u16 lt, rt;				// 0..32767
};

struct ADDONINTERFACE
{
	// The name of the plugin, this name will appear in the plugins list
	const char * name;

	//called once when the plugin starts up
	BOOL (*init)(void);
	
	//called when the emulator resets
	void (*reset)(void);
	
	//called when the plugin shuts down
	void (*close)(void);
	
	//called when the user configurating plugin
	void (*config)(void);

	//called when the emulator write to addon
	void (*write08)(u32 adr, u8 val);
	void (*write16)(u32 adr, u16 val);
	void (*write32)(u32 adr, u32 val);

	//called when the emulator read from addon
	u8  (*read08)(u32 adr);
	u16 (*read16)(u32 adr);
	u32 (*read32)(u32 adr);
	
	//called when the user get info about addon pak (description)
	void (*info)(char *info);

	// From here on a device may leave out what it does not need (0).

	//only the CPU that has the slot (EXMEMCNT bit 7) reaches it: the other one reads 0
	bool ownerOnly;

	//the sticks belong to the device: they are no Control Pad and no stylus (ctrlssdl.cpp)
	bool sticks;

	//called once a frame, with the DS keys
	void (*input)(const ExtPad &pad);

	//called when the game stands still (menu, end of the game) and when it goes on: motors
	void (*pause)(bool on);

	//its part of a savestate; loadstate reads exactly size bytes, after a reset
	void (*savestate)(EMUFILE *os);
	bool (*loadstate)(EMUFILE *is, u32 size);
}; 

// The devices (addons.cpp). A new one is a file in addons/ and a line in that table: the menus, game.ini, savestates and the
// autotest's playlist know nothing else.
struct AddonDevice
{
	const char *key;			// its name in game.ini, savestates and playlists: never change it
	const char *label;			// its name in the menus, NULL: not offered there
	const char *hint;			// what the menus say about it
	const ADDONINTERFACE *dev;
};
extern const AddonDevice addonTable[];
extern const int addonCount;
#define ADDON_DEFAULT 0							// the first line: what is in the slot if nothing was chosen

enum ADDON_CFLASH_MODE
{
	ADDON_CFLASH_MODE_Path, ADDON_CFLASH_MODE_File, ADDON_CFLASH_MODE_RomPath
};

extern ADDON_CFLASH_MODE CFlash_Mode;
extern std::string CFlash_Path;
inline bool CFlash_IsUsingPath() { return CFlash_Mode==ADDON_CFLASH_MODE_Path || CFlash_Mode==ADDON_CFLASH_MODE_RomPath; }

extern ADDONINTERFACE addon;						// current pak
extern int addon_index;								// its line in addonTable

extern char GBAgameName[MAX_PATH];					// file name for GBA game (rom)
extern void (*FeedbackON)(BOOL enable);				// feedback on/off

extern bool addonsInit();							// Init addons
extern void addonsClose();							// Shutdown addons
extern void addonsReset();							// Reset addon
extern int addonsFind(const char *key);				// the line of a device, ADDON_DEFAULT if there is none of that name
extern int addonsOffered(const char *key);			// likewise, of what the menus offer (a game's setting)
extern bool addonsChangePak(const char *key);		// change the current addon; the same one again changes nothing
extern void addonsSavestate(EMUFILE *os);			// which device is in, and its state
extern bool addonsLoadstate(EMUFILE *is, int size);	// (another one is in now: that part is left out)
static inline void addonsInput(const ExtPad &pad) { if (addon.input) addon.input(pad); }
static inline void addonsPause(bool on) { if (addon.pause) addon.pause(on); }

extern void guitarGrip_setKey(bool green, bool red, bool yellow, bool blue); // Guitar grip keys

#endif
