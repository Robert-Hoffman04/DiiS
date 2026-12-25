// The DS save chip (source/mc.cpp) without a console: which chip an unlisted game gets, the answer to READ-ID, files
// of other emulators, and when the file is written. Files go to the folder given as argument.
#include "mc.cpp"
#include "readwrite.h"

static int g_bad;
static std::string g_dir;
static u8 g_rom[512];
static void ok(bool c, const char *what) { printf("  %-62s %s\n", what, c ? "ok" : "FAILED"); g_bad += !c; }

static u8 cmd(BackupDevice &b, const char *send, int n, int more = 0)   // n bytes, then `more` zeros; returns the last answer
{
	u8 v = 0;
	for (int i = 0; i < n; i++) v = b.data_command((u8)send[i], ARMCPU_ARM7);
	for (int i = 0; i < more; i++) v = b.data_command(0, ARMCPU_ARM7);
	b.reset_command();
	return v;
}
static u32 readId(BackupDevice &b)
{
	u32 v = 0;
	b.data_command(0x9F, 0);
	for (int i = 0; i < 3; i++) v = v << 8 | b.data_command(0, 0);
	b.reset_command();
	return v;
}
static std::string file(const char *n) { return g_dir + "/" + n; }
static void put(const char *n, const std::vector<u8> &d) { FILE *f = fopen(file(n).c_str(), "wb"); fwrite(&d[0], 1, d.size(), f); fclose(f); }
static long size(const char *n) { struct stat st; return stat(file(n).c_str(), &st) ? -1 : st.st_size; }
static void clean() { const char *n[] = { "g.dsv", "g.sav", "g.dsv.bak", "g.dsv.chk", "g.dsv.bad" }; for (int i = 0; i < 5; i++) remove(file(n[i]).c_str()); }
static void game(const char *code) { memcpy(g_rom + 12, code, 4); }
static void start(BackupDevice &b, const char *code) { game(code); b.load_rom(file("g.dsv").c_str()); }

// First read of an unlisted game: `addr` address bytes and `len` of data; then a byte is written to 0x31 and read back.
static bool detects(int addr, int len, bool id)
{
	clean();
	BackupDevice b;
	start(b, "ZZZZ");
	if (id) readId(b);
	cmd(b, "\x03", 1, addr + len);
	cmd(b, "\x06", 1);
	std::string w("\x02", 1);
	w += std::string(addr - 1, 0) + "\x31";
	cmd(b, (w + "\x5A").c_str(), w.size() + 1);
	w[0] = 3;
	if (cmd(b, w.c_str(), w.size(), 1) != 0x5A) return false;
	b.close_rom();
	BackupDevice c;
	start(c, "ZZZZ");
	return cmd(c, w.c_str(), w.size(), 1) == 0x5A;
}

int main(int argc, char **argv)
{
	g_dir = argv[1];
	MMU.CART_ROM = g_rom;
	FILE *quiet = freopen((g_dir + "/chip.log").c_str(), "w", stderr);
	(void)quiet;
	ok(detects(1, 1, false), "unlisted game, 1 address byte, reads 1");
	ok(detects(2, 1, false) && detects(2, 4, false) && detects(2, 16, false) && detects(2, 256, false), "2 address bytes, reads 1, 4, 16, 256");
	ok(detects(3, 1, false) && detects(3, 4, false) && detects(3, 256, false), "3 address bytes, reads 1, 4, 256");
	ok(detects(2, 6, false) && detects(2, 510, false), "2 address bytes, 8 or 512 in all (was: no address)");
	ok(detects(3, 2, true) && detects(3, 5, true) && detects(3, 6, true) && detects(3, 512, true), "flash game that reads the ID: 3 whatever it reads");
	{
		clean(); BackupDevice b;
		start(b, "AMCE"); ok(readId(b) == 0x204012, "READ-ID, 256 KB flash (Mario Kart DS)");
		clean(); BackupDevice c;
		start(c, "ASME"); ok(readId(c) == 0xFFFFFF, "READ-ID, 8 KB EEPROM (Super Mario 64 DS)");
		clean(); BackupDevice d;
		start(d, "AZEE"); ok(readId(d) == 0x204013, "READ-ID, 512 KB flash (Phantom Hourglass)");
	}
	std::vector<u8> d(65536);
	for (size_t i = 0; i < d.size(); i++) d[i] = i * 7 + (i >> 8);
	{
		std::vector<u8> e(d);
		e.resize(524288, 0xFF);
		clean(); put("g.sav", e);
		BackupDevice b;
		start(b, "ASME");
		ok(cmd(b, "\x03\x01\x23", 3, 1) == d[0x123] && size("g.dsv.bad") < 0, "raw .sav of 512 KB from a flash card, 8 KB chip");
		clean(); d.resize(262144 + 16, 0x11); put("g.sav", d);
		BackupDevice c;
		start(c, "AMCE");
		ok(cmd(c, "\x03\x00\x01\x00", 4, 1) == d[256] && size("g.dsv.bad") < 0, "raw .sav with 16 bytes more than the chip loads");
	}
	{
		clean(); d.resize(262144); put("g.sav", d);
		BackupDevice b;
		start(b, "AMCE");
		FILE *f = fopen(file("g.dsv").c_str(), "rb");
		std::vector<u8> g(262144 + 122);
		const bool full = f && fread(&g[0], 1, g.size(), f) == g.size() && !memcmp(&g[0], &d[0], d.size());
		if (f) fclose(f);
		ok(full && !memcmp(&g[g.size() - 16], "|-DESMUME SAVE-|", 16) && g[g.size() - 28] == 3, "raw .sav becomes a .dsv with DeSmuME's footer");
		// 60 pages, two frames apart: one file, written soon after the last page; the old one is the backup.
		int writes = 0;
		long long t = 0;
		int at = -1, pages = 60;
		for (int fr = 0; fr < 300; fr++) {
			if (fr < pages * 2 && !(fr & 1)) { cmd(b, "\x06", 1); char w[6] = { 0x0A, 0, (char)(fr / 2), 0, 0x77, 0 }; cmd(b, w, 5, 255); }
			const bool saving = b.frame();
			struct stat st;
			stat(file("g.dsv").c_str(), &st);
			const long long n = st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
			if (n != t) { if (t) { writes++; at = fr; } t = n; }
			if (fr < pages * 2 && !saving) writes = 100;
			if (fr > pages * 2 + 40 && saving) writes = 200;
		}
		printf("    60 pages: %d write, %d frames after the last page\n", writes, at - (pages * 2 - 2));
		ok(writes == 1 && at < pages * 2 + 20 && size("g.dsv.bak") == 262144 + 122, "one save, one write");
	}
	printf("%s\n", g_bad ? "FAILED" : "passed");
	return g_bad != 0;
}
