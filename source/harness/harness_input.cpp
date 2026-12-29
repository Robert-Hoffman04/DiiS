/*
    harness_input.cpp - see harness_input.h. Compiles to nothing without
    -DDIIS_HARNESS -DHARNESS_INPUT; an autotest build has the movie part.

    The tap-timer / edge-detection logic here is a deliberate verbatim copy of
    geckoinput.cpp's - the two feeds (network, gecko) must behave identically.
*/
#include "harness.h"
#include "harness_input.h"

#ifdef HARNESS_MOVIE

#include <gccore.h>
#include <stdio.h>
#include <string.h>
#include "../NDSSystem.h"
#include "../addons.h"

#if defined(DIIS_HARNESS) && defined(HARNESS_INPUT)

// ---- shared core (mirrors geckoinput.cpp) ----------------------------------

// How many harness_input_update() calls a received byte stays "held". Same
// ~100 ms window geckoinput uses at 60 Hz.
#define HI_TAP_FRAMES 6

enum {
	HB_A, HB_B, HB_X, HB_Y,
	HB_START,
	HB_UP, HB_DOWN, HB_LEFT, HB_RIGHT,
	HB_Z, HB_L, HB_R,
	HB_COUNT
};

static const unsigned hi_mask[HB_COUNT] = {
	PAD_BUTTON_A, PAD_BUTTON_B, PAD_BUTTON_X, PAD_BUTTON_Y,
	PAD_BUTTON_START,
	PAD_BUTTON_UP, PAD_BUTTON_DOWN, PAD_BUTTON_LEFT, PAD_BUTTON_RIGHT,
	PAD_TRIGGER_Z, PAD_TRIGGER_L, PAD_TRIGGER_R
};

static unsigned hi_frame = 0;
static unsigned hi_hold_until[HB_COUNT];
static unsigned hi_held = 0;
static unsigned hi_down = 0;

static int hi_byte_to_slot(unsigned char c)
{
	switch (c) {
		case 'a': return HB_A;
		case 'b': return HB_B;
		case 'x': return HB_X;
		case 'y': return HB_Y;
		case 's': return HB_START;
		case 'u': return HB_UP;
		case 'd': return HB_DOWN;
		case 'l': return HB_LEFT;
		case 'r': return HB_RIGHT;
		case 'z': return HB_Z;
		case 'L': return HB_L;
		case 'R': return HB_R;
		default:  return -1;
	}
}

void harness_input_feed_bytes(const void *buf, int n)
{
	const unsigned char *p = (const unsigned char *)buf;
	for (int i = 0; i < n; i++) {
		int slot = hi_byte_to_slot(p[i]);
		if (slot >= 0)
			hi_hold_until[slot] = hi_frame + HI_TAP_FRAMES;
	}
}

void harness_input_update(void)
{
	unsigned prev = hi_held;
	unsigned held = 0;

	hi_frame++;
	for (int i = 0; i < HB_COUNT; i++)
		if (hi_hold_until[i] > hi_frame)
			held |= hi_mask[i];

	hi_held = held;
	hi_down = held & ~prev;
}

unsigned harness_input_held(void) { return hi_held; }
unsigned harness_input_down(void) { return hi_down; }
#endif

// ---- deterministic per-frame keypad record / replay -----------------------
//
// File: "DMOV" | u8 ver=1 | u8 rsv[3] | { u16 BE keypad } per frame.
// ver=2 (tools/coldboot/mkmovie.py): { u16 BE keypad, u8 x, u8 y } per frame; keypad bit 15: the stylus is down at x,y.
// ver=3 (likewise): the 4 bytes of ver 2, then { u8 type, u8 0, s16 BE lx, ly, rx, ry, u16 BE lt, rt }: an ExtPad (addons.h).
// Recording writes ver 1, or ver 3 (without the stylus) while a slot-2 device takes the sticks.
// Deterministic when paired with a fixed start point (manifest autoload_slot
// or a power-on ROM) and playback from frame 0.

#define HI_MOVIE_MAGIC "DMOV"

enum { HI_MOV_OFF = 0, HI_MOV_RECORD, HI_MOV_PLAY };

static int   hi_mov_mode = HI_MOV_OFF;
static FILE *hi_mov_fp   = 0;
static unsigned hi_mov_frames = 0;
static bool  hi_mov_pen = false;   // ver 2, 3
static bool  hi_mov_pad = false;   // ver 3

static void hi_movie_close(void)
{
	if (hi_mov_fp) { fclose(hi_mov_fp); hi_mov_fp = 0; }
	hi_mov_mode = HI_MOV_OFF;
}

void harness_input_movie_cmd(const char *arg)
{
	while (*arg == ' ') arg++;

	if (!strncmp(arg, "stop", 4)) {
		if (hi_mov_mode != HI_MOV_OFF)
			harness_profile_log("harness: movie stopped");
		hi_movie_close();
		return;
	}

	int rec = !strncmp(arg, "record", 6) ? 6 : 0;
	int ply = !strncmp(arg, "play",   4) ? 4 : 0;
	if (!rec && !ply) return;

	const char *path = arg + (rec ? rec : ply);
	while (*path == ' ') path++;
	if (!*path) return;

	hi_movie_close();
	hi_mov_frames = 0;

	if (rec) {
		hi_mov_fp = fopen(path, "wb");
		if (!hi_mov_fp) { harness_profile_log("harness: movie record open failed"); return; }
		hi_mov_pad = addon.sticks;
		unsigned char hdr[8] = { 'D','M','O','V', (unsigned char)(hi_mov_pad ? 3 : 1), 0, 0, 0 };
		fwrite(hdr, 1, sizeof hdr, hi_mov_fp);
		hi_mov_mode = HI_MOV_RECORD;
		harness_profile_log("harness: movie recording");
	} else {
		hi_mov_fp = fopen(path, "rb");
		if (!hi_mov_fp) { harness_profile_log("harness: movie play open failed"); return; }
		unsigned char hdr[8];
		if (fread(hdr, 1, sizeof hdr, hi_mov_fp) != sizeof hdr ||
		    memcmp(hdr, HI_MOVIE_MAGIC, 4) != 0) {
			harness_profile_log("harness: movie bad header");
			hi_movie_close();
			return;
		}
		hi_mov_pen = hdr[4] == 2 || hdr[4] == 3;
		hi_mov_pad = hdr[4] == 3;
		hi_mov_mode = HI_MOV_PLAY;
		harness_profile_log("harness: movie playing");
	}
}

unsigned harness_input_movie_frames(void) { return hi_mov_frames; }

void harness_input_movie_tick(u16 *keypad, ExtPad *pad)
{
	enum { PAD_AT = 4, PAD_VALUES = 6, LEN_PAD = PAD_AT + 2 + 2 * PAD_VALUES };
	if (hi_mov_mode == HI_MOV_RECORD) {
		unsigned char b[LEN_PAD] = { (unsigned char)(*keypad >> 8), (unsigned char)(*keypad & 0xFF) };
		if (hi_mov_pad) {
			const u16 v[PAD_VALUES] = { (u16)pad->lx, (u16)pad->ly, (u16)pad->rx, (u16)pad->ry, pad->lt, pad->rt };
			b[PAD_AT] = (unsigned char)pad->type;
			for (int i = 0; i < PAD_VALUES; i++) { b[PAD_AT + 2 + 2 * i] = v[i] >> 8; b[PAD_AT + 3 + 2 * i] = v[i] & 0xFF; }
		}
		fwrite(b, 1, hi_mov_pad ? LEN_PAD : 2, hi_mov_fp);
		hi_mov_frames++;
	} else if (hi_mov_mode == HI_MOV_PLAY) {
		unsigned char b[LEN_PAD];
		const size_t len = hi_mov_pad ? LEN_PAD : hi_mov_pen ? 4 : 2;
		if (fread(b, 1, len, hi_mov_fp) != len) {
			if (hi_mov_pen) NDS_releaseTouch();
			char msg[64];
			snprintf(msg, sizeof msg, "harness: movie replay finished (%u frames)", hi_mov_frames);
			harness_profile_log(msg);
			hi_movie_close();
			return;
		}
		*keypad = (u16)((b[0] << 8) | b[1]);
		if (hi_mov_pen) {
			if (*keypad & 0x8000) NDS_setTouchPos(b[2], b[3]);
			else NDS_releaseTouch();
			*keypad &= 0x7FFF;
		}
		if (hi_mov_pad) {
			u16 v[PAD_VALUES];
			for (int i = 0; i < PAD_VALUES; i++) v[i] = (u16)(b[PAD_AT + 2 + 2 * i] << 8 | b[PAD_AT + 3 + 2 * i]);
			pad->type = b[PAD_AT];
			pad->lx = v[0]; pad->ly = v[1]; pad->rx = v[2]; pad->ry = v[3];
			pad->lt = v[4]; pad->rt = v[5];
		}
		hi_mov_frames++;
	}
}

#endif // HARNESS_MOVIE
