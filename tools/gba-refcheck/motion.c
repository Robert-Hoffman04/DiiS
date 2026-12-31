// The motion cartridges' sensors (source/gba_motion.cpp), read the way GBATEK's routines do. Built twice: motiont.gba has the game
// code of a tilt cartridge (KYGE), motiong.gba that of one with a gyro and a motor (RZWE). Every frame the values go to EWRAM for
// whoever looks there (02000000: 'MOTN', frame, x, y, gyro, bad), and to the screen as three bars. A drives the
// motor (GPIO pin 3) in motiong.gba.
#include "fixture.h"

#define SRAM8(o)  (*(volatile u8 *)(0x0E000000 + (o)))
#define GPIO(o)   (*(volatile u16 *)(0x080000C4 + (o)))
#define OUT       ((volatile u32 *)0x02000000)

static u32 gyro(u32 motor)
{
	GPIO(4) = 1;
	GPIO(2) = 0xB;
	u32 r2 = (GPIO(0) & 7) | motor | 3, v = 0;
	GPIO(0) = r2;
	r2 &= ~1u; GPIO(0) = r2;
	r2 &= ~2u;
	for (int i = 0; i < 16; i++) {
		const u32 d = GPIO(0);
		GPIO(0) = r2;
		v = v << 1 | (d >> 2 & 1);
		GPIO(0) = r2 | 2;
	}
	return v;
}

static void bar(int y, u32 v, u16 c)
{
	for (int j = 0; j < 12; j++)
		for (int x = 0; x < 240; x++) VRAM[(y + j) * 240 + x] = x < (int)(v * 240 >> 12) ? c : 0x1084;
}

int main(void)
{
	REG16(0x204) = 0x45B7;   // WAITCNT, as WarioWare sets it: SRAM 8 clocks
	REG16(0) = 0x0403;       // mode 3, BG2
	u32 frame = 0, x = 0, y = 0, g = 0, bad = 0, motor = 0;
	SRAM8(0x8000) = 0x55; SRAM8(0x8100) = 0xAA;
	for (;;) {
		vsync();
		if (SRAM8(0x8300) & 0x80) {
			x = (SRAM8(0x8300) & 0xF) << 8 | SRAM8(0x8200);
			y = (SRAM8(0x8500) & 0xF) << 8 | SRAM8(0x8400);
			SRAM8(0x8000) = 0x55; SRAM8(0x8100) = 0xAA;
		}
		else bad++;
		g = gyro(motor);
		motor = (REG16(0x130) & 1) ? 0 : 8;
		OUT[1] = ++frame; OUT[2] = x; OUT[3] = y; OUT[4] = g; OUT[5] = bad; OUT[6] = motor; OUT[0] = 0x4D4F544E;
		bar(20, x, 0x001F); bar(60, y, 0x03E0); bar(100, g, 0x7C00);
	}
}
