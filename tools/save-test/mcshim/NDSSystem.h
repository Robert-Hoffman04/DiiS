// What mc.cpp needs of the emulator.
#pragma once
#include <stdio.h>
#include <string.h>
#include "types.h"
struct { int manualBackupType; } static CommonSettings;
struct { u8 *CART_ROM, UNUSED_RAM[4]; } static MMU;
struct { u32 instruct_adr; } static NDS_ARM9, NDS_ARM7;
#ifndef MAX_PATH
#define MAX_PATH 1024
#endif
#ifndef ARMCPU_ARM9
#define ARMCPU_ARM9 0
#define ARMCPU_ARM7 1
#endif
