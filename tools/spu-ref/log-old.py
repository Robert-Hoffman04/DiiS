#!/usr/bin/env python3
# Patch a source tree ($1): log every SPU register write, the sample memory the channels read and the frame clock to sd:/spulog.bin.
import sys
p=sys.argv[1]+'/source/SPU.cpp'; s=open(p,encoding='latin1').read()
log=r'''
//---- SPULOG
#include <stdio.h>
#include <unordered_map>
#include <ogc/lwp_watchdog.h>
#include "relaxed_timing.h"
extern u64 nds_timer;

// (the length of the log)
#ifndef SPULOG_FRAMES
#define SPULOG_FRAMES 1150
#endif
static FILE *s_lf; static bool s_ldone; static u32 s_lframes;
static std::unordered_map<u32,u32> s_lsh;
static void lopen() { if (s_lf || s_ldone) return; s_lf = fopen("sd:/spulog.bin","wb"); if (s_lf) setvbuf(s_lf, NULL, _IOFBF, 131072); else s_ldone = true; }
static void lp(const void *d, u32 n) { if (s_lf) fwrite(d, 1, n, s_lf); }
static void l8(u8 v) { lp(&v,1); }
static void l16(u16 v) { l8(v); l8(v>>8); }
static void l32(u32 v) { l16(v); l16(v>>16); }
static void l64(u64 v) { l32((u32)v); l32((u32)(v>>32)); }
static void lhead(char c) { lopen(); l8(c); l64(nds_timer); }
static void lwrite(u32 addr, u32 size, u32 val) { lhead('W'); l16(addr); l8(size); l32(val); }
static u32 lcanon(u32 a) { if ((a >> 24) == 2) return 0x02000000 | (a & 0x3FFFFF); if (a >= 0x03800000 && a < 0x04000000) return 0x03800000 | (a & 0xFFFF); return a; }
static void lmem(u32 a, u32 e) {
	for (a &= ~63u; a < e; a += 64) {
		const u8 *p = &MMU.MMU_MEM[1][(a>>20)&0xFF][a & MMU.MMU_MASK[1][(a>>20)&0xFF]];
		u32 h = 2166136261u; for (int i = 0; i < 64; i++) h = (h ^ p[i]) * 16777619u;
		u32 c = lcanon(a); std::unordered_map<u32,u32>::iterator it = s_lsh.find(c);
		if (it != s_lsh.end() && it->second == h) continue;
		s_lsh[c] = h; lhead('M'); l32(c); l16(64); lp(p, 64);
	}
}
static void lchan(channel_struct *c, bool all) {
	if (c->format == 3 || (c->status != CHANSTAT_PLAY && !all)) return;
	const u32 end = c->totlength * 4;
	const int sh = c->format == 0 ? 0 : c->format == 1 ? 1 : -1;
	u32 loc = c->sampcnt > 0 ? (u32)c->sampcnt : 0; loc = sh < 0 ? loc >> 1 : loc << sh;
	u32 ah = (u32)(c->sampinc * 600) + 1;   // 12 ms of it: what the old audio thread mixed ahead ah = (sh < 0 ? ah >> 1 : ah << sh) + 96;
	if (all) { loc = 0; if (end < 0x80000) ah = end; }     // key-on: the whole sample
	u32 e = loc + ah; const bool wrap = e >= end; if (e > end) e = end;
	lmem(c->addr + loc, c->addr + e);
	if (wrap && c->repeat == 1) { u32 l = c->loopstart * 4; u32 le = l + ah; if (le > end) le = end; lmem(c->addr + l, c->addr + le); }
}
static void lline() {
	for (int i = 0; i < 16; i++) lchan(&SPU_core->channels[i], false);
	if (nds.VCount == 0) {
	for (int i = 0; i < 16; i++) { channel_struct *c = &SPU_core->channels[i]; if (c->status == CHANSTAT_PLAY && c->format != 3 && c->totlength < 0x8000) lmem(c->addr, c->addr + c->totlength * 4); }
	lhead('F'); l32(ticks_to_microsecs(gettime())); if (++s_lframes == SPULOG_FRAMES && s_lf) { fclose(s_lf); s_lf = NULL; s_ldone = true; } }
}
static void lstate() {
	lhead('R'); for (int i = 0; i < 0x120; i++) l8(T1ReadByte(MMU.ARM7_REG, 0x400 + i)); l16(T1ReadWord(MMU.ARM7_REG, 0x304));
	for (int i = 0; i < 16; i++) { channel_struct &c = SPU_core->channels[i]; if (c.status != CHANSTAT_PLAY) continue;
		if (c.format != 3) lmem(c.addr, c.addr + c.totlength * 4); lhead('S'); l8(i); l32((s32)(c.sampcnt < 0 ? -1 : c.sampcnt)); l32((u32)((c.sampcnt - floor(c.sampcnt)) * 65536.0)); l16(c.pcm16b); l32(c.index); l16(c.x); }
}
//----
'''
def rep(a,b,n=1):
    global s
    assert s.count(a)>=1,a
    s=s.replace(a,b,n)
rep('#include "metaspu/metaspu.h"\n','#include "metaspu/metaspu.h"\n')
rep('//--------------external spu interface---------------',log+'//--------------external spu interface---------------')
for w,n in(('Byte',1),('Word',2),('Long',4)):
    t={'Byte':'u8','Word':'u16','Long':'u32'}[w]
    a='void SPU_Write%s(u32 addr, %s val)\n{\n\taddr &= 0xFFF;\n'%(w,t)
    rep(a,a+'\n\tlwrite(addr, %d, val);\n'%n)
rep('void SPU_Emulate_core()\n{','void SPU_Emulate_core()\n{\n\tif (s_lf || !s_ldone) lline();')
rep('\t//copy the core spu (the more accurate) to the user spu','\tlstate();\n\t//copy the core spu (the more accurate) to the user spu')
# key-on: the first samples
rep('\tthischan.double_totlength_shifted = (double)(thischan.totlength << format_shift[thischan.format]);\n\n\tif(thischan.format != 3)','\tthischan.double_totlength_shifted = (double)(thischan.totlength << format_shift[thischan.format]);\n\tif (this == SPU_core) lchan(&thischan, true);\n\n\tif(thischan.format != 3)')
open(p,'w',encoding='latin1').write(s)
