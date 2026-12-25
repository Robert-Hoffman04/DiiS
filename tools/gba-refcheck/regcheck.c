// Memory, I/O and BIOS details that games lean on: every result is one 32-bit word, shown as two mode 3 pixels
// (compare_frames.py against mGBA; tools/gba-refcheck/regcheck.py lists the words of a picture).
#include "fixture.h"

static u32 n;
static volatile u32 ew[64] __attribute__((section(".ewram")));
static volatile u32 again __attribute__((section(".ewram")));
static void put(u32 v)
{
	const u32 x = (n % 120) * 2, y = n / 120 * 2;
	VRAM[y * 240 + x] = (u16)(v & 0x7FFF); VRAM[y * 240 + x + 1] = (u16)((v >> 15) & 0x7FFF);
	VRAM[(y + 1) * 240 + x] = (u16)(v >> 30); VRAM[(y + 1) * 240 + x + 1] = 0;
	n++;
}
#define SWI(num, a, b, c, o0, o1, o3) do { register u32 r0 __asm__("r0") = (u32)(a), r1 __asm__("r1") = (u32)(b), r2 __asm__("r2") = (u32)(c), r3 __asm__("r3") = 0; \
	__asm__ volatile("swi " #num : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) : : "memory"); o0 = r0; o1 = r1; o3 = r3; } while (0)

static void dma3(u32 s, u32 d, u32 cnt) { REG32(0xD4) = s; REG32(0xD8) = d; REG32(0xDC) = cnt; __asm__ volatile("nop\nnop"); }

int main(void)
{
	u32 a, b, c;
	n = 0;
	REG16(0x00) = 0x0403;
	// 0: what the BIOS leaves in the registers
	put(REG16(0x88)); put(REG16(0x134)); put(REG16(0x04) & 0xFF38); put(REG16(0x204));
	// 4: the BIOS area after start-up, after a call
	put(*(volatile u32 *)0x00000000);
	SWI(6, 7, 2, 0, a, b, c); put(a); put(b); put(c);
	put(*(volatile u32 *)0x00000000); put(*(volatile u16 *)0x00000002); put(*(volatile u8 *)0x00000101);
	// 11: Div corners, Sqrt, SWI above 0x1F
	SWI(6, 0x80000000, -1, 0, a, b, c); put(a); put(b); put(c);
	SWI(6, -7, 2, 0, a, b, c); put(a); put(b); put(c);
	SWI(8, 0xFFFFFFFF, 0, 0, a, b, c); put(a);
	// 18: CpuFastSet rounds up to 8 words
	for (int i = 0; i < 64; i++) ew[i] = 0x11110000 + i;
	SWI(12, &ew[0], &ew[32], 3, a, b, c);
	for (int i = 30; i < 44; i++) put(ew[i]);
	// 32: DMA: count 0x4001 on channel 1 = 1 unit, DMA0 cannot read the cartridge, a cartridge source counts up
	for (int i = 0; i < 64; i++) ew[i] = i;
	dma3((u32)&ew[4], (u32)&ew[5], 0x84000001);
	REG32(0xB0) = 0x08000000; REG32(0xB4) = (u32)&ew[8]; REG32(0xB8) = 0x84000002; __asm__ volatile("nop\nnop");
	REG32(0xBC) = (u32)&ew[1]; REG32(0xC0) = (u32)&ew[12]; REG32(0xC4) = 0x84004001; __asm__ volatile("nop\nnop");
	dma3(0x080000A0, (u32)&ew[16], 0x84800003);           // source "decrement"
	dma3((u32)&ew[2], (u32)&ew[24], 0x86000002);          // immediate + repeat: ends
	for (int i = 4; i < 28; i++) put(ew[i]);
	put(REG32(0xDC)); put(REG16(0xBA)); put(REG16(0xC6));
	// 59: timers: control reads back, byte write
	REG16(0x100) = 0xFFF0; REG16(0x102) = 0x00C3; put(REG16(0x102));
	REG8(0x102) = 0x43; put(REG16(0x102)); REG16(0x102) = 0;
	// 61: VRAM: the mirror's hole in the bitmap modes, the mirror itself
	VRAM[0x10000 / 2] = 0x1234; VRAM[0x14000 / 2] = 0x5678;
	put(*(volatile u16 *)0x06018000); put(*(volatile u16 *)0x0601C000); put(*(volatile u16 *)0x06034000);
	*(volatile u16 *)0x06018000 = 0x7777; put(VRAM[0x10000 / 2]);
	REG16(0x00) = 0x0480; put(*(volatile u16 *)0x06018000); REG16(0x00) = 0x0403;
	// 66: registers that are not all readable
	REG16(0x08) = 0xFFFF; put(REG16(0x08)); REG16(0x08) = 0;
	REG16(0x48) = 0xFFFF; put(REG16(0x48)); REG16(0x48) = 0;
	REG16(0x50) = 0xFFFF; put(REG16(0x50)); REG16(0x50) = 0;
	REG16(0x84) = 0x80; REG16(0x62) = 0xFFFF; put(REG16(0x62)); REG16(0x82) = 0xFFFF; put(REG16(0x82)); REG16(0x82) = 0; REG16(0x84) = 0;
	REG16(0x200) = 0xFFFF; put(REG16(0x200)); REG16(0x200) = 0; REG16(0x208) = 0xFFFE; put(REG16(0x208));
	REG16(0x130) = 0; put(REG16(0x130)); REG32(0x130) = 0x12340000; put(REG32(0x130)); REG16(0x132) = 0;
	REG16(0x204) = 0xFFFF; put(REG16(0x204)); REG16(0x204) = 0;
	put(REG16(0x66)); put(REG16(0x136)); put(REG16(0x302));
	// 79: past the end of the cartridge; I/O is not mirrored
	put(*(volatile u16 *)0x09000000); put(*(volatile u32 *)0x09234560); put(*(volatile u8 *)0x09000003);
	*(volatile u16 *)0x04000400 = 0x0080; put(REG16(0x00));
	// 83: a transfer on the serial port with nobody there: normal mode ends, IRQ flag set
	REG16(0x202) = 0xFFFF; REG16(0x134) = 0; REG16(0x128) = 0x5003; REG32(0x120) = 0x12345678; REG16(0x128) = 0x5083;
	for (volatile int i = 0; i < 3000; i++) ;
	put(REG16(0x128)); put(REG16(0x202) & 0x80);
	REG16(0x128) = 0x2003; put(REG16(0x128) & 0x70FF); REG16(0x128) = 0;
	// 86: RegisterRamReset of the other registers
	REG16(0x0A) = 0x1234; REG16(0x200) = 0x55; SWI(1, 0x80, 0, 0, a, b, c); put(REG16(0x0A)); put(REG16(0x200)); put(REG16(0x00));
	REG16(0x00) = 0x0403;
	// 89: VBlank flag in lines 226 / 227
	while (REG16(6) != 226) ; put(REG16(4) & 1);
	while (REG16(6) != 227) ; put(REG16(4) & 1);
	while (REG16(6) == 227) ;
	// 91: HBlank DMA only in the visible lines: units moved in one frame
	ew[0] = 1;
	static volatile u16 cnt[400] __attribute__((section(".ewram")));
	for (int i = 0; i < 400; i++) cnt[i] = 0;
	while (REG16(6) != 200) ;
	REG32(0xBC) = (u32)&ew[0]; REG32(0xC0) = (u32)cnt; REG32(0xC4) = 0xA2000001;   // repeat, HBlank, dest up
	while (REG16(6) != 100) ; REG16(0xC6) = 0;
	{ u32 k = 0; for (int i = 0; i < 400; i++) k += cnt[i]; put(k == 100 || k == 101 ? 100 : k); }
	put(0x2AAAAAAA);
	// 93: a soft reset goes back to the cartridge (once: the flag lives in EWRAM)
	if (again != 0xC0DE1234) { again = 0xC0DE1234; __asm__ volatile("mov r0, #0\n swi 0"); }
	put(0x15555555);
	for (;;) vsync();
}
