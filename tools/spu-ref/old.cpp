// old.cpp - DiiS's sound as it was up to commit ea58781: its SPU.cpp under driver.h, with the audio
// thread's calls placed on a host clock (8 ms blocks of 48 kHz sound).
#include "SPU.cpp"
#include "driver.h"
#include "pace.h"
MmuShim MMU; GameInfoShim gameInfo; CommonShim CommonSettings; u64 nds_timer;
static Wav s_out;
static int oInit(int) { return 0; } static void oNop() {} static void oVol(int) {}
static void oPut(s16 *b, u32 n) { for (u32 i = 0; i < n; i++) s_out.put(b[2*i], b[2*i+1]); }
static u32 oSpace() { return 384; }
static SoundInterface_struct s_core = { 1, "", oInit, oNop, oPut, oSpace, oNop, oNop, oVol, oNop };
SoundInterface_struct *SNDCoreList[] = { &s_core, NULL };
int main(int argc, char **argv)
{
	if (argc < 3 || !loadLog(argv[1])) return 1;
	if (argc > 3 && atoi(argv[3]) >= 0) for (int i = 0; i < 16; i++) CommonSettings.spu_muteChannels[i] = i != atoi(argv[3]);
	Pace pace(argc > 4 ? argv[4] : "1");
	CommonSettings.spuInterpolationMode = SPUInterpolation_Linear;
	for (int p = 0; p < 2; p++) for (int i = 0; i < 256; i++) { MMU.MMU_MEM[p][i] = g_none; MMU.MMU_MASK[p][i] = 31; }
	MMU.MMU_MEM[1][0x20] = g_main; MMU.MMU_MASK[1][0x20] = 0x3FFFFF;
	for (int i = 0x21; i < 0x30; i++) { MMU.MMU_MEM[1][i] = g_main; MMU.MMU_MASK[1][i] = 0x3FFFFF; }
	for (int i = 0x30; i < 0x40; i++) { MMU.MMU_MEM[1][i] = g_wram; MMU.MMU_MASK[1][i] = 0xFFFF; }
	SPU_Init(1, 768); T1WriteWord(MMU.ARM7_REG, 0x304, 1);
	s_out.rate = 48000;
	u64 line = g_log[0].t, t0 = line; double block = 0;       // block: host seconds since t0
	for (const Rec &r : g_log)
	{
		if (r.kind == 'R') { SPU_Reset(); line = t0 = r.t; block = 0; s_out.s.clear(); }
		for (;;)
		{
			const double tb = pace.host(line - t0);
			if (block < tb && block < pace.host(r.t - t0)) { SPU_Emulate_user(); block += 384 / 48000.0; continue; }
			if (line > r.t) break;
			SPU_Emulate_core(); line += 4260;
		}
		if (r.kind == 'M') memcpy(memAt(r.a), r.data.data(), r.data.size());
		else if (r.kind == 'W')
		{
			if (r.b == 1) SPU_WriteByte(r.a, r.c); else if (r.b == 2) SPU_WriteWord(r.a, r.c); else SPU_WriteLong(r.a, r.c);
		}
		else if (r.kind == 'R')
		{
			for (int i = 0; i < 0x120; i += 4)
			{
				u32 v = r.data[i] | r.data[i+1] << 8 | r.data[i+2] << 16 | (u32)r.data[i+3] << 24;
				if (i < 0x100 && !(i & 15)) v &= 0x7FFFFFFF;
				SPU_WriteLong(0x400 + i, v);
			}
		}
		else if (r.kind == 'S' && r.a < 16)
			for (int k = 0; k < 2; k++)
			{
				SPU_struct *s = k ? SPU_user : SPU_core; channel_struct &c = s->channels[r.a];
				s->KeyOn(r.a); c.status = 1; T1WriteByte(MMU.ARM7_REG, 0x403 + 16 * r.a, T1ReadByte(MMU.ARM7_REG, 0x403 + 16 * r.a) | 0x80);
				c.sampcnt = (s32)r.b + r.c / 65536.0; c.lastsampcnt = c.sampcnt < 0 ? 7 : (u32)c.sampcnt; c.pcm16b = c.pcm16b_last = (s16)r.d; c.index = r.e; c.x = r.f;
			}
	}
	return s_out.save(argv[2]) ? 0 : 1;
}
