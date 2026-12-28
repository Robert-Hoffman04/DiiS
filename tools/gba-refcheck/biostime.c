// Cycles of the BIOS calls: each case is a loop of calls timed with Timer 0 + 1, once with WAITCNT = 0 and once with
// 0x4317. The results go to 0x0203F000 (one word a case) and, as regcheck.c's, to two mode 3 pixels each at the end:
// biostime.py compares DiiS with mGBA running the real BIOS (mgba_frames, BIOS=). DiiS's timers advance in steps of up to 1006
// cycles, so the short calls are repeated often.
#include "fixture.h"

#define EW ((volatile u32 *)0x02000000)
#define RES ((volatile u32 *)0x0203F000)
#define SRC 0x02004000
#define DST 0x02010000
#define IDST 0x03001000
static const u32 romData[256] = { 1, 2, 3 };
static const u16 affine[] = { 0x100, 0x100, 0x2000, 0, 0x180, 0x80, 0x9000, 0, 0x100, 0x100, 0x2000, 0, 0x180, 0x80, 0x9000, 0 };
static const u32 bgAffine[] = { 0x8000, 0x8000, 0x00400040, 0x01000180, 0x2000, 0x8000, 0x8000, 0x00400040, 0x01000180, 0x7000 };
static const u32 up14[] = { 0x04010000 | 256, 0 }, up28[] = { 0x08020000 | 256, 5 }, up48[] = { 0x08040000 | 256, 0x80000001 };
static u32 n;

static void start(void) { REG32(0x100) = 0; REG32(0x104) = 0; REG32(0x104) = 0x840000; REG32(0x100) = 0x800000; }
static void stop(void)
{
	const u32 lo = REG16(0x100), hi = REG16(0x104);
	REG32(0x100) = 0;
	RES[n++] = lo | hi << 16;
}
#define T(times, num, a, b, c, d) do { u32 k = times; const u32 A = (u32)(a), B = (u32)(b), C = (u32)(c), D = (u32)(d); start(); \
	__asm__ volatile("1: mov r0, %1\n mov r1, %2\n mov r2, %3\n mov r3, %4\n swi " #num "\n sub %0, #1\n bne 1b" \
		: "+l"(k) : "h"(A), "h"(B), "h"(C), "h"(D) : "r0", "r1", "r2", "r3", "memory", "cc"); stop(); } while (0)

static u32 rnd = 1;
static u32 r32(void) { return rnd = rnd * 1103515245 + 12345; }
static u8 *w8(u8 *p, u32 v) { return *p = (u8)v, p + 1; }
static u8 buf[2048];   // IWRAM, then copied: EWRAM takes bytes too, but so it is one routine for any place
static void header(u32 type, u32 len) { *(u32 *)buf = type | len << 8; }
static void done(u32 to) { for (u32 i = 0; i < 512; i++) ((volatile u32 *)to)[i] = ((u32 *)buf)[i]; }

// LZ77 of 1024 bytes: flag bytes 0 (literals), FF (copies of len + 3 bytes) or mixed
static void lz(u32 flags, u32 len)
{
	header(0x10, 1024);
	u8 *p = buf + 4; int left = 1024;
	while (left > 0)
	{
		u32 f = left > 1008 ? 0 : flags; p = w8(p, f);
		for (int i = 0; i < 8 && left > 0; i++, f <<= 1)
			if (f & 0x80) { u32 l = len + 3 > (u32)left ? (u32)left : len + 3; if (l < 3) l = 3; p = w8(p, (l - 3) << 4); p = w8(p, 9); left -= l; }
			else { p = w8(p, r32() >> 16); left--; }
	}
	done(SRC);
}
static void rl(u32 fill, u32 run)      // 1024 bytes in runs of `run`
{
	header(0x30, 1024);
	u8 *p = buf + 4;
	for (int left = 1024; left > 0; left -= run)
		if (fill) { p = w8(p, 0x80 | (run - 3)); p = w8(p, r32() >> 16); }
		else { p = w8(p, run - 1); for (u32 i = 0; i < run; i++) p = w8(p, r32() >> 16); }
	done(SRC);
}
// Huffman: root -> A | (B | C), 512 bytes
static void huff(u32 bits)
{
	header(0x20 | bits, 512);
	u8 *p = buf + 4;
	p = w8(p, 3);  p = w8(p, 0x80);                     // table of 8 bytes; root: left is data, pair at +2
	p = w8(p, 5);  p = w8(p, 0xC0);                     // A, node: both data, pair at +4
	p = w8(p, 9);  p = w8(p, 12); p = w8(p, 0); p = w8(p, 0);
	for (int i = 0; i < 400; i++) { const u32 v = r32() >> 8; *(u32 *)p = v; p += 4; }
	done(SRC);
}

static void calls(void)
{
	T(4096, 6, 100, 7, 0, 0); T(4096, 6, 0x7FFFFFFF, 1, 0, 0); T(4096, 6, -1000, 3, 0, 0); T(4096, 6, 3, 1000, 0, 0); T(4096, 7, 7, 100, 0, 0);
	T(1024, 8, 0, 0, 0, 0); T(1024, 8, 2, 0, 0, 0); T(1024, 8, 10000, 0, 0, 0); T(1024, 8, 0x7FFFFFFF, 0, 0, 0);
	T(4096, 9, 0x1234, 0, 0, 0); T(4096, 9, 0x4000, 0, 0, 0);
	T(4096, 10, 100, 0, 0, 0); T(4096, 10, 0, 100, 0, 0); T(4096, 10, 1000, 200, 0, 0); T(4096, 10, 200, 1000, 0, 0); T(4096, 10, -1000, -200, 0, 0);
	// 16: CpuSet, CpuFastSet
	T(512, 11, SRC, DST, 16, 0); T(64, 11, SRC, DST, 512, 0); T(64, 11, romData, IDST, 512, 0); T(64, 11, SRC, 0x06008000, 512 | 1 << 24, 0);
	T(512, 11, SRC, IDST, 16 | 1 << 26, 0); T(64, 11, romData, DST, 256 | 1 << 26, 0); T(64, 11, SRC, IDST, 256 | 5 << 24, 0); T(4096, 11, SRC, DST, 0, 0);
	T(512, 12, SRC, DST, 16, 0); T(64, 12, romData, 0x06008000, 256, 0); T(64, 12, SRC, IDST, 256 | 1 << 24, 0); T(4096, 12, SRC, DST, 1, 0);
	// 28: affine
	T(1024, 14, bgAffine, IDST, 1, 0); T(1024, 14, bgAffine, IDST, 2, 0); T(1024, 15, affine, IDST, 1, 2); T(1024, 15, affine, IDST, 4, 2); T(1024, 15, affine, IDST, 4, 8);
	// 33: BitUnPack
	T(16, 16, SRC, DST, up14, 0); T(16, 16, SRC, DST, up28, 0); T(16, 16, SRC, 0x06008000, up48, 0); T(16, 16, SRC, IDST, up48, 0);
	// 37: LZ77
	lz(0, 0);     T(8, 17, SRC, DST, 0, 0); T(8, 18, SRC, 0x06008000, 0, 0); T(8, 17, SRC, IDST, 0, 0);
	lz(0xFF, 0);  T(8, 17, SRC, DST, 0, 0); T(8, 18, SRC, 0x06008000, 0, 0);
	lz(0xFF, 15); T(8, 17, SRC, DST, 0, 0); T(8, 18, SRC, 0x06008000, 0, 0); T(8, 17, SRC, IDST, 0, 0);
	lz(0x5A, 4);  T(8, 17, SRC, DST, 0, 0); T(8, 18, SRC, 0x06008000, 0, 0);
	// 47: Huffman
	huff(8); T(8, 19, SRC, DST, 0, 0); T(8, 19, SRC, IDST, 0, 0); huff(4); T(8, 19, SRC, DST, 0, 0);
	// 50: run length
	rl(1, 64); T(8, 20, SRC, DST, 0, 0); T(8, 21, SRC, 0x06008000, 0, 0); rl(1, 4); T(8, 20, SRC, DST, 0, 0); T(8, 21, SRC, 0x06008000, 0, 0);
	rl(0, 64); T(8, 20, SRC, DST, 0, 0); T(8, 21, SRC, 0x06008000, 0, 0); rl(0, 2); T(8, 20, SRC, IDST, 0, 0); T(8, 21, SRC, 0x06008000, 0, 0);
	// 58: differences
	header(0x81, 1024); done(SRC); T(8, 22, SRC, DST, 0, 0); T(8, 22, SRC, IDST, 0, 0); T(8, 23, SRC, 0x06008000, 0, 0);
	header(0x82, 1024); done(SRC); T(8, 24, SRC, DST, 0, 0); T(8, 24, SRC, 0x06008000, 0, 0);
	// 63: the rest
	T(8, 13, 0, 0, 0, 0); T(1024, 31, romData, 60, 0, 0); T(1024, 31, romData, 100, 77, 0);
	// 66: RegisterRamReset: nothing, palette, VRAM, OAM, serial port, sound
	T(64, 1, 0, 0, 0, 0); T(64, 1, 4, 0, 0, 0); T(8, 1, 8, 0, 0, 0); T(64, 1, 16, 0, 0, 0); T(64, 1, 32, 0, 0, 0); T(64, 1, 64, 0, 0, 0);
	T(8, 25, 1, 8, 0, 0);
}

int main(void)
{
	n = 0;
	REG16(0x204) = 0;      calls();
	REG16(0x204) = 0x4317; calls();
	REG16(0) = 0x0403;
	for (u32 i = 0; i < 0x9600; i++) VRAM[i] = 0;
	for (u32 i = 0; i < n; i++)
	{
		const u32 v = RES[i];
		VRAM[i * 2] = (u16)(v & 0x7FFF); VRAM[i * 2 + 1] = (u16)((v >> 15) & 0x7FFF);
	}
	VRAM[0x9600 - 1] = 0x7FFF;
	for (;;) ;
}
