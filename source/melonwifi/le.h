/*  This file is part of DiiS (DeSmuMEWii), GPLv3, like the files beside it. */

// melonDS reads frames and the chip's memory with *(u16*)&bytes[i], which takes a little-endian host. The Wii is big-endian, so
// those accesses go through these types: they keep their bytes in little-endian order (as the DS's Wi-Fi memory and the 802.11
// frames have them), work at any alignment, and behave like the plain integer in expressions.
#ifndef MW_LE_H
#define MW_LE_H

#include "../types.h"

namespace melonDS
{
template<typename T, int N>
struct LE
{
    u8 b[N];

    operator T() const { T v = 0; for (int i = N - 1; i >= 0; i--) v = (T)((v << 8) | b[i]); return v; }
    LE& operator=(T v) { for (int i = 0; i < N; i++) { b[i] = (u8)(v & 0xFF); v = (T)(v >> 8); } return *this; }
    LE& operator=(const LE& o) { for (int i = 0; i < N; i++) b[i] = o.b[i]; return *this; }

    LE& operator|=(T x)  { return *this = (T)((T)*this | x); }
    LE& operator&=(T x)  { return *this = (T)((T)*this & x); }
    LE& operator^=(T x)  { return *this = (T)((T)*this ^ x); }
    LE& operator+=(T x)  { return *this = (T)((T)*this + x); }
    LE& operator-=(T x)  { return *this = (T)((T)*this - x); }
    LE& operator<<=(int x) { return *this = (T)((T)*this << x); }
    LE& operator>>=(int x) { return *this = (T)((T)*this >> x); }
    LE& operator++() { return *this = (T)((T)*this + 1); }
    LE& operator--() { return *this = (T)((T)*this - 1); }
    T operator++(int) { T o = *this; *this = (T)(o + 1); return o; }
    T operator--(int) { T o = *this; *this = (T)(o - 1); return o; }
};

typedef LE<u16, 2> le16;
typedef LE<u32, 4> le32;
typedef LE<u64, 8> le64;
}
#endif
