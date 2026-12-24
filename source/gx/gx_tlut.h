/*
    gx_tlut.h - GX_LoadTlut that reads only the TLUT.

    libogc's GX_LoadTlut ignores the entry count given to GX_InitTlutObj: the length of the copy from
    main memory is the TMEM region's, 256 entries (512 bytes) for each default name. A 16-entry TLUT is
    32 bytes, so every load read 480 bytes of whatever lies behind it, and past the end of MEM1 when the
    heap had put it there: Dolphin then drops the whole load and the texture is drawn with the palette
    TMEM still holds (NSMB: Mario's cap black, in some builds and not in others).
    Use gxLoadTlut for every TLUT. -DGX_MUTATE_TLUTLEN: libogc's length.
*/
#ifndef GX_TLUT_H
#define GX_TLUT_H

#include <gccore.h>

void gxLoadTlut(GXTlutObj *obj, u32 name);

#endif
