/****************************************************************************
 * DiiS - state_check.cpp   (see state_check.h; tested by tools/state-test)
 *
 * Refuses nothing that savestate_load() (saves.cpp) takes and that a DiiS
 * wrote: a new chunk, or a newer version of one, needs its line here.
 ***************************************************************************/
#pragma GCC optimize ("O2")
#include "state_check.h"

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

namespace {

const unsigned HEADER = 32, VERSION = 12, END = 0xFFFFFFFFu;
const unsigned IN_SIZE = 16 * 1024, OUT_SIZE = 64 * 1024;

// The chunks of writechunks(), a bit each in `seen`.
const unsigned kChunks[] = { 1, 2, 3, 4, 5, 51, 60, 61, 7, 8, 81, 90, 91, 110, 120, 130, 200, 201 };
const unsigned kCount = sizeof(kChunks) / sizeof(kChunks[0]);

static unsigned le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

// The chunk list, fed in pieces of any size.
struct Walk {
	unsigned left;             // of the payload, from here to its end
	unsigned skip;             // of the chunk at hand
	unsigned seen;
	unsigned char b[4];
	unsigned have, want;       // bytes of b; what b is: the id, the size or the chunk's version
	unsigned id, size;
	bool ended;
	StateCheck result;

	enum { ID, SIZE, VER };

	Walk(unsigned total) : left(total), skip(0), seen(0), have(0), want(ID), id(0), size(0), ended(false), result(STATE_CHECK_OK) {}

	void feed(const unsigned char *p, unsigned n)
	{
		while (n && !ended && result == STATE_CHECK_OK) {
			if (skip) {
				const unsigned k = n < skip ? n : skip;
				p += k; n -= k; skip -= k; left -= k;
				continue;
			}
			b[have++] = *p++;
			n--;
			if (!left--) { result = STATE_CHECK_BAD; return; }
			if (have < 4) continue;
			have = 0;
			const unsigned v = le32(b);
			if (want == ID) {
				if (v == END) { ended = true; return; }
				unsigned i = 0;
				while (i < kCount && kChunks[i] != v) i++;
				if (i == kCount) { result = STATE_CHECK_BAD; return; }
				seen |= 1u << i;
				id = v;
				want = SIZE;
			} else if (want == SIZE) {
				size = v;
				if (size > left) { result = STATE_CHECK_BAD; return; }
				if (id == 3 || id == 51 || id == 201) {   // the loaders that turn down a version
					if (size < 4) { result = STATE_CHECK_BAD; return; }
					want = VER;
				} else {
					skip = size;
					want = ID;
				}
			} else {
				if ((id == 3 && v != 0) || (id == 51 && v > 3) || (id == 201 && (v < 1 || v > 4))) result = STATE_CHECK_VERSION;
				skip = size - 4;
				want = ID;
			}
		}
	}

	bool has(unsigned chunk) const
	{
		for (unsigned i = 0; i < kCount; i++)
			if (kChunks[i] == chunk) return (seen >> i) & 1;
		return false;
	}

	StateCheck done(bool gba) const
	{
		if (result != STATE_CHECK_OK) return result;
		if (!ended || !has(1) || !has(2) || !has(4)) return STATE_CHECK_BAD;
		if (has(200) != gba || has(201) != gba) return STATE_CHECK_BAD;
		return STATE_CHECK_OK;
	}
};

static StateCheck compressed(StateRead read, void *ctx, unsigned comprlen, unsigned len, bool gba, unsigned char *in, unsigned char *out, unsigned char *all)
{
	z_stream zs;
	memset(&zs, 0, sizeof zs);
	if (inflateInit(&zs) != Z_OK) return STATE_CHECK_NOMEM;
	Walk walk(len);
	unsigned remain = comprlen;
	StateCheck result = STATE_CHECK_OK;
	int err = Z_OK;
	while (err != Z_STREAM_END && result == STATE_CHECK_OK) {
		if (!zs.avail_in) {
			const unsigned n = remain < IN_SIZE ? remain : IN_SIZE;
			if (!n) { result = STATE_CHECK_BAD; break; }
			if (!read(ctx, in, n)) { result = STATE_CHECK_READ; break; }
			remain -= n;
			zs.next_in = in;
			zs.avail_in = n;
		}
		// Into `all` while it has room; past len, into `out` (only to see that the stream is too long).
		const unsigned room = all && zs.total_out < len ? len - (unsigned)zs.total_out : 0;
		unsigned char *const dst = room ? all + zs.total_out : out;
		const unsigned cap = room && room < OUT_SIZE ? room : OUT_SIZE;
		zs.next_out = dst;
		zs.avail_out = cap;
		err = inflate(&zs, Z_NO_FLUSH);   // Z_STREAM_END only with the adler32 right
		if (err == Z_MEM_ERROR) result = STATE_CHECK_NOMEM;
		else if (err != Z_OK && err != Z_STREAM_END && err != Z_BUF_ERROR) result = STATE_CHECK_BAD;
		else if (zs.total_out > len) result = STATE_CHECK_BAD;
		else walk.feed(dst, cap - zs.avail_out);
	}
	if (result == STATE_CHECK_OK) result = zs.total_out == len ? walk.done(gba) : STATE_CHECK_BAD;
	inflateEnd(&zs);
	return result;
}

static StateCheck plain(StateRead read, void *ctx, unsigned payload, bool gba, unsigned char *in)
{
	Walk walk(payload);
	for (unsigned remain = payload; remain && !walk.ended && walk.result == STATE_CHECK_OK; ) {
		const unsigned n = remain < IN_SIZE ? remain : IN_SIZE;
		if (!read(ctx, in, n)) return STATE_CHECK_READ;
		remain -= n;
		walk.feed(in, n);
	}
	return walk.done(gba);
}

}   // namespace

StateCheck stateCheck(StateRead read, void *ctx, unsigned fileSize, bool gba, StateKeep keep)
{
	static const char magic[16] = "DeSmuME SState\0";
	unsigned char h[HEADER];
	if (fileSize < HEADER) return STATE_CHECK_BAD;
	if (!read(ctx, h, HEADER)) return STATE_CHECK_READ;
	if (memcmp(h, magic, 16)) return STATE_CHECK_BAD;
	if (le32(h + 16) != VERSION) return STATE_CHECK_VERSION;
	const unsigned len = le32(h + 24), comprlen = le32(h + 28);
	if (comprlen != END && comprlen > fileSize - HEADER) return STATE_CHECK_BAD;
	unsigned char *const in = (unsigned char *)malloc(IN_SIZE);
	unsigned char *const out = comprlen != END ? (unsigned char *)malloc(OUT_SIZE) : 0;
	const StateCheck result = !in || (comprlen != END && !out) ? STATE_CHECK_NOMEM :
	                          comprlen != END ? compressed(read, ctx, comprlen, len, gba, in, out, keep ? keep(ctx, len) : 0) :
	                          plain(read, ctx, fileSize - HEADER, gba, in);
	free(out);
	free(in);
	return result;
}
