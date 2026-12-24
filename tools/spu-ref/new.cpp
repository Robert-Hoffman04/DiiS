// new.cpp - DiiS's current sound (source/SPU.cpp, source/spu_out.cpp) under driver.h.
//   new <log> <out.wav> [channel]          the emulated samples, to compare with ref bit for bit
//   new <log> <out.wav> <channel|-1> <pace>  what the audio thread plays at that pace (pace.h), 48 kHz
#include "driver.h"
#include "pace.h"
#include "SPU.cpp"
MmuShim MMU; GameInfoShim gameInfo; CommonShim CommonSettings; u64 nds_timer;
static SoundInterface_struct s_core = { 1, "", dummyInit, dummyNop, dummyNop, dummyNop };
SoundInterface_struct *SNDCoreList[] = { &s_core, NULL };
static Wav s_raw; static bool s_chain;
#define spuOutPush realPush
#define spuOutReset realReset
#include "spu_out.cpp"
#undef spuOutPush
#undef spuOutReset
void spuOutPush(const s16 *p, u32 n) { if (s_chain) realPush(p, n); else for (u32 i = 0; i < n; i++) s_raw.put(p[2*i], p[2*i+1]); }
void spuOutReset() { realReset(); }
int main(int argc, char **argv)
{
	if (argc < 3 || !loadLog(argv[1])) return 1;
	if (argc > 3 && atoi(argv[3]) >= 0) for (int i = 0; i < 16; i++) CommonSettings.spu_muteChannels[i] = i != atoi(argv[3]);
	s_chain = argc > 4; Pace pace(s_chain ? argv[4] : "1");
	for (int p = 0; p < 2; p++) for (int i = 0; i < 256; i++) { MMU.MMU_MEM[p][i] = g_none; MMU.MMU_MASK[p][i] = 31; }
	for (int i = 0x20; i < 0x30; i++) { MMU.MMU_MEM[1][i] = g_main; MMU.MMU_MASK[1][i] = 0x3FFFFF; }
	for (int i = 0x30; i < 0x40; i++) { MMU.MMU_MEM[1][i] = g_wram; MMU.MMU_MASK[1][i] = 0xFFFF; }
	SPU_Init(1); T1WriteWord(MMU.ARM7_REG, 0x304, 1);
	Wav out; out.rate = 48000; s_raw.rate = 32728;
	u64 line = g_log[0].t, t0 = line; double block = 0; bool first = true;
	for (const Rec &r : g_log)
	{
		if (argc > 3 && atoi(argv[3]) >= 0)       // solo: the channels that play the captures stay
			for (int i = 1; i < 4; i += 2) CommonSettings.spu_muteChannels[i] = i != atoi(argv[3]) && !(i == 1 ? s_mute1 : s_mute3);
		if (r.kind == 'R' || first)      // the timeline starts at the first sample after t
		{
			SPU_Reset(); s_raw.s.clear(); out.s.clear(); line = t0 = r.t; block = 0; nds_timer = r.t; SPU_Emulate_core(); first = false;
		}
		for (;;)
		{
			const double tb = pace.host(line - t0);
			if (s_chain && block < tb && block < pace.host(r.t - t0)) { s16 b[512]; spuOutPull(b, 256); for (int i = 0; i < 256; i++) out.put(b[2*i], b[2*i+1]); block += 256 / 48000.0; continue; }
			if (line > r.t) break;
			nds_timer = line; SPU_Emulate_core(); line += 4260;
		}
		nds_timer = r.t;
		if (r.kind == 'M') { spuCatchUp(spuNow()); memcpy(memAt(r.a), r.data.data(), r.data.size()); }
		else if (r.kind == 'W') { if (r.b == 1) SPU_WriteByte(r.a, r.c); else if (r.b == 2) SPU_WriteWord(r.a, r.c); else SPU_WriteLong(r.a, r.c); }
		else if (r.kind == 'R')
		{
			for (int i = 0; i < 0x110; i++) if (i != 0x108 && i != 0x109) SPU_WriteByte(0x400 + i, i < 0x100 && (i & 15) == 3 ? r.data[i] & 0x7F : r.data[i]);
			for (int i = 0x110; i < 0x120; i += 4) SPU_WriteLong(0x400 + i, r.data[i] | r.data[i+1] << 8 | r.data[i+2] << 16 | (u32)r.data[i+3] << 24);
			SPU_WriteByte(0x508, r.data[0x108]); SPU_WriteByte(0x509, r.data[0x109]);
		}
		else if (r.kind == 'S')
		{
			if (r.a >= 16) { s_cap[r.a - 16].pos = r.b; continue; }
			Chan &c = s_ch[r.a]; T1WriteByte(MMU.ARM7_REG, 0x403 + 16 * r.a, T1ReadByte(MMU.ARM7_REG, 0x403 + 16 * r.a) | 0x80);
			chanStart(c);
			for (s32 i = 0; i < (s32)r.b + (c.format == PSG ? 1 : 3) && c.on; i++) chanStep(c);
			c.phase = (u64)r.c * c.period >> 16; if (r.a >= 14 && c.format == PSG) c.lfsr = r.f;
		}
	}
	spuCatchUp(spuNow());
	if (s_chain) fprintf(stderr, "repeated %u skipped %u dry %u dropped %u\n", g_spuOut.repeated, g_spuOut.skipped, g_spuOut.dry, g_spuOut.dropped);
	return (s_chain ? out : s_raw).save(argv[2]) ? 0 : 1;
}
