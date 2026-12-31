// gx_hires.cpp - see gx_hires.h.
#include "gx_hires.h"
#include "gx_rendermode.h"
#include "../mem_track.h"
#include "../harness/harness.h"
#include "../harness/harness_profile.h"
#include <string.h>

// The buffers at 2x take 3-9.5 MB; the rest must stay free for a savestate (menuSaveState, main.cpp).
#define HIRES_MIN_FREE    (20 * 1024 * 1024)
#define HIRES_MIN_LARGEST (11 * 1024 * 1024)
#define HIRES_BUFFERS     (10 * 1024 * 1024)

#define HICAP_MIN_FREE    (13 * 1024 * 1024)   // (the same for the last 2 MB of them, 3D on both screens)
#define HICAP_MIN_LARGEST (9 * 1024 * 1024)

int g_gxHiMode = HIRES_OFF;
u32 g_gxHiGen;
GxHiStat g_gxHiStat;
static volatile u8 s_layout[2] = { 0, 0 };   // bit 0: 2x across, bit 1: 2x down
static int s_mem;                            // 0 not looked at, 1 enough, -1 not
static const char *s_tell;                   // refused, and the player does not know yet: the message
static bool s_told, s_capTold;               // each of the two messages: once per game, and again after the setting is changed
static bool s_capTell;                       // the 2x captures were refused, and no scene has stayed at 1x for it yet
static u32 s_doubled;                        // frames at 2x in this game: after a second its buffers are there

void gxHiRequest(int mode)
{
	if (mode != HIRES_OFF) mode = HIRES_DOUBLE;
	if (mode == g_gxHiMode) return;
	g_gxHiMode = mode;
	++g_gxHiGen;
	if (s_mem < 0) s_mem = 0;
	s_told = s_capTold = false;
}

void gxHiSetLayout(int slot, float zx, float zy)
{
	const u8 l = (u8)((zx >= 1.5f ? 1 : 0) | (zy >= 1.5f ? 2 : 0));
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
		s_tell = s_mem < 0 && !s_told ? "Not enough memory for Double resolution.\nThe game goes on at normal resolution." : NULL;
		s_told |= s_mem < 0;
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
		if (g_gxHiMode) harness_profile_emitf("hires frames=300 doubled=%u n2=%u n1=%u none=%u why=%s", (unsigned)n2, (unsigned)g_gxHiStat.n2, (unsigned)g_gxHiStat.n1,
		                                      (unsigned)g_gxHiStat.none, g_gxHiStat.why ? g_gxHiStat.why : "-");
		n = n2 = 0;
	}
}

void gxHiNote(int slot, int px, const char *why)
{
	static u32 gen;
	GxHiStat &s = g_gxHiStat;
	if (gen != g_gxHiGen) { gen = g_gxHiGen; memset(&s, 0, sizeof(s)); }
	if (!g_gxHiMode || !gxRenderModeIsFast() || !s_layout[slot]) return;
	if (!why && px <= 1) { s.none++; return; }
	if (why) { s.n1++; s.why = why; } else s.n2++;
	s.ring[s.pos++ % 64] = why;
}

const char *gxHiWhyNow()
{
	const GxHiStat &s = g_gxHiStat;
	const u32 n = s.pos < 64 ? s.pos : 64;
	u32 at1 = 0, most = 0;
	const char *why = NULL;
	for (u32 i = 0; i < n; i++) {
		if (!s.ring[i]) continue;
		at1++;
		u32 same = 0;
		for (u32 k = 0; k < n; k++) same += s.ring[k] == s.ring[i];
		if (same > most) { most = same; why = s.ring[i]; }
	}
	return at1 * 4 >= n ? why : NULL;
}

bool gxHiCapMem()
{
	const bool ok = memMakeRoom(HICAP_MIN_FREE, HICAP_MIN_LARGEST);
	s_capTell = !ok;
	u32 fr, big;
	memFreeInfo(&fr, &big);
	harness_profile_emitf("hires cap mem free=%u largest=%u ok=%d", (unsigned)fr, (unsigned)big, (int)ok);
	return ok;
}

void gxHiCapMissed()
{
	if (s_capTell && !s_capTold) { s_tell = "Not enough memory for Double in this scene.\nIt is drawn at normal resolution."; s_capTold = true; }
	s_capTell = false;
}

u32 gxHiRoom() { return g_gxHiMode && s_doubled < 60 ? HIRES_BUFFERS : 0; }
bool gxHiRefused() { return g_gxHiMode && s_mem < 0; }
bool gxHiEnlarged() { return s_layout[0] || s_layout[1]; }
bool gxHiEnlarged(int slot) { return s_layout[slot] != 0; }

const char *gxHiRefusedNow()
{
	const char *const note = g_gxHiMode ? s_tell : NULL;
	s_tell = NULL;
	return note;
}

void gxHiReset()
{
	s_mem = 0;
	s_doubled = 0;
	memset(&g_gxHiStat, 0, sizeof(g_gxHiStat));
	s_tell = NULL;
	s_capTell = false;
	s_told = s_capTold = false;
}
