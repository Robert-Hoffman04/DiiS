/****************************************************************************
 * DiiS - skip3d.cpp   (see skip3d.h)
 ***************************************************************************/
#include "skip3d.h"
#include <ogc/lwp_watchdog.h>
#ifdef DIIS_SKIP3D_STATS
#include "harness/harness.h"
#include "harness/harness_profile.h"
#endif

int g_skip3dMode = DIIS_SKIP3D;
static int s_request = DIIS_SKIP3D;
static float s_period = 1000000.0f / 59.8261f;
static Skip3dPace s_pace = { 0, 0, 0, 0, 0, 0, Skip3dPace::SOON, 1, false };
static u64 s_t0;
static u32 s_ticks3d;
static int s_drawn;
static bool s_shown;

#ifdef DIIS_SKIP3D_STATS
bool g_skip3dRedraw;
u32 g_skip3dToggle;
static u32 s_nHeld, s_nShown, s_nRel[SKIP3D_R_N], s_frame;
#endif

void skip3dRequest(int mode) { s_request = mode < SKIP3D_OFF || mode > SKIP3D_FORCE ? SKIP3D_OFF : mode; }

void skip3dSetPeriod(u32 us) { if (us) s_period = (float)us; }

void skip3dApplyPending()
{
#ifdef DIIS_SKIP3D_STATS
	if (g_skip3dToggle && (s_frame % g_skip3dToggle) == 0) s_request = s_request ? SKIP3D_OFF : SKIP3D_FORCE;
#endif
	if (g_skip3dMode == s_request) return;
	g_skip3dMode = s_request;
	s_pace.reset();
}

bool skip3dWanted() { return g_skip3dMode == SKIP3D_FORCE || (g_skip3dMode == SKIP3D_AUTO && s_pace.on); }

void skip3dFrameStart() { if (g_skip3dMode) s_t0 = gettime(); }

void skip3dPaused(u64 ticks) { if (s_t0) s_t0 += ticks; }

void skip3dFrameEnd(bool turbo)
{
#ifdef DIIS_SKIP3D_STATS
	if ((++s_frame % 60) == 0)
		harness_profile_emitf("skip3d frame=%u mode=%d on=%d avg=%u cost=%u held=%u shown=%u rel noswap=%u line=%u remap=%u state=%u layout=%u",
		                      (unsigned)s_frame, g_skip3dMode, (int)s_pace.on, (unsigned)s_pace.avg, (unsigned)(s_pace.drawn > 0 ? s_pace.draw / s_pace.drawn : 0), (unsigned)s_nHeld, (unsigned)s_nShown,
		                      (unsigned)s_nRel[0], (unsigned)s_nRel[1], (unsigned)s_nRel[2], (unsigned)s_nRel[3], (unsigned)s_nRel[4]);
#endif
	if (g_skip3dMode && turbo) s_pace.reset();   // frames not drawn on purpose say nothing about speed
	else if (g_skip3dMode && s_t0)
		s_pace.frame((float)ticks_to_microsecs(gettime() - s_t0), (float)ticks_to_microsecs(s_ticks3d), s_drawn, s_shown, s_period);
	s_t0 = 0;
	s_ticks3d = 0;
	s_drawn = 0;
	s_shown = false;
}

Skip3dTimer::Skip3dTimer() : t0(g_skip3dMode ? gettime() : 0), base(s_ticks3d) {}
Skip3dTimer::~Skip3dTimer() { if (t0) s_ticks3d = base + (u32)(gettime() - t0); }

void skip3dDrawn() { ++s_drawn; }

void skip3dHeld()
{
#ifdef DIIS_SKIP3D_STATS
	++s_nHeld;
#endif
}

void skip3dShown()
{
	s_shown = true;
#ifdef DIIS_SKIP3D_STATS
	++s_nShown;
	harness_profile_emitf("skip3d shown frame=%u", (unsigned)(s_frame + 1));
#endif
}

void skip3dReleased(int why)
{
#ifdef DIIS_SKIP3D_STATS
	++s_nRel[why];
#else
	(void)why;
#endif
}
