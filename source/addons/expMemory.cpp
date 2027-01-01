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

// Nintendo's Memory Expansion Pak (the DS Browser's): 8 MB from 0x09000000, which 0x08240000 opens (1) and locks (0). What it answers
// elsewhere is melonDS's (GBACart.cpp, CartRAMExpansion).

#include "../addons.h"
#include "../emufile.h"
#include "../mem.h"
#include "../readwrite.h"
#include <string.h>
#include <new>

enum { PAGE = 4096 };

// The test builds in main.cpp make it smaller, and read what a guest left in it.
u32 expMemSize = 8 * 1024 * 1024;
u8 *expMemory;				// NULL: not plugged in, or no memory for it: a pak that is always locked
static bool s_open;

static BOOL ExpMemory_init(void) { return (TRUE); }
static void ExpMemory_reset(void)
{
	if (!expMemory) expMemory = new (std::nothrow) u8[expMemSize];
	if (expMemory) memset(expMemory, 0xFF, expMemSize);
	s_open = expMemory != NULL;
}
static void ExpMemory_close(void)
{
	delete [] expMemory;
	expMemory = NULL;
	s_open = false;
}
static void ExpMemory_config(void) {}

static inline bool hit(u32 adr) { return s_open && adr - 0x09000000 < expMemSize; }

static u16 ExpMemory_read16(u32 adr)
{
	if (hit(adr)) return T1ReadWord(expMemory, (adr - 0x09000000) & ~1);
	switch (adr & ~1)
	{
		case 0x080000B2: return 0x0000;
		case 0x080000B4: return 0x2400;
		case 0x080000B6: return 0x2424;
		case 0x080000BE:
		case 0x0801FFFE: return 0x7FFF;
		case 0x08240000: return s_open;
		case 0x08240002: return 0x0000;
	}
	return 0xFFFF;
}
static u8  ExpMemory_read08(u32 adr) { return ExpMemory_read16(adr) >> ((adr & 1) * 8); }
static u32 ExpMemory_read32(u32 adr) { return ExpMemory_read16(adr) | (ExpMemory_read16(adr + 2) << 16); }

static void ExpMemory_write08(u32 adr, u8 val) { if (hit(adr)) T1WriteByte(expMemory, adr - 0x09000000, val); }
static void ExpMemory_write16(u32 adr, u16 val)
{
	if (hit(adr)) T1WriteWord(expMemory, (adr - 0x09000000) & ~1, val);
	else if ((adr & ~1) == 0x08240000) s_open = expMemory && (val & 1);
}
static void ExpMemory_write32(u32 adr, u32 val)
{
	ExpMemory_write16(adr, (u16)val);
	ExpMemory_write16(adr + 2, val >> 16);
}

static void ExpMemory_info(char *info) { strcpy(info, "Memory Expansion Pak"); }

// Only the pages something was written to: each with its number before it, 0xFFFF after the last.
static bool blank(const u8 *p) { return p[0] == 0xFF && !memcmp(p, p + 1, PAGE - 1); }
static void ExpMemory_savestate(EMUFILE *os)
{
	write16le(s_open, os);
	if (expMemory)
		for (u32 i = 0; i < expMemSize / PAGE; i++) {
			const u8 *const p = expMemory + i * PAGE;
			if (blank(p)) continue;
			write16le((u16)i, os);
			os->fwrite((const char*)p, PAGE);
		}
	write16le(0xFFFF, os);
}
static bool ExpMemory_loadstate(EMUFILE *is, u32 size)
{
	u16 open, page;
	if (!expMemory || size < 4 || !read16le(&open, is)) return false;
	memset(expMemory, 0xFF, expMemSize);
	for (size -= 2; size >= 2 && read16le(&page, is); size -= PAGE) {
		size -= 2;
		if (page == 0xFFFF) { s_open = open != 0; return size == 0; }
		if (page >= expMemSize / PAGE || size < PAGE || is->fread((char*)expMemory + page * PAGE, PAGE) != PAGE) return false;
	}
	return false;
}

ADDONINTERFACE addonExpMemory = {
				"Memory Expansion Pak",
				ExpMemory_init,
				ExpMemory_reset,
				ExpMemory_close,
				ExpMemory_config,
				ExpMemory_write08,
				ExpMemory_write16,
				ExpMemory_write32,
				ExpMemory_read08,
				ExpMemory_read16,
				ExpMemory_read32,
				ExpMemory_info,
				false, false, NULL, NULL,
				ExpMemory_savestate,
				ExpMemory_loadstate};
