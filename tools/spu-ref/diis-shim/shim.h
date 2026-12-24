// Stand-ins for what source/SPU.cpp takes from the rest of DiiS, so that it can be compiled and run on the PC.
#pragma once
#include "driver_types.h"
#define FORCEINLINE inline
struct EMUFILE;
static inline u16 T1ReadWord(const void *m, u32 o) { u16 v; memcpy(&v, (const u8 *)m + o, 2); return v; }
static inline u8  T1ReadByte(const void *m, u32 o) { return ((const u8 *)m)[o]; }
static inline u32 T1ReadLong(const void *m, u32 o) { u32 v; memcpy(&v, (const u8 *)m + o, 4); return v; }
static inline void T1WriteByte(void *m, u32 o, u8 v) { ((u8 *)m)[o] = v; }
static inline void T1WriteWord(void *m, u32 o, u16 v) { memcpy((u8 *)m + o, &v, 2); }
static inline void T1WriteLong(void *m, u32 o, u32 v) { memcpy((u8 *)m + o, &v, 4); }
#define BIT7(x) ((x) >> 7 & 1)
#define BIT15(x) ((x) >> 15 & 1)
#define BIT31(x) ((x) >> 31 & 1)
struct MmuShim { u8 *MMU_MEM[2][256]; u32 MMU_MASK[2][256]; u8 ARM7_REG[0x10000]; };
extern MmuShim MMU;
struct GameInfoShim { bool isGBA; }; extern GameInfoShim gameInfo;
extern u64 nds_timer;
static inline int read32le(u32 *, EMUFILE *) { return 1; }
static inline int read16le(u16 *, EMUFILE *) { return 1; }
static inline int read16le(s16 *, EMUFILE *) { return 1; }
static inline int read8le(u8 *, EMUFILE *) { return 1; }
static inline int read64le(u64 *, EMUFILE *) { return 1; }
static inline int read32le(int *, EMUFILE *) { return 1; }
static inline void write32le(u32, EMUFILE *) {}
static inline void write16le(u16, EMUFILE *) {}
static inline void write8le(u8, EMUFILE *) {}
static inline void write64le(u64, EMUFILE *) {}
static inline u64 double_to_u64(double d) { u64 v; memcpy(&v, &d, 8); return v; }
static inline double u64_to_double(u64 v) { double d; memcpy(&d, &v, 8); return d; }
#define _CPU_ISR_Disable(l) ((void)((l) = 0))
#define _CPU_ISR_Restore(l) ((void)(l))
static inline void gbaApuOutput(s16 *, u32) {}
#define RTD(x)
#define printf(...) ((void)0)
