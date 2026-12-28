/*	Copyright (C) 2006 yopyop
	Copyright (C) 2008-2009 DeSmuME team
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

#include <string.h>
#include <stdlib.h>
#include <algorithm>
#include <ogc/system.h>
#include <math.h>
#include <malloc.h>
#include <zlib.h>

#include "common.h"
#include "NDSSystem.h"
#include "render3D.h"
#include "MMU.h"
#include "ROMReader.h"
#include "gfx3d.h"
#include "skip3d.h"
#include "utils/decrypt/decrypt.h"
#include "utils/decrypt/crc.h"
#include "bios.h"
#include "bios_gba.h"
#include "gba_ppu.h"
#include "gba_timers.h"
#include "gba_keypad.h"
#include "gba_io.h"
#include "gba_timing.h"
#include "gba_dma.h"
#include "gba_irq.h"
#include "gba_backup.h"
#include "gba_gpio.h"
#include "gba_apu.h"
#include "debug.h"
#include "Disassembler.h"
#include "readwrite.h"
#include "GPU.h"
#include "mem_track.h"
#include "cheats.h"
#include "gx/gx_ds_engineb_render.h"
#include "gx/gx_ds_enginea_render.h"
#include "gx/gx_ds_present.h"
#include "gx/gx_ds_3d_render.h"
#include "gx/gx_fence.h"
#include "texcache.h"
#include "gx/gx_gba_render.h"
#include "gx/gx_rendermode.h"
#include "firmware.h"
#include "path.h"
#ifdef DIIS_JIT
#include "jit/jit.h"
#include "jit/jit_dispatch.h"   // inline JIT dispatch fast path for armInnerLoop
#endif
#include "perf_zones.h"   // no-op macros unless -DDIIS_PERFZONES
#include "perf_run.h"
#include "gx/gx_fallback_log.h"
#ifdef DSLZ_FRAMECRC
#include "harness/harness_profile.h"
#endif
#ifdef DSHEAP_STATS
#include "harness/harness_profile.h"
#include <malloc.h>
#include <ogc/system.h>
// Test hook (Task heap): free heap = the unclaimed arena tails malloc can still grow into plus
// malloc's own free bytes.
void dsHeapStats(const char *when)
{
	struct mallinfo mi = mallinfo();
	harness_profile_emitf("heap %s arena1=%d arena2=%d mfree=%d total=%dKB", when,
		SYS_GetArena1Size() >> 10, SYS_GetArena2Size() >> 10, mi.fordblks >> 10,
		(SYS_GetArena1Size() + SYS_GetArena2Size() + mi.fordblks) >> 10);
}
#endif
#ifdef DIIS_ARM_TIME_SPLIT
#include <ogc/lwp_watchdog.h>
#include <stdio.h>
#endif


PathInfo path;

TCommonSettings CommonSettings;
//static BaseDriver _stub_driver;
//BaseDriver* driver = &_stub_driver;
std::string InputDisplayString;

static BOOL LidClosed = FALSE;
static u8	countLid = 0;


GameInfo gameInfo;
NDSSystem nds;
CFIRMWARE	*firmware = NULL;

using std::min;
using std::max;

int lagframecounter;
int LagFrameFlag;
int lastLag;
int TotalLagFrames;

TSCalInfo TSCal;
//----------------- VIRTUAL MEM ----------------------/
// The DS card is streamed from the ROM file through VMEM_SLOTS cached windows.
// A jump (a card read in no window) reads TEMP_ROM_SIZE into the least
// recently used window, so scattered small reads stay cheap; each further miss
// that continues a window's stream doubles its read, up to TEMP_ROM_MAX. Games
// re-read the same few regions during loads (FAT/overlay tables, B2's archive
// headers), and those reads hit an older window without touching the file.
// Reads go through up to VMEM_FILES handles on the ROM, each remembering its
// file position. libfat's seek walks the cluster chain forward from the
// handle's position, or from the file's first cluster when seeking backward,
// so the cost is the distance walked: a read takes the handle that sits
// nearest at-or-below the target (none moves for a continuing stream), and a
// handle parked deep in a big ROM stays there for the next read nearby.
// Pokemon B2 (512 MB) bounces between a dozen regions while it loads; with one
// handle each jump back cost a walk of up to ~90 MB of chain.
// vmem_buf/vmem_base/vmem_read mirror the window last used (the inline hit
// test MMU_CART_ROM_window()).
#define TEMP_ROM_SIZE	(0x800)		// first read after a jump
#define TEMP_ROM_MAX	(0x10000)	// read-ahead cap for a sequential stream
#define VMEM_SLOTS	16		// cached windows, TEMP_ROM_MAX each (a GBA ROM has none)
#define VMEM_FILES	8		// ROM file handles (opened on demand)
u8* vmem_buf = 0; // the current window: ROM bytes vmem_base..vmem_base+vmem_read
u32 vmem_base = 0;
int vmem_read = 0;

struct VMemSlot { u8* buf; u32 base; int read; u32 chunk; u32 used; };
struct VMemFile { FILE* f; u32 pos; u32 used; };	// pos: file position, ~0u unknown
static VMemSlot vmem_slot[VMEM_SLOTS];
static VMemFile vmem_file[VMEM_FILES];
static int vmem_cur = 0;	// slot mirrored in vmem_buf/vmem_base/vmem_read
static u32 vmem_clock = 0;	// LRU stamps

static void VMem_Select(int i)
{
	VMemSlot& s = vmem_slot[i];
	s.used = ++vmem_clock;
	vmem_cur = i;
	vmem_buf = s.buf;
	vmem_base = s.base;
	vmem_read = s.read;
}

// The handle to read ROM offset pos with: one already there, else the one with
// the shortest cluster walk (forward from its position, or from the start of
// the file when it is past pos), least recently used on a tie. A handle not
// yet opened is opened when all open handles are past pos (it walks from the
// start like any of them would, but they keep their positions).
static VMemFile* VMem_File(u32 pos)
{
	VMemFile* best = 0;
	u32 bestCost = 0;
	bool below = false;
	for (int i = 0; i < VMEM_FILES; i++)
	{
		VMemFile& h = vmem_file[i];
		if (!h.f) continue;
		if (h.pos == pos) return &h;
		const u32 cost = (h.pos < pos) ? pos - h.pos : pos;
		below |= h.pos < pos;
		if (!best || cost < bestCost || (cost == bestCost && h.used < best->used)) { best = &h; bestCost = cost; }
	}
	if (below) return best;
	for (int i = 0; i < VMEM_FILES; i++)
	{
		VMemFile& h = vmem_file[i];
		if (h.f) continue;
		h.f = fopen(path.path.c_str(), "rb");
		if (!h.f) break;
		h.pos = 0;
		return &h;
	}
	return best;
}

// Reads ROM bytes pos..pos+len-1 into dst; returns the count read (0 at end of
// file when allowEof, else retries like the old fill and gives up the same way).
static int VMem_ReadAt(u32 pos, u8* dst, u32 len, bool allowEof, bool* seekFailed)
{
	PR_WAIT(PRW_SD);
	VMemFile* h = VMem_File(pos);
	if (!h) exit(0);
	h->used = ++vmem_clock;
	if (h->pos != pos)
	{
		if (fseek(h->f, pos, SEEK_SET) != 0)
		{
			h->pos = ~0u;
			*seekFailed = true;
			return 0;
		}
		h->pos = pos;
	}
	int err = 0;
	int n;
	while(((n=fread(dst,1,len,h->f)) <=0))
	{
		if (allowEof) { n = 0; break; }	// end of file: the kept tail is still valid
		if (err++ > 15) break;
	}

	if(err>15) exit(0);

	h->pos = pos + (u32)n;
	return n;
}

void Free_VMem();

void Init_VMem()
{
	Free_VMem();

	for (int i = 0; i < VMEM_SLOTS; i++)
		vmem_slot[i].buf = (u8*)memalign(32, TEMP_ROM_MAX);
	for (int i = 0; i < VMEM_SLOTS; i++)
	{
		vmem_slot[i].base = 0;
		vmem_slot[i].read = 0;
		vmem_slot[i].chunk = TEMP_ROM_SIZE;
		vmem_slot[i].used = 0;
	}

	vmem_file[0].f = fopen(path.path.c_str(),"rb");
	if (!vmem_file[0].f) exit(0);
	vmem_file[0].pos = 0;

	// 1st read !
	bool seekFailed = false;
	vmem_slot[0].read = VMem_ReadAt(0, vmem_slot[0].buf, TEMP_ROM_SIZE, false, &seekFailed);
	VMem_Select(0);
};

void Free_VMem()
{
	for (int i = 0; i < VMEM_FILES; i++)
	{
		if (vmem_file[i].f) fclose(vmem_file[i].f);
		vmem_file[i].f = 0;
		vmem_file[i].used = 0;
	}
	for (int i = 0; i < VMEM_SLOTS; i++)
	{
		vmem_slot[i].read = 0;
		free(vmem_slot[i].buf);
		vmem_slot[i].buf = 0;
	}
	vmem_read = 0;	// MMU_CART_ROM_window() misses from here on
};

/* Cart Rom from File */
u8* MMU_CART_ROM(u32 position)
{
	if (!vmem_file[0].f) exit(0); // ahhhhhh

	if ((position >= vmem_base) && (position < (vmem_base+vmem_read)-8)/*safety*/)
	{
		return &vmem_buf[position-vmem_base];
	}

	// Another window holds it.
	for (int i = 0; i < VMEM_SLOTS; i++)
	{
		const VMemSlot& s = vmem_slot[i];
		if (s.read > 8 && position >= s.base && position - s.base < (u32)s.read - 8)
		{
			VMem_Select(i);
			return &vmem_buf[position-vmem_base];
		}
	}

	// A miss in a window's last 8 bytes (or right after it) continues that
	// stream: keep the tail and read on from where it ends.
	for (int i = 0; i < VMEM_SLOTS; i++)
	{
		VMemSlot& s = vmem_slot[i];
		const u32 end = s.base + (u32)s.read;
		if (s.read > 0 && position >= s.base && position <= end)
		{
			const u32 keep = end - position;
			memmove(s.buf, s.buf + (position - s.base), keep);
			s.chunk = (s.chunk < TEMP_ROM_MAX) ? s.chunk * 2 : TEMP_ROM_MAX;
			s.base = position;
			bool seekFailed = false;
			s.read = (int)keep + VMem_ReadAt(end, s.buf + keep, s.chunk - keep, keep != 0, &seekFailed);
			if (seekFailed)
			{
				printf("Error Seeking in VMEM!!!");
				s.base = 0;
				s.read = 0;
			}
			VMem_Select(i);
			return vmem_buf;
		}
	}

	// A jump: the least recently used window (an empty one first).
	int v = 0;
	for (int i = 1; i < VMEM_SLOTS; i++)
		if (vmem_slot[i].used < vmem_slot[v].used) v = i;
	VMemSlot& s = vmem_slot[v];
	s.chunk = TEMP_ROM_SIZE;
	bool seekFailed = false;
	const int n = VMem_ReadAt(position, s.buf, TEMP_ROM_SIZE, false, &seekFailed);
	if (!seekFailed)
	{
		s.base = position;
		s.read = n;
	}else{
		// only here for debugging...we're screwed at this point
		printf("Error Seeking in VMEM!!!");
		s.base = 0;
		s.read = 0;
	}
	VMem_Select(v);
	return vmem_buf;
};

void Desmume_InitOnce()
{
	static bool initOnce = false;
	if(initOnce) return;
	initOnce = true;

	extern void Agg_init(); //no need to include just for this
	Agg_init();
}


int NDS_Init( void) {
	
	MMU_Init();
	
	nds.VCount = 0;


	if (Screen_Init(GFXCORE_DUMMY) != 0)
		return -1;

	gfx3d_init();

	armcpu_new(&NDS_ARM7,1);
	armcpu_new(&NDS_ARM9,0);

#ifdef DIIS_JIT
	jitInit();
#ifdef DIIS_JIT_SELFTEST_BOOT
	// P1 JIT-bringup smoke test (trampoline/arena/cache/linker-stub round
	// trip) - stale scaffolding once P2+ landed, so no longer run on every
	// DIIS_JIT boot (that includes normal/production JIT builds,
	// not just test builds). Opt in explicitly if this is ever needed again.
	jitSelfTest();
#endif
#ifdef DIIS_JIT_SELFTEST
	jitThumbSelfTest();
#endif
#endif

	if (SPU_Init(SNDCORE_DUMMY) != 0)
		return -1;

	WIFI_Init() ;

	// Init calibration info
	TSCal.adc.x1 = 0x0200;
	TSCal.adc.y1 = 0x0200;
	TSCal.scr.x1 = 0x20 + 1; // calibration screen coords are 1-based,
	TSCal.scr.y1 = 0x20 + 1; // either that or NDS_getADCTouchPosX/Y are wrong.
	TSCal.adc.x2 = 0x0E00;
	TSCal.adc.y2 = 0x0800;
	TSCal.scr.x2 = 0xE0 + 1;
	TSCal.scr.y2 = 0x80 + 1;
	TSCal.adc.width = (TSCal.adc.x2 - TSCal.adc.x1);
	TSCal.adc.height = (TSCal.adc.y2 - TSCal.adc.y1);
	TSCal.scr.width = (TSCal.scr.x2 - TSCal.scr.x1);
	TSCal.scr.height = (TSCal.scr.y2 - TSCal.scr.y1);

	return 0;
}

void NDS_DeInit(void) {
#ifdef DIIS_JIT
	jitShutdown();
#endif
	MMU_new.backupDevice.close_rom();	// (a GBA game's save: gbaBackupClose() in NDS_FreeROM())
	if(MMU.CART_ROM != MMU.UNUSED_RAM)
		NDS_FreeROM();

	SPU_DeInit();
	Screen_DeInit();
	MMU_DeInit();
	gpu3D->NDS_3D_Close();

	WIFI_DeInit();
}

BOOL NDS_SetROM(u8 * rom, u32 mask)
{
	MMU_setRom(rom, mask);

	return TRUE;
} 

NDS_header * NDS_getROMHeader(void)
{
	if(MMU.CART_ROM == MMU.UNUSED_RAM) return NULL;
	NDS_header * header = new NDS_header;

	memcpy(header->gameTile, MMU.CART_ROM, 12);
	memcpy(header->gameCode, MMU.CART_ROM + 12, 4);
	header->makerCode = T1ReadWord(MMU.CART_ROM, 16);
	header->unitCode = MMU.CART_ROM[18];
	header->deviceCode = MMU.CART_ROM[19];
	header->cardSize = MMU.CART_ROM[20];
	memcpy(header->cardInfo, MMU.CART_ROM + 21, 8);
	header->flags = MMU.CART_ROM[29];
	header->ARM9src = T1ReadLong(MMU.CART_ROM, 32);
	header->ARM9exe = T1ReadLong(MMU.CART_ROM, 36);
	header->ARM9cpy = T1ReadLong(MMU.CART_ROM, 40);
	header->ARM9binSize = T1ReadLong(MMU.CART_ROM, 44);
	header->ARM7src = T1ReadLong(MMU.CART_ROM, 48);
	header->ARM7exe = T1ReadLong(MMU.CART_ROM, 52);
	header->ARM7cpy = T1ReadLong(MMU.CART_ROM, 56);
	header->ARM7binSize = T1ReadLong(MMU.CART_ROM, 60);
	header->FNameTblOff = T1ReadLong(MMU.CART_ROM, 64);
	header->FNameTblSize = T1ReadLong(MMU.CART_ROM, 68);
	header->FATOff = T1ReadLong(MMU.CART_ROM, 72);
	header->FATSize = T1ReadLong(MMU.CART_ROM, 76);
	header->ARM9OverlayOff = T1ReadLong(MMU.CART_ROM, 80);
	header->ARM9OverlaySize = T1ReadLong(MMU.CART_ROM, 84);
	header->ARM7OverlayOff = T1ReadLong(MMU.CART_ROM, 88);
	header->ARM7OverlaySize = T1ReadLong(MMU.CART_ROM, 92);
	header->unknown2a = T1ReadLong(MMU.CART_ROM, 96);
	header->unknown2b = T1ReadLong(MMU.CART_ROM, 100);
	header->IconOff = T1ReadLong(MMU.CART_ROM, 104);
	header->CRC16 = T1ReadWord(MMU.CART_ROM, 108);
	header->ROMtimeout = T1ReadWord(MMU.CART_ROM, 110);
	header->ARM9unk = T1ReadLong(MMU.CART_ROM, 112);
	header->ARM7unk = T1ReadLong(MMU.CART_ROM, 116);
	memcpy(header->unknown3c, MMU.CART_ROM + 120, 8);
	header->ROMSize = T1ReadLong(MMU.CART_ROM, 128);
	header->HeaderSize = T1ReadLong(MMU.CART_ROM, 132);
	memcpy(header->unknown5, MMU.CART_ROM + 136, 56);
	memcpy(header->logo, MMU.CART_ROM + 192, 156);
	header->logoCRC16 = T1ReadWord(MMU.CART_ROM, 348);
	header->headerCRC16 = T1ReadWord(MMU.CART_ROM, 350);
	memcpy(header->reserved, MMU.CART_ROM + 352, min(160, (int)gameInfo.romsize - 352));

	return header;
} 




void debug()
{
	//if(NDS_ARM9.R[15]==0x020520DC) emu_halt();
	//DSLinux
	//if(NDS_ARM9.CPSR.bits.mode == 0) emu_halt();
	//if((NDS_ARM9.R[15]&0xFFFFF000)==0) emu_halt();
	//if((NDS_ARM9.R[15]==0x0201B4F4)/*&&(NDS_ARM9.R[1]==0x0)*/) emu_halt();
	//AOE
	//if((NDS_ARM9.R[15]==0x01FFE194)&&(NDS_ARM9.R[0]==0)) emu_halt();
	//if((NDS_ARM9.R[15]==0x01FFE134)&&(NDS_ARM9.R[0]==0)) emu_halt();

	//BBMAN
	//if(NDS_ARM9.R[15]==0x02098B4C) emu_halt();
	//if(NDS_ARM9.R[15]==0x02004924) emu_halt();
	//if(NDS_ARM9.R[15]==0x02004890) emu_halt();

	//if(NDS_ARM9.R[15]==0x0202B800) emu_halt();
	//if(NDS_ARM9.R[15]==0x0202B3DC) emu_halt();
	//if((NDS_ARM9.R[1]==0x9AC29AC1)&&(!fait)) {emu_halt();fait = TRUE;}
	//if(NDS_ARM9.R[1]==0x0400004A) {emu_halt();fait = TRUE;}
	/*if(NDS_ARM9.R[4]==0x2E33373C) emu_halt();
	if(NDS_ARM9.R[15]==0x02036668) //emu_halt();
	{
	nds.logcount++;
	sprintf(logbuf, "%d %08X", nds.logcount, NDS_ARM9.R[13]);
	log::ajouter(logbuf);
	if(nds.logcount==89) execute=FALSE;
	}*/
	//if(NDS_ARM9.instruction==0) emu_halt();
	//if((NDS_ARM9.R[15]>>28)) emu_halt();
}

#define DSGBA_LOADER_SIZE 512
enum
{
	ROM_NDS = 0,
	ROM_DSGBA
};

#if 0 /* not used */
//http://www.aggregate.org/MAGIC/#Population%20Count%20(Ones%20Count)
static u32 ones32(u32 x)
{
	/* 32-bit recursive reduction using SWAR...
	but first step is mapping 2-bit values
	into sum of 2 1-bit values in sneaky way
	*/
	x -= ((x >> 1) & 0x55555555);
	x = (((x >> 2) & 0x33333333) + (x & 0x33333333));
	x = (((x >> 4) + x) & 0x0f0f0f0f);
	x += (x >> 8);
	x += (x >> 16);
	return(x & 0x0000003f);
}
#endif

void GameInfo::populate()
{
	NDS_header * _header = NDS_getROMHeader();
	header = *_header;
	delete _header;

	if (
		//Option 1. - look for this instruction in the game title
		//(did this ever work?)
		//(header->gameTile[0] == 0x2E) && 
		//(header->gameTile[1] == 0x00) && 
		//(header->gameTile[2] == 0x00) && 
		//(header->gameTile[3] == 0xEA)
		//) &&
		//option 2. - look for gamecode #### (default for ndstool)
		//or an invalid gamecode
		(
			((header.gameCode[0] == 0x23) && 
			(header.gameCode[1] == 0x23) && 
			(header.gameCode[2] == 0x23) && 
			(header.gameCode[3] == 0x23)
			) || 
			(header.gameCode[0] == 0x00) 
		)
		&&
			header.makerCode == 0x0
		)
	{
		memset(ROMserial, 0, sizeof(ROMserial));
		strcpy(ROMserial, "Homebrew");
	}
	else
	{
		//--DCN: Not going to upgrade this. I don't want
		//       to use the extra memory space required.
		memset(ROMserial, '_', sizeof(ROMserial));
		memcpy(ROMserial, header.gameTile, strlen(header.gameTile) < 12 ? strlen(header.gameTile) : 12);
		memcpy(ROMserial+12+1, header.gameCode, 4);
		memcpy(ROMserial+12+1+4, &header.makerCode, 2);
		memset(ROMserial+19, '\0', 1);
	}
}

// NDS_LoadROM()'s GBA-routing peek below requires both the GBATEK
// offset-0xB2 fixed byte (0x96) AND this fixed 156-byte Nintendo-logo bitmap
// at offset 0x04..0x9F (GBATEK; the real GBA BIOS itself refuses to boot
// anything that doesn't match it, checked byte-for-byte against a real,
// unmodified commercial dump: The Legend of Zelda: The Minish Cap (USA)).
// The 0xB2 byte alone is not decisive -- a hand-built (non-ndstool) DS
// header can carry 0x96 at that same offset -- so both checks must pass
// (see the peek[] check below) before routing to the GBA load path.
// Duplicated (documented, not shared) from utils/decrypt/header.cpp's own
// DetectRomType(), which carries the identical table and reasoning but isn't
// presently compiled into this port's build (source/utils/decrypt/ isn't
// one of the Makefile's SOURCES directories) -- kept in sync by comment, not
// by linkage.
static const u8 GBA_LOGO[156] = {
	0x24,0xFF,0xAE,0x51,0x69,0x9A,0xA2,0x21,0x3D,0x84,0x82,0x0A,0x84,0xE4,0x09,0xAD,
	0x11,0x24,0x8B,0x98,0xC0,0x81,0x7F,0x21,0xA3,0x52,0xBE,0x19,0x93,0x09,0xCE,0x20,
	0x10,0x46,0x4A,0x4A,0xF8,0x27,0x31,0xEC,0x58,0xC7,0xE8,0x33,0x82,0xE3,0xCE,0xBF,
	0x85,0xF4,0xDF,0x94,0xCE,0x4B,0x09,0xC1,0x94,0x56,0x8A,0xC0,0x13,0x72,0xA7,0xFC,
	0x9F,0x84,0x4D,0x73,0xA3,0xCA,0x9A,0x61,0x58,0x97,0xA3,0x27,0xFC,0x03,0x98,0x76,
	0x23,0x1D,0xC7,0x61,0x03,0x04,0xAE,0x56,0xBF,0x38,0x84,0x00,0x40,0xA7,0x0E,0xFD,
	0xFF,0x52,0xFE,0x03,0x6F,0x95,0x30,0xF1,0x97,0xFB,0xC0,0x85,0x60,0xD6,0x80,0x25,
	0xA9,0x63,0xBE,0x03,0x01,0x4E,0x38,0xE2,0xF9,0xA2,0x34,0xFF,0xBB,0x3E,0x03,0x44,
	0x78,0x00,0x90,0xCB,0x88,0x11,0x3A,0x94,0x65,0xC0,0x7C,0x63,0x87,0xF0,0x3C,0xAF,
	0xD6,0x25,0xE4,0x8B,0x38,0x0A,0xAC,0x72,0x21,0xD4,0xF8,0x07,
};

// ROM change: frees everything the last game made, so that the heap is back to what it was before the
// first ROM and every game (a GBA ROM: up to 32 MB in one piece) finds the same memory. Each owner
// makes its buffers again on demand. Kept: what exists from boot on (main RAM, the two regular 3D
// lists, the CPU rasterizer, sound, XFBs) and the JIT's static arenas.
static void NDS_ReleaseGame()
{
	extern mutex_t vidmutex;
	const bool lock = vidmutex != LWP_MUTEX_NULL;
	if (lock) {
		LWP_MutexLock(vidmutex);
		gxFenceWait(gxFenceIssue());   // the GPU is done with every buffer freed below
		gxDsPresentRelease();
	}
	gxDsEngineARenderShutdown();
	gxDsEngineBRenderShutdown();
	gxDs3dRenderShutdown();
	gxGbaRenderShutdown();
	if (lock) LWP_MutexUnlock(vidmutex);
	TexCache_Reset();
	gfx3d_releaseGame();
#ifdef DIIS_JIT
	jitShutdown();
	jitInit();
#endif
	MMU_new.backupDevice.release();
	cheatsClear();
	delete firmware;	// (NDS_Reset() makes the next one)
	firmware = NULL;
	// The new ROM's name was taken while the last game still filled the heap: copies further down.
	path.path = std::string(path.path.c_str());
	path.RomName = std::string(path.RomName.c_str());
	if (g_memReleasedHook) g_memReleasedHook();
}

// The flat GBA ROM buffer (up to 32 MB), as high in the heap as it can go. A DS game played later
// fills the heap from the bottom, and what it never frees (lazily made render buffers) then stays
// below this buffer's place: the next GBA game still finds one piece that is large enough. NULL: no room.
static u8* gbaAllocRom(size_t bytes)
{
	const s32 STEP = 2 * 1024 * 1024, KEEP = 8 * 1024 * 1024;   // KEEP: what the other threads can still allocate meanwhile
	const s32 room = (s32)(SYS_GetArena2Size() + mallinfo().fordblks) - (s32)bytes - KEEP;
	for (s32 below = room > 0 ? room / STEP * STEP : 0; below >= 0; below -= STEP)
	{
		void* volatile filler = below ? malloc(below) : NULL;       // (volatile: or GCC drops the pairs)
		void* volatile probe = (filler || !below) ? malloc(bytes) : NULL;   // without exceptions a failing new[] would abort
		const bool ok = probe != NULL;
		free(probe);
		u8* p = ok ? new u8[bytes] : NULL;
		free(filler);
		if (p) return p;
	}
	return NULL;
}

int NDS_LoadROM(const char *filename, const char *logicalFilename)
{
	if (filename == NULL)
		return -1;	
	
	ROMReader_struct	*reader;
	int					ret;
	int					type = ROM_NDS;
	void				*file;
	u8					*data;
	char				buf[MAX_PATH];
	char				*noext = strdup(filename);

	reader = ROMReaderInit(&noext);
	
	if (logicalFilename)
		path.init(logicalFilename);
	else
		path.init(filename);

	/*
	if(!strcasecmp(path.extension().c_str(), "zip"))		
		type = ROM_NDS;
	else if (!strcasecmp(path.extension().c_str(), "nds"))
		type = ROM_NDS;
	else 
	//*/
	if (path.isdsgba(path.path))
		type = ROM_DSGBA;


	file = reader->Init(filename);
	if (!file)
	{
		reader->DeInit(file);
		free(noext);
		return -1;
	}

	u32 size = reader->Size(file);

	if(type == ROM_DSGBA)
	{
		reader->Seek(file, DSGBA_LOADER_SIZE, SEEK_SET);
		size -= DSGBA_LOADER_SIZE;
	}

	//check that size is at least the size of the header
	if (size < 352) {
		reader->DeInit(file);
		free(noext);
		return -1;
	}

	// roadmap #20 (GBA compat), §12.3 step 6 (+ post-landing regression fix,
	// see GBA_LOGO's comment above): peek the GBATEK offset-0xB2 magic byte
	// *and* the full 156-byte Nintendo-logo bitmap to route a real .gba
	// cartridge to its own load path *before* any of the DS-shaped
	// decrypt/copy logic below runs (that logic assumes an NDS_header,
	// which a GBA cart doesn't have; DecryptSecureArea's own ROMTYPE_GBA
	// case would otherwise just reject it). Checked directly here rather
	// than exposing DetectRomType/header.h to NDSSystem.cpp, since this is
	// the only place that needs the classification this early, before
	// deciding how much of the file to read.
	{
		u8 peek[0xB3];
		reader->Read(file, peek, sizeof(peek));
		// rewind to where the DS path below expects the stream to be.
		reader->Seek(file, (type == ROM_DSGBA) ? DSGBA_LOADER_SIZE : 0, SEEK_SET);

		if (peek[0xB2] == 0x96 && memcmp(peek + 0x04, GBA_LOGO, sizeof(GBA_LOGO)) == 0)
		{
			reader->DeInit(file);
			free(noext);

			// A real GBA cart is memory-mapped (unlike the DS card, which
			// isn't) and small enough (32 MB max) to just load flat into
			// one buffer -- DS's demand-paged Init_VMem()/MMU_CART_ROM()
			// scheme exists for DS carts up to 512 MB+, not needed here.
			if (MMU.CART_ROM != MMU.UNUSED_RAM)
				NDS_FreeROM();
			NDS_ReleaseGame();

			u32 gbaMask = size - 1;
			gbaMask |= gbaMask >> 1;
			gbaMask |= gbaMask >> 2;
			gbaMask |= gbaMask >> 4;
			gbaMask |= gbaMask >> 8;
			gbaMask |= gbaMask >> 16;

			u8* gbaData = gbaAllocRom((size_t)gbaMask + 1);
			if (!gbaData)
			{
				printf("GBA ROM: no memory for %u KB\n", (unsigned)((gbaMask + 1) >> 10));
				return -1;
			}
			for (u32 i = size; i <= gbaMask; i++)      // past the file's end: the open cartridge bus (MMU.cpp, gbaRomBeyond())
				gbaData[i] = (u8)((i >> 1) >> ((i & 1) * 8));

			// Raw fopen, bypassing the ROMReader abstraction for this bulk
			// read -- the same thing Init_VMem() below already does for
			// DS's own full-ROM body (only the small header peek above
			// goes through `reader`), so this isn't a new limitation.
			FILE* gf = fopen(filename, "rb");
			if (!gf) { delete[] gbaData; return -1; }
			if (type == ROM_DSGBA) fseek(gf, DSGBA_LOADER_SIZE, SEEK_SET);
			size_t gbaRead = fread(gbaData, 1, size, gf);
			fclose(gf);
			if (gbaRead != size) { delete[] gbaData; return -1; }

			gameInfo.resize(size);

			// Dual-purpose reuse: MMU.CART_ROM/CART_ROM_MASK is the DS
			// card-controller's loaded-ROM storage everywhere else in this
			// file, but nothing DS-specific can ever dereference it in GBA
			// mode (every ARM7 memory access is intercepted by the isGBA
			// guard in MMU.h before reaching any DS-only code path, slot-1
			// controller emulation included) -- so it's also where
			// _MMU_ARM7GBA_read/write* (MMU.cpp) source real cartridge-ROM
			// reads for 0x08000000+, and setting it here is also what
			// keeps NDS_getROMHeader() (called from NDS_Reset()/
			// GameInfo::populate()) from returning NULL and aborting reset.
			NDS_SetROM(gbaData, gbaMask);

			// gameInfo.isGBA/MMU.isGBA/the JIT profile swap -- see that
			// function's own comments. This is the real-load call site its
			// comment already anticipated.
			NDS_DebugForceGBAMode(true);

			// §4.3 step 4 (cartridge save memory): detect SRAM/EEPROM/Flash
			// from the ID string the real cart's linker embeds (gbaData is
			// the actual file content; gbaMask+1 may be larger, zero-padded
			// out to the next power of two, so scan just `size` real bytes)
			// and load any existing save next to where DS .dsv saves already
			// go (path.BATTERY), as <romname>.sav -- a flat raw dump, the
			// same format real backup devices and other GBA emulators use.
			// Both calls are here, once, at ROM-load time -- NOT in
			// NDS_Reset()'s GBA block below, or a soft reset (or this
			// function's own NDS_Reset() call two lines down) would wipe
			// the player's save.
			gbaRomMirrored = size == 0x100000 && gbaData[0xAC] == 'F';   // Classic NES Series
			gbaBackupDetect(gbaData, size);
			gbaGpioDetect(gbaData, size);
			{
				char savPath[MAX_PATH];
				memset(savPath, 0, sizeof(savPath));
				path.getpathnoext(path.BATTERY, savPath);
				strcat(savPath, ".sav");
				gbaBackupLoadFile(savPath);
			}

			NDS_Reset();

			// GameInfo::populate() is skipped -- it parses DS-header-shaped
			// fields (NDS_getROMHeader()) that are meaningless for a GBA
			// cart. Set the cosmetic fields directly from the real GBA
			// header instead: internal title (offset 0xA0, 12 bytes) +
			// game code (offset 0xAC, 4 bytes).
			gameInfo.crc = 0;
			memset(gameInfo.ROMserial, 0, sizeof(gameInfo.ROMserial));
			memcpy(gameInfo.ROMserial, gbaData + 0xA0, 12);
			memset(gameInfo.ROMname, 0, sizeof(gameInfo.ROMname));
			memcpy(gameInfo.ROMname, gbaData + 0xAC, 4);
			INFO("\nGBA ROM loaded (%u bytes, mask 0x%08X)\n", (unsigned)size, (unsigned)gbaMask);
			INFO("ROM serial: %s\n", gameInfo.ROMserial);

			return (int)size;
		}
	}

	//zero 25-dec-08 - this used to yield a mask which was 2x large
	//mask = size; 
	u32 mask = size-1; 
	mask |= (mask >>1);
	mask |= (mask >>2);
	mask |= (mask >>4);
	mask |= (mask >>8);
	mask |= (mask >>16);

	gameInfo.resize(size);

	// The old ROM and all the last game made are freed first. The file is closed over it: its buffers
	// were taken from what the last game left and would sit in the middle of the memory it gives back.
	reader->DeInit(file);
	free(noext);
	if(MMU.CART_ROM != MMU.UNUSED_RAM)
		NDS_FreeROM();
	NDS_ReleaseGame();

	//data = new u8[mask + 1];
	data = new u8[SMALL_READ];
	file = data ? reader->Init(filename) : NULL;
	if (!file)
	{
		delete[] data;
		return -1;
	}
	if (type == ROM_DSGBA) reader->Seek(file, DSGBA_LOADER_SIZE, SEEK_SET);

	ret = reader->Read(file, data, SMALL_READ);
	reader->DeInit(file);

	//decrypt if necessary..
	//but this is untested and suspected to fail on big endian, so lets not support this on big endian
#ifndef WORDS_BIGENDIAN
	bool okRom = DecryptSecureArea(data,size);

	if(!okRom) {
		printf("Specified file is not a valid rom\n");
		return -1;
	}
#endif

	MMU_unsetRom();
	NDS_SetROM(data, mask);

	// A DS ROM loaded after a GBA cart in the same session: drop GBA mode
	// (gameInfo.isGBA/MMU.isGBA/ARM7 JIT profile) before NDS_Reset() reads it,
	// or the DS game boots with ARM9 held and ARM7 on the GBA memory map.
	NDS_DebugForceGBAMode(false);
	
	Init_VMem(); // Virtual ROM Memory

	NDS_Reset();

	memset(buf, 0, MAX_PATH);

	path.getpathnoext(path.BATTERY, buf);
	
	strcat(buf, ".dsv");							// DeSmuME memory card	:)

	MMU_new.backupDevice.load_rom(buf);

	gameInfo.populate();
	//gameInfo.crc = crc32(0,data,size);
	gameInfo.crc = 0; // Not calculating as we are using VM.  If there's really a need I can figure out something
	INFO("\nROM crc: %08X\n", gameInfo.crc);
	INFO("ROM serial: %s\n", gameInfo.ROMserial);

	return ret;
}

void NDS_FreeROM(void)
{
	gbaBackupClose();
	if ((u8*)MMU.CART_ROM == (u8*)gameInfo.romdata)
		gameInfo.romdata = NULL;
	if (MMU.CART_ROM != MMU.UNUSED_RAM)
		delete [] MMU.CART_ROM;

	Free_VMem(); // Virtual ROM Memory

	MMU_unsetRom();
}



// Ends the game and gives back its memory. Nothing runs until the next NDS_LoadROM().
void NDS_CloseROM()
{
	if (MMU.CART_ROM != MMU.UNUSED_RAM)
		NDS_FreeROM();
	NDS_ReleaseGame();
}

int NDS_ImportSave(const char *filename)
{
	if (strlen(filename) < 4)
		return 0;

	if (memcmp(filename+strlen(filename)-4, ".duc", 4) == 0)
		return MMU_new.backupDevice.load_duc(filename);
	else
		if (MMU_new.backupDevice.load_no_gba(filename))
			return 1;
		else
			return MMU_new.backupDevice.load_raw(filename);

	return 0;
}

bool NDS_ExportSave(const char *filename)
{
	if (strlen(filename) < 4)
		return false;

	if (memcmp(filename+strlen(filename)-5, ".sav*", 5) == 0)
	{
		char tmp[MAX_PATH];
		memset(tmp, 0, MAX_PATH);
		strcpy(tmp, filename);
		tmp[strlen(tmp)-1] = 0;
		return MMU_new.backupDevice.save_no_gba(tmp);
	}

	if (memcmp(filename+strlen(filename)-4, ".sav", 4) == 0)
		return MMU_new.backupDevice.save_raw(filename);

	return false;
}
/*
static int WritePNGChunk(FILE *fp, uint32 size, const char *type, const uint8 *data)
{
	uint32 crc;

	uint8 tempo[4];

	tempo[0]=size>>24;
	tempo[1]=size>>16;
	tempo[2]=size>>8;
	tempo[3]=size;

	if(fwrite(tempo,4,1,fp)!=1)
		return 0;
	if(fwrite(type,4,1,fp)!=1)
		return 0;

	if(size)
		if(fwrite(data,1,size,fp)!=size)
			return 0;

	crc = crc32(0,(uint8 *)type,4);
	if(size)
		crc = crc32(crc,data,size);

	tempo[0]=crc>>24;
	tempo[1]=crc>>16;
	tempo[2]=crc>>8;
	tempo[3]=crc;

	if(fwrite(tempo,4,1,fp)!=1)
		return 0;
	return 1;
}

int NDS_WritePNG(const char *fname)
{
	int x, y;
	int width=256;
	int height=192*2;
	u16 * bmp = (u16 *)GPU_screen;
	FILE *pp=NULL;
	gxDsPresentResolveAll(); // Task directpresent
	uint8 *compmem = NULL;
	uLongf compmemsize = (uLongf)( (height * (width + 1) * 3 * 1.001 + 1) + 12 );

	if(!(compmem=(uint8 *)malloc(compmemsize)))
		return 0;

	if(!(pp=fopen(fname, "wb")))
	{
		goto PNGerr;
	}
	{
		static uint8 header[8]={137,80,78,71,13,10,26,10};
		if(fwrite(header,8,1,pp)!=1)
			goto PNGerr;
	}

	{
		uint8 chunko[13];

		chunko[0] = width >> 24;		// Width
		chunko[1] = width >> 16;
		chunko[2] = width >> 8;
		chunko[3] = width;

		chunko[4] = height >> 24;		// Height
		chunko[5] = height >> 16;
		chunko[6] = height >> 8;
		chunko[7] = height;

		chunko[8]=8;				// 8 bits per sample(24 bits per pixel)
		chunko[9]=2;				// Color type; RGB triplet
		chunko[10]=0;				// compression: deflate
		chunko[11]=0;				// Basic adapative filter set(though none are used).
		chunko[12]=0;				// No interlace.

		if(!WritePNGChunk(pp,13,"IHDR",chunko))
			goto PNGerr;
	}

	{
		uint8 *tmp_buffer;
		uint8 *tmp_inc;
		tmp_inc = tmp_buffer = (uint8 *)malloc((width * 3 + 1) * height);

		for(y=0;y<height;y++)
		{
			*tmp_inc = 0;
			tmp_inc++;
			for(x=0;x<width;x++)
			{
				int r,g,b;
				u16 pixel = bmp[y*256+x];
				r = pixel>>10;
				pixel-=r<<10;
				g = pixel>>5;
				pixel-=g<<5;
				b = pixel;
				r*=255/31;
				g*=255/31;
				b*=255/31;
				tmp_inc[0] = b;
				tmp_inc[1] = g;
				tmp_inc[2] = r;
				tmp_inc += 3;
			}
		}

		if(compress(compmem, &compmemsize, tmp_buffer, height * (width * 3 + 1))!=Z_OK)
		{
			if(tmp_buffer) free(tmp_buffer);
			goto PNGerr;
		}
		if(tmp_buffer) free(tmp_buffer);
		if(!WritePNGChunk(pp,compmemsize,"IDAT",compmem))
			goto PNGerr;
	}
	if(!WritePNGChunk(pp,0,"IEND",0))
		goto PNGerr;

	free(compmem);
	fclose(pp);

	return 1;

PNGerr:
	if(compmem)
		free(compmem);
	if(pp)
		fclose(pp);
	return(0);
}
//*/

typedef struct
{
	u32 size;
	s32 width;
	s32 height;
	u16 planes;
	u16 bpp;
	u32 cmptype;
	u32 imgsize;
	s32 hppm;
	s32 vppm;
	u32 numcol;
	u32 numimpcol;
} bmpimgheader_struct;

#include "PACKED.h"
typedef struct
{
	u16 id __PACKED;
	u32 size __PACKED;
	u16 reserved1 __PACKED;
	u16 reserved2 __PACKED;
	u32 imgoffset __PACKED;
} bmpfileheader_struct;
#include "PACKED_END.h"

void NDS_Sleep() { nds.sleeping = TRUE; }
void NDS_ToggleCardEject()
{
	if(!nds.cardEjected)
	{
		//staff of kings will test this (it also uses the arm9 0xB8 poll)
		NDS_makeIrq(ARMCPU_ARM7, IRQ_BIT_GC_IREQ_MC);
	}
	nds.cardEjected ^= TRUE;
}

class FrameSkipper
{
public:
	void RequestSkip()
	{
		nextSkip = true;
	}
	void OmitSkip(bool force, bool forceEvenIfCapturing=false)
	{
		nextSkip = false;
		if((force && consecutiveNonCaptures > 30) || forceEvenIfCapturing)
		{
			SkipCur2DFrame = false;
			SkipCur3DFrame = false;
			SkipNext2DFrame = false;
			if(forceEvenIfCapturing)
				consecutiveNonCaptures = 0;
		}
	}
	void Advance()
	{
		bool capturing = (MainScreen.gpu->dispCapCnt.enabled || (MainScreen.gpu->dispCapCnt.val & 0x80000000));

		if(capturing && consecutiveNonCaptures > 30)
		{
			// the worst-looking graphics corruption problems from frameskip
			// are the result of skipping the capture on first frame it turns on.
			// so we do this to handle the capture immediately,
			// despite the risk of 1 frame of 2d/3d mismatch or wrong screen display.
			SkipNext2DFrame = false;
			nextSkip = false;
		}
		else if(lastOffset != MainScreen.offset && lastSkip && !skipped)
		{
			// if we're switching from not skipping to skipping
			// and the screens are also switching around this frame,
			// go for 1 extra frame without skipping.
			// this avoids the scenario where we only draw one of the two screens
			// when a game is switching screens every frame.
			nextSkip = false;
		}

		if(capturing)
			consecutiveNonCaptures = 0;
		else if(!(consecutiveNonCaptures > 9000)) // arbitrary cap to avoid eventual wrap
			consecutiveNonCaptures++;
		lastLastOffset = lastOffset;
		lastOffset = MainScreen.offset;
		lastSkip = skipped;
		skipped = nextSkip;
		nextSkip = false;

		SkipCur2DFrame = SkipNext2DFrame;
		SkipCur3DFrame = skipped;
		SkipNext2DFrame = skipped;
	}
	FORCEINLINE bool ShouldSkip2D()
	{
		return SkipCur2DFrame;
	}
	FORCEINLINE bool ShouldSkip3D()
	{
		return SkipCur3DFrame;
	}
	FrameSkipper()
	{
		nextSkip = false;
		skipped = false;
		lastSkip = false;
		lastOffset = 0;
		SkipCur2DFrame = false;
		SkipCur3DFrame = false;
		SkipNext2DFrame = false;
		consecutiveNonCaptures = 0;
	}
private:
	bool nextSkip;
	bool skipped;
	bool lastSkip;
	int lastOffset;
	int lastLastOffset;
	int consecutiveNonCaptures;
	bool SkipCur2DFrame;
	bool SkipCur3DFrame;
	bool SkipNext2DFrame;
};
static FrameSkipper frameSkipper;


void NDS_SkipNextFrame() {
//	if (!driver->AVI_IsRecording()) {
		frameSkipper.RequestSkip();
//	}
}
void NDS_OmitFrameSkip(int force) {
	frameSkipper.OmitSkip(force > 0, force > 1);
}

#define INDEX(i) ((((i)>>16)&0xFF0)|(((i)>>4)&0xF))


enum ESI_DISPCNT
{
	ESI_DISPCNT_HStart, ESI_DISPCNT_HBlank
};

u64 nds_timer;
u64 nds_arm9_timer, nds_arm7_timer;

static const u64 kNever = 0xFFFFFFFFFFFFFFFFULL;

struct TSequenceItem
{
	u64 timestamp;
	u32 param;
	bool enabled;

	virtual void save(EMUFILE* os)
	{
		write64le(timestamp,os);
		write32le(param,os);
		writebool(enabled,os);
	}

	virtual bool load(EMUFILE* is)
	{
		if(read64le(&timestamp,is) != 1) return false;
		if(read32le(&param,is) != 1) return false;
		if(readbool(&enabled,is) != 1) return false;
		return true;
	}

	FORCEINLINE bool isTriggered()
	{
		return enabled && nds_timer >= timestamp;
	}

	FORCEINLINE u64 next()
	{
		return timestamp;
	}
};

struct TSequenceItem_GXFIFO : public TSequenceItem
{
	FORCEINLINE bool isTriggered()
	{
		return enabled && nds_timer >= MMU.gfx3dCycles;
	}

	FORCEINLINE void exec()
	{
		IF_DEVELOPER(DEBUG_statistics.sequencerExecutionCounters[4]++);
		while(isTriggered()) {
			enabled = false;
			gfx3d_execute3D();
		}
	}

	FORCEINLINE u64 next()
	{
		if(enabled) return MMU.gfx3dCycles;
		else return kNever;
	}
};

template<int procnum, int num> struct TSequenceItem_Timer : public TSequenceItem
{
	FORCEINLINE bool isTriggered()
	{
		return enabled && nds_timer >= nds.timerCycle[procnum][num];
	}

	FORCEINLINE void schedule()
	{
		enabled = MMU.timerON[procnum][num] && MMU.timerMODE[procnum][num] != 0xFFFF;
	}

	FORCEINLINE u64 next()
	{
		return nds.timerCycle[procnum][num];
	}

	FORCEINLINE void exec()
	{
		IF_DEVELOPER(DEBUG_statistics.sequencerExecutionCounters[13+procnum*4+num]++);
		u8* regs = procnum==0?MMU.ARM9_REG:MMU.ARM7_REG;
		bool first = true, over;
		//we'll need to check chained timers..
		for(int i=num;i<4;i++)
		{
			//maybe too many checks if this is here, but we need it here for now
			if(!MMU.timerON[procnum][i]) return;

			if(MMU.timerMODE[procnum][i] == 0xFFFF)
			{
				++(MMU.timer[procnum][i]);
				over = !MMU.timer[procnum][i];
			}
			else
			{
				if(!first) break; //this timer isn't chained. break the chain
				first = false;

				over = true;
				int remain = 65536 - MMU.timerReload[procnum][i];
				int ctr=0;
				while(nds.timerCycle[procnum][i] <= nds_timer) {
					nds.timerCycle[procnum][i] += (remain << MMU.timerMODE[procnum][i]);
					ctr++;
				}
#ifndef NDEBUG
				if(ctr>1) {
					// timer period shorter than the sequencer granularity (seen in
					// Pokemon HG); upstream's per-hit print floods the log, warn once
					static bool warned = false;
					if(!warned) { warned = true; printf("timer: %d periods elapsed in one sequencer step (warned once)\n", ctr); }
				}
#endif
			}

			if(over)
			{
				MMU.timer[procnum][i] = MMU.timerReload[procnum][i];
				if(T1ReadWord(regs, 0x102 + i*4) & 0x40) 
				{
					if(procnum==ARMCPU_ARM7) SPU_Sync();
					NDS_makeIrq(procnum, IRQ_BIT_TIMER_0 + i);
				}
			}
			else
				break; //no more chained timers to trigger. we're done here
		}
	}
};

template<int procnum, int chan> struct TSequenceItem_DMA : public TSequenceItem
{
	DmaController* controller;

	FORCEINLINE bool isTriggered()
	{
		return (controller->dmaCheck && nds_timer>= controller->nextEvent);
	}

	FORCEINLINE bool isEnabled() { 
		return controller->dmaCheck?TRUE:FALSE;
	}

	FORCEINLINE u64 next()
	{
		return controller->nextEvent;
	}

	FORCEINLINE void exec()
	{
		IF_DEVELOPER(DEBUG_statistics.sequencerExecutionCounters[5+procnum*4+chan]++);

		//printf("exec from TSequenceItem_DMA: %d %d\n",procnum,chan);
		PZ_SCOPE(PZ_DMA);
		controller->exec();
//		//give gxfifo dmas a chance to re-trigger
//		if(MMU.DMAStartTime[procnum][chan] == EDMAMode_GXFifo) {
//			MMU.DMAing[procnum][chan] = FALSE;
//			if (gxFIFO.size <= 127) 
//			{
//				execHardware_doDma(procnum,chan,EDMAMode_GXFifo);
//				if (MMU.DMACompleted[procnum][chan])
//					goto docomplete;
//				else return;
//			}
//		}
//
//docomplete:
//		if (MMU.DMACompleted[procnum][chan])	
//		{
//			u8* regs = procnum==0?MMU.ARM9_REG:MMU.ARM7_REG;
//
//			//disable the channel
//			if(MMU.DMAStartTime[procnum][chan] != EDMAMode_GXFifo) {
//				T1WriteLong(regs, 0xB8 + (0xC*chan), T1ReadLong(regs, 0xB8 + (0xC*chan)) & 0x7FFFFFFF);
//				MMU.DMACrt[procnum][chan] &= 0x7FFFFFFF; //blehhh i hate this shit being mirrored in memory
//			}
//
//			if((MMU.DMACrt[procnum][chan])&(1<<30)) {
//				if(procnum==0) NDS_makeARM9Int(8+chan);
//				else NDS_makeARM7Int(8+chan);
//			}
//
//			MMU.DMAing[procnum][chan] = FALSE;
//		}

	}
};

struct TSequenceItem_divider : public TSequenceItem
{
	FORCEINLINE bool isTriggered()
	{
		return MMU.divRunning && nds_timer >= MMU.divCycles;
	}

	bool isEnabled() { return MMU.divRunning!=0; }

	FORCEINLINE u64 next()
	{
		return MMU.divCycles;
	}

	void exec()
	{
		IF_DEVELOPER(DEBUG_statistics.sequencerExecutionCounters[2]++);
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2A0, (u32)MMU.divResult);
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2A4, (u32)(MMU.divResult >> 32));
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2A8, (u32)MMU.divMod);
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2AC, (u32)(MMU.divMod >> 32));
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x280, MMU.divCnt);
		MMU.divRunning = FALSE;
	}

};

struct TSequenceItem_sqrtunit : public TSequenceItem
{
	FORCEINLINE bool isTriggered()
	{
		return MMU.sqrtRunning && nds_timer >= MMU.sqrtCycles;
	}

	bool isEnabled() { return MMU.sqrtRunning!=0; }

	FORCEINLINE u64 next()
	{
		return MMU.sqrtCycles;
	}

	FORCEINLINE void exec()
	{
		IF_DEVELOPER(DEBUG_statistics.sequencerExecutionCounters[3]++);
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B4, MMU.sqrtResult);
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B0, MMU.sqrtCnt);
		MMU.sqrtRunning = FALSE;
	}

};

struct Sequencer
{
	bool nds_vblankEnded;
	bool reschedule;
	// Scan cache for everything except dispcnt (which is always enabled and fires every ~1000
	// cycles) and gxfifo (nsmb-slow: tested on its own; a game that feeds the GXFIFO with CPU stores
	// moves it thousands of times a frame): othersNext is the earliest trigger time among the
	// divider, sqrt, DMA and timer items as of the last findNext(). It stays a valid lower bound until
	// something that creates or moves an item's event earlier runs, and every such path goes through
	// NDS_RescheduleEvents() / NDS_RescheduleTimers/DMA(), which set eventsDirty. Most
	// NDS_Reschedule() requests (IRQ flag/mask writes, CPSR writes, setIF) don't touch events
	// and used to cost two full 20-item scans each.
	bool eventsDirty;
	u64 othersNext;
	TSequenceItem dispcnt;
	TSequenceItem wifi;
	TSequenceItem_divider divider;
	TSequenceItem_sqrtunit sqrtunit;
	TSequenceItem_GXFIFO gxfifo;
	TSequenceItem_DMA<0,0> dma_0_0; TSequenceItem_DMA<0,1> dma_0_1; 
	TSequenceItem_DMA<0,2> dma_0_2; TSequenceItem_DMA<0,3> dma_0_3; 
	TSequenceItem_DMA<1,0> dma_1_0; TSequenceItem_DMA<1,1> dma_1_1; 
	TSequenceItem_DMA<1,2> dma_1_2; TSequenceItem_DMA<1,3> dma_1_3; 
	TSequenceItem_Timer<0,0> timer_0_0; TSequenceItem_Timer<0,1> timer_0_1;
	TSequenceItem_Timer<0,2> timer_0_2; TSequenceItem_Timer<0,3> timer_0_3;
	TSequenceItem_Timer<1,0> timer_1_0; TSequenceItem_Timer<1,1> timer_1_1;
	TSequenceItem_Timer<1,2> timer_1_2; TSequenceItem_Timer<1,3> timer_1_3;

	void init();

	void execHardware();
	void execDmaTimers();
	u64 findNext();
	u64 scanOthers();

	void save(EMUFILE* os)
	{
		write64le(nds_timer,os);
		write64le(nds_arm9_timer,os);
		write64le(nds_arm7_timer,os);
		dispcnt.save(os);
		divider.save(os);
		sqrtunit.save(os);
		gxfifo.save(os);
		wifi.save(os);
#define SAVE(I,X,Y) I##_##X##_##Y .save(os);
		SAVE(timer,0,0); SAVE(timer,0,1); SAVE(timer,0,2); SAVE(timer,0,3); 
		SAVE(timer,1,0); SAVE(timer,1,1); SAVE(timer,1,2); SAVE(timer,1,3); 
		SAVE(dma,0,0); SAVE(dma,0,1); SAVE(dma,0,2); SAVE(dma,0,3); 
		SAVE(dma,1,0); SAVE(dma,1,1); SAVE(dma,1,2); SAVE(dma,1,3); 
#undef SAVE
	}

	bool load(EMUFILE* is, int version)
	{
		if(read64le(&nds_timer,is) != 1) return false;
		if(read64le(&nds_arm9_timer,is) != 1) return false;
		if(read64le(&nds_arm7_timer,is) != 1) return false;
		if(!dispcnt.load(is)) return false;
		if(!divider.load(is)) return false;
		if(!sqrtunit.load(is)) return false;
		if(!gxfifo.load(is)) return false;
		if(version >= 1) if(!wifi.load(is)) return false;
#define LOAD(I,X,Y) if(!I##_##X##_##Y .load(is)) return false;
		LOAD(timer,0,0); LOAD(timer,0,1); LOAD(timer,0,2); LOAD(timer,0,3); 
		LOAD(timer,1,0); LOAD(timer,1,1); LOAD(timer,1,2); LOAD(timer,1,3); 
		LOAD(dma,0,0); LOAD(dma,0,1); LOAD(dma,0,2); LOAD(dma,0,3); 
		LOAD(dma,1,0); LOAD(dma,1,1); LOAD(dma,1,2); LOAD(dma,1,3); 
#undef LOAD

		return true;
	}

} sequencer;

void NDS_RescheduleEvents()
{
	sequencer.eventsDirty = true;
	NDS_Reschedule();
}

void NDS_RescheduleGXFIFO(u32 cost)
{
	if(!sequencer.gxfifo.enabled) {
		MMU.gfx3dCycles = nds_timer;
		sequencer.gxfifo.enabled = true;
	}
	MMU.gfx3dCycles += cost;
	NDS_Reschedule();
}

// RT_GESYNC (relaxed_timing.h): with the geometry engine idle -- no GE event pending, no swap
// waiting for VBlank, no GXFIFO DMA armed -- the entries wait for rtRunGe(), which runs as soon as
// the CPU dispatch or DMA that wrote them ends: at the latest where the event would have run.
void NDS_GXFIFOPushed(u32 cost)
{
	if ((g_rtFlags & RT_GESYNC) && !sequencer.gxfifo.enabled && !isSwapBuffers && !MMU_new.gxfifoDmaMask)
	{
		g_rtGePending = 1;
		return;
	}
	NDS_RescheduleGXFIFO(cost);
}

static __attribute__((noinline)) void rtRunGe()
{
	g_rtGePending = 0;
	gfx3d_execute3D();
}

void NDS_RescheduleTimers()
{
	sequencer.eventsDirty = true;
#define check(X,Y) sequencer.timer_##X##_##Y .schedule();
	check(0,0); check(0,1); check(0,2); check(0,3);
	check(1,0); check(1,1); check(1,2); check(1,3);
#undef check

	NDS_Reschedule();
}

void NDS_RescheduleDMA()
{
	sequencer.eventsDirty = true;
	//TBD
	NDS_Reschedule();

}

static void initSchedule()
{
	sequencer.init();

	//begin at the very end of the last scanline
	//so that at t=0 we can increment to scanline=0
	nds.VCount = 262; 

	sequencer.nds_vblankEnded = false;
}


// 2196372 ~= (ARM7_CLOCK << 16) / 1000000
// This value makes more sense to me, because:
// ARM7_CLOCK   = 33.51 mhz
//				= 33513982 cycles per second
// 				= 33.513982 cycles per microsecond
#ifdef EXPERIMENTAL_WIFI_COMM
const u64 kWifiCycles = 67;//34*2;
#endif
//(this isn't very precise. I don't think it needs to be)

void Sequencer::init()
{
	NDS_RescheduleTimers();
	NDS_RescheduleDMA();

	reschedule = false;
	eventsDirty = true;
	nds_timer = 0;
	nds_arm9_timer = 0;
	nds_arm7_timer = 0;

	dispcnt.enabled = true;
	dispcnt.param = ESI_DISPCNT_HStart;
	dispcnt.timestamp = 0;

	gxfifo.enabled = false;

	dma_0_0.controller = &MMU_new.dma[0][0];
	dma_0_1.controller = &MMU_new.dma[0][1];
	dma_0_2.controller = &MMU_new.dma[0][2];
	dma_0_3.controller = &MMU_new.dma[0][3];
	dma_1_0.controller = &MMU_new.dma[1][0];
	dma_1_1.controller = &MMU_new.dma[1][1];
	dma_1_2.controller = &MMU_new.dma[1][2];
	dma_1_3.controller = &MMU_new.dma[1][3];


	#ifdef EXPERIMENTAL_WIFI_COMM
	wifi.enabled = true;
	wifi.timestamp = kWifiCycles;
	#else
	wifi.enabled = false;
	#endif
}

//this isnt helping much right now. work on it later
//#include "utils/task.h"
//Task taskSubGpu(true);
//void* renderSubScreen(void*)
//{
//	GPU_RenderLine(&SubScreen, nds.VCount, SkipCur2DFrame);
//	return NULL;
//}

static void execHardware_hblank()
{
	//this logic keeps moving around.
	//now, we try and give the game as much time as possible to finish doing its work for the scanline,
	//by drawing scanline N at the end of drawing time (but before subsequent interrupt or hdma-driven events happen)
	//don't try to do this at the end of the scanline, because some games (sonic classics) may use hblank IRQ to set
	//scroll regs for the next scanline
	if(nds.VCount<192)
	{
		//so, we have chosen to do the line drawing at hblank time.
		//this is the traditional time for it in desmume.
		//while it may seem more ruthlessly accurate to do it at hstart,
		//in practice we need to be more forgiving, in case things have overrun the scanline start.
		//this should be safe since games cannot do anything timing dependent until this next
		//scanline begins, anyway (as this scanline was in the middle of drawing)
		//taskSubGpu.execute(renderSubScreen,NULL);
		{
			PZ_SCOPE(PZ_GPU_2D);
			const bool skip2d = frameSkipper.ShouldSkip2D();
			// Stage 0 for DS Engine A. Sampled BEFORE
			// this scanline's Engine-A CPU render (unlike Engine B's, which follows
			// Engine A's line), so the affine reference point it reads at line 0 is
			// still the pre-latch value, exactly like Engine B's hook sees it.
			// Queue item 13j: the hook returns true when this line's CPU pass is DEFERRED
			// (rendered later only if a register/data write barrier, an out-of-scope state or a
			// frame-end GX bail needs it; otherwise the GX result replaces it and the CPU never
			// runs). Every state the pass would have read is protected by a barrier (see
			// gx_ds_engine_impl.inc), so the late render is byte-identical to this one.
			const bool deferA = !skip2d && gxDsEngineAScanline(nds.VCount);
			if (!deferA)
				{ PZ_SUB_SCOPE(PZ_2DA_CPU); GPU_RenderLine(&MainScreen, nds.VCount, skip2d); }
			// Stage 0 for DS Engine B. Sampled
			// here, immediately before this scanline's Engine-B CPU render,
			// so the layout state it records is exactly the state that
			// scanline was drawn with. A skipped 2D frame is deliberately
			// NOT sampled: GPU_RenderLine() doesn't draw it either, and the
			// end-of-frame call below then finds no line-0 snapshot and bails
			// to the (equally skipped) CPU result.
			const bool deferB = !skip2d && gxDsEngineBScanline(nds.VCount);
			if (!deferB)
				{ PZ_SUB_SCOPE(PZ_2DB_CPU); GPU_RenderLine(&SubScreen, nds.VCount, skip2d); }
			// The DS analogue of gbaPpuEndFrame()'s gxGbaRenderFrame() call:
			// Engine B's frame is complete once its last visible scanline has
			// been rendered, and every register/VRAM/OAM write this frame has
			// landed. If it handles the frame it overwrites Engine B's 192
			// scanlines in GPU_screen, superseding what GPU_RenderLine just
			// wrote there; if it bails, that CPU result already stands.
			// Task 13: Engine A first (its own GX sequence + EFB readback under
			// vidmutex, ending with the EFB clear + GxRestorePresentState()), then
			// Engine B's; the two never overlap in the FIFO.
			if (nds.VCount == 191) {
#ifdef GX_FALLBACK_LOG
				bool aOnGx;
				{ PZ_SUB_SCOPE(PZ_2DA_GX); aOnGx = gxDsEngineARenderFrame(); }
				{ PZ_SUB_SCOPE(PZ_2DB_GX); gxDsEngineBRenderFrame(); }
				if (!skip2d) gxFallbackLogFrame(aOnGx);
#else
				{ PZ_SUB_SCOPE(PZ_2DA_GX); gxDsEngineARenderFrame(); }
				{ PZ_SUB_SCOPE(PZ_2DB_GX); gxDsEngineBRenderFrame(); }
#endif
				if (!skip2d) g_gxDsHas = g_gxDsNeed;
#ifdef DSHEAP_STATS
				{ static u32 s_heapFrame; if ((++s_heapFrame % 60) == 0) dsHeapStats("frame"); }
#endif
#ifdef DSLZ_FRAMECRC
				// Test hook (13j): per-frame hash of the finished frame, both screens, with bit 15 (the CPU
				// compositor's "written" flag) masked, for frame-by-frame A/B between builds/paths.
				{
					static u32 s_fcrcFrame;
					u32 h = 2166136261u;
					gxDsPresentResolveAll(); // Task directpresent
					const u16 *px = (const u16 *)GPU_screen;
					for (u32 i = 0; i < sizeof(GPU_screen) / 2; ++i) h = (h ^ (u32)(px[i] & 0x7FFF)) * 16777619u;
					harness_profile_emitf("fcrc %u %08x", (unsigned)s_fcrcFrame++, (unsigned)h);
					// Task 24 hook: hash emulated state (main RAM, LCDC VRAM) to find whether divergence is in
					// emulation or only in rendering.
					u32 hm = 2166136261u, hv = 2166136261u;
					const u32 *pm = (const u32 *)MMU.MAIN_MEM;
					for (u32 i = 0; i < 0x400000 / 4; ++i) hm = (hm ^ pm[i]) * 16777619u;
					gxDsCapResolveAll(kGxDsCapWhyOther);   // task ph-capgpu
					const u32 *pv = (const u32 *)MMU.ARM9_LCD;
					for (u32 i = 0; i < 0xA4000 / 4; ++i) hv = (hv ^ pv[i]) * 16777619u;
					harness_profile_emitf("fmem %u %08x %08x", (unsigned)(s_fcrcFrame - 1), (unsigned)hm, (unsigned)hv);
					// Task gx-frozen hook: the 3D raster output and its render counter, to tell a stale GX 3D bake
					// from a raster that really stopped.
					{ u32 h3 = 2166136261u; const u32 *p3 = (const u32 *)gfx3d_convertedScreen;
					  for (u32 i = 0; i < 256*192; ++i) h3 = (h3 ^ p3[i]) * 16777619u;
					  harness_profile_emitf("f3d %u seq=%u %08x", (unsigned)(s_fcrcFrame - 1), (unsigned)g_gfx3dRenderSeq, (unsigned)h3); }
				}
#endif
			}
		}
		//taskSubGpu.finish();

		//trigger hblank dmas
		//but notice, we do that just after we finished drawing the line
		//(values copied by this hdma should not be used until the next scanline)
		triggerDma(EDMAMode_HBlank);
	}

	if(nds.VCount==262)
	{
		//we need to trigger one last hblank dma since 
		//a. we're sort of lagged behind by one scanline
		//b. i think that 193 hblanks actually fire (one for the hblank in scanline 262)
		//this is demonstrated by NSMB splot-parallaxing clouds
		//for some reason the game will setup two hdma scroll register buffers
		//to be run consecutively, and unless we do this, the second buffer will be offset by one scanline
		//causing a glitch in the 0th scanline
		//triggerDma(EDMAMode_HBlank);

		//BUT! this was removed in order to make glitches in megaman zero collection (mmz 4 1st level) work.
		//and, it seems that it is no longer necessary in nsmb. perhaps something else fixed it
	}


	//turn on hblank status bit
	T1WriteWord(MMU.ARM9_REG, 4, T1ReadWord(MMU.ARM9_REG, 4) | 2);
	T1WriteWord(MMU.ARM7_REG, 4, T1ReadWord(MMU.ARM7_REG, 4) | 2);

	//fire hblank interrupts if necessary
	if(T1ReadWord(MMU.ARM9_REG, 4) & 0x10) NDS_makeIrq(ARMCPU_ARM9,IRQ_BIT_LCD_HBLANK);
	if(T1ReadWord(MMU.ARM7_REG, 4) & 0x10) NDS_makeIrq(ARMCPU_ARM7,IRQ_BIT_LCD_HBLANK);

	//emulation housekeeping. for some reason we always do this at hblank,
	//even though it sounds more reasonable to do it at hstart
	{ PZ_SCOPE(PZ_SPU); SPU_Emulate_core(); }
}

static void execHardware_hstart_vblankEnd()
{
	nds.VCount = 0;
	sequencer.nds_vblankEnded = true;
	sequencer.reschedule = true;

	//turn off vblank status bit
	T1WriteWord(MMU.ARM9_REG, 4, T1ReadWord(MMU.ARM9_REG, 4) & 0xFFFE);
	T1WriteWord(MMU.ARM7_REG, 4, T1ReadWord(MMU.ARM7_REG, 4) & 0xFFFE);

	//some emulation housekeeping
	frameSkipper.Advance();
}

static void execHardware_hstart_vblankStart()
{
	//printf("--------VBLANK!!!--------\n");

	//turn on vblank status bit
	T1WriteWord(MMU.ARM9_REG, 4, T1ReadWord(MMU.ARM9_REG, 4) | 1);
	T1WriteWord(MMU.ARM7_REG, 4, T1ReadWord(MMU.ARM7_REG, 4) | 1);

	//fire vblank interrupts if necessary
	if(T1ReadWord(MMU.ARM9_REG, 4) & 0x8) NDS_makeIrq(ARMCPU_ARM9,IRQ_BIT_LCD_VBLANK);
	if(T1ReadWord(MMU.ARM7_REG, 4) & 0x8) NDS_makeIrq(ARMCPU_ARM7,IRQ_BIT_LCD_VBLANK);

	//where an Action Replay runs its codes: the ARM7's vblank interrupt
	if (__builtin_expect(g_cheatsOn, 0)) cheatsRun();

	//some emulation housekeeping
	gfx3d_VBlankSignal(frameSkipper.ShouldSkip3D());

	//trigger vblank dmas
	triggerDma(EDMAMode_VBlank);

	//tracking for arm9 load average
}

static void execHardware_hstart_vcount()
{
	u16 vmatch = T1ReadWord(MMU.ARM9_REG, 4);
	vmatch = ((vmatch>>8)|((vmatch<<1)&(1<<8)));
	if(nds.VCount==vmatch)
	{
		//arm9 vmatch
		T1WriteWord(MMU.ARM9_REG, 4, T1ReadWord(MMU.ARM9_REG, 4) | 4);
		if(T1ReadWord(MMU.ARM9_REG, 4) & 32) {
			NDS_makeIrq(ARMCPU_ARM9,IRQ_BIT_LCD_VMATCH);
		}
	}
	else
		T1WriteWord(MMU.ARM9_REG, 4, T1ReadWord(MMU.ARM9_REG, 4) & 0xFFFB);

	vmatch = T1ReadWord(MMU.ARM7_REG, 4);
	vmatch = ((vmatch>>8)|((vmatch<<1)&(1<<8)));
	if(nds.VCount==vmatch)
	{
		//arm7 vmatch
		T1WriteWord(MMU.ARM7_REG, 4, T1ReadWord(MMU.ARM7_REG, 4) | 4);
		if(T1ReadWord(MMU.ARM7_REG, 4) & 32)
			NDS_makeIrq(ARMCPU_ARM7,IRQ_BIT_LCD_VMATCH);
	}
	else
		T1WriteWord(MMU.ARM7_REG, 4, T1ReadWord(MMU.ARM7_REG, 4) & 0xFFFB);
}

static void execHardware_hstart()
{
	//--DCN: VCount seems to be which line we're on (?)
	// I guess the DS hardware works like this? On a per-line basis?
	nds.VCount++;

	if(nds.VCount==263)
	{
		execHardware_hstart_vblankEnd();
	} else if(nds.VCount==192)
	{
		execHardware_hstart_vblankStart();
	}

	//write the new vcount
	T1WriteWord(MMU.ARM9_REG, 6, nds.VCount);
	T1WriteWord(MMU.ARM9_REG, 0x1006, nds.VCount);
	T1WriteWord(MMU.ARM7_REG, 6, nds.VCount);
	T1WriteWord(MMU.ARM7_REG, 0x1006, nds.VCount);

	//turn off hblank status bit
	T1WriteWord(MMU.ARM9_REG, 4, T1ReadWord(MMU.ARM9_REG, 4) & 0xFFFD);
	T1WriteWord(MMU.ARM7_REG, 4, T1ReadWord(MMU.ARM7_REG, 4) & 0xFFFD);

	//handle vcount status
	execHardware_hstart_vcount();

	//trigger hstart dmas
	triggerDma(EDMAMode_HStart);

	if(nds.VCount<192)
	{
		//this is hacky.
		//there is a corresponding hack in doDMA.
		//it should be driven by a fifo (and generate just in time as the scanline is displayed)
		//but that isnt even possible until we have some sort of sub-scanline timing.
		//it may not be necessary.
		triggerDma(EDMAMode_MemDisplay);
	}

	//end of 3d vblank
	if(nds.VCount==214)
	{
		gfx3d_VBlankEndSignal(frameSkipper.ShouldSkip3D());
	}
}

void NDS_Reschedule()
{
	IF_DEVELOPER(if(!sequencer.reschedule) DEBUG_statistics.sequencerExecutionCounters[0]++;);
	sequencer.reschedule = true;
}

// The JIT's in-block interpreter fallback (jit_exec.cpp jitInterpFallback())
// runs single interpreter handlers from inside a compiled chain and needs to
// know whether one of them just asked armInnerLoop to stop and reschedule.
bool NDS_ReschedulePending()
{
	return sequencer.reschedule;
}

bool* NDS_RescheduleFlagPtr()
{
	return &sequencer.reschedule;
}

FORCEINLINE u32 _fast_min32(u32 a, u32 b, u32 c, u32 d)
{
	return ((( ((s32)(a-b)) >> (32-1)) & (c^d)) ^ d);
}

FORCEINLINE u64 _fast_min(u64 a, u64 b)
{
	//you might find that this is faster on a 64bit system; someone should try it
	//http://aggregate.org/MAGIC/#Integer%20Selection
	//u64 ret = (((((s64)(a-b)) >> (64-1)) & (a^b)) ^ b);
	//assert(ret==min(a,b));
	//return ret;	
	
	//but this ends up being the fastest on 32bits
	return a<b?a:b;

	//just for the record, I tried to do the 64bit math on a 32bit proc
	//using sse2 and it was really slow
	//__m128i __a; __a.m128i_u64[0] = a;
	//__m128i __b; __b.m128i_u64[0] = b;
	//__m128i xorval = _mm_xor_si128(__a,__b);
	//__m128i temp = _mm_sub_epi64(__a,__b);
	//temp.m128i_i64[0] >>= 63; //no 64bit shra in sse2, what a disappointment
	//temp = _mm_and_si128(temp,xorval);
	//temp = _mm_xor_si128(temp,__b);
	//return temp.m128i_u64[0];
}



u64 Sequencer::findNext()
{
	//this one is always enabled so dont bother to check it
	u64 next = dispcnt.next();
	if(gxfifo.enabled) next = _fast_min(next,gxfifo.next());

	if(eventsDirty) { eventsDirty = false; othersNext = scanOthers(); }
#ifdef DIIS_SCHED_VERIFY   // check build: the cached value is what a full scan gives
	else if(othersNext != scanOthers()) { static u32 n; if(++n <= 20) harness_profile_emitf("schedverify STALE %u", (unsigned)n); }
#endif
	return _fast_min(next,othersNext);
}

u64 Sequencer::scanOthers()
{
	u64 n = kNever;
	if(divider.isEnabled()) n = _fast_min(n,divider.next());
	if(sqrtunit.isEnabled()) n = _fast_min(n,sqrtunit.next());

#ifdef EXPERIMENTAL_WIFI_COMM
	n = _fast_min(n,wifi.next());
#endif

#define test(X,Y) if(dma_##X##_##Y .isEnabled()) n = _fast_min(n,dma_##X##_##Y .next());
	test(0,0); test(0,1); test(0,2); test(0,3);
	test(1,0); test(1,1); test(1,2); test(1,3);
#undef test
#define test(X,Y) if(timer_##X##_##Y .enabled) n = _fast_min(n,timer_##X##_##Y .next());
	test(0,0); test(0,1); test(0,2); test(0,3);
	test(1,0); test(1,1); test(1,2); test(1,3);
#undef test

	return n;
}

void Sequencer::execHardware()
{
	if(dispcnt.isTriggered())
	{
		RTD(rtdEvent(RTD_EV_DISPCNT, dispcnt.timestamp);)

		IF_DEVELOPER(DEBUG_statistics.sequencerExecutionCounters[1]++);

		switch(dispcnt.param)
		{
		case ESI_DISPCNT_HStart:
			execHardware_hstart();
			dispcnt.timestamp += 3168;
			dispcnt.param = ESI_DISPCNT_HBlank;
			break;
		case ESI_DISPCNT_HBlank:
			execHardware_hblank();
			dispcnt.timestamp += 1092;
			dispcnt.param = ESI_DISPCNT_HStart;
			break;
		}
	}

	// Nothing but dispcnt and gxfifo can be due, and nothing has changed since findNext() (see
	// othersNext). A GE run that triggers a DMA sets eventsDirty; it starts in this same pass.
	if(!eventsDirty && nds_timer < othersNext)
	{
		if(gxfifo.isTriggered())
		{
			RTD(rtdEvent(RTD_EV_GXFIFO, gxfifo.next());)
			gxfifo.exec();
			if(eventsDirty) execDmaTimers();
		}
		return;
	}
	eventsDirty = true;   // an item's exec() moves its own (or another item's) event: rescan in findNext()

#ifdef EXPERIMENTAL_WIFI_COMM
	if(wifi.isTriggered())
	{
		WIFI_usTrigger();
		wifi.timestamp += kWifiCycles;
	}
#endif
	
#ifdef DIIS_RTDIAG
	if(divider.isTriggered()) rtdEvent(RTD_EV_DIV, divider.next());
	if(sqrtunit.isTriggered()) rtdEvent(RTD_EV_SQRT, sqrtunit.next());
	if(gxfifo.isTriggered()) rtdEvent(RTD_EV_GXFIFO, gxfifo.next());
#endif
	if(divider.isTriggered()) divider.exec();
	if(sqrtunit.isTriggered()) sqrtunit.exec();
	if(gxfifo.isTriggered()) gxfifo.exec();
	execDmaTimers();
}

void Sequencer::execDmaTimers()
{
#define test(X,Y) if(dma_##X##_##Y .isTriggered()) { RTD(rtdEvent(RTD_EV_DMA0+X*4+Y, dma_##X##_##Y .next());) dma_##X##_##Y .exec(); }
	test(0,0); test(0,1); test(0,2); test(0,3);
	test(1,0); test(1,1); test(1,2); test(1,3);
#undef test
#define test(X,Y) if(timer_##X##_##Y .enabled) if(timer_##X##_##Y .isTriggered()) { RTD(rtdEvent(RTD_EV_TIMER0+X*4+Y, timer_##X##_##Y .next());) timer_##X##_##Y .exec(); }
	test(0,0); test(0,1); test(0,2); test(0,3);
	test(1,0); test(1,1); test(1,2); test(1,3);
#undef test
}

void execHardware_interrupts();

static void saveUserInput(EMUFILE* os);
static bool loadUserInput(EMUFILE* is, int version);

void nds_savestate(EMUFILE* os)
{
	//version
	write32le(3,os);

	sequencer.save(os);

	saveUserInput(os);

	write32le(LidClosed,os);
	write8le(countLid,os);
}

bool nds_loadstate(EMUFILE* is, int size)
{
	// this isn't part of the savestate loading logic, but
	// don't skip the next frame after loading a savestate
	frameSkipper.OmitSkip(true, true);

	//read version
	u32 version;
	if(read32le(&version,is) != 1) return false;

	if(version > 3) return false;

	bool temp = true;
	temp &= sequencer.load(is, version);
	if(version <= 1 || !temp) return temp;
	temp &= loadUserInput(is, version);

	if(version < 3) return temp;

	read32le(&LidClosed,is);
	read8le(&countLid,is);

	return temp;
}

FORCEINLINE void arm9log()
{
#ifdef LOG_ARM9
	if(dolog)
	{
#ifdef DIIS_JIT
		jitSyncPipeline(JIT_ARM9);   // cpu.instruction is fetched lazily after a JIT run
#endif
		char dasmbuf[4096];
		if(NDS_ARM9.CPSR.bits.T)
			des_thumb_instructions_set[((NDS_ARM9.instruction)>>6)&1023](NDS_ARM9.instruct_adr, NDS_ARM9.instruction, dasmbuf);
		else
			des_arm_instructions_set[INDEX(NDS_ARM9.instruction)](NDS_ARM9.instruct_adr, NDS_ARM9.instruction, dasmbuf);

		printf("%05d:%03d %12lld 9:%08X %08X %-30s R00:%08X R01:%08X R02:%08X R03:%08X R04:%08X R05:%08X R06:%08X R07:%08X R08:%08X R09:%08X R10:%08X R11:%08X R12:%08X R13:%08X R14:%08X R15:%08X\n",
			currFrameCounter, nds.VCount, nds_timer, 
			NDS_ARM9.instruct_adr,NDS_ARM9.instruction, dasmbuf, 
			NDS_ARM9.R[0],  NDS_ARM9.R[1],  NDS_ARM9.R[2],  NDS_ARM9.R[3],  NDS_ARM9.R[4],  NDS_ARM9.R[5],  NDS_ARM9.R[6],  NDS_ARM9.R[7], 
			NDS_ARM9.R[8],  NDS_ARM9.R[9],  NDS_ARM9.R[10],  NDS_ARM9.R[11],  NDS_ARM9.R[12],  NDS_ARM9.R[13],  NDS_ARM9.R[14],  NDS_ARM9.R[15]);  
	}
#endif
}

FORCEINLINE void arm7log()
{
#ifdef LOG_ARM7
	if(dolog)
	{
#ifdef DIIS_JIT
		jitSyncPipeline(JIT_ARM7);   // cpu.instruction is fetched lazily after a JIT run
#endif
		char dasmbuf[4096];
		if(NDS_ARM7.CPSR.bits.T)
			des_thumb_instructions_set[((NDS_ARM7.instruction)>>6)&1023](NDS_ARM7.instruct_adr, NDS_ARM7.instruction, dasmbuf);
		else
			des_arm_instructions_set[INDEX(NDS_ARM7.instruction)](NDS_ARM7.instruct_adr, NDS_ARM7.instruction, dasmbuf);
	
		printf("%05d:%03d %12lld 7:%08X %08X %-30s R00:%08X R01:%08X R02:%08X R03:%08X R04:%08X R05:%08X R06:%08X R07:%08X R08:%08X R09:%08X R10:%08X R11:%08X R12:%08X R13:%08X R14:%08X R15:%08X\n",
			currFrameCounter, nds.VCount, nds_timer, 
			NDS_ARM7.instruct_adr,NDS_ARM7.instruction, dasmbuf, 
			NDS_ARM7.R[0],  NDS_ARM7.R[1],  NDS_ARM7.R[2],  NDS_ARM7.R[3],  NDS_ARM7.R[4],  NDS_ARM7.R[5],  NDS_ARM7.R[6],  NDS_ARM7.R[7], 
			NDS_ARM7.R[8],  NDS_ARM7.R[9],  NDS_ARM7.R[10],  NDS_ARM7.R[11],  NDS_ARM7.R[12],  NDS_ARM7.R[13],  NDS_ARM7.R[14],  NDS_ARM7.R[15]);
	}
#endif
}

//these have not been tuned very well yet.
static const int kMaxWork = 4000;
static const int kIrqWait = 4000;


template<bool doarm9, bool doarm7>
static FORCEINLINE s32 minarmtime(s32 arm9, s32 arm7)
{
	if(doarm9)
		if(doarm7)
			return min(arm9,arm7);
		else
			return arm9;
	else
		return arm7;
}

#ifdef DIIS_ARM_TIME_SPLIT
// P5 diagnostic: split armInnerLoop's wall time between the two cores to
// figure out whether an ARM7-JIT-enabled build's boot-window slowdown is
// coming from the ARM7 side at all, or from something else entirely.
// Independent of DIIS_JIT so Interpreter mode / a NOJIT=1 build can be
// compared 1:1.
// gettime() is a cheap timebase read (a couple of mfspr's under libogc), but
// calling it twice per dispatched guest instruction still perturbs the very
// timing being measured -- treat absolute numbers as approximate, the
// arm9/arm7 *ratio* is the useful signal.
u64 g_arm9Ticks = 0, g_arm7Ticks = 0;
u64 g_arm7WaitIRQHits = 0, g_arm7RunHits = 0;
static u32 g_splitCalls = 0;
static void splitMaybeReport()
{
	if ((++g_splitCalls & 0xFFFFF) != 0) return;   // every ~1M dispatch calls
	FILE* f = fopen("sd:/split.log", "a");
	if (f) { fprintf(f, "calls=%u arm9us=%llu arm7us=%llu arm7wait=%llu arm7run=%llu\n", g_splitCalls,
	                 (unsigned long long)ticks_to_microsecs(g_arm9Ticks),
	                 (unsigned long long)ticks_to_microsecs(g_arm7Ticks),
	                 (unsigned long long)g_arm7WaitIRQHits,
	                 (unsigned long long)g_arm7RunHits); fclose(f); }
}

// Trailing-window PC/register recorder: cheap (no I/O) every dispatch, so it
// can run at full speed indefinitely instead of needing a pre-guessed
// run-count window. The instant PC leaves the valid NDS ARM7 address space,
// the whole ring is dumped once, giving full per-instruction visibility
// right up to (and past) the exact moment of divergence with no guessing.
struct Arm7TraceEntry { u64 run; u32 pc; u32 r0,r3,r4,r13,r14,op,cpsr; u8 t; };
#define ARM7_TRACE_RING 8192
static Arm7TraceEntry s_arm7Ring[ARM7_TRACE_RING];
static bool s_arm7Dumped = false;
static bool arm7PcLooksValid(u32 pc)
{
	u32 bank = (pc >> 24) & 0xFF;
	return bank == 0x00 || bank == 0x02 || bank == 0x03;
}
static void arm7TraceRecordAndCheck()
{
	Arm7TraceEntry& e = s_arm7Ring[g_arm7RunHits % ARM7_TRACE_RING];
	e.run = g_arm7RunHits;
	e.pc  = NDS_ARM7.instruct_adr;
	e.t   = (u8)NDS_ARM7.CPSR.bits.T;
	e.r0  = NDS_ARM7.R[0];
	e.r3  = NDS_ARM7.R[3];
	e.r4  = NDS_ARM7.R[4];
	e.r13 = NDS_ARM7.R[13];
	e.r14 = NDS_ARM7.R[14];
#ifdef DIIS_JIT
	jitSyncPipeline(JIT_ARM7);   // cpu.instruction is fetched lazily after a JIT run
#endif
	e.op  = NDS_ARM7.instruction;
	e.cpsr = NDS_ARM7.CPSR.val;
	if (s_arm7Dumped || arm7PcLooksValid(e.pc)) return;
	s_arm7Dumped = true;
	FILE* f = fopen("sd:/split.log", "a");
	if (!f) return;
	fprintf(f, "=== ARM7 PC WENT INVALID at run=%llu pc=%08x -- dumping trailing %d-entry ring ===\n",
	        (unsigned long long)e.run, (unsigned)e.pc, ARM7_TRACE_RING);
	u64 oldest = (e.run >= ARM7_TRACE_RING) ? (e.run - ARM7_TRACE_RING + 1) : 0;
	for (u64 r = oldest; r <= e.run; r++) {
		Arm7TraceEntry& s = s_arm7Ring[r % ARM7_TRACE_RING];
		if (s.run != r) continue;   // ring not yet wrapped this far back
		fprintf(f, "run=%llu pc=%08x T=%d CPSR=%08x R0=%08x R3=%08x R4=%08x R13=%08x R14=%08x op=%08x\n",
		        (unsigned long long)s.run, (unsigned)s.pc, (int)s.t, (unsigned)s.cpsr,
		        (unsigned)s.r0, (unsigned)s.r3, (unsigned)s.r4, (unsigned)s.r13, (unsigned)s.r14, (unsigned)s.op);
	}
	fclose(f);
}
#endif

// `jit` (F1 runtime CPU mode, jit.h) is a template parameter rather than a
// runtime test so Interpreter mode compiles to exactly the pre-JIT loop: no
// jitRunArm*() call and no jitSyncPipeline() check per interpreter step, and
// the JIT mode pays no extra per-step mode test either. NDS_exec() picks the
// instantiation once per frame from g_jitOn (see there). Always false in a
// NOJIT=1 build, where the JIT branches below don't exist.
template<bool doarm9, bool doarm7, bool jit>
static /*donotinline*/ std::pair<s32,s32> armInnerLoop(
	const u64 nds_timer_base, const s32 s32next, s32 arm9, s32 arm7)
{
	s32 timer = minarmtime<doarm9,doarm7>(arm9,arm7);
	while(timer < s32next && !sequencer.reschedule)
	{
		if(doarm9 && (!doarm7 || arm9 <= timer))
		{
			if(!NDS_ARM9.waitIRQ)
			{
				arm9log();
#ifdef DIIS_ARM_TIME_SPLIT
				u64 _t0 = gettime();
#endif
#ifdef DIIS_JIT
				if (jit)
				{
					// Budget = ARM9 cycles until the next scheduled hardware event;
					// the dispatch caps it (JIT_ARM9_QUOTA_CAP) so the lockstep
					// interleave with ARM7 stays tight. arm9 <= timer < s32next
					// here, so it is always >= 1. jitDispatchArm9() runs a
					// compiled block inline (jit_dispatch.h) and leaves
					// everything else to jitRunArm9().
					// A 0 return hands this instruction to the interpreter, which
					// needs the opcode fetch the JIT defers (jitSyncPipeline(),
					// jit.h -- a no-op load+branch unless a JIT run came last).
					u32 jit9Cycles = jitDispatchArm9(s32next - arm9);
					RTD(if (jit9Cycles) rtdDispatch9(s32next - arm9, jit9Cycles);)
					if (jit9Cycles) { arm9 += jit9Cycles; }
					else { jitSyncPipeline(JIT_ARM9); PZ_SCOPE(PZ_ARM9_INTERP); arm9 += armcpu_exec<ARMCPU_ARM9>(); }
				}
				else
#endif
				{ PZ_SCOPE(PZ_ARM9_INTERP); arm9 += armcpu_exec<ARMCPU_ARM9>(); }
#ifdef DIIS_ARM_TIME_SPLIT
				g_arm9Ticks += gettime() - _t0;
				splitMaybeReport();
#endif
				if (__builtin_expect(g_rtGePending != 0, 0)) rtRunGe();
				RTD(rtdIrqPoll(nds_timer_base + arm9, nds_timer_base + arm7, false);)
			}
			else
			{
				arm9 = min(s32next, arm9 + kIrqWait);
			}
		}
		if(doarm7 && (!doarm9 || arm7 <= timer))
		{
			if(!NDS_ARM7.waitIRQ)
			{
				arm7log();
#ifdef DIIS_ARM_TIME_SPLIT
				u64 _t0 = gettime();
				g_arm7RunHits++;
				arm7TraceRecordAndCheck();
#endif
#ifdef DIIS_JIT
				if (jit)
				{
					// Same budget in ARM7 cycles: ARM7 time is doubled onto the
					// shared timeline below, so halve the ticks left to s32next
					// (jitQuotaClamp() lifts a 0 from the rounding back to 1).
					u32 jitCycles = jitDispatchArm7((s32next - arm7) >> 1);
					if (jitCycles) { arm7 += jitCycles << 1; }
					else { jitSyncPipeline(JIT_ARM7); PZ_SCOPE(PZ_ARM7_INTERP); arm7 += armcpu_exec<ARMCPU_ARM7>() << 1; }
				}
				else
#endif
				{ PZ_SCOPE(PZ_ARM7_INTERP); arm7 += (armcpu_exec<ARMCPU_ARM7>()<<1); }
#ifdef DIIS_ARM_TIME_SPLIT
				g_arm7Ticks += gettime() - _t0;
				splitMaybeReport();
#endif
				RTD(rtdIrqPoll(nds_timer_base + arm9, nds_timer_base + arm7, false);)
			}
			else
			{
#ifdef DIIS_ARM_TIME_SPLIT
				g_arm7WaitIRQHits++;
#endif
				arm7 = min(s32next, arm7 + kIrqWait);
				if(arm7 == s32next)
				{
					nds_timer = nds_timer_base + minarmtime<doarm9,false>(arm9,arm7);
					return armInnerLoop<doarm9,false,jit>(nds_timer_base, s32next, arm9, arm7);
				}
			}
		}

		timer = minarmtime<doarm9,doarm7>(arm9,arm7);
		nds_timer = nds_timer_base + timer;
	}

	return std::make_pair(arm9, arm7);
}

// roadmap #20 (GBA compat), §4.3 step 1 (peripherals): GBA video timing.
// Real hardware: 4 CPU cycles/dot, 308 dots/scanline (240 HDraw + 68
// HBlank), 228 scanlines/frame (160 visible + 68 VBlank) -- GBATEK. The
// GBA ARM7 core runs at the same clock DS ARM7 does, and armInnerLoop's
// `arm7 += armcpu_exec<ARMCPU_ARM7>() << 1` already doubles ARM7 cycles
// into nds_timer's unit (ARM9-clock ticks) to share a timeline with the
// ARM9 side -- GBA mode has no ARM9, but nds_timer stays the shared clock
// armInnerLoop<false,true> advances against, so the same x2 applies here.
// The HBlank flag, IRQ and DMA come 46 cycles after the last dot (1006 of 1232; GBATEK "LCD I/O Interrupts and Status").
static const s32 GBA_HDRAW_TICKS  = 1006 * 2;
static const s32 GBA_HBLANK_TICKS = (1232 - 1006) * 2;
static const int GBA_LINES_TOTAL  = 228;

// Runs the ARM7 for `ticks` (one HDraw or HBlank), delivering IRQs in between.
//
// armInnerLoop stops as soon as sequencer.reschedule is set (NDS_Reschedule(): a
// mode switch / CPSR write, or a GBA store that makes an IRQ takeable). That is
// the point to deliver a pending IRQ, and the rest of the segment is then run:
// ending the segment there instead both missed IRQs in short IME / IE / CPSR.I
// windows and dropped the segment's remaining cycles on every mode switch. The
// flag is cleared before each call, or a stray request (armcpu_init's own, during
// NDS_Reset) would stop the core for good.
//
// Real ARM-level IRQ dispatch happens only here, between armInnerLoop calls,
// never nested inside one -- see gba_irq.cpp's file comment for why that
// placement is load-bearing, not cosmetic.
//
// s_gbaAhead: ticks the CPU is past the segment's end already: the last block ran over it, or
// DMA held the bus (gbaDmaTakeStall()). They come off this segment.
static s32 s_gbaAhead = 0;
static u64 s_gbaSegEnd;
static u32 s_gbaSegTicks;     // its length

u32 gbaCyclesLeft()
{
	const s64 left = (s64)(s_gbaSegEnd - nds_timer);
	return left > 2 ? (u32)(left + 1) >> 1 : 1;
}

u32 gbaCyclesDone()
{
	s64 left = (s64)(s_gbaSegEnd - nds_timer);
#ifdef DIIS_JIT
	if (gbaJitSite)   // the chain's cycles so far: r3 in the trace's frame, from the start value it had at this nds_timer on
		left -= 2 * (s64)(s32)(*(u32*)(g_jitTraceFrame + 92) - g_jitYieldBias - jitQuotaStart(jitQuotaClamp((s32)(left >> 1), JIT_ARM7_QUOTA_CAP)));   // (a block adds its fetches at its end)
#endif
	return left <= 0 ? s_gbaSegTicks >> 1 : left >= (s64)s_gbaSegTicks ? 0 : (u32)(s_gbaSegTicks - left) >> 1;
}

static void gbaRunSegment(bool jit, s32 ticks)
{
	s_gbaSegTicks = ticks;
	s_gbaSegEnd = nds_timer;   // (skipped: over at once)
	s_gbaAhead += 2 * (s32)gbaDmaTakeStall();
	if (s_gbaAhead >= ticks) { s_gbaAhead -= ticks; return; }
	const u64 base = nds_timer;   // armInnerLoop keeps nds_timer advanced as it runs
	s32 arm7 = (s32)(nds_arm7_timer - nds_timer);
	const s32 target = arm7 + ticks - s_gbaAhead;
	s_gbaSegEnd = base + target;
	do
	{
		if (gbaTiming.flush) gbaTimingFlush();
		if (gbaIrqDispatchIfPending() && gbaTiming.on) arm7 += 2 * 2;   // also what the PPU / timers raised at the end of the last segment
		sequencer.reschedule = false;
		arm7 = (jit ? armInnerLoop<false,true,true>(base, target, 0, arm7)
		            : armInnerLoop<false,true,false>(base, target, 0, arm7)).second;
		nds_arm7_timer = base + arm7;
	} while (arm7 < target);
	s_gbaAhead = arm7 - target;
}

// The GBA machine's state that is in no chunk of its own (saves.cpp).
void gbaTimelineSaveState(EMUFILE* os)
{
	write32le((u32)s_gbaAhead, os);
	write32le(gbaBiosLatch(), os);
	write32le(gbaBiosLatchSp(), os);
	write32le(gbaSioLeft(), os);
	write8le(gbaTiming.pfEnd, os);
}

bool gbaTimelineLoadState(EMUFILE* is, u32 version)
{
	s_gbaAhead = 0;
	gbaIrqInstallTrampoline();    // over the one of an older version that came with the BIOS chunk
	gbaBiosLatchSet(BIOS_LATCH_IRQ_DONE);
	gbaSioLoaded();
	if (MMU.GBA_IWRAM[0x7FFA] == 1) MMU.GBA_IWRAM[0x7FFA] = 0;   // older versions set it at boot; a soft reset would go to EWRAM
	u32 v;
	if (version < 3) return true;
	if (!read32le(&v, is)) return false; s_gbaAhead = (s32)v < 0 || v > 0x100000 ? 0 : (s32)v;
	if (!read32le(&v, is)) return false; gbaBiosLatchSet(v);
	if (version < 4) return true;
	if (!read32le(&v, is)) return false; gbaBiosLatchSp() = v;
	if (!read32le(&v, is)) return false; gbaSioLeft() = v <= 0x1000 ? v : 0;
	return read8le(&gbaTiming.pfEnd, is) != 0;
}

// Runs exactly one GBA video frame's worth of ARM7 execution, rendering
// each visible scanline as its HDraw period ends -- so mid-frame register
// rewrites (raster effects) take effect, matching how the DS side already
// calls GPU_RenderLine() once per scanline rather than once per frame.
// Used instead of the DS for(;;)/sequencer loop below when gameInfo.isGBA.
// Timers now advance alongside the PPU (gbaTimersStep, once per HDraw/
// HBlank segment -- same GBA_HDRAW_TICKS/GBA_HBLANK_TICKS windows, divided
// by 2 to undo the nds_timer ARM9-clock doubling and get real GBA cycles);
// keypad IRQ is checked once per frame against whatever input this frame's
// caller already latched into KEYINPUT before NDS_exec was reached. DMA
// (gbaDmaOnHblank/OnVblank) fires any channel armed for those timings at
// the matching scanline boundary, plus DMA3's Video Capture Special timing
// (also driven from gbaDmaOnHblank, gated on the current VCOUNT) -- see
// gba_dma.h for why that's "all at once", not cycle-accurate. APU (gba_apu.cpp) has no per-scanline hook of
// its own -- it's driven entirely by gbaTimersStep's timer-overflow calls
// (DirectSound FIFO latching); its samples go to spu_out.h's ring.
// `jit` is NDS_exec()'s once-per-frame read of the runtime CPU mode (F1) --
// see armInnerLoop's comment.
static void gbaExecFrame(bool jit)
{
	gbaTimingSelect(!(gxOldDraws() & kGxOldGbaWait));
	gbaPpuBeginFrame();
	gbaKeypadCheckIrq();
	for (int line = 0; line < GBA_LINES_TOTAL; line++)
	{
		gbaRunSegment(jit, GBA_HDRAW_TICKS);

		gbaPpuHDrawEnd(line);
		gbaDmaOnHblank(line); // line == VCOUNT here: HBlank DMA on the visible lines, video capture DMA on 2..161
		gbaTimersStep(GBA_HDRAW_TICKS / 2);
		gbaSioStep(GBA_HDRAW_TICKS / 2);

		gbaRunSegment(jit, GBA_HBLANK_TICKS);

		gbaPpuHBlankEnd(line);
		if (line == GBA_SCREEN_H - 1) gbaDmaOnVblank(); // VBlank starts as line 159's HBlank ends (VCOUNT -> 160)
		gbaTimersStep(GBA_HBLANK_TICKS / 2);
		gbaSioStep(GBA_HBLANK_TICKS / 2);
	}
	gbaPpuEndFrame();

	// Diagnostic for the Minish Cap post-cutscene freeze: this file already documents one exact-match bug shape above
	// (the sequencer.reschedule comment on this function) -- the outer
	// per-line/per-frame loop keeps completing and ticking PROFILE's frame
	// counter forward even when armInnerLoop makes zero real progress each
	// chunk, so "frames are advancing" is not proof the ARM7 core is doing
	// anything. Throttled PC dump to tell stalled-CPU-but-ticking-loop
	// apart from genuine slow progress. Temporary -- remove once root-caused.
	{
		static u32 s_dbgFrame = 0;
		static u32 s_lastPC = 0xFFFFFFFF;
		static u32 s_samePcRun = 0;
		if ((++s_dbgFrame % 30) == 0)
		{
			u32 pc = NDS_ARM7.instruct_adr;
			if (pc == s_lastPC) s_samePcRun++; else s_samePcRun = 0;
			s_lastPC = pc;
			INFO("gbaExecFrame: frame#%u PC=0x%08X CPSR=0x%08X samePcRun=%u\n",
				(unsigned)s_dbgFrame, (unsigned)pc,
				(unsigned)NDS_ARM7.CPSR.val, (unsigned)s_samePcRun);
		}
	}

	// §4.3 step 4 (cartridge save memory): cheap unconditional call --
	// checks a dirty flag before doing any file I/O -- so once per frame
	// is fine; keeps a save on disk current within a frame of the game
	// actually writing it, without flushing mid-write byte-by-byte.
	gbaBackupFlushIfDirty();
}

template<bool FORCE>
void NDS_exec(s32 nb)
{
	LagFrameFlag=1;

	rtApplyPending();   // relaxed timing flags change only here (relaxed_timing.h)
	skip3dApplyPending();   // likewise (skip3d.h)

	pzSet(PZ_OTHER);   // perf_zones: anchor the frame; ARM/GPU hooks nest under this

	// F1 runtime CPU mode (jit.h): the top of NDS_exec() is a frame boundary --
	// neither core is inside a JIT dispatch -- so a mode change requested
	// since the last frame (harness "cpumode", main.cpp) is applied here, and
	// the mode is then read once for the whole frame. It picks which
	// armInnerLoop instantiation runs, so a change can never land mid-frame.
#ifdef DIIS_JIT
	jitApplyPendingMode();
	const bool jit = g_jitOn;
#else
	const bool jit = false;
#endif

	sequencer.nds_vblankEnded = false;

	IF_DEVELOPER(for(int i=0;i<32;i++) DEBUG_statistics.sequencerExecutionCounters[i] = 0);

	if(nds.sleeping)
	{
		if((MMU.reg_IE[1] & MMU.reg_IF[1]) & (1<<22))
		{
			nds.sleeping = FALSE;
		}
	}
	else if (gameInfo.isGBA)
	{
		// §4.3 step 1: GBA has no DMA/timer/interrupt controller here yet,
		// so there's no DS-style hardware-event scheduler to drive -- the
		// scanline boundaries gbaExecFrame() hits are the only timing that
		// exists to schedule around. One call renders exactly one frame,
		// matching sequencer.nds_vblankEnded's role for the DS loop below.
		gbaExecFrame(jit);
	}
	else
	{
		sequencer.eventsDirty = true;   // savestate load / reset since the last frame
		for(;;)
		{
			//--DCN: START
			/* This is where it all seems to start.
			 It then checks: enabled && nds_timer >= timestamp
			 in dispcnt. If the parameter of dispcnt is 
			 ESI_DISPCNT_HStart, it will execute 
			 execHardware_hstart. THIS increments the VCount.
			 The VCount seems to be the particular "line" that
			 we're on. Not 100% sure, but VCount is passed into 
			 GPU_RenderLine for both the top and bottom screens.
			 GPU_RenderLine is only called if VCount is under 192.
			  The line drawing is done "at hblank time on a whim".
			  GPU_RenderLine has a check when "l" (line?) == 0
			  If it does, there is some additional setup.
			  There are some additonal checks to see if the screens
			  are completely white or black. It then set up the 
			  "windows", and finally passes that line into 
			  GPU_RenderLine_layer. 
			   This function sets the "fade in/out colors" for
			   each line by passing the actual colors into some
			   giant lookup tables. (example: setFinalColor3d)
			   It renders each "layer", I believe, in turn 
			   based on priority (of what I'm not sure)
			   But if there is no background, it won't render
			   objects nor 3D. Then it renders the sprites if 
			   sprites are enabled.
			    The functions used for setting the fade in/out
				colors are of course, passed by line for each layer
				Example: setFinalColor3d
				 _master_setFinal3dColor is called and as far as I can
				 tell it only does the first 4 instances, only using 
				 the blend function. Not sure what the "WINDOW" 
				 variable is for. Turn this off and ALL of the 
				 fading (SM64DS has a good example at the start when
				 you hit the "adventure" button) will not exist.

			 //
			 What we could do:
			 - Wait until the end of hblank time to render EVERYTHING
			   in hardware, this makes sure that all the info is "in"
			     - Then draw everything with hardware textures
				 - Combine said textures via multitexturing (4)
				 - Use a light on the two quads (that represent DS
				   screens) to simulate the "brightness" filter.
			 
			*/
			sequencer.execHardware();
			if (__builtin_expect(g_rtGePending != 0, 0)) rtRunGe();   // a DMA block into an idle GE

			//break out once per frame
			if(sequencer.nds_vblankEnded) break;
			//it should be begin to execute execHardware in the next frame,
			//since there won't be anything for it to do (everything should be scheduled in the future)

			// Task pzones: IRQ dispatch, event scheduling, the hstart/hblank glue and armInnerLoop()'s
			// own interleave (the cores / GPU / SPU re-zone themselves). A plain pzSet, not a scope:
			// no extra switch per event.
			pzSet(PZ_SCHED);
			RTD(rtdIrqPoll(nds_timer, nds_timer, true);)
			execHardware_interrupts();

			//find next work unit:
			u64 next = sequencer.findNext();
			next = min(next,nds_timer+kMaxWork); //let's set an upper limit for now

			//printf("%d\n",(next-nds_timer));

			sequencer.reschedule = false;

			//cast these down to 32bits so that things run faster on 32bit procs
			u64 nds_timer_base = nds_timer;
			s32 arm9 = (s32)(nds_arm9_timer-nds_timer);
			s32 arm7 = (s32)(nds_arm7_timer-nds_timer);
			s32 s32next = (s32)(next-nds_timer);

			// roadmap #20 (GBA compat), §12.3 step 2: gameInfo.isGBA picks the
			// ARM9-off instantiation of the same template armInnerLoop<doarm9,false>
			// already uses at its mid-loop ARM7-IRQ-wait fallback above -- when
			// doarm9=false, the whole ARM9/jitRunArm9()/armcpu_exec<ARMCPU_ARM9>
			// branch is eliminated at compile time, not merely skipped at runtime.
			// gameInfo.isGBA is false on every real ROM load today (nothing sets
			// it yet -- see NDS_DebugForceGBAMode), so this is the same call as
			// before unless that debug hook is used.
			// F1: `jit` then picks the JIT or pure-interpreter instantiation
			// (see armInnerLoop's comment) -- one well-predicted branch per
			// scheduler event instead of a jitRunArm*() call per instruction.
			std::pair<s32,s32> arm9arm7 = gameInfo.isGBA
				? (jit ? armInnerLoop<false,true,true>(nds_timer_base,s32next,arm9,arm7)
				       : armInnerLoop<false,true,false>(nds_timer_base,s32next,arm9,arm7))
				: (jit ? armInnerLoop<true,true,true>(nds_timer_base,s32next,arm9,arm7)
				       : armInnerLoop<true,true,false>(nds_timer_base,s32next,arm9,arm7));

			arm9 = arm9arm7.first;
			arm7 = arm9arm7.second;
			nds_arm7_timer = nds_timer_base+arm7;
			nds_arm9_timer = nds_timer_base+arm9;
			RTD(rtdLoop(sequencer.reschedule);)

#ifndef NDEBUG
			//what we find here is dependent on the timing constants above
			//if(nds_timer>next && (nds_timer-next)>22)
			//	printf("curious. please report: over by %d\n",(int)(nds_timer-next));
#endif

			//if we were waiting for an irq, don't wait too long:
			//let's re-analyze it after this hardware event (this rolls back a big burst of irq waiting which may have been interrupted by a resynch)
			if(NDS_ARM9.waitIRQ) nds_arm9_timer = nds_timer;
			if(NDS_ARM7.waitIRQ) nds_arm7_timer = nds_timer;
		}
	}

	//DEBUG_statistics.printSequencerExecutionCounters();
	RTD(rtdFrame();)

	pzSet(PZ_OTHER);   // Task pzones: the frame-end housekeeping below is 'other' again

	//end of frame emulation housekeeping
	if(LagFrameFlag)
	{
		lagframecounter++;
		TotalLagFrames++;
	}
	else 
	{
		lastLag = lagframecounter;
		lagframecounter = 0;
	}
}

void execHardware_interrupts()
{
	if((MMU.reg_IF[0]&MMU.reg_IE[0]) && (MMU.reg_IME[0]))
	{
		if ( armcpu_irqException(&NDS_ARM9))
		{
			RTD(rtdTaken(0);)
			//printf("ARM9 interrupt! flags: %08X ; mask: %08X ; result: %08X\n",MMU.reg_IF[0],MMU.reg_IE[0],MMU.reg_IF[0]&MMU.reg_IE[0]);
			//nds.ARM9Cycle = nds.cycles;
		}
	}

	if((MMU.reg_IF[1]&MMU.reg_IE[1]) && (MMU.reg_IME[1]))
	{
		if ( armcpu_irqException(&NDS_ARM7))
		{
			RTD(rtdTaken(1);)
			//nds.ARM7Cycle = nds.cycles;
		}
	}
}

static void resetUserInput();

void NDS_Reset()
{
	u32 src = 0;
	u32 dst = 0;
	FILE* inf = NULL;
	NDS_header * header = NDS_getROMHeader();
	bool fw_success = false;

	DEBUG_reset();

	// a reset / savestate load (which calls this) rewrites VRAM,
	// palette and OAM without going through the MMU write funnel, so every dirty-gated
	// Engine B cache is stale by construction.
	gxDsInvalidateAll();

	if (!header) return ;

	g_rtGePending = 0;
	nds.sleeping = FALSE;
	nds.cardEjected = FALSE;
	nds.freezeBus = FALSE;
	nds.power1.lcd = nds.power1.gpuMain = nds.power1.gfx3d_render = nds.power1.gfx3d_geometry = nds.power1.gpuSub = nds.power1.dispswap = 1;
	nds.power2.speakers = 1;
	nds.power2.wifi = 0;

	nds_timer = 0;
	nds_arm9_timer = 0;
	nds_arm7_timer = 0;
	lagframecounter = 0;
	LagFrameFlag = 0;
	lastLag = 0;
	TotalLagFrames = 0;

	//spu must reset early on, since it will crash due to keeping a pointer into MMU memory for the sample pointers. yuck!
	SPU_Reset();

	MMU_Reset();

	//ARM7 BIOS IRQ HANDLER
	if(CommonSettings.UseExtBIOS == true)
		inf = fopen(CommonSettings.ARM7BIOS,"rb");
	else
		inf = NULL;

	if(inf) 
	{
		fread(MMU.ARM7_BIOS,1,16384,inf);
		fclose(inf);

		if(CommonSettings.SWIFromBIOS == true) NDS_ARM7.swi_tab = 0;
		else NDS_ARM7.swi_tab = ARM7_swi_tab;

		// roadmap #20 (GBA compat): 0x00002F08 is a DS-BIOS-specific patch
		// offset; under 0x4000 it would otherwise land in GBA_BIOS via the
		// isGBA-guarded dispatcher, which isn't what this patch means.
		if (CommonSettings.PatchSWI3 && !gameInfo.isGBA)
			_MMU_write16<ARMCPU_ARM7>(0x00002F08, 0x4770);

		INFO("ARM7 BIOS is loaded.\n");
	} 
	else 
	{
		NDS_ARM7.swi_tab = ARM7_swi_tab;

		for (int t = 0; t < 16384; t++)
			MMU.ARM7_BIOS[t] = 0xFF;

		T1WriteLong(MMU.ARM7_BIOS,0x00, 0xE25EF002);
		T1WriteLong(MMU.ARM7_BIOS,0x04, 0xEAFFFFFE);
		T1WriteLong(MMU.ARM7_BIOS,0x18, 0xEA000000);
		T1WriteLong(MMU.ARM7_BIOS,0x20, 0xE92D500F);
		T1WriteLong(MMU.ARM7_BIOS,0x24, 0xE3A00301);
		T1WriteLong(MMU.ARM7_BIOS,0x28, 0xE28FE000);
		T1WriteLong(MMU.ARM7_BIOS,0x2C, 0xE510F004);
		T1WriteLong(MMU.ARM7_BIOS,0x30, 0xE8BD500F);
		T1WriteLong(MMU.ARM7_BIOS,0x34, 0xE25EF004);
	}

	// roadmap #20 (GBA compat), §12.3 step 6: real GBA BIOS SWI table
	// (bios_gba.cpp/ARM7GBA_swi_tab), superseding step 5.5's `swi_tab =
	// NULL` safety-net trap now that there's real behaviour to dispatch
	// to. Force it back over whatever the DS logic above just decided --
	// definitely not DS's own ARM7_swi_tab, whose handlers assume DS
	// register/memory conventions and would be actively dangerous run
	// against GBA state.
	if (gameInfo.isGBA)
		NDS_ARM7.swi_tab = ARM7GBA_swi_tab;

	//ARM9 BIOS IRQ HANDLER
	if(CommonSettings.UseExtBIOS == true)
		inf = fopen(CommonSettings.ARM9BIOS,"rb");
	else
		inf = NULL;

	if(inf) 
	{
		fread(MMU.ARM9_BIOS,1,4096,inf);
		fclose(inf);

		if(CommonSettings.SWIFromBIOS == true) NDS_ARM9.swi_tab = 0;
		else NDS_ARM9.swi_tab = ARM9_swi_tab;

		if (CommonSettings.PatchSWI3)
			_MMU_write16<ARMCPU_ARM9>(0xFFFF07CC, 0x4770);

		INFO("ARM9 BIOS is loaded.\n");
	} 
	else 
	{
		NDS_ARM9.swi_tab = ARM9_swi_tab;

		for (int t = 0; t < 4096; t++)
			MMU.ARM9_BIOS[t] = 0xFF;

		_MMU_write32<ARMCPU_ARM9>(0xFFFF0018, 0xEA000095);

		for (int t = 0; t < 156; t++)		// load logo
			MMU.ARM9_BIOS[t + 0x20] = logo_data[t];

		_MMU_write32<ARMCPU_ARM9>(0xFFFF0274, 0xE92D500F);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF0278, 0xEE190F11);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF027C, 0xE1A00620);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF0280, 0xE1A00600);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF0284, 0xE2800C40);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF0288, 0xE28FE000);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF028C, 0xE510F004);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF0290, 0xE8BD500F);
		_MMU_write32<ARMCPU_ARM9>(0xFFFF0294, 0xE25EF004);
	}

	delete firmware;
	
	firmware = new CFIRMWARE();
	fw_success = firmware->load();

	// roadmap #20 (GBA compat), §12.3 step 6: none of DS's firmware-vs-direct
	// boot branching below applies to a GBA cart -- there's no DS firmware
	// equivalent, and even the "direct" branch's ARM7 setup is driven by
	// NDS_header fields (header->ARM7src/cpy/exe) that don't exist on a GBA
	// header, read here from whatever our GBA loader happened to leave in
	// MMU.CART_ROM at those byte offsets. Worse than just wrong values: the
	// "direct" branch's copy loop actually *writes* through
	// _MMU_write32<ARMCPU_ARM7>(dst, ...) at a bogus dst -- since that
	// routes through the isGBA-guarded dispatcher like every other ARM7
	// write, it would really land in GBA_EWRAM/GBA_IWRAM and corrupt real
	// GBA state before the game even starts. So GBA mode gets its own
	// self-contained branch instead of threading more isGBA checks through
	// the existing one: direct-boot straight into the cartridge with no
	// BIOS execution at all (this codebase's declared strategy
	// is function-level HLE for SWI,
	// not executing any code at the BIOS address, so there is nothing to
	// "boot from" at 0x00000000 the way DS boots from its own BIOS/
	// firmware). armcpu_init() already sets CPSR = SYS (0x1F: System mode,
	// ARM state, IRQ/FIQ enabled, flags clear) for a fresh armcpu_t, which
	// happens to already match the well-documented post-BIOS handoff CPSR
	// (GBATEK "BIOS RAM Usage") -- no extra CPSR write needed here.
	if (gameInfo.isGBA)
	{
		armcpu_init(&NDS_ARM7, 0x08000000);
	}
	else if ((CommonSettings.UseExtBIOS == true) && (CommonSettings.BootFromFirmware == true) && (fw_success == TRUE))
	{
		// Copy secure area to memory if needed
		if ((header->ARM9src >= 0x4000) && (header->ARM9src < 0x8000))
		{
			src = header->ARM9src;
			dst = header->ARM9cpy;

			u32 size = (0x8000 - src) >> 2;
			//INFO("Copy secure area from 0x%08X to 0x%08X (size %i/0x%08X)\n", src, dst, size, size);
			for (u32 i = 0; i < size; i++)
			{
// 				_MMU_write32<ARMCPU_ARM9>(dst, T1ReadLong(MMU.CART_ROM, src));
				_MMU_write32<ARMCPU_ARM9>(dst, T1ReadLong(MMU_CART_ROM(src),0));
				src += 4; dst += 4;
			}
		}

		if (firmware->patched)
		{
			armcpu_init(&NDS_ARM7, 0x00000008);
			armcpu_init(&NDS_ARM9, 0xFFFF0008);
		}
		else
		{
			//INFO("Booting at ARM9: 0x%08X, ARM7: 0x%08X\n", firmware->ARM9bootAddr, firmware->ARM7bootAddr);
			// need for firmware
			//armcpu_init(&NDS_ARM7, 0x00000008);
			//armcpu_init(&NDS_ARM9, 0xFFFF0008);
			armcpu_init(&NDS_ARM7, firmware->ARM7bootAddr);
			armcpu_init(&NDS_ARM9, firmware->ARM9bootAddr);
		}

			_MMU_write08<ARMCPU_ARM9>(0x04000300, 0);
			_MMU_write08<ARMCPU_ARM7>(0x04000300, 0);
	}
	else
	{
		src = header->ARM9src;
		dst = header->ARM9cpy;

		for(u32 i = 0; i < (header->ARM9binSize>>2); ++i)
		{
// 				_MMU_write32<ARMCPU_ARM9>(dst, T1ReadLong(MMU.CART_ROM, src));
			_MMU_write32<ARMCPU_ARM9>(dst, T1ReadLong(MMU_CART_ROM(src),0));
			dst += 4;
			src += 4;
		}

		src = header->ARM7src;
		dst = header->ARM7cpy;

		for(u32 i = 0; i < (header->ARM7binSize>>2); ++i)
		{
// 			_MMU_write32<ARMCPU_ARM7>(dst, T1ReadLong(MMU.CART_ROM, src));
			_MMU_write32<ARMCPU_ARM7>(dst, T1ReadLong(MMU_CART_ROM(src),0));
			dst += 4;
			src += 4;
		}

		armcpu_init(&NDS_ARM7, header->ARM7exe);
		armcpu_init(&NDS_ARM9, header->ARM9exe);

		_MMU_write08<ARMCPU_ARM9>(REG_POSTFLG, 1);
		_MMU_write08<ARMCPU_ARM7>(REG_POSTFLG, 1);
	}

	//bitbox 4k demo is so stripped down it relies on default stack values
	//otherwise the arm7 will crash before making a sound
	//(these according to gbatek softreset bios docs)
	// roadmap #20 (GBA compat), §12.3 step 6: GBA's own post-BIOS-handoff
	// stack pointers (GBATEK "BIOS RAM Usage") -- DS's WRAM-region values
	// below are meaningless (and, per the isGBA-guarded dispatcher, would
	// actually alias into GBA_IWRAM) for a GBA cart.
	if (gameInfo.isGBA)
	{
		NDS_ARM7.R13_svc = 0x03007FE0;
		NDS_ARM7.R13_irq = 0x03007FA0;
		NDS_ARM7.R13_usr = 0x03007F00;

		gbaPpuReset();
		gbaTimersReset();
		gbaKeypadReset();
		gbaDmaReset();
		gbaApuReset();
		gbaBackupReset();
		gbaGpioReset();
		gbaIoReset();
		gbaIrqInstallTrampoline();
		s_gbaAhead = 0;
	}
	else
	{
		NDS_ARM7.R13_svc = 0x0380FFDC;
		NDS_ARM7.R13_irq = 0x0380FFB0;
		NDS_ARM7.R13_usr = 0x0380FF00;
	}
	NDS_ARM7.R[13] = NDS_ARM7.R13_usr;
	//and let's set these for the arm9 while we're at it, though we have no proof
	// roadmap #20 (GBA compat): skip in isGBA mode -- see NDS_DebugForceGBAMode.
	if (!gameInfo.isGBA)
	{
		NDS_ARM9.R13_svc = 0x00803FC0;
		NDS_ARM9.R13_irq = 0x00803FA0;
		NDS_ARM9.R13_usr = 0x00803EC0;
		NDS_ARM9.R[13] = NDS_ARM9.R13_usr;
	}
	//n.b.: im not sure about all these, I dont know enough about arm9 svc/irq/etc modes
	//and how theyre named in desmume to match them up correctly. i just guessed.

	nds.wifiCycle = 0;
	memset(nds.timerCycle, 0, sizeof(u64) * 2 * 4);
	nds.old = 0;
	nds.touchX = nds.touchY = 0;
	nds.isTouch = 0;
	SetupMMU();

	_MMU_write16<ARMCPU_ARM9>(REG_KEYINPUT, 0x3FF);
	_MMU_write16<ARMCPU_ARM7>(REG_KEYINPUT, 0x3FF);
	_MMU_write08<ARMCPU_ARM7>(REG_EXTKEYIN, 0x43);

	LidClosed = FALSE;
	countLid = 0;

	resetUserInput();

	//Setup a copy of the firmware user settings in memory.
	//(this is what the DS firmware would do).
	{
		u8 temp_buffer[NDS_FW_USER_SETTINGS_MEM_BYTE_COUNT];
		int fw_index;

		if ( copy_firmware_user_data( temp_buffer, MMU.fw.data)) {
			for ( fw_index = 0; fw_index < NDS_FW_USER_SETTINGS_MEM_BYTE_COUNT; fw_index++)
				_MMU_write08<ARMCPU_ARM9>(0x027FFC80 + fw_index, temp_buffer[fw_index]);
		}
	}

	// Copy the whole header to Main RAM 0x27FFE00 on startup.
	//  Reference: http://nocash.emubase.de/gbatek.htm#dscartridgeheader
	//zero 27-jun-09 : why did this copy 0x90 more? gbatek says its not stored in ram.
	//for (i = 0; i < ((0x170+0x90)/4); i++) {
	for (int i = 0; i < ((0x170)/4); i++)
		_MMU_write32<ARMCPU_ARM9>(0x027FFE00+i*4, LE_TO_LOCAL_32(((u32*)MMU.CART_ROM)[i]));

	// Write the header checksum to memory (the firmware needs it to see the cart)
	_MMU_write16<ARMCPU_ARM9>(0x027FF808, T1ReadWord(MMU.CART_ROM, 0x15E));

	//--------------------------------
	//setup the homebrew argv
	//this is useful for nitrofs apps which are emulating themselves via cflash
	//struct __argv {
	//	int argvMagic;		//!< argv magic number, set to 0x5f617267 ('_arg') if valid 
	//	char *commandLine;	//!< base address of command line, set of null terminated strings
	//	int length;			//!< total length of command line
	//	int argc;			//!< internal use, number of arguments
	//	char **argv;		//!< internal use, argv pointer
	//};
	std::string rompath = "fat:/" + path.RomName;
	const u32 kCommandline = 0x027E0000;
	//const u32 kCommandline = 0x027FFF84;

	//
	_MMU_write32<ARMCPU_ARM9>(0x02FFFE70, 0x5f617267);
	_MMU_write32<ARMCPU_ARM9>(0x02FFFE74, kCommandline); //(commandline starts here)
	_MMU_write32<ARMCPU_ARM9>(0x02FFFE78, rompath.size()+1);
	//0x027FFF7C (argc)
	//0x027FFF80 (argv)
	for(size_t i=0;i<rompath.size();i++)
		_MMU_write08<ARMCPU_ARM9>(kCommandline+i, rompath[i]);
	_MMU_write08<ARMCPU_ARM9>(kCommandline+rompath.size(), 0);
	//--------------------------------

	if ((firmware->patched) && (CommonSettings.UseExtBIOS == true) && (CommonSettings.BootFromFirmware == true) && (fw_success == TRUE))
	{
		// HACK! for flashme
		_MMU_write32<ARMCPU_ARM9>(0x27FFE24, firmware->ARM9bootAddr);
		_MMU_write32<ARMCPU_ARM7>(0x27FFE34, firmware->ARM7bootAddr);
	}

	// make system think it's booted from card -- EXTREMELY IMPORTANT!!! Thanks to cReDiAr
	_MMU_write08<ARMCPU_ARM9>(0x02FFFC40,0x1);
	_MMU_write08<ARMCPU_ARM7>(0x02FFFC40,0x1);

	// Save touchscreen calibration info in a structure
	// so we can easily access it at any time
	TSCal.adc.x1 = _MMU_read16<ARMCPU_ARM7>(0x027FFC80 + 0x58);
	TSCal.adc.y1 = _MMU_read16<ARMCPU_ARM7>(0x027FFC80 + 0x5A);
	TSCal.scr.x1 = _MMU_read08<ARMCPU_ARM7>(0x027FFC80 + 0x5C);
	TSCal.scr.y1 = _MMU_read08<ARMCPU_ARM7>(0x027FFC80 + 0x5D);
	TSCal.adc.x2 = _MMU_read16<ARMCPU_ARM7>(0x027FFC80 + 0x5E);
	TSCal.adc.y2 = _MMU_read16<ARMCPU_ARM7>(0x027FFC80 + 0x60);
	TSCal.scr.x2 = _MMU_read08<ARMCPU_ARM7>(0x027FFC80 + 0x62);
	TSCal.scr.y2 = _MMU_read08<ARMCPU_ARM7>(0x027FFC80 + 0x63);

	TSCal.adc.width = (TSCal.adc.x2 - TSCal.adc.x1);
	TSCal.adc.height = (TSCal.adc.y2 - TSCal.adc.y1);
	TSCal.scr.width = (TSCal.scr.x2 - TSCal.scr.x1);
	TSCal.scr.height = (TSCal.scr.y2 - TSCal.scr.y1);

	MainScreen.offset = 0;
	SubScreen.offset = 192;

	//_MMU_write32[ARMCPU_ARM9](0x02007FFC, 0xE92D4030);

	delete header;

	Screen_Reset();
	gfx3d_reset();
	gpu3D->NDS_3D_Reset();

	WIFI_Reset();

	memcpy(FW_Mac, (MMU.fw.data + 0x36), 6);

	initSchedule();
}

// roadmap #20 (GBA compat) -- see NDSSystem.h. Sets the flag NDS_Reset()/
// NDS_exec() consult to hold ARM9 out of the boot/execution path entirely.
// NDS_LoadROM sets it per loaded ROM (GBA true, DS false).
void NDS_DebugForceGBAMode(bool enable)
{
	gameInfo.isGBA = enable;
	// roadmap #20 (GBA compat), §12.3 step 4: MMU.isGBA is a synchronized
	// mirror of gameInfo.isGBA -- MMU.h can't see GameInfo (circular
	// include), so its own memory dispatchers consult this instead. See
	// MMU.isGBA's comment in MMU.h. Any future code that sets
	// gameInfo.isGBA from real ROMTYPE_GBA detection must set this too.
	MMU.isGBA = enable;
#ifdef DIIS_JIT
	// roadmap #20 (GBA compat), §12.3 step 5: swap which JitCpuProfile
	// jitRunArm7() sees -- see jitSetArm7GBAMode()'s comment in jit.h. A
	// third mirror of this same flag, for the same "MMU.h/jit_trace.cpp
	// can't see GameInfo" reason as MMU.isGBA above.
	jitSetArm7GBAMode(enable);
#endif
}

static std::string MakeInputDisplayString(u16 pad, const std::string* Buttons, int count) {
    std::string s;
    for (int x = 0; x < count; x++) {
        if (pad & (1 << x))
            s.append(Buttons[x].size(), ' '); 
        else
            s += Buttons[x];
    }
    return s;
}

static std::string MakeInputDisplayString(u16 pad, u16 padExt) {
    const std::string Buttons[] = {"A", "B", "Sl", "St", "R", "L", "U", "D", "Rs", "Ls"};
    const std::string Ext[] = {"X", "Y"};

    std::string s = MakeInputDisplayString(pad, Ext, ARRAY_SIZE(Ext));
    s += MakeInputDisplayString(padExt, Buttons, ARRAY_SIZE(Buttons));

    return s;
}


buttonstruct<bool> Turbo;
buttonstruct<int> TurboTime;
buttonstruct<bool> AutoHold;

void ClearAutoHold(void) {
	
	int i = ARRAY_SIZE(AutoHold.array) - 1;
	do{
		AutoHold.array[i] = false;
		--i;
	}while(i >= 0);
}

//convert a 12.4 screen coordinate to an ADC value.
//the desmume host system will track the screen coordinate, but the hardware should be receiving the raw ADC values.
//so we'll need to use this to simulate the ADC values corresponding to the desired screen coords, based on the current TSC calibrations
INLINE u16 NDS_getADCTouchPosX(u16 scrX)
{
	// this is a little iffy,
	// we're basically adjusting the ADC results to
	// compensate for how they will be interpreted.
	// the actual system doesn't do this transformation.
	int rv = (scrX - TSCal.scr.x1 + 1) * TSCal.adc.width / TSCal.scr.width + TSCal.adc.x1;
	rv = min(0xFFF, max(0, rv));
	return (u16)(rv);
}
INLINE u16 NDS_getADCTouchPosY(u16 scrY)
{
	int rv = ((scrY - TSCal.scr.y1 + 1) * TSCal.adc.height) / TSCal.scr.height + TSCal.adc.y1;
	rv = min(0xFFF, max(0, rv));
	return (u16)(rv);
}

static UserInput rawUserInput = {}; // requested input, generally what the user is physically pressing
static UserInput intermediateUserInput = {}; // intermediate buffer for modifications (seperated from finalUserInput for safety reasons)
static UserInput finalUserInput = {}; // what gets sent to the game and possibly recorded
bool validToProcessInput = false;

const UserInput& NDS_getRawUserInput()
{
	return rawUserInput;
}
UserInput& NDS_getProcessingUserInput()
{
	assert(validToProcessInput);
	return intermediateUserInput;
}
bool NDS_isProcessingUserInput()
{
	return validToProcessInput;
}
const UserInput& NDS_getFinalUserInput()
{
	return finalUserInput;
}


static void saveUserInput(EMUFILE* os, UserInput& input)
{
	os->fwrite((const char*)input.buttons.array, 14);
	writebool(input.touch.isTouch, os);
	write16le(input.touch.touchX, os);
	write16le(input.touch.touchY, os);
	write32le(input.mic.micButtonPressed, os);
}
static bool loadUserInput(EMUFILE* is, UserInput& input, int version)
{
	is->fread((char*)input.buttons.array, 14);
	readbool(&input.touch.isTouch, is);
	read16le(&input.touch.touchX, is);
	read16le(&input.touch.touchY, is);
	read32le(&input.mic.micButtonPressed, is);
	return true;
}
static void resetUserInput(UserInput& input)
{
	memset(&input, 0, sizeof(UserInput));
}
// (userinput is kind of a misnomer, e.g. finalUserInput has to mirror nds.pad, nds.touchX, etc.)
static void saveUserInput(EMUFILE* os)
{
	saveUserInput(os, finalUserInput);
	saveUserInput(os, intermediateUserInput); // saved in case a savestate is made during input processing (which Lua could do if nothing else)
	writebool(validToProcessInput, os);
	for(int i = 0; i < 14; i++)
		write32le(TurboTime.array[i], os); // saved to make autofire more tolerable to use with re-recording
}
static bool loadUserInput(EMUFILE* is, int version)
{
	bool rv = true;
	rv &= loadUserInput(is, finalUserInput, version);
	rv &= loadUserInput(is, intermediateUserInput, version);
	readbool(&validToProcessInput, is);
	for(int i = 0; i < 14; i++)
		read32le((u32*)&TurboTime.array[i], is);
	return rv;
}
static void resetUserInput()
{
	resetUserInput(finalUserInput);
	resetUserInput(intermediateUserInput);
}

static inline void gotInputRequest()
{
	// nobody should set the raw input while we're processing the input.
	// it might not screw anything up but it would be completely useless.
	assert(!validToProcessInput);
}

void NDS_setPad(bool R,bool L,bool D,bool U,bool T,bool S,bool B,bool A,bool Y,bool X,bool W,bool E,bool G, bool F)
{
	gotInputRequest();
	UserButtons& rawButtons = rawUserInput.buttons;
	rawButtons.R = R;
	rawButtons.L = L;
	rawButtons.D = D;
	rawButtons.U = U;
	rawButtons.T = T;
	rawButtons.S = S;
	rawButtons.B = B;
	rawButtons.A = A;
	rawButtons.Y = Y;
	rawButtons.X = X;
	rawButtons.W = W;
	rawButtons.E = E;
	rawButtons.G = G;
	rawButtons.F = F;
}
void NDS_setTouchPos(u16 x, u16 y)
{
	gotInputRequest();
	rawUserInput.touch.touchX = NDS_getADCTouchPosX(x);
	rawUserInput.touch.touchY = NDS_getADCTouchPosY(y);
	rawUserInput.touch.isTouch = true;
	


#ifndef WIN32
	// FIXME: this code should be deleted from here,
	// other platforms should call NDS_beginProcessingInput,NDS_endProcessingInput once per frame instead
	// (see the function called "StepRunLoop_Core" in src/windows/main.cpp),
	// but I'm leaving this here for now since I can't test those other platforms myself.
	nds.touchX = rawUserInput.touch.touchX;
	nds.touchY = rawUserInput.touch.touchY;
	nds.isTouch = 1;
	MMU.ARM7_REG[0x136] &= 0xBF;
#endif
}
void NDS_releaseTouch(void)
{ 
	gotInputRequest();
	rawUserInput.touch.touchX = 0;
	rawUserInput.touch.touchY = 0;
	rawUserInput.touch.isTouch = false;

#ifndef WIN32
	// FIXME: this code should be deleted from here,
	// other platforms should call NDS_beginProcessingInput,NDS_endProcessingInput once per frame instead
	// (see the function called "StepRunLoop_Core" in src/windows/main.cpp),
	// but I'm leaving this here for now since I can't test those other platforms myself.
	nds.touchX = 0;
	nds.touchY = 0;
	nds.isTouch = 0;
	MMU.ARM7_REG[0x136] |= 0x40;
#endif
}
void NDS_setMic(bool pressed)
{
	gotInputRequest();
	rawUserInput.mic.micButtonPressed = (pressed ? TRUE : FALSE);
}


static void NDS_applyFinalInput();


void NDS_beginProcessingInput()
{
	// start off from the raw input
	intermediateUserInput = rawUserInput;

	// processing is valid now
	validToProcessInput = true;
}

void NDS_endProcessingInput()
{
	// transfer the processed input
	finalUserInput = intermediateUserInput;

	// processing is invalid now
	validToProcessInput = false;

	// use the final input for a few things right away
	NDS_applyFinalInput();
}

static void NDS_applyFinalInput()
{
	const UserInput& input = NDS_getFinalUserInput();

	u16	pad	= (0 |
		((input.buttons.A ? 0 : 0x80) >> 7) |
		((input.buttons.B ? 0 : 0x80) >> 6) |
		((input.buttons.T ? 0 : 0x80) >> 5) |
		((input.buttons.S ? 0 : 0x80) >> 4) |
		((input.buttons.R ? 0 : 0x80) >> 3) |
		((input.buttons.L ? 0 : 0x80) >> 2) |
		((input.buttons.U ? 0 : 0x80) >> 1) |
		((input.buttons.D ? 0 : 0x80)     ) |
		((input.buttons.E ? 0 : 0x80) << 1) |
		((input.buttons.W ? 0 : 0x80) << 2)) ;

	((u16 *)MMU.ARM9_REG)[0x130>>1] = (u16)pad;
	((u16 *)MMU.ARM7_REG)[0x130>>1] = (u16)pad;

	// roadmap #20 (GBA compat), §4.3 step 1 (peripherals): GBA's KEYINPUT
	// (0x04000130) uses the exact same active-low A/B/Select/Start/Right/
	// Left/Up/Down/R/L bit layout as `pad` above -- mirror it into
	// MMU.GBA_IOREG too so gba_keypad.cpp's IRQ check and any game code
	// polling KEYINPUT directly both see live input. Bits 10-15 are
	// unused on real hardware and read as 1 (matches MMU_Reset's idle
	// preset for this register).
	if (gameInfo.isGBA)
		T1WriteWord(MMU.GBA_IOREG, 0x130, (u16)(pad | 0xFC00));


	if(input.touch.isTouch)
	{
		nds.touchX = input.touch.touchX;
		nds.touchY = input.touch.touchY;
		nds.isTouch = 1;

		MMU.ARM7_REG[0x136] &= 0xBF;
	}
	else
	{
		nds.touchX = 0;
		nds.touchY = 0;
		nds.isTouch = 0;

		MMU.ARM7_REG[0x136] |= 0x40;
	}


	if (input.buttons.F && !countLid) 
	{
		LidClosed = (!LidClosed) & 0x01;
		if (!LidClosed)
		{
			NDS_makeIrq(ARMCPU_ARM7,IRQ_BIT_ARM7_FOLD);
		}

		countLid = 30;
	}
	else 
	{
		if (countLid > 0)
			countLid--;
	}

	u16 padExt = (((u16 *)MMU.ARM7_REG)[0x136>>1] & 0x0070) |
		((input.buttons.X ? 0 : 0x80) >> 7) |
		((input.buttons.Y ? 0 : 0x80) >> 6) |
		((input.buttons.G ? 0 : 0x80) >> 4) |
		((LidClosed) << 7) |
		0x0034;

	((u16 *)MMU.ARM7_REG)[0x136>>1] = (u16)padExt;

	InputDisplayString=MakeInputDisplayString(padExt, pad);

	//put into the format we want for the movie system
	//fRLDUTSBAYXWEg
	//we don't really need nds.pad anymore, but removing it would be a pain

 	nds.pad =
		((input.buttons.R ? 1 : 0) << 12)|
		((input.buttons.L ? 1 : 0) << 11)|
		((input.buttons.D ? 1 : 0) << 10)|
		((input.buttons.U ? 1 : 0) << 9)|
		((input.buttons.T ? 1 : 0) << 8)|
		((input.buttons.S ? 1 : 0) << 7)|
		((input.buttons.B ? 1 : 0) << 6)|
		((input.buttons.A ? 1 : 0) << 5)|
		((input.buttons.Y ? 1 : 0) << 4)|
		((input.buttons.X ? 1 : 0) << 3)|
		((input.buttons.W ? 1 : 0) << 2)|
		((input.buttons.E ? 1 : 0) << 1);

	// TODO: low power IRQ
}


void NDS_suspendProcessingInput(bool suspend)
{
	static int suspendCount = 0;
	if(suspend)
	{
		// enter non-processing block
		assert(validToProcessInput);
		validToProcessInput = false;
		suspendCount++;
	}
	else if(suspendCount)
	{
		// exit non-processing block
		validToProcessInput = true;
		suspendCount--;
	}
	else
	{
		// unwound past first time -> not processing
		validToProcessInput = false;
	}
}


void emu_halt() {
	//printf("halting emu: ARM9 PC=%08X/%08X, ARM7 PC=%08X/%08X\n", NDS_ARM9.R[15], NDS_ARM9.instruct_adr, NDS_ARM7.R[15], NDS_ARM7.instruct_adr);
	execute = false;
}

/*
void NDS_swapScreen(void)
{
	u16 tmp = MainScreen.offset;
	MainScreen.offset = SubScreen.offset;
	SubScreen.offset = tmp;
}
//*/

//these templates needed to be instantiated manually
template void NDS_exec<FALSE>(s32 nb);
template void NDS_exec<TRUE>(s32 nb);
