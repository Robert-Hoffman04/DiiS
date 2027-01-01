/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later, like the files beside it. */

// The Slide Controller of Slide Adventure: Mag Kid, a slot-2 accessory: an optical sensor like the one in a mouse, on the cartridge,
// which the game reads while you slide the DS over a table. The game finds it by 0xFEFF at 0x080000BE (and polls 0x0801FFFE), and then
// talks to the sensor by bit-banging a serial bus through one 16-bit register at 0x081E0000:
//   bit 0 the data line, bit 1 the clock, bit 2 set while the chip is selected, bit 3 set while the DS drives the data line.
// A transfer is a byte with the register number (bit 7 set: a write, and a data byte follows; clear: a read, and eight more clocks
// bring the register back), most significant bit first, a bit each clock pulse. The registers the game uses:
//   0x00 the product ID, 3        0x02 bit 7: motion since the last read
//   0x03, 0x04 how far the DS moved, signed, and clear on read: to the right, and away from you (the scene on the screen goes the other way)
//   0x0A, 0x10, 0x11 written at start and read back to check (0x0A bit 4 is read as a status)

#include "../addons.h"
#include "../emufile.h"
#include "../readwrite.h"
#include <math.h>
#include <string.h>

enum { SLIDE_ID = 0xFEFF, SLIDE_REG = 0x081E0000 };
enum { PH_ADDR, PH_DATA, PH_READ };

struct SlideState
{
	u8 phase, bits, shift, addr, out, idx, clk, regs[0x20];
	s16 dh, dv;			// not read yet: registers 3 and 4
};
static SlideState s;
static float s_fh, s_fv;	// what a slow push leaves of a count

static BOOL Slide_init(void) { return (TRUE); }
static void Slide_reset(void)
{
	memset(&s, 0, sizeof(s));
	s_fh = s_fv = 0;
	s.regs[0x00] = 3;
	s.regs[0x0A] = 0x10;
}
static void Slide_close(void) {}
static void Slide_config(void) {}

static int clamp8(int v) { return v > 127 ? 127 : v < -128 ? -128 : v; }

static u8 readReg(u8 r)
{
	switch (r)
	{
		case 0x02: return (s.dh || s.dv) ? 0x80 : 0;
		case 0x03: { const int v = clamp8(s.dh); s.dh -= v; return (u8)v; }
		case 0x04: { const int v = clamp8(s.dv); s.dv -= v; return (u8)v; }
	}
	return r < sizeof(s.regs) ? s.regs[r] : 0;
}

static void Slide_write16(u32 adr, u16 v)
{
	if (adr != SLIDE_REG) return;
	if (!(v & 4)) { s.phase = PH_ADDR; s.bits = 0; s.clk = 0; return; }		// (not selected: the next byte starts over)
	const u8 clk = (v >> 1) & 1;
	if (clk && !s.clk)															// a rising clock
	{
		if (v & 8)
		{
			s.shift = (s.shift << 1) | (v & 1);
			if (++s.bits == 8)
			{
				s.bits = 0;
				if (s.phase == PH_ADDR)
				{
					s.addr = s.shift & 0x7F;
					if (s.shift & 0x80) s.phase = PH_DATA;
					else { s.phase = PH_READ; s.out = readReg(s.addr); s.idx = 0; }
				}
				else if (s.phase == PH_DATA)
				{
					if (s.addr < sizeof(s.regs) && s.addr != 0) s.regs[s.addr] = s.shift;
					s.phase = PH_ADDR;
				}
			}
		}
		else if (s.phase == PH_READ)
		{
			// the bit is on the line from this clock on
			s.shift = (s.out >> (7 - s.idx)) & 1;
			if (++s.idx == 8) { s.phase = PH_ADDR; s.bits = 0; }
		}
	}
	s.clk = clk;
}
static void Slide_write08(u32 adr, u8 val) {}
static void Slide_write32(u32 adr, u32 val) { Slide_write16(adr, (u16)val); }

static u16 Slide_read16(u32 adr)
{
	if (adr == 0x080000BE || adr == 0x0801FFFE) return SLIDE_ID;
	if (adr == SLIDE_REG) return s.phase == PH_READ || s.idx ? (u16)(s.shift & 1) : 0;
	return 0xFFFF;
}
static u8 Slide_read08(u32 adr) { return 0xFF; }
static u32 Slide_read32(u32 adr) { return 0xFFFFFFFF; }

static void Slide_info(char *info) { strcpy(info, "Slide Controller for Slide Adventure: Mag Kid"); }

// The left stick slides the DS over the table.
static void Slide_input(const ExtPad &pad)
{
	const float kFull = 10.0f;		// counts a frame with the stick all the way over
	const float x = pad.lx / 32767.0f, y = pad.ly / 32767.0f;
	s_fh += kFull * x * fabsf(x);
	s_fv -= kFull * y * fabsf(y);		// (the stick's y is positive downwards)
	const int ih = (int)s_fh, iv = (int)s_fv;
	s_fh -= ih; s_fv -= iv;
	s.dh = (s16)(s.dh + ih);
	s.dv = (s16)(s.dv + iv);
}

static void Slide_savestate(EMUFILE *os) { os->fwrite(&s, sizeof(s)); }
static bool Slide_loadstate(EMUFILE *is, u32 size)
{
	if (size != sizeof(s)) return false;
	is->fread(&s, sizeof(s));
	s_fh = s_fv = 0;
	return !is->fail();
}

ADDONINTERFACE addonSlideController = {
				"Slide Controller",
				Slide_init,
				Slide_reset,
				Slide_close,
				Slide_config,
				Slide_write08,
				Slide_write16,
				Slide_write32,
				Slide_read08,
				Slide_read16,
				Slide_read32,
				Slide_info,
				true,		// ownerOnly
				true,		// sticks
				Slide_input,
				0,			// pause
				Slide_savestate,
				Slide_loadstate};
