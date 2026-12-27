/****************************************************************************
 * gx_stream_check.h - -DGX_STREAM_CHECK: is the GPU's command stream one a
 * real GPU accepts?
 *
 * At every fence (gxFenceIssue) the bytes written to the GX FIFO since the last
 * one are read back from its ring, display lists included, and parsed as the
 * command processor does. A real GPU stops for good on things Dolphin draws
 * without a word: "opcode" / "short" / "batchend" (a GX_Begin whose vertex count
 * or format does not match what followed), "invtx" (vertex parts XF expects /
 * CP sends), "texgens" / "colchans" (XF and BP counts), "order" / "indorder"
 * (a TEV stage reading a coordinate that is not made), "list", "copyrect",
 * and reads or copies outside memory. "posonly": a vertex of a position and
 * nothing else: no source calls it wrong, but the only one the emulator ever drew
 * was in the 3D frames Phantom Hourglass's opening hung on on a real Wii.
 *
 * gxStreamCheckTick(): the hits (six of each kind) and every 60 frames a
 * "gxstream" line with totals. Must read hits=0. maxbatch: bytes in one batch
 * (the FIFO has 256 KB).
 ***************************************************************************/
#ifndef GX_STREAM_CHECK_H
#define GX_STREAM_CHECK_H
#ifdef GX_STREAM_CHECK
void gxStreamCheckFence();
void gxStreamCheckTick();
#else
static inline void gxStreamCheckFence() {}
static inline void gxStreamCheckTick() {}
#endif
#endif
