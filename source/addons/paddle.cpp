/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later, like the files beside it. */

// The paddle of Arkanoid DS, a slot-2 accessory. The game finds it by one word in the open bus of the slot (0x080000BE, which the SDK
// reads with the rest of the cartridge header, and 0x0801FFFE, which it polls), and then reads a 16-bit counter from the SRAM window:
// the knob is a rotary encoder, so what counts is how much the counter moved since the last frame, and it wraps around.

#include "../addons.h"
#include "../emufile.h"
#include "../readwrite.h"
#include <math.h>
#include <string.h>

enum { PADDLE_ID = 0xEFFF };

u16 paddle_pos;			// the counter: 0x0A000000 (low byte) and 0x0A000001 (high byte)
static float s_frac;	// a push too light for one count this frame adds up

static BOOL Paddle_init(void) { return (TRUE); }
static void Paddle_reset(void) { paddle_pos = 0; s_frac = 0; }
static void Paddle_close(void) {}
static void Paddle_config(void) {}

static void Paddle_write08(u32 adr, u8 val) {}
static void Paddle_write16(u32 adr, u16 val) {}
static void Paddle_write32(u32 adr, u32 val) {}

static u8 Paddle_read08(u32 adr)
{
	if (adr == 0x0A000000) return paddle_pos & 0xFF;
	if (adr == 0x0A000001) return paddle_pos >> 8;
	return 0xFF;
}
static u16 Paddle_read16(u32 adr)
{
	if (adr == 0x080000BE || adr == 0x0801FFFE) return PADDLE_ID;
	return 0xFFFF;
}
static u32 Paddle_read32(u32 adr) { return 0xFFFFFFFF; }

static void Paddle_info(char *info) { strcpy(info, "Paddle Controller for Arkanoid DS"); }

// The left stick, once a frame: it turns the knob, faster the further it is pushed (the game adds its own acceleration on top).
static void Paddle_input(const ExtPad &pad)
{
	const float kFull = 12.0f;		// counts a frame with the stick all the way over: about the whole field in half a second
	const float v = pad.lx / 32767.0f;
	s_frac += kFull * v * fabsf(v);
	const int whole = (int)s_frac;
	s_frac -= whole;
	paddle_pos = (u16)(paddle_pos + whole);
}

// The game keeps the counter it saw last: after a load it must go on from the same number, or the paddle jumps.
static void Paddle_savestate(EMUFILE *os) { write16le(paddle_pos, os); }
static bool Paddle_loadstate(EMUFILE *is, u32 size)
{
	u16 p;
	if (size != sizeof(p) || !read16le(&p, is)) return false;
	paddle_pos = p;
	s_frac = 0;
	return true;
}

ADDONINTERFACE addonPaddle = {
				"Paddle Controller",
				Paddle_init,
				Paddle_reset,
				Paddle_close,
				Paddle_config,
				Paddle_write08,
				Paddle_write16,
				Paddle_write32,
				Paddle_read08,
				Paddle_read16,
				Paddle_read32,
				Paddle_info,
				true,		// ownerOnly
				true,		// sticks
				Paddle_input,
				0,			// pause
				Paddle_savestate,
				Paddle_loadstate};
