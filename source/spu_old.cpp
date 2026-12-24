/*  Copyright (C) 2006 yopyop
    Copyright (C) 2006 Theo Berkau
    Copyright (C) 2008-2009 DeSmuME team
    Copyright (C) 2012 DeSmuMEWii team

    Ideas borrowed from Stephane Dallongeville's SCSP core
	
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

// The sound as it was up to run 15 (commit ea58781): its mixer, its audio thread, its double buffer.
// Only for one comparison on the Wii (SPU_SetOld(), the autotest's 11th field), and only built with
// -DDIIS_SPU_OLD. Unchanged but for trimmed-off code; delete it when the comparison is done.
#ifdef DIIS_SPU_OLD

#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include <assert.h>
#include <unistd.h>
#include <gccore.h>
#include "MMU.h"
#include "SPU.h"
#include "spu_old.h"
#include "mem.h"
#include "gba_apu.h"
#include "lwp_entry.h"
#include "perf_run.h"
#include "aud_rec.h"

#define DESMUME_SAMPLE_RATE 48000
#define CHANSTAT_STOPPED          0
#define CHANSTAT_PLAY             1
#define K_ADPCM_LOOPING_RECOVERY_INDEX 99999

namespace {

FORCEINLINE u32 u32floor(float f){
	return (u32)f;
}
FORCEINLINE u32 u32floor(double d){
	return (u32)d;
}

//same as above but works for negative values too.
//be sure that the results are the same thing as floorf!
FORCEINLINE s32 s32floor(float f){
	return (s32)floorf(f);
}


static FORCEINLINE u32 sputrunc(float f) { return u32floor(f); }
static FORCEINLINE u32 sputrunc(double d) { return u32floor(d); }
static FORCEINLINE s32 spumuldiv7(s32 val, u8 multiplier) {
	assert(multiplier <= 127);
	return (multiplier == 127) ? val : ((val * multiplier) >> 7);
}

struct channel_struct
{
	channel_struct()
	{}
	u32 num;
	u8 vol;
	u8 datashift;
	u8 hold;
	u8 pan;
	u8 waveduty;
	u8 repeat;
	u8 format;
	u8 status;
	u32 addr;
	u16 timer;
	u16 loopstart;
	u32 length;
	u32 totlength;
	double double_totlength_shifted;
	union {
		s8 *buf8;
		s16 *buf16;
	};
	double sampcnt;
	double sampinc;
	// ADPCM specific
	u32 lastsampcnt;
	s16 pcm16b, pcm16b_last;
	s16 loop_pcm16b;
	int index;
	int loop_index;
	u16 x;
	s16 psgnoise_last;
};

class SPU_struct
{
public:
	SPU_struct(int buffersize);
   u32 bufpos;
   u32 buflength;
   s32 *sndbuf;
   s16 *outbuf;
   u32 bufsize;
   channel_struct channels[16];

   void reset();
   ~SPU_struct();
   void KeyOn(int channel);
   void WriteByte(u32 addr, u8 val);
   void WriteWord(u32 addr, u16 val);
   void WriteLong(u32 addr, u32 val);
   
   //kills all channels but leaves SPU otherwise running normally
   void ShutUp();
};

SPU_struct *SPU_core, *SPU_user;

static const int format_shift[] = { 2, 1, 3, 0 };

static const s8 indextbl[8] =
{
	-1, -1, -1, -1, 2, 4, 6, 8
};

static const u16 adpcmtbl[89] =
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

static const s16 wavedutytbl[8][8] = {
	{ -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, 0x7FFF },
	{ -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, 0x7FFF, 0x7FFF },
	{ -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF },
	{ -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF },
	{ -0x7FFF, -0x7FFF, -0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF },
	{ -0x7FFF, -0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF },
	{ -0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF, 0x7FFF },
	{ -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF }
};

static s32 precalcdifftbl[89][16];
static u8 precalcindextbl[89][8];

static const double ARM7_CLOCK = 33513982;

static const double samples_per_hline = (DESMUME_SAMPLE_RATE / 59.8261f) / 263.0f;

static double samples = 0;

template<typename T>
static FORCEINLINE T MinMax(T val, T min, T max)
{
	if (val < min)
		return min;
	else if (val > max)
		return max;

	return val;
}

void SPU_struct::reset()
{
	memset(sndbuf,0,bufsize*2*4);
	memset(outbuf,0,bufsize*2*2);

	memset((void *)channels, 0, sizeof(channel_struct) * 16);

	for(int i = 0; i < 16; i++)
	{
		channels[i].num = i;
	}
}

SPU_struct::SPU_struct(int buffersize)
	: bufpos(0)
	, buflength(0)
	, sndbuf(0)
	, outbuf(0)
	, bufsize(buffersize)
{
	sndbuf = new s32[buffersize*2];
	outbuf = new s16[buffersize*2];
	reset();
}

SPU_struct::~SPU_struct()
{
	delete[] sndbuf;
	delete[] outbuf;
}

static FORCEINLINE void adjust_channel_timer(channel_struct *chan)
{
	chan->sampinc = (((double)ARM7_CLOCK) / ((DESMUME_SAMPLE_RATE * 2) * (double)(0x10000 - chan->timer)));
}

void SPU_struct::KeyOn(int channel)
{
	channel_struct &thischan = channels[channel];

	adjust_channel_timer(&thischan);

	//LOG("Channel %d key on: vol = %d, datashift = %d, hold = %d, pan = %d, waveduty = %d, repeat = %d, format = %d, source address = %07X,"
	//		"timer = %04X, loop start = %04X, length = %06X, MMU.ARM7_REG[0x501] = %02X\n", channel, chan->vol, chan->datashift, chan->hold, 
	//		chan->pan, chan->waveduty, chan->repeat, chan->format, chan->addr, chan->timer, chan->loopstart, chan->length, T1ReadByte(MMU.ARM7_REG, 0x501));

	switch(thischan.format)
	{
	case 0: // 8-bit
		thischan.buf8 = (s8*)&MMU.MMU_MEM[1][(thischan.addr>>20)&0xFF][(thischan.addr & MMU.MMU_MASK[1][(thischan.addr >> 20) & 0xFF])];
	//	thischan.loopstart = thischan.loopstart << 2;
	//	thischan.length = (thischan.length << 2) + thischan.loopstart;
		thischan.sampcnt = -3;
		break;
	case 1: // 16-bit
		thischan.buf16 = (s16 *)&MMU.MMU_MEM[1][(thischan.addr>>20)&0xFF][(thischan.addr & MMU.MMU_MASK[1][(thischan.addr >> 20) & 0xFF])];
	//	thischan.loopstart = thischan.loopstart << 1;
	//	thischan.length = (thischan.length << 1) + thischan.loopstart;
		thischan.sampcnt = -3;
		break;
	case 2: // ADPCM
		{
			thischan.buf8 = (s8*)&MMU.MMU_MEM[1][(thischan.addr>>20)&0xFF][(thischan.addr & MMU.MMU_MASK[1][(thischan.addr >> 20) & 0xFF])];
			thischan.pcm16b = (s16)((thischan.buf8[1] << 8) | thischan.buf8[0]);
			thischan.pcm16b_last = thischan.pcm16b;
			thischan.index = thischan.buf8[2] & 0x7F;
			thischan.lastsampcnt = 7;
			thischan.sampcnt = -3;
			thischan.loop_index = K_ADPCM_LOOPING_RECOVERY_INDEX;
		//	thischan.loopstart = thischan.loopstart << 3;
		//	thischan.length = (thischan.length << 3) + thischan.loopstart;
			break;
		}
	case 3: // PSG
		{
			thischan.sampcnt = -1;
			thischan.x = 0x7FFF;
			break;
		}
	default: break;
	}

	thischan.double_totlength_shifted = (double)(thischan.totlength << format_shift[thischan.format]);

	if(thischan.format != 3)
	{
		if(thischan.double_totlength_shifted == 0)
		{
			printf("INFO: Stopping channel %d due to zero length\n",channel);
			thischan.status = CHANSTAT_STOPPED;
		}
	}
}

//////////////////////////////////////////////////////////////////////////////

void SPU_struct::WriteByte(u32 addr, u8 val)
{
	channel_struct &thischan=channels[(addr >> 4) & 0xF];
	switch(addr & 0xF) {
		case 0x0:
			thischan.vol = val & 0x7F;
			break;
		case 0x1: {
			thischan.datashift = val & 0x3;
			if (thischan.datashift == 3)
				thischan.datashift = 4;
			thischan.hold = (val >> 7) & 0x1;
			break;
		}
		case 0x2:
			thischan.pan = val & 0x7F;
			break;
		case 0x3: {
			thischan.waveduty = val & 0x7;
			thischan.repeat = (val >> 3) & 0x3;
			thischan.format = (val >> 5) & 0x3;
			if((!thischan.status) && BIT7(val))
				KeyOn((addr >> 4) & 0xF);
			thischan.status = BIT7(val);
			break;
		}
	}

}

void SPU_struct::WriteWord(u32 addr, u16 val)
{
	channel_struct &thischan=channels[(addr >> 4) & 0xF];
	switch(addr & 0xF)
	{
	case 0x0:
		thischan.vol = val & 0x7F;
		thischan.datashift = (val >> 8) & 0x3;
		if (thischan.datashift == 3)
			thischan.datashift = 4;
		thischan.hold = (val >> 15) & 0x1;
		break;
	case 0x2:
		thischan.pan = val & 0x7F;
		thischan.waveduty = (val >> 8) & 0x7;
		thischan.repeat = (val >> 11) & 0x3;
		thischan.format = (val >> 13) & 0x3;
		if((!thischan.status) && BIT15(val))
			KeyOn((addr >> 4) & 0xF);
		thischan.status = BIT15(val);
		break;
	case 0x8:
		thischan.timer = val & 0xFFFF;
		adjust_channel_timer(&thischan);
		break;
	case 0xA:
		thischan.loopstart = val;
		thischan.totlength = thischan.length + thischan.loopstart;
		thischan.double_totlength_shifted = (double)(thischan.totlength << format_shift[thischan.format]);
		break;
	case 0xC:
		WriteLong(addr,((u32)T1ReadWord(MMU.ARM7_REG, addr+2) << 16) | val);
		break;
	case 0xE:
		WriteLong(addr,((u32)T1ReadWord(MMU.ARM7_REG, addr-2)) | ((u32)val<<16));
		break;
	}
}

void SPU_struct::WriteLong(u32 addr, u32 val)
{
	channel_struct &thischan=channels[(addr >> 4) & 0xF];
	switch(addr & 0xF)
	{
	case 0x0:
		thischan.vol = val & 0x7F;
		thischan.datashift = (val >> 8) & 0x3;
		if (thischan.datashift == 3)
			thischan.datashift = 4;
		thischan.hold = (val >> 15) & 0x1;
		thischan.pan = (val >> 16) & 0x7F;
		thischan.waveduty = (val >> 24) & 0x7;
		thischan.repeat = (val >> 27) & 0x3;
		thischan.format = (val >> 29) & 0x3;
		if((!thischan.status) && BIT31(val))
			KeyOn((addr >> 4) & 0xF);
		thischan.status = BIT31(val);
		break;
	case 0x4:
		thischan.addr = val & 0x7FFFFFF;
		break;
	case 0x8:
		thischan.timer = val & 0xFFFF;
		thischan.loopstart = val >> 16;
		adjust_channel_timer(&thischan);
		break;
	case 0xC:
		thischan.length = val & 0x3FFFFF;
		thischan.totlength = thischan.length + thischan.loopstart;
		thischan.double_totlength_shifted = (double)(thischan.totlength << format_shift[thischan.format]);
		break;
	}
}

enum SPUInterpolationMode { SPUInterpolation_None = 0, SPUInterpolation_Linear = 1 };

template<SPUInterpolationMode INTERPOLATE_MODE> static FORCEINLINE s32 Interpolate(s32 a, s32 b, double _ratio)
{
	float ratio = (float)_ratio;
	//linear interpolation
	ratio = ratio - sputrunc(ratio);
	return s32floor((1-ratio)*a + ratio*b);
}

//////////////////////////////////////////////////////////////////////////////

template<SPUInterpolationMode INTERPOLATE_MODE> static FORCEINLINE void Fetch8BitData(channel_struct *chan, s32 *data)
{
	if (chan->sampcnt < 0)
	{
		*data = 0;
		return;
	}

	u32 loc = sputrunc(chan->sampcnt);
	if(INTERPOLATE_MODE != SPUInterpolation_None)
	{
		s32 a = (s32)(chan->buf8[loc] << 8);
		if(loc < (chan->totlength << 2) - 1) {
			s32 b = (s32)(chan->buf8[loc + 1] << 8);
			a = Interpolate<INTERPOLATE_MODE>(a, b, chan->sampcnt);
		}
		*data = a;
	}
	else
		*data = (s32)chan->buf8[loc] << 8;
}

// PCM16 sample data sits in emulated (little-endian) memory: a host s16 load
// byte-swaps every sample on the big-endian Wii.
static FORCEINLINE s32 ReadPCM16(const channel_struct * const chan, u32 loc)
{
	return (s32)(s16)T1ReadWord(chan->buf16, loc << 1);
}

template<SPUInterpolationMode INTERPOLATE_MODE> static FORCEINLINE void Fetch16BitData(const channel_struct * const chan, s32 *data)
{
	if (chan->sampcnt < 0)
	{
		*data = 0;
		return;
	}

	if(INTERPOLATE_MODE != SPUInterpolation_None)
	{
		u32 loc = sputrunc(chan->sampcnt);
		s32 a = ReadPCM16(chan, loc), b;
		if(loc < (chan->totlength << 1) - 1)
		{
			b = ReadPCM16(chan, loc + 1);
			a = Interpolate<INTERPOLATE_MODE>(a, b, chan->sampcnt);
		}
		*data = a;
	}
	else
		*data = ReadPCM16(chan, sputrunc(chan->sampcnt));
}

template<SPUInterpolationMode INTERPOLATE_MODE> static FORCEINLINE void FetchADPCMData(channel_struct * const chan, s32 * const data)
{
	if (chan->sampcnt < 8)
	{
		*data = 0;
		return;
	}

	// No sense decoding, just return the last sample
	if (chan->lastsampcnt != sputrunc(chan->sampcnt)){

	    const u32 endExclusive = sputrunc(chan->sampcnt+1);
	    for (u32 i = chan->lastsampcnt+1; i < endExclusive; i++)
	    {
	    	const u32 shift = (i&1)<<2;
	    	const u32 data4bit = (((u32)chan->buf8[i >> 1]) >> shift);

	    	const s32 diff = precalcdifftbl[chan->index][data4bit & 0xF];
	    	chan->index = precalcindextbl[chan->index][data4bit & 0x7];

	    	chan->pcm16b_last = chan->pcm16b;
	    	chan->pcm16b = MinMax(chan->pcm16b+diff, -0x8000, 0x7FFF);

			if(i == ((u32)(chan->loopstart)<<3)) {
				if(chan->loop_index != K_ADPCM_LOOPING_RECOVERY_INDEX) printf("over-snagging\n");
				chan->loop_pcm16b = chan->pcm16b;
				chan->loop_index = chan->index;
			}
	    }

	    chan->lastsampcnt = sputrunc(chan->sampcnt);
    }

	if(INTERPOLATE_MODE != SPUInterpolation_None)
		*data = Interpolate<INTERPOLATE_MODE>((s32)chan->pcm16b_last,(s32)chan->pcm16b,chan->sampcnt);
	else
		*data = (s32)chan->pcm16b;
}

static FORCEINLINE void FetchPSGData(channel_struct *chan, s32 *data)
{
	if (chan->sampcnt < 0)
	{
		*data = 0;
		return;
	}

	if(chan->num < 8)
	{
		*data = 0;
	}
	else if(chan->num < 14)
	{
		*data = (s32)wavedutytbl[chan->waveduty][(sputrunc(chan->sampcnt)) & 0x7];
	}
	else
	{
		if(chan->lastsampcnt == sputrunc(chan->sampcnt))
		{
			*data = (s32)chan->psgnoise_last;
			return;
		}

		u32 max = sputrunc(chan->sampcnt);
		for(u32 i = chan->lastsampcnt; i < max; i++)
		{
			if(chan->x & 0x1)
			{
				chan->x = (chan->x >> 1) ^ 0x6000;
				chan->psgnoise_last = -0x7FFF;
			}
			else
			{
				chan->x >>= 1;
				chan->psgnoise_last = 0x7FFF;
			}
		}

		chan->lastsampcnt = sputrunc(chan->sampcnt);

		*data = (s32)chan->psgnoise_last;
	}
}

//////////////////////////////////////////////////////////////////////////////

static FORCEINLINE void MixL(SPU_struct* SPU, channel_struct *chan, s32 data)
{
	data = spumuldiv7(data, chan->vol) >> chan->datashift;
	SPU->sndbuf[SPU->bufpos<<1] += data;
}

static FORCEINLINE void MixR(SPU_struct* SPU, channel_struct *chan, s32 data)
{
	data = spumuldiv7(data, chan->vol) >> chan->datashift;
	SPU->sndbuf[(SPU->bufpos<<1)+1] += data;
}

static FORCEINLINE void MixLR(SPU_struct* SPU, channel_struct *chan, s32 data)
{
	data = spumuldiv7(data, chan->vol) >> chan->datashift;
	SPU->sndbuf[SPU->bufpos<<1] += spumuldiv7(data, 127 - chan->pan);
	SPU->sndbuf[(SPU->bufpos<<1)+1] += spumuldiv7(data, chan->pan);
}

//////////////////////////////////////////////////////////////////////////////

// Back into the loop after running past its end. A loop of no samples (SOUNDxLEN = 0, possible
// at any time while the channel plays) stays on its start: subtracting 0 would never end.
static FORCEINLINE void WrapLoop(channel_struct *chan, const double loopstart)
{
	const double looplen = chan->double_totlength_shifted - loopstart;
	if (looplen <= 0) { chan->sampcnt = loopstart; return; }
	while (chan->sampcnt > chan->double_totlength_shifted)
		chan->sampcnt -= looplen;
}

template<int FORMAT> static FORCEINLINE void TestForLoop(SPU_struct *SPU, channel_struct *chan)
{
	const int shift = (FORMAT == 0 ? 2 : 1);

	chan->sampcnt += chan->sampinc;

	if (chan->sampcnt > chan->double_totlength_shifted)
	{
		// Do we loop? Or are we done?
		if (chan->repeat == 1)
		{
			WrapLoop(chan, (double)(chan->loopstart << shift));
			//chan->sampcnt = (double)(chan->loopstart << shift);
		}
		else
		{
			chan->status = CHANSTAT_STOPPED;

			if(SPU == SPU_core)
				MMU.ARM7_REG[0x403 + (((chan-SPU->channels) ) * 0x10)] &= 0x7F;
			SPU->bufpos = SPU->buflength;
		}
	}
}

static FORCEINLINE void TestForLoop2(SPU_struct *SPU, channel_struct *chan)
{
	chan->sampcnt += chan->sampinc;

	if (chan->sampcnt > chan->double_totlength_shifted)
	{
		// Do we loop? Or are we done?
		if (chan->repeat == 1)
		{
			WrapLoop(chan, (double)(chan->loopstart << 3));

			if(chan->loop_index == K_ADPCM_LOOPING_RECOVERY_INDEX)
			{
				chan->pcm16b = (s16)((chan->buf8[1] << 8) | chan->buf8[0]);
				chan->index = chan->buf8[2] & 0x7F;
				chan->lastsampcnt = 7;
			}
			else
			{
				chan->pcm16b = chan->loop_pcm16b;
				chan->index = chan->loop_index;
				chan->lastsampcnt = (chan->loopstart << 3);
			}
		}
		else
		{
			chan->status = CHANSTAT_STOPPED;
			if(SPU == SPU_core)
				MMU.ARM7_REG[0x403 + (((chan-SPU->channels) ) * 0x10)] &= 0x7F;
			SPU->bufpos = SPU->buflength;
		}
	}
}

template<int CHANNELS> FORCEINLINE static void SPU_Mix(SPU_struct* SPU, channel_struct *chan, s32 data)
{
	switch(CHANNELS)
	{
		case 0: MixL(SPU, chan, data); break;
		case 1: MixLR(SPU, chan, data); break;
		case 2: MixR(SPU, chan, data); break;
	}
}

template<int FORMAT, SPUInterpolationMode INTERPOLATE_MODE, int CHANNELS> 
	FORCEINLINE static void ____SPU_ChanUpdate(SPU_struct* const SPU, channel_struct* const chan)
{
	for (; SPU->bufpos < SPU->buflength; SPU->bufpos++)
	{
		if(CHANNELS != -1)
		{
			s32 data;
			switch(FORMAT)
			{
				case 0: Fetch8BitData<INTERPOLATE_MODE>(chan, &data); break;
				case 1: Fetch16BitData<INTERPOLATE_MODE>(chan, &data); break;
				case 2: FetchADPCMData<INTERPOLATE_MODE>(chan, &data); break;
				case 3: FetchPSGData(chan, &data); break;
			}
			SPU_Mix<CHANNELS>(SPU, chan, data);
		}

		switch(FORMAT) {
			case 0: case 1: TestForLoop<FORMAT>(SPU, chan); break;
			case 2: TestForLoop2(SPU, chan); break;
			case 3: chan->sampcnt += chan->sampinc; break;
		}
	}
}

template<int FORMAT, SPUInterpolationMode INTERPOLATE_MODE> 
	FORCEINLINE static void ___SPU_ChanUpdate(const bool actuallyMix, SPU_struct* const SPU, channel_struct* const chan)
{
	if(!actuallyMix)
		____SPU_ChanUpdate<FORMAT,INTERPOLATE_MODE,-1>(SPU,chan);
	else if (chan->pan == 0)
		____SPU_ChanUpdate<FORMAT,INTERPOLATE_MODE,0>(SPU,chan);
	else if (chan->pan == 127)
		____SPU_ChanUpdate<FORMAT,INTERPOLATE_MODE,2>(SPU,chan);
	else
		____SPU_ChanUpdate<FORMAT,INTERPOLATE_MODE,1>(SPU,chan);
}

template<SPUInterpolationMode INTERPOLATE_MODE> 
	FORCEINLINE static void __SPU_ChanUpdate(const bool actuallyMix, SPU_struct* const SPU, channel_struct* const chan)
{
	switch(chan->format)
	{
		case 0: ___SPU_ChanUpdate<0,INTERPOLATE_MODE>(actuallyMix, SPU, chan); break;
		case 1: ___SPU_ChanUpdate<1,INTERPOLATE_MODE>(actuallyMix, SPU, chan); break;
		case 2: ___SPU_ChanUpdate<2,INTERPOLATE_MODE>(actuallyMix, SPU, chan); break;
		case 3: ___SPU_ChanUpdate<3,INTERPOLATE_MODE>(actuallyMix, SPU, chan); break;
		default: assert(false);
	}
}

static void SPU_MixAudio(bool actuallyMix, SPU_struct *SPU, int length)
{
	u8 vol;

	if(actuallyMix)
	{
		memset(SPU->sndbuf, 0, length*4*2);
		memset(SPU->outbuf, 0, length*2*2);
	}
	
	// If the sound speakers are disabled, don't output audio
	if(!(T1ReadWord(MMU.ARM7_REG, 0x304) & 0x01))
		return;

	// If Master Enable isn't set, don't output audio
	if (!(T1ReadByte(MMU.ARM7_REG, 0x501) & 0x80))
		return;

	vol = T1ReadByte(MMU.ARM7_REG, 0x500) & 0x7F;

	for(int i=0;i<16;i++)
	{
		channel_struct *chan = &SPU->channels[i];
	
		if (chan->status != CHANSTAT_PLAY)
			continue;

		// GBATEK: a loop with SOUNDxPNT + SOUNDxLEN too small stays busy without sound
		if (chan->repeat == 1 && chan->format != 3 && chan->totlength == 0)
			continue;

		SPU->bufpos = 0;
		SPU->buflength = length;

		// Mix audio
		__SPU_ChanUpdate<SPUInterpolation_Linear>(actuallyMix, SPU, chan);
	}

	// convert from 32-bit->16-bit
	if(actuallyMix)
		for (int i = 0; i < length*2; i++)
		{
			// Apply Master Volume
			SPU->sndbuf[i] = spumuldiv7(SPU->sndbuf[i], vol);

			if (SPU->sndbuf[i] > 0x7FFF)
				SPU->outbuf[i] = 0x7FFF;
			else if (SPU->sndbuf[i] < -0x8000)
				SPU->outbuf[i] = -0x8000;
			else
				SPU->outbuf[i] = (s16)SPU->sndbuf[i];
		}
}

//////////////////////////////////////////////////////////////////////////////


u32 SNDOGCGetAudioSpace();
void SNDOGCUpdateAudio(s16 *buffer, u32 num_samples);

void SPU_Emulate_user()
{
	u32 audiosize = SNDOGCGetAudioSpace();
	if (audiosize > 0)
	{
		if (audiosize > SPU_user->bufsize) audiosize = SPU_user->bufsize;
		SPU_MixAudio(true, SPU_user, audiosize);
		SNDOGCUpdateAudio(SPU_user->outbuf, audiosize);
	}
}

static u8 *stereodata16[2] = {NULL, NULL};
static u8 *tmpbuffer = NULL;
static u8 whichab;
static u32 soundpos;
static u32 soundoffset;
static u32 soundbufsize;
static lwpq_t audioqueue = LWP_TQUEUE_NULL;
static lwp_t audiothread = LWP_THREAD_NULL;
static mutex_t audiomutex = LWP_MUTEX_NULL;
static volatile bool audiostop = false;	// DeInit -> audio_thread: leave the loop
static volatile bool audiodone = false;	// audio_thread -> DeInit: loop left

static void *audio_thread(void*)
{
	u8 *sdata, *soundbuf;
	prThreadIs("audio");
	while(!audiostop)
	{
		SPU_Emulate_user();
		usleep(10);
		LWP_MutexLock(audiomutex);

		whichab ^= 1;
		sdata = (u8*)stereodata16[whichab];
		soundbuf = (u8*)tmpbuffer;

		for (u32 i = 0; i < soundbufsize; i++)
		{
			if (soundpos >= soundbufsize)
				soundpos = 0;

			sdata[i] = soundbuf[soundpos];
			soundpos++;
		}

		LWP_MutexUnlock(audiomutex);

		if (!audiostop)
			LWP_ThreadSleep(audioqueue);
	}

	audiodone = true;
	return NULL;
}

//////////////////////////////////////////////////////////////////////////////

static const u8 *s_armedBuf;      // (what the callback armed last time: it starts now)
static void MixAudio()
{
	audRecBlock(s_armedBuf, soundbufsize);
	s_armedBuf = stereodata16[whichab];
	DCFlushRange(stereodata16[whichab], soundbufsize);
	AUDIO_InitDMA((u32) stereodata16[whichab], soundbufsize);

	LWP_ThreadSignal(audioqueue);
}

//////////////////////////////////////////////////////////////////////////////

void SNDOGCUpdateAudio(s16 *buffer, u32 num_samples)
{
	u32 copy1size = 0, copy2size = 0;
	LWP_MutexLock(audiomutex);

	if ((soundbufsize - soundoffset) < (num_samples * sizeof(s16) * 2))
	{
		copy1size = (soundbufsize - soundoffset);
		copy2size = (num_samples * sizeof(s16) * 2) - copy1size;
	}
	else
	{
		copy1size = (num_samples * sizeof(s16) * 2);
		copy2size = 0;
	}

	memcpy((((u8 *)tmpbuffer)+soundoffset), buffer, copy1size);

	if (copy2size)
		memcpy(tmpbuffer, ((u8 *) buffer) + copy1size, copy2size);

	soundoffset += copy1size + copy2size;
	soundoffset %= soundbufsize;

	LWP_MutexUnlock(audiomutex);
}

//////////////////////////////////////////////////////////////////////////////

u32 SNDOGCGetAudioSpace()
{
	u32 freespace=0;

	if (soundoffset > soundpos)
		freespace = soundbufsize - soundoffset + soundpos;
	else
		freespace = soundpos - soundoffset;

	return (freespace / sizeof(s16) / 2);
}

//////////////////////////////////////////////////////////////////////////////

int oldInit()
{
	const int buffersize = 768 * 2;
	SPU_user = new SPU_struct(768);
	SPU_core = new SPU_struct(16);
	s_armedBuf = NULL;
	whichab = 0;

	// The mixed samples go straight to the audio interface's DMA; the DSP is not used (ASND, which
	// used to be initialised here, only did these three calls for us and left its mixer task running
	// on the DSP after the program had quit).
	AUDIO_Init(NULL);
	AUDIO_StopDMA();
	AUDIO_SetDSPSampleRate(AI_SAMPLERATE_48KHZ);

	soundoffset = 0;
	soundbufsize = buffersize;
	soundpos = 0;

	if ((stereodata16[0] = (u8 *)memalign(32, soundbufsize)) == NULL ||
	    (stereodata16[1] = (u8 *)memalign(32, soundbufsize)) == NULL ||
		(tmpbuffer       = (u8 *)malloc(soundbufsize)) == NULL)
	{
		free(stereodata16[0]);
		free(stereodata16[1]);
		stereodata16[0] = stereodata16[1] = NULL;
		return -1;
	}

	memset(stereodata16[0], 0, soundbufsize);
	memset(stereodata16[1], 0, soundbufsize);
	memset(tmpbuffer,       0, soundbufsize);

	DCFlushRange(stereodata16[0], soundbufsize);
	DCFlushRange(stereodata16[1], soundbufsize);
	AUDIO_InitDMA((u32)stereodata16[whichab],soundbufsize);
	AUDIO_StartDMA();

	if (audiomutex == LWP_MUTEX_NULL)
		LWP_MutexInit(&audiomutex, false);

	if (audioqueue == LWP_TQUEUE_NULL)
		LWP_InitQueue(&audioqueue);
	
	if (audiothread == LWP_THREAD_NULL) {
		audiostop = false;
		audiodone = false;
		LWP_CreateThread(&audiothread, lwpEntry<audio_thread>, NULL, NULL, 0, 67);
	}

	AUDIO_RegisterDMACallback(MixAudio);
	MixAudio();
	return 0;
}

void oldDeInit()
{
	AUDIO_RegisterDMACallback(NULL);
	AUDIO_StopDMA();

	// audio_thread runs SPU_Emulate_user() and reads the buffers below; stop and
	// join it before they (and SPU_user, freed by SPU_DeInit right after) go away.
	// A signal sent while it is not yet asleep is lost, so keep waking it until it
	// reports out of the loop; it sleeps on audioqueue between DMA callbacks, and
	// the callback is already unregistered.
	if (audiothread != LWP_THREAD_NULL) {
		audiostop = true;
		while (!audiodone) {
			LWP_ThreadSignal(audioqueue);
			usleep(100);
		}
		LWP_JoinThread(audiothread, NULL);
		audiothread = LWP_THREAD_NULL;
	}
	if (audioqueue != LWP_TQUEUE_NULL) {
		LWP_CloseQueue(audioqueue);
		audioqueue = LWP_TQUEUE_NULL;
	}

	if (stereodata16[0])
		free(stereodata16[0]);
	if (stereodata16[1])
		free(stereodata16[1]);
	if (tmpbuffer)
		free(tmpbuffer);
	stereodata16[0] = stereodata16[1] = NULL;
	tmpbuffer = NULL;

	LWP_MutexDestroy(audiomutex);
	audiomutex = LWP_MUTEX_NULL;
	delete SPU_user; delete SPU_core; SPU_user = SPU_core = NULL;
}

void oldNop() {}
double s_samples;

} // namespace

SoundInterface_struct SNDOld = { 99, "OGC, run 15", oldInit, oldDeInit, oldNop, oldNop };

void spuOldTables()
{
	for (int j = 0; j < 89; j++)
	{
		for (int i = 0; i < 16; i++)
		{
			precalcdifftbl[j][i] = (((i & 0x7) * 2 + 1) * adpcmtbl[j] / 8);
			if (i & 0x8) precalcdifftbl[j][i] = -precalcdifftbl[j][i];
		}
		for (int i = 0; i < 8; i++) precalcindextbl[j][i] = MinMax((j + indextbl[i]), 0, 88);
	}
}

void spuOldReset()
{
	if (SPU_core) SPU_core->reset();
	if (SPU_user) SPU_user->reset();
	s_samples = 0;
}

void spuOldLine()
{
	s_samples += samples_per_hline;
	const int n = (int)s_samples;
	s_samples -= n;
	SPU_MixAudio(false, SPU_core, n);
}

void spuOldWrite(u32 addr, u32 size, u32 val)
{
	if (addr < 0x500)
		for (int k = 0; k < 2; k++)
		{
			SPU_struct *s = k ? SPU_user : SPU_core;
			if (size == 1) s->WriteByte(addr, val); else if (size == 2) s->WriteWord(addr, val); else s->WriteLong(addr, val);
		}
	if (size == 1) T1WriteByte(MMU.ARM7_REG, addr, val);
	else if (size == 2) T1WriteWord(MMU.ARM7_REG, addr, val);
	else T1WriteLong(MMU.ARM7_REG, addr, val);
}

// A channel after a savestate load; the registers are loaded already.
void spuOldSet(int ch, bool on, double pos, s32 val, int idx, u16 lfsr)
{
	if (!SPU_core) return;
	u32 level;
	_CPU_ISR_Disable(level);
	for (int k = 0; k < 2; k++)
	{
		SPU_struct *s = k ? SPU_user : SPU_core;
		channel_struct &c = s->channels[ch];
		c.status = CHANSTAT_STOPPED;
		const u32 a = 0x400 + ch * 0x10;
		for (int o = 4; o < 16; o += 4) s->WriteLong(a + o, T1ReadLong(MMU.ARM7_REG, a + o));
		s->WriteLong(a, T1ReadLong(MMU.ARM7_REG, a) & 0x7FFFFFFF);
		if (!on) continue;
		s->KeyOn(ch);
		c.status = CHANSTAT_PLAY;
		c.sampcnt = pos; c.lastsampcnt = pos < 0 ? 7 : (u32)pos; c.pcm16b = c.pcm16b_last = val; c.index = idx; c.x = lfsr;
	}
	_CPU_ISR_Restore(level);
}

#endif
