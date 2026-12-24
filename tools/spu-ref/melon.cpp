// melon.cpp - melonDS's own SPU.cpp (unmodified, taken from its git repository by build.sh) under driver.h.
#include "driver.h"
#include <array>
#include <functional>
#include <cmath>
#define private public
#include "SPU.h"
#undef private
#include "NDS.h"
using namespace melonDS;
static NDS s_nds;
static SPU *s_spu;
u32 NDS::ARM7Read32(u32 a) { u32 v; memcpy(&v, memAt(a), 4); return v; }
void NDS::ARM7Write32(u32 a, u32 v) { memcpy(memAt(a), &v, 4); }
static void engReset()
{
	delete s_spu; s_spu = new SPU(s_nds, AudioBitDepth::_16Bit, AudioInterpolation::None, 48000);
	s_spu->Reset(); s_spu->SetPowerCnt(1); s_spu->SetBias(0x200);
}
static u8 g_reg[0x120];
static void engWrite(u32 addr, int size, u32 val)
{
	// registers melonDS only takes as words: merge
	const u32 o = addr - 0x400;
	for (int i = 0; i < size && o + i < 0x120; i++) g_reg[o + i] = val >> 8 * i;
	addr |= 0x04000000;
	auto r = [&](u32 a) { return g_reg[a] | g_reg[a+1] << 8 | g_reg[a+2] << 16 | (u32)g_reg[a+3] << 24; };
	const bool chan = o < 0x100, cnt = chan && (o & 15) < 4;
	if (size == 4) { s_spu->Write32(addr, val); return; }
	if (cnt || (o >= 0x100 && o < 0x10A)) { if (size == 2) s_spu->Write16(addr, val); else if ((addr & 0xFFE) != 0x504) s_spu->Write8(addr, val); return; }
	if (chan || o >= 0x110) s_spu->Write32(addr & ~3u, r(o & ~3u));
}
static void engPlaying(int n, s32 pos, u32 frac, s32, int, u16 lfsr)
{
	if (n >= 16) { s_spu->Capture[n - 16].Pos = s_spu->Capture[n - 16].FIFOWriteOffset = pos; return; }
	SPUChannel &c = s_spu->Channels[n];
	c.Cnt |= 0x80000000; c.Start();
	const int f = c.Cnt >> 29 & 3;
	for (s32 i = 0; i < pos + (f == 3 ? 1 : 3) && c.Cnt >> 31; i++)
		switch (f) { case 0: c.NextSample_PCM8(); break; case 1: c.NextSample_PCM16(); break; case 2: c.NextSample_ADPCM(); break;
			default: if (n < 14) c.NextSample_PSG(); else c.NextSample_Noise(); }
	c.Timer = c.TimerReload + (u32)((u64)frac * (0x10000 - c.TimerReload) >> 16);
	if (n >= 14 && f == 3) c.NoiseVal = lfsr;
}
static void engMix(s16 out[2])
{
	u8 vol[16];
	if (g_solo >= 0) for (int n = 0; n < 16; n++)
	{
		vol[n] = s_spu->Channels[n].Volume;
		if (n != g_solo && !((n == 1 && s_spu->Cnt & 0x1000) || (n == 3 && s_spu->Cnt & 0x2000))) s_spu->Channels[n].Volume = 0;
	}
	s_spu->Mix(512);
	if (g_solo >= 0) for (int n = 0; n < 16; n++) s_spu->Channels[n].Volume = vol[n];
	out[0] = s_spu->OutputLastSamples[0]; out[1] = s_spu->OutputLastSamples[1];
}
int main(int argc, char **argv) { return engineMain(argc, argv); }
