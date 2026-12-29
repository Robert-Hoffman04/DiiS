// A 32 MB cartridge that is used all over (mkbigrom.py fills it): what DiiS keeps in pages must read right wherever it is and
// whichever page it needs for that. Every round reads bytes, halfwords and words, runs LDMs, DMAs, CpuSet, CpuFastSet and LZ77 out of
// the ROM, most of them across a 32 KB border, and calls functions that lie across one, in ARM and THUMB code, 24 of 32 in the upper
// 16 MB. Each round draws a line: green while all was right, red once something was not. The picture is the same in mGBA.
#include "fixture.h"

#define EW 0x02000000
#define ROM 0x08000000
#define SIZE 0x02000000
// mkbigrom.py has the same numbers
#define WORD(o) (((o) >> 2) * 0x9E3779B1u ^ (o) >> 9)
#define FN(i)  (((i) < 8 ? 0x108000 + (i) * 0x1A0000 : 0x1008000 + ((i) - 8) * 0xA0000) + 0x8000 - 8)   // 8 bytes on each side of a border
#define LZ(i)  (0xE48000 + (i) * 0x5D0000 + 0x8000 - 0x100)
static u32 bad, seed;   // (.data would lie in the ROM: fixture.ld)
static u32 rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static void ck(u32 a, u32 b) { if (a != b) bad++; }

static inline __attribute__((always_inline)) void cpuset(u32 s, u32 d, u32 c)
{ register u32 a __asm__("r0") = s, b __asm__("r1") = d, n __asm__("r2") = c; __asm__ volatile("swi 11" : "+r"(a), "+r"(b), "+r"(n) :: "r3", "memory"); }
static inline __attribute__((always_inline)) void fastset(u32 s, u32 d, u32 c)
{ register u32 a __asm__("r0") = s, b __asm__("r1") = d, n __asm__("r2") = c; __asm__ volatile("swi 12" : "+r"(a), "+r"(b), "+r"(n) :: "r3", "memory"); }
static inline __attribute__((always_inline)) void lz(u32 s, u32 d)
{ register u32 a __asm__("r0") = s, b __asm__("r1") = d; __asm__ volatile("swi 17" : "+r"(a), "+r"(b) :: "r2", "r3", "memory"); }
__attribute__((naked, noinline, target("arm"))) static void ldm8(u32 s, u32 d)
{ __asm__("push {r4-r9}\n ldmia r0, {r2-r9}\n stmia r1, {r2-r9}\n pop {r4-r9}\n bx lr"); }

// 1 KB pieces without code, LZ77 data or this program
static int plain(u32 o)
{
	if (o < 0x20000 || o > SIZE - 0x4000) return 0;
	const u32 in = o & 0x7FFF;
	return in < 0x7800 && in >= 0x800;
}
static void cmp(u32 o, u32 at, u32 words) { for (u32 i = 0; i < words; i++) ck(((volatile u32 *)at)[i], WORD(o + i * 4)); }
// An even page: the borders after those have neither (mkbigrom.py checks)
static u32 border(void) { return 0x20000 + rnd() % 0x1F0 * 0x10000; }

int main(void)
{
	seed = 0x1234567;
	REG16(0x204) = 0x4317; REG16(0) = 0x0403;
	for (u32 r = 0; r < 100; r++)
	{
		for (int i = 0; i < 300; i++)
		{
			const u32 o = rnd() & (SIZE - 4), ws = i % 3 * 0x02000000;
			if (!plain(o)) continue;
			const u32 w = WORD(o);
			ck(*(volatile u32 *)(ROM + ws + o), w);
			ck(*(volatile u16 *)(ROM + ws + (o | 2)), w >> 16);
			ck(*(volatile u8 *)(ROM + ws + (o | 1)), (u8)(w >> 8));
		}
		for (int i = 0; i < 6; i++)
		{
			const u32 o = border() + 0x8000 - 4 * (1 + rnd() % 200);
			switch (i)
			{
			case 0: REG32(0xD4) = ROM + o; REG32(0xD8) = EW; REG32(0xDC) = 0x84000000 | 400; break;
			case 1: REG32(0xD4) = ROM + o; REG32(0xD8) = EW; REG32(0xDC) = 0x80000000 | 800; break;
			case 2: REG32(0xC8) = 0; REG32(0xBC) = ROM + o; REG32(0xC0) = EW; REG32(0xC4) = 0x84000000 | 400; break;
			case 3: cpuset(ROM + o, EW, 1 << 26 | 400); break;
			case 4: cpuset(ROM + o, EW, 800); break;
			case 5: fastset(ROM + o, EW, 400); break;
			}
			cmp(o, EW, 400);
		}
		for (int i = 0; i < 8; i++)
		{
			const u32 o = border() + 0x8000 - 4 * (1 + i);
			ldm8(ROM + o, EW);
			cmp(o, EW, 8);
		}
		// the ROM's functions: x * 3 + i, in ARM (even) and THUMB code
		for (u32 i = 0; i < 32; i++) ck(((u32 (*)(u32))(ROM + FN(i) + (i & 1)))(r), r * 3 + i);
		for (u32 i = 0; i < 3; i++)
		{
			lz(ROM + LZ(i), EW);
			for (u32 k = 0; k < 0x400; k++) ck(((volatile u8 *)EW)[k], (u8)(k * 7 + i));
		}
		for (u32 x = 0; x < 240; x++) VRAM[r * 240 + x] = bad ? 0x001F : 0x03E0 | (r & 1) << 12;
	}
	for (u32 x = 0; x < 32; x++) VRAM[120 * 240 + x] = bad >> x & 1 ? 0x7FFF : 0x0010;
	for (;;) ;
}
