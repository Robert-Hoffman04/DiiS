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
#ifndef GBA_ROM_H
#define GBA_ROM_H

#include "types.h"

// The GBA cartridge ROM: read from the card in pages of 32 KB when the game first touches them, and kept while there
// is memory (docs/ARCHITECTURE.md §7, "ROM pages").
//
// gbaRomPage[] has one entry for each 8 KB of the 32 MB window: its page's place in memory minus the page's offset in
// the window, so that base + offset is the byte; 0 while it is not mapped. A page may go at any later access to
// another one, so nobody keeps such a pointer. For the emulation thread only.
// The entries are smaller than the pages because a page does not always begin on a multiple of 32 KB (gba_rom.cpp).
enum { GBA_ROM_SHIFT = 15, GBA_ROM_PAGE = 1 << GBA_ROM_SHIFT, GBA_ROM_MAP_SHIFT = 13, GBA_ROM_WINDOW = 0x02000000 };
extern u8* gbaRomPage[GBA_ROM_WINDOW >> GBA_ROM_MAP_SHIFT];
u8* gbaRomMiss(u32 offset);

// What to add the window offset to for the aligned byte, halfword or word there (valid for this access only).
static inline u8* gbaRomAt(u32 offset)
{
	u8* const p = gbaRomPage[offset >> GBA_ROM_MAP_SHIFT];
	return __builtin_expect(p != 0, 1) ? p : gbaRomMiss(offset);
}

// Where the SD card's data area begins and its cluster size, in sectors of 512 bytes (only reads). FAT16 / FAT32, with
// or without a partition table.
bool sdCardLayout(u32* partition, u32* data, u32* cluster);

// `skip`: bytes in the file before the ROM. 0, or an error of NDS_LoadROM() with nothing left open.
int  gbaRomOpen(const char* file, u32 skip, u32 size);
void gbaRomClose();
bool gbaRomLoaded();
u32  gbaRomSize();                                    // 0: none loaded
u8*  gbaRomHeader();                                  // the first page: always there, at the same place
bool gbaRomRead(u32 offset, u8* dst, u32 bytes);      // for a pass over the whole ROM: takes no page away from the game

// What the ROM's library strings say (gba_backup.h, gba_gpio.h). It takes a pass over the whole ROM, so the answer is
// kept in the file `cache` for the next start.
bool gbaRomIdentify(const char* cache, int* saveId, bool* rtc);

void gbaRomFill(u64 until);                           // reads ahead while there is time until `until` (gettime())
void gbaRomFillAll();                                 // the same without a limit
void gbaRomDrop();                                    // back to the first page, as at a start with a known ROM (an autotest)
void gbaRomFrame();                                   // once per frame, for gbaRomStats()
void gbaRomStats(char* text, u32 n);
extern bool g_gbaRomPreload;                          // read ahead at load: an autotest that does not run at the console's speed

#endif
