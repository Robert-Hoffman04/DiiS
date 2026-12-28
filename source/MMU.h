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

#ifndef MMU_H
#define MMU_H

#include <malloc.h>
#include "FIFO.h"
#include "mem_opt.h"
#include "mem.h"
#include "registers.h"
#include "mc.h"
#include "bits.h"
#ifdef HAVE_LUA
#include "lua-engine.h"
#endif
#ifdef DIIS_JIT
#include "jit/jit.h"
#endif

#define ARMCPU_ARM7 1
#define ARMCPU_ARM9 0
#define ARMPROC (PROCNUM ? NDS_ARM7:NDS_ARM9)

typedef const u8 TWaitState;


enum EDMAMode
{
	EDMAMode_Immediate = 0,
	EDMAMode_VBlank = 1,
	EDMAMode_HBlank = 2,
	EDMAMode_HStart = 3,
	EDMAMode_MemDisplay = 4,
	EDMAMode_Card = 5,
	EDMAMode_GBASlot = 6,
	EDMAMode_GXFifo = 7,
	EDMAMode7_Wifi = 8,
	EDMAMode7_GBASlot = 9,
};

enum EDMABitWidth
{
	EDMABitWidth_16 = 0,
	EDMABitWidth_32 = 1
};

enum EDMASourceUpdate
{
	EDMASourceUpdate_Increment = 0,
	EDMASourceUpdate_Decrement = 1,
	EDMASourceUpdate_Fixed = 2,
	EDMASourceUpdate_Invalid = 3,
};

enum EDMADestinationUpdate
{
	EDMADestinationUpdate_Increment = 0,
	EDMADestinationUpdate_Decrement = 1,
	EDMADestinationUpdate_Fixed = 2,
	EDMADestinationUpdate_IncrementReload = 3,
};

//TODO
//n.b. this may be a bad idea, for complex registers like the dma control register.
//we need to know exactly what part was written to, instead of assuming all 32bits were written.
class TRegister_32
{
public:
	virtual u32 read32() = 0;
	virtual void write32(const u32 val) = 0;
	void write(const int size, const u32 adr, const u32 val) { 
		if(size==32) write32(val);
		else {
			const u32 offset = adr&3;
			if(size==8) {
				printf("WARNING! 8BIT DMA ACCESS\n"); 
				u32 mask = 0xFF<<(offset<<3);
				write32((read32()&~mask)|(val<<(offset<<3)));
			}
			else if(size==16) {
				u32 mask = 0xFFFF<<(offset<<3);
				write32((read32()&~mask)|(val<<(offset<<3)));
			}
		}
	}

	u32 read(const int size, const u32 adr)
	{
		if(size==32) return read32();
		else {
			const u32 offset = adr&3;
			if(size==8) { printf("WARNING! 8BIT DMA ACCESS\n"); return (read32()>>(offset<<3))&0xFF; }
			else return (read32()>>(offset<<3))&0xFFFF;
		}
	}
};

struct TGXSTAT : public TRegister_32
{
	TGXSTAT() {
		gxfifo_irq = se = tr = tb = sb = 0;
		fifo_empty = true;
		fifo_low = false;
	}
	u8 tb; //test busy
	u8 tr; //test result
	u8 se; //stack error
	u8 sb; //stack busy
	u8 gxfifo_irq; //irq configuration

	bool fifo_empty, fifo_low;

	virtual u32 read32();
	virtual void write32(const u32 val);

	void savestate(EMUFILE *f);
	bool loadstate(EMUFILE *f);
};

void triggerDma(EDMAMode mode);
void triggerDmaGxFifo();   // == triggerDma(EDMAMode_GXFifo), over MMU_new.gxfifoDmaMask only

class DmaController
{
public:
	u8 enable, irq, repeatMode, _startmode;
	u8 userEnable;
	u32 wordcount;
	EDMAMode startmode;
	EDMABitWidth bitWidth;
	EDMASourceUpdate sar;
	EDMADestinationUpdate dar;
	u32 saddr, daddr;
	
	//indicates whether the dma needs to be checked for triggering
	BOOL dmaCheck;

	//indicates whether the dma right now is logically running
	//(though for now we copy all the data when it triggers)
	BOOL running;

	BOOL paused;

	//this flag will sometimes be set when a start condition is triggered
	//other conditions may be automatically triggered based on scanning conditions
	BOOL triggered;

	u64 nextEvent;

	int procnum, chan;

	void savestate(EMUFILE *f);
	bool loadstate(EMUFILE *f);

	void exec();
	void doCopy();
	void doPause();
	void doStop();
	void doSchedule();
	void tryTrigger(EDMAMode mode);
	void syncGxFifoMask();

	DmaController() :
		enable(0), irq(0), repeatMode(0), _startmode(0),
		wordcount(0), startmode(EDMAMode_Immediate),
		bitWidth(EDMABitWidth_16),
		sar(EDMASourceUpdate_Increment), dar(EDMADestinationUpdate_Increment),
		//if saddr isnt cleared then rings of fate will trigger copy protection
		//by inspecting dma3 saddr when it boots
		saddr(0), daddr(0),
		dmaCheck(FALSE),
		running(FALSE),
		paused(FALSE),
		triggered(FALSE),
		nextEvent(0),
		sad(&saddr),
		dad(&daddr)
	{
		sad.controller = this;
		dad.controller = this;
		ctrl.controller = this;
		regs[0] = &sad;
		regs[1] = &dad;
		regs[2] = &ctrl;
	}

	class AddressRegister : public TRegister_32 {
	public:
		//we pass in a pointer to the controller here so we can alert it if anything changes
		DmaController* controller;
		u32 * const ptr;
		AddressRegister(u32* _ptr)
			: ptr(_ptr)
		{}
		virtual u32 read32() { 
			return *ptr;
		}
		virtual void write32(const u32 val) {
			*ptr = val;
		}
	};

	class ControlRegister : public TRegister_32 {
	public:
		//we pass in a pointer to the controller here so we can alert it if anything changes
		DmaController* controller;
		ControlRegister() {}
		virtual u32 read32() { 
			return controller->read32();
		}
		virtual void write32(const u32 val) {
			return controller->write32(val);
		}
	};

	AddressRegister sad, dad;
	ControlRegister ctrl;
	TRegister_32* regs[3];

	void write32(const u32 val);
	u32 read32();

};

enum ECardMode
{
	CardMode_Normal = 0,
	CardMode_KEY1,
	CardMode_KEY2,
};

typedef struct
{
	u32 address;
	u32 transfer_count;

	ECardMode mode;

	// NJSD stuff
	int blocklen;

	u8 command[8];
	
} nds_dscard;

struct MMU_struct 
{
	//ARM9 mem
	u8* ARM9_ITCM;
    u8* ARM9_DTCM;
    u8* MAIN_MEM;
    u8* ARM9_REG;
    u8* ARM9_BIOS;
    u8* ARM9_VMEM;
	
	#include "PACKED.h"
	struct {
		u8 ARM9_LCD[0xA4000];
		//an extra 128KB for blank memory, directly after arm9_lcd, so that
		//we can easily map things to the end of arm9_lcd to represent 
		//an unmapped state
		//--DCN: This a good idea? Memory don't grow on trees ya' know!	
		u8 blank_memory[0x20000];  
	};
	#include "PACKED_END.h"

    u8 ARM9_OAM[0x800];

	u8* ExtPal[2][4];
	u8* ObjExtPal[2][2];
	
	struct TextureInfo {
		u8* texPalSlot[6];
		u8* textureSlotAddr[4];
	} texInfo;

	//ARM7 mem
	u8 ARM7_BIOS[0x4000];
	u8 ARM7_ERAM[0x10000];
	u8 ARM7_REG[0x10000];
	u8 ARM7_WIRAM[0x10000];

	// roadmap #20 (GBA compat), §12.3 step 3: flat GBA memory-map backing
	// buffers. GBA_-prefixed so these are never confusable with, or
	// accidentally reused as, the DS MAIN_MEM/SWIRAM/ARM7_ERAM buffers above
	// despite overlapping address *values* -- only ARM7 will ever address
	// these, and only when gameInfo.isGBA is set. Inert until §12.3 step 4
	// wires _MMU_ARM7GBA_read/write* address decoding to them; nothing reads
	// or writes them yet. Cartridge ROM/SRAM are not here -- those are
	// §12.3 step 7 (peripherals/cartridge bus), not this memory-map slice.
	u8 GBA_BIOS[0x4000];      // 16 KB,  0x00000000
	u8 GBA_EWRAM[0x40000];    // 256 KB, 0x02000000
	u8 GBA_IWRAM[0x8000];     // 32 KB,  0x03000000
	u8 GBA_PALETTE[0x400];    // 1 KB,   0x05000000
	u8 GBA_VRAM[0x18000];     // 96 KB,  0x06000000
	u8 GBA_OAM[0x400];        // 1 KB,   0x07000000
	// roadmap #20 (GBA compat), §4.3 step 1 (peripherals): I/O register
	// backing buffer, 0x04000000-0x040003FF. Generic raw storage -- most
	// registers (BGxCNT, BGxOFS, affine params, OAM/VRAM addressing) are
	// just read back by gba_ppu.cpp's renderer with no side effects,
	// mirroring how DS registers work (GPU.h's dispx_st overlays MMU.
	// ARM9_REG directly). DISPSTAT/VCOUNT are hardware-driven and get a
	// read/write special-case in _MMU_ARM7GBA_read/write16 (MMU.cpp) since
	// their bits are split between CPU-writable (IRQ enables, VCount
	// setting) and hardware-owned (VBlank/HBlank/VCounter-match flags).
	u8 GBA_IOREG[0x400];      // 1 KB,   0x04000000

	// roadmap #20 (GBA compat), §12.3 step 4: a synchronized mirror of
	// gameInfo.isGBA (NDSSystem.h), NOT a second source of truth.
	// gameInfo.isGBA stays authoritative (and survives NDS_Reset() -- see
	// its own comment for why); this exists purely because NDSSystem.h
	// includes MMU.h, so MMU.h can't include NDSSystem.h back to see
	// GameInfo -- and the FORCEINLINE dispatchers just below (_MMU_read/
	// write08/16/32) need this flag while already dereferencing MMU.*, so
	// mirroring it here needs no new header dependency at all. Kept in
	// sync by NDS_DebugForceGBAMode() (NDSSystem.cpp); any future code that
	// sets gameInfo.isGBA from real ROMTYPE_GBA detection must set this
	// too. Zeroed by MMU_Init()'s whole-struct memset; deliberately NOT
	// touched by MMU_Reset()'s per-buffer memsets, so it persists across a
	// soft reset exactly like gameInfo.isGBA does.
	bool isGBA;

	// VRAM mapping
	u8 VRAM_MAP[4][32];
	u32 LCD_VRAM_ADDR[10];
	u8 LCDCenable[10];

	//Shared ram
	u8 SWIRAM[0x8000];

	//Card rom & ram
	u8 * CART_ROM;
	u32 CART_ROM_MASK;
	u8 CART_RAM[0x10000];

	//Unused ram
	u8 UNUSED_RAM[4];

	//this is here so that we can trap glitchy emulator code
	//which is accessing offsets 5,6,7 of unused ram due to unaligned accesses
	//(also since the emulator doesn't prevent unaligned accesses)
	u8 MORE_UNUSED_RAM[4];

	static u8 * MMU_MEM[2][256];
	static u32 MMU_MASK[2][256];

	u8 ARM9_RW_MODE;

	// The DTCM window (MMU_SetDTCM()): addr is in it if (addr & DTCMMask) == DTCMRegion.
	// Reads test DTCMReadRegion instead, the same unless cp15 has load mode on. A window
	// that is switched off is 1, which nothing matches. DTCMOdd: anything but the usual
	// 16 KB, reads and writes alike -- compiled ARM9 code then leaves DTCM to the C path.
	u32 DTCMRegion;
	u32 ITCMRegion;
	u32 DTCMMask, DTCMReadRegion, DTCMOdd;

	u16 timer[2][4];
	s32 timerMODE[2][4];
	u32 timerON[2][4];
	u32 timerRUN[2][4];
	u16 timerReload[2][4];

	u32 reg_IME[2];
	u32 reg_IE[2];
	u32 reg_IF[2];

	u32 reg_DISP3DCNT_bits;

	template<int PROCNUM> u32 gen_IF();

	BOOL divRunning;
	s64 divResult;
	s64 divMod;
	u32 divCnt;
	u64 divCycles;

	BOOL sqrtRunning;
	u32 sqrtResult;
	u32 sqrtCnt;
	u64 sqrtCycles;

	u16 SPI_CNT;
	u16 SPI_CMD;
	u16 AUX_SPI_CNT;
	u16 AUX_SPI_CMD;

	u64 gfx3dCycles;

	u8 powerMan_CntReg;
	BOOL powerMan_CntRegWritten;
	u8 powerMan_Reg[4];

	memory_chip_t fw;

	nds_dscard dscard[2];

	// All MMU ARM 9 memory is allocated here !!!
	int MMU_Alloc()
	{
		//ARM9 mem
		ARM9_ITCM = ARM9_DTCM = MAIN_MEM = ARM9_REG = ARM9_BIOS = ARM9_VMEM = 0;

		// ITCM / DTCM / main RAM are 64 KB aligned: the JIT's inline access
		// path then forms each host base with a single lis (no ori). Same
		// heap as before (memalign returns the unused head / tail slack).
		// moBoot() (mem_opt.h) has taken them from MEM1 before all else.
		u8 *const ds = moDsMem();
		ARM9_ITCM = ds ? ds + MO_DS_ITCM : (u8*)memalign(0x10000, 0x8000);
		
		if (!ARM9_ITCM)
		{
			MMU_Free();
			return -1;
		}
    
		ARM9_DTCM = ds ? ds + MO_DS_DTCM : (u8*)memalign(0x10000, 0x4000);

		if (!ARM9_DTCM)
		{
			MMU_Free();
			return -2;
		}

		/* this has been expanded to 8MB to support debug consoles 
		
			-- nope sorry this is Wii you only get 4MB - Scanff
			
		*/
		MAIN_MEM = ds ? ds + MO_DS_MAIN : (u8*)memalign(0x10000, 0x400000);

		if (!MAIN_MEM)
		{
			MMU_Free();
			return -3;
		}
		// 400k
		ARM9_REG = new u8[0x40000];

		if (!ARM9_REG)
		{
			MMU_Free();
			return -4;
		}

		ARM9_BIOS = ds ? ds + MO_DS_BIOS : new u8[0x8000];

		if (!ARM9_BIOS)
		{
			MMU_Free();
			return -5;
		}

		ARM9_VMEM = new u8[0x800];

		if (!ARM9_VMEM)
		{
			MMU_Free();
			return -6;
		}

	
		return 0;
	};

	void MMU_Free()
	{
		//ARM9 mem
		
		if (moDsMem())   // (kept for good)
			ARM9_ITCM = ARM9_DTCM = MAIN_MEM = ARM9_BIOS = 0;

		if (ARM9_ITCM)
		{
			free(ARM9_ITCM);
			ARM9_ITCM = 0;
		}
    
		if (ARM9_DTCM)
		{
			free(ARM9_DTCM);
			ARM9_DTCM = 0;
		}

		
		if (MAIN_MEM)
		{
			free(MAIN_MEM);
			MAIN_MEM = 0;
		}

		if (ARM9_REG)
		{
			delete [] ARM9_REG;
			ARM9_REG = 0;
		}

		if (ARM9_BIOS)
		{
			delete [] ARM9_BIOS;
			ARM9_BIOS = 0;
		}

		if (ARM9_VMEM)
		{
			delete [] ARM9_VMEM;
			ARM9_VMEM = 0;
		}
	};

};

//this contains things which can't be memzeroed because they are smarter classes
struct MMU_struct_new
{
	MMU_struct_new() ;
	BackupDevice backupDevice;
	DmaController dma[2][4];
	TGXSTAT gxstat;
	// Bit procnum*4+chan set iff that channel is enabled with startmode GXFifo: the
	// only channels triggerDma(EDMAMode_GXFifo) can act on (DmaController::syncGxFifoMask).
	u8 gxfifoDmaMask;

	void write_dma(const int proc, const int size, const u32 adr, const u32 val);
	u32 read_dma(const int proc, const int size, const u32 adr);
	bool is_dma(const u32 adr) { return adr >= _REG_DMA_CONTROL_MIN && adr <= _REG_DMA_CONTROL_MAX; }
};

extern MMU_struct MMU;
extern MMU_struct_new MMU_new;


struct armcpu_memory_iface {
  /** the 32 bit instruction prefetch */
  u32 FASTCALL (*prefetch32)( void *data, u32 adr);

  /** the 16 bit instruction prefetch */
  u16 FASTCALL (*prefetch16)( void *data, u32 adr);

  /** read 8 bit data value */
  u8 FASTCALL (*read8)( void *data, u32 adr);
  /** read 16 bit data value */
  u16 FASTCALL (*read16)( void *data, u32 adr);
  /** read 32 bit data value */
  u32 FASTCALL (*read32)( void *data, u32 adr);

  /** write 8 bit data value */
  void FASTCALL (*write8)( void *data, u32 adr, u8 val);
  /** write 16 bit data value */
  void FASTCALL (*write16)( void *data, u32 adr, u16 val);
  /** write 32 bit data value */
  void FASTCALL (*write32)( void *data, u32 adr, u32 val);

  void *data;
};


void MMU_Init(void);
void MMU_DeInit(void);

void MMU_Reset( void);

void MMU_setRom(u8 * rom, u32 mask);
void MMU_unsetRom( void);

void print_memory_profiling( void);

// Memory reading/writing (old)
u8 FASTCALL MMU_read8(u32 proc, u32 adr);
u16 FASTCALL MMU_read16(u32 proc, u32 adr);
u32 FASTCALL MMU_read32(u32 proc, u32 adr);
void FASTCALL MMU_write8(u32 proc, u32 adr, u8 val);
void FASTCALL MMU_write16(u32 proc, u32 adr, u16 val);
void FASTCALL MMU_write32(u32 proc, u32 adr, u32 val);
 
//template<int PROCNUM> void FASTCALL MMU_doDMA(u32 num);

//The base ARM memory interfaces
extern struct armcpu_memory_iface arm9_base_memory_iface;
extern struct armcpu_memory_iface arm7_base_memory_iface;
extern struct armcpu_memory_iface arm9_direct_memory_iface;	

#define VRAM_BANKS 9
#define VRAM_BANK_A 0
#define VRAM_BANK_B 1
#define VRAM_BANK_C 2
#define VRAM_BANK_D 3
#define VRAM_BANK_E 4
#define VRAM_BANK_F 5
#define VRAM_BANK_G 6
#define VRAM_BANK_H 7
#define VRAM_BANK_I 8

#define VRAM_PAGE_ABG 0
#define VRAM_PAGE_BBG 128
#define VRAM_PAGE_AOBJ 256
#define VRAM_PAGE_BOBJ 384


struct VramConfiguration {

	enum Purpose {
		OFF, INVALID, ABG, BBG, AOBJ, BOBJ, LCDC, ARM7, TEX, TEXPAL, ABGEXTPAL, BBGEXTPAL, AOBJEXTPAL, BOBJEXTPAL
	};

	struct BankInfo {
		Purpose purpose;
		int ofs;
	} banks[VRAM_BANKS];
	
	inline void clear() {
		for(int i=0;i<VRAM_BANKS;i++) {
			banks[i].ofs = 0;
			banks[i].purpose = OFF;
		}
	}

	std::string describePurpose(Purpose p);
	std::string describe();
};

extern VramConfiguration vramConfiguration;

#define VRAM_ARM9_PAGES 512
extern u8 vram_arm9_map[VRAM_ARM9_PAGES];
FORCEINLINE void* MMU_gpu_map(u32 vram_addr)
{
	//this is supposed to map a single gpu vram address to emulator host memory
	//but it returns a pointer to some zero memory in case of accesses to unmapped memory.
	//this correctly handles the case with tile accesses to unmapped memory.
	//it could also potentially go through a different LUT than vram_arm9_map in case we discover
	//that it needs to be set up with different or no mirroring
	//(I think it is a reasonable possibility that only the cpu has the nutty mirroring rules)
	//
	//if this system isn't used, Fantasy Aquarium displays garbage in the first ingame screen
	//due to it storing 0x0F0F or somesuch in screen memory which points to a ridiculously big tile
	//which should contain all 0 pixels

	u32 vram_page = (vram_addr>>14)&(VRAM_ARM9_PAGES-1);
	u32 ofs = vram_addr & 0x3FFF;
	vram_page = vram_arm9_map[vram_page];
	//blank pages are handled by the extra 16KB of blank memory at the end of ARM9_LCD
	//and the fact that blank pages are mapped to appear at that location
	return MMU.ARM9_LCD + (vram_page<<14) + ofs;
}

template<int PROCNUM, MMU_ACCESS_TYPE AT> u8 _MMU_read08(u32 addr);
template<int PROCNUM, MMU_ACCESS_TYPE AT> u16 _MMU_read16(u32 addr);
template<int PROCNUM, MMU_ACCESS_TYPE AT> u32 _MMU_read32(u32 addr);
template<int PROCNUM, MMU_ACCESS_TYPE AT> void _MMU_write08(u32 addr, u8 val);
template<int PROCNUM, MMU_ACCESS_TYPE AT> void _MMU_write16(u32 addr, u16 val);
template<int PROCNUM, MMU_ACCESS_TYPE AT> void _MMU_write32(u32 addr, u32 val);
// JIT slow-path shortcut for the ARM9 IME / IE / IF registers (MMU.cpp).
bool MMU_ARM9_hotRead(u32 adr, u32 size, u32* out);   // JIT slow-path shortcuts, adr in 0x04000xxx or 0x04100010
bool MMU_ARM9_hotWrite(u32 adr, u32 val, u32 size);

template<int PROCNUM> FORCEINLINE u8 _MMU_read08(u32 addr) { return _MMU_read08<PROCNUM, MMU_AT_DATA>(addr); }
template<int PROCNUM> FORCEINLINE u16 _MMU_read16(u32 addr) { return _MMU_read16<PROCNUM, MMU_AT_DATA>(addr); }
template<int PROCNUM> FORCEINLINE u32 _MMU_read32(u32 addr) { return _MMU_read32<PROCNUM, MMU_AT_DATA>(addr); }
template<int PROCNUM> FORCEINLINE void _MMU_write08(u32 addr, u8 val) { _MMU_write08<PROCNUM, MMU_AT_DATA>(addr,val); }
template<int PROCNUM> FORCEINLINE void _MMU_write16(u32 addr, u16 val) { _MMU_write16<PROCNUM, MMU_AT_DATA>(addr,val); }
template<int PROCNUM> FORCEINLINE void _MMU_write32(u32 addr, u32 val) { _MMU_write32<PROCNUM, MMU_AT_DATA>(addr,val); }

void FASTCALL _MMU_ARM9_write08(u32 adr, u8 val);
void FASTCALL _MMU_ARM9_write16(u32 adr, u16 val);
void FASTCALL _MMU_ARM9_write32(u32 adr, u32 val);
u8  FASTCALL _MMU_ARM9_read08(u32 adr);
u16 FASTCALL _MMU_ARM9_read16(u32 adr);
u32 FASTCALL _MMU_ARM9_read32(u32 adr);

void FASTCALL _MMU_ARM7_write08(u32 adr, u8 val);
void FASTCALL _MMU_ARM7_write16(u32 adr, u16 val);
void FASTCALL _MMU_ARM7_write32(u32 adr, u32 val);
u8  FASTCALL _MMU_ARM7_read08(u32 adr);
u16 FASTCALL _MMU_ARM7_read16(u32 adr);
u32 FASTCALL _MMU_ARM7_read32(u32 adr);
bool MMU_ARM7_hotRead(u32 adr, u32 size, u32* out);   // JIT slow-path shortcuts, adr in 0x04000xxx
bool MMU_ARM7_hotWrite(u32 adr, u32 val, u32 size);

// roadmap #20 (GBA compat), §12.3 step 4: the GBA memory-map backend --
// a parallel function set to _MMU_ARM7_* above (per §7.1's precedent of
// ARM9/ARM7 as wholly separate hand-written functions), reached only when
// MMU.isGBA is set. See MMU.cpp for the address-decode/mirroring logic.
void FASTCALL _MMU_ARM7GBA_write08(u32 adr, u8 val);
void FASTCALL _MMU_ARM7GBA_write16(u32 adr, u16 val);
void FASTCALL _MMU_ARM7GBA_write32(u32 adr, u32 val);
u8  FASTCALL _MMU_ARM7GBA_read08(u32 adr);
u16 FASTCALL _MMU_ARM7GBA_read16(u32 adr);
u32 FASTCALL _MMU_ARM7GBA_read32(u32 adr);
u32 gbaOpenBus();              // what a read finds that nothing answers
extern bool gbaRomMirrored;    // the cartridge repeats past its end (Classic NES Series)

extern u32 partie;

static FORCEINLINE bool MMU_inDTCM_R(u32 addr) { return (addr & MMU.DTCMMask) == MMU.DTCMReadRegion; }
static FORCEINLINE bool MMU_inDTCM_W(u32 addr) { return (addr & MMU.DTCMMask) == MMU.DTCMRegion; }
void MMU_SetDTCM(u32 region, u32 ctrl);   // cp15 c9,c1,0 and c1,c0,0
void MMU_SetWRAMCNT(u8 val);              // the shared WRAM banks of both CPUs
void MMU_AfterStateLoad();                // both, from the loaded registers

extern u32 _MMU_MAIN_MEM_MASK;
extern u32 _MMU_MAIN_MEM_MASK16;
extern u32 _MMU_MAIN_MEM_MASK32;
inline void SetupMMU() {
	_MMU_MAIN_MEM_MASK = 0x3FFFFF;
	_MMU_MAIN_MEM_MASK16 = _MMU_MAIN_MEM_MASK & ~1;
	_MMU_MAIN_MEM_MASK32 = _MMU_MAIN_MEM_MASK & ~3;
}

//ALERT!!!!!!!!!!!!!!
//the following inline functions don't do the 0x0FFFFFFF mask.
//this may result in some unexpected behavior

FORCEINLINE u8 _MMU_read08(const int PROCNUM, const MMU_ACCESS_TYPE AT, const u32 addr)
{
	// roadmap #20 (GBA compat), §12.3 step 4: must be the first check --
	// GBA EWRAM/IWRAM alias the DS MAIN_MEM/ARM7_ERAM/SWIRAM address ranges
	// below, so this has to preempt them, not follow them. See MMU.isGBA's
	// comment. Never affects ARM9 (isGBA-mode ARM9 never executes per
	// §12.3 step 2, but any tool/debugger/Lua code still probing ARM9 here
	// must keep working exactly as before regardless).
	if (PROCNUM==ARMCPU_ARM7 && MMU.isGBA) return _MMU_ARM7GBA_read08(addr);
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
	{ u32 v; if (AT == MMU_AT_DATA && jitDiffRead(PROCNUM, addr, 1, &v)) return v; }
#endif
	//special handling for DMA: read 0 from TCM
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_DMA)
	{
		if(addr<0x02000000) return 0; //itcm
		if(MMU_inDTCM_W(addr)) return 0; //dtcm
	}

#ifdef HAVE_LUA
	CallRegisteredLuaMemHook(addr, 1, /*FIXME*/ 0, LUAMEMHOOK_READ);
#endif

	if(PROCNUM==ARMCPU_ARM9)
		if(MMU_inDTCM_R(addr))
		{
			//Returns data from DTCM (ARM9 only)
			return T1ReadByte(MMU.ARM9_DTCM, addr & 0x3FFF);
		}

	if ( (addr & 0x0F000000) == 0x02000000)
		return T1ReadByte( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK);

	if(PROCNUM==ARMCPU_ARM9) return _MMU_ARM9_read08(addr);
	else return _MMU_ARM7_read08(addr);
}

FORCEINLINE u16 _MMU_read16(const int PROCNUM, const MMU_ACCESS_TYPE AT, const u32 addr)
{
	// roadmap #20 (GBA compat), §12.3 step 4: see _MMU_read08's comment.
	if (PROCNUM==ARMCPU_ARM7 && MMU.isGBA)
	{
		if (AT==MMU_AT_CODE && addr < 0x4000) return T1ReadWord_guaranteedAligned(MMU.GBA_BIOS, addr & 0x3FFE);   // data reads there: gbaBiosLatch()
		return _MMU_ARM7GBA_read16(addr);
	}
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
	{ u32 v; if (AT == MMU_AT_DATA && jitDiffRead(PROCNUM, addr, 2, &v)) return v; }
#endif
	//special handling for DMA: read 0 from TCM
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_DMA)
	{
		if(addr<0x02000000) return 0; //itcm
		if(MMU_inDTCM_W(addr)) return 0; //dtcm
	}

#ifdef HAVE_LUA
	CallRegisteredLuaMemHook(addr, 2, /*FIXME*/ 0, LUAMEMHOOK_READ);
#endif

	//special handling for execution from arm9, since we spend so much time in there
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_CODE)
	{
		if ((addr & 0x0F000000) == 0x02000000)
			return T1ReadWord_guaranteedAligned( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK16);

		if(addr<0x02000000) 
			return T1ReadWord_guaranteedAligned(MMU.ARM9_ITCM, addr&0x7FFE);

		goto dunno;
	}

	if(PROCNUM==ARMCPU_ARM9)
		if(MMU_inDTCM_R(addr))
		{
			//Returns data from DTCM (ARM9 only)
			return T1ReadWord_guaranteedAligned(MMU.ARM9_DTCM, addr & 0x3FFE);
		}

	if ( (addr & 0x0F000000) == 0x02000000)
		return T1ReadWord_guaranteedAligned( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK16);

dunno:
	if(PROCNUM==ARMCPU_ARM9) return _MMU_ARM9_read16(addr);
	else return _MMU_ARM7_read16(addr);
}

FORCEINLINE u32 _MMU_read32(const int PROCNUM, const MMU_ACCESS_TYPE AT, const u32 addr)
{
	// roadmap #20 (GBA compat), §12.3 step 4: see _MMU_read08's comment.
	if (PROCNUM==ARMCPU_ARM7 && MMU.isGBA)
	{
		if (AT==MMU_AT_CODE && addr < 0x4000) return T1ReadLong_guaranteedAligned(MMU.GBA_BIOS, addr & 0x3FFC);
		return _MMU_ARM7GBA_read32(addr);
	}
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
	{ u32 v; if (AT == MMU_AT_DATA && jitDiffRead(PROCNUM, addr, 4, &v)) return v; }
#endif
	//special handling for DMA: read 0 from TCM
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_DMA)
	{
		if(addr<0x02000000) return 0; //itcm
		if(MMU_inDTCM_W(addr)) return 0; //dtcm
	}

#ifdef HAVE_LUA
	CallRegisteredLuaMemHook(addr, 4, /*FIXME*/ 0, LUAMEMHOOK_READ);
#endif

	//special handling for execution from arm9, since we spend so much time in there
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_CODE)
	{
		if ( (addr & 0x0F000000) == 0x02000000)
			return T1ReadLong_guaranteedAligned( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK32);

		if(addr<0x02000000) 
			return T1ReadLong_guaranteedAligned(MMU.ARM9_ITCM, addr&0x7FFC);

		//what happens when we execute from DTCM? nocash makes it look like we get 0xFFFFFFFF but I can't seem to verify it
		//historically, desmume would fall through to its old memory map struct
		//which would return unused memory (0)
		//it seems the hardware returns 0 or something benign because in actuality 0xFFFFFFFF is an undefined opcode
		//and we know our handling for that is solid

		goto dunno;
	}

	//special handling for execution from arm7. try reading from main memory first
	if(PROCNUM==ARMCPU_ARM7)
	{
		if ( (addr & 0x0F000000) == 0x02000000)
			return T1ReadLong_guaranteedAligned( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK32);
		else if((addr & 0xFF800000) == 0x03800000)
			return T1ReadLong_guaranteedAligned(MMU.ARM7_ERAM, addr&0xFFFC);
		else if((addr & 0xFF800000) == 0x03000000)   // shared WRAM, as WRAMCNT maps it
			return T1ReadLong_guaranteedAligned(MMU.MMU_MEM[ARMCPU_ARM7][0x30], addr & MMU.MMU_MASK[ARMCPU_ARM7][0x30] & ~3);
	}


	//for other arm9 cases, we have to check from dtcm first because it is patched on top of the main memory range
	if(PROCNUM==ARMCPU_ARM9)
	{
		if(MMU_inDTCM_R(addr))
		{
			//Returns data from DTCM (ARM9 only)
			return T1ReadLong_guaranteedAligned(MMU.ARM9_DTCM, addr & 0x3FFC);
		}
	
		if ( (addr & 0x0F000000) == 0x02000000)
			return T1ReadLong_guaranteedAligned( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK32);
	}

dunno:
	if(PROCNUM==ARMCPU_ARM9) return _MMU_ARM9_read32(addr);
	else return _MMU_ARM7_read32(addr);
}

FORCEINLINE void _MMU_write08(const int PROCNUM, const MMU_ACCESS_TYPE AT, const u32 addr, u8 val)
{
	// roadmap #20 (GBA compat), §12.3 step 4: see _MMU_read08's comment.
	if (PROCNUM==ARMCPU_ARM7 && MMU.isGBA) { _MMU_ARM7GBA_write08(addr, val); return; }
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
	if (AT == MMU_AT_DATA && !jitDiffWrite(PROCNUM, addr, val, 1)) return;
#endif
	//special handling for DMA: discard writes to TCM
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_DMA)
	{
		if(addr<0x02000000) return; //itcm
		if(MMU_inDTCM_W(addr)) return; //dtcm
	}

	if(PROCNUM==ARMCPU_ARM9)
		if(MMU_inDTCM_W(addr))
		{
			T1WriteByte(MMU.ARM9_DTCM, addr & 0x3FFF, val);
#ifdef HAVE_LUA
			CallRegisteredLuaMemHook(addr, 1, val, LUAMEMHOOK_WRITE);
#endif
			return;
		}

	if ( (addr & 0x0F000000) == 0x02000000) {
		T1WriteByte( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK, val);
#ifdef HAVE_LUA
		CallRegisteredLuaMemHook(addr, 1, val, LUAMEMHOOK_WRITE);
#endif
#ifdef DIIS_JIT
		// P4: main RAM is shared -- ARM9 stores, ARM7 stores and DMA (either
		// CPU) from every PROCNUM/AT combination all funnel through this one
		// branch, so a single hook here covers all of them for the ARM7 JIT's
		// most common SMC/cross-CPU-aliasing case. Cheap no-op when nothing
		// is registered at this page. F1: tested inline against the runtime
		// CPU mode so Interpreter mode pays one load+branch here, not a call
		// (safe to skip: every mode switch flushes both caches -- jit.h).
		if (g_jitOn) jitInvalidateSMC(addr);
#endif
		return;
	}

	if(PROCNUM==ARMCPU_ARM9) _MMU_ARM9_write08(addr,val);
	else _MMU_ARM7_write08(addr,val);
#ifdef HAVE_LUA
	CallRegisteredLuaMemHook(addr, 1, val, LUAMEMHOOK_WRITE);
#endif
}

FORCEINLINE void _MMU_write16(const int PROCNUM, const MMU_ACCESS_TYPE AT, const u32 addr, u16 val)
{
	// roadmap #20 (GBA compat), §12.3 step 4: see _MMU_read08's comment.
	if (PROCNUM==ARMCPU_ARM7 && MMU.isGBA) { _MMU_ARM7GBA_write16(addr, val); return; }
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
	if (AT == MMU_AT_DATA && !jitDiffWrite(PROCNUM, addr, val, 2)) return;
#endif
	//special handling for DMA: discard writes to TCM
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_DMA)
	{
		if(addr<0x02000000) return; //itcm
		if(MMU_inDTCM_W(addr)) return; //dtcm
	}

	if(PROCNUM==ARMCPU_ARM9)
		if(MMU_inDTCM_W(addr))
		{
			T1WriteWord_guaranteedAligned(MMU.ARM9_DTCM, addr & 0x3FFE, val);
#ifdef HAVE_LUA
			CallRegisteredLuaMemHook(addr, 2, val, LUAMEMHOOK_WRITE);
#endif
			return;
		}

	if ( (addr & 0x0F000000) == 0x02000000) {
		T1WriteWord_guaranteedAligned( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK16, val);
#ifdef HAVE_LUA
		CallRegisteredLuaMemHook(addr, 2, val, LUAMEMHOOK_WRITE);
#endif
#ifdef DIIS_JIT
		if (g_jitOn) jitInvalidateSMC(addr); // see _MMU_write08's comment
#endif
		return;
	}

	if(PROCNUM==ARMCPU_ARM9) _MMU_ARM9_write16(addr,val);
	else _MMU_ARM7_write16(addr,val);
#ifdef HAVE_LUA
	CallRegisteredLuaMemHook(addr, 2, val, LUAMEMHOOK_WRITE);
#endif
}

FORCEINLINE void _MMU_write32(const int PROCNUM, const MMU_ACCESS_TYPE AT, const u32 addr, u32 val)
{
	// roadmap #20 (GBA compat), §12.3 step 4: see _MMU_read08's comment.
	if (PROCNUM==ARMCPU_ARM7 && MMU.isGBA) { _MMU_ARM7GBA_write32(addr, val); return; }
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
	if (AT == MMU_AT_DATA && !jitDiffWrite(PROCNUM, addr, val, 4)) return;
#endif
	//special handling for DMA: discard writes to TCM
	if(PROCNUM==ARMCPU_ARM9 && AT == MMU_AT_DMA)
	{
		if(addr<0x02000000) return; //itcm
		if(MMU_inDTCM_W(addr)) return; //dtcm
	}

	if(PROCNUM==ARMCPU_ARM9)
		if(MMU_inDTCM_W(addr))
		{
			T1WriteLong_guaranteedAligned(MMU.ARM9_DTCM, addr & 0x3FFC, val);
#ifdef HAVE_LUA
			CallRegisteredLuaMemHook(addr, 4, val, LUAMEMHOOK_WRITE);
#endif
			return;
		}

	if ( (addr & 0x0F000000) == 0x02000000) {
		T1WriteLong_guaranteedAligned( MMU.MAIN_MEM, addr & _MMU_MAIN_MEM_MASK32, val);
#ifdef HAVE_LUA
		CallRegisteredLuaMemHook(addr, 4, val, LUAMEMHOOK_WRITE);
#endif
#ifdef DIIS_JIT
		if (g_jitOn) jitInvalidateSMC(addr); // see _MMU_write08's comment
#endif
		return;
	}

	if(PROCNUM==ARMCPU_ARM9) _MMU_ARM9_write32(addr,val);
	else _MMU_ARM7_write32(addr,val);
#ifdef HAVE_LUA
	CallRegisteredLuaMemHook(addr, 4, val, LUAMEMHOOK_WRITE);
#endif
}


//#ifdef MMU_ENABLE_ACL
//	void FASTCALL MMU_write8_acl(u32 proc, u32 adr, u8 val);
//	void FASTCALL MMU_write16_acl(u32 proc, u32 adr, u16 val);
//	void FASTCALL MMU_write32_acl(u32 proc, u32 adr, u32 val);
//	u8 FASTCALL MMU_read8_acl(u32 proc, u32 adr, u32 access);
//	u16 FASTCALL MMU_read16_acl(u32 proc, u32 adr, u32 access);
//	u32 FASTCALL MMU_read32_acl(u32 proc, u32 adr, u32 access);
//#else
//	#define MMU_write8_acl(proc, adr, val)  _MMU_write08<proc>(adr, val)
//	#define MMU_write16_acl(proc, adr, val) _MMU_write16<proc>(adr, val)
//	#define MMU_write32_acl(proc, adr, val) _MMU_write32<proc>(adr, val)
//	#define MMU_read8_acl(proc,adr,access)  _MMU_read08<proc>(adr)
//	#define MMU_read16_acl(proc,adr,access) ((access==CP15_ACCESS_EXECUTE)?_MMU_read16<proc,MMU_AT_CODE>(adr):_MMU_read16<proc,MMU_AT_DATA>(adr))
//	#define MMU_read32_acl(proc,adr,access) ((access==CP15_ACCESS_EXECUTE)?_MMU_read32<proc,MMU_AT_CODE>(adr):_MMU_read32<proc,MMU_AT_DATA>(adr))
//#endif

// The address of a word (low = 3) or halfword (1) access. On the GBA the bus gets it whole: the save memory looks at
// all of it, everything else aligns it (_MMU_ARM7GBA_*).
template<int PROCNUM> FORCEINLINE u32 busAddr(u32 adr, u32 low)
{
	return PROCNUM == ARMCPU_ARM7 && MMU.isGBA ? adr : adr & ~low;
}

// Use this macros for reading/writing, so the GDB stub isn't broken
#ifdef GDB_STUB
	#define READ32(a,b)		cpu->mem_if->read32(a,(b) & 0xFFFFFFFC)
	#define WRITE32(a,b,c)	cpu->mem_if->write32(a,(b) & 0xFFFFFFFC,c)
	#define READ16(a,b)		cpu->mem_if->read16(a,(b) & 0xFFFFFFFE)
	#define WRITE16(a,b,c)	cpu->mem_if->write16(a,(b) & 0xFFFFFFFE,c)
	#define READ8(a,b)		cpu->mem_if->read8(a,b)
	#define WRITE8(a,b,c)	cpu->mem_if->write8(a,b,c)
#else
	#define READ32(a,b)		_MMU_read32<PROCNUM>(busAddr<PROCNUM>(b, 3))
	#define WRITE32(a,b,c)	_MMU_write32<PROCNUM>(busAddr<PROCNUM>(b, 3),c)
	#define READ16(a,b)		_MMU_read16<PROCNUM>(busAddr<PROCNUM>(b, 1))
	#define WRITE16(a,b,c)	_MMU_write16<PROCNUM>(busAddr<PROCNUM>(b, 1),c)
	#define READ8(a,b)		_MMU_read08<PROCNUM>(b)
	#define WRITE8(a,b,c)	_MMU_write08<PROCNUM>(b, c)
#endif

template<int PROCNUM, MMU_ACCESS_TYPE AT>
FORCEINLINE u8 _MMU_read08(u32 addr) { return _MMU_read08(PROCNUM, AT, addr); }

template<int PROCNUM, MMU_ACCESS_TYPE AT>
FORCEINLINE u16 _MMU_read16(u32 addr) { return _MMU_read16(PROCNUM, AT, addr); }

template<int PROCNUM, MMU_ACCESS_TYPE AT>
FORCEINLINE u32 _MMU_read32(u32 addr) { return _MMU_read32(PROCNUM, AT, addr); }

template<int PROCNUM, MMU_ACCESS_TYPE AT>
FORCEINLINE void _MMU_write08(u32 addr, u8 val) { _MMU_write08(PROCNUM, AT, addr, val); }

template<int PROCNUM, MMU_ACCESS_TYPE AT>
FORCEINLINE void _MMU_write16(u32 addr, u16 val) { _MMU_write16(PROCNUM, AT, addr, val); }

template<int PROCNUM, MMU_ACCESS_TYPE AT>
FORCEINLINE void _MMU_write32(u32 addr, u32 val) { _MMU_write32(PROCNUM, AT, addr, val); }

// LDRH / LDRSH results. The ARM7TDMI rotates an unaligned LDRH and turns an unaligned
// LDRSH into LDRSB; the ARM9 ignores address bit 0.
template<int PROCNUM> FORCEINLINE u32 LDRH_VALUE(u32 adr)
{
	const u32 h = _MMU_read16<PROCNUM>(busAddr<PROCNUM>(adr, 1));
	return (PROCNUM == ARMCPU_ARM7 && (adr & 1)) ? (h >> 8) | (h << 24) : h;
}
template<int PROCNUM> FORCEINLINE u32 LDRSH_VALUE(u32 adr)
{
	const s32 h = (s16)_MMU_read16<PROCNUM>(busAddr<PROCNUM>(adr, 1));
	return (u32)((PROCNUM == ARMCPU_ARM7 && (adr & 1)) ? h >> 8 : h);
}

void FASTCALL MMU_DumpMemBlock(u8 proc, u32 address, u32 size, u8 *buffer);

#endif
