// What the C fixtures (*.c, build_roms.sh) share: no library, no interrupts.
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef signed int s32;
#define REG16(o) (*(volatile u16 *)(0x04000000 + (o)))
#define REG32(o) (*(volatile u32 *)(0x04000000 + (o)))
#define REG8(o)  (*(volatile u8 *)(0x04000000 + (o)))
#define PAL  ((volatile u16 *)0x05000000)
#define VRAM ((volatile u16 *)0x06000000)
#define OAM  ((volatile u16 *)0x07000000)
int main(void);
__attribute__((naked, target("arm"), section(".text.start"))) void _start(void)
{
	__asm__("ldr sp, =0x03007F00\n ldr r0, =main\n mov lr, pc\n bx r0\n 1: b 1b\n .ltorg");
}
static inline void vsync(void) { while (REG16(6) >= 160) ; while (REG16(6) < 160) ; }
static inline void hideSprites(void) { for (int i = 0; i < 512; i += 4) { OAM[i] = 0x200; OAM[i + 1] = OAM[i + 2] = 0; } }
