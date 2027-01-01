// stateCheck() (source/state_check.h) on made and on real savestates: whole, cut at many lengths, bytes changed at many
// places, other versions, the other kind of game. A changed file may only pass if it loads as the whole one does.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <zlib.h>
#include "state_check.h"

typedef std::vector<unsigned char> Bytes;

struct Src { const Bytes *f; size_t at, stop; unsigned char *kept; unsigned len; };   // stop: reads past it fail (a card error)
static bool readSrc(void *ctx, void *dst, unsigned n)
{
	Src &s = *(Src *)ctx;
	if (s.at + n > s.f->size() || s.at + n > s.stop) return false;
	memcpy(dst, s.f->data() + s.at, n);
	s.at += n;
	return true;
}
static unsigned char *keepSrc(void *ctx, unsigned len)
{
	Src &s = *(Src *)ctx;
	if (!len || len >= 16 * 1024 * 1024) return 0;
	s.len = len;
	return s.kept = (unsigned char *)malloc(len);   // exactly len: a byte past it is the sanitizer's to find
}
static int failures;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failures++; } } while (0)

static Bytes inflated(const Bytes &f);

// Both ways, with and without the inflated copy: the same answer, and a good state's copy is what zlib makes of it.
static StateCheck check(const Bytes &f, bool gba, size_t stop = ~(size_t)0)
{
	Src s = { &f, 0, stop, 0, 0 };
	const StateCheck r = stateCheck(readSrc, &s, (unsigned)f.size(), gba);
	Src k = { &f, 0, stop, 0, 0 };
	CHECK(stateCheck(readSrc, &k, (unsigned)f.size(), gba, keepSrc) == r);
	if (r == STATE_CHECK_OK && k.kept) CHECK(inflated(f) == Bytes(k.kept, k.kept + k.len));
	free(k.kept);
	return r;
}

static void put32(Bytes &b, unsigned v) { for (int i = 0; i < 4; i++) b.push_back(v >> (8 * i)); }
static unsigned get32(const Bytes &b, size_t at) { return b[at] | b[at + 1] << 8 | b[at + 2] << 16 | (unsigned)b[at + 3] << 24; }

struct Chunk { unsigned id, size, first; };   // first: its first word
static Bytes payload(const std::vector<Chunk> &chunks, bool end = true)
{
	Bytes p;
	for (const Chunk &c : chunks) {
		put32(p, c.id);
		put32(p, c.size);
		for (unsigned i = 0; i < c.size; i++) p.push_back(i < 4 ? c.first >> (8 * i) : (unsigned char)(rand() >> 7));
	}
	if (end) put32(p, 0xFFFFFFFF);
	return p;
}
static Bytes file(const Bytes &p, bool packed, unsigned version = 12)
{
	Bytes f;
	const char magic[16] = "DeSmuME SState\0";
	f.insert(f.end(), magic, magic + 16);
	put32(f, version);
	put32(f, 1);
	if (packed) {
		uLongf n = compressBound(p.size());
		Bytes z(n);
		compress2(z.data(), &n, p.data(), p.size(), Z_DEFAULT_COMPRESSION);
		put32(f, p.size());
		put32(f, n);
		f.insert(f.end(), z.begin(), z.begin() + n);
	} else {
		put32(f, p.size() + 32);
		put32(f, 0xFFFFFFFF);
		f.insert(f.end(), p.begin(), p.end());
	}
	return f;
}

static Bytes inflated(const Bytes &f)
{
	const unsigned len = get32(f, 24), comprlen = get32(f, 28);
	if (comprlen == 0xFFFFFFFF) return Bytes(f.begin() + 32, f.end());
	Bytes p(len ? len : 1);
	uLongf n = len;
	if (comprlen > f.size() - 32 || uncompress(p.data(), &n, f.data() + 32, comprlen) != Z_OK || n != len) return Bytes();
	p.resize(n);
	return p;
}

// cuts and changed bytes of a good file
static void damage(const Bytes &good, bool gba, int cuts, int flips)
{
	const bool packed = get32(good, 28) != 0xFFFFFFFF;
	const Bytes whole = inflated(good);
	const size_t n = good.size();
	int accepted = 0;
	for (int i = 0; i < cuts; i++) {
		const size_t len = i < 80 && i < (int)n ? i : i < 160 && (size_t)(i - 79) < n ? n - (i - 79) : (size_t)rand() % n;
		const Bytes cut(good.begin(), good.begin() + len);
		if (check(cut, gba) == STATE_CHECK_OK) accepted++;
	}
	CHECK(accepted == 0);
	for (int i = 0; i < flips; i++) {
		Bytes f = good;
		const size_t at = i < 64 ? i % n : i < 128 ? n - 1 - (i - 64) % n : (size_t)rand() % n;
		f[at] ^= i & 1 ? 0xFF : 1 << (rand() % 8);
		if (check(f, gba) != STATE_CHECK_OK) continue;
		if (!packed) continue;                            // no checksum there: only the chunk list is looked at
		if (at >= 20 && at < 24) continue;                // the emulator's version, which the load does not use either
		if (inflated(f) != whole) { printf("changed byte %zu of %zu passes\n", at, n); accepted++; }
	}
	CHECK(accepted == 0);
}

int main(int argc, char **argv)
{
	srand(1);
	const std::vector<Chunk> ds = { {1, 40, 0}, {2, 40, 0}, {3, 600, 0}, {4, 100000, 0}, {5, 20, 0}, {51, 200, 3}, {60, 30, 0}, {61, 5000, 4},
	                                {7, 3000, 1}, {8, 900, 5}, {81, 28, 1}, {90, 100000, 0}, {91, 40000, 4}, {110, 9000, 0}, {120, 50, 0} };
	std::vector<Chunk> gba = ds, slot2 = ds, old = ds;
	gba.push_back({200, 4000, 0}); gba.push_back({201, 700, 4});
	slot2.push_back({130, 12, 0});
	old.erase(old.begin() + 10);                              // (no microphone chunk yet)
	old[5].first = 0;
	for (int packed = 0; packed < 2; packed++) {
		const Bytes d = file(payload(ds), packed), g = file(payload(gba), packed);
		CHECK(check(d, false) == STATE_CHECK_OK);
		CHECK(check(g, true) == STATE_CHECK_OK);
		CHECK(check(file(payload(slot2), packed), false) == STATE_CHECK_OK);
		CHECK(check(file(payload(old), packed), false) == STATE_CHECK_OK);
		CHECK(check(d, true) == STATE_CHECK_BAD);             // the other kind of game
		CHECK(check(g, false) == STATE_CHECK_BAD);
		CHECK(check(file(payload(ds), packed, 11), false) == STATE_CHECK_VERSION);
		CHECK(check(file(payload(ds), packed, 13), false) == STATE_CHECK_VERSION);
		CHECK(check(file(payload(ds, false), packed), false) == STATE_CHECK_BAD);     // no end mark
		CHECK(check(file(payload({}), packed), false) == STATE_CHECK_BAD);
		std::vector<Chunk> c = ds; c.push_back({100, 8, 0});
		CHECK(check(file(payload(c), packed), false) == STATE_CHECK_BAD);             // unknown chunk
		c = ds; c[5].first = 4;
		CHECK(check(file(payload(c), packed), false) == STATE_CHECK_VERSION);
		c = gba; c.back().first = 5;
		CHECK(check(file(payload(c), packed), true) == STATE_CHECK_VERSION);
		Bytes p = payload(ds); p[4] = p[5] = p[6] = 0xFF;                             // a size past the end
		CHECK(check(file(p, packed), false) == STATE_CHECK_BAD);
		if (packed)
			for (int by : { -100000, -4, -1, 1, 4, 100000 }) {
				Bytes f = d;                                                           // the header's length is wrong
				const unsigned len = get32(f, 24) + by;
				for (int i = 0; i < 4; i++) f[24 + i] = len >> (8 * i);
				CHECK(check(f, false) == STATE_CHECK_BAD);
			}
		CHECK(check(d, false, 10) == STATE_CHECK_READ);
		CHECK(check(d, false, d.size() / 2) == STATE_CHECK_READ);
		CHECK(check(Bytes(), false) == STATE_CHECK_BAD);
		CHECK(check(Bytes(d.size(), 0), false) == STATE_CHECK_BAD);
		damage(d, false, 1500, 4000);
		damage(g, true, 500, 1000);
	}
	int real = 0;
	for (int i = 1; i < argc; i++) {
		FILE *f = fopen(argv[i], "rb");
		if (!f) { printf("cannot open %s\n", argv[i]); failures++; continue; }
		Bytes b;
		unsigned char buf[65536];
		for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0; ) b.insert(b.end(), buf, buf + n);
		fclose(f);
		const bool isGba = check(b, false) != STATE_CHECK_OK && check(b, true) == STATE_CHECK_OK;
		const StateCheck r = check(b, isGba);
		if (r != STATE_CHECK_OK) {
			const std::string empty = b.empty() ? " (empty file)" : "";
			printf("refused (%d): %s%s\n", r, argv[i], empty.c_str());
			failures++;
			continue;
		}
		CHECK(check(b, !isGba) == STATE_CHECK_BAD);
		if (real++ % 25 == 0) damage(b, isGba, 200, 60);
	}
	printf("%d real states accepted\n", real);
	printf(failures ? "%d FAILURES\n" : "all passed\n", failures);
	return failures != 0;
}
