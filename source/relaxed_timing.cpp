/****************************************************************************
 * DiiS - relaxed_timing.cpp   (see relaxed_timing.h)
 ***************************************************************************/
#include "relaxed_timing.h"
#ifdef DIIS_JIT
#include "jit/jit_trace.h"   // JIT_ARM9_QUOTA_CAP
#else
#define JIT_ARM9_QUOTA_CAP 512
#endif

static s32 s_quota = RT_ARM9_QUOTA;
static u32 s_request = DIIS_RELAXED;

u32 g_rtFlags = 0;
s32 g_rtArm9QuotaCap = JIT_ARM9_QUOTA_CAP;
u32 g_rtGePending = 0;

void rtRequest(u32 flags) { s_request = flags & RT_ALL; }

// The quota's seed is a signed 16-bit immediate compare (jit_trace.h), so keep well below 32704.
void rtSetQuota(s32 cycles) { s_quota = cycles < 64 ? 64 : cycles > 8192 ? 8192 : cycles; }

void rtApplyPending()
{
	g_rtFlags = s_request;
	g_rtArm9QuotaCap = (g_rtFlags & RT_QUOTA) ? s_quota : JIT_ARM9_QUOTA_CAP;
}
