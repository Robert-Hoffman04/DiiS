// Stand-ins for the few things melonDS's SPU.cpp takes from the rest of melonDS (driver: ../melon.cpp).
#pragma once
#include <cstdint>
#include <cstdlib>
#include <array>
#include <vector>
#include <cmath>
#include <algorithm>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
namespace melonDS
{
template<typename T, size_t A, size_t B> using array2d = std::array<std::array<T, B>, A>;
struct Savestate { void Section(const char *) {} void Var8(u8 *) {} void Var16(u16 *) {} void Var32(u32 *) {} void Bool32(bool *) {} void VarArray(void *, u32) {} };
namespace Platform
{
enum LogLevel { Debug, Info, Warn, Error };
struct Mutex;
inline void Log(LogLevel, const char *, ...) {}
inline Mutex *Mutex_Create() { return nullptr; }
inline void Mutex_Free(Mutex *) {}
inline void Mutex_Lock(Mutex *) {}
inline void Mutex_Unlock(Mutex *) {}
}
enum { Event_SPU };
#define MakeEventThunk(a, b) 0
struct NDS
{
	int ConsoleType = 0;
	struct { void Advance(u32) {} } Mic;
	u32 ARM7Read32(u32 a);
	void ARM7Write32(u32 a, u32 v);
	template<typename... A> void RegisterEventFuncs(int, void *, std::initializer_list<int>) {}
	void UnregisterEventFuncs(int) {}
	void ScheduleEvent(int, bool, int, int, int) {}
};
struct DSi : NDS { struct { void SampleClock(s16 *) {} } I2S; };
}
