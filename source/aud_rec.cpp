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

#include "aud_rec.h"

#ifdef DIIS_AUTO_PLAYLIST
#include <gccore.h>
#include <malloc.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ogc/lwp_watchdog.h>
#include "SPU.h"
#include "sndogc.h"
#include "spu_out.h"

struct Block { u32 time, at, bytes, fill, repeated, skipped, dry, late; };   // at: offset in audio.raw

enum { LINES = 48 };                     // 32-byte lines of a block, at most
static u8 *s_mem;
static Block *s_blk;
static u32 (*s_sum)[LINES];              // a hash of every line as it was when the block started
static u32 s_size, s_n, s_blkN, s_blkCap;
static volatile bool s_on;
static const u8 *s_cur;                  // the block that plays, uncached
static u32 s_curBytes, s_done;           // how much of it is recorded
static syswd_t s_alarm = SYS_WD_NULL;

static void take(u32 upTo)
{
	if (!s_cur || upTo <= s_done) return;
	const u32 n = upTo - s_done;
	if (s_n + n <= s_size) { memcpy(s_mem + s_n, s_cur + s_done, n); s_n += n; }
	s_done = upTo;
}

static void tick(syswd_t, void *)
{
	if (!s_on || !s_cur) return;
	const u32 left = AUDIO_GetDMABytesLeft();
	if (left <= s_curBytes) take((s_curBytes - left) & ~31u);
}

void audRecBlock(const void *starts, u32 bytes)
{
	if (!s_on) return;
	take(s_curBytes);
	s_cur = starts ? (const u8 *)MEM_K0_TO_K1(starts) : NULL;
	s_curBytes = bytes;
	s_done = 0;
	if (s_blkN < s_blkCap)
	{
		Block &b = s_blk[s_blkN++];
		b.time = (u32)gettime(); b.at = s_n; b.bytes = bytes;
		// Nothing has been able to change the block since it was armed: this is what should be heard.
		for (u32 i = 0; s_cur && i < bytes / 32 && i < LINES; i++)
		{
			const u32 *w = (const u32 *)(s_cur + i * 32);
			u32 h = 0;
			for (int k = 0; k < 8; k++) h = (h << 5 | h >> 27) ^ w[k];
			s_sum[s_blkN - 1][i] = h;
		}
		b.fill = g_spuOut.fill; b.repeated = g_spuOut.repeated; b.skipped = g_spuOut.skipped; b.dry = g_spuOut.dry; b.late = g_audLate;
	}
}

void audRecBegin(u32 seconds)
{
	audRecEnd(NULL);
	s_size = seconds * 192000;
	s_blkCap = s_size / 1024 + 16;
	s_mem = (u8 *)memalign(32, s_size);
	s_blk = (Block *)memalign(32, s_blkCap * sizeof(Block));
	s_sum = (u32 (*)[LINES])calloc(s_blkCap, sizeof(*s_sum));
	if (!s_mem || !s_blk || !s_sum) { audRecEnd(NULL); return; }
	s_n = s_blkN = 0; s_cur = NULL;
	if (s_alarm == SYS_WD_NULL) SYS_CreateAlarm(&s_alarm);
	struct timespec tv = { 0, 500000 };
	SYS_SetPeriodicAlarm(s_alarm, &tv, &tv, tick, NULL);
	s_on = true;
}

void audRecEnd(const char *dir)
{
	const bool was = s_on;
	s_on = false;
	if (was) SYS_CancelAlarm(s_alarm);
	if (was && dir)
	{
		char path[256];
		snprintf(path, sizeof(path), "%saudio.raw", dir);
		FILE *f = fopen(path, "wb");
		if (f) { fwrite(s_mem, 1, s_n, f); fclose(f); }
		snprintf(path, sizeof(path), "%saudio.blk", dir);
		f = fopen(path, "wb");
		if (f) { fwrite(s_blk, sizeof(Block), s_blkN, f); fclose(f); }
		snprintf(path, sizeof(path), "%saudio.sum", dir);
		f = fopen(path, "wb");
		if (f) { fwrite(s_sum, sizeof(*s_sum), s_blkN, f); fclose(f); }
	}
	free(s_mem); free(s_blk); free(s_sum);
	s_mem = NULL; s_blk = NULL; s_sum = NULL;
}
#endif
