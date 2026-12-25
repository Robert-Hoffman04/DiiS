/****************************************************************************
 * DiiS - cheats.cpp   (see cheats.h)
 ***************************************************************************/
#pragma GCC optimize ("Os")
#include <dirent.h>
#include <fat.h>
#include <ogc/usbstorage.h>
#include <vector>

#include "cheats.h"
#include "cheat_ar.h"
#include "MMU.h"
#include "library/lib_cheats.h"

struct RunningCheat {
	u32 id;
	std::vector<u32> given;      // the code as it was read; code.w may have rewritten itself
	ArCode code;
	bool stopped;
};
static std::vector<RunningCheat> s_run;
bool g_cheatsOn;

//---------------------------------------------------------------------------
// Memory as the codes see it. An Action Replay runs on the ARM7: main RAM without the ARM9's DTCM window
// over it, the ARM7's I/O (X / Y buttons) and WRAM. On top of that the ARM9's side of what the ARM7 cannot
// reach: ITCM, palettes, VRAM, OAM. All through the MMU, which drops compiled code and marks video memory.
// 0x00000000 is the ARM7's BIOS: codes write there through a pointer the game has not set yet.
//---------------------------------------------------------------------------
static inline bool arm9Side(u32 a) { return a < 0x02000000 || (a >= 0x05000000 && a < 0x08000000); }

uint32_t arRead(uint32_t a, int size)
{
	if (a < 0x01000000) return size == 4 ? 0xFFFFFFFF : size == 2 ? 0xFFFF : 0xFF;
	if (a >= 0x10000000) return 0;
	if (arm9Side(a))
		return size == 4 ? _MMU_ARM9_read32(a) : size == 2 ? _MMU_ARM9_read16(a) : _MMU_ARM9_read08(a);
	return size == 4 ? _MMU_read32<ARMCPU_ARM7>(a) : size == 2 ? _MMU_read16<ARMCPU_ARM7>(a) : _MMU_read08<ARMCPU_ARM7>(a);
}

void arWrite(uint32_t a, uint32_t v, int size)
{
	if (a < 0x01000000 || a >= 0x10000000) return;
	if (arm9Side(a)) {
		if (size == 4) _MMU_ARM9_write32(a, v);
		else if (size == 2) _MMU_ARM9_write16(a, v);
		else _MMU_ARM9_write08(a, v);
	} else {
		if (size == 4) _MMU_write32<ARMCPU_ARM7>(a, v);
		else if (size == 2) _MMU_write16<ARMCPU_ARM7>(a, v);
		else _MMU_write08<ARMCPU_ARM7>(a, v);
	}
}

//---------------------------------------------------------------------------
void cheatsRun()
{
	bool any = false;
	for (size_t i = 0; i < s_run.size(); i++) {
		if (!s_run[i].stopped)
			s_run[i].stopped = arRun(s_run[i].code) != AR_DONE;
		any |= !s_run[i].stopped;
	}
	g_cheatsOn = any;
}

void cheatsClear()
{
	std::vector<RunningCheat>().swap(s_run);
	g_cheatsOn = false;
}

bool cheatsStopped(u32 id)
{
	for (size_t i = 0; i < s_run.size(); i++)
		if (s_run[i].id == id) return s_run[i].stopped;
	return false;
}

void cheatsApply(const LibCheats &list)
{
	std::vector<RunningCheat> run;
	run.reserve(list.countOn());
	g_cheatsOn = false;
	for (size_t i = 0; i < list.items.size(); i++) {
		if (!list.on(i))
			continue;
		run.push_back(RunningCheat());
		RunningCheat &r = run.back();
		r.id = list.items[i].id;
		list.code(i, r.given);
		r.code.w = r.given;
		r.stopped = false;
		// One that ran already goes on as it is.
		for (size_t k = 0; k < s_run.size(); k++)
			if (s_run[k].id == r.id && s_run[k].given == r.given) { r.code = s_run[k].code; r.stopped = s_run[k].stopped; }
		g_cheatsOn |= !r.stopped;
	}
	s_run.swap(run);
}

void cheatsLoad(LibCheats &list, const LibRomInfo &info, const char *rom, const char *dir)
{
	list.load(info, rom, dir);
#ifndef DIIS_GUI_TEST
	static bool triedUsb;
	if (!list.items.empty() || triedUsb) return;
	triedUsb = true;
	if (DIR *d = opendir("usb:/")) { closedir(d); return; }
	if (fatMountSimple("usb", &__io_usbstorage)) list.load(info, rom, dir);
#endif
}

void cheatsStart(const LibRomInfo &info, const char *rom, const char *dir)
{
	if (info.isGba || !LibCheats::countKept(dir)) return;
	LibCheats list;
	cheatsLoad(list, info, rom, dir);
	cheatsApply(list);
	printf("Cheats: %d on\n", list.countOn());
}
