/****************************************************************************
 * DiiS - gx_race_check.h
 *
 * -DGX_RACE_CHECK (debug, in TESTDEFS): catches the CPU rewriting memory a
 * queued GX command still reads, whether or not a pixel changes. The Makefile
 * links GX_LoadTexObj / GX_LoadTlut / GX_CallDispList / GX_BeginDispList /
 * GX_EndDispList / GX_CopyTex / GX_InvalidateTexAll / GX_DrawDone through
 * --wrap wrappers. Every range a command reads (texels, TLUT entries, display
 * list bytes, and the textures a replayed list loads) is hashed when the
 * command is issued, tagged with the next fence token, and hashed again when
 * the emulation thread first waits for that token (gxFenceWait) or drains the
 * GPU: the GPU is modelled as infinitely slow, so the result does not depend
 * on timing. A changed hash is a write with no wait in front of it ("race").
 * "stale" counts a texture or TLUT loaded again with other contents and no
 * GX_InvalidateTexAll since its last load (TMEM keeps texels by address).
 * "tmem" is the same for every load of the session, waited for or not, and for
 * textures an EFB copy rewrote: it covers what draw_thread presents (the bound
 * copy buffers, TopScreen / BottomScreen / GbaTopScreen; "present" counts those
 * loads). -DDSP_MUTATE_NOINV (main.cpp Draw(), the engines' present copies)
 * leaves the invalidates out and must make it count.
 * "write" names the DCFlushRange (in files that include gx_fence.h) that
 * pushed such a change out while the range was still in use.
 * Ranges an EFB copy writes are left out (the FIFO orders those), so a CPU
 * write into a copy's destination is not caught.
 * "lag" counts reads of memory the CPU changed after the line's last
 * DCFlushRange / dcbf / dcbst ("never": none of the range's bad lines had one),
 * modelling a cache that writes nothing back by itself, at any emulator setting.
 * It knows the flushes of files that include this header (gx_fence.h does), and
 * takes what a DCInvalidateRange dropped for the GPU's own (an EFB copy's target).
 * Left over: a direct-colour bitmap BG binds a texture of which only the rows the
 * bands sample were written (gxDsBBakeDirectBitmapRows; LEGO Indiana Jones).
 * -DGE_MUTATE_NODCBST must make it count.
 * gxRaceCheckTick() emits a cumulative "gxrace" line every 60 frames; the
 * first hits give the range, its age in tokens and the LoadTexObj caller
 * (powerpc-eabi-addr2line -f -e diis.elf). Must read race=0 write=0 stale=0 tmem=0 lag=0.
 * Build without -DDSLZ_FRAMECRC, whose readback waits for the GPU every frame.
 ***************************************************************************/
#ifndef GX_RACE_CHECK_H
#define GX_RACE_CHECK_H

#include "../types.h"

#ifdef GX_RACE_CHECK
#include <gccore.h>
void gxRaceCheckFlush(void *p, u32 len, const char *file, int line);
#define DCFlushRange(p, len) gxRaceCheckFlush((p), (len), __FILE__, __LINE__)
void gxRaceCheckInval(void *p, u32 len);
#define DCInvalidateRange(p, len) gxRaceCheckInval((p), (len))
void gxRaceCheckTick(void);
void gxRaceCheckFence(u16 t);    // gxFenceIssue: everything issued since the last token is covered by t
void gxRaceCheckWaited(u16 t);   // gxFenceWait: everything up to t is done
// draw_thread, under vidmutex, for memory only it draws from and rewrites: it has slept until t (gxFenceWaitSleep).
void gxRaceCheckPresented(u16 t, const void *p, u32 len);
void gxRaceCheckRead(const void *p, u32 len);   // GX reads p[0 .. len) as vertex arrays (gxDs3dLaneDraw)
void gxRaceCheckStore(const void *line);        // behind a dcbst / dcbf written out by hand
void gxRaceCheckStored(const void *p, u32 len, char kind);   // "lag" of a range, now (gfx3d.cpp: the vertices at the flush)
void gxRaceCheckPresent(const void *top, const void *bottom);   // Draw(): the textures draw_thread binds now
#else
static inline void gxRaceCheckRead(const void *, u32) {}
static inline void gxRaceCheckStore(const void *) {}
static inline void gxRaceCheckStored(const void *, u32, char) {}
static inline void gxRaceCheckPresent(const void *, const void *) {}
static inline void gxRaceCheckTick(void) {}
static inline void gxRaceCheckFence(u16) {}
static inline void gxRaceCheckWaited(u16) {}
static inline void gxRaceCheckPresented(u16, const void *, u32) {}
#endif

#endif // GX_RACE_CHECK_H
