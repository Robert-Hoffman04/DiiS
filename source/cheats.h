/****************************************************************************
 * DiiS - cheats.h
 *
 * Cheats in the running DS game (docs/ARCHITECTURE.md "Cheats"): the codes
 * that are switched on, run once a frame by cheat_ar.cpp. Reading the lists:
 * library/lib_cheats.h; the page: gui/gui_cheats.cpp.
 ***************************************************************************/
#ifndef DIIS_CHEATS_H
#define DIIS_CHEATS_H

#include "types.h"

class LibCheats;
struct LibRomInfo;

extern bool g_cheatsOn;          // any code to run
void cheatsRun();                // at the start of the DS's vertical blank
void cheatsClear();              // the game ends

// The switched-on cheats of `list` become the running ones. Between two frames, on the emulation thread.
void cheatsApply(const LibCheats &list);
// DiiS stopped this running cheat: it never came to an end.
bool cheatsStopped(u32 id);

// list.load(), and once more with usb: mounted if that found nothing.
void cheatsLoad(LibCheats &list, const LibRomInfo &info, const char *rom, const char *dir);
// After NDS_LoadROM(): switches on what the player left on (DiiS/games/<id>/cheats_on.txt). Reads no list if that is nothing.
void cheatsStart(const LibRomInfo &info, const char *rom, const char *dir);

#endif // DIIS_CHEATS_H
