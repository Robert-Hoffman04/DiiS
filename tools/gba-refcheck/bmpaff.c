// Bitmap BG2 with a matrix (modes 3, 4, 5), text BG tiles past 0x10000, a 128-pixel-high sprite box that
// wraps from the bottom to the top. Each scene stays 24 frames and moves; compare per frame with mGBA.
#include "fixture.h"

int main(void)
{
	static const short sc[8][4] = { {256,0,0,256}, {128,0,0,128}, {512,0,0,512}, {181,-181,181,181}, {256,64,0,256}, {-256,0,0,256}, {171,0,0,205}, {90,40,-40,300} };
	for (int i = 0; i < 256; i++) { PAL[i] = (u16)(i * 0x421 + (i >> 5) * 0x1234); PAL[256 + i] = (u16)(0x7FFF - i * 0x111); }
	for (int i = 0; i < 0x14000 / 2; i++) VRAM[i] = (u16)((i % 240) * 0x21 + (i / 240) * 0x0403);
	for (int i = 0; i < 0x4000 / 2; i++) VRAM[0x14000 / 2 + i] = (u16)(0x1111 * ((i >> 4) % 15 + 1));
	hideSprites();
	// the sprite: 64x64 at twice its size, a 128x128 box from y = 130 on
	for (int f = 0; ; f++)
	{
		vsync();
		const int scene = (f / 24) & 15, k = f % 24;
		const short *m = sc[scene & 7];
		OAM[0] = (u16)((130 + k) | 0x0300); OAM[1] = (u16)(40 | 0xC000); OAM[2] = 0x0200;
		OAM[3] = 0x80; OAM[7] = 0; OAM[11] = 0; OAM[15] = 0x80;
		if (scene < 14)
		{
			const int mode = 3 + (f / 24) % 3;
			REG16(0x00) = (u16)(mode | 0x1400 | ((f & 8) && mode != 3 ? 0x10 : 0));
			REG16(0x0C) = (u16)(scene >= 8 ? 0x41 : 0x01);
			REG16(0x4C) = 0x0032;
			REG16(0x20) = m[0]; REG16(0x22) = m[1]; REG16(0x24) = m[2]; REG16(0x26) = m[3];
			REG32(0x28) = (u32)(k * 300 - 2000); REG32(0x2C) = (u32)(k * 100 - 1000);
		}
		else   // text BG 0, char base 3: tiles 512 and up lie in the OBJ tiles
		{
			REG16(0x00) = 0x1100;
			REG16(0x08) = (u16)(scene == 14 ? 0x078C : 0x070C);   // 8bpp / 4bpp, map at 0x3800
			for (int i = 0; i < 1024; i++) VRAM[0x3800 / 2 + i] = (u16)((i * 2 + f) & 0x3FF);
			REG16(0x10) = (u16)k; REG16(0x12) = 0;
		}
	}
}
