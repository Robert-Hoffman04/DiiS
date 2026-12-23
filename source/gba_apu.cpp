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

// GBA APU. New code written from GBATEK's documented
// SOUND1..4CNT_*/SOUNDCNT_L/H/X/SOUNDBIAS/FIFO_A/FIFO_B layout, not a port
// of any existing emulator's APU core. The PSG channels' finer rules (length
// counter at a trigger, sweep overflow check, envelope restart) and the levels
// of the mix were checked against mGBA's source and output.

#include "gba_apu.h"
#include "gba_dma.h"
#include "MMU.h"
#include "mem.h"
#include "readwrite.h"
#include "SPU.h"           // DESMUME_SAMPLE_RATE
#include <string.h>

enum
{
	IO_SOUND_LO   = 0x60,
	IO_SOUND_HI   = 0xA7,
	IO_SOUNDCNT_L = 0x80,
	IO_SOUNDCNT_H = 0x82,
	IO_SOUNDCNT_X = 0x84,
	IO_WAVE       = 0x90,
	IO_FIFO_A     = 0xA0,
	IO_FIFO_B     = 0xA4,
};

static inline bool inFifoA(u32 off) { return off >= IO_FIFO_A && off <= IO_FIFO_A + 3; }
static inline bool inFifoB(u32 off) { return off >= IO_FIFO_B && off <= IO_FIFO_B + 3; }

// 32-byte circular buffers -- the real hardware's FIFO depth. Index 0 = FIFO
// A (dst 0x040000A0, DMA channel 1), index 1 = FIFO B (dst 0x040000A4, DMA
// channel 2).
static u8  s_fifo[2][32];
static int s_fifoHead[2];
static int s_fifoCount[2];
static s8  s_fifoLatch[2]; // last byte popped -- held as the current output sample until the next pop

// Output stream. gbaApuStep() renders the FIFO outputs on the emulated timeline into a ring at
// the SPU's sample rate; the audio thread plays it (gbaApuOutput()). s_ringW is written only by
// the emulation, s_ringR only by the audio thread.
struct GbaApuPop { u16 cycle; s8 sample; };
static GbaApuPop s_pop[2][64];       // samples latched during the current step, in order
static int s_popN[2];
static s8  s_stepLatch[2];           // the latches at the start of the step
static u32 s_eventCycle;
static u32 s_outPhase;               // cycles * sample rate since the last output sample
static const u32 GBA_CLOCK = 16777216, RING = 8192;   // RING: stereo samples, a power of two
static s16 s_ring[RING][2];
static volatile u32 s_ringW, s_ringR;

//--- the four PSG channels
//
// Run in ticks of 512 cycles (32768 Hz, the PWM rate SOUNDBIAS selects by default): like the
// hardware's mixer, a tick takes each channel's level at that moment. gbaApuStep() averages the
// ticks into its output samples. Register writes act on the tick that follows.
enum { TICK = 512, FRAME_TICKS = 64 };       // the length / sweep / envelope sequencer runs at 512 Hz
struct PsgChan
{
	u8  on, vol, envStep, lenEn;
	u16 len, freq;
	u32 acc;                                 // cycles since the waveform's last step
	u8  idx;                                 // step in the duty cycle / digit in the wave (wraps freely)
};
static struct
{
	PsgChan ch[4];
	u8  sweepStep, sweepOn, sweepUsed;
	u16 sweepFreq, lfsr;
	u8  frame, frameTick;
	u8  wave[32];                            // bank 0, bank 1: two 4-bit digits a byte, high one first
} s_psg;
// What a tick needs of the registers, decoded once per change (psgDecode()).
static struct
{
	u32 period[4];                           // cycles per waveform step; 0: noise without a clock
	s32 gainL[4], gainR[4];                  // DAC units per level * 16
	u8  duty[2], waveMul, waveShift, waveFlip, waveMask;
	u16 poly;
} s_dec;
static u32 s_tickAcc;                        // cycles into the current tick
static s32 s_psgL, s_psgR;                   // its output, in units of the 10-bit DAC
static s32 s_sumL, s_sumR;                   // output * cycles since the last output sample
static u32 s_sumN;

static inline u8 reg8(u32 off) { return T1ReadByte(MMU.GBA_IOREG, off); }
static const u8 s_envReg[4] = { 0x63, 0x69, 0, 0x79 };
static const u16 s_lenMax[4] = { 64, 64, 256, 64 };

static void psgPublishStatus()
{
	u8 v = reg8(IO_SOUNDCNT_X) & 0x80;
	for (int i = 0; i < 4; i++) if (s_psg.ch[i].on) v |= 1 << i;
	T1WriteByte(MMU.GBA_IOREG, IO_SOUNDCNT_X, v);
}

// The CPU sees the wave bank that is not selected for playing (bank 1 with the sound off).
static inline int waveCpuBank() { return (reg8(0x70) & 0x40) ? 0 : 16; }
static void psgPublishWave()
{
	for (int i = 0; i < 16; i++) T1WriteByte(MMU.GBA_IOREG, IO_WAVE + i, s_psg.wave[waveCpuBank() + i]);
}

static void psgDecode()
{
	static const u8 duty[4] = { 0x80, 0x81, 0xE1, 0x7E };   // 12.5, 25, 50, 75 %; bit = step
	const u8 v = reg8(0x73), ctl = reg8(0x70), n = reg8(0x7C), vol = reg8(0x80), en = reg8(0x81);
	s_dec.duty[0] = duty[reg8(0x62) >> 6];
	s_dec.duty[1] = duty[reg8(0x68) >> 6];
	s_dec.waveMul = (v & 0x80) ? 3 : (v & 0x60) ? 1 : 0;    // 75, or 0 / 100 / 50 / 25 %
	s_dec.waveShift = (v & 0x80) ? 2 : (v & 0x60) ? ((v >> 5) & 3) - 1 : 0;
	s_dec.waveMask = (ctl & 0x20) ? 63 : 31;                // 64 digits: this bank, then the other
	s_dec.waveFlip = (ctl & 0x40) >> 1;
	s_dec.period[0] = (2048 - s_psg.ch[0].freq) * 16;
	s_dec.period[1] = (2048 - s_psg.ch[1].freq) * 16;
	s_dec.period[2] = (2048 - s_psg.ch[2].freq) * 8;
	s_dec.period[3] = (n >> 4) < 14 ? (u32)((n & 7) ? (n & 7) * 64 : 32) << (n >> 4) : 0;
	s_dec.poly = (n & 8) ? 0x60 : 0x6000;
	const int ratio = 2 - (reg8(IO_SOUNDCNT_H) & 3);        // 25, 50, 100 %
	for (int i = 0; i < 4; i++)
	{
		s_dec.gainL[i] = (en & (0x10 << i)) ? (32 * (1 + ((vol >> 4) & 7))) << 1 >> (ratio + 1) : 0;
		s_dec.gainR[i] = (en & (0x01 << i)) ? (32 * (1 + (vol & 7))) << 1 >> (ratio + 1) : 0;
	}
}

static void psgReset()
{
	memset(&s_psg, 0, sizeof(s_psg));
	s_psg.frame = 7;
	s_tickAcc = 0;
	s_psgL = s_psgR = s_sumL = s_sumR = 0;
	s_sumN = 0;
	psgDecode();
}

// One sweep calculation; false when the frequency leaves the range (the channel stops).
static bool psgSweep(bool store)
{
	const u8 r = reg8(0x60);
	const int shift = r & 7, d = s_psg.sweepFreq >> shift;
	const int f = (r & 8) ? s_psg.sweepFreq - d : s_psg.sweepFreq + d;
	s_psg.sweepUsed = 1;
	if (f > 2047) return false;
	if (store && (shift || (r & 8)))
	{
		s_psg.sweepFreq = s_psg.ch[0].freq = (u16)f;
		s_dec.period[0] = (2048 - f) * 16;
		if (!(r & 8)) return psgSweep(false);
	}
	return true;
}

static void psgLengthTick(PsgChan& c)
{
	if (c.lenEn && c.len && --c.len == 0) c.on = 0;
}

static void psgFrame()
{
	s_psg.frame = (s_psg.frame + 1) & 7;
	if (!(s_psg.frame & 1))
		for (int i = 0; i < 4; i++) psgLengthTick(s_psg.ch[i]);
	if ((s_psg.frame & 3) == 2 && s_psg.sweepOn && --s_psg.sweepStep == 0)
	{
		const u8 time = (reg8(0x60) >> 4) & 7;
		s_psg.sweepStep = time ? time : 8;
		if (time && !psgSweep(true)) s_psg.ch[0].on = 0;
	}
	if (s_psg.frame == 7)
		for (int i = 0; i < 4; i++)
		{
			PsgChan& c = s_psg.ch[i];
			const u8 env = i == 2 ? 0 : reg8(s_envReg[i]);
			if (!c.on || !(env & 7)) continue;
			if (c.envStep > 1) { c.envStep--; continue; }
			c.envStep = env & 7;
			if (env & 8) { if (c.vol < 15) c.vol++; }
			else if (c.vol) c.vol--;
		}
	psgPublishStatus();
}

static inline void psgAdvance(PsgChan& c, u32 period)
{
	c.acc += TICK;
	if (c.acc < period) return;
	if (period >= TICK) { c.acc -= period; c.idx++; return; }
	const u32 n = c.acc / period;
	c.acc -= n * period;
	c.idx += n;
}

static void psgTick()
{
	if (++s_psg.frameTick >= FRAME_TICKS)
	{
		s_psg.frameTick = 0;
		if (reg8(IO_SOUNDCNT_X) & 0x80) psgFrame();
	}
	s32 l = 0, r = 0;
	for (int i = 0; i < 4; i++)
	{
		PsgChan& c = s_psg.ch[i];
		if (!c.on) continue;
		s32 level = 0;                       // 0..15
		if (i < 2)
		{
			psgAdvance(c, s_dec.period[i]);
			if (s_dec.duty[i] >> (c.idx & 7) & 1) level = c.vol;
		}
		else if (i == 2)
		{
			psgAdvance(c, s_dec.period[2]);
			const int digit = (c.idx & s_dec.waveMask) ^ s_dec.waveFlip;
			const u8 b = s_psg.wave[digit >> 1];
			level = ((digit & 1) ? (b & 15) : (b >> 4)) * s_dec.waveMul >> s_dec.waveShift;
		}
		else
		{
			const u32 period = s_dec.period[3];
			if (period)
				for (c.acc += TICK; c.acc >= period; c.acc -= period)
				{
					c.idx = s_psg.lfsr & 1;
					s_psg.lfsr >>= 1;
					if (c.idx) s_psg.lfsr ^= s_dec.poly;
				}
			if (c.idx) level = c.vol;
		}
		l += level * s_dec.gainL[i];
		r += level * s_dec.gainR[i];
	}
	s_psgL = l >> 4;
	s_psgR = r >> 4;
}

// Runs the channels for n cycles into s_sum*.
static void psgRun(u32 n)
{
	s_sumN += n;
	while (n)
	{
		const u32 t = n < TICK - s_tickAcc ? n : TICK - s_tickAcc;
		s_sumL += s_psgL * (s32)t;
		s_sumR += s_psgR * (s32)t;
		n -= t;
		if ((s_tickAcc += t) == TICK) { s_tickAcc = 0; psgTick(); }
	}
}

static void psgControl(int i, u8 val)        // the high frequency / trigger byte
{
	PsgChan& c = s_psg.ch[i];
	const bool extra = !(s_psg.frame & 1);   // the sequencer's next step does not count lengths
	const bool lenOn = (val & 0x40) && !c.lenEn;
	c.lenEn = (val >> 6) & 1;
	if (i != 3) c.freq = (u16)((c.freq & 0xFF) | (val & 7) << 8);
	if (lenOn && extra) psgLengthTick(c);
	if (!(val & 0x80)) return;

	if (!c.len) c.len = s_lenMax[i] - (c.lenEn && extra ? 1 : 0);
	if (i == 2)
	{
		c.on = reg8(0x70) >> 7;
		c.idx = 0;
		c.acc = 0;
		return;
	}
	const u8 env = reg8(s_envReg[i]);
	c.on = (env & 0xF8) != 0;
	c.vol = env >> 4;
	c.envStep = env & 7;
	if (i == 0)
	{
		const u8 r = reg8(0x60), time = (r >> 4) & 7;
		s_psg.sweepFreq = c.freq;
		s_psg.sweepStep = time ? time : 8;
		s_psg.sweepOn = time || (r & 7);
		s_psg.sweepUsed = 0;
		if (c.on && (r & 7) && !psgSweep(false)) c.on = 0;
	}
	else if (i == 3)
	{
		s_psg.lfsr = (reg8(0x7C) & 8) ? 0x7F : 0x7FFF;
		c.acc = 0;
	}
}

static inline bool isPsgReg(u32 off) { return off < IO_SOUNDCNT_H || off == IO_SOUNDCNT_X || off == IO_SOUNDCNT_X + 1 || (off >= IO_WAVE && off < IO_WAVE + 16); }

static void psgWrite8(u32 off, u8 val)
{
	const bool master = reg8(IO_SOUNDCNT_X) & 0x80;
	if (off >= IO_WAVE)
	{
		s_psg.wave[waveCpuBank() + off - IO_WAVE] = val;
		T1WriteByte(MMU.GBA_IOREG, off, val);
		return;
	}
	if (off == IO_SOUNDCNT_X + 1) return;
	if (off == IO_SOUNDCNT_X)                // bit 7: master enable; bits 0-3 are the channels' status
	{
		if (!(val & 0x80))                   // off: 060-081 read 0 and take no writes
		{
			for (u32 i = IO_SOUND_LO; i < IO_SOUNDCNT_H; i++) T1WriteByte(MMU.GBA_IOREG, i, 0);
			memset(s_psg.ch, 0, sizeof(s_psg.ch));
			s_psg.sweepOn = 0;
			psgPublishWave();
		}
		else if (!master) s_psg.frame = 7;
		T1WriteByte(MMU.GBA_IOREG, off, val & 0x80);
		psgPublishStatus();
		psgDecode();
		return;
	}
	if (!master) return;
	const u8 old = reg8(off);
	T1WriteByte(MMU.GBA_IOREG, off, val);
	switch (off)
	{
		case 0x60: if (s_psg.sweepUsed && (old & 8) && !(val & 8)) s_psg.ch[0].on = 0; s_psg.sweepUsed = 0; break;
		case 0x62: s_psg.ch[0].len = 64 - (val & 63); break;
		case 0x68: s_psg.ch[1].len = 64 - (val & 63); break;
		case 0x72: s_psg.ch[2].len = 256 - val; break;
		case 0x78: s_psg.ch[3].len = 64 - (val & 63); break;
		case 0x63: if (!(val & 0xF8)) s_psg.ch[0].on = 0; break;
		case 0x69: if (!(val & 0xF8)) s_psg.ch[1].on = 0; break;
		case 0x79: if (!(val & 0xF8)) s_psg.ch[3].on = 0; break;
		case 0x64: s_psg.ch[0].freq = (u16)((s_psg.ch[0].freq & 0x700) | val); break;
		case 0x6C: s_psg.ch[1].freq = (u16)((s_psg.ch[1].freq & 0x700) | val); break;
		case 0x74: s_psg.ch[2].freq = (u16)((s_psg.ch[2].freq & 0x700) | val); break;
		case 0x65: psgControl(0, val); break;
		case 0x6D: psgControl(1, val); break;
		case 0x75: psgControl(2, val); break;
		case 0x7D: psgControl(3, val); break;
		case 0x70: if (!(val & 0x80)) s_psg.ch[2].on = 0; psgPublishWave(); break;
		default: break;
	}
	psgPublishStatus();
	psgDecode();
}

void gbaApuReset()
{
	psgReset();
	for (int w = 0; w < 2; w++)
	{
		s_fifoHead[w] = 0;
		s_fifoCount[w] = 0;
		s_fifoLatch[w] = 0;
		s_stepLatch[w] = 0;
		s_popN[w] = 0;
	}
	s_outPhase = 0;
}

void gbaApuSetEventTime(u32 cycle) { s_eventCycle = cycle; }

static void fifoPush(int which, u8 val)
{
	if (which < 0 || which > 1) return;
	if (s_fifoCount[which] >= 32) return; // full: real hardware also just drops it
	int tail = (s_fifoHead[which] + s_fifoCount[which]) % 32;
	s_fifo[which][tail] = val;
	s_fifoCount[which]++;
}

static bool fifoPop(int which, s8* out)
{
	if (s_fifoCount[which] == 0) return false;
	*out = (s8)s_fifo[which][s_fifoHead[which]];
	s_fifoHead[which] = (s_fifoHead[which] + 1) % 32;
	s_fifoCount[which]--;
	return true;
}

static void fifoReset(int which)
{
	s_fifoHead[which] = 0;
	s_fifoCount[which] = 0;
	s_fifoLatch[which] = 0;
}

void gbaApuFifoPushByte(int which, u8 val)
{
	fifoPush(which, val);
}

static void handleSoundCntHWrite(u16 val)
{
	// Bits 11/15 (FIFO A/B reset) are write-only "do it now" triggers -- GBATEK
	// documents them as always reading back 0, so masking them out of what
	// gets stored is enough; no need to special-case reads separately.
	if (val & 0x0800) fifoReset(0);
	if (val & 0x8000) fifoReset(1);
	T1WriteWord(MMU.GBA_IOREG, IO_SOUNDCNT_H, val & ~0x8800);
	psgDecode();
}

void gbaApuIoWrite8(u32 offset, u8 val)
{
	if (inFifoA(offset)) { fifoPush(0, val); return; }
	if (inFifoB(offset)) { fifoPush(1, val); return; }
	if (offset == IO_SOUNDCNT_H || offset == IO_SOUNDCNT_H + 1)
	{
		u16 cur = T1ReadWord(MMU.GBA_IOREG, IO_SOUNDCNT_H);
		u16 merged = (offset == IO_SOUNDCNT_H) ? (u16)((cur & 0xFF00) | val) : (u16)((cur & 0x00FF) | (val << 8));
		handleSoundCntHWrite(merged);
		return;
	}
	if (isPsgReg(offset)) { psgWrite8(offset, val); return; }
	T1WriteByte(MMU.GBA_IOREG, offset, val); // SOUNDBIAS: plain storage
}

void gbaApuIoWrite16(u32 offset, u16 val)
{
	if (inFifoA(offset)) { fifoPush(0, (u8)val); fifoPush(0, (u8)(val >> 8)); return; }
	if (inFifoB(offset)) { fifoPush(1, (u8)val); fifoPush(1, (u8)(val >> 8)); return; }
	if (offset == IO_SOUNDCNT_H) { handleSoundCntHWrite(val); return; }
	if (isPsgReg(offset)) { psgWrite8(offset, (u8)val); psgWrite8(offset + 1, (u8)(val >> 8)); return; }
	T1WriteWord(MMU.GBA_IOREG, offset, val);
}

void gbaApuIoWrite32(u32 offset, u32 val)
{
	if (inFifoA(offset))
	{
		fifoPush(0, (u8)val); fifoPush(0, (u8)(val >> 8));
		fifoPush(0, (u8)(val >> 16)); fifoPush(0, (u8)(val >> 24));
		return;
	}
	if (inFifoB(offset))
	{
		fifoPush(1, (u8)val); fifoPush(1, (u8)(val >> 8));
		fifoPush(1, (u8)(val >> 16)); fifoPush(1, (u8)(val >> 24));
		return;
	}
	gbaApuIoWrite16(offset, (u16)val);
	gbaApuIoWrite16(offset + 2, (u16)(val >> 16));
}

void gbaApuOnTimerOverflow(int timer)
{
	u16 cntx = T1ReadWord(MMU.GBA_IOREG, IO_SOUNDCNT_X);
	if (!((cntx >> 7) & 1)) return; // master sound disabled

	u16 cnth = T1ReadWord(MMU.GBA_IOREG, IO_SOUNDCNT_H);
	static const u32 fifoDst[2] = { 0x040000A0u, 0x040000A4u };
	for (int which = 0; which < 2; which++)
	{
		int timerSel = which == 0 ? ((cnth >> 10) & 1) : ((cnth >> 14) & 1);
		if (timerSel != timer) continue;

		s8 sample;
		if (fifoPop(which, &sample))
		{
			s_fifoLatch[which] = sample;
			if (s_popN[which] < 64)
			{
				s_pop[which][s_popN[which]].cycle  = (u16)s_eventCycle;
				s_pop[which][s_popN[which]].sample = sample;
				s_popN[which]++;
			}
		}
		// else: FIFO underrun -- hold the last latched sample (matches real hardware)

		if (s_fifoCount[which] <= 16) // half empty: request a 4-word (16-byte) DMA refill
			gbaDmaOnFifoTrigger(fifoDst[which]);
	}
}

static inline s16 clampS16(s32 v) { return (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

// The two FIFO outputs through SOUNDCNT_H / X, as one stereo sample, not clamped yet.
static void mixLatches(const s8 latch[2], s32* outL, s32* outR)
{
	u16 cntx = T1ReadWord(MMU.GBA_IOREG, IO_SOUNDCNT_X);
	s32 left = 0, right = 0;

	if ((cntx >> 7) & 1)
	{
		u16 cnth = T1ReadWord(MMU.GBA_IOREG, IO_SOUNDCNT_H);
		for (int which = 0; which < 2; which++)
		{
			s32 v = (s32)latch[which] * 256; // s8 [-128,127] -> s16-ish range
			bool volFull = which == 0 ? ((cnth >> 2) & 1) : ((cnth >> 3) & 1);
			if (!volFull) v >>= 1; // 50% volume
			bool enR = which == 0 ? ((cnth >> 8) & 1)  : ((cnth >> 12) & 1);
			bool enL = which == 0 ? ((cnth >> 9) & 1)  : ((cnth >> 13) & 1);
			if (enL) left  += v;
			if (enR) right += v;
		}
	}
	*outL = left; *outR = right;
}

void gbaApuStep(u32 cycles)
{
	int at[2] = { 0, 0 };
	u32 w = s_ringW, ran = 0;
	s32 l = 0, r = 0;
	bool dirty = true;
	// Channels start only at register writes, i.e. between steps: with all of them off only the sequencer runs.
	const bool psg = s_psg.ch[0].on | s_psg.ch[1].on | s_psg.ch[2].on | s_psg.ch[3].on | (s_psgL | s_psgR | s_sumL | s_sumR) != 0;
	// next output sample: the cycle where s_outPhase reaches GBA_CLOCK
	u32 phase = s_outPhase + cycles * DESMUME_SAMPLE_RATE;   // 960 * 48000 fits easily
	for (u32 due = GBA_CLOCK - s_outPhase; phase >= GBA_CLOCK; phase -= GBA_CLOCK, due += GBA_CLOCK)
	{
		const u32 cyc = due / DESMUME_SAMPLE_RATE;
		for (int f = 0; f < 2; f++)
			while (at[f] < s_popN[f] && s_pop[f][at[f]].cycle <= cyc) { s_stepLatch[f] = s_pop[f][at[f]++].sample; dirty = true; }
		if (dirty) { mixLatches(s_stepLatch, &l, &r); dirty = false; }
		s32 pl = 0, pr = 0;
		if (psg)
		{
			psgRun(cyc - ran);
			ran = cyc;
			if (s_sumL | s_sumR)
			{
				// * 64 / s_sumN; a sample is 349 or 350 cycles long, but for one after a load
				const s32 k = s_sumN == 349 ? (64 << 16) / 349 : s_sumN == 350 ? (64 << 16) / 350 : (64 << 16) / (s32)s_sumN;
				pl = (s32)((s64)s_sumL * k >> 16);
				pr = (s32)((s64)s_sumR * k >> 16);
			}
			s_sumL = s_sumR = 0; s_sumN = 0;
		}
		if (w - s_ringR >= RING) continue;   // nobody is playing it (paused, muted): drop
		s_ring[w % RING][0] = clampS16(l + pl);
		s_ring[w % RING][1] = clampS16(r + pr);
		w++;
	}
	psgRun(cycles - ran);
	if (!psg) s_sumN = 0;
	s_ringW = w;
	s_outPhase = phase;
	for (int f = 0; f < 2; f++) { s_stepLatch[f] = s_fifoLatch[f]; s_popN[f] = 0; }
}

// Audio thread. The game runs at the display's rate, not exactly at the GBA's: play up to 1 %
// faster or slower to keep the ring near TARGET, skip ahead when it is far over (fast forward),
// hold the last sample when it runs dry (the emulation is too slow).
void gbaApuOutput(s16* buf, u32 numSamples)
{
	static const u32 TARGET = 2048;
	static u32 s_frac = 0;       // 16.16 position between two ring samples
	static s16 s_last[2] = { 0, 0 };
	u32 r = s_ringR;
	const u32 w = s_ringW;
	if (w - r > RING - RING / 4) r = w - TARGET;
	s32 adj = ((s32)(w - r) - (s32)TARGET) * 655 / (s32)TARGET;
	if (adj > 655) adj = 655; else if (adj < -655) adj = -655;
	const u32 step = 0x10000 + adj;
	for (u32 i = 0; i < numSamples; i++)
	{
		if (r != w)
		{
			for (int c = 0; c < 2; c++)
				buf[i * 2 + c] = (s16)(s_last[c] + (((s32)s_ring[r % RING][c] - s_last[c]) * (s32)(s_frac >> 4) >> 12));
			for (s_frac += step; s_frac >= 0x10000 && r != w; s_frac -= 0x10000, r++)
			{
				s_last[0] = s_ring[r % RING][0];
				s_last[1] = s_ring[r % RING][1];
			}
			s_frac &= 0xFFFF;
		}
		else { buf[i * 2] = s_last[0]; buf[i * 2 + 1] = s_last[1]; }
	}
	s_ringR = r;
}

void gbaApuMixAudio(s16* buf, u32 numSamples)
{
	s32 l, r;
	mixLatches(s_fifoLatch, &l, &r);
	for (u32 i = 0; i < numSamples; i++)
	{
		buf[i * 2]     = clampS16(l);
		buf[i * 2 + 1] = clampS16(r);
	}
}

// GBA savestate support. See gba_apu.h's comment.
void gbaApuSaveState(EMUFILE* os)
{
	write32le(2, os); // version (2: the PSG channels)
	for (int w = 0; w < 2; w++)
	{
		os->fwrite((char*)s_fifo[w], sizeof(s_fifo[w]));
		write32le((u32)s_fifoHead[w], os);
		write32le((u32)s_fifoCount[w], os);
		write8le((u8)s_fifoLatch[w], os);
	}
	for (int i = 0; i < 4; i++)
	{
		const PsgChan& c = s_psg.ch[i];
		write8le(c.on, os); write8le(c.vol, os); write8le(c.envStep, os); write8le(c.lenEn, os);
		write16le(c.len, os); write16le(c.freq, os); write32le(c.acc, os); write8le(c.idx, os);
	}
	write8le(s_psg.sweepStep, os); write8le(s_psg.sweepOn, os); write8le(s_psg.sweepUsed, os);
	write16le(s_psg.sweepFreq, os); write16le(s_psg.lfsr, os);
	write8le(s_psg.frame, os); write8le(s_psg.frameTick, os);
	os->fwrite((char*)s_psg.wave, sizeof(s_psg.wave));
}

bool gbaApuLoadState(EMUFILE* is, int size)
{
	u32 version;
	if (!read32le(&version, is)) return false;
	if (version != 1 && version != 2) return false;

	for (int w = 0; w < 2; w++)
	{
		if ((u32)is->fread((char*)s_fifo[w], sizeof(s_fifo[w])) != sizeof(s_fifo[w])) return false;
		u32 v; u8 b;
		if (!read32le(&v, is)) return false; s_fifoHead[w] = (int)v;
		if (!read32le(&v, is)) return false; s_fifoCount[w] = (int)v;
		if (!read8le(&b, is)) return false; s_fifoLatch[w] = (s8)b;
	}
	psgReset();
	if (version == 1)
	{
		// from before the PSG channels: silent until the game's next note
		for (int i = 0; i < 16; i++) s_psg.wave[waveCpuBank() + i] = reg8(IO_WAVE + i);
		psgPublishStatus();
		psgDecode();
		return true;
	}
	bool ok = true;
	for (int i = 0; i < 4; i++)
	{
		PsgChan& c = s_psg.ch[i];
		ok = ok && read8le(&c.on, is) && read8le(&c.vol, is) && read8le(&c.envStep, is) && read8le(&c.lenEn, is)
			&& read16le(&c.len, is) && read16le(&c.freq, is) && read32le(&c.acc, is) && read8le(&c.idx, is);
		c.freq &= 0x7FF;
	}
	ok = ok && read8le(&s_psg.sweepStep, is) && read8le(&s_psg.sweepOn, is) && read8le(&s_psg.sweepUsed, is)
		&& read16le(&s_psg.sweepFreq, is) && read16le(&s_psg.lfsr, is)
		&& read8le(&s_psg.frame, is) && read8le(&s_psg.frameTick, is);
	psgDecode();
	return ok && (u32)is->fread((char*)s_psg.wave, sizeof(s_psg.wave)) == sizeof(s_psg.wave);
}
