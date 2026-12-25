/* Per-frame mGBA reference: mgba_frames <rom.gba> <frames> [dumpdir]
 * Prints "fcrc <n> <hash>" per frame with the hash of a -DDSLZ_FRAMECRC DiiS build (FNV-1a over the 240x160
 * frame as X-B5-G5-R5); with dumpdir also writes dumpdir/f<n>.ppm. compare_frames.py compares the two.
 * Environment: MOVIE=<file> button script as tools/gba-refcheck/mkmovie.py writes it (DiiS "movie play"),
 * LAG=<n> start it n frames later, SAV=<file> save memory (loaded, then written at the end), BIOS=<file> real BIOS,
 * SHOT=<n> dump every nth frame only, PCM=<file> sound, MEMADDR / MEMLEN / MEMOUT memory at the end.
 * Built by build_mgba_frames.sh with -DCOLOR_16_BIT: mGBA then blends and fades in 5-bit BGR555 like the
 * hardware (the 32-bit default fades 8-bit colours, which rounds differently). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba-util/vfs.h>
#include <mgba/core/blip_buf.h>


static void nullLogger(struct mLogger* l, int c, enum mLogLevel v, const char* f, va_list a) { (void)l; (void)c; (void)v; (void)f; (void)a; }

int main(int argc, char** argv) {
	if (argc < 3) { fprintf(stderr, "usage: %s rom frames [dumpdir]\n", argv[0]); return 2; }
	static struct mLogger logger = { .log = nullLogger };
	mLogSetDefaultLogger(&logger);
	struct mCore* core = mCoreFind(argv[1]);
	if (!core || !core->init(core)) { fprintf(stderr, "core init failed\n"); return 1; }
	mCoreInitConfig(core, NULL);
	unsigned w = 0, h = 0;
	core->desiredVideoDimensions(core, &w, &h);
	color_t* vbuf = calloc((size_t)w * h, sizeof(color_t));
	core->setVideoBuffer(core, vbuf, w);
	int step = getenv("SHOT") ? atoi(getenv("SHOT")) : 1; FILE *mv = getenv("MOVIE") ? fopen(getenv("MOVIE"), "rb") : NULL; if (mv) fseek(mv, 8, SEEK_SET);
	FILE* pcm = getenv("PCM") ? fopen(getenv("PCM"), "wb") : NULL; if (pcm) core->setAudioBufferSize(core, 8192);
	if (!mCoreLoadFile(core, argv[1])) { fprintf(stderr, "load failed\n"); return 1; }
	if (getenv("BIOS")) { core->opts.useBios = true; core->opts.skipBios = true; printf("bios %d\n", core->loadBIOS(core, VFileOpen(getenv("BIOS"), O_RDONLY), 0)); }
	if (getenv("SAV")) core->loadSave(core, VFileOpen(getenv("SAV"), O_RDWR | O_CREAT));
	core->reset(core);
	if (pcm) { blip_set_rates(core->getAudioChannel(core, 0), core->frequency(core), 48000); blip_set_rates(core->getAudioChannel(core, 1), core->frequency(core), 48000); }
	int frames = atoi(argv[2]);
	for (int n = 0; n < frames; n++) {
		int lag = getenv("LAG") ? atoi(getenv("LAG")) : 0; unsigned char b[2];
		if (mv && n >= lag) core->setKeys(core, fread(b, 1, 2, mv) == 2 ? b[0] << 8 | b[1] : 0);
		core->runFrame(core);
		if (pcm) { short t[4096]; int a = blip_samples_avail(core->getAudioChannel(core, 0)); if (a > 2048) a = 2048; blip_read_samples(core->getAudioChannel(core, 0), t, a, 1); blip_read_samples(core->getAudioChannel(core, 1), t + 1, a, 1); fwrite(t, 4, a, pcm); }
		uint32_t hsh = 2166136261u;
		for (unsigned i = 0; i < w * h; i++) {
#ifdef COLOR_16_BIT
			uint32_t p = vbuf[i] & 0x7FFF;   /* native BGR555 */
#else
			uint32_t c = vbuf[i];
			uint32_t p = ((c >> 3) & 0x1F) | (((c >> 11) & 0x1F) << 5) | (((c >> 19) & 0x1F) << 10);
#endif
			hsh = (hsh ^ p) * 16777619u;
		}
		printf("fcrc %d %08x\n", n, hsh);
		if (argc > 3 && n % step == 0) {
			char path[512];
			snprintf(path, sizeof path, "%s/f%05d.ppm", argv[3], n);
			FILE* f = fopen(path, "wb");
			if (f) {
				fprintf(f, "P6\n%u %u\n255\n", w, h);
				for (unsigned i = 0; i < w * h; i++) {
#ifdef COLOR_16_BIT
					unsigned char rgb[3] = { (unsigned char)((vbuf[i] & 0x1F) << 3), (unsigned char)(((vbuf[i] >> 5) & 0x1F) << 3), (unsigned char)(((vbuf[i] >> 10) & 0x1F) << 3) };
#else
					unsigned char rgb[3] = { (unsigned char)(vbuf[i] & 0xF8), (unsigned char)((vbuf[i] >> 8) & 0xF8), (unsigned char)((vbuf[i] >> 16) & 0xF8) };
#endif
					fwrite(rgb, 1, 3, f);
				}
				fclose(f);
			}
		}
	}
	if (pcm) fclose(pcm);
	if (getenv("MEMOUT")) { FILE* m = fopen(getenv("MEMOUT"), "wb"); uint32_t a = strtoul(getenv("MEMADDR"), 0, 0), k = strtoul(getenv("MEMLEN"), 0, 0); for (uint32_t i = 0; i < k; i++) fputc(core->busRead8(core, a + i), m); fclose(m); }
	core->deinit(core);
	return 0;
}
