// The emulator's side of test.py: runs cheat_ar.cpp on programs from stdin, or prints what lib_cheats.cpp reads.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "cheat_ar.h"
#include "library/library.h"
#include "library/lib_cheats.h"

static const uint32_t BASE = 0x02000000, SIZE = 4096;
static uint8_t mem[SIZE];
uint32_t arRead(uint32_t a, int size)
{
	if (a - BASE >= SIZE) return 0;
	uint32_t v = 0;
	for (int i = 0; i < size; i++) v |= (uint32_t)mem[a - BASE + i] << (i * 8);
	return v;
}
void arWrite(uint32_t a, uint32_t v, int size)
{
	if (a - BASE >= SIZE) return;
	for (int i = 0; i < size; i++) mem[a - BASE + i] = v >> (i * 8);
}

static void dump(const LibCheats &l)
{
	printf("game %s dat=%d other=%d\n", l.gameId.c_str(), l.sawDat, l.otherVersion);
	for (size_t i = 0; i < l.items.size(); i++) {
		std::vector<uint32_t> w;
		l.code(i, w);
		printf("%d|%s|%s|", l.items[i].flags, l.name(i), l.note(i));
		for (uint32_t x : w) printf("%08X", x);
		printf("|%d\n", l.items[i].badLine);
	}
}

int main(int c, char **v)
{
	if (c > 1 && !strcmp(v[1], "ar")) {          // "<frames> <words> w w w .." per line -> result, memory, code
		int frames, n;
		while (scanf("%d %d", &frames, &n) == 2) {
			ArCode code;
			for (int i = 0; i < n; i++) { unsigned x; if (scanf("%x", &x) != 1) return 1; code.w.push_back(x); }
			for (uint32_t i = 0; i < SIZE; i++) mem[i] = i * 7 ^ i >> 5;
			int r = 0;
			for (int f = 0; f < frames; f++) r = arRun(code);
			printf("%d ", r);
			for (uint8_t b : mem) printf("%02x", b);
			for (uint32_t w : code.w) printf(" %x", w);
			printf("\n");
		}
		return 0;
	}
	// list <root> <rom> [+index | -index | off]..: read, switch, save, print; the next call reads it back
	if (c < 4) return 1;
	libInit((std::string(v[2]) + "/DiiS").c_str(), "");
	LibRomInfo info;
	if (!libProbeRom(v[3], info)) return 1;
	const std::string dir = libEnsureGameDir(info);
	LibCheats l;
	l.load(info, v[3], dir.c_str());
	for (int i = 4; i < c; i++) {
		if (!strcmp(v[i], "off")) l.allOff();
		else printf("set %s: %d\n", v[i], l.set(atoi(v[i] + 1), *v[i] == '+'));
	}
	if (c > 4 && !l.save(dir.c_str())) return 1;
	printf("dir %s kept=%d\n", dir.c_str(), LibCheats::countKept(dir.c_str()));
	dump(l);
	return 0;
}
