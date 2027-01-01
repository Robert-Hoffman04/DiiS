// The part of melonDS's Savestate that Wifi.cpp uses, over DiiS's EMUFILE.
#ifndef MW_SAVESTATE_H
#define MW_SAVESTATE_H

#include "../types.h"
#include "../emufile.h"
#include "../readwrite.h"

namespace melonDS
{
class Savestate
{
public:
    Savestate(EMUFILE* f, bool saving) : File(f), Saving(saving), Error(false) {}
    void Section(const char*) {}
    void VarArray(void* data, u32 len)
    {
        if (Error) return;
        if (Saving) File->fwrite(data, len);
        else { File->fread(data, len); if (File->fail()) Error = true; }
    }
    void Var8(u8* v) { VarArray(v, 1); }
    void Var16(u16* v) { u16 x = *v; if (Saving) { write16le(x, File); return; } if (Error) return; if (!read16le(&x, File)) { Error = true; return; } *v = x; }
    void Var32(u32* v) { u32 x = *v; if (Saving) { write32le(x, File); return; } if (Error) return; if (!read32le(&x, File)) { Error = true; return; } *v = x; }
    void Var64(u64* v) { u64 x = *v; if (Saving) { write64le(x, File); return; } if (Error) return; if (read64le(&x, File) != 1) { Error = true; return; } *v = x; }
    void Bool32(bool* v) { u32 x = *v ? 1 : 0; Var32(&x); if (!Saving) *v = x != 0; }

    EMUFILE* File;
    bool Saving;
    bool Error;
};
}
#endif
