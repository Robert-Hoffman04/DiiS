/*  Copyright (C) 2026 DiiS team

    This file is part of DiiS

    DiiS is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DiiS is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DiiS; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#include <gccore.h>
#include <string.h>

#include "types.h"
#include "SPU.h"
#include "spu_out.h"
#include "sndogc.h"
#include "lwp_entry.h"
#include "perf_run.h"
#include "hang_report.h"
#include "aud_rec.h"
#include "relaxed_timing.h"

// The audio interface plays one block after the other. Its interrupt comes when a block starts, and
// the address set then is that of the block after it. So of the three buffers one is playing, one
// is armed and one is free to be filled: nothing the DMA reads is ever written.
// (With two, the next sound went into the buffer that was playing and most of every block was heard
// 8 ms early: all of it after the first 1.2 ms in Dolphin, on a Wii whatever the CPU cache let out.)
// The interface wants the right sample first.
enum { FRAMES = 256, BLOCK = FRAMES * 4, BUFS = 3 };
static s16 s_buf[BUFS][FRAMES * 2] ATTRIBUTE_ALIGN(32);
static s16 s_silence[FRAMES * 2] ATTRIBUTE_ALIGN(32);

// Blocks are numbered; block k lies in s_buf[k % BUFS].
static volatile u32 s_armed;        // the block that plays next
static volatile u32 s_filled;       // the last block that is ready
static const s16 *s_next;           // what is armed
static volatile bool s_stop, s_muted;
static sem_t s_sem = LWP_SEM_NULL;
static lwp_t s_thread = LWP_THREAD_NULL;

volatile u32 g_audLate;             // blocks that were not ready in time (silence instead)

static void blockStarted()
{
	audRecBlock(s_next, BLOCK);
	const u32 k = s_armed + 1;
	const bool ready = (s32)(s_filled - k) >= 0;
	s_next = ready ? s_buf[k % BUFS] : s_silence;
	if (!ready) g_audLate++;
	AUDIO_InitDMA((u32)s_next, BLOCK);
	s_armed = k;
	LWP_SemPost(s_sem);
}

static void *audioThread(void *)
{
	prThreadIs("audio");
	hangWatchThread("audio");
	for (;;)
	{
		LWP_SemWait(s_sem);
		if (s_stop) return NULL;
		const u32 k = s_armed + 1;
		if ((s32)(s_filled - k) >= 0) continue;
		s16 *b = s_buf[k % BUFS];
		const u32 bad = g_spuOut.dry + g_spuOut.repeated;
		if (s_muted) memset(b, 0, BLOCK);
		else
		{
			spuOutPull(b, FRAMES);
			u32 *p = (u32 *)b;
			for (u32 i = 0; i < FRAMES; i++) p[i] = p[i] << 16 | p[i] >> 16;
		}
		RTD(rtdAudio(FRAMES, bad == g_spuOut.dry + g_spuOut.repeated ? FRAMES : 0);)
#ifdef DIIS_PERFRUN
		g_prAudReq += FRAMES;
		if (bad == g_spuOut.dry + g_spuOut.repeated) g_prAudGot += FRAMES;
#else
		(void)bad;
#endif
		DCFlushRange(b, BLOCK);
		s_filled = k;
	}
}

static int ogcInit()
{
	// The samples go straight to the audio interface's DMA; the DSP is not used.
	AUDIO_Init(NULL);
	AUDIO_StopDMA();
	AUDIO_SetDSPSampleRate(AI_SAMPLERATE_48KHZ);

	memset(s_buf, 0, sizeof(s_buf));
	DCFlushRange(s_buf, sizeof(s_buf));
	DCFlushRange(s_silence, sizeof(s_silence));
	s_armed = 0; s_filled = 1;
	s_next = s_buf[0];
	s_stop = s_muted = false;
	if (LWP_SemInit(&s_sem, 0, 16) < 0) return -1;
	if (LWP_CreateThread(&s_thread, lwpEntry<audioThread>, NULL, NULL, 0, 67) < 0)
	{
		LWP_SemDestroy(s_sem); s_sem = LWP_SEM_NULL; s_thread = LWP_THREAD_NULL;
		return -1;
	}
	AUDIO_RegisterDMACallback(blockStarted);
	AUDIO_InitDMA((u32)s_next, BLOCK);
	AUDIO_StartDMA();
	return 0;
}

static void ogcDeInit()
{
	AUDIO_RegisterDMACallback(NULL);
	AUDIO_StopDMA();
	if (s_thread == LWP_THREAD_NULL) return;
	s_stop = true;
	LWP_SemPost(s_sem);
	LWP_JoinThread(s_thread, NULL);
	s_thread = LWP_THREAD_NULL;
	LWP_SemDestroy(s_sem);
	s_sem = LWP_SEM_NULL;
}

static void ogcMute() { s_muted = true; }
static void ogcUnMute() { spuOutReset(); s_muted = false; }

SoundInterface_struct SNDOGC = { SNDCORE_OGC, "OGC Sound Interface", ogcInit, ogcDeInit, ogcMute, ogcUnMute };
