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


#ifndef FIFO_H
#define FIFO_H

#include <stdio.h>
#include "types.h"

//=================================================== IPC FIFO
typedef struct
{
	u32		buf[16];
	
	u8		head;
	u8		tail;
	u8		size;
} IPC_FIFO;

extern IPC_FIFO ipc_fifo[2];
extern void IPC_FIFOinit(u8 proc);
extern void IPC_FIFOsend(u8 proc, u32 val);
extern u32 IPC_FIFOrecv(u8 proc);
extern void IPC_FIFOcnt(u8 proc, u16 val);

//=================================================== GFX FIFO

//yeah, its oversize for now. thats a simpler solution
//moon seems to overdrive the fifo with immediate dmas
//i think this might be nintendo code too
#define HACK_GXIFO_SIZE 20000

typedef struct
{
	u32		param[HACK_GXIFO_SIZE];
	u32		head;           // start position
	u32		tail;           // tail
	u32		size;           // size FIFO buffer
	u8		cmd[HACK_GXIFO_SIZE];
} GFX_FIFO;

typedef struct
{
	u32		param[4];
	u8		cmd[4];
	u8		head;
	u8		tail;
	u8		size;
} GFX_PIPE;

extern GFX_PIPE gxPIPE;
extern GFX_FIFO gxFIFO;
extern u32 gxFifoPops;   // changes whenever entries leave gxFIFO (a pop run or a clear)
extern void GFX_PIPEclear();
extern void GFX_FIFOclear();
extern void GFX_FIFOsend(u8 cmd, u32 param);
extern bool GFX_PIPErecv(u8 *cmd, u32 *param);
// Task fifobatch: the same FIFO without the per-word event checks. Between
// GFX_FIFObatchBegin() and GFX_FIFObatchEnd(), GFX_FIFOsend() only pushes and the
// End raises what the pushes would have (see FIFO.cpp). GFX_PIPErecvNoEvents() pops
// without GFX_PIPErecv()'s event check; the caller runs GFX_FIFOhandleEvents() once
// after its last pop. Both are exact only while nds_timer and the GXSTAT IRQ mode can't
// change and nothing reads the FIFO state in between (no CPU runs).
extern void GFX_FIFObatchBegin();
extern void GFX_FIFObatchEnd();
extern bool GFX_PIPErecvNoEvents(u8 *cmd, u32 *param);
extern void GFX_FIFOhandleEvents();
// What GFX_FIFOsend() does after its push, for a caller that has pushed one entry itself.
extern void GFX_FIFOpushedOne();
extern void GFX_FIFOcnt(u32 val);

// Task gespeed: GFX_FIFOsend() inside a GFX_FIFObatchBegin/End section, inline (the
// caller knows the batch is open): the same push; End does the rest.
static FORCEINLINE void GFX_FIFOsendBatched(u8 cmd, u32 param)
{
	gxFIFO.cmd[gxFIFO.tail] = cmd;
	gxFIFO.param[gxFIFO.tail] = param;
	gxFIFO.tail++;
	gxFIFO.size++;
	if (gxFIFO.tail > HACK_GXIFO_SIZE-1) gxFIFO.tail = 0;

	if(gxFIFO.size>=HACK_GXIFO_SIZE) {
		printf("--FIFO FULL-- : %d\n",gxFIFO.size);
	}

}

//=================================================== Display memory FIFO
typedef struct
{
	u32		buf[0x6000];	// 256x192 32K color
	u32		head;			// head
	u32		tail;			// tail
} DISP_FIFO;

extern DISP_FIFO disp_fifo;
extern void DISP_FIFOinit();
extern void DISP_FIFOsend(u32 val);
extern u32 DISP_FIFOrecv();

#endif
