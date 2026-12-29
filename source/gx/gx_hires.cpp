// gx_hires.cpp - see gx_hires.h.
#include "gx_hires.h"
#include "../mem_track.h"
#include "../harness/harness.h"
#include "../harness/harness_profile.h"

// The buffers at 2x take 3-9.5 MB; the rest must stay free for a savestate (menuSaveState, main.cpp).
#define HIRES_MIN_FREE    (20 * 1024 * 1024)
#define HIRES_MIN_LARGEST (11 * 1024 * 1024)
#define HIRES_BUFFERS     (10 * 1024 * 1024)

#define HICAP_MIN_FREE    (13 * 1024 * 1024)   // (the same for the last 2 MB of them, 3D on both screens)
#define HICAP_MIN_LARGEST (9 * 1024 * 1024)

int g_gxHiMode = HIRES_OFF;
u32 g_gxHiGen;
static volatile u8 s_layout[2] = { 0, 0 };   // bit 0: 2x across, bit 1: 2x down
static int s_mem;                            // 0 not looked at, 1 enough, -1 not
static bool s_tell;                          // refused, and the player does not know yet
static u32 s_doubled;                        // frames at 2x in this game: after a second its buffers are there

void gxHiRequest(int mode)
{
	if (mode != HIRES_OFF) mode = HIRES_DOUBLE;
	if (mode == g_gxHiMode) return;
	g_gxHiMode = mode;
	++g_gxHiGen;
	if (s_mem < 0) s_mem = 0;
}

void gxHiSetLayout(int slot, float zx, float zy)
{
	const u8 l = (u8)((zx > 1.5f ? 1 : 0) | (zy > 1.5f ? 2 : 0));
	if (l != s_layout[slot]) { ++g_gxHiGen; if (s_mem < 0) s_mem = 0; }
	s_layout[slot] = l;
}

GxHiScale gxHiWant(int slot)
{
	GxHiScale s = { 1, 1 };
	const u8 l = s_layout[slot];
	if (!g_gxHiMode || !l) return s;
	if (!s_mem) {
		s_mem = memMakeRoom(HIRES_MIN_FREE, HIRES_MIN_LARGEST) ? 1 : -1;
		s_tell = s_mem < 0;
		u32 fr, big;
		memFreeInfo(&fr, &big);
		harness_profile_emitf("hires mem free=%u largest=%u ok=%d", (unsigned)fr, (unsigned)big, s_mem);
	}
	if (s_mem < 0) return s;
	s.x = 1 + (l & 1); s.y = 1 + (l >> 1);
	return s;
}

void gxHiFrame(bool doubled)
{
	static u32 n, n2;
	n2 += doubled;
	s_doubled += doubled;
	if (++n == 300) {
		if (g_gxHiMode) harness_profile_emitf("hires frames=300 doubled=%u", (unsigned)n2);
		n = n2 = 0;
	}
}

bool gxHiCapMem()
{
	u32 fr, big;
	memFreeInfo(&fr, &big);
	const bool ok = fr >= HICAP_MIN_FREE && big >= HICAP_MIN_LARGEST;
	harness_profile_emitf("hires cap mem free=%u largest=%u ok=%d", (unsigned)fr, (unsigned)big, (int)ok);
	return ok;
}

u32 gxHiRoom() { return g_gxHiMode && s_doubled < 60 ? HIRES_BUFFERS : 0; }
bool gxHiRefused() { return g_gxHiMode && s_mem < 0; }
bool gxHiEnlarged() { return s_layout[0] || s_layout[1]; }

bool gxHiRefusedNow()
{
	const bool r = s_tell && gxHiRefused();
	s_tell = false;
	return r;
}

void gxHiReset()
{
	s_mem = 0;
	s_doubled = 0;
	s_tell = false;
}
