// ref.cpp - the reference: a plain sample-by-sample DS sound mixer after GBATEK "DS Sound".
// Integers only, no shortcuts. Every channel has its 32-byte FIFO and every capture its 16-byte one,
// because a channel that plays a capture buffer (NSMB, Mario Kart DS, SM64) hears the pass before.
#include "driver.h"

static const u16 kStep[89] = {
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
	157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552,
	1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
	12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };

struct Channel
{
	u32 cnt, sad, len; u16 tmr, pnt;                 // registers
	u32 timer; s64 pos; s32 out; u16 lfsr;           // pos: samples since the start, negative = start delay
	s32 val, loopVal; int idx, loopIdx; u8 byte;     // IMA-ADPCM
	u8 fifo[32]; int fr, fw, fn; u32 foff;           // foff: next byte offset to fetch
	bool keyOn;
	int fmt() const { return cnt >> 29 & 3; }
	int repeat() const { return cnt >> 27 & 3; }
	u32 total() const { return (pnt + len) * 4; }    // bytes
};
static Channel ch[16];
struct Capture { u8 cnt; u32 dad; u16 len; u32 timer, pos, off; u8 fifo[16]; int n; };
static Capture cap[2];
static u8 g_reg[0x120];
static u32 r32(int o) { return g_reg[o] | g_reg[o+1] << 8 | g_reg[o+2] << 16 | (u32)g_reg[o+3] << 24; }

static void fetch(Channel &c)    // 4 words of sample DMA
{
	if (c.foff >= c.total())
	{
		if (c.repeat() == 1) c.foff = c.pnt * 4;
		else if (c.repeat() == 2) return;            // one-shot: nothing left
	}
	for (int i = 0; i < 4; i++)
	{
		for (int b = 0; b < 4; b++) c.fifo[(c.fw + b) & 31] = *memAt(c.sad + c.foff + b);
		c.foff += 4; c.fw = (c.fw + 4) & 31; c.fn += 4;
		if (c.foff >= c.total() && c.repeat()) break;
	}
}
static u8 pop(Channel &c)
{
	u8 v = c.fifo[c.fr]; c.fr = (c.fr + 1) & 31; c.fn--;
	return v;
}
static void refill(Channel &c) { if (c.fn <= 16) fetch(c); }

static void start(int n)
{
	Channel &c = ch[n];
	c.timer = c.tmr; c.out = 0; c.lfsr = 0x7FFF;
	c.pos = c.fmt() == 3 ? -1 : -3;
	c.fr = c.fw = c.fn = 0; c.foff = 0;
	if (c.fmt() != 3) { fetch(c); fetch(c); }
}

static void stop(Channel &c)
{
	c.cnt &= 0x7FFFFFFF; g_reg[(&c - ch) * 16 + 3] &= 0x7F;
	if (!(c.cnt & 0x8000)) c.out = 0;                // bit 15: hold the last sample
}

static void step(int n)          // the channel's timer overflowed
{
	Channel &c = ch[n]; const int f = c.fmt();
	c.pos++;
	if (f == 3)
	{
		if (n >= 14)
		{
			if (c.lfsr & 1) { c.lfsr = c.lfsr >> 1 ^ 0x6000; c.out = -0x7FFF; } else { c.lfsr >>= 1; c.out = 0x7FFF; }
		}
		else if (n >= 8) { const int duty = c.cnt >> 24 & 7; c.out = duty != 7 && (c.pos & 7) >= 7 - duty ? 0x7FFF : -0x7FFF; }
		return;
	}
	if (c.pos < 0) return;
	const s64 perWord = f == 0 ? 4 : f == 1 ? 2 : 8, end = (s64)(c.pnt + c.len) * perWord;
	if (f == 2 && c.pos < 8)
	{
		if (c.pos == 0)
		{
			u32 h = 0; for (int i = 0; i < 4; i++) h |= (u32)pop(c) << 8 * i;
			refill(c);
			c.val = (s16)h; c.idx = std::min<int>(h >> 16 & 0x7F, 88);
			c.loopVal = c.val; c.loopIdx = c.idx;
		}
		return;
	}
	bool wrapped = false;
	if (c.pos >= end)
	{
		// (a loop from word 0 of IMA-ADPCM, which LEGO Indiana Jones uses: taken as "the header again".
		// melonDS reads one byte of it and then runs 3 bytes off the data, more with every pass.)
		if (c.repeat() & 1 && f == 2 && c.pnt == 0) { c.pos = -1; step(n); return; }
		if (c.repeat() & 1) { c.pos = c.pnt * perWord; wrapped = true; }
		else if (c.repeat() == 2) { stop(c); return; }
	}
	if (f == 0) { c.out = (s8)pop(c) * 256; refill(c); return; }
	if (f == 1) { int lo = pop(c); c.out = (s16)(lo | pop(c) << 8); refill(c); return; }
	if (!(c.pos & 1)) { c.byte = pop(c); refill(c); }
	if (wrapped) { c.val = c.loopVal; c.idx = c.loopIdx; }
	else
	{
		const int d = c.pos & 1 ? c.byte >> 4 : c.byte & 15, s = kStep[c.idx];
		const int diff = s / 8 + (d & 1 ? s / 4 : 0) + (d & 2 ? s / 2 : 0) + (d & 4 ? s : 0);
		c.val = d & 8 ? std::max(c.val - diff, -0x7FFF) : std::min(c.val + diff, 0x7FFF);
		static const int adj[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
		c.idx = std::min(std::max(c.idx + adj[d & 7], 0), 88);
		if (c.pos == c.pnt * perWord) { c.loopVal = c.val; c.loopIdx = c.idx; }
	}
	c.out = c.val;
}

static s32 channel(int n)        // 16.11: sample * divider * volume
{
	Channel &c = ch[n];
	const bool data = c.fmt() != 3;
	if (c.keyOn) { c.keyOn = false; start(n); }
	if (c.cnt >> 31 && !(data && c.pnt + c.len < 4) && !(!data && n < 8))
		for (c.timer += 512; c.timer >= 0x10000 && c.cnt >> 31;) { c.timer += c.tmr - 0x10000; step(n); }
	if (!(c.cnt >> 31) && !(c.cnt & 0x8000)) return 0;
	static const int shift[4] = { 4, 3, 2, 0 };
	int vol = c.cnt & 0x7F; if (vol == 127) vol = 128;
	return c.out * (1 << shift[c.cnt >> 8 & 3]) * vol;
}

static void captureRun(int k, s32 v)
{
	Capture &p = cap[k]; const u32 bytes = std::max<u32>(p.len, 1) * 4;
	for (p.timer += 512; p.timer >= 0x10000 && p.cnt & 0x80;)
	{
		p.timer += ch[k * 2 + 1].tmr - 0x10000;
		if (p.cnt & 8) p.fifo[p.n++] = v >> 8; else { p.fifo[p.n++] = v; p.fifo[p.n++] = v >> 8; }
		p.pos += p.cnt & 8 ? 1 : 2;
		const bool full = p.pos >= bytes;
		if (p.n >= 16 || full)
		{
			for (int i = 0; i < p.n; i++) *memAt(p.dad + p.off + i) = p.fifo[i];
			p.off += p.n; p.n = 0;
		}
		if (full) { p.pos = p.off = 0; if (p.cnt & 4) { p.cnt &= 0x7F; g_reg[0x108 + k] &= 0x7F; } }
	}
}

static int clip16(s64 v) { return v < -0x8000 ? -0x8000 : v > 0x7FFF ? 0x7FFF : (int)v; }

static void engMix(s16 out[2])
{
	out[0] = out[1] = 0;
	const u32 cnt = r32(0x100);
	if (!(cnt & 0x8000)) return;
	s32 v[16]; s64 mix[2] = { 0, 0 }, sel[2][2];
	for (int n = 0; n < 16; n++)
	{
		v[n] = channel(n);
		if (g_solo >= 0 && n != g_solo && !((n == 1 && cnt & 0x1000) || (n == 3 && cnt & 0x2000))) v[n] = 0;
		int pan = ch[n].cnt >> 16 & 0x7F; if (pan == 127) pan = 128;
		const s32 l = (s64)v[n] * (128 - pan) >> 10, r = (s64)v[n] * pan >> 10;       // 16.18, rounded down to 16.8
		if (n == 1 || n == 3) { sel[n >> 1][0] = l; sel[n >> 1][1] = r; }
		if ((n == 1 && cnt & 0x1000) || (n == 3 && cnt & 0x2000)) continue;
		mix[0] += l; mix[1] += r;
	}
	for (int k = 0; k < 2; k++)
		if (cap[k].cnt & 0x80)
			captureRun(k, cap[k].cnt & 2 ? clip16((v[k * 2] + (cap[k].cnt & 1 ? v[k * 2 + 1] : 0)) >> 11) : clip16(mix[k] >> 8));
	int master = cnt & 0x7F; if (master == 127) master = 128;
	for (int k = 0; k < 2; k++)
	{
		const int s = cnt >> (8 + 2 * k) & 3;
		s64 o = s == 0 ? mix[k] : (s & 1 ? sel[0][k] : 0) + (s & 2 ? sel[1][k] : 0);
		out[k] = clip16((o * master >> 7) >> 8);                                     // before the 10-bit DAC
	}
}

static void engReset() { memset(ch, 0, sizeof ch); memset(cap, 0, sizeof cap); memset(g_reg, 0, sizeof g_reg); }

static void engWrite(u32 addr, int size, u32 val)
{
	addr -= 0x400;
	for (int i = 0; i < size && addr + i < 0x120; i++) g_reg[addr + i] = val >> 8 * i;
	if (addr < 0x100)
	{
		const int n = addr >> 4; Channel &c = ch[n]; const bool was = c.cnt >> 31;
		c.cnt = r32(n * 16) & 0xFF7F837F;
		c.sad = r32(n * 16 + 4) & 0x7FFFFFC; c.tmr = r32(n * 16 + 8); c.pnt = r32(n * 16 + 8) >> 16; c.len = r32(n * 16 + 12) & 0x3FFFFF;
		if (!(c.cnt >> 31)) c.keyOn = false;
		else if (!was) c.keyOn = true;                   // starts at the next sample
		return;
	}
	for (int k = 0; k < 2; k++)
	{
		const u32 a = 0x108 + k;
		if (addr <= a && a < addr + size)
		{
			if (g_reg[a] & 0x80 && !(cap[k].cnt & 0x80)) { cap[k].timer = ch[k * 2 + 1].tmr; cap[k].pos = cap[k].off = cap[k].n = 0; }
			cap[k].cnt = g_reg[a];
		}
		cap[k].dad = r32(0x110 + 8 * k) & 0x7FFFFFC; cap[k].len = r32(0x114 + 8 * k);
	}
}

static void engPlaying(int n, s32 pos, u32 frac, s32, int, u16 lfsr)
{
	if (n >= 16) { cap[n - 16].pos = cap[n - 16].off = pos; return; }
	g_reg[n * 16 + 3] |= 0x80; ch[n].cnt |= 0x80000000; start(n);
	Channel &c = ch[n];
	for (s32 i = 0; i < pos + (c.fmt() == 3 ? 1 : 3) && c.cnt >> 31; i++) step(n);
	c.timer = c.tmr + (u32)((u64)frac * (0x10000 - c.tmr) >> 16);
	if (n >= 14 && c.fmt() == 3) c.lfsr = lfsr;
}

int main(int argc, char **argv) { return engineMain(argc, argv); }
