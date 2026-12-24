/*  Copyright (C) 2006 yopyop
    Copyright 2007 shash
    Copyright 2007-2009 DeSmuME team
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

#include "FIFO.h"
#include <string.h>
#include "armcpu.h"
#include "debug.h"
#include "mem.h"
#include "MMU.h"
#include "NDSSystem.h"
#include "gfx3d.h"

// ========================================================= IPC FIFO
IPC_FIFO ipc_fifo[2];		// 0 - ARM9
							// 1 - ARM7

void IPC_FIFOinit(u8 proc)
{
	memset(&ipc_fifo[proc], 0, sizeof(IPC_FIFO));
	T1WriteWord(MMU.MMU_MEM[proc][0x40], 0x184, 0x00000101);
}

void IPC_FIFOsend(u8 proc, u32 val)
{
	u16 cnt_l = T1ReadWord(MMU.MMU_MEM[proc][0x40], 0x184);
	if (!(cnt_l & IPCFIFOCNT_FIFOENABLE)) return; // FIFO disabled
	u8 proc_remote = proc ^ 1;
	
	if (ipc_fifo[proc].size > 15)
	{
		cnt_l |= IPCFIFOCNT_FIFOERROR;
		T1WriteWord(MMU.MMU_MEM[proc][0x40], 0x184, cnt_l);
		return;
	}
	
	u16 cnt_r = T1ReadWord(MMU.MMU_MEM[proc_remote][0x40], 0x184);
	const bool wasEmpty = ipc_fifo[proc].size == 0;
	
	cnt_l &= 0xBFFC;		// clear send empty bit & full
	cnt_r &= 0xBCFF;		// set recv empty bit & full
	ipc_fifo[proc].buf[ipc_fifo[proc].tail] = val;
	ipc_fifo[proc].tail++;
	ipc_fifo[proc].size++;
	if (ipc_fifo[proc].tail > 15) ipc_fifo[proc].tail = 0;
	
	if (ipc_fifo[proc].size > 15)
	{
		cnt_l |= IPCFIFOCNT_SENDFULL;	// set send full bit
		cnt_r |= IPCFIFOCNT_RECVFULL;	// set recv full bit
	}
	
	T1WriteWord(MMU.MMU_MEM[proc][0x40], 0x184, cnt_l);
	T1WriteWord(MMU.MMU_MEM[proc_remote][0x40], 0x184, cnt_r);
	
	// IRQ18 (recv not empty): the receiver's enable, on the empty -> not-empty
	// edge (GBATEK/melonDS)
	RTD(rtdIpc(proc, true, val, ipc_fifo[proc].size);)
	if (wasEmpty && (cnt_r & IPCFIFOCNT_RECVIRQEN)) setIF(proc_remote, 1 << 18);
}

u32 IPC_FIFOrecv(u8 proc)
{
	u16 cnt_l = T1ReadWord(MMU.MMU_MEM[proc][0x40], 0x184);
	if (!(cnt_l & IPCFIFOCNT_FIFOENABLE)) return (0);	// FIFO disabled
	u8 proc_remote = proc ^ 1;

	u32 val = 0;

	if ( ipc_fifo[proc_remote].size == 0 )		// remote FIFO error
	{
		// reads back the most recently received word (no$gba/hardware)
		cnt_l |= IPCFIFOCNT_FIFOERROR;
		T1WriteWord(MMU.MMU_MEM[proc][0x40], 0x184, cnt_l);
		return ipc_fifo[proc_remote].buf[(ipc_fifo[proc_remote].head + 15) & 15];
	}

	u16 cnt_r = T1ReadWord(MMU.MMU_MEM[proc_remote][0x40], 0x184);

	cnt_l &= 0xBCFF;		// clear send full bit & empty
	cnt_r &= 0xBFFC;		// set recv full bit & empty

	val = ipc_fifo[proc_remote].buf[ipc_fifo[proc_remote].head];
	ipc_fifo[proc_remote].head++;
	ipc_fifo[proc_remote].size--;
	if (ipc_fifo[proc_remote].head > 15) ipc_fifo[proc_remote].head = 0;
	
	//LOG("IPC%s recv FIFO 0x%08X size %03i (l 0x%X, tail %02i) (r 0x%X, tail %02i)\n", 
	//	proc?"7":"9", val, ipc_fifo[proc].size, cnt_l, ipc_fifo[proc].tail, cnt_r, ipc_fifo[proc^1].tail);
	

	if ( ipc_fifo[proc_remote].size == 0 )		// FIFO empty
	{
		cnt_l |= IPCFIFOCNT_RECVEMPTY;
		cnt_r |= IPCFIFOCNT_SENDEMPTY;
	}

	T1WriteWord(MMU.MMU_MEM[proc][0x40], 0x184, cnt_l);
	T1WriteWord(MMU.MMU_MEM[proc_remote][0x40], 0x184, cnt_r);
	
	// IRQ17 (send empty): the sender's enable, when this read empties its FIFO
	RTD(rtdIpc(proc_remote, false, val, ipc_fifo[proc_remote].size);)
	if (ipc_fifo[proc_remote].size == 0 && (cnt_r & IPCFIFOCNT_SENDIRQEN)) setIF(proc_remote, 1 << 17);
	
	return (val);
}

// GBATEK/melonDS: bit 3 flushes this CPU's send FIFO, writing 1 to bit 14
// acknowledges the error (0 leaves it), the empty/full bits are read-only, and
// turning an IRQ enable on while its condition holds raises it at once.
void IPC_FIFOcnt(u8 proc, u16 val)
{
	u16 cnt_l = T1ReadWord(MMU.MMU_MEM[proc][0x40], 0x184);
	u16 cnt_r = T1ReadWord(MMU.MMU_MEM[proc^1][0x40], 0x184);

	if (val & IPCFIFOCNT_SENDCLEAR)
	{
		ipc_fifo[proc].head = 0; ipc_fifo[proc].tail = 0; ipc_fifo[proc].size = 0;
		RTD(rtdIpcClear(proc);)
		cnt_l = (cnt_l & ~IPCFIFOCNT_SENDFULL) | IPCFIFOCNT_SENDEMPTY;
		cnt_r = (cnt_r & ~IPCFIFOCNT_RECVFULL) | IPCFIFOCNT_RECVEMPTY;
		T1WriteWord(MMU.MMU_MEM[proc^1][0x40], 0x184, cnt_r);
	}
	if ((val & IPCFIFOCNT_SENDIRQEN) && !(cnt_l & IPCFIFOCNT_SENDIRQEN) && ipc_fifo[proc].size == 0)
		setIF(proc, 1 << 17);
	if ((val & IPCFIFOCNT_RECVIRQEN) && !(cnt_l & IPCFIFOCNT_RECVIRQEN) && ipc_fifo[proc^1].size != 0)
		setIF(proc, 1 << 18);
	if (val & IPCFIFOCNT_FIFOERROR) cnt_l &= ~IPCFIFOCNT_FIFOERROR;

	cnt_l = (cnt_l & (IPCFIFOCNT_SENDEMPTY | IPCFIFOCNT_SENDFULL | IPCFIFOCNT_RECVEMPTY | IPCFIFOCNT_RECVFULL | IPCFIFOCNT_FIFOERROR))
	      | (val & IPCFIFOCNT_WRITEABLE);
	T1WriteWord(MMU.MMU_MEM[proc][0x40], 0x184, cnt_l);
}

// ========================================================= GFX FIFO
GFX_PIPE	gxPIPE;
GFX_FIFO	gxFIFO;
u32		gxFifoPops;

void GFX_PIPEclear()
{
	gxPIPE.head = 0;
	gxPIPE.tail = 0;
	gxPIPE.size = 0;
}

void GFX_FIFOclear()
{
	gxFIFO.head = 0;
	gxFIFO.tail = 0;
	gxFIFO.size = 0;
	gxFifoPops++;
}

// The GXFIFO IRQ request. Relaxed timing: when the flag is still set from an earlier request and
// the ARM9 hasn't enabled it, this one changes nothing, so it doesn't stop the core again.
static FORCEINLINE void gxfRequestIrq()
{
	if ((g_rtFlags & (RT_GEDRAIN | RT_GESYNC)) && (MMU.reg_IF[ARMCPU_ARM9] & (1<<21))
	    && !(MMU.reg_IME[ARMCPU_ARM9] && (MMU.reg_IE[ARMCPU_ARM9] & (1<<21)))) { RTD(rtdGxIrq(1);) return; }
	RTD(rtdGxIrq(0);)
	setIF(0, (1<<21));
}

static void GXF_FIFO_handleEvents()
{
	if(gxFIFO.size <= 127)
	{
		//TODO - should this always happen, over and over, until the dma is disabled?
		//or only when we change to this state?
		if(MMU_new.gxstat.gxfifo_irq == 1)
			gxfRequestIrq(); //the half gxfifo irq
		
		//might need to trigger a gxfifo dma
		triggerDmaGxFifo();
	}
	
	
	
	if(gxFIFO.size == 0) {
		//we just went to empty
		if(MMU_new.gxstat.gxfifo_irq == 2)
			gxfRequestIrq(); //the empty gxfifo irq
	}

}

// Task fifobatch: batched pushes (a DMA block into GXFIFO, DmaController::doCopy()).
// Per push, GFX_FIFOsend() runs GXF_FIFO_handleEvents() and NDS_RescheduleGXFIFO(1).
// Inside one DMA block nds_timer, the GXSTAT IRQ mode and every DMA channel's state are
// fixed and the FIFO only grows, so those calls are idempotent except for the cost sum:
// the half-IRQ / GXFIFO-DMA trigger fires iff any push left size <= 127 (the empty case
// can't follow a push), and the reschedule adds 1 per push. End replays exactly that.
// (Task gespeed: as the FIFO only grows, the pushes are the size gained and the first push
// left the smallest size, so End works both out from the size at Begin, with no per-push
// bookkeeping.)
static bool s_gxfBatch = false;
static u32  s_gxfBatchSize0;

void GFX_FIFObatchBegin()
{
	s_gxfBatch = true;
	s_gxfBatchSize0 = gxFIFO.size;
}

void GFX_FIFObatchEnd()
{
	s_gxfBatch = false;
	const u32 pushes = gxFIFO.size - s_gxfBatchSize0;
	if (pushes == 0) return;
	if (s_gxfBatchSize0 + 1 <= 127)   // some push left size <= 127
	{
		if(MMU_new.gxstat.gxfifo_irq == 1)
			gxfRequestIrq(); //the half gxfifo irq
		triggerDmaGxFifo();
	}
	RTD(rtdGxPushed(pushes); rtdGxLevel();)
	NDS_GXFIFOPushed(pushes);
}

void GFX_FIFOhandleEvents()
{
	GXF_FIFO_handleEvents();
}

void GFX_FIFOpushedOne()
{
	RTD(rtdGxPushed(1); rtdGxLevel();)
	// (GXF_FIFO_handleEvents() after a push: the FIFO isn't empty)
	if (gxFIFO.size <= 127 && (MMU_new.gxfifoDmaMask || MMU_new.gxstat.gxfifo_irq == 1)) GXF_FIFO_handleEvents();
	NDS_GXFIFOPushed(1);
}

void GFX_FIFOsend(u8 cmd, u32 param)
{
	//INFO("gxFIFO: send 0x%02X = 0x%08X (size %03i/0x%02X) gxstat 0x%08X\n", cmd, param, gxFIFO.size, gxFIFO.size, gxstat);
	//printf("fifo recv: %02X: %08X upto:%d\n",cmd,param,gxFIFO.size+1);
	gxFIFO.cmd[gxFIFO.tail] = cmd;
	gxFIFO.param[gxFIFO.tail] = param;
	gxFIFO.tail++;
	gxFIFO.size++;
	if (gxFIFO.tail > HACK_GXIFO_SIZE-1) gxFIFO.tail = 0;

	if(gxFIFO.size>=HACK_GXIFO_SIZE) {
		printf("--FIFO FULL-- : %d\n",gxFIFO.size);
	}
	
	//gxstat |= 0x08000000;		// set busy flag

	if (s_gxfBatch) return;   // GFX_FIFObatchEnd() does the events

	RTD(rtdGxPushed(1); rtdGxLevel();)
	GXF_FIFO_handleEvents();

	NDS_GXFIFOPushed(1);
}

// this function used ONLY in gxFIFO
bool GFX_PIPErecv(u8 *cmd, u32 *param)
{
	//gxstat &= 0xF7FFFFFF;		// clear busy flag

	if (gxFIFO.size == 0)
	{
		GXF_FIFO_handleEvents();
		return false;
	}
	
	*cmd = gxFIFO.cmd[gxFIFO.head];
	*param = gxFIFO.param[gxFIFO.head];
	
	gxFIFO.head++;
	gxFIFO.size--;
	if (gxFIFO.head > HACK_GXIFO_SIZE-1) gxFIFO.head = 0;
	
	GXF_FIFO_handleEvents();

	return true;
}

// Task fifobatch: GFX_PIPErecv() without the event check (see FIFO.h), for
// gfx3d_execute3D()'s loop. The FIFO only shrinks there, so one GFX_FIFOhandleEvents()
// after the last pop (or the failing one) raises exactly what the per-pop checks would.
bool GFX_PIPErecvNoEvents(u8 *cmd, u32 *param)
{
	if (gxFIFO.size == 0) return false;

	*cmd = gxFIFO.cmd[gxFIFO.head];
	*param = gxFIFO.param[gxFIFO.head];

	gxFIFO.head++;
	gxFIFO.size--;
	if (gxFIFO.head > HACK_GXIFO_SIZE-1) gxFIFO.head = 0;

	return true;
}

void GFX_FIFOcnt(u32 val)
{
        //zeromus: i dont like any of this.

        ////INFO("gxFIFO: write cnt 0x%08X (prev 0x%08X) FIFO size %03i PIPE size %03i\n", val, gxstat, gxFIFO.size, gxPIPE.size);

        //if (val & (1<<29))            // clear? (only in homebrew?)
        //{
        //      GFX_PIPEclear();
        //      GFX_FIFOclear();
        //      return;
        //}

        //if (val & (1<<15))            // projection stack pointer reset
        //{
        //      gfx3d_ClearStack();
        //      val &= 0xFFFF5FFF;              // clear reset (bit15) & stack level (bit13)
        //}

        //T1WriteLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x600, val);

        //if (gxFIFO.size == 0)         // empty
        //{
        //      if (val & 0x80000000)   // IRQ: empty
        //              setIF(0, (1<<21));
        //}
}

// ========================================================= DISP FIFO
DISP_FIFO	disp_fifo;

void DISP_FIFOinit()
{
	memset(&disp_fifo, 0, sizeof(DISP_FIFO));
}

void DISP_FIFOsend(u32 val)
{
	//INFO("DISP_FIFO send value 0x%08X (head 0x%06X, tail 0x%06X)\n", val, disp_fifo.head, disp_fifo.tail);
	disp_fifo.buf[disp_fifo.tail] = val;
	disp_fifo.tail++;
	if (disp_fifo.tail > 0x5FFF)
		disp_fifo.tail = 0;
}

u32 DISP_FIFOrecv()
{
	//if (disp_fifo.tail == disp_fifo.head) return (0); // FIFO is empty
	u32 val = disp_fifo.buf[disp_fifo.head];
	disp_fifo.head++;
	if (disp_fifo.head > 0x5FFF)
		disp_fifo.head = 0;
	return (val);
}
