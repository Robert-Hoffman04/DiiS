/*
    harness_sscheck.cpp - see harness_sscheck.h. Compiles to nothing without
    -DDIIS_HARNESS -DHARNESS_SSCHECK.
*/
#include "harness.h"
#include "harness_sscheck.h"

#if defined(DIIS_HARNESS) && defined(HARNESS_SSCHECK)

#include "../saves.h"
#include "../emufile.h"
#include "../armcpu.h"

#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_armed  = 0;
static u32 s_target = 0;   // 0 = next tick
static u32 s_frames = 0;   // > 0: the replay check, over this many frames
static u32 s_times = 1;    // .. done so often, one after the other

void harness_sscheck_cmd(const char *args)
{
	while (*args == ' ') args++;
	char *rest;
	s_target = (u32)strtoul(args, &rest, 10);
	s_frames = (u32)strtoul(rest, &rest, 10);
	s_times = (u32)strtoul(rest, 0, 10);
	s_armed = 1;
	harness_profile_emitf("sscheck armed frame=%lu", (unsigned long)s_target);
}

// Write-only EMUFILE that stores nothing: every byte written is compared with
// the reference image at the same offset. savestate_save() only ever writes a
// byte once (chunk sizes are skipped with fseek() and filled in afterwards),
// so ndiff counts differing bytes, not writes.
#define SSC_RUNS 8
#define SSC_RUNBYTES 16
class EMUFILE_SSCOMPARE : public EMUFILE {
	const u8 *ref; s32 rlen;
	s32 pos, len;
	u32 lastdiff;
public:
	u32 ndiff, nruns;
	u32 runoff[SSC_RUNS];
	u8 runb[SSC_RUNS][SSC_RUNBYTES];
	EMUFILE_SSCOMPARE(const u8 *r, s32 n) : ref(r), rlen(n), pos(0), len(0), lastdiff(~0u), ndiff(0), nruns(0) { }
	virtual FILE *get_fp() { return NULL; }
	virtual int fprintf(const char *format, ...) {
		char tmp[512];
		va_list ap;
		va_start(ap, format);
		int n = vsnprintf(tmp, sizeof tmp, format, ap);
		va_end(ap);
		if (n > 0) fwrite(tmp, n < (int)sizeof tmp ? n : (int)sizeof tmp - 1);
		return n;
	}
	virtual int fgetc() { return EOF; }
	virtual int fputc(int c) { u8 b = (u8)c; fwrite(&b, 1); return c; }
	virtual size_t _fread(const void *ptr, size_t bytes) { failbit = true; return 0; }
	virtual void fwrite(const void *ptr, size_t bytes) {
		const u8 *p = (const u8 *)ptr;
		if (!ref) { pos += bytes; if (pos > len) len = pos; return; }   // sizing pass
		for (size_t i = 0; i < bytes; i++) {
			u32 q = (u32)pos + (u32)i;
			if (q < (u32)rlen && ref[q] == p[i]) continue;
			ndiff++;
			// A new run starts when the previous differing byte is more than a
			// run's width back; the run's B bytes are captured as they stream by.
			if (lastdiff == ~0u || q > lastdiff + SSC_RUNBYTES) {
				if (nruns < SSC_RUNS) { runoff[nruns] = q; memset(runb[nruns], 0, SSC_RUNBYTES); nruns++; }
			}
			lastdiff = q;
		}
		for (u32 r = 0; r < nruns; r++) {
			u32 lo = runoff[r] > (u32)pos ? runoff[r] : (u32)pos;
			u32 hi = runoff[r] + SSC_RUNBYTES < (u32)pos + bytes ? runoff[r] + SSC_RUNBYTES : (u32)pos + (u32)bytes;
			for (u32 q = lo; q < hi; q++) runb[r][q - runoff[r]] = p[q - pos];
		}
		pos += bytes;
		if (pos > len) len = pos;
	}
	virtual int fseek(int offset, int origin) {
		switch (origin) {
			case SEEK_SET: pos = offset; break;
			case SEEK_CUR: pos += offset; break;
			case SEEK_END: pos = len + offset; break;
		}
		return 0;
	}
	virtual int ftell() { return pos; }
	virtual int size() { return len; }
};

static u32 rd32le(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }

// Names offset `o` of a savestate image: "c<chunk>+<off>", or
// "c<chunk>.<field>+<off>" when the chunk is an SFORMAT list (4-char desc,
// size, count, data -- saves.cpp SubWrite()) that parses cleanly to its end.
static void ssc_name(const u8 *img, u32 n, u32 o, char *out, size_t outsz)
{
	if (o < 32) { snprintf(out, outsz, "header+%lx", (unsigned long)o); return; }
	u32 p = 32;
	while (p + 4 <= n) {
		u32 t = rd32le(img + p);
		if (t == 0xFFFFFFFF || p + 8 > n) break;
		u32 sz = rd32le(img + p + 4), beg = p + 8, end = beg + sz;
		if (end > n || end < beg) break;
		if (o >= p && o < end) {
			if (o < beg) { snprintf(out, outsz, "c%lu.hdr+%lx", (unsigned long)t, (unsigned long)(o - p)); return; }
			// Parse as SFORMAT; only trust it if the entries tile the chunk exactly.
			u32 q = beg, fa = 0, fe = 0; char desc[5] = { 0 };
			while (q + 12 <= end) {
				u32 s = rd32le(img + q + 4), c = rd32le(img + q + 8);
				u64 bytes = (u64)s * c;
				if (bytes > end - (q + 12)) break;
				u32 db = q + 12, de = db + (u32)bytes;
				if (o >= q && o < de && !fe) {
					fa = o >= db ? db : q; fe = de;
					for (int k = 0; k < 4; k++) { u8 ch = img[q + k]; desc[k] = (ch > 32 && ch < 127) ? (char)ch : (ch ? '_' : 0); }
				}
				q = de;
			}
			if (q == end && fe)
				snprintf(out, outsz, "c%lu.%s+%lx", (unsigned long)t, desc, (unsigned long)(o - fa));
			else
				snprintf(out, outsz, "c%lu+%lx", (unsigned long)t, (unsigned long)(o - beg));
			return;
		}
		p = end;
	}
	snprintf(out, outsz, "tail+%lx", (unsigned long)o);
}

// NULL if it failed. Exact size: a dry pass (no reference: just counts bytes) comes first, so
// the vector never reallocates (and never transiently doubles).
static EMUFILE_MEMORY *ssc_save()
{
	EMUFILE_SSCOMPARE sizer(0, 0);
	savestate_save(&sizer, 0);
	EMUFILE_MEMORY *m = new EMUFILE_MEMORY(sizer.size());
	if (savestate_save(m, 0) && m->size() >= 32) return m;
	harness_expect_fail("sscheck", "save failed", __FILE__, __LINE__);
	delete m;
	return 0;
}

// The machine as it is now against the image `a`.
static void ssc_report(u32 frame, EMUFILE_MEMORY *a)
{
	const u32 alen = (u32)a->size(), crc = (u32)crc32(0L, a->buf(), alen);
	EMUFILE_SSCOMPARE b(a->buf(), (s32)alen);
	savestate_save(&b, 0);
	u32 blen = (u32)b.size();
	if (b.ndiff == 0 && blen == alen) {
		harness_profile_emitf("sscheck ok frame=%lu bytes=%lu hash=%08lx",
			(unsigned long)frame, (unsigned long)alen, (unsigned long)crc);
	} else {
		char nm[64];
		u32 first = b.nruns ? b.runoff[0] : (alen < blen ? alen : blen);
		ssc_name(a->buf(), alen, first, nm, sizeof nm);
		harness_profile_emitf("sscheck FAIL frame=%lu bytes=%lu/%lu ndiff=%lu first=%s @%lx",
			(unsigned long)frame, (unsigned long)alen, (unsigned long)blen,
			(unsigned long)b.ndiff, nm, (unsigned long)first);
		for (u32 r = 0; r < b.nruns; r++) {
			char ha[2 * SSC_RUNBYTES + 1], hb[2 * SSC_RUNBYTES + 1];
			for (u32 k = 0; k < SSC_RUNBYTES; k++) {
				u32 q = b.runoff[r] + k;
				snprintf(ha + 2 * k, 3, "%02x", q < alen ? a->buf()[q] : 0);
				snprintf(hb + 2 * k, 3, "%02x", b.runb[r][k]);
			}
			ssc_name(a->buf(), alen, b.runoff[r], nm, sizeof nm);
			harness_profile_emitf("sscheck diff %s @%lx a=%s b=%s", nm, (unsigned long)b.runoff[r], ha, hb);
		}
		harness_expect_fail("sscheck", "savestate round-trip differs", __FILE__, __LINE__);
	}
}

static void ssc_run(u32 frame)
{
	EMUFILE_MEMORY *a = ssc_save();
	if (!a) {
		harness_profile_emitf("sscheck FAIL frame=%lu save=0", (unsigned long)frame);
		return;
	}
	const u32 alen = (u32)a->size();
	a->fseek(0, SEEK_SET);
	bool okL = savestate_load(a);
	if (!okL) {
		harness_profile_emitf("sscheck FAIL frame=%lu bytes=%lu load=0", (unsigned long)frame, (unsigned long)alen);
		harness_expect_fail("sscheck", "load A failed", __FILE__, __LINE__);
		delete a;
		return;
	}
	ssc_report(frame, a);
	delete a;
}

// The replay check: image A at the start; after `s_frames` the checksums of the state's 4 KB blocks (no second image:
// a 16 MB GBA cartridge leaves no room for one); then A is loaded, the same frames run again, and the blocks compared.
#define SSC_BLOCK 4096
class EMUFILE_SSBLOCKS : public EMUFILE_SSCOMPARE {
	u32 *crc; s32 at;
public:
	EMUFILE_SSBLOCKS(u32 *c) : EMUFILE_SSCOMPARE(0, 0), crc(c), at(0) { }
	virtual void fwrite(const void *ptr, size_t bytes) {
		const u8 *p = (const u8 *)ptr;
		for (size_t left = bytes; left; ) {   // (sizes filled in later go to their own block: order is the same both times)
			u32 q = (u32)at, k = SSC_BLOCK - q % SSC_BLOCK;
			if (k > left) k = (u32)left;
			crc[q / SSC_BLOCK] = (u32)crc32(crc[q / SSC_BLOCK], p, k);
			p += k; left -= k; at += k;
		}
		EMUFILE_SSCOMPARE::fwrite(ptr, bytes);
	}
	virtual int fseek(int offset, int origin) { EMUFILE_SSCOMPARE::fseek(offset, origin); at = ftell(); return 0; }
};
static EMUFILE_MEMORY *s_a;
static u32 *s_crc, s_blocks, s_left;

static u32 *ssc_blocks(u32 n)
{
	u32 *c = (u32 *)calloc(n, 4);
	if (c) { EMUFILE_SSBLOCKS f(c); savestate_save(&f, 0); }
	return c;
}

static void ssc_replay(u32 frame)
{
	if (s_a && --s_left) return;
	s_left = s_frames;
	if (!s_a) {
		harness_profile_emitf("ssreplay start frame=%lu pc7=%08lx", (unsigned long)frame, (unsigned long)NDS_ARM7.instruct_adr);
		if ((s_a = ssc_save())) return;
	} else if (!s_crc) {
		s_blocks = (u32)s_a->size() / SSC_BLOCK + 16;
		s_crc = ssc_blocks(s_blocks);
		s_a->fseek(0, SEEK_SET);
		if (s_crc && savestate_load(s_a)) return;
		harness_expect_fail("ssreplay", "load failed", __FILE__, __LINE__);
	} else {
		u32 *c = ssc_blocks(s_blocks), bad = 0, first = 0;
		for (u32 i = s_blocks; c && i--; ) if (c[i] != s_crc[i]) { bad++; first = i; }
		if (c && !bad) harness_profile_emitf("ssreplay ok frame=%lu bytes=%lu", (unsigned long)frame, (unsigned long)s_a->size());
		else {
			char nm[64];
			ssc_name(s_a->buf(), (u32)s_a->size(), first * SSC_BLOCK, nm, sizeof nm);
			harness_profile_emitf("ssreplay FAIL frame=%lu blocks=%lu first=%s", (unsigned long)frame, (unsigned long)bad, nm);
			for (u32 i = 0, n = 0; c && i < s_blocks && n < SSC_RUNS; i++) if (c[i] != s_crc[i]) {
				ssc_name(s_a->buf(), (u32)s_a->size(), i * SSC_BLOCK, nm, sizeof nm);
				harness_profile_emitf("ssreplay diff %s", nm); n++;
			}
			harness_expect_fail("ssreplay", "the frames after a load differ", __FILE__, __LINE__);
		}
		free(c);
	}
	delete s_a; free(s_crc);
	s_a = 0; s_crc = 0;
	if (s_times > 1) s_times--;
	else s_armed = 0;
}

void harness_sscheck_tick(u32 frame)
{
	if (!s_armed || (s_target && frame < s_target)) return;
	if (s_frames) { ssc_replay(frame); return; }
	s_armed = 0;
	ssc_run(frame);
}

#endif // DIIS_HARNESS && HARNESS_SSCHECK
