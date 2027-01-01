/*  Copyright (C) 2006 Normmatt
    Copyright (C) 2007 Pascal Giard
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

#ifndef _SRAM_H
#define _SRAM_H

#include "types.h"

#define NB_STATES 10

extern int lastSaveState;

typedef struct 
{
  BOOL exists;
  char date[40];
} savestates_t;


struct SFORMAT
{
	//a string description of the element
	const char *desc;

	//the size of each element
	u32 size;

	//the number of each element
	u32 count;

	//a void* to the data or a void** to the data
	void *v;
};

extern savestates_t savestates[NB_STATES];

void clear_savestates();
void scan_savestates();
u8 sram_read (u32 address);
void sram_write (u32 address, u8 value);
int sram_load (const char *file_name);
int sram_save (const char *file_name);

// How a load ended. Below STATE_BROKE the running game was not touched.
enum StateLoad {
	STATE_LOADED,
	STATE_EMPTY,           // no file, or an empty one
	STATE_DAMAGED,
	STATE_OTHER_VERSION,
	STATE_UNREADABLE,      // the card
	STATE_NOMEM,
	STATE_BROKE            // it failed after the check: the game was reset
};
StateLoad savestate_try (const char *file_name);
bool savestate_load (const char *file_name);
bool savestate_save (const char *file_name);

bool savestate_slot(int num);   // false: not saved
bool savestate_room();           // enough free memory to save a state? (makes some)
void loadstate_slot(int num);

bool savestate_load(class EMUFILE* is);
bool savestate_save(class EMUFILE* outstream, int compressionLevel);

void dorewind();
void rewindsave();

#endif
