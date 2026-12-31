// Host-side unit tests for source/library/ (menu rework phase 1: ROM library
// core). Pure stdio/dirent logic with no NDS/GX/Wii dependency, so this builds
// and runs with the host's own g++ - no devkitPPC, no Dolphin, no hardware.
//
// Build + run: ./build.sh [rom dir] [out dir]
//   rom dir: default ../../testdata (Phantom Hourglass is skipped: it is never
//            used as a test oracle in this repo)
//   out dir: default ../benchmark/results/library-test (gitignored); gets one
//            <id>.png per ROM icon (4x, on grey), icons.png (all of them) and
//            a scratch "sd" tree for the scan/cache/migration checks.

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <utime.h>
#include <sys/wait.h>
#include <zlib.h>
#include "library/lib_rom.h"
#include "library/lib_args.h"
#include "library/lib_png.h"
#include "library/lib_ini.h"
#include "library/library.h"
#include "skip3d_pace.h"
#include "screen_layouts.h"
#include "safe_file.h"

static int g_failures = 0;

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		++g_failures; \
	} \
} while (0)

// ---------------------------------------------------------------------
// PNG writer (RGBA8, filter 0) for the icon dumps and the decoder test.
// ---------------------------------------------------------------------
static void put_be32(std::vector<uint8_t> &v, uint32_t x)
{
	v.push_back(x >> 24); v.push_back(x >> 16); v.push_back(x >> 8); v.push_back(x);
}

static void put_chunk(std::vector<uint8_t> &png, const char *type, const std::vector<uint8_t> &body)
{
	put_be32(png, body.size());
	const size_t start = png.size();
	png.insert(png.end(), type, type + 4);
	png.insert(png.end(), body.begin(), body.end());
	put_be32(png, crc32(0, &png[start], png.size() - start));
}

static std::vector<uint8_t> encode_png(const uint8_t *rgba, int w, int h)
{
	std::vector<uint8_t> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A }, ihdr, raw, z;
	put_be32(ihdr, w); put_be32(ihdr, h);
	ihdr.push_back(8); ihdr.push_back(6); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
	put_chunk(png, "IHDR", ihdr);
	for (int y = 0; y < h; y++) {
		raw.push_back(0);
		raw.insert(raw.end(), rgba + y * w * 4, rgba + (y + 1) * w * 4);
	}
	uLongf zl = compressBound(raw.size());
	z.resize(zl);
	compress(z.data(), &zl, raw.data(), raw.size());
	z.resize(zl);
	put_chunk(png, "IDAT", z);
	put_chunk(png, "IEND", {});
	return png;
}

static bool write_file(const std::string &path, const std::vector<uint8_t> &data)
{
	FILE *f = fopen(path.c_str(), "wb");
	if (!f) return false;
	fwrite(data.data(), 1, data.size(), f);
	return fclose(f) == 0;
}

static bool write_text(const std::string &path, const char *text)
{
	return write_file(path, std::vector<uint8_t>(text, text + strlen(text)));
}

// RGB5A3 -> RGBA8 (the inverse GX applies when sampling).
static void rgb5a3_to_rgba(uint16_t c, uint8_t *o)
{
	if (c & 0x8000) {
		o[0] = ((c >> 10) & 31) * 255 / 31; o[1] = ((c >> 5) & 31) * 255 / 31; o[2] = (c & 31) * 255 / 31; o[3] = 255;
	} else {
		o[0] = ((c >> 8) & 15) * 17; o[1] = ((c >> 4) & 15) * 17; o[2] = (c & 15) * 17; o[3] = ((c >> 12) & 7) * 255 / 7;
	}
}

// Icon at `scale`x over a grey checker (so transparency shows), into an RGBA canvas.
static void blit_icon(const uint16_t *icon, int scale, std::vector<uint8_t> &canvas, int cw, int ox, int oy)
{
	for (int y = 0; y < LIB_ICON_H * scale; y++)
		for (int x = 0; x < LIB_ICON_W * scale; x++) {
			uint8_t px[4];
			rgb5a3_to_rgba(icon[(y / scale) * LIB_ICON_W + x / scale], px);
			const uint8_t bg = (((x / 8) ^ (y / 8)) & 1) ? 0x90 : 0x70;
			uint8_t *o = &canvas[((size_t)(oy + y) * cw + ox + x) * 4];
			for (int k = 0; k < 3; k++) o[k] = (uint8_t)((px[k] * px[3] + bg * (255 - px[3])) / 255);
			o[3] = 255;
		}
}

// ---------------------------------------------------------------------
// Unit checks
// ---------------------------------------------------------------------
static void test_crc_and_clean()
{
	CHECK(libCrc16((const uint8_t *)"123456789", 9) == 0x4B37);   // CRC-16/MODBUS check value

	CHECK(libCleanTitle("Super Mario 64 DS") == "Super Mario 64 DS");
	CHECK(libCleanTitle("Zelda: Spirit Tracks") == "Zelda Spirit Tracks");
	CHECK(libCleanTitle("a\\b/c:d*e?f\"g<h>i|j") == "abcdefghij");
	CHECK(libCleanTitle("  two   spaces  ") == "two spaces");
	CHECK(libCleanTitle("Tab\tand\x01" "ctrl") == "Tabandctrl");
	CHECK(libCleanTitle("Pok\xC3\xA9mon") == "Pokemon");
	CHECK(libCleanTitle("\xE3\x83\x9D\xE3\x82\xB1\xE3\x83\xA2\xE3\x83\xB3") == "");   // katakana only
	CHECK(libCleanTitle("Trailing dots...") == "Trailing dots");
	CHECK(libCleanTitle(std::string(100, 'x')).size() == 64);

	LibRomInfo i;
	i.id = "ABCD-1234"; i.nlines = 1; i.lines[0] = "?:*";
	CHECK(libFolderName(i) == "ABCD-1234");
	i.lines[0] = "Game: Name";
	CHECK(libFolderName(i) == "ABCD-1234 Game Name");
}

static void test_png_roundtrip()
{
	std::vector<uint8_t> src(32 * 32 * 4);
	for (int i = 0; i < 32 * 32 * 4; i++) src[i] = (uint8_t)(i * 37 + (i >> 7));
	const std::vector<uint8_t> png = encode_png(src.data(), 32, 32);
	std::vector<uint8_t> back;
	int w = 0, h = 0;
	CHECK(libPngDecode(png.data(), png.size(), back, w, h));
	CHECK(w == 32 && h == 32 && back == src);

	uint8_t px[4] = { 0xF8, 0x80, 0x08, 0xFF };   // opaque -> 1rrrrrgggggbbbbb
	uint16_t c;
	libRgbaToRgb5a3(px, 1, 1, &c);
	CHECK(c == (0x8000 | (31 << 10) | (16 << 5) | 1));
	px[3] = 0x40;                                  // translucent -> 0aaarrrrggggbbbb
	libRgbaToRgb5a3(px, 1, 1, &c);
	CHECK(c == ((2 << 12) | (15 << 8) | (8 << 4) | 0));
}

// ---------------------------------------------------------------------
// Per-ROM dump
// ---------------------------------------------------------------------
struct Probed { std::string file; LibRomInfo info; uint16_t icon[LIB_ICON_W * LIB_ICON_H]; };

static void dump_roms(const std::string &romDir, const std::string &outDir, std::vector<Probed> &probed)
{
	DIR *d = opendir(romDir.c_str());
	if (!d) { printf("FAIL: can't open %s\n", romDir.c_str()); ++g_failures; return; }
	std::vector<std::string> names;
	while (struct dirent *e = readdir(d))
		if (libIsRomName(e->d_name) && !strstr(e->d_name, "Phantom Hourglass")) names.push_back(e->d_name);
	closedir(d);
	std::sort(names.begin(), names.end());

	printf("\n%-16s | %-40s | %s\n", "id", "folder", "lines");
	for (size_t n = 0; n < names.size(); n++) {
		Probed p;
		p.file = names[n];
		const std::string path = romDir + "/" + names[n];
		CHECK(libProbeRom(path.c_str(), p.info));
		if (p.info.hasIcon) libDecodeDsIcon(p.info.iconRaw, p.icon);
		else memset(p.icon, 0, sizeof(p.icon));

		// The id's CRC must be the header's own CRC16 over 0x000..0x15D.
		if (!p.info.isGba) {
			uint8_t hdr[0x160];
			FILE *f = fopen(path.c_str(), "rb");
			CHECK(f && fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr));
			if (f) fclose(f);
			char want[8];
			snprintf(want, sizeof(want), "%04X", libCrc16(hdr, 0x15E));
			CHECK(p.info.id.substr(5) == want);
		}

		printf("%-16s | %-40s |", p.info.id.c_str(), libFolderName(p.info).c_str());
		for (int l = 0; l < p.info.nlines; l++) printf(" [%s]", p.info.lines[l].c_str());
		printf("%s\n", p.info.hasIcon ? "" : "  (no icon)");

		if (p.info.hasIcon) {
			std::vector<uint8_t> img(128 * 128 * 4);
			blit_icon(p.icon, 4, img, 128, 0, 0);
			write_file(outDir + "/" + p.info.id + ".png", encode_png(img.data(), 128, 128));
		}
		probed.push_back(p);
	}

	// Contact sheet: every icon at 4x, side by side.
	if (!probed.empty()) {
		const int cw = (int)probed.size() * 136 + 8, ch = 144;
		std::vector<uint8_t> sheet((size_t)cw * ch * 4, 0x30);
		for (size_t i = 0; i < probed.size(); i++) blit_icon(probed[i].icon, 4, sheet, cw, 8 + (int)i * 136, 8);
		write_file(outDir + "/icons.png", encode_png(sheet.data(), cw, ch));
	}
}

// ---------------------------------------------------------------------
// Scan / cache / game folder / migration, on a scratch "sd" tree
// ---------------------------------------------------------------------
static void rm_rf(const std::string &p)
{
	std::string cmd = "rm -rf '" + p + "'";
	if (system(cmd.c_str())) {}
}

static bool exists(const std::string &p) { struct stat st; return stat(p.c_str(), &st) == 0; }

// Rewrites `file` without the lines starting with `key`.
static bool sh_drop_line(const std::string &file, const char *key)
{
	std::string out;
	char b[1024];
	FILE *f = fopen(file.c_str(), "r");
	if (!f) return false;
	while (fgets(b, sizeof(b), f)) if (strncmp(b, key, strlen(key))) out += b;
	fclose(f);
	f = fopen(file.c_str(), "w");
	return f && fwrite(out.data(), 1, out.size(), f) == out.size() && fclose(f) == 0;
}

// The game named by the arguments DiiS is started with (lib_args.h).
static void test_args()
{
	const char *const dol = "sd:/apps/DiiS/boot.dol";
	auto game = [&](const char *a, const char *b = NULL, const char *c = NULL) {
		const char *argv[] = { dol, a, b, c };
		return libArgGame(c ? 4 : b ? 3 : a ? 2 : 1, argv);
	};
	CHECK(libArgGame(0, NULL) == "");
	CHECK(libArgGame(3, NULL) == "");
	CHECK(game(NULL) == "");
	CHECK(game("sd:/ROMS/DS/a.nds") == "sd:/ROMS/DS/a.nds");
	CHECK(game("usb:/g b/\xc3\xa9 (U).GBA") == "usb:/g b/\xc3\xa9 (U).GBA");
	CHECK(game("SD:\\ROMS\\\\DS\\a.nds") == "sd:/ROMS/DS/a.nds");
	CHECK(game("usb1://roms//ds/a.nds") == "usb:/roms/ds/a.nds");
	CHECK(game("sd:roms/a.nds") == "sd:/roms/a.nds");
	// Folder and file name (WiiFlow, {loader} too).
	CHECK(game("sd:/ROMS/DS", "My Game (E).nds") == "sd:/ROMS/DS/My Game (E).nds");
	CHECK(game("sd:/ROMS/DS/", "a.gba", "sd:/wiiflow/plugins/WiiFlowLoader.dol") == "sd:/ROMS/DS/a.gba");
	CHECK(game("usb:/", "a.nds") == "usb:/a.nds");
	CHECK(game("-x", "sd:/a.nds", "extra") == "sd:/a.nds");
	CHECK(game("verbose=1", "sd:/r", "a.nds") == "sd:/r/a.nds");
	CHECK(game("sd:/b.nds", "a.nds") == "sd:/b.nds");   // the first one
	CHECK(game("a.nds") == "a.nds");                    // no folder: kept, so that "not found" is said
	CHECK(game("-x", "a.nds") == "a.nds");
	CHECK(game("ntfs:/r", "a.nds") == "ntfs:/r/a.nds");
	CHECK(game("sd:/r/a.zip") == "sd:/r/a.zip");
	// Not a game.
	CHECK(game("") == "" && game("sd:/ROMS/DS") == "" && game("--help", "sd:/x.dol", "rompath = x") == "");
	const char *withNull[] = { dol, NULL, "sd:/a.nds" };
	CHECK(libArgGame(3, withNull) == "sd:/a.nds");
	const char *noArg0[] = { NULL };
	CHECK(libArgGame(1, noArg0) == "");
	CHECK(libArgPath(NULL) == "");
	CHECK(libArgPath("USB2:/apps/DiiS/boot.dol") == "usb:/apps/DiiS/boot.dol");
}

// The "running behind" detector (source/skip3d_pace.h) on made-up frame times, us; a DS frame is 16715.
static void test_pace()
{
	const float P = 16715;
	Skip3dPace p;
	// Feeds n frames of `full` us, or `full - cost` / `full` alternating while on (60 Hz 3D skipped every
	// other frame). Returns the number of on/off changes.
	// The drawing is split as in the emulator: a frame taken at VBlank end is prepared there (1/4 of
	// `cost`) and drawn at the end of the next display frame.
	struct F { static int run(Skip3dPace &p, int n, float full, float cost) {
		int ch = 0;
		bool held = false;   // the 3D frame this display frame would show was held
		for (int i = 0; i < n; i++) {
			const bool was = p.on, hold = p.on && !held;
			const float us3d = (held ? 0 : cost * 0.75f) + (hold ? 0 : cost * 0.25f);
			p.frame(full - cost + us3d, us3d, hold ? 0 : 1, held, 16715);
			ch += p.on != was;
			held = hold;
		}
		return ch;
	} };
	p.reset(); CHECK(F::run(p, 3600, 15000, 5000) == 0 && !p.on);          // full speed: never
	p.reset(); CHECK(F::run(p, 3600, 0.99f * P, 5000) == 0 && !p.on);      // just full speed: never
	p.reset(); CHECK(F::run(p, 3600, 24000, 7000) == 1 && p.on);           // slow: on, and stays
	p.reset(); CHECK(F::run(p, 3600, 18000, 8000) == 1 && p.on);           // fast enough once skipping (14 ms), but not without: stays on
	CHECK(F::run(p, 600, 12000, 5000) == 1 && !p.on);                      // really faster now: off
	p.reset(); F::run(p, 600, 14000, 5000); p.frame(900000, 0, 0, false, P);  // one 0.9 s load: not slow
	CHECK(F::run(p, 600, 14000, 5000) == 0 && !p.on);
	p.reset();                                                             // load swinging every 1 s: on once, no flapping
	int ch = 0;
	for (int i = 0; i < 60; i++) ch += F::run(p, 60, i & 1 ? 11000 : 21000, 6000);
	CHECK(ch == 1);
	p.reset();                                                             // ... every 5 s: the changes get rarer
	int early = 0, late = 0;
	for (int i = 0; i < 60; i++) {
		const int c = F::run(p, 300, i & 1 ? 11000 : 21000, 6000);
		if (i < 8) early += c;
		if (i >= 52) late += c;
	}
	CHECK(early <= 8 && late <= 2);
	printf("pace: swinging load, on/off changes in the first / last 40 s: %d / %d\n", early, late);
}

// ---------------------------------------------------------------------
// Buttons (lib_buttons.h): the defaults, the swap, the ini lines.
// ---------------------------------------------------------------------
static bool same_map(const BtnMap &a, const BtnMap &b) { return !memcmp(a.b, b.b, sizeof(a.b)); }

static void test_buttons()
{
	const uint32_t A = 0x100, X = 0x400, Z = 0x10, START = 0x1000, RIGHT = 2, UP = 8, LEFT = 1;   // PAD_*
	const uint32_t cZL = 0x80u << 16, cZR = 4u << 16, cL = 0x2000u << 16, cY = 0x20u << 16, cMINUS = 0x1000u << 16, cRIGHT = 0x8000u << 16, cPLUS = 0x400u << 16;
	const BtnMap d;
	CHECK(d.b[BK_GC][ACT_A] == A && d.b[BK_GC][ACT_SELECT] == RIGHT && d.b[BK_GC][ACT_CURSOR] == RIGHT && d.b[BK_GC][ACT_TOUCH] == Z && d.b[BK_GC][ACT_HOLD] == Z && d.b[BK_GC][ACT_UP] == 0);
	CHECK(d.b[BK_CLASSIC][ACT_SELECT] == (cRIGHT | cMINUS) && d.b[BK_CLASSIC][ACT_HOLD] == (cZL | cZR));
	CHECK(d.b[BK_WIIMOTE][ACT_TOUCH] == 8 && d.b[BK_WIIMOTE][ACT_A] == 0 && d.b[BK_NUNCHUK][ACT_A] == 2u << 16 && d.b[BK_NUNCHUK][ACT_B] == 1u << 16);

	BtnMap m;
	CHECK(btnAssign(m, BK_GC, ACT_A, X) == ACT_X && m.b[BK_GC][ACT_A] == X && m.b[BK_GC][ACT_X] == A);
	CHECK(btnToIni(m, BK_GC) == "A:X X:A" && btnToIni(m, BK_CLASSIC) == "Default" && !m.isDefault(BK_GC));
	CHECK(btnAssign(m, BK_GC, ACT_A, A) == ACT_X && same_map(m, d));
	// Z is the touch and the chords: both go along
	CHECK(btnAssign(m, BK_GC, ACT_TOUCH, X) == ACT_X && m.b[BK_GC][ACT_TOUCH] == X && m.b[BK_GC][ACT_HOLD] == X && m.b[BK_GC][ACT_X] == Z);
	m = d;   // or the touch alone; the chords, and with them the menu, stay on Z
	CHECK(btnPartner(m, BK_GC, ACT_TOUCH, X) == ACT_HOLD && btnPartner(m, BK_GC, ACT_HOLD, X) == ACT_TOUCH && btnPartner(m, BK_GC, ACT_A, X) == -1 && btnPartner(m, BK_GC, ACT_TOUCH, Z) == -1);
	CHECK(btnAssign(m, BK_GC, ACT_TOUCH, X, true) == ACT_X && btnToIni(m, BK_GC) == "X:None Touch:X" && btnPartner(m, BK_GC, ACT_TOUCH, A) == -1);
	CHECK(btnHeld(m, X, 0, BK_WIIMOTE) == ACT_BIT(ACT_TOUCH) && btnHeld(m, Z, 0, BK_WIIMOTE) == ACT_BIT(ACT_HOLD));
	CHECK(btnAssign(m, BK_GC, ACT_TOUCH, Z) == -1 && m.b[BK_GC][ACT_HOLD] == Z && btnHeld(m, Z, 0, BK_WIIMOTE) == (ACT_BIT(ACT_TOUCH_LATE) | ACT_BIT(ACT_HOLD)));
	m = d;   // the chords alone, onto Start: no chord is left, so Z + Start is the menu
	CHECK(btnAssign(m, BK_GC, ACT_HOLD, START, true) == ACT_START && m.b[BK_GC][ACT_START] == 0 && (btnDown(m, Z | START, START, 0, 0, BK_WIIMOTE) & ACT_BIT(ACT_MENU)));
	m = d;   // ZL and ZR: one for each
	CHECK(btnPartner(m, BK_CLASSIC, ACT_TOUCH, cZL) == -1 && btnAssign(m, BK_CLASSIC, ACT_TOUCH, cZL) == -1 && btnAssign(m, BK_CLASSIC, ACT_HOLD, cZR) == -1);
	CHECK(m.b[BK_CLASSIC][ACT_TOUCH] == cZL && m.b[BK_CLASSIC][ACT_HOLD] == cZR);
	m = d;   // one of two buttons taken: the other one stays
	btnAssign(m, BK_CLASSIC, ACT_L, cZR);
	CHECK(m.b[BK_CLASSIC][ACT_L] == cZR && m.b[BK_CLASSIC][ACT_TOUCH] == cZL && m.b[BK_CLASSIC][ACT_HOLD] == cZL);
	m = d;   // D-pad Right is also the cursor's: Y gets Minus
	btnAssign(m, BK_CLASSIC, ACT_SELECT, cY);
	CHECK(m.b[BK_CLASSIC][ACT_Y] == cMINUS && m.b[BK_CLASSIC][ACT_CURSOR] == cRIGHT);
	m = d;   // a free button: nothing else moves
	m.b[BK_GC][ACT_CONSOLE] = 0;
	CHECK(btnAssign(m, BK_GC, ACT_CURSOR, LEFT) == -1 && m.b[BK_GC][ACT_SELECT] == RIGHT);
	CHECK(btnAssign(m, BK_GC, ACT_CURSOR, RIGHT) == -1 && m.b[BK_GC][ACT_SELECT] == RIGHT);

	// The menu: Z + Start as long as the table has no such chord
	m = d;
	CHECK(!(btnDown(m, Z | START, START, 0, 0, BK_WIIMOTE) & ACT_BIT(ACT_MENU)));
	m.b[BK_GC][ACT_HOLD] = 0; m.b[BK_CLASSIC][ACT_START] = 0;
	CHECK(btnDown(m, Z | START, START, 0, 0, BK_WIIMOTE) & ACT_BIT(ACT_MENU));
	CHECK(btnDown(m, 0, 0, cZR | cPLUS, cPLUS, BK_CLASSIC) & ACT_BIT(ACT_MENU));
	CHECK(!(btnDown(m, 0, 0, cL | cPLUS, cPLUS, BK_CLASSIC) & ACT_BIT(ACT_MENU)));

	// The D-pad while a device in slot 2 has the sticks
	{
		const uint32_t DOWN = 4, ALL = UP | DOWN | LEFT | RIGHT, cUP = 1u << 16, cDOWN = 0x4000u << 16, cLEFT = 2u << 16;
		m = d;
		CHECK(btnDpad(m, BK_GC) == ALL && btnDpad(m, BK_CLASSIC) == (cUP | cDOWN | cLEFT | cRIGHT) && btnDpad(m, BK_WIIMOTE) == 0 && btnDpad(m, BK_NUNCHUK) == 0xF00);
		for (int a = ACT_RIGHT; a <= ACT_DOWN; a++) CHECK(btnDpadBit(BK_GC, a) & ALL);
		uint32_t c = 0, off = btnDpadOff(m, BK_GC, UP, UP, c);                 // alone: the Control Pad, no job
		CHECK(off == ALL && !c && btnDpadKeys(m, BK_GC, UP, off) == ACT_BIT(ACT_UP));
		off = btnDpadOff(m, BK_GC, Z | UP, Z, c);                             // then hold: neither
		CHECK(off == ALL && !c && !btnDpadKeys(m, BK_GC, Z | UP, off));
		off = btnDpadOff(m, BK_GC, Z | UP | RIGHT, RIGHT, c);                 // pressed with hold: its jobs, once
		CHECK(c == RIGHT && !(off & RIGHT) && !btnDpadKeys(m, BK_GC, Z | UP | RIGHT, off));
		CHECK(btnDown(m, (Z | UP | RIGHT) & ~off, RIGHT & ~off, 0, 0, BK_WIIMOTE) == (ACT_BIT(ACT_CURSOR) | ACT_BIT(ACT_SELECT)));
		off = btnDpadOff(m, BK_GC, RIGHT | UP, 0, c);                         // hold let go first: not the Control Pad until released
		CHECK(c == RIGHT && btnDpadKeys(m, BK_GC, RIGHT | UP, off) == ACT_BIT(ACT_UP));
		off = btnDpadOff(m, BK_GC, 0, 0, c);
		CHECK(!c && off == ALL);
		btnAssign(m, BK_GC, ACT_X, UP);                                       // the player's own: X on Up stays, Layout goes to X
		CHECK(btnDpad(m, BK_GC) == (ALL & ~UP) && m.b[BK_GC][ACT_LAYOUT] == X);
		m = d;
		btnAssign(m, BK_GC, ACT_LAYOUT, LEFT);                                // a job moved to another direction still needs hold
		CHECK(btnDpad(m, BK_GC) == ALL);
		m.b[BK_NUNCHUK][ACT_LAYOUT] = 0x800;                                  // (no hold button there by default)
		CHECK(btnDpad(m, BK_NUNCHUK) == 0x700);
	}

	// Anything at random: no button is lost by a swap, only the pairs share one, the line gives the same table back
	srand(3);
	for (int n = 0; n < 200000; n++) {
		if (n % 50 == 0) m = d;
		const BtnKind k = (BtnKind)(rand() % BK_N);
		const int a = rand() % ACT_N;
		uint32_t b;
		do b = 1u << (rand() % 32); while (!(b & btnMappable(k)));
		const BtnMap before = m;
		if (rand() % 12 == 0) m.b[k][a] = 0;
		else {
			const bool alone = rand() % 4 == 0;
			const int with = btnPartner(m, k, a, b);
			btnAssign(m, k, a, b, alone);
			CHECK(m.b[k][a] == b);
			if (alone && with >= 0) CHECK(m.b[k][with] == before.b[k][with]);
			// the menu: a GameCube or Classic Controller always has one
			for (int c = BK_GC; c <= BK_CLASSIC; c++) {
				const uint32_t *t = m.b[c], h = t[ACT_HOLD] & -t[ACT_HOLD], s = t[ACT_START] & -t[ACT_START];
				const uint32_t z = c == BK_GC ? Z : cZL, st = c == BK_GC ? START : cPLUS, both = h && s ? h | s : z | st, dn = h && s ? s : st;
				const uint32_t dw = c == BK_GC ? btnDown(m, both, dn, 0, 0, BK_WIIMOTE) : btnDown(m, 0, 0, both, dn, BK_CLASSIC);
				CHECK(h && s ? (dw & ACT_BIT(ACT_START)) != 0 && h != s : (dw & ACT_BIT(ACT_MENU)) != 0);
			}
			if (!alone && before.b[k][a]) for (int i = 0; i < ACT_N; i++) CHECK(!before.b[k][i] || m.b[k][i]);
		}
		for (int i = 0; i < BK_N; i++) if (i != k) CHECK(!memcmp(before.b[i], m.b[i], sizeof(m.b[i])));
		BtnMap r;
		CHECK(btnFromIni(r, k, btnToIni(m, k)) && !memcmp(r.b[k], m.b[k], sizeof(m.b[k])));   // (false also if two others share one)
		if (g_failures) { printf("  after: %s\n", btnToIni(m, k).c_str()); break; }
	}

	const char *broken[] = { "A:X", "A:Q X:A", "Jump:A", "A", "A:", "A:X+ X:A", ":", "A:C", "\x01\xff garbage", "A:X X:A Y:HOME", "Hold:Start Start:Start" };
	for (const char *s : broken) { BtnMap r; CHECK(!btnFromIni(r, BK_GC, s) && same_map(r, d)); }
	BtnMap r;
	CHECK(btnFromIni(r, BK_GC, "  a:x   X:a ") && r.b[BK_GC][ACT_A] == X && btnFromIni(r, BK_GC, "") && !btnFromIni(r, BK_WIIMOTE, "A:C"));
	(void)UP;
}

// Which layouts the "next layout" button goes through (screen_layouts.h): against a list walked by hand.
static void check_mask(uint32_t off, int n, bool tv)
{
	const uint32_t all = layoutBits(n, tv);
	std::vector<int> in;
	for (int i = 0; i < n; i++)
		if (!(off >> (i + (tv ? 16 : 0)) & 1)) in.push_back(i);
	const bool none = in.empty();                         // damaged: as if none were off
	for (int i = 0; none && i < n; i++) in.push_back(i);
	bool ok = true;
	for (int i = 0; i < n; i++) {
		const bool has = std::find(in.begin(), in.end(), i) != in.end();
		size_t k = 0;
		while (k < in.size() && in[k] <= i) k++;
		ok &= layoutIn(off, i, n, tv) == has && layoutNext(off, i, n, tv) == in[k % in.size()];
		uint32_t t = off;
		const bool did = layoutToggle(t, i, n, tv);
		ok &= did == !(has && in.size() == 1) && (did ? layoutIn(t, i, n, tv) != has : t == off);
		ok &= (t & ~all) == (off & ~all) && (!did || (t & all) != all);   // the other list is untouched
		for (int j = 0; j < n; j++) ok &= j == i || layoutIn(t, j, n, tv) == layoutIn(off, j, n, tv);
	}
	CHECK(ok);
}
static void test_layouts_off(const std::string &root)
{
	uint32_t r = 1;
	for (uint32_t m = 0; m < 128; m++) check_mask(m << 16 | (r = r * 1103515245 + 12345) >> 16, 7, true);
	for (int i = 0; i < 2000; i++) check_mask((r = r * 1103515245 + 12345) ^ r >> 15, SCREEN_MAX, false);
	for (int i = 0; i < SCREEN_MAX; i++) check_mask(~(1u << i), SCREEN_MAX, false);
	check_mask(~0u, SCREEN_MAX, false);
	check_mask(~0u, 7, true);

	const std::string dir = root + "/games/LOFF/", ini = dir + "game.ini";
	mkdir(dir.c_str(), 0777);
	LibGameSettings g, h;
	LibRomInfo info;
	info.id = "LOFF";
	LibIni f;
	CHECK(libSaveGameSettings(dir, info, "x", g) && f.load(ini.c_str()) && !f.find("layouts_off"));
	CHECK(libLoadGameSettings(dir, h) && h.layoutsOff == 0);
	static const struct { const char *v; uint32_t n; } T[] = { { "8095", 8095 }, { "4294967295", ~0u }, { "4294967296", 0 }, { "99999999999", 0 },
		{ "-1", 0 }, { "12abc", 0 }, { "", 0 }, { "0x10", 0 }, { "On", 0 } };
	for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
		f.set("layouts_off", T[i].v);
		CHECK(f.save(ini.c_str(), 0) && libLoadGameSettings(dir, h) && h.layoutsOff == T[i].n);
	}
	g.layoutsOff = 0x80000003u;
	CHECK(libSaveGameSettings(dir, info, "x", g) && libLoadGameSettings(dir, h) && h.layoutsOff == 0x80000003u);
	h.layout = 5; h.border = LIB_BORDER_NONE;               // another setting changes: it stays
	CHECK(libSaveGameSettings(dir, info, "x", h) && libLoadGameSettings(dir, h) && h.layoutsOff == 0x80000003u && h.layout == 5);
	remove(ini.c_str());
	rmdir(dir.c_str());
}

// flicker_filter=: Off in a file without the key, kept per game and for all games.
static void test_flicker(const std::string &root, const std::string &legacy)
{
	const std::string dir = root + "/games/FLIT/", ini = dir + "game.ini", cfg = root + "/config.ini";
	mkdir(dir.c_str(), 0777);
	const LibConfig was = libConfig();
	LibIni f;
	f.set("render", "GxFast");   // an old config.ini
	CHECK(f.save(cfg.c_str(), 0));
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().flicker == LIB_FLICKER_OFF);
	libConfig().flicker = LIB_FLICKER_ON;
	CHECK(libSaveConfig());
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().flicker == LIB_FLICKER_ON);
	LibGameSettings g, h;
	LibRomInfo info;
	info.id = "FLIT";
	LibIni e;
	CHECK(libSaveGameSettings(dir, info, "x", g) && e.load(ini.c_str()) && !e.find("flicker_filter"));
	CHECK(libLoadGameSettings(dir, h) && h.flicker == LIB_FLICKER_DEFAULT);
	g.flicker = LIB_FLICKER_OFF;   // a game kept off under a global On
	CHECK(libSaveGameSettings(dir, info, "x", g) && libLoadGameSettings(dir, h) && h.flicker == LIB_FLICKER_OFF);
	remove(ini.c_str());
	rmdir(dir.c_str());
	libConfig() = was;
	CHECK(libSaveConfig());
}

// cursor_style=: Hand in a file without the key, kept per game and for all games.
static void test_cursor_style(const std::string &root, const std::string &legacy)
{
	const std::string dir = root + "/games/CURT/", ini = dir + "game.ini", cfg = root + "/config.ini";
	mkdir(dir.c_str(), 0777);
	const LibConfig was = libConfig();
	LibIni f;
	f.set("render", "GxFast");   // an old config.ini
	CHECK(f.save(cfg.c_str(), 0));
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().curStyle == LIB_CURSTYLE_HAND);
	libConfig().curStyle = LIB_CURSTYLE_DOT;
	CHECK(libSaveConfig());
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().curStyle == LIB_CURSTYLE_DOT);
	LibGameSettings g, h;
	LibRomInfo info;
	info.id = "CURT";
	LibIni e;
	CHECK(libSaveGameSettings(dir, info, "x", g) && e.load(ini.c_str()) && !e.find("cursor_style"));
	CHECK(libLoadGameSettings(dir, h) && h.curStyle == LIB_CURSTYLE_DEFAULT);
	g.curStyle = LIB_CURSTYLE_SMALL;
	CHECK(libSaveGameSettings(dir, info, "x", g) && libLoadGameSettings(dir, h) && h.curStyle == LIB_CURSTYLE_SMALL);
	remove(ini.c_str());
	rmdir(dir.c_str());
	libConfig() = was;
	CHECK(libSaveConfig());
}

// view=: icons in a file without the key, the list kept.
static void test_view(const std::string &root, const std::string &legacy)
{
	const std::string cfg = root + "/config.ini";
	const LibConfig was = libConfig();
	LibIni f;
	f.set("render", "GxFast");   // an old config.ini
	CHECK(f.save(cfg.c_str(), 0));
	libInit(root.c_str(), legacy.c_str());
	CHECK(!libConfig().listView);
	libConfig().listView = true;
	CHECK(libSaveConfig());
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().listView);
	libConfig() = was;
	CHECK(libSaveConfig());
}

// cursor_speed=: Fast in a file without the key, kept per game and for all games.
static void test_cursor_speed(const std::string &root, const std::string &legacy)
{
	const std::string dir = root + "/games/CURS/", ini = dir + "game.ini", cfg = root + "/config.ini";
	mkdir(dir.c_str(), 0777);
	const LibConfig was = libConfig();
	LibIni f;
	f.set("render", "GxFast");   // an old config.ini
	CHECK(f.save(cfg.c_str(), 0));
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().curSpeed == LIB_CURSPEED_FAST);
	libConfig().curSpeed = LIB_CURSPEED_NORMAL;
	CHECK(libSaveConfig());
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().curSpeed == LIB_CURSPEED_NORMAL);
	LibGameSettings g, h;
	LibRomInfo info;
	info.id = "CURS";
	LibIni e;
	CHECK(libSaveGameSettings(dir, info, "x", g) && e.load(ini.c_str()) && !e.find("cursor_speed"));
	CHECK(libLoadGameSettings(dir, h) && h.curSpeed == LIB_CURSPEED_DEFAULT);
	g.curSpeed = LIB_CURSPEED_SLOW;
	CHECK(libSaveGameSettings(dir, info, "x", g) && libLoadGameSettings(dir, h) && h.curSpeed == LIB_CURSPEED_SLOW);
	remove(ini.c_str());
	rmdir(dir.c_str());
	libConfig() = was;
	CHECK(libSaveConfig());
}

// language= and nickname=: English and DiiS in a file without the keys; the language also per game.
static void test_language_nickname(const std::string &root, const std::string &legacy)
{
	const std::string dir = root + "/games/LANG/", ini = dir + "game.ini", cfg = root + "/config.ini";
	mkdir(dir.c_str(), 0777);
	const LibConfig was = libConfig();
	LibIni f;
	f.set("render", "GxFast");   // an old config.ini
	CHECK(f.save(cfg.c_str(), 0));
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().language == LIB_LANGUAGE_ENGLISH && libConfig().nickname == "DiiS");
	libConfig().language = LIB_LANGUAGE_SPANISH;
	libConfig().nickname = "Jos\xc3\xa9 #=1";
	CHECK(libSaveConfig());
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().language == LIB_LANGUAGE_SPANISH && libConfig().nickname == "Jos\xc3\xa9 #=1");
	f.set("nickname", "   ");
	CHECK(f.save(cfg.c_str(), 0));
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().nickname == "DiiS");
	LibGameSettings g, h;
	LibRomInfo info;
	info.id = "LANG";
	LibIni e;
	CHECK(libSaveGameSettings(dir, info, "x", g) && e.load(ini.c_str()) && !e.find("language") && !e.find("nickname"));
	CHECK(libLoadGameSettings(dir, h) && h.language == LIB_LANGUAGE_DEFAULT);
	g.language = LIB_LANGUAGE_JAPANESE;
	CHECK(libSaveGameSettings(dir, info, "x", g) && libLoadGameSettings(dir, h) && h.language == LIB_LANGUAGE_JAPANESE);

	// The DS's numbers, and what a nickname may be.
	CHECK(libLanguageCode(LIB_LANGUAGE_JAPANESE) == 0 && libLanguageCode(LIB_LANGUAGE_ENGLISH) == 1 && libLanguageCode(LIB_LANGUAGE_SPANISH) == 5);
	CHECK(libNickname(" abcdefghijklm ") == "abcdefghij" && libNickname("abcdefghi jk") == "abcdefghi");
	CHECK(libNickname("a\x01\xf0\x9f\x98\x80\xff" "b") == "ab" && libNickname("") == "");
	unsigned short u[LIB_NICKNAME_MAX];
	CHECK(libNicknameUtf16("\xc3\xa9\xe2\x82\xac", u) == 2 && u[0] == 0xE9 && u[1] == 0x20AC);
	remove(ini.c_str());
	rmdir(dir.c_str());
	libConfig() = was;
	CHECK(libSaveConfig());
}

// config.ini / game.ini. Leaves the config as it was.
static void test_button_files(const std::string &root, const std::string &legacy)
{
	const std::string dir = root + "/games/BTNS/", ini = root + "/config.ini";
	mkdir(dir.c_str(), 0777);
	LibIni f;
	CHECK(libSaveConfig() && f.load(ini.c_str()) && !f.find("buttons_gamecube"));
	btnAssign(libConfig().buttons, BK_GC, ACT_A, 0x200);
	CHECK(libSaveConfig() && f.load(ini.c_str()) && f.get("buttons_gamecube") == "A:B B:A" && !f.find("buttons_classic"));
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().buttons.b[BK_GC][ACT_A] == 0x200);

	LibGameSettings g, h;
	LibRomInfo info;
	info.id = "BTNS";
	CHECK(libButtons(g).b[BK_GC][ACT_A] == 0x200);        // follows all games
	g.ownButtons[BK_GC] = true;                           // its own: the default ones
	CHECK(libSaveGameSettings(dir, info, "x", g) && f.load((dir + "game.ini").c_str()) && f.get("buttons_gamecube") == "Default" && !f.find("buttons_nunchuk"));
	CHECK(libLoadGameSettings(dir, h) && h.ownButtons[BK_GC] && !h.ownButtons[BK_CLASSIC] && libButtons(h).b[BK_GC][ACT_A] == 0x100);
	f.set("buttons_gamecube", "A:Banana"); f.set("buttons_classic", "");
	CHECK(f.save((dir + "game.ini").c_str(), 0) && libLoadGameSettings(dir, h) && !h.ownButtons[BK_GC] && !h.ownButtons[BK_CLASSIC]);
	f.load(ini.c_str()); f.set("buttons_gamecube", "A:B");
	CHECK(f.save(ini.c_str(), 0));
	libInit(root.c_str(), legacy.c_str());
	CHECK(libConfig().buttons.isDefault(BK_GC));
	CHECK(libSaveConfig());
	remove((dir + "game.ini").c_str());
	rmdir(dir.c_str());
}

static void test_library(const std::string &romDir, const std::string &outDir, const std::vector<Probed> &probed)
{
	if (probed.empty()) return;
	const std::string sd = outDir + "/sd";
	rm_rf(sd);
	mkdir(sd.c_str(), 0777);
	const std::string roms = sd + "/ROMS", sub = roms + "/sub", saves = sd + "/SAVES";
	mkdir(roms.c_str(), 0777); mkdir(sub.c_str(), 0777); mkdir(saves.c_str(), 0777);

	// First ROM in the top folder, the rest in a subfolder (symlinks to testdata).
	for (size_t i = 0; i < probed.size(); i++) {
		const std::string dst = (i == 0 ? roms : sub) + "/" + probed[i].file;
		CHECK(symlink((romDir + "/" + probed[i].file).c_str(), dst.c_str()) == 0);
	}

	libInit((sd + "/DiiS").c_str(), saves.c_str());
	CHECK(exists(sd + "/DiiS/config.ini"));
	CHECK(libConfig().cpu == LIB_CPU_JIT && libConfig().render == LIB_RENDER_GXFAST && libConfig().tv240 == LIB_TV240_OFF);
	CHECK(libConfig().timing == LIB_TIMING_EXACT);
	CHECK(libConfig().skip3d == LIB_SKIP3D_OFF);
	CHECK(libConfig().folders.size() == 2 && libConfig().folders[0].path == "sd:/ROMS/DS");

	// Point the folder list at the scratch tree, non-recursive first.
	libConfig().folders.clear();
	libConfig().folders.push_back(LibFolder{ roms, false });
	libConfig().render = LIB_RENDER_GXACCURATE;
	CHECK(libSaveConfig());
	libInit((sd + "/DiiS").c_str(), saves.c_str());   // reload from disk
	test_button_files(sd + "/DiiS", saves);
	test_layouts_off(sd + "/DiiS");
	test_cursor_speed(sd + "/DiiS", saves);
	test_language_nickname(sd + "/DiiS", saves);
	test_cursor_style(sd + "/DiiS", saves);
	test_flicker(sd + "/DiiS", saves);
	test_view(sd + "/DiiS", saves);
	CHECK(libConfig().folders.size() == 1 && libConfig().render == LIB_RENDER_GXACCURATE && libConfig().tv240 == LIB_TV240_OFF);
	CHECK(libScan(false).size() == 1);

	libConfig().folders[0].subfolders = true;
	const std::vector<LibGame> first = libScan(false);
	CHECK(first.size() == probed.size());
	CHECK(exists(sd + "/DiiS/library.cache"));

	// Second scan must come from the cache (no ROM reads) and match.
	const std::vector<LibGame> second = libScan(false);
	CHECK(second.size() == first.size());
	for (size_t i = 0; i < first.size() && i < second.size(); i++) {
		CHECK(first[i].path == second[i].path && first[i].info.id == second[i].info.id);
		CHECK(first[i].info.nlines == second[i].info.nlines);
		for (int l = 0; l < LIB_TITLE_LINES; l++) CHECK(first[i].info.lines[l] == second[i].info.lines[l]);
		CHECK(!memcmp(first[i].icon, second[i].icon, sizeof(first[i].icon)));
	}

	// Launch the first DS ROM: old saves are moved, game.ini written.
	const Probed *ds = 0, *gba = 0;
	for (size_t i = 0; i < probed.size(); i++) {
		if (!probed[i].info.isGba && !ds) ds = &probed[i];
		if (probed[i].info.isGba && !gba) gba = &probed[i];
	}
	if (ds) {
		const std::string base = libBaseName(ds->file.c_str());
		const std::string rom = (ds == &probed[0] ? roms : sub) + "/" + ds->file;
		write_text(saves + "/" + base + ".dsv", "battery");
		write_text(saves + "/" + base + ".ds0", "state zero");
		write_text(saves + "/" + base + ".ds9", "state nine");
		LibLaunch L;
		CHECK(libPrepareLaunch(rom.c_str(), L));
		CHECK(L.dir == sd + "/DiiS/games/" + libFolderName(ds->info) + "/");
		CHECK(L.cpu == LIB_CPU_JIT && L.render == LIB_RENDER_GXACCURATE && L.tv240 == LIB_TV240_OFF);
		CHECK(exists(L.dir + "save.dsv") && exists(L.dir + "state0.ds0") && exists(L.dir + "state9.ds9"));
		CHECK(!exists(saves + "/" + base + ".dsv") && !exists(saves + "/" + base + ".ds0"));
		CHECK(L.messages.size() == 3);
		for (size_t m = 0; m < L.messages.size(); m++) printf("  launch 1: %s\n", L.messages[m].c_str());
		LibIni gi;
		CHECK(gi.load((L.dir + "game.ini").c_str()));
		CHECK(gi.get("id") == ds->info.id && gi.get("rom") == rom && !gi.find("cpu") && !gi.find("render") && !gi.find("tv240"));

		// Per-game override + a conflicting old file: the old one stays.
		LibGameSettings s;
		s.cpu = LIB_CPU_INTERP;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		write_text(saves + "/" + base + ".ds0", "another state zero");
		LibLaunch L2;
		CHECK(libPrepareLaunch(rom.c_str(), L2));
		CHECK(L2.dir == L.dir && L2.cpu == LIB_CPU_INTERP && L2.render == LIB_RENDER_GXACCURATE && L2.tv240 == LIB_TV240_OFF);
		CHECK(exists(saves + "/" + base + ".ds0"));
		CHECK(L2.messages.size() == 1 && L2.messages[0].find("Kept") == 0);
		for (size_t m = 0; m < L2.messages.size(); m++) printf("  launch 2: %s\n", L2.messages[m].c_str());

		// 240p override: written as tv240=On, read back, resolved at launch;
		// back to Default removes the key.
		s.tv240 = LIB_TV240_ON;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		LibIni gi3;
		CHECK(gi3.load((L.dir + "game.ini").c_str()) && gi3.get("tv240") == "On");
		LibGameSettings s3;
		CHECK(libLoadGameSettings(L.dir, s3) && s3.cpu == LIB_CPU_INTERP && s3.tv240 == LIB_TV240_ON);
		LibLaunch L3;
		CHECK(libPrepareLaunch(rom.c_str(), L3));
		CHECK(L3.game.tv240 == LIB_TV240_ON && L3.tv240 == LIB_TV240_ON && L3.cpu == LIB_CPU_INTERP);
		s.tv240 = LIB_TV240_DEFAULT;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		LibLaunch L4;
		CHECK(libPrepareLaunch(rom.c_str(), L4) && L4.tv240 == LIB_TV240_OFF);
		CHECK(gi3.load((L.dir + "game.ini").c_str()) && !gi3.find("tv240"));
		// Global On: config.ini round trip, a game without an override follows it.
		libConfig().tv240 = LIB_TV240_ON;
		CHECK(libSaveConfig());
		libInit((sd + "/DiiS").c_str(), saves.c_str());
		CHECK(libConfig().tv240 == LIB_TV240_ON);
		LibLaunch L5;
		CHECK(libPrepareLaunch(rom.c_str(), L5) && L5.tv240 == LIB_TV240_ON);
		CHECK(libTv240On(LIB_TV240_DEFAULT) && libTv240On(LIB_TV240_ON) && !libTv240On(LIB_TV240_OFF));
		// The other way round: a game's Off is kept against it, and is not the same as no line.
		s.tv240 = LIB_TV240_OFF;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		CHECK(libPrepareLaunch(rom.c_str(), L5) && L5.game.tv240 == LIB_TV240_OFF && L5.tv240 == LIB_TV240_OFF);
		s.tv240 = LIB_TV240_DEFAULT;
		// Files of older versions: "alpha3d" means nothing any more, and goes with the next save; "tv240=On" stays On.
		libConfig().tv240 = LIB_TV240_OFF;
		CHECK(libSaveConfig());
		LibIni old;
		CHECK(old.load((sd + "/DiiS/config.ini").c_str()));
		old.set("alpha3d", "CPU");
		CHECK(old.save((sd + "/DiiS/config.ini").c_str(), "old"));
		libInit((sd + "/DiiS").c_str(), saves.c_str());
		CHECK(libConfig().render == LIB_RENDER_GXACCURATE && libConfig().tv240 == LIB_TV240_OFF);
		CHECK(old.load((L.dir + "game.ini").c_str()));
		old.set("alpha3d", "CPU");
		old.set("tv240", "On");
		CHECK(old.save((L.dir + "game.ini").c_str(), "old"));
		CHECK(libPrepareLaunch(rom.c_str(), L5) && L5.tv240 == LIB_TV240_ON && L5.cpu == LIB_CPU_INTERP);
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), L5.game) && old.load((L.dir + "game.ini").c_str()));
		CHECK(old.get("tv240") == "On" && !old.find("alpha3d"));
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s) && libPrepareLaunch(rom.c_str(), L5));
		CHECK(libSaveConfig());

		// DS timing: the same three steps (override, back to Default, global).
		CHECK(L5.timing == LIB_TIMING_EXACT && !gi3.find("timing"));
		s.timing = LIB_TIMING_RELAXED;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		CHECK(gi3.load((L.dir + "game.ini").c_str()) && gi3.get("timing") == "Relaxed");
		LibLaunch L6;
		CHECK(libPrepareLaunch(rom.c_str(), L6) && L6.game.timing == LIB_TIMING_RELAXED && L6.timing == LIB_TIMING_RELAXED);
		s.timing = LIB_TIMING_DEFAULT;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		libConfig().timing = LIB_TIMING_RELAXED;
		CHECK(libSaveConfig());
		libInit((sd + "/DiiS").c_str(), saves.c_str());
		CHECK(libConfig().timing == LIB_TIMING_RELAXED);
		LibLaunch L7;
		CHECK(libPrepareLaunch(rom.c_str(), L7) && L7.game.timing == LIB_TIMING_DEFAULT && L7.timing == LIB_TIMING_RELAXED);
		libConfig().timing = LIB_TIMING_EXACT;
		CHECK(libSaveConfig());

		// The in-game menu's own settings: written only when not the default.
		CHECK(!gi3.find("layout") && !gi3.find("frameskip") && !gi3.find("fps") && !gi3.find("cursor"));
		s.layout = 3; s.frameskip = 1; s.fps = s.cursor = false;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		LibGameSettings sd2;
		CHECK(libLoadGameSettings(L.dir, sd2) && sd2.layout == 3 && sd2.frameskip == 1 && !sd2.fps && !sd2.cursor);
		s = LibGameSettings();
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		CHECK(gi3.load((L.dir + "game.ini").c_str()) && !gi3.find("layout") && !gi3.find("fps"));

		// 3D at 30 fps when slow: likewise; a config.ini from before it reads as Off.
		CHECK(L7.skip3d == LIB_SKIP3D_OFF && L7.game.skip3d == LIB_SKIP3D_DEFAULT && !gi3.find("skip3d"));
		s.skip3d = LIB_SKIP3D_AUTO;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		CHECK(gi3.load((L.dir + "game.ini").c_str()) && gi3.get("skip3d") == "Auto");
		LibLaunch L8;
		CHECK(libPrepareLaunch(rom.c_str(), L8) && L8.game.skip3d == LIB_SKIP3D_AUTO && L8.skip3d == LIB_SKIP3D_AUTO);
		s.skip3d = LIB_SKIP3D_DEFAULT;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		libConfig().skip3d = LIB_SKIP3D_AUTO;
		CHECK(libSaveConfig());
		libInit((sd + "/DiiS").c_str(), saves.c_str());
		CHECK(libConfig().skip3d == LIB_SKIP3D_AUTO);
		s.skip3d = LIB_SKIP3D_OFF;   // a game kept off under a global On
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		LibLaunch L9;
		CHECK(libPrepareLaunch(rom.c_str(), L9) && L9.game.skip3d == LIB_SKIP3D_OFF && L9.skip3d == LIB_SKIP3D_OFF);
		s.skip3d = LIB_SKIP3D_DEFAULT;
		CHECK(libSaveGameSettings(L.dir, L.info, rom.c_str(), s));
		CHECK(libPrepareLaunch(rom.c_str(), L9) && L9.skip3d == LIB_SKIP3D_AUTO);
		LibIni ci;
		CHECK(ci.load((sd + "/DiiS/config.ini").c_str()) && ci.get("skip3d") == "Auto");
		CHECK(sh_drop_line(sd + "/DiiS/config.ini", "skip3d="));
		libInit((sd + "/DiiS").c_str(), saves.c_str());
		CHECK(libConfig().skip3d == LIB_SKIP3D_OFF && libConfig().timing == LIB_TIMING_EXACT);
		CHECK(libSaveConfig());

		// A renamed title still finds the folder by id prefix.
		LibRomInfo renamed = ds->info;
		renamed.lines[0] = "Something Else";
		CHECK(libEnsureGameDir(renamed) == L.dir);
	}

	// GBA: banner.ini / icon.png in the game folder override the defaults.
	if (gba) {
		const std::string rom = sub + "/" + gba->file;
		LibLaunch L;
		CHECK(libPrepareLaunch(rom.c_str(), L));
		CHECK(L.dir == sd + "/DiiS/games/" + libFolderName(gba->info) + "/");
		write_text(L.dir + "banner.ini", "line1=Custom Line One\nline2=Second\nline3=Third\n");
		std::vector<uint8_t> rgba(32 * 32 * 4);
		for (int y = 0; y < 32; y++)
			for (int x = 0; x < 32; x++) {
				uint8_t *o = &rgba[(y * 32 + x) * 4];
				o[0] = x * 8; o[1] = y * 8; o[2] = 0x80; o[3] = (x < 4) ? 0 : 255;
			}
		write_file(L.dir + "icon.png", encode_png(rgba.data(), 32, 32));
		const std::vector<LibGame> &g = libScan(false);
		bool found = false;
		for (size_t i = 0; i < g.size(); i++) {
			if (g[i].info.id != gba->info.id) continue;
			found = true;
			CHECK(g[i].info.nlines == 3 && g[i].info.lines[0] == "Custom Line One" && g[i].info.lines[2] == "Third");
			CHECK(g[i].hasIcon && (g[i].icon[0] & 0xF000) == 0 && (g[i].icon[32 * 31 + 31] & 0x8000));
		}
		CHECK(found);
	}

	printf("\nscan ok: %u ROMs, cache %s\n", (unsigned)first.size(), (sd + "/DiiS/library.cache").c_str());
}

// ---------------------------------------------------------------------
// A new version of a modded ROM (libPrepareLaunch(), libTakeOldSettings())
// ---------------------------------------------------------------------
static int s_cutAt = -1, s_ops;          // the power goes before this call (safe_file_test.h)
static std::vector<int> s_growing;       // files emptied, not closed: 0 bytes on the card
static void op()
{
	if (s_ops++ != s_cutAt) return;
	for (size_t i = 0; i < s_growing.size(); i++) if (ftruncate(s_growing[i], 0)) {}
	_exit(77);
}
int c_open(const char *path, int flags, int mode)
{
	if (flags & (O_CREAT | O_WRONLY)) op();
	const int fd = open(path, flags, mode);
	if (fd >= 0 && (flags & O_TRUNC)) s_growing.push_back(fd);
	return fd;
}
ssize_t c_write(int fd, const void *p, size_t n) { op(); return write(fd, p, n); }
int c_close(int fd)
{
	std::vector<int>::iterator i = std::find(s_growing.begin(), s_growing.end(), fd);
	if (i != s_growing.end()) { op(); s_growing.erase(i); }
	return close(fd);
}
int c_unlink(const char *path) { op(); return unlink(path); }

static std::string slurp(const std::string &p)
{
	std::string s;
	if (FILE *f = fopen(p.c_str(), "rb")) { char b[4096]; size_t n; while ((n = fread(b, 1, sizeof(b), f)) > 0) s.append(b, n); fclose(f); }
	return s;
}
// Everything in a folder: names, contents, dates.
static std::string snapshot(const std::string &dir)
{
	std::vector<std::string> v;
	DIR *d = opendir(dir.c_str());
	while (struct dirent *e = d ? readdir(d) : 0) {
		struct stat st;
		if (e->d_name[0] == '.') continue;
		stat((dir + e->d_name).c_str(), &st);
		v.push_back(std::string(e->d_name) + "|" + std::to_string((long long)st.st_mtime) + "|" + slurp(dir + e->d_name) + "\n");
	}
	if (d) closedir(d);
	std::sort(v.begin(), v.end());
	std::string s;
	for (size_t i = 0; i < v.size(); i++) s += v[i];
	return s;
}
static void put(const std::string &p, const std::string &data, long t = 1000000000)
{
	write_file(p, std::vector<uint8_t>(data.begin(), data.end()));
	const struct utimbuf u = { t, t };
	utime(p.c_str(), &u);
}
static void put_ds(const std::string &p, const char *code, unsigned crc)
{
	std::string h(0x200, 0);
	h.replace(0, 4, "TEST"); h.replace(0x0C, 4, code);
	h[0x15E] = crc; h[0x15F] = crc >> 8;
	put(p, h);
}
static void put_gba(const std::string &p, const char *code, unsigned sum)
{
	std::string h(0x10000, 0);
	h.replace(0xA0, 4, "TEST"); h.replace(0xAC, 4, code); h[0xB2] = (char)0x96; h[0xBD] = sum;
	put(p, h);
}
// A journal as SafeSave writes it.
static std::string chk(bool writing, const std::string &save, const std::string &bak, unsigned t)
{
	unsigned j[128] = { 0x44695331, writing, (unsigned)save.size(), (unsigned)crc32(0, (const Bytef *)save.data(), save.size()),
		(unsigned)bak.size(), (unsigned)crc32(0, (const Bytef *)bak.data(), bak.size()), t, t };
	j[127] = crc32(0, (const Bytef *)j, 127 * 4);
	return std::string((const char *)j, sizeof(j));
}

static void test_new_version(const std::string &outDir)
{
	const std::string sd = outDir + "/newver", games = sd + "/DiiS/games/", ds = sd + "/mod.nds", gba = sd + "/mod.gba";
	const std::string A = games + "AZEE-1111 Old/", B = games + "AZEE-2222 mod/", ini = "rom=" + ds + "\n";
	const std::string save(70000, 'S'), other(70000, 'O');
	auto fresh = [&]() { rm_rf(sd); mkdir(sd.c_str(), 0777); libInit((sd + "/DiiS").c_str(), ""); };
	auto old = [&](const char *id, const std::string &s, long t, const std::string &extra = "") {
		const std::string d = games + id + "/";
		mkdir(d.c_str(), 0777);
		put(d + "game.ini", "id=x\n" + ini + extra, t);
		if (!s.empty()) put(d + "save.dsv", s, t);
		return d;
	};
	LibLaunch L;
	auto said = [&](const char *t) { for (size_t i = 0; i < L.messages.size(); i++) if (L.messages[i].find(t) != std::string::npos) return true; return false; };

	// The usual case: save, settings, buttons and cheats go along, states stay, the old folder is not touched.
	auto setup = [&]() {
		fresh();
		old("AZEE-1111 Old", save, 1000000000, "layout=3\nlayouts_off=6\nslot2=ControllerPak\nbuttons_gamecube=A:B B:A\ntiming=Relaxed\nold_version=None\n");
		put(A + "cheats.txt", "my cheat"); put(A + "cheats_on.txt", "on"); put(A + "state0.ds0", "state");
		put(A + "save.dsv.bak", other); put(A + "save.dsv.chk", chk(false, save, other, 1));
		put_ds(ds, "AZEE", 0x2222);
	};
	auto taken = [&]() {
		LibGameSettings s;
		return slurp(B + "save.dsv") == save && libLoadGameSettings(B, s) && s.layout == 3 && s.layoutsOff == 6 && s.slot2 == "ControllerPak" &&
		       s.timing == LIB_TIMING_RELAXED && s.ownButtons[BK_GC] && slurp(B + "cheats.txt") == "my cheat" && slurp(B + "cheats_on.txt") == "on" && !exists(B + "state0.ds0");
	};
	setup();
	const std::string before = snapshot(A);
	CHECK(libPrepareLaunch(ds.c_str(), L) && L.dir == B && taken() && L.game.layout == 3 && L.timing == LIB_TIMING_RELAXED);
	CHECK(L.messages.size() == 1 && said("save and settings copied") && said("Save states stay"));
	CHECK(L.game.oldVersion == "AZEE-1111" && slurp(B + "game.ini").find("id=AZEE-2222") != std::string::npos && !exists(B + "save.dsv.bak"));
	SafeSave ss;
	CHECK(ss.begin((B + "save.dsv").c_str()) && ss.wrote(save.data(), save.size()));
	CHECK(snapshot(A) == before);
	// The second start does nothing, also after the player deleted the save to start again, and after a change in the menu.
	put(B + "save.dsv", other);
	CHECK(libPrepareLaunch(ds.c_str(), L) && L.messages.empty() && slurp(B + "save.dsv") == other);
	L.game.layout = 1;
	CHECK(libSaveGameSettings(L.dir, L.info, ds.c_str(), L.game));
	remove((B + "save.dsv").c_str()); remove((B + "save.dsv.chk").c_str());
	CHECK(libPrepareLaunch(ds.c_str(), L) && L.messages.empty() && !exists(B + "save.dsv") && L.game.layout == 1);
	CHECK(snapshot(A) == before);

	// The power goes at every step; the next start ends the same.
	int cuts = 0;
	for (;; cuts++) {
		setup();
		fflush(stdout);
		const pid_t p = fork();
		if (!p) { s_ops = 0; s_cutAt = cuts; libPrepareLaunch(ds.c_str(), L); _exit(0); }
		int st;
		waitpid(p, &st, 0);
		CHECK(snapshot(A) == before);
		const std::string half = slurp(B + "save.dsv");
		CHECK(half.empty() || half == save);
		CHECK(libPrepareLaunch(ds.c_str(), L) && taken() && snapshot(A) == before);
		CHECK(libPrepareLaunch(ds.c_str(), L) && L.messages.empty() && taken());
		if (WEXITSTATUS(st) != 77) break;
	}
	CHECK(cuts > 15);
	printf("new version: %d power cuts\n", cuts);

	// The game's page opened before the first start: settings at once, the save at the start. A setting changed there stays.
	setup();
	libConfig().folders.clear();
	LibFolder f = { sd, false };
	libConfig().folders.push_back(f);
	libScan(true);
	CHECK(libGames().size() == 1 && libGames()[0].dir.empty());
	libTakeOldSettings(libGames()[0]);
	LibGameSettings s;
	CHECK(libGames()[0].dir == B && libLoadGameSettings(B, s) && s.layout == 3 && !exists(B + "save.dsv"));
	s.timing = LIB_TIMING_EXACT; s.layout = 2;
	CHECK(libSaveGameOverrides(libGames()[0], s));
	libTakeOldSettings(libGames()[0]);
	CHECK(libPrepareLaunch(ds.c_str(), L) && L.game.layout == 2 && L.timing == LIB_TIMING_EXACT && slurp(B + "save.dsv") == save && slurp(B + "cheats_on.txt") == "on");
	CHECK(L.messages.size() == 1 && said(": save and settings copied") && snapshot(A) == before);

	// A save, its backup alone, or a savestate is there: nothing is taken over.
	const char *const have[] = { "save.dsv", "save.dsv.bak", "state3.ds3" };
	for (int i = 0; i < 3; i++) {
		setup();
		mkdir(B.c_str(), 0777);
		put(B + have[i], other);
		put(B + "game.ini", ini + "layout=1\n");
		CHECK(libPrepareLaunch(ds.c_str(), L) && L.messages.empty() && L.game.layout == 1 && slurp(B + have[i]) == other && L.game.oldVersion == "None");
		CHECK(i == 0 || !exists(B + "save.dsv"));
	}
	// A folder with settings only, and one with an empty save: they get the save.
	setup();
	mkdir(B.c_str(), 0777);
	put(B + "game.ini", ini + "layout=1\n"); put(B + "save.dsv", "");
	CHECK(libPrepareLaunch(ds.c_str(), L) && said(": save copied") && L.game.layout == 1 && slurp(B + "save.dsv") == save);

	// Another path, another game code, no game code: nothing.
	setup();
	const std::string renamed = sd + "/mod2.nds";
	rename(ds.c_str(), renamed.c_str());
	CHECK(libPrepareLaunch(renamed.c_str(), L) && L.messages.empty() && L.game.layout == 0 && !exists(B + "save.dsv"));
	setup();
	put_ds(ds, "AZEP", 0x2222);
	CHECK(libPrepareLaunch(ds.c_str(), L) && L.messages.empty() && !exists(L.dir + "save.dsv"));
	fresh();
	old("####-1111", save, 1);
	put_ds(ds, "####", 0x2222);
	CHECK(libPrepareLaunch(ds.c_str(), L) && L.messages.empty() && !exists(L.dir + "save.dsv"));

	// Several: the one used last (by any file of it), but one without a save only if none has any.
	fresh();
	old("AZEE-1111", other, 1000000000); old("AZEE-3333", save, 1000000010); old("AZEE-4444", other, 1000000005); old("AZEE-5555", "", 1000000020);
	put_ds(ds, "AZEE", 0x2222);
	CHECK(libPrepareLaunch(ds.c_str(), L) && slurp(B + "save.dsv") == save && L.game.oldVersion == "AZEE-3333" && !said("states"));
	fresh();
	old("AZEE-1111", "", 1000000000, "layout=1\n"); old("AZEE-3333", "", 1000000010, "layout=2\n");
	put_ds(ds, "AZEE", 0x2222);
	CHECK(libPrepareLaunch(ds.c_str(), L) && L.game.layout == 2 && said(": settings copied") && !exists(B + "save.dsv"));

	// The old version's save was cut while it was written: its backup, and the old folder stays as it is.
	setup();
	put(A + "save.dsv", std::string(70000, '?'), 1000000000); put(A + "save.dsv.chk", chk(true, save, other, 1000000000));
	const std::string broken = snapshot(A);
	CHECK(libPrepareLaunch(ds.c_str(), L) && slurp(B + "save.dsv") == other && snapshot(A) == broken);
	CHECK(ss.begin((B + "save.dsv").c_str()) && slurp(B + "save.dsv") == other);
	// and its game.ini
	setup();
	rename((A + "game.ini").c_str(), (A + "game.ini.tmp").c_str()); put(A + "game.ini", "");
	const std::string brokenIni = snapshot(A);
	CHECK(libPrepareLaunch(ds.c_str(), L) && taken() && snapshot(A) == brokenIni);

	// GBA: the file the game reads. A DS game with the same code is not it.
	const char *const names[] = { "save.eeprom.sav", "save.sav" };
	for (int i = 0; i < 2; i++) {
		fresh();
		old("AZEE-1111", other, 2000000000);
		const std::string d = old("AZEE-7C Old", "", 1000000000, "tv240=On\n");
		put(d + "game.ini", "rom=" + gba + "\ntv240=On\n");
		put(d + names[i], save); put(d + names[i] + ".chk", chk(false, save, "", 1));
		if (i == 0) put(d + "save.sav", other);
		put_gba(gba, "AZEE", 0x55);
		const std::string b4 = snapshot(d);
		CHECK(libPrepareLaunch(gba.c_str(), L) && L.dir == games + "AZEE-55 TEST/" && L.tv240 == LIB_TV240_ON && slurp(L.dir + names[i]) == save && said("save and settings"));
		CHECK((i == 1 || !exists(L.dir + "save.sav")) && snapshot(d) == b4);
		CHECK(ss.begin((L.dir + names[i]).c_str()) && ss.wrote(save.data(), save.size()));
		CHECK(libPrepareLaunch(gba.c_str(), L) && L.messages.empty());
	}
	rm_rf(sd);
}

int main(int argc, char **argv)
{
	char abs[4096];
	const char *rd = argc > 1 ? argv[1] : "../../testdata";
	const std::string romDir = realpath(rd, abs) ? abs : rd;   // symlink targets must be absolute
	const std::string outDir = argc > 2 ? argv[2] : "../benchmark/results/library-test";
	mkdir(outDir.c_str(), 0777);

	test_crc_and_clean();
	test_png_roundtrip();
	test_pace();
	test_args();
	test_buttons();
	std::vector<Probed> probed;
	dump_roms(romDir, outDir, probed);
	test_library(romDir, outDir, probed);
	test_new_version(outDir);

	if (g_failures) {
		printf("\n%d check(s) FAILED\n", g_failures);
		return 1;
	}
	printf("all library tests passed (icons in %s)\n", outDir.c_str());
	return 0;
}
