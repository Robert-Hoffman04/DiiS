// -DGX_TLUT_CHECK: CI texture / TLUT format ordering check (see gx_tlut_check.h).
#ifdef GX_TLUT_CHECK
#include <gccore.h>
#include "gx_tlut_check.h"
#include "../harness/harness.h"
#include "../harness/harness_profile.h"

extern "C" {
void __real_GX_LoadTlut(GXTlutObj *obj, u32 tlut_name);
void __real_GX_LoadTexObj(GXTexObj *obj, u8 mapid);
void __real_GX_Begin(u8 primitive, u8 vtxfmt, u16 vtxcnt);
void __wrap_GX_LoadTlut(GXTlutObj *obj, u32 tlut_name);
void __wrap_GX_LoadTexObj(GXTexObj *obj, u8 mapid);
void __wrap_GX_Begin(u8 primitive, u8 vtxfmt, u16 vtxcnt);
}

static const int kNames = 20;            // GX_TLUT0..15 + GX_BIGTLUT0..3
static bool s_nameLoaded[kNames];
static u8 s_nameFmt[kNames];             // format of the name's last GX_LoadTlut (GX_TL_*)
static s8 s_mapName[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };   // CI texmap's TLUT name, -1: not CI
static u8 s_mapFmt[8];                   // the format GX_LoadTexObj latched for it
static bool s_mapReported[8];            // this latch was already counted
static u32 s_ciLoads, s_tlutLoads, s_fmtSwitch, s_unloaded, s_stale, s_lastName = 0xFF, s_lastWhy;

void __wrap_GX_LoadTlut(GXTlutObj *obj, u32 tlut_name)
{
	__real_GX_LoadTlut(obj, tlut_name);
	++s_tlutLoads;
	if (tlut_name >= (u32)kNames) return;
	const u8 fmt = (u8)((obj->val[0] >> 10) & 3);   // GX_InitTlutObj: val[0] = fmt << 10
	if (s_nameLoaded[tlut_name] && s_nameFmt[tlut_name] != fmt) ++s_fmtSwitch;
	s_nameLoaded[tlut_name] = true;
	s_nameFmt[tlut_name] = fmt;
}

void __wrap_GX_LoadTexObj(GXTexObj *obj, u8 mapid)
{
	__real_GX_LoadTexObj(obj, mapid);
	if (mapid >= 8) return;
	s_mapReported[mapid] = false;
	const u32 f = GX_GetTexObjFmt(obj);
	if (f != GX_TF_CI4 && f != GX_TF_CI8 && f != GX_TF_CI14) { s_mapName[mapid] = -1; return; }
	++s_ciLoads;
	const u32 name = obj->val[6];   // GX_InitTexObjCI's tlut_name
	s_mapName[mapid] = (s8)(name < (u32)kNames ? name : -1);
	// GX_Init's TLUT regions start at format 0 (IA8)
	s_mapFmt[mapid] = (name < (u32)kNames && s_nameLoaded[name]) ? s_nameFmt[name] : GX_TL_IA8;
}

void __wrap_GX_Begin(u8 primitive, u8 vtxfmt, u16 vtxcnt)
{
	for (int m = 0; m < 8; ++m) {
		const int n = s_mapName[m];
		if (n < 0 || s_mapReported[m]) continue;
		if (!s_nameLoaded[n]) { ++s_unloaded; s_lastWhy = 1; }
		else if (s_mapFmt[m] != s_nameFmt[n]) { ++s_stale; s_lastWhy = 2; }
		else continue;
		s_mapReported[m] = true;
		s_lastName = (u32)n | ((u32)m << 8);
	}
	__real_GX_Begin(primitive, vtxfmt, vtxcnt);
}

void gxTlutCheckTick(void)
{
	static u32 s_tick;
	if (++s_tick % 60) return;
	harness_profile_emitf("tlutchk ci_texobj=%u tlut_loads=%u fmt_switch=%u unloaded=%u stale=%u last=map%u/tlut%u/%s",
		s_ciLoads, s_tlutLoads, s_fmtSwitch, s_unloaded, s_stale, (s_lastName >> 8) & 0xFF, s_lastName & 0xFF,
		s_lastWhy == 1 ? "unloaded" : s_lastWhy == 2 ? "stale" : "none");
}
#endif
