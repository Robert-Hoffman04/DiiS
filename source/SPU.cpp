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
#include <gccore.h>

#include "types.h"
#include "MMU.h"
#include "SPU.h"
#include "spu_out.h"
#include "mem.h"
#include "readwrite.h"
#include "armcpu.h"
#include "NDSSystem.h"
#ifdef DIIS_SPU_OLD
#include "spu_old.h"
#endif

static const u16 kStep[89] =
{
	0x0007, 0x0008, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E, 0x0010,
	0x0011, 0x0013, 0x0015, 0x0017, 0x0019, 0x001C, 0x001F, 0x0022, 0x0025,
	0x0029, 0x002D, 0x0032, 0x0037, 0x003C, 0x0042, 0x0049, 0x0050, 0x0058,
	0x0061, 0x006B, 0x0076, 0x0082, 0x008F, 0x009D, 0x00AD, 0x00BE, 0x00D1,
	0x00E6, 0x00FD, 0x0117, 0x0133, 0x0151, 0x0173, 0x0198, 0x01C1, 0x01EE,
	0x0220, 0x0256, 0x0292, 0x02D4, 0x031C, 0x036C, 0x03C3, 0x0424, 0x048E,
	0x0502, 0x0583, 0x0610, 0x06AB, 0x0756, 0x0812, 0x08E0, 0x09C3, 0x0ABD,
	0x0BD0, 0x0CFF, 0x0E4C, 0x0FBA, 0x114C, 0x1307, 0x14EE, 0x1706, 0x1954,
	0x1BDC, 0x1EA5, 0x21B6, 0x2515, 0x28CA, 0x2CDF, 0x315B, 0x364B, 0x3BB9,
	0x41B2, 0x4844, 0x4F7E, 0x5771, 0x602F, 0x69CE, 0x7462, 0x7FFF
};

enum { PCM8 = 0, PCM16 = 1, ADPCM = 2, PSG = 3 };
enum { BATCH = 64 };        // samples rendered at a time, at most
enum { AHEAD = 8 };         // samples a channel has read ahead of what it plays (its FIFO: see capSave())
enum { CAPSTEP = 16 };      // samples a capture and the channels that may play its buffer take turns at

struct Chan
{
	// decoded registers (chanDecode)
	u32 addr;
	s32 period;             // timer ticks (16.76 MHz) per sample of the channel
	u32 end, loop;          // in samples of the channel; end = PNT + LEN
	u8  format, repeat, hold, vol, pan, duty, shift, silent;   // vol, pan: 0..128; silent: PNT + LEN below 4 words
	// state
	u8  on, keyOn;
	s8  loopIdx, idx;       // IMA-ADPCM; loopIdx -1: not known, decode again (an older savestate)
	s32 phase;              // ticks since the last step; may be negative after a timer change
	s32 pos;                // the sample played; -3 .. -1 before the first one
	s32 val, loopVal;
	s16 out;
	u16 lfsr;
};
struct Capture
{
	u8  on, oneShot, pcm8, src;    // src: 0 = mixer, 2 = channel, 3 = channel + the next one
	u32 addr, bytes, pos;          // bytes; pos: where the next sample goes
	s32 phase;
};
// What the channel that plays a capture buffer read before the capture wrote over it: n samples from `at` on.
struct ReadAhead { u32 at, n; s16 s[AHEAD]; };

static Chan s_ch[16];
static Capture s_cap[2];
static ReadAhead s_ahead[2];       // of channels 1 and 3
static u8  s_master, s_on, s_selL, s_selR, s_mute1, s_mute3;
static bool s_speakers;
static u32 s_done;                 // time of the next sample to render, in samples (nds_timer >> 11)
static u32 s_due;                  // SPU_Emulate_core() has work from this time on
static bool s_running;             // s_done is valid

// one entry per step index and nibble: the signed difference << 7 | the next index
static s32 s_adpcm[89][16];

extern u64 nds_timer;
static inline u32 spuNow() { return (u32)(nds_timer >> 11); }

//--------------------------------------------------------------- sample memory

// The channel's data as one host pointer and how many bytes from addr on it covers.
static inline const u8 *chanMem(const Chan &c, u32 *avail)
{
	const u32 mask = MMU.MMU_MASK[1][(c.addr >> 20) & 0xFF], off = c.addr & mask;
	*avail = mask + 1 - off;
	return &MMU.MMU_MEM[1][(c.addr >> 20) & 0xFF][off];
}
static inline u8 mem8(u32 a)
{
	return MMU.MMU_MEM[1][(a >> 20) & 0xFF][a & MMU.MMU_MASK[1][(a >> 20) & 0xFF]];
}

//--------------------------------------------------------------- channels, one sample at a time

static inline ReadAhead *aheadOf(const Chan &c) { return &c == &s_ch[1] ? &s_ahead[0] : &c == &s_ch[3] ? &s_ahead[1] : NULL; }

// PCM sample `pos` of the channel.
static s16 pcmAt(const Chan &c, u32 pos)
{
	const ReadAhead *r = aheadOf(c);
	if (r && r->n)
	{
		const u32 k = pos >= r->at ? pos - r->at : pos + c.end - r->at;     // (the window may span the loop)
		if (k < r->n) return r->s[k];
	}
	if (c.format == PCM8) return (s8)mem8(c.addr + pos) * 256;
	return (s16)(mem8(c.addr + pos * 2) | mem8(c.addr + pos * 2 + 1) << 8);
}

static void chanStop(Chan &c)
{
	c.on = 0;
	T1WriteByte(MMU.ARM7_REG, 0x403 + (u32)(&c - s_ch) * 0x10, T1ReadByte(MMU.ARM7_REG, 0x403 + (u32)(&c - s_ch) * 0x10) & 0x7F);
	if (!c.hold) c.out = 0;
}

static void adpcmHeader(Chan &c)
{
	c.val = c.loopVal = (s16)(mem8(c.addr) | mem8(c.addr + 1) << 8);
	const int i = mem8(c.addr + 2) & 0x7F;
	c.idx = c.loopIdx = i > 88 ? 88 : i;
}

static inline void adpcmNibble(s32 &val, u32 &idx, u32 n)
{
	const s32 e = s_adpcm[idx][n];
	val += e >> 7;
	if (val > 0x7FFF) val = 0x7FFF; else if (val < -0x7FFF) val = -0x7FFF;
	idx = e & 127;
}

// The decoder's state at sample `pos`, from the header on.
static void adpcmSeek(Chan &c, s32 pos)
{
	adpcmHeader(c);
	u32 idx = c.idx;
	for (s32 i = 8; i <= pos; i++)
	{
		adpcmNibble(c.val, idx, mem8(c.addr + (i >> 1)) >> ((i & 1) << 2) & 15);
		if (i == (s32)c.loop) { c.loopVal = c.val; c.loopIdx = idx; }
	}
	c.idx = idx;
}

// The channel's timer has overflowed.
static void chanStep(Chan &c)
{
	c.pos++;
	if (c.format == PSG)
	{
		const int n = &c - s_ch;
		if (n >= 14)
		{
			if (c.lfsr & 1) { c.lfsr = c.lfsr >> 1 ^ 0x6000; c.out = -0x7FFF; }
			else { c.lfsr >>= 1; c.out = 0x7FFF; }
		}
		else c.out = c.duty != 7 && (c.pos & 7) >= 7 - c.duty ? 0x7FFF : -0x7FFF;
		return;
	}
	if (c.pos < 0) return;
	bool wrapped = false;
	if ((u32)c.pos >= c.end)
	{
		if (c.repeat & 1) { c.pos = c.loop; wrapped = true; }
		else if (c.repeat) { chanStop(c); return; }
	}
	if (c.format != ADPCM) { c.out = pcmAt(c, c.pos); return; }
	if (c.pos < 8)      // the header (also a loop from word 0: LEGO Indiana Jones)
	{
		if (c.pos == 0) adpcmHeader(c);
		return;
	}
	if (wrapped)
	{
		if (c.loopIdx < 0) adpcmSeek(c, c.pos);
		c.val = c.loopVal; c.idx = c.loopIdx;
	}
	else
	{
		u32 idx = c.idx;
		adpcmNibble(c.val, idx, mem8(c.addr + (c.pos >> 1)) >> ((c.pos & 1) << 2) & 15);
		c.idx = idx;
		if (c.pos == (s32)c.loop) { c.loopVal = c.val; c.loopIdx = c.idx; }
	}
	c.out = c.val;
}

static void chanStart(Chan &c)
{
	c.keyOn = 0; c.on = 1;
	c.phase = 0; c.out = 0; c.lfsr = 0x7FFF;
	c.pos = c.format == PSG ? -1 : -3;
	if (ReadAhead *r = aheadOf(c)) r->n = 0;
}

//--------------------------------------------------------------- channels, a run of samples

// The next n output samples of a playing channel.
static void chanRender(Chan &c, s16 *dst, int n)
{
	const s32 P = c.period, q = 512 / P, r = 512 % P;
	u32 avail;
	const u8 *mem = chanMem(c, &avail);
	int i = 0;
	const ReadAhead *const ra = aheadOf(c);
	while (i < n)
	{
		// How many output samples need no more than `left` steps: the plain stretch up to the loop
		// point or the end. Everything else goes one sample at a time below.
		int m = 0;
		if (P >= 64 && c.pos >= (c.format == ADPCM ? 8 : 0) && !(ra && ra->n && (c.pos + 1 >= (s32)ra->at ? c.pos + 1 - ra->at : c.pos + 1 + c.end - ra->at) < ra->n))
		{
			s32 left = 1023;                 // (more than a batch can take)
			if (c.format != PSG)
			{
				u32 stop = avail >> c.format;
				if (c.format == ADPCM)
				{
					stop = avail * 2;
					if ((u32)c.pos < c.loop && c.loop < stop) stop = c.loop;   // (its value is kept there)
				}
				if (c.repeat && c.end < stop) stop = c.end;
				const s32 k = (s32)stop - 1 - c.pos;
				left = k < 0 ? 0 : k < 1023 ? k : 1023;
			}
			else if (&c >= &s_ch[14]) left = 0;          // (noise: only its held samples)
			m = n - i;
			// steps in m samples = (phase + 512 * m) / P
			if (c.phase + 512 * m >= (left + 1) * P)
			{
				m = ((left + 1) * P - c.phase - 1) / 512;
				if (m < 0) m = 0;
			}
		}
		if (!m)
		{
			c.phase += 512;
			while (c.phase >= P && c.on) { c.phase -= P; chanStep(c); }
			dst[i++] = c.out;
			if (!c.on) { for (; i < n; i++) dst[i] = c.out; return; }
			continue;
		}

		s32 a = c.phase, p = c.pos;
		s16 *d = dst + i, *const e = d + m;
		switch (c.format)
		{
		case PCM8:
		{
			const s8 *s = (const s8 *)mem;
			for (; d < e; d++) { a += r; p += q; if (a >= P) { a -= P; p++; } *d = (s16)(s[p] * 256); }
			break;
		}
		case PCM16:
			for (; d < e; d++) { a += r; p += q; if (a >= P) { a -= P; p++; } *d = (s16)T1ReadWord((void *)mem, p << 1); }
			break;
		case PSG:
		{
			const int low = c.duty == 7 ? 8 : 7 - c.duty;
			if (&c >= &s_ch[14]) for (a += 512 * m; d < e; d++) *d = c.out;
			else for (; d < e; d++) { a += r; p += q; if (a >= P) { a -= P; p++; } *d = (p & 7) >= low ? 0x7FFF : -0x7FFF; }
			break;
		}
		case ADPCM:
		{
			s32 val = c.val; u32 idx = c.idx;
			if (q == 0)
				for (; d < e; d++)
				{
					a += r;
					if (a >= P) { a -= P; p++; adpcmNibble(val, idx, mem[p >> 1] >> ((p & 1) << 2) & 15); }
					*d = val;
				}
			else
				for (; d < e; d++)
				{
					s32 k = q; a += r;
					if (a >= P) { a -= P; k++; }
					for (; k > 0; k--) { p++; adpcmNibble(val, idx, mem[p >> 1] >> ((p & 1) << 2) & 15); }
					*d = val;
				}
			c.val = val; c.idx = idx;
			break;
		}
		}
		c.phase = a; c.pos = p; c.out = e[-1];
		i += m;
	}
}

//--------------------------------------------------------------- mixer

// acc += sample * divider * volume * pan, rounded down to 8 fraction bits like the hardware.
// k: volume (0..128) * pan side (0..128); s: 10 - the divider's shift.
static void mixSide(s32 *__restrict acc, const s16 *__restrict src, int n, s32 k, int s)
{
	if (!k) return;
	for (int i = 0; i < n; i++) acc[i] += (src[i] * k) >> s;
}
static void mixBoth(s32 *__restrict l, s32 *__restrict r, const s16 *__restrict src, int n, s32 k, int s)
{
	if (!k) return;
	for (int i = 0; i < n; i++) { const s32 v = (src[i] * k) >> s; l[i] += v; r[i] += v; }
}
static inline void mixChan(const Chan &c, const s16 *__restrict src, s32 *__restrict l, s32 *__restrict r, int n)
{
	const s32 kl = c.vol * (128 - c.pan), kr = c.vol * c.pan;
	if (kl == kr) mixBoth(l, r, src, n, kl, c.shift);
	else if (!kr) mixSide(l, src, n, kl, c.shift);
	else if (!kl) mixSide(r, src, n, kr, c.shift);
	else
	{
		const int s = c.shift;
		for (int i = 0; i < n; i++) { const s32 v = src[i]; l[i] += (v * kl) >> s; r[i] += (v * kr) >> s; }
	}
}
static inline s16 clip16(s32 v) { return v > 0x7FFF ? 0x7FFF : v < -0x8000 ? -0x8000 : (s16)v; }

// A channel's FIFO holds the next 16 to 32 bytes, so one that plays the capture buffer just behind
// the capture (the usual set-up: both start together) hears the pass before, not what was written a
// moment ago. Keeps that before capture unit u writes.
static void capSave(int u)
{
	const Chan &p = s_ch[u * 2 + 1];
	ReadAhead &r = s_ahead[u];
	if (!p.on || p.addr != s_cap[u].addr || p.format > PCM16 || p.pos < -1 || !p.end) { r.n = 0; return; }
	s16 s[AHEAD];
	const u32 first = p.pos + 1;
	for (u32 k = 0; k < AHEAD; k++) s[k] = pcmAt(p, (first + k) % p.end);
	memcpy(r.s, s, sizeof(s));
	r.at = first % p.end;
	r.n = AHEAD;
}

// n samples of capture unit u: from the mixer (mix) or from its channels' samples a, b.
static void capRender(int u, const s32 *mix, const s16 *a, const s16 *b, int n)
{
	Capture &c = s_cap[u];
	const Chan &ca = s_ch[u * 2], &cb = s_ch[u * 2 + 1];
	const s32 P = cb.period;
	capSave(u);
	for (int i = 0; i < n; i++)
	{
		c.phase += 512;
		while (c.phase >= P)
		{
			c.phase -= P;
			s32 v;
			if (!c.src) v = mix[i] >> 8;
			else
			{
				v = (a[i] * ca.vol << (10 - ca.shift));
				if (c.src & 1) v += (b[i] * cb.vol << (10 - cb.shift));
				v >>= 11;
			}
			const u32 at = c.addr + c.pos;
			u8 *p = &MMU.MMU_MEM[1][(at >> 20) & 0xFF][at & MMU.MMU_MASK[1][(at >> 20) & 0xFF]];
			if (at >> 25 == 1)                           // main RAM or the ARM7's WRAM
			{
				if (c.pcm8) *p = clip16(v) >> 8; else T1WriteWord(p, 0, clip16(v));
			}
			c.pos += c.pcm8 ? 1 : 2;
			if (c.pos < c.bytes) continue;
			c.pos = 0;
			if (!c.oneShot) continue;
			c.on = 0; s_ahead[u].n = 0;
			T1WriteByte(MMU.ARM7_REG, 0x508 + u, T1ReadByte(MMU.ARM7_REG, 0x508 + u) & 0x7F);
			return;
		}
	}
}

// n samples of channel i, silence included.
static inline bool chanSrc(int i, s16 *d, int n)
{
	Chan &c = s_ch[i];
	if (c.keyOn) chanStart(c);
	if (c.on && !c.silent) chanRender(c, d, n);
	else if (c.out && !c.on)
		for (int k = 0; k < n; k++) d[k] = c.out;        // held after a one-shot
	else
	{
		if (i < 4) memset(d, 0, n * 2);
		return false;
	}
	if (!CommonSettings.spu_muteChannels[i]) return true;
	memset(d, 0, n * 2);
	return false;
}

static void spuRender(int n)
{
	static s32 mixL[BATCH], mixR[BATCH];
	static s16 src[5][BATCH], out[BATCH * 2];     // src: channels 0 .. 3 (captures, output selection), the others

	if (!s_on)        // master enable off: nothing advances
	{
		memset(out, 0, n * 4);
		spuOutPush(out, n);
		return;
	}
	memset(mixL, 0, n * 4); memset(mixR, 0, n * 4);
	const bool cap = s_cap[0].on | s_cap[1].on;
	for (int i = 0; i < 16; i++)
	{
		const bool apart = (i == 1 && s_mute1) || (i == 3 && s_mute3);   // not in the mixer
		if (apart && cap) continue;
		s16 *const d = src[i < 4 ? i : 4];
		if (chanSrc(i, d, n) && !apart) mixChan(s_ch[i], d, mixL, mixR, n);
	}
	if (cap)
		for (int i = 0; i < n; i += CAPSTEP)
		{
			const int m = n - i < CAPSTEP ? n - i : (int)CAPSTEP;
			if (s_mute1) chanSrc(1, src[1] + i, m);
			if (s_mute3) chanSrc(3, src[3] + i, m);
			if (s_cap[0].on) capRender(0, mixL + i, src[0] + i, src[1] + i, m);
			if (s_cap[1].on) capRender(1, mixR + i, src[2] + i, src[3] + i, m);
		}

	s32 *l = mixL, *r = mixR;
	static s32 selL[BATCH], selR[BATCH];
	if (s_selL | s_selR)          // channel 1 and / or 3 instead of the mixer
	{
		const Chan &c1 = s_ch[1], &c3 = s_ch[3];
		if (s_selL)
		{
			memset(l = selL, 0, n * 4);
			if (s_selL & 1) mixSide(l, src[1], n, c1.vol * (128 - c1.pan), c1.shift);
			if (s_selL & 2) mixSide(l, src[3], n, c3.vol * (128 - c3.pan), c3.shift);
		}
		if (s_selR)
		{
			memset(r = selR, 0, n * 4);
			if (s_selR & 1) mixSide(r, src[1], n, c1.vol * c1.pan, c1.shift);
			if (s_selR & 2) mixSide(r, src[3], n, c3.vol * c3.pan, c3.shift);
		}
	}
	if (!s_speakers) memset(out, 0, n * 4);
	else if (s_master == 128)
		for (int i = 0; i < n; i++) { out[i * 2] = clip16(l[i] >> 8); out[i * 2 + 1] = clip16(r[i] >> 8); }
	else
	{
		const s32 k = s_master << 17;                    // (v * master) >> 15
		for (int i = 0; i < n; i++)
		{
			out[i * 2]     = clip16((s32)((s64)l[i] * k >> 32));
			out[i * 2 + 1] = clip16((s32)((s64)r[i] * k >> 32));
		}
	}
	spuOutPush(out, n);
}

// The next scanline with work: a full batch, or a one-shot sound at its end.
static void spuPlan()
{
	u32 wait = BATCH;
	for (int i = 0; i < 16; i++)
	{
		const Chan &c = s_ch[i];
		if (!c.on || c.repeat != 2 || c.format == PSG || c.silent) continue;
		const s32 left = (s32)c.end - c.pos;             // steps to the end
		if (left > BATCH * 512 / c.period + 1) continue;
		const s32 t = (left * c.period - c.phase + 511) / 512;
		if (t < (s32)wait) wait = t < 1 ? 1 : t;
	}
	s_due = s_done + wait;
}

// Renders every sample up to `now`.
static void spuCatchUp(u32 now)
{
	if (s_running && now == s_done) return;
	if (!s_running) { s_running = true; s_done = now; }
	s32 n = (s32)(now - s_done);
	if (n < 0 || n > 8192) { s_done = now; n = 0; }      // (the clock was set)
	s_speakers = T1ReadByte(MMU.ARM7_REG, 0x304) & 1;    // POWCNT2
	spuOutSetRate(32728498);                             // 33513982 / 1024 Hz
	// (a capture whose channel is in the mixer it captures: short turns for everything)
	const int most = (s_cap[0].on && !s_mute1) || (s_cap[1].on && !s_mute3) ? (int)CAPSTEP : (int)BATCH;
	for (; n > 0; n -= most) spuRender(n < most ? n : most);
	s_done = now;
	spuPlan();
}

void SPU_Emulate_core()
{
#ifdef DIIS_SPU_OLD
	if (SPU_IsOld()) { spuOldLine(); return; }
#endif
	const u32 now = spuNow();
	if ((s32)(now - s_due) >= 0 || !s_running || now < s_done) spuCatchUp(now);
}

void SPU_Sync()
{
#ifdef DIIS_SPU_OLD
	if (SPU_IsOld()) return;
#endif
	const u32 now = spuNow();
	if ((s_cap[0].on | s_cap[1].on) || now - s_done >= 16) spuCatchUp(now);   // (some games have 100 of them a frame)
}

//--------------------------------------------------------------- registers

static inline u32 reg32(u32 a) { return T1ReadLong(MMU.ARM7_REG, a); }

// Channel n's registers, after a write or a load.
static void chanDecode(int n)
{
	Chan &c = s_ch[n];
	const u32 a = 0x400 + n * 0x10, cnt = reg32(a), tl = reg32(a + 8), len = reg32(a + 12) & 0x3FFFFF;
	static const u8 shift[4] = { 6, 7, 8, 10 }, perWord[4] = { 2, 1, 3, 0 };
	const s32 period = 0x10000 - (tl & 0xFFFF);
	c.phase += period - c.period;                        // the timer's count itself stays
	if (n == 1 || n == 3) s_cap[n >> 1].phase += period - c.period;   // (the capture unit counts on this timer)
	c.period = period;
	c.vol = cnt & 0x7F; if (c.vol == 127) c.vol = 128;
	c.pan = cnt >> 16 & 0x7F; if (c.pan == 127) c.pan = 128;
	c.shift = shift[cnt >> 8 & 3];
	c.hold = cnt >> 15 & 1;
	c.duty = cnt >> 24 & 7;
	c.repeat = cnt >> 27 & 3;
	c.format = cnt >> 29 & 3;
	c.addr = reg32(a + 4) & 0x07FFFFFC;
	c.loop = (tl >> 16) << perWord[c.format];
	c.end = ((tl >> 16) + len) << perWord[c.format];
	c.silent = c.format == PSG ? n < 8 : (tl >> 16) + len < 4;
}

static void capDecode(int u)
{
	Capture &c = s_cap[u];
	const u8 cnt = T1ReadByte(MMU.ARM7_REG, 0x508 + u);
	const bool on = cnt >> 7;
	if (on && !c.on) { c.phase = 0; c.pos = 0; }
	c.on = on;
	if (!on) s_ahead[u].n = 0;
	c.pcm8 = cnt >> 3 & 1; c.oneShot = cnt >> 2 & 1;
	c.src = cnt & 2 ? cnt & 3 : 0;
	c.addr = reg32(0x510 + u * 8) & 0x07FFFFFC;
	const u32 len = T1ReadWord(MMU.ARM7_REG, 0x514 + u * 8);
	c.bytes = (len ? len : 1) * 4;
}

static void mainDecode()
{
	const u16 cnt = T1ReadWord(MMU.ARM7_REG, 0x500);
	s_master = cnt & 0x7F; if (s_master == 127) s_master = 128;
	s_on = cnt >> 15;
	s_selL = cnt >> 8 & 3; s_selR = cnt >> 10 & 3;
	s_mute1 = cnt >> 12 & 1; s_mute3 = cnt >> 13 & 1;
}

// After the write of `size` bytes at addr (0x400..0x51F) has landed in the register file.
static void spuWritten(u32 addr, u32 size)
{
	if (addr >= 0x500)
	{
		mainDecode();
		capDecode(0); capDecode(1);
	}
	else
	{
		const int n = addr >> 4 & 15;
		Chan &c = s_ch[n];
		chanDecode(n);
		if ((addr & 15) + size == 4)                     // SOUNDxCNT's top byte
		{
			const bool start = T1ReadByte(MMU.ARM7_REG, (addr & 0xFF0) + 3) >> 7;
			if (!start) c.on = c.keyOn = 0;
			else if (!c.on) c.keyOn = 1;                 // starts with the next sample
		}
		if (!c.on && !c.hold) c.out = 0;
	}
	spuPlan();
}

void SPU_WriteByte(u32 addr, u8 val)
{
	addr &= 0xFFF;
#ifdef DIIS_SPU_OLD
	if (SPU_IsOld()) { spuOldWrite(addr, 1, val); return; }
#endif
	spuCatchUp(spuNow());
	T1WriteByte(MMU.ARM7_REG, addr, val);
	spuWritten(addr, 1);
}

void SPU_WriteWord(u32 addr, u16 val)
{
	addr &= 0xFFE;
#ifdef DIIS_SPU_OLD
	if (SPU_IsOld()) { spuOldWrite(addr, 2, val); return; }
#endif
	spuCatchUp(spuNow());
	T1WriteWord(MMU.ARM7_REG, addr, val);
	spuWritten(addr, 2);
}

void SPU_WriteLong(u32 addr, u32 val)
{
	addr &= 0xFFC;
#ifdef DIIS_SPU_OLD
	if (SPU_IsOld()) { spuOldWrite(addr, 4, val); return; }
#endif
	spuCatchUp(spuNow());
	T1WriteLong(MMU.ARM7_REG, addr, val);
	spuWritten(addr, 4);
}

//--------------------------------------------------------------- start, reset, sound cores

static SoundInterface_struct *SNDCore = NULL;
extern SoundInterface_struct *SNDCoreList[];

int SPU_ChangeSoundCore(int coreid)
{
	if (SNDCore) SNDCore->DeInit();
	SNDCore = NULL;
	for (int i = 0; SNDCoreList[i]; i++)
		if (SNDCoreList[i]->id == coreid || coreid == SNDCORE_DEFAULT) { SNDCore = SNDCoreList[i]; break; }
	if (!SNDCore) return -1;
	if (SNDCore->Init() == -1) { SNDCore = NULL; return -1; }
	return 0;
}

int SPU_Init(int coreid)
{
	static const s8 adj[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
	for (int j = 0; j < 89; j++)
		for (int i = 0; i < 16; i++)
		{
			const int s = kStep[j], n = j + adj[i & 7], d = s / 8 + (i & 1 ? s / 4 : 0) + (i & 2 ? s / 2 : 0) + (i & 4 ? s : 0);
			s_adpcm[j][i] = (i & 8 ? -d : d) * 128 + (n < 0 ? 0 : n > 88 ? 88 : n);
		}
	SPU_Reset();
	return SPU_ChangeSoundCore(coreid);
}

void SPU_DeInit(void)
{
	if (SNDCore) SNDCore->DeInit();
	SNDCore = NULL;
}

void SPU_Pause(int pause)
{
	if (!SNDCore) return;
	if (pause) SNDCore->MuteAudio(); else SNDCore->UnMuteAudio();
}

#ifdef DIIS_SPU_OLD
static bool s_old;
bool SPU_IsOld() { return s_old; }
void SPU_SetOld(bool old)
{
	if (old == s_old) return;
	if (SNDCore) SNDCore->DeInit();
	static SoundInterface_struct *cur;
	if (old) cur = SNDCore;
	s_old = old;
	SNDCore = old ? &SNDOld : cur;
	spuOldTables();
	if (SNDCore) SNDCore->Init();
}
#endif

static void spuDecodeAll()
{
	for (int i = 0; i < 16; i++) chanDecode(i);
	mainDecode();
	s_running = false;       // the next call takes nds_timer as it is
	s_due = 0;
}

void SPU_Reset(void)
{
	for (int i = 0x400; i < 0x520; i++) T1WriteByte(MMU.ARM7_REG, i, 0);
	memset(s_ch, 0, sizeof(s_ch));
	memset(s_cap, 0, sizeof(s_cap));
	memset(s_ahead, 0, sizeof(s_ahead));
	spuDecodeAll();
	spuOutReset();
#ifdef DIIS_SPU_OLD
	spuOldReset();
#endif
}

//--------------------------------------------------------------- savestates

void spu_savestate(EMUFILE* os)
{
	write32le(4, os);
	if (s_running) spuCatchUp(spuNow());
	for (int i = 0; i < 16; i++)
	{
		const Chan &c = s_ch[i];
		write8le(c.on, os); write8le(c.keyOn, os); write8le(c.idx, os); write8le(c.loopIdx, os);
		write32le(c.phase, os); write32le(c.pos, os); write32le(c.val, os); write32le(c.loopVal, os);
		write16le(c.out, os); write16le(c.lfsr, os);
	}
	for (int u = 0; u < 2; u++)
	{
		const Capture &c = s_cap[u];
		write8le(c.on, os); write32le(c.phase, os); write32le(c.pos, os);
	}
}

// Up to version 3: doubles, two sound states, no capture units.
static bool spuLoadOld(EMUFILE* is, u32 version)
{
	for (int i = 0; i < 16; i++)
	{
		Chan &c = s_ch[i];
		u8 b[8], status; u16 w; u32 l; u64 pos = 0, inc;
		read32le(&l, is);
		for (int k = 0; k < 8; k++) read8le(&b[k], is);
		status = b[7];
		read32le(&l, is); read16le(&w, is); read16le(&w, is); read32le(&l, is);
		if (version >= 2) { read64le(&pos, is); read64le(&inc, is); }
		else { read32le(&l, is); read32le(&l, is); }
		read32le(&l, is); read16le(&w, is); read16le(&w, is); read32le(&l, is);
		read16le(&c.lfsr, is);
		if (read16le(&w, is) != 1) return false;

		c.on = c.keyOn = 0; c.phase = 0; c.out = 0; c.loopIdx = -1;
		if (status != 1) continue;
		c.on = 1;
		double at = u64_to_double(pos);
		if (!(at > -3)) at = -3; else if (at > 0x7FFFFFF) at = 0x7FFFFFF;
		c.pos = (s32)(at + 3) - 3;
		c.phase = (s32)((at - c.pos) * c.period);
		if (c.phase >= c.period) c.phase = c.period - 1;
		if (c.format == PSG) { c.out = i < 14 ? 0 : (s16)w; continue; }
		if (c.silent || c.pos < 0) continue;
		if ((c.repeat & 1) && (u32)c.pos >= c.end) c.pos = c.end > c.loop ? c.loop + (c.pos - c.loop) % (c.end - c.loop) : c.loop;
		if ((u32)c.pos >= c.end) continue;
		if (c.format == ADPCM) { adpcmSeek(c, c.pos); c.out = c.pos < 8 ? 0 : c.val; }
		else c.out = pcmAt(c, c.pos);
	}
	if (version >= 2) { u64 t; read64le(&t, is); }
	// The capture units never ran. Put one that is on where it would be had it started together
	// with the channel that plays its buffer (what Nintendo's sound driver does).
	for (int u = 0; u < 2; u++)
	{
		s_cap[u].on = 0;
		capDecode(u);
		const Chan &c = s_ch[u * 2 + 1];
		if (s_cap[u].on && c.on && c.format != PSG && c.addr == s_cap[u].addr) s_cap[u].pos = ((c.pos + 3) * (s_cap[u].pcm8 ? 1 : 2)) % s_cap[u].bytes;
	}
	return true;
}

bool spu_loadstate(EMUFILE* is, int size)
{
	u32 version;
	if (read32le(&version, is) != 1) return false;
	spuDecodeAll();                                      // (the registers were loaded before)
	memset(s_ahead, 0, sizeof(s_ahead));
	spuOutReset();
	if (version < 4)
	{
		if (!spuLoadOld(is, version)) return false;
	}
	else
	{
		for (int i = 0; i < 16; i++)
		{
			Chan &c = s_ch[i];
			read8le(&c.on, is); read8le(&c.keyOn, is); read8le((u8 *)&c.idx, is); read8le((u8 *)&c.loopIdx, is);
			read32le((u32 *)&c.phase, is); read32le((u32 *)&c.pos, is); read32le((u32 *)&c.val, is); read32le((u32 *)&c.loopVal, is);
			read16le((u16 *)&c.out, is);
			if (read16le(&c.lfsr, is) != 1) return false;
			if ((u8)c.idx > 88) c.idx = 0;
		}
		for (int u = 0; u < 2; u++)
		{
			Capture &c = s_cap[u];
			u8 on; u32 phase, pos;
			read8le(&on, is); read32le(&phase, is);
			if (read32le(&pos, is) != 1) return false;
			c.on = on;
			capDecode(u);
			c.phase = phase; c.pos = pos < c.bytes ? pos : 0;
		}
	}
#ifdef DIIS_SPU_OLD
	for (int i = 0; i < 16; i++)
	{
		const Chan &c = s_ch[i];
		spuOldSet(i, c.on, c.pos + (double)c.phase / c.period, c.val, c.idx < 0 ? 0 : c.idx, c.lfsr);
	}
#endif
	return true;
}

//--------------------------------------------------------------- dummy sound core

static int  dummyInit() { return 0; }
static void dummyNop() {}
SoundInterface_struct SNDDummy = { SNDCORE_DUMMY, "Dummy Sound Interface", dummyInit, dummyNop, dummyNop, dummyNop };
