#include "gx_tlut.h"

void gxLoadTlut(GXTlutObj *obj, u32 name)
{
#ifndef GX_MUTATE_TLUTLEN
	static GXTlutRegionCallback s_region;   // GX_Init's
	if (!s_region) {
		s_region = GX_SetTlutRegionCallback(NULL);
		GX_SetTlutRegionCallback(s_region);
	}
	// GX_InitTlutRegion: val[0] = the load command, bits 10-20 the length in 16-entry (32-byte) steps.
	// GX_InitTlutObj: val[2] = the entries in the high half.
	GXTlutRegion *const r = s_region(name);
	const u32 steps = ((obj->val[2] >> 16) + 15) >> 4;
	r->val[0] = (r->val[0] & ~(0x7FFu << 10)) | (steps << 10);
#endif
	GX_LoadTlut(obj, name);
}
