/*
    harness_sscheck.cpp - see harness_sscheck.h. Compiles to nothing without
    -DDIIS_HARNESS -DHARNESS_SSCHECK.
*/
#include "harness.h"
#include "harness_sscheck.h"

#if defined(DIIS_HARNESS) && defined(HARNESS_SSCHECK)

#include "../saves.h"
#include "../emufile.h"

#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_armed  = 0;
static u32 s_target = 0;   // 0 = next tick

void harness_sscheck_cmd(const char *args)
{
	while (*args == ' ') args++;
	s_target = (u32)strtoul(args, 0, 10);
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

static void ssc_run(u32 frame)
{
	// Exact-size A: a dry pass (no reference: just counts bytes) sizes it,
	// so the vector never reallocates (and never transiently doubles).
	EMUFILE_SSCOMPARE sizer(0, 0);
	savestate_save(&sizer, 0);
	u32 alen = (u32)sizer.size();
	EMUFILE_MEMORY *a = new EMUFILE_MEMORY(alen);
	bool okA = savestate_save(a, 0);
	alen = (u32)a->size();
	if (!okA || alen < 32) {
		harness_profile_emitf("sscheck FAIL frame=%lu save=0", (unsigned long)frame);
		harness_expect_fail("sscheck", "save A failed", __FILE__, __LINE__);
		delete a;
		return;
	}
	u32 crc = (u32)crc32(0L, a->buf(), alen);
	a->fseek(0, SEEK_SET);
	bool okL = savestate_load(a);
	if (!okL) {
		harness_profile_emitf("sscheck FAIL frame=%lu bytes=%lu load=0", (unsigned long)frame, (unsigned long)alen);
		harness_expect_fail("sscheck", "load A failed", __FILE__, __LINE__);
		delete a;
		return;
	}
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
	delete a;
}

void harness_sscheck_tick(u32 frame)
{
	if (!s_armed || (s_target && frame < s_target)) return;
	s_armed = 0;
	ssc_run(frame);
}

#endif // DIIS_HARNESS && HARNESS_SSCHECK
