// driver.h - reads a register log (spulog format, README.md) and runs one sound engine over it.
// An engine is a set of functions the including .cpp file defines; every engine renders one stereo
// sample per 1024 cycles of the 33.51 MHz clock (32728 Hz: "32768 Hz" in GBATEK's round numbers).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

// the memory the channels read, as logged: main RAM and the ARM7's WRAM
static u8 g_main[0x400000], g_wram[0x10000], g_none[64];
static inline u8 *memAt(u32 a)
{
	if ((a >> 24) == 2) return g_main + (a & 0x3FFFFF);
	if ((a >> 24) == 3) return g_wram + (a & 0xFFFF);
	return g_none + (a & 31);
}

struct Rec { char kind; u64 t; u32 a, b, c, d, e, f; std::vector<u8> data; };
static std::vector<Rec> g_log;
static bool loadLog(const char *path)
{
	FILE *f = fopen(path, "rb"); if (!f) { perror(path); return false; }
	fseek(f, 0, SEEK_END); std::vector<u8> d(ftell(f)); rewind(f);
	if (fread(d.data(), 1, d.size(), f) != d.size()) return false;
	fclose(f);
	size_t i = 0;
	auto g = [&](int n) { u64 v = 0; for (int k = 0; k < n; k++) v |= (u64)d[i + k] << 8 * k; i += n; return v; };
	while (i + 9 <= d.size())
	{
		Rec r = {}; r.kind = d[i++]; r.t = g(8);
		size_t left = d.size() - i;
		switch (r.kind)
		{
		case 'W': if (left < 7) return true; r.a = g(2); r.b = g(1); r.c = g(4); break;                 // address, size, value
		case 'M': if (left < 6) return true; r.a = g(4); r.b = g(2); if (left < 6 + r.b) return true;
			r.data.assign(d.begin() + i, d.begin() + i + r.b); i += r.b; break;
		case 'F': if (left < 4) return true; r.a = g(4); break;                                         // host microseconds
		case 'R': if (left < 0x122) return true; r.data.assign(d.begin() + i, d.begin() + i + 0x120); i += 0x120; r.a = g(2); break;
		case 'S': if (left < 17) return true; r.a = g(1); r.b = g(4); r.c = g(4); r.d = g(2); r.e = g(4); r.f = g(2); break;
		default: fprintf(stderr, "%s: bad record at %zu\n", path, i); return false;
		}
		g_log.push_back(std::move(r));
	}
	return true;
}

static const u64 TICKS = 2048;     // log time per output sample

struct Wav { std::vector<s16> s; int rate;
	void put(s16 l, s16 r) { s.push_back(l); s.push_back(r); }
	bool save(const char *path) {
		FILE *f = fopen(path, "wb"); if (!f) { perror(path); return false; }
		u32 n = s.size() * 2, h[11] = { 0x46464952, 36 + n, 0x45564157, 0x20746d66, 16, 0x20001, (u32)rate, (u32)rate * 4, 0x100004, 0x61746164, n };
		fwrite(h, 4, 11, f); fwrite(s.data(), 2, s.size(), f); fclose(f); return true; } };

// --- the engine
static int g_solo = -1;                              // only this channel is audible
static void engReset();
static void engWrite(u32 addr, int size, u32 val);   // addr = 0x400..0x51F
static void engPlaying(int ch, s32 pos, u32 frac, s32 val, int index, u16 lfsr);   // a channel (16, 17: capture unit) a savestate had running
static void engMix(s16 out[2]);                      // the next sample

// All writes at time t act on the first sample after t.
static void runLog(Wav &w)
{
	engReset();
	u64 next = 0; bool first = true;
	for (const Rec &r : g_log)
	{
		if (first) { next = (r.t / TICKS + 1) * TICKS; first = false; }
		if (r.kind == 'R') { next = (r.t / TICKS + 1) * TICKS; w.s.clear(); engReset(); }   // savestate: the timeline starts here
		while (next <= r.t) { s16 o[2]; engMix(o); w.put(o[0], o[1]); next += TICKS; }
		if (r.kind == 'M') memcpy(memAt(r.a), r.data.data(), r.data.size());
		else if (r.kind == 'W') engWrite(r.a, r.b, r.c);
		else if (r.kind == 'S') engPlaying(r.a, (s32)r.b, r.c, (s16)r.d, (s32)r.e, (u16)r.f);
		else if (r.kind == 'R')
			for (int i = 0; i < 0x120; i++)
			{
				u8 v = r.data[i];
				if (i < 0x100 && (i & 15) == 3) v &= 0x7F;          // the 'S' records start them
				if (i == 0x109 || i == 0x108) continue;             // captures last, they need their registers
				engWrite(0x400 + i, 1, v);
			}
		if (r.kind == 'R') { engWrite(0x508, 1, r.data[0x108]); engWrite(0x509, 1, r.data[0x109]); }
	}
}

static int engineMain(int argc, char **argv)
{
	if (argc < 3) { fprintf(stderr, "%s <log.bin> <out.wav> [channel]\n", argv[0]); return 1; }
	if (argc > 3) g_solo = atoi(argv[3]);
	if (!loadLog(argv[1])) return 1;
	Wav w; w.rate = 32728;
	runLog(w);
	return w.save(argv[2]) ? 0 : 1;
}
