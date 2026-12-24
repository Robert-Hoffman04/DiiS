/*  Copyright (C) 2026 DiiS team

    This file is part of DiiS

    DiiS is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DiiS is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DiiS; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

// Records what the audio DMA plays, for the autotest: every 0.5 ms the bytes it has just read are
// read again from RAM past the CPU cache. tools/spu-ref/dma.py reads the files.
// audRecBlock() costs a load and a branch while nothing is recorded; without -DDIIS_AUTO_PLAYLIST
// there is nothing.

#ifndef AUD_REC_H
#define AUD_REC_H

#include "types.h"

#ifdef DIIS_AUTO_PLAYLIST
void audRecBegin(u32 seconds);            // from now on, that much of it
void audRecEnd(const char *dir);          // stop; writes audio.raw (s16 big-endian stereo, 48 kHz), audio.blk
                                          // (a Block each) and audio.sum (what each line should have been)
void audRecBlock(const void *starts, u32 bytes);   // DMA interrupt: this block starts, the one before is over
#else
static inline void audRecBlock(const void *, u32) {}
#endif

#endif
