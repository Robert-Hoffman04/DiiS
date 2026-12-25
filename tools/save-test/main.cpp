// Power cuts while DiiS writes a file: source/safe_file.cpp and the real libfat (libdvm + FatFs, the version
// devkitPro ships) on a FAT image in memory. See build.sh.
//
// The card is modelled as sectors that are written one after the other: a sector is old or new, never half. Every
// scenario is run once and every sector write recorded; then, for every number of writes, a fresh "console" mounts
// what the card held at that point, loads the way the emulator does and must find the old or the new version.
// Its own writes are cut the same way. The FAT is checked at each cut: chains whole, of the file's length, not shared.
// "mixed": of the last write command (a card gets up to 64 sectors in one) any subset has arrived instead of the first ones.
#include "../../source/safe_file.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <time.h>
#include <vector>
extern "C" {
#include "fat_driver.h"
extern const DvmFsDriver g_vfatFsDriver;
}

typedef std::vector<unsigned char> Bytes;

//--- the card -----------------------------------------------------------------
struct Sector { unsigned char b[512]; };
static FILE *g_img;
static unsigned g_sectors;
typedef std::map<unsigned, Sector> Overlay;
struct Write { unsigned sector, command; Sector s; };
static Overlay g_disk;                 // what differs from the image
static std::vector<Write> g_log;
static unsigned g_command;

static bool rd(DvmDisc *, void *buf, sec_t s, sec_t n)
{
	for (unsigned i = 0; i < n; i++) {
		unsigned char *p = (unsigned char *)buf + i * 512;
		Overlay::iterator it = g_disk.find(s + i);
		if (it != g_disk.end()) { memcpy(p, it->second.b, 512); continue; }
		static std::map<unsigned, Sector> cache;
		std::map<unsigned, Sector>::iterator c = cache.find(s + i);
		if (c == cache.end()) {
			Sector t;
			fseek(g_img, (long)(s + i) * 512, SEEK_SET);
			if (fread(t.b, 512, 1, g_img) != 1) memset(t.b, 0, 512);
			c = cache.insert(std::make_pair(s + i, t)).first;
		}
		memcpy(p, c->second.b, 512);
	}
	return true;
}
static bool wr(DvmDisc *, const void *buf, sec_t s, sec_t n)
{
	g_command++;
	for (unsigned i = 0; i < n; i++) {
		Write w;
		w.sector = s + i;
		w.command = g_command;
		memcpy(w.s.b, (const unsigned char *)buf + i * 512, 512);
		g_log.push_back(w);
		g_disk[s + i] = w.s;
	}
	return true;
}
static void nop(DvmDisc *) {}
extern "C" void dvmDiscAddUser(DvmDisc *) {}
extern "C" void dvmDiscRemoveUser(DvmDisc *) {}

//--- the console: devoptab glue -----------------------------------------------
static time_t g_now = 1700000000;
extern "C" time_t t_time(time_t *p) { if (p) *p = g_now; return g_now; }
int t_open(const char *path, int flags, int mode = 0);
static devoptab_t g_dev;
static FatVolume g_vol;
static DvmDisc g_raw;
static DvmDisc *g_cache;
static struct _reent g_r;
static bool g_noFlush;                 // mutation: safe_file.cpp's flushes do nothing
static std::vector<void *> g_fd;

extern "C" const devoptab_t *GetDeviceOpTab(const char *) { return &g_dev; }

// Cache size and page size as in libfat's defaults on the Wii.
static void mount()
{
	static DvmDiscIface vt = { nop, rd, wr, nop };
	if (g_cache) { free(g_cache); g_cache = 0; }   // (its data leaks: a power cut writes nothing back)
	memset(&g_raw, 0, sizeof(g_raw));
	g_raw.vt = &vt;
	g_raw.features = FEATURE_MEDIUM_CANREAD | FEATURE_MEDIUM_CANWRITE;
	g_raw.sector_shift = 9;
	g_raw.num_sectors = g_sectors;
	g_raw.num_users = 9;
	g_cache = dvmDiscCacheCreate(&g_raw, 4, 64);
	memset(&g_vol, 0, sizeof(g_vol));
	g_dev = *g_vfatFsDriver.dotab_template;
	g_dev.deviceData = &g_vol;
	g_r.deviceData = &g_vol;
	for (size_t i = 0; i < g_fd.size(); i++) free(g_fd[i]);
	g_fd.clear();
	if (!g_vfatFsDriver.mount(&g_dev, g_cache, 0)) { printf("no mount\n"); exit(2); }
}
int t_open(const char *path, int flags, int mode)
{
	void *f = calloc(1, g_dev.structSize);
	if (g_dev.open_r(&g_r, f, path, flags, mode) < 0) { free(f); return -1; }
	g_fd.push_back(f);
	return g_fd.size() - 1;
}
ssize_t t_write(int fd, const void *p, size_t n) { return g_dev.write_r(&g_r, g_fd[fd], (const char *)p, n); }
ssize_t t_read(int fd, void *p, size_t n) { return g_dev.read_r(&g_r, g_fd[fd], (char *)p, n); }
int t_close(int fd) { return g_dev.close_r(&g_r, g_fd[fd]); }
int t_ftruncate(int fd, off_t n) { return g_dev.ftruncate_r(&g_r, g_fd[fd], n); }
int t_fsync(int fd) { return g_noFlush ? 0 : g_dev.fsync_r(&g_r, g_fd[fd]); }
int t_stat(const char *path, struct stat *st) { return g_dev.stat_r(&g_r, path, st); }
int t_unlink(const char *path) { return g_dev.unlink_r(&g_r, path); }
extern "C" int FAT_setAttr(const char *, unsigned);
int t_setAttr(const char *path, unsigned a) { return g_noFlush ? 0 : FAT_setAttr(path, a); }

static bool readFile(const char *path, Bytes &out)
{
	struct stat st;
	out.clear();
	if (t_stat(path, &st) != 0) return false;
	const int fd = t_open(path, O_RDONLY);
	if (fd < 0) return false;
	out.resize(st.st_size);
	const ssize_t n = out.empty() ? 0 : t_read(fd, &out[0], out.size());
	t_close(fd);
	if (n != (ssize_t)out.size()) out.assign(1, 0xEE);   // unreadable
	return true;
}
// As a program without safe_file.cpp does it.
static bool plainWrite(const char *path, const Bytes &b)
{
	const int fd = t_open(path, O_WRONLY | O_CREAT | O_TRUNC);
	if (fd < 0) return false;
	const bool ok = t_write(fd, &b[0], b.size()) == (ssize_t)b.size();
	return t_close(fd) == 0 && ok;
}

//--- FAT check ----------------------------------------------------------------
static unsigned le(const unsigned char *p, int n) { unsigned v = 0; while (n--) v = v << 8 | p[n]; return v; }
struct Fat { unsigned reserved, nfats, fatsz, spc, rootEnts, rootLba, dataLba, clusters, root; bool f32; };
static Fat g_fat;
static void readBpb()
{
	unsigned char b[512];
	rd(0, b, 0, 1);
	g_fat.spc = b[13]; g_fat.reserved = le(b + 14, 2); g_fat.nfats = b[16]; g_fat.rootEnts = le(b + 17, 2);
	g_fat.fatsz = le(b + 22, 2);
	g_fat.f32 = !g_fat.fatsz;
	if (g_fat.f32) { g_fat.fatsz = le(b + 36, 4); g_fat.root = le(b + 44, 4); }
	g_fat.rootLba = g_fat.reserved + g_fat.nfats * g_fat.fatsz;
	g_fat.dataLba = g_fat.rootLba + (g_fat.rootEnts * 32 + 511) / 512;
	g_sectors = le(b + 19, 2) ? le(b + 19, 2) : le(b + 32, 4);
	g_fat.clusters = (g_sectors - g_fat.dataLba) / g_fat.spc;
}
static unsigned fatEntry(unsigned c)
{
	unsigned char b[512];
	const unsigned w = g_fat.f32 ? 4 : 2;
	rd(0, b, g_fat.reserved + c * w / 512, 1);
	return le(b + c * w % 512, w) & 0x0FFFFFFF;
}
static bool chain(unsigned c, std::vector<unsigned> &out, std::set<unsigned> &used, std::string &err)
{
	const unsigned eoc = g_fat.f32 ? 0x0FFFFFF8 : 0xFFF8;
	while (c < eoc) {
		if (c < 2 || c >= g_fat.clusters + 2) { err = "free or bad cluster in a chain"; return false; }
		if (!used.insert(c).second) { err = "cluster in two files"; return false; }
		out.push_back(c);
		c = fatEntry(c);
	}
	return true;
}
static bool checkDir(unsigned cl, std::set<unsigned> &used, std::string &err)
{
	std::vector<unsigned> lba, ch;
	if (cl) {
		if (!chain(cl, ch, used, err)) return false;
		for (size_t i = 0; i < ch.size(); i++)
			for (unsigned k = 0; k < g_fat.spc; k++) lba.push_back(g_fat.dataLba + (ch[i] - 2) * g_fat.spc + k);
	} else for (unsigned k = 0; k < g_fat.rootEnts * 32 / 512; k++) lba.push_back(g_fat.rootLba + k);
	for (size_t i = 0; i < lba.size(); i++) {
		unsigned char b[512];
		rd(0, b, lba[i], 1);
		for (int e = 0; e < 512; e += 32) {
			const unsigned char *d = b + e;
			if (!d[0]) return true;
			if (d[0] == 0xE5 || d[11] == 0x0F || (d[11] & 8) || d[0] == '.') continue;
			const unsigned c = le(d + 20, 2) << 16 | le(d + 26, 2), size = le(d + 28, 4);
			if (d[11] & 0x10) { if (!checkDir(c, used, err)) return false; continue; }
			std::vector<unsigned> f;
			if (c && !chain(c, f, used, err)) { err += std::string(" (") + std::string((const char *)d, 11) + ")"; return false; }
			const unsigned bytes = g_fat.spc * 512;
			if (f.size() != (size + bytes - 1) / bytes) { err = "chain and size differ (" + std::string((const char *)d, 11) + ")"; return false; }
		}
	}
	return true;
}
static bool fatOk(std::string &err)
{
	std::set<unsigned> used;
	if (fatEntry(0) < 0xFFF0) { err = "the FAT's first entry is damaged"; return false; }
	return checkDir(g_fat.f32 ? g_fat.root : 0, used, err);
}

//--- scenarios ----------------------------------------------------------------
#define SAVE "sd:/DiiS/games/AMCE/save.dsv"
#define INI "sd:/DiiS/games/AMCE/game.ini"
#define BYST "sd:/DiiS/games/AMCE/state0.ds0"

static Bytes data(unsigned n, unsigned seed)
{
	Bytes b(n);
	for (unsigned i = 0; i < n; i++) { seed = seed * 1103515245 + 12345; b[i] = seed >> 16; }
	return b;
}
static bool saveAll(SafeSave &s, const Bytes &b)
{
	// In three pieces, as the .dsv is.
	const SafePart p[3] = { { &b[0], (unsigned)b.size() - 122 }, { 0, 0 }, { &b[b.size() - 122], 122 } };
	return s.writeAll(p, 3);
}

enum Kind { SAFESAVE, REPLACE, PLAIN };
struct Step { Bytes b; };
static unsigned long g_cuts, g_bad;
static unsigned g_maxBad = 3;

static bool load(Kind kind, const char *path, Bytes &b)
{
	if (kind == SAFESAVE) {
		SafeSave s;
		if (!s.begin(path)) { b.clear(); return false; }
	} else if (kind == REPLACE) {
		struct stat st;
		if (!sfStat(path, &st)) { b.clear(); return false; }
	}
	return readFile(path, b) && !b.empty();
}

// After the cut: what is there must be `a` or `b` (empty: no file), and once `done` >= the step's end it must be `b`.
static bool verify(Kind kind, const char *path, const Bytes &a, const Bytes &b, bool done, const Bytes &byst, std::string &err)
{
	if (kind != PLAIN && !fatOk(err)) return false;
	mount();
	Bytes got;
	load(kind, path, got);
	if (!(got == b || (!done && got == a))) {
		char t[128];
		snprintf(t, sizeof(t), "read %u bytes, neither the old (%u) nor the new version (%u)%s", (unsigned)got.size(), (unsigned)a.size(), (unsigned)b.size(), done ? ", after the end" : "");
		err = t;
		return false;
	}
	Bytes o;
	if (!readFile(BYST, o) || o != byst) { err = "another file changed"; return false; }
	return kind == PLAIN || fatOk(err);
}

static void fail(const char *name, unsigned long k, const char *how, const std::string &err)
{
	if (g_bad++ < g_maxBad) printf("    %s, %s after %lu sectors: %s\n", name, how, k, err.c_str());
}

// Runs saves v[1..] over v[0] (v[0] empty: no file yet; it is written in the old way, without .bak / .chk).
static bool scenario(const char *name, Kind kind, const std::vector<Bytes> &v, bool nested)
{
	const char *path = kind == REPLACE ? INI : SAVE;
	g_disk.clear();
	mount();
	const Bytes byst = data(70000, 99);
	if (!plainWrite(BYST, byst)) { printf("%s: setup failed\n", name); return false; }
	if (!v[0].empty() && !plainWrite(path, v[0])) { printf("%s: setup failed\n", name); return false; }
	mount();
	const unsigned long bad0 = g_bad, cuts0 = g_cuts;
	unsigned long writes = 0;
	SafeSave s;
	if (kind == SAFESAVE) s.begin(path);
	for (size_t i = 1; i < v.size(); i++) {
		g_now += 40;
		const Overlay base = g_disk;
		g_log.clear();
		const bool ok = kind == SAFESAVE ? saveAll(s, v[i]) : kind == REPLACE ? sfReplace(path, &v[i][0], v[i].size()) : plainWrite(path, v[i]);
		if (!ok) { g_bad++; printf("    %s: write %u failed\n", name, (unsigned)i); break; }
		const std::vector<Write> log = g_log;
		const Overlay end = g_disk;
		writes += log.size();
		const time_t now = g_now;
		Overlay at = base;
		std::string err;
		for (size_t k = 0; k <= log.size(); k++) {
			if (k) at[log[k - 1].sector] = log[k - 1].s;
			g_disk = at;
			g_log.clear();
			g_now = now + 1000;
			g_cuts++;
			if (!verify(kind, path, v[i - 1], v[i], k == log.size(), byst, err)) fail(name, k, "cut", err);
			else if (nested && !g_log.empty() && (g_log.size() < 40 || k % 97 == 0)) {   // the repair, cut as well
				const std::vector<Write> rep = g_log;
				Overlay r = at;
				for (size_t m = 0; m < rep.size(); m++) {
					r[rep[m].sector] = rep[m].s;
					g_disk = r;
					g_now = now + 90000;
					g_cuts++;
					if (!verify(kind, path, v[i - 1], v[i], false, byst, err)) { fail(name, k, "cut in the repair", err); break; }
				}
			}
			if (kind != PLAIN && k && (k == log.size() || log[k].command != log[k - 1].command)) {   // mixed
				size_t first = k;
				while (first && log[first - 1].command == log[k - 1].command) first--;
				for (int t = 0; k - first > 1 && t < 4; t++) {
					Overlay m = base;
					for (size_t q = 0; q < k; q++) if (q < first || (rand() & 1)) m[log[q].sector] = log[q].s;
					g_disk = m;
					g_now = now + 1000;
					g_cuts++;
					if (!verify(kind, path, v[i - 1], v[i], false, byst, err)) fail(name, k, "mixed", err);
				}
			}
		}
		// The console that was not cut goes on.
		g_disk = end;
		g_now = now;
		mount();
		if (kind == SAFESAVE) { s.begin(path); }
	}
	printf("  %-34s %6lu sectors %8lu cuts  %lu bad\n", name, writes, g_cuts - cuts0, g_bad - bad0);
	return g_bad == bad0;
}

static std::vector<Bytes> versions(const unsigned *sizes)
{
	std::vector<Bytes> v;
	for (int i = 0; sizes[i] != ~0u; i++) v.push_back(data(sizes[i], 1000 + i));
	return v;
}
#define V(...) ({ static const unsigned z[] = { __VA_ARGS__, ~0u }; versions(z); })

static bool expect(bool cond, const char *what) { printf("  %-34s %s\n", what, cond ? "ok" : "FAILED"); return cond; }

// What does not need a cut.
static bool logic()
{
	bool ok = true;
	Bytes b, x = data(65658, 1), y = data(65658, 2), z = data(65658, 3), u = data(65536, 4);
	g_disk.clear();
	mount();
	plainWrite(SAVE, x);
	{ SafeSave s; s.begin(SAVE); g_now += 10; saveAll(s, y); g_now += 10; saveAll(s, z); }
	mount();
	ok &= expect(readFile(SAVE, b) && b == z, "the save is the newest");
	ok &= expect(readFile(SAVE ".bak", b) && b == y, "the backup is the one before");
	// The user copies another emulator's save over it: it stays, also with a cut before (the .chk says "writing").
	g_now += 500;
	plainWrite(SAVE, u);
	mount();
	ok &= expect(load(SAFESAVE, SAVE, b) && b == u, "a save put there by the user stays");
	{
		SafeSave s;
		s.begin(SAVE);
		while (!s.backup()) ;
		const SafePart p = { &x[0], (unsigned)u.size() };
		bool r;
		s.step(&p, 1, r);   // only "writing"
	}
	g_now += 500;
	plainWrite(SAVE, y);
	mount();
	ok &= expect(load(SAFESAVE, SAVE, b) && b == y, "... also one after a cut");
	sfRemove(SAVE);
	ok &= expect(load(SAFESAVE, SAVE, b) && b == u, "a lost save comes from the backup");
	std::string err;
	ok &= expect(sfRemove(SAVE) && fatOk(err), "removing");
	if (!g_fat.f32) {   // a full card (the small image)
		g_disk.clear();
		mount();
		plainWrite(SAVE, x);
		plainWrite(INI, y);
		const int fd = t_open("sd:/fill", O_WRONLY | O_CREAT | O_TRUNC);
		while (t_write(fd, &u[0], 2048) == 2048) ;
		t_close(fd);
		mount();
		{ SafeSave s; s.begin(SAVE); ok &= expect(saveAll(s, z) && saveAll(s, y), "a full card: saving works without a backup"); }
		ok &= expect(!sfReplace(INI, &u[0], u.size()), "... replacing says no");
		mount();
		ok &= expect(readFile(SAVE, b) && b == y && load(REPLACE, INI, b) && b == y && fatOk(err), "... and the old file is still there");
	}
	if (!ok) g_bad++;
	return ok;
}

int main(int argc, char **argv)
{
	if (argc < 2 || !(g_img = fopen(argv[1], "rb"))) return 2;
	const bool full = argc > 2 && !strcmp(argv[2], "full");
	readBpb();
	printf("%s: %s, clusters of %u KB\n", argv[1], g_fat.f32 ? "FAT32" : "FAT16", g_fat.spc / 2);
	logic();
	scenario("save: first ones", SAFESAVE, V(0, 8314, 8314, 8314), true);
	scenario("save: from before this change", SAFESAVE, V(65658, 65658, 65658), true);
	if (full) scenario("save: 256 KB (Mario Kart DS)", SAFESAVE, V(262266, 262266, 262266), true);
	scenario("save: other sizes", SAFESAVE, V(634, 8314, 32890, 65658, 8192), true);
	scenario("replace: settings", REPLACE, V(0, 300, 420, 90, 90, 600), true);
	scenario("replace: savestate", REPLACE, V(0, 150000, 170000, 90001), true);
	const unsigned long bad = g_bad;
	// The test must be able to fail.
	g_maxBad = 0;
	bool can = !scenario("(must be bad) as before", PLAIN, V(65658, 65658, 65658), false);
	g_noFlush = true;
	can = !scenario("(must be bad) without the flushes", SAFESAVE, V(0, 8314, 65658, 8314), false) && can;
	g_noFlush = false;
	g_bad = bad;
	if (!can) { printf("  a broken version was not noticed\n"); g_bad++; }
	printf("%s\n", g_bad ? "FAILED" : "passed");
	return g_bad != 0;
}
