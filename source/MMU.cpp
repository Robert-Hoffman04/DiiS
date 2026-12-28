/*	Copyright (C) 2006 yopyop
	Copyright (C) 2007 shash
	Copyright (C) 2007-2009 DeSmuME team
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
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <assert.h>
#include <sstream>

#include "common.h"
#include "debug.h"
#include "NDSSystem.h"
#include "cp15.h"
#include "wifi.h"
#include "registers.h"
#include "GPU.h"
#include "gba_ppu.h"
#include "gba_irq.h"
#include "gx/gx_ds_engineb_render.h"
#include "gba_io.h"
#include "gx/gx_frameplan.h"
#include "gba_backup.h"
#include "gba_gpio.h"
#include "render3D.h"
#include "gfx3d.h"
#include "rtc.h"
#include "mc.h"
#include "addons.h"
#include "mic.h"
#include "matrix.h"
#include "readwrite.h"
#include "MMU_timing.h"
#ifdef DIIS_JIT
#include "jit/jit.h"
#endif

#ifdef DO_ASSERT_UNALIGNED
#define ASSERT_UNALIGNED(x) assert(x)
#else
#define ASSERT_UNALIGNED(x)
#endif

//http://home.utah.edu/~nahaj/factoring/isqrt.c.html
static u64 isqrt (u64 x) {
  u64   squaredbit, remainder, root;

   if (x<1) return 0;
  
   /* Load the binary constant 01 00 00 ... 00, where the number
    * of zero bits to the right of the single one bit
    * is even, and the one bit is as far left as is consistant
    * with that condition.)
    */
   squaredbit  = (u64) ((((u64) ~0LL) >> 1) & 
                        ~(((u64) ~0LL) >> 2));
   /* This portable load replaces the loop that used to be 
    * here, and was donated by  legalize@xmission.com 
    */

   /* Form bits of the answer. */
   remainder = x;  root = 0;
   while (squaredbit > 0) {
     if (remainder >= (squaredbit | root)) {
         remainder -= (squaredbit | root);
         root >>= 1; root |= squaredbit;
     } else {
         root >>= 1;
     }
     squaredbit >>= 2; 
   }

   return root;
}

u32 partie = 1;
u32 _MMU_MAIN_MEM_MASK = 0x3FFFFF;
u32 _MMU_MAIN_MEM_MASK16 = 0x3FFFFF & ~1;
u32 _MMU_MAIN_MEM_MASK32 = 0x3FFFFF & ~3;

#define ROM_MASK 3

//#define	_MMU_DEBUG

#ifdef _MMU_DEBUG

#include <stdarg.h>
void mmu_log_debug_ARM9(u32 adr, const char *fmt, ...)
{
	if (adr < 0x4000000) return;
//	if (adr > 0x4100014) return;

	if (adr >= 0x4000000 && adr <= 0x400006E) return;		// Display Engine A
	if (adr >= 0x40000B0 && adr <= 0x4000134) return;		// DMA, Timers and Keypad
	if (adr >= 0x4000180 && adr <= 0x40001BC) return;		// IPC/ROM
	if (adr >= 0x4000204 && adr <= 0x400024A) return;		// Memory & IRQ control
	if (adr >= 0x4000280 && adr <= 0x4000306) return;		// Maths
	if (adr >= 0x4000320 && adr <= 0x40006A3) return;		// 3D dispaly engine
	if (adr >= 0x4001000 && adr <= 0x400106E) return;		// Display Engine B
	if (adr >= 0x4100000 && adr <= 0x4100014) return;		// IPC/ROM

	va_list list;
	char msg[512];

	memset(msg,0,512);

	va_start(list,fmt);
		_vsnprintf(msg,511,fmt,list);
	va_end(list);

	INFO("MMU ARM9 0x%08X: %s\n", adr, msg);
}

void mmu_log_debug_ARM7(u32 adr, const char *fmt, ...)
{
	if (adr < 0x4000004) return;
	if (adr > 0x4808FFF) return;
#if 1
	if (adr >= 0x4000004 && adr < 0x4000180) return;		// ARM7 I/O Map
	if (adr >= 0x4000180 && adr <= 0x40001C4) return;		// IPC/ROM
	if (adr >= 0x4000204 && adr <= 0x400030C) return;		// Memory and IRQ Control
	if (adr >= 0x4000400 && adr <= 0x400051E) return;		// Sound Registers
	if (adr >= 0x4100000 && adr <= 0x4100014) return;		// IPC/ROM
	if (adr >= 0x4800000 && adr <= 0x4808FFF) return;		// WLAN Registers
#endif
	va_list list;
	char msg[512];

	memset(msg,0,512);

	va_start(list,fmt);
		_vsnprintf(msg,511,fmt,list);
	va_end(list);

	INFO("MMU ARM7 0x%08X: %s\n", adr, msg);

}
#else
#define mmu_log_debug_ARM9(...)
#define mmu_log_debug_ARM7(...)
#endif


//#define LOG_CARD
//#define LOG_GPU
//#define LOG_DMA
//#define LOG_DMA2
//#define LOG_DIV

#define DUP2(x)  x, x
#define DUP4(x)  x, x, x, x
#define DUP8(x)  x, x, x, x,  x, x, x, x
#define DUP16(x) x, x, x, x,  x, x, x, x,  x, x, x, x,  x, x, x, x

MMU_struct MMU;
MMU_struct_new MMU_new;
MMU_struct_timing MMU_timing;

u8 * MMU_struct::MMU_MEM[2][256] = {
	//arm9
	{
		/* 0X*/	DUP16(MMU.ARM9_ITCM),
		/* 1X*/	DUP16(MMU.UNUSED_RAM), 
		/* 2X*/	DUP16(MMU.MAIN_MEM),
		/* 3X*/	DUP16(MMU.SWIRAM),
		/* 4X*/	DUP16(MMU.ARM9_REG),
		/* 5X*/	DUP16(MMU.ARM9_VMEM),
		/* 6X*/	DUP16(MMU.ARM9_LCD),
		/* 7X*/	DUP16(MMU.ARM9_OAM),
		/* 8X*/	DUP16(NULL),
		/* 9X*/	DUP16(NULL),
		/* AX*/	DUP16(MMU.UNUSED_RAM),
		/* BX*/	DUP16(MMU.UNUSED_RAM),
		/* CX*/	DUP16(MMU.UNUSED_RAM),
		/* DX*/	DUP16(MMU.UNUSED_RAM),
		/* EX*/	DUP16(MMU.UNUSED_RAM),
		/* FX*/	DUP16(MMU.ARM9_BIOS)
	},
	//arm7
	{
		/* 0X*/	DUP16(MMU.ARM7_BIOS), 
		/* 1X*/	DUP16(MMU.UNUSED_RAM), 
		/* 2X*/	DUP16(MMU.MAIN_MEM),
		/* 3X*/	DUP8(MMU.SWIRAM),
				DUP8(MMU.ARM7_ERAM),
		/* 4X*/	DUP8(MMU.ARM7_REG),
				DUP8(MMU.ARM7_WIRAM),
		/* 5X*/	DUP16(MMU.UNUSED_RAM),
		/* 6X*/	DUP16(MMU.ARM9_LCD),
		/* 7X*/	DUP16(MMU.UNUSED_RAM),
		/* 8X*/	DUP16(NULL),
		/* 9X*/	DUP16(NULL),
		/* AX*/	DUP16(MMU.UNUSED_RAM),
		/* BX*/	DUP16(MMU.UNUSED_RAM),
		/* CX*/	DUP16(MMU.UNUSED_RAM),
		/* DX*/	DUP16(MMU.UNUSED_RAM),
		/* EX*/	DUP16(MMU.UNUSED_RAM),
		/* FX*/	DUP16(MMU.UNUSED_RAM)
		}
};

u32 MMU_struct::MMU_MASK[2][256] = {
	//arm9
	{
		/* 0X*/	DUP16(0x00007FFF),
		/* 1X*/	DUP16(0x00000003),
		/* 2X*/	DUP16(0x003FFFFF),
		/* 3X*/	DUP16(0x00007FFF),
		/* 4X*/	DUP16(0x00FFFFFF),
		/* 5X*/	DUP16(0x000007FF),
		/* 6X*/	DUP16(0x00FFFFFF),
		/* 7X*/	DUP16(0x000007FF),
		/* 8X*/	DUP16(0x00000003),
		/* 9X*/	DUP16(0x00000003),
		/* AX*/	DUP16(0x00000003),
		/* BX*/	DUP16(0x00000003),
		/* CX*/	DUP16(0x00000003),
		/* DX*/	DUP16(0x00000003),
		/* EX*/	DUP16(0x00000003),
		/* FX*/	DUP16(0x00007FFF)
	},
	//arm7
	{
		/* 0X*/	DUP16(0x00003FFF), 
		/* 1X*/	DUP16(0x00000003),
		/* 2X*/	DUP16(0x003FFFFF),
		/* 3X*/	DUP8(0x00007FFF),
				DUP8(0x0000FFFF),
		/* 4X*/	DUP8(0x00FFFFFF),
				DUP8(0x0000FFFF),
		/* 5X*/	DUP16(0x00000003),
		/* 6X*/	DUP16(0x00FFFFFF),
		/* 7X*/	DUP16(0x00000003),
		/* 8X*/	DUP16(0x00000003),
		/* 9X*/	DUP16(0x00000003),
		/* AX*/	DUP16(0x00000003),
		/* BX*/	DUP16(0x00000003),
		/* CX*/	DUP16(0x00000003),
		/* DX*/	DUP16(0x00000003),
		/* EX*/	DUP16(0x00000003),
		/* FX*/	DUP16(0x00000003)
		}
};

// this logic was moved to MMU_timing.h
//CACHE_ALIGN
//TWaitState MMU_struct::MMU_WAIT16[2][16] = {
//	{ 1, 1, 1, 1, 1, 1, 1, 1, 5, 5, 5, 1, 1, 1, 1, 1 }, //arm9
//	{ 1, 1, 1, 1, 1, 1, 1, 1, 5, 5, 5, 1, 1, 1, 1, 1 }, //arm7
//};
//
//CACHE_ALIGN
//TWaitState MMU_struct::MMU_WAIT32[2][16] = {
//	{ 1, 1, 1, 1, 1, 2, 2, 1, 8, 8, 5, 1, 1, 1, 1, 1 }, //arm9
//	{ 1, 1, 1, 1, 1, 1, 1, 1, 8, 8, 5, 1, 1, 1, 1, 1 }, //arm7
//};

//////////////////////////////////////////////////////////////

//-------------
//VRAM MEMORY MAPPING
//-------------
//(Everything is mapped through to ARM9_LCD in blocks of 16KB)

//for all of the below, values = 41 indicate unmapped memory
#define VRAM_PAGE_UNMAPPED 41

#define VRAM_LCDC_PAGES 41
u8 vram_lcdc_map[VRAM_LCDC_PAGES];

//in the range of 0x06000000 - 0x06800000 in 16KB pages (the ARM9 vram mappable area)
//this maps to 16KB pages in the LCDC buffer which is what will actually contain the data
u8 vram_arm9_map[VRAM_ARM9_PAGES];

//this chooses which banks are mapped in the 128K banks starting at 0x06000000 in ARM7
u8 vram_arm7_map[2];

//----->
//consider these later, for better recordkeeping, instead of using the u8* in MMU

////for each 128KB texture slot, this maps to a 16KB starting page in the LCDC buffer
//#define VRAM_TEX_SLOTS 4
//u8 vram_tex_map[VRAM_TEX_SLOTS];
//
////for each 16KB tex palette slot, this maps to a 16KB starting page in the LCDC buffer
//#define VRAM_TEX_PALETTE_SLOTS 6
//u8 vram_tex_palette_map[VRAM_TEX_PALETTE_SLOTS];

//<---------


void MMU_VRAM_unmap_all();

struct TVramBankInfo {
	u8 page_addr, num_pages;
};

static const TVramBankInfo vram_bank_info[VRAM_BANKS] = {
	{0,8},
	{8,8},
	{16,8},
	{24,8},
	{32,4},
	{36,1},
	{37,1},
	{38,2},
	{40,1}
};

//this is to remind you that the LCDC mapping returns a strange value (not 0x06800000) as you would expect
//in order to play nicely with the MMU address and mask tables
#define LCDC_HACKY_LOCATION 0x06000000

//maps an ARM9 BG/OBJ or LCDC address into an LCDC address, and informs the caller of whether it isn't mapped
//TODO - in cases where this does some mapping work, we could bypass the logic at the end of the _read* and _write* routines
//this is a good optimization to consider
template<int PROCNUM> 
static FORCEINLINE u32 MMU_LCDmap(u32 addr, bool& unmapped)
{
	unmapped = false;

	//in case the address is entirely outside of the interesting ranges
	if(addr < 0x06000000) return addr;
	if(addr >= 0x07000000) return addr;

	//shared wram mapping for arm7
	if(PROCNUM==ARMCPU_ARM7)
	{
		//necessary? not sure
		//addr &= 0x3FFFF;
		//addr += 0x06000000;
		u32 ofs = addr & 0x1FFFF;
		u32 bank = (addr >> 17)&1;
		if(vram_arm7_map[bank] == VRAM_PAGE_UNMAPPED)
		{
			unmapped = true;
			return 0;
		}
		return LCDC_HACKY_LOCATION + (vram_arm7_map[bank]<<14) + ofs;
	}

	//handle LCD memory mirroring
	if(addr>=0x068A4000)
		addr = 0x06800000 + 
		//(addr%0xA4000); //yuck!! is this even how it mirrors? but we have to keep from overrunning the buffer somehow
		(addr&0x80000); //just as likely to be right (I have no clue how it should work) but faster.

	u32 vram_page;
	u32 ofs = addr & 0x3FFF;

	//return addresses in LCDC range
	if(addr>=0x06800000) 
	{
		//already in LCDC range. just look it up to see whether it is unmapped
		vram_page = (addr>>14)&63;
		assert(vram_page<VRAM_LCDC_PAGES);
		vram_page = vram_lcdc_map[vram_page];
	}
	else
	{
		//map addresses in BG/OBJ range to an LCDC range
		vram_page = (addr>>14)&(VRAM_ARM9_PAGES-1);
		assert(vram_page<VRAM_ARM9_PAGES);
		vram_page = vram_arm9_map[vram_page];
	}

	if(vram_page == VRAM_PAGE_UNMAPPED)
	{
		unmapped = true;
		return 0;
	}
	else
		return LCDC_HACKY_LOCATION + (vram_page<<14) + ofs;
}


#define LOG_VRAM_ERROR() LOG("No data for block %i MST %i\n", block, VRAMBankCnt & 0x07);

VramConfiguration vramConfiguration;

std::string VramConfiguration::describePurpose(Purpose p) {
	switch(p) {
		case OFF: return "OFF";
		case INVALID: return "INVALID";
		case ABG: return "ABG";
		case BBG: return "BBG";
		case AOBJ: return "AOBJ";
		case BOBJ: return "BOBJ";
		case LCDC: return "LCDC";
		case ARM7: return "ARM7";
		case TEX: return "TEX";
		case TEXPAL: return "TEXPAL";
		case ABGEXTPAL: return "ABGEXTPAL";
		case BBGEXTPAL: return "BBGEXTPAL";
		case AOBJEXTPAL: return "AOBJEXTPAL";
		case BOBJEXTPAL: return "BOBJEXTPAL";
		default: return "UNHANDLED CASE";
	}
}

std::string VramConfiguration::describe() {
	std::stringstream ret;
	for(int i=0;i<VRAM_BANKS;i++) {
		ret << (char)(i+'A') << ": " << banks[i].ofs << " " << describePurpose(banks[i].purpose) << std::endl;
	}
	return ret.str();
}

//maps the specified bank to LCDC
static inline void MMU_vram_lcdc(const int bank)
{
	for(int i=0;i<vram_bank_info[bank].num_pages;i++)
	{
		int page = vram_bank_info[bank].page_addr+i;
		vram_lcdc_map[page] = page;
	}
}

//maps the specified bank to ARM9 at the provided page offset
static inline void MMU_vram_arm9(const int bank, const int offset)
{
	for(int i=0;i<vram_bank_info[bank].num_pages;i++)
	{
		int page = vram_bank_info[bank].page_addr+i;
		vram_arm9_map[i+offset] = page;
	}
}

static inline u8* MMU_vram_physical(const int page)
{
	return MMU.ARM9_LCD + (page*ADDRESS_STEP_16KB);
}

//todo - templateize
static inline void MMU_VRAMmapRefreshBank(const int bank)
{
	int block = bank;
	if(bank >= VRAM_BANK_H) block++;

	u8 VRAMBankCnt = T1ReadByte(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x240 + block);
	
	//do nothing if the bank isnt enabled
	u8 en = VRAMBankCnt & 0x80;
	if(!en) return;

	int mst,ofs=0;
	switch(bank) {
		case VRAM_BANK_A:
		case VRAM_BANK_B:
			mst = VRAMBankCnt & 3;
			ofs = (VRAMBankCnt>>3) & 3;
			switch(mst)
			{
			case 0: //LCDC
				vramConfiguration.banks[bank].purpose = VramConfiguration::LCDC;
				MMU_vram_lcdc(bank);
				if(ofs != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
				break;
			case 1: //ABG
				vramConfiguration.banks[bank].purpose = VramConfiguration::ABG;
				MMU_vram_arm9(bank,VRAM_PAGE_ABG+ofs*8);
				break;
			case 2: //AOBJ
				vramConfiguration.banks[bank].purpose = VramConfiguration::AOBJ;
				switch(ofs) {
				case 0:
				case 1:
					MMU_vram_arm9(bank,VRAM_PAGE_AOBJ+ofs*8);
					break;
				default:
					PROGINFO("Unsupported ofs setting %d for engine A OBJ vram bank %c\n", ofs, 'A'+bank);
				}
				break;
			case 3: //texture
				vramConfiguration.banks[bank].purpose = VramConfiguration::TEX;
				MMU.texInfo.textureSlotAddr[ofs] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				break;
			default: goto unsupported_mst;
			}
			break;

		case VRAM_BANK_C:
		case VRAM_BANK_D:
			mst = VRAMBankCnt & 7;
			ofs = (VRAMBankCnt>>3) & 3;
			switch(mst)
			{
			case 0: //LCDC
				vramConfiguration.banks[bank].purpose = VramConfiguration::LCDC;
				MMU_vram_lcdc(bank);
				if(ofs != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
				break;
			case 1: //ABG
				vramConfiguration.banks[bank].purpose = VramConfiguration::ABG;
				MMU_vram_arm9(bank,VRAM_PAGE_ABG+ofs*8);
				break;
			case 2: //arm7
				vramConfiguration.banks[bank].purpose = VramConfiguration::ARM7;
				if(bank == 2) T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240, T1ReadByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240) | 1);
				if(bank == 3) T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240, T1ReadByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240) | 2);
				switch(ofs) {
				case 0:
				case 1:
					vram_arm7_map[ofs] = vram_bank_info[bank].page_addr;
					break;
				default:
					PROGINFO("Unsupported ofs setting %d for arm7 vram bank %c\n", ofs, 'A'+bank);
				}

				break;
			case 3: //texture
				vramConfiguration.banks[bank].purpose = VramConfiguration::TEX;
				MMU.texInfo.textureSlotAddr[ofs] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				break;
			case 4: //BGB or BOBJ
				if(bank == VRAM_BANK_C)  {
					vramConfiguration.banks[bank].purpose = VramConfiguration::BBG;
					MMU_vram_arm9(bank,VRAM_PAGE_BBG); //BBG
				} else {
					vramConfiguration.banks[bank].purpose = VramConfiguration::BOBJ;
					MMU_vram_arm9(bank,VRAM_PAGE_BOBJ); //BOBJ
				}
				if(ofs != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
				break;
			default: goto unsupported_mst;
			}
			break;

		case VRAM_BANK_E:
			mst = VRAMBankCnt & 7;
			if(((VRAMBankCnt>>3)&3) != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
			switch(mst) {
			case 0: //LCDC
				vramConfiguration.banks[bank].purpose = VramConfiguration::LCDC;
				MMU_vram_lcdc(bank);
				break;
			case 1: //ABG
				vramConfiguration.banks[bank].purpose = VramConfiguration::ABG;
				MMU_vram_arm9(bank,VRAM_PAGE_ABG);
				break;
			case 2: //AOBJ
				vramConfiguration.banks[bank].purpose = VramConfiguration::AOBJ;
				MMU_vram_arm9(bank,VRAM_PAGE_AOBJ);
				break;
			case 3: //texture palette
				vramConfiguration.banks[bank].purpose = VramConfiguration::TEXPAL;
				MMU.texInfo.texPalSlot[0] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				MMU.texInfo.texPalSlot[1] = MMU_vram_physical(vram_bank_info[bank].page_addr+1);
				MMU.texInfo.texPalSlot[2] = MMU_vram_physical(vram_bank_info[bank].page_addr+2);
				MMU.texInfo.texPalSlot[3] = MMU_vram_physical(vram_bank_info[bank].page_addr+3);
				break;
			case 4: //A BG extended palette
				vramConfiguration.banks[bank].purpose = VramConfiguration::ABGEXTPAL;
				MMU.ExtPal[0][0] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				MMU.ExtPal[0][1] = MMU.ExtPal[0][0] + ADDRESS_STEP_8KB;
				MMU.ExtPal[0][2] = MMU.ExtPal[0][1] + ADDRESS_STEP_8KB;
				MMU.ExtPal[0][3] = MMU.ExtPal[0][2] + ADDRESS_STEP_8KB;
				break;
			default: goto unsupported_mst;
			}
			break;
			
		case VRAM_BANK_F:
		case VRAM_BANK_G: {
			mst = VRAMBankCnt & 7;
			ofs = (VRAMBankCnt>>3) & 3;
			const int pageofslut[] = {0,1,4,5};
			const int pageofs = pageofslut[ofs];
			switch(mst)
			{
			case 0: //LCDC
				vramConfiguration.banks[bank].purpose = VramConfiguration::LCDC;
				MMU_vram_lcdc(bank);
				if(ofs != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
				break;
			case 1: //ABG
				vramConfiguration.banks[bank].purpose = VramConfiguration::ABG;
				MMU_vram_arm9(bank,VRAM_PAGE_ABG+pageofs);
				MMU_vram_arm9(bank,VRAM_PAGE_ABG+pageofs+2); //unexpected mirroring (required by spyro eternal night)
				break;
			case 2: //AOBJ
				vramConfiguration.banks[bank].purpose = VramConfiguration::AOBJ;
				MMU_vram_arm9(bank,VRAM_PAGE_AOBJ+pageofs);
				MMU_vram_arm9(bank,VRAM_PAGE_AOBJ+pageofs+2); //unexpected mirroring - I have no proof, but it is inferred from the ABG above
				break;
			case 3: //texture palette
				vramConfiguration.banks[bank].purpose = VramConfiguration::TEXPAL;
				MMU.texInfo.texPalSlot[pageofs] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				break;
			case 4: //A BG extended palette
				switch(ofs) {
				case 0:
				case 1:
					vramConfiguration.banks[bank].purpose = VramConfiguration::ABGEXTPAL;
					MMU.ExtPal[0][ofs*2] = MMU_vram_physical(vram_bank_info[bank].page_addr);
					MMU.ExtPal[0][ofs*2+1] = MMU.ExtPal[0][ofs*2] + ADDRESS_STEP_8KB;
					break;
				default:
					vramConfiguration.banks[bank].purpose = VramConfiguration::INVALID;
					PROGINFO("Unsupported ofs setting %d for engine A bgextpal vram bank %c\n", ofs, 'A'+bank);
					break;
				}
				break;
			case 5: //A OBJ extended palette
				vramConfiguration.banks[bank].purpose = VramConfiguration::AOBJEXTPAL;
				MMU.ObjExtPal[0][0] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				MMU.ObjExtPal[0][1] = MMU.ObjExtPal[0][1] + ADDRESS_STEP_8KB;
				if(ofs != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
				break;
			default: goto unsupported_mst;
			}
			break;
		}

		case VRAM_BANK_H:
			mst = VRAMBankCnt & 3;
			if(((VRAMBankCnt>>3)&3) != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
			switch(mst)
			{
			case 0: //LCDC
				vramConfiguration.banks[bank].purpose = VramConfiguration::LCDC;
				MMU_vram_lcdc(bank);
				break;
			case 1: //BBG
				vramConfiguration.banks[bank].purpose = VramConfiguration::BBG;
				MMU_vram_arm9(bank,VRAM_PAGE_BBG);
				MMU_vram_arm9(bank,VRAM_PAGE_BBG + 4); //unexpected mirroring
				break;
			case 2: //B BG extended palette
				vramConfiguration.banks[bank].purpose = VramConfiguration::BBGEXTPAL;
				MMU.ExtPal[1][0] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				MMU.ExtPal[1][1] = MMU.ExtPal[1][0] + ADDRESS_STEP_8KB;
				MMU.ExtPal[1][2] = MMU.ExtPal[1][1] + ADDRESS_STEP_8KB;
				MMU.ExtPal[1][3] = MMU.ExtPal[1][2] + ADDRESS_STEP_8KB;
				break;
			default: goto unsupported_mst;
			}
			break;

		case VRAM_BANK_I:
			mst = VRAMBankCnt & 3;
			if(((VRAMBankCnt>>3)&3) != 0) PROGINFO("Bank %i: MST %i OFS %i\n", mst, ofs);
			switch(mst)
			{
			case 0: //LCDC
				vramConfiguration.banks[bank].purpose = VramConfiguration::LCDC;
				MMU_vram_lcdc(bank);
				break;
			case 1: //BBG
				vramConfiguration.banks[bank].purpose = VramConfiguration::BBG;
				MMU_vram_arm9(bank,VRAM_PAGE_BBG+2);
				MMU_vram_arm9(bank,VRAM_PAGE_BBG+3); //unexpected mirroring
				break;
			case 2: //BOBJ
				vramConfiguration.banks[bank].purpose = VramConfiguration::BOBJ;
				MMU_vram_arm9(bank,VRAM_PAGE_BOBJ);
				MMU_vram_arm9(bank,VRAM_PAGE_BOBJ+1); //FF3 end scene (lens flare sprite) needs this as it renders a sprite off the end of the 16KB and back around
				break;
			case 3: //B OBJ extended palette
				vramConfiguration.banks[bank].purpose = VramConfiguration::BOBJEXTPAL;
				MMU.ObjExtPal[1][0] = MMU_vram_physical(vram_bank_info[bank].page_addr);
				MMU.ObjExtPal[1][1] = MMU.ObjExtPal[1][1] + ADDRESS_STEP_8KB;
				break;
			default: goto unsupported_mst;
			}
			break;

			
	} //switch(bank)

	vramConfiguration.banks[bank].ofs = ofs;

	return;

unsupported_mst:
	vramConfiguration.banks[bank].purpose = VramConfiguration::INVALID;
	PROGINFO("Unsupported mst setting %d for vram bank %c\n", mst, 'A'+bank);
}

void MMU_VRAM_unmap_all()
{
	vramConfiguration.clear();

	vram_arm7_map[0] = VRAM_PAGE_UNMAPPED;
	vram_arm7_map[1] = VRAM_PAGE_UNMAPPED;

	for(int i=0;i<VRAM_LCDC_PAGES;i++)
		vram_lcdc_map[i] = VRAM_PAGE_UNMAPPED;
	for(int i=0;i<VRAM_ARM9_PAGES;i++)
		vram_arm9_map[i] = VRAM_PAGE_UNMAPPED;

	for (int i = 0; i < 4; i++)
	{
		MMU.ExtPal[0][i] = MMU.blank_memory;
		MMU.ExtPal[1][i] = MMU.blank_memory;
	}

	MMU.ObjExtPal[0][0] = MMU.blank_memory;
	MMU.ObjExtPal[0][1] = MMU.blank_memory;
	MMU.ObjExtPal[1][0] = MMU.blank_memory;
	MMU.ObjExtPal[1][1] = MMU.blank_memory;

	for(int i=0;i<6;i++)
		MMU.texInfo.texPalSlot[i] = MMU.blank_memory;

	for(int i=0;i<4;i++)
		MMU.texInfo.textureSlotAddr[i] = MMU.blank_memory;
}

static inline void MMU_VRAMmapControl(u8 block, u8 VRAMBankCnt)
{
	// item 13j: deferred-line barrier for the 2D engines this bank can affect + their VRAM visibility map
	gxDsLazyVramRemapped(block, T1ReadByte(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x240 + block), VRAMBankCnt);
	//dont handle wram mappings in here
	if(block == 7) {
		//wram
		return;
	}

	// A deferred 3D raster (GxFast, gfx3d_VBlankEndSignal) must read texture VRAM as it
	// was at VBlank end.
	gfx3d_vramRemapBarrier();

	//first, save the texture info so we can check it for changes and trigger purges of the texcache
	MMU_struct::TextureInfo oldTexInfo = MMU.texInfo;

	//unmap everything
	MMU_VRAM_unmap_all();

	//unmap VRAM_BANK_C and VRAM_BANK_D from arm7. theyll get mapped again in a moment if necessary
	T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240, T1ReadByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240) & 2);
	T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240, T1ReadByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x240) & 1);

	//write the new value to the reg
	T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x240 + block, VRAMBankCnt);

	//refresh all bank settings
	//these are enumerated so that we can tune the order they get applied
	//in order to emulate prioritization rules for memory regions
	//with multiple banks mapped.
	//We're probably still not mapping things 100% correctly, but this helped us get closer:
	//goblet of fire "care of magical creatures" maps I and D to BOBJ (the I is an accident)
	//and requires A to override it.
	//This may create other bugs....
	MMU_VRAMmapRefreshBank(VRAM_BANK_I);
	MMU_VRAMmapRefreshBank(VRAM_BANK_H);
	MMU_VRAMmapRefreshBank(VRAM_BANK_G);
	MMU_VRAMmapRefreshBank(VRAM_BANK_F);
	MMU_VRAMmapRefreshBank(VRAM_BANK_E);
	MMU_VRAMmapRefreshBank(VRAM_BANK_D);
	MMU_VRAMmapRefreshBank(VRAM_BANK_C);
	MMU_VRAMmapRefreshBank(VRAM_BANK_B);
	MMU_VRAMmapRefreshBank(VRAM_BANK_A);

	// task ph-capgpu: a bank holding a capture still in its GX copy that is now mapped where no GX
	// frame check sees it (ARM7, texture, ext palette) is converted into VRAM now.
	if(g_gxDsCapPend | g_gxDsHiCapN) gxDsCapBanksRemapped();

	//printf(vramConfiguration.describe().c_str());
	//printf("vram remapped at vcount=%d\n",nds.VCount);

	//if texInfo changed, trigger notifications
	if(memcmp(&oldTexInfo,&MMU.texInfo,sizeof(MMU_struct::TextureInfo)))
	{
		//if(!nds.isIn3dVblank())
	//		PROGINFO("Changing texture or texture palette mappings outside of 3d vblank\n");
		gpu3D->NDS_3D_VramReconfigureSignal();
	}

	//-------------------------------
	//set up arm9 mirrorings
	//these are probably not entirely accurate. more study will be necessary.
	//in general, we find that it is not uncommon at all for games to accidentally do this.
	//
	//being able to easily do these experiments was one of the primary motivations for this remake of the vram mapping system

	//see the "unexpected mirroring" comments above for some more mirroring
	//so far "unexpected mirrorings" are tested by combining these games:
	//despereaux - storybook subtitles
	//NSMB - world map sub screen
	//drill spirits EU - mission select (just for control purposes, as it doesnt use H or I)
	//...
	//note that the "unexpected mirroring" items above may at some point rely on being executed in a certain order.
	//(sequentially A..I)

	const int types[] = {VRAM_PAGE_ABG,VRAM_PAGE_BBG,VRAM_PAGE_AOBJ,VRAM_PAGE_BOBJ};
	const int sizes[] = {32,8,16,8};
	for(int t=0;t<4;t++)
	{
		//the idea here is to pad out the mirrored space with copies of the mappable area,
		//without respect to what is mapped within that mappable area.
		//we hope that this is correct in all cases
		//required for driller spirits in mission select (mapping is simple A,B,C,D to each purpose)
		const int size = sizes[t];
		const int mask = size-1;
		const int type = types[t];
		for(int i=size;i<128;i++)
		{
			const int page = type + i;
			vram_arm9_map[page] = vram_arm9_map[type+(i&mask)];
		}

		//attempt #1: screen corruption in drill spirits EU
		//it seems like these shouldnt pad out 128K banks (space beyond those should have remained unmapped)
		//int mirrorMask = -1;
		//int type = types[t];
		////if(type==VRAM_PAGE_BOBJ) continue;
		//if(type==VRAM_PAGE_AOBJ) continue;
		//for(int i=0;i<128;i++)
		//{
		//	int page = type + i;
		//	if(vram_arm9_map[page] == VRAM_PAGE_UNMAPPED)
		//	{
		//		if(i==0) break; //can't mirror anything if theres nothing mapped!
		//		if(mirrorMask == -1)
		//			mirrorMask = i-1;
		//		vram_arm9_map[page] = vram_arm9_map[type+(i&mirrorMask)];
		//	}
		//}
	}

	//-------------------------------
}

//////////////////////////////////////////////////////////////
//end vram
//////////////////////////////////////////////////////////////

// set the MMU_Mem lookups
void SetUp_Lookups()
{

	int p = 0;
	int i = 0;

	// ----- arm9
	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.ARM9_ITCM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.UNUSED_RAM; 
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.MAIN_MEM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.SWIRAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.ARM9_REG;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.ARM9_VMEM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.ARM9_LCD;
	p=i;
	
	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.ARM9_OAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = 0;
	p=i;
	
	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = 0;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.CART_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++)MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM9][i] = MMU.ARM9_BIOS;
	p=i;
	
	// ---- arm7
	p=0;
	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.ARM7_BIOS; 
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM; 
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.MAIN_MEM;
	p=i;

	for(i = p; i < p+8; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.SWIRAM;
	p=i;

	for(i = p; i < p+8; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.ARM7_ERAM;
	p=i;

	for(i = p; i < p+8; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.ARM7_REG;
	p=i;

	for(i = p; i < p+8; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.ARM7_WIRAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.ARM9_LCD;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = NULL;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = NULL;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.CART_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM;
	p=i;

	for(i = p; i < p+16; i++) MMU.MMU_MEM[ARMCPU_ARM7][i] = MMU.UNUSED_RAM;
	p=i;
};

// WRAMCNT: 0 = all 32 KB at the ARM9, 1 = second half ARM9 / first half ARM7, 2 = the other
// way round, 3 = all at the ARM7. A CPU's part repeats over 0x03000000-0x03FFFFFF (ARM7:
// -0x037FFFFF); with none, the ARM7 finds its own WRAM there and the ARM9 nothing.
void MMU_SetWRAMCNT(u8 val)
{
	static const struct { s32 ofs; u32 mask; } bank9[4] = { { 0, 0x7FFF }, { 0x4000, 0x3FFF }, { 0, 0x3FFF }, { -1, 3 } },
	                                           bank7[4] = { { -1, 0xFFFF }, { 0, 0x3FFF }, { 0x4000, 0x3FFF }, { 0, 0x7FFF } };
	val &= 3;
	u8* const mem9 = bank9[val].ofs < 0 ? MMU.UNUSED_RAM : MMU.SWIRAM + bank9[val].ofs;
	u8* const mem7 = bank7[val].ofs < 0 ? MMU.ARM7_ERAM  : MMU.SWIRAM + bank7[val].ofs;
	if (MMU.MMU_MEM[ARMCPU_ARM9][0x30] == mem9 && MMU.MMU_MEM[ARMCPU_ARM7][0x30] == mem7 &&
	    MMU.MMU_MASK[ARMCPU_ARM9][0x30] == bank9[val].mask && MMU.MMU_MASK[ARMCPU_ARM7][0x30] == bank7[val].mask) return;
	for (int i = 0x30; i < 0x40; i++) { MMU.MMU_MEM[ARMCPU_ARM9][i] = mem9; MMU.MMU_MASK[ARMCPU_ARM9][i] = bank9[val].mask; }
	for (int i = 0x30; i < 0x38; i++) { MMU.MMU_MEM[ARMCPU_ARM7][i] = mem7; MMU.MMU_MASK[ARMCPU_ARM7][i] = bank7[val].mask; }
#ifdef DIIS_JIT
	jitWramRemapped();
#endif
}

void MMU_SetDTCM(u32 region, u32 ctrl)
{
	const u32 n = std::max<u32>((region >> 1) & 0x1F, 3);        // 512 << n bytes, 4 KB at least
	const u32 mask  = n >= 23 ? 0 : ~((512u << n) - 1);          // more than 16 KB repeat
	const u32 base  = region & 0x0FFFF000;
	const u32 write = (ctrl & (1u << 16)) ? base : 1;
	const u32 read  = (ctrl & (1u << 17)) ? 1 : write;           // load mode: reads see what is below
	if (MMU.DTCMRegion == write && MMU.DTCMReadRegion == read && MMU.DTCMMask == mask) return;
	MMU.DTCMRegion = write;
	MMU.DTCMReadRegion = read;
	MMU.DTCMMask = mask;
	MMU.DTCMOdd = write != read || (write != 1 && mask != ~0x3FFFu);
#ifdef DIIS_JIT
	// A moved TCM window silently changes which guest bytes back every cached
	// ARM9 block -- drop the lot.
	jitCacheArm9.flushCache();
#endif
}

void MMU_AfterStateLoad()
{
	const armcp15_t* cp = (const armcp15_t*)NDS_ARM9.coproc[15];
	const u32 base = cp->DTCMRegion & 0x0FFFF000;
	const u32 saved = MMU.DTCMRegion;
	MMU.DTCMMask = 0;                                               // (force the update)
	// A game that never placed the window runs with MMU_Reset()'s, which cp15 doesn't show.
	// (States of builds before 2026-12-19 have no size bits: 16 KB.)
	if (saved == base || saved == 1) MMU_SetDTCM((cp->DTCMRegion & 0x3E) ? cp->DTCMRegion : cp->DTCMRegion | 0xA, cp->ctrl);
	else MMU_SetDTCM(saved | 0xA, 1u << 16);
	MMU_SetWRAMCNT(T1ReadByte(MMU.ARM9_REG, 0x247));
}

void MMU_Init(){

	//LOG("MMU init\n");

	memset(&MMU, 0, sizeof(MMU_struct));

	// allocate the mem here !
	if (MMU.MMU_Alloc() < 0){
		exit(1); // ran out of mem!!!!
	}
	
	SetUp_Lookups();

	MMU.CART_ROM = MMU.UNUSED_RAM;

    for(int i = 0x80; i<0xA0; ++i){
		MMU_struct::MMU_MEM[0][i] = MMU.CART_ROM;
		MMU_struct::MMU_MEM[1][i] = MMU.CART_ROM;
    }

	//MMU.DTCMRegion = 0x027C0000;
	//even though apps may change dtcm immediately upon startup, this is the correct hardware starting value:
	MMU.DTCMRegion = MMU.DTCMReadRegion = 0x08000000;
	MMU.DTCMMask = ~0x3FFFu;
	MMU.ITCMRegion = 0x00000000;
	
	IPC_FIFOinit(ARMCPU_ARM9);
	IPC_FIFOinit(ARMCPU_ARM7);
	GFX_PIPEclear();
	GFX_FIFOclear();
	DISP_FIFOinit();
	new(&MMU_new) MMU_struct_new;	

	mc_init(&MMU.fw, MC_TYPE_FLASH);  /* init fw device */
	mc_alloc(&MMU.fw, NDS_FW_SIZE_V1);
	MMU.fw.fp = NULL;

	// Init Backup Memory device, this should really be done when the rom is loaded
	//mc_init(&MMU.bupmem, MC_TYPE_AUTODETECT);
	//mc_alloc(&MMU.bupmem, 1);
	//MMU.bupmem.fp = NULL;
	rtcInit();
	addonsInit();
	if(Mic_Init() == FALSE)
		INFO("Microphone init failed.\n");
	else
		INFO("Microphone successfully inited.\n");
} 

void MMU_DeInit(void) {
	LOG("MMU deinit\n");
	if (MMU.fw.fp)
		fclose(MMU.fw.fp);
	mc_free(&MMU.fw);      
	//if (MMU.bupmem.fp)
	//	fclose(MMU.bupmem.fp);
	//mc_free(&MMU.bupmem);

	MMU.MMU_Free(); // delete the massive amount of mem we needed

	addonsClose();
	Mic_DeInit();
}

//Card rom & ram

u32 rom_mask = 0;

void MMU_Reset()
{
	memset(MMU.ARM9_DTCM, 0, 0x4000);
	memset(MMU.ARM9_ITCM, 0, 0x8000);
	memset(MMU.ARM9_LCD,  0, sizeof(MMU.ARM9_LCD));
	memset(MMU.ARM9_OAM,  0, sizeof(MMU.ARM9_OAM));
	memset(MMU.ARM9_REG,  0, 0x40000);
	memset(MMU.ARM9_VMEM, 0, 0x800);
	memset(MMU.MAIN_MEM,  0, 0x400000);

	memset(MMU.blank_memory,  0, sizeof(MMU.blank_memory));
	
	memset(MMU.ARM7_ERAM,     0, sizeof(MMU.ARM7_ERAM));
	memset(MMU.ARM7_REG,      0, sizeof(MMU.ARM7_REG));
	memset(MMU.ARM7_WIRAM,	  0, sizeof(MMU.ARM7_WIRAM));
	memset(MMU.SWIRAM,	  0, sizeof(MMU.SWIRAM));

	// roadmap #20 (GBA compat), §12.3 step 3: keep the GBA backing buffers
	// reset-safe (no stale bytes across a soft reset) even though nothing
	// reads/writes them yet -- see MMU.h.
	memset(MMU.GBA_BIOS,      0, sizeof(MMU.GBA_BIOS));
	memset(MMU.GBA_EWRAM,     0, sizeof(MMU.GBA_EWRAM));
	memset(MMU.GBA_IWRAM,     0, sizeof(MMU.GBA_IWRAM));
	memset(MMU.GBA_PALETTE,   0, sizeof(MMU.GBA_PALETTE));
	memset(MMU.GBA_VRAM,      0, sizeof(MMU.GBA_VRAM));
	memset(MMU.GBA_OAM,       0, sizeof(MMU.GBA_OAM));
	memset(MMU.GBA_IOREG,     0, sizeof(MMU.GBA_IOREG));
	// KEYINPUT (0x04000130) is active-low: real hardware idles at 0x03FF
	// (nothing pressed). The keypad peripheral itself isn't implemented
	// yet (§4.3 step 1), so nothing else drives this register -- leaving
	// it zeroed would read back as "every button held", not "no BIOS/
	// keypad ever ran yet". Preset the idle value so untouched reads are
	// at least not actively wrong ahead of real keypad wiring.
	T1WriteWord(MMU.GBA_IOREG, 0x130, 0x03FF);
	// what the BIOS leaves behind: forced blank, identity matrices, sound bias, serial port in GPIO mode, POSTFLG
	T1WriteWord(MMU.GBA_IOREG, 0x000, 0x0080);
	T1WriteWord(MMU.GBA_IOREG, 0x020, 0x0100); T1WriteWord(MMU.GBA_IOREG, 0x026, 0x0100);
	T1WriteWord(MMU.GBA_IOREG, 0x030, 0x0100); T1WriteWord(MMU.GBA_IOREG, 0x036, 0x0100);
	T1WriteWord(MMU.GBA_IOREG, 0x088, 0x0200);
	T1WriteWord(MMU.GBA_IOREG, 0x134, 0x8000);
	T1WriteWord(MMU.GBA_IOREG, 0x300, 0x0001);
	gbaWaitcntReset(); // §4.3 item 4: WAITCNT-driven cartridge bus timing

	IPC_FIFOinit(ARMCPU_ARM9);
	IPC_FIFOinit(ARMCPU_ARM7);
	GFX_PIPEclear();
	GFX_FIFOclear();
	DISP_FIFOinit();
	
	MMU.DTCMRegion = MMU.DTCMReadRegion = 0x027C0000;
	MMU.DTCMMask = ~0x3FFFu;
	MMU.DTCMOdd = 0;
	MMU.ITCMRegion = 0x00000000;
	// The BIOS hands the shared WRAM to the ARM7 before it starts the game (whose ARM7
	// binary is usually loaded there).
	T1WriteByte(MMU.ARM9_REG, 0x247, 3);
	T1WriteByte(MMU.ARM7_REG, 0x241, 3);
	MMU_SetWRAMCNT(3);
	
	memset(MMU.timer,         0, sizeof(u16) * 2 * 4);
	memset(MMU.timerMODE,     0, sizeof(s32) * 2 * 4);
	memset(MMU.timerON,       0, sizeof(u32) * 2 * 4);
	memset(MMU.timerRUN,      0, sizeof(u32) * 2 * 4);
	memset(MMU.timerReload,   0, sizeof(u16) * 2 * 4);
	
	memset(MMU.reg_IME,       0, sizeof(u32) * 2);
	memset(MMU.reg_IE,        0, sizeof(u32) * 2);
	memset(MMU.reg_IF,        0, sizeof(u32) * 2);
	
	memset(MMU.dscard,        0, sizeof(nds_dscard) * 2);

	MMU.divRunning = 0;
	MMU.divResult = 0;
	MMU.divMod = 0;
	MMU.divCnt = 0;
	MMU.divCycles = 0;

	MMU.sqrtRunning = 0;
	MMU.sqrtResult = 0;
	MMU.sqrtCnt = 0;
	MMU.sqrtCycles = 0;

	MMU.SPI_CNT = 0;
	MMU.AUX_SPI_CNT = 0;

	// Enable the sound speakers
	T1WriteWord(MMU.ARM7_REG, 0x304, 0x0001);
	
	MainScreen.offset = 0;
	SubScreen.offset  = 192;
	
	MMU_VRAM_unmap_all();

	MMU.powerMan_CntReg = 0x00;
	MMU.powerMan_CntRegWritten = FALSE;
	MMU.powerMan_Reg[0] = 0x0B;
	MMU.powerMan_Reg[1] = 0x00;
	MMU.powerMan_Reg[2] = 0x01;
	MMU.powerMan_Reg[3] = 0x00;

	rtcInit();
	partie = 1;
	addonsReset();
	Mic_Reset();
	MMU.gfx3dCycles = 0;

	memset(MMU.dscard[ARMCPU_ARM9].command, 0, 8);
	MMU.dscard[ARMCPU_ARM9].address = 0;
	MMU.dscard[ARMCPU_ARM9].transfer_count = 0;
	MMU.dscard[ARMCPU_ARM9].mode = CardMode_Normal;

	memset(MMU.dscard[ARMCPU_ARM7].command, 0, 8);
	MMU.dscard[ARMCPU_ARM7].address = 0;
	MMU.dscard[ARMCPU_ARM7].transfer_count = 0;
	MMU.dscard[ARMCPU_ARM7].mode = CardMode_Normal;

	//HACK!!!
	//until we improve all our session tracking stuff, we need to save the backup memory filename
	MMU_new.backupDevice.close_rom();	// (a save still pending would go with the object)
	std::string bleh = MMU_new.backupDevice.filename;
	reconstruct(&MMU_new);	// destroy it first: a bare placement new leaked the backup memory every reset / state load
	MMU_new.backupDevice.load_rom(bleh.c_str());

	MMU_timing.arm7codeFetch.Reset();
	MMU_timing.arm7dataFetch.Reset();
	MMU_timing.arm9codeFetch.Reset();
	MMU_timing.arm9dataFetch.Reset();
	MMU_timing.arm9codeCache.Reset();
	MMU_timing.arm9dataCache.Reset();

#ifdef DIIS_JIT
	// P4: the memsets above (MAIN_MEM/ARM7_ERAM/SWIRAM) are raw buffer clears,
	// not _MMU_write* calls -- they bypass every SMC hook. Called on every ROM
	// (re)load via NDS_Reset(), so any block compiled against the previous
	// ROM/session's memory contents must not survive into the new one.
	jitFlushAllCaches();
#endif
}

void MMU_setRom(u8 * rom, u32 mask)
{
	MMU.CART_ROM = rom;
	MMU.CART_ROM_MASK = mask;
	
	for(u32 i = 0x80; i<0xA0; ++i)
	{
		MMU_struct::MMU_MEM[0][i] = rom;
		MMU_struct::MMU_MEM[1][i] = rom;
		MMU_struct::MMU_MASK[0][i] = mask;
		MMU_struct::MMU_MASK[1][i] = mask;
	}
	rom_mask = mask;
}

void MMU_unsetRom()
{
	MMU.CART_ROM=MMU.UNUSED_RAM;
	
	for(u32 i = 0x80; i<0xA0; ++i)
	{
		MMU_struct::MMU_MEM[0][i] = MMU.UNUSED_RAM;
		MMU_struct::MMU_MEM[1][i] = MMU.UNUSED_RAM;
		MMU_struct::MMU_MASK[0][i] = ROM_MASK;
		MMU_struct::MMU_MASK[1][i] = ROM_MASK;
	}
	rom_mask = ROM_MASK;
}

static void execsqrt() {
	u32 ret;
	u16 cnt = T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B0);

	if (cnt&1) { 
		u64 v = T1ReadQuad(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B8);
		ret = (u32)isqrt(v);
	} else {
		u32 v = T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B8);
		ret = (u32)isqrt(v);
	}
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B4, ret);   // at once, as in execdiv()
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B0, cnt | 0x8000);

	MMU.sqrtCycles = nds_timer + 26;
	MMU.sqrtResult = ret;
	MMU.sqrtCnt = (cnt & 0x7FFF);
	MMU.sqrtRunning = TRUE;
	NDS_RescheduleEvents();   // a new sequencer event (NDSSystem.cpp Sequencer::othersNext)
}

static void execdiv() {
	u16 cnt = T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x280);
	s64 num,den;
	s64 res,mod;

	switch(cnt&3)
	{
	case 0:	// 32/32
		num = (s64) (s32) T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x290);
		den = (s64) (s32) T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x298);
		MMU.divCycles = nds_timer + 36;
		break;
	case 1:	// 64/32
	case 3: //gbatek says this is same as mode 1
		num = (s64) T1ReadQuad(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x290);
		den = (s64) (s32) T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x298);
		MMU.divCycles = nds_timer + 68;
		break;
	case 2:	// 64/64
	default:
		num = (s64) T1ReadQuad(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x290);
		den = (s64) T1ReadQuad(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x298);
		MMU.divCycles = nds_timer + 68;
		break;
	}

	// GBATEK/melonDS: the error bit tracks the full 64-bit DENOM, whatever the
	// mode; a zero divisor gives +-1 and REM = NUMER (32/32: the quotient's high
	// word is the inverted sign of the low one); MIN / -1 gives MIN, REM 0.
	const bool den64Zero = T1ReadQuad(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x298) == 0;
	if(den==0)
	{
		res = ((num < 0) ? 1 : -1);
		if ((cnt&3) == 0) res = (s64)(u32)res | ((num < 0) ? (s64)0xFFFFFFFF00000000ULL : 0);
		mod = num;
	}
	else if (den == -1 && num == (((cnt&3) == 0) ? (s64)(s32)0x80000000 : (s64)0x8000000000000000ULL))
	{
		res = ((cnt&3) == 0) ? (s64)0x80000000 : num;
		mod = 0;
	}
	else
	{
		res = num / den;
		mod = num % den;
	}
	if (den64Zero) cnt |= 0x4000;
	else           cnt &= 0x3FFF;
	cnt &= 0x7FFF;

	DIVLOG("DIV %08X%08X / %08X%08X = %08X%08X\r\n", (u32)(num>>32), (u32)num, 
							(u32)(den>>32), (u32)den, 
							(u32)(res>>32), (u32)res);

	// The result can be read at once, only the busy bit waits for the event. Compiled code runs on to the end
	// of its dispatch before the event comes, so a game that counts the cycles instead of asking for the busy
	// bit would find nothing there yet (GTA Chinatown Wars: no traffic, no pedestrians).
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2A0, (u32)res);
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2A4, (u32)(res >> 32));
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2A8, (u32)mod);
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2AC, (u32)(mod >> 32));
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x280, ((cnt & 0xBFFF) | 0x8000));

	MMU.divResult = res;
	MMU.divMod = mod;
	MMU.divCnt = (cnt & 0x7FFF);
	MMU.divRunning = TRUE;
	NDS_RescheduleEvents();
}

// TODO: 
// NAND flash support (used in Made in Ore/WarioWare D.I.Y.)
template<int PROCNUM>
void FASTCALL MMU_writeToGCControl(u32 val)
{
	const int TEST_PROCNUM = PROCNUM;
	nds_dscard& card = MMU.dscard[TEST_PROCNUM];

	if(!(val & 0x80000000))
	{
		card.address = 0;
		card.transfer_count = 0;

		val &= 0x7F7FFFFF;
		T1WriteLong(MMU.MMU_MEM[TEST_PROCNUM][0x40], 0x1A4, val);
		return;
	}

	memcpy(&card.command[0], &MMU.MMU_MEM[TEST_PROCNUM][0x40][0x1A8], 8);

	switch (card.mode)
	{
	case CardMode_Normal: 
		break;

	case CardMode_KEY1:
		{
			// TODO
			INFO("Cartridge: KEY1 mode unsupported.\n");

			card.address = 0;
			card.transfer_count = 0;

			val &= 0x7F7FFFFF;
			T1WriteLong(MMU.MMU_MEM[TEST_PROCNUM][0x40], 0x1A4, val);
			return;
		}
		break;
	case CardMode_KEY2:
		INFO("Cartridge: KEY2 mode unsupported.\n");
		break;
	}

	switch(card.command[0])
	{
		// Dummy
		case 0x9F:
			card.address = 0;
			card.transfer_count = 0x800;
			break;

		// Nand Init
		case 0x94:
			card.address = 0;
			card.transfer_count = 0x80;
			break;

		// Nand Error?
		case 0xD6:
			card.address = 0;
			card.transfer_count = 1;
			break;
		// Nand Write?
		//case 0x8B:
		case 0x85:
			card.address = 0;
			card.transfer_count = 0x80;
			break;

		// Data read
		case 0x00:
		case 0xB7:
			card.address = 	(card.command[1] << 24) | (card.command[2] << 16) | (card.command[3] << 8) | card.command[4];
			card.transfer_count = 0x80;
			break;

		// Get ROM chip ID
		case 0x90:
		case 0xB8:
			card.address = 0;
			card.transfer_count = 1;
			break;

		// Switch to KEY1 mode
		case 0x3C:
			card.address = 0;
			card.transfer_count = 0;
			card.mode = CardMode_KEY1;
			break;


		// --- Ninja SD commands -------------------------------------

		// NJSD init/reset
		case 0x20:
			card.address = 0;
			card.transfer_count = 0;
			break;

		// NJSD_sendCLK()
		case 0xE0:
			card.address = 0;
			card.transfer_count = 0;
			NDS_makeIrq(PROCNUM, 20);
			break;

		// NJSD_sendCMDN() / NJSD_sendCMDR()
		case 0xF0:
		case 0xF1:
			switch (card.command[2])
			{
			// GO_IDLE_STATE
			case 0x40:
				card.address = 0;
				card.transfer_count = 0;
				NDS_makeIrq(PROCNUM, 20);
				break;

			case 0x42:  // ALL_SEND_CID
			case 0x43:  // SEND_RELATIVE_ADDR
			case 0x47:  // SELECT_CARD
			case 0x49:  // SEND_CSD
			case 0x4D:
			case 0x77:  // APP_CMD
			case 0x69:  // SD_APP_OP_COND
				card.address = 0;
				card.transfer_count = 6;
				NDS_makeIrq(PROCNUM, 20);
				break;

			// SET_BLOCKLEN
			case 0x50:
				card.address = 0;
				card.transfer_count = 6;
				card.blocklen = card.command[6] | (card.command[5] << 8) | (card.command[4] << 16) | (card.command[3] << 24);
				NDS_makeIrq(PROCNUM, 20);
				break;

			// READ_SINGLE_BLOCK
			case 0x51:
				card.address = card.command[6] | (card.command[5] << 8) | (card.command[4] << 16) | (card.command[3] << 24);
				card.transfer_count = (card.blocklen + 3) >> 2;
				NDS_makeIrq(PROCNUM, 20);
				break;
			}
			break;

		// --- Ninja SD commands end ---------------------------------


		default:
			INFO("WRITE CARD command: %02X%02X%02X%02X%02X%02X%02X%02X\t", 
				card.command[0], card.command[1], card.command[2], card.command[3],
				card.command[4], card.command[5], card.command[6], card.command[7]);
			INFO("FROM: %08X\n", (PROCNUM ? NDS_ARM7:NDS_ARM9).instruct_adr);

			card.address = 0;
			card.transfer_count = 0;
			break;
	}

	if(card.transfer_count == 0)
	{
		val &= 0x7F7FFFFF;
		T1WriteLong(MMU.MMU_MEM[TEST_PROCNUM][0x40], 0x1A4, val);
		return;
	}
	
    val |= 0x00800000;
    T1WriteLong(MMU.MMU_MEM[TEST_PROCNUM][0x40], 0x1A4, val);
						
	// Launch DMA if start flag was set to "DS Cart"
	//printf("triggering card dma\n");
	triggerDma(EDMAMode_Card);
}



template<int PROCNUM>
u32 MMU_readFromGC()
{
	const int TEST_PROCNUM = PROCNUM;

	nds_dscard& card = MMU.dscard[TEST_PROCNUM];
	u32 val = 0;

	if(card.transfer_count == 0)
		return 0;

	switch(card.command[0])
	{
		// Dummy
		case 0x9F:
			val = 0xFFFFFFFF;
			break;

		// Nand Init?
		case 0x94:
			val = 0; //Unsure what to return here so return 0 for now
			break;

		// Nand Status?
		case 0xD6:
			//0x80 == busy
			val = 0x20; //0x20 == ready
			break;

		//case 0x8B:
		case 0x85:
			val = 0; //Unsure what to return here so return 0 for now
			break;

		// Data read
		case 0x00:
		case 0xB7:
			{
				// TODO: prevent read if the address is out of range
				// Make sure any reads below 0x8000 redirect to 0x8000+(adr&0x1FF) as on real cart
				if((card.command[0] == 0xB7) && (card.address < 0x8000))
				{
					INFO("Read below 0x8000 (0x%04X) from: ARM%s %08X\n",
						card.address, (PROCNUM ? "7":"9"), (TEST_PROCNUM ? NDS_ARM7:NDS_ARM9).instruct_adr);

					card.address = (0x8000 + (card.address&0x1FF));
				}
				//val = T1ReadLong(MMU.CART_ROM, card.address & MMU.CART_ROM_MASK);
				// VMemory
				val = T1ReadLong(MMU_CART_ROM(card.address & MMU.CART_ROM_MASK), 0);
			}
			break;

		// Get ROM chip ID
		case 0x90:
		case 0xB8:
			{
				// Note: the BIOS stores the chip ID in main memory
				// Most games continuously compare the chip ID with
				// the value in memory, probably to know if the card
				// was removed.
				// As DeSmuME boots directly from the game, the chip
				// ID in main mem is zero and this value needs to be
				// zero too.
				val = 0x00000000;
			}
			break;

		// Switch to KEY1 mode
		case 0x3C:
			val = 0xFFFFFFFF;
			break;

		// --- Ninja SD commands -------------------------------------

		// NJSD_sendCMDN() / NJSD_sendCMDR()
		case 0xF0:
		case 0xF1:
			switch (card.command[2])
			{
			// ALL_SEND_CID
			case 0x42:
				if (card.transfer_count == 2) val = 0x44534A4E;
				else val = 0x00000000;

			// SEND_RELATIVE_ADDR
			case 0x43:
			case 0x47:
			case 0x49:
			case 0x50:
				val = 0x00000000;
				break;

			case 0x4D:
				if (card.transfer_count == 2) val = 0x09000000;
				else val = 0x00000000;
				break;

			// APP_CMD
			case 0x77:
				if (card.transfer_count == 2) val = 0x00000037;
				else val = 0x00000000;
				break;

			// SD_APP_OP_COND
			case 0x69:
				if (card.transfer_count == 2) val = 0x00008000;
				else val = 0x00000000;
				break;

			// READ_SINGLE_BLOCK
			case 0x51:
				val = 0x00000000;
				break;
			}
			break;

		// --- Ninja SD commands end ---------------------------------

		default:
			INFO("READ CARD command: %02X%02X%02X%02X%02X%02X%02X%02X\t", 
					card.command[0], card.command[1], card.command[2], card.command[3],
					card.command[4], card.command[5], card.command[6], card.command[7]);
			INFO("FROM: %08X\n", (TEST_PROCNUM ? NDS_ARM7:NDS_ARM9).instruct_adr);
			break;

	}

	card.address += 4;	// increment address

	card.transfer_count--;	// update transfer counter
	if(card.transfer_count) // if transfer is not ended
		return val;	// return data

	// transfer is done
	T1WriteLong(MMU.MMU_MEM[TEST_PROCNUM][0x40], 0x1A4, 
	T1ReadLong(MMU.MMU_MEM[TEST_PROCNUM][0x40], 0x1A4) & 0x7F7FFFFF);

	// if needed, throw irq for the end of transfer
	if(MMU.AUX_SPI_CNT & 0x4000)
		NDS_makeIrq(TEST_PROCNUM, IRQ_BIT_GC_TRANSFER_COMPLETE);

	return val;
}

// MMU_readFromGC's common case, inline: a data-read word (command 0x00, or 0xB7 at or above
// 0x8000) that does not end the transfer and lies in MMU_CART_ROM()'s current streaming
// window. Same data, address and counter update. The last word of a transfer (ROMCTRL
// busy/ready clear, transfer-complete IRQ), window misses and every other command take
// MMU_readFromGC().
template<int PROCNUM>
static FORCEINLINE u32 MMU_readFromGCFast()
{
	nds_dscard& card = MMU.dscard[PROCNUM];
	const u8 cmd = card.command[0];
	if (card.transfer_count > 1 && (cmd == 0x00 || (cmd == 0xB7 && card.address >= 0x8000)))
	{
		u8* const p = MMU_CART_ROM_window(card.address & MMU.CART_ROM_MASK);
		if (p)
		{
			card.address += 4;
			card.transfer_count--;
			return T1ReadLong(p, 0);
		}
	}
	return MMU_readFromGC<PROCNUM>();
}

//does some validation on the game's choice of IF value, correcting it if necessary
static void validateIF_arm9()
{
	RTD(const u32 rtdBefore = MMU.reg_IF[ARMCPU_ARM9];)
	//according to gbatek, these flags are forced on until the condition is removed.
	//no proof of this though...
	if(MMU_new.gxstat.gxfifo_irq == 1)
		if(gxFIFO.size <= 127) 
			MMU.reg_IF[ARMCPU_ARM9] |= (1<<21);
		else MMU.reg_IF[ARMCPU_ARM9] &= ~(1<<21);
	else if(MMU_new.gxstat.gxfifo_irq == 2)
		if(gxFIFO.size == 0) 
			MMU.reg_IF[ARMCPU_ARM9] |= (1<<21);
		else  MMU.reg_IF[ARMCPU_ARM9] &= ~(1<<21);
	else if(MMU_new.gxstat.gxfifo_irq == 0) MMU.reg_IF[ARMCPU_ARM9] &= ~(1<<21);
	RTD(rtdIfSync(ARMCPU_ARM9, rtdBefore, MMU.reg_IF[ARMCPU_ARM9]);)
}
/*
// Potential update:
template<int PROCNUM> static void REG_IF_WriteByte(u32 addr, u8 val)
{
	//the following bits are generated from logic and should not be affected here
	//Bit 21    NDS9 only: Geometry Command FIFO
	//arm9: IF &= ~0x00200000;
	//arm7: IF &= ~0x00000000;
	//UPDATE IN setIF() ALSO!!!!!!!!!!!!!!!!
	//UPDATE IN mmu_loadstate ALSO!!!!!!!!!!!!
	if (addr==2) {
		if(PROCNUM==ARMCPU_ARM9)
			val &= ~0x20;
		else
			val &= ~0x00;
	}

	//ZERO 01-dec-2010 : I am no longer sure this approach is correct.. it proved to be wrong for IPC fifo.......
	//it seems as if IF bits should always be cached (only the user can clear them)
	
	MMU.reg_IF_bits[PROCNUM] &= (~(((u32)val)<<(addr<<3)));
	NDS_Reschedule();
}

template<int PROCNUM> static void REG_IF_WriteWord(u32 addr,u16 val)
{
	REG_IF_WriteByte<PROCNUM>(addr,val&0xFF);
	REG_IF_WriteByte<PROCNUM>(addr+1,(val>>8)&0xFF);
}

template<int PROCNUM> static void REG_IF_WriteLong(u32 val)
{
	REG_IF_WriteByte<PROCNUM>(0,val&0xFF);
	REG_IF_WriteByte<PROCNUM>(1,(val>>8)&0xFF);
	REG_IF_WriteByte<PROCNUM>(2,(val>>16)&0xFF);
	REG_IF_WriteByte<PROCNUM>(3,(val>>24)&0xFF);
}

template<int PROCNUM>
u32 MMU_struct::gen_IF()
{
	u32 IF = reg_IF_bits[PROCNUM];

	if(PROCNUM==ARMCPU_ARM9)
	{
		//according to gbatek, these flags are forced on until the condition is removed.
		//no proof of this though...
		switch(MMU_new.gxstat.gxfifo_irq)
		{
		case 0: //never
			break;
		case 1: //less than half full
			if(MMU_new.gxstat.fifo_low) 
				IF |= IRQ_MASK_ARM9_GXFIFO;
			break;
		case 2: //empty
			if(MMU_new.gxstat.fifo_empty) 
				IF |= IRQ_MASK_ARM9_GXFIFO;
			break;
		case 3: //reserved/unknown
			break;
		}
	}

	return IF;
}

static void writereg_DISP3DCNT(const int size, const u32 adr, const u32 val)
{
	//UGH. rewrite this shite to use individual values and reconstruct the return value instead of packing things in this !@#)ing register
	
	//nanostray2 cutscene will test this vs old desmumes by using some kind of 32bit access for setting up this reg for cutscenes
	switch(size)
	{
	case 8:
		switch(adr)
		{
		case REG_DISPA_DISP3DCNT: 
			MMU.reg_DISP3DCNT_bits &= 0xFFFFFF00;
			MMU.reg_DISP3DCNT_bits |= val;
			gfx3d_Control(MMU.reg_DISP3DCNT_bits);
			break;
		case REG_DISPA_DISP3DCNT+1:
			{
				u32 myval = (val & ~0x30) | (~val & ((MMU.reg_DISP3DCNT_bits>>8) & 0x30)); // bits 12,13 are ack bits
				myval &= 0x7F; //top bit isnt connected
				MMU.reg_DISP3DCNT_bits = MMU.reg_DISP3DCNT_bits&0xFFFF00FF;
				MMU.reg_DISP3DCNT_bits |= (myval<<8);
				gfx3d_Control(MMU.reg_DISP3DCNT_bits);
			}
			break;
		}
		break;
	case 16:
	case 32:
		writereg_DISP3DCNT(8,adr,val&0xFF);
		writereg_DISP3DCNT(8,adr+1,(val>>8)&0xFF);
		break;
	}
}

static u32 readreg_DISP3DCNT(const int size, const u32 adr)
{
	//UGH. rewrite this shite to use individual values and reconstruct the return value instead of packing things in this !@#)ing register
	switch(size)
	{
	case 8:
		switch(adr)
		{
		case REG_DISPA_DISP3DCNT: 
			return MMU.reg_DISP3DCNT_bits & 0xFF;
		case REG_DISPA_DISP3DCNT+1:
			return ((MMU.reg_DISP3DCNT_bits)>>8)& 0xFF;
		}
		break;
	case 16:
	case 32:
		return readreg_DISP3DCNT(8,adr)|(readreg_DISP3DCNT(8,adr+1)<<8);
	}
	assert(false);
	return 0;
}


static u32 readreg_POWCNT1(const int size, const u32 adr) { 
	switch(size)
	{
	case 8:
		switch(adr)
		{
			case REG_POWCNT1: {
				u8 ret = 0;		
				ret |= nds.power1.lcd?BIT(0):0;
				ret |= nds.power1.gpuMain?BIT(1):0;
				ret |= nds.power1.gfx3d_render?BIT(2):0;
				ret |= nds.power1.gfx3d_geometry?BIT(3):0;
				return ret;
			}
			case REG_POWCNT1+1: {
				u8 ret = 0;
				ret |= nds.power1.gpuSub?BIT(1):0;
				ret |= nds.power1.dispswap?BIT(7):0;
				return ret;
			}
			default:
				return 0;		
		}
	case 16:
	case 32:
		return readreg_POWCNT1(8,adr)|(readreg_POWCNT1(8,adr+1)<<8);
	}
	assert(false);
	return 0;
}
static void writereg_POWCNT1(const int size, const u32 adr, const u32 val) { 
	switch(size)
	{
	case 8:
		switch(adr)
		{
		case REG_POWCNT1:
			nds.power1.lcd = BIT0(val);
			nds.power1.gpuMain = BIT1(val);
			nds.power1.gfx3d_render = BIT2(val);
			nds.power1.gfx3d_geometry = BIT3(val);
			break;
		case REG_POWCNT1+1:
			nds.power1.gpuSub = BIT1(val);
			nds.power1.dispswap = BIT7(val);
			if(nds.power1.dispswap)
			{
				//printf("Main core on top (vcount=%d)\n",nds.VCount);
				MainScreen.offset = 0;
				SubScreen.offset = 192;
			}
			else
			{
				//printf("Main core on bottom (vcount=%d)\n",nds.VCount);
				MainScreen.offset = 192;
				SubScreen.offset = 0;
			}	
			break;
		}
		break;
	case 16:
	case 32:
		writereg_POWCNT1(8,adr,val&0xFF);
		writereg_POWCNT1(8,adr+1,(val>>8)&0xFF);
		break;
	}
}
//*/
static INLINE void MMU_IPCSync(u8 proc, u32 val)
{
	//INFO("IPC%s sync 0x%04X (0x%02X|%02X)\n", proc?"7":"9", val, val >> 8, val & 0xFF);
	u32 sync_l = T1ReadLong(MMU.MMU_MEM[proc][0x40], 0x180) & 0xFFFF;
	u32 sync_r = T1ReadLong(MMU.MMU_MEM[proc^1][0x40], 0x180) & 0xFFFF;

	sync_l = ( sync_l & 0x000F ) | ( val & 0x0F00 );
	sync_r = ( sync_r & 0x6F00 ) | ( (val >> 8) & 0x000F );

	sync_l |= val & 0x6000;

	T1WriteLong(MMU.MMU_MEM[proc][0x40], 0x180, sync_l);
	T1WriteLong(MMU.MMU_MEM[proc^1][0x40], 0x180, sync_r);

	if ((sync_l & IPCSYNC_IRQ_SEND) && (sync_r & IPCSYNC_IRQ_RECV))
		NDS_makeIrq(proc^1, IRQ_BIT_IPCSYNC);

	NDS_Reschedule();
}

static INLINE u16 read_timer(int proc, int timerIndex)
{
	//chained timers are always up to date
	if(MMU.timerMODE[proc][timerIndex] == 0xFFFF)
		return MMU.timer[proc][timerIndex];

	//sometimes a timer will be read when it is not enabled.
	//we should have the value cached
	if(!MMU.timerON[proc][timerIndex])
		return MMU.timer[proc][timerIndex];

	//for unchained timers, we do not keep the timer up to date. its value will need to be calculated here
	s32 diff = (s32)(nds.timerCycle[proc][timerIndex] - nds_timer);
	// (no assert: a read between the overflow time and its pending event lands here)
	if(diff<0) 
		printf("NEW EMULOOP BAD NEWS PLEASE REPORT: TIME READ DIFF < 0 (%d) (%d) (%d)\n",diff,timerIndex,MMU.timerMODE[proc][timerIndex]);
	
	s32 units = diff / (1<<MMU.timerMODE[proc][timerIndex]);
	s32 ret;

	if(units==65536)
		ret = 0; //I'm not sure why this is happening...
		//whichever instruction setup this counter should advance nds_timer (I think?) and the division should truncate down to 65535 immediately
	else if(units>65536) {
		printf("NEW EMULOOP BAD NEWS PLEASE REPORT: UNITS %d:%d = %d\n",proc,timerIndex,units);
		ret = 0;
	}
	else ret = 65535 - units;

	RTD(rtdTimerRead(proc, timerIndex, (u32)ret);)
	return ret;
}

static INLINE void write_timer(int proc, int timerIndex, u16 val)
{
#if 0
	int mask		= ((val&0x80)>>7) << timerIndex;
	MMU.CheckTimers = (MMU.CheckTimers & (~mask)) | mask;
#endif

	if(val&0x80)
		MMU.timer[proc][timerIndex] = MMU.timerReload[proc][timerIndex];
	else
	{
		if(MMU.timerON[proc][timerIndex])
			//read the timer value one last time
			MMU.timer[proc][timerIndex] = read_timer(proc,timerIndex);
	}

	MMU.timerON[proc][timerIndex] = val & 0x80;

	switch(val&7)
	{
		case 0 :
			MMU.timerMODE[proc][timerIndex] = 0+1;
			break;
		case 1 :
			MMU.timerMODE[proc][timerIndex] = 6+1;
			break;
		case 2 :
			MMU.timerMODE[proc][timerIndex] = 8+1;
			break;
		case 3 :
			MMU.timerMODE[proc][timerIndex] = 10+1;
			break;
		default :
			MMU.timerMODE[proc][timerIndex] = 0xFFFF;
			break;
	}

	int remain = 65536 - MMU.timerReload[proc][timerIndex];
	nds.timerCycle[proc][timerIndex] = nds_timer + (remain<<MMU.timerMODE[proc][timerIndex]);

	T1WriteWord(MMU.MMU_MEM[proc][0x40], 0x102+timerIndex*4, val);
	RTD(rtdTimerWrite(proc, timerIndex, val, MMU.timerReload[proc][timerIndex]);)
	NDS_RescheduleTimers();
}

// The GXSTAT busy bits of commands still in the FIFO, as on hardware (melonDS counts them too):
// bit 0 for a box / position / vector test, bit 14 for a matrix push / pop. Games poll these for
// the result; without them a poll before the command runs takes the previous one's (HeartGold's
// box tests). The FIFO only grows until its next pop run (gxFifoPops), so each read scans just
// the entries added since.
static u32 gxstatQueuedBusy()
{
	static u32 s_pops, s_size, s_busy;   // s_size entries from the head are scanned
	if(gxFIFO.size == 0) return 0;
	if(gxFifoPops != s_pops) { s_pops = gxFifoPops; s_size = s_busy = 0; }
	u32 i = gxFIFO.head + s_size;
	if(i > HACK_GXIFO_SIZE-1) i -= HACK_GXIFO_SIZE;
	for(; s_size < gxFIFO.size; s_size++)
	{
		const u32 cmd = gxFIFO.cmd[i];
		if(cmd - 0x70 <= 2) s_busy |= BIT(0);
		else if(cmd - 0x11 <= 1) s_busy |= BIT(14);
		if(++i > HACK_GXIFO_SIZE-1) i = 0;
	}
	return s_busy;
}

extern CACHE_ALIGN MatrixStack	mtxStack[4];
u32 TGXSTAT::read32()
{
	u32 ret = 0;

	ret |= gxstatQueuedBusy();
	RTD(if(ret & ~(u32)tb) rtdGxBusy(ret);)

	ret |= tb|(tr<<1);

	int _hack_getMatrixStackLevel(int which);
	
	// stack position always equal zero. possible timings is wrong
	// using in "The Wild West"
	int proj_level = _hack_getMatrixStackLevel(0);
	int mv_level = _hack_getMatrixStackLevel(1);
	ret |= ((proj_level << 13) | (mv_level << 8)); //matrix stack levels //no proof that these are needed yet

	ret |= sb<<14;	//stack busy
	ret |= se<<15;
	ret |= (std::min(gxFIFO.size,(u32)255))<<16;
	if(gxFIFO.size>=255) ret |= BIT(24); //fifo full
	if(gxFIFO.size<128) ret |= BIT(25); //fifo half
	if(gxFIFO.size==0) ret |= BIT(26); //fifo empty
	//determine busy flag.
	//if we're waiting for a flush, we're busy
	if(isSwapBuffers) ret |= BIT(27);
	//if fifo is nonempty, we're busy
	if(gxFIFO.size!=0) ret |= BIT(27);
	
	ret |= ((gxfifo_irq & 0x3) << 30); //user's irq flags

	//printf("vc=%03d Returning gxstat read: %08X\n",nds.VCount,ret);

	//ret = (2 << 8);
	//INFO("gxSTAT 0x%08X (proj %i, pos %i)\n", ret, _hack_getMatrixStackLevel(1), _hack_getMatrixStackLevel(2));
	return ret;
}

void TGXSTAT::write32(const u32 val)
{
	gxfifo_irq = (val>>30)&3;
	// The IRQ is level-triggered: if the selected condition already holds, no GE event may follow
	// to notice it, so raise it here, as hardware does. Once per write at most, and not when it is
	// raised already (an acknowledge while the condition holds re-raises it, validateIF_arm9()).
	if(!(MMU.reg_IF[ARMCPU_ARM9] & (1<<21)) &&
	   ((gxfifo_irq == 1 && gxFIFO.size <= 127) || (gxfifo_irq == 2 && gxFIFO.size == 0)))
	{
		RTD(rtdGxIrq(2);)
		setIF(0, (1<<21));
	}
	if(BIT15(val)) 
	{
		// Writing "1" to Bit15 does reset the Error Flag (Bit15), 
		// and additionally resets the Projection Stack Pointer (Bit13) and (as melonDS) the texture one
		mtxStack[0].position = 0;
		mtxStack[3].position = 0;
		se = 0; //clear stack error flag
	}
	//printf("gxstat write: %08X while gxfifo.size=%d\n",val,gxFIFO.size);

		//if (val & (1<<29))		// clear? (only in homebrew?)
	//{
	//	GFX_PIPEclear();
	//	GFX_FIFOclear();
	//	return;
	//}
}

void TGXSTAT::savestate(EMUFILE *f)
{
	write32le(1,f); //version
	write8le(tb,f); 
	write8le(tr,f); 
	write8le(se,f); 
	write8le(gxfifo_irq,f); 
	write8le(sb,f);
}
bool TGXSTAT::loadstate(EMUFILE *f)
{
	u32 version;
	if(read32le(&version,f) != 1) return false;
	if(version > 1) return false;

	read8le(&tb,f); read8le(&tr,f); read8le(&se,f); read8le(&gxfifo_irq,f); 
	if (version >= 1)
		read8le(&sb,f);

	return true;
}

//this could be inlined...
void MMU_struct_new::write_dma(const int proc, const int size, const u32 _adr, const u32 val)
{
	//printf("%08lld -- write_dma: %d %d %08X %08X\n",nds_timer,proc,size,_adr,val);
	const u32 adr = _adr - _REG_DMA_CONTROL_MIN;
	const u32 chan = adr/12;
	const u32 regnum = (adr - chan*12)>>2;

	/*if(proc==1) {
		int zzz=9;
	}*/

	MMU_new.dma[proc][chan].regs[regnum]->write(size,adr,val);
}
	

//this could be inlined...
u32 MMU_struct_new::read_dma(const int proc, const int size, const u32 _adr)
{
	const u32 adr = _adr - _REG_DMA_CONTROL_MIN;
	const u32 chan = adr/12;
	const u32 regnum = (adr - chan*12)>>2;

	const u32 temp = MMU_new.dma[proc][chan].regs[regnum]->read(size,adr);
	//printf("%08lld --  read_dma: %d %d %08X = %08X\n",nds_timer,proc,size,_adr,temp);



	/*if(temp == 0xAF00 && size == 16)
	{
		int zzz=9;
	}*/
 
	return temp;
}

MMU_struct_new::MMU_struct_new()
{
	for(int i=0;i<2;i++)
		for(int j=0;j<4;j++) {
			dma[i][j].procnum = i;
			dma[i][j].chan = j;
		}
	gxfifoDmaMask = 0;   // every channel starts disabled
}

bool DmaController::loadstate(EMUFILE* f)
{
	u32 version;
	if(read32le(&version,f) != 1) return false;
	if(version >1) return false;

	read8le(&enable,f); read8le(&irq,f); read8le(&repeatMode,f); read8le(&_startmode,f);
	read8le(&userEnable,f);
	read32le(&wordcount,f);
	u8 temp;
	read8le(&temp,f); startmode = (EDMAMode)temp;
	read8le(&temp,f); bitWidth = (EDMABitWidth)temp;
	read8le(&temp,f); sar = (EDMASourceUpdate)temp;
	read8le(&temp,f); dar = (EDMADestinationUpdate)temp;
	read32le(&saddr,f); read32le(&daddr,f);
	read32le(&dmaCheck,f); read32le(&running,f); read32le(&paused,f); read32le(&triggered,f); 
	read64le(&nextEvent,f);
	syncGxFifoMask();

	return true;
}

void DmaController::savestate(EMUFILE *f)
{
	write32le(1,f); //version
	write8le(enable,f); write8le(irq,f); write8le(repeatMode,f); write8le(_startmode,f);
	write8le(userEnable,f);
	write32le(wordcount,f);
	write8le(startmode,f); 
	write8le(bitWidth,f); 
	write8le(sar,f); 
	write8le(dar,f); 
	write32le(saddr,f); write32le(daddr,f);
	write32le(dmaCheck,f); write32le(running,f); write32le(paused,f); write32le(triggered,f); 
	write64le(nextEvent,f);
}

void DmaController::write32(const u32 val)
{
	if(running)
	{
		//desp triggers this a lot. figure out whats going on
		//printf("thats weird..user edited dma control while it was running\n");
	}
	//printf("dma %d,%d WRITE %08X\n",procnum,chan,val);
	wordcount = val&0x1FFFFF;
	/*if(wordcount==0x9FbFC || wordcount == 0x1FFFFC || wordcount == 0x1EFFFC || wordcount == 0x1FFFFF) {
		int zzz=9;
	}*/
	//u8 wasRepeatMode = repeatMode;
	u8 wasEnable = enable;
	u32 valhi = val>>16;
	dar = (EDMADestinationUpdate)((valhi>>5)&3);
	sar = (EDMASourceUpdate)((valhi>>7)&3);
	repeatMode = BIT9(valhi);
	bitWidth = (EDMABitWidth)BIT10(valhi);
	_startmode = (valhi>>11)&7;
	if(procnum==ARMCPU_ARM7) _startmode &= 6;
	irq = BIT14(valhi);
	enable = BIT15(valhi);
	syncGxFifoMask();

	/*if(val==0x84400076 && saddr ==0x023BCEC4)
	{
		int zzz=9;
	}*/

	//if(irq) printf("!!!!!!!!!!!!IRQ!!!!!!!!!!!!!\n");

	//make sure we don't get any old triggers
	if(!wasEnable && enable)
		triggered = FALSE;

	//printf("dma %d,%d set to startmode %d with wordcount set to: %08X\n",procnum,chan,_startmode,wordcount);
	/*if(_startmode==0 && wordcount==1) {
		int zzz=9;
	}
	if(enable)
	{
		int zzz=9;
	}*/

	//analyze enabling and startmode.
	//note that we only do this if the dma was freshly enabled.
	//we should probably also only be latching these other regs in that case too..
	//but for now just this one will do (otherwise the dma repeat stop procedure (in this case the ff4 title menu load with gamecard dma) will fail)
	//if(!running) enable = userEnable;

	//if we were previously in a triggered mode, and were already enabled,
	//then don't re-trigger now. this is rather confusing..
	//we really only want to auto-trigger gxfifo and immediate modes.
	//but we don't know what mode we're in yet.
	//so this is our workaround
	//(otherwise the dma repeat stop procedure (in this case the ff4 title menu load with gamecard dma) will fail)
	bool doNotStart = false;
	if(startmode != EDMAMode_Immediate && startmode != EDMAMode_GXFifo && wasEnable) doNotStart = true;

	//this dma may need to trigger now, so give it a chance
	//if(!(wasRepeatMode && !repeatMode)) //this was an older test
	if(!doNotStart)
		doSchedule();

//	driver->DEBUG_UpdateIORegView(BaseDriver::EDEBUG_IOREG_DMA);
}

void DmaController::exec()
{
	dmaCheck = FALSE;
	
	if(running)
	{
		switch(startmode) {
			case EDMAMode_GXFifo:
				//this dma mode won't finish always its job when it gets signalled
				//sometimes it will have words left to transfer.
				//if(!paused) printf("gxfifo dma ended with %d remaining\n",wordcount); //only print this once
				if(wordcount>0) {
					doPause();
					break;
				}
			default:
				doStop();
				return;
		}
	}
	
	if(enable)
	{
		//analyze startmode (this only gets latched when a dma begins)
		if(procnum==ARMCPU_ARM9) startmode = (EDMAMode)_startmode;
		else {
			//arm7 startmode analysis:
			static const EDMAMode lookup[] = {EDMAMode_Immediate,EDMAMode_VBlank,EDMAMode_Card,EDMAMode7_Wifi};
			//arm7 has a slightly different startmode encoding
			startmode = lookup[_startmode>>1];
			if(startmode == EDMAMode7_Wifi && (chan==1 || chan==3))
				startmode = EDMAMode7_GBASlot;
		}
		syncGxFifoMask();

		//make it run, if it is triggered
		//but first, scan for triggering conditions
		switch(startmode) {
			case EDMAMode_Immediate:
				triggered = TRUE;
				break;
			case EDMAMode_GXFifo:
				if(gxFIFO.size<=127)
					triggered = TRUE;
				break;
			default:
				break;
		}

		if(triggered)
		{
			//if(procnum==0) printf("vc=%03d %08lld trig type %d dma#%d w/words %d at src:%08X dst:%08X gxf:%d",nds.VCount,nds_timer,startmode,chan,wordcount,saddr,daddr,gxFIFO.size);
			/*if(saddr ==0x023BCCEC && wordcount==118) {
				int zzz=9;
			}
			if(startmode==0 && daddr == 0x4000400) {
				int zzz=9;
			}*/
			running = TRUE;
			paused = FALSE;
			RTD(rtdDma(procnum, chan, 0, wordcount);)
			doCopy();
			//printf(";%d\n",gxFIFO.size);
		}
	}

//	driver->DEBUG_UpdateIORegView(BaseDriver::EDEBUG_IOREG_DMA);
}

// Task fifobatch: may a 32-bit ARM9 DMA block take doCopy()'s GXFIFO fast path? Every
// source word must be a plain main-RAM read for _MMU_read32<ARM9,DMA> (0x02xxxxxx, not
// under DTCM) and every destination a GXFIFO port write for _MMU_write32<ARM9,DMA>
// (0x04000400-0x0400043F, not under DTCM), which _MMU_ARM9_write32 stores to the I/O
// page and hands to gfx3d_sendCommandToFIFO() with no other side effect. |inc| <= 4 and
// todo <= 0x200000, so checking both ends of each span covers it.
static bool dmaGxFifoBlockOk(u32 src, u32 srcinc, u32 dst, u32 dstinc, u32 todo)
{
#if defined(HAVE_LUA)
	return false;
#else
	const u32 dstLast = dst + (todo-1)*dstinc;
	if (dst - 0x04000400u >= 0x40u || dstLast - 0x04000400u >= 0x40u) return false;
	if (MMU_inDTCM_W(dst)) return false;
	const u32 srcLast = src + (todo-1)*srcinc;
	if ((src >> 24) != 0x02 || (srcLast >> 24) != 0x02) return false;
	const u32 lo = std::min(src, srcLast) & ~0x3FFFu, hi = std::max(src, srcLast) & ~0x3FFFu;
	if (MMU.DTCMOdd || (MMU.DTCMRegion >= lo && MMU.DTCMRegion <= hi)) return false;
	return true;
#endif
}

void DmaController::doCopy()
{
	//generate a copy count depending on various copy mode's behavior
	u32 todo = wordcount;
	if(todo == 0) todo = 0x200000; //according to gbatek.. //TODO - this should not work this way for arm7 according to gbatek
	if(startmode == EDMAMode_MemDisplay){
		todo = 128; //this is a hack. maybe an alright one though. it should be 4 words at a time. this is a whole scanline
	
		//apparently this dma turns off after it finishes a frame
		if(nds.VCount==191) { enable = 0; syncGxFifoMask(); }
	}
	if(startmode == EDMAMode_Card) todo *= 0x80;
	if(startmode == EDMAMode_GXFifo) todo = std::min(todo,(u32)112);

	//determine how we're going to copy
	bool bogarted = false;
	u32 sz = (bitWidth==EDMABitWidth_16)?2:4;
	u32 dstinc = 0,srcinc;
	switch(dar) {
		case EDMADestinationUpdate_Increment       :  dstinc =  sz; break;
		case EDMADestinationUpdate_Decrement       :  dstinc = (u32)-(s32)sz; break;
		case EDMADestinationUpdate_Fixed           :  dstinc =   0; break;
		case EDMADestinationUpdate_IncrementReload :  dstinc =  sz; break;
		default: bogarted = true; break;
	}
	switch(sar) {
		case EDMASourceUpdate_Increment : srcinc = sz; break;
		case EDMASourceUpdate_Decrement : srcinc = (u32)-(s32)sz; break;
		case EDMASourceUpdate_Fixed		: srcinc = 0; break;
		case EDMASourceUpdate_Invalid   :
			// GBATEK "prohibited"; melonDS and mGBA run it as increment (game-controlled, so no assert)
			{ static bool warned = false; if(!warned) { warned = true; printf("DMA: source update mode 3, treated as increment\n"); } }
			srcinc = sz; break;
		default: bogarted = true; break;
	}

	//need to figure out what to do about this (unreachable: dar is a 2-bit field with 4 cases)
	if(bogarted) 
	{
		printf("YOUR GAME IS BOGARTED!!! PLEASE REPORT!!!\n");
		return;
	}

	u32 src = saddr;
	u32 dst = daddr;

	//if these do not use MMU_AT_DMA and the corresponding code in the read/write routines,
	//then danny phantom title screen will be filled with a garbage char which is made by
	//dmaing from 0x00000000 to 0x06000000
	//TODO - these might be losing out a lot by not going through the templated version anymore.
	//we might make another function to do just the raw copy op which can use them with checks
	//outside the loop
	if(sz==4 && procnum==ARMCPU_ARM9 && dmaGxFifoBlockOk(src, srcinc, dst, dstinc, todo)) {
		// Task fifobatch: a block from main RAM into the GXFIFO command port (SM64DS: ~100
		// immediate-DMA words per block, ~10k words a frame). Same reads and writes as the
		// generic loop below, minus the per-word address decode, and the FIFO's per-word
		// event checks folded into one (GFX_FIFObatchBegin/End, FIFO.cpp).
		// (Task gespeed: the loop is gfx3d_sendCommandBlockToFIFO(), gfx3d.cpp.)
		gfx3d_sendCommandBlockToFIFO(src, srcinc, dst, dstinc, (s32)todo);
		dst += todo*dstinc;
		src += todo*srcinc;
	} else if(sz==4) {
		for(s32 i=(s32)todo; i>0; i--)
		{
			u32 temp = _MMU_read32(procnum,MMU_AT_DMA,src);
			_MMU_write32(procnum,MMU_AT_DMA,dst, temp);
			dst += dstinc;
			src += srcinc;
		}
	} else {
		for(s32 i=(s32)todo; i>0; i--)
		{
			_MMU_write16(procnum,MMU_AT_DMA,dst, _MMU_read16(procnum,MMU_AT_DMA,src));
			dst += dstinc;
			src += srcinc;
		}
	}

	//reschedule an event for the end of this dma, and figure out how much it cost us
	doSchedule();

	// zeromus, check it
	if (wordcount > todo)
		nextEvent += todo/4; //TODO - surely this is a gross simplification
	//apparently moon has very, very tight timing (i didnt spy it using waitbyloop swi...)
	//so lets bump this down a bit for now,
	//(i think this code is in nintendo libraries)
		
	//write back the addresses
	saddr = src;
	if(dar != EDMADestinationUpdate_IncrementReload) //but dont write back dst if we were supposed to reload
		daddr = dst;

	//do wordcount accounting
	if(startmode == EDMAMode_Card) 
		todo /= 0x80; //divide this funky one back down before subtracting it 

	if(!repeatMode)
		wordcount -= todo;
}

void triggerDma(EDMAMode mode)
{
	for(int i=0;i<2;i++) 
		for(int j=0;j<4;j++) 
			MMU_new.dma[i][j].tryTrigger(mode);
}

// GXF_FIFO_handleEvents() runs this on every GXFIFO push / pop that leaves <= 127 entries.
// tryTrigger(EDMAMode_GXFifo) returns at once unless startmode == GXFifo and enable, i.e.
// unless the channel's gxfifoDmaMask bit is set; the set ones go in triggerDma()'s order.
void triggerDmaGxFifo()
{
	for(u32 m = MMU_new.gxfifoDmaMask; m; m &= m - 1)
	{
		const u32 i = __builtin_ctz(m);
		MMU_new.dma[i >> 2][i & 3].tryTrigger(EDMAMode_GXFifo);
	}
}

// Keep this channel's MMU_new.gxfifoDmaMask bit in step with enable / startmode (called
// wherever either changes: control write, exec()'s startmode latch, doCopy(), doStop(),
// loadstate).
void DmaController::syncGxFifoMask()
{
	const u8 bit = (u8)(1u << (procnum * 4 + chan));
	if (enable && startmode == EDMAMode_GXFifo) MMU_new.gxfifoDmaMask |= bit;
	else                                        MMU_new.gxfifoDmaMask &= (u8)~bit;
}

void DmaController::tryTrigger(EDMAMode mode)
{
	if(startmode != mode) return;
	if(!enable) return;

	//hmm dont trigger it if its already running! 
	//but paused things need triggers to continue
	if(running && !paused) return; 
	triggered = TRUE;
	doSchedule();
}

void DmaController::doSchedule()
{
	dmaCheck = TRUE;
	nextEvent = nds_timer;
	NDS_RescheduleDMA();
}


void DmaController::doPause()
{
	triggered = FALSE;
	paused = TRUE;
}

void DmaController::doStop()
{
	//if(procnum==0) printf("%08lld stop type %d dma#%d\n",nds_timer,startmode,chan);
	RTD(rtdDma(procnum, chan, 1, 0);)
	running = FALSE;
	if(!repeatMode) { enable = FALSE; syncGxFifoMask(); }
	if(irq) {
		NDS_makeIrq(procnum,IRQ_BIT_DMA_0 + chan);
	}
}



u32 DmaController::read32()
{
	u32 ret = 0;
	ret |= enable<<31;
	ret |= irq<<30;
	ret |= _startmode<<27;
	ret |= bitWidth<<26;
	ret |= repeatMode<<25;
	ret |= sar<<23;
	ret |= dar<<21;
	ret |= wordcount;
	//printf("dma %d,%d READ  %08X\n",procnum,chan,ret);
	/*if(ret == 0xAF000001) {
		int zzz=9;
	}*/
	return ret;
}

static INLINE void write_auxspicnt(const int proc, const int size, const int adr, const int val)
{
	//why val==0 to reset? is it a particular bit? its not bit 6...
	switch(size) {
		case 16:
			MMU.AUX_SPI_CNT = val;
			if (val == 0) MMU_new.backupDevice.reset_command();
			break;
		case 8:
			switch(adr) {
				case 0: 
#ifdef WORDS_BIGENDIAN
					T1WriteByte((u8*)&MMU.AUX_SPI_CNT,1,val); 
#else
					T1WriteByte((u8*)&MMU.AUX_SPI_CNT,0,val); 
#endif
					if (val == 0) MMU_new.backupDevice.reset_command();
					break;
				case 1: 
#ifdef WORDS_BIGENDIAN
					T1WriteByte((u8*)&MMU.AUX_SPI_CNT,0,val); 
#else
					T1WriteByte((u8*)&MMU.AUX_SPI_CNT,1,val); 
#endif
					break;
			}
	}
}


//================================================================================================== ARM9 *
//=========================================================================================================
//=========================================================================================================
// The 32-bit IME / IE / IF writes (defined with the write32 code), for the byte writes.
static FORCEINLINE void arm9WriteIME32(u32 val);
static FORCEINLINE void arm9WriteIE32(u32 val);
static FORCEINLINE void arm9WriteIF32(u32 val);

//================================================= MMU write 08
void FASTCALL _MMU_ARM9_write08(u32 adr, u8 val)
{

	mmu_log_debug_ARM9(adr, "(write08) 0x%02X", val);

#ifdef DIIS_JIT
	// ARM9 code lives in ITCM (adr < 0x02000000) and shared WRAM (bank 0x03);
	// bank 0x02 main-RAM writes are already hooked in MMU.h before dispatch.
	// g_jitOn first: Interpreter mode skips the hook (see _MMU_write08, MMU.h).
	if(g_jitOn && (adr < 0x02000000 || (adr >> 24) == 3)) jitCacheArm9.invalidateSMCTarget(adr);
#endif

	if(adr < 0x02000000)
	{
		T1WriteByte(MMU.ARM9_ITCM, adr&0x7FFF, val);
		return;
	}

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
	{
		addon.write08(adr, val);
		return;
	}

	adr &= 0x0FFFFFFF;

	// flush deferred 2D CPU lines before a register write can
	// change what they would have rendered (no-op unless a lazy frame has pending lines).
	GXDS_LAZY_IO_BARRIER8(adr);

	if (adr >> 24 == 4)
	{
		if(MMU_new.is_dma(adr)) { MMU_new.write_dma(ARMCPU_ARM9,8,adr,val); return; }
		
		switch(adr)
		{
			case REG_DISPA_DISP3DCNT:
			{
				u32 &disp3dcnt = MainScreen.gpu->dispx_st->dispA_DISP3DCNT.val;
				disp3dcnt = (disp3dcnt&0xFF00) | val;
				gfx3d_Control(disp3dcnt);
				break;
			}
			case REG_DISPA_DISP3DCNT+1:
			{
				u32 &disp3dcnt = MainScreen.gpu->dispx_st->dispA_DISP3DCNT.val;
				val = (val & ~0x30) | (~val & ((disp3dcnt>>8) & 0x30)); // bits 12,13 are ack bits
				disp3dcnt = (disp3dcnt&0x00FF) | (val<<8);
				gfx3d_Control(disp3dcnt);
				break;
			}

			case eng_3D_GXSTAT:
				MMU_new.gxstat.write(8,adr,val);
				break;

			// IME, and IE / IF byte by byte (a byte store to IF acknowledges its flags)
			case REG_IME: arm9WriteIME32(val); return;
			case REG_IME+1: case REG_IME+2: case REG_IME+3: return;
			case REG_IE: case REG_IE+1: case REG_IE+2: case REG_IE+3:
				{
					const u32 shift = (adr & 3) * 8;
					arm9WriteIE32((MMU.reg_IE[ARMCPU_ARM9] & ~(0xFFu << shift)) | ((u32)val << shift));
					return;
				}
			case REG_IF: case REG_IF+1: case REG_IF+2: case REG_IF+3:
				arm9WriteIF32((u32)val << ((adr & 3) * 8));
				return;

			case REG_DISPA_WIN0H: 	 
				GPU_setWIN0_H1(MainScreen.gpu, val);
				break ; 	 
			case REG_DISPA_WIN0H+1: 	 
				GPU_setWIN0_H0 (MainScreen.gpu, val);
				break ; 	 
			case REG_DISPA_WIN1H: 	 
				GPU_setWIN1_H1 (MainScreen.gpu,val);
				break ; 	 
			case REG_DISPA_WIN1H+1: 	 
				GPU_setWIN1_H0 (MainScreen.gpu,val);
				break ; 	 

			case REG_DISPB_WIN0H: 	 
				GPU_setWIN0_H1(SubScreen.gpu,val);
				break ; 	 
			case REG_DISPB_WIN0H+1: 	 
				GPU_setWIN0_H0(SubScreen.gpu,val);
				break ; 	 
			case REG_DISPB_WIN1H: 	 
				GPU_setWIN1_H1(SubScreen.gpu,val);
				break ; 	 
			case REG_DISPB_WIN1H+1: 	 
				GPU_setWIN1_H0(SubScreen.gpu,val);
				break ;

			case REG_DISPA_WIN0V: 	 
				GPU_setWIN0_V1(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WIN0V+1: 	 
				GPU_setWIN0_V0(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WIN1V: 	 
				GPU_setWIN1_V1(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WIN1V+1: 	 
				GPU_setWIN1_V0(MainScreen.gpu,val) ; 	 
				break ; 	 

			case REG_DISPB_WIN0V: 	 
				GPU_setWIN0_V1(SubScreen.gpu,val) ;
				break ; 	 
			case REG_DISPB_WIN0V+1: 	 
				GPU_setWIN0_V0(SubScreen.gpu,val) ;
				break ; 	 
			case REG_DISPB_WIN1V: 	 
				GPU_setWIN1_V1(SubScreen.gpu,val) ;
				break ; 	 
			case REG_DISPB_WIN1V+1: 	 
				GPU_setWIN1_V0(SubScreen.gpu,val) ;
				break ;

			case REG_DISPA_WININ: 	 
				GPU_setWININ0(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WININ+1: 	 
				GPU_setWININ1(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WINOUT: 	 
				GPU_setWINOUT(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WINOUT+1: 	 
				GPU_setWINOBJ(MainScreen.gpu,val);
				break ; 	 

			case REG_DISPB_WININ: 	 
				GPU_setWININ0(SubScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_WININ+1: 	 
				GPU_setWININ1(SubScreen.gpu,val) ; 	 
				break ; 
			case REG_DISPB_WINOUT: 	 
				GPU_setWINOUT(SubScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_WINOUT+1: 	 
				GPU_setWINOBJ(SubScreen.gpu,val) ; 	 
				break ;

			case REG_DISPA_BLDCNT:
				GPU_setBLDCNT_HIGH(MainScreen.gpu,val);
				break;
			case REG_DISPA_BLDCNT+1:
				GPU_setBLDCNT_LOW (MainScreen.gpu,val);
				break;

			case REG_DISPB_BLDCNT: 	 
				GPU_setBLDCNT_HIGH (SubScreen.gpu,val);
				break;
			case REG_DISPB_BLDCNT+1: 	 
				GPU_setBLDCNT_LOW (SubScreen.gpu,val);
				break;

			case REG_DISPA_BLDALPHA: 	 
				MainScreen.gpu->setBLDALPHA_EVB(val);
				break;
			case REG_DISPA_BLDALPHA+1:
				MainScreen.gpu->setBLDALPHA_EVA(val);
				break;

			case REG_DISPB_BLDALPHA:
				SubScreen.gpu->setBLDALPHA_EVB(val);
				break;
			case REG_DISPB_BLDALPHA+1:
				SubScreen.gpu->setBLDALPHA_EVA(val);
				break;

			case REG_DISPA_BLDY: 	 
				GPU_setBLDY_EVY(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_BLDY: 	 
				GPU_setBLDY_EVY(SubScreen.gpu,val) ; 	 
				break;

			case REG_AUXSPICNT:
				write_auxspicnt(9,8,0,val);
				return;
			case REG_AUXSPICNT+1:
				write_auxspicnt(9,8,1,val);
				return;

			case REG_WRAMCNT:	
				/* Update WRAMSTAT at the ARM7 side */
				T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x241, val);
				MMU_SetWRAMCNT(val);
				break;

			case REG_VRAMCNTA:
			case REG_VRAMCNTB:
			case REG_VRAMCNTC:
			case REG_VRAMCNTD:
			case REG_VRAMCNTE:
			case REG_VRAMCNTF:
			case REG_VRAMCNTG:
			case REG_VRAMCNTH:
			case REG_VRAMCNTI:
					MMU_VRAMmapControl(adr-REG_VRAMCNTA, val);
				break;
			case REG_DISPA_DISPMMEMFIFO:
			{
				DISP_FIFOsend(val);
				return;
			}
		#ifdef LOG_CARD
			case 0x040001A0 : /* TODO (clear): ??? */
			case 0x040001A1 :
			case 0x040001A2 :
			case 0x040001A8 :
			case 0x040001A9 :
			case 0x040001AA :
			case 0x040001AB :
			case 0x040001AC :
			case 0x040001AD :
			case 0x040001AE :
			case 0x040001AF :
						LOG("%08X : %02X\r\n", adr, val);
		#endif

		}

		MMU.MMU_MEM[ARMCPU_ARM9][0x40][adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20]]=val;
		return;
	}

	// Stage 0 dirty tagging for the DS
	// Engine B GX compositor (source/gx/gx_ds_engineb_render.cpp). This
	// MMU_LCDmap() tail is the single point every CPU *and* DMA write
	// to palette RAM / VRAM / OAM funnels through regardless of access
	// width (DmaController::doCopy() routes through _MMU_write16/32,
	// which reach this same function), so tagging here is the
	// design-doc's "tagged at the MMU write site, no separate
	// dirty-flag subsystem" decision -- the same shape gxMarkGbaDirty()
	// already uses on the GBA side. Marked BEFORE MMU_LCDmap() rewrites
	// `adr` into LCDC space, so the classifier sees the real 0x05/0x06/
	// 0x07 region address.
	// Task gxfast-perf: a write that leaves the bytes unchanged (games rewrite palette
	// entries with the value they already hold, e.g. SM64DS mid-frame) changes nothing
	// any renderer reads, so it is dropped before the marking: no lazy-2D barrier, no
	// dirty tag, no `midframewrite` compositor bail. Exact.
	const u32 gxRawAdr = adr;
	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM9>(adr, unmapped);
	if(!unmapped) GXDS_CAP_TOUCH(adr, 1);   // task ph-capgpu: before the same-value compare below reads it
	if(gxRawAdr >= 0x05000000 && gxRawAdr < 0x08000000) {
		if(unmapped) { gxDsMarkWrite(gxRawAdr, 1); return; }
		if(T1ReadByte(MMU.MMU_MEM[ARMCPU_ARM9][adr>>20], adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20]) == val) return;
		gxDsMarkWrite(gxRawAdr, 1);
	}
	if(unmapped) return;
	// VRAM dirtiness is tracked in LCDC space, i.e. by the
	// address MMU_LCDmap() just resolved (the same arithmetic MMU_gpu_map() uses for the
	// GX bake's reads), not by the pre-map ARM9 address. A write to a mirrored/remapped
	// page lands on exactly the LCDC bytes a bake reads. Unmapped writes returned above.
	if(adr - 0x06000000u < 0xA4000u) gxDsMarkVram(adr - 0x06000000u, 1);
	
	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [shash]
	MMU.MMU_MEM[ARMCPU_ARM9][adr>>20][adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20]]=val;
}

//================================================= MMU ARM9 write 16
void FASTCALL _MMU_ARM9_write16(u32 adr, u16 val)
{

	mmu_log_debug_ARM9(adr, "(write16) 0x%04X", val);

#ifdef DIIS_JIT
	if(g_jitOn && (adr < 0x02000000 || (adr >> 24) == 3)) jitCacheArm9.invalidateSMCTarget(adr);
#endif

	if (adr < 0x02000000)
	{
		T1WriteWord(MMU.ARM9_ITCM, adr&0x7FFF, val);
		return;
	}

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
	{
		addon.write16(adr, val);
		return;
	}

	adr &= 0x0FFFFFFF;

	GXDS_LAZY_IO_BARRIER(adr);   // item 13j, see _MMU_ARM9_write08

	if((adr >> 24) == 4)
	{
		if(MMU_new.is_dma(adr)) { 
			/*if(val==0x02e9) {
				int zzz=9;
			}*/
			MMU_new.write_dma(ARMCPU_ARM9,16,adr,val); 
			return;
		}

		switch (adr >> 4)
		{
						//toon table
			case 0x0400038:
			case 0x0400039:
			case 0x040003A:
			case 0x040003B:
				T1WriteWord(MMU.ARM9_REG, adr & 0xFFF, val);
				gfx3d_UpdateToonTable((adr & 0x3F) >> 1, val);
			return;
		}
		// Address is an IO register
		switch(adr)
		{
			case eng_3D_GXSTAT:
				MMU_new.gxstat.write(16,adr,val);
				break;
	
			case REG_DISPA_BG2XL: MainScreen.gpu->setAffineStartWord(2,0,val,0); break;
			case REG_DISPA_BG2XH: MainScreen.gpu->setAffineStartWord(2,0,val,1); break;
			case REG_DISPA_BG2YL: MainScreen.gpu->setAffineStartWord(2,1,val,0); break;
			case REG_DISPA_BG2YH: MainScreen.gpu->setAffineStartWord(2,1,val,1); break;
			case REG_DISPA_BG3XL: MainScreen.gpu->setAffineStartWord(3,0,val,0); break;
			case REG_DISPA_BG3XH: MainScreen.gpu->setAffineStartWord(3,0,val,1); break;
			case REG_DISPA_BG3YL: MainScreen.gpu->setAffineStartWord(3,1,val,0); break;
			case REG_DISPA_BG3YH: MainScreen.gpu->setAffineStartWord(3,1,val,1); break;
			case REG_DISPB_BG2XL: SubScreen.gpu->setAffineStartWord(2,0,val,0); break;
			case REG_DISPB_BG2XH: SubScreen.gpu->setAffineStartWord(2,0,val,1); break;
			case REG_DISPB_BG2YL: SubScreen.gpu->setAffineStartWord(2,1,val,0); break;
			case REG_DISPB_BG2YH: SubScreen.gpu->setAffineStartWord(2,1,val,1); break;
			case REG_DISPB_BG3XL: SubScreen.gpu->setAffineStartWord(3,0,val,0); break;
			case REG_DISPB_BG3XH: SubScreen.gpu->setAffineStartWord(3,0,val,1); break;
			case REG_DISPB_BG3YL: SubScreen.gpu->setAffineStartWord(3,1,val,0); break;
			case REG_DISPB_BG3YH: SubScreen.gpu->setAffineStartWord(3,1,val,1); break;
	
			case REG_DISPA_DISP3DCNT:
			{
				u32 &disp3dcnt = MainScreen.gpu->dispx_st->dispA_DISP3DCNT.val;
				val = (val & ~0x3000) | (~val & (disp3dcnt & 0x3000)); // bits 12,13 are ack bits
				disp3dcnt = val;
				gfx3d_Control(val);
				break;
			}

			// Alpha test reference value - Parameters:1
			case eng_3D_ALPHA_TEST_REF:
			{
				T1WriteWord(MMU.ARM9_REG, 0x340, val);
				gfx3d_glAlphaFunc(val);
				return;
			}

			// Clear background color setup - Parameters:2
			case eng_3D_CLEAR_COLOR:
			{
				T1WriteWord(MMU.ARM9_REG, 0x350, val);
				gfx3d_glClearColor(val);
				return;
			}

			// Clear background depth setup - Parameters:2
			case eng_3D_CLEAR_DEPTH:
			{
				T1WriteWord(MMU.ARM9_REG, 0x354, val);
				gfx3d_glClearDepth(val);
				return;
			}
			// Fog Color - Parameters:4b
			case eng_3D_FOG_COLOR:
			{
				T1WriteWord(MMU.ARM9_REG, 0x358, val);
				gfx3d_glFogColor(val);
				return;
			}
			case eng_3D_FOG_OFFSET:
			{
				T1WriteWord(MMU.ARM9_REG, 0x35C, val); // was a u32 store at [0x35C>>1] (byte 0x6B8)
				gfx3d_glFogOffset(val);
				return;
			}

			case REG_DISPA_BLDCNT: 	 
				GPU_setBLDCNT(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_BLDCNT: 	 
				GPU_setBLDCNT(SubScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_BLDALPHA: 	 
				MainScreen.gpu->setBLDALPHA(val);
				break ; 	 
			case REG_DISPB_BLDALPHA: 	 
				SubScreen.gpu->setBLDALPHA(val);
				break ; 	 
			case REG_DISPA_BLDY: 	 
				GPU_setBLDY_EVY(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_BLDY: 	 
				GPU_setBLDY_EVY(SubScreen.gpu,val) ; 	 
				break;
			case REG_DISPA_MASTERBRIGHT:
				GPU_setMasterBrightness (MainScreen.gpu, val);
				break;
			/*
			case REG_DISPA_MOSAIC: 	 
				GPU_setMOSAIC(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_MOSAIC: 	 
				GPU_setMOSAIC(SubScreen.gpu,val) ; 	 
				break ;
			
			case REG_DISPA_BG0HOFS:
				GPU_setBGxHOFS(0, MainScreen.gpu, val);
				break;
			case REG_DISPA_BG0VOFS:
				GPU_setBGxVOFS(0, MainScreen.gpu, val);
				break;
			case REG_DISPA_BG1HOFS:
				GPU_setBGxHOFS(1, MainScreen.gpu, val);
				break;
			case REG_DISPA_BG1VOFS:
				GPU_setBGxVOFS(1, MainScreen.gpu, val);
				break;
			case REG_DISPA_BG2HOFS:
				GPU_setBGxHOFS(2, MainScreen.gpu, val);
				break;
			case REG_DISPA_BG2VOFS:
				GPU_setBGxVOFS(2, MainScreen.gpu, val);
				break;
			case REG_DISPA_BG3HOFS:
				GPU_setBGxHOFS(3, MainScreen.gpu, val);
				break;
			case REG_DISPA_BG3VOFS:
				GPU_setBGxVOFS(3, MainScreen.gpu, val);
				break;
			//*/

			case REG_DISPA_WIN0H: 	 
				GPU_setWIN0_H (MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WIN1H: 	 
				GPU_setWIN1_H(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_WIN0H: 	 
				GPU_setWIN0_H(SubScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_WIN1H: 	 
				GPU_setWIN1_H(SubScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WIN0V: 	 
				GPU_setWIN0_V(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WIN1V: 	 
				GPU_setWIN1_V(MainScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_WIN0V: 	 
				GPU_setWIN0_V(SubScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPB_WIN1V: 	 
				GPU_setWIN1_V(SubScreen.gpu,val) ; 	 
				break ; 	 
			case REG_DISPA_WININ: 	 
				GPU_setWININ(MainScreen.gpu, val) ; 	 
				break ; 	 
			case REG_DISPA_WINOUT: 	 
				GPU_setWINOUT16(MainScreen.gpu, val) ; 	 
				break ; 	 

			/*	
			case REG_DISPB_BG0HOFS:
				GPU_setBGxHOFS(0, SubScreen.gpu, val);
				break;
			case REG_DISPB_BG0VOFS:
				GPU_setBGxVOFS(0, SubScreen.gpu, val);
				break;
			case REG_DISPB_BG1HOFS:
				GPU_setBGxHOFS(1, SubScreen.gpu, val);
				break;
			case REG_DISPB_BG1VOFS:
				GPU_setBGxVOFS(1, SubScreen.gpu, val);
				break;
			case REG_DISPB_BG2HOFS:
				GPU_setBGxHOFS(2, SubScreen.gpu, val);
				break;
			case REG_DISPB_BG2VOFS:
				GPU_setBGxVOFS(2, SubScreen.gpu, val);
				break;
			case REG_DISPB_BG3HOFS:
				GPU_setBGxHOFS(3, SubScreen.gpu, val);
				break;
			case REG_DISPB_BG3VOFS:
				GPU_setBGxVOFS(3, SubScreen.gpu, val);
				break;
			//*/

			case REG_DISPB_WININ: 	 
				GPU_setWININ(SubScreen.gpu, val) ; 	 
				break ; 	 
			case REG_DISPB_WINOUT: 	 
				GPU_setWINOUT16(SubScreen.gpu, val) ; 	 
				break ;

			case REG_DISPB_MASTERBRIGHT:
				GPU_setMasterBrightness (SubScreen.gpu, val);
				break;
			
            case REG_POWCNT1:
				{
					if(val & (1<<15))
					{
						//printf("Main core on top (vcount=%d)\n",nds.VCount);
						MainScreen.offset = 0;
						SubScreen.offset = 192;
					}
					else
					{
						//printf("Main core on bottom (vcount=%d)\n",nds.VCount);
						MainScreen.offset = 192;
						SubScreen.offset = 0;
					}

					T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x304, val);
				}
				
				return;

			case REG_EXMEMCNT:
			{
				u16 remote_proc = T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x204);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x204, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x204, (val & 0xFF80) | (remote_proc & 0x7F));
				return;
			}

			case REG_AUXSPICNT:
				write_auxspicnt(9,16,0,val);
				return;

			case REG_AUXSPIDATA:
				if(val!=0)
				   MMU.AUX_SPI_CMD = val & 0xFF;

				//T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_AUXSPIDATA >> 20) & 0xff], REG_AUXSPIDATA & 0xfff, bm_transfer(&MMU.bupmem, val));
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_AUXSPIDATA >> 20) & 0xff], REG_AUXSPIDATA & 0xfff, MMU_new.backupDevice.data_command((u8)val,ARMCPU_ARM9));
				return;

			case REG_DISPA_BG0CNT :
				//GPULOG("MAIN BG0 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(MainScreen.gpu, 0, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x8, val);
				return;
			case REG_DISPA_BG1CNT :
				//GPULOG("MAIN BG1 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(MainScreen.gpu, 1, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0xA, val);
				return;
			case REG_DISPA_BG2CNT :
				//GPULOG("MAIN BG2 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(MainScreen.gpu, 2, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0xC, val);
				return;
			case REG_DISPA_BG3CNT :
				//GPULOG("MAIN BG3 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(MainScreen.gpu, 3, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0xE, val);
				return;
			case REG_DISPB_BG0CNT :
				//GPULOG("SUB BG0 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(SubScreen.gpu, 0, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x1008, val);
				return;
			case REG_DISPB_BG1CNT :
				//GPULOG("SUB BG1 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(SubScreen.gpu, 1, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x100A, val);
				return;
			case REG_DISPB_BG2CNT :
				//GPULOG("SUB BG2 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(SubScreen.gpu, 2, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x100C, val);
				return;
			case REG_DISPB_BG3CNT :
				//GPULOG("SUB BG3 SETPROP 16B %08X\r\n", val);
				GPU_setBGProp(SubScreen.gpu, 3, val);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x100E, val);
				return;

			case REG_VRAMCNTA:
			case REG_VRAMCNTC:
			case REG_VRAMCNTE:
				MMU_VRAMmapControl(adr-REG_VRAMCNTA, val & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+1, val >> 8);
				break;
			case REG_VRAMCNTG:
				MMU_VRAMmapControl(adr-REG_VRAMCNTA, val & 0xFF);
				/* Update WRAMSTAT at the ARM7 side */
				T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x241, val >> 8);
				MMU_SetWRAMCNT(val >> 8);
				break;
			case REG_VRAMCNTH:
				MMU_VRAMmapControl(adr-REG_VRAMCNTA, val & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+1, val >> 8);
				break;

			case REG_IME:
				{
					NDS_Reschedule();
					u32 old_val = MMU.reg_IME[ARMCPU_ARM9];
					u32 new_val = val & 0x01;
					MMU.reg_IME[ARMCPU_ARM9] = new_val;
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x208, val);
#ifndef NEW_IRQ
					if ( new_val && old_val != new_val) 
					{
						// raise an interrupt request to the CPU if needed
						if ( MMU.reg_IE[ARMCPU_ARM9] & MMU.reg_IF[ARMCPU_ARM9])
						{
							NDS_ARM9.waitIRQ = FALSE;
						}
					}
#endif
				return;
				}
			case REG_IE :
				NDS_Reschedule();
				MMU.reg_IE[ARMCPU_ARM9] = (MMU.reg_IE[ARMCPU_ARM9]&0xFFFF0000) | val;
#ifndef NEW_IRQ
				if ( MMU.reg_IME[ARMCPU_ARM9])
				{
					// raise an interrupt request to the CPU if needed
					if ( MMU.reg_IE[ARMCPU_ARM9] & MMU.reg_IF[ARMCPU_ARM9]) 
					{
						NDS_ARM9.waitIRQ = FALSE;
					}
				}
#endif
				return;
			case REG_IE + 2 :
				NDS_Reschedule();
				MMU.reg_IE[ARMCPU_ARM9] = (MMU.reg_IE[ARMCPU_ARM9]&0xFFFF) | (((u32)val)<<16);
#ifndef NEW_IRQ
				if ( MMU.reg_IME[ARMCPU_ARM9])
				{
					// raise an interrupt request to the CPU if needed
					if ( MMU.reg_IE[ARMCPU_ARM9] & MMU.reg_IF[ARMCPU_ARM9]) 
					{
						NDS_ARM9.waitIRQ = FALSE;
					}
				}
#endif
				return;
			case REG_IF :
				NDS_Reschedule();
				RTD(rtdAck(ARMCPU_ARM9, val);)
				MMU.reg_IF[ARMCPU_ARM9] &= (~((u32)val)); 
				validateIF_arm9();
				return;
			case REG_IF + 2 :
				NDS_Reschedule();
				RTD(rtdAck(ARMCPU_ARM9, (u32)val << 16);)
				MMU.reg_IF[ARMCPU_ARM9] &= (~(((u32)val)<<16));
				validateIF_arm9();
				return;

            case REG_IPCSYNC :
				MMU_IPCSync(ARMCPU_ARM9, val);
				return;
			case REG_IPCFIFOCNT :
				IPC_FIFOcnt(ARMCPU_ARM9, val);
				return;
            case REG_TM0CNTL :
            case REG_TM1CNTL :
            case REG_TM2CNTL :
            case REG_TM3CNTL :
				MMU.timerReload[ARMCPU_ARM9][(adr>>2)&3] = val;
				return;
			case REG_TM0CNTH :
			case REG_TM1CNTH :
			case REG_TM2CNTH :
			case REG_TM3CNTH :
			{
				int timerIndex	= ((adr-2)>>2)&0x3;
				write_timer(ARMCPU_ARM9, timerIndex, val);
				return;
			}

			case REG_DISPA_DISPCNT :
				{
					u32 v = (T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0) & 0xFFFF0000) | val;
					GPU_setVideoProp(MainScreen.gpu, v);
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0, v);
					return;
				}
			case REG_DISPA_DISPCNT+2 : 
				{
					u32 v = (T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0) & 0xFFFF) | ((u32) val << 16);
					GPU_setVideoProp(MainScreen.gpu, v);
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0, v);
				}
				return;
			case REG_DISPA_DISPCAPCNT :
				{
					u32 v = (T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x64) & 0xFFFF0000) | val; 
					GPU_set_DISPCAPCNT(v);
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x64, v);
					return;
				}
			case REG_DISPA_DISPCAPCNT + 2:
				{
					u32 v = (T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x64) & 0xFFFF) | ((u32)val << 16); 
					GPU_set_DISPCAPCNT(v);
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x64, v);
					return;
				}

			case REG_DISPB_DISPCNT :
				{
					u32 v = (T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x1000) & 0xFFFF0000) | val;
					GPU_setVideoProp(SubScreen.gpu, v);
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x1000, v);
					return;
				}
			case REG_DISPB_DISPCNT+2 : 
				{
					//emu_halt();
					u32 v = (T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x1000) & 0xFFFF) | ((u32) val << 16);
					GPU_setVideoProp(SubScreen.gpu, v);
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x1000, v);
					return;
				}

			case REG_DISPA_DISPMMEMFIFO:
			{
				DISP_FIFOsend(val);
				return;
			}
		}

		T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20], val); 
		return;
	}


	// Stage 0 dirty tagging for the DS
	// Engine B GX compositor (source/gx/gx_ds_engineb_render.cpp). This
	// MMU_LCDmap() tail is the single point every CPU *and* DMA write
	// to palette RAM / VRAM / OAM funnels through regardless of access
	// width (DmaController::doCopy() routes through _MMU_write16/32,
	// which reach this same function), so tagging here is the
	// design-doc's "tagged at the MMU write site, no separate
	// dirty-flag subsystem" decision -- the same shape gxMarkGbaDirty()
	// already uses on the GBA side. Marked BEFORE MMU_LCDmap() rewrites
	// `adr` into LCDC space, so the classifier sees the real 0x05/0x06/
	// 0x07 region address.
	// Task gxfast-perf: a write that leaves the bytes unchanged (games rewrite palette
	// entries with the value they already hold, e.g. SM64DS mid-frame) changes nothing
	// any renderer reads, so it is dropped before the marking: no lazy-2D barrier, no
	// dirty tag, no `midframewrite` compositor bail. Exact.
	const u32 gxRawAdr = adr;
	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM9>(adr, unmapped);
	if(!unmapped) GXDS_CAP_TOUCH(adr, 2);   // task ph-capgpu: before the same-value compare below reads it
	if(gxRawAdr >= 0x05000000 && gxRawAdr < 0x08000000) {
		if(unmapped) { gxDsMarkWrite(gxRawAdr, 2); return; }
		if(T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM9][adr>>20], adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20]) == val) return;
		gxDsMarkWrite(gxRawAdr, 2);
	}
	if(unmapped) return;
	// VRAM dirtiness is tracked in LCDC space, i.e. by the
	// address MMU_LCDmap() just resolved (the same arithmetic MMU_gpu_map() uses for the
	// GX bake's reads), not by the pre-map ARM9 address. A write to a mirrored/remapped
	// page lands on exactly the LCDC bytes a bake reads. Unmapped writes returned above.
	if(adr - 0x06000000u < 0xA4000u) gxDsMarkVram(adr - 0x06000000u, 2);

	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [shash]
	T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][adr>>20], adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20], val);
}

//================================================= MMU ARM9 write 32
// The ARM9 IRQ-register writes, shared by _MMU_ARM9_write32() and the JIT's
// slow-path shortcut MMU_ARM9_hotWrite() below.
static FORCEINLINE void arm9WriteIME32(u32 val)
{
	NDS_Reschedule();
	u32 old_val = MMU.reg_IME[ARMCPU_ARM9];
	u32 new_val = val & 0x01;
	MMU.reg_IME[ARMCPU_ARM9] = new_val;
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x208, val);
#ifndef NEW_IRQ
	if ( new_val && old_val != new_val)
	{
		// raise an interrupt request to the CPU if needed
		if ( MMU.reg_IE[ARMCPU_ARM9] & MMU.reg_IF[ARMCPU_ARM9])
		{
			NDS_ARM9.waitIRQ = FALSE;
		}
	}
#endif
}

static FORCEINLINE void arm9WriteIE32(u32 val)
{
	NDS_Reschedule();
	MMU.reg_IE[ARMCPU_ARM9] = val;
#ifndef NEW_IRQ
	if ( MMU.reg_IME[ARMCPU_ARM9])
	{
		// raise an interrupt request to the CPU if needed
		if ( MMU.reg_IE[ARMCPU_ARM9] & MMU.reg_IF[ARMCPU_ARM9])
		{
			NDS_ARM9.waitIRQ = FALSE;
		}
	}
#endif
}

static FORCEINLINE void arm9WriteIF32(u32 val)
{
	NDS_Reschedule();
	RTD(rtdAck(ARMCPU_ARM9, val);)
	MMU.reg_IF[ARMCPU_ARM9] &= (~val);
	validateIF_arm9();
}

// JIT slow-path shortcuts (jit_arm9_profile.cpp) for the hot ARM9 I/O registers, adr in
// 0x04000000-0x04000FFF: IME / IE / IF (the libnds IRQ dispatcher makes ~8 per IRQ, plus
// 16-bit IME), the GXFIFO port 0x04000400-0x0400043F (32-bit; MKDS's MI_CpuSend32 loop makes
// ~2260 a frame) and the divider / sqrt block 0x04000280-0x040002BF (~1300 a frame). Reads
// also take ROMCTRL (0x040001A4, 16/32-bit) and the card data port 0x04100010 (32-bit): the
// SDK's CPU card-read loop polls one and reads the other per word (~170k each per load
// burst in Kirby's and Pokemon B2's boots). Each
// is handled exactly as _MMU_read*/_MMU_write*<ARMCPU_ARM9>() would: DTCM overlay first,
// then the same register code, skipping the generic region and I/O decode. Size-aligned
// accesses only. The lazy-2D I/O barrier those writes pass is a no-op for all of these
// addresses (gxDsLazyIoWriteSlow acts on 0x04000000-7F, 0x04001000-7F and POWCNT1 only), so
// it is left out. Return false (nothing done) for anything else; the caller then takes the
// normal path. The ARM9 JIT's memory thunks (jit_trace.cpp jitEmitMemThunks, task
// jit-divio) emit the IME / IE / IF and divider / sqrt cases of both functions inline
// (and arm9WriteIME32 / arm9WriteIE32): a change here must be mirrored there.
bool MMU_ARM9_hotRead(u32 adr, u32 size, u32* out)
{
	if (adr & (size - 1)) return false;
	if (MMU_inDTCM_R(adr)) return false;
	const u32 off = adr & 0xFFF;
	if (off - 0x280u < 0x40u) {          // divider / sqrt: plain I/O page reads
		if (size == 4) { *out = T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][0x40]); return true; }
		if (size == 2) { *out = T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][0x40]); return true; }
		return false;
	}
	if (size == 2) {
		if ((adr & ~2u) == REG_GCROMCTRL) { *out = T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][0x40]); return true; }
		if (adr != REG_IME) return false;
		*out = (u16)MMU.reg_IME[ARMCPU_ARM9];
		return true;
	}
	if (size != 4) return false;
	switch (adr) {
		case REG_GCDATAIN:  *out = MMU_readFromGCFast<ARMCPU_ARM9>(); return true;
		case REG_GCROMCTRL: *out = T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][0x40]); return true;
		case REG_IME: *out = MMU.reg_IME[ARMCPU_ARM9]; return true;
		case REG_IE:  *out = MMU.reg_IE[ARMCPU_ARM9];  return true;
		case REG_IF:  *out = MMU.reg_IF[ARMCPU_ARM9];  return true;
		default:      return false;
	}
}

bool MMU_ARM9_hotWrite(u32 adr, u32 val, u32 size)
{
	if (adr & (size - 1)) return false;
	const u32 off = adr & 0xFFF;
	if (size == 4) {
		if (off - 0x400u < 0x40u) {          // GXFIFO
			if (MMU_inDTCM_W(adr)) return false;
			T1WriteLong(MMU.ARM9_REG, off, val);
			gfx3d_sendCommandToFIFO(val);
			return true;
		}
		if (off - 0x280u < 0x40u) {          // divider / sqrt
			if (MMU_inDTCM_W(adr)) return false;
			T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][0x40], val);
			if ((off & ~4u) == 0x298) execdiv();         // DIVDENOM low / high
			else if ((off & ~4u) == 0x2B8) execsqrt();   // SQRTPARAM low / high
			return true;
		}
		if (adr != REG_IME && adr != REG_IE && adr != REG_IF) return false;
		if (MMU_inDTCM_W(adr)) return false;
		if (adr == REG_IME)     arm9WriteIME32(val);
		else if (adr == REG_IE) arm9WriteIE32(val);
		else                    arm9WriteIF32(val);
		return true;
	}
	if (size != 2) return false;
	if (off - 0x280u < 0x40u) {              // divider / sqrt: 16-bit stores start nothing
		if (MMU_inDTCM_W(adr)) return false;
		T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][0x40], (u16)val);
		return true;
	}
	if (adr != REG_IME) return false;
	if (MMU_inDTCM_W(adr)) return false;
	arm9WriteIME32((u16)val);                // _MMU_ARM9_write16's REG_IME case, same code
	return true;
}

void FASTCALL _MMU_ARM9_write32(u32 adr, u32 val)
{
	mmu_log_debug_ARM9(adr, "(write32) 0x%08X", val);

#ifdef DIIS_JIT
	if(g_jitOn && (adr < 0x02000000 || (adr >> 24) == 3)) jitCacheArm9.invalidateSMCTarget(adr);
#endif

	if(adr<0x02000000)
	{
		T1WriteLong(MMU.ARM9_ITCM, adr&0x7FFF, val);
		return ;
	}

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
	{
		addon.write32(adr, val);
		return;
	}

	/*if((adr&0x0F000000)==0x05000000)
	{
		int zzz=9;
	}*/

	adr &= 0x0FFFFFFF;

#if 0
	if ((adr & 0xFF800000) == 0x04800000) {
		// access to non regular hw registers
		// return to not overwrite valid data
		return ;
	}
#endif

	GXDS_LAZY_IO_BARRIER(adr);   // item 13j, see _MMU_ARM9_write08

	if((adr>>24)==4)
	{

		// MightyMax: no need to do several ifs, when only one can happen
		// switch/case instead
		// both comparison >=,< per if can be replaced by one bit comparison since
		// they are 2^4 aligned and 2^4n wide
		// this looks ugly but should reduce load on register writes, they are done as 
		// lookups by the compiler
		switch (adr >> 4)
		{
			case 0x400033:		//edge color table
				T1WriteLong(MMU.ARM9_REG, adr & 0xFFF, val);
				return;
			case 0x400036:		//fog table
			case 0x400037:
				T1WriteLong(MMU.ARM9_REG, adr & 0xFFF, val);
				return;

			case 0x400038:
			case 0x400039:
			case 0x40003A:
			case 0x40003B:		//toon table
				T1WriteLong(MMU.ARM9_REG, adr & 0xFFF, val);
				gfx3d_UpdateToonTable((adr & 0x3F) >> 1, val);
				return;

			case 0x400040:
			case 0x400041:
			case 0x400042:
			case 0x400043:		// FIFO Commands
				T1WriteLong(MMU.ARM9_REG, adr & 0xFFF, val);
				gfx3d_sendCommandToFIFO(val);
				return;
				
			case 0x400044:
			case 0x400045:
			case 0x400046:
			case 0x400047:
			case 0x400048:
			case 0x400049:
			case 0x40004A:
			case 0x40004B:
			case 0x40004C:
			case 0x40004D:
			case 0x40004E:
			case 0x40004F:
			case 0x400050:
			case 0x400051:
			case 0x400052:
			case 0x400053:
			case 0x400054:
			case 0x400055:
			case 0x400056:
			case 0x400057:
			case 0x400058:
			case 0x400059:
			case 0x40005A:
			case 0x40005B:
			case 0x40005C:		// Individual Commands
				T1WriteLong(MMU.ARM9_REG, adr & 0xFFF, val);
				gfx3d_sendCommand(adr, val);
				return;

			default:
				break;
		}

		if(MMU_new.is_dma(adr)) { 
			MMU_new.write_dma(ARMCPU_ARM9,32,adr,val);
			return;
		}

		switch(adr)
		{
			case eng_3D_GXSTAT:
				MMU_new.gxstat.write32(val);
				break;
			case REG_DISPA_BG2XL:
				MainScreen.gpu->setAffineStart(2,0,val);
				return;
			case REG_DISPA_BG2YL:
				MainScreen.gpu->setAffineStart(2,1,val);
				return;
			case REG_DISPB_BG2XL:
				SubScreen.gpu->setAffineStart(2,0,val);
				return;
			case REG_DISPB_BG2YL:
				SubScreen.gpu->setAffineStart(2,1,val);
				return;
			case REG_DISPA_BG3XL:
				MainScreen.gpu->setAffineStart(3,0,val);
				return;
			case REG_DISPA_BG3YL:
				MainScreen.gpu->setAffineStart(3,1,val);
				return;
			case REG_DISPB_BG3XL:
				SubScreen.gpu->setAffineStart(3,0,val);
				return;
			case REG_DISPB_BG3YL:
				SubScreen.gpu->setAffineStart(3,1,val);
				return;

			// Alpha test reference value - Parameters:1
			case eng_3D_ALPHA_TEST_REF:
			{
				T1WriteLong(MMU.ARM9_REG, 0x340, val);
				gfx3d_glAlphaFunc(val);
				return;
			}
			// Clear background color setup - Parameters:2
			case eng_3D_CLEAR_COLOR:
			{
				T1WriteLong(MMU.ARM9_REG, 0x350, val);
				gfx3d_glClearColor(val);
				return;
			}
			// Clear background depth setup - Parameters:2
			case eng_3D_CLEAR_DEPTH:
			{
				T1WriteLong(MMU.ARM9_REG, 0x354, val);
				gfx3d_glClearDepth(val);
				return;
			}
			// Fog Color - Parameters:4b
			case 0x04000358:
			{
				T1WriteLong(MMU.ARM9_REG, 0x358, val);
				gfx3d_glFogColor(val);
				return;
			}
			case 0x0400035C:
			{
				T1WriteLong(MMU.ARM9_REG, 0x35C, val);
				gfx3d_glFogOffset(val);
				return;
			}

			case REG_DISPA_WININ: 	 
			{
				GPU_setWININ(MainScreen.gpu, val & 0xFFFF) ; 	 
				GPU_setWINOUT16(MainScreen.gpu, (val >> 16) & 0xFFFF) ; 	 
	            break;
			}
			case REG_DISPB_WININ:
			{
				GPU_setWININ(SubScreen.gpu, val & 0xFFFF) ; 	 
				GPU_setWINOUT16(SubScreen.gpu, (val >> 16) & 0xFFFF) ; 	 
	            break;
			}

			case REG_DISPA_WIN0H:
			{
				GPU_setWIN0_H(MainScreen.gpu, val&0xFFFF);
				GPU_setWIN1_H(MainScreen.gpu, val>>16);
				break;
			}
			case REG_DISPA_WIN0V:
			{
				GPU_setWIN0_V(MainScreen.gpu, val&0xFFFF);
				GPU_setWIN1_V(MainScreen.gpu, val>>16);
				break;
			}
			case REG_DISPB_WIN0H:
			{
				GPU_setWIN0_H(SubScreen.gpu, val&0xFFFF);
				GPU_setWIN1_H(SubScreen.gpu, val>>16);
				break;
			}
			case REG_DISPB_WIN0V:
			{
				GPU_setWIN0_V(SubScreen.gpu, val&0xFFFF);
				GPU_setWIN1_V(SubScreen.gpu, val>>16);
				break;
			}

			case REG_DISPA_MASTERBRIGHT:
				GPU_setMasterBrightness(MainScreen.gpu, val & 0xFFFF);
				break;
			case REG_DISPB_MASTERBRIGHT:
				GPU_setMasterBrightness(SubScreen.gpu, val & 0xFFFF);
				break;

			case REG_DISPA_BLDCNT:
			{
				GPU_setBLDCNT   (MainScreen.gpu,val&0xffff);
				MainScreen.gpu->setBLDALPHA(val>>16);
				break;
			}
			case REG_DISPB_BLDCNT:
			{
				GPU_setBLDCNT   (SubScreen.gpu,val&0xffff);
				SubScreen.gpu->setBLDALPHA(val>>16);
				break;
			}
			case REG_DISPA_DISPCNT :
				GPU_setVideoProp(MainScreen.gpu, val);
				//GPULOG("MAIN INIT 32B %08X\r\n", val);
				T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0, val);
				return;
				
			case REG_DISPB_DISPCNT : 
				GPU_setVideoProp(SubScreen.gpu, val);
				//GPULOG("SUB INIT 32B %08X\r\n", val);
				T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x1000, val);
				return;

			case REG_VRAMCNTA:
				MMU_VRAMmapControl(adr-REG_VRAMCNTA, val & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+1, (val >> 8) & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+2, (val >> 16) & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+3, (val >> 24) & 0xFF);
				break;
			case REG_VRAMCNTE:
				MMU_VRAMmapControl(adr-REG_VRAMCNTA, val & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+1, (val >> 8) & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+2, (val >> 16) & 0xFF);
				/* Update WRAMSTAT at the ARM7 side */
				T1WriteByte(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x241, (val >> 24) & 0xFF);
				MMU_SetWRAMCNT((val >> 24) & 0xFF);
				break;
			case REG_VRAMCNTH:
				MMU_VRAMmapControl(adr-REG_VRAMCNTA, val & 0xFF);
				MMU_VRAMmapControl(adr-REG_VRAMCNTA+1, (val >> 8) & 0xFF);
				break;

			case REG_IME : arm9WriteIME32(val); return;
			case REG_IE :  arm9WriteIE32(val);  return;
			case REG_IF :  arm9WriteIF32(val);  return;

            case REG_TM0CNTL:
            case REG_TM1CNTL:
            case REG_TM2CNTL:
            case REG_TM3CNTL:
			{
				int timerIndex = (adr>>2)&0x3;
				MMU.timerReload[ARMCPU_ARM9][timerIndex] = (u16)val;
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & 0xFFF, val);
				write_timer(ARMCPU_ARM9, timerIndex, val>>16);
				return;
			}

            case REG_DIVDENOM :
				{
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x298, val);
					execdiv();
					return;
				}
			case REG_DIVDENOM+4 :
				{
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x29C, val);
					execdiv();
					return;
				}

			case REG_SQRTPARAM :
			{
				T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2B8, val);
				execsqrt();
				return;
			}
			case REG_SQRTPARAM+4 :
			{
				T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x2BC, val);
				execsqrt();
				return;
			}
			case REG_IPCSYNC :
				MMU_IPCSync(ARMCPU_ARM9, val);
				return;
			case REG_IPCFIFOCNT :
				IPC_FIFOcnt(ARMCPU_ARM9, (u16)val);
				return;

			case REG_IPCFIFOSEND :
				IPC_FIFOsend(ARMCPU_ARM9, val);
				return;

           
			case REG_GCROMCTRL :
				MMU_writeToGCControl<ARMCPU_ARM9>(val);
				return;
			case REG_DISPA_DISPCAPCNT :
				//INFO("MMU write32: REG_DISPA_DISPCAPCNT 0x%X\n", val);
				GPU_set_DISPCAPCNT(val);
				T1WriteLong(MMU.ARM9_REG, 0x64, val);
				return;
				
			case REG_DISPA_BG0CNT :
				GPU_setBGProp(MainScreen.gpu, 0, (val&0xFFFF));
				GPU_setBGProp(MainScreen.gpu, 1, (val>>16));
				//if((val>>16)==0x400) emu_halt();
				T1WriteLong(MMU.ARM9_REG, 8, val);
				return;
			case REG_DISPA_BG2CNT :
					GPU_setBGProp(MainScreen.gpu, 2, (val&0xFFFF));
					GPU_setBGProp(MainScreen.gpu, 3, (val>>16));
					T1WriteLong(MMU.ARM9_REG, 0xC, val);
				return;
			case REG_DISPB_BG0CNT :
					GPU_setBGProp(SubScreen.gpu, 0, (val&0xFFFF));
					GPU_setBGProp(SubScreen.gpu, 1, (val>>16));
					T1WriteLong(MMU.ARM9_REG, 0x1008, val);
				return;
			case REG_DISPB_BG2CNT :
					GPU_setBGProp(SubScreen.gpu, 2, (val&0xFFFF));
					GPU_setBGProp(SubScreen.gpu, 3, (val>>16));
					T1WriteLong(MMU.ARM9_REG, 0x100C, val);
				return;
			case REG_DISPA_DISPMMEMFIFO:
			{
				DISP_FIFOsend(val);
				return;
			}
		}

		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][adr>>20], val);
		return;
	}

	// Stage 0 dirty tagging for the DS
	// Engine B GX compositor (source/gx/gx_ds_engineb_render.cpp). This
	// MMU_LCDmap() tail is the single point every CPU *and* DMA write
	// to palette RAM / VRAM / OAM funnels through regardless of access
	// width (DmaController::doCopy() routes through _MMU_write16/32,
	// which reach this same function), so tagging here is the
	// design-doc's "tagged at the MMU write site, no separate
	// dirty-flag subsystem" decision -- the same shape gxMarkGbaDirty()
	// already uses on the GBA side. Marked BEFORE MMU_LCDmap() rewrites
	// `adr` into LCDC space, so the classifier sees the real 0x05/0x06/
	// 0x07 region address.
	// Task gxfast-perf: a write that leaves the bytes unchanged (games rewrite palette
	// entries with the value they already hold, e.g. SM64DS mid-frame) changes nothing
	// any renderer reads, so it is dropped before the marking: no lazy-2D barrier, no
	// dirty tag, no `midframewrite` compositor bail. Exact.
	const u32 gxRawAdr = adr;
	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM9>(adr, unmapped);
	if(!unmapped) GXDS_CAP_TOUCH(adr, 4);   // task ph-capgpu: before the same-value compare below reads it
	if(gxRawAdr >= 0x05000000 && gxRawAdr < 0x08000000) {
		if(unmapped) { gxDsMarkWrite(gxRawAdr, 4); return; }
		if(T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][adr>>20], adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20]) == val) return;
		gxDsMarkWrite(gxRawAdr, 4);
	}
	if(unmapped) return;
	// VRAM dirtiness is tracked in LCDC space, i.e. by the
	// address MMU_LCDmap() just resolved (the same arithmetic MMU_gpu_map() uses for the
	// GX bake's reads), not by the pre-map ARM9 address. A write to a mirrored/remapped
	// page lands on exactly the LCDC bytes a bake reads. Unmapped writes returned above.
	if(adr - 0x06000000u < 0xA4000u) gxDsMarkVram(adr - 0x06000000u, 4);

	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [shash]
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][adr>>20], adr&MMU.MMU_MASK[ARMCPU_ARM9][adr>>20], val);
}

//================================================= MMU ARM9 read 08
u8 FASTCALL _MMU_ARM9_read08(u32 adr)
{
	mmu_log_debug_ARM9(adr, "(read08) 0x%02X", MMU.MMU_MEM[ARMCPU_ARM9][(adr>>20)&0xFF][adr&MMU.MMU_MASK[ARMCPU_ARM9][(adr>>20)&0xFF]]);

	if(adr<0x02000000)
		return T1ReadByte(MMU.ARM9_ITCM, adr&0x7FFF);

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
		return addon.read08(adr);

	adr &= 0x0FFFFFFF;

	if (adr >> 24 == 4)
	{	//Address is an IO register

		if(MMU_new.is_dma(adr)) return MMU_new.read_dma(ARMCPU_ARM9,8,adr);

		switch(adr)
		{
			case eng_3D_GXSTAT:
				return MMU_new.gxstat.read(8,adr);
			case REG_IE: case REG_IE+1: case REG_IE+2: case REG_IE+3:
				return (u8)(MMU.reg_IE[ARMCPU_ARM9] >> ((adr & 3) * 8));
			case REG_IF: case REG_IF+1: case REG_IF+2: case REG_IF+3:
				return (u8)(MMU.reg_IF[ARMCPU_ARM9] >> ((adr & 3) * 8));
		}
	}

	bool unmapped;	
	adr = MMU_LCDmap<ARMCPU_ARM9>(adr, unmapped);
	if(unmapped) return 0;
	GXDS_CAP_TOUCH(adr, 1);   // task ph-capgpu: a capture still in its GX copy

	return MMU.MMU_MEM[ARMCPU_ARM9][(adr>>20)&0xFF][adr&MMU.MMU_MASK[ARMCPU_ARM9][(adr>>20)&0xFF]];
}

//================================================= MMU ARM9 read 16
u16 FASTCALL _MMU_ARM9_read16(u32 adr)
{    
	adr &= ~1u; // the bus ignores the low bit; DMA/BIOS-HLE callers may pass guest-unaligned addresses

	mmu_log_debug_ARM9(adr, "(read16) 0x%04X", T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][adr >> 20], adr & MMU.MMU_MASK[ARMCPU_ARM9][adr >> 20]));

	if(adr<0x02000000)
		return T1ReadWord_guaranteedAligned(MMU.ARM9_ITCM, adr & 0x7FFE);	

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
		return addon.read16(adr);

	adr &= 0x0FFFFFFE;

	if (adr >> 24 == 4)
	{
		if(MMU_new.is_dma(adr)) return MMU_new.read_dma(ARMCPU_ARM9,16,adr); 

		// Address is an IO register
		switch(adr)
		{
			case eng_3D_GXSTAT:
				return MMU_new.gxstat.read(16,adr);

			// ============================================= 3D
			case eng_3D_RAM_COUNT:
				return 0;
				//almost worthless for now
				//return (gfx3d_GetNumPolys());
			case eng_3D_RAM_COUNT+2:
				return 0;
				//almost worthless for now
				//return (gfx3d_GetNumVertex());
			// ============================================= 3D end
			case REG_IME :
				return (u16)MMU.reg_IME[ARMCPU_ARM9];
				
			case REG_IE :
				return (u16)MMU.reg_IE[ARMCPU_ARM9];
			case REG_IE + 2 :
				return (u16)(MMU.reg_IE[ARMCPU_ARM9]>>16);
				
			case REG_IF :
				return (u16)MMU.reg_IF[ARMCPU_ARM9];
			case REG_IF + 2 :
				return (u16)(MMU.reg_IF[ARMCPU_ARM9]>>16);

			case REG_TM0CNTL :
			case REG_TM1CNTL :
			case REG_TM2CNTL :
			case REG_TM3CNTL :
				return read_timer(ARMCPU_ARM9,(adr&0xF)>>2);

			case REG_AUXSPICNT:
				return MMU.AUX_SPI_CNT;

			case 0x04000130:
			case 0x04000136:
				//not sure whether these should trigger from byte reads
				LagFrameFlag=0;
				break;
			
			case REG_POSTFLG :
				return 1;

		}

		return  T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][adr >> 20]);
	}

	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM9>(adr,unmapped);
	if(unmapped) return 0;
	GXDS_CAP_TOUCH(adr, 2);
	
	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF
	return T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][adr >> 20], adr & MMU.MMU_MASK[ARMCPU_ARM9][adr >> 20]); 
}

//================================================= MMU ARM9 read 32
u32 FASTCALL _MMU_ARM9_read32(u32 adr)
{
	adr &= ~3u; // see _MMU_ARM9_read16

	mmu_log_debug_ARM9(adr, "(read32) 0x%08X", T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][adr >> 20], adr & MMU.MMU_MASK[ARMCPU_ARM9][adr>>20]));

	if(adr<0x02000000) 
		return T1ReadLong_guaranteedAligned(MMU.ARM9_ITCM, adr&0x7FFC);

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
		return addon.read32(adr);

	adr &= 0x0FFFFFFC;

	// Address is an IO register
	if((adr >> 24) == 4)
	{
		if(MMU_new.is_dma(adr)) return MMU_new.read_dma(ARMCPU_ARM9,32,adr); 

		switch(adr)
		{
			case eng_3D_CLIPMTX_RESULT:
			case eng_3D_CLIPMTX_RESULT+4:
			case eng_3D_CLIPMTX_RESULT+8:
			case eng_3D_CLIPMTX_RESULT+12:
			case eng_3D_CLIPMTX_RESULT+16:
			case eng_3D_CLIPMTX_RESULT+20:
			case eng_3D_CLIPMTX_RESULT+24:
			case eng_3D_CLIPMTX_RESULT+28:
			case eng_3D_CLIPMTX_RESULT+32:
			case eng_3D_CLIPMTX_RESULT+36:
			case eng_3D_CLIPMTX_RESULT+40:
			case eng_3D_CLIPMTX_RESULT+44:
			case eng_3D_CLIPMTX_RESULT+48:
			case eng_3D_CLIPMTX_RESULT+52:
			case eng_3D_CLIPMTX_RESULT+56:
			case eng_3D_CLIPMTX_RESULT+60:
			{
				//LOG("4000640h..67Fh - CLIPMTX_RESULT - Read Current Clip Coordinates Matrix (R)");
				return gfx3d_GetClipMatrix ((adr-0x04000640)/4);
			}
			case eng_3D_VECMTX_RESULT:
			case eng_3D_VECMTX_RESULT+4:
			case eng_3D_VECMTX_RESULT+8:
			case eng_3D_VECMTX_RESULT+12:
			case eng_3D_VECMTX_RESULT+16:
			case eng_3D_VECMTX_RESULT+20:
			case eng_3D_VECMTX_RESULT+24:
			case eng_3D_VECMTX_RESULT+28:
			case eng_3D_VECMTX_RESULT+32:
			{
				//LOG("4000680h..6A3h - VECMTX_RESULT - Read Current Directional Vector Matrix (R)");
				return gfx3d_GetDirectionalMatrix ((adr-0x04000680)/4);
			}

			case eng_3D_RAM_COUNT:
			{
				return (gfx3d_GetNumPolys()) | ((gfx3d_GetNumVertex()) << 16);
				//LOG ("read32 - RAM_COUNT -> 0x%X", ((u32 *)(MMU.MMU_MEM[ARMCPU_ARM9][(adr>>20)&0xFF]))[(adr&MMU.MMU_MASK[ARMCPU_ARM9][(adr>>20)&0xFF])>>2]);
			}

			case eng_3D_POS_RESULT:
			case eng_3D_POS_RESULT+4:
			case eng_3D_POS_RESULT+8:
			case eng_3D_POS_RESULT+12:
			{
				return gfx3d_glGetPosRes((adr & 0xF) >> 2);
			}
			case eng_3D_GXSTAT:
				return MMU_new.gxstat.read(32,adr);
			//	======================================== 3D end

			
			case REG_IME :
				return MMU.reg_IME[ARMCPU_ARM9];
			case REG_IE :
				return MMU.reg_IE[ARMCPU_ARM9];
			case REG_IF :
				return MMU.reg_IF[ARMCPU_ARM9];
			case REG_IPCFIFORECV :
				return IPC_FIFOrecv(ARMCPU_ARM9);
			case REG_TM0CNTL :
			case REG_TM1CNTL :
			case REG_TM2CNTL :
			case REG_TM3CNTL :
				{
					u32 val = T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], (adr + 2) & 0xFFF);
					return MMU.timer[ARMCPU_ARM9][(adr&0xF)>>2] | (val<<16);
				}	

			case REG_GCDATAIN:
				return MMU_readFromGCFast<ARMCPU_ARM9>();
		}
		return T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM9][(adr >> 20)]);
	}
	
	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM9>(adr,unmapped);
	if(unmapped) return 0;
	GXDS_CAP_TOUCH(adr, 4);

	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [zeromus, inspired by shash]
	return T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM9][(adr >> 20)], adr & MMU.MMU_MASK[ARMCPU_ARM9][(adr >> 20)]);
}
//================================================================================================== ARM7 *
//=========================================================================================================
//=========================================================================================================
// The 32-bit IME / IE / IF writes (defined with the write32 code), for the byte writes.
static FORCEINLINE void arm7WriteIME32(u32 val);
static FORCEINLINE void arm7WriteIE32(u32 val);
static FORCEINLINE void arm7WriteIF32(u32 val);

//================================================= MMU ARM7 write 08
void FASTCALL _MMU_ARM7_write08(u32 adr, u8 val)
{

	mmu_log_debug_ARM7(adr, "(write08) 0x%02X", val);


	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
	{
		addon.write08(adr, val);
		return;
	}

	adr &= 0x0FFFFFFF;
    // This is bad, remove it
	if ((adr>=0x04000400)&&(adr<0x0400051D)) 
	{
		SPU_WriteByte(adr, val);
		return;
    }

	adr &= 0x0FFFFFFF;

	if(adr == 0x04000301)
	{
		switch(val)
		{
		case 0xC0: NDS_Sleep(); break;
		default: break;
		}
	}

	if ((adr & 0xFF800000) == 0x04800000)
	{
		/* is wifi hardware, dont intermix with regular hardware registers */
		// 8-bit writes to wifi I/O and RAM are ignored
		// Reference: http://nocash.emubase.de/gbatek.htm#dswifiiomap
		return;
	}

	if (adr >> 24 == 4)
	{
		if(MMU_new.is_dma(adr)) { MMU_new.write_dma(ARMCPU_ARM7,8,adr,val); return; }

		switch(adr)
		{
			case REG_RTC:
				rtcWrite(val);
				return;

			case REG_AUXSPICNT:
				write_auxspicnt(9,8,0,val);
				return;
			case REG_AUXSPICNT+1:
				write_auxspicnt(9,8,1,val);
				return;

			// IME, and IE / IF byte by byte (a byte store to IF acknowledges its flags)
			case REG_IME: arm7WriteIME32(val); return;
			case REG_IME+1: case REG_IME+2: case REG_IME+3: return;
			case REG_IE: case REG_IE+1: case REG_IE+2: case REG_IE+3:
				{
					const u32 shift = (adr & 3) * 8;
					arm7WriteIE32((MMU.reg_IE[ARMCPU_ARM7] & ~(0xFFu << shift)) | ((u32)val << shift));
					return;
				}
			case REG_IF: case REG_IF+1: case REG_IF+2: case REG_IF+3:
				arm7WriteIF32((u32)val << ((adr & 3) * 8));
				return;
		}
	}

	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM7>(adr,unmapped);
	if(unmapped) return;
	
	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [shash]
	MMU.MMU_MEM[ARMCPU_ARM7][adr>>20][adr&MMU.MMU_MASK[ARMCPU_ARM7][adr>>20]]=val;
#ifdef DIIS_JIT
	// P4: catch-all SMC guard for every ARM7-sourced write this function's
	// earlier special cases didn't already return out of (interpreter stores,
	// ARM7 DMA, BIOS-HLE) -- covers bank 0x03 (shared WRAM / ARM7_ERAM), where
	// the JIT's own inline guard (jit_trace.cpp emitSmcCheckAndBail) can't help
	// because most ARM7 code executing today is ARM-mode (no JIT front-end,
	// P7) and thus never goes through a compiled store at all. Harmless
	// no-op for addresses no block was ever registered against --
	// invalidateSMCTarget() just walks an empty page-registry bucket.
	// Skipped outright in Interpreter mode (F1 -- see _MMU_write08, MMU.h).
	if (g_jitOn) jitInvalidateSMC(adr);
#endif
}

//================================================= MMU ARM7 write 16
// SPICNT / SPIDATA (power manager, firmware, touchscreen / microphone), shared by
// _MMU_ARM7_write16() and the JIT slow-path shortcut MMU_ARM7_hotWrite().
static FORCEINLINE void arm7WriteSPI16(u32 adr, u16 val)
{
	switch(adr)
	{
	case REG_SPICNT :
		{
			int reset_firmware = 1;

			if ( ((MMU.SPI_CNT >> 8) & 0x3) == 1) 
			{
				if ( ((val >> 8) & 0x3) == 1) 
				{
					if ( BIT11(MMU.SPI_CNT)) 
					{
						// select held
						reset_firmware = 0;
					}
				}
			}

				//MMU.fw.com == 0; // reset fw device communication
			if ( reset_firmware) 
			{
			  // reset fw device communication
			  fw_reset_com(&MMU.fw);
			}
			MMU.SPI_CNT = val;
			
			T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_SPICNT >> 20) & 0xff], REG_SPICNT & 0xfff, val);
		}
		return;
		
	case REG_SPIDATA :
		{
			u16 spicnt;

			if(val!=0)
				MMU.SPI_CMD = val;
	
			spicnt = T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_SPICNT >> 20) & 0xff], REG_SPICNT & 0xfff);

			switch((spicnt >> 8) & 0x3)
			{
				case 0 :
					{
						if(!MMU.powerMan_CntRegWritten)
						{
							MMU.powerMan_CntReg = (val & 0xFF);
							MMU.powerMan_CntRegWritten = TRUE;
						}
						else
						{
							//(let's start with emulating a DS lite, since it is the more complex case)
							if(MMU.powerMan_CntReg & 0x80)
							{
								//read
								val = MMU.powerMan_Reg[MMU.powerMan_CntReg & 0x3];
							}
							else
							{
								//write
								MMU.powerMan_Reg[MMU.powerMan_CntReg & 0x3] = (u8)val;
							}

							MMU.powerMan_CntRegWritten = FALSE;
						}
					}
				break;
				
				case 1 : /* firmware memory device */
					if((spicnt & 0x3) != 0)      /* check SPI baudrate (must be 4mhz) */
					{
						T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_SPIDATA >> 20) & 0xff], REG_SPIDATA & 0xfff, 0);
						break;
					}
					T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_SPIDATA >> 20) & 0xff], REG_SPIDATA & 0xfff, fw_transfer(&MMU.fw, (u8)val));
				return;
				
				case 2 :
					//printf("%08X\n",MMU.SPI_CMD);
					switch(MMU.SPI_CMD & 0x70)
					{
						case 0x00 :
							val = 0;
							break;
						case 0x10 :
							//emu_halt();
							if(spicnt & 0x800)
							{
								if(partie)
								{
									val = ((nds.touchY<<3)&0x7FF);
									partie = 0;
									//emu_halt();
									break;
								}
								val = (nds.touchY>>5);
								partie = 1;
								break;
							}
						val = ((nds.touchY<<3)&0x7FF);
						partie = 1;
						break;
						case 0x20 :
							val = 0;
							break;
						case 0x30 : //Z1
							val = 0;
							break;
						case 0x40 : //Z2
							val = 0;
							break;
						case 0x50 :
							if(spicnt & 0x800)
							{
								if(partie)
								{
									val = ((nds.touchX<<3)&0x7FF);
									partie = 0;
									break;
								}
								val = (nds.touchX>>5);
								partie = 1;
								break;
							}
							val = ((nds.touchX<<3)&0x7FF);
							partie = 1;
							break;
						case 0x60 :
							val = Mic_Transfer((u8)val);
							break;
						case 0x70 :
							val = 0;
							break;
				}
				break;
				
				case 3 :
				/* NOTICE: Device 3 of SPI is reserved (unused and unusable) */
				break;
			}
		}

		T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_SPIDATA >> 20) & 0xff], REG_SPIDATA & 0xfff, val);
		return;
	}
}

void FASTCALL _MMU_ARM7_write16(u32 adr, u16 val)
{

	mmu_log_debug_ARM7(adr, "(write16) 0x%04X", val);

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
	{
		addon.write16(adr, val);
		return;
	}

	//wifi mac access
	if ((adr>=0x04800000)&&(adr<0x05000000))
	{
		WIFI_write16(adr,val);
		T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][0x48], adr&MMU.MMU_MASK[ARMCPU_ARM7][0x48], val);
		return;
	}

	adr &= 0x0FFFFFFF;

	// This is bad, remove it
	if ((adr>=0x04000400)&&(adr<0x0400051D))
	{
		SPU_WriteWord(adr, val);
		return;
	}

	if((adr >> 24) == 4)
	{
		if(MMU_new.is_dma(adr)) { MMU_new.write_dma(ARMCPU_ARM7,16,adr,val); return; }

		//Address is an IO register
		switch(adr)
		{
			case REG_RTC:
				rtcWrite(val);
				break;

			case REG_EXMEMCNT:
			{
				u16 remote_proc = T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x204);
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x204, (val & 0x7F) | (remote_proc & 0xFF80));
			}
			return;

			case REG_AUXSPICNT:
				write_auxspicnt(7,16,0,val);
			return;

			case REG_AUXSPIDATA:
				if(val!=0)
				   MMU.AUX_SPI_CMD = val & 0xFF;

				//T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_AUXSPIDATA >> 20) & 0xff], REG_AUXSPIDATA & 0xfff, bm_transfer(&MMU.bupmem, val));
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][(REG_AUXSPIDATA >> 20) & 0xff], REG_AUXSPIDATA & 0xfff, MMU_new.backupDevice.data_command((u8)val,ARMCPU_ARM7));
			return;

			case REG_SPICNT :
			case REG_SPIDATA :
				arm7WriteSPI16(adr, val);
				return;

				/* NOTICE: Perhaps we have to use gbatek-like reg names instead of libnds-like ones ...*/
				
			case REG_IME : 
				{
					NDS_Reschedule();
					u32 old_val = MMU.reg_IME[ARMCPU_ARM7];
					u32 new_val = val & 1;
					MMU.reg_IME[ARMCPU_ARM7] = new_val;
					T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x208, val);
#ifndef NEW_IRQ
					if ( new_val && old_val != new_val) 
					{
						/* raise an interrupt request to the CPU if needed */
						if ( MMU.reg_IE[ARMCPU_ARM7] & MMU.reg_IF[ARMCPU_ARM7])
						{
							NDS_ARM7.waitIRQ = FALSE;
						}
					}
#endif
				return;
				}
			case REG_IE :
				NDS_Reschedule();
				MMU.reg_IE[ARMCPU_ARM7] = (MMU.reg_IE[ARMCPU_ARM7]&0xFFFF0000) | val;
#ifndef NEW_IRQ
				if ( MMU.reg_IME[ARMCPU_ARM7]) 
				{
					/* raise an interrupt request to the CPU if needed */
					if ( MMU.reg_IE[ARMCPU_ARM7] & MMU.reg_IF[ARMCPU_ARM7]) 
					{
						NDS_ARM7.waitIRQ = FALSE;
					}
				}
#endif
				return;
			case REG_IE + 2 :
				NDS_Reschedule();
				//emu_halt();
				MMU.reg_IE[ARMCPU_ARM7] = (MMU.reg_IE[ARMCPU_ARM7]&0xFFFF) | (((u32)val)<<16);
#ifndef NEW_IRQ
				if ( MMU.reg_IME[ARMCPU_ARM7]) 
				{
					/* raise an interrupt request to the CPU if needed */
					if ( MMU.reg_IE[ARMCPU_ARM7] & MMU.reg_IF[ARMCPU_ARM7]) 
					{
						NDS_ARM7.waitIRQ = FALSE;
					}
				}
#endif
				return;
				
			case REG_IF :
				NDS_Reschedule();
				//emu_halt();
				RTD(rtdAck(ARMCPU_ARM7, val);)
				MMU.reg_IF[ARMCPU_ARM7] &= (~((u32)val)); 
				return;
			case REG_IF + 2 :
				NDS_Reschedule();
				//emu_halt();
				RTD(rtdAck(ARMCPU_ARM7, (u32)val << 16);)
				MMU.reg_IF[ARMCPU_ARM7] &= (~(((u32)val)<<16));
				return;
				
            case REG_IPCSYNC :
				MMU_IPCSync(ARMCPU_ARM7, val);
				return;

			case REG_IPCFIFOCNT :
				IPC_FIFOcnt(ARMCPU_ARM7, val);
				return;
            case REG_TM0CNTL :
            case REG_TM1CNTL :
            case REG_TM2CNTL :
            case REG_TM3CNTL :
				MMU.timerReload[ARMCPU_ARM7][(adr>>2)&3] = val;
				return;
			case REG_TM0CNTH :
			case REG_TM1CNTH :
			case REG_TM2CNTH :
			case REG_TM3CNTH :
			{
				int timerIndex	= ((adr-2)>>2)&0x3;
				write_timer(ARMCPU_ARM7, timerIndex, val);
				return;
			}

		}

		T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][0x40], adr&MMU.MMU_MASK[ARMCPU_ARM7][adr>>20], val); 
		return;
	}

	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM7>(adr,unmapped);
	if(unmapped) return;

	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [shash]
	T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][adr>>20], adr&MMU.MMU_MASK[ARMCPU_ARM7][adr>>20], val);
#ifdef DIIS_JIT
	if (g_jitOn) jitInvalidateSMC(adr); // see _MMU_ARM7_write08's comment
#endif
}
//================================================= MMU ARM7 write 32
// Task ph-arm7: the ARM7 IME / IE / IF 32-bit write bodies, shared by
// _MMU_ARM7_write32() and the JIT slow-path shortcut MMU_ARM7_irqWrite32().
static FORCEINLINE void arm7WriteIME32(u32 val)
{
	NDS_Reschedule();
	u32 old_val = MMU.reg_IME[ARMCPU_ARM7];
	u32 new_val = val & 1;
	MMU.reg_IME[ARMCPU_ARM7] = new_val;
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM7][0x40], 0x208, val);
#ifndef NEW_IRQ
	if ( new_val && old_val != new_val)
	{
		// raise an interrupt request to the CPU if needed
		if ( MMU.reg_IE[ARMCPU_ARM7] & MMU.reg_IF[ARMCPU_ARM7])
		{
			NDS_ARM7.waitIRQ = FALSE;
		}
	}
#endif
}

static FORCEINLINE void arm7WriteIE32(u32 val)
{
	NDS_Reschedule();
	MMU.reg_IE[ARMCPU_ARM7] = val;
#ifndef NEW_IRQ
	if ( MMU.reg_IME[ARMCPU_ARM7])
	{
		/* raise an interrupt request to the CPU if needed */
		if ( MMU.reg_IE[ARMCPU_ARM7] & MMU.reg_IF[ARMCPU_ARM7])
		{
			NDS_ARM7.waitIRQ = FALSE;
		}
	}
#endif
}

static FORCEINLINE void arm7WriteIF32(u32 val)
{
	NDS_Reschedule();
	RTD(rtdAck(ARMCPU_ARM7, val);)
	MMU.reg_IF[ARMCPU_ARM7] &= (~val);
}

// JIT slow-path shortcuts (jit_arm7_profile.cpp) for the hot ARM7 I/O registers, adr in
// 0x04000000-0x04000FFF: 32-bit IME / IE / IF (the game's ARM7 IRQ dispatcher makes several
// per IRQ), 16-bit IME, and 16-bit SPICNT / SPIDATA (the SDK's touchscreen / microphone
// sampling: Spirit Tracks' 8 kHz mic timer IRQ makes ~10 SPI accesses per sample, ~1500 a
// frame). Each is handled exactly as _MMU_read*/_MMU_write*<ARMCPU_ARM7>() would (none is a
// DMA register, so the is_dma() test never matches them), skipping the generic region and
// I/O decode. Size-aligned accesses only. Return false (nothing done) for anything else;
// the caller then takes the normal path.
bool MMU_ARM7_hotRead(u32 adr, u32 size, u32* out)
{
	if (size == 2) {
		if (adr == REG_SPICNT || adr == REG_SPIDATA) {
			*out = T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM7][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM7][0x40]);
			return true;
		}
		if (adr != REG_IME) return false;
		*out = (u16)MMU.reg_IME[ARMCPU_ARM7];
		return true;
	}
	if (size != 4) return false;
	switch (adr) {
		case REG_IME: *out = MMU.reg_IME[ARMCPU_ARM7]; return true;
		case REG_IE:  *out = MMU.reg_IE[ARMCPU_ARM7];  return true;
		case REG_IF:  *out = MMU.reg_IF[ARMCPU_ARM7];  return true;
		default:      return false;
	}
}

bool MMU_ARM7_hotWrite(u32 adr, u32 val, u32 size)
{
	if (size == 2) {
		if (adr == REG_SPICNT || adr == REG_SPIDATA) { arm7WriteSPI16(adr, (u16)val); return true; }
		if (adr != REG_IME) return false;
		arm7WriteIME32((u16)val);                // _MMU_ARM7_write16's REG_IME case, same code
		return true;
	}
	if (size != 4) return false;
	if (adr == REG_IME)     arm7WriteIME32(val);
	else if (adr == REG_IE) arm7WriteIE32(val);
	else if (adr == REG_IF) arm7WriteIF32(val);
	else return false;
	return true;
}

void FASTCALL _MMU_ARM7_write32(u32 adr, u32 val)
{
	mmu_log_debug_ARM7(adr, "(write32) 0x%08X", val);


	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
	{
		addon.write32(adr, val);
		return;
	}

	if ((adr & 0xFF800000) == 0x04800000) 
	{
		// access to non regular hw registers
		// return to not overwrite valid data
		WIFI_write16(adr, val & 0xFFFF);
		WIFI_write16(adr+2, val >> 16);
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM7][0x48], adr&MMU.MMU_MASK[ARMCPU_ARM7][0x48], val);
		return;
	}

	adr &= 0x0FFFFFFF;

    // This is bad, remove it
    if ((adr>=0x04000400)&&(adr<0x0400051D))
    {
        SPU_WriteLong(adr, val);
        return;
    }

	if((adr>>24)==4)
	{
		if(MMU_new.is_dma(adr)) { MMU_new.write_dma(ARMCPU_ARM7,32,adr,val); return; }

		switch(adr)
		{
			case REG_RTC:
				rtcWrite((u16)val);
				break;

			case REG_IME : arm7WriteIME32(val); return;
			case REG_IE :  arm7WriteIE32(val);  return;
			case REG_IF :  arm7WriteIF32(val);  return;

            case REG_TM0CNTL:
            case REG_TM1CNTL:
            case REG_TM2CNTL:
            case REG_TM3CNTL:
			{
				int timerIndex = (adr>>2)&0x3;
				MMU.timerReload[ARMCPU_ARM7][timerIndex] = (u16)val;
				T1WriteWord(MMU.MMU_MEM[ARMCPU_ARM7][0x40], adr & 0xFFF, val);
				write_timer(ARMCPU_ARM7, timerIndex, val>>16);
				return;
			}


			case REG_IPCSYNC :
					MMU_IPCSync(ARMCPU_ARM7, val);
				return;
			case REG_IPCFIFOCNT :
				IPC_FIFOcnt(ARMCPU_ARM7, (u16)val);
				return;

			case REG_IPCFIFOSEND :
					IPC_FIFOsend(ARMCPU_ARM7, val);
				return;
			
			case REG_GCROMCTRL :
				MMU_writeToGCControl<ARMCPU_ARM7>(val);
				return;
		}
		T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM7][0x40], adr & MMU.MMU_MASK[ARMCPU_ARM7][adr>>20], val);
		return;
	}

	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM7>(adr,unmapped);
	if(unmapped) return;

	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [shash]
	T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM7][adr>>20], adr&MMU.MMU_MASK[ARMCPU_ARM7][adr>>20], val);
#ifdef DIIS_JIT
	if (g_jitOn) jitInvalidateSMC(adr); // see _MMU_ARM7_write08's comment
#endif
}

//================================================= MMU ARM7 read 08
u8 FASTCALL _MMU_ARM7_read08(u32 adr)
{

	mmu_log_debug_ARM7(adr, "(read08) 0x%02X", MMU.MMU_MEM[ARMCPU_ARM7][(adr>>20)&0xFF][adr&MMU.MMU_MASK[ARMCPU_ARM7][(adr>>20)&0xFF]]);


	// wifi mac access 
	if ((adr>=0x04800000)&&(adr<0x05000000))
	{
		if (adr & 1)
			return (WIFI_read16(adr-1) >> 8) & 0xFF;
		else
			return WIFI_read16(adr) & 0xFF;
	}

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
		return addon.read08(adr);

	if (adr == REG_RTC) return (u8)rtcRead();

	if (adr >> 24 == 4)
	{
		if(MMU_new.is_dma(adr)) return MMU_new.read_dma(ARMCPU_ARM7,8,adr); 

		// Address is an IO register
		switch(adr)
		{
			case REG_IE: case REG_IE+1: case REG_IE+2: case REG_IE+3:
				return (u8)(MMU.reg_IE[ARMCPU_ARM7] >> ((adr & 3) * 8));
			case REG_IF: case REG_IF+1: case REG_IF+2: case REG_IF+3:
				return (u8)(MMU.reg_IF[ARMCPU_ARM7] >> ((adr & 3) * 8));
		}
	}

	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM7>(adr,unmapped);
	if(unmapped) return 0;

    return MMU.MMU_MEM[ARMCPU_ARM7][(adr>>20)&0xFF][adr&MMU.MMU_MASK[ARMCPU_ARM7][(adr>>20)&0xFF]];
}
//================================================= MMU ARM7 read 16
u16 FASTCALL _MMU_ARM7_read16(u32 adr)
{
	adr &= ~1u; // see _MMU_ARM9_read16

	mmu_log_debug_ARM7(adr, "(read16) 0x%04X", T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM7][(adr>>20)&0xFF], adr & MMU.MMU_MASK[ARMCPU_ARM7][(adr>>20)&0xFF]));


	//wifi mac access
	if ((adr>=0x04800000)&&(adr<0x05000000))
		return WIFI_read16(adr) ;

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
		return addon.read16(adr);

	adr &= 0x0FFFFFFE;

	if(adr>>24==4)
	{	//Address is an IO register

		if(MMU_new.is_dma(adr)) return MMU_new.read_dma(ARMCPU_ARM7,16,adr); 

		switch(adr)
		{
			case REG_DISPx_VCOUNT: 
				return nds.VCount;
			case REG_RTC:
				return rtcRead();
			case REG_IME :
				return (u16)MMU.reg_IME[ARMCPU_ARM7];
				
			case REG_IE :
				return (u16)MMU.reg_IE[ARMCPU_ARM7];
			case REG_IE + 2 :
				return (u16)(MMU.reg_IE[ARMCPU_ARM7]>>16);
				
			case REG_IF :
				return (u16)MMU.reg_IF[ARMCPU_ARM7];
			case REG_IF + 2 :
				return (u16)(MMU.reg_IF[ARMCPU_ARM7]>>16);

			case REG_TM0CNTL :
			case REG_TM1CNTL :
			case REG_TM2CNTL :
			case REG_TM3CNTL :
				return read_timer(ARMCPU_ARM7,(adr&0xF)>>2);

			case REG_AUXSPICNT:
				return MMU.AUX_SPI_CNT;

			case REG_KEYINPUT:
			case REG_EXTKEYIN:
				//here is an example of what not to do:
				//since the arm7 polls this (and EXTKEYIN) every frame, we shouldn't count this as an input check
				//LagFrameFlag=0;
				break;

			case REG_POSTFLG:
				return 1;
		}
		return T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM7][adr >> 20], adr & MMU.MMU_MASK[ARMCPU_ARM7][adr >> 20]); 
	}

	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM7>(adr,unmapped);
	if(unmapped) return 0;

	/* Returns data from memory */
	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF
	return T1ReadWord_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM7][adr >> 20], adr & MMU.MMU_MASK[ARMCPU_ARM7][adr >> 20]); 
}
//================================================= MMU ARM7 read 32
u32 FASTCALL _MMU_ARM7_read32(u32 adr)
{
	adr &= ~3u; // see _MMU_ARM9_read16

	mmu_log_debug_ARM7(adr, "(read32) 0x%08X", T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM7][(adr>>20)&0xFF], adr & MMU.MMU_MASK[ARMCPU_ARM7][(adr>>20)&0xFF]));


	//wifi mac access
	if ((adr>=0x04800000)&&(adr<0x05000000))
		return (WIFI_read16(adr) | (WIFI_read16(adr+2) << 16));

	if ( (adr >= 0x08000000) && (adr < 0x0A010000) )
		return addon.read32(adr);

	adr &= 0x0FFFFFFC;

	if((adr >> 24) == 4)
	{	//Address is an IO register
		
		if(MMU_new.is_dma(adr)) return MMU_new.read_dma(ARMCPU_ARM7,32,adr); 
		
		switch(adr)
		{
			case REG_RTC:
				return (u32)rtcRead();
			case REG_DISPx_VCOUNT: return nds.VCount;

			case REG_IME : 
				return MMU.reg_IME[ARMCPU_ARM7];
			case REG_IE :
				return MMU.reg_IE[ARMCPU_ARM7];
			case REG_IF :
				return MMU.reg_IF[ARMCPU_ARM7];
			case REG_IPCFIFORECV :
				return IPC_FIFOrecv(ARMCPU_ARM7);
            case REG_TM0CNTL :
            case REG_TM1CNTL :
            case REG_TM2CNTL :
            case REG_TM3CNTL :
			{
				u32 val = T1ReadWord(MMU.MMU_MEM[ARMCPU_ARM7][0x40], (adr + 2) & 0xFFF);
				return MMU.timer[ARMCPU_ARM7][(adr&0xF)>>2] | (val<<16);
			}	
			case REG_GCROMCTRL:
			{
				//INFO("arm7 romctrl read\n");
				break;
			}
            case REG_GCDATAIN:
				return MMU_readFromGCFast<ARMCPU_ARM7>();

		}
		return T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM7][(adr >> 20)], adr & MMU.MMU_MASK[ARMCPU_ARM7][(adr >> 20)]);
	}

	bool unmapped;
	adr = MMU_LCDmap<ARMCPU_ARM7>(adr,unmapped);
	if(unmapped) return 0;

	//Returns data from memory
	// Removed the &0xFF as they are implicit with the adr&0x0FFFFFFF [zeromus, inspired by shash]
	return T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM7][(adr >> 20)], adr & MMU.MMU_MASK[ARMCPU_ARM7][(adr >> 20)]);
}

//================================================= GBA memory-map backend
// roadmap #20 (GBA compat), §12.3 step 4. Reached only from MMU.h's
// _MMU_read/write08/16/32 dispatchers when PROCNUM==ARMCPU_ARM7 &&
// MMU.isGBA -- see those functions' comments for why the guard has to be
// the very first thing they do.
//
enum GBAMemRegion
{
	GBA_REGION_BIOS,
	GBA_REGION_EWRAM,
	GBA_REGION_IWRAM,
	GBA_REGION_PALETTE,
	GBA_REGION_VRAM,
	GBA_REGION_OAM,
	// §4.3 step 1 (peripherals): I/O registers now have a real backing
	// buffer (MMU.GBA_IOREG) -- see gba_ppu.cpp for the PPU that reads it.
	GBA_REGION_IO,
	// Cartridge ROM (0x08000000+) got a real backing store once loading a
	// real .gba file existed to fill one (NDS_LoadROM, NDSSystem.cpp) --
	// see GBA_REGION_CART_ROM below.
	GBA_REGION_CART_ROM,
	// §4.3 step 4 (cartridge save memory): flat 32 KB backing, gba_backup.cpp.
	// EEPROM (0x0D bank) is deliberately NOT a distinct region here -- it
	// overlaps GBA_REGION_CART_ROM's own address range and which one an
	// access actually means depends on gbaBackupType(), not the address
	// alone, so keeping gbaDecodeAddr() a pure function (see its own
	// comment) means that decision has to live in the accessors below
	// instead, via gbaEepromAddrHit().
	GBA_REGION_SRAM,
	GBA_REGION_VRAMHOLE,
	GBA_REGION_UNMAPPED
};

struct GBADecodedAddr
{
	GBAMemRegion region;
	u32 offset;
};

static GBADecodedAddr gbaDecodeAddr(u32 addr)
{
	switch ((addr >> 24) & 0xFF)
	{
		case 0x00:
			// BIOS: 16 KB, not mirrored. Data reads from outside it return the
			// opcode the BIOS fetched last (gbaBiosLatch()); our own BIOS code (the
			// IRQ entry) reads no data there, and opcode fetches do not come here (MMU.h).
			if (addr < 0x00004000)
				return GBADecodedAddr{ GBA_REGION_BIOS, addr };
			return GBADecodedAddr{ GBA_REGION_UNMAPPED, 0 };
		case 0x02:
			// EWRAM: 256 KB, mirrors every 0x40000 across the whole 0x02
			// bank.
			return GBADecodedAddr{ GBA_REGION_EWRAM, addr & 0x0003FFFF };
		case 0x03:
			// IWRAM: 32 KB, mirrors every 0x8000 across the whole 0x03
			// bank.
			return GBADecodedAddr{ GBA_REGION_IWRAM, addr & 0x00007FFF };
		case 0x04:
			// I/O registers: 1 KB, not mirrored (0x04000800, the memory control
			// register, is not modelled: no wait states to set).
			if ((addr & 0x00FFFFFF) >= 0x400) return GBADecodedAddr{ GBA_REGION_UNMAPPED, 0 };
			return GBADecodedAddr{ GBA_REGION_IO, addr & 0x000003FF };
		case 0x05:
			// Palette RAM: 1 KB, mirrors every 0x400 across the whole
			// 0x05 bank.
			return GBADecodedAddr{ GBA_REGION_PALETTE, addr & 0x000003FF };
		case 0x06:
		{
			// VRAM: 96 KB physical, mirrored every 0x20000 (128 KB) across
			// the whole 0x06 bank; within each 128 KB period the last
			// 32 KB (0x18000-0x1FFFF) re-mirrors the previous 32 KB
			// (0x10000-0x17FFF) instead of reading blank -- GBATEK's
			// documented VRAM mirroring quirk.
			// In the bitmap modes the first half of that mirror is a hole (mGBA): reads 0, writes are lost.
			u32 m = addr & 0x0001FFFF;
			if (m >= 0x00018000)
			{
				if (m < 0x0001C000 && (T1ReadByte(MMU.GBA_IOREG, 0) & 7) >= 3) return GBADecodedAddr{ GBA_REGION_VRAMHOLE, 0 };
				m -= 0x00008000;
			}
			return GBADecodedAddr{ GBA_REGION_VRAM, m };
		}
		case 0x07:
			// OAM: 1 KB, mirrors every 0x400 across the whole 0x07 bank.
			return GBADecodedAddr{ GBA_REGION_OAM, addr & 0x000003FF };
		case 0x08: case 0x09:   // wait-state 0
		case 0x0A: case 0x0B:   // wait-state 1
		case 0x0C: case 0x0D:   // wait-state 2
			// Cartridge ROM: memory-mapped (unlike the DS card, which
			// isn't), the same 32 MB window mirrored identically at three
			// wait-state regions -- real hardware differs only in access
			// timing there, not content, which this pass doesn't model
			// (§12.3 step 7). This offset is only the window-relative
			// address; wrapping a smaller-than-32MB cart within its own
			// size (MMU.CART_ROM_MASK) is done by the caller, not here --
			// keeps gbaDecodeAddr a pure function touching no globals,
			// matching its existing verbatim-copy unit-test methodology.
			return GBADecodedAddr{ GBA_REGION_CART_ROM, addr & 0x01FFFFFF };
		case 0x0E: case 0x0F:
			// SRAM: 32 KB physical, Flash: a 64 KB window (gba_backup.cpp) (real hardware also only decodes 8 bits
			// per bus cycle here -- an 8-bit-wide chip -- so a 16/32-bit
			// CPU access is off-spec; this pass still services one at the
			// flat byte offset rather than rejecting it, a documented
			// simplification, not modeled hardware behavior).
			return GBADecodedAddr{ GBA_REGION_SRAM, addr & 0x0000FFFF };
		default:
			return GBADecodedAddr{ GBA_REGION_UNMAPPED, 0 };
	}
}

// GBA_BIOS and cartridge ROM are both ROM from the CPU's perspective --
// writes are dropped (see the two accessors' GBA_REGION_BIOS/CART_ROM
// special-cases below; neither is listed here, so both fall through this
// switch's default and every write to them is silently a no-op, same as
// GBA_REGION_UNMAPPED, whose reads return the open bus, gbaOpenBus()).
static u8* gbaWritableBuffer(GBAMemRegion region)
{
	switch (region)
	{
		case GBA_REGION_EWRAM:   return MMU.GBA_EWRAM;
		case GBA_REGION_IWRAM:   return MMU.GBA_IWRAM;
		case GBA_REGION_PALETTE: return MMU.GBA_PALETTE;
		case GBA_REGION_VRAM:    return MMU.GBA_VRAM;
		case GBA_REGION_OAM:     return MMU.GBA_OAM;
		case GBA_REGION_IO:      return MMU.GBA_IOREG;
		default:                 return NULL;
	}
}

// Stage 0 dirty-range tagging (source/gx/gx_frameplan.h): VRAM/palette/OAM
// writes all funnel through gbaWritableBuffer() below regardless of CPU
// access width, so this is the single site that needs to call it - the
// design doc's "tagged at the MMU write site, no separate dirty-flag
// subsystem" decision, realized here as one switch on the already-decoded
// region rather than duplicating it at every T1Write call site.
// Queue item 13j: deferred GBA scanlines must be rendered BEFORE a VRAM / palette / OAM write lands.
static inline void gxLazyGbaData(GBAMemRegion region)
{
	if (region == GBA_REGION_VRAM || region == GBA_REGION_PALETTE || region == GBA_REGION_OAM)
		GBA_LAZY_DATA_BARRIER();
}

static inline void gxMarkGbaDirty(GBAMemRegion region, u32 offset, u32 size)
{
	switch (region)
	{
		case GBA_REGION_VRAM:    g_gbaFramePlan.vram.markRange(offset, size); break;
		case GBA_REGION_PALETTE: g_gbaFramePlan.palette.markRange(offset, size); break;
		case GBA_REGION_OAM:     g_gbaFramePlan.oam.markRange(offset, size); break;
		default: break;
	}
}

// GBA JIT SMC: every EWRAM/IWRAM write (interpreter stores, DMA, the HLE BIOS
// copies/decompressors in bios_gba.cpp, JIT slowWrite) lands here, so like the
// DS main-RAM hook in _MMU_write08 one call covers every writer. A compiled
// store has already page-tested and bailed; DMA and SWI copies have not.
// invalidateSMCRange() looks back one trace span (< 1 KB) for blocks that
// start before adr, so the page flags of adr's page and the one below decide,
// at every EWRAM/IWRAM alias holding code (a compiled store's inline page test
// only sees adr's own page; a mirror write reaches this call instead).
static inline void gbaJitSmc(GBAMemRegion region, u32 adr)
{
#ifdef DIIS_JIT
	if (!g_jitOn || (region != GBA_REGION_EWRAM && region != GBA_REGION_IWRAM)) return;
	if (jitCacheArm7.smcAliasFlagged(adr)) jitCacheArm7.invalidateSMCTarget(adr);
#else
	(void)region; (void)adr;
#endif
}

// Cartridge ROM reads source MMU.CART_ROM/CART_ROM_MASK -- the same fields
// NDS_LoadROM (NDSSystem.cpp) fills for a real .gba load, dual-purposed
// from their usual DS card-controller role (see that function's comment).
// The final `& CART_ROM_MASK` wrap (not done in gbaDecodeAddr -- see its
// own comment) re-mirrors a smaller-than-32MB cart across the rest of the
// window, matching real mask-ROM hardware. MMU.CART_ROM defaults to
// MMU.UNUSED_RAM (4 zero bytes) with CART_ROM_MASK 0 when nothing is
// loaded, so this is safe (reads 0) even if ever reached with no cart --
// which shouldn't happen, since MMU.isGBA only ever becomes true once
// NDS_LoadROM has already set both.
static u32 gbaCartRomOffset(u32 windowOffset) { return windowOffset & MMU.CART_ROM_MASK; }

// Past the end of the cartridge the bus still holds the address: each halfword reads as its own number.
// (NDS_LoadROM fills the buffer between the file's end and the mask the same way.) Classic NES Series
// cartridges are mirrored instead, and check that they are (gbaRomMirrored, set at load).
bool gbaRomMirrored = false;
static inline bool gbaRomBeyond(u32 windowOffset) { return windowOffset > MMU.CART_ROM_MASK && !gbaRomMirrored; }

// What a read finds that no device answers: the opcode the CPU has prefetched. In THUMB code the two halves of the
// bus are two opcodes where memory is 32 bits wide (GBATEK, "Unpredictable Things").
u32 gbaOpenBus()
{
	u32 pc = NDS_ARM7.instruct_adr;
	if (gbaJitSite)   // right up to 256 bytes behind the last computed branch's target, else one near it
	{
		pc = NDS_ARM7.R[15] - (NDS_ARM7.CPSR.bits.T ? 4 : 8);
		pc += ((gbaJitSite >> 7) - pc) & 0xFF;
	}
	const u32 r = pc >> 24;
	if (r == 1 || r == 4 || r >= 0xE || (r == 0 && pc >= 0x3FF0)) return 0;   // running where nothing answers either
	if (!NDS_ARM7.CPSR.bits.T) return _MMU_read32<ARMCPU_ARM7, MMU_AT_CODE>((pc + 8) & ~3u);
	const u32 h = _MMU_read16<ARMCPU_ARM7, MMU_AT_CODE>((pc + 4) & ~1u);
	if (r != 0 && r != 3 && r != 7) return h * 0x10001u;
	if (pc & 2) return h << 16 | _MMU_read16<ARMCPU_ARM7, MMU_AT_CODE>((pc + 2) & ~1u);
	return h | (u32)_MMU_read16<ARMCPU_ARM7, MMU_AT_CODE>((r == 3 ? pc + 2 : pc + 6) & ~1u) << 16;
}

// EEPROM (§4.3 step 4, gba_backup.cpp) overlaps GBA_REGION_CART_ROM's own
// address range -- see the enum comment above gbaDecodeAddr. Real hardware
// only defines the bit-serial protocol via DMA (gba_dma.cpp special-cases
// a whole transfer that targets this window, bypassing these accessors
// entirely); a direct, non-DMA 16-bit read is how games wait for a write
// to end: it gives the chip's ready bit (gbaEepromStatus()). An
// 8-/32-bit touch (never used by the real protocol) is just unmapped.
static inline bool gbaEepromRegionHit(const GBADecodedAddr& d, u32 adr)
{
	return d.region == GBA_REGION_CART_ROM && gbaEepromAddrHit(adr);
}

// The 16/32-bit accessors force-align the address (the bus ignores the low
// bits), as the interpreter's READ16/READ32/WRITE* macros already do before
// calling in. The ARM7 JIT's slowRead/slowWrite pass the raw EA and apply the
// unaligned-LDR rotate themselves; without the mask an LDR at EA&3 != 0 read
// the 4 bytes *at* EA (unaligned host load) and then rotated them, e.g. Minish
// Cap's IWRAM entity loop `ldr r0,[r5,#0x3B]` -- a wrong value that sent the
// JIT'd game into a hang after a few dialogue boxes.
static u32 gbaNoDevice(const GBADecodedAddr& d)
{
	return d.region == GBA_REGION_BIOS ? gbaBiosLatch() : d.region == GBA_REGION_VRAMHOLE ? 0 : gbaOpenBus();
}

u8 FASTCALL _MMU_ARM7GBA_read08(u32 adr)
{
	GBADecodedAddr d = gbaDecodeAddr(adr);
	if (d.region == GBA_REGION_CART_ROM)
	{
		if (gbaEepromRegionHit(d, adr)) return 0;
		if (gbaRomBeyond(d.offset)) return (u8)((d.offset >> 1) >> ((adr & 1) * 8));
		return T1ReadByte(MMU.CART_ROM, gbaCartRomOffset(d.offset));
	}
	if (d.region == GBA_REGION_IO) return (u8)(gbaIoRead16(d.offset & ~1u) >> ((adr & 1) * 8));
	if (d.region == GBA_REGION_SRAM) return gbaSramRead8(d.offset);
	u8* buf = gbaWritableBuffer(d.region);
	if (!buf) return (u8)(gbaNoDevice(d) >> ((adr & 3) * 8));
	return T1ReadByte(buf, d.offset);
}

u16 FASTCALL _MMU_ARM7GBA_read16(u32 adr)
{
	const u32 raw = adr;
	adr &= ~1u; // see _MMU_ARM7GBA_read08
	GBADecodedAddr d = gbaDecodeAddr(adr);
	if (d.region == GBA_REGION_CART_ROM)
	{
		if (gbaEepromRegionHit(d, adr)) return gbaEepromStatus();
		if (gbaRomBeyond(d.offset)) return (u16)(d.offset >> 1);
		return T1ReadWord_guaranteedAligned(MMU.CART_ROM, gbaCartRomOffset(d.offset));
	}
	if (d.region == GBA_REGION_IO) return gbaIoRead16(d.offset);
	if (d.region == GBA_REGION_SRAM) return gbaSramRead8(raw & 0xFFFF) * 0x0101;   // an 8-bit bus: the byte on every lane
	u8* buf = gbaWritableBuffer(d.region);
	if (!buf) return (u16)(gbaNoDevice(d) >> ((adr & 2) * 8));
	return T1ReadWord_guaranteedAligned(buf, d.offset);
}

u32 FASTCALL _MMU_ARM7GBA_read32(u32 adr)
{
	const u32 raw = adr;
	adr &= ~3u; // see _MMU_ARM7GBA_read08
	GBADecodedAddr d = gbaDecodeAddr(adr);
	if (d.region == GBA_REGION_CART_ROM)
	{
		if (gbaEepromRegionHit(d, adr)) return 0;
		if (gbaRomBeyond(d.offset)) return ((d.offset >> 1) & 0xFFFF) | ((d.offset >> 1) + 1) << 16;
		return T1ReadLong_guaranteedAligned(MMU.CART_ROM, gbaCartRomOffset(d.offset));
	}
	if (d.region == GBA_REGION_IO) return gbaIoRead16(d.offset) | (u32)gbaIoRead16(d.offset + 2) << 16;
	if (d.region == GBA_REGION_SRAM) return gbaSramRead8(raw & 0xFFFF) * 0x01010101u;
	u8* buf = gbaWritableBuffer(d.region);
	if (!buf) return gbaNoDevice(d);
	return T1ReadLong_guaranteedAligned(buf, d.offset);
}

void FASTCALL _MMU_ARM7GBA_write08(u32 adr, u8 val)
{
	GBADecodedAddr d = gbaDecodeAddr(adr);
	// I/O writes route through gba_io.cpp's per-register dispatcher (video
	// regs to gba_ppu.cpp -- DISPSTAT/VCOUNT split their bits between
	// CPU-writable and hardware-owned, see gbaPpuIoWrite8's own comment --
	// timers to gba_timers.cpp, keypad IRQ config to gba_keypad.cpp); every
	// other register just falls through to a plain buffer write there,
	// same as this function's generic path below.
	if (d.region == GBA_REGION_IO) { gbaIoWrite8(d.offset, val); return; }
	if (gbaEepromRegionHit(d, adr)) return;
	if (d.region == GBA_REGION_SRAM) { gbaSramWrite8(d.offset, val); return; }
#ifndef GBA_MUTATE_BYTEWRITE
	// GBATEK "Writing 8bit Data to Video Memory": palette RAM and BG VRAM
	// (0x06000000-0x0600FFFF, 0x06013FFF in bitmap modes 3-5) store the byte
	// to both halves of its halfword; OBJ VRAM and OAM ignore the write. The
	// BG/OBJ split is tested on the raw 128 KB offset like mGBA's GBAStore8
	// (DISPCNT mode >= 3), so the 0x18000-0x1FFFF mirror is always OBJ.
	if (d.region >= GBA_REGION_PALETTE && d.region <= GBA_REGION_OAM)
	{
		if (d.region == GBA_REGION_OAM) return;
		if (d.region == GBA_REGION_VRAM &&
		    (adr & 0x0001FFFF) >= (((T1ReadWord(MMU.GBA_IOREG, 0) & 7) >= 3) ? 0x00014000u : 0x00010000u))
			return;
		u8* vbuf = (d.region == GBA_REGION_VRAM) ? MMU.GBA_VRAM : MMU.GBA_PALETTE;
		gxLazyGbaData(d.region);
		T1WriteWord_guaranteedAligned(vbuf, d.offset & ~1u, (u16)(val * 0x0101));
		gxMarkGbaDirty(d.region, d.offset & ~1u, 2);
		return;
	}
#endif
	u8* buf = gbaWritableBuffer(d.region);
	if (!buf) return;
	gxLazyGbaData(d.region);
	T1WriteByte(buf, d.offset, val);
	gxMarkGbaDirty(d.region, d.offset, 1);
	gbaJitSmc(d.region, adr);
}

void FASTCALL _MMU_ARM7GBA_write16(u32 adr, u16 val)
{
	const u32 raw = adr;
	adr &= ~1u; // see _MMU_ARM7GBA_read08
	GBADecodedAddr d = gbaDecodeAddr(adr);
	if (d.region == GBA_REGION_IO) { gbaIoWrite16(d.offset, val); return; }
	if (gbaEepromRegionHit(d, adr)) return;   // see gbaEepromRegionHit's comment
	if (d.region == GBA_REGION_SRAM) { gbaSramWrite8(raw & 0xFFFF, (u8)(val >> 8 * (raw & 1))); return; }   // an 8-bit bus: one byte, from its own lane
	u8* buf = gbaWritableBuffer(d.region);
	if (!buf) { if (d.region == GBA_REGION_CART_ROM) gbaGpioWrite16(d.offset, val); return; }
	gxLazyGbaData(d.region);
	T1WriteWord_guaranteedAligned(buf, d.offset, val);
	gxMarkGbaDirty(d.region, d.offset, 2);
	gbaJitSmc(d.region, adr);
}

void FASTCALL _MMU_ARM7GBA_write32(u32 adr, u32 val)
{
	const u32 raw = adr;
	adr &= ~3u; // see _MMU_ARM7GBA_read08
	GBADecodedAddr d = gbaDecodeAddr(adr);
	if (d.region == GBA_REGION_IO) { gbaIoWrite32(d.offset, val); return; }
	if (gbaEepromRegionHit(d, adr)) return;
	if (d.region == GBA_REGION_SRAM) { gbaSramWrite8(raw & 0xFFFF, (u8)(val >> 8 * (raw & 3))); return; }
	u8* buf = gbaWritableBuffer(d.region);
	if (!buf)
	{
		if (d.region == GBA_REGION_CART_ROM) { gbaGpioWrite16(d.offset, (u16)val); gbaGpioWrite16(d.offset + 2, (u16)(val >> 16)); }
		return;
	}
	gxLazyGbaData(d.region);
	T1WriteLong_guaranteedAligned(buf, d.offset, val);
	gxMarkGbaDirty(d.region, d.offset, 4);
	gbaJitSmc(d.region, adr);
}

//=========================================================================================================

u32 FASTCALL MMU_read32(u32 proc, u32 adr)
{
	ASSERT_UNALIGNED((adr&3)==0);

	if(proc==0) 
		return _MMU_ARM9_read32(adr);
	else
		return _MMU_ARM7_read32(adr);
}

u16 FASTCALL MMU_read16(u32 proc, u32 adr) 
{
	ASSERT_UNALIGNED((adr&1)==0);

	if(proc==0)
		return _MMU_ARM9_read16(adr);
	else 
		return _MMU_ARM7_read16(adr);
}

u8 FASTCALL MMU_read8(u32 proc, u32 adr) 
{
	if(proc==0) 
		return _MMU_ARM9_read08(adr);
	else 
		return _MMU_ARM7_read08(adr);
}

void FASTCALL MMU_write32(u32 proc, u32 adr, u32 val)
{
	ASSERT_UNALIGNED((adr&3)==0);

	if(proc==0)
		_MMU_ARM9_write32(adr, val);
	else
		_MMU_ARM7_write32(adr,val);
}

void FASTCALL MMU_write16(u32 proc, u32 adr, u16 val)
{
	ASSERT_UNALIGNED((adr&1)==0);

	if(proc==0)
		_MMU_ARM9_write16(adr, val);
	else 
		_MMU_ARM7_write16(adr,val);
}

void FASTCALL MMU_write8(u32 proc, u32 adr, u8 val)
{
	if(proc==0) 
		_MMU_ARM9_write08(adr, val);
	else

		_MMU_ARM7_write08(adr,val);
}

void FASTCALL MMU_DumpMemBlock(u8 proc, u32 address, u32 size, u8 *buffer)
{
	u32 i;
	u32 curaddr;

	for(i = 0, curaddr = address; i < size; i++, curaddr++)
	{
		buffer[i] = _MMU_read08(proc,MMU_AT_GPU,curaddr);
	}
}

////////////////////////////////////////////////////////////
//function pointer handlers for gdb stub stuff

static u16 FASTCALL arm9_prefetch16( void *data, u32 adr) {
	return _MMU_read16<ARMCPU_ARM9>(adr);
}

static u32 FASTCALL arm9_prefetch32( void *data, u32 adr) {
	return _MMU_read32<ARMCPU_ARM9>(adr);
}

static u8 FASTCALL arm9_read8( void *data, u32 adr) {
	return _MMU_read08<ARMCPU_ARM9>(adr);
}

static u16 FASTCALL arm9_read16( void *data, u32 adr) {
	return _MMU_read16<ARMCPU_ARM9>(adr);
}

static u32 FASTCALL arm9_read32( void *data, u32 adr) {
	return _MMU_read32<ARMCPU_ARM9>(adr);
}

static void FASTCALL arm9_write8(void *data, u32 adr, u8 val) {
	_MMU_write08<ARMCPU_ARM9>(adr, val);
}

static void FASTCALL arm9_write16(void *data, u32 adr, u16 val) {
	_MMU_write16<ARMCPU_ARM9>(adr, val);
}

static void FASTCALL arm9_write32(void *data, u32 adr, u32 val) {
	_MMU_write32<ARMCPU_ARM9>(adr, val);
}

static u16 FASTCALL arm7_prefetch16( void *data, u32 adr) {
	return _MMU_read16<ARMCPU_ARM7>(adr);
}

static u32 FASTCALL arm7_prefetch32( void *data, u32 adr) {
	return _MMU_read32<ARMCPU_ARM7>(adr);
}

static u8 FASTCALL arm7_read8( void *data, u32 adr) {
	return _MMU_read08<ARMCPU_ARM7>(adr);
}

static u16 FASTCALL arm7_read16( void *data, u32 adr) {
	return _MMU_read16<ARMCPU_ARM7>(adr);
}

static u32 FASTCALL arm7_read32( void *data, u32 adr) {
	return _MMU_read32<ARMCPU_ARM7>(adr);
}

static void FASTCALL arm7_write8(void *data, u32 adr, u8 val) {
	_MMU_write08<ARMCPU_ARM7>(adr, val);
}

static void FASTCALL arm7_write16(void *data, u32 adr, u16 val) {
	_MMU_write16<ARMCPU_ARM7>(adr, val);
}

static void FASTCALL arm7_write32(void *data, u32 adr, u32 val) {
	_MMU_write32<ARMCPU_ARM7>(adr, val);
}



/*
 * the base memory interfaces
 */
struct armcpu_memory_iface arm9_base_memory_iface = {
  arm9_prefetch32,
  arm9_prefetch16,

  arm9_read8,
  arm9_read16,
  arm9_read32,

  arm9_write8,
  arm9_write16,
  arm9_write32
};

struct armcpu_memory_iface arm7_base_memory_iface = {
  arm7_prefetch32,
  arm7_prefetch16,

  arm7_read8,
  arm7_read16,
  arm7_read32,

  arm7_write8,
  arm7_write16,
  arm7_write32
};

/*
 * The direct memory interface for the ARM9.
 * This avoids the ARM9 protection unit when accessing
 * memory.
 */
struct armcpu_memory_iface arm9_direct_memory_iface = {
  NULL,
  NULL,

  arm9_read8,
  arm9_read16,
  arm9_read32,

  arm9_write8,
  arm9_write16,
  arm9_write32
};


/////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////

//#ifdef PROFILE_MEMORY_ACCESS
//
//#define PROFILE_PREFETCH 0
//#define PROFILE_READ 1
//#define PROFILE_WRITE 2
//
//struct mem_access_profile {
//  u64 num_accesses;
//  u32 address_mask;
//  u32 masked_value;
//};
//
//#define PROFILE_NUM_MEM_ACCESS_PROFILES 4
//
//static u64 profile_num_accesses[2][3];
//static u64 profile_unknown_addresses[2][3];
//static struct mem_access_profile
//profile_memory_accesses[2][3][PROFILE_NUM_MEM_ACCESS_PROFILES];
//
//static void
//setup_profiling( void) {
//  int i;
//
//  for ( i = 0; i < 2; i++) {
//    int access_type;
//
//    for ( access_type = 0; access_type < 3; access_type++) {
//      profile_num_accesses[i][access_type] = 0;
//      profile_unknown_addresses[i][access_type] = 0;
//
//      /*
//       * Setup the access testing structures
//       */
//      profile_memory_accesses[i][access_type][0].address_mask = 0x0e000000;
//      profile_memory_accesses[i][access_type][0].masked_value = 0x00000000;
//      profile_memory_accesses[i][access_type][0].num_accesses = 0;
//
//      /* main memory */
//      profile_memory_accesses[i][access_type][1].address_mask = 0x0f000000;
//      profile_memory_accesses[i][access_type][1].masked_value = 0x02000000;
//      profile_memory_accesses[i][access_type][1].num_accesses = 0;
//
//      /* shared memory */
//      profile_memory_accesses[i][access_type][2].address_mask = 0x0f800000;
//      profile_memory_accesses[i][access_type][2].masked_value = 0x03000000;
//      profile_memory_accesses[i][access_type][2].num_accesses = 0;
//
//      /* arm7 memory */
//      profile_memory_accesses[i][access_type][3].address_mask = 0x0f800000;
//      profile_memory_accesses[i][access_type][3].masked_value = 0x03800000;
//      profile_memory_accesses[i][access_type][3].num_accesses = 0;
//    }
//  }
//}
//
//static void
//profile_memory_access( int arm9, u32 adr, int access_type) {
//  static int first = 1;
//  int mem_profile;
//  int address_found = 0;
//
//  if ( first) {
//    setup_profiling();
//    first = 0;
//  }
//
//  profile_num_accesses[arm9][access_type] += 1;
//
//  for ( mem_profile = 0;
//        mem_profile < PROFILE_NUM_MEM_ACCESS_PROFILES &&
//          !address_found;
//        mem_profile++) {
//    if ( (adr & profile_memory_accesses[arm9][access_type][mem_profile].address_mask) ==
//         profile_memory_accesses[arm9][access_type][mem_profile].masked_value) {
//      /*printf( "adr %08x mask %08x res %08x expected %08x\n",
//              adr,
//              profile_memory_accesses[arm9][access_type][mem_profile].address_mask,
//              adr & profile_memory_accesses[arm9][access_type][mem_profile].address_mask,
//              profile_memory_accesses[arm9][access_type][mem_profile].masked_value);*/
//      address_found = 1;
//      profile_memory_accesses[arm9][access_type][mem_profile].num_accesses += 1;
//    }
//  }
//
//  if ( !address_found) {
//    profile_unknown_addresses[arm9][access_type] += 1;
//  }
//}
//
//
//static const char *access_type_strings[] = {
//  "prefetch",
//  "read    ",
//  "write   "
//};
//
//void
//print_memory_profiling( void) {
//  int arm;
//
//  printf("------ Memory access profile ------\n");
//
//  for ( arm = 0; arm < 2; arm++) {
//    int access_type;
//
//    for ( access_type = 0; access_type < 3; access_type++) {
//      int mem_profile;
//      printf("ARM%c: num of %s %lld\n",
//             arm ? '9' : '7',
//             access_type_strings[access_type],
//             profile_num_accesses[arm][access_type]);
//
//      for ( mem_profile = 0;
//            mem_profile < PROFILE_NUM_MEM_ACCESS_PROFILES;
//            mem_profile++) {
//        printf( "address %08x: %lld\n",
//                profile_memory_accesses[arm][access_type][mem_profile].masked_value,
//                profile_memory_accesses[arm][access_type][mem_profile].num_accesses);
//      }
//              
//      printf( "unknown addresses %lld\n",
//              profile_unknown_addresses[arm][access_type]);
//
//      printf( "\n");
//    }
//  }
//
//  printf("------ End of Memory access profile ------\n\n");
//}
//#else
//void
//print_memory_profiling( void) {
//}
//#endif /* End of PROFILE_MEMORY_ACCESS area */
