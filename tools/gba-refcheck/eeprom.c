// EEPROM of both sizes (BITS = 6: 512 bytes, 14: 8 KB) through DMA3: writes 8 records, reads them and one never written
// back into the picture. Under a savedata file the bytes must be mGBA's too, and the file as long as the chip.
#include "fixture.h"
#ifndef BITS
#define BITS 6
#endif
__attribute__((used, aligned(4))) static const char id[] = "EEPROM_V124";
static u16 buf[90];
static void dma(const void *s, void *d, int n) { REG32(0xD4) = (u32)s; REG32(0xD8) = (u32)d; REG32(0xDC) = 0x80000000u | n; __asm__ volatile("nop\nnop"); }
static int head(int rd, int a) { int n = 0; buf[n++] = 1; buf[n++] = (u16)rd; for (int i = BITS - 1; i >= 0; i--) buf[n++] = (a >> i) & 1; return n; }

int main(void)
{
	REG16(0x204) = 0x4317; REG16(0) = 0x0403;
	for (int r = 0; r < 8; r++)
	{
		int n = head(0, r * 7 + 1);
		for (int i = 0; i < 64; i++) buf[n++] = ((0x5A17u * (r + 1) >> (i & 15)) ^ (i >> 3)) & 1;
		buf[n++] = 0; dma(buf, (void *)0x0D000000, n);
		for (int k = 0; k < 100000 && !(*(volatile u16 *)0x0D000000 & 1); k++) ;
	}
	for (int r = 0; r < 9; r++)
	{
		int n = head(1, r < 8 ? r * 7 + 1 : 3); buf[n++] = 0; dma(buf, (void *)0x0D000000, n);
		dma((void *)0x0D000000, buf, 68);
		for (int i = 4; i < 68; i++) for (int k = 0; k < 3; k++) VRAM[(r * 6 + 10) * 240 + i * 3 + k] = buf[i] & 1 ? 0x7FFF : 0x001F;
	}
	for (;;) vsync();
}
