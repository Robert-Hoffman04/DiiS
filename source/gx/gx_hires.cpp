// gx_hires.cpp - see gx_hires.h.
#include "gx_hires.h"
#include "../mem_track.h"
#include "../harness/harness.h"
#include "../harness/harness_profile.h"

// The buffers at 2x take 3-7.5 MB; the rest must stay free for a savestate (menuSaveState, main.cpp).
#define HIRES_MIN_FREE    (20 * 1024 * 1024)
#define HIRES_MIN_LARGEST (12 * 1024 * 1024)

int g_gxHiMode = HIRES_OFF;
static volatile u8 s_layout[2] = { 0, 0 };   // bit 0: 2x across, bit 1: 2x down
static int s_mem;                            // 0 not looked at, 1 enough, -1 not
static int s_late;                           // late pictures in a row
static u32 s_hold, s_holdLen = 120, s_quiet; // frames left at 1x, the next hold's length, frames since the last one ended

void gxHiRequest(int mode)
{
	if (mode < HIRES_OFF || mode > HIRES_FORCE) mode = HIRES_OFF;
	if (mode == g_gxHiMode) return;
	g_gxHiMode = mode;
	s_late = 0; s_hold = 0; s_holdLen = 120;
	if (s_mem < 0) s_mem = 0;
}

void gxHiSetLayout(int slot, float zx, float zy)
{
	s_layout[slot] = (u8)((zx > 1.5f ? 1 : 0) | (zy > 1.5f ? 2 : 0));
}

GxHiScale gxHiWant(int slot)
{
	GxHiScale s = { 1, 1 };
	const u8 l = s_layout[slot];
	if (!g_gxHiMode || !l || s_hold) return s;
	if (!s_mem) {
		u32 fr, big;
		memFreeInfo(&fr, &big);
		s_mem = fr >= HIRES_MIN_FREE && big >= HIRES_MIN_LARGEST ? 1 : -1;
		harness_profile_emitf("hires mem free=%u largest=%u ok=%d", (unsigned)fr, (unsigned)big, s_mem);
	}
	if (s_mem < 0) return s;
	s.x = 1 + (l & 1); s.y = 1 + (l >> 1);
	return s;
}

void gxHiPicture(bool late)
{
#ifdef DIIS_HIRES_MUTATE_LATE   // test: every picture is late
	late = true;
#endif
	if (g_gxHiMode != HIRES_AUTO) return;
	s_late = late ? s_late + 1 : 0;
	if (s_late < 4) return;
	s_late = 0;
	if (s_quiet >= 1800) s_holdLen = 120;   // (the last hold ended 30 s ago)
	s_hold = s_holdLen;
	s_quiet = 0;
	harness_profile_emitf("hires hold=%u", (unsigned)s_hold);
	if (s_holdLen < 1920) s_holdLen *= 2;
}

void gxHiFrame(bool doubled)
{
	static u32 n, n2;
	n2 += doubled;
	if (++n == 300) {
		if (g_gxHiMode) harness_profile_emitf("hires frames=300 doubled=%u hold=%u", (unsigned)n2, (unsigned)s_hold);
		n = n2 = 0;
	}
	if (s_hold) --s_hold;
	else if (s_quiet < 0xFFFFFFFF) ++s_quiet;
}

void gxHiReset()
{
	s_mem = 0;
	s_late = 0; s_hold = 0; s_holdLen = 120; s_quiet = 0;
}
