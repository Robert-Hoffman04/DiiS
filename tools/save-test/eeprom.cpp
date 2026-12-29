// The GBA EEPROM save file (source/gba_backup.cpp) without a console: the order of its bytes, saves of DiiS up to v0.1.5
// (each 8-byte record back to front) converted once and never lost, saves of other emulators read as they are.
// Files go to the folder given as argument. With three more, real ones: <old DiiS .sav> <mGBA .sav> <ROM> (Minish Cap).
#include "gba_backup.cpp"
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <string>
#include <vector>

typedef std::vector<u8> Bytes;
static int g_bad;
static std::string g_dir;
static Bytes g_rom;
static void ok(bool c, const char *what) { printf("  %-78s %s\n", what, c ? "ok" : "FAILED"); g_bad += !c; }
u32 gbaRomSize() { return g_rom.size(); }
u8 *gbaRomHeader() { return &g_rom[0]; }
bool gbaRomRead(u32 at, u8 *to, u32 n) { if (at + n > g_rom.size()) return false; memcpy(to, &g_rom[at], n); return true; }
static std::string file(const char *n) { return g_dir + "/" + n; }
static void put(const char *n, const Bytes &d) { FILE *f = fopen(file(n).c_str(), "wb"); if (d.size()) fwrite(&d[0], 1, d.size(), f); fclose(f); }
static Bytes get(const std::string &n)
{
	Bytes d;
	if (FILE *f = fopen(n.c_str(), "rb")) { int c; while ((c = fgetc(f)) != EOF) d.push_back(c); fclose(f); }
	return d;
}
static void clean()
{
	static const char *const n[] = { "save.sav", "save.sav.bak", "save.sav.chk", "save.eeprom.sav", "save.eeprom.sav.bak", "save.eeprom.sav.chk" };
	for (int i = 0; i < 6; i++) unlink(file(n[i]).c_str());
}
static void bits(u16 *&p, u32 v, int n) { while (n--) *p++ = v >> n & 1; }
static void start() { gbaBackupInit(gbaBackupScan(&g_rom[0], g_rom.size(), GBA_BACKUP_IDS)); gbaBackupLoadFile(file("save.sav").c_str()); }
static int addrBits(u32 size) { return size == 512 ? 6 : 14; }
// The game's side, as its library does it: a record's last byte goes over the bus first.
static Bytes gameReads(u32 size)
{
	Bytes d(size);
	for (u32 r = 0; r < size / 8; r++) {
		u16 c[17], a[68], *p = c;
		bits(p, 3, 2); bits(p, r, addrBits(size)); bits(p, 0, 1);
		gbaEepromCommandWrite(c, p - c);
		gbaEepromCommandRead(a, 68);
		for (int i = 0; i < 64; i++) d[r * 8 + 7 - i / 8] = d[r * 8 + 7 - i / 8] << 1 | a[4 + i];
	}
	return d;
}
static void gameWrites(const Bytes &d)
{
	for (u32 r = 0; r < d.size() / 8; r++) {
		u16 c[81], *p = c;
		bits(p, 2, 2); bits(p, r, addrBits(d.size()));
		for (int i = 0; i < 8; i++) bits(p, d[r * 8 + 7 - i], 8);
		bits(p, 0, 1);
		gbaEepromCommandWrite(c, p - c);
	}
}
static Bytes turned(Bytes d) { reverseRecords(&d[0], d.size()); return d; }
static void oldSave(const Bytes &d, int times)   // as DiiS up to v0.1.5 wrote it (from the second time on with .bak and .chk)
{
	SafeSave s;
	s.begin(file("save.sav").c_str());
	for (int i = times; i-- > 0;) { Bytes v(d); v[100] += i; const SafePart p = { &v[0], (unsigned)v.size() }; s.writeAll(&p, 1); }
}

int main(int argc, char **argv)
{
	g_dir = argv[1];
	g_rom.assign(0x40000, 0);
	for (u32 i = 0x1000; i < g_rom.size(); i++) g_rom[i] = (i * 2654435761u) >> 23;
	memcpy(&g_rom[0x200], "EEPROM_V124", 11);
	memcpy(&g_rom[0x400], "AGBSOMETHING:A GAME WITH A NAME:", 32);
	for (u32 size = 512; size <= 8192; size *= 16) {
		printf(" %u bytes\n", size);
		Bytes a(size), b(size);
		for (u32 i = 0; i < size; i++) { a[i] = i * 13 + (i >> 8); b[i] = i * 7 + 3; }
		memcpy(&a[0], &g_rom[0x400], 32);
		Bytes plain(a);   // nothing in it that the ROM has
		memset(&plain[0], 0x11, 32);

		clean(); start(); gameWrites(a); gbaBackupClose();
		ok(get(file("save.eeprom.sav")) == turned(a) && get(file("save.sav")).empty(), "a new save: the order of the bus, as mGBA writes it");
		start(); ok(gameReads(size) == a, "it is read back"); gbaBackupClose();

		for (int times = 1; times <= 2; times++) for (int k = 0; k < 2; k++) {
			const Bytes &d = k ? plain : a;
			clean(); oldSave(d, times); start();
			const bool read = gameReads(size) == d;
			gbaBackupClose();
			ok(read && get(file("save.eeprom.sav")) == turned(d) && get(file("save.sav")) == d,
			   times == 1 ? (k ? "old save without .chk, no signature: converted, old one kept" : "old save without .chk: converted, old one kept")
			              : (k ? "old save with .chk, no signature: converted, old one kept" : "old save with .chk: converted, old one kept"));
		}
		start(); gameWrites(b); gbaBackupClose();
		start(); ok(gameReads(size) == b && get(file("save.sav")) == plain, "not converted again: the game's later save counts"); gbaBackupClose();
		clean(); oldSave(a, 2); put("save.eeprom.sav", Bytes()); start();
		ok(gameReads(size) == a, "power cut while converting (new file empty): converted at the next start"); gbaBackupClose();
		clean(); oldSave(a, 2); mkdir(file("save.eeprom.sav").c_str(), 0777); start();
		ok(gameReads(size) == a && s_dirty && get(file("save.sav")) == a, "the card refuses the new file: the game has its save, to be written later");
		rmdir(file("save.eeprom.sav").c_str());
		for (int i = 0; i < 400; i++) gbaBackupFlushIfDirty();
		ok(get(file("save.eeprom.sav")) == turned(a), "  and it is"); gbaBackupClose();
		{   // cut in the middle of the old version's last write: its backup counts
			clean(); oldSave(a, 2);
			Bytes chk = get(file("save.sav.chk")), half(a);
			for (u32 i = size / 2; i < size; i++) half[i] = 0;
			unsigned *w = (unsigned *)&chk[0];
			w[1] = 1; w[127] = crc32(0, &chk[0], 508);
			struct stat st; stat(file("save.sav").c_str(), &st); w[6] = w[7] = st.st_mtime;
			put("save.sav", half); put("save.sav.chk", chk); start();
			Bytes v(a); v[100]++;
			ok(gameReads(size) == v, "old save cut while it was written: its backup is converted"); gbaBackupClose();
		}

		clean(); put("save.eeprom.sav", turned(a)); start();
		ok(gameReads(size) == a, "another emulator's save as save.eeprom.sav"); gbaBackupClose();
		clean(); put("save.eeprom.sav", turned(plain)); start();
		ok(gameReads(size) == plain, "  without a signature"); gbaBackupClose();
		clean(); put("save.sav", turned(a)); start();
		ok(gameReads(size) == a && get(file("save.eeprom.sav")) == turned(a), "another emulator's save as save.sav, known by the ROM's signature"); gbaBackupClose();
		clean(); oldSave(b, 2); put("save.sav", turned(a)); start();
		ok(gameReads(size) == a, "  over an old DiiS save with .chk"); gbaBackupClose();
	}
	if (argc > 4) {
		const Bytes ours = get(argv[2]), mgba = get(argv[3]);
		g_rom = get(argv[4]);
		printf(" real files: %u and %u bytes, ROM %u\n", (unsigned)ours.size(), (unsigned)mgba.size(), (unsigned)g_rom.size());
		for (int k = 0; k < 2; k++) {
			clean(); put("save.sav", k ? mgba : ours); start();
			ok(gameReads(8192) == (k ? turned(mgba) : ours), k ? "mGBA's save as save.sav, no .chk" : "DiiS v0.1.5's save, no .chk"); gbaBackupClose();
		}
		clean(); put("save.sav", ours); start(); gbaBackupClose();
		ok(get(file("save.eeprom.sav")) == turned(ours), "converted file");
		printf("  bytes that differ from mGBA's: ");
		const Bytes c = get(file("save.eeprom.sav"));
		int n = 0; for (size_t i = 0; i < c.size() && i < mgba.size(); i++) n += c[i] != mgba[i];
		printf("%d\n", n);
	}
	printf("%s\n", g_bad ? "FAILED" : "passed");
	return g_bad != 0;
}
