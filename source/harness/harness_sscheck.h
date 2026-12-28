/*
    harness_sscheck.h - in-memory savestate round-trip check.

    PKT_CTRL "sscheck <frame>" arms a one-shot check at device frame <frame>
    (the same DSExec() counter capture_frame @N uses; 0 / omitted = next
    frame). At that frame, between two emulated frames:

        save A (uncompressed, in memory) -> load A -> save B, B compared to A

    B is never stored: it is streamed through a comparing EMUFILE against A,
    so the peak is A plus savestate_load()'s own copy. Nothing touches the SD
    card (files written within one Dolphin session can come back truncated).
    One PKT_PROFILE line reports the result:

        sscheck ok frame=N bytes=<len> hash=<crc32 of A>
        sscheck FAIL frame=N bytes=<lenA>/<lenB> ndiff=<n> first=<chunk>[.<field>]+<off>

    plus up to 8 "sscheck diff ..." lines (one per differing run, A/B bytes)
    on FAIL, and a HARNESS_EXPECT failure so capture.py's summary counts it.
    The emulator then continues from the reloaded state A. Frames after the
    check are not guaranteed to match a run without it (open-items §G.48:
    DS save->reload is not frame-exact), so do not combine it with a frame-
    hash comparison past <frame>.

    PKT_CTRL "sscheck <frame> <n> [times]" is the replay check, which also finds state
    that no chunk holds: n frames run from A, checksums of the state after them
    are kept, A is loaded and the same n frames run again. "ssreplay start
    frame=N pc7=<ARM7's PC>", then "ssreplay ok" or "ssreplay FAIL" with the
    4 KB blocks that differ, named as above.

    Real bodies under DIIS_HARNESS && HARNESS_SSCHECK, static-inline no-ops
    otherwise.
*/
#ifndef HARNESS_SSCHECK_H
#define HARNESS_SSCHECK_H

#include <gctypes.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(DIIS_HARNESS) && defined(HARNESS_SSCHECK)

// "sscheck" command argument string (text after the keyword).
void harness_sscheck_cmd(const char *args);

// Called once per emulated frame from the end of DSExec().
void harness_sscheck_tick(u32 frame);

#else

static inline void harness_sscheck_cmd(const char *a) { (void)a; }
static inline void harness_sscheck_tick(u32 f) { (void)f; }

#endif

#ifdef __cplusplus
}
#endif

#endif // HARNESS_SSCHECK_H
