// BIOS calls that last longer than a frame, over and over, under a VBlank interrupt whose handler uses the BIOS itself.
// Nearly every frame ends inside a call, so a savestate made at any frame finds one parked (sscheck, harness_sscheck.h).
// Each round draws a line: green pixels while all results are right, red ones once one was not. After 24 rounds the
// picture stands still; it is the same as in mGBA running the real BIOS.
#include "fixture.h"

#define EW16 ((volatile u16 *)0x02000000)
#define SRC 0x02000000
#define DST 0x02010000
#define PACK 0x02020000
static volatile u32 vbl, bad;
static u32 hbuf[8], hsrc = 0x12345678;

static inline __attribute__((always_inline)) void cpuset(const void *s, void *d, u32 c)
{ register u32 a __asm__("r0") = (u32)s, b __asm__("r1") = (u32)d, n __asm__("r2") = c; __asm__ volatile("swi 11" : "+r"(a), "+r"(b), "+r"(n) :: "r3", "memory"); }
static inline __attribute__((always_inline)) void fastset(const void *s, void *d, u32 c)
{ register u32 a __asm__("r0") = (u32)s, b __asm__("r1") = (u32)d, n __asm__("r2") = c; __asm__ volatile("swi 12" : "+r"(a), "+r"(b), "+r"(n) :: "r3", "memory"); }
#define UNPACK(num, s, d) do { register u32 a __asm__("r0") = (s), b __asm__("r1") = (d); __asm__ volatile("swi " #num : "+r"(a), "+r"(b) :: "r2", "r3", "memory"); } while (0)
static s32 div(s32 x, s32 y)
{ register s32 a __asm__("r0") = x, b __asm__("r1") = y; __asm__ volatile("swi 6" : "+r"(a), "+r"(b) :: "r2", "r3"); return a; }

__attribute__((used)) static void vblank(void)
{
	vbl++;
	hsrc += 0x01010101;
	fastset(&hsrc, hbuf, 8 | 1 << 24);
	if (hbuf[7] != hsrc) bad++;
	if (div(1000003 + (s32)vbl, 7) != (s32)((1000003 + vbl) / 7)) bad++;
	*(volatile u16 *)0x03007FF8 |= 1;
	REG16(0x202) = 1;
}
__attribute__((naked, target("arm"))) static void handler(void)
{
	__asm__("push {r4-r11, lr}\n ldr r0, =vblank\n mov lr, pc\n bx r0\n pop {r4-r11, lr}\n bx lr\n .ltorg");
}

// R4-R11 must come through a call untouched, whatever interrupts it.
__attribute__((naked, noinline, target("arm"))) static u32 regsDiffer(u32 s, u32 d)
{
	__asm__("push {r4-r11, lr}\n mov r4, #0x41\n mov r5, #0x52\n mov r6, #0x63\n mov r7, #0x74\n mov r8, #0x81\n mov r9, #0x92\n mov r10, #0xA3\n mov r11, #0xB4\n mov r12, #0xC5\n"
		"mov r2, #0x4000\n swi 0x0B0000\n eor r0, r4, #0x41\n eor r1, r5, #0x52\n orr r0, r1\n eor r1, r6, #0x63\n orr r0, r1\n eor r1, r7, #0x74\n orr r0, r1\n"
		"eor r1, r8, #0x81\n orr r0, r1\n eor r1, r9, #0x92\n orr r0, r1\n eor r1, r10, #0xA3\n orr r0, r1\n eor r1, r11, #0xB4\n orr r0, r1\n eor r1, r12, #0xC5\n orr r0, r1\n"
		"pop {r4-r11, lr}\n bx lr");
}
static u32 sum(u32 a, u32 bytes) { u32 s = 0; for (u32 i = 0; i < bytes; i += 244) s = s * 31 + *(volatile u32 *)(a + i); return s; }

int main(void)
{
	u32 first[6], out[6];
	REG16(0x204) = 0x4317; REG16(0) = 0x0403;
	u32 x = 1;
	for (u32 i = 0; i < 0x8000; i++) { x = x * 1103515245 + 12345; EW16[i] = (u16)(x >> 16); }
	// LZ77, 32 KB: 8 literals, then copies of 18 bytes
	{
		volatile u32 *p = (volatile u32 *)PACK;
		*p++ = 0x10 | 0x8000 << 8;
		u32 left = 0x8000 - 8, w = 0, n = 0;
		#define B(v) do { w |= (u32)(u8)(v) << (n & 3) * 8; if ((++n & 3) == 0) { *p++ = w; w = 0; } } while (0)
		B(0); for (int i = 0; i < 8; i++) B(i * 37 + 5);
		while (left) { B(0xFF); for (int i = 0; i < 8; i++) { u32 l = left < 18 ? left : 18; if (left - l && left - l < 3) l -= 3; if (left) { B((l - 3) << 4); B(6); left -= l; } else { B(0); B(0); } } }
		B(0); B(0); B(0); B(0);
	}
	*(volatile u32 *)0x03007FFC = (u32)handler;
	REG16(4) = 8; REG16(0x200) = 1; REG16(0x208) = 1;
	for (u32 round = 0; round < 24; round++)
	{
		static u32 fill; fill = 0x5AA50000 | round;
		cpuset((void *)SRC, (void *)DST, 0x8000);                   out[0] = sum(DST, 0x10000);
		cpuset(&fill, (void *)DST, 0x4000 | 5 << 24);               out[1] = sum(DST, 0x10000) == 0 || *(volatile u32 *)(DST + 0xFFFC) != fill || *(volatile u32 *)DST != fill;
		fastset((void *)SRC, (void *)DST, 0x4000);                  out[2] = sum(DST, 0x10000);
		UNPACK(17, PACK, DST);                                      out[3] = sum(DST, 0x8000);
		UNPACK(18, PACK, DST + 0x8000);                             out[4] = sum(DST + 0x8000, 0x8000);
		if (regsDiffer(SRC, DST)) bad++;                                           out[5] = sum(DST, 0x8000);
		if (out[1] || out[3] != out[4]) bad++;
		if (!round) for (int i = 0; i < 6; i++) first[i] = out[i];
		else for (int i = 0; i < 6; i++) if (first[i] != out[i]) bad++;
		for (int i = 0; i < 192; i++) VRAM[(round * 6 + 8) * 240 + 24 + i] = (out[i >> 5] >> (i & 31) & 1) ? (bad ? 0x001F : 0x03E0) : 0x3DEF;
	}
	for (;;) __asm__ volatile("swi 5" ::: "r0", "r1", "r2", "r3");
}
