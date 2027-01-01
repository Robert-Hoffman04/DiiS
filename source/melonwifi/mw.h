/*  This file is part of DiiS (DeSmuMEWii), GPLv3, like the files beside it (they are melonDS's Wifi.cpp and WifiAP.cpp, GPLv3). */

// melonDS's Wi-Fi chip and access point, in DiiS. Used while config.ini says "wifi = online"; without it the DS has the same
// (inactive) Wi-Fi hardware as before (wifi.cpp). The internet side is net/hostnet.cpp.
#ifndef MW_H
#define MW_H

#include "../types.h"

class EMUFILE;

bool mwInit();                       // after the firmware image exists; false if it cannot start (the Wii's network)
void mwShutdown();
bool mwActive();
void mwReset();

u16 mwRead16(u32 adr);               // an ARM7 access to 0x04800000 - 0x04FFFFFF
void mwWrite16(u32 adr, u16 val);
void mwEvent();                      // the sequencer: the chip's 8 microsecond clock

void mwSavestate(EMUFILE *os);
bool mwLoadstate(EMUFILE *is, int size);

#endif
