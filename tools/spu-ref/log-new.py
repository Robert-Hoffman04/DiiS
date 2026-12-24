#!/usr/bin/env python3
# Patch a tree with the NEW sound ($1): sd:/spulog.bin (as log-old.py), sd:/spuout.raw (the samples pushed, s16 big-endian) from the state
# load (or boot) on, and a count of capture-buffer samples the game changed between capture and playback (sd:/spucap.txt).
import sys
p=sys.argv[1]+'/source/SPU.cpp'; s=open(p,encoding='latin1').read()
old=open(__file__.replace('log-new','log-old')).read(); log=old[old.index("log=r'''")+8:old.index("//----\n'''")]
a=log.index('static void lchan('); log=log[:a]
log=log.replace('extern u64 nds_timer;\n','extern "C" {}\nextern u64 nds_timer;\n')
log+=r'''
static FILE *s_of; static u32 s_capN, s_capChanged; static u16 s_capSh[2][8192]; static bool s_capKnown[2][8192];
static void lchan(Chan *c, bool all) {
	if (c->format == PSG || (!c->on && !all)) return;
	for (int u = 0; u < 2; u++) if (s_cap[u].on && c->addr < s_cap[u].addr + s_cap[u].bytes && c->addr + 4 > s_cap[u].addr) return;
	const u32 end = c->format == PCM8 ? c->end : c->format == PCM16 ? c->end * 2 : c->end / 2;
	u32 loc = c->pos > 0 && c->on ? c->pos : 0; loc = c->format == PCM8 ? loc : c->format == PCM16 ? loc * 2 : loc / 2;
	u32 ah = 512 * 600 / c->period * 2 + 97; if (all && end < 0x80000) { loc = 0; ah = end; }
	u32 e = loc + ah; const bool wrap = e >= end; if (e > end) e = end;
	lmem(c->addr + loc, c->addr + e);
	if (wrap && c->repeat == 1) { u32 l = c->format == PCM8 ? c->loop : c->format == PCM16 ? c->loop * 2 : c->loop / 2; u32 le = l + ah; if (le > end) le = end; lmem(c->addr + l, c->addr + le); }
}
static void lcap() {      // what the game changes in a capture buffer
	for (int u = 0; u < 2; u++) { Capture &c = s_cap[u]; if (!c.on || c.pcm8 || c.bytes > 16384) continue;
		u8 *m = &MMU.MMU_MEM[1][(c.addr >> 20) & 0xFF][c.addr & MMU.MMU_MASK[1][(c.addr >> 20) & 0xFF]];
		for (u32 k = 0; k < c.bytes / 2; k++) { if (!s_capKnown[u][k] || s_capSh[u][k] == T1ReadWord(m, k * 2)) continue;
			u32 e = k; while (e < c.bytes / 2 && s_capKnown[u][e] && s_capSh[u][e] != T1ReadWord(m, e * 2)) { s_capSh[u][e] = T1ReadWord(m, e * 2); e++; }
			s_capChanged += e - k; lhead('M'); l32(lcanon(c.addr + k * 2)); l16((e - k) * 2); lp(m + k * 2, (e - k) * 2); k = e; } }
}
static void lline() {
	lcap();
	for (int i = 0; i < 16; i++) lchan(&s_ch[i], false);
	if (nds.VCount == 0) {
	for (int i = 0; i < 16; i++) { Chan *c = &s_ch[i]; if (c->on && c->format != PSG && c->end < 0x20000) lchan(c, true); }
	lhead('F'); l32(ticks_to_microsecs(gettime())); if (++s_lframes == SPULOG_FRAMES && s_lf) { fclose(s_lf); s_lf = NULL; s_ldone = true; if (s_of) fclose(s_of); s_of = NULL;
		FILE *f = fopen("sd:/spucap.txt", "w"); fprintf(f, "captured samples played back %u, changed by the game %u\n", (unsigned)s_capN, (unsigned)s_capChanged); fclose(f); } }
}
static void lout(const s16 *o, int n) { if (s_ldone) return; if (!s_of) { s_of = fopen("sd:/spuout.raw", "wb"); setvbuf(s_of, NULL, _IOFBF, 131072); } fwrite(o, 4, n, s_of); }
static void lstate() {
	if (s_ldone) return;
	if (s_of) { fclose(s_of); s_of = NULL; }
	lhead('R'); for (int i = 0; i < 0x120; i++) l8(T1ReadByte(MMU.ARM7_REG, 0x400 + i)); l16(T1ReadWord(MMU.ARM7_REG, 0x304));
	for (int i = 0; i < 16; i++) { Chan &c = s_ch[i]; if (!c.on) continue;
		if (c.format != PSG) lmem(c.addr, c.addr + (c.format == PCM8 ? c.end : c.format == PCM16 ? c.end * 2 : c.end / 2)); lhead('S'); l8(i); l32(c.pos); l32(((u64)c.phase << 16) / c.period); l16(c.val); l32(c.idx); l16(c.lfsr); }
	for (int u = 0; u < 2; u++) { if (!s_cap[u].on) continue; lhead('S'); l8(16 + u); l32(s_cap[u].pos); l32(0); l16(0); l32(0); l16(0); }
}
//----
'''
def rep(a,b):
    global s
    assert s.count(a)>=1,a
    s=s.replace(a,b,1)
rep('//--------------------------------------------------------------- sample memory','//--------------------------------------------------------------- sample memory\n')
i=s.index('//--------------------------------------------------------------- channels, one sample at a time'); s=s[:i]+log+s[i:]
for w,n in(('Byte',1),('Word',2),('Long',4)):
    t={'Byte':'u8','Word':'u16','Long':'u32'}[w]; m={'Byte':'0xFFF','Word':'0xFFE','Long':'0xFFC'}[w]
    rep('void SPU_Write%s(u32 addr, %s val)\n{\n\taddr &= %s;\n'%(w,t,m),'void SPU_Write%s(u32 addr, %s val)\n{\n\taddr &= %s;\n\tlwrite(addr, %d, val);\n'%(w,t,m,n))
rep('void SPU_Emulate_core()\n{','void SPU_Emulate_core()\n{\n\tif (!s_ldone) lline();')
rep('	spuOutPush(out, n);\n		return;','	lout(out, n);\n	spuOutPush(out, n);\n		return;')
i=s.rindex('	spuOutPush(out, n);'); s=s[:i]+'	lout(out, n);\n'+s[i:]
rep('			else if (!c.on) c.keyOn = 1;','			else if (!c.on) { c.keyOn = 1; if (!s_ldone) lchan(&c, true); }')
rep('			if (at >> 25 == 1)','			if (!s_ldone && c.pos < 16384) { s_capN++; s_capSh[u][c.pos / 2] = clip16(v); s_capKnown[u][c.pos / 2] = true; }\n			if (at >> 25 == 1)')
rep('#ifdef DIIS_SPU_OLD\n	for (int i = 0; i < 16; i++)\n	{\n		const Chan &c = s_ch[i];\n		spuOldSet','	lstate();\n#ifdef DIIS_SPU_OLD\n	for (int i = 0; i < 16; i++)\n	{\n		const Chan &c = s_ch[i];\n		spuOldSet')
open(p,'w',encoding='latin1').write(s)
