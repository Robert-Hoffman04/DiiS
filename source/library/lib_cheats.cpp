/****************************************************************************
 * DiiS - lib_cheats.cpp   (see lib_cheats.h)
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include "lib_cheats.h"
#include "library.h"
#include "../safe_file.h"
#include "../cheat_ar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <map>
#include <zlib.h>

#define MAX_ITEMS 20000
#define MAX_TEXT (1024 * 1024)       // cheats.txt
#define MAX_PART (4 * 1024 * 1024)   // one game in usrcheat.dat

LibCheats::LibCheats() : sawDat(false), otherVersion(false), raw(0), rawLen(0) {}
LibCheats::~LibCheats() { free(raw); }

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// Room for n more bytes at raw + rawLen, zeroed; NULL: no memory.
uint8_t *LibCheats::grow(uint32_t n)
{
	uint8_t *r = (uint8_t *)realloc(raw, rawLen + n);
	if (!r) return 0;
	raw = r;
	memset(raw + rawLen, 0, n);
	return raw + rawLen;
}

void LibCheats::code(int i, std::vector<uint32_t> &w) const
{
	w.resize(items[i].lines * 2);
	for (size_t k = 0; k < w.size(); k++) w[k] = le32(raw + items[i].code + k * 4);
}

// The ids, and which cheats cannot run. The same name again gets another id.
void LibCheats::finish()
{
	std::map<uint32_t, uint32_t> seen;
	uint32_t folder = 0;
	std::vector<uint32_t> w;
	for (size_t i = 0; i < items.size(); i++) {
		LibCheat &c = items[i];
		const char *n = name(i);
		if (c.flags & CHEAT_FOLDER) { folder = crc32(0, (const Bytef *)n, strlen(n) + 1); continue; }
		c.id = crc32(c.flags & CHEAT_IN_FOLDER ? folder : 0, (const Bytef *)n, strlen(n));
		c.id += seen[c.id]++ * 0x9E3779B1u;
		if (c.lines > AR_MAX_LINES) c.flags |= CHEAT_BAD;
		if (c.flags & CHEAT_BAD) continue;
		code(i, w);
		if (!arCheck(w.data(), c.lines)) c.flags |= CHEAT_BAD;
	}
}

//---------------------------------------------------------------------------
// usrcheat.dat, all little-endian:
//   0x000 "R4 CheatCode", 0x4C: text encoding
//   0x100 index: game code, CRC32, offset of the game's part, 0; ends with offset 0
//   part: name\0 to 4 bytes; entry count (low 28 bits); 8 words of master code; entries:
//     folder  0x10nnnnnn (0x11nnnnnn: only one on), n cheats follow; name\0 note\0 to 4 bytes
//     cheat   0x0fnnnnnn, n words follow; name\0 note\0 to 4 bytes; code length in words, code
//---------------------------------------------------------------------------
enum Encoding { ENC_UTF8, ENC_GBK, ENC_SJIS, ENC_OTHER };

static bool validUtf8(const uint8_t *p)
{
	while (*p) {
		int n = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1;
		if (n < 0) return false;
		for (p++; n; n--, p++)
			if ((*p & 0xC0) != 0x80) return false;
	}
	return true;
}

// To UTF-8, in place (never longer). Of the double-byte sets only the wide Latin letters are kept: the menu's font has no Chinese or Japanese.
static void toUtf8(uint8_t *s, Encoding e)
{
	const uint8_t *p = s;
	uint8_t *d = s;
	if (e == ENC_UTF8 || validUtf8(s)) return;
	while (*p) {
		const uint8_t a = *p++;
		if (a < 0x80) { *d++ = a; continue; }
		if (!*p || (e == ENC_SJIS && a >= 0xA1 && a <= 0xDF)) { *d++ = '?'; continue; }
		const uint8_t b = *p++;
		uint8_t o = '?';
		if (e == ENC_GBK) {
			if (a == 0xA3 && b >= 0xA1 && b <= 0xFE) o = b - 0x80;
			else if (a == 0xA1 && b == 0xA1) o = ' ';
		} else if (e == ENC_SJIS && a == 0x82) {
			if (b >= 0x4F && b <= 0x58) o = b - 0x4F + '0';
			else if (b >= 0x60 && b <= 0x79) o = b - 0x60 + 'A';
			else if (b >= 0x81 && b <= 0x9A) o = b - 0x81 + 'a';
		} else if (e == ENC_SJIS && a == 0x81 && b == 0x40) {
			o = ' ';
		}
		*d++ = o;
	}
	*d = 0;
}

static void oneLine(char *s)
{
	for (; *s; s++)
		if ((uint8_t)*s < ' ') *s = ' ';
}

bool LibCheats::loadDat(const char *file, const uint8_t gameCode[4], uint32_t crc)
{
	FILE *f = fopen(file, "rb");
	if (!f) return false;
	uint8_t buf[4096];
	if (fread(buf, 1, 0x100, f) != 0x100 || memcmp(buf, "R4 CheatCode", 12)) { fclose(f); return false; }
	sawDat = true;
	static const uint8_t kEnc[3][4] = { { 0x55, 0x73, 0x41, 0x59 }, { 0xD5, 0x53, 0x41, 0x59 }, { 0x75, 0x53, 0x41, 0x59 } };
	Encoding enc = le32(buf + 0x4C) ? ENC_OTHER : ENC_GBK;
	for (int e = 0; e < 3; e++)
		if (!memcmp(buf + 0x4C, kEnc[e], 4)) enc = (Encoding)e;
	fseek(f, 0, SEEK_END);
	const uint32_t size = (uint32_t)ftell(f);

	// The game's part, then its end: the next higher offset.
	uint32_t pos = 0, end = size;
	bool other = false;
	for (int pass = 0; pass < 2 && (!pass || pos); pass++) {
		uint32_t at = 0x100;
		fseek(f, at, SEEK_SET);
		for (bool more = true; more; ) {
			const size_t n = fread(buf, 16, sizeof(buf) / 16, f);
			if (n < sizeof(buf) / 16) more = false;
			for (size_t i = 0; i < n; i++, at += 16) {
				const uint8_t *e = buf + i * 16;
				const uint32_t o = le32(e + 8);
				if (!o || (pass && at >= pos)) { more = false; break; }
				if (pass) {
					if (o > pos && o < end) end = o;
				} else if (!memcmp(e, gameCode, 4)) {
					if (le32(e + 4) == crc) { pos = o; more = false; break; }
					other = true;
				}
			}
		}
	}
	if (!pos || pos >= size) { otherVersion |= other; fclose(f); return false; }
	otherVersion = false;
	uint32_t len = end - pos;
	if (len > MAX_PART) len = MAX_PART;
	rawLen = (rawLen + 3) & ~3u;
	uint8_t *p = grow(len + 4);              // (four zero bytes end the last text)
	if (!p) { fclose(f); return false; }
	fseek(f, pos, SEEK_SET);
	len = fread(p, 1, len, f);
	fclose(f);

	const uint32_t base = rawLen;
	const size_t first = items.size();
	rawLen += len + 4;
	uint32_t o = (strlen((char *)p) + 4) & ~3u;
	if (o + 36 > len) return false;
	const uint32_t count = le32(p + o) & 0x0FFFFFFF;
	o += 36;
	uint32_t inFolder = 0;
	bool have = false;
	items.reserve(first + (count < len / 12 ? count : len / 12));
	for (uint32_t k = 0; k < count && o + 8 <= len && items.size() < MAX_ITEMS; k++) {
		const uint32_t head = le32(p + o);
		const uint32_t nm = o + 4, nt = nm + strlen((char *)p + nm) + 1;
		if (nt >= len) break;
		const uint32_t after = (nt + strlen((char *)p + nt) + 4) & ~3u;
		LibCheat c;
		memset(&c, 0, sizeof(c));
		c.name = base + nm;
		c.note = base + nt;
		if (head >> 28 & 1) {
			c.flags = CHEAT_FOLDER | (head >> 24 & 1 ? CHEAT_ONE : 0);
			inFolder = head & 0x00FFFFFF;
			o = after;
		} else {
			if (after + 4 > len) break;
			const uint32_t words = le32(p + after);
			o += ((head & 0x00FFFFFF) + 1) * 4;
			if (o <= nm) break;
			c.flags = inFolder ? CHEAT_IN_FOLDER : 0;
			if (inFolder) inFolder--;
			c.code = base + after + 4;
			c.lines = words / 2;
			if (words > (len - after - 4) / 4) break;
			if (!c.lines) c.flags |= CHEAT_BAD;   // (only a heading in some databases)
			have = true;
		}
		toUtf8(p + nm, enc);
		toUtf8(p + nt, enc);
		oneLine((char *)p + nm);
		items.push_back(c);
	}
	finish();
	return have;
}

//---------------------------------------------------------------------------
// cheats.txt
//---------------------------------------------------------------------------
// Code words of a line: their number, 0 = it is a name, -1 = meant as a code but wrong.
static int codeLine(const char *s, std::vector<uint32_t> &w)
{
	uint32_t v[16];
	int n = 0, digits = 0, tokens = 0, maxLen = 0;
	bool good = true;
	while (*s && *s != ';' && *s != '#' && strncmp(s, "//", 2)) {
		if (isspace((uint8_t)*s)) { s++; continue; }
		int len = 0;
		uint32_t x = 0;
		for (; *s && !isspace((uint8_t)*s) && *s != ';' && *s != '#'; s++) {
			const int c = toupper((uint8_t)*s);
			const int h = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
			if (h < 0 && c != 'O' && c != 'X') return 0;   // (typing errors)
			if (h < 0) good = false;
			x = x << 4 | (h & 15);
			if (++len % 8 == 0 && n < 16) v[n++] = x;
		}
		tokens++;
		digits += len;
		if (len > maxLen) maxLen = len;
		good = good && len % 8 == 0;
	}
	if (tokens > 0 && maxLen >= 7 && digits >= 12) {
		if (!good || n % 2 || digits > 128) return -1;
		w.insert(w.end(), v, v + n);
		return n;
	}
	return 0;
}

bool LibCheats::loadText(const char *file)
{
	FILE *f = fopen(file, "rb");
	if (!f) return false;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size > MAX_TEXT) size = MAX_TEXT;
	char *in = (char *)malloc(size + 1);
	// No cheat gets longer: 18 characters of code are 8 bytes, a name's line end is its 0; 16 for the alignments' and notes' first.
	uint8_t *out = in ? grow(size * 2 + 32) : 0;
	if (!out) { free(in); fclose(f); return false; }
	in[fread(in, 1, size, f)] = 0;
	fclose(f);

	const size_t first = items.size();
	uint32_t n = rawLen;
	raw[n++] = 0;                            // the empty note
	const uint32_t none = n - 1;
	std::vector<uint32_t> w;
	std::string note;
	bool inFolder = false, open = false;
	int lineNo = 0;
	char *s = in;
	if (!memcmp(s, "\xEF\xBB\xBF", size < 3 ? size : 3) && size >= 3) s += 3;
	for (bool last = false; !last; ) {
		char *e = s + strcspn(s, "\n"), *next = e + 1;
		last = !*e;
		*e = 0;
		lineNo++;
		while (isspace((uint8_t)*s)) s++;
		while (e > s && isspace((uint8_t)e[-1])) *--e = 0;
		const int nc = *s ? codeLine(s, w) : 0;
		const bool isNote = !strncasecmp(s, "Note:", 5);
		const bool comment = !*s || *s == '#' || *s == ';' || !strncmp(s, "//", 2);
		if (nc && open) {
			LibCheat &c = items.back();
			if (nc < 0 && !c.badLine) { c.badLine = lineNo; c.flags |= CHEAT_BAD; }
		} else if (isNote && items.size() > first) {
			s += 5;
			while (isspace((uint8_t)*s)) s++;
			if (!note.empty()) note += ' ';
			note += s;
		}
		const bool starts = !nc && !isNote && !comment;
		if ((starts || last) && items.size() > first) {   // the last entry is complete
			LibCheat &c = items.back();
			if (!note.empty()) {
				c.note = n;
				memcpy(raw + n, note.c_str(), note.size() + 1);
				n += note.size() + 1;
			}
			if (open) {
				n = (n + 3) & ~3u;
				c.code = n;
				c.lines = w.size() / 2;
				for (size_t k = 0; k < w.size(); k++, n += 4)
					for (int b = 0; b < 4; b++) raw[n + b] = w[k] >> (b * 8);
				if (w.empty()) c.flags |= CHEAT_BAD;
			}
			note.clear();
			open = false;
		}
		if (!open) w.clear();
		if (starts && items.size() < MAX_ITEMS) {
			LibCheat c;
			memset(&c, 0, sizeof(c));
			c.note = none;
			if (*s == '[') {
				char *r = strchr(++s, ']');
				if (r) *r++ = 0;
				inFolder = *s != 0;
				c.flags = CHEAT_FOLDER;
				while (r && isspace((uint8_t)*r)) r++;
				if (r && !strcasecmp(r, "one")) c.flags |= CHEAT_ONE;
			} else {
				open = true;
				c.flags = inFolder ? CHEAT_IN_FOLDER : 0;
			}
			if (*s) {
				oneLine(s);
				c.name = n;
				strcpy((char *)raw + n, s);
				n += strlen(s) + 1;
				items.push_back(c);
			}
		}
		s = next;
	}
	free(in);
	rawLen = n;
	finish();
	return items.size() > first;
}

//---------------------------------------------------------------------------
void LibCheats::load(const LibRomInfo &info, const char *rom, const char *dir)
{
	items.clear();
	free(raw);
	raw = 0;
	rawLen = 0;
	sawDat = otherVersion = false;
	gameId.clear();
	if (info.isGba) return;
	uint8_t head[512];
	FILE *f = fopen(rom, "rb");
	const bool ok = f && fread(head, 1, sizeof(head), f) == sizeof(head);
	if (f) fclose(f);
	if (!ok) return;
	const uint32_t crc = crc32(0, head, sizeof(head));
	char id[20];
	snprintf(id, sizeof(id), "%.4s %08X", (const char *)head + 12, (unsigned)crc);
	gameId = id;

	std::vector<std::string> roots;          // the devices, each once
	roots.push_back(libRoot().substr(0, libRoot().rfind('/')));
	for (int i = 0; i < 2; i++) {
		const char *d = i ? "usb:" : "sd:";
		if (roots[0] != d) roots.push_back(d);
	}
	bool text = *dir && loadText((std::string(dir) + "cheats.txt").c_str());
	for (size_t i = 0; i < roots.size() && !text; i++) {
		const std::string g = libFindGameDir(info.id, roots[i] + "/DiiS/games");
		text = !g.empty() && g != dir && loadText((g + "cheats.txt").c_str());
	}
	static const char *const kDat[3] = { "/DiiS/usrcheat.dat", "/_nds/TWiLightMenu/extras/usrcheat.dat", "/_nds/usrcheat.dat" };
	bool dat = false;
	for (size_t i = 0; i < roots.size() * 3 && !dat; i++)
		dat = loadDat((roots[i / 3] + kDat[i % 3]).c_str(), head + 12, crc);
	readKept(dir);
}

//---------------------------------------------------------------------------
// On / off
//---------------------------------------------------------------------------
bool LibCheats::set(int i, bool on)
{
	if (items[i].flags & (CHEAT_FOLDER | CHEAT_BAD)) return false;
	if (on && (items[i].flags & CHEAT_IN_FOLDER)) {
		int f = i;
		while (!(items[f].flags & CHEAT_FOLDER)) f--;
		if (items[f].flags & CHEAT_ONE)
			for (size_t k = f + 1; k < items.size() && (items[k].flags & CHEAT_IN_FOLDER); k++) items[k].flags &= ~CHEAT_ON;
	}
	items[i].flags = (items[i].flags & ~CHEAT_ON) | (on ? CHEAT_ON : 0);
	return true;
}

void LibCheats::allOff()
{
	for (size_t i = 0; i < items.size(); i++) items[i].flags &= ~CHEAT_ON;
}

int LibCheats::countOn() const
{
	int n = 0;
	for (size_t i = 0; i < items.size(); i++) n += on(i);
	return n;
}

int LibCheats::countOn(int folder) const
{
	int n = 0;
	for (size_t i = folder + 1; i < items.size() && (items[i].flags & CHEAT_IN_FOLDER); i++) n += on(i);
	return n;
}

#define KEPT "cheats_on.txt"

bool LibCheats::save(const char *dir) const
{
	const std::string p = std::string(dir) + KEPT;
	if (!countOn()) {
		return sfRemove(p.c_str());
	}
	std::string s = "# The cheats that are on (written by DiiS)\n";
	const char *folder = "";
	for (size_t i = 0; i < items.size(); i++) {
		if (items[i].flags & CHEAT_FOLDER) folder = name(i);
		if (!on(i)) continue;
		const bool in = items[i].flags & CHEAT_IN_FOLDER;
		char id[12];
		snprintf(id, sizeof(id), "%08X ", (unsigned)items[i].id);
		s += id;
		if (in) s += std::string(folder) + " / ";
		s += std::string(name(i)) + "\n";
	}
	return sfReplace(p.c_str(), s.data(), s.size());
}

static void keptIds(const char *dir, std::vector<uint32_t> &ids)
{
	const std::string p = std::string(dir) + KEPT;
	struct stat st;
	FILE *f = *dir && sfStat(p.c_str(), &st) ? fopen(p.c_str(), "rb") : 0;
	if (!f) return;
	char line[256];
	bool start = true;
	while (fgets(line, sizeof(line), f)) {
		char *e;
		const uint32_t id = strtoul(line, &e, 16);
		if (start && e == line + 8) ids.push_back(id);
		start = strchr(line, '\n') != 0;
	}
	fclose(f);
}

int LibCheats::countKept(const char *dir)
{
	std::vector<uint32_t> ids;
	keptIds(dir, ids);
	return ids.size();
}

void LibCheats::readKept(const char *dir)
{
	std::vector<uint32_t> ids;
	keptIds(dir, ids);
	for (size_t i = 0; i < items.size() && !ids.empty(); i++)
		for (size_t k = 0; k < ids.size(); k++)
			if (items[i].id == ids[k] && !(items[i].flags & CHEAT_FOLDER)) set(i, true);
}
