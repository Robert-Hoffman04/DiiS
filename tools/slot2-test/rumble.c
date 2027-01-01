/* rumble.c: a DS program for the Rumble Pak: the ARM9 asks for rumble through the GBA slot for 120 frames, stops for 120, and again.
   The ARM9 counts its cycles in RES (0x02380000): word 0 = 0xD07E, word 1 = the number of times it switched, word 2 = the state it wants now.
   Tell DiiS to put the Rumble Pak in the slot (game.ini: slot2 = RumblePak) and watch what the controller motor does (see README.md). */
typedef unsigned u32; typedef unsigned short u16;
#define V(a) (*(volatile u32*)(a))
#define H(a) (*(volatile u16*)(a))
#define RES 0x02380000
#ifdef ARM9
static void frames(int n)   /* VCOUNT (0x04000006) wraps once per frame: 263 lines */
{
	u16 last = H(0x04000006);
	while (n > 0) { u16 v = H(0x04000006); if (v < last) n--; last = v; }
}
int main(void)
{
	H(0x04000204) &= ~(1 << 7);   /* EXMEMCNT: the GBA slot belongs to the ARM9 */
	V(RES) = 0xD07E; V(RES + 4) = 0;
	for (;;) {
		H(0x08000000) = 1; V(RES + 8) = 1; V(RES + 4)++; frames(120);
		H(0x08000000) = 0; V(RES + 8) = 0; V(RES + 4)++; frames(120);
	}
}
#else
int main(void) { for (;;) ; }
#endif
