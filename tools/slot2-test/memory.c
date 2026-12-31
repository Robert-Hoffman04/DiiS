/* memory.c: a DS program for the Memory Expansion Pak (game.ini: slot2 = MemoryExpansion). The ARM9 looks for it as the DS Browser's pak is
   found: locked it reads FFFF, open it keeps what is written. RES (0x02380000): word 0 = 0xD07F when done, word 1 = the tests that
   failed (bit 0-7), word 2 = the times the RAM was found right since. */
typedef unsigned u32; typedef unsigned short u16; typedef unsigned char u8;
#define V(a) (*(volatile u32*)(a))
#define H(a) (*(volatile u16*)(a))
#define B(a) (*(volatile u8*)(a))
#define RES 0x02380000
#define RAM 0x09000000
#define SIZE 0x00800000
#ifdef ARM9
static u32 val(u32 o) { return o * 0x9E3779B1u ^ o >> 9; }
int main(void)
{
	u32 bad = 0, o;
	H(0x04000204) &= ~(1 << 7);   /* EXMEMCNT: the GBA slot belongs to the ARM9 */
	V(RES) = V(RES + 4) = V(RES + 8) = 0;
	if (H(0x080000B6) != 0x2424 || H(0x080000BE) != 0x7FFF || H(0x0801FFFE) != 0x7FFF) bad |= 1;
	H(0x08240000) = 1;
	if (H(0x08240000) != 1) bad |= 2;
	for (o = 0; o < SIZE; o += 4096 + 4) V(RAM + o) = val(o);
	V(RAM + SIZE - 4) = 0x12345678;
	for (o = 0; o < SIZE; o += 4096 + 4) if (V(RAM + o) != val(o)) bad |= 4;
	if (H(RAM + SIZE - 4) != 0x5678 || B(RAM + SIZE - 1) != 0x12 || H(RAM + SIZE) != 0xFFFF) bad |= 8;
	H(0x08240000) = 0;                                       /* locked: reads nothing, keeps what it has */
	if (V(RAM + SIZE - 4) != 0xFFFFFFFF) bad |= 16;
	V(RAM + SIZE - 4) = 0;
	H(0x08240000) = 1;
	if (V(RAM + SIZE - 4) != 0x12345678) bad |= 32;
	V(RES + 4) = bad; V(RES) = 0xD07F;
	for (;;) {
		for (o = 0; o < SIZE; o += 4096 + 4) if (V(RAM + o) != val(o)) V(RES + 4) |= 128;
		V(RES + 8)++;
	}
}
#else
int main(void) { for (;;) ; }
#endif
