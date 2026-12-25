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

#include <string.h>
#include <math.h>
#include "spu_out.h"

SpuOutStats g_spuOut;

enum
{
	RING = 8192,                  // stereo samples, a power of two
	ROOM = 1024,                  // kept behind the read position, for joins that go back
	TAPS = 8, PHASES = 128,       // the resampling filter
	JOIN = 128,                   // length of a cross-fade
	MATCH = 256,                  // compared around a join
	LAG_MIN = 264, LAG_MAX = 760, // how far a join goes (more than a block, so one per block always suffices)
	WIN = 32,                     // blocks the lowest fill is taken over
	FADE = 64,
};

static s16 s_ring[RING][2];
static volatile u32 s_w;          // written by the emulation only
static volatile u32 s_r;          // written by the audio thread only
static volatile u32 s_rate = 32728498, s_resets;

// audio thread
static u32 s_frac;                // position between two samples, 0.24
static s16 s_hist[TAPS][2];       // the last samples taken, oldest first
static u32 s_seenResets, s_stall, s_lastW, s_blocks, s_lowNow, s_low;
static enum { SILENT, FADE_IN, PLAY, PAUSED } s_state = SILENT;
static volatile bool s_pause;
static s16 s_coef[PHASES][TAPS];
static bool s_coefReady;

//--------------------------------------------------------------- emulation thread

void spuOutReset() { s_resets++; }
void spuOutPause(bool on) { s_pause = on; }
void spuOutSetRate(u32 mHz) { s_rate = mHz; }

void spuOutPush(const s16 *lr, u32 n)
{
	u32 w = s_w;
	const u32 room = RING - ROOM - (w - s_r);
	if ((s32)room < (s32)n) { g_spuOut.dropped += n; return; }    // nobody plays it, or much faster than real time
	const u32 at = w % RING, a = RING - at < n ? RING - at : n;
	memcpy(s_ring[at], lr, a * 4);
	if (a < n) memcpy(s_ring[0], lr + a * 2, (n - a) * 4);
	s_w = w + n;
}

//--------------------------------------------------------------- audio thread

// Windowed sinc, Q14, every phase adds up to 1.
static void makeFilter()
{
	for (int p = 0; p < PHASES; p++)
	{
		double c[TAPS], sum = 0;
		for (int t = 0; t < TAPS; t++)
		{
			const double x = t - (TAPS / 2 - 1) - (double)p / PHASES, y = x * 0.94 * M_PI, w = x / (TAPS / 2);
			c[t] = (fabs(y) < 1e-9 ? 1 : sin(y) / y) * (fabs(w) >= 1 ? 0 : 0.42 + 0.5 * cos(M_PI * w) + 0.08 * cos(2 * M_PI * w));
			sum += c[t];
		}
		int total = 0;
		for (int t = 0; t < TAPS; t++) total += s_coef[p][t] = (s16)floor(c[t] / sum * 16384 + 0.5);
		s_coef[p][TAPS / 2 - 1 + (p >= PHASES / 2)] += 16384 - total;
	}
	s_coefReady = true;
}

// The distance (LAG_MIN..LAG_MAX) at which the sound around `at` is most like itself, back or ahead.
static u32 findLag(u32 at, int dir)
{
	enum { STEP = 4, N = MATCH / STEP, LAGS = (LAG_MAX - LAG_MIN) / STEP + 1 };
	static s16 ref[N], cand[N + LAGS];
	const u32 a = at - MATCH / 2;
	const u32 first = dir < 0 ? a - LAG_MIN - (LAGS - 1) * STEP : a + LAG_MIN;
	for (u32 i = 0; i < N + LAGS; i++)
	{
		const u32 i0 = first + i * STEP;
		s32 v = 0;
		for (u32 k = 0; k < STEP; k++) v += s_ring[(i0 + k) % RING][0] + s_ring[(i0 + k) % RING][1];
		cand[i] = v >> 3;
	}
	for (u32 i = 0; i < N; i++)
	{
		const u32 i0 = a + i * STEP;
		s32 v = 0;
		for (u32 k = 0; k < STEP; k++) v += s_ring[(i0 + k) % RING][0] + s_ring[(i0 + k) % RING][1];
		ref[i] = v >> 3;
	}
	u32 best = 0xFFFFFFFF, lag = LAG_MIN;
	for (int l = 0; l < LAGS; l++)
	{
		u32 sum = 0;
		for (int i = 0; i < N; i++) { const s32 d = ref[i] - cand[l + i]; sum += d < 0 ? -d : d; }
		if (sum < best) { best = sum; lag = dir < 0 ? LAG_MIN + (LAGS - 1 - l) * STEP : LAG_MIN + l * STEP; }
	}
	// to the sample
	u32 fine = lag; best = 0xFFFFFFFF;
	for (u32 l = lag - 3; l <= lag + 3; l++)
	{
		u32 sum = 0;
		const u32 b = dir < 0 ? a - l : a + l;
		for (u32 i = 0; i < MATCH; i += 3)
		{
			const s16 *x = s_ring[(a + i) % RING], *y = s_ring[(b + i) % RING];
			const s32 d = (x[0] + x[1]) - (y[0] + y[1]);
			sum += d < 0 ? -d : d;
		}
		if (sum < best) { best = sum; fine = l; }
	}
	return fine;
}

// The next n samples of the emulated sound, with a join in front when the ring asks for one.
static void takeSource(s16 (*d)[2], u32 n)
{
	u32 r = s_r;
	const u32 w = s_w;
	const u32 target = s_rate / 1000 * 8 / 1000;               // 8 ms

	if (s_pause || s_state == PAUSED)
	{
		if (s_pause)
		{
			// The block that fades out stays in the ring and is the one that fades in again.
			const s32 len = w - r < n ? w - r : n;
			const bool out = s_state == FADE_IN || s_state == PLAY;
			for (s32 i = 0; i < (s32)n; i++)
			{
				const s32 k = out && i < len ? len - i : 0;
				d[i][0] = k ? s_ring[(r + i) % RING][0] * k / len : 0;
				d[i][1] = k ? s_ring[(r + i) % RING][1] * k / len : 0;
			}
			if (s_state != SILENT) s_state = PAUSED;
			return;
		}
		s_state = w - r >= n + JOIN ? FADE_IN : SILENT;
		s_lastW = w; s_stall = 0;
	}
	if (s_seenResets != s_resets)
	{
		s_seenResets = s_resets;
		r = w;
		if (s_state != SILENT) s_state = SILENT;
	}
	s_stall = w == s_lastW ? s_stall + n : 0;
	s_lastW = w;
	if (s_state != SILENT && s_stall > s_rate / 1000 * 60 / 1000)   // the emulation stands still: fade out
	{
		const u32 have = w - r;
		for (u32 i = 0; i < n; i++)
		{
			const s32 k = i < FADE && i < have ? FADE - i : 0;
			d[i][0] = s_ring[(r + i) % RING][0] * k / FADE;
			d[i][1] = s_ring[(r + i) % RING][1] * k / FADE;
		}
		s_r = w;
		s_state = SILENT;
		return;
	}
	if (s_state == SILENT)
	{
		// start with enough for the uneven pace within a frame: 20 ms
		if (w - r >= s_rate / 1000 * 20 / 1000 + n) { s_state = FADE_IN; s_blocks = 0; s_low = s_lowNow = w - r; }
		else
		{
			// (after a reset: the last sample dies away in the filter's history)
			memset(d, 0, n * 4);
			s_r = r;
			g_spuOut.dry++;
			return;
		}
	}

	u32 have = w - r, i = 0;
	int dir = 0;
	if (have < n + JOIN) dir = -1;
	else if (s_low > target * 5 && have > n + LAG_MAX + MATCH) dir = 1;
	if (dir && have >= JOIN && (dir > 0 || s_state == PLAY))
	{
		const u32 lag = findLag(r, dir), b = dir < 0 ? r - lag : r + lag;
		for (; i < JOIN && i < n; i++)
			for (int c = 0; c < 2; c++)
				d[i][c] = (s_ring[(r + i) % RING][c] * (s32)(JOIN - i) + s_ring[(b + i) % RING][c] * (s32)i) / JOIN;
		r = b;
		if (dir < 0) g_spuOut.repeated++;
		else { g_spuOut.skipped++; s_low = s_low > lag ? s_low - lag : 0; s_lowNow = s_low; }
	}
	have = w - r;
	for (; i < n; i++)
	{
		if (i < have) { d[i][0] = s_ring[(r + i) % RING][0]; d[i][1] = s_ring[(r + i) % RING][1]; }
		else { d[i][0] = d[i][1] = 0; }
	}
	if (s_state == FADE_IN)
	{
		for (u32 k = 0; k < FADE && k < n; k++) { d[k][0] = d[k][0] * (s32)k / FADE; d[k][1] = d[k][1] * (s32)k / FADE; }
		s_state = PLAY;
	}
	r += n < have ? n : have;
	s_r = r;

	have = w - r;
	if (have < s_lowNow) s_lowNow = have;
	if (++s_blocks % WIN == 0) { s_low = s_lowNow; s_lowNow = have; }
	g_spuOut.fill = have; g_spuOut.fillMin = s_low;
}

void spuOutPull(s16 *lr, u32 n)
{
	static s16 src[TAPS + 1024][2];
	if (!s_coefReady) makeFilter();

	// Trim: 0.4 % faster or slower at most, and none while the lowest fill is between 8 and 32 ms.
	const s32 target = s_rate / 1000 * 8 / 1000;
	s32 adj = (s32)s_low < target ? (s32)s_low - target : (s32)s_low > target * 4 ? (s32)s_low - target * 4 : 0;
	adj = adj * 262 / target;                                   // 1/65536
	if (s_state != PLAY) adj = 0; else if (adj > 262) adj = 262; else if (adj < -262) adj = -262;
	const u32 step = (u32)((((u64)s_rate << 32) / (SPU_OUT_RATE * 1000ULL)) * (65536 + adj) >> 24);   // 8.24

	const u64 span = (u64)step * n + s_frac;
	const u32 take = (u32)(span >> 24);
	memcpy(src, s_hist, sizeof(s_hist));
	takeSource(src + TAPS, take);
	memcpy(s_hist, src + take, sizeof(s_hist));

	const s16 (*p)[2] = src;
	u32 frac = s_frac;
	for (u32 i = 0; i < n; i++)
	{
		const s16 *c = s_coef[frac >> 17], *x = p[0];
		s32 l = 1 << 13, r = 1 << 13;
		for (int t = 0; t < TAPS; t++) { l += c[t] * x[t * 2]; r += c[t] * x[t * 2 + 1]; }
		l >>= 14; r >>= 14;
		lr[i * 2]     = l > 0x7FFF ? 0x7FFF : l < -0x8000 ? -0x8000 : l;
		lr[i * 2 + 1] = r > 0x7FFF ? 0x7FFF : r < -0x8000 ? -0x8000 : r;
		frac += step;
		p += frac >> 24;
		frac &= 0xFFFFFF;
	}
	s_frac = frac;
}
