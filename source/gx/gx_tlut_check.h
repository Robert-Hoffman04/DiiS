/****************************************************************************
 * DiiS - gx_tlut_check.h
 *
 * -DGX_TLUT_CHECK (debug, in TESTDEFS): catches a colour-index texture drawn
 * with the wrong TLUT format. libogc's GX_LoadTexObj latches a CI texture's
 * TLUT format into the texmap's TEXTLUT register from its TLUT name's LAST
 * GX_LoadTlut (IA8 before any load), so a texobj loaded before its name's
 * TLUT, or a name reused with another format after the texobj load, samples
 * with the wrong palette format -- on hardware and in Dolphin alike (both
 * read the register at draw time). The Makefile links GX_LoadTlut,
 * GX_LoadTexObj and GX_Begin through --wrap wrappers that track, per texmap,
 * the latched name/format, and count every draw (GX_Begin) issued while a
 * bound CI texmap's latched format is not its name's last-loaded format
 * ("stale") or its name was never loaded ("unloaded"; once per latch).
 * gxTlutCheckTick() emits a cumulative "tlutchk" stat line every 60 frames.
 * A texmap bound but not sampled by the TEV counts too (over-reports only).
 ***************************************************************************/
#ifndef GX_TLUT_CHECK_H
#define GX_TLUT_CHECK_H

#ifdef GX_TLUT_CHECK
void gxTlutCheckTick(void);
#else
static inline void gxTlutCheckTick(void) {}
#endif

#endif // GX_TLUT_CHECK_H
