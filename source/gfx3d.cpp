/*  Copyright (C) 2006 yopyop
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

//This file implements the geometry engine hardware component.
//This handles almost all of the work of 3d rendering, leaving the renderer
//plugin responsible only for drawing primitives.

//#define FLUSHMODE_HACK

#include <algorithm>
#include <assert.h>
#include <math.h>
#include <string.h>
#include <malloc.h>
#include <ogc/lwp_watchdog.h>
#include "armcpu.h"
#include "debug.h"
#include "gfx3d.h"
#include "matrix.h"
#include "bits.h"
#include "MMU.h"
#include "render3D.h"
#include "mem.h"
#include "types.h"
#include "saves.h"
#include "NDSSystem.h"
#include "readwrite.h"
#include "FIFO.h"
#include "GPU.h"
#include "perf_zones.h"
#include "gx/gx_ds_3d_render.h"   // gxDs3dGeomFrameSupported (deferred-raster gate)
#include "gx/gx_rendermode.h"
#include "gx/gx_fence.h"
#include "gx/gx_fallback_log.h"
#include "gx/gx_ds_enginea_render.h"   // gxDsEngineA3dHoldOk
#include "skip3d.h"
#include "mem_opt.h"
#ifdef DSA_RASTERSKIP_STATS
#include "harness/harness_profile.h"
#endif
#include <queue>

/*
thoughts on flush timing:
I think a flush is supposed to queue up and wait to happen during vblank sometime.
But, we have some games that continue to do work after a flush but before a vblank.
Since our timing is bad anyway, and we're not sure when the flush is really supposed to happen,
then this leaves us in a bad situation.
What makes it worse is that if flush is supposed to be deferred, then we have to queue these
errant geometry commands. That would require a better gxfifo we have now, and some mechanism to block
while the geometry engine is stalled (which doesnt exist).
Since these errant games are nevertheless using flush command to represent the end of a frame, we deem this
a good time to execute an actual flush.
I think we originally didnt do this because we found some game that it glitched, but that may have been
resolved since then by deferring actual rendering to the next vcount=0 (giving textures enough time to upload).
But since we're not sure how we'll eventually want this, I am leaving it sort of reconfigurable, doing all the work
in this function: */
static void gfx3d_doFlush();
static void gfx3d_normEpochBump();   // see s_normEpoch
static bool s_dirMtxCheck = true;     // Task ge-opt: see gfx3d_dirMtxCheck
static u32 s_shinGen;                 // Task ge-norm: shininess table generation, see gfx3d_normSig
static inline void gfx3d_lightProductsDirty();
static void gfx3d_resolveDeferredRender(bool beforeVBlankFlush);
static bool s_rasterDeferred = false;    // see gfx3d_VBlankEndSignal
static bool s_rasterGx = false;          // gfx3d_convertedScreen is this frame's GX readback (gfx3d_ensureRendered)
static bool s_rasterLatchValid = false;  // see gfx3d_rasterLatch; false until the first VBlank end after a reset/load
static u32 s_texVramGen = 1;             // gfx3d_texVramGen (gfx3d.h)
static bool s_flushFromVBlank = false;
#ifdef DSA_RASTERSKIP_STATS
// Why a deferred raster got resolved (index): 6 GetLineData15bpp (display capture of 3D),
// 7 GetLineData 8 VRAM remap 9 non-VBlank flush; the rest is savestate/scan. (1-5 were the
// raster-input writers before gfx3d_rasterLatch.)
static u32 s_rsWhy[10];
#define RS_WHY(k) do { if (s_rasterDeferred) ++s_rsWhy[k]; } while (0)
#else
#define RS_WHY(k) ((void)0)
#endif

#define GFX_NOARG_COMMAND 0x00
#define GFX_INVALID_COMMAND 0xFF
#define GFX_UNDEFINED_COMMAND 0xCC
static const u8 gfx3d_commandTypes[] = {
	/* 00 */ 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, //invalid commands; no parameters
	/* 10 */ 0x01,0x00,0x01,0x01,0x01,0x00,0x10,0x0C, 0x10,0x0C,0x09,0x03,0x03,0xCC,0xCC,0xCC, //matrix commands
	/* 20 */ 0x01,0x01,0x01,0x02,0x01,0x01,0x01,0x01, 0x01,0x01,0x01,0x01,0xCC,0xCC,0xCC,0xCC, //vertex and per-vertex material commands
	/* 30 */ 0x01,0x01,0x01,0x01,0x20,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, //lighting engine material commands
	/* 40 */ 0x01,0x00,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, //begin and end
	/* 50 */ 0x01,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, //swapbuffers
	/* 60 */ 0x01,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, //viewport
	/* 70 */ 0x03,0x02,0x01,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, //tests
	//0x80:
	/* 80 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,
	/* 90 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,
	/* A0 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,
	/* B0 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,
	/* C0 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,
	/* D0 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,
	/* E0 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,
	/* F0 */ 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC, 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC
};

// Task gedma: T1ReadLong_guaranteedAligned() as one byte-reversed load (lwbrx). GCC turns the
// __builtin_bswap32 of a load into lwz + rotlwi + 2x rlwimi here.
static FORCEINLINE u32 ldle32(const u8 *mem, u32 off){
#if defined(__PPC__) && defined(DIIS_FAST_LE_ACCESS)
	u32 v;
	__asm__("lwbrx %0,%y1" : "=r"(v) : "Z"(*(const u32 *)(mem + off)));
	return v;
#else
	return T1ReadLong_guaranteedAligned((u8 *)mem, off);
#endif
}

class GXF_Hardware{
public:
	GXF_Hardware(){
		reset();
	}
	void reset() {
		countdown = 0;
		commandCursor = 4;
		for(int i=0;i<4;i++) {
			commandsPending[i].command = 0;
			commandsPending[i].countdown = 0;
		}
		size = 0;
	}

	// Task gespeed: the parameter-word path stays inline; the packed-command unpack is
	// out of line (unpack()) so the common path doesn't pay its register saves. BATCHED:
	// the caller has a GFX_FIFObatchBegin() section open (gfx3d_sendCommandBlockToFIFO).
	template<bool BATCHED>
	FORCEINLINE void receive(u32 val){
		if (size > 0)
		{
			if (BATCHED) GFX_FIFOsendBatched(front().command, val);
			else GFX_FIFOsend(front().command, val);
			front().countdown--;
			if (front().countdown == 0) 
				frontDone<BATCHED>();
		} else {
			if (val == 0) return;	// nop
			unpack(val);
		}
	}

	// receive() for the common word, a parameter with no no-parameter command to push behind it: only
	// the push and the bookkeeping, the push events are the caller's (GFX_FIFOpushedOne() or an open
	// batch). False: not that, nothing done.
	FORCEINLINE bool receiveParam(u32 val){
		const u32 sz = size;
		if (sz == 0 || gxFIFO.size >= HACK_GXIFO_SIZE - 1) return false;
		CommandItem &it = commandsPending[commandCursor];
		const u32 left = (u8)(it.countdown - 1);
		if (left == 0 && sz > 1 && gfx3d_commandTypes[(&it)[1].command] == GFX_NOARG_COMMAND) return false;
		const u32 t = gxFIFO.tail;
		gxFIFO.cmd[t] = it.command;
		gxFIFO.param[t] = val;
		gxFIFO.tail = t + 1 > HACK_GXIFO_SIZE - 1 ? 0 : t + 1;
		gxFIFO.size++;
		it.countdown = (u8)left;
		if (left == 0) {
			size = sz - 1;
			if (sz > 1) commandCursor++;
		}
		return true;
	}

	// The front command got its last parameter: move on, pushing the no-parameter commands
	// that follow it in the packed word.
	template<bool BATCHED>
	FORCEINLINE void frontDone(){
		size--; 
		if (size == 0) return;
		dequeue();

		while (gfx3d_commandTypes[front().command] == GFX_NOARG_COMMAND)
		{
			if (BATCHED) GFX_FIFOsendBatched(front().command, 0);
			else GFX_FIFOsend(front().command, 0);
			size--; 
			if (size == 0) break;
			dequeue();
		}
	}

	// Whole packed words with all their parameters, from sp straight into the FIFO without
	// commandsPending: the same entries in the same order as receiveBlock below. todo words are there; returns the
	// words done (the last few and anything the FIFO state is needed for are left to the caller, which
	// has checked that the FIFO ring does not wrap within 4 * todo entries). A model's list uses few
	// different packed words, so a small table keeps what each expands to: its command bytes, one per
	// FIFO entry (up to 8), and where a no-parameter command's zero goes. Other words (more entries, two
	// such commands, an invalid one) are taken one command at a time.
	// raw: the word as it lies in memory (first command in the top byte); n: parameters, + 16 and
	// the no-parameter command's entry << 5 with one, 256: not kept. The zeroed table is right for raw 0.
	struct PackedWord { u32 raw, n, cmd[2]; };
	static __attribute__((noinline)) void packedWord(u32 raw, PackedWord &w){
		u32 np = 0, none = 0, z = 0;
		bool ok = true;
		w.raw = raw; w.cmd[0] = w.cmd[1] = 0;
		for (int k = 24; k >= 0; k -= 8) {
			const u32 cb = (raw >> k) & 0xFF, t = gfx3d_commandTypes[cb];
			if (cb == 0) continue;
			const u32 e = np + none, m = t ? t : 1;
			if (t > 0x20 || e + m > 8) { ok = false; break; }
			for (u32 q = 0; q < m; q++) ((u8 *)w.cmd)[e + q] = (u8)cb;
			if (t) np += t;
			else { z = e; none++; }
		}
		w.n = !ok || none > 1 ? 256 : none ? np | 16 | (z << 5) : np;
	}
	static __attribute__((noinline)) u32 blockWords(const u8 *sp, u32 todo, u8 *&cpr, u32 *&ppr){
		static PackedWord s_pw[256] __attribute__((aligned(32)));
		u8 *cp = cpr;
		u32 *pp = ppr;
		const u8 *const sp0 = sp, *const se = sp + 4 * (todo - 8);
		while (sp < se)
		{
			const u32 raw = *(const u32 *)sp;
			// (two entries, one cache line, for each hash; the newest first)
			PackedWord *e = &s_pw[((raw * 0x9E3779B1u) >> 25) * 2];
			if (__builtin_expect(e->raw != raw, 0) && (++e)->raw != raw) { *e = e[-1]; --e; packedWord(raw, *e); }
			const u32 n = e->n, c0 = e->cmd[0], c1 = e->cmd[1];
			((u32 *)cp)[0] = c0; ((u32 *)cp)[1] = c1;
			if (__builtin_expect(n <= 8, 1))
			{
				pp[0] = ldle32(sp, 4); pp[1] = ldle32(sp, 8); pp[2] = ldle32(sp, 12); pp[3] = ldle32(sp, 16);
				if (n > 4) { pp[4] = ldle32(sp, 20); pp[5] = ldle32(sp, 24); pp[6] = ldle32(sp, 28); pp[7] = ldle32(sp, 32); }
				cp += n; pp += n; sp += 4 + 4 * n;
			}
			else if (n < 256)
			{
				u32 z = n >> 5, np = n & 15;
				cp += np + 1;
				for (sp += 4; z != 0; z--, np--) { *pp++ = ldle32(sp, 0); sp += 4; }
				*pp++ = 0;
				for (; np != 0; np--) { *pp++ = ldle32(sp, 0); sp += 4; }
			}
			else
			{
				u32 np = 0;
				for (int k = 24; k >= 0; k -= 8) { const u32 t = gfx3d_commandTypes[(raw >> k) & 0xFF]; if (t <= 0x20) np += t; }
				if (sp + 4 + 4 * np > se) break;
				sp += 4;
				for (int k = 24; k >= 0; k -= 8) {
					const u32 cb = (raw >> k) & 0xFF, t = gfx3d_commandTypes[cb];
					if (t == 0) { *cp++ = (u8)cb; *pp++ = 0; }
					else if (t <= 0x20)
						for (u32 q = t; q != 0; q--) { *cp++ = (u8)cb; *pp++ = ldle32(sp, 0); sp += 4; }
				}
			}
		}
		cpr = cp; ppr = pp;
		return (u32)(sp - sp0) >> 2;
	}

	// Task gedma: receive<true>() over a whole DMA block of main-RAM words (see
	// gfx3d_sendCommandBlockToFIFO). Same words, same FIFO pushes in the same order, same
	// state after the block; only the bookkeeping is batched. The FIFO push state (tail,
	// size) and the hardware state (size, cursor) live in locals for the whole block, the
	// packed-command unpack is inline, and nothing is called per word: the per-word
	// receive<true>() reloads and stores every one of those fields (the pushes are byte and
	// word stores, and with -fno-strict-aliasing none of them may stay in a register) and
	// calls unpack() for each packed word. The caller has checked the FIFO can't fill (size +
	// 4*todo < HACK_GXIFO_SIZE; one word pushes at most four entries), so the "FIFO FULL"
	// diagnostic can't fire and the ring index only wraps.
	// FIXED_DST: dstinc == 0, so every I/O-page store hits the same word and only the last
	// one is visible (nothing reads it in between).
	// Task mkds-dma: the front command's byte and countdown live in registers (c, rem =
	// countdown - 1 as the u8 decrement sees it) and go back to commandsPending when it
	// completes (countdown 0, as the per-word decrement leaves it) or the block ends; the
	// pushes go through two pointers and the FIFO tail / size are worked out from them at the
	// end. WRAP: the ring index may reach the end inside this block (tail + 4*todo >=
	// HACK_GXIFO_SIZE), else the per-push wrap test is left out. Same pushes, same
	// commandsPending / size / cursor after the block.
	template<bool FIXED_DST, bool WRAP>
	FORCEINLINE void receiveBlock(u32 src, u32 srcinc, u32 dst, u32 dstinc, u32 todo, u32 *io){
		const u8 *const mem = MMU.MAIN_MEM;
		const u32 mask = _MMU_MAIN_MEM_MASK32;
		CommandItem *const pend = commandsPending;
		u8 *cp = gxFIFO.cmd + gxFIFO.tail;
		u32 *pp = gxFIFO.param + gxFIFO.tail;
		u32 wraps = 0;
		u32 sz = size;
		CommandItem *pc = pend + commandCursor;
		u32 c = 0, rem = 0;
		if (sz > 0) { c = pc->command; rem = (u8)(pc->countdown - 1); }
#define GXF_BLOCK_PUSH(cc, p) do { *cp++ = (u8)(cc); *pp++ = (p); \
			if (WRAP && cp == gxFIFO.cmd + HACK_GXIFO_SIZE) { cp = gxFIFO.cmd; pp = gxFIFO.param; wraps++; } } while (0)
		for (u32 i = todo; i != 0; i--)
		{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ && !defined(GE_MUTATE_BLOCKWORD)
			if (FIXED_DST && !WRAP && sz == 0 && srcinc == 4 && i > 16 && (src & mask) + 4 * i <= mask && cp + 4 * i + 8 <= gxFIFO.cmd + HACK_GXIFO_SIZE)
			{
				const u32 done = blockWords(mem + (src & mask), i, cp, pp);
				src += 4 * done; i -= done;
				if (i == 0) break;
			}
#endif
			const u32 val = ldle32(mem, src & mask);
			src += srcinc;
			if (!FIXED_DST) { io[(dst & 0xFFF) >> 2] = val; dst += dstinc; }
			if (sz > 0)
			{
				// a parameter of the front command (receive<true>() + frontDone<true>())
				GXF_BLOCK_PUSH(c, val);
				if (rem != 0) { rem--; continue; }
				pc->countdown = 0;
				if (--sz == 0) continue;
				pc++;
				// push the no-parameter commands that follow it in the packed word
				while (gfx3d_commandTypes[pc->command] == GFX_NOARG_COMMAND)
				{
					GXF_BLOCK_PUSH(pc->command, 0);
					if (--sz == 0) break;
					pc++;
				}
				if (sz > 0) { c = pc->command; rem = (u8)(pc->countdown - 1); }
			}
			else if (val != 0)
			{
				// a packed command word (unpack()); a 0 word is a nop
				pc = pend; sz = 0;
				const u32 c0 = val & 0xFF, c1 = (val >> 8) & 0xFF, c2 = (val >> 16) & 0xFF, c3 = val >> 24;
				const u32 t0 = gfx3d_commandTypes[c0], t1 = gfx3d_commandTypes[c1];
				const u32 t2 = gfx3d_commandTypes[c2], t3 = gfx3d_commandTypes[c3];
				if (((t0 - 1) | (t1 - 1) | (t2 - 1) | (t3 - 1)) < 0x20)
				{
					// (Task mkds-dma) four commands that all take parameters (1..0x20 each):
					// the loop below queues all four and pushes nothing
					pend[0].command = (u8)c0; pend[0].countdown = (u8)t0;
					pend[1].command = (u8)c1; pend[1].countdown = (u8)t1;
					pend[2].command = (u8)c2; pend[2].countdown = (u8)t2;
					pend[3].command = (u8)c3; pend[3].countdown = (u8)t3;
					sz = 4; c = c0; rem = t0 - 1;
					continue;
				}
				for (u32 k = 0; k < 4; k++)
				{
					const u32 cb = (val >> (8*k)) & 0xFF;
					const u32 t = gfx3d_commandTypes[cb];
					if (t > 0x20) continue;	// GFX_INVALID_COMMAND / GFX_UNDEFINED_COMMAND (the rest are parameter counts)
					pend[sz].command = (u8)cb;
					pend[sz].countdown = (u8)t;
					if (t == 0 && sz == 0)	// no parameters and nothing ahead of it: straight into the FIFO
					{
						GXF_BLOCK_PUSH(cb, 0);
						while (k < 3)
						{
							const u32 n = (val >> (8*(k+1))) & 0xFF;
							if (n == 0 || gfx3d_commandTypes[n] != GFX_NOARG_COMMAND) break;
							GXF_BLOCK_PUSH(n, 0);
							k++;
						}
					}
					else
						sz++;
				}
				if (sz > 0) { c = pend[0].command; rem = (u8)(pend[0].countdown - 1); }
			}
		}
#undef GXF_BLOCK_PUSH
		if (sz > 0) pc->countdown = (u8)(rem + 1);
		const u32 tail = (u32)(cp - gxFIFO.cmd);
		gxFIFO.size += tail + wraps * HACK_GXIFO_SIZE - gxFIFO.tail;
		gxFIFO.tail = tail;
		size = sz; commandCursor = (u32)(pc - pend);
		// (the last word read: every I/O-page store hit this one word)
		if (FIXED_DST && todo != 0) io[(dst & 0xFFF) >> 2] = ldle32(mem, (src - srcinc) & mask);
	}

	__attribute__((noinline)) void unpack(u32 val){
		{
			const u8 commands[] = { val&0xFF, (val>>8)&0xFF, (val>>16)&0xFF, (val>>24)&0xFF };
			const u8 commandTypes[] = { gfx3d_commandTypes[commands[0]], gfx3d_commandTypes[commands[1]], gfx3d_commandTypes[commands[2]], gfx3d_commandTypes[commands[3]] };

			commandCursor = 0;
			if (((commandTypes[0] - 1u) | (commandTypes[1] - 1u) | (commandTypes[2] - 1u) | (commandTypes[3] - 1u)) < 0x20)
			{
				// (as receiveBlock: four commands that all take parameters)
				for (int i = 0; i < 4; i++) { commandsPending[i].command = commands[i]; commandsPending[i].countdown = commandTypes[i]; }
				size = 4;
				return;
			}
			size = 0;

			// A �command without parameters� is one of the four following commands:
			// - PushMatrix
			// - LoadIdentity
			// - End
			// - Commands undefined within the region between 0x10 and 0xFF

			for (u8 i = 0; i < 4; i++)
			{
				if (commandTypes[i] == GFX_INVALID_COMMAND)
				{
					//printf("gfx3D: invalid command (%02X)\n", commands[i]);
					continue;
				}

				if (commandTypes[i] == GFX_UNDEFINED_COMMAND)
				{
					//printf("gfx3D: undefined command (%02X)\n", commands[i]);
					continue;
				}
				commandsPending[size].command = commands[i];
				commandsPending[size].countdown = commandTypes[i];
				//printf("%i: CMD %02X size %i\n", i, commands[i], commandsPending[size].countdown);
				if ((commandsPending[size].countdown == 0) && (size == 0)) // cmd 0x11, 0x15, 0x41 - no params
				{
					GFX_FIFOsend(commands[i], 0);

					// Task gespeed: was (i < 4), which read commands[4] (past the array, a stack byte)
					// when the word's last command was a lone no-arg one.
					while ((i < 3) && commands[i+1] != 0 && gfx3d_commandTypes[commands[i+1]] == GFX_NOARG_COMMAND)
						GFX_FIFOsend(commands[++i], 0);
				}
				else
					size++;
			}
		}
	}

	struct CommandItem {
		u8 command, countdown;
	} commandsPending[4];

	u32 commandCursor;
	u8 countdown;

private:
	void dequeue() { commandCursor++; }
	CommandItem& front() { return commandsPending[commandCursor]; }
	u32 size;
public:

	void savestate(EMUFILE *f)
	{
		//TODO - next time we invalidate savestates, simplify this format.
		write32le(1,f); //version
		write32le(size,f);
		write32le(commandCursor,f);
		for(u32 i=0;i<4;i++) write8le(commandsPending[i].command,f);
		for(u32 i=0;i<4;i++) write8le(commandsPending[i].countdown,f);
		write8le(countdown,f);
	}
	
	bool loadstate(EMUFILE *f)
	{
		u32 version;
		if(read32le(&version,f) != 1) return false;
		if(version > 1) return false;

		if (version == 0)
		{
			read32le(&size,f);
			commandCursor = 4-size;
			for(u32 i=commandCursor;i<4;i++) read8le(&commandsPending[i-commandCursor].command,f);
			read32le(&size,f);
			size = 4-commandCursor;
			for(u32 i=commandCursor;i<4;i++) read8le(&commandsPending[i-commandCursor].countdown,f);
		}
		else
		if (version == 1)
		{
			read32le(&size,f);
			read32le(&commandCursor,f);
			for(u32 i=0;i<4;i++) read8le(&commandsPending[i].command,f);
			for(u32 i=0;i<4;i++) read8le(&commandsPending[i].countdown,f);
		}

		read8le(&countdown,f);

		return true;
	}

} gxf_hardware;

//these were 4 for the longest time (this is MUCH, MUCH less than their theoretical values)
//but it was changed to 1 for strawberry shortcake, which was issuing direct commands
//while the fifo was full, apparently expecting the fifo not to be full by that time.
//in general we are finding that 3d takes less time than we think....
//although maybe the true culprit was charging the cpu less time for the dma.
//
// Task gespeed: every command handler runs only from gfx3d_execute3D(), which sets
// MMU.gfx3dCycles = nds_timer+1 after each command, and nothing in between reads
// gfx3dCycles or the gxfifo sequencer state. So each handler's NDS_RescheduleGXFIFO(1)
// only ever contributed "enable the gxfifo event + reschedule", which execute3D now
// does once per batch (same final state). GFX_DELAY is a no-op in the handlers.
#define GFX_DELAY(x)
#define GFX_DELAY_M2(x)

using std::max;
using std::min;

// Task gespeed: the command handlers with any real body stay out of line, so gfx3d_execute()
// is a bare jump table of tail calls. Inlined, their combined register/stack needs gave it a
// ~1KB frame and 11 saved GPRs, paid on every command word.
#define GE_NOINLINE __attribute__((noinline))

GFX3D gfx3d;
static GFX3D_Clipper boxtestClipper;

//tables that are provided to anyone
CACHE_ALIGN u32 color_15bit_to_24bit_reverse[32768];
CACHE_ALIGN u32 color_15bit_to_24bit[32768];
CACHE_ALIGN u16 color_15bit_to_16bit_reverse[32768];
CACHE_ALIGN u8 mixTable555[32][32][32];

//static void (* gfx3d_cmd_lut[0x80])(u32 params);

//is this a crazy idea? this table spreads 5 bits evenly over 31 from exactly 0 to INT_MAX
CACHE_ALIGN const int material_5bit_to_31bit[] = {
	0x00000000, 0x04210842, 0x08421084, 0x0C6318C6,
	0x10842108, 0x14A5294A, 0x18C6318C, 0x1CE739CE,
	0x21084210, 0x25294A52, 0x294A5294, 0x2D6B5AD6,
	0x318C6318, 0x35AD6B5A, 0x39CE739C, 0x3DEF7BDE,
	0x42108421, 0x46318C63, 0x4A5294A5, 0x4E739CE7,
	0x5294A529, 0x56B5AD6B, 0x5AD6B5AD, 0x5EF7BDEF,
	0x6318C631, 0x6739CE73, 0x6B5AD6B5, 0x6F7BDEF7,
	0x739CE739, 0x77BDEF7B, 0x7BDEF7BD, 0x7FFFFFFF
};

CACHE_ALIGN const u8 material_5bit_to_6bit[] = {
	0x00, 0x02, 0x04, 0x06, 0x08, 0x0A, 0x0C, 0x0E,
	0x10, 0x12, 0x14, 0x16, 0x19, 0x1A, 0x1C, 0x1E,
	0x21, 0x23, 0x25, 0x27, 0x29, 0x2B, 0x2D, 0x2F,
	0x31, 0x33, 0x35, 0x37, 0x39, 0x3B, 0x3D, 0x3F
};

CACHE_ALIGN const u8 material_5bit_to_8bit[] = {
	0x00, 0x08, 0x10, 0x18, 0x21, 0x29, 0x31, 0x39,
	0x42, 0x4A, 0x52, 0x5A, 0x63, 0x6B, 0x73, 0x7B,
	0x84, 0x8C, 0x94, 0x9C, 0xA5, 0xAD, 0xB5, 0xBD,
	0xC6, 0xCE, 0xD6, 0xDE, 0xE7, 0xEF, 0xF7, 0xFF
};

CACHE_ALIGN const u8 material_3bit_to_8bit[] = {
	0x00, 0x24, 0x49, 0x6D, 0x92, 0xB6, 0xDB, 0xFF
};

//maybe not very precise
CACHE_ALIGN const u8 material_3bit_to_5bit[] = {
	0, 4, 8, 13, 17, 22, 26, 31
};

//TODO - generate this in the static init method more accurately
CACHE_ALIGN const u8 material_3bit_to_6bit[] = {
	0, 8, 16, 26, 34, 44, 52, 63
};

//private acceleration tables
static float float10Table[1024];
static float float10RelTable[1024];
static float normalTable[1024];

// Task gevtx2: the s16 (20.12 fixed point) coordinate -> float conversion the 256KB float16table
// held. (float)(s16)v / 4096 is exact (a 16 bit integer times 2^-12), so this gives the table's bits.
// GE_S16Q12_GQR: quantised-load register 7 = s16 type, scale 12 (LD_SCALE = 12 << 8, LD_TYPE = 7,
// both in the load half), so psq_l dequantises a big-endian s16 in memory in one instruction;
// set by ge_setGqr() (start of every gfx3d_execute3D()).
static FORCEINLINE float ge_f16(u16 v){ return (float)(s16)v * (1.0f/4096.0f); }
#if defined(__PPC__) && defined(ENABLE_PAIRED_SINGLE)
#define GE_S16Q12_GQR 0x0C070000u
static FORCEINLINE void ge_setGqr(){ __asm__ volatile("mtspr 919,%0" : : "r"(GE_S16Q12_GQR)); }
static FORCEINLINE float ge_f16m(const u16 *p){ float r; __asm__("psq_l %0,0(%1),1,7" : "=f"(r) : "b"(p), "m"(*p)); return r; }
#else
static FORCEINLINE void ge_setGqr(){}
static FORCEINLINE float ge_f16m(const u16 *p){ return ge_f16(*p); }
#endif
#define fix2float(v)    (((float)((s32)(v))) / (float)(1<<12))
#define fix10_2float(v) (((float)((s32)(v))) / (float)(1<<9))

CACHE_ALIGN u8 gfx3d_convertedScreen[256*192*4];

// Matrix stack handling
CACHE_ALIGN MatrixStack mtxStack[4] = {
	MatrixStack(1), // Projection stack
	MatrixStack(31), // Coordinate stack	(Modelview); MatrixStackSetMaxSize allocates size+1 = 32 entries
	MatrixStack(31), // Directional stack	(For lighting --normals)
	MatrixStack(1), // Texture stack
};

// GXSTAT bits 8-12 / 13: the low 5 / 1 bits of the position / projection stack pointers
int _hack_getMatrixStackLevel(int which) { return mtxStack[which].position & (which == 0 ? 1 : 31); }

static CACHE_ALIGN float  mtxCurrent [4][16];
static CACHE_ALIGN float  mtxTemporal[16];

static u32 mode = 0;

// Indexes for matrix loading/multiplication
static u8 ML4x4ind = 0;
static u8 ML4x3ind = 0;
static u8 MM4x4ind = 0;
static u8 MM4x3ind = 0;
static u8 MM3x3ind = 0;

// Data for vertex submission
static CACHE_ALIGN u16	u16coord[4] = {0, 0, 0, 0};
static char				coordind = 0;
static u32				vtxFormat = 0;
static BOOL				inBegin = FALSE;

// Data for basic transforms
static CACHE_ALIGN float trans[4] = {0.0, 0.0, 0.0, 0.0};
static CACHE_ALIGN float scale[4] = {0.0, 0.0, 0.0, 0.0};

static int               transind = 0;
static int               scaleind = 0;
static u32               viewport = 0;

// Various other registers
union Texcoordinate{
	f32 st[2];
	struct{
		f32 s;
		f32 t;
	};
};
static Texcoordinate currentTexCoord;
static Texcoordinate lastTexCoord;
/*
static float currentTexCoord.t=0, currentTexCoord.s=0;
static float lastTexCoord.t, lastTexCoord.s;
//*/
static u32 clCmd = 0;
static u32 clInd = 0;

static u32 clInd2 = 0;
BOOL isSwapBuffers = FALSE;

static u32 BTind = 0;
static u32 PTind = 0;
static CACHE_ALIGN u16 BTcoords[6] = {0, 0, 0, 0, 0, 0};
static CACHE_ALIGN float PTcoords[4] = {0.0, 0.0, 0.0, 1.0};

//raw ds format poly attributes
static u32 polyAttr=0,textureFormat=0, texturePalette=0, polyAttrPending=0;

//the current vertex color, 5bit values
static u8 colorRGB[4] __attribute__((aligned(4))) = { 31,31,31,31 };

u32 control = 0;

//light state:
static u32 lightColor[4] = {0,0,0,0};
static u32 lightDirection[4] = {0,0,0,0};
//material state:
static u16 dsDiffuse, dsAmbient, dsSpecular, dsEmission;
// Shininess
static float shininessTable[128] = {0};
static int shininessInd = 0;


//-----------cached things:
//these don't need to go into the savestate. they can be regenerated from HW registers
//from polygonattr:
static u32 cullingMask = 0;
static u32 envMode = 0;
static u32 lightMask = 0;
//other things:
static int texCoordinateTransform = 0;
static CACHE_ALIGN float cacheLightDirection[4][4];
static CACHE_ALIGN float cacheHalfVector[4][4];

//------------------

#define RENDER_FRONT_SURFACE 0x80
#define RENDER_BACK_SURFACE 0X40


//-------------poly and vertex lists and such things
// Two lists take turns: the one being built and the one being shown. With 3D-frame skipping on
// (skip3d.h) a third keeps the shown one intact past the next swap (skipListsAlloc).
#define GE_LISTS 3
static POLYLIST* polylists[GE_LISTS];
POLYLIST* polylist  = NULL;
static VERTLIST* vertlists[GE_LISTS];
VERTLIST* vertlist  = NULL;
static inline int ge_listIdx(const POLYLIST *pl) { return pl == polylists[1] ? 1 : pl == polylists[0] ? 0 : 2; }
int polygonListCompleted = 0;

int listTwiddle = 1;
int triStripToggle;

//list-building state
struct tmpVertInfo {
	//the number of verts registered in this list
	int count;
	//indices to the main vert list
	int map[4];
	//indicates that the first poly in a list has been completed
	BOOL first;
} tempVertInfo;
// Task 3d-percost: the outcode (POLY::clipOr) of the vertex in each tempVertInfo.map slot; follows
// map's rotations. Not in the savestate: invalid after a load until the next BEGIN/END resets
// the slots (the polygons built meanwhile get clipOr = 0, "not known").
#ifndef DSA_GXGEOM_NOCLIPCODES
static u8 s_vtxCode[4];
static bool s_vtxCodeOk = true;
// A vertex's outcode: bits 0-5 x<-w, x>w, y<-w, y>w, z<-w, z>w, bit 6 w<=0 (unordered: 0, as the
// C comparisons). PPC: the seven fcmpu land in distinct volatile CR fields and are read with two
// mfcr (GCC's version of the C expression below takes one mfcr per comparison).
static inline u32 ge_outcode(float x, float y, float z, float w)
{
#if defined(__PPC__) && !defined(DSA_GXGEOM_CLIPCODE_C)
	const float nw = -w, zero = 0.0f;
	u32 a, b;
	// CR bit k (IBM numbering, bit 0 = MSB) = (mfcr >> (31 - k)) & 1; field n holds LT GT EQ UN at 4n..4n+3.
	asm("fcmpu 0,%2,%5\n\t"    // cr0.lt (bit 0):  x < -w
	    "fcmpu 1,%2,%6\n\t"    // cr1.gt (bit 5):  x > w
	    "fcmpu 5,%3,%5\n\t"    // cr5.lt (bit 20): y < -w
	    "fcmpu 6,%3,%6\n\t"    // cr6.gt (bit 25): y > w
	    "fcmpu 7,%4,%5\n\t"    // cr7.lt (bit 28): z < -w
	    "mfcr %0\n\t"
	    "fcmpu 0,%4,%6\n\t"    // cr0.gt (bit 1):  z > w
	    "fcmpu 1,%6,%7\n\t"    // cr1.lt | cr1.eq (bits 4, 6): w <= 0
	    "mfcr %1"
	    : "=&r"(a), "=r"(b) : "f"(x), "f"(y), "f"(z), "f"(nw), "f"(w), "f"(zero) : "cr0", "cr1", "cr5", "cr6", "cr7");
	return ((a >> 31) & 1) | ((a >> 25) & 2) | ((a >> 9) & 4) | ((a >> 3) & 8) | ((a << 1) & 16) |
	       ((b >> 25) & 32) | (((b >> 21) | (b >> 19)) & 64);
#else
	return (u32)((x < -w) | ((x > w) << 1) | ((y < -w) << 2) | ((y > w) << 3) | ((z < -w) << 4) | ((z > w) << 5) | ((w <= 0.0f) << 6));
#endif
}
#endif


// Task gespeed: the POLYMTX the next polygon points at, and whether a matrix command ran
// since it was taken (then the next polygon appends a fresh one). A new list always starts
// dirty: its polygons must point into its own pool.
static const POLYMTX *s_polyMtx = NULL;
static bool s_polyMtxDirty = true;
static const POLYMTX s_polyMtxZero = {};
// Task player-tris: bumped by every matrix command that can change mtxCurrent[0]/[1]
// (not texture-mode ones); SetVertex stamps it into VERT::mtxEpoch.
static u8 s_mtxEpoch = 0;
// The position / vector stack entry the current matrices are a copy of, -1: none known. Restoring it again
// changes nothing, so it is no matrix command to the polygons (Bowser's Inside Story restores the same entry
// before each of its ~800 map tiles: they share one POLYMTX, and GX loads its matrix once).
static int s_mtxIsEntry = -1;

// Task gpu-ge: allocate the output lines of the lists being built with dcbz instead of a
// read from memory. The two POLYLIST/VERTLISTs alternate per frame and together far exceed
// the 256KB L2, so every fresh 32 B line of a VERT / POLY / POLYMTX store used to be a
// main-memory read (HW PMC: ~6.8 L2D misses / 1000 instr in gpu_ge). Each list is written
// front to back; s_*Hw is a line-aligned high-water mark: no byte at or above it has been
// written since the list was started, so those bytes are dead (stale from two frames ago,
// or an abandoned in-progress vertex) and zeroing them changes nothing anyone reads.
// Lines are only zeroed when they lie wholly inside the list's array (s_*Lim). Disabled
// (Hw = Lim) after a savestate load until the next list twiddle.
#if defined(__PPC__)
struct GeLine { char b[32]; };
static FORCEINLINE void ge_dcbz(char *a){ __asm__ volatile("dcbz 0,%1" : "=m"(*(GeLine *)a) : "r"(a)); }
#define GE_ZEROFRESH 1
#endif
static char *s_vHw, *s_vLim, *s_pHw, *s_pLim, *s_mHw, *s_mLim;
static FORCEINLINE char *ge_lineUp(void *p){ return (char *)(((uintptr_t)p + 31) & ~(uintptr_t)31); }
static FORCEINLINE char *ge_lineDown(void *p){ return (char *)((uintptr_t)p & ~(uintptr_t)31); }
// Make the lines up to `end` writable without a memory read. The inline part is one compare;
// the zeroing runs ahead (GE_ZF_AHEAD bytes past `end`) so it is entered once per few records.
// Zeroing ahead is safe for the same reason: everything at or above hw is dead.
#define GE_ZF_AHEAD 224
#ifdef GE_ZEROFRESH
static GE_NOINLINE void ge_zeroAhead(char **hwp, const char *end, const char *lim){
	char *h = *hwp;
	const char *stop = end + GE_ZF_AHEAD;
	if (stop > lim) stop = lim;
#pragma GCC unroll 1
	while (h < stop) { ge_dcbz(h); h += 32; }
	*hwp = h;
}
#define GE_ZEROFRESH_TO(hw, end, lim) do { if ((const char *)(end) > (hw)) ge_zeroAhead(&(hw), (const char *)(end), (lim)); } while (0)
#else
#define GE_ZEROFRESH_TO(hw, end, lim) do { } while (0)
#endif
// Task gesort: gfx3d_doFlush()'s y-sort key (see YSortKeyCompare there).
struct YSortKey { float maxy, miny; int idx; };

// Task ge-opt: the flush's sort keys are made when a polygon completes (SetVertex), from the
// per-vertex (y+w)/(2w) computed when the vertex was transformed, instead of by the flush
// re-reading every POLY and its VERTs (~300 KB written over the frame, long out of the L2 by
// VBlank on HW) and dividing per polygon corner. Opaque keys fill s_polyKeys from the front,
// translucent ones from the back, so the flush's partition and its two sorts read only this
// array. Same floats, same submission order, so the same std::sort permutations.
// -DGE_MUTATE_FLUSHKEYS: the old flush (miny/maxy and partition from the lists).
#ifndef GE_MUTATE_FLUSHKEYS
#define GE_FLUSHKEYS 1
static float s_vtxSortY[4];   // (y+w)/(2w) of the vertex in each tempVertInfo.map slot
// GE_KEYCAP keys (48 KB) for the list being built: the hardware draws at most 2048 polygons a
// frame (SM64DS stage ~2150 submitted). A list with more, or a failed allocation (s_keyCap 0),
// leaves opq+tr != count and that flush takes the old path.
#ifndef GE_KEYCAP
#define GE_KEYCAP 4096   // (-DGE_KEYCAP=n: test the over-cap fallback)
#endif
static YSortKey *s_polyKeys;
static int s_keyCap;          // GE_KEYCAP once allocated, else 0
static int s_keyOpq, s_keyTr;
static char *s_kHw;           // zero-fresh high-water mark of the front (opaque) part
#endif

// Task rec-prep-opt: POLY::face, the facing of a polygon whose vertices are all inside the clip
// volume, from its screen outline made of the per-vertex (x+w)/(2w) (s_vtxScrX) and (y+w)/(2w)
// (s_vtxSortY) with the polygon's viewport: rasterize.cpp's divide + viewport + clamp, as
// gx_ds_3d_render.cpp's gxDs3dScreenXY. The GxFast gate takes its cull verdict from it instead of
// loading the vertices (cold on hardware by VBlank end: the lists are written over the whole
// frame). Only a sign with margin is stored (|2 x area| > 4 px^2, gxDs3dFacingVisible's fast
// test), so the few-ulp difference from the gate's own arithmetic can't flip it; anything closer,
// NaN, or a frame built outside GxFast stays "not known" and the gate reads the vertices as
// before. -DDSA_GXGEOM_MUTATE_GEFACING: not computed (face is always 0).
#if defined(GE_FLUSHKEYS) && !defined(DSA_GXGEOM_NOCLIPCODES) && !defined(DSA_GXGEOM_MUTATE_GEFACING)
#define GE_FACING 1
static float s_vtxScrX[4];    // (x+w)/(2w) of the vertex in each tempVertInfo.map slot
static u32 s_faceVpKey;       // the viewport s_faceVp was decoded from
static bool s_faceVpOk = false;
static float s_faceVp[4];     // its width, height, x, y as floats
static FORCEINLINE float ge_clampF(float v, float hi){ v = v < hi ? v : hi; return v > 0.0f ? v : 0.0f; }   // gxDs3dClampF
static GE_NOINLINE void ge_polyFace(POLY &p, int a, int b, int c, int d, int n){
	p.face = 0;
	if (p.clipOr != 0x80 || !gxRenderModeIsFast()) return;   // a vertex outside / at the eye, or codes not known
	if (!s_faceVpOk || viewport != s_faceVpKey) {
		VIEWPORT vp;
		vp.decode(viewport);
		s_faceVp[0] = (float)vp.width; s_faceVp[1] = (float)vp.height; s_faceVp[2] = (float)vp.x; s_faceVp[3] = (float)vp.y;
		s_faceVpKey = viewport; s_faceVpOk = true;
	}
	const float vw = s_faceVp[0], vh = s_faceVp[1], vx = s_faceVp[2], vy = s_faceVp[3];
	const int sl[4] = { a, b, c, d };
	float fx[4], fy[4];
	for (int j = 0; j < n; ++j) {
		const float nx = s_vtxScrX[sl[j]], ny = s_vtxSortY[sl[j]];
		if (nx != nx || ny != ny) return;   // NaN: the gate's exact path decides
		fx[j] = ge_clampF(nx * vw + vx, 256.0f);
		fy[j] = ge_clampF(192.0f - (ny * vh + vy), 192.0f);
	}
	float facing = (fy[0] + fy[n - 1]) * (fx[0] - fx[n - 1]);
	for (int j = 0; j < n - 1; ++j) facing += (fy[j + 1] + fy[j]) * (fx[j + 1] - fx[j]);
	if (facing > 4.0f) p.face = 0x80;
	else if (facing < -4.0f) p.face = 0x81;
}
#define GE_SCRX_MOVE(d, s) (s_vtxScrX[d] = s_vtxScrX[s])
#define GE_POLYFACE(a, b, c, d, n) ge_polyFace(polylist->list[polylist->count], a, b, c, d, n)
#else
#define GE_SCRX_MOVE(d, s) do {} while (0)
#define GE_POLYFACE(a, b, c, d, n) (polylist->list[polylist->count].face = 0)
#endif

// Task ge-reject: GxFast only, a completed polygon that can draw no pixel is not stored (its
// vertices are: strips share them), so gfx3d_doFlush, the gate (g3prep) and the record (g3rec)
// never visit it. Exactly the polygons the gate would mark kVisCull from the outcodes / POLY::face,
// for which rasterize.cpp draws nothing either: all vertices outside the first clip plane any is
// outside of (the clipper's plane order), or every vertex inside, none at the eye, and POLY::face
// known (the CPU's facing sign with margin) and hidden by POLYGON_ATTR's render-front/back bits
// (rasterize.cpp's PolyAttr::isVisible). Shadow polygons (mode 3: isVisible's own back-face rule,
// the shadow plan's mask/draw groups) and polygon alpha 0 (wireframe: the gate's full path) are
// always stored. Dropped polygons still count in RAM_COUNT and against POLYLIST_SIZE
// (POLYLIST::dropped), so the game sees what Software reports. Not exact against HEAD only where a
// list's size matters: SOFTRAST_MAX_CLIPPED_POLYS / POLYMTX_SIZE are reached later, and a frame
// whose rendermode changes to Accurate mid-list renders that list without the dropped (invisible)
// polygons. POLYLIST::dropped is not in the savestate (a GxFast state saved mid-list under-reports
// RAM_COUNT until the next SWAP_BUFFERS). POLYLIST::dropMinW keeps the W-buffer depth scale
// (gxDs3dWSetup: without it GX depth / fog moved by 1 LSB on MKDS and SM64DS).
// -DGE_NOREJECT: every polygon stored, as before; -DGE_MUTATE_REJECT: the facing test inverted.
#if !defined(DSA_GXGEOM_NOCLIPCODES) && !defined(GE_NOREJECT)
#define GE_REJECT 1
static FORCEINLINE bool ge_polyRejected(const POLY &p){
	const u32 a = polyAttr;   // (what the completion below stores in p.polyAttr)
	if (!(p.clipOr & 0x80) || ((a >> 4) & 3) == 3 || !(a & 0x1F0000) || !gxRenderModeIsFast()) return false;
	const u32 o = p.clipOr & 0x3F;
	if (o) return (p.clipAnd >> __builtin_ctz(o)) & 1;
	if (!(p.face & 0x80)) return false;   // (only set when clipOr == 0x80)
	const u32 cull = (a >> 6) & 3;
#ifndef GE_MUTATE_REJECT
	const bool back = p.face & 1;
#else
	const bool back = !(p.face & 1);   // mutation: the visible side dropped, must fail the frame CRC A/B
#endif
	return cull == 0 || (cull == 1 && !back) || (cull == 2 && back);
}
#endif

static void ge_zeroFreshReset(bool disable){
	s_vLim = ge_lineDown(vertlist->list + VERTLIST_SIZE);
	s_pLim = ge_lineDown(polylist->list + POLYLIST_SIZE);
	s_mLim = ge_lineDown(polylist->mtx + POLYMTX_SIZE);
	s_vHw = disable ? s_vLim : ge_lineUp(vertlist->list);
	s_pHw = disable ? s_pLim : ge_lineUp(polylist->list);
	s_mHw = disable ? s_mLim : ge_lineUp(polylist->mtx);
#ifdef GE_FLUSHKEYS
	// (front part's limit is the line of the lowest translucent key, see GE_POLYKEY)
	s_kHw = disable ? (char *)(s_polyKeys + s_keyCap) : ge_lineUp(s_polyKeys);
#endif
}

// Task ge-lane: the GxFast stream lane. A BEGIN_VTXS whose polygons are opaque modulate ones the
// GX pass can transform, clip and cull itself (alpha 31, mode 0, not depth-equal, no A3I5/A5I3
// texture, full-screen viewport) is a lane run: SetVertex records each vertex's inputs
// (GeLaneVtx, gfx3d.h) instead of the clip transform, outcodes, sort keys, facing and the
// POLY / VERT stores. The list's bookkeeping stays exact: vertex indices and VERTLIST::count
// advance as for a stored polygon (the slots are reserved, not written), and each completed
// polygon counts in POLYLIST::dropped, so RAM_COUNT and the list limits are what the other modes
// see. Matrices: a lane POLYMTX entry ("slot") per matrix change, so a skinned strip's vertices
// keep their own (gx_ds_3d_render.cpp draws it with GX per-vertex matrix indices).
// Anything that needs the polygons as CPU geometry materializes the list (ge_laneMaterialize):
// the recorded vertices are fed through SetVertex as they were (into their reserved slots), and
// the polygons merged into the stored ones at each run's place, so the list (and the flush's
// sort) is the one the full path builds. That runs for the flushed list when its GX pass can't
// draw it (the gate refuses, not GxFast any more, or the CPU raster runs: gfx3d_VBlankEndSignal,
// gfx3d_ensureRendered), and for the list being built when a run can't go on recording (ring or
// POLYMTX pool full, TEXIMAGE / PLTT / VIEWPORT changed inside it, a vertex after END_VTXS) or a
// savestate saves it. A frame that needed it at VBlank end disarms the lane for GE_LANE_BACKOFF
// lists. Not exact against the full path only where a list's POLYMTX pool fills (the lane slots
// take entries too) and for a primitive left open across SWAP_BUFFERS.
// On by default; -DGE_NOLANE compiles it out (the full path as before). -DGE_LANE_TESTMAT=1: every flushed list is materialized at VBlank end
// (must match the full path's frames exactly), =2 also the list being built at every 5th lane BEGIN.
// GX reads the vertices itself: GeLaneVtx is laid out as GX vertex arrays (position, RGBA8 colour,
// texcoord, 20 bytes apart) and gxDs3dLaneDraw sends 16-bit indices. The vertices of all lists share
// one ring (s_ring: MEM1 with MO_LANEMEM1), a list's in one piece or wrapped between two runs. A
// list's part is free again when the GE has started another list in its place and the GPU has passed
// the last fence issued by then; normally that is long past when the ring comes round. Lines are
// claimed with dcbz ahead of the writes, 8 vertices (5 lines) at a time, and stored to memory for the
// GPU (dcbst) when they are full, the last ones at the flush.
#if !defined(GE_NOLANE)
#define GE_LANE 1
#ifndef GE_LANE_VCAP
#define GE_LANE_VCAP 12288    // vertices a list's lane holds (MKDS ~7500 opaque a frame), 20 B each
#endif
#define GE_LANE_RCAP 2048     // runs (BEGIN_VTXS) a list's lane holds
#define GE_LANE_BACKOFF 30
#define GE_LANE_RING 28672    // vertices the ring holds (a multiple of 8, below 65536: GX indices)
#define GE_LANE_REGIONS 8
struct GeLane {
	GeLaneRun *run;
	GeLaneKey *key;           // Task polyrec: run[k]'s gate copy (gfx3d.h GeLaneKey)
	int nv, nr, polys;        // vertices (over all its runs), runs, polygons
	bool armed;               // this list records lane runs (GxFast when it was started)
};
static GeLane s_lanes[GE_LISTS];          // per polylists[] entry
static GeLane *s_lane = &s_lanes[0];      // the list being built's
static bool s_laneOk = false;             // the lane's memory is allocated
static bool s_laneRun = false;            // a lane BEGIN is open: SetVertex records into s_laneCur
static GeLaneRun *s_laneCur;
static GeLaneKey *s_laneKeyCur;           // its GeLaneKey
// Task polyrec: per list, the proj of its newest lane slot and that slot's POLYLIST::mtxKey epoch
// (the lane gate reads the keys of lane slots only). Equal epochs in a list mean bitwise-equal
// proj: a new slot whose proj equals the copy takes its epoch, any other the next one. Reset with
// the list (twiddle, savestate load).
static struct { u32 proj[16]; u16 epoch, next; bool valid; } s_laneProj[GE_LISTS];
static int s_laneSlot = -1;               // the POLYMTX entry holding the current matrices
static int s_laneWSlot = -1;              // the one s_laneW is of (ge_laneShade)
static float s_laneW[4] __attribute__((aligned(8)));   // w = these . (x, y, z, 1)
static bool s_laneMtxDirty = true;        // a position / projection matrix command ran since (GE_MTX_CMD)
static int s_laneBackoff = 0;             // lists left before the lane arms again
static void ge_laneMaterialize(int which, bool building);
#ifdef GE_LANESTATS
static u32 s_lsMat[4];                    // materialized: VBlank end, CPU raster, built list, savestate
#endif
// The vertex ring. s_ringQ: the parts lists have taken, oldest first; owner: the list whose vertices
// they are, -1 when that list has been restarted (tok: the last fence issued by then).
struct GeRingPart { int start, owner; u16 tok; u64 when; };
static GeLaneVtx *s_ring;
static void *s_ringHeap;                  // its memory when malloc gave it
static GeRingPart s_ringQ[GE_LANE_REGIONS];
static int s_ringN;
static int s_ringW, s_ringLim, s_ringClaim;   // the list being built: next vertex, the first it may not write, lines claimed up to
static inline void ge_dcbst(char *a){
#if defined(__PPC__) && !defined(GE_MUTATE_NODCBST)   // mutation: GX_RACE_CHECK must count it (lag)
	__asm__ volatile("dcbst 0,%0" : : "r"(a) : "memory");
	gxRaceCheckStore(a);
#endif
}
static inline void ge_ringClaim(){
	char *const a = (char *)(s_ring + s_ringClaim);   // (32-byte aligned: 8 vertices are 5 lines)
	s_ringClaim += 8;
#ifdef GE_ZEROFRESH
	ge_dcbz(a); ge_dcbz(a + 32); ge_dcbz(a + 64); ge_dcbz(a + 96); ge_dcbz(a + 128);
#else
	(void)a;
#endif
}
// Stores the lines of the 8 vertices before index e (e: the write position, not in a claimed-only group).
static inline void ge_ringStore(int e){
	char *const a = (char *)(s_ring + ((e - 1) & ~7));
	for (int k = 0; k < 160; k += 32) ge_dcbst(a + k);
}
static void ge_ringFreeDone(bool wait){
	while (s_ringN && s_ringQ[0].owner < 0) {
		if (ticks_to_millisecs(gettime() - s_ringQ[0].when) < 200) {   // (a token that old may have wrapped)
			if (!wait && !gxFenceReached(s_ringQ[0].tok)) return;
			gxFenceWait(s_ringQ[0].tok);
			wait = false;
		}
		for (int i = 1; i < s_ringN; ++i) s_ringQ[i - 1] = s_ringQ[i];
		--s_ringN;
	}
}
// Is the oldest part ahead of the write position (else the ring's end is)? One group before it stays
// free, so equal positions mean that nothing else is in the ring.
static inline bool ge_ringAhead(){ return s_ringN > 1 ? s_ringQ[0].start >= s_ringW : s_ringQ[0].start > s_ringW; }
static inline void ge_ringSetLim(){ s_ringLim = (ge_ringAhead() ? s_ringQ[0].start : GE_LANE_RING) - 8; }
// The parts of every list but these two are given up (-1: none).
static void ge_ringRetire(int keepA, int keepB){
#ifdef GE_MUTATE_RINGFENCE
	s_ringN = 0;   // mutation: every list starts over the one the GPU may still be reading; GX_RACE_CHECK must count it
	return;
#endif
	for (int i = 0; i < s_ringN; ++i)
		if (s_ringQ[i].owner >= 0 && s_ringQ[i].owner != keepA && s_ringQ[i].owner != keepB) {
			s_ringQ[i].owner = -1;
			s_ringQ[i].tok = g_gxFenceNext ? (u16)(g_gxFenceNext == 1 ? 0xFFFF : g_gxFenceNext - 1) : 0;
			s_ringQ[i].when = gettime();
		}
}
// List `list` starts recording behind the last one. False: no room for a part (not seen).
static bool ge_ringStart(int list){
	if (s_ringN && s_ringQ[s_ringN - 1].start == s_ringW) --s_ringN;   // (the last list recorded nothing)
	ge_ringFreeDone(s_ringN == GE_LANE_REGIONS);
	if (s_ringN == GE_LANE_REGIONS) return false;
	if (!s_ringN) s_ringW = 0;
	s_ringW = (s_ringW + 7) & ~7;
	if (s_ringW >= GE_LANE_RING - 8) s_ringW = 0;
	s_ringQ[s_ringN].start = s_ringW; s_ringQ[s_ringN].owner = list;
	++s_ringN;
	ge_ringSetLim();
	s_ringClaim = s_ringW;
	if (s_ringW < s_ringLim) ge_ringClaim();
	return true;
}
// The write position reached s_ringLim (or is near it at a BEGIN) with nv vertices of the open run
// before it: frees what the GPU is done with, or goes on at the ring's start with those vertices
// moved there. False: the parts in the way are lists still in use.
static bool ge_ringGrow(int nv, int want){
	for (;;) {
		ge_ringFreeDone(false);
		ge_ringSetLim();
		if (s_ringW + want <= s_ringLim) break;
		if (!ge_ringAhead() && s_ringQ[0].start >= nv + want + 16) {
			const int from = s_ringW - nv;
			if (s_ringW & 7) ge_ringStore(s_ringW);   // (the earlier runs' vertices in the last group)
			s_ringW = s_ringClaim = 0;
			ge_ringSetLim();
			while (s_ringClaim <= nv) ge_ringClaim();
			memcpy(s_ring, s_ring + from, nv * sizeof(GeLaneVtx));
			for (int k = 8; k <= nv; k += 8) ge_ringStore(k);
			s_ringW = nv;
			return true;
		}
		if (s_ringN < 2 || s_ringQ[0].owner >= 0) return false;
		ge_ringFreeDone(true);
	}
	while (s_ringClaim <= s_ringW) ge_ringClaim();
	return true;
}
// The list being built starts over (its runs were materialized).
static void ge_ringRewind(){
	if (!s_ringN || s_ringQ[s_ringN - 1].owner != listTwiddle) return;
	s_ringW = s_ringClaim = s_ringQ[s_ringN - 1].start;
	ge_ringSetLim();
	if (s_ringW < s_ringLim) ge_ringClaim();
}
// The flush: the last vertices are in memory before the GPU is told to read them.
static void ge_ringFlush(){
	if (s_ringW & 7) ge_ringStore(s_ringW);
#if defined(__PPC__)
	__asm__ volatile("sync" : : : "memory");
#endif
#ifdef GX_RACE_CHECK
	for (int k = 0; k < s_lane->nr; ++k) gxRaceCheckStored(s_ring + s_lane->run[k].v0, s_lane->run[k].nv * sizeof(GeLaneVtx), 'v');
#endif
}
static bool ge_laneAllocOne(GeLane &L, int i){
	const u32 rb = GE_LANE_RCAP * sizeof(GeLaneRun);
	u8 *const m = i < 2 && moLaneBytes() == MO_LANE_BYTES ? moLaneMem() : NULL;
	L.run = m ? (GeLaneRun *)(m + GE_LANE_RING * sizeof(GeLaneVtx) + i * rb) : (GeLaneRun *)memalign(32, rb);
	L.key = (GeLaneKey *)memalign(32, GE_LANE_RCAP * sizeof(GeLaneKey));
	return L.run && L.key;
}
static void ge_laneFreeOne(GeLane &L, int i){
	if (i >= 2 || moLaneBytes() != MO_LANE_BYTES) free(L.run);
	free(L.key);
	L.run = NULL; L.key = NULL;
}
static_assert(GE_LANE_RING * sizeof(GeLaneVtx) <= MO_LANE_RING_BYTES &&
              MO_LANE_RING_BYTES + 2 * GE_LANE_RCAP * sizeof(GeLaneRun) <= MO_LANE_BYTES, "the lane's MEM1 block");
static bool s_laneTried = false;   // (once per ROM: a failed allocation leaves the lane off)
static void ge_laneAlloc(){
	if (s_laneTried || gameInfo.isGBA) return;
	s_laneTried = true;
	s_ringHeap = NULL;
	if (moLaneMem() && (g_memOpt & MO_LANEMEM1)) s_ring = (GeLaneVtx *)moLaneMem();
	else s_ring = (GeLaneVtx *)(s_ringHeap = memalign(32, GE_LANE_RING * sizeof(GeLaneVtx)));
	s_ringN = 0;
	if (!s_ring) return;
	for (int i = 0; i < 2; ++i)
		if (!ge_laneAllocOne(s_lanes[i], i)) return;
	s_laneOk = true;
}
static inline void ge_laneReset(GeLane &L){ L.nv = L.nr = L.polys = 0; }
#endif

static int s_listKeep = -1;   // the list the renderer may show again (skip3d.h); the next one built is another
static void twiddleLists() {
	if (s_listKeep < 0) listTwiddle = listTwiddle == 0;
	else listTwiddle = GE_LISTS - listTwiddle - s_listKeep;   // 0 + 1 + 2: the one that is neither
	polylist = polylists[listTwiddle];
	vertlist = vertlists[listTwiddle];
	polylist->count = 0;
	polylist->dropped = 0;
	polylist->dropMinW = 0;
	polylist->wMin = INFINITY; polylist->wMax = 0; polylist->wCutN = 0;
	vertlist->count = 0;
	polylist->mtxCount = 0;
	polylist->mtxOverflow = false;
	s_polyMtxDirty = true;
#ifdef GE_FLUSHKEYS
	s_keyOpq = s_keyTr = 0;
#endif
	ge_zeroFreshReset(false);
#ifdef GE_LANE
	s_lane = &s_lanes[listTwiddle];
	ge_laneReset(*s_lane);
	s_laneRun = false;
	s_laneSlot = -1;
	s_laneProj[listTwiddle].valid = false; s_laneProj[listTwiddle].next = 0;
	const bool fast = gxRenderModeIsFast();
	if (fast && !s_laneOk) ge_laneAlloc();
	ge_ringRetire(gfx3d.polylist ? ge_listIdx(gfx3d.polylist) : -1, s_listKeep);
	s_lane->armed = fast && s_laneOk && s_laneBackoff == 0 && ge_ringStart(listTwiddle);
	if (s_laneBackoff > 0) --s_laneBackoff;
#endif
}

static BOOL flushPending = FALSE;
static BOOL drawPending = FALSE;
//------------------------------------------------------------

static void makeTables() {

	//produce the color bits of a 24bpp color from a DS RGB15 using bit logic (internal use only)
	#define RGB15TO24_BITLOGIC(col) ( (material_5bit_to_8bit[((col)>>10)&0x1F]<<16) | (material_5bit_to_8bit[((col)>>5)&0x1F]<<8) | material_5bit_to_8bit[(col)&0x1F] )
	
	for(int i=0;i<32768;i++)
		color_15bit_to_24bit[i] = RGB15TO24_BITLOGIC((u16)i);
	
	//produce the color bits of a 24bpp color from a DS RGB15 using bit logic (internal use only). RGB are reverse of usual
	#define RGB15TO24_BITLOGIC_REVERSE(col) ( (material_5bit_to_8bit[(col)&0x1F]<<16) | (material_5bit_to_8bit[((col)>>5)&0x1F]<<8) | material_5bit_to_8bit[((col)>>10)&0x1F] )
	
	for(int i=0;i<32768;i++){
		color_15bit_to_24bit_reverse[i] = RGB15TO24_BITLOGIC_REVERSE((u16)i);
		color_15bit_to_16bit_reverse[i] = (((i & 0x001F) << 11) | (material_5bit_to_6bit[(i & 0x03E0) >> 5] << 5) | ((i & 0x7C00) >> 10));
	}
	
	for (int i = 0; i < 1024; i++)
		float10Table[i] = ((signed short)(i<<6)) / (float)(1<<12);
	
	for (int i = 0; i < 1024; i++)
		float10RelTable[i] = ((signed short)(i<<6)) / (float)(1<<18);
	
	for (int i = 0; i < 1024; i++)
		normalTable[i] = ((signed short)(i<<6)) / (float)(1<<15);


}

void gfx3d_init(){
	gxf_hardware.reset();
	//gxf_hardware.test();
	
	//DWORD start = timeGetTime();
	//for(int i=0;i<1000000000;i++)
	//	MatrixMultVec4x4(mtxCurrent[0],mtxCurrent[1]);
	//DWORD end = timeGetTime();
	//DWORD diff = end-start;

	//start = timeGetTime();
	//for(int i=0;i<1000000000;i++)
	//	MatrixMultVec4x4_b(mtxCurrent[0],mtxCurrent[1]);
	//end = timeGetTime();
	//DWORD diff2 = end-start;

	//printf("SPEED TEST %d %d\n",diff,diff2);

	if(polylists[0] == NULL) { POLYLIST *l = new POLYLIST[2]; polylists[0] = l; polylists[1] = l + 1; polylist = l; }
	if(vertlists[0] == NULL) { VERTLIST *l = new VERTLIST[2]; vertlists[0] = l; vertlists[1] = l + 1; vertlist = l; }
#ifdef GE_FLUSHKEYS
	if(s_polyKeys == NULL) {
		s_polyKeys = (YSortKey *)memalign(32, GE_KEYCAP * sizeof(YSortKey));
		s_keyCap = s_polyKeys ? GE_KEYCAP : 0;
	}
#endif
	makeTables();
	gfx3d_reset();
}

static void skipReset();
void gfx3d_reset(){
	gfx3d = GFX3D();
	gfx3d_normEpochBump();
	s_dirMtxCheck = true;
	++s_shinGen;
	gfx3d_lightProductsDirty();

	gxf_hardware.reset();

	control = 0;
	drawPending = FALSE;
	flushPending = FALSE;
	skipReset();
#ifdef GE_LANE
	for (int i = 0; i < GE_LISTS; ++i) ge_laneReset(s_lanes[i]);
	s_laneBackoff = 0;
	s_laneMtxDirty = true;
#endif
	listTwiddle = 1;
	twiddleLists();
	gfx3d.polylist = polylist;
	gfx3d.vertlist = vertlist;

	polyAttr = 0;
	textureFormat = 0;
	texturePalette = 0;
	polyAttrPending = 0;
	mode = 0;
	u16coord[0] = u16coord[1] = u16coord[2] = u16coord[3] = 0;
	coordind = 0;
	vtxFormat = 0;
	memset(trans, 0, sizeof(trans));
	transind = 0;
	memset(scale, 0, sizeof(scale));
	scaleind = 0;
	viewport = 0;
	memset(gxPIPE.cmd, 0, sizeof(gxPIPE.cmd));
	memset(gxPIPE.param, 0, sizeof(gxPIPE.param));
	memset(colorRGB, 0, sizeof(colorRGB));
	memset(&tempVertInfo, 0, sizeof(tempVertInfo));
#ifndef DSA_GXGEOM_NOCLIPCODES
	s_vtxCodeOk = true;
#endif

	MatrixInit (mtxCurrent[0]);
	MatrixInit (mtxCurrent[1]);
	MatrixInit (mtxCurrent[2]);
	MatrixInit (mtxCurrent[3]);
	MatrixInit (mtxTemporal);
	
	s_mtxIsEntry = -1;
	MatrixStackInit(&mtxStack[0]);
	MatrixStackInit(&mtxStack[1]);
	MatrixStackInit(&mtxStack[2]);
	MatrixStackInit(&mtxStack[3]);

	clCmd = 0;
	clInd = 0;

	ML4x4ind = 0;
	ML4x3ind = 0;
	MM4x4ind = 0;
	MM4x3ind = 0;
	MM3x3ind = 0;
	
	BTind = 0;
	PTind = 0;

	currentTexCoord.t=0;
	currentTexCoord.s=0;
	lastTexCoord.t = 0;
	lastTexCoord.s = 0;
	viewport = 0xBFFF0000;
	
	memset(gfx3d_convertedScreen,0,sizeof(gfx3d_convertedScreen));
	s_rasterDeferred = false;
	s_rasterGx = false;
	s_rasterLatchValid = false;
	++s_texVramGen;

	gfx3d.clearDepth = gfx3d_extendDepth_15_to_24(0x7FFF);
	
	clInd2 = 0;
	isSwapBuffers = FALSE;
	
	GFX_PIPEclear();
	GFX_FIFOclear();
}


//================================================================================= Geometry Engine
//=================================================================================
//=================================================================================

#define vec3dot(a, b)           (((a[0]) * (b[0])) + ((a[1]) * (b[1])) + ((a[2]) * (b[2])))
// Task gpu-ge: fresh output lines for the polygon about to be written (before SUBMITVERTEX).
#define GE_POLYFRESH() GE_ZEROFRESH_TO(s_pHw, polylist->list + polylist->count + 1, s_pLim)
#define SUBMITVERTEX(ii, nn) polylist->list[polylist->count].vertIndexes[ii] = tempVertInfo.map[nn];
// Task 3d-percost: POLY::clipOr / clipAnd of the polygon being completed (map slots 0..n-1).
#ifndef DSA_GXGEOM_NOCLIPCODES
#define GE_POLYCODE(n) do { POLY &pc_ = polylist->list[polylist->count]; \
	u32 o_ = s_vtxCode[0] | s_vtxCode[1] | s_vtxCode[2], a_ = s_vtxCode[0] & s_vtxCode[1] & s_vtxCode[2]; \
	if ((n) == 4) { o_ |= s_vtxCode[3]; a_ &= s_vtxCode[3]; } \
	pc_.clipOr = s_vtxCodeOk ? (u8)(o_ | 0x80) : 0; pc_.clipAnd = (u8)a_; } while (0)
#define GE_VTXCODE_MOVE(d, s) (s_vtxCode[d] = s_vtxCode[s])
#else
#define GE_POLYCODE(n) do {} while (0)
#define GE_VTXCODE_MOVE(d, s) do {} while (0)
#endif
// Task ge-opt: the completed polygon's sort key (see s_polyKeys) from the map slots in its
// vertIndexes order, min/max folded in the order gfx3d_doFlush() used to; and the slot moves.
#ifdef GE_FLUSHKEYS
#define GE_SORTY_MOVE(d, s) (s_vtxSortY[d] = s_vtxSortY[s])
#define GE_POLYSORT(a, b, c, d, n) do { POLY &ps_ = polylist->list[polylist->count]; \
	float mn_ = s_vtxSortY[a], mx_ = mn_; \
	mn_ = min(mn_, s_vtxSortY[b]); mx_ = max(mx_, s_vtxSortY[b]); \
	mn_ = min(mn_, s_vtxSortY[c]); mx_ = max(mx_, s_vtxSortY[c]); \
	if ((n) == 4) { mn_ = min(mn_, s_vtxSortY[d]); mx_ = max(mx_, s_vtxSortY[d]); } \
	ps_.miny = mn_; ps_.maxy = mx_; } while (0)
#else
#define GE_SORTY_MOVE(d, s) do {} while (0)
#define GE_POLYSORT(a, b, c, d, n) do {} while (0)
#endif
// The vertex colour as gxDs3dSendColor sends VERT::color (GFX3D_5TO6, then 6 to 8 bits), on the three
// bytes of colorRGB at once; alpha 255.
static FORCEINLINE u32 ge_rgba8(u32 c){
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	const u32 nz = (((c & 0x7F7F7F00u) + 0x7F7F7F00u) | c) & 0x80808000u;   // high bit = byte != 0
	const u32 w = ((c & 0x7F7F7F00u) << 1) | (nz >> 7);
	return ((w << 2) & 0xFCFCFC00u) | ((w >> 4) & 0x0F0F0F00u) | 0xFFu;
#else
	u32 o = 0xFF000000u;
	for (int k = 0; k < 24; k += 8) { const u32 v = (u8)GFX3D_5TO6((c >> k) & 0xFF); o |= (u32)(u8)((v << 2) | (v >> 4)) << k; }
	return o;
#endif
}
//Submit a vertex to the GE
#ifdef DSA_GXGEOM_POLYSTATS
u32 g_gePs[10];   // Task 3d-percost (measurement): see gx_ds_3d_render.cpp's gxds3dps line
#define GE_PS(k) (++g_gePs[k])
#else
#define GE_PS(k) do {} while (0)
#endif
#ifdef GE_LANE
// Task ge-lane: a lane slot for the current matrices (see the stream lane section); false when
// the list's POLYMTX pool is full.
static GE_NOINLINE bool ge_laneSlotNew(){
	if (polylist->mtxCount >= POLYMTX_SIZE) return false;
	POLYMTX &m = polylist->mtx[polylist->mtxCount];
	GE_ZEROFRESH_TO(s_mHw, &m + 1, s_mLim);
	MatrixCopy(m.proj, mtxCurrent[0]);
	MatrixCopy(m.mv, mtxCurrent[1]);
	{   // Task polyrec: its POLYLIST::mtxKey (see s_laneProj)
		auto &lp = s_laneProj[ge_listIdx(polylist)];
		u32 cur[16];
		memcpy(cur, m.proj, sizeof(cur));
		u32 d = !lp.valid;
		for (int j = 0; j < 16; ++j) d |= cur[j] ^ lp.proj[j];
		if (d) { memcpy(lp.proj, cur, sizeof(cur)); lp.epoch = lp.next++; lp.valid = true; }
		polylist->mtxKey[polylist->mtxCount] = (u16)(lp.epoch | (gfx3d_mtxAffine(m.mv) ? 0 : 0x8000));
	}
	if (s_laneWSlot == polylist->mtxCount) s_laneWSlot = -1;
	s_laneSlot = polylist->mtxCount++;
	s_laneMtxDirty = false;
	return true;
}
// The index bookkeeping of SetVertexFull's switch for the open lane run, worked out from its vertex
// count: polygons completed, VERTLIST::count, POLYLIST::dropped (RAM_COUNT and the list limits count
// them as stored ones) and the gate's copy. Recording a vertex leaves it undone; whoever reads any of
// it calls this first (END_VTXS, BEGIN_VTXS, the flush, RAM_COUNT, materializing, a vertex's slow path).
// tempVertInfo and triStripToggle are not kept in a lane run: BEGIN_VTXS resets them, and
// materializing the open run replays it, which leaves them as the full path would.
static GE_NOINLINE void ge_laneSync(){
	if (!s_laneRun) return;
	GeLaneRun &r = *s_laneCur;
	const int nv = r.nv;
	int np, used;
	switch (r.fmt) {
		case 0: np = nv / 3; used = 3 * np; break;
		case 1: np = nv / 4; used = 4 * np; break;
		case 2: np = nv >= 3 ? nv - 2 : 0; used = np ? np + 2 : 0; break;
		default: np = nv >= 4 ? (nv - 2) / 2 : 0; used = np ? 2 * np + 2 : 0; break;
	}
	if (np == r.npolys) return;
	const int more = np - r.npolys, vc = r.vstart + used;
	r.npolys = (u16)np;
	polylist->dropped += more;
	s_lane->polys += more;
	vertlist->count = vc;
	GeLaneKey &k = *s_laneKeyCur;   // Task polyrec: the gate copy draws from its first polygon on
	k.polyAttr = r.polyAttr; k.slotLo = r.slotLo; k.slotHi = r.slotHi;
#ifdef GE_ZEROFRESH
	// the reserved vertex slots are dead bytes (never written unless materialized, which
	// writes them with zeroing off), so the zero-fresh mark skips them instead of zeroing them
	char *const h = ge_lineDown(vertlist->list + vc);
	if (h > s_vHw && h <= s_vLim) s_vHw = h;
#endif
}
// Room for the open run's vertices, as an index into s_ring: the ring's and the lane's own limit and the
// list limits every vertex is checked against. Nothing else moves them while a run is open.
static int s_laneEnd;
static void ge_laneSetEnd(){
	const GeLaneRun &r = *s_laneCur;
	int room = min(s_ringLim - s_ringW, GE_LANE_VCAP - s_lane->nv);
	room = min(room, VERTLIST_SIZE - 8 - (r.vstart + r.nv));
	room = min(room, POLYLIST_SIZE - 8 - (polylist->count + polylist->dropped + r.nv));
	s_laneEnd = s_ringW + room;
}

#if defined(DSA_GXGEOM_POLYSTATS)
#define GE_PSN(k, n) (g_gePs[k] += (u32)(n))
#else
#define GE_PSN(k, n) do {} while (0)
#endif
// s_laneW for lane slot sl: the w row of its projection times its modelview, scaled as GQR7 reads a position.
static GE_NOINLINE void ge_laneWRow(int sl){
	const POLYMTX &m = polylist->mtx[sl];
	if (m.proj[3] == 0.0f && m.proj[7] == 0.0f && m.proj[11] == -1.0f && m.proj[15] == 0.0f)   // (the usual one)
		for (int c = 0; c < 4; ++c) s_laneW[c] = -m.mv[4 * c + 2];
	else for (int c = 0; c < 4; ++c)
		s_laneW[c] = m.proj[3] * m.mv[4 * c] + m.proj[7] * m.mv[4 * c + 1] + m.proj[11] * m.mv[4 * c + 2] + m.proj[15] * m.mv[4 * c + 3];
	s_laneWSlot = sl;
}
// The smallest and largest w of n vertices of the open run, whose slots lie in its slotLo .. slotHi.
static void ge_laneWRange(const GeLaneVtx *v, int n, float &lo, float &hi){
	const bool one = s_laneCur->slotLo == s_laneCur->slotHi;
	float l = 1e30f, h = -1e30f;
	while (n > 0) {
		if (v->slot != s_laneWSlot) ge_laneWRow(v->slot);
		int k = n;
		if (!one) for (k = 1; k < n && v[k].slot == v->slot; ++k) {}
		n -= k;
#if defined(__PPC__) && defined(ENABLE_PAIRED_SINGLE)
		if (k > 1) {   // two at a time
			float a, b, c, d, wa, wb;
			__asm__("mtctr %9\n\t"
			        "psq_l %6,0(%10),0,0\n\t"
			        "psq_l %7,8(%10),0,0\n\t"
			        "ps_merge00 %0,%0,%0\n\t"
			        "ps_merge00 %1,%1,%1\n"
			        "1:\tpsq_l %2,0(%8),0,7\n\t"    // x, y
			        "psq_l %4,20(%8),0,7\n\t"
			        "psq_l %3,4(%8),1,7\n\t"        // z, 1
			        "psq_l %5,24(%8),1,7\n\t"
			        "ps_mul %2,%2,%6\n\t"
			        "ps_mul %4,%4,%6\n\t"
			        "ps_madd %2,%3,%7,%2\n\t"
			        "ps_madd %4,%5,%7,%4\n\t"
			        "addi %8,%8,40\n\t"
			        "ps_merge00 %3,%2,%4\n\t"
			        "ps_merge11 %5,%2,%4\n\t"
			        "ps_add %2,%3,%5\n\t"           // the two w
			        "ps_sub %3,%2,%0\n\t"
			        "ps_sub %5,%2,%1\n\t"
			        "ps_sel %0,%3,%0,%2\n\t"
			        "ps_sel %1,%5,%2,%1\n\t"
			        "bdnz 1b\n\t"
			        "ps_merge11 %3,%0,%0\n\t"
			        "ps_merge11 %5,%1,%1\n\t"
			        "fsubs %2,%3,%0\n\t"
			        "fsubs %4,%5,%1\n\t"
			        "fsel %0,%2,%0,%3\n\t"
			        "fsel %1,%4,%5,%1\n\t"
			        : "+f"(l), "+f"(h), "=&f"(a), "=&f"(b), "=&f"(c), "=&f"(d), "=&f"(wa), "=&f"(wb), "+b"(v)
			        : "r"(k >> 1), "b"(s_laneW) : "ctr", "memory");
			k &= 1;
		}
#endif
		for (; k; --k, ++v) {
			const float w = s_laneW[0] * ge_f16m(&v->x) + s_laneW[1] * ge_f16m(&v->y) + s_laneW[2] * ge_f16m(&v->z) + s_laneW[3];
			l = w < l ? w : l; h = w > h ? w : h;
		}
	}
	lo = l; hi = h;
}
// The widest range of a colour channel of n vertices, in the DS's 6-bit steps.
static float ge_laneShadeRange(const GeLaneVtx *v, int n){
	int d = 0;
	for (int c = 0; c < 3; ++c) {
		int lo = v->rgba[c], hi = lo;
		for (int j = 1; j < n; ++j) { const int x = v[j].rgba[c]; if (x < lo) lo = x; else if (x > hi) hi = x; }
		if (hi - lo > d) d = hi - lo;
	}
	return (float)d * (63.0f / 255.0f);
}
// GeLaneRun::shade of the run just recorded (its vertices are still in the cache): one of its polygons is
// beyond gfx3d_shadeRatio. Most runs are done after a look at the w of their vertices, then their colours.
static GE_NOINLINE void ge_laneShade(){
	GeLaneRun &r = *s_laneCur;
	if (!r.npolys || (gxOldDraws() & kGxOldShade)) return;
	// gxDs3dLaneDraw keeps a shaded run's way as long as the texture stays: nothing to find out
	if (&r != s_lane->run) {
		const GeLaneRun &l = (&r)[-1];
		if (l.shade && l.texParam == r.texParam && l.texPalette == r.texPalette && l.npolys && (l.polyAttr & 0xC0)) { r.shade = 1; return; }
	}
	const GeLaneVtx *const v = s_ring + r.v0;
	const int nv = r.nv;
	GE_PSN(8, nv);
	float lo, hi;
	ge_laneWRange(v, nv, lo, hi);
	if (hi <= lo * kShadeAnyRatio || hi <= 0.0f) return;   // (all behind the eye: not seen)
	u32 c0, x = 0;
	memcpy(&c0, v->rgba, 4);
	for (int j = 1; j < nv; ++j) { u32 c; memcpy(&c, v[j].rgba, 4); x |= c ^ c0; }
	x = (x | x >> 8 | x >> 16 | x >> 24) & 0xFF;
	if (x < 8) return;
	// (colours that differ from bit b down span at most 2^(b+1) - 1 of 255)
#define GE_BITRATIO(b) gfx3d_shadeRatio((float)((2 << (b)) - 1) * (63.0f / 255.0f))
	static constexpr float kBitRatio[8] = { GE_BITRATIO(0), GE_BITRATIO(1), GE_BITRATIO(2), GE_BITRATIO(3), GE_BITRATIO(4), GE_BITRATIO(5), GE_BITRATIO(6), GE_BITRATIO(7) };
#undef GE_BITRATIO
	static_assert(kBitRatio[2] > 1e29f, "(x < 8 above)");
	if (hi <= lo * kBitRatio[31 - __builtin_clz(x)]) return;
	const float dRun = ge_laneShadeRange(v, nv), ratio = gfx3d_shadeRatio(dRun);
	if (dRun <= kShadeStep || hi <= lo * ratio) return;
	if (r.npolys <= 2) { r.shade = 1; return; }   // (as good as its polygons')
	// polygon by polygon, the colours only where w alone does not settle it
	GE_PSN(9, nv);
	const int num = 3 + (r.fmt & 1);
	float w0 = 0, w1 = 0, w2 = 0, w3 = 0;
	for (int j = 0, k = num; j < nv; ++j) {   // k: vertices up to the end of the next polygon
		const GeLaneVtx &q = v[j];
		if (q.slot != s_laneWSlot) ge_laneWRow(q.slot);
		w3 = w2; w2 = w1; w1 = w0;
		w0 = s_laneW[0] * ge_f16m(&q.x) + s_laneW[1] * ge_f16m(&q.y) + s_laneW[2] * ge_f16m(&q.z) + s_laneW[3];
		if (--k) continue;
		k = r.fmt == 2 ? 1 : r.fmt == 3 ? 2 : num;
		lo = w0 < w1 ? w0 : w1; hi = w0 < w1 ? w1 : w0;
		lo = w2 < lo ? w2 : lo; hi = w2 > hi ? w2 : hi;
		if (num == 4) { lo = w3 < lo ? w3 : lo; hi = w3 > hi ? w3 : hi; }
		if (hi <= lo * ratio || hi <= 0.0f) continue;
		const float d = ge_laneShadeRange(&q - (num - 1), num);
		if (d > kShadeStep && (lo <= 0.0f || hi > lo * gfx3d_shadeRatio(d))) { r.shade = 1; return; }
	}
}
// SetVertex for a vertex of an open lane run: its inputs into the ring, without the transform or any
// VERT / POLY store. The caller has checked that there is room and that s_laneSlot is current. The
// run can't go on (ge_setVertexSlow) after END_VTXS (a vertex there DeSmuME restarts over the strip's
// last two vertex slots) or when the lane or the POLYMTX pool is full: the list is materialized and
// the vertex takes the full path, as does the rest of the run. Most vertices take ge_laneFast instead.
static void ge_laneVertex(u32 x, u32 y, u32 z){
	GeLaneRun &r = *s_laneCur;
	const u32 slot = (u16)s_laneSlot;
	GeLaneVtx &v = s_ring[s_ringW];
	v.x = (u16)x; v.y = (u16)y; v.z = (u16)z;
	v.slot = (u16)slot;
	u32 c;
	memcpy(&c, colorRGB, 4);
	c = ge_rgba8(c);
	memcpy(v.rgba, &c, 4);
	v.s = lastTexCoord.s; v.t = lastTexCoord.t;
	++s_lane->nv;
	++r.nv;
	if (r.slotLo > r.slotHi) r.slotLo = (u16)slot;
	r.slotHi = (u16)slot;
	if (!(++s_ringW & 7)) { ge_ringStore(s_ringW); ge_ringClaim(); }
}
#endif
static FORCEINLINE void ge_vtxCoord(float coord[3]){
	coord[0] = ge_f16m(&u16coord[0]);
	coord[1] = ge_f16m(&u16coord[1]);
	coord[2] = ge_f16m(&u16coord[2]);
}

// TEXCOORD transform mode 3 (from the vertex position), before the vertex is recorded.
static GE_NOINLINE void ge_vtxTexCoordTrans(){
	float coord[3];
	ge_vtxCoord(coord);
	texCoordTrans(lastTexCoord.st, mtxCurrent[3], coord, currentTexCoord.st);
	/*
	lastTexCoord.s =((coord[0]*mtxCurrent[3][0] +
				coord[1]*mtxCurrent[3][4] +
				coord[2]*mtxCurrent[3][8]) + currentTexCoord.s * 16.0f) / 16.0f;
	lastTexCoord.t =((coord[0]*mtxCurrent[3][1] +
				coord[1]*mtxCurrent[3][5] +
				coord[2]*mtxCurrent[3][9]) + currentTexCoord.t * 16.0f) / 16.0f;
	//*/
}

static GE_NOINLINE void SetVertexFull();

// ge_setVertex's checks and everything that calls out: texcoord mode 3, a lane vertex that
// needs a POLYMTX slot or can't be recorded (materializes), the full path.
static GE_NOINLINE void ge_setVertexSlow(u32 x, u32 y, u32 z){
	if (texCoordinateTransform == 3)
		ge_vtxTexCoordTrans();
#ifdef GE_LANE
	ge_laneSync();
#endif

	//refuse to do anything if we have too many verts or polys
	// (+4: one vertex can finish a quad/strip step that indexes up to count+3.)
	// (Task ge-reject: the dropped polygons count, so the list stops where it always did.)
	VERTLIST *const vl = vertlist;
	const int vc = vl->count;
	if((vc + 4 > VERTLIST_SIZE) || (polylist->count + polylist->dropped >= POLYLIST_SIZE))
		return;
#ifdef GE_LANE
	if (s_laneRun) {
		GeLane &L = *s_lane;
		bool ok = inBegin && L.nv < GE_LANE_VCAP;
		if (ok && s_ringW >= s_ringLim) {
			ok = ge_ringGrow(s_laneCur->nv, 1);
			if (ok) { s_laneCur->v0 = (u16)(s_ringW - s_laneCur->nv); ge_laneSetEnd(); }
		}
		if (!ok || (s_laneMtxDirty && !ge_laneSlotNew())) {
			ge_laneMaterialize(listTwiddle, true);
#ifdef GE_LANESTATS
			++s_lsMat[2];
#endif
		} else {
			ge_laneVertex(x, y, z);
			return;
		}
	}
#endif
	SetVertexFull();
}

// Task ge-vtxpath: the checks every vertex makes, then the full path. Task ge-lanevtx: one out-of-line
// call per vertex with the new position (x, y, z: u16coord[0..2], stored here) from the command
// handlers. A lane run's vertices mostly don't come here (ge_laneFast).
static GE_NOINLINE void ge_setVertex(u32 x, u32 y, u32 z){
	u16coord[0] = (u16)x; u16coord[1] = (u16)y; u16coord[2] = (u16)z;
	GE_PS(1);
	if (texCoordinateTransform == 3) {
		ge_setVertexSlow(x, y, z);
		return;
	}
#ifdef GE_LANE
	if (s_laneRun) {
		ge_setVertexSlow(x, y, z);
		return;
	}
#endif
	if((vertlist->count + 4 > VERTLIST_SIZE) || (polylist->count + polylist->dropped >= POLYLIST_SIZE))
		return;
	SetVertexFull();
}
static FORCEINLINE void SetVertex(){
	ge_setVertex(u16coord[0], u16coord[1], u16coord[2]);
}

// What gxDs3dWSetup needs from the stored polygons of a W-buffer list, gathered as they are stored: the
// smallest and largest w of the perspective ones that the near / far planes don't cut, and which ones
// they do (POLYLIST::wCut; wCutN past its size: not known).
static FORCEINLINE void ge_storedW(const POLY &p){
	POLYLIST *const pl = polylist;
	const float *const P = s_polyMtx->proj;
	if (P[3] == 0.0f && P[7] == 0.0f && P[11] == 0.0f) return;
#ifndef DSA_GXGEOM_NOCLIPCODES
	if ((p.clipOr & 0xF0) == 0x80) {
		const VERT *const vlist = vertlist->list;
		float lo = pl->wMin, hi = pl->wMax;
		for (int j = 0; j < p.type; ++j) {
			const float w = vlist[p.vertIndexes[j]].coord[3];
			lo = w < lo ? w : lo; hi = w > hi ? w : hi;
		}
		pl->wMin = lo; pl->wMax = hi;
		return;
	}
#endif
	if (pl->wCutN < WCUT_MAX) pl->wCut[pl->wCutN] = (u16)pl->count;
	++pl->wCutN;
}

static GE_NOINLINE void SetVertexFull(){
	// Task gedma: a local (it was the file-scope global of the same name, stored to and
	// reloaded three times per vertex, and read by nothing outside this function).
	int polygonListCompleted;

	float coord[3];
	ge_vtxCoord(coord);

	DS_ALIGN(16) float coordTransformed[4] = { coord[0], coord[1], coord[2], 1.f };

	//TODO - think about keeping the clip matrix concatenated,
	//so that we only have to multiply one matrix here
	//(we could lazy cache the concatenated clip matrix and only generate it
	//when we need to)

	// do projection
	MatrixMultVec4x4_M2(mtxCurrent[0], coordTransformed);

	//TODO - culling should be done here.
	//TODO - viewport transform?
	
	int continuation = 0;
	if(vtxFormat==2 && !tempVertInfo.first)
		continuation = 2;
	else if(vtxFormat==3 && !tempVertInfo.first)
		continuation = 2;
	
	//record the vertex
	//VERT &vert = tempVertList.list[tempVertList.count];
	int vertIndex = vertlist->count + tempVertInfo.count - continuation;
	if(vertIndex<0) {
		printf("What happened?\n");
	}
	VERT &vert = vertlist->list[vertIndex];
	// Task gpu-ge: fresh output lines for this vertex.
	GE_ZEROFRESH_TO(s_vHw, &vert + 1, s_vLim);

	//--DCN: This is the ONLY place where lastTexCoord.s and lastTexCoord.t are used!
	vert.texcoord[0] = lastTexCoord.s;
	vert.texcoord[1] = lastTexCoord.t;
	vert.coord[0] = coordTransformed[0];
	vert.coord[1] = coordTransformed[1];
	vert.coord[2] = coordTransformed[2];
	vert.coord[3] = coordTransformed[3];
	// Task 13e: stash the pre-transform object-space position too -- see VERT::objcoord's
	// comment in gfx3d.h. `coord[]` here is still the un-multiplied value at this point.
	vert.objcoord[0] = coord[0];
	vert.objcoord[1] = coord[1];
	vert.objcoord[2] = coord[2];
#if !defined(GE_MUTATE_VCOLOR) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	{
		// Task ge-opt: GFX3D_5TO6 on the three bytes at once (x ? 2x+1 : 0, mod 256 like the u8
		// store), plus mtxEpoch, as one word store to color[0..2] / mtxEpoch (big endian: the
		// fourth byte is the low one). Branch-free; was ~20 instructions and 3 branches.
		u32 c; memcpy(&c, colorRGB, 4);
		const u32 nz = (((c & 0x7F7F7F00u) + 0x7F7F7F00u) | c) & 0x80808000u;   // high bit = byte != 0
		const u32 w = ((c & 0x7F7F7F00u) << 1) | (nz >> 7) | s_mtxEpoch;
		memcpy(vert.color, &w, 4);
		static_assert(offsetof(VERT, mtxEpoch) == offsetof(VERT, color) + 3, "VERT color/mtxEpoch layout");
	}
#else
	vert.color[0] = GFX3D_5TO6(colorRGB[0]);
	vert.color[1] = GFX3D_5TO6(colorRGB[1]);
	vert.color[2] = GFX3D_5TO6(colorRGB[2]);
	vert.mtxEpoch = s_mtxEpoch;
#endif
#ifndef DSA_GXGEOM_NOCLIPCODES
	{
		// the comparisons gxDs3dVertOutside / gxDs3dClipTrivialReject / the gate's w test make on these floats
		s_vtxCode[tempVertInfo.count] = (u8)ge_outcode(coordTransformed[0], coordTransformed[1], coordTransformed[2], coordTransformed[3]);
	}
#endif

#ifdef GE_FLUSHKEYS
	// (the expression gfx3d_doFlush() evaluated on the stored y and w)
	s_vtxSortY[tempVertInfo.count] = (coordTransformed[1] + coordTransformed[3]) / (2*coordTransformed[3]);
#endif
#ifdef GE_FACING
	s_vtxScrX[tempVertInfo.count] = (coordTransformed[0] + coordTransformed[3]) / (2*coordTransformed[3]);
#endif

	tempVertInfo.map[tempVertInfo.count] = vertlist->count + tempVertInfo.count - continuation;
	tempVertInfo.count++;

	//possibly complete a polygon
	{
		polygonListCompleted = 2;
		switch(vtxFormat) {
			case 0: //GL_TRIANGLES
				if(tempVertInfo.count!=3)
					break;
				polygonListCompleted = 1;
				GE_POLYFRESH();
				//vertlist->list[polylist->list[polylist->count].vertIndexes[i] = vertlist->count++] = tempVertList.list[n];
				SUBMITVERTEX(0,0);
				SUBMITVERTEX(1,1);
				SUBMITVERTEX(2,2);
				GE_POLYCODE(3);
				GE_POLYSORT(0, 1, 2, 0, 3);
				GE_POLYFACE(0, 1, 2, 0, 3);
				vertlist->count+=3;
				polylist->list[polylist->count].type = 3;
				tempVertInfo.count = 0;
				break;
			case 1: //GL_QUADS
				if(tempVertInfo.count!=4)
					break;
				polygonListCompleted = 1;
				GE_POLYFRESH();
				SUBMITVERTEX(0,0);
				SUBMITVERTEX(1,1);
				SUBMITVERTEX(2,2);
				SUBMITVERTEX(3,3);
				GE_POLYCODE(4);
				GE_POLYSORT(0, 1, 2, 3, 4);
				GE_POLYFACE(0, 1, 2, 3, 4);
				vertlist->count+=4;
				polylist->list[polylist->count].type = 4;
				tempVertInfo.count = 0;
				break;
			case 2: //GL_TRIANGLE_STRIP
				if(tempVertInfo.count!=3)
					break;
				polygonListCompleted = 1;
				GE_POLYFRESH();
				SUBMITVERTEX(0,0);
				SUBMITVERTEX(1,1);
				SUBMITVERTEX(2,2);
				GE_POLYCODE(3);
				GE_POLYSORT(0, 1, 2, 0, 3);
				GE_POLYFACE(0, 1, 2, 0, 3);
				polylist->list[polylist->count].type = 3;

				if(triStripToggle)
					tempVertInfo.map[1] = vertlist->count+2-continuation;
				else
					tempVertInfo.map[0] = vertlist->count+2-continuation;
				GE_VTXCODE_MOVE(triStripToggle ? 1 : 0, 2);
				GE_SORTY_MOVE(triStripToggle ? 1 : 0, 2);
				GE_SCRX_MOVE(triStripToggle ? 1 : 0, 2);
				
				if(tempVertInfo.first)
					vertlist->count+=3;
				else
					vertlist->count+=1;

				triStripToggle ^= 1;
				tempVertInfo.first = false;
				tempVertInfo.count = 2;
				break;
			case 3: //GL_QUAD_STRIP
				if(tempVertInfo.count!=4)
					break;
				polygonListCompleted = 1;
				GE_POLYFRESH();
				SUBMITVERTEX(0,0);
				SUBMITVERTEX(1,1);
				SUBMITVERTEX(2,3);
				SUBMITVERTEX(3,2);
				GE_POLYCODE(4);
				GE_POLYSORT(0, 1, 3, 2, 4);
				GE_POLYFACE(0, 1, 3, 2, 4);
				polylist->list[polylist->count].type = 4;
				tempVertInfo.map[0] = vertlist->count+2-continuation;
				tempVertInfo.map[1] = vertlist->count+3-continuation;
				GE_VTXCODE_MOVE(0, 2);
				GE_VTXCODE_MOVE(1, 3);
				GE_SORTY_MOVE(0, 2);
				GE_SORTY_MOVE(1, 3);
				GE_SCRX_MOVE(0, 2);
				GE_SCRX_MOVE(1, 3);
				if(tempVertInfo.first)
					vertlist->count+=4;
				else vertlist->count+=2;
				tempVertInfo.first = false;
				tempVertInfo.count = 2;
				break;
			default:
				return;
		}

#ifdef GE_REJECT
		if (polygonListCompleted == 1 && ge_polyRejected(polylist->list[polylist->count])) {
			const POLY &q = polylist->list[polylist->count];
			++polylist->dropped;
			// gx_ds_3d_render.cpp's gxDs3dWSetup (W-buffer depth scale: the list's smallest vertex
			// w) took every vertex w of a polygon no vertex of which has z < -w or w <= 0, and
			// nothing from the others (all outside one plane: the clipper leaves no vertex). Such
			// a w is > 0 and not NaN (a NaN vertex has outcode 0, so its polygon isn't dropped).
			if (!(q.clipOr & 0x50)) {
				float m = polylist->dropMinW;
				for (int j = 0; j < q.type; ++j) {
					const float w = vertlist->list[q.vertIndexes[j]].coord[3];
					if (m == 0 || w < m) m = w;
				}
				polylist->dropMinW = m;
			}
			return;
		}
#endif
		if(polygonListCompleted == 1){
			GE_PS(7);
			POLY &poly = polylist->list[polylist->count];

			if (s_polyMtxDirty) {
				if (polylist->mtxCount < POLYMTX_SIZE) {
					POLYMTX &m = polylist->mtx[polylist->mtxCount++];
					GE_ZEROFRESH_TO(s_mHw, &m + 1, s_mLim);
					MatrixCopy(m.proj, mtxCurrent[0]);
					MatrixCopy(m.mv, mtxCurrent[1]);
					s_polyMtx = &m;
					s_polyMtxDirty = false;
				} else {
					polylist->mtxOverflow = true;
					s_polyMtx = &s_polyMtxZero;
				}
			}
			ge_storedW(poly);
			poly.projMatrix = s_polyMtx->proj;
			poly.mvMatrix = s_polyMtx->mv;

			poly.polyAttr = polyAttr;
			poly.texParam = textureFormat;
			poly.texPalette = texturePalette;
			poly.viewport = viewport;
#ifdef GE_FLUSHKEYS
			if (s_keyOpq + s_keyTr < s_keyCap) {
				YSortKey *k;
				if (poly.isTranslucent()) {
					k = &s_polyKeys[s_keyCap - 1 - s_keyTr++];
				} else {
					k = &s_polyKeys[s_keyOpq++];
					GE_ZEROFRESH_TO(s_kHw, k + 1, ge_lineDown(s_polyKeys + s_keyCap - s_keyTr));
				}
				k->maxy = poly.maxy; k->miny = poly.miny; k->idx = polylist->count;
			}
#endif
			polylist->count++;
		}
	}
}

static void gfx3d_glPolygonAttrib_cache(){
	// Light enable/disable
	lightMask = (polyAttr&0xF);

	// texture environment
	envMode = (polyAttr&0x30)>>4;

	// back face culling
	cullingMask = (polyAttr>>6)&3;
}

static void gfx3d_glTexImage_cache(){
	texCoordinateTransform = (textureFormat>>30);
}

static void gfx3d_glLightDirection_cache(int index){

	u32 v = lightDirection[index];

	// Convert format into floating point value
	cacheLightDirection[index][0] = normalTable[v&1023];
	cacheLightDirection[index][1] = normalTable[(v>>10)&1023];
	cacheLightDirection[index][2] = normalTable[(v>>20)&1023];
	cacheLightDirection[index][3] = 0;

	// Multiply the vector by the directional matrix
	MatrixMultVec3x3(mtxCurrent[2], cacheLightDirection[index]);

	// Calculate the half angle vector
	float lineOfSight[4] = {0.0f, 0.0f, -1.0f, 0.0f};
	for(int i = 0; i < 4; i++){
		cacheHalfVector[index][i] = ((cacheLightDirection[index][i] + lineOfSight[i]) / 2.0f);
	}

}

//===============================================================================
static void gfx3d_glMatrixMode(u32 v){
	// mode == 0: Projection
	// mode == 1: Coordinate (Position)
	// mode == 2: Direction (Normal?)
	// mode == 3: Texture (Texture)
	mode = (v&3);

	GFX_DELAY(1);
}

// Matrix stacks (GBATEK "DS 3D Matrix Stack"; same model as melonDS). Projection and texture: one
// entry, 1-bit pointer. Position + vector (always together): 32 entries addressed with pointer & 31
// and a 6-bit pointer; entry 31 and pointers 31..63 set the error flag. A command that overflows or
// underflows still executes: it only sets GXSTAT bit 15. POP's offset applies to position/vector only.
static GE_NOINLINE void gfx3d_glPushMatrix(){
	//this command always works on both pos and vector when either pos or pos-vector are the current mtx mode
	short mymode = (mode==1?2:mode);
	MatrixStack &st = mtxStack[mymode];

	if (mymode != 2) {
		if (st.position != 0)
			MMU_new.gxstat.se = 1;
		MatrixCopy(st.matrix, mtxCurrent[mymode]);
		st.position = (st.position + 1) & 1;
	} else {
		if (st.position > 30)
			MMU_new.gxstat.se = 1;
		const u32 i = (st.position & 31) * 16;
		MatrixCopy(&mtxStack[2].matrix[i], mtxCurrent[2]);
		MatrixCopy(&mtxStack[1].matrix[i], mtxCurrent[1]);
		mtxStack[1].position = st.position = (st.position + 1) & 63;
	}

	GFX_DELAY(17);
}

static GE_NOINLINE void gfx3d_glPopMatrix(u32 _i){
	//this command always works on both pos and vector when either pos or pos-vector are the current mtx mode
	short mymode = (mode==1?2:mode);
	MatrixStack &st = mtxStack[mymode];

	if (mymode != 2) {
		if (st.position == 0)
			MMU_new.gxstat.se = 1;
		st.position = (st.position - 1) & 1;
		MatrixCopy(mtxCurrent[mymode], st.matrix);
	} else {
		//6 bits, sign extended
		//this was necessary to fix sims apartment pets
		const s32 n = ((s32)(_i << 26)) >> 26;
		mtxStack[1].position = st.position = (st.position - n) & 63;
		if (st.position > 30)
			MMU_new.gxstat.se = 1;
		const u32 i = (st.position & 31) * 16;
		MatrixCopy(mtxCurrent[2], &mtxStack[2].matrix[i]);
		MatrixCopy(mtxCurrent[1], &mtxStack[1].matrix[i]);
		s_mtxIsEntry = (int)(st.position & 31);
	}

	GFX_DELAY(36);
}

static GE_NOINLINE void gfx3d_glStoreMatrix(u32 v){
	//this command always works on both pos and vector when either pos or pos-vector are the current mtx mode
	short mymode = (mode==1?2:mode);

	if (mymode != 2) {
		MatrixCopy(mtxStack[mymode].matrix, mtxCurrent[mymode]);
	} else {
		//entry 31 exists but sets the stack error flag (spider-man 2 uses it on the spiderman model)
		v &= 31;
		if (v == 31)
			MMU_new.gxstat.se = 1;
		MatrixCopy(&mtxStack[2].matrix[v * 16], mtxCurrent[2]);
		MatrixCopy(&mtxStack[1].matrix[v * 16], mtxCurrent[1]);
		s_mtxIsEntry = (int)v;
	}

	GFX_DELAY(17);
}

static GE_NOINLINE void gfx3d_glRestoreMatrix(u32 v){
	//this command always works on both pos and vector when either pos or pos-vector are the current mtx mode
	short mymode = (mode==1?2:mode);

	if (mymode != 2) {
		MatrixCopy(mtxCurrent[mymode], mtxStack[mymode].matrix);
	} else {
		v &= 31;
		if (v == 31)
			MMU_new.gxstat.se = 1;
		MatrixCopy(mtxCurrent[2], &mtxStack[2].matrix[v * 16]);
		MatrixCopy(mtxCurrent[1], &mtxStack[1].matrix[v * 16]);
		s_mtxIsEntry = (int)v;
	}

	GFX_DELAY(36);
}

static GE_NOINLINE void gfx3d_glLoadIdentity(){

	MatrixIdentity (mtxCurrent[mode]);

	GFX_DELAY(19);

	if (mode == 2)
		MatrixIdentity (mtxCurrent[1]);

	//printf("identity: %d to: \n",mode); MatrixPrint(mtxCurrent[1]);
}

static GE_NOINLINE void gfx3d_glLoadMatrix4x4(u32 v){

	// Zeromus says that this is garbage, and will be replaced in "Vanilla" eventually
	//*

	mtxCurrent[mode][ML4x4ind] = (float)((s32)v);

	++ML4x4ind;
	if(ML4x4ind<16) return;
	ML4x4ind = 0;

	GFX_DELAY(19);
	
	// Task bgfix: every matrix mode is plain 20.12 fixed point, projection included. The port used to
	// divide a loaded projection by m[15] (or -m[10] for a perspective one), a leftover of the removed GX
	// 3D core that normalised the projection for GX. That scales every clip coordinate by 4096/-m[10]:
	// harmless for x/w, y/w, z/w and clipping, but W-buffer depth (4096*w) and fog read w directly.
	// SM64DS's letter-scene sky has w=1945; scaled 16x (31119) it passed 0xFFFFFF and failed the depth
	// test against the clear depth, so the scene showed the black clear colour instead of the sky.
	vector_fix2float<4>(mtxCurrent[mode], 4096.f);
	
	if (mode == 2){
		MatrixCopy (mtxCurrent[1], mtxCurrent[2]);
	}

	//printf("load4x4: matrix %d to: \n",mode); MatrixPrint(mtxCurrent[1]);
	return;
}

static GE_NOINLINE void gfx3d_glLoadMatrix4x3(u32 v){

	mtxCurrent[mode][ML4x3ind] = (float)((s32)v);

	ML4x3ind++;
	if((ML4x3ind & 0x03) == 3) ML4x3ind++;
	if(ML4x3ind<16) return;
	ML4x3ind = 0;
	
	vector_fix2float<4>(mtxCurrent[mode], 4096.f);
	
	//fill in the unusued matrix values
	mtxCurrent[mode][3] = mtxCurrent[mode][7] = mtxCurrent[mode][11] = 0.f;
	mtxCurrent[mode][15] = 1.f;
	
	GFX_DELAY(30);

	if (mode == 2)
		MatrixCopy (mtxCurrent[1], mtxCurrent[2]);

	//printf("load4x3: matrix %d to: \n",mode); MatrixPrint(mtxCurrent[1]);
	return;
}

static GE_NOINLINE void gfx3d_glMultMatrix4x4(u32 v){

	mtxTemporal[MM4x4ind] = (float)((s32)v);

	MM4x4ind++;
	if(MM4x4ind<16) return;
	MM4x4ind = 0;

	GFX_DELAY(35);
	
	vector_fix2float<4>(mtxTemporal, 4096.f);
	
	MatrixMultiply (mtxCurrent[mode], mtxTemporal);

	if (mode == 2){
		MatrixMultiply (mtxCurrent[1], mtxTemporal);
		GFX_DELAY_M2(30);
	}
	MatrixIdentity (mtxTemporal);
	return;
}

static GE_NOINLINE void gfx3d_glMultMatrix4x3(u32 v){

	mtxTemporal[MM4x3ind] = (float)((s32)v);

	MM4x3ind++;
	if((MM4x3ind & 0x03) == 3) MM4x3ind++;
	if(MM4x3ind<16) return;
	MM4x3ind = 0;

	GFX_DELAY(31);

	vector_fix2float<4>(mtxTemporal, 4096.f);

	//fill in the unusued matrix values
	mtxTemporal[3] = mtxTemporal[7] = mtxTemporal[11] = 0.f;
	mtxTemporal[15] = 1.f;
	
	MatrixMultiply (mtxCurrent[mode], mtxTemporal);
	
	if (mode == 2) {
		MatrixMultiply (mtxCurrent[1], mtxTemporal);
		GFX_DELAY_M2(30);
	}
	//printf("mult4x3: matrix %d to: \n",mode); MatrixPrint(mtxCurrent[1]);
	
	//does this really need to be done?
	MatrixIdentity (mtxTemporal);
	return;
}

static GE_NOINLINE void gfx3d_glMultMatrix3x3(u32 v){ 

	mtxTemporal[MM3x3ind] = (float)((s32)v);

	MM3x3ind++;
	if((MM3x3ind & 0x03) == 3) MM3x3ind++;
	if(MM3x3ind<12) return;
	MM3x3ind = 0;
	
	GFX_DELAY(28);
	
	vector_fix2float<3>(mtxTemporal, 4096.f);
	//fill in the unusued matrix values
	mtxTemporal[3] = mtxTemporal[7] = mtxTemporal[11] = 0;
	mtxTemporal[15] = 1;
	mtxTemporal[12] = mtxTemporal[13] = mtxTemporal[14] = 0;
	
	MatrixMultiply (mtxCurrent[mode], mtxTemporal);
	
	if (mode == 2){
		MatrixMultiply (mtxCurrent[1], mtxTemporal);
		GFX_DELAY_M2(30);
	}
	//does this really need to be done?
	MatrixIdentity (mtxTemporal);

	return;
}

static GE_NOINLINE void gfx3d_glScale(u32 v){
	//--DCN: This is just weird, we only scale one value at a time.
	// I bet that this is called three times for each x,y,z value. 

	scale[scaleind] = fix2float(v);

	++scaleind;

	if(scaleind<3) return;
	scaleind = 0;

	MatrixScale (mtxCurrent[(mode==2?1:mode)], scale);

	//printf("scale: matrix %d to: \n",mode); MatrixPrint(mtxCurrent[1]);

	GFX_DELAY(22);

	//note: pos-vector mode should not cause both matrices to scale.
	//the whole purpose is to keep the vector matrix orthogonal
	//so, I am leaving this commented out as an example of what not to do.
	//if (mode == 2)
	//	MatrixScale (mtxCurrent[1], scale);
	return;
}

static GE_NOINLINE void gfx3d_glTranslate(u32 v){
	//--DCN: Just like glScale above, why is this happening?
	// Can we combine three of these into one? Please please please?

	trans[transind] = fix2float(v);

	++transind;

	if(transind<3) return;
	transind = 0;

	MatrixTranslate (mtxCurrent[mode], trans);

	GFX_DELAY(22);

	if (mode == 2){
		MatrixTranslate (mtxCurrent[1], trans);
		GFX_DELAY_M2(30);
	}

	//printf("translate: matrix %d to: \n",mode); MatrixPrint(mtxCurrent[1]);

	return;
}

static void gfx3d_glColor3b(u32 v){
	colorRGB[0] = (v&0x1F);
	colorRGB[1] = ((v>>5)&0x1F);
	colorRGB[2] = ((v>>10)&0x1F);
	GFX_DELAY(1);
}

// Task gespeed: the material x light colour products of the lighting formula below, as the
// floats it converted them to per channel per light per normal (the products are at most 31*31,
// so exact), rebuilt when a material or light colour register differs from the cached one.
static struct {
	u32 lightColor[4];
	u16 diffuse, ambient, specular;
	bool valid;
	float spe[4][3], dif[4][3], amb[4][3];
} s_lightProd;

// Task gelight: the rebuild is out of line (it was inlined into gfx3d_glNormal, whose ~500 byte
// frame and 13 saved registers were paid on every NORMAL command for a path that runs a
// couple of times a frame); only the "unchanged?" check stays inline.
static GE_NOINLINE void gfx3d_lightProductsRebuild(){
	s_lightProd.diffuse = dsDiffuse; s_lightProd.ambient = dsAmbient; s_lightProd.specular = dsSpecular;
	for(int i=0; i<4; i++){
		s_lightProd.lightColor[i] = lightColor[i];
		for(int c=0; c<3; c++){
			const int l = (lightColor[i]>>(5*c))&0x1F;
			s_lightProd.spe[i][c] = (float)(((dsSpecular>>(5*c))&0x1F) * l);
			s_lightProd.dif[i][c] = (float)(((dsDiffuse>>(5*c))&0x1F) * l);
			s_lightProd.amb[i][c] = (float)(((dsAmbient>>(5*c))&0x1F) * l);
		}
	}
	s_lightProd.valid = true;
}

// Task ge-opt: DIF_AMB / SPE_EMI / LIGHT_COLOR, reset and state load clear s_lightProd.valid
// (gfx3d_lightProductsDirty), so the check per lit NORMAL is one load; the register compare is
// kept with -DGE_MUTATE_LIGHTPROD.
static inline void gfx3d_lightProductsDirty(){ s_lightProd.valid = false; }
static FORCEINLINE void gfx3d_lightProductsUpdate(){
#ifndef GE_MUTATE_LIGHTPROD
	if (s_lightProd.valid)
		return;
#else
	if (s_lightProd.valid && s_lightProd.diffuse == dsDiffuse && s_lightProd.ambient == dsAmbient &&
	    s_lightProd.specular == dsSpecular && s_lightProd.lightColor[0] == lightColor[0] &&
	    s_lightProd.lightColor[1] == lightColor[1] && s_lightProd.lightColor[2] == lightColor[2] &&
	    s_lightProd.lightColor[3] == lightColor[3])
		return;
#endif
	gfx3d_lightProductsRebuild();
}

// Task gelight: (int)(x / 31.0f) for 0 <= x < 2^22 without the fdivs (17 cycles, not pipelined,
// x3 per light). q0 = x*RN(1/31) is within 1 ulp of x/31; e = x - 31*q0 is exact (fnmsubs);
// q0 + e*RN(1/31) is then the correctly rounded quotient (Markstein), i.e. bit-identical to
// fdivs. Checked exhaustively over every float in [0, 2^22) (also with the fma done in double
// and rounded to single afterwards, as Dolphin does): identical bits for all of them.
static FORCEINLINE int gfx3d_trunc_div31(float x){
	const float r = 1.0f/31.0f;
	const float q0 = x * r;
	const float e = __builtin_fmaf(-q0, 31.0f, x);
	return (int)__builtin_fmaf(e, r, q0);
}

static GE_NOINLINE void gfx3d_glNormalCompute(u32 v){

	DS_ALIGN(16) float normal[4] = { normalTable[v&1023],
									normalTable[(v>>10)&1023],
									normalTable[(v>>20)&1023],
									1};

	if (texCoordinateTransform == 2){
		lastTexCoord.s =(       (normal[0] *mtxCurrent[3][0] + normal[1] *mtxCurrent[3][4] +
								 normal[2] *mtxCurrent[3][8]) + (currentTexCoord.s*16.0f)) / 16.0f;
		lastTexCoord.t =(       (normal[0] *mtxCurrent[3][1] + normal[1] *mtxCurrent[3][5] +
								 normal[2] *mtxCurrent[3][9]) + (currentTexCoord.t*16.0f)) / 16.0f;
	}
	
	//use the current normal transform matrix
	MatrixMultVec3x3 (mtxCurrent[2], normal);

	//apply lighting model
	u8 emission[3] = {
		(dsEmission)&0x1F,
		(dsEmission>>5)&0x1F,
		(dsEmission>>10)&0x1F };

	gfx3d_lightProductsUpdate();

	int vertexColor[3] = { emission[0], emission[1], emission[2] };

	int shininessTable_size = (int)ARRAY_SIZE(shininessTable);

	// (Task gelight: visits the enabled lights in the same ascending order, without testing
	// the disabled ones.)
	for(u32 lm = lightMask; lm != 0; lm &= lm - 1){
		const int i = __builtin_ctz(lm);

		// This formula is the one used by the DS
		// Reference : http://nocash.emubase.de/gbatek.htm#ds3dpolygonlightparameters
		float diffuseLevel = std::max(0.0f, -vec3dot(cacheLightDirection[i], normal));
		// Task gespeed: was pow(m, 2) (double pow); the double square of a float is exact and pow()
		// returns exact results exactly, so this is the same value without the libm call.
		const float shininessDot = std::max(0.0f, vec3dot(-cacheHalfVector[i], normal));
		float shininessLevel = (float)((double)shininessDot * (double)shininessDot);
		if(dsSpecular & 0x8000){
			int shininessIndex = (int)(shininessLevel * 128);
			if(shininessIndex >= shininessTable_size) {
				//we can't print this right now, because when a game triggers this it triggers it _A_LOT_
				//so wait until we have per-frame diagnostics.
				//this was tested using Princess Debut (US) after proceeding through the intro and getting the tiara.
				//After much research, I determined that this was caused by the game feeding in a totally jacked matrix
				//to mult4x4 from 0x02129B80 (after feeding two other valid matrices)
				//the game seems to internally index these as: ?, 0x37, 0x2B <-- error
				//but, man... this is seriously messed up. there must be something going wrong.
				//maybe it has something to do with what looks like a mirror room effect that is going on during this time?
				//PROGINFO("ERROR: shininess table out of bounds.\n  maybe an emulator error; maybe a non-unit normal; setting to 0\n");
				shininessIndex = 0;
			}
			shininessLevel = shininessTable[shininessIndex];
		}

		// Task gelight: with both levels in [0, 1024] every sum below is in [0, 2^22) (the
		// products are at most 31*31 each, so under 3*961*1024), where gfx3d_trunc_div31() equals (int)(x / 31.0f).
		// Anything else (a jacked matrix, NaN) takes the original division.
		if((diffuseLevel <= 1024.0f) && (shininessLevel >= 0.0f) && (shininessLevel <= 1024.0f)){
			for(int c = 0; c < 3; c++){
				vertexColor[c] += gfx3d_trunc_div31((s_lightProd.spe[i][c] * shininessLevel)
						+ (s_lightProd.dif[i][c] * diffuseLevel)
						+ s_lightProd.amb[i][c]);
			}
		} else {
			for(int c = 0; c < 3; c++){
				vertexColor[c] += (int)(((s_lightProd.spe[i][c] * shininessLevel)
						+ (s_lightProd.dif[i][c] * diffuseLevel)
						+ s_lightProd.amb[i][c]) / 31.0f);
			}
		}
	}

	for(int c=0;c<3;c++)
		colorRGB[c] = std::min(31,vertexColor[c]);


	GFX_DELAY(9);
	GFX_DELAY_M2((lightMask) & 0x01);
	GFX_DELAY_M2((lightMask>>1) & 0x01);
	GFX_DELAY_M2((lightMask>>2) & 0x01);
	GFX_DELAY_M2((lightMask>>3) & 0x01);
}

// Task gelight: the colour a NORMAL produces is a pure function of the normal word and of the
// lighting inputs (the directional matrix, the light vectors / colours, the material and
// shininess registers, and the enabled-lights mask), and a mesh sends the same normal word many
// times over (flat faces, shared vertices). So a direct mapped table remembers results per
// normal word, valid for one "epoch": an id naming one set of lighting inputs. Everything that
// writes one of those inputs (the matrix commands that can change the directional matrix,
// LIGHT_VECTOR / LIGHT_COLOR / DIF_AMB / SPE_EMI / SHININESS, reset, state load) marks the
// inputs dirty (gfx3d_normEpochBump); the lights mask is compared in the entry. TEXCOORD-from-
// normal mode (2) also updates the texture coordinate, so it never uses the table. A hit stores
// the very bytes the computation stored.
// Task ge-norm: the epoch is found by the inputs' value, not by when they were written: the
// next cached NORMAL after a change builds the inputs' signature (gfx3d_normSig) and looks it
// up among the last GE_NSTATES ones (s_nState), reusing that state's epoch, so going back to a
// directional matrix / light setup seen before (every kart, object and frame re-sends the same
// few) finds its entries still in the table; a new signature gets a new epoch. The table was
// 1024 entries, indexed by normal and epoch. MKDS gameplay: hits 40% -> 65% of
// NORMALs, SM64DS gameplay 11% -> 58% (64 entries / epoch ended on every input change: ~200
// epochs a frame; ~1 new signature a frame in MKDS). -DGE_MUTATE_NRMEPOCH: a new epoch on
// every input change (no reuse).
// Task gxfifo-ring: 4096 entries (64 KB) indexed by a multiplicative hash of normal and epoch.
// MKDS gameplay sends ~4.5k NORMALs a frame over ~110 epoch lookups, every one of them to a
// (normal, epoch, lights) the table had computed before (no new epochs in steady state), yet
// ~1.6k a frame were recomputed: conflict misses of the 1024 entries and of the xor-fold index
// (x ^ y ^ z of the three 10-bit components in the low bits). Now ~0.4k (91% hits); SM64DS
// stage 281 -> 235 a frame (mostly new epochs). -DGE_MUTATE_NRMHASH: the old index and size.
struct GfxNormalCacheEntry { u32 key, tag; u8 rgb[4]; u32 rgba; };   // tag: epoch << 8 | lights mask; rgba: ge_rgba8 of rgb
#ifndef GE_MUTATE_NRMHASH
#define GFX_NORMAL_CACHE_SIZE 4096
#define GFX_NORMAL_CACHE_BITS 12
#else
#define GFX_NORMAL_CACHE_SIZE 1024
#endif
#define GE_NSIG 30      // words in a lighting-input signature, see gfx3d_normSig
#define GE_NSTATES 16
static GfxNormalCacheEntry s_normCache[GFX_NORMAL_CACHE_SIZE];
static u32 s_normEpoch = 1;   // (the zeroed entries have epoch 0: they never match)
static u32 s_normEpochNext = 2;
static bool s_normDirty = true;
static u32 s_dirMtxSnap[9];   // Task ge-opt: see gfx3d_dirMtxCheck
static struct { u32 hash, epoch, sig[GE_NSIG]; } s_nState[GE_NSTATES];
static u32 s_nStateN, s_nStateNext;

static void gfx3d_normEpochBump(){
	s_normDirty = true;
}

// Task ge-norm: every input gfx3d_glNormalCompute reads besides the normal and the lights mask,
// bit for bit: the directional matrix's 3x3 (s_dirMtxSnap: gfx3d_dirMtxCheck has run), the
// transformed light vectors (the half vectors are derived from them), the light colours, the
// material registers and the shininess table (by generation).
static FORCEINLINE void gfx3d_normSig(u32 *sig){
	for (int i = 0; i < 9; i++) sig[i] = s_dirMtxSnap[i];
	for (int i = 0; i < 4; i++)
		for (int c = 0; c < 3; c++) memcpy(&sig[9 + i*3 + c], &cacheLightDirection[i][c], 4);
	for (int i = 0; i < 4; i++) sig[21 + i] = lightColor[i];
	sig[25] = dsDiffuse; sig[26] = dsAmbient; sig[27] = dsSpecular; sig[28] = dsEmission;
	sig[29] = s_shinGen;
}

static GE_NOINLINE void gfx3d_normStateLookup(){
	s_normDirty = false;
	u32 sig[GE_NSIG];
	gfx3d_normSig(sig);
	u32 h = 0;
	for (int i = 0; i < GE_NSIG; i++) h = ((h << 5) | (h >> 27)) ^ sig[i];   // (a filter: the compare decides)
#ifndef GE_MUTATE_NRMEPOCH
	for (u32 i = 0; i < s_nStateN; i++) {
		if (s_nState[i].hash != h) continue;
		u32 d = 0;
		for (int j = 0; j < GE_NSIG; j++) d |= s_nState[i].sig[j] ^ sig[j];
		if (d == 0) {
			s_normEpoch = s_nState[i].epoch;
			return;
		}
	}
#endif
	if (s_normEpochNext == (1u << 24)) {
		// (ids wrapped: forget every entry and state)
		memset(s_normCache, 0, sizeof(s_normCache));
		s_nStateN = s_nStateNext = 0;
		s_normEpochNext = 1;
	}
	s_normEpoch = s_normEpochNext++;
	u32 k;
	if (s_nStateN < GE_NSTATES) k = s_nStateN++;
	else { k = s_nStateNext; s_nStateNext = (k + 1) & (GE_NSTATES - 1); }
	s_nState[k].hash = h;
	s_nState[k].epoch = s_normEpoch;
	for (int j = 0; j < GE_NSIG; j++) s_nState[k].sig[j] = sig[j];
}

// Task ge-opt: a matrix command in mode 1/2 only sets s_dirMtxCheck, and the next cached NORMAL
// compares the directional matrix's 3x3 (the nine floats MatrixMultVec3x3 reads), bit for bit,
// with the one the current epoch was computed with (s_dirMtxSnap), marking the inputs dirty
// only if it differs. Invariant: s_dirMtxCheck == false => mtxCurrent[2] == s_dirMtxSnap.
// Reset / state load set the flag (they write mtxCurrent without a matrix command).
static GE_NOINLINE void gfx3d_dirMtxCheck(){
	static const u8 k3x3[9] = { 0, 1, 2, 4, 5, 6, 8, 9, 10 };
	s_dirMtxCheck = false;
	u32 m[9];
	u32 diff = 0;
	for (int i = 0; i < 9; i++) {
		u32 b; memcpy(&b, &mtxCurrent[2][k3x3[i]], 4);
		m[i] = b; diff |= b ^ s_dirMtxSnap[i];
	}
	if (diff == 0) return;
	memcpy(s_dirMtxSnap, m, sizeof(m));
	gfx3d_normEpochBump();
}

static FORCEINLINE u32 gfx3d_normTag(){ return (s_normEpoch << 8) | lightMask; }   // (lightMask: 4 bits)
static FORCEINLINE GfxNormalCacheEntry &gfx3d_normEntry(u32 v, u32 ep){
#ifndef GE_MUTATE_NRMHASH
	return s_normCache[((v ^ (ep * 0x9E3779B1u)) * 0x85EBCA6Bu) >> (32 - GFX_NORMAL_CACHE_BITS)];
#else
	const u32 hv = v ^ ((ep * 0x9E3779B1u) >> 8);
	return s_normCache[(hv ^ (hv >> 10) ^ (hv >> 20)) & (GFX_NORMAL_CACHE_SIZE-1)];
#endif
}
// Task ge-lanevtx: a cached NORMAL's colour when the lookup needs no state check (the epoch is
// current); gfx3d_execute3D()'s loop runs it inline (MKDS: ~4.5k NORMALs a frame, ~91% hits),
// anything else goes to gfx3d_glNormal. colorRGB[0..2] from the entry's rgb[] by one word merge
// (colorRGB[3] kept).
static FORCEINLINE bool gfx3d_normHit(u32 v){
	if (texCoordinateTransform == 2 || s_dirMtxCheck || s_normDirty) return false;
	const GfxNormalCacheEntry &e = gfx3d_normEntry(v, s_normEpoch);
	if (e.key != v || e.tag != gfx3d_normTag()) return false;
	u32 c, n;
	memcpy(&c, colorRGB, 4);
	memcpy(&n, e.rgb, 4);
#ifdef __BIG_ENDIAN__
	c = (n & 0xFFFFFF00u) | (c & 0xFFu);
#else
	c = (n & 0x00FFFFFFu) | (c & 0xFF000000u);
#endif
	memcpy(colorRGB, &c, 4);
	return true;
}

static GE_NOINLINE void gfx3d_glNormal(u32 v){
	if (texCoordinateTransform == 2) {
		gfx3d_glNormalCompute(v);
		return;
	}
	if (s_dirMtxCheck) gfx3d_dirMtxCheck();
	if (s_normDirty) gfx3d_normStateLookup();
	const u32 ep = s_normEpoch;
	GfxNormalCacheEntry &e = gfx3d_normEntry(v, ep);
	if (e.key == v && e.tag == gfx3d_normTag()) {
		colorRGB[0] = e.rgb[0];
		colorRGB[1] = e.rgb[1];
		colorRGB[2] = e.rgb[2];
		return;
	}
	GE_PS(3);
	gfx3d_glNormalCompute(v);
	e.key = v;
	e.tag = gfx3d_normTag();
	memcpy(e.rgb, colorRGB, 4);
	u32 c;
	memcpy(&c, colorRGB, 4);
	e.rgba = ge_rgba8(c);
}

#if defined(__PPC__) && defined(ENABLE_PAIRED_SINGLE) && !defined(GE_MUTATE_TEXCOORD)
#define GE_TEXCOORD0_INLINE
// TEXCOORD in mode 0 (no transform) from the parameter word at p (see gfx3d_glTexCoord). Task
// ge-norm: gfx3d_execute3D()'s loop runs it straight from the FIFO slot (MKDS: ~7.7k a frame).
static FORCEINLINE void ge_texCoord0(const u32 *p){
	float t;
	__asm__("psq_l %0,0(%3),0,7\n\t"
	        "ps_muls0 %0,%0,%4\n\t"
	        "ps_merge10 %0,%0,%0\n\t"
	        "psq_st %0,0(%5),0,0\n\t"
	        "psq_st %0,0(%6),0,0"
	        : "=&f"(t), "=m"(currentTexCoord), "=m"(lastTexCoord)
	        : "b"(p), "f"(256.0f), "b"(currentTexCoord.st), "b"(lastTexCoord.st), "m"(*p));
}
#endif

static GE_NOINLINE void gfx3d_glTexCoord(u32 val){

#if defined(__PPC__) && defined(ENABLE_PAIRED_SINGLE) && !defined(GE_MUTATE_TEXCOORD)
	{
		// Task ge-opt: both halves dequantised by one psq_l through GQR7 (s16, 2^-12; see
		// ge_setGqr) and scaled by 256: (s16)h * 2^-12 * 2^8 == (s16)h / 16.0f exactly (a 16-bit
		// integer times a power of two). ps_merge10 swaps (t, s) into st[] order. Replaces two
		// int->float conversions through the stack (~25 instructions).
		// (One asm each: the pair must not pass through a C float, which GCC may move with fmr
		// or spill with stfs, both of which drop ps1.)
		u32 w = val;
		float p;
		if (texCoordinateTransform == 0) {
			ge_texCoord0(&w);
			return;
		}
		__asm__("psq_l %0,0(%2),0,7\n\t"
		        "ps_muls0 %0,%0,%3\n\t"
		        "ps_merge10 %0,%0,%0\n\t"
		        "psq_st %0,0(%4),0,0"
		        : "=&f"(p), "=m"(currentTexCoord) : "b"(&w), "f"(256.0f), "b"(currentTexCoord.st), "m"(w));
	}
#else
	currentTexCoord.t = (s16)(val>>16);
	currentTexCoord.s = (s16)(val&0xFFFF);

	currentTexCoord.t /= 16.0f;
	currentTexCoord.s /= 16.0f;
#endif

	if (texCoordinateTransform == 1){

		lastTexCoord.s =currentTexCoord.s*mtxCurrent[3][0] + currentTexCoord.t*mtxCurrent[3][4] +
						0.0625f*mtxCurrent[3][8] + 0.0625f*mtxCurrent[3][12];
		lastTexCoord.t =currentTexCoord.s*mtxCurrent[3][1] + currentTexCoord.t*mtxCurrent[3][5] +
						0.0625f*mtxCurrent[3][9] + 0.0625f*mtxCurrent[3][13];

	}
	else if(texCoordinateTransform == 0)
	{
		lastTexCoord.s=currentTexCoord.s;
		lastTexCoord.t=currentTexCoord.t;
	}
	GFX_DELAY(1);
}

static GE_NOINLINE void gfx3d_glVertex16b(u32 v){
	if(coordind==0){
		u16coord[0] = v&0xFFFF;
		u16coord[1] = (v>>16)&0xFFFF;

		++coordind;
		return;
	}

	coordind = 0;
	ge_setVertex(u16coord[0], u16coord[1], v&0xFFFF);

	GFX_DELAY(9);
	return;
}

// Task ge-vtxpath: VTX_10 / VTX_XY / VTX_XZ / VTX_YZ / VTX_DIFF (0x24..0x28) in one handler,
// called straight from gfx3d_execute3D()'s loop (and from gfx3d_execute()): conditional
// branches instead of the jump table plus a per-command wrapper (MKDS: ~4600 of its ~8600
// vertices a frame are VTX_XY/XZ/YZ/DIFF). Task ge-lanevtx: inline; the new position goes to
// ge_setVertex in registers.
static FORCEINLINE void ge_vtxCmd(u8 cmd, u32 v){
	u32 x, y, z;
	if (cmd == 0x28) {
		// VTX_DIFF
		//coord[0]              += float10RelTable[v&1023];
		//coord[1]              += float10RelTable[(v>>10)&1023];
		//coord[2]              += float10RelTable[(v>>20)&1023];
		x = (u16)(u16coord[0] + (u16)(((s16)((v&1023)<<6))>>6));
		y = (u16)(u16coord[1] + (u16)(((s16)(((v>>10)&1023)<<6))>>6));
		z = (u16)(u16coord[2] + (u16)(((s16)(((v>>20)&1023)<<6))>>6));
	} else if (cmd == 0x25) {
		// VTX_XY
		x = v&0xFFFF; y = (v>>16)&0xFFFF; z = u16coord[2];
	} else if (cmd == 0x26) {
		// VTX_XZ
		x = v&0xFFFF; y = u16coord[1]; z = (v>>16)&0xFFFF;
	} else if (cmd == 0x27) {
		// VTX_YZ
		x = u16coord[0]; y = v&0xFFFF; z = (v>>16)&0xFFFF;
	} else {
		// VTX_10
		x = (u16)((v&1023)<<6);
		y = (u16)(((v>>10)&1023)<<6);
		z = (u16)(((v>>20)&1023)<<6);
	}
	ge_setVertex(x, y, z);
	GFX_DELAY(8);
}

static void gfx3d_glPolygonAttrib (u32 val){
	if(inBegin) {
		//PROGINFO("Set polyattr in the middle of a begin/end pair.\n  (This won't be activated until the next begin)\n");
		//TODO - we need some some similar checking for teximageparam etc.
	}
	polyAttrPending = val;
	GFX_DELAY(1);
}

#ifdef GE_LANE
// Task ge-lane: whether a BEGIN_VTXS with the current POLYGON_ATTR / TEXIMAGE_PARAM / VIEWPORT
// is a lane run (see the stream lane section), and opening it.
static FORCEINLINE bool ge_laneAttrOk(){
	const u32 a = polyAttr, fmt = (textureFormat >> 26) & 7;
	if (((a >> 16) & 0x1F) != 31 || ((a >> 4) & 3) != 0 || (a & (1 << 14)) || viewport != 0xBFFF0000u) return false;
	if (fmt != 1 && fmt != 6) return true;
	const u32 key = textureFormat & 0x3FF0FFFF;   // (a late run: see gxDs3dLateDraw)
	return g_gxDs3dSolidLane && g_gxDs3dSolidTex[gfx3d_solidSlot(key)] == key;
}
static void ge_laneBegin(){
	if (s_laneRun) { ge_laneSync(); ge_laneShade(); }
	s_laneRun = false;
	GeLane &L = *s_lane;
	if (!L.armed || L.nr >= GE_LANE_RCAP || L.nv >= GE_LANE_VCAP || !gxRenderModeIsFast() || !ge_laneAttrOk()) return;
	if (s_ringW + 64 > s_ringLim && !ge_ringGrow(0, 64)) return;
#if GE_LANE_TESTMAT == 2
	if (L.nr && (L.nr % 5) == 0) ge_laneMaterialize(listTwiddle, true);
#endif
	GeLaneKey &k = L.key[L.nr];
#ifdef GE_ZEROFRESH
	if (!(L.nr & 1)) ge_dcbz((char *)&k);   // (Task polyrec: a fresh key line, no fill; its second key is not written yet)
#endif
	GeLaneRun &r = L.run[L.nr++];
#ifdef GE_ZEROFRESH
	ge_dcbz((char *)&r);
#endif
	r.polyAttr = polyAttr; r.texParam = textureFormat; r.texPalette = texturePalette;
	k.polyAttr = polyAttr & ~0xC0u; k.texParam = textureFormat; k.texPalette = texturePalette;   // (Task polyrec)
	k.slotLo = 0xFFFF; k.slotHi = 0;
	r.v0 = (u16)s_ringW;   // (fields left out are 0)
	r.ins = polylist->count; r.vstart = vertlist->count;
	r.slotLo = 0xFFFF;
	r.fmt = (u8)vtxFormat;
#ifndef GE_ZEROFRESH
	r.nv = r.npolys = r.slotHi = 0; r.ended = false; r.shade = 0;
#endif
	s_laneCur = &r;
	s_laneKeyCur = &k;
	s_laneRun = true;
	ge_laneSetEnd();
	// (a run's slots are contiguous: a fresh one unless the current one is the pool's newest)
	if (s_laneSlot != polylist->mtxCount - 1) s_laneMtxDirty = true;
}
// TEXIMAGE_PARAM / PLTT_BASE / VIEWPORT inside a lane run's BEGIN / END: the polygons recorded
// so far keep the old value. Between two separate triangles or quads the run ends and the next one
// starts as a BEGIN_VTXS would (Bowser's Inside Story draws a whole tile map in one BEGIN / END, a
// texture per quad); inside a polygon or a strip the list is materialized now. Before any vertex, the
// run is decided again with the new value. (After END_VTXS nothing of the run is drawn with it; a
// vertex there materializes.)
#ifndef GE_MUTATE_NORUNSPLIT
static inline bool ge_laneCanSplit(){ return s_laneCur->fmt < 2 && s_laneCur->nv % (s_laneCur->fmt + 3u) == 0; }
#else
static inline bool ge_laneCanSplit(){ return s_laneCur->nv == 0; }
#endif
#define GE_LANE_PRECHANGE(changed) do { if (s_laneRun && inBegin && (changed) && s_laneCur->nv && !ge_laneCanSplit()) { \
	ge_laneMaterialize(listTwiddle, true); GE_LANE_STAT(2); } } while (0)
#define GE_LANE_POSTCHANGE(changed) do { if (s_laneRun && inBegin && (changed)) { \
	if (s_laneCur->nv) s_laneCur->ended = true; else --s_lane->nr; \
	ge_laneBegin(); } } while (0)
#ifdef GE_LANESTATS
#define GE_LANE_STAT(k) (++s_lsMat[k])
#else
#define GE_LANE_STAT(k) do {} while (0)
#endif
#else
#define GE_LANE_PRECHANGE(changed) do {} while (0)
#define GE_LANE_POSTCHANGE(changed) do {} while (0)
#endif

static void gfx3d_glTexImage(u32 val){
	const bool changed = val != textureFormat;
	GE_LANE_PRECHANGE(changed);
	textureFormat = val;
	gfx3d_glTexImage_cache();
	GE_LANE_POSTCHANGE(changed);
	GFX_DELAY(1);
}

static void gfx3d_glTexPalette(u32 val){
	const bool changed = val != texturePalette;
	GE_LANE_PRECHANGE(changed);
	texturePalette = val;
	GE_LANE_POSTCHANGE(changed);
	GFX_DELAY(1);
}

/*
	0-4   Diffuse Reflection Red
	5-9   Diffuse Reflection Green
	10-14 Diffuse Reflection Blue
	15    Set Vertex Color (0=No, 1=Set Diffuse Reflection Color as Vertex Color)
	16-20 Ambient Reflection Red
	21-25 Ambient Reflection Green
	26-30 Ambient Reflection Blue
*/
static GE_NOINLINE void gfx3d_glMaterial0(u32 val){
	gfx3d_normEpochBump();
	gfx3d_lightProductsDirty();
	dsDiffuse = val&0xFFFF;
	dsAmbient = val>>16;

	if (BIT15(val)){
		colorRGB[0] = (val)&0x1F;
		colorRGB[1] = (val>>5)&0x1F;
		colorRGB[2] = (val>>10)&0x1F;
	}
	GFX_DELAY(4);
}

static GE_NOINLINE void gfx3d_glMaterial1(u32 val){
	gfx3d_normEpochBump();
	gfx3d_lightProductsDirty();
	dsSpecular = val&0xFFFF;
	dsEmission = val>>16;
	GFX_DELAY(4);
}

/*
	0-9   Directional Vector's X component (1bit sign + 9bit fractional part)
	10-19 Directional Vector's Y component (1bit sign + 9bit fractional part)
	20-29 Directional Vector's Z component (1bit sign + 9bit fractional part)
	30-31 Light Number                     (0..3)
*/
static GE_NOINLINE void gfx3d_glLightDirection (u32 v){
	gfx3d_normEpochBump();
	int index = v>>30;

	lightDirection[index] = v;
	gfx3d_glLightDirection_cache(index);
	GFX_DELAY(6);
}

static GE_NOINLINE void gfx3d_glLightColor (u32 v){
	gfx3d_normEpochBump();
	gfx3d_lightProductsDirty();
	int index = v>>30;
	lightColor[index] = v;
	GFX_DELAY(1);
}

static GE_NOINLINE void gfx3d_glShininess (u32 val){
	gfx3d_normEpochBump();
	const float t[4] = { (val & 0xFF) / 256.0f, ((val >> 8) & 0xFF) / 256.0f,
	                     ((val >> 16) & 0xFF) / 256.0f, ((val >> 24) & 0xFF) / 256.0f };
	if (memcmp(&shininessTable[shininessInd], t, sizeof(t)) != 0) ++s_shinGen;   // see gfx3d_normSig
	memcpy(&shininessTable[shininessInd], t, sizeof(t));
	shininessInd += 4;

	if (shininessInd < 128) return;
	shininessInd = 0;
	GFX_DELAY(32);
	return;
}

static GE_NOINLINE void gfx3d_glBegin(u32 v){
	inBegin = TRUE;
	vtxFormat = v&0x03;
	triStripToggle = 0;
	tempVertInfo.count = 0;
	tempVertInfo.first = true;
#ifndef DSA_GXGEOM_NOCLIPCODES
	s_vtxCodeOk = true;   // every slot is rewritten before a polygon uses it
#endif
	polyAttr = polyAttrPending;
	gfx3d_glPolygonAttrib_cache();
#ifdef GE_LANE
	ge_laneBegin();
#endif
	GFX_DELAY(1);
}

static GE_NOINLINE void gfx3d_glEnd(){
	inBegin = FALSE;
	tempVertInfo.count = 0;
#ifdef GE_LANE
	if (s_laneRun) { ge_laneSync(); s_laneCur->ended = true; }   // (open until the next BEGIN: see ge_laneVertex)
#endif
#ifndef DSA_GXGEOM_NOCLIPCODES
	s_vtxCodeOk = true;
#endif
	GFX_DELAY(1);
}

// swap buffers - skipped

static GE_NOINLINE void gfx3d_glViewPort(u32 v){
	const bool changed = v != viewport;
	GE_LANE_PRECHANGE(changed);
	viewport = v;
	GE_LANE_POSTCHANGE(changed);
	GFX_DELAY(1);
}

static GE_NOINLINE void gfx3d_glBoxTest(u32 v){
	MMU_new.gxstat.tr = 0;		// clear boxtest bit
	MMU_new.gxstat.tb = 1;		// busy

	BTcoords[BTind++] = v & 0xFFFF;
	BTcoords[BTind++] = v >> 16;

	if (BTind < 5) return;
	BTind = 0;
	
	MMU_new.gxstat.tb = 0;		// clear busy
	GFX_DELAY(103);

	//(crafted to be clear, not fast.)

	//nanostray title, ff4, ice age 3 depend on this and work
	//garfields nightmare and strawberry shortcake DO DEPEND on the overflow behavior.

	u16 ux = BTcoords[0];
	u16 uy = BTcoords[1];
	u16 uz = BTcoords[2];
	u16 uw = BTcoords[3];
	u16 uh = BTcoords[4];
	u16 ud = BTcoords[5];

	//craft the coords by adding extents to startpoint
	float x = ge_f16(ux);
	float y = ge_f16(uy);
	float z = ge_f16(uz);
	float xw = ge_f16((ux+uw)&0xFFFF); //&0xFFFF not necessary for u16+u16 addition but added for emphasis
	float yh = ge_f16((uy+uh)&0xFFFF);
	float zd = ge_f16((uz+ud)&0xFFFF);

	//eight corners of cube
	VERT verts[8];
	verts[0].set_coord(x,y,z,1);
	verts[1].set_coord(xw,y,z,1);
	verts[2].set_coord(xw,yh,z,1);
	verts[3].set_coord(x,yh,z,1);
	verts[4].set_coord(x,y,zd,1);
	verts[5].set_coord(xw,y,zd,1);
	verts[6].set_coord(xw,yh,zd,1);
	verts[7].set_coord(x,yh,zd,1);

	//craft the faces of the box (clockwise)
	POLY polys[6];
	polys[0].setVertIndexes(7,6,5,4); //near
	polys[1].setVertIndexes(0,1,2,3); //far
	polys[2].setVertIndexes(0,3,7,4); //left
	polys[3].setVertIndexes(6,2,1,5); //right
	polys[4].setVertIndexes(3,2,6,7); //top
	polys[5].setVertIndexes(0,4,5,1); //bottom

	//setup the clipper
	GFX3D_Clipper::TClippedPoly tempClippedPoly;
	boxtestClipper.clippedPolys = &tempClippedPoly;
	boxtestClipper.reset();

	////-----------------------------
	////awesome hack:
	////emit the box as geometry for testing
	//for(int i=0;i<6;i++)
	//{
	//	POLY* poly = &polys[i];
	//	VERT* vertTable[4] = {
	//		&verts[poly->vertIndexes[0]],
	//		&verts[poly->vertIndexes[1]],
	//		&verts[poly->vertIndexes[2]],
	//		&verts[poly->vertIndexes[3]]
	//	};

	//	gfx3d_glBegin(1);
	//	for(int i=0;i<4;i++) {
	//		coord[0] = vertTable[i]->x;
	//		coord[1] = vertTable[i]->y;
	//		coord[2] = vertTable[i]->z;
	//		SetVertex();
	//	}
	//	gfx3d_glEnd();
	//}
	////---------------------

	//transform all coords
	for(int i=0;i<8;i++) {
		//MatrixMultVec4x4_M2(mtxCurrent[0], verts[i].coord);
		MatrixMultVec4x4(mtxCurrent[1],verts[i].coord);
		MatrixMultVec4x4(mtxCurrent[0],verts[i].coord);
	}

	//clip each poly
	for(int i=0;i<6;i++){
		POLY* poly = &polys[i];
		VERT* vertTable[4] = {
			&verts[poly->vertIndexes[0]],
			&verts[poly->vertIndexes[1]],
			&verts[poly->vertIndexes[2]],
			&verts[poly->vertIndexes[3]]
		};
		
		boxtestClipper.clipPoly(poly,vertTable);
		
		//if any portion of this poly was retained, then the test passes.
		if(boxtestClipper.clippedPolyCounter>0) {
			//printf("%06d PASS %d\n",boxcounter,gxFIFO.size);
			MMU_new.gxstat.tr = 1;
			break;
		}
	}

	if(MMU_new.gxstat.tr == 0){
		//printf("%06d FAIL %d\n",boxcounter,gxFIFO.size);
	}
	
	return;
}

static GE_NOINLINE void gfx3d_glPosTest(u32 v){
	//this is apparently tested by transformers decepticons and ultimate spiderman

	//printf("POSTEST\n");
	MMU_new.gxstat.tb = 1;

	PTcoords[PTind++] = ge_f16(v & 0xFFFF);
	PTcoords[PTind++] = ge_f16(v >> 16);

	if (PTind < 3) return;
	PTind = 0;
	
	PTcoords[3] = 1.0f;
	
	MatrixMultVec4x4(mtxCurrent[1], PTcoords);
	MatrixMultVec4x4(mtxCurrent[0], PTcoords);

	MMU_new.gxstat.tb = 0;
	
	GFX_DELAY(9);

	return;
}

static GE_NOINLINE void gfx3d_glVecTest(u32 v){
	//printf("vectest\n");
	GFX_DELAY(5);

	CACHE_ALIGN float normal[4] = { normalTable[v&1023],
									normalTable[(v>>10)&1023],
									normalTable[(v>>20)&1023],
									1};
	MatrixMultVec3x3(mtxCurrent[2], normal);	// a direction: no translation
	
	// The result is 1.0.12 fixed point (the hardware's arithmetic shift: floor, not truncation toward zero).
	// Out of range it wraps, not clamps: low 16 bits, with bit 12 copied up to bit 15 when set (as melonDS).
	auto vt16 = [](float f) -> s16 {
		const s16 r = (s16)(s32)floorf(f * 4096.0f);
		return (r & 0x1000) ? (s16)(r | 0xF000) : r;
	};
	s16 x = vt16(normal[0]);
	s16 y = vt16(normal[1]);
	s16 z = vt16(normal[2]);

	MMU_new.gxstat.tb = 0;		// clear busy
	T1WriteWord(MMU.MMU_MEM[0][0x40], 0x630, x);
	T1WriteWord(MMU.MMU_MEM[0][0x40], 0x632, y);
	T1WriteWord(MMU.MMU_MEM[0][0x40], 0x634, z);

}
//================================================================================= Geometry Engine
//================================================================================= (end)
//=================================================================================

void VIEWPORT::decode(u32 v){
	x = (v&0xFF);
	y = std::min(191,(int)(((v>>8)&0xFF)));
	width = (((v>>16)&0xFF)+1)-(v&0xFF);
	height = ((v>>24)+1)-((v>>8)&0xFF);
}

void gfx3d_glClearColor(u32 v){
	gfx3d.clearColor = v;
}

void gfx3d_glFogColor(u32 v){
	gfx3d.fogColor = v;
}

void gfx3d_glFogOffset (u32 v){
	gfx3d.fogOffset = (v&0x7fff);
}

void gfx3d_glClearDepth(u32 v){
	v &= 0x7FFF;
	gfx3d.clearDepth = gfx3d_extendDepth_15_to_24(v);
}

// Ignored for now
void gfx3d_glSwapScreen(u32 screen){
}

int gfx3d_GetNumPolys(){
#ifdef GE_LANE
	ge_laneSync();
#endif
	//so is this in the currently-displayed or currently-built list?
	// (Task ge-reject: with the polygons GxFast did not store, as the other modes count them)
	return (polylists[listTwiddle]->count + polylists[listTwiddle]->dropped);
}

int gfx3d_GetNumVertex(){
#ifdef GE_LANE
	ge_laneSync();
#endif
	//so is this in the currently-displayed or currently-built list?
	return (vertlists[listTwiddle]->count);
}

void gfx3d_UpdateToonTable(u8 offset, u16 val){
	gfx3d.u16ToonTable[offset] =  val;
}

void gfx3d_UpdateToonTable(u8 offset, u32 val){
	//C.O.P. sets toon table via this method
	gfx3d.u16ToonTable[offset] = val & 0xFFFF;
	gfx3d.u16ToonTable[offset+1] = val >> 16;
}

s32 gfx3d_GetClipMatrix (u32 index){

	float val = MatrixGetMultipliedIndex (index, mtxCurrent[0], mtxCurrent[1]);
	val *= (1<<12);

	return (s32)val;
}

s32 gfx3d_GetDirectionalMatrix (u32 index){
	// Are we assuming that it's a 3x3 matrix?
	
	int _index = (((index / 3) * 4) + (index % 3));
	return (s32)(mtxCurrent[2][_index]*(1<<12));
}

void gfx3d_glAlphaFunc(u32 v){
	gfx3d.alphaTestRef = v&31;
}

unsigned int gfx3d_glGetPosRes(u32 index){
	return (u32)(PTcoords[index] * 4096.0f);
}


//#define _3D_LOG_EXEC
static void gfx3d_execute(u8 cmd, u32 param){
	//printf("*** gxFIFO: exec 0x%02X, size %03i\n", cmd, gxFIFO.size);
#ifdef _3D_LOG_EXEC
	u32 gxstat2 = T1ReadLong(MMU.MMU_MEM[ARMCPU_ARM9][0x40], 0x600);
#endif

	// Task gespeed: MTX_POP .. MTX_TRANS may change mtxCurrent[0]/[1] (see s_polyMtx).
	// Task gelight: and, in matrix modes 1 and 2, the directional matrix (see s_normEpoch).
	// (Task gedma: done in those commands' own cases below rather than as a range test on every command.)
#ifdef DSA_GXGEOM_POLYSTATS
	++g_gePs[0];
	if (cmd == 0x21) ++g_gePs[2];
	if (cmd >= 0x10 && cmd <= 0x1C) ++g_gePs[4];
	if (cmd >= 0x18 && cmd <= 0x1C) ++g_gePs[5];
	if (cmd == 0x40) ++g_gePs[6];
#endif
#ifdef GE_LANE
#define GE_LANE_MTXDIRTY() (s_laneMtxDirty = true)   // Task ge-lane: the next lane vertex takes a new slot
#else
#define GE_LANE_MTXDIRTY() ((void)0)
#endif
#ifndef GE_MUTATE_NRMEPOCH
#define GE_MTX_CMD() do { s_polyMtxDirty = true; if (mode != 3) { ++s_mtxEpoch; GE_LANE_MTXDIRTY(); } if (mode - 1 <= 1u) { s_dirMtxCheck = true; s_mtxIsEntry = -1; } } while (0)
#else
#define GE_MTX_CMD() do { s_polyMtxDirty = true; if (mode != 3) { ++s_mtxEpoch; GE_LANE_MTXDIRTY(); } if (mode - 1 <= 1u) { s_dirMtxCheck = true; s_mtxIsEntry = -1; gfx3d_normEpochBump(); } } while (0)
#endif

	switch (cmd)
	{
		case 0x10:		// MTX_MODE - Set Matrix Mode (W)
			gfx3d_glMatrixMode(param);
		break;
		case 0x11:		// MTX_PUSH - Push Current Matrix on Stack (W)
			gfx3d_glPushMatrix();
		break;
		case 0x12:		// MTX_POP - Pop Current Matrix from Stack (W)
			GE_MTX_CMD();
			gfx3d_glPopMatrix(param);
		break;
		case 0x13:		// MTX_STORE - Store Current Matrix on Stack (W)
			GE_MTX_CMD();
			gfx3d_glStoreMatrix(param);
		break;
		case 0x14:		// MTX_RESTORE - Restore Current Matrix from Stack (W)
#ifndef GE_MUTATE_RESTOREALWAYS
			if (mode - 1 <= 1u && (int)(param & 31) == s_mtxIsEntry) {
				if (s_mtxIsEntry == 31) MMU_new.gxstat.se = 1;
				GFX_DELAY(36);
				break;
			}
#endif
			GE_MTX_CMD();
			gfx3d_glRestoreMatrix(param);
		break;
		case 0x15:		// MTX_IDENTITY - Load Unit Matrix to Current Matrix (W)
			GE_MTX_CMD();
			gfx3d_glLoadIdentity();
		break;
		case 0x16:		// MTX_LOAD_4x4 - Load 4x4 Matrix to Current Matrix (W)
			GE_MTX_CMD();
			gfx3d_glLoadMatrix4x4(param);
		break;
		case 0x17:		// MTX_LOAD_4x3 - Load 4x3 Matrix to Current Matrix (W)
			GE_MTX_CMD();
			gfx3d_glLoadMatrix4x3(param);
		break;
		case 0x18:		// MTX_MULT_4x4 - Multiply Current Matrix by 4x4 Matrix (W)
			GE_MTX_CMD();
			gfx3d_glMultMatrix4x4(param);
		break;
		case 0x19:		// MTX_MULT_4x3 - Multiply Current Matrix by 4x3 Matrix (W)
			GE_MTX_CMD();
			gfx3d_glMultMatrix4x3(param);
		break;
		case 0x1A:		// MTX_MULT_3x3 - Multiply Current Matrix by 3x3 Matrix (W)
			GE_MTX_CMD();
			gfx3d_glMultMatrix3x3(param);
		break;
		case 0x1B:		// MTX_SCALE - Multiply Current Matrix by Scale Matrix (W)
			GE_MTX_CMD();
			gfx3d_glScale(param);
		break;
		case 0x1C:		// MTX_TRANS - Mult. Curr. Matrix by Translation Matrix (W)
			GE_MTX_CMD();
			gfx3d_glTranslate(param);
		break;
		case 0x20:		// COLOR - Directly Set Vertex Color (W)
			gfx3d_glColor3b(param);
		break;
		case 0x21:		// NORMAL - Set Normal Vector (W)
			gfx3d_glNormal(param);
		break;
		case 0x22:		// TEXCOORD - Set Texture Coordinates (W)
			gfx3d_glTexCoord(param);
		break;
		case 0x23:		// VTX_16 - Set Vertex XYZ Coordinates (W)
			gfx3d_glVertex16b(param);
		break;
		case 0x24:		// VTX_10 - Set Vertex XYZ Coordinates (W)
		case 0x25:		// VTX_XY - Set Vertex XY Coordinates (W)
		case 0x26:		// VTX_XZ - Set Vertex XZ Coordinates (W)
		case 0x27:		// VTX_YZ - Set Vertex YZ Coordinates (W)
		case 0x28:		// VTX_DIFF - Set Relative Vertex Coordinates (W)
			ge_vtxCmd(cmd, param);
		break;
		case 0x29:		// POLYGON_ATTR - Set Polygon Attributes (W)
			gfx3d_glPolygonAttrib(param);
		break;
		case 0x2A:		// TEXIMAGE_PARAM - Set Texture Parameters (W)
			gfx3d_glTexImage(param);
		break;
		case 0x2B:		// PLTT_BASE - Set Texture Palette Base Address (W)
			gfx3d_glTexPalette(param);
		break;
		case 0x30:		// DIF_AMB - MaterialColor0 - Diffuse/Ambient Reflect. (W)
			gfx3d_glMaterial0(param);
		break;
		case 0x31:		// SPE_EMI - MaterialColor1 - Specular Ref. & Emission (W)
			gfx3d_glMaterial1(param);
		break;
		case 0x32:		// LIGHT_VECTOR - Set Light's Directional Vector (W)
			gfx3d_glLightDirection(param);
		break;
		case 0x33:		// LIGHT_COLOR - Set Light Color (W)
			gfx3d_glLightColor(param);
		break;
		case 0x34:		// SHININESS - Specular Reflection Shininess Table (W)
			gfx3d_glShininess(param);
		break;
		case 0x40:		// BEGIN_VTXS - Start of Vertex List (W)
			gfx3d_glBegin(param);
		break;
		case 0x41:		// END_VTXS - End of Vertex List (W)
			gfx3d_glEnd();
		break;
		case 0x50:		// SWAP_BUFFERS - Swap Rendering Engine Buffer (W)
			gfx3d_glFlush(param);
		break;
		case 0x60:		// VIEWPORT - Set Viewport (W)
			gfx3d_glViewPort(param);
		break;
		case 0x70:		// BOX_TEST - Test if Cuboid Sits inside View Volume (W)
			gfx3d_glBoxTest(param);
		break;
		case 0x71:		// POS_TEST - Set Position Coordinates for Test (W)
			gfx3d_glPosTest(param);
		break;
		case 0x72:		// VEC_TEST - Set Directional Vector for Test (W)
			gfx3d_glVecTest(param);
		break;
		default:
			//INFO("Unknown execute FIFO 3D command 0x%02X with param 0x%08X\n", cmd, param);
		break;
	}
}

#if defined(GE_LANE) && defined(GE_TEXCOORD0_INLINE) && !defined(GE_MUTATE_NRMHASH)
#define GE_LANEFAST 1
// The vertex commands of an open lane run (COLOR, NORMAL, TEXCOORD, VTX_*: four of five GXFIFO
// entries), n entries at most from ring index head: the same results as the handlers one by one, with
// the position, colour and write pointer in registers for the whole batch. The position is kept as
// GeLaneVtx's two words (x:y, z:slot), a texcoord goes straight into the vertex being built. Returns
// the entries done; it stops before anything it does not handle: another command, half a VTX_16, no
// more room or POLYMTX pool (gfx3d_execute3D()'s loop takes that entry). The caller has checked
// that the run is open inside BEGIN / END, coordind == 0 and texCoordinateTransform == TM (0, 1).
// The command byte after the batch is a stop mark meanwhile, so the loop needs no count. An END_VTXS
// is taken too, and a BEGIN_VTXS right behind it when that opens a lane run again.
static FORCEINLINE void ge_laneTook(int k, u32 slot){
	GeLaneRun &r = *s_laneCur;
	s_ringW += k;
	s_lane->nv += k; r.nv += k;
	if (r.slotLo > r.slotHi) r.slotLo = (u16)slot;   // (one slot per call: a matrix command ends it)
	r.slotHi = (u16)slot;
}
template<bool TM> static GE_NOINLINE __attribute__((optimize("no-jump-tables"))) u32 ge_laneFast(u32 head, u32 n){
	if (n > HACK_GXIFO_SIZE - 1 - head) n = HACK_GXIFO_SIZE - 1 - head;
	const u8 *const c0 = gxFIFO.cmd + head, *cp = c0;
	const u32 *pp = gxFIFO.param + head;
	const u8 stop = c0[n];
	gxFIFO.cmd[head + n] = 0xFF;
	GeLaneVtx *v0 = s_ring + s_ringW, *v = v0;
	const GeLaneVtx *vg = v0 + (8 - (s_ringW & 7));   // the claimed group ends here
	const GeLaneVtx *ve = s_ring + s_laneEnd, *vs = s_laneMtxDirty ? v0 : ve;   // no more room, or a slot to take first
	u32 w0 = ((u32)u16coord[0] << 16) | u16coord[1], w1 = ((u32)u16coord[2] << 16) | (u16)s_laneSlot;
	u32 rgb, col;
	memcpy(&rgb, colorRGB, 4);
	col = ge_rgba8(rgb);
	const float *st = lastTexCoord.st;
	const u32 *tp = NULL;           // the last TEXCOORD parameter
	const u32 kE = 0x9E3779B1u;     // (gfx3d_normEntry's constants; the ones the loop uses stay in registers)
	u32 kV = 0x85EBCA6Bu;
	const GfxNormalCacheEntry *nc = s_normCache;
	float k256 = 256.0f;
	__asm__("" : "+r"(kV), "+b"(nc), "+f"(k256));
	u32 ek = s_normEpoch * kE, tag = gfx3d_normTag();
	if (s_dirMtxCheck || s_normDirty) tag = ~0u;    // (no entry's: the first NORMAL looks the state up)
	u32 c = *cp;
	for (;;) {
		if (c == 0x22) {
			tp = pp++;
			st = &v->s;
			// (as ge_texCoord0 / gfx3d_glTexCoord: the same operations on both halves at once)
			if (!TM) {
				float t;
				__asm__("psq_l %0,0(%2),0,7\n\t"
				        "ps_muls0 %0,%0,%3\n\t"
				        "ps_merge10 %0,%0,%0\n\t"
				        "psq_st %0,0(%4),0,0"
				        : "=&f"(t), "=m"(*(float (*)[2])&v->s) : "b"(tp), "f"(k256), "b"(&v->s), "m"(*tp));
			} else {
				float t, a, m;
				const float *const M = mtxCurrent[3];
				__asm__("psq_l %0,0(%4),0,7\n\t"
				        "ps_muls0 %0,%0,%5\n\t"
				        "psq_l %1,16(%8),0,0\n\t"
				        "ps_merge10 %0,%0,%0\n\t"
				        "psq_l %2,0(%8),0,0\n\t"
				        "ps_muls1 %1,%1,%0\n\t"
				        "ps_madds0 %1,%2,%0,%1\n\t"
				        "psq_l %2,32(%8),0,0\n\t"
				        "psq_l %0,48(%8),0,0\n\t"
				        "ps_madds0 %1,%2,%6,%1\n\t"
				        "ps_madds0 %1,%0,%6,%1\n\t"
				        "psq_st %1,0(%7),0,0"
				        : "=&f"(t), "=&f"(a), "=&f"(m), "=m"(*(float (*)[2])&v->s)
				        : "b"(tp), "f"(k256), "f"(0.0625f), "b"(&v->s), "b"(M), "m"(*tp), "m"(*(const float (*)[16])M));
			}
			c = *++cp;
		}
		if (c == 0x21) {
			const u32 nrm = *pp++;
			const GfxNormalCacheEntry *e = nc + (((nrm ^ ek) * kV) >> (32 - GFX_NORMAL_CACHE_BITS));
			if (__builtin_expect(e->key != nrm || e->tag != tag, 0)) {
				gfx3d_glNormal(nrm);   // (leaves the state looked up and its entry filled)
				ek = s_normEpoch * kE; tag = gfx3d_normTag();
				e = nc + (((nrm ^ ek) * kV) >> (32 - GFX_NORMAL_CACHE_BITS));
			}
			memcpy(&rgb, e->rgb, 4);
			col = e->rgba;
			c = *++cp;
		}
		if (c - 0x23u > 5u) {
			if (c - 0x21u <= 1u) continue;
			if (c == 0x41) {
				if (v != v0) { ge_laneTook((int)(v - v0), w1); v0 = v; }
				if (st != lastTexCoord.st) { const float a = st[0], b = st[1]; lastTexCoord.s = a; lastTexCoord.t = b; st = lastTexCoord.st; }
				gfx3d_glEnd();
				++pp;
				if (*++cp != 0x40) break;
				gfx3d_glBegin(*pp++);
				c = *++cp;
				if (!s_laneRun) break;
				ve = s_ring + s_laneEnd;
				if (s_ring + s_ringW != v) break;   // (moved to the ring's start)
				vs = s_laneMtxDirty ? v0 : ve;
				if (tag != ~0u) tag = gfx3d_normTag();   // (BEGIN takes over a pending POLYGON_ATTR: the lights)
				w1 = (w1 & 0xFFFF0000u) | (u16)s_laneSlot;
				continue;
			}
			if (c != 0x20) break;
			const u32 p = *pp++;
			rgb = ((p & 0x1F) << 24) | (((p >> 5) & 0x1F) << 16) | (((p >> 10) & 0x1F) << 8) | (rgb & 0xFF);   // (colorRGB[3] is in the savestate)
			col = ge_rgba8(rgb);
			c = *++cp;
			continue;
		}
		if (v >= vs) {
			if (v >= ve || !s_laneMtxDirty || !ge_laneSlotNew()) break;
			vs = ve;
			w1 = (w1 & 0xFFFF0000u) | (u16)s_laneSlot;
		}
		const u32 p = *pp;
		if (c == 0x23) {
			if (cp[1] != 0x23) break;
			w0 = (p << 16) | (p >> 16);
			w1 = (pp[1] << 16) | (w1 & 0xFFFF);
			++cp; ++pp;
		} else if (c == 0x24) {
			w0 = (p << 22) | ((p >> 4) & 0xFFC0);
			w1 = ((p >> 20) << 22) | (w1 & 0xFFFF);
		} else if (c == 0x25) {
			w0 = (p << 16) | (p >> 16);
		} else if (c == 0x26) {
			w0 = (p << 16) | (w0 & 0xFFFF);
			w1 = (p & 0xFFFF0000u) | (w1 & 0xFFFF);
		} else if (c == 0x27) {
			w0 = (w0 & 0xFFFF0000u) | (p & 0xFFFF);
			w1 = (p & 0xFFFF0000u) | (w1 & 0xFFFF);
		} else {
			// VTX_DIFF: three signed 10-bit steps
			const u32 y = w0 + (u32)((s32)(p << 12) >> 22);
			w0 = (w0 & 0xFFFF0000u) + ((u32)((s32)(p << 22) >> 22) << 16);
			w0 = (w0 & 0xFFFF0000u) | (y & 0xFFFF);
			w1 += (u32)((s32)(p << 2) >> 22) << 16;
		}
		++pp;
		u32 *const o = (u32 *)v;
		o[0] = w0; o[1] = w1; o[2] = col;
		if (st != &v->s) { const u32 *const q = (const u32 *)st; const u32 a = q[0], b = q[1]; o[3] = a; o[4] = b; }
		if (++v == vg) {   // (before a TEXCOORD writes into the next group)
			const int w = (int)(v - s_ring);
			ge_ringStore(w);
			ge_ringClaim();
			vg = v + 8;
		}
		c = *++cp;
	}
	gxFIFO.cmd[head + n] = stop;
	if (v != v0) ge_laneTook((int)(v - v0), w1);
	u16coord[0] = (u16)(w0 >> 16); u16coord[1] = (u16)w0; u16coord[2] = (u16)(w1 >> 16);
	memcpy(colorRGB, &rgb, 4);
	if (st != lastTexCoord.st) { const float a = st[0], b = st[1]; lastTexCoord.s = a; lastTexCoord.t = b; }
	if (tp) {
		if (!TM) currentTexCoord = lastTexCoord;
		else { currentTexCoord.t = (s16)(*tp >> 16) / 16.0f; currentTexCoord.s = (s16)*tp / 16.0f; }
	}
	return (u32)(cp - c0);
}
#endif

// Task ge-opt: a whole matrix command (MTX_LOAD_4x4 .. MTX_TRANS) whose parameter words are all
// in this batch, in one call: SM64DS's stage sends ~3300 matrix words a frame (~150 MULT_3x3,
// ~85 LOAD_4x3, ~70 MULT_4x3, ~120 SCALE), each of which used to take a dispatch, the
// GE_MTX_CMD() and the handler's index bookkeeping. Here words 0..n-2 get what gfx3d_execute()
// does for them (GE_MTX_CMD(), then the handler's store into its index slot, which is all a
// non-final word does), the index is set to the last slot, and the last word goes through
// gfx3d_execute() itself (store + the multiply / conversion tail). Only from index 0, with all
// n entries carrying the same command byte and no ring wrap; otherwise 0 (word by word).
// -DGE_MUTATE_MTXBATCH: always word by word.
#ifndef GE_MUTATE_MTXBATCH
static GE_NOINLINE u32 ge_mtxRun(u8 cmd, u32 p0, u32 head, u32 avail){
	static const u8 k16[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
	static const u8 k12[12] = { 0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14 };   // 4x3 and 3x3 (first 9)
	const u8 *idx;
	u32 n;
	float *dst;
	bool fix = false;   // SCALE / TRANS store fix2float(v), the rest (float)(s32)v
	switch (cmd) {
		case 0x16: if (ML4x4ind) return 0; idx = k16; n = 16; dst = mtxCurrent[mode]; break;
		case 0x17: if (ML4x3ind) return 0; idx = k12; n = 12; dst = mtxCurrent[mode]; break;
		case 0x18: if (MM4x4ind) return 0; idx = k16; n = 16; dst = mtxTemporal; break;
		case 0x19: if (MM4x3ind) return 0; idx = k12; n = 12; dst = mtxTemporal; break;
		case 0x1A: if (MM3x3ind) return 0; idx = k12; n = 9; dst = mtxTemporal; break;
		case 0x1B: if (scaleind) return 0; idx = k16; n = 3; dst = scale; fix = true; break;
		case 0x1C: if (transind) return 0; idx = k16; n = 3; dst = trans; fix = true; break;
		default: return 0;
	}
	if (avail < n || head + (n - 1) > HACK_GXIFO_SIZE) return 0;
	const u8 *const c = &gxFIFO.cmd[head];
	for (u32 k = 0; k < n - 1; k++)
		if (c[k] != cmd) return 0;
	const u32 *const p = &gxFIFO.param[head];
	GE_MTX_CMD();
	dst[idx[0]] = fix ? fix2float(p0) : (float)((s32)p0);
	for (u32 k = 1; k < n - 1; k++) {
		GE_MTX_CMD();
		dst[idx[k]] = fix ? fix2float(p[k - 1]) : (float)((s32)p[k - 1]);
	}
	const u8 last = idx[n - 1];
	switch (cmd) {
		case 0x16: ML4x4ind = last; break;
		case 0x17: ML4x3ind = last; break;
		case 0x18: MM4x4ind = last; break;
		case 0x19: MM4x3ind = last; break;
		case 0x1A: MM3x3ind = last; break;
		case 0x1B: scaleind = last; break;
		default:   transind = last; break;
	}
	gfx3d_execute(cmd, p[n - 2]);
	return n;
}
#endif

void gfx3d_execute3D(){
	PZ_SCOPE(PZ_GPU_GE);
	ge_setGqr();
	u8	cmd = 0;
	u32	param = 0;

#ifndef FLUSHMODE_HACK
	if (isSwapBuffers) return;
#endif
	RTD(if (rtdGxStall()) return;)

	//this is a SPEED HACK
	//fifo is currently emulated more accurately than it probably needs to be.
	//without this batch size the emuloop will escape way too often to run fast.
	const int HACK_FIFO_BATCH_SIZE = 64;

	// Task fifobatch: pop without the per-word FIFO event check, run it once after the
	// loop (GFX_PIPErecvNoEvents, FIFO.cpp). No CPU runs in between and the loop only
	// shrinks the FIFO, so the half/empty IRQ and GXFIFO-DMA trigger come out the same.
	// Task gedma: the pops are done here on a local head with the count known up front (the
	// handlers never touch the FIFO, so nothing changes it under the loop), and the
	// head/size are written back once, instead of an out-of-line-style pop per command.
	// Relaxed timing (relaxed_timing.h): RT_GEDRAIN takes the whole FIFO in one event. With it or
	// RT_GESYNC the batch ends at a SWAP_BUFFERS (what follows it waits for the VBlank flush, as
	// on hardware) and an emptied FIFO schedules no follow-up event.
	const bool relaxed = (g_rtFlags & (RT_GEDRAIN | RT_GESYNC)) != 0;
	u32 i = gxFIFO.size;
	if (i > (u32)HACK_FIFO_BATCH_SIZE && !(g_rtFlags & RT_GEDRAIN)) i = HACK_FIFO_BATCH_SIZE;
	if (i > 0) {
		u32 n = i;
		u32 head = gxFIFO.head;
		do {
			cmd = gxFIFO.cmd[head];
#ifdef GE_LANEFAST
			if ((u32)(cmd - 0x20) <= 8u && s_laneRun && inBegin && coordind == 0 && (u32)texCoordinateTransform <= 1u) {
				const u32 used = texCoordinateTransform ? ge_laneFast<true>(head, i) : ge_laneFast<false>(head, i);
				if (used) {
					RTD(for (u32 k = 0; k < used; k++) rtdGxExec(gxFIFO.cmd[head + k], gxFIFO.param[head + k]);)
					head += used;
					if (head > HACK_GXIFO_SIZE-1) head = 0;
					i -= used - 1;
					continue;
				}
			}
#endif
#ifdef GE_TEXCOORD0_INLINE
			const u32 *pp = &gxFIFO.param[head];
#endif
			param = gxFIFO.param[head];
			if (++head > HACK_GXIFO_SIZE-1) head = 0;
			RTD(if (rtdGxDrop()) continue; rtdGxExec(cmd, param);)

			//since we did anything at all, incur a pipeline motion cost.
			//also, we can't let gxfifo sequencer stall until the fifo is empty.
			//(Task gespeed: that GFX_DELAY and the handlers' own ones are folded into
			//the one NDS_RescheduleGXFIFO() after the loop; see GFX_DELAY.)
			//printf("%05d:%03d:%12lld: executed 3d: %02X %08X\n",currFrameCounter, nds.VCount, nds_timer , cmd, param);
			// Task gevtx2: a VTX_16 pair (the two entries of one vertex) straight into SetVertex():
			// what gfx3d_glVertex16b() does for the two, without the second dispatch. (Both
			// count toward the batch, and only when the vertex starts a pair: coordind == 0.)
			if (cmd == 0x23 && i > 1 && coordind == 0 && gxFIFO.cmd[head] == 0x23) {
				const u32 param2 = gxFIFO.param[head];
				if (++head > HACK_GXIFO_SIZE-1) head = 0;
				GE_PS(0);
				RTD(rtdGxExec(cmd, param2);)
				ge_setVertex((u16)param, (u16)(param >> 16), (u16)param2);
				i--;
				continue;
			}
			// Task ge-vtxpath: the per-vertex commands NORMAL .. VTX_DIFF (~4 of 5 command words
			// in MKDS / SM64DS) go to their handlers by conditional branches, not through
			// gfx3d_execute()'s jump table (an indirect branch per command).
			if ((u32)(cmd - 0x21) <= 7u) {
#ifdef DSA_GXGEOM_POLYSTATS
				++g_gePs[0];
				if (cmd == 0x21) ++g_gePs[2];
#endif
				if (cmd == 0x22) {
#ifdef GE_TEXCOORD0_INLINE
					if (texCoordinateTransform == 0) ge_texCoord0(pp);
					else
#endif
					gfx3d_glTexCoord(param);
				}
				else if (cmd == 0x21) {
					if (!gfx3d_normHit(param)) gfx3d_glNormal(param);
				}
				else if (cmd != 0x23) ge_vtxCmd(cmd, param);
				else gfx3d_glVertex16b(param);
				continue;
			}
#ifndef GE_MUTATE_MTXBATCH
			if ((u32)(cmd - 0x16) <= 6u) {
				const u32 used = ge_mtxRun(cmd, param, head, i);
				if (used) {
					RTD(for (u32 k = 0; k < used - 1; k++) rtdGxExec(gxFIFO.cmd[head + k], gxFIFO.param[head + k]);)
					head += used - 1;
					if (head > HACK_GXIFO_SIZE-1) head = 0;
					i -= used - 1;
					continue;
				}
			}
#endif
			gfx3d_execute(cmd, param);
			if (cmd == 0x50 && relaxed) { n -= i - 1; break; }   // i - 1 entries left in this batch
		} while (--i);
		gxFIFO.head = head;
		gxFIFO.size -= n;
		gxFifoPops++;
		// Task gedma: the ring position is not observable, so restart at the base once the
		// FIFO is drained: the next DMA block then refills the same few KB (which are
		// still in the L1) instead of sweeping the whole 100KB ring.
		if (gxFIFO.size == 0) gxFIFO.head = gxFIFO.tail = 0;

		RTD(rtdGxRan();)
		if (relaxed && gxFIFO.size == 0) { GFX_FIFOhandleEvents(); return; }

		NDS_RescheduleGXFIFO(1);

		//this is a COMPATIBILITY HACK.
		//this causes 3d to take virtually no time whatsoever to execute.
		//this was done for marvel nemesis, but a similar family of
		//hacks for ridiculously fast 3d execution has proven necessary for a number of games.
		//the true answer is probably dma bus blocking.. but lets go ahead and try this and
		//check the compatibility, at the very least it will be nice to know if any games suffer from
		//3d running too fast
		MMU.gfx3dCycles = nds_timer+1;
	}
	GFX_FIFOhandleEvents();

}

GE_NOINLINE void gfx3d_glFlush(u32 v){
	//printf("-------------FLUSH------------- (vcount=%d\n",nds.VCount);
	gfx3d.pendingFlushCommand = v;
	
	isSwapBuffers = TRUE;
	
	//well, the game wanted us to flush.
	//it may be badly timed. lets just flush it.
#ifdef FLUSHMODE_HACK
	gfx3d_doFlush();
#endif

	GFX_DELAY(1);
}

static FORCEINLINE bool gfx3d_ysort_compare(const POLY *list, int num1, int num2){
	const POLY &poly1 = list[num1];
	const POLY &poly2 = list[num2];

	//this may be verified by checking the game create menus in harvest moon island of happiness
	//also the buttons in the knights in the nightmare frontend depend on this and the perspective division
	if (poly1.maxy < poly2.maxy) return true;
	if (poly1.maxy > poly2.maxy) return false;
	if (poly1.miny > poly2.miny) return true;
	if (poly1.miny < poly2.miny) return false;
	//notably, the main shop interface in harvest moon will not have a correct RTN button
	//i think this is due to a math error rounding its position to one pixel too high and it popping behind
	//the bar that it sits on.
	//everything else in all the other menus that I could find looks right..
	
	//make sure we respect the game's ordering in cases of complete ties
	//this makes it a stable sort.
	//this must be a stable sort or else advance wars DOR will flicker in the main map mode
	if (num1 < num2) return true;
	else return false;
}

// Task gespeed: gfx3d_ysort_compare() as a functor, so std::sort inlines it (a function
// pointer comparator was an out-of-line call per comparison). Same comparisons, so the
// same permutation.
// (Task gedma: the poly array base is a member, not re-read from the polylist pointer, which
// the float stores of the comparison itself may alias, on every comparison.)
struct YSortCompare {
	const POLY *list;
	explicit YSortCompare(const POLY *l) : list(l) {}
	FORCEINLINE bool operator()(int num1, int num2) const { return gfx3d_ysort_compare(list, num1, num2); }
};

// Task gesort: the same std::sort over the same sequence, on compact (maxy, miny, index) keys
// instead of indices into the 44-byte POLY array. gfx3d_ysort_compare() reads exactly these
// three values of its two polys (num == the index), and YSortKeyCompare applies the same tests in
// the same order to the same floats, so it returns the same bool for every pair; std::sort's
// moves depend only on those results, so the permutation is identical (ties and NaNs included).
struct YSortKeyCompare {
	FORCEINLINE bool operator()(const YSortKey &a, const YSortKey &b) const {
		if (a.maxy < b.maxy) return true;
		if (a.maxy > b.maxy) return false;
		if (a.miny > b.miny) return true;
		if (a.miny < b.miny) return false;
		return a.idx < b.idx;
	}
};
static YSortKey *s_ysortKeys;
static int s_ysortKeyCap;
static void gfx3d_ysortRange(int *idx, int n, const POLY *list){
	if (n < 2) return;
	if (n > s_ysortKeyCap) {
		YSortKey *k = (YSortKey *)realloc(s_ysortKeys, (size_t)n * sizeof(YSortKey));
		if (!k) { std::sort(idx, idx + n, YSortCompare(list)); return; }
		s_ysortKeys = k; s_ysortKeyCap = n;
	}
	YSortKey *keys = s_ysortKeys;
	for (int i = 0; i < n; i++) { const POLY &p = list[idx[i]]; keys[i].maxy = p.maxy; keys[i].miny = p.miny; keys[i].idx = idx[i]; }
	std::sort(keys, keys + n, YSortKeyCompare());
	for (int i = 0; i < n; i++) idx[i] = keys[i].idx;
}

// gfx3d_doFlush's sort of a list without its sort keys (gfx3d.indexlist: the opaque polygons
// y-sorted, then the translucent ones in submission order or y-sorted). Task ge-lane: also
// re-sorts a flushed list its lane was materialized into.
static void ge_sortList(POLYLIST *const pl, const VERTLIST *const vl){
	const int polycount = pl->count;
	// Task gedma: the list bases in locals (the float / int stores below may alias the
	// polylist / vertlist / gfx3d.indexlist pointers, so they were re-read on every iteration).
	POLY *const plist = pl->list;
	const VERT *const vlist = vl->list;
	int *const idxlist = gfx3d.indexlist;
	
	//we need to sort the poly list with alpha polys last
	//first, look for opaque polys
	//(Task gespeed: one pass. The translucent ones fill the list from the back, then that
	//tail is reversed back into submission order.)
	int ctr=0, back=polycount;
	for(int i=0;i<polycount;i++) {
		POLY &poly = plist[i];
		if(!poly.isTranslucent())
			idxlist[ctr++] = i;
		else
			idxlist[--back] = i;
	}
	int opaqueCount = ctr;
	//then the translucent polys
	std::reverse(idxlist + opaqueCount, idxlist + polycount);

	//find the min and max y values for each poly.
	//(Task gespeed: only for the polys sorted below: miny/maxy are read by nothing else.)
	//TODO - this _MUST_ be moved later in the pipeline, after clipping.
	//the w-division here is just an approximation to fix the shop in harvest moon island of happiness
	//also the buttons in the knights in the nightmare frontend depend on this
	const int sortCount = gfx3d.sortmode ? opaqueCount : polycount;
	for(int k=0; k<sortCount; k++){
		POLY &poly = plist[idxlist[k]];
		float verty = vlist[poly.vertIndexes[0]].y;
		float vertw = vlist[poly.vertIndexes[0]].w;
		verty = (verty+vertw)/(2*vertw);
		float miny = verty, maxy = verty;

		for(int j=1; j<poly.type; j++){
			verty = vlist[poly.vertIndexes[j]].y;
			vertw = vlist[poly.vertIndexes[j]].w;
			verty = (verty+vertw)/(2*vertw);
			miny = min(miny, verty);
			maxy = max(maxy, verty);
		}
		poly.miny = miny;
		poly.maxy = maxy;
	}

	//now we have to sort the opaque polys by y-value.
	//(test case: harvest moon island of happiness character cretor UI)
	//should this be done after clipping??
	gfx3d_ysortRange(idxlist, opaqueCount, plist);
	
	if(!gfx3d.sortmode)
	{
		//if we are autosorting translucent polys, we need to do this also
		//TODO - this is unverified behavior. need a test case
		gfx3d_ysortRange(idxlist + opaqueCount, polycount - opaqueCount, plist);
	}
}

#ifdef GE_LANE
// Task ge-lane: makes the lane polygons of polylists[which] ordinary ones (see the stream lane
// section): every run's vertices go through SetVertex as they were recorded (its vertex slots,
// matrices, POLYGON_ATTR, texture and viewport), the polygons it stores are written past the
// list's end and then merged in at their runs' places (GeLaneRun::ins), so the list is the one
// the full path would have built: the same POLY records in the same order, the same VERTs in the
// same slots (only POLYMTX entries and pointers differ). Flushed list (building false): sorted
// again (gfx3d.indexlist) and every other state put back. List being built: its sort keys are
// dropped (its flush sorts from the list), and when a lane BEGIN is open, the strip state the
// replay of that run leaves is kept, so its later vertices take the full path from where they are.
// (SetVertex reads the vertex coordinates through GQR7: ge_setGqr.)
static void ge_laneMaterialize(int which, bool building){
	GeLane &L = s_lanes[which];
	ge_laneSync();
	const bool openRun = building && s_laneRun;
	if (L.nr == 0) { if (building) s_laneRun = false; return; }
	// (the rest of an open run takes the full path; a flushed list's replay must not record into
	// the built list's open run either, which goes on recording after it)
	const bool laneRun = s_laneRun;
	s_laneRun = false;
	POLYLIST *const pl = polylists[which];
	VERTLIST *const vl = vertlists[which];
	struct {
		POLYLIST *pl; VERTLIST *vl; tmpVertInfo tvi; int toggle; u32 fmt, attr, tex, pal, vp; BOOL inBegin;
		u8 rgb[4]; Texcoordinate tc; u16 coord[4]; int tct; float m0[16], m1[16]; u8 epoch;
		const POLYMTX *pm; bool pmDirty;
		char *vHw, *vLim, *pHw, *pLim, *mHw, *mLim;
#ifndef DSA_GXGEOM_NOCLIPCODES
		u8 code[4]; bool codeOk;
#endif
#ifdef GE_FLUSHKEYS
		float sortY[4]; int keyCap;
#endif
#ifdef GE_FACING
		float scrX[4];
#endif
	} sv;
	sv.pl = polylist; sv.vl = vertlist; sv.tvi = tempVertInfo; sv.toggle = triStripToggle; sv.fmt = vtxFormat;
	sv.attr = polyAttr; sv.tex = textureFormat; sv.pal = texturePalette; sv.vp = viewport; sv.inBegin = inBegin;
	memcpy(sv.rgb, colorRGB, 4); sv.tc = lastTexCoord; memcpy(sv.coord, u16coord, sizeof(sv.coord));
	sv.tct = texCoordinateTransform; MatrixCopy(sv.m0, mtxCurrent[0]); MatrixCopy(sv.m1, mtxCurrent[1]);
	sv.epoch = s_mtxEpoch; sv.pm = s_polyMtx; sv.pmDirty = s_polyMtxDirty;
	sv.vHw = s_vHw; sv.vLim = s_vLim; sv.pHw = s_pHw; sv.pLim = s_pLim; sv.mHw = s_mHw; sv.mLim = s_mLim;
#ifndef DSA_GXGEOM_NOCLIPCODES
	memcpy(sv.code, s_vtxCode, 4); sv.codeOk = s_vtxCodeOk;
#endif
#ifdef GE_FLUSHKEYS
	memcpy(sv.sortY, s_vtxSortY, sizeof(sv.sortY)); sv.keyCap = s_keyCap;
	s_keyCap = 0;   // (no sort keys: the flushed list is sorted below, the built one at its flush)
#endif
#ifdef GE_FACING
	memcpy(sv.scrX, s_vtxScrX, sizeof(sv.scrX));
#endif

	polylist = pl; vertlist = vl;
	// no zero-fresh lines: the replay writes into the middle of a list
	s_vHw = s_vLim = ge_lineDown(vl->list + VERTLIST_SIZE);
	s_pHw = s_pLim = ge_lineDown(pl->list + POLYLIST_SIZE);
	s_mHw = s_mLim = ge_lineDown(pl->mtx + POLYMTX_SIZE);
	texCoordinateTransform = 0;   // (the recorded texcoords are final)
	ge_setGqr();
	const int n = pl->count, vcount = vl->count, drop0 = pl->dropped - L.polys;
	// The stored polygons go to [R, R + S) first (S <= L.polys) and are merged down from there,
	// which needs n + S <= R; R + L.polys < POLYLIST_SIZE keeps every SetVertex list-limit check
	// (count + dropped, dropped 0 here) passing as it did when the vertices were recorded.
	// A list too full for that (never seen) appends at n and rotates each run into place.
	const bool high = n + 2 * L.polys + 1 <= POLYLIST_SIZE;
	const int R = high ? POLYLIST_SIZE - L.polys - 1 : n;
	static int s_stored[GE_LANE_RCAP];
	pl->count = R;
	pl->dropped = 0;
	for (int k = 0; k < L.nr; ++k) {
		const GeLaneRun &r = L.run[k];
		vtxFormat = r.fmt; polyAttr = r.polyAttr; textureFormat = r.texParam; texturePalette = r.texPalette; viewport = 0xBFFF0000u;
		triStripToggle = 0; tempVertInfo.count = 0; tempVertInfo.first = true;   // gfx3d_glBegin
		inBegin = TRUE;
#ifndef DSA_GXGEOM_NOCLIPCODES
		s_vtxCodeOk = true;
#endif
		vl->count = r.vstart;
		const int c0 = pl->count;
		int slot = -1;
		for (u32 j = 0; j < r.nv; ++j) {
			const GeLaneVtx &v = s_ring[r.v0 + j];
			if (v.slot != slot) {
				slot = v.slot;
				MatrixCopy(mtxCurrent[0], pl->mtx[slot].proj);
				MatrixCopy(mtxCurrent[1], pl->mtx[slot].mv);
				s_polyMtxDirty = true;
			}
			s_mtxEpoch = (u8)slot;   // (vertices of one polygon differ iff a matrix command came between)
			u16coord[0] = v.x; u16coord[1] = v.y; u16coord[2] = v.z;
			for (int c = 0; c < 3; ++c) colorRGB[c] = v.rgba[c] >> 3;   // (5-bit colours: ge_rgba8 backwards)
			lastTexCoord.s = v.s; lastTexCoord.t = v.t;
			SetVertex();
		}
		if (r.ended) { inBegin = FALSE; tempVertInfo.count = 0; }   // gfx3d_glEnd
		s_stored[k] = pl->count - c0;
	}
	const int S = pl->count - R;
	pl->wCutN = WCUT_MAX + 1;   // (the polygons move)
	if (high) {
		// backwards: each run's stored polygons go below the stored ones that came after it
		int d = n + S, hi = n, src = R + S;
		for (int k = L.nr - 1; k >= 0; --k) {
			const int ins = L.run[k].ins, sk = s_stored[k], m = hi - ins;
			if (m > 0) { memmove(&pl->list[d - m], &pl->list[ins], m * sizeof(POLY)); d -= m; hi = ins; }
			src -= sk; d -= sk;
			if (sk) memcpy(&pl->list[d], &pl->list[src], sk * sizeof(POLY));   // (src >= R >= n + S > d + sk - 1)
		}
	} else {
		int off = 0;
		for (int k = 0; k < L.nr; ++k) {
			const int sk = s_stored[k];
			std::rotate(&pl->list[L.run[k].ins + off], &pl->list[n + off], &pl->list[n + off + sk]);
			off += sk;
		}
	}
	pl->count = n + S;
	pl->dropped += drop0;   // (+ the replay's own GxFast rejects)
	vl->count = vcount;
	ge_laneReset(L);
	if (building) ge_ringRewind();

	polylist = sv.pl; vertlist = sv.vl; vtxFormat = sv.fmt;
	polyAttr = sv.attr; textureFormat = sv.tex; texturePalette = sv.pal; viewport = sv.vp; inBegin = sv.inBegin;
	memcpy(colorRGB, sv.rgb, 4); lastTexCoord = sv.tc; memcpy(u16coord, sv.coord, sizeof(sv.coord));
	texCoordinateTransform = sv.tct; MatrixCopy(mtxCurrent[0], sv.m0); MatrixCopy(mtxCurrent[1], sv.m1);
	s_mtxEpoch = sv.epoch;
	s_vLim = sv.vLim; s_pLim = sv.pLim; s_mLim = sv.mLim;
#ifdef GE_FLUSHKEYS
	s_keyCap = sv.keyCap;
#endif
	if (!building) {
		s_laneRun = laneRun;
		s_vHw = sv.vHw; s_pHw = sv.pHw; s_mHw = sv.mHw;
		s_polyMtx = sv.pm; s_polyMtxDirty = sv.pmDirty;
		ge_sortList(pl, vl);
	} else {
		// lines with live data now may lie above the marks: raise them past it
		char *h;
		h = ge_lineUp(vl->list + vcount + 4); s_vHw = h > s_vLim ? s_vLim : (h > sv.vHw ? h : sv.vHw);
		h = ge_lineUp(pl->list + pl->count); s_pHw = h > s_pLim ? s_pLim : (h > sv.pHw ? h : sv.pHw);
		h = ge_lineUp(pl->mtx + pl->mtxCount); s_mHw = h > s_mLim ? s_mLim : (h > sv.mHw ? h : sv.mHw);
		s_polyMtxDirty = true;   // (the next polygon takes the current matrices)
#ifdef GE_FLUSHKEYS
		s_keyOpq = s_keyTr = 0;   // (indices moved: opq + tr != count, so the flush sorts from the list)
#endif
	}
	if (!openRun) {
		tempVertInfo = sv.tvi; triStripToggle = sv.toggle;
#ifndef DSA_GXGEOM_NOCLIPCODES
		memcpy(s_vtxCode, sv.code, 4); s_vtxCodeOk = sv.codeOk;
#endif
#ifdef GE_FLUSHKEYS
		memcpy(s_vtxSortY, sv.sortY, sizeof(sv.sortY));
#endif
#ifdef GE_FACING
		memcpy(s_vtxScrX, sv.scrX, sizeof(sv.scrX));
#endif
	}
}

// The flushed list's lane, when it has to be CPU geometry (see the stream lane section).
static void ge_laneMaterializeFlushed(){
	if (!gfx3d.polylist || !s_lanes[ge_listIdx(gfx3d.polylist)].nr) return;
	ge_laneMaterialize(ge_listIdx(gfx3d.polylist), gfx3d.polylist == polylist);
}
#endif

int gfx3d_laneRuns(const POLYLIST *pl, const GeLaneRun **runs, const GeLaneVtx **vtx){
#ifdef GE_LANE
	const GeLane &L = s_lanes[ge_listIdx(pl)];
	if (L.nr) { *runs = L.run; *vtx = s_ring; return L.nr; }
#endif
	*runs = NULL; *vtx = NULL;
	return 0;
}

const GeLaneKey *gfx3d_laneKeys(const POLYLIST *pl){
#ifdef GE_LANE
	const GeLane &L = s_lanes[ge_listIdx(pl)];
	if (L.nr) return L.key;
#endif
	return NULL;
}

// 3D-frame skipping (skip3d.h). `Shown` is everything the renderer reads that a flush replaces:
// the lists, their draw order and the control bits latched with them, and the state of the raster
// deferred from them. The flush saves the list it replaces (s_skPrev) and the GE goes on in the
// third list, so at VBlank end either one can be the renderer's:
//  - held: s_skPrev is put back and the new list waits in s_skHeld, with the register snapshot
//    (gfx3d_rasterLatch) VBlank end takes for it. g_gfx3dRenderSeq doesn't move, so to the GX side
//    this is one more display frame of the same 3D frame (as every 30 Hz game has them);
//  - released (gfx3d_skipRelease): the held list is published after all, exactly as VBlank end
//    would have; the previous image is gone.
// The next flush drops a list still held. It had its turn in the GE: list counts, matrices, tests
// and swap timing are never touched.
struct Shown {
	POLYLIST *pl; VERTLIST *vl;
	u32 fogShift, shading;
	bool tex, alphaTest, blend, aa, edge, clearImage, fog, fogAlphaOnly, wbuffer, sortmode;
	bool deferred, rasterGx;
	int *idx;   // this list's gfx3d.indexlist while it isn't the renderer's
};
static Shown s_skPrev, s_skHeld;
static bool s_skPrevOk;       // s_skPrev is the list the last flush replaced, intact
static bool s_skHold;         // a list is held
static bool s_skTried, s_skOk;   // the third list: asked for / there (skipListsAlloc)
static u32 s_skTick, s_skShownTick;   // VBlank ends seen; the one that published the shown list
static bool s_hidden;         // the shown list is not prepared yet: its screen is not shown (gfx3d_VBlankEndSignal; its registers in s_skLatch)
static int s_skBackoff;       // VBlank ends before holding is tried again
static struct SkipLatch { u32 clearColor, clearDepth, fogColor, fogOffset; u16 toon[32]; u16 clrImageOfs; u8 alphaTestRef; u8 fogTable[32]; } s_skLatch;
#ifdef DIIS_SKIP3D_STATS
static SkipLatch s_skLatchShown;   // the shown list's (g_skip3dRedraw)
#endif

// Reset / savestate load. The GX side's last recording is keyed on (seq, list, polygon count), and a
// loaded state's empty list can match all three when it is the one shown before (a list of only lane
// runs stores no polygon): the old 3D was drawn once more, over the loaded frame. A new seq ends that.
static void skipReset(){
	s_skPrevOk = s_skHold = s_hidden = false;
	s_listKeep = -1;
	++g_gfx3dRenderSeq;
}

static void skipSave(Shown &s){
	s.pl = gfx3d.polylist; s.vl = gfx3d.vertlist;
	s.fogShift = gfx3d.fogShift; s.shading = gfx3d.shading;
	s.tex = gfx3d.enableTexturing; s.alphaTest = gfx3d.enableAlphaTest; s.blend = gfx3d.enableAlphaBlending;
	s.aa = gfx3d.enableAntialiasing; s.edge = gfx3d.enableEdgeMarking; s.clearImage = gfx3d.enableClearImage;
	s.fog = gfx3d.enableFog; s.fogAlphaOnly = gfx3d.enableFogAlphaOnly;
	s.wbuffer = gfx3d.wbuffer; s.sortmode = gfx3d.sortmode;
	s.deferred = s_rasterDeferred; s.rasterGx = s_rasterGx;
	memcpy(s.idx, gfx3d.indexlist, s.pl->count * sizeof(int));
}

static void skipLoad(const Shown &s){
	gfx3d.polylist = s.pl; gfx3d.vertlist = s.vl;
	gfx3d.fogShift = s.fogShift; gfx3d.shading = s.shading;
	gfx3d.enableTexturing = s.tex; gfx3d.enableAlphaTest = s.alphaTest; gfx3d.enableAlphaBlending = s.blend;
	gfx3d.enableAntialiasing = s.aa; gfx3d.enableEdgeMarking = s.edge; gfx3d.enableClearImage = s.clearImage;
	gfx3d.enableFog = s.fog; gfx3d.enableFogAlphaOnly = s.fogAlphaOnly;
	gfx3d.wbuffer = s.wbuffer; gfx3d.sortmode = s.sortmode;
	s_rasterDeferred = s.deferred; s_rasterGx = s.rasterGx;
	memcpy(gfx3d.indexlist, s.idx, s.pl->count * sizeof(int));
}

#define SKIP3D_SPARE (16 * 1024 * 1024)   // a savestate save peaks at ~14 MB
// The third list with its lane records and the two saved draw orders (~4 MB), the first time
// skipping is on. Without the memory there is no skipping.
static bool skipListsAlloc(){
	if (s_skTried) return s_skOk;
	s_skTried = true;
	POLYLIST *pl = (POLYLIST *)memalign(32, sizeof(POLYLIST));
	VERTLIST *vl = (VERTLIST *)memalign(32, sizeof(VERTLIST));
	int *ix = (int *)malloc(2 * POLYLIST_SIZE * sizeof(int));
	void *spare = malloc(SKIP3D_SPARE);   // (what the rest of the emulator must still find free)
	bool s_ok = pl && vl && ix && spare;
#ifdef GE_LANE
	if (!s_laneOk) ge_laneAlloc();
	if (s_ok && s_laneOk && !ge_laneAllocOne(s_lanes[2], 2)) {
		s_ok = false;
		ge_laneFreeOne(s_lanes[2], 2);
	}
#endif
	free(spare);
	if (!s_ok) { free(pl); free(vl); free(ix); return false; }
	memset(pl, 0, sizeof(POLYLIST)); memset(vl, 0, sizeof(VERTLIST));
	polylists[2] = pl; vertlists[2] = vl;
	s_skPrev.idx = ix; s_skHeld.idx = ix + POLYLIST_SIZE;
	return s_skOk = true;
}

// ROM change: frees the lane's memory, the third list and the sort keys (made again on demand), and
// puts the two regular lists back in place. NDS_Reset() follows.
void gfx3d_releaseGame(){
#ifdef GE_LANE
	for (int i = 0; i < GE_LISTS; ++i) {
		GeLane &L = s_lanes[i];
		ge_laneReset(L);
		ge_laneFreeOne(L, i);
		L.armed = false;
	}
	free(s_ringHeap); s_ringHeap = NULL; s_ring = NULL; s_ringN = 0;
	s_laneOk = s_laneTried = s_laneRun = false;
#endif
	skipReset();
	listTwiddle = 0;
	polylist = polylists[0]; vertlist = vertlists[0];
	gfx3d.polylist = polylists[1]; gfx3d.vertlist = vertlists[1];
	polylist->count = gfx3d.polylist->count = 0;
	vertlist->count = gfx3d.vertlist->count = 0;
	free(polylists[2]); free(vertlists[2]); free(s_skPrev.idx);
	polylists[2] = NULL; vertlists[2] = NULL; s_skPrev.idx = s_skHeld.idx = NULL;
	s_skTried = s_skOk = false;
	free(s_ysortKeys); s_ysortKeys = NULL; s_ysortKeyCap = 0;
}

// Start of a flush: a list still held is dropped (and the new one will be drawn), else the shown one is saved.
static void skipFlush(){
	if (s_hidden && !s_flushFromVBlank) gfx3d_drawHidden();   // (its picture stays: gfx3d_resolveDeferredRender)
	const bool dropped = s_skHold || s_hidden;
	s_hidden = false;
	s_skHold = false;
	s_skPrevOk = false;
	s_listKeep = -1;
	if (dropped || !s_flushFromVBlank || !skip3dWanted() || !gxRenderModeIsFast()) return;
	if (g_skip3dMode == SKIP3D_AUTO && s_skTick != s_skShownTick) return;   // (it had a second display frame: not 60 Hz 3D)
	if (!skipListsAlloc() || !gfx3d.polylist || gfx3d.polylist == polylist) return;
	skipSave(s_skPrev);
	s_skPrevOk = true;
	s_listKeep = ge_listIdx(gfx3d.polylist);
}

bool gfx3d_skipHeld(){ return s_skHold; }

static void gfx3d_renderFlushed();

static void gfx3d_doFlush(){
#ifdef GE_LANE
	if (s_laneRun) { ge_laneSync(); ge_setGqr(); ge_laneShade(); }   // (a run left open)
#endif
#ifdef DIIS_PERFRUN
	g_prSwaps++;
#endif
	skipFlush();
	// The lists/state below are the deferred raster's inputs: resolve it first (see gfx3d_VBlankEndSignal).
	gfx3d_resolveDeferredRender(s_flushFromVBlank);
#ifdef GE_LANESTATS
	{
		// gelane: per 64 flushes, lists with lane runs, their runs / vertices / polygons, the stored
		// polygons, and the materializations (VBlank end, CPU raster, list being built, savestate)
		static u32 fr, lfr, runs, vtx, lp, sp;
		++fr; lfr += s_lane->nr > 0; runs += s_lane->nr; vtx += s_lane->nv; lp += s_lane->polys; sp += polylist->count;
		if ((fr & 63) == 0)
			harness_profile_emitf("gelane fr=%u lanefr=%u runs=%u vtx=%u lanepolys=%u stored=%u mat=%u,%u,%u,%u", (unsigned)fr, (unsigned)lfr,
			                      (unsigned)runs, (unsigned)vtx, (unsigned)lp, (unsigned)sp, (unsigned)s_lsMat[0], (unsigned)s_lsMat[1],
			                      (unsigned)s_lsMat[2], (unsigned)s_lsMat[3]);
	}
#endif

#ifdef GE_LANE
	if (s_lane->nr) ge_ringFlush();
#endif

	//the renderer will get the lists we just built
	gfx3d.polylist = polylist;
	gfx3d.vertlist = vertlist;
	
	//and also our current render state
	if(BIT1(control)) gfx3d.shading = GFX3D::HIGHLIGHT;
	else gfx3d.shading = GFX3D::TOON;
	gfx3d.enableTexturing = BIT0(control);
	gfx3d.enableAlphaTest = BIT2(control);
	gfx3d.enableAlphaBlending = BIT3(control);
	gfx3d.enableAntialiasing = BIT4(control);
	gfx3d.enableEdgeMarking = BIT5(control);
	gfx3d.enableFogAlphaOnly = BIT6(control);
	gfx3d.enableFog = BIT7(control);
	gfx3d.enableClearImage = BIT14(control);
	gfx3d.fogShift = (control>>8)&0xF;
	gfx3d.sortmode = BIT0(gfx3d.activeFlushCommand);
	gfx3d.wbuffer = BIT1(gfx3d.activeFlushCommand);

	gfx3d.activeFlushCommand = gfx3d.pendingFlushCommand;

	int polycount = polylist->count;
#ifdef GE_FLUSHKEYS
	// Task ge-opt: the partition and the sort keys were made per polygon (s_polyKeys); the
	// same two std::sort calls run on the same key sequences as below.
	if (s_keyOpq + s_keyTr == polycount) {
		int *const idxlist = gfx3d.indexlist;
		YSortKey *const ko = s_polyKeys;
		YSortKey *const kt = s_polyKeys + s_keyCap - s_keyTr;
		std::reverse(kt, kt + s_keyTr);   // (filled from the back: now in submission order)
		std::sort(ko, ko + s_keyOpq, YSortKeyCompare());
		if (!gfx3d.sortmode)
			std::sort(kt, kt + s_keyTr, YSortKeyCompare());
		for (int i = 0; i < s_keyOpq; i++) idxlist[i] = ko[i].idx;
		for (int i = 0; i < s_keyTr; i++) idxlist[s_keyOpq + i] = kt[i].idx;
		twiddleLists();
		drawPending = TRUE;
		return;
	}
#endif
	ge_sortList(polylist, vertlist);
	//switch to the new lists
	twiddleLists();

	drawPending = TRUE;
}

void gfx3d_VBlankSignal(bool next3DSkip){
	if (isSwapBuffers){
		PZ_SCOPE(PZ_GPU_GE);
#ifndef FLUSHMODE_HACK
		s_flushFromVBlank = !next3DSkip;
		gfx3d_doFlush();
		s_flushFromVBlank = false;
#endif
		NDS_RescheduleGXFIFO(1); // GFX_DELAY(392), which always charged 1 (see GFX_DELAY)
		isSwapBuffers = FALSE;
	}
}

u32 g_gfx3dRenderSeq = 0;

// ("skip the CPU software rasterizer on frames GX draws"):
// the raster is DEFERRED, not skipped, and it runs the first time anything needs
// gfx3d_convertedScreen (gfx3d_ensureRendered). Only GxFast frames the GX geometry pass
// could draw are deferred (gxDs3dGeomFramePrepare(): opaque, no fog / edge marking /
// clear image -- since Task clearimage a GxFast clear image too). Such a raster reads no MMU
// registers but CLRIMAGE_OFFSET (latched below), and its only VRAM input
// (textures, palettes, the clear image) can change only through a VRAMCNT remap, which resolves it first
// (gfx3d_vramRemapBarrier). Every other input
// it reads is either latched at flush (control bits, lists, indexlist) or is one of
// the plain register writes snapshot at VBlank end (gfx3d_rasterLatch), which the
// late raster swaps in. A late raster therefore produces the same bytes the
// eager one would have. Nothing reads convertedScreen between the VBlank-start
// flush and VBlank end (no visible lines, the GX compositor runs at line 191, and
// savestates are taken at VCount 0), so a raster nobody asked for by the flush is
// dropped there unless the next VBlank end will skip the 3D frame and keep showing
// it. GX Engine A draws such a frame's 3D as the geometry-pass overlay over a
// clear-colour-only BG0 texture (gxDsA3dScan) and never asks for it.
#ifdef DSA_RASTERSKIP_STATS
static u32 s_rsDeferred, s_rsDropped, s_rsResolved, s_rsLazy;   // lazy: gxDsEngineA3dReadback calls that left it deferred
#endif

// The raster inputs that are plain register writes, not latched by the flush:
// CLEAR_COLOR, CLEAR_DEPTH, FOG_COLOR, FOG_OFFSET, ALPHA_TEST_REF, TOON_TABLE and (Task
// clearimage) CLRIMAGE_OFFSET, which rasterize.cpp reads from MMU.ARM9_REG. The eager
// raster reads them at VBlank end, so that is where they are snapshot. A deferred raster
// swaps the snapshot in, so a write during display (SM64DS writes FOG_COLOR every frame)
// no longer has to resolve it and only affects the next frame, as it does on the eager
// path. The GX geometry pass reads the same snapshot (gfx3d_rasterClearColor/Depth).
// The swap is its own inverse. rasterize.cpp reads these only inside NDS_3D_Render,
// which is synchronous (its rasterizer tasks finish before it returns).
static struct {
	u32 clearColor, clearDepth, fogColor, fogOffset;
	u16 toon[32];
	u16 clrImageOfs;
	u8 alphaTestRef;
} s_rasterLatch;

static void gfx3d_rasterLatch(){
	s_rasterLatch.clearColor = gfx3d.clearColor;
	s_rasterLatch.clearDepth = gfx3d.clearDepth;
	s_rasterLatch.fogColor = gfx3d.fogColor;
	s_rasterLatch.fogOffset = gfx3d.fogOffset;
	memcpy(s_rasterLatch.toon, gfx3d.u16ToonTable, sizeof(s_rasterLatch.toon));
	s_rasterLatch.alphaTestRef = gfx3d.alphaTestRef;
	s_rasterLatch.clrImageOfs = T1ReadWord(MMU.ARM9_REG, 0x356);
	s_rasterLatchValid = true;
}

static void gfx3d_rasterLatchSwap(){
	std::swap(s_rasterLatch.clearColor, gfx3d.clearColor);
	std::swap(s_rasterLatch.clearDepth, gfx3d.clearDepth);
	std::swap(s_rasterLatch.fogColor, gfx3d.fogColor);
	std::swap(s_rasterLatch.fogOffset, gfx3d.fogOffset);
	for (int i = 0; i < 32; ++i) std::swap(s_rasterLatch.toon[i], gfx3d.u16ToonTable[i]);
	std::swap(s_rasterLatch.alphaTestRef, gfx3d.alphaTestRef);
	const u16 ofs = T1ReadWord(MMU.ARM9_REG, 0x356);
	T1WriteWord(MMU.ARM9_REG, 0x356, s_rasterLatch.clrImageOfs);
	s_rasterLatch.clrImageOfs = ofs;
}

u32 gfx3d_rasterClearColor(){ return s_rasterLatchValid ? s_rasterLatch.clearColor : gfx3d.clearColor; }
u32 gfx3d_rasterClearDepth(){ return s_rasterLatchValid ? s_rasterLatch.clearDepth : gfx3d.clearDepth; }
u16 gfx3d_rasterToon(int i){ return s_rasterLatchValid ? s_rasterLatch.toon[i] : gfx3d.u16ToonTable[i]; }

// Task P1-6a-flicker: a deferred raster (GxFast, a frame the GX geometry pass draws) is
// resolved by that pass's readback (gxDsEngineA3dReadback) rather than rasterize.cpp, so a
// 60 Hz frame that needs the buffer (a compositor bail, capture) shows the same 3D as the GX
// overlay on the other frame of the seq, and skips the ~60 ms CPU raster. The CPU raster
// stays the fallback (the pass's gate refuses, or the call comes from under vidmutex).
void gfx3d_ensureRendered(){
	if (!s_rasterDeferred) return;
	s_rasterDeferred = false;
#ifdef DSA_RASTERSKIP_STATS
	++s_rsResolved;
#endif
#ifndef DSA_RASTER_NOGXREADBACK
	{
		bool gx, lazy;
		{ PZ_SCOPE(PZ_2DA_3DRB); gx = gxDsEngineA3dReadback(&lazy); }   // not the CPU raster: own zone, no frame class 4
		if (gx && lazy) {
			// docs/3d-alpha-gx.md step 4: Engine A got its 3D layer from the pass without
			// gfx3d_convertedScreen; the next reader resolves it.
			s_rasterDeferred = true;
#ifdef DSA_RASTERSKIP_STATS
			--s_rsResolved; ++s_rsLazy;
#endif
			return;
		}
		GXFB(rb += gx);
		if (gx) { s_rasterGx = true; return; }
	}
#endif
#ifdef GE_LANE
	if (gfx3d.polylist && s_lanes[ge_listIdx(gfx3d.polylist)].nr) { GE_LANE_STAT(1); ge_laneMaterializeFlushed(); }
#endif
	gfx3d_rasterLatchSwap();   // the values the eager raster would have read at VBlank end
	GXFB(cpu++);
	{ PZ_SCOPE(PZ_GPU_RENDER); PZ_SUB_CLS(4); gpu3D->NDS_3D_Render(); }
	gfx3d_rasterLatchSwap();   // and back to the live registers
}

bool gfx3d_renderDeferred(){
	return s_rasterDeferred;
}

bool gfx3d_renderedByGx(){
	return s_rasterGx;
}

// Texture and palette VRAM can only change under the raster through a bank remap
// (texture-mapped VRAM is not CPU-writable), so resolving here keeps a deferred
// textured raster reading what the eager one at VBlank end would have read. Not needed while the GX
// pass can still draw the frame: its textures are the VBlank end's snapshot, and nearly always nothing
// asks for the raster at all. (Bowser's Inside Story remaps a bank for new tiles in most frames in which
// the map scrolls or a text runs: each one waited for the GPU and read the 3D picture back.)
void gfx3d_vramRemapBarrier(){
	gfx3d_skipRelease(SKIP3D_R_REMAP);
	if (s_rasterDeferred && !gxDsEngineA3dReadbackOk()) { RS_WHY(8); gfx3d_ensureRendered(); }
	++s_texVramGen;
}

u32 gfx3d_texVramGen(){
	return s_texVramGen;
}

static void gfx3d_resolveDeferredRender(bool beforeVBlankFlush){
	if (!s_rasterDeferred) return;
	if (beforeVBlankFlush) {
		// VBlank-start flush, and the coming VBlank end re-renders: this raster is dead.
		s_rasterDeferred = false;
#ifdef DSA_RASTERSKIP_STATS
		++s_rsDropped;
#endif
		return;
	}
	RS_WHY(9); gfx3d_ensureRendered();
}

// The register values VBlank end sees, kept for a held list: gfx3d_rasterLatch's and the fog table.
static void skipLatchSwap(){
	std::swap(s_skLatch.clearColor, gfx3d.clearColor); std::swap(s_skLatch.clearDepth, gfx3d.clearDepth);
	std::swap(s_skLatch.fogColor, gfx3d.fogColor); std::swap(s_skLatch.fogOffset, gfx3d.fogOffset);
	for (int i = 0; i < 32; ++i) std::swap(s_skLatch.toon[i], gfx3d.u16ToonTable[i]);
	std::swap(s_skLatch.alphaTestRef, gfx3d.alphaTestRef);
	const u16 ofs = T1ReadWord(MMU.ARM9_REG, 0x356);
	T1WriteWord(MMU.ARM9_REG, 0x356, s_skLatch.clrImageOfs);
	s_skLatch.clrImageOfs = ofs;
	std::swap_ranges(s_skLatch.fogTable, s_skLatch.fogTable + 32, MMU.ARM9_REG + 0x360);
}

static void skipLatchSave(SkipLatch &l){
	l.clearColor = gfx3d.clearColor; l.clearDepth = gfx3d.clearDepth;
	l.fogColor = gfx3d.fogColor; l.fogOffset = gfx3d.fogOffset;
	memcpy(l.toon, gfx3d.u16ToonTable, sizeof(l.toon));
	l.alphaTestRef = gfx3d.alphaTestRef;
	l.clrImageOfs = T1ReadWord(MMU.ARM9_REG, 0x356);
	memcpy(l.fogTable, MMU.ARM9_REG + 0x360, 32);
}

static void skipHold(){
	skipSave(s_skHeld);
	skipLatchSave(s_skLatch);
	skipLoad(s_skPrev);
#ifdef DIIS_SKIP3D_STATS
	if (g_skip3dRedraw) {
		const SkipLatch held = s_skLatch;
		const u32 tick = s_skShownTick;
		s_skLatch = s_skLatchShown;
		skipLatchSwap();
		gfx3d_renderFlushed();
		skipLatchSwap();
		s_skLatchShown = s_skLatch; s_skLatch = held; s_skShownTick = tick;
	}
#endif
	s_skHold = true;
	skip3dHeld();
}

// Draws a held list after all, with the register values of its VBlank end, which the early texture
// pass (gxDsEngineA3dEarlyTex) records from too.
void gfx3d_skipRelease(int why){
	gfx3d_drawHidden();
	if (!s_skHold) return;
	s_skHold = false;
	if (why != SKIP3D_R_NOSWAP || g_skip3dMode == SKIP3D_AUTO) s_skBackoff = 8;   // (forced: a 30 Hz game releases every one)
	skip3dReleased(why);
	skipLoad(s_skHeld);
	skipLatchSwap();
	gfx3d_renderFlushed();
	skipLatchSwap();
}

// Prepares a list whose screen was not shown at VBlank end, now that something reads the 3D (the callers of
// gfx3d_skipRelease, and Engine A's compositor): the same as if it had been done then.
void gfx3d_drawHidden(){
	if (!s_hidden) return;
	s_hidden = false;
	skipLatchSwap();
	gfx3d_renderFlushed();
	skipLatchSwap();
}

void gfx3d_VBlankEndSignal(bool skipFrame){
	++s_skTick;
	if (s_skBackoff > 0) --s_skBackoff;
	if (!drawPending) {
		if (s_hidden && gxDsEngineA3dHidden()) return;
		gfx3d_skipRelease(SKIP3D_R_NOSWAP);   // the held frame is still the newest one: its turn now
		return;
	}
	if(skipFrame) return;

	drawPending = FALSE;
	if (gxDsEngineA3dHidden()) {
		s_skPrevOk = false;
		s_rasterDeferred = false;   // (of the list before)
		skipLatchSave(s_skLatch);
		s_hidden = true;
		return;
	}
	if (s_skPrevOk) {
		s_skPrevOk = false;
		if (!s_skBackoff && gxDsEngineA3dHoldOk()) { skipHold(); return; }
	}
	gfx3d_renderFlushed();
}

// The flushed list becomes the shown one.
static void gfx3d_renderFlushed(){
	Skip3dTimer timer;
	skip3dDrawn();
	s_skShownTick = s_skTick;
#ifdef DIIS_SKIP3D_STATS
	skipLatchSave(s_skLatchShown);
#endif
	// the GX Engine A compositor re-bakes its 3D-layer texture
	// from gfx3d_convertedScreen only when this counter moved (both writers below/in the
	// rasterizer run only after this point).
	++g_gfx3dRenderSeq;
	s_rasterDeferred = false;
	s_rasterGx = false;
	gfx3d_rasterLatch();

	//if the null 3d core is chosen, then we need to clear out the 3d buffers to keep old data from being rendered
	if(gpu3D == &gpu3DNull || !CommonSettings.showGpu.main)
	{
		memset(gfx3d_convertedScreen,0,sizeof(gfx3d_convertedScreen));
		return;
	}

	// Textured polygons: the GX geometry pass snapshots its textures now, when the raster
	// samples texture VRAM (gxDs3dGeomFramePrepare), so both see the same texels.
#if defined(GE_LANE) && GE_LANE_TESTMAT >= 1
	ge_laneMaterializeFlushed();
#endif
	bool geomPass = !gxRenderModeIsSoftware() && gxDs3dGeomFramePrepare();
#ifdef GE_LANE
	// Task ge-lane: a list with lane runs the GX pass can't draw (or not GxFast any more) is CPU
	// geometry again, gated again; the lane stays off for a while (it would only cost here).
	if (!geomPass && gfx3d.polylist && s_lanes[ge_listIdx(gfx3d.polylist)].nr) {
		GE_LANE_STAT(0);
		ge_laneMaterializeFlushed();
		if (!gxDs3dLateRefused()) s_laneBackoff = GE_LANE_BACKOFF;   // (the opaque runs are not to blame)
		GXFB(lane++);
		geomPass = !gxRenderModeIsSoftware() && gxDs3dGeomFramePrepare();
	}
#endif

	// GxFast only: see gxDsA3dScan() for the bounded edge-pixel inexactness this carries.
	if (gxRenderModeIsFast() && geomPass) {
		s_rasterDeferred = true;
#ifdef DSA_RASTERSKIP_STATS
		++s_rsDeferred;
		if ((g_gfx3dRenderSeq & 63) == 0)
			harness_profile_emitf("rasterskip seq=%u deferred=%u dropped=%u resolved=%u lazy=%u why: line=%u remap=%u flush=%u cap=%u",
			                      (unsigned)g_gfx3dRenderSeq, (unsigned)s_rsDeferred, (unsigned)s_rsDropped, (unsigned)s_rsResolved, (unsigned)s_rsLazy,
			                      (unsigned)s_rsWhy[7], (unsigned)s_rsWhy[8], (unsigned)s_rsWhy[9], (unsigned)s_rsWhy[6]);
#endif
		gxDsEngineA3dEarlyTex();   // Task sm64s-early: the texture-form pass, drawn now
		return;
	}

	GXFB(cpu++);
	{ PZ_SCOPE(PZ_GPU_RENDER); PZ_SUB_CLS(4); gpu3D->NDS_3D_Render(); }
}

//#define _3D_LOG

// Differential JIT builds compare the commands an I/O shortcut sends with the generic path's
// (jit/jit_differential.h); a dry run only records them.
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
#define JIT_DIFF_GX(port, val) if (jitDiffGx(port, val)) return;
#else
#define JIT_DIFF_GX(port, val)
#endif

void gfx3d_sendCommandToFIFO(u32 val){
	JIT_DIFF_GX(0x400, val)
	if (gxf_hardware.receiveParam(val)) { GFX_FIFOpushedOne(); return; }
	gxf_hardware.receive<false>(val);
}

// Task gespeed: DmaController::doCopy()'s GXFIFO fast path (Task fifobatch), moved here so the
// per-word unpack and FIFO push inline into the copy loop. Same reads, I/O page stores and
// FIFO pushes, in the same order, as calling gfx3d_sendCommandToFIFO() per word.
// (Task mkds-dma: out of line and not unrolled, so the block loop gets its own registers;
// inlined into the DMA sequencer item under LTO, or with the packed-word loop unrolled, GCC
// kept the front command and the FIFO pointers in CTR / LR and on the stack)
__attribute__((noinline, optimize("no-unroll-loops"))) void gfx3d_sendCommandBlockToFIFO(u32 src, u32 srcinc, u32 dst, u32 dstinc, s32 todo){
	u32 *io = (u32 *)MMU.MMU_MEM[ARMCPU_ARM9][0x40];
	GFX_FIFObatchBegin();
	if (gxFIFO.size + 4u*(u32)todo < HACK_GXIFO_SIZE)
	{
		// Task gedma: the block loop is GXF_Hardware::receiveBlock() (see there).
		// (Task mkds-dma: without a ring wrap inside the block, the pushes skip the wrap test)
		const bool wrap = gxFIFO.tail + 4u*(u32)todo >= HACK_GXIFO_SIZE;
		if (dstinc == 0) { if (wrap) gxf_hardware.receiveBlock<true, true>(src, srcinc, dst, dstinc, (u32)todo, io);
		                   else      gxf_hardware.receiveBlock<true, false>(src, srcinc, dst, dstinc, (u32)todo, io); }
		else             { if (wrap) gxf_hardware.receiveBlock<false, true>(src, srcinc, dst, dstinc, (u32)todo, io);
		                   else      gxf_hardware.receiveBlock<false, false>(src, srcinc, dst, dstinc, (u32)todo, io); }
	}
	else
	for(s32 i=todo; i>0; i--)
	{
		u32 temp = T1ReadLong_guaranteedAligned(MMU.MAIN_MEM, src & _MMU_MAIN_MEM_MASK32);
		io[(dst & 0xFFF) >> 2] = temp;
		gxf_hardware.receive<true>(temp);
		dst += dstinc;
		src += srcinc;
	}
	GFX_FIFObatchEnd();
}

// Task jit-ioport: one ARM9 block store's n words to GXFIFO-port offsets off, off + 4, ..
// (all < 0x440), from the JIT. The same I/O-page stores and FIFO pushes, in the same order, as
// n gfx3d_sendCommandToFIFO() calls; the push events are batched as for a DMA block, which is
// exact here too (nothing runs between the stores of one instruction).
void gfx3d_sendCommandWordsToFIFO(u32 off, const u32 *vals, u32 n){
	GFX_FIFObatchBegin();
	for (u32 i = 0; i < n; i++)
	{
		T1WriteLong(MMU.ARM9_REG, off + 4*i, vals[i]);
#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)
		jitDiffGx(0x400, vals[i]);
#endif
		if (!gxf_hardware.receiveParam(vals[i])) gxf_hardware.receive<true>(vals[i]);
	}
	GFX_FIFObatchEnd();
}

void gfx3d_sendCommand(u32 cmd, u32 param){
	cmd = (cmd & 0x01FF) >> 2;
	JIT_DIFF_GX(cmd, param)

	//printf("gxFIFO: send 0x%02X: val=0x%08X, size=%03i (direct)\n", cmd, param, gxFIFO.size);

#ifdef _3D_LOG
	INFO("gxFIFO: send 0x%02X: val=0x%08X, pipe %02i, fifo %03i (direct)\n", cmd, param, gxPIPE.tail, gxFIFO.tail);
#endif
#if 1
	GFX_FIFOsend(cmd, param);
#else
	switch (cmd){
		case 0x10:		// MTX_MODE - Set Matrix Mode (W)
		case 0x11:		// MTX_PUSH - Push Current Matrix on Stack (W)
		case 0x12:		// MTX_POP - Pop Current Matrix from Stack (W)
		case 0x13:		// MTX_STORE - Store Current Matrix on Stack (W)
		case 0x14:		// MTX_RESTORE - Restore Current Matrix from Stack (W)
		case 0x15:		// MTX_IDENTITY - Load Unit Matrix to Current Matrix (W)
		case 0x16:		// MTX_LOAD_4x4 - Load 4x4 Matrix to Current Matrix (W)
		case 0x17:		// MTX_LOAD_4x3 - Load 4x3 Matrix to Current Matrix (W)
		case 0x18:		// MTX_MULT_4x4 - Multiply Current Matrix by 4x4 Matrix (W)
		case 0x19:		// MTX_MULT_4x3 - Multiply Current Matrix by 4x3 Matrix (W)
		case 0x1A:		// MTX_MULT_3x3 - Multiply Current Matrix by 3x3 Matrix (W)
		case 0x1B:		// MTX_SCALE - Multiply Current Matrix by Scale Matrix (W)
		case 0x1C:		// MTX_TRANS - Mult. Curr. Matrix by Translation Matrix (W)
		case 0x20:		// COLOR - Directly Set Vertex Color (W)
		case 0x21:		// NORMAL - Set Normal Vector (W)
		case 0x22:		// TEXCOORD - Set Texture Coordinates (W)
		case 0x23:		// VTX_16 - Set Vertex XYZ Coordinates (W)
		case 0x24:		// VTX_10 - Set Vertex XYZ Coordinates (W)
		case 0x25:		// VTX_XY - Set Vertex XY Coordinates (W)
		case 0x26:		// VTX_XZ - Set Vertex XZ Coordinates (W)
		case 0x27:		// VTX_YZ - Set Vertex YZ Coordinates (W)
		case 0x28:		// VTX_DIFF - Set Relative Vertex Coordinates (W)
		case 0x29:		// POLYGON_ATTR - Set Polygon Attributes (W)
		case 0x2A:		// TEXIMAGE_PARAM - Set Texture Parameters (W)
		case 0x2B:		// PLTT_BASE - Set Texture Palette Base Address (W)
		case 0x30:		// DIF_AMB - MaterialColor0 - Diffuse/Ambient Reflect. (W)
		case 0x31:		// SPE_EMI - MaterialColor1 - Specular Ref. & Emission (W)
		case 0x32:		// LIGHT_VECTOR - Set Light's Directional Vector (W)
		case 0x33:		// LIGHT_COLOR - Set Light Color (W)
		case 0x34:		// SHININESS - Specular Reflection Shininess Table (W)
		case 0x40:		// BEGIN_VTXS - Start of Vertex List (W)
		case 0x41:		// END_VTXS - End of Vertex List (W)
		case 0x60:		// VIEWPORT - Set Viewport (W)
		case 0x70:		// BOX_TEST - Test if Cuboid Sits inside View Volume (W)
		case 0x71:		// POS_TEST - Set Position Coordinates for Test (W)
		case 0x72:		// VEC_TEST - Set Directional Vector for Test (W)
			//printf("mmu: sending %02X: %08X\n", cmd,param);
			GFX_FIFOsend(cmd, param);
			break;
		case 0x50:		// SWAP_BUFFERS - Swap Rendering Engine Buffer (W)
			//printf("mmu: sending %02X: %08X\n", cmd,param);
			GFX_FIFOsend(cmd, param);
			break;
		default:
			INFO("Unknown 3D command %03X with param 0x%08X (directport)\n", cmd, param);
			break;
	}
#endif
}



void gfx3d_Control(u32 v){
	control = v;
}

//--------------
//other misc stuff
//--DCN: Never used!
/*
void gfx3d_glGetMatrix(unsigned int m_mode, int index, float* dest)
{
	//if(index == -1)
	//{
	//	MatrixCopy(dest, mtxCurrent[m_mode]);
	//	return;
	//}

	//MatrixCopy(dest, MatrixStackGetPos(&mtxStack[m_mode], index));
	s32* src;
	if(index==-1)
		src = mtxCurrent[m_mode];
	else src=MatrixStackGetPos(&mtxStack[m_mode],index);
	for(int i=0;i<16;i++)
		dest[i] = src[i]/4096.0f;
}
//*/

void gfx3d_glGetLightDirection(unsigned int index, unsigned int* dest){
	*dest = lightDirection[index];
}

void gfx3d_glGetLightColor(unsigned int index, unsigned int* dest){
	*dest = lightColor[index];
}

void gfx3d_GetLineData(int line, u8** dst){
	gfx3d_skipRelease(SKIP3D_R_LINE);
	RS_WHY(7); gfx3d_ensureRendered();
	*dst = gfx3d_convertedScreen+((line)<<(8+2));
}

void gfx3d_GetLineData15bpp(int line, u16** dst){
	//TODO - this is not very thread safe!!!
	static u16 buf[256];
	*dst = buf;

	gfx3d_skipRelease(SKIP3D_R_LINE);
#ifdef DSA_RASTERSKIP_STATS
	RS_WHY(6); gfx3d_ensureRendered();   // counted as a capture, not a GetLineData
#endif
	u8* lineData;
	gfx3d_GetLineData(line, &lineData);
	for(int i=0;i<256;i++){
#if 1
		COLOR32 color;
		color.val = (*(u32 *)&lineData[i*4]);
		buf[i] = R6G6B6TORGB15(color.bits.red, color.bits.green, color.bits.blue) | (color.bits.alpha == 0 ? 0 : 0x8000);
#else
		const u8 r = lineData[i*4+0];
		const u8 g = lineData[i*4+1];
		const u8 b = lineData[i*4+2];
		const u8 a = lineData[i*4+3];
		buf[i] = R6G6B6TORGB15(r, g, b) | (a == 0 ? 0 : 0x8000);
#endif
	}
}


//http://www.opengl.org/documentation/specs/version1.1/glspec1.1/node17.html
//talks about the state required to process verts in quadlists etc. helpful ideas.
//consider building a little state structure that looks exactly like this describes

SFORMAT SF_GFX3D[]={
	{ "GCTL", 4, 1, &control}, // no longer regenerated indirectly, see comment in loadstate()
	{ "GPAT", 4, 1, &polyAttr},
	{ "GPAP", 4, 1, &polyAttrPending},
	{ "GINB", 4, 1, &inBegin},
	{ "GTFM", 4, 1, &textureFormat},
	{ "GTPA", 4, 1, &texturePalette},
	{ "GMOD", 4, 1, &mode},
	{ "GMTM", 4,16, mtxTemporal},
	{ "GMCU", 4,64, mtxCurrent},
	{ "ML4I", 1, 1, &ML4x4ind},
	{ "ML3I", 1, 1, &ML4x3ind},
	{ "MM4I", 1, 1, &MM4x4ind},
	{ "MM3I", 1, 1, &MM4x3ind},
	{ "MMxI", 1, 1, &MM3x3ind},
	{ "GSCO", 4, 1, u16coord},
	{ "GCOI", 1, 1, &coordind},
	{ "GVFM", 4, 1, &vtxFormat},
	{ "GTRN", 4, 4, trans},
	{ "GTRI", 1, 1, &transind},
	{ "GSCA", 4, 4, scale},
	{ "GSCI", 1, 1, &scaleind},
	{ "G_T_", 4, 1, &currentTexCoord.t},
	{ "G_S_", 4, 1, &currentTexCoord.s},
	{ "GL_T", 4, 1, &lastTexCoord.t},
	{ "GL_S", 4, 1, &lastTexCoord.s},
	{ "GLCM", 4, 1, &clCmd},
	{ "GLIN", 4, 1, &clInd},
	{ "GLI2", 4, 1, &clInd2},
	{ "GLSB", 4, 1, &isSwapBuffers},
	{ "GLBT", 4, 1, &BTind},
	{ "GLPT", 4, 1, &PTind},
	{ "GLPC", 4, 4, PTcoords},
	{ "GBTC", 2, 6, &BTcoords[0]},
	{ "GFHE", 4, 1, &gxFIFO.head},
	{ "GFTA", 4, 1, &gxFIFO.tail},
	{ "GFSZ", 4, 1, &gxFIFO.size},
	{ "GFCM", 1, HACK_GXIFO_SIZE, &gxFIFO.cmd[0]},
	{ "GFPM", 4, HACK_GXIFO_SIZE, &gxFIFO.param[0]},
	{ "GPHE", 1, 1, &gxPIPE.head},
	{ "GPTA", 1, 1, &gxPIPE.tail},
	{ "GPSZ", 1, 1, &gxPIPE.size},
	{ "GPCM", 1, 4, &gxPIPE.cmd[0]},
	{ "GPPM", 4, 4, &gxPIPE.param[0]},
	{ "GCOL", 1, 4, &colorRGB[0]},
	{ "GLCO", 4, 4, lightColor},
	{ "GLDI", 4, 4, lightDirection},
	{ "GMDI", 2, 1, &dsDiffuse},
	{ "GMAM", 2, 1, &dsAmbient},
	{ "GMSP", 2, 1, &dsSpecular},
	{ "GMEM", 2, 1, &dsEmission},
	{ "GFLP", 4, 1, &flushPending},
	{ "GDRP", 4, 1, &drawPending},
	{ "GSET", 4, 1, &gfx3d.enableTexturing},
	{ "GSEA", 4, 1, &gfx3d.enableAlphaTest},
	{ "GSEB", 4, 1, &gfx3d.enableAlphaBlending},
	{ "GSEX", 4, 1, &gfx3d.enableAntialiasing},
	{ "GSEE", 4, 1, &gfx3d.enableEdgeMarking},
	{ "GSEC", 4, 1, &gfx3d.enableClearImage},
	{ "GSEF", 4, 1, &gfx3d.enableFog},
	{ "GSEO", 4, 1, &gfx3d.enableFogAlphaOnly},
	{ "GFSH", 4, 1, &gfx3d.fogShift},
	{ "GSSH", 4, 1, &gfx3d.shading},
	{ "GSWB", 4, 1, &gfx3d.wbuffer},
	{ "GSSM", 4, 1, &gfx3d.sortmode},
	// SWAP_BUFFERS args: the first flush after a load takes sortmode/wbuffer from these
	{ "GFAF", 4, 1, &gfx3d.activeFlushCommand},
	{ "GFPF", 4, 1, &gfx3d.pendingFlushCommand},
	{ "GSAR", 1, 1, &gfx3d.alphaTestRef},
	{ "GSVP", 4, 1, &viewport},
	{ "GSCC", 4, 1, &gfx3d.clearColor},
	{ "GSCD", 4, 1, &gfx3d.clearDepth},
	{ "GSFC", 4, 4, &gfx3d.fogColor},
	{ "GSFO", 4, 1, &gfx3d.fogOffset},
	{ "GST2", 2, 32, gfx3d.u16ToonTable},
	{ "GSST", 4, 128, shininessTable},
	{ "GSSI", 4, 1, &shininessInd},
	//------------------------
	{ "GTST", 4, 1, &triStripToggle},
	{ "GTVC", 4, 1, &tempVertInfo.count},
	{ "GTVM", 4, 4, tempVertInfo.map},
	{ "GTVF", 4, 1, &tempVertInfo.first},
	{ "G3CX", 1, 4*256*192, gfx3d_convertedScreen},
	{ 0 }
};

//-------------savestate
void gfx3d_preloadstate()
{
	gfx3d_normEpochBump();
	s_dirMtxCheck = true;
	++s_shinGen;
	gfx3d_lightProductsDirty();
	// Marks the flush args so gfx3d_loadstate() can tell a state without GFAF/GFPF.
	gfx3d.activeFlushCommand = gfx3d.pendingFlushCommand = GFX3D_FLUSH_UNSAVED;
}

void gfx3d_presavestate(){
#ifdef GE_LANE
	// Task ge-lane: the state holds the list being built as CPU geometry. Before SF_GFX3D, which has the
	// strip state (tempVertInfo, triStripToggle) that replaying an open run leaves (see ge_laneSync).
	if (s_lane->nr) { GE_LANE_STAT(3); ge_laneMaterialize(listTwiddle, true); }
#endif
}

void gfx3d_savestate(EMUFILE* os){
	//version
	write32le(4,os);

	//dump the render lists
	OSWRITE(vertlist->count);
	for(int i=0;i<vertlist->count;i++)
		vertlist->list[i].save(os);
	OSWRITE(polylist->count);
	for(int i=0;i<polylist->count;i++)
		polylist->list[i].save(os);

	// every allocated entry: size is 2 for projection/texture, 32 for position/vector (entry 31 included)
	for(int i=0;i<4;i++){
		OSWRITE(mtxStack[i].position);
		for(int j=0;j<mtxStack[i].size*16;j++)
			OSWRITE(mtxStack[i].matrix[j]);
	}

	gxf_hardware.savestate(os);

	// evidently these need to be saved because we don't cache the matrix that would need to be used to properly regenerate them
	OSWRITE(cacheLightDirection);
	OSWRITE(cacheHalfVector);
}

bool gfx3d_loadstate(EMUFILE* is, int size){
	gfx3d_normEpochBump();
	s_dirMtxCheck = true;
	++s_shinGen;
	gfx3d_lightProductsDirty();
	++s_texVramGen;   // the state brings its own VRAM
	gxFifoPops++;     // ... and its own GXFIFO contents (gxstatQueuedBusy())
#ifndef DSA_GXGEOM_NOCLIPCODES
	s_vtxCodeOk = false;   // tempVertInfo.map comes from the state, s_vtxCode does not
#endif
	int version;
	if(read32le(&version,is) != 1) return false;
	if(size==8) version = 0;

	gfx3d_glPolygonAttrib_cache();
	gfx3d_glTexImage_cache();
	gfx3d_glLightDirection_cache(0);
	gfx3d_glLightDirection_cache(1);
	gfx3d_glLightDirection_cache(2);
	gfx3d_glLightDirection_cache(3);

	//jiggle the lists. and also wipe them. this is clearly not the best thing to be doing.
	listTwiddle = 0;
	polylist = polylists[listTwiddle];
	vertlist = vertlists[listTwiddle];
	skipReset();
#ifdef GE_LANE
	// Task ge-lane: no lane runs in either list; the loaded one records none (armed again at its flush)
	for (int i = 0; i < GE_LISTS; ++i) ge_laneReset(s_lanes[i]);
	s_lane = &s_lanes[listTwiddle];
	s_lane->armed = false;
	ge_ringRetire(-1, -1);
	s_laneRun = false;
	s_laneSlot = -1;
	s_laneMtxDirty = true;
	for (int i = 0; i < GE_LISTS; ++i) { s_laneProj[i].valid = false; s_laneProj[i].next = 0; }
#endif

	if(version>=1){
		OSREAD(vertlist->count);
		// Task heap: a state saved with the old 100000-entry list may hold more vertices than
		// VERTLIST_SIZE. Read them past the end into a scratch VERT and drop the in-progress
		// lists (the next SWAP_BUFFERS starts clean); the stream stays in step.
		bool vertOverflow = vertlist->count > VERTLIST_SIZE;
		for(int i=0;i<vertlist->count;i++)
		{
			VERT scratch;
			(i < VERTLIST_SIZE ? vertlist->list[i] : scratch).load(is);
		}
		OSREAD(polylist->count);
		bool polyOverflow = polylist->count > POLYLIST_SIZE;   // (only with such an old state, as above)
		for(int i=0;i<polylist->count;i++)
		{
			POLY scratch;
			if (i >= POLYLIST_SIZE) { scratch.load(is); continue; }
			polylist->list[i].load(is);
			// Task gespeed: the matrices aren't in the state (they never were: a loaded
			// polygon kept whatever its slot held). Zero, as in a fresh list.
			polylist->list[i].projMatrix = s_polyMtxZero.proj;
			polylist->list[i].mvMatrix = s_polyMtxZero.mv;
		}
		if(vertOverflow || polyOverflow)
			vertlist->count = polylist->count = 0;
	}
	ge_zeroFreshReset(true);   // Task gpu-ge: the loaded lists' bytes above count are not ours to zero
#ifdef GE_FLUSHKEYS
	// Task ge-opt: the sort keys of the loaded in-progress list, from its VERTs as
	// gfx3d_doFlush() computed them (the state's miny/maxy were never meant to be read).
	s_keyOpq = s_keyTr = 0;
	for (int i = 0; i < polylist->count; i++) {
		POLY &poly = polylist->list[i];
		const int n = poly.type < 4 ? poly.type : 4;
		float miny = 0, maxy = 0;
		for (int j = 0; j < n; j++) {
			const VERT &v = vertlist->list[poly.vertIndexes[j] < VERTLIST_SIZE ? poly.vertIndexes[j] : 0];
			const float verty = (v.y + v.w) / (2*v.w);
			if (j == 0) { miny = maxy = verty; }
			else { miny = min(miny, verty); maxy = max(maxy, verty); }
		}
		poly.miny = miny; poly.maxy = maxy;
		if (s_keyOpq + s_keyTr >= s_keyCap) continue;   // (over the cap: that flush takes the old path)
		YSortKey *k = poly.isTranslucent() ? &s_polyKeys[s_keyCap - 1 - s_keyTr++] : &s_polyKeys[s_keyOpq++];
		k->maxy = maxy; k->miny = miny; k->idx = i;
	}
#endif

	if(version>=2){
	
		for(int i=0;i<4;i++){
			OSREAD(mtxStack[i].position);
			for(int j=0;j<mtxStack[i].size*16;j++)
				OSREAD(mtxStack[i].matrix[j]);
		}
	}

	if(version>=3) {
		gxf_hardware.loadstate(is);
	}

	s_mtxIsEntry = -1;
	gfx3d.polylist = polylists[listTwiddle^1];
	gfx3d.vertlist = vertlists[listTwiddle^1];
	gfx3d.polylist->count=0;
	gfx3d.vertlist->count=0;
	polylist->dropped = gfx3d.polylist->dropped = 0;   // (not in the state: see ge_polyRejected)
	polylist->wCutN = gfx3d.polylist->wCutN = WCUT_MAX + 1;
	polylist->dropMinW = gfx3d.polylist->dropMinW = 0;
	polylist->mtxCount = 0;
	polylist->mtxOverflow = false;
	s_polyMtxDirty = true;

	if(version >= 4)
	{
		OSREAD(cacheLightDirection);
		OSREAD(cacheHalfVector);
	}

	// Older states have no GFAF/GFPF: take the flush args from the saved GSSM/GSWB (the flush
	// before the save), since games reissue the same SWAP_BUFFERS args every frame.
	if(gfx3d.activeFlushCommand == GFX3D_FLUSH_UNSAVED)
		gfx3d.activeFlushCommand = (gfx3d.sortmode ? 1 : 0) | (gfx3d.wbuffer ? 2 : 0);
	if(gfx3d.pendingFlushCommand == GFX3D_FLUSH_UNSAVED)
		gfx3d.pendingFlushCommand = gfx3d.activeFlushCommand;

	// The loaded G3CX is the frame to show; the snapshot is retaken at the next VBlank end.
	s_rasterDeferred = false;
	s_rasterGx = false;
	s_rasterLatchValid = false;

	return true;
}

//-------------------
//clipping
//-------------------

// this is optional for now in case someone has trouble with the new method
// or wants to toggle it to compare
#define OPTIMIZED_CLIPPING_METHOD

//#define CLIPLOG(X) printf(X);
//#define CLIPLOG2(X,Y,Z) printf(X,Y,Z);
#define CLIPLOG(X)
#define CLIPLOG2(X,Y,Z)

template<typename T>
static T interpolate(const float ratio, const T& x0, const T& x1) {
	return (T)(x0 + (float)(x1-x0) * (ratio));
}


//http://www.cs.berkeley.edu/~ug/slide/pipeline/assignments/as6/discussion.shtml
#ifdef OPTIMIZED_CLIPPING_METHOD
template<int coord, int which> static FORCEINLINE VERT clipPoint(VERT* inside, VERT* outside)
#else
static FORCEINLINE VERT clipPoint(VERT* inside, VERT* outside, int coord, int which)
#endif
{
	VERT ret;

	float coord_inside = inside->coord[coord];
	float coord_outside = outside->coord[coord];
	float w_inside = inside->coord[3];
	float w_outside = outside->coord[3];

	if(which==-1) {
		w_outside = -w_outside;
		w_inside = -w_inside;
	}
	
	float t = (coord_inside - w_inside)/ ((w_outside-w_inside) - (coord_outside-coord_inside));
	

#define INTERP(X) ret . X = interpolate(t, inside-> X ,outside-> X )
	
	INTERP(coord[0]); INTERP(coord[1]); INTERP(coord[2]); INTERP(coord[3]);
	INTERP(texcoord[0]); INTERP(texcoord[1]);

	if(CommonSettings.GFX3D_HighResolutionInterpolateColor){
		INTERP(fcolor[0]); INTERP(fcolor[1]); INTERP(fcolor[2]);
	}
	else{
		INTERP(color[0]); INTERP(color[1]); INTERP(color[2]);
		ret.color_to_float();
	}

	//this seems like a prudent measure to make sure that math doesnt make a point pop back out
	//of the clip volume through interpolation
	if(which==-1)
		ret.coord[coord] = -ret.coord[3];
	else
		ret.coord[coord] = ret.coord[3];

	return ret;
}

#ifdef OPTIMIZED_CLIPPING_METHOD

#define MAX_SCRATCH_CLIP_VERTS (4*6 + 40)
static VERT scratchClipVerts [MAX_SCRATCH_CLIP_VERTS];
static int numScratchClipVerts = 0;
// A non-planar (skew) quad can cross a clip plane more than twice and outgrow the scratch pool
// or the 10-vertex output (convex input cannot). The excess vertices are dropped, like
// gx_ds_3d_render.cpp's gxDs3dClipFast(), instead of overrunning the buffers.

template <int coord, int which, class Next>
class ClipperPlane{
public:
	ClipperPlane(Next& next) : m_next(next) {}

	void init(VERT* verts){
		m_prevVert =  NULL;
		m_firstVert = NULL;
		m_next.init(verts);
	}

	void clipVert(VERT* vert){
		if(m_prevVert)
			this->clipSegmentVsPlane(m_prevVert, vert);
		else
			m_firstVert = vert;
		m_prevVert = vert;
	}

	// closes the loop and returns the number of clipped output verts
	int finish(){
		this->clipVert(m_firstVert);
		return m_next.finish();
	}

private:

	VERT* m_prevVert;
	VERT* m_firstVert;
	Next& m_next;

	FORCEINLINE void clipSegmentVsPlane(VERT* vert0, VERT* vert1){
		float* vert0coord = vert0->coord;
		float* vert1coord = vert1->coord;
		bool out0, out1;
		if(which==-1)
			out0 = vert0coord[coord] < -vert0coord[3];
		else
			out0 = vert0coord[coord] > vert0coord[3];
		if(which==-1)
			out1 = vert1coord[coord] < -vert1coord[3];
		else
			out1 = vert1coord[coord] > vert1coord[3];

		//CONSIDER: should we try and clip things behind the eye? does this code even successfully do it? not sure.
		//if(coord==2 && which==1) {
		//	out0 = vert0coord[2] < 0;
		//	out1 = vert1coord[2] < 0;
		//}

		//both outside: insert no points
		//if(out0 && out1) {
		//	CLIPLOG(" both outside\n");
		//}

		//both inside: insert the next point
		if(!out0 && !out1){
			//CLIPLOG(" both inside\n");
			m_next.clipVert(vert1);
		}

		//exiting volume: insert the clipped point
		if(!out0 && out1){
			//CLIPLOG(" exiting\n");
			if((u32)numScratchClipVerts >= MAX_SCRATCH_CLIP_VERTS) return;
			scratchClipVerts[numScratchClipVerts] = clipPoint<coord, which>(vert0,vert1);
			m_next.clipVert(&scratchClipVerts[numScratchClipVerts++]);
		}

		//entering volume: insert clipped point and the next (interior) point
		if(out0 && !out1) {
			//CLIPLOG(" entering\n");
			if((u32)numScratchClipVerts >= MAX_SCRATCH_CLIP_VERTS) return;
			scratchClipVerts[numScratchClipVerts] = clipPoint<coord, which>(vert1,vert0);
			m_next.clipVert(&scratchClipVerts[numScratchClipVerts++]);
			m_next.clipVert(vert1);
		}
	}
};

class ClipperOutput{
public:
	void init(VERT* verts){
		m_nextDestVert = verts;
		m_numVerts = 0;
	}
	void clipVert(VERT* vert){
		if((u32)m_numVerts >= MAX_CLIPPED_VERTS) return;
		*m_nextDestVert++ = *vert;
		m_numVerts++;
	}
	int finish(){
		return m_numVerts;
	}
private:
	VERT* m_nextDestVert;
	int m_numVerts;
};

// see "Template juggling with Sutherland-Hodgman" http://www.codeguru.com/cpp/misc/misc/graphics/article.php/c8965__2/
// for the idea behind setting things up like this.
static ClipperOutput clipperOut;
typedef ClipperPlane<2, 1,ClipperOutput> Stage6; static Stage6 clipper6 (clipperOut); // back plane //TODO - we need to parameterize back plane clipping
typedef ClipperPlane<2,-1,Stage6> Stage5;        static Stage5 clipper5 (clipper6); // front plane
typedef ClipperPlane<1, 1,Stage5> Stage4;        static Stage4 clipper4 (clipper5); // top plane
typedef ClipperPlane<1,-1,Stage4> Stage3;        static Stage3 clipper3 (clipper4); // bottom plane
typedef ClipperPlane<0, 1,Stage3> Stage2;        static Stage2 clipper2 (clipper3); // right plane
typedef ClipperPlane<0,-1,Stage2> Stage1;        static Stage1 clipper  (clipper2); // left plane

void GFX3D_Clipper::clipPoly(POLY* poly, VERT** verts){
	//CLIPLOG("==Begin poly==\n");

	int type = poly->type;
	numScratchClipVerts = 0;

	clipper.init(clippedPolys[clippedPolyCounter].clipVerts);
	for(int i=0;i<type;i++)
		clipper.clipVert(verts[i]);
	int outType = clipper.finish();

	if(outType < 3)
	{
		//a totally clipped poly. discard it.
		//or, a degenerate poly. we're not handling these right now
	}
	else
	{
		clippedPolys[clippedPolyCounter].type = outType;
		clippedPolys[clippedPolyCounter].poly = poly;
		clippedPolyCounter++;
	}
}

void GFX3D_Clipper::clipSegmentVsPlane(VERT** verts, const int coord, int which){
	// not used (it's probably ok to delete this function)
	assert(0);
}

void GFX3D_Clipper::clipPolyVsPlane(const int coord, int which){
	// not used (it's probably ok to delete this function)
	assert(0);
}

#else // if not OPTIMIZED_CLIPPING_METHOD:

FORCEINLINE void GFX3D_Clipper::clipSegmentVsPlane(VERT** verts, const int coord, int which){
	bool out0, out1;
	if(which==-1)
		out0 = verts[0]->coord[coord] < -verts[0]->coord[3];
	else
		out0 = verts[0]->coord[coord] > verts[0]->coord[3];
	if(which==-1)
		out1 = verts[1]->coord[coord] < -verts[1]->coord[3];
	else
		out1 = verts[1]->coord[coord] > verts[1]->coord[3];

	//CONSIDER: should we try and clip things behind the eye? does this code even successfully do it? not sure.
	//if(coord==2 && which==1) {
	//	out0 = verts[0]->coord[2] < 0;
	//	out1 = verts[1]->coord[2] < 0;
	//}

	//both outside: insert no points
	//if(out0 && out1) {
	//	CLIPLOG(" both outside\n");
	//}

	//both inside: insert the first point
	if(!out0 && !out1){
		//CLIPLOG(" both inside\n");
		outClippedPoly.clipVerts[outClippedPoly.type++] = *verts[1];
	}

	//exiting volume: insert the clipped point and the first (interior) point
	if(!out0 && out1){
		//CLIPLOG(" exiting\n");
		outClippedPoly.clipVerts[outClippedPoly.type++] = clipPoint(verts[0],verts[1], coord, which);
	}

	//entering volume: insert clipped point
	if(out0 && !out1) {
		//CLIPLOG(" entering\n");
		outClippedPoly.clipVerts[outClippedPoly.type++] = clipPoint(verts[1],verts[0], coord, which);
		outClippedPoly.clipVerts[outClippedPoly.type++] = *verts[1];
	}
}

FORCEINLINE void GFX3D_Clipper::clipPolyVsPlane(const int coord, int which){
	outClippedPoly.type = 0;
	//CLIPLOG2("Clipping coord %d against %f\n",coord,x);
	for(int i=0;i<tempClippedPoly.type;i++)
	{
		VERT* testverts[2] = {&tempClippedPoly.clipVerts[i],&tempClippedPoly.clipVerts[(i+1)%tempClippedPoly.type]};
		clipSegmentVsPlane(testverts, coord, which);
	}

	//this doesnt seem to help any. leaving it until i decide to get rid of it
	//int j = index_start_table[tempClippedPoly.type-3];
	//for(int i=0;i<tempClippedPoly.type;i++,j+=2)
	//{
	//	VERT* testverts[2] = {&tempClippedPoly.clipVerts[index_lookup_table[j]],&tempClippedPoly.clipVerts[index_lookup_table[j+1]]};
	//	clipSegmentVsPlane(testverts, coord, which);
	//}

	tempClippedPoly = outClippedPoly;
}


void GFX3D_Clipper::clipPoly(POLY* poly, VERT** verts){
	int type = poly->type;

	//CLIPLOG("==Begin poly==\n");

	tempClippedPoly.clipVerts[0] = *verts[0];
	tempClippedPoly.clipVerts[1] = *verts[1];
	tempClippedPoly.clipVerts[2] = *verts[2];
	if(type==4)
		tempClippedPoly.clipVerts[3] = *verts[3];


	tempClippedPoly.type = type;

	clipPolyVsPlane(0, -1);
	clipPolyVsPlane(0, 1);
	clipPolyVsPlane(1, -1);
	clipPolyVsPlane(1, 1);
	clipPolyVsPlane(2, -1);
	clipPolyVsPlane(2, 1);
	//TODO - we need to parameterize back plane clipping


	if(tempClippedPoly.type < 3)
	{
		//a totally clipped poly. discard it.
		//or, a degenerate poly. we're not handling these right now
	}
	else
	{
		//TODO - build right in this list instead of copying
		clippedPolys[clippedPolyCounter] = tempClippedPoly;
		clippedPolys[clippedPolyCounter].poly = poly;
		clippedPolyCounter++;
	}

}
#endif

