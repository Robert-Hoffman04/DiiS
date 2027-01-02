/*
    Copyright (C) 2006,2007 DeSmuME Team
    Copyright (C) 2007 Pascal Giard (evilynux)
    Copyright (C) 2009 Yoshihiro (DsonPSP)
    Copyright (C) 2012 DeSmuMEWii team

    This file is part of DeSmuMEWii

    DeSmuMEWii is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DeSmuMEWii is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DeSmuMEWii; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/
#include <stdio.h>
#include <unistd.h>
#include <fat.h>
#include <ogcsys.h>
#include <sdcard/wiisd_io.h>
#include <ogc/disc_io.h>
#include <sys/time.h>
#include <wiiuse/wpad.h>
#include <sys/dir.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/machine/processor.h>   // _CPU_ISR_Disable/Restore (present handshake)
#include <sys/param.h>
#include "MMU.h"
#include "NDSSystem.h"
#include "skip3d.h"
#include "hang_report.h"
#include "mic.h"
#include "cflash.h"
#include <math.h>
#include "sndogc.h"
#include "spu_out.h"
#include "aud_rec.h"
#include "lwp_entry.h"
#include "ctrlssdl.h"
#include "update/diis_update.h"
#include "GPU.h"
#include "render3D.h"
#include "FrontEnd.h"
#include "version.h"
#include "log_console.h"
#include "gba_backup.h"
#include "gba_rom.h"
#include "gba_motion.h"
#include "cheats.h"
#include "library/lib_cheats.h"
#include "saves.h"
#include "rasterize.h"
#include "perf_zones.h"
#include "sd_log_path.h"
#include "gxstats_log.h"   // Task hw-measure: -DDIIS_GXSTATS sd:/perf/<rom>_gxstats.log (no-op otherwise)
#include "gx/gx_tlut_check.h"   // -DGX_TLUT_CHECK "tlutchk" line (no-op otherwise)
#include "gx/gx_race_check.h"   // -DGX_RACE_CHECK "gxrace" line (no-op otherwise)
#include "fps_overlay.h"
#include "screen_border.h"
#include "xfb.h"
#include "harness/harness.h"
#include "gx/gx_gba_render.h"
#include "gx/gx_rendermode.h"
#include "mem_opt.h"
#include "gx/gx_hires.h"
#include "gx/gx_fallback_log.h"
#include "gx/gx_ds_present.h"
#include "gx/gx_fence.h"      // Task gpu-overlap
#include "perf_run.h"
#ifdef DIIS_JIT
// F1 runtime CPU mode (Interpreter / JIT): the startup picker's CPU line, the
// harness "cpumode" command, and the wrestler probes' per-core overrides.
#include "jit/jit.h"
#endif

// ROM library (source/library/library.h): per-game folders, saves, settings.
// Harness/benchmark/test builds bypass it entirely and keep the old flat
// sd:/DS/ROMS/test.nds + sd:/DS/SAVES/test.ds<slot> layout their scripts and
// the Dolphin SD image depend on.
#if !defined(DIIS_FORCE_ROM) && !defined(DIIS_AUTOLOADSTATE) && !defined(DIIS_HARNESS) && !defined(DIIS_FORCE_CORE) && !defined(DIIS_AUTO_PLAYLIST)
#define DIIS_USE_LIBRARY 1
#endif
#include <sys/stat.h>
#include "path.h"
#include "addons.h"
#include "library/library.h"
#include "library/lib_args.h"
#include "gui/gui_ingame.h"   // the menus: gui/gui_library.cpp, gui/gui_ingame.cpp

#include "mem_track.h"
#include "texcache.h"
#ifdef DIIS_AUTO_PLAYLIST
#include <sys/stat.h>
#include <stdarg.h>
#ifndef DIIS_AUTO_OUTDIR
#define DIIS_AUTO_OUTDIR "sd:/autotest/out/"
#endif
struct AutoPlaylistEntry {
	char tag[64];
	char rom[256];
	char state[256];
	u32  frames;
	int  relaxed;     // optional 5th field: RT_* mask (relaxed_timing.h), -1 (or empty) = the build's default
	int  skip3d;      // optional 6th field: SKIP3D_* mode (skip3d.h), likewise
	u32  gxOld;       // optional 7th field: kGxOld* mask (gx_rendermode.h), 0 (or empty) = every fix on
	int  memOpt;      // optional 8th field: MO_* mask (mem_opt.h), -1 (or empty) = the build's default
	char pass[16];    // optional 9th field: the measuring pass (perf_run.h; needs -DDIIS_PERFRUN)
	char label[160];  // optional 10th field: text shown left of the DS screens, empty = none
	u32  sound;       // optional 11th field, a sum: 2 = record what the
	                  // audio DMA plays (aud_rec.h, the last 20 s), 4 = at most real speed, for listening
	                  // and for what a GBA game waits for its ROM (gbaRomFill())
	int  hires;       // optional 12th field: the 3D picture at 2x (gx_hires.h): 0 (or empty) no, 1 double (2: the same, older lists)
	int  layout;      // optional 13th field: SCREEN_* layout, empty = the usual one
	int  border;      // optional 14th field: the screen border (BORDER_*, screen_border.h): 0 (or empty) none, 1 silver, 2 dark grey, 3 purple
	char movie[128];  // optional 15th field: buttons and stylus from power-on (a DMOV file, harness_input.cpp), empty = none
	char save[128];   // optional 16th field: the .sav the game starts with, empty = none (each entry has its saves in its own folder)
	char cheats[128]; // optional 17th field: a cheats.txt (library/lib_cheats.h), all of it on from power-on, empty = none
	u32  tv;          // optional 18th field, a sum: 1 = 240p (layouts 5, 6, 2 and 9-12 only), 2 = no game but the overscan ruler, for so many frames,
	                  // 4 = for a 16:9 TV; else for 4:3, whatever the Wii is set to: pictures of two runs are comparable,
	                  // 8 = "Flicker filter" On (the saved pictures are without it)
	u32  shots[6];    // optional 19th field, "300,900": after these frames (ascending) the finished TV picture is saved
	                  // (shot_<frame>_704x480.yuy2 in the entry's folder), 0 = no more. Not for the sample and zones passes
	char slot2[24];   // optional 20th field: the device in slot 2 by its name (addonTable, addons.cpp: "ControllerPak"), empty = an empty slot
	bool skip;        // done, or crashed, in an earlier start of the same run (autoResume)
};
#define AUTO_MAX 64
static AutoPlaylistEntry *s_autoList;   // AUTO_MAX, in MEM2
static int s_autoCount = 0;
static int s_autoIdx = 0;

static void autoRuler(const AutoPlaylistEntry &e);
static void autoFlicker(bool on);
static void autoLogStatus(const char *fmt, ...) {
	char path[256];
	snprintf(path, sizeof(path), "%sstatus.log", DIIS_AUTO_OUTDIR);
	FILE *f = fopen(path, "a");
	if (!f) return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

// Heap after the entry (when 0) and once NDS_LoadROM() has released it (when 1): mem_track.h.
static void autoLogMem(int when) {
	u32 fr, big;
	memFreeInfo(&fr, &big);
	const char *tag = s_autoIdx < s_autoCount ? s_autoList[s_autoIdx].tag : "?";
	autoLogStatus("MEM %s %s free=%u largest=%u", when ? "carried-into" : "end-of", tag, (unsigned)fr, (unsigned)big);
	if (!when) {
		const TexCacheStats &t = TexCache_Stats();
		if (gbaRomLoaded()) {
			char st[320];
			gbaRomStats(st, sizeof(st));
			autoLogStatus("GBAROM %s %s", tag, st);
		}
		autoLogStatus("TEXCACHE %s bytes=%u items=%u peak=%u evicted=%u", tag, (unsigned)t.bytes, (unsigned)t.items, (unsigned)t.peak, (unsigned)t.evicted);
	}
#ifdef DIIS_MEMTRACK
	if (when) memHeapMap(autoLogStatus);
	char path[256];
	snprintf(path, sizeof(path), "%smem.log", DIIS_AUTO_OUTDIR);
	FILE *f = fopen(path, "a");
	if (!f) return;
	fprintf(f, "== %s %s free=%u largest=%u\n", when ? "carried-into" : "end-of", tag, (unsigned)fr, (unsigned)big);
	memTrackDump(f, 1024);
	fclose(f);
#endif
}
// Starts entry s_autoIdx, or the next one whose game loads (tried again by a later start of the app). False: none left.
static void autoPrepEntryDir(const AutoPlaylistEntry &e);
static int autoNext(int i);
static bool autoStart() {
	for (; s_autoIdx < s_autoCount; s_autoIdx = autoNext(s_autoIdx + 1)) {
		const AutoPlaylistEntry &e = s_autoList[s_autoIdx];
		autoLogStatus("START %s rom=%s", e.tag, e.rom);
		autoPrepEntryDir(e);
		const int r = NDS_LoadROM(e.rom, NULL);
		if (r >= 0 && gbaRomLoaded() && !g_gbaRomPreload) gbaRomDrop();   // (the entry's folder is fresh: the pass over the ROM has read it all)
		if (r >= 0) return true;
#ifdef DIIS_PERFRUN
		prEntryEnd();
#endif
		autoLogStatus("ERROR %s load failed%s", e.tag, r == NDS_LOAD_NOMEM ? " (no memory)" : "");
		memHeapMap(autoLogStatus);
	}
	return false;
}
static void frameLimiterTick();
static void autoLayout(int l);
static void autoTvMode(bool on);
static void autoShot(const AutoPlaylistEntry &e, u32 frame);
static void autoFinished();
static volatile u32 s_shotSeq;   // the frame (s_presentSeq) draw_thread finished last
static void autoReleasedHook() { autoLogMem(1); }

static void autoMkdir(const char *p) {
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s", p);
	size_t n = strlen(tmp);
	while (n > 0 && tmp[n - 1] == '/') tmp[--n] = 0;
	mkdir(tmp, 0777);
}

// The game's saves: in the entry's folder, fresh in every run, never in the player's.
static void autoPrepSave(const AutoPlaylistEntry &e, const char *dir) {
	static const char *const old[] = { "save.dsv", "save.dsv.bak", "save.dsv.chk", "save.sav", "save.sav.bak", "save.sav.chk",
		"save.eeprom.sav", "save.eeprom.sav.bak", "save.eeprom.sav.chk" };
	char to[300];
	for (u32 i = 0; i < sizeof(old) / sizeof(old[0]); i++) {
		snprintf(to, sizeof(to), "%s%s", dir, old[i]);
		remove(to);
	}
	path.setGameDir(dir);
	if (!e.save[0]) return;
	snprintf(to, sizeof(to), "%ssave.sav", dir);
	FILE *in = fopen(e.save, "rb"), *out = in ? fopen(to, "wb") : NULL;
	size_t n, all = 0;
	enum { PART = 16384 };
	char *const buf = (char *)malloc(PART);
	bool ok = out != NULL && buf;
	while (ok && (n = fread(buf, 1, PART, in)) > 0) { ok = fwrite(buf, 1, n, out) == n; all += n; }
	if (out && fclose(out)) ok = false;
	if (in) fclose(in);
	free(buf);
	autoLogStatus("SAVE %s ok=%d bytes=%u path=%s", e.tag, ok && all ? 1 : 0, (unsigned)all, e.save);
}

// Once the ROM is loaded: its file's buffer (32 KB) would split the memory the last game gives back.
static void autoMovie(const AutoPlaylistEntry &e) {
	if (!e.movie[0]) return;
	char movie[136];
	snprintf(movie, sizeof(movie), "play %s", e.movie);
	harness_input_movie_cmd(movie);
}

// Once the ROM is loaded (which forgets the last game's).
static void autoCheats(const AutoPlaylistEntry &e) {
	if (!e.cheats[0]) return;
	LibCheats list;
	list.loadText(e.cheats);
	for (size_t i = 0; i < list.items.size(); i++) list.set(i, true);
	cheatsApply(list);
	autoLogStatus("CHEATS %s ok=%d on=%d path=%s", e.tag, list.countOn() > 0 ? 1 : 0, list.countOn(), e.cheats);
}

static void autoPrepEntryDir(const AutoPlaylistEntry &e) {
	rtRequest(e.relaxed >= 0 ? (u32)e.relaxed : DIIS_RELAXED);
	skip3dRequest(e.skip3d >= 0 ? e.skip3d : DIIS_SKIP3D);
	gxHiRequest(e.hires);
	tvSetShape(e.tv & 4 ? TV_SHAPE_169 : TV_SHAPE_43);
	autoTvMode(e.tv & 1);
	autoFlicker(e.tv & 8);
	autoLayout(e.layout);
	borderRequest(e.border);
	gxSetOldDraws(e.gxOld);
	addonsChangePak(e.slot2[0] ? e.slot2 : "Empty");
	harness_input_movie_cmd("stop");   // (autoMovie())
	g_gbaRomPreload = !(e.sound & 4);   // (unpaced there is no spare time to read ahead in: the frame times are those of a ROM in memory)
	moRequest(e.memOpt >= 0 ? (u32)e.memOpt : DIIS_MEMOPT);
	autoMkdir("sd:/autotest");
	autoMkdir(DIIS_AUTO_OUTDIR);
	char dir[256];
	snprintf(dir, sizeof(dir), "%s%s/", DIIS_AUTO_OUTDIR, e.tag);
	autoMkdir(dir);
	sdLogSetDir(dir);
	autoPrepSave(e, dir);
	const size_t romLen = strlen(e.rom);
	FPSOverlay_Label(e.label, e.layout >= 2 || (romLen > 4 && !strcasecmp(e.rom + romLen - 4, ".gba")));   // (0 and 1, the stacked layouts, have room at the left)
#ifdef DIIS_PERFRUN
	int mode, arg;
	if (!prParseMode(e.pass, &mode, &arg)) autoLogStatus("ERROR %s: unknown pass %s", e.tag, e.pass);
	prEntryBegin(e.tag, dir, e.pass, mode, arg, e.frames);
#endif
}

// Where the card's files lie (status.log, once a run; only reads): libfat reads pages of 32 KB aligned on the card, so clusters
// off that grid cost two SD commands for 32 KB of a file (gba_rom.cpp shifts a GBA ROM's pages to it).
static void autoLogCard() {
	u32 part, data, cluster;
	if (sdCardLayout(&part, &data, &cluster))
		autoLogStatus("SD ok=1 cluster_bytes=%u partition_start=%u data_start=%u partition_mod64=%u data_mod64=%u", (unsigned)(cluster * 512),
		              (unsigned)part, (unsigned)data, (unsigned)(part & 63), (unsigned)(data & 63));
	else
		autoLogStatus("SD ok=0 (no FAT found)");
}

// A console that crashed or was switched off goes on where it was: status.log (written before and
// after every entry) says which entries are done and which one it did not survive, and those are
// skipped. A run that got to its end starts over.
static void autoResume() {
	char path[256];
	snprintf(path, sizeof(path), "%sstatus.log", DIIS_AUTO_OUTDIR);
	FILE *f = fopen(path, "r");
	if (!f) return;
	char line[600], verb[16], tag[64];
	char last[AUTO_MAX] = {0};   // per entry: S(tart), D(one), Q(uit), C(rashed), E(rror: not loaded)
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "ALL DONE", 8)) { memset(last, 0, sizeof(last)); continue; }
		if (sscanf(line, "%15s %63s", verb, tag) != 2) continue;
		if (strcmp(verb, "START") && strcmp(verb, "DONE") && strcmp(verb, "QUIT") && strcmp(verb, "CRASHED") && strcmp(verb, "ERROR")) continue;
		for (int i = 0; i < s_autoCount; i++)
			if (!strcmp(s_autoList[i].tag, tag)) last[i] = verb[0];
	}
	fclose(f);
	int skipped = 0;
	for (int i = 0; i < s_autoCount; i++) {
		if (last[i] == 'S') autoLogStatus("CRASHED %s", s_autoList[i].tag);
		s_autoList[i].skip = last[i] == 'S' || last[i] == 'D' || last[i] == 'C';
		skipped += s_autoList[i].skip;
	}
	if (skipped) autoLogStatus("RESUME skipping %d of %d", skipped, s_autoCount);
}

// The first entry from i on that is to run, s_autoCount if none.
static int autoNext(int i) {
	while (i < s_autoCount && s_autoList[i].skip) i++;
	return i;
}

#ifdef DIIS_PERFRUN
// No frame for DIIS_PERFRUN_HANG_S seconds: say where it hangs and leave, so that the next start of
// the app goes on with the next entry.
#ifndef DIIS_PERFRUN_HANG_S
#define DIIS_PERFRUN_HANG_S 120
#endif
static void *autoWatchdog(void *) {
	u32 last = 0, still = 0;
	for (;;) {
		sleep(5);
		const u32 n = prFramesDone();
		still = n == last ? still + 5 : 0;
		last = n;
		if (still < DIIS_PERFRUN_HANG_S) continue;
		char where[256];
		prWhere(where, sizeof(where));
		autoLogStatus("HANG %s %s", s_autoIdx < s_autoCount ? s_autoList[s_autoIdx].tag : "?", where);
		SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
	}
	return NULL;
}
#endif

static void autoPlaylistLoad() {
	autoMkdir("sd:/autotest");
	autoMkdir(DIIS_AUTO_OUTDIR);
	FILE *f = fopen("sd:/autotest/playlist.txt", "r");
	if (!f) {
		autoLogStatus("ERROR: cannot open sd:/autotest/playlist.txt");
		return;
	}
	s_autoList = (AutoPlaylistEntry *)moMem2(AUTO_MAX * sizeof(AutoPlaylistEntry));
	if (!s_autoList) { fclose(f); return; }
	char line[1200];
	while (s_autoCount < AUTO_MAX && fgets(line, sizeof(line), f)) {
		char *nl = strpbrk(line, "\r\n");
		if (nl) *nl = 0;
		if (!line[0] || line[0] == '#') continue;
		char *p1 = strchr(line, '|');
		if (!p1) continue;
		*p1++ = 0;
		char *p2 = strchr(p1, '|');
		if (!p2) continue;
		*p2++ = 0;
		char *p3 = strchr(p2, '|');
		if (!p3) continue;
		*p3++ = 0;
		AutoPlaylistEntry &e = s_autoList[s_autoCount++];
		snprintf(e.tag, sizeof(e.tag), "%s", line);
		snprintf(e.rom, sizeof(e.rom), "%s", p1);
		snprintf(e.state, sizeof(e.state), "%s", p2);
		e.frames = (u32)atoi(p3);
		if (e.frames == 0) e.frames = 600;
		char *p4 = strchr(p3, '|');
		char *p5 = p4 ? strchr(p4 + 1, '|') : 0;
		e.relaxed = p4 && p4[1] && p4[1] != '|' ? (int)strtol(p4 + 1, 0, 0) : -1;
		char *p6 = p5 ? strchr(p5 + 1, '|') : 0;
		e.skip3d = p5 && p5[1] && p5[1] != '|' ? (int)strtol(p5 + 1, 0, 0) : -1;
		e.gxOld = p6 ? (u32)strtoul(p6 + 1, 0, 0) : 0;
		char *p7 = p6 ? strchr(p6 + 1, '|') : 0;
		e.memOpt = p7 && p7[1] && p7[1] != '|' ? (int)strtol(p7 + 1, 0, 0) : -1;
		char *p8 = p7 ? strchr(p7 + 1, '|') : 0;
		char *p9 = p8 ? strchr(p8 + 1, '|') : 0;
		char *p10 = p9 ? strchr(p9 + 1, '|') : 0;
		if (p9) *p9 = 0;
		if (p10) *p10 = 0;
		e.sound = p10 ? (u32)strtoul(p10 + 1, 0, 0) : 0;
		char *p11 = p10 ? strchr(p10 + 1, '|') : 0;
		char *p12 = p11 ? strchr(p11 + 1, '|') : 0;
		e.hires = p11 ? (int)strtol(p11 + 1, 0, 0) : 0;
		e.layout = p12 && p12[1] ? (int)strtol(p12 + 1, 0, 0) : 0;
		char *p13 = p12 ? strchr(p12 + 1, '|') : 0;
		e.border = p13 ? (int)strtol(p13 + 1, 0, 0) : 0;
		char *p14 = p13 ? strchr(p13 + 1, '|') : 0;
		char *p15 = p14 ? strchr(p14 + 1, '|') : 0;
		char *p16 = p15 ? strchr(p15 + 1, '|') : 0;
		char *p17 = p16 ? strchr(p16 + 1, '|') : 0;
		char *p18 = p17 ? strchr(p17 + 1, '|') : 0;
		char *p19 = p18 ? strchr(p18 + 1, '|') : 0;
		if (p19) *p19 = 0;
		snprintf(e.slot2, sizeof(e.slot2), "%s", p19 ? p19 + 1 : "");
		memset(e.shots, 0, sizeof(e.shots));
		for (u32 i = 0; p18 && i < sizeof(e.shots) / sizeof(e.shots[0]); i++) {
			e.shots[i] = (u32)strtoul(p18 + 1, 0, 0);
			p18 = strchr(p18 + 1, ',');
		}
		if (p15) *p15 = 0;
		if (p16) *p16 = 0;
		if (p17) *p17 = 0;
		snprintf(e.movie, sizeof(e.movie), "%s", p14 ? p14 + 1 : "");
		snprintf(e.save, sizeof(e.save), "%s", p15 ? p15 + 1 : "");
		snprintf(e.cheats, sizeof(e.cheats), "%s", p16 ? p16 + 1 : "");
		e.tv = p17 ? (u32)strtoul(p17 + 1, 0, 0) : 0;
		snprintf(e.pass, sizeof(e.pass), "%s", p8 ? p8 + 1 : "");
		snprintf(e.label, sizeof(e.label), "%s", p9 ? p9 + 1 : "");
		e.skip = false;
	}
	fclose(f);
	autoLogStatus("LOADED %d entries", s_autoCount);
	autoResume();
}
#endif

#ifdef DIIS_ARMWRESTLER_PROBE
#include "addons.h"
#endif

#ifdef DIIS_ARM7WRESTLER_PROBE
#include "addons.h"
#endif

#ifdef DIIS_ROCKWRESTLER_PROBE
#include "addons.h"
#endif

#ifdef DIIS_GBA_APU_SOAK
#include "addons.h"
#include "gba_apu.h"
#endif

#ifdef DIIS_GBA_IRQ_SOAK
#include "addons.h"
#endif

#ifdef DIIS_GBA_WAITCNT_SOAK
#include "addons.h"
#endif

#ifdef DIIS_GBA_DMA_SOAK
#include "addons.h"
#endif

#ifdef DIIS_GBA_SAVESTATE_SOAK
// gba-conformance sstest: addonsChangePak()/
// NDS_ADDON_NONE below (this soak's own CFlash-boot-hang sidestep, same as
// its siblings above) needs this declared -- missing here until the
// gba-conformance harness's first real build of this flag combo caught it
// (a plain compile error, not a behavior bug: every prior session that
// exercised DIIS_GBA_SAVESTATE_SOAK apparently did so incrementally
// against a tree where another *_SOAK flag was still also defined and had
// already pulled this header in).
#include "addons.h"
#endif

// SD-card diagnostic log used to confirm/deny whether draw_thread keeps
// making progress, vs. stalling waiting on vidmutex. Throttled - draw_thread
// runs every vsync and we only need the first handful of frames.
#ifdef GXRENDER_DEBUG_LOG
#include <stdio.h>
static void gxdbg_main(const char *msg)
{
	static int n = 0;
	if (n >= 400) return;
	n++;
	FILE *f = fopen("sd:/gxdbg.log", "a");
	if (f) { fprintf(f, "[main] %s\n", msg); fclose(f); }
}
#define GXDBG_MAIN(msg) gxdbg_main(msg)
#else
#define GXDBG_MAIN(msg)
#endif
#include "gekko_utils/usb2storage.h"
#include "gekko_utils/mload.h"

#include <ogc/system.h>

#define NUM_FRAMES_TO_TIME 60
#define FPS_LIMITER_FRAME_PERIOD 8
#define DEFAULT_FIFO_SIZE (256*1024)

NDS_header * header;

GXRModeObj *rmode = NULL;
Mtx44 perspective;
Mtx GXmodelView2D;
unsigned int *xfb[2]; // Double framebuffer [frameBuffer[fb]], XFB_W wide (xfb.h)
GXRModeObj viMode;    // rmode, XFB_W wide: the VI's mode and the XFBs' (xfb.h)
bool g_tv240;         // 240p (tvMode240())
bool g_flicker;       // "Flicker filter" (xfbCopyFilter())
int currfb;           // Current framebuffer (0 or 1)

static u8 gp_fifo[DEFAULT_FIFO_SIZE] __attribute__((aligned(32)));
static u16 TopScreen[256*192] __attribute__((aligned(32)));
static u16 BottomScreen[256*192] __attribute__((aligned(32)));

// direct-present fast path for GBA mode. Same
// 256x192 RGB5A3-swizzled layout as TopScreen/TopTex (so it drops straight
// into draw_thread's existing top-screen quad with no geometry changes),
// but its top-left [0,240)x[0,160) region is filled by a block-aligned
// memcpy straight out of gx_gba_render.cpp's own GX_CopyTex output
// (gxGbaBlitNativeTop()) instead of Draw()'s normal GPU_screen-sourced
// per-pixel RGB15_REVERSE conversion -- see Draw()'s and draw_thread's own
// comments below, and gx_gba_render.h's header comment, for the full
// reasoning. The border (right 16 / bottom 32 texels) is cleared once in
// init() and never touched again, matching TopScreen's own border which is
// likewise only ever cleared once and never repainted in GBA mode.
static u16 GbaTopScreen[256*192] __attribute__((aligned(32)));

static GXTexObj TopTex;
static GXTexObj BottomTex;
static GXTexObj CursorTex[3], CursorShadowTex[3];   // by cursor style; the dot has no shadow
static GXTexObj GbaTopTex;
// GBA mode's CPU-rendered frames: TopScreen (Draw()'s GPU_screen conversion) sampled GX_NEAR for the
// 2x present below; TopTex itself keeps the DS screens' filtering.
static GXTexObj GbaCpuTopTex;

// Set by Draw() (under vidmutex) each frame that GBA mode's GX path
// rendered natively this frame -- i.e. GbaTopScreen (not TopScreen) holds
// the current top-screen content and draw_thread should bind GbaTopTex
// instead of TopTex. Read by draw_thread under the same vidmutex critical
// section it already uses for its whole per-frame draw, so this is exactly
// as safe as TopScreen/BottomScreen's existing cross-thread protection --
// no new lock, no new race, just one more mutex-protected word alongside
// data that mutex was already guarding.
static bool GbaUseDirectTopTex = false;

// Task directpresent (gx_ds_present.h): set by Draw() under vidmutex when a DS engine's
// GX_CopyTex output is still the current content of that screen; draw_thread then binds
// DsDirectTex[screen] (pointing at the copy buffer) instead of TopTex/BottomTex.
static GXTexObj DsDirectTex[2];
static bool DsUseDirectTex[2] = { false, false };
#ifdef DSP_SWAPLOG
// Task ph-swapflicker instrumentation, per Draw(): draw_thread passes that presented, that
// found the hold set (a bound buffer refilled since Draw(); `wrong`: for the other screen),
// and that were held (skipped) because of it.
static u32 s_swPresents, s_swStale, s_swWrong, s_swHeld;
#endif
#if defined(DSP_SWAPLOG) || defined(DIIS_GXSTATS)
#include "harness/harness_profile.h"
#endif

// Present handshake (open-items E.30). draw_thread used to redraw whatever Draw() last bound
// once per vsync, on its own clock: the emulation's frame limiter (gettime, 59.83 Hz) and the
// VI (59.94 / 50 Hz) drift against each other, so whenever Draw() landed near a retrace two
// frames fell in one vsync interval (the first never scanned out) and none in the next (the
// previous one shown twice). Now draw_thread renders each frame Draw() produces into the back
// XFB as soon as that XFB is free, and the VI pre-retrace callback flips to it. The back XFB
// stays reserved until a retrace takes it, and Draw()'s current bindings act as a third
// buffer, so when the emulation keeps up every frame is scanned out for >= 1 vsync; when it
// runs ahead (two Draw()s while a finished frame still waits for its retrace) the frame in
// between is dropped whole, never torn; the emulation thread never waits for vsync.
// No third XFB (675 KB, MEM1).
static lwpq_t s_presentQueue = LWP_TQUEUE_NULL;   // draw_thread sleeps here; Draw() and the retrace wake it
static volatile u32 s_presentSeq;      // frames produced (Draw()), written under vidmutex
static volatile u32 s_presentRetraces; // retrace count (pre-retrace callback)
static volatile int s_presentDispFb;   // XFB the VI scans out
static volatile int s_presentReadyFb = -1;   // finished XFB waiting for the next retrace, -1 none
static volatile bool s_presentReadyNew;      // ...and it holds a frame not scanned out before
// The GUI draws while a game is loaded (in-game menu, back in the library): draw_thread stays asleep.
static volatile bool s_presentPark;
static volatile bool s_presentAsleep;        // draw_thread is in its wait, or just before / after one
// Re-present with no new frame after this many retraces (emulation stalled or paused: cursor,
// FPS overlay, layout change keep updating).
#define PRESENT_IDLE_RETRACES 6
#ifdef DIIS_GXSTATS
// Debug counters, emitted by Draw() every 60 produced frames (gxstats "present" line): frames
// produced, rendered to an XFB, scanned out (new frames latched), dropped (produced, never
// rendered), retraces that repeated the shown XFB, idle refreshes, hold skips, retraces.
static volatile u32 s_psRendered, s_psShown, s_psDropped, s_psRepeat, s_psRefresh, s_psHeld;
#endif

static void presentRetraceCb(u32)
{
	if (s_presentReadyFb >= 0) {
		VIDEO_SetNextFramebuffer(xfb[s_presentReadyFb]);
		VIDEO_Flush();   // applied by this same retrace handler, right after this callback
		s_presentDispFb = s_presentReadyFb;
		s_presentReadyFb = -1;
#ifdef DIIS_GXSTATS
		if (s_presentReadyNew) s_psShown++; else s_psRefresh++;
	} else {
		s_psRepeat++;
#endif
	}
	s_presentRetraces++;
	LWP_ThreadBroadcast(s_presentQueue);
}

#include "cursor_tex.h"   // Wii pointer + shadow (res/Wii_homebrew_cursors)
#include "cursor_small_tex.h"   // the same smaller, and the dot
// "Cursor style" (LibCursorStyle - 1): texture, size, the pixel that touches, and where the shadow lies.
struct CursorArt { u16 *data, *shadow; int w, h, hotX, hotY, shadowX, shadowY; };
static const CursorArt kCursorArt[3] = {
	{ CursorData, CursorShadowData, CURSOR_TEX_W, CURSOR_TEX_H, CURSOR_HOT_X, CURSOR_HOT_Y, 1, 2 },
	{ CursorSmallData, CursorSmallShadowData, CURSOR_SMALL_W, CURSOR_SMALL_H, CURSOR_SMALL_HOT_X, CURSOR_SMALL_HOT_Y, 1, 1 },
	{ CursorDotData, NULL, CURSOR_DOT_SIZE, CURSOR_DOT_SIZE, CURSOR_DOT_HOT, CURSOR_DOT_HOT, 0, 0 },
};
static int s_cursorStyle;
static int drawcursor = 1;
static volatile bool s_cursorIdle;     // a device in slot 2 has the sticks and the stylus is not in use: no cursor (cursorTick())
static volatile bool s_borderCursor;   // with a screen border: the cursor is shown (borderTick())
static bool drawfps = true;
static lwp_t vidthread = LWP_THREAD_NULL;    // once Execute() has let it go
static volatile bool s_presentGo;
mutex_t vidmutex = LWP_MUTEX_NULL;
static bool abort_thread = false;

static float nds_screen_size_ratio = 1.0f;
static u16 keypad;
static bool quit_game = false;

// Console Reset / Power and Wiimote power buttons. The callbacks run in interrupt
// context, so they only set flags; the game loop (or the ROM browser) sees quit_game,
// shuts the emulator down normally, then sys_exit() acts on the request. Dolphin's
// Stop presses Power and waits for the program to exit on its own, so without these
// it had to ask twice and force-stop.
static volatile bool sys_power_requested = false, sys_reset_requested = false;
static void on_reset_button(u32, void *) { sys_reset_requested = true; quit_game = true; }
static void on_power_button() { sys_power_requested = true; quit_game = true; }
static void on_wpad_power(s32) { sys_power_requested = true; quit_game = true; }
bool sys_exit_requested() { return sys_power_requested || sys_reset_requested; }

// Power: turn the console off. Reset or a normal quit: back to the loader.
static void sys_exit()
{
	if (sys_power_requested)
		SYS_ResetSystem(SYS_POWEROFF, 0, 0);
	exit(0);
}
volatile bool execute = false;
static bool show_console = false;
static int SkipFrame = 0;
static int SkipFrameTracker = 0;
static u32 acts;   // what the buttons pressed this frame do (ACT_BIT, library/lib_buttons.h)

// Which rendering core we are using (index into core3DList)
u8 current3Dcore = 1;

SoundInterface_struct *SNDCoreList[] = {
	&SNDDummy,
	//&SNDFile,
	&SNDOGC,
	NULL
};

GPU3DInterface *core3DList[] = {
	&gpu3DNull,
	&gpu3DRasterize,
	NULL
};

//////////////////////////////////////////////////////////////////
////////////////////// FUNCTION PROTOTYPES ///////////////////////
//////////////////////////////////////////////////////////////////

void init();
#ifdef DIIS_USE_LIBRARY
static void ApplyLibrary(const char *rom);
static void launchCheats();
static bool pickGame(std::string &rom, int &slot, const char *note);
static const char *loadError(int r);
static bool startSlot(int slot);
static bool cardLost(const char *file);
static void cardIdentify();
static lwp_t s_emuThread;
#else
bool PickDevice();
#endif
static void Draw(void);
void ShowFPS();
void DSExec();
static void gameMenu(GameMenuPage page = GM_PAGE_MENU) __attribute__((cold, noinline));
static inline void gameActionTick();
static inline bool gameActionDue();
static bool s_saving;              // the game is writing its save, as of this frame, or may be about to:
static int s_settle;               // ... frames it still gets after the menu ended it ("Saving..." is up before the first byte)
static bool s_noGame;              // left the library without a new game: about to quit
static void *draw_thread(void*);
static void startThreads();
void Execute();
void create_dummy_firmware();
bool CheckBios(bool);
#ifdef DIIS_MENU_TEST
static bool menuTestDue();
static void menuTestCmd(const char *a);
static bool s_micTest;
#else
static inline bool menuTestDue() { return false; }
#endif
static bool FindIOS(u32 ios);

//////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////

#ifdef HW_RVL
static bool FindIOS(u32 ios)
{
	s32 ret;
	u32 n;
	
	u64 *titles = NULL;
	u32 num_titles=0;
	
	ret = ES_GetNumTitles(&num_titles);
	if (ret < 0)
		return false;
	
	if(num_titles < 1) 
		return false;
	
	titles = (u64 *)memalign(32, num_titles * sizeof(u64) + 32);
	if (!titles)
		return false;
	
	ret = ES_GetTitles(titles, num_titles);
	if (ret < 0)
	{
		free(titles);
		return false;
	}
	
	for(n=0; n < num_titles; n++)
	{
		if((titles[n] & 0xFFFFFFFF)==ios) 
		{
			free(titles); 
			return true;
		}
	}
	free(titles); 
	return false;
}
#endif

#ifdef DIIS_USE_LIBRARY
// Dolphin's default "Store EFB Copies to Texture Only" keeps what the GPU copies out of memory. DiiS reads such copies: GBA games
// are black without them and DS 3D is one colour (SM64's letter scene). True if one does not arrive; never on a Wii.
static bool dolphinDropsCopies()
{
	const s32 fd = IOS_Open("/dev/dolphin", 0);
	if (fd < 0) return false;
	IOS_Close(fd);
	const GXColor c = { 0x28, 0xC0, 0x58, 0xFF }, black = { 0, 0, 0, 0 };
	const u32 cb = 32 * 32 * sizeof(u16);
	u16 *const buf = (u16 *)memalign(32, cb);   // (not static: MEM1 is short)
	if (!buf) return false;
	DCInvalidateRange(buf, cb);
	GX_SetTexCopySrc(0, 0, 32, 32);
	GX_SetTexCopyDst(32, 32, GX_TF_RGB565, GX_FALSE);
	GX_SetCopyClear(c, GX_MAX_Z24);
	GX_CopyTex(buf, GX_TRUE);
	GX_SetCopyClear(black, GX_MAX_Z24);   // (init()'s)
	GX_CopyTex(buf, GX_TRUE);
	GX_DrawDone();
	DCInvalidateRange(buf, cb);
	const bool drops = buf[32 * 16] != ((0x28 >> 3) << 11 | (0xC0 >> 2) << 5 | 0x58 >> 3);   // a texel in the middle
	free(buf);
	return drops;
}

// The way out of 240p for everything, for who sees nothing. (A Wiimote mostly connects later: LibraryScreen::update().)
static bool startHeldB()
{
	for (int i = 0, seen = 0; i < 40 && seen < 3; i++) {   // (a GameCube controller answers after some fields, too)
		VIDEO_WaitVSync();
		if (PAD_ScanPads() & 1) seen++;
		WPAD_ScanPads();
		if ((PAD_ButtonsHeld(0) & PAD_BUTTON_B) || (WPAD_ButtonsHeld(0) & (WPAD_BUTTON_B | WPAD_CLASSIC_BUTTON_B))) return true;
	}
	return false;
}
#endif

#ifdef __cplusplus
extern "C"
#endif

int main(int argc, char **argv){

	char filename[MAXPATHLEN];
	char *rom_filename = filename;
  
	moBoot();   // before the first other allocation and before any thread, video or SD
	init();
	borderBoot();

	log_console_init(&viMode, 0, XFB_PAD + 20, 30, rmode->fbWidth - 40, rmode->xfbHeight - 60);
	log_console_enable_video(true);
	//log_console_enable_log(true);

	VIDEO_WaitVSync();

#ifdef DIIS_USE_LIBRARY
	// DiiS/ lives on whichever device boot.dol was started from (argv[0] from
	// the loader; sd: when there's none, e.g. Dolphin); that device also
	// holds DS/BIOS. sd: is mounted either way (default ROM folders, old
	// saves), usb: also when a ROM folder or the game to start is on it.
	const bool device = argc > 0 && argv && !libArgPath(argv[0]).compare(0, 4, "usb:");
	const std::string argGame = libArgGame(argc, argv);   // WiiFlow, forwarders (lib_args.h); "": the library
	int bootStateSlot = -1;
	{
		fatMountSimple("sd", &__io_wiisd);
		if (device) {
			for (int i = 0; i < 11 && !fatMountSimple("usb", &__io_usbstorage); i++)
				sleep(1);
		}
		libInit(device ? "usb:/DiiS" : "sd:/DiiS", "sd:/DS/SAVES");
		bool usbFolder = false;
		for (size_t i = 0; i < libConfig().folders.size(); i++)
			usbFolder |= !strncmp(libConfig().folders[i].path.c_str(), "usb:", 4);
		const bool usbGame = !argGame.compare(0, 4, "usb:");   // (a drive may take as long as the app's own)
		if (!device && (usbFolder || usbGame)) {
			for (int i = 0; i < (usbGame ? 11 : 3) && !fatMountSimple("usb", &__io_usbstorage); i++)
				sleep(1);
		}
		tvSetShape(libConfig().tvShape);
		diisUpdateStart(argc > 0 ? argv[0] : NULL);   // the check runs while the menu is up
		if (libConfig().tv240 == LIB_TV240_ON) {
			if (startHeldB()) menuTv240Off();
			else tvMode240(true);
		}
	}
	// The game named by the arguments, else the menu (gui/gui_library.cpp):
	// Library -> Game -> Play / Load state. Home, Reset or Power there leave the app.
	{
		const char *const dolphin = dolphinDropsCopies() ? "Games will look wrong with this Dolphin setting.\nTurn off Graphics, Hacks,\n"
		                            "Store EFB Copies to Texture Only." : NULL;
		std::string rom = argGame, note;
		struct stat st;
		if (!rom.empty() && !libIsRomName(rom.c_str()))
			note = "DiiS only opens .nds and .gba files.\nIt can't open this one:\n" + rom;
		else if (!rom.empty() && (stat(rom.c_str(), &st) || !S_ISREG(st.st_mode)))
			note = "Game not found:\n" + rom + "\nPick it from the library instead.";
		if (rom.empty() || !note.empty()) {
			if (guiLibraryRun(rom, bootStateSlot, !note.empty() ? note.c_str() : dolphin) == GUI_EXIT) {
				tvMode240(false);
				sys_exit();
			}
		} else if (dolphin) {
			guiNote(dolphin);
		}
		diisUpdateStop();   // no network thread while a game runs
		strncpy(rom_filename, rom.c_str(), MAXPATHLEN - 1);
		rom_filename[MAXPATHLEN - 1] = 0;
	}
#else
#ifdef DIIS_AUTO_PLAYLIST
	bool device = false;
#else
	bool device = PickDevice();
#endif
  
	VIDEO_WaitVSync();

	if(!device){
		fatUnmount("sd:/");
		__io_wiisd.shutdown();
		fatMountSimple("sd", &__io_wiisd);
	}
	else {
		fatUnmount("usb:/");
		for(int i = 0; i < 11; i++) {
			bool isMounted = fatMountSimple("usb", &__io_usbstorage);
			if (isMounted) break;
			sleep(1);
		}
	}

	// Hardcoded ROM path for automated testing (see Makefile TESTDEFS); the
	// test builds have no ROM browser.
	strcpy(rom_filename, device ? "usb:/DS/ROMS/test.nds" : "sd:/DS/ROMS/test.nds");
#if !defined(DIIS_FORCE_ROM) && defined(DIIS_HARNESS) && defined(HARNESS_BOOT)
	// §3.4 boot manifest: sd:/harness.cfg (or usb:/) with >=1 rom= line drives
	// the playlist; no manifest -> test.nds as above.
	if (harness_boot_load(device ? "usb:" : "sd:") > 0) {
		strncpy(rom_filename, harness_boot_rom_path(), MAXPATHLEN - 1);
		rom_filename[MAXPATHLEN - 1] = 0;
		if (harness_boot_core() == 0 || harness_boot_core() == 1)
			current3Dcore = (u8)harness_boot_core();
		if (harness_boot_rendermode() >= 0 && harness_boot_rendermode() <= 2)
			gxSetRenderMode((RenderMode)harness_boot_rendermode());
		printf("harness: manifest %d ROM(s), frames_per_rom=%lu, core=%d, rendermode=%d\n",
			harness_boot_rom_count(),
			(unsigned long)harness_boot_frames_per_rom(), (int)current3Dcore,
			(int)gxRenderMode());
	}
#endif
#endif // !DIIS_USE_LIBRARY

#ifdef DIIS_USE_LIBRARY
	ApplyLibrary(rom_filename);
#endif

	// Harness transport bring-up. Probes NET -> GECKO -> SD (or a
	// pinned backend). No-op without -DDIIS_HARNESS; on failure it disables
	// itself and boot continues.
	harness_transport_init();

#if defined(DIIS_HARNESS) && defined(HARNESS_BOOT)
	// The core=/rendermode= manifest keys are applied above, before the
	// transport exists -- harness_send() is a silent no-op until
	// harness_transport_init() has picked a backend, so that printf never
	// reached sd:/bench.log. Log the values actually applied now that the
	// transport is up, so a boot with no live console (real hardware, no
	// network) still leaves a record of what ran.
	if (harness_boot_have()) {
		char hb_buf[96];
		snprintf(hb_buf, sizeof hb_buf, "boot: core=%d rendermode=%d",
			(int)current3Dcore, (int)gxRenderMode());
		harness_profile_log(hb_buf);
	}
#endif

	// §3.6: install the PPC exception panic hook now that the transport is up,
	// so any later trap ships a PKT_CRASH register dump + backtrace before the
	// machine halts. No-op without -DDIIS_HARNESS / -DHARNESS_CRASH.
	harness_crash_init();

	cflash_disk_image_file = NULL;

#if defined(DIIS_FORCE_ROM) || defined(DIIS_AUTO_PLAYLIST)
	// Root cause: the default CFlash slot-2 passthrough
	// (addonsInit()'s default pak) defaults to ADDON_CFLASH_MODE_Path with
	// an empty CFlash_Path (never assigned anywhere outside the interactive
	// config UI). cflash_init() -> cflash_build_fat() -> list_files("")
	// then recursively scans whatever the empty path resolves to on the
	// active filesystem device instead of failing cleanly, which is what
	// produced the "Using CFlash directory:"-then-frozen boot hang for any
	// GBA ROM staged as sd:/DS/ROMS/test.nds under -DDIIS_FORCE_ROM
	// (reproduced twice, isolated as reachable from every -DDIIS_FORCE_ROM
	// single-ROM test build, GBA or DS, not merely the five GBA soaks below
	// that each used to carry their own copy of this same sidestep). None
	// of these automated single-ROM test/bench builds exercise slot-2 CFlash
	// passthrough, so switch to the empty slot unconditionally here, before
	// MMU_Init()/addonsInit() runs, rather than gate it per soak macro.
	addonsChangePak("Empty");
#endif

#ifdef DIIS_ARMWRESTLER_PROBE
	// Slot-2 = flat host RAM (see armwrestler_probe_tick() below) instead of
	// the default CFlash passthrough, before MMU_Init()/addonsInit() runs.
	addonsChangePak("MemoryExpansion");
	// ExpMemory_reset() allocates expMemSize with `new` every NDS_Reset();
	// left at its 8MB default, a build with the JIT subsystem compiled in
	// (-DDIIS_JIT, i.e. any build without NOJIT=1 -- at the time this was
	// found the ARM7 slot was allocated at boot regardless of whether either
	// core's JIT was runtime-enabled) reliably freezes very early, before
	// even the first SMC-tracked memory access -- confirmed to be memory
	// exhaustion (the JIT's own arena/table allocations plus this 8MB
	// together overrun the Wii's MEM1), not a JIT execution bug: shrinking
	// this to what the probe actually uses (a few hundred bytes; 64 KB is
	// generous headroom) makes the freeze disappear outright, with no other
	// change. Left permanently small rather than only diagnostically --
	// there is no reason for this probe to ever want 8MB of slot-2 RAM.
	extern u32 expMemSize;
	expMemSize = 64 * 1024;
#if defined(DIIS_JIT)
	// armwrestler's ARM7 side (armwrestler-arm7.asm) is a one-instruction
	// stub -- `arm7_main: b arm7_main`, an intentional idle spin -- ARM7 is
	// never used for anything real here, so there is nothing for its JIT to
	// usefully compile. Leave it interpreted; free either way, and one less
	// variable when reading a result.
	jitArm7Enabled = false;
#endif
#endif

#ifdef DIIS_ARM7WRESTLER_PROBE
	// §18 arm7wrestler gate -- same slot-2 addon trick as §17's armwrestler
	// probe (see the block above), same 8MB-vs-64KB MEM1 exhaustion fix
	// applies here for the same reason.
	addonsChangePak("MemoryExpansion");
	extern u32 expMemSize;
	expMemSize = 64 * 1024;
#if defined(DIIS_JIT)
	// Opposite of §17's armwrestler probe: here the ARM7 side is the real
	// test content and the ARM9 side (armwrestler-arm9.asm) is upstream's
	// own trivial idle/vram-copy stub -- nothing for the ARM9 JIT to
	// usefully compile, so turn that off. jitArm7Enabled is deliberately
	// left alone (the runtime CPU mode defaults to JIT, and this forced-boot
	// probe skips the picker) -- exercising the ARM7 JIT is the entire point
	// of this probe; an interpreter-only baseline run means Interpreter mode
	// (jitSetEnabled(false)) or a NOJIT=1 build, not forcing this flag off
	// here.
	jitArm9Enabled = false;
#endif
#endif

#ifdef DIIS_ROCKWRESTLER_PROBE
	// §19 rockwrestler gate -- same slot-2 addon trick as §17/§18, same
	// 8MB-vs-64KB MEM1 exhaustion fix applies here for the same reason.
	addonsChangePak("MemoryExpansion");
	extern u32 expMemSize;
	expMemSize = 64 * 1024;
	// Unlike §17/§18: both CPUs are real content here (IPCSYNC/IPCFIFO/
	// WRAMCNT/VRAMCNT/TCM genuinely exercise ARM7+ARM9 together), so
	// jitArm7Enabled/jitArm9Enabled are deliberately left at their
	// defaults (runtime CPU mode JIT) -- an interpreter-only baseline run
	// means Interpreter mode or a NOJIT=1 build, not forcing either flag off
	// here.
#endif

	printf("Initializing virtual Nintendo DS...\n");

	if (CheckBios(device)) // See if we have external bios files
		printf("Found external BIOS files.  Will Use!\n");
	else
		printf("No external BIOS files found.\n");

	// Initialize the DS!
	NDS_Init();
	create_dummy_firmware(); // Must do for some games!

	NDS_3D_ChangeCore(current3Dcore);

	printf("Initialization successful!\n");

	enable_sound = true;

	if ( enable_sound) {
		printf("Setting up for sound...\n");
		SPU_Init(SNDCORE_OGC);
	}
  
	sdLogSetRom(rom_filename);   // per-game SD perf logs (sd_log_path.h)
#ifdef DIIS_AUTO_PLAYLIST
	autoPlaylistLoad();
	g_memReleasedHook = autoReleasedHook;
	{
		char buf[256];
		moBootInfo(buf, sizeof(buf));
		autoLogStatus("MEM1 %s", buf);
	}
	autoLogCard();
	if (s_autoCount == 0) {
		printf("Auto-playlist empty.\n");
		exit(0);
	}
	gxSetRenderMode(RenderMode::GxFast);
	gxSetA3dMode(A3dMode::Gpu);
	s_autoIdx = autoNext(0);
	if (s_autoIdx == s_autoCount) {
		autoLogStatus("ALL DONE");
		exit(0);
	}
#ifdef DIIS_PERFRUN
	prInit();
	{
		static lwp_t dog = LWP_THREAD_NULL;
		LWP_CreateThread(&dog, autoWatchdog, NULL, NULL, 32 * 1024, 80);
	}
#endif
#endif
	startThreads();
	printf("Placing ROM into virtual NDS...\n");
#if defined(DIIS_AUTO_PLAYLIST)
	if (!autoStart()) {
		autoLogStatus("ALL DONE");
		exit(0);
	}
#elif defined(DIIS_USE_LIBRARY)
	// launchCheats() and "Load state" come with the load: a state that does not load may send the player back.
	for (int r;;) {
		std::string rom;
		if ((r = NDS_LoadROM(rom_filename, cflash_disk_image_file)) >= 0) {
			launchCheats();
			if (bootStateSlot < 0 || startSlot(bootStateSlot)) break;
			NDS_CloseROM();
			r = 0;
		}
		if (!pickGame(rom, bootStateSlot, r < 0 ? loadError(r) : NULL)) sys_exit();
		strncpy(rom_filename, rom.c_str(), MAXPATHLEN - 1);
		rom_filename[MAXPATHLEN - 1] = 0;
	}
#else
	if (NDS_LoadROM(rom_filename, cflash_disk_image_file) < 0) {
		printf("Error loading ROM\n");
		tvMode240(false);
		exit(0);
	}
#endif

#if defined(DIIS_HARNESS) && defined(HARNESS_BOOT)
	// §3.4: manifest-driven savestate jump for the first playlist ROM (later
	// ROMs get it inside harness_boot_advance()). -1 / no manifest -> skipped.
	if (harness_boot_autoload_slot() >= 0)
		loadstate_slot(harness_boot_autoload_slot());
	if (harness_boot_frame_every() > 0)
		harness_frame_set_every(harness_boot_frame_every());
#endif

	execute = true;
	ctrls_block_held();   // the button that started it is not the game's

	log_console_enable_video(false);

	Execute();
	
	sys_exit();
}

//////////////////////////////////////////////////////////////////
//////////////////////////// FUNCTIONS ///////////////////////////
//////////////////////////////////////////////////////////////////

void GxRestorePresentState(void);

bool g_tv169 = false;

// Its picture has a texel per canvas pixel of 480 square-pixel lines.
static void cursorFilter()
{
	const u8 filter = g_tv240 || g_tv169 ? GX_LINEAR : GX_NEAR;   // two of its rows on one line in 240p; 3/4 as wide on 16:9
	for (int i = 0; i < 3; i++) {
		GX_InitTexObjFilterMode(&CursorTex[i], filter, filter);
		GX_InitTexObjFilterMode(&CursorShadowTex[i], filter, filter);
	}
}

void tvSetShape(int shape)
{
	g_tv169 = shape == TV_SHAPE_WII ? CONF_GetAspectRatio() == CONF_ASPECT_16_9 : shape == TV_SHAPE_169;
	cursorFilter();
	borderInvalidate();
}

void wideTapsBegin(f32 width)
{
	Mtx m;
	guMtxTrans(m, 0.5f / width, 0.0f, 0.0f);
	GX_LoadTexMtxImm(m, GX_TEXMTX6, GX_MTX2x4);
	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX0, GX_TEXMTX6);
	GX_SetNumTevStages(2);
	GX_SetTevDirect(GX_TEVSTAGE1);
	GX_SetTevSwapMode(GX_TEVSTAGE1, GX_TEV_SWAP0, GX_TEV_SWAP0);
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP0, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_CPREV, GX_CC_TEXC, GX_CC_HALF, GX_CC_ZERO);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
}

void wideTapsEnd()
{
	GX_SetNumTevStages(1);
	GX_SetNumTexGens(1);
}

// viMode from rmode: the VI scans XFB_W-wide framebuffers across the full visible width of
// the line (no black bars at the sides); GX keeps rendering 640 wide (rmode) into their middle (xfb.h).
static void setViMode()
{
	viMode = *rmode;
	viMode.fbWidth = XFB_W;
	viMode.viWidth = XFB_W;
	viMode.viXOrigin = (VI_MAX_WIDTH_NTSC - XFB_W) / 2;
}

// A new mode has no steady field yet: one frame, or until the first field is next.
static void waitField()
{
	VIDEO_WaitVSync();
	if (rmode->viTVMode & VI_NON_INTERLACE) VIDEO_WaitVSync();
	else while (VIDEO_GetNextField()) VIDEO_WaitVSync();
}

void tvMode240(bool on)
{
	static GXRModeObj *normal;     // init()'s
	if (on == g_tv240) return;
	if (!normal) normal = rmode;
	VIDEO_SetBlack(true);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	// The copies of 240 lines never clear the EFB's lower half: all of it once, here, as a 480-line copy.
	rmode = normal;
	GxRestorePresentState();
	GX_CopyDisp(xfbCopyDst(0), GX_TRUE);
	GX_DrawDone();
	setViMode();
	for (int i = 0; i < 2; i++) VIDEO_ClearFrameBuffer(&viMode, xfb[i], COLOR_BLACK);
	g_tv240 = on;
	if (on) {                      // always 60 Hz, PAL too
		const u32 tv = normal->viTVMode >> 2;
		rmode = tv == VI_NTSC ? &TVNtsc240Ds : tv == VI_MPAL ? &TVMpal240Ds : &TVEurgb60Hz240Ds;
		setViMode();
	}
	guiRestoreGx();                // the present state, for the new number of lines
	borderInvalidate();
	cursorFilter();
	VIDEO_Configure(&viMode);
	VIDEO_SetNextFramebuffer(xfb[currfb = 0]);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	waitField();
}

void init(){
	u32 xfbHeight;
	f32 yscale;

	GXColor background = {0, 0, 0, 0};
	currfb = 0;

	// button initialization
	PAD_Init();
	WPAD_Init();
	SYS_SetResetCallback(on_reset_button);
	SYS_SetPowerCallback(on_power_button);
	WPAD_SetPowerButtonCallback(on_wpad_power);
	GECKO_InputInit();   // USB Gecko / EXI debug-serial input routing (gekko_utils/geckoinput.h)
	VIDEO_Init();

	rmode = VIDEO_GetPreferredMode(NULL);

	switch (rmode->viTVMode >> 2)
	{
		case VI_NTSC: // 480 lines (NTSC 60hz)
			break;
		case VI_PAL: // 576 lines (PAL 50hz)
			rmode = &TVPal576IntDfScale;
			rmode->xfbHeight = 480;
			rmode->viYOrigin = (VI_MAX_HEIGHT_PAL - 480)/2;
			rmode->viHeight = 480;
			break;
		default: // 480 lines (PAL 60Hz)
			break;
	}

	setViMode();

	WPAD_SetDataFormat(WPAD_CHAN_ALL, WPAD_FMT_BTNS_ACC_IR);
	WPAD_SetVRes(WPAD_CHAN_ALL,viMode.viWidth,viMode.viHeight);
	WPAD_SetIdleTimeout(200);

	VIDEO_Configure(&viMode);

	xfb[0] = (u32 *)MEM_K0_TO_K1(SYS_AllocateFramebuffer(&viMode));
	xfb[1] = (u32 *)MEM_K0_TO_K1(SYS_AllocateFramebuffer(&viMode));

	VIDEO_ClearFrameBuffer(&viMode, xfb[0], COLOR_BLACK);
	VIDEO_ClearFrameBuffer(&viMode, xfb[1], COLOR_BLACK);
	VIDEO_SetNextFramebuffer (xfb[0]);

	VIDEO_SetBlack(FALSE);

	VIDEO_Flush();
	waitField();

	memset(gp_fifo, 0, DEFAULT_FIFO_SIZE);
	GX_Init(gp_fifo, DEFAULT_FIFO_SIZE);

	GX_SetCopyClear(background, GX_MAX_Z24);
 
	// other gx setup
	GX_SetViewport(0,0,rmode->fbWidth,rmode->efbHeight,0,1);
	yscale = GX_GetYScaleFactor(rmode->efbHeight,rmode->xfbHeight);
	xfbHeight = GX_SetDispCopyYScale(yscale);
	GX_SetScissor(0,0,rmode->fbWidth,rmode->efbHeight);
	GX_SetDispCopySrc(0,0,rmode->fbWidth,rmode->efbHeight);
	GX_SetDispCopyDst(XFB_W,xfbHeight);   // the XFBs' stride; 640 copied into the middle
	GX_SetCopyFilter(rmode->aa,rmode->sample_pattern,GX_TRUE,rmode->vfilter);
	GX_SetFieldMode(rmode->field_rendering,((rmode->viHeight==2*rmode->xfbHeight)?GX_ENABLE:GX_DISABLE));

	if (rmode->aa)
		GX_SetPixelFmt(GX_PF_RGB565_Z16, GX_ZC_LINEAR);
	else
		GX_SetPixelFmt(GX_PF_RGB8_Z24, GX_ZC_LINEAR);

	GX_SetCullMode(GX_CULL_NONE);
	GX_CopyDisp(xfbCopyDst(currfb),GX_TRUE);
	GX_SetDispCopyGamma(GX_GM_1_0);

	GX_SetNumChans(1);
	GX_SetNumTexGens(1);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);

	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetColorUpdate(GX_TRUE);

	guOrtho(perspective,0,480,0,640,0,300);   // edges of the 640x480 canvas: one unit = one pixel
	GX_LoadProjectionMtx(perspective, GX_ORTHOGRAPHIC);

	guMtxIdentity(GXmodelView2D);
	guMtxTransApply (GXmodelView2D, GXmodelView2D, 0.0F, 0.0F, -5.0F);
	GX_LoadPosMtxImm(GXmodelView2D,GX_PNMTX0);

	GX_SetViewport(0,0,rmode->fbWidth,rmode->efbHeight,0,1);
	GX_InvVtxCache();
	GX_ClearVtxDesc();
	GX_InvalidateTexAll();

	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);

	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);

	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);

	// In order to render the scene, we are taking all of the 
	// pixels and transforming them into a "texture" for the 
	// two quads that serve as our DS screens.
	GX_InitTexObj(&TopTex, TopScreen, 256, 192, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObj(&BottomTex, BottomScreen, 256, 192, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	for (int i = 0; i < 3; i++)
		for (int pass = 0; pass < 2; pass++) {
			const CursorArt &a = kCursorArt[i];
			u16 *data = pass ? a.data : a.shadow;
			if (!data) continue;
			GXTexObj *tex = pass ? &CursorTex[i] : &CursorShadowTex[i];
			DCFlushRange(data, a.w * a.h * 2);
			GX_InitTexObj(tex, data, a.w, a.h, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
			GX_InitTexObjLOD(tex, GX_NEAR, GX_NEAR, 0, 0, 0, GX_FALSE, GX_FALSE, GX_ANISO_1);   // crisp pixels
		}
	GX_InitTexObj(&GbaTopTex, GbaTopScreen, 256, 192, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjLOD(&GbaTopTex, GX_NEAR, GX_NEAR, 0, 0, 0, GX_FALSE, GX_FALSE, GX_ANISO_1);   // exact 2x blocks
	GX_InitTexObj(&GbaCpuTopTex, TopScreen, 256, 192, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjLOD(&GbaCpuTopTex, GX_NEAR, GX_NEAR, 0, 0, 0, GX_FALSE, GX_FALSE, GX_ANISO_1);

	CONF_Init();
	tvSetShape(TV_SHAPE_WII);

	memset(TopScreen, 0, 256*192*sizeof(*TopScreen));
	memset(BottomScreen, 0, 256*192*sizeof(*BottomScreen));
	DCFlushRange(TopScreen, sizeof(TopScreen));   // (draw_thread may present them before the first Draw())
	DCFlushRange(BottomScreen, sizeof(BottomScreen));
	// cleared once, here, and never touched
	// again outside the top-left [0,240)x[0,160) region gxGbaBlitNativeTop()
	// overwrites each frame -- see GbaTopScreen's own comment above.
	memset(GbaTopScreen, 0, sizeof(GbaTopScreen));
	DCFlushRange(GbaTopScreen, sizeof(GbaTopScreen));

	if (vidmutex == LWP_MUTEX_NULL)
		LWP_MutexInit(&vidmutex, false);

	FPSOverlay_Init();

	VIDEO_SetBlack(false);
}

// DS Engine B GX compositor: InitVideo()
// above establishes the GX "present" state -- viewport, scissor, projection,
// Z-mode, vertex format and, crucially, the EFB-copy source/destination
// registers GX_CopyDisp() reads -- exactly ONCE, and neither Draw() nor
// draw_thread re-applies any of it per frame. An engine-side GX compositor
// (source/gx/gx_ds_engineb_render.cpp) has to repoint all of those at its
// own 256x192 render+copy, so it calls this immediately afterwards, inside
// the same vidmutex critical section, to hand the FIFO back in the state
// draw_thread expects to find it in.
//
// Note GX_SetTexCopySrc/GX_SetTexCopyDst and GX_SetDispCopySrc/
// GX_SetDispCopyDst write the SAME hardware EFB-copy registers in libogc --
// re-issuing the display-copy pair here is not redundant with the viewport/
// scissor restore, it is what keeps draw_thread's GX_CopyDisp() copying the
// whole framebuffer instead of a 256x192 corner of it.
void xfbFillEdges(int i, u32 yuyv)
{
	const int pairs = XFB_PAD / 2, stride = XFB_W / 2;
	for (int y = 0; y < viMode.xfbHeight; y++) {
		u32 *row = (u32 *)xfb[i] + y * stride;
		for (int k = 0; k < pairs; k++)
			row[k] = row[stride - pairs + k] = yuyv;
	}
}

void xfbCopyFilter(bool on)
{
	// The standard weights of the interlaced modes (rmode->vfilter there; the progressive modes' own is none): the lines above,
	// the line itself and the line below get 16, 32 and 16 of 64, so the brightness stays.
	static u8 kFlicker[7] = { 8, 8, 10, 12, 10, 8, 8 };
	GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, on ? GX_TRUE : GX_FALSE, on ? kFlicker : rmode->vfilter);
}

void GxRestorePresentState(void)
{
	if (!rmode)
		return;

	GX_SetViewport(0, 0, rmode->fbWidth, rmode->efbHeight, 0, 1);
	GX_SetScissor(0, 0, rmode->fbWidth, rmode->efbHeight);

	f32 yscale = GX_GetYScaleFactor(rmode->efbHeight, rmode->xfbHeight);
	u32 xfbHeight = GX_SetDispCopyYScale(yscale);
	GX_SetDispCopySrc(0, 0, rmode->fbWidth, rmode->efbHeight);
	GX_SetDispCopyDst(XFB_W, xfbHeight);
	GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);

	GX_SetCullMode(GX_CULL_NONE);
	GX_SetNumChans(1);
	GX_SetNumTexGens(1);
	GX_SetNumTevStages(1);
	GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);

	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetColorUpdate(GX_TRUE);

	GX_LoadProjectionMtx(perspective, GX_ORTHOGRAPHIC);
	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);
	GX_SetCurrentMtx(GX_PNMTX0);

	GX_ClearVtxDesc();
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
}

#define RGB15_REVERSE(col) ( 0x8000 | (((col) & 0x001F) << 10) | ((col) & 0x03E0)  | (((col) & 0x7C00) >> 10) )

static volatile u8 s_boundHas = 3;   // g_gxDsHas of the frame the last Draw() bound

static void Draw(void) {
	// convert to 4x4 textels for GX
	u16 *sTop = (u16*)&GPU_screen;
	u16 *sBottom = sTop+256*192;
	u16 *dBottom = BottomScreen;
	{ PR_WAIT(PRW_VIDLOCK); LWP_MutexLock(vidmutex); }
	// Task gpu-overlap: draw_thread no longer drains the GPU under vidmutex, so its last present
	// may still be sampling the textures rewritten below (DsDirectTex's GX_InitTexObj is CPU-only).
	// Task mkds-perf: waited for only where one is rewritten. A DS frame presenting both screens
	// from their engines' copies rewrites none, and a present issued since this frame's
	// compositor pass sits behind that whole pass in the FIFO.
	if (gameInfo.isGBA) gxFenceWait(g_gxFencePresent);

	{ PZ_SCOPE(PZ_DRAW_CONVERT);

	// GBA-mode direct-present fast path.
	// gxGbaRenderFrame() already ran this frame (called from
	// gbaPpuEndFrame(), itself called from DSExec() on this same thread,
	// strictly before Draw() -- see NDSSystem.cpp's gbaExecFrame() call
	// site). If it rendered natively, its GX_CopyTex output is still
	// sitting in gx_gba_render.cpp's scratch buffer, already in the exact
	// RGB5A3-swizzled layout GbaTopTex needs -- gxGbaBlitNativeTop() block-
	// copies it straight into GbaTopScreen (no per-pixel unswizzle/
	// reconvert), which replaces the entire top-screen conversion loop
	// below for this frame. GPU_screen/GBA_screen are then filled only on
	// demand (lazy readback, gbaPpuResolveScreen in gba_ppu.h), which
	// harness_frame.cpp capture and GPU_screen-based savestate blobs do
	// through gxDsPresentResolveAll() -- this only changes which buffer supplies the
	// on-screen top-screen texture. draw_thread reads this same
	// vidmutex-protected flag to choose GbaTopTex over TopTex.
	GbaUseDirectTopTex = gameInfo.isGBA && gxGbaBlitNativeTop(GbaTopScreen);

	// Task directpresent: a GX-handled DS screen whose readback was deferred is presented
	// straight from its engine's tiled RGB5A3 copy (bit-identical to what the conversion
	// below would produce from the deferred readback); see gx_ds_present.h.
	for (int s = 0; s < 2; ++s) {
		DsUseDirectTex[s] = !gameInfo.isGBA && g_gxDsPresentPending[s] != NULL && ((g_gxDsHas >> s) & 1);
		if (DsUseDirectTex[s])
			GX_InitTexObj(&DsDirectTex[s], (void *)g_gxDsPresentPending[s], 256 * g_gxDsPresentSx[s], 192 * g_gxDsPresentSy[s], GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE);
		g_gxDsPresentBound[s] = DsUseDirectTex[s] ? g_gxDsPresentPending[s] : NULL;   // Task ph-swapflicker
	}
#ifdef DSP_SWAPLOG
	static u32 s_swDraws = 0;
	harness_profile_emitf("swlog f=%u off=%d,%d bound=%03x,%03x presents=%u stale=%u wrong=%u held=%u",
		++s_swDraws, (int)MainScreen.offset, (int)SubScreen.offset,
		(unsigned)((u32)g_gxDsPresentBound[0] & 0xFFF), (unsigned)((u32)g_gxDsPresentBound[1] & 0xFFF),
		s_swPresents, s_swStale, s_swWrong, s_swHeld);
	s_swPresents = s_swStale = s_swWrong = s_swHeld = 0;
	g_gxDsPresentHoldWrong = false;
#endif
	g_gxDsPresentHold = false;   // every bound buffer holds this frame's content again
	s_boundHas = g_gxDsHas;
	const bool noTop = !gameInfo.isGBA && !(g_gxDsHas & 1), noBottom = !(g_gxDsHas & 2);   // (not shown and not drawn: nothing to convert)

	if (!GbaUseDirectTopTex && !DsUseDirectTex[0] && !noTop) {
		gxFenceWait(g_gxFencePresent);
		u16 *dTop = TopScreen;
		for (int y = 0; y < 48; y++) {
			for (int h = 0; h < 4; h++) {
				for (int x = 0; x < 64; x++) {
					for (int w = 0; w < 4; w++)
						*dTop++ = RGB15_REVERSE(sTop[w]);
					dTop+=12;     // next tile
					sTop+=4;
				}
				dTop-=1020;     // next line
			}
			dTop+=1008;       // next row
		}
		DCFlushRange(TopScreen, 256*192*2);
	}

	if (!DsUseDirectTex[1] && !gameInfo.isGBA && !noBottom) {   // GBA mode presents no bottom screen
	gxFenceWait(g_gxFencePresent);
	for (int y = 0; y < 48; y++) {
		for (int h = 0; h < 4; h++) {
			for (int x = 0; x < 64; x++) {
				for (int w = 0; w < 4; w++)
					*dBottom++ = RGB15_REVERSE(sBottom[w]);
				dBottom+=12;     // next tile
				sBottom+=4;
			}
			dBottom-=1020;     // next line
		}
		dBottom+=1008;       // next row
	}
	DCFlushRange(BottomScreen, 256*192*2);
	}

	if (GbaUseDirectTopTex)
		DCFlushRange(GbaTopScreen, 256*192*2);
	// Invalidate TMEM after CPU rewrites a present texture (GBA, or DS CPU-rendered/bailed screen):
	// TMEM may still cache lines from a present that ran before the rewrite above. Skipped on
	// GX-handled DS frames (both DsUseDirectTex[0] and [1] true), keeping 3D TMEM warm.
	// (There, too, nothing stale can be sampled: the engine invalidates TMEM right behind the EFB
	// copy that refills a present buffer, in the same vidmutex section.)
#ifndef DSP_MUTATE_NOINV
	if (gameInfo.isGBA || !(DsUseDirectTex[0] || noTop) || !(DsUseDirectTex[1] || noBottom))
		GX_InvalidateTexAll();
#endif
	gxRaceCheckPresent(GbaUseDirectTopTex ? GbaTopScreen : DsUseDirectTex[0] ? g_gxDsPresentBound[0] : TopScreen,
	                   DsUseDirectTex[1] ? g_gxDsPresentBound[1] : BottomScreen);
	} // PZ_DRAW_CONVERT

	s_presentSeq = s_presentSeq + 1;   // a new frame for draw_thread (handshake above)
	LWP_MutexUnlock(vidmutex);
	if (s_presentQueue != LWP_TQUEUE_NULL)
		LWP_ThreadSignal(s_presentQueue);
	gxTlutCheckTick();
	gxRaceCheckTick();
	gxStreamCheckTick();

#ifdef DIIS_GXSTATS
	{
		static u64 s_psT0;
		static u32 s_psRetr0;
		if (s_presentSeq % 60 == 0) {
			const u64 now = gettime();
			u32 level;
			_CPU_ISR_Disable(level);
			const u32 rd = s_psRendered, sh = s_psShown, dr = s_psDropped, rp = s_psRepeat,
				rf = s_psRefresh, hd = s_psHeld, rt = s_presentRetraces;
			s_psRendered = s_psShown = s_psDropped = s_psRepeat = s_psRefresh = s_psHeld = 0;
			_CPU_ISR_Restore(level);
			if (s_psT0)
				harness_profile_emitf("present prod=60 rendered=%u shown=%u dropped=%u repeat=%u refresh=%u held=%u vsync=%u ms=%u",
					rd, sh, dr, rp, rf, hd, rt - s_psRetr0, (unsigned)ticks_to_millisecs(now - s_psT0));
			s_psT0 = now;
			s_psRetr0 = rt;
		}
	}
#endif

	return;
}

static volatile bool change_screen_layout = true;
static volatile u32 want_screen_layout = SCREEN_VERT_NORMAL;
// 240p (docs/240p.md) has its own: a screen at 512x192, both next to each other at 320x192, or a large one with a small one
// (layoutPlaces()). Every DS line of a screen is one TV line, but for the small one over a corner. game.ini has the index: new ones go last.
static const u8 kLayouts240[] = { SCREEN_MAIN_NORMAL, SCREEN_SUB_NORMAL, SCREEN_HORI_NORMAL,
	SCREEN_MAIN_SIDE, SCREEN_SUB_SIDE, SCREEN_MAIN_INSET, SCREEN_SUB_INSET };
static LibLaunch s_launch;         // the running game's folder and settings
static bool s_launchOk;            // ... it has a folder
static u32 s_otherLayout = SCREEN_MAIN_NORMAL;   // the layout of the TV mode that is not in use
static int layoutCount(bool tv240 = g_tv240) { return tv240 ? (int)sizeof(kLayouts240) : (int)SCREEN_MAX; }
static u32 layoutAt(int i, bool tv240 = g_tv240)
{
	if (i < 0 || i >= layoutCount(tv240)) i = 0;
	return tv240 ? kLayouts240[i] : (u32)i;
}
static int layoutIndex(u32 l)
{
	if (!g_tv240) return l;
	for (int i = 0; i < layoutCount(); i++) if (kLayouts240[i] == l) return i;
	return 0;
}
#ifdef DIIS_AUTO_PLAYLIST
static void autoLayout(int l) { want_screen_layout = layoutAt(layoutIndex(l)); change_screen_layout = true; }
static void autoFlicker(bool on) { if (on != g_flicker) { g_flicker = on; borderInvalidate(); } }   // (as applyLaunchModes())
#endif

// The DS screens a layout shows, bit 0 top, 1 bottom. Only those are drawn (gx_ds_present.h), so a new layout waits for the
// first frame that has its screens: with one asked for, a frame is drawn for both the old and the new layout (DSExec()).
static u8 layoutSlots(u32 l)
{
	return l == SCREEN_MAIN_NORMAL || l == SCREEN_MAIN_STRETCH ? 1 : l == SCREEN_SUB_NORMAL || l == SCREEN_SUB_STRETCH ? 2 : 3;
}
static bool layoutReady(u32 l) { return !(layoutSlots(l) & ~s_boundHas); }

// Side by side a screen of 128x96 beside one of exactly 2x cannot be read, and beside one of 1.5x there is no double 3D: so 1.75x and
// 0.75x. Over a corner, the small one lies where games keep least: for the top screen at the bottom right (lap, time and lives are
// at the top), for the bottom one at the top right (its buttons are at the bottom). 24 lines from the edge, as the screen
// borders: TVs cut some off.
// 240p: beside a large screen of 448 dots the other one has 192, and all its 192 lines: squeezed, but the text stays. The one over a
// corner is 256x96, each line the mean of two, and lies half beside the large screen (512 dots, moved to the left edge): it hides 128x84
// dots of it. With fewer dots or lines text cannot be read.
// 16:9 (tvWide()): every width is 3/4 of what it is for that height on 4:3, and what 4:3 has no room for is larger: side by side
// each DS pixel is one dot wide (1x by 4/3), and large and small are 1.5x2 and 1x4/3, together the canvas's 640. The one over a corner
// lies nearly beside the large screen, and hides 32 dots of it. False: a layout that fills the TV, as on 4:3.
static bool layoutPlacesWide(u32 l, ScreenPlace p[2])
{
	const f32 k43 = 4.0f / 3.0f;
	const int big = l == SCREEN_SUB_SIDE || l == SCREEN_SUB_INSET ? 1 : 0;
	ScreenPlace a, b;      // top and bottom; of the last four the large and the small one
	switch (l)
	{
		case SCREEN_VERT_NORMAL:    a = (ScreenPlace){ 224, 48, 0.75f, 1.0f }; b = a; b.y = 240; break;
		case SCREEN_VERT_SEPARATED: a = (ScreenPlace){ 224, 32, 0.75f, 1.0f }; b = a; b.y = 256; break;
		case SCREEN_HORI_NORMAL:    a = (ScreenPlace){ 64, 112, 1.0f, k43 };   b = a; b.x = 320; break;
		case SCREEN_MAIN_NORMAL:
		case SCREEN_SUB_NORMAL:     a = b = (ScreenPlace){ 128, 48, 1.5f, 2.0f }; break;
		case SCREEN_MAIN_SIDE:
		case SCREEN_SUB_SIDE:       a = (ScreenPlace){ 0, 48, 1.5f, 2.0f };    b = (ScreenPlace){ 384, 112, 1.0f, k43 }; break;
		case SCREEN_MAIN_INSET:
		case SCREEN_SUB_INSET:      a = (ScreenPlace){ 0, 0, 1.875f, 2.5f };   b = (ScreenPlace){ 448, big ? 24 : 480 - 192 - 24, 0.75f, 1.0f }; break;
		default:                    return false;
	}
	p[big] = a;
	p[!big] = b;
	return true;
}

static void layoutPlaces(u32 l, ScreenPlace p[2])
{
	if (tvWide() && layoutPlacesWide(l, p)) return;
	const int W = rmode->viWidth, H = rmode->viHeight;
	const int big = l == SCREEN_SUB_SIDE || l == SCREEN_SUB_INSET ? 1 : 0;   // of the last four
	ScreenPlace &t = p[0], &b = p[1];
	t.sx = t.sy = 1.0f;

	switch (l)
	{
		case SCREEN_HORI_NORMAL:
			if (g_tv240) {      // 320x384 of the canvas each: 192 lines
				t.sx = 1.25f;
				t.sy = 2.0f;
				t.x = 0;
				t.y = b.y = 48;
				b.x = 320;
				break;
			}
			// not scaled
			t.x = W / 2 - 256;
			b.x = W / 2;
			t.y = b.y = H / 2 - 96;
			break;

		case SCREEN_HORI_STRETCH:
			//scaled
			t.sx = W / 512.0f;
			t.sy = H / 192.0f;
			t.x = t.y = b.y = 0;
			b.x = W / 2;
			break;

		case SCREEN_VERT_NORMAL:
		default:
			// normal
			t.x = b.x = W / 2 - 128;
			t.y = H / 2 - 192;
			b.y = H / 2;
			break;

		case SCREEN_VERT_SEPARATED:
			// normal
			t.x = b.x = W / 2 - 128;
			t.y = H / 2 - 192 - 16;   // 32 lines above and below: room for the screen border's edge
			b.y = H / 2 + 16;
			break;

		case SCREEN_VERT_STRETCH:
			// stretched
			t.sx = W / 256.0f;
			t.sy = H / 384.0f;
			t.x = t.y = b.x = 0;
			b.y = H / 2;
			break;

		case SCREEN_MAIN_STRETCH:
		case SCREEN_SUB_STRETCH:
			t.sx = W / 256.0f;
			t.sy = H / 192.0f;
			t.x = t.y = b.x = b.y = 0;
			break;

		case SCREEN_MAIN_NORMAL:
		case SCREEN_SUB_NORMAL:
			// exactly 2x, as GBA games: 512x384 at (64, 48) of the 640x480 canvas
			t.sx = t.sy = 2.0f;
			t.x = b.x = 64;
			t.y = b.y = 48;
			break;

		case SCREEN_MAIN_SIDE:
		case SCREEN_SUB_SIDE: {
			const ScreenPlace large = { 0, 72, 1.75f, 1.75f }, small = { 448, 168, 0.75f, 0.75f };   // 448x336, 192x144
			const ScreenPlace large240 = { 0, 48, 1.75f, 2.0f }, small240 = { 448, 48, 0.75f, 2.0f };
			p[big] = g_tv240 ? large240 : large;
			p[!big] = g_tv240 ? small240 : small;
			return;
		}

		case SCREEN_MAIN_INSET:
		case SCREEN_SUB_INSET: {
			const ScreenPlace large = { 0, 0, 2.5f, 2.5f }, small = { 640 - 192 - 16, big ? 24 : 480 - 144 - 24, 0.75f, 0.75f };
			const ScreenPlace large240 = { 0, 48, 2.0f, 2.0f }, small240 = { 640 - 256, big ? 24 : 480 - 192 - 24, 1.0f, 1.0f };
			p[big] = g_tv240 ? large240 : large;
			p[!big] = g_tv240 ? small240 : small;
			return;
		}
	}
	b.sx = t.sx;
	b.sy = t.sy;
}

static void do_screen_layout()
{
	change_screen_layout = false;

	screen_layout = want_screen_layout < SCREEN_MAX ? want_screen_layout : SCREEN_VERT_NORMAL;
	layoutPlaces(screen_layout, g_screenPlace);
	// Where the 3D picture is worth drawing at 2x (gx_hires.h).
	for (int i = 0; i < 2; i++) {
		const bool shown = layoutSlots(screen_layout) >> i & 1;
		gxHiSetLayout(i, !shown ? 0 : g_tv240 ? 1.0f : g_screenPlace[i].sx, !shown ? 0 : g_tv240 ? 1.0f : g_screenPlace[i].sy);   // (240p: no line to show it on)
	}
}

// The touch cursor (the hand or the dot), its fingertip / centre at canvas pixel (px, py), blue while over a shell button.
// The hands' shadow first, offset.
static void drawCursor(f32 px, f32 py, bool hover)
{
	const CursorArt &a = kCursorArt[s_cursorStyle];
	const f32 z = tvWide() ? 0.75f : 1.0f, w = a.w * z;
	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);
	for (int pass = a.shadow ? 0 : 1; pass < 2; pass++) {
		const f32 x = px - a.hotX * z + (pass ? 0 : a.shadowX * z);
		const f32 y = py - a.hotY + (pass ? 0 : a.shadowY);
		if (pass && hover) {
			static const GXColor blue = { 120, 205, 255, 255 };
			GX_SetTevKColor(GX_KCOLOR3, blue);
			GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K3);
			GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_ZERO);
		}
		GX_LoadTexObj(pass ? &CursorTex[s_cursorStyle] : &CursorShadowTex[s_cursorStyle], GX_TEXMAP0);
		GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
			GX_Position2f32(x, y);
			GX_TexCoord2f32(0, 0);
			GX_Position2f32(x, y + a.h);
			GX_TexCoord2f32(0, 1);
			GX_Position2f32(x + w, y + a.h);
			GX_TexCoord2f32(1, 1);
			GX_Position2f32(x + w, y);
			GX_TexCoord2f32(1, 0);
		GX_End();
	}
	if (hover) GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
}

static void cursorCanvas(int &x, int &y)
{
	int ox, oy;
	float sx, sy;
	cursorSpace(ox, oy, sx, sy);
	x = (int)roundf(ox + cursor.x * sx);
	y = (int)roundf(oy + cursor.y * sy);
}

// A DS screen's texture on its place.
static void drawScreen(GXTexObj tex, const ScreenPlace &p)
{
	// Nearest sampling in the unscaled layouts, where the quads sit on whole pixels
	// and map one texel to one pixel. GX's pixel centre is 7/12 of a pixel, not 1/2 (Dolphin
	// models the same), so bilinear there mixed 1/12 of the texel to the right and 1/12 of the
	// one below into every pixel (Dolphin XFB dump: 0.85 own + 0.07 right + 0.07 below): each
	// 1-pixel edge got a ghost on its right / lower side (NSMB pipe rims, the goal flag looked
	// ~1 px off). Nearest picks the right texel for any sample point within the texel. So do the
	// single-screen layouts, exactly 2x (every DS pixel 2x2, or a 2x 3D picture 1:1). The
	// other scales keep bilinear (non-integer), and so does 1x in 240p, where a line is two DS lines.
	// 1.5x2, on 16:9, has a filter of its own (wideTapsBegin(); of a 2x picture it takes the mean of the two texels a dot covers).
	const f32 lines = g_tv240 ? p.sy * 0.5f : p.sy;   // per DS line
	const bool taps = p.sx == 1.5f && p.sy == 2.0f;
	const u8 filter = taps || (p.sx == p.sy && ((p.sx == 1.0f && !g_tv240) || p.sx == 2.0f)) ? GX_NEAR : GX_LINEAR;
	// 240p, bilinear for the scale sideways: no line may mix with the next one, so up by that 1/12: each sample lies in the
	// middle of its texel row (or, two DS lines on one, right between them). A screen made smaller: by it both ways, or thin
	// strokes lean to one side.
	const bool small = filter == GX_LINEAR && p.sx <= 1.0f;
	const f32 s0 = taps ? -WIDE_TAP / 256 : small ? -1.0f / (12 * 256 * p.sx) : 0.0f, s1 = 1.0f + s0;
	const f32 t0 = small || (g_tv240 && filter == GX_LINEAR) ? -1.0f / (12 * 192 * lines) : 0.0f, t1 = 1.0f + t0;
	const f32 x0 = p.x, y0 = p.y, x1 = x0 + width * p.sx, y1 = y0 + height * p.sy;
	GX_InitTexObjFilterMode(&tex, filter, filter);
	GX_LoadTexObj(&tex, GX_TEXMAP0);
	if (taps) wideTapsBegin(256);
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
		GX_Position2f32(x0, y0);
		GX_TexCoord2f32(s0, t0);
		GX_Position2f32(x0, y1);
		GX_TexCoord2f32(s0, t1);
		GX_Position2f32(x1, y1);
		GX_TexCoord2f32(s1, t1);
		GX_Position2f32(x1, y0);
		GX_TexCoord2f32(s1, t0);
	GX_End();
	if (taps) wideTapsEnd();
}

// The game's picture as its last Draw() bound it, on the 640x480 canvas in the present state. Under vidmutex, or
// with draw_thread parked. Leaves the Z test off.
static void drawPicture(bool withCursor)
{
	GX_LoadPosMtxImm(GXmodelView2D, GX_PNMTX0);

	// No depth test for the screen/cursor/FPS quads. The compositors draw their 3D into the
	// EFB corner (0,0)-(256,192), which the top screen overlaps on the TV (its left 64
	// columns in the default layout), and copy it out with Z update off (gxDsBSetup2DState),
	// so the copy clear leaves that Z in place: a LEQUAL test then dropped the top screen
	// wherever the 3D had written a nearer depth (GxFast: a black box at the top screen's
	// left, every other frame).
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);

	GXDBG_MAIN("draw_thread: matrix set up");

	// GBA mode: the 240x160 frame (the top-left of GbaTopTex or TopScreen) as one flat integer
	// 2x nearest-neighbour image, 480x320 centred on the 640x480 canvas, which the XFB copy keeps
	// 1:1 in every video mode (efbHeight == xfbHeight == 480, PAL included: init(); 240p has one line
	// for two of the canvas, so one per GBA line). No DS screen
	// layout, scale, rotation, bottom screen or touch cursor. The quad's edges sit on whole pixels
	// and each output pixel centre samples a texel at 1/4 or 3/4, so every GBA pixel is exactly
	// 2x2 output pixels; x = 80 (+ XFB_PAD) is even, so each YUYV pair holds one GBA pixel.
	// 16:9: 1.5x2 (wideTapsBegin()), 360x320.
	const bool gbaPresent = gameInfo.isGBA;
	if (gbaPresent) {
		const bool wide = tvWide();
		const f32 gw = wide ? 360 : 2 * 240, gx0 = (640 - gw) / 2, gy0 = (480 - 2 * 160) / 2;
		const f32 gs0 = wide ? -WIDE_TAP / 256 : 0.0f, gs1 = gs0 + 240.0f / 256.0f, gt1 = 160.0f / 192.0f;
		GX_LoadTexObj(GbaUseDirectTopTex ? &GbaTopTex : &GbaCpuTopTex, GX_TEXMAP0);
		if (wide) wideTapsBegin(256);
		GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
			GX_Position2f32(gx0, gy0);
			GX_TexCoord2f32(gs0, 0);
			GX_Position2f32(gx0, gy0 + 2 * 160);
			GX_TexCoord2f32(gs0, gt1);
			GX_Position2f32(gx0 + gw, gy0 + 2 * 160);
			GX_TexCoord2f32(gs1, gt1);
			GX_Position2f32(gx0 + gw, gy0);
			GX_TexCoord2f32(gs1, 0);
		GX_End();
		if (wide) wideTapsEnd();
	}

	const u8 slots = gbaPresent ? 0 : layoutSlots(screen_layout);
	for (int n = 0; n < 2; n++) {
		const int i = screen_layout == SCREEN_SUB_INSET ? !n : n;   // the small one over the large one
		if (!(slots >> i & 1)) continue;
		GXDBG_MAIN("draw_thread: screen quad start");
		// GbaUseDirectTopTex was set by
		// Draw() under this same vidmutex critical section, strictly
		// before draw_thread could observe it (Draw() runs on the
		// emulation thread and always unlocks vidmutex before
		// draw_thread's next lock can succeed) -- see Draw()'s comment.
		drawScreen(DsUseDirectTex[i] && !(i == 0 && GbaUseDirectTopTex) ? DsDirectTex[i] : i ? BottomTex : GbaUseDirectTopTex ? GbaTopTex : TopTex, g_screenPlace[i]);
		GXDBG_MAIN("draw_thread: screen quad end");
	}

	// CURSOR: at native resolution (one texel per canvas pixel); only its
	// hotspot goes by the bottom screen's place and scale.
	if (withCursor && (slots & 2)) {
		GXDBG_MAIN("draw_thread: cursor quad start");
		int cx, cy;
		cursorCanvas(cx, cy);
		drawCursor(cx, cy, false);
		GXDBG_MAIN("draw_thread: cursor quad end");
	}
}

// The game's picture inside the screen border, with everything that lies over both, for XFB currfb. Under vidmutex.
static void drawWithBorder()
{
	static bool wasConsole;
	if (show_console || wasConsole) borderInvalidate();   // (it writes in the XFBs)
	wasConsole = show_console;

	BorderOver over[3];
	int n = 0, cx, cy;
	const bool fps = drawfps, cur = s_borderCursor, hover = borderHover();
	if (fps) over[n++] = FPSOverlay_Rect();
#ifdef DIIS_AUTO_PLAYLIST
	over[n] = FPSOverlay_LabelRect();
	if (over[n].r.w) n++;
#endif
	cursorCanvas(cx, cy);
	if (cur) {
		// (16:9: it is 3/4 as wide, and lies within that)
		const CursorArt &a = kCursorArt[s_cursorStyle];
		const BorderOver o = { { cx - a.hotX, cy - a.hotY, a.w + 1, a.h + 2 }, hover };
		over[n++] = o;
	}
	borderPresentBegin(currfb, over, n);
	drawPicture(false);
	if (fps) FPSOverlay_DrawPlate();
#ifdef DIIS_AUTO_PLAYLIST
	FPSOverlay_LabelDraw(true);
#endif
	if (cur) drawCursor(cx, cy, hover);
}

static void *draw_thread(void*){
	while (!s_presentGo) LWP_ThreadSleep(s_presentQueue);   // made before the first game (startThreads), needed with it
	u32 lastSeq = s_presentSeq, lastRetrace = s_presentRetraces;
	prThreadIs("present");
	hangWatchThread("present");

	while(1){
		// Present handshake: wait until the back XFB is free (the last finished one was taken by
		// a retrace) and there is something to present.
		{
			u32 level;
			_CPU_ISR_Disable(level);   // no lost wakeup (Draw() and the retrace callback signal)
			while (!abort_thread && (s_presentPark || !(s_presentReadyFb < 0 && (s_presentSeq != lastSeq || (change_screen_layout && layoutReady(want_screen_layout))
			                                                   || s_presentRetraces - lastRetrace >= PRESENT_IDLE_RETRACES)))) {
				s_presentAsleep = true;
				LWP_ThreadSleep(s_presentQueue);
			}
			s_presentAsleep = false;
			_CPU_ISR_Restore(level);
		}
		if (abort_thread)
			break;

		GXDBG_MAIN("draw_thread: waiting for vidmutex");
		LWP_MutexLock(vidmutex);
		GXDBG_MAIN("draw_thread: vidmutex acquired");
		if(change_screen_layout && layoutReady(want_screen_layout))	// call it only when necessary.
			do_screen_layout();
		const u32 seq = s_presentSeq;   // the frame the current bindings hold
#ifdef DSP_MUTATE_DROPPRESENT
		if (seq != lastSeq && (seq & 3) == 3) {   // test: a dropped present, whatever the host's timing
			LWP_MutexUnlock(vidmutex);
			lastSeq = seq;
			lastRetrace = s_presentRetraces;
			continue;
		}
#endif

		// Task ph-swapflicker (gx_ds_present.h): an engine has refilled a bound copy buffer with
		// the next frame (maybe the other screen's content) and Draw() has not rebound yet.
		// Keep showing the last XFB, which was made from the old content.
#ifdef DSP_SWAPLOG
		if (g_gxDsPresentHold) {
			s_swStale += 1; if (g_gxDsPresentHoldWrong) s_swWrong += 1;
		}
#endif
#ifndef DSP_MUTATE_SWAPFLICKER
		if (g_gxDsPresentHold || (screen_layout < SCREEN_MAX && !layoutReady(screen_layout))) {   // (or a frame begun before the layout changed)
#ifdef DSP_SWAPLOG
			s_swHeld += 1;
#endif
#ifdef DIIS_GXSTATS
			s_psHeld++;
#endif
			LWP_MutexUnlock(vidmutex);
			// That frame is lost; wait for the Draw() that rebinds (or the idle refresh).
#ifdef DIIS_GXSTATS
			s_psDropped += seq - lastSeq;
#endif
			lastSeq = seq;
			lastRetrace = s_presentRetraces;
			continue;
		}
#endif
#ifdef DSP_SWAPLOG
		s_swPresents += 1;
#endif

		PR_GPU_BEGIN();

		// The back XFB: free (s_presentReadyFb < 0, which only this thread sets), and the VI
		// left it at the retrace that flipped to the other one.
		currfb = s_presentDispFb ^ 1;

		const bool border = borderSelect(gameInfo.isGBA, screen_layout);
		if (border)
			drawWithBorder();
		else {
			drawPicture(drawcursor && !s_cursorIdle);

			// On-screen FPS counter, top-left corner (outside the DS screen area).
			if (drawfps) FPSOverlay_Draw();
#ifdef DIIS_AUTO_PLAYLIST
			FPSOverlay_LabelDraw(false);
#endif
		}

		// Task gpu-overlap: no GX_DrawDone under vidmutex. It used to drain the compositor's
		// queued work too, holding vidmutex (and so the emulation thread's next compositor
		// pass) for the whole GPU backlog. The FIFO runs the copy after the quads; a fence
		// covers the CPU-side reuse (Draw() waits on g_gxFencePresent before rewriting the
		// present textures) and the XFB flip waits for it below, outside the lock.

		// The XFBs' edge columns (xfb.h) hold whatever the menu left there: the border goes
		// on in them, or the game's picture is on black.
		borderEdges(currfb, 255);

		GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);   // GxRestorePresentState's; Z update on so this clear resets Z too
		// No vertical (deflicker) filter on the display copy (DS and GBA) unless "Flicker filter" asks for it: vf=GX_FALSE
		// loads {0,0,21,22,21,0,0}, all taps on the row itself (taps 0-1 / 5-6 are the rows above / below), i.e. 1:1. The
		// interlaced modes' rmode->vfilter {8,8,10,12,10,8,8} mixes 1/4 of each neighbouring row in, which smears the DS
		// screens' 1-pixel edges over 3 rows (NSMB pipe rims, the goal flag) and the GBA's 2x rows.
		xfbCopyFilter(g_flicker);
		if (border) borderPresentCopy(currfb);
		else GX_CopyDisp(xfbCopyDst(currfb),GX_TRUE);
		GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);
		GXDBG_MAIN("draw_thread: GX_CopyDisp done");
		PR_GPU_TAG(PRG_PRESENT);
		const u16 presentTok = g_gxFencePresent = gxFenceIssue();

		LWP_MutexUnlock(vidmutex);

		gxFenceWaitSleep(presentTok);   // the XFB must be complete before VI scans it out
#ifdef DIIS_GXSTATS
		if (seq != lastSeq) { s_psRendered++; s_psDropped += seq - lastSeq - 1; }
#endif
		s_presentReadyNew = seq != lastSeq;
		lastSeq = seq;
		lastRetrace = s_presentRetraces;
#ifdef DIIS_AUTO_PLAYLIST
		s_shotSeq = seq;
#endif
		s_presentReadyFb = currfb;   // presentRetraceCb flips to it at the next retrace
		GXDBG_MAIN("draw_thread: XFB ready, loop end");
	}

	return NULL;
}

// Before the first game: what these threads take stays for good, and in the middle of a game's memory it would split
// what the game gives back (a GBA ROM needs up to 32 MB in one piece). draw_thread sleeps until Execute().
static lwp_t s_drawThread = LWP_THREAD_NULL;
static ssize_t noRead(void *, char *, size_t) { return 0; }
static void startThreads()
{
	LWP_InitQueue(&s_presentQueue);
	LWP_CreateThread(&s_drawThread, lwpEntry<draw_thread>, NULL, NULL, 0, 67);
	// newlib's FILEs: more of them when all are open, and those are never freed either. The most a game has open: the
	// ROM (8), a movie, logs.
	FILE *f[12];
	for (int i = 0; i < 12; i++) f[i] = funopen(f, noRead, NULL, NULL, NULL);
	for (int i = 0; i < 12; i++) if (f[i]) fclose(f[i]);
#ifdef DIIS_USE_LIBRARY
	hangWatchStart(libRoot().c_str());
#else
#ifdef DIIS_AUTO_PLAYLIST
	hangWatchStart(DIIS_AUTO_OUTDIR);
#else
	hangWatchStart("sd:/");
#endif
#endif
}

// Whatever shakes the controller (a device in slot 2, a GBA cartridge) stands still, or goes on.
static void motorPause(bool on) { addonsPause(on); gbaMotionPause(on); }

void Execute() {
	if(vidthread == LWP_THREAD_NULL) {
		s_presentDispFb = currfb;   // the menu's last flip (gui_draw.cpp) is on screen
		s_presentReadyFb = -1;
		VIDEO_SetPreRetraceCallback(presentRetraceCb);
		vidthread = s_drawThread;
		s_presentGo = true;
		LWP_ThreadBroadcast(s_presentQueue);
	}

#if defined(DIIS_HARNESS) && defined(HARNESS_BOOT)
	// §3.4 multi-ROM playlist: advance after frames_per_rom or a host "next_rom",
	// reloading via NDS_LoadROM each time. #ifdef'd (not just stubbed) so a
	// release build keeps the original loop's codegen byte-for-byte.
	do {
		harness_boot_announce();
		u32 romBudget = harness_boot_frames_per_rom();
		u32 romFrame  = 0;

		while(!quit_game){
			if(SkipFrameTracker) NDS_SkipNextFrame();
			DSExec();
			SkipFrameTracker++;
			if(SkipFrameTracker > SkipFrame) SkipFrameTracker = 0;

			++romFrame;
			if(harness_boot_next_requested())      break;
			if(romBudget && romFrame >= romBudget) break;
		}
	} while(!quit_game && harness_boot_advance());
#elif defined(DIIS_AUTO_PLAYLIST)
	while (!quit_game && s_autoIdx < s_autoCount) {
		const AutoPlaylistEntry &e = s_autoList[s_autoIdx];
		u32 romFrame = 0, shot = 0;
		bool stateLoaded = false;
		autoCheats(e);
		autoMovie(e);
		gxFallbackSum(NULL, 0);
		if (e.tv & 2) { autoRuler(e); romFrame = e.frames; }
		while (!quit_game && romFrame < e.frames) {
			if (SkipFrameTracker) NDS_SkipNextFrame();
			DSExec();
			SkipFrameTracker++;
			if (SkipFrameTracker > SkipFrame) SkipFrameTracker = 0;
			if (e.sound & 4) frameLimiterTick();
			if ((e.sound & 2) && romFrame == (e.frames > 1200 ? e.frames - 1200 : 120)) audRecBegin(20);
			++romFrame;
			if (shot < sizeof(e.shots) / sizeof(e.shots[0]) && romFrame == e.shots[shot]) { shot++; autoShot(e, romFrame); }
			if (!stateLoaded && e.state[0] && romFrame >= 90) {
				stateLoaded = true;
				const u64 t0 = gettime();
				bool ok = savestate_load(e.state);
				autoLogStatus("STATE %s ok=%d ms=%u path=%s", e.tag, ok ? 1 : 0, (unsigned)ticks_to_millisecs(gettime() - t0), e.state);
				gxFallbackSum(NULL, 0);
			}
		}
		if (e.sound & 2)
		{
			char dir[256];
			snprintf(dir, sizeof(dir), "%s%s/", DIIS_AUTO_OUTDIR, e.tag);
			audRecEnd(dir);
			autoLogStatus("AUDIO %s repeated=%u skipped=%u dry=%u late=%u", e.tag, (unsigned)g_spuOut.repeated, (unsigned)g_spuOut.skipped, (unsigned)g_spuOut.dry, (unsigned)g_audLate);
		}
#ifdef DIIS_PERFRUN
		prEntryEnd();
		autoLogStatus("LOG %s %s", e.tag, prEntrySummary());
#endif
		{	// what was really on, and why frames left GX or 2x (from the state on)
			char why[400];
			autoLogStatus("SET %s layout=%u border=%d hires=%d relaxed=%u skip3d=%d gxold=%u tv240=%d tv169=%d cheats=%d movie=%u label=%d slot2=%s flicker=%d", e.tag, (unsigned)screen_layout,
			              borderOn(gameInfo.isGBA, (int)screen_layout) ? e.border : 0, g_gxHiMode, (unsigned)g_rtFlags, g_skip3dMode, (unsigned)gxOldDraws(), (int)g_tv240, (int)g_tv169,
			              (int)g_cheatsOn, harness_input_movie_frames(), e.label[0] != 0, addonTable[addon_index].key, (int)g_flicker);
			gxFallbackSum(why, sizeof(why));
			autoLogStatus("FALLBACK %s %s", e.tag, why);
		}
		if (quit_game && romFrame < e.frames) {
			autoLogStatus("QUIT %s frames=%u", e.tag, (unsigned)romFrame);
			break;
		}
		autoLogMem(0);
		if (g_memOpt) autoLogStatus("MEMOPT %s %u", e.tag, (unsigned)g_memOpt);
		if (gxOldDraws()) autoLogStatus("DONE %s frames=%u gxold=%u", e.tag, (unsigned)romFrame, (unsigned)gxOldDraws());
		else autoLogStatus("DONE %s frames=%u", e.tag, (unsigned)romFrame);
		s_autoIdx = autoNext(s_autoIdx + 1);
		if (!quit_game && !autoStart()) break;
	}
	if (s_autoIdx == s_autoCount) { autoLogStatus("ALL DONE"); autoFinished(); }
#else
	// A save is many pages over many frames: quitting in the middle of one would leave half of it, so
	// the game runs on until it has been quiet for half a second (10 s at most).
	u32 held = 0;
#ifdef DIIS_USE_LIBRARY
	s_emuThread = LWP_GetSelf();
	cardIdentify();
	g_cardLost = cardLost;
#endif
	for(;;){
		if(quit_game && (!s_saving || ++held > 600)) break;

		if(SkipFrameTracker) NDS_SkipNextFrame();

		DSExec();

		SkipFrameTracker++;

		if(SkipFrameTracker > SkipFrame) SkipFrameTracker = 0;

	}
#ifdef DIIS_USE_LIBRARY
	g_cardLost = NULL;
#endif
#endif

	/*
	int sys1 = SYS_GetArena1Size();
	int sys2 = SYS_GetArena2Size();
	//for(int i = 0; i < 500; i++)
	display_mallinfo();
	//
	printf("\n\n SYS1: %d || SYS2: %d", sys1,sys2);
	sleep(1);
	//*/
	

	motorPause(true);
	abort_thread = true;
	LWP_JoinThread(vidthread, NULL);
	vidthread = LWP_THREAD_NULL;
	LWP_MutexDestroy(vidmutex);
	vidmutex = LWP_MUTEX_NULL;
	VIDEO_SetPreRetraceCallback(NULL);
	currfb = s_presentDispFb;   // later flips (gui_draw.cpp) draw into the other one
	tvMode240(false);

	NDS_DeInit();

	GX_AbortFrame();
	GX_Flush();

	VIDEO_Flush();
	VIDEO_WaitVSync();
	VIDEO_SetBlack(true);

	return;
}

void ShowFPS() {
	u32 fps_timing = 0;
	u32 fps_frame_counter = 0;
	u32 fps_previous_time = 0;
	u32 fps_temp_time;
	float fps;

	fps_frame_counter += 1;
	fps_temp_time = ticks_to_millisecs(gettime());
	fps_timing += fps_temp_time - fps_previous_time;
	fps_previous_time = fps_temp_time;

	if ( fps_frame_counter == NUM_FRAMES_TO_TIME) {
		fps = (float)fps_timing;
		fps /= NUM_FRAMES_TO_TIME * 1000.f;
		fps = 1.0f / fps;
		fps_frame_counter = 0;
		fps_timing = 0;
		
	}
}

#ifdef DIIS_BENCH
//---------------------------------------------------------------------------
// Renderer runtime benchmark (-DDIIS_BENCH).
//
// Measures how many NDS frames the emulator actually completes per second of
// real (Wii timebase) wall-clock time - i.e. emulation speed relative to a
// real DS's 59.8261 Hz.  Nothing here throttles: Execute() already runs
// DSExec() back to back with no frame limiter, so the rate we log is the
// honest "as fast as this build can go" rate for whatever scene is on screen.
//
// Every BENCH_BLOCK frames a CSV row is appended to sd:/bench.log:
//   frame,wall_us,block_us,exec_us,draw_us
//     frame     - NDS frame number at end of block
//     wall_us   - cumulative us since the first benched frame
//     block_us  - wall us for this block of BENCH_BLOCK frames
//     exec_us   - us spent in NDS_exec() over the block
//     draw_us   - us spent in Draw()  over the block
// After BENCH_FRAMES frames a SUMMARY row is written and the game quits so the
// Dolphin process can be reaped cleanly.
//---------------------------------------------------------------------------
#include <stdio.h>
#include <ogc/lwp_watchdog.h>

#ifndef DIIS_BENCH_FRAMES
#define DIIS_BENCH_FRAMES 2400
#endif
#ifndef DIIS_BENCH_BLOCK
#define DIIS_BENCH_BLOCK 60
#endif

static void bench_tick(u64 exec_ticks, u64 draw_ticks)
{
	static bool  started = false;
	static u64   t_first = 0;
	static u64   t_block = 0;
	static u32   frame   = 0;
	static u64   acc_exec = 0;
	static u64   acc_draw = 0;

	u64 now = gettime();

	if (!started) {
		started = true;
		t_first = now;
		t_block = now;
		FILE *f = fopen("sd:/bench.log", "w");
		if (f) {
			fprintf(f, "# diis bench  core=%d  target_hz=59.8261\n",
			        (int)current3Dcore);
			fprintf(f, "frame,wall_us,block_us,exec_us,draw_us\n");
			fclose(f);
		}
	}

	frame++;
	acc_exec += ticks_to_microsecs(exec_ticks);
	acc_draw += ticks_to_microsecs(draw_ticks);

#ifdef JIT_MEM_ACCOUNT
	{ extern void jitMemAccountTick(u32 frame); jitMemAccountTick(frame); }
#endif
#ifdef JIT_CODE_STATS
	{ extern void jitCodeStatsTick(u32 frame); jitCodeStatsTick(frame); }
#endif

	if (frame % DIIS_BENCH_BLOCK == 0) {
		u64 block_us = ticks_to_microsecs(now - t_block);
		u64 wall_us  = ticks_to_microsecs(now - t_first);
		FILE *f = fopen("sd:/bench.log", "a");
		if (f) {
			fprintf(f, "%u,%llu,%llu,%llu,%llu\n",
			        frame, (unsigned long long)wall_us, (unsigned long long)block_us,
			        (unsigned long long)acc_exec, (unsigned long long)acc_draw);
			fclose(f);
		}
		t_block  = now;
		acc_exec = 0;
		acc_draw = 0;
	}

	if (frame >= DIIS_BENCH_FRAMES) {
		u64 wall_us = ticks_to_microsecs(now - t_first);
		double secs = wall_us / 1000000.0;
		double fps  = secs > 0.0 ? frame / secs : 0.0;
		FILE *f = fopen("sd:/bench.log", "a");
		if (f) {
			fprintf(f, "# SUMMARY frames=%u wall_s=%.3f eff_fps=%.3f pct_realtime=%.1f slowdown=%.2fx\n",
			        frame, secs, fps, 100.0 * fps / 59.8261,
			        fps > 0.0 ? 59.8261 / fps : 0.0);
			fclose(f);
		}
		quit_game = true;
	}
}
#endif // DIIS_BENCH

#ifdef DIIS_ARMWRESTLER_PROBE
//---------------------------------------------------------------------------
// §17 armwrestler gate (-DDIIS_ARMWRESTLER_PROBE).
//
// The patched armwrestler ROM (see tools/) auto-runs every
// ARM9 ARM and THUMB CPU test with no input and harvests pass/fail results
// into slot-2 expansion RAM (0x09000000+, the "Memory Expansion Pak" addon --
// see addonsChangePak() below) rather than only drawing them to a screen no
// headless run can see. expMemory (addons/expMemory.cpp) backs that guest
// range with flat host RAM 1:1 (ExpMemory_write32 at guest 0x09000000+N is
// exactly expMemory[N]), so the header/counts are readable directly; the
// per-failure log stores each test's *name string pointer* as a live ARM9
// address (it points into the loaded ROM image, ordinary guest memory), so
// pulling the readable name back out goes through _MMU_read08<ARMCPU_ARM9>
// like any other guest memory access.
//
// Polled once per frame from DSExec(); "AWR1" (0x31525741 LE) is written by
// the ROM's auto-run driver only after every counter write has landed, so a
// single sentinel check per frame can't observe a half-written header.
//---------------------------------------------------------------------------
extern u8* expMemory;

// expMemory is guest (little-endian ARM9) memory; the Wii host is
// big-endian, so a raw memcpy into a u32 reads the bytes in the wrong order.
// The guest itself writes correctly (ARM STR is just a byte-addressable
// store) -- this is purely about reassembling those bytes on this host.
static inline u32 le32(const u8* p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

// Dolphin's own SD-card emulation appears to cache writes and only commit
// them through to the backing host .raw file periodically, not synchronously
// on the guest's fclose() -- a single late write followed immediately by
// killing the process can leave the directory entry allocated but the data
// clusters unflushed (reads back as erased 0xFF). Reopen-and-rewrite the
// same file every ~30 frames for a while after the result is known, instead
// of writing once and quitting immediately, so there are several chances to
// land inside whatever flush cadence Dolphin actually uses; quit only after
// that grace window.
static char s_awLine[2048];
static int  s_awLineLen = 0;
static u32  s_awQuitAtFrame = 0;

static void armwrestler_probe_tick()
{
	static bool haveResult = false;
	static u32  frame = 0;
	if (quit_game) return;
	frame++;

	if (!haveResult) {
		u32 sentinel = expMemory ? le32(expMemory) : 0;
		if (sentinel != 0x31525741u && frame < 600) return;   // not ready yet

		char* p = s_awLine;
		char* end = s_awLine + sizeof(s_awLine);
		if (!expMemory) {
			p += snprintf(p, end - p, "[armwrestler] expMemory is NULL (addon not selected) at frame %u\n", frame);
		} else if (sentinel != 0x31525741u) {
			u32 armTotal = le32(expMemory + 0x04);
			u32 armFail  = le32(expMemory + 0x08);
			u32 tmbTotal = le32(expMemory + 0x0C);
			u32 tmbFail  = le32(expMemory + 0x10);
			p += snprintf(p, end - p, "[armwrestler] TIMEOUT at frame %u, sentinel=0x%08x (want 0x31525741)\n", frame, sentinel);
			p += snprintf(p, end - p, "  partial: ARM %u/%u fail, THUMB %u/%u fail\n", armFail, armTotal, tmbFail, tmbTotal);
		} else {
			u32 armTotal = le32(expMemory + 0x04);
			u32 armFail  = le32(expMemory + 0x08);
			u32 tmbTotal = le32(expMemory + 0x0C);
			u32 tmbFail  = le32(expMemory + 0x10);
			u32 logCount = le32(expMemory + 0x14);
			if (logCount > 32) logCount = 32;
			p += snprintf(p, end - p, "[armwrestler] ARM %u/%u fail, THUMB %u/%u fail\n",
			              armFail, armTotal, tmbFail, tmbTotal);
			for (u32 i = 0; i < logCount && end - p > 48; i++) {
				u32 namePtr = le32(expMemory + 0x18 + i * 8);
				u32 mask    = le32(expMemory + 0x18 + i * 8 + 4);
				char name[32]; u32 n = 0;
				while (n < sizeof(name) - 1) {
					u8 c = _MMU_read08<ARMCPU_ARM9>(namePtr + n);
					if (!c) break;
					name[n++] = (char)c;
				}
				name[n] = 0;
				p += snprintf(p, end - p, "  FAIL %-8s mask=0x%08x nameptr=0x%08x\n", name, mask, namePtr);
			}
		}
		s_awLineLen = (int)(p - s_awLine);
		haveResult = true;
		s_awQuitAtFrame = frame + 600;   // ~10s of grace at 60fps before quitting
	}

	if ((frame & 31) == 0 || frame >= s_awQuitAtFrame) {
		FILE* f = fopen("sd:/armwrestler.log", "w");
		if (f) { fwrite(s_awLine, 1, (size_t)s_awLineLen, f); fclose(f); }
	}
	if (frame >= s_awQuitAtFrame) quit_game = true;
}
#endif // DIIS_ARMWRESTLER_PROBE

#ifdef DIIS_ARM7WRESTLER_PROBE
//---------------------------------------------------------------------------
// §18 arm7wrestler gate (-DDIIS_ARM7WRESTLER_PROBE).
//
// Mechanically identical to armwrestler_probe_tick() above (see its comment
// for the slot-2/ExpMemory mechanism) -- the two differences are: the
// per-failure log's name-string pointer is a live **ARM7** address here
// (this ROM's real test content runs on ARM7, not ARM9 -- see
// tools/arm7wrestler/PROVENANCE.md), so it's read back through
// _MMU_read08<ARMCPU_ARM7>; and the result file is sd:/arm7wrestler.log so
// the two probes' outputs never collide if both happen to be staged at once.
//---------------------------------------------------------------------------
extern u8* expMemory;

// Local copy of the armwrestler probe's le32() (that one is scoped inside
// -DDIIS_ARMWRESTLER_PROBE, which this build may not have) -- same
// byte-reassembly reasoning, see that comment.
static inline u32 le32_7(const u8* p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static char s_aw7Line[2048];
static int  s_aw7LineLen = 0;
static u32  s_aw7QuitAtFrame = 0;

static void arm7wrestler_probe_tick()
{
	static bool haveResult = false;
	static u32  frame = 0;
	if (quit_game) return;
	frame++;

	if (!haveResult) {
		u32 sentinel = expMemory ? le32_7(expMemory) : 0;
		if (sentinel != 0x31525741u && frame < 600) return;   // not ready yet

		char* p = s_aw7Line;
		char* end = s_aw7Line + sizeof(s_aw7Line);
		if (!expMemory) {
			p += snprintf(p, end - p, "[arm7wrestler] expMemory is NULL (addon not selected) at frame %u\n", frame);
		} else if (sentinel != 0x31525741u) {
			u32 armTotal = le32_7(expMemory + 0x04);
			u32 armFail  = le32_7(expMemory + 0x08);
			u32 tmbTotal = le32_7(expMemory + 0x0C);
			u32 tmbFail  = le32_7(expMemory + 0x10);
			p += snprintf(p, end - p, "[arm7wrestler] TIMEOUT at frame %u, sentinel=0x%08x (want 0x31525741)\n", frame, sentinel);
			p += snprintf(p, end - p, "  partial: ARM %u/%u fail, THUMB %u/%u fail\n", armFail, armTotal, tmbFail, tmbTotal);
		} else {
			u32 armTotal = le32_7(expMemory + 0x04);
			u32 armFail  = le32_7(expMemory + 0x08);
			u32 tmbTotal = le32_7(expMemory + 0x0C);
			u32 tmbFail  = le32_7(expMemory + 0x10);
			u32 logCount = le32_7(expMemory + 0x14);
			if (logCount > 32) logCount = 32;
			p += snprintf(p, end - p, "[arm7wrestler] ARM %u/%u fail, THUMB %u/%u fail\n",
			              armFail, armTotal, tmbFail, tmbTotal);
			for (u32 i = 0; i < logCount && end - p > 48; i++) {
				u32 namePtr = le32_7(expMemory + 0x18 + i * 8);
				u32 mask    = le32_7(expMemory + 0x18 + i * 8 + 4);
				char name[32]; u32 n = 0;
				while (n < sizeof(name) - 1) {
					u8 c = _MMU_read08<ARMCPU_ARM7>(namePtr + n);
					if (!c) break;
					name[n++] = (char)c;
				}
				name[n] = 0;
				p += snprintf(p, end - p, "  FAIL %-8s mask=0x%08x nameptr=0x%08x\n", name, mask, namePtr);
			}
		}
		s_aw7LineLen = (int)(p - s_aw7Line);
		haveResult = true;
		s_aw7QuitAtFrame = frame + 600;   // ~10s of grace at 60fps before quitting
	}

	if ((frame & 31) == 0 || frame >= s_aw7QuitAtFrame) {
		FILE* f = fopen("sd:/arm7wrestler.log", "w");
		if (f) { fwrite(s_aw7Line, 1, (size_t)s_aw7LineLen, f); fclose(f); }
	}
	if (frame >= s_aw7QuitAtFrame) quit_game = true;
}
#endif // DIIS_ARM7WRESTLER_PROBE

#ifdef DIIS_ROCKWRESTLER_PROBE
//---------------------------------------------------------------------------
// §19 RockWrestler gate (-DDIIS_ROCKWRESTLER_PROBE).
//
// Same slot-2/ExpMemory mechanism as armwrestler_probe_tick()/
// arm7wrestler_probe_tick() above, with RockWrestler's own layout (see the
// autorun block in tools/rockwrestler/src9/framework/menu.cpp): a single
// unified running/failed count (RockWrestler has no ARM/THUMB split -- all
// tests here run in ARM state on ARM9) and a fail log whose name pointer
// is a live **ARM9** address, read back through _MMU_read08<ARMCPU_ARM9>
// like armwrestler's (not arm7wrestler's ARM7 one).
//---------------------------------------------------------------------------
extern u8* expMemory;

// Local copy of the other probes' le32() (each is scoped inside its own
// -DDESMUME_*_PROBE, which this build may not have) -- same byte-
// reassembly reasoning, see armwrestler_probe_tick()'s comment.
static inline u32 le32_rw(const u8* p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static char s_rwLine[2048];
static int  s_rwLineLen = 0;
static u32  s_rwQuitAtFrame = 0;

static void rockwrestler_probe_tick()
{
	static bool haveResult = false;
	static u32  frame = 0;
	if (quit_game) return;
	frame++;

	if (!haveResult) {
		u32 sentinel = expMemory ? le32_rw(expMemory) : 0;
		if (sentinel != 0x31574B52u && frame < 600) return;   // not ready yet

		char* p = s_rwLine;
		char* end = s_rwLine + sizeof(s_rwLine);
		if (!expMemory) {
			p += snprintf(p, end - p, "[rockwrestler] expMemory is NULL (addon not selected) at frame %u\n", frame);
		} else if (sentinel != 0x31574B52u) {
			u32 total = le32_rw(expMemory + 0x04);
			u32 fail  = le32_rw(expMemory + 0x08);
			p += snprintf(p, end - p, "[rockwrestler] TIMEOUT at frame %u, sentinel=0x%08x (want 0x31574b52)\n", frame, sentinel);
			p += snprintf(p, end - p, "  partial: %u/%u fail\n", fail, total);
		} else {
			u32 total = le32_rw(expMemory + 0x04);
			u32 fail  = le32_rw(expMemory + 0x08);
			u32 logCount = le32_rw(expMemory + 0x0C);
			if (logCount > 32) logCount = 32;
			p += snprintf(p, end - p, "[rockwrestler] %u/%u fail\n", fail, total);
			for (u32 i = 0; i < logCount && end - p > 48; i++) {
				u32 namePtr = le32_rw(expMemory + 0x10 + i * 8);
				s32 detail  = (s32)le32_rw(expMemory + 0x10 + i * 8 + 4);
				char name[32]; u32 n = 0;
				while (n < sizeof(name) - 1) {
					u8 c = _MMU_read08<ARMCPU_ARM9>(namePtr + n);
					if (!c) break;
					name[n++] = (char)c;
				}
				name[n] = 0;
				p += snprintf(p, end - p, "  FAIL %-24s detail=0x%03x nameptr=0x%08x\n", name, (unsigned)detail, namePtr);
			}
		}
		s_rwLineLen = (int)(p - s_rwLine);
		haveResult = true;
		s_rwQuitAtFrame = frame + 600;   // ~10s of grace at 60fps before quitting
	}

	if ((frame & 31) == 0 || frame >= s_rwQuitAtFrame) {
		FILE* f = fopen("sd:/rockwrestler.log", "w");
		if (f) { fwrite(s_rwLine, 1, (size_t)s_rwLineLen, f); fclose(f); }
	}
	if (frame >= s_rwQuitAtFrame) quit_game = true;
}
#endif // DIIS_ROCKWRESTLER_PROBE

#ifdef DIIS_GBA_BOOT_PROBE
//---------------------------------------------------------------------------
// roadmap #20 (GBA compat) boot probe (-DDIIS_GBA_BOOT_PROBE).
//
// Unlike the armwrestler-family probes above, a real commercial GBA ROM has
// no idea this emulator or its slot-2/ExpMemory reporting convention exist
// -- it can't cooperate. So this probe instruments the emulator itself:
// sampled once per frame, it tracks how far ARM7's PC has actually moved
// through real cartridge/EWRAM/IWRAM code (proof the interpreter is
// fetching and executing genuine GBA instructions across more than one
// address, not stuck or silently misrouted), plus a simple EWRAM+IWRAM
// content hash (proof real memory writes are landing -- BSS clears, stack
// setup, etc.), and whether PC ever reached GBA_BIOS (0x00000000-
// 0x00003FFF) -- which would mean the game hit an SWI and fell into the
// safe-but-inert real-SWI-trap path (see NDS_Reset()'s swi_tab override,
// NDSSystem.cpp) rather than real BIOS/HLE SWI content, since neither
// exists yet (§12.3 step 6).
//---------------------------------------------------------------------------
static u32 gbaFnv1a(const u8* buf, u32 n)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < n; i++) { h ^= buf[i]; h *= 16777619u; }
	return h;
}

static u32  s_gbaSeenBios = 0, s_gbaSeenEwram = 0, s_gbaSeenIwram = 0, s_gbaSeenCart = 0, s_gbaSeenOther = 0;
static u32  s_gbaMinCartPC = 0xFFFFFFFFu, s_gbaMaxCartPC = 0;
static u32  s_gbaDistinctPages[64];
static u32  s_gbaDistinctPageCount = 0;
static bool s_gbaHaveResult = false;
static u32  s_gbaQuitAtFrame = 0;
static char s_gbaLine[4096];
static int  s_gbaLineLen = 0;

static void gba_boot_probe_tick()
{
	static u32 frame = 0;
	if (quit_game) return;
	frame++;

	u32 pc = NDS_ARM7.R[15];
	u32 bank = pc >> 24;
	if (bank == 0x00) s_gbaSeenBios++;
	else if (bank == 0x02) s_gbaSeenEwram++;
	else if (bank == 0x03) s_gbaSeenIwram++;
	else if (bank >= 0x08 && bank <= 0x0D) {
		s_gbaSeenCart++;
		if (pc < s_gbaMinCartPC) s_gbaMinCartPC = pc;
		if (pc > s_gbaMaxCartPC) s_gbaMaxCartPC = pc;
		u32 page = pc & ~0xFFFu;
		bool known = false;
		for (u32 i = 0; i < s_gbaDistinctPageCount; i++)
			if (s_gbaDistinctPages[i] == page) { known = true; break; }
		if (!known && s_gbaDistinctPageCount < 64) s_gbaDistinctPages[s_gbaDistinctPageCount++] = page;
	}
	else s_gbaSeenOther++;

	const u32 QUIT_FRAME = 600;   // ~10s at 60fps -- generous for a boot sequence
	if (!s_gbaHaveResult && frame >= QUIT_FRAME) {
		u32 ewramHash = gbaFnv1a(MMU.GBA_EWRAM, sizeof(MMU.GBA_EWRAM));
		u32 iwramHash = gbaFnv1a(MMU.GBA_IWRAM, sizeof(MMU.GBA_IWRAM));

		char* p = s_gbaLine;
		char* end = s_gbaLine + sizeof(s_gbaLine);
		p += snprintf(p, end - p, "[gba_boot] frames=%u finalPC=0x%08x CPSR=0x%08x mode=0x%02x T=%d\n",
		              frame, pc, NDS_ARM7.CPSR.val, NDS_ARM7.CPSR.bits.mode, NDS_ARM7.CPSR.bits.T);
		p += snprintf(p, end - p, "[gba_boot] samples: bios=%u ewram=%u iwram=%u cart=%u other=%u\n",
		              s_gbaSeenBios, s_gbaSeenEwram, s_gbaSeenIwram, s_gbaSeenCart, s_gbaSeenOther);
		p += snprintf(p, end - p, "[gba_boot] cart PC range: 0x%08x - 0x%08x, distinct 4K pages visited: %u\n",
		              s_gbaSeenCart ? s_gbaMinCartPC : 0, s_gbaSeenCart ? s_gbaMaxCartPC : 0, s_gbaDistinctPageCount);
		p += snprintf(p, end - p, "[gba_boot] EWRAM hash=0x%08x IWRAM hash=0x%08x\n", ewramHash, iwramHash);
		s_gbaLineLen = (int)(p - s_gbaLine);
		s_gbaHaveResult = true;
		s_gbaQuitAtFrame = frame + 60;   // brief grace window for the SD flush cadence
	}

	if (s_gbaHaveResult && ((frame & 15) == 0 || frame >= s_gbaQuitAtFrame)) {
		FILE* f = fopen("sd:/gba_boot.log", "w");
		if (f) { fwrite(s_gbaLine, 1, (size_t)s_gbaLineLen, f); fclose(f); }
	}
	if (s_gbaHaveResult && frame >= s_gbaQuitAtFrame) quit_game = true;
}
#endif // DIIS_GBA_BOOT_PROBE

#if !defined(DIIS_HARNESS) && !defined(DIIS_BENCH)
// DSExec()/NDS_exec() themselves have no pacing at all (see the DIIS_BENCH
// comment block above: "Nothing here throttles"), so without this, gameplay
// -- physics, animation timers,
// and audio pitch all derive from frame rate here -- simply runs at whatever
// speed the Wii can push, not at the real console's fixed 59.8261 Hz. This
// applies equally to DS and GBA-compat content since both are driven through
// the same NDS_exec()/DSExec() frame cadence (see SPU.cpp's own single
// 59.8261 Hz constant, used unconditionally for both).
//
// Deliberately compiled out under -DDIIS_HARNESS/-DDIIS_BENCH: those
// builds exist specifically to measure that unthrottled speed (tools/
// benchmark's "eff.fps"/"% realtime" columns), so pacing them to real time
// would make the measurement meaningless.
static u64 s_limiterDue = 0;   // when the next frame is due (0: not running)
static void frameLimiterTick()
{
	u64 &nextDue = s_limiterDue;

	// SkipFrame > 0 is the existing turbo-speed feature (+/- on the Wiimote):
	// the user has explicitly asked to run faster than real time by skipping
	// draws, so don't fight that -- and keep the baseline cleared so releasing
	// turbo doesn't try to "catch up" a backlog built up while it was held.
	if (SkipFrame != 0) { nextDue = 0; return; }

	const u64 now = gettime();
	if (nextDue == 0) nextDue = now;

	const u64 frameTicks = (u64)(secs_to_ticks(1) / 59.8261);
	// Max lateness (in frame periods) we try to make up; beyond it, resync.
	const u64 kMaxDebtFrames = 4;
	nextDue += frameTicks;

	if ((s64)(nextDue - now) > 0) {
		if (gameInfo.isGBA) gbaRomFill(nextDue);
		const s64 left = (s64)(nextDue - gettime());
		if (left > 0) usleep((u32)ticks_to_microsecs((u64)left));
	} else if ((s64)(now - nextDue) > (s64)(kMaxDebtFrames * frameTicks)) {
		// Fell far behind real time (a hitch, a load, turbo just released) --
		// resync rather than bursting frames back-to-back to "catch up".
		nextDue = now;
	}
	// else: behind by less than kMaxDebtFrames periods -- keep the debt. Games
	// like SM64DS alternate heavy/light frames (3D record vs replay); forgiving
	// each heavy frame's overrun made the following light frame sleep to its
	// own deadline even though the average frame was slower than real time.
	// Carrying the debt means we only sleep when genuinely ahead on average.
}
#endif // !DIIS_HARNESS && !DIIS_BENCH

#ifdef DIIS_HARNESS
// Drain any host -> device packets (§3.4 playlist control, §3.5 input). Called
// once per frame from the end of DSExec(), and once more before the very
// first frame (see the top of DSExec()) so commands the host sends right at
// connect -- capture.py --ctrl-cmd -- are in force from frame 1 instead of
// frame 2. That matters for "cpumode": a run meant to be pure Interpreter (or
// pure JIT) must not emulate its first frame in the other mode.
static void harness_poll_host()
{
	u8 _pt;
	char _rx[128];
	u32 _rn;
	while ((_rn = harness_recv(&_pt, _rx, sizeof(_rx) - 1)) != 0) {
		if (_pt == HARNESS_PKT_CTRL) {
			_rx[_rn] = 0;
			if (!strncmp(_rx, "next_rom", 8)) {
				harness_boot_request_next();
			} else if (!strncmp(_rx, "capture_frame", 13)) {
				const char *_a = _rx + 13;
				while (*_a == ' ') _a++;
				harness_frame_request(*_a ? _a : 0);
			} else if (!strncmp(_rx, "sscheck", 7)) {
				harness_sscheck_cmd(_rx + 7);
			} else if (!strncmp(_rx, "movie", 5)) {
				harness_input_movie_cmd(_rx + 5);
			} else if (!strncmp(_rx, "rendermode", 10)) {
				// docs/ARCHITECTURE.md "three runtime-switchable render modes":
				// test/bench-only switch (no on-screen UI exists yet). Same PKT_CTRL
				// dispatch pattern as "movie ..." above -- see gx_rendermode.h.
				const char *_m = _rx + 10;
				while (*_m == ' ') _m++;
				if (!strncmp(_m, "software", 8))
					gxSetRenderMode(RenderMode::Software);
				else if (!strncmp(_m, "accurate", 8))
					gxSetRenderMode(RenderMode::GxAccurate);
				else if (!strncmp(_m, "fast", 4))
					gxSetRenderMode(RenderMode::GxFast);
			} else if (!strncmp(_rx, "alpha3d", 7)) {
				// docs/3d-alpha-gx.md §5.5: "alpha3d cpu" / "alpha3d gpu", the GxFast 3D
				// alpha frames' flag source (gx_rendermode.h). Applies from the next frame.
				const char *_m = _rx + 7;
				while (*_m == ' ') _m++;
				if (!strncmp(_m, "cpu", 3))
					gxSetA3dMode(A3dMode::Wait);
				else if (!strncmp(_m, "gpu", 3))
					gxSetA3dMode(A3dMode::Gpu);
				char _l[48];
				snprintf(_l, sizeof(_l), "alpha3d %s", gxA3dMode() == A3dMode::Gpu ? "gpu" : "cpu");
				harness_send(HARNESS_PKT_LOG, _l, strlen(_l));
			} else if (!strncmp(_rx, "gxold", 5)) {
				// "gxold <kGxOld* mask>" (gx_rendermode.h): old GX draws for an A/B, as the playlist's 7th field.
				gxSetOldDraws((u32)strtoul(_rx + 5, 0, 0));
				char _l[48];
				snprintf(_l, sizeof(_l), "gxold %u", (unsigned)gxOldDraws());
				harness_send(HARNESS_PKT_LOG, _l, strlen(_l));
			} else if (!strncmp(_rx, "memopt", 6)) {
				// "memopt <MO_* mask>" (mem_opt.h): the CPU memory-stall switches, as the playlist's 8th field.
				moRequest((u32)strtoul(_rx + 6, 0, 0));
				char _l[48];
				snprintf(_l, sizeof(_l), "memopt %u", (unsigned)g_memOpt);
				harness_send(HARNESS_PKT_LOG, _l, strlen(_l));
			} else if (!strncmp(_rx, "relaxed", 7)) {
				// Relaxed timing (relaxed_timing.h): "relaxed <RT_* mask>|on|off [arm9 quota]",
				// applied at the top of the next NDS_exec(). Echoed as a LOG line.
				const char *_m = _rx + 7;
				while (*_m == ' ') _m++;
				rtRequest(!strncmp(_m, "on", 2) ? RT_USER_SET : (u32)strtoul(_m, 0, 0));   // "off" parses as 0
				const char *_q = strchr(_m, ' ');
				if (_q) rtSetQuota((s32)strtol(_q, 0, 0));
				char _l[64];
				snprintf(_l, sizeof(_l), "relaxed %s (applies next frame)", _m);
				harness_send(HARNESS_PKT_LOG, _l, strlen(_l));
#ifdef DIIS_MENU_TEST
			} else if (!strncmp(_rx, "menutest", 8)) {
				menuTestCmd(_rx + 8);
			} else if (!strncmp(_rx, "cheats ", 7)) {
				// "cheats <file>": everything in this cheats.txt on ("cheats -": off).
				LibCheats _c;
				_c.loadText(_rx + 7);
				for (size_t i = 0; i < _c.items.size(); i++) _c.set(i, true);
				cheatsApply(_c);
#endif
			} else if (!strncmp(_rx, "skip3d", 6)) {
				// 3D-frame skipping (skip3d.h): "skip3d off|auto|force [frame period us]", applied at
				// the top of the next NDS_exec(). Echoed as a LOG line.
				const char *_m = _rx + 6;
				while (*_m == ' ') _m++;
				skip3dRequest(!strncmp(_m, "force", 5) ? SKIP3D_FORCE : !strncmp(_m, "auto", 4) ? SKIP3D_AUTO : SKIP3D_OFF);
#ifdef DIIS_SKIP3D_STATS
				g_skip3dRedraw = !strncmp(_m, "redraw", 6);   // "force" with the reuse replaced by a redraw
				if (g_skip3dRedraw) skip3dRequest(SKIP3D_FORCE);
#endif
				const char *_q = strchr(_m, ' ');
#ifdef DIIS_SKIP3D_STATS
				g_skip3dToggle = _q && !strncmp(_m, "toggle", 6) ? (u32)strtoul(_q, 0, 0) : 0;
				if (g_skip3dToggle) _q = 0;
#endif
				if (_q) skip3dSetPeriod((u32)strtoul(_q, 0, 0));
				char _l[64];
				snprintf(_l, sizeof(_l), "skip3d %s (applies next frame)", _m);
				harness_send(HARNESS_PKT_LOG, _l, strlen(_l));
			} else if (!strncmp(_rx, "hires", 5)) {
				// The 3D picture at 2x (gx_hires.h): "hires off|double", the next frame.
				const char *_m = _rx + 5;
				while (*_m == ' ') _m++;
				gxHiRequest(!strncmp(_m, "force", 5) || !strncmp(_m, "double", 6) ? HIRES_DOUBLE : HIRES_OFF);
				char _l[64];
				snprintf(_l, sizeof(_l), "hires %s", _m);
				harness_send(HARNESS_PKT_LOG, _l, strlen(_l));
			} else if (!strncmp(_rx, "layout", 6)) {
				// "layout <n>": the screen layout (SCREEN_* number).
				want_screen_layout = (u32)atoi(_rx + 6);
				change_screen_layout = true;
			} else if (!strncmp(_rx, "border", 6)) {
				// "border <n>": the screen border (BORDER_*: 0 none, 1 silver, 2 dark grey, 3 purple).
				borderRequest(atoi(_rx + 6));
#ifdef DIIS_RTDIAG
			} else if (!strncmp(_rx, "rtdiag", 6)) {
				rtdCmd(_rx + 6);
#endif
			} else if (!strncmp(_rx, "cpumode", 7)) {
				// F1 runtime CPU mode: "cpumode interp" / "cpumode jit" -- the
				// harness twin of the startup picker's CPU line. Only requested
				// here; NDS_exec() applies it at the top of the next frame
				// (jitRequestMode(), jit.h), so it is safe mid-game. Echoed back
				// as a LOG line so a capture shows when it landed.
				const char *_m = _rx + 7;
				while (*_m == ' ') _m++;
				int _on = !strncmp(_m, "interp", 6) ? 0 : !strncmp(_m, "jit", 3) ? 1 : -1;
#ifdef DIIS_JIT
				if (_on >= 0) jitRequestMode(_on != 0);
#else
				if (_on == 1) _on = -2;   // NOJIT=1 build: JIT not available
#endif
				char _l[80];
				snprintf(_l, sizeof(_l), "cpumode %s",
					_on == 1 ? "jit (applies next frame)" : _on == 0 ? "interp (applies next frame)"
					: _on == -2 ? "jit UNAVAILABLE (NOJIT=1 build)" : "?? (want interp|jit)");
				harness_send(HARNESS_PKT_LOG, _l, strlen(_l));
			}
		} else if (_pt == HARNESS_PKT_INPUT) {
			// §3.5: drive the shared transport-agnostic input core.
			harness_input_feed_bytes(_rx, (int)_rn);
		}
	}
}
#endif

// Once per frame, before borderTick(). With the sticks taken by a device in slot 2 nothing moves the stylus most of the time.
static void cursorTick()
{
	const u32 kStay = 1000;      // ms, of real time: a game may be slow
	static u64 last;
	const u64 now = gettime();
	if (!addon.sticks || cursor.used) last = now;
	s_cursorIdle = diff_msec(last, now) >= kStay;
}

// The cursor and the buttons of a screen border, once per frame. A press that begins on the shell, or while the bottom
// screen is not shown, is not a touch.
#define BORDER_CURSOR_IDLE 180   // frames
static bool s_offTouch;          // that press is held
static BorderAction borderTick()
{
	const bool gba = gameInfo.isGBA, on = borderOn(gba, screen_layout);
	static int idle = BORDER_CURSOR_IDLE;
	static bool wasDown, wasGba;
	if (gba && !wasGba) { cursor.x = tvWide() ? 640 / 3 : 640 / 4; cursor.y = 480 / 4; }   // (cursorSpace())
	wasGba = gba;
	if (cursor.moved) idle = 0;
	else if (idle < BORDER_CURSOR_IDLE && !cursor.down) idle++;
	// Always there where it is the stylus. Elsewhere (a GBA game, no bottom screen, touch cursor off) it is only for the
	// buttons, and shows while it is used.
	const bool bottom = !gba && (layoutSlots(screen_layout) & 2);
	const bool shown = on && (bottom && drawcursor ? !s_cursorIdle : idle < BORDER_CURSOR_IDLE);
	s_borderCursor = shown;
	if (cursor.down && !bottom)
		s_offTouch = true;
	else if (cursor.down && !wasDown)
		s_offTouch = on && (cursor.x < 0 || cursor.x > 255 || cursor.y < 0 || cursor.y > 191);
	else if (!cursor.down)
		s_offTouch = false;
	wasDown = cursor.down;
	int x, y;
	cursorCanvas(x, y);
	return borderButtons(gba, screen_layout, x, y, shown, cursor.down);
}

// The menu shows the game's picture in any layout and saves it with a state: after frames without the hidden screen, one with both comes first.
static bool s_menuDue;           // the menu opens as soon as there is one
static int s_menuWait;           // frames; a DS that sleeps draws none
static GameMenuPage s_menuPage;
static GameMessage s_message;    // of the box it opens with (GM_PAGE_MESSAGE)
static void __attribute__((cold, noinline)) openMenu(GameMenuPage page)
{
	if (!s_menuDue) s_menuWait = 0;
	s_menuDue = s_boundHas != 3 && ++s_menuWait <= 60;
	s_menuPage = page;
	if (s_menuDue) ctrls_block_held();   // as when the menu closes: the frames until then do not see its buttons
	else gameMenu(page);
}

// Something for the player: a box (docs/ARCHITECTURE.md "Messages") opens over the game at the next frame. An autotest,
// harness or benchmark build waits for nobody: it logs the text.
static void __attribute__((cold, noinline)) menuTell(const std::string &text, const char *safe = "OK", const char *other = NULL,
                                                     GameMenuAction safeAction = GM_RESUME, GameMenuAction otherAction = GM_RESUME)
{
#if defined(DIIS_AUTO_PLAYLIST) || defined(DIIS_HARNESS) || defined(DIIS_BENCH)
	std::string line = text;
	for (size_t i = 0; i < line.size(); i++)
		if (line[i] == '\n') line[i] = ' ';
#ifdef DIIS_AUTO_PLAYLIST
	autoLogStatus("MESSAGE %s", line.c_str());
#else
	printf("%s\n", line.c_str());
#ifdef DIIS_HARNESS
	harness_send(HARNESS_PKT_LOG, line.c_str(), line.size());
#endif
#endif
#else
	const GameMessage m = { text, safe, other, safeAction, otherAction };
	s_message = m;
	if (!s_menuDue) { s_menuWait = 0; s_menuDue = true; }
	s_menuPage = GM_PAGE_MESSAGE;
#endif
}

static std::string menuStatePath(int slot)
{
	char p[MAX_PATH + 1];
	path.getstatepath(slot, p);
	return p;
}

static const char *driveName(const std::string &file) { return file.compare(0, 4, "usb:") ? "SD card" : "USB drive"; }

// Why slot did not load (saves.h). running: the game was on and still is.
static std::string stateMessage(StateLoad r, int slot, bool running)
{
	char b[128];
	const char *const drive = driveName(menuStatePath(slot));
	switch (r) {
	case STATE_EMPTY: snprintf(b, sizeof(b), "Slot %d is empty.", slot); return b;
	case STATE_DAMAGED: snprintf(b, sizeof(b), "Slot %d is damaged and can't be loaded.", slot); break;
	case STATE_OTHER_VERSION: snprintf(b, sizeof(b), "Slot %d is from another version of DiiS\nand can't be loaded.", slot); break;
	case STATE_UNREADABLE: snprintf(b, sizeof(b), "Slot %d couldn't be read from the %s.", slot, drive); break;
	case STATE_NOMEM: snprintf(b, sizeof(b), "There isn't enough memory to load slot %d.", slot); break;
	default: snprintf(b, sizeof(b), "Slot %d couldn't be loaded.\nThe game has to start again.", slot); return b;
	}
	return running ? std::string(b) + "\nYour game hasn't changed." : b;
}

// A state slot loaded into the running game (Z + R, the menu, the border's button); a box tells why not.
static void __attribute__((cold, noinline)) loadSlot(int slot)
{
	const StateLoad r = savestate_try(menuStatePath(slot).c_str());
	if (r == STATE_LOADED) return;
	if (r == STATE_BROKE) menuTell(stateMessage(r, slot, true), "Restart game", "Quit to library", GM_RESET, GM_LIBRARY);
	else menuTell(stateMessage(r, slot, true));
}

static const char *saveNoMemory() { return "There isn't enough memory to save a state.\nNothing was saved. You can go on playing."; }
static const char *saveNoWrite()
{
	return menuStatePath(0).compare(0, 4, "usb:") ? "Not saved: the SD card couldn't be written.\nCheck that it has room and isn't locked."
	                                             : "Not saved: the USB drive couldn't be written.\nCheck that it has room and isn't locked.";
}

static void quickSave()
{
	if (!savestate_room()) menuTell(saveNoMemory());
	else if (!savestate_slot(0)) menuTell(saveNoWrite());
}

static void borderAction(BorderAction a)
{
	switch (a) {
	case BA_SAVE_STATE: openMenu(GM_PAGE_QUICKSAVE); break;
	case BA_LOAD_STATE: openMenu(GM_PAGE_QUICKLOAD); break;
	default: break;
	}
}

// After gameMenu(): what it was left with, and the poll again, without what is held now. False: no game any more.
static bool __attribute__((cold, noinline)) menuClosed()
{
	gameActionTick();
	if (s_noGame) return false;
	PAD_ScanPads();
	WPAD_ScanPads();
	acts = 0;
	process_ctrls_event(&keypad, nds_screen_size_ratio);
	return true;
}

void DSExec(){
#ifdef DIIS_HARNESS
	{
		static bool s_polledBeforeFirstFrame = false;
		if (!s_polledBeforeFirstFrame) { s_polledBeforeFirstFrame = true; harness_poll_host(); }
	}
#endif

	PAD_ScanPads();
	WPAD_ScanPads();
	
	const bool home = (WPAD_ButtonsDown(WPAD_CHAN_0) & (WPAD_BUTTON_HOME | WPAD_CLASSIC_BUTTON_HOME)) != 0;
	acts = ctrlsDown();

	s_saving = MMU_new.backupDevice.frame();
	if (gbaBackupSaving()) s_saving = true;
	if (s_settle > 0) { --s_settle; s_saving = true; }
	gameActionTick();
	if (s_noGame) return;

	process_ctrls_event(&keypad, nds_screen_size_ratio);
	// HOME, or the hold button (Z) held and Start pressed: the menu. The poll above is taken again when it closes, without
	// what is held then (gameMenu()).
	u32 zLate = 0;   // Start / L / R that Z completed a chord with
	{
		const u32 down = acts | ctrlsWire(GECKO_ButtonsDown());
		if (const char *const note = gxHiRefusedNow()) menuTell(note);
		const u32 chords = ACT_BIT(ACT_START) | ACT_BIT(ACT_L) | ACT_BIT(ACT_R);
		const u32 held = ctrlsHeld();
		// Pressed together, Start, L or R is often a frame or two ahead of Z: up to 3 frames count.
		static u32 before[3];
		if (down & ACT_BIT(ACT_HOLD)) zLate = held & chords & (down | before[0] | before[1] | before[2]);
		before[2] = before[1]; before[1] = before[0]; before[0] = down & chords;
		const bool chord = zLate || ((down & chords) && (held & ACT_BIT(ACT_HOLD)));
		if (chord || ctrlsDpadChord()) { ctrls_chord(); borderCancel(); }
		if (s_menuDue || (zLate & ACT_BIT(ACT_START)) || (chord && (down & ACT_BIT(ACT_START))) || (down & ACT_BIT(ACT_MENU)) || home || menuTestDue()) {
			openMenu(s_menuDue ? s_menuPage : GM_PAGE_MENU);
			if (!menuClosed()) return;
			zLate = 0;
		}
		cursorTick();
		const BorderAction a = s_menuDue ? BA_NONE : borderTick();
		if (a != BA_NONE) {
			borderAction(a);
			if (!menuClosed()) return;
		}
	}
#ifdef DIIS_MENU_TEST
	if (s_micTest) Mic_Blow(true);
#endif

	// process_ctrls_event() has just polled the USB Gecko debug-serial channel;
	// fold its edge events into `acts` too so the emulator-level controls below
	// (console toggle, layout, ...) are drivable over it.
	acts |= ctrlsWire(GECKO_ButtonsDown());
	// §3.5: same for the transport-agnostic remote-input core (network feed);
	// process_ctrls_event() above already advanced it. Self-stubs to nothing
	// without -DDIIS_HARNESS -DHARNESS_INPUT.
	acts |= ctrlsWire(harness_input_down());
	
	// Update cursor position and click
	// The cursor can leave the touch screen; only touch while it is on it, and lift
	// the stylus when a held touch is dragged off. Nor for a press that is none (borderTick()).
	if(cursor.down) {
		if (!s_offTouch && cursor.x >= 0 && cursor.x <= 255 && cursor.y >= 0 && cursor.y <= 191)
			NDS_setTouchPos(cursor.x, cursor.y);
		else
			NDS_releaseTouch();
	}
	
	// (nds.isTouch: a state saved with Z + L holds the touch of Z, and is loaded with the buttons already up.)
	if(cursor.click || (!cursor.down && nds.isTouch)){
		NDS_releaseTouch();
		cursor.click = false;
	}

	// §3.5: deterministic keypad record/replay. Record appends this frame's
	// keypad; replay overwrites it. No-op without -DDIIS_HARNESS -DHARNESS_INPUT
	// or when no movie is active.
	ExtPad extPad = ctrlsExtPad();
	harness_input_movie_tick(&keypad, &extPad);
	RTD(rtdInput(&keypad);)

	update_keypad(keypad);     /* Update keypad */
	addonsInput(extPad);

	if (acts & ACT_BIT(ACT_CONSOLE)){
		show_console = !show_console;
		log_console_enable_video(show_console);
	}
	
	if (acts & ACT_BIT(ACT_LAYOUT)){
		want_screen_layout = layoutAt(layoutNext(s_launch.game.layoutsOff, layoutIndex(screen_layout), layoutCount(), g_tv240));   // (GBA: none are off)
		change_screen_layout = true;
	}
	
	if (acts & ACT_BIT(ACT_CURSOR)){
		drawcursor ^= 1;
	}

	// DS-level quicksave/quickload (saves.cpp): Z held + L/R tap (the buttons
	// that are ACT_HOLD, ACT_L and ACT_R), fixed
	// slot 0. Deliberately NOT a rewind buffer -- this is a single on-demand
	// synchronous savestate_slot()/loadstate_slot() file write/read when the
	// chord fires, nothing runs every frame, so there's no per-frame cost.
	// The "held" side folds in GECKO_ButtonsHeld() so the chord is drivable
	// over the USB-Gecko debug-input channel (z byte held 6 frames, then L/R)
	// -- that's how the headless benchmark harness jumps a run to a savestate.
	// Z+L+R quits: all three held, one of them pressed this frame (`acts` holds only
	// this frame's presses, so requiring all three in it never fired). Z+L / Z+R are
	// prefixes of that chord, so the L/R press only arms the save/load; it fires when
	// that trigger is released, and is dropped if the chord became Z+L+R meanwhile
	// (otherwise Z, L, R in sequence would overwrite slot 0 on the way to quitting).
	static u32 pendingQuickState = 0;	// ACT_BIT(ACT_L) (save) / ACT_BIT(ACT_R) (load) / 0
	const u32 held = ctrlsHeld();
	const u32 quitChord = ACT_BIT(ACT_HOLD) | ACT_BIT(ACT_L) | ACT_BIT(ACT_R);
	const bool padQuit = (held & quitChord) == quitChord && (acts & quitChord);
	if ((held & quitChord) == quitChord)
		pendingQuickState = 0;
	else if (pendingQuickState && !(held & pendingQuickState) && (g_gxDsHas == 3 || nds.sleeping)) {
		if (pendingQuickState == ACT_BIT(ACT_L))
			quickSave();
		else
			loadSlot(0);
		pendingQuickState = 0;
	}
	else if (!pendingQuickState && (held & ACT_BIT(ACT_HOLD))) {
		if ((acts | zLate) & ACT_BIT(ACT_L))
			pendingQuickState = ACT_BIT(ACT_L);
		else if ((acts | zLate) & ACT_BIT(ACT_R))
			pendingQuickState = ACT_BIT(ACT_R);
	}
#ifdef DIIS_AUTOLOADSTATE
	// Headless benchmark savestate jump (-DDIIS_AUTOLOADSTATE): rather than
	// direct-boot + a frame window chosen to sit past the intro, load a
	// savestate slot exactly once, early, so every benched frame is real
	// in-game content from a fixed known point. The benchmark harness stages
	// the state file as sd:/DS/SAVES/test.ds<slot> (tools/benchmark/benchmark.sh);
	// a missing file makes loadstate_slot() a clean no-op, so a bench dol built
	// with this flag still runs scenes that ship no state. The load waits a few
	// frames so NDS_LoadROM()/direct boot has fully brought up the MMU before
	// the NDS_Reset() inside savestate_load() runs.
	#ifndef DIIS_AUTOLOADSTATE_FRAME
	#define DIIS_AUTOLOADSTATE_FRAME 90
	#endif
	#ifndef DIIS_AUTOLOADSTATE_SLOT
	#define DIIS_AUTOLOADSTATE_SLOT 0
	#endif
	{
		static unsigned alsFrame = 0;
		static bool alsDone = false;
		if (!alsDone && alsFrame++ >= (unsigned)DIIS_AUTOLOADSTATE_FRAME) {
			alsDone = true;
			loadstate_slot(DIIS_AUTOLOADSTATE_SLOT);
		}
	}
#endif
#ifdef DIIS_SAVESTATE_DIAG
	{
		static unsigned dframe = 0;
		unsigned gh = GECKO_ButtonsHeld(), gd = GECKO_ButtonsDown();
		if ((dframe++ % 60) == 0 || gh || gd) {
			FILE* f = fopen("sd:/gecko_diag.log", "a");
			if (f) {
				fprintf(f, "f=%u alive=%d held=0x%08x down=0x%08x padHeld=0x%08x\n",
					dframe, GECKO_Available(), gh, gd, (unsigned)PAD_ButtonsHeld(0));
				fclose(f);
			}
		}
	}
#endif

#ifdef GPU_DISPCAP_DEBUG_LOG
	// Dump the DISPCAPCNT/offset ring buffer (GPU.cpp) - GC L trigger for an
	// interactive session, or automatically every ~5s of NDS execution
	// (overwriting the same file) so a capture centered on any visually-
	// spotted glitch is never more than a few seconds stale - no working
	// controller input needed at all; just pull the file right after seeing
	// the glitch on screen. See GPU_DispCapDumpRing().
	{
		static u32 execFrames = 0;
		execFrames++;
		if ((acts & ACT_BIT(ACT_L)) || (execFrames % (5*60) == 0)) {
			GPU_DispCapDumpRing();
		}
	}
#endif

	if (acts & ACT_BIT(ACT_SKIP_MORE))
		SkipFrame++;
	
	if (acts & ACT_BIT(ACT_SKIP_LESS)){
		SkipFrame--;
		
		if(SkipFrame < 0)
			SkipFrame = 0;
	}

	if (padQuit)
		quit_game = true;

	// The DS screens this frame is drawn for: both before the menu opens and before a state is saved.
	gxDsPresentNeed(s_menuDue || pendingQuickState || gameActionDue() ? 3 : layoutSlots(screen_layout) | layoutSlots(want_screen_layout));

#ifdef DIIS_BENCH
	u64 _b0 = gettime();
	NDS_exec<TRUE>(0);
	u64 _b1 = gettime();
	if (!SkipFrameTracker) { PZ_SCOPE(PZ_DRAW); Draw(); }
	u64 _b2 = gettime();
	bench_tick(_b1 - _b0, _b2 - _b1);
#else
	hangFrameBegin();   // (hang_report.h)
#ifdef DIIS_HANG_TEST
	if (g_hangFrame / 2 == DIIS_HANG_TEST) while (GX_GetDrawSync() != (u16)(g_gxFenceNext + 5)) ;
#endif
	NDS_exec<TRUE>(0);

	if (!SkipFrameTracker) { PZ_SCOPE(PZ_DRAW); Draw(); } // only update when !Frame skip tracker
	hangFrameEnd();
#endif
	pzFrameTick();
#ifdef DIIS_PERFRUN
	prFrameTick();
#endif
	pzSet(PZ_HOST);   // Task pzones: loop glue until the next NDS_exec() re-anchors to PZ_OTHER
	gxStatsFrameTick();

#ifdef DIIS_GBA_IRQ_SOAK
	// Sustained ARM7-JIT-vs-GBA-IRQ soak probe.
	// The companion synthetic ROM (tools/gba-refcheck/irqsoak.s) maintains
	// five u32 counters at GBA_EWRAM+0x0/0x4/0x8/0xC/0x10 (total_irq,
	// vblank_count, timer_count, mainloop_iters, bad_source_count) --
	// total_irq/vblank_count/timer_count from its ISR (called through the
	// real armcpu_irqException()/BIOS-trampoline path, gba_irq.cpp),
	// mainloop_iters from its main busy loop, entirely independent of the
	// ISR. Emitted every 256 frames as one PKT_PROFILE line so a long soak
	// run over the network harness produces periodic checkpoints instead
	// of one silent black box; also stamps ARM7's live PC (stuck-PC / JIT
	// runaway detection -- a real GBA cart's PC should never sit still
	// across two consecutive 256-frame checkpoints once past setup).
	{
		static u32 soakFrame = 0;
		if (gameInfo.isGBA && (++soakFrame % 256) == 0) {
			u32 total = T1ReadLong(MMU.GBA_EWRAM, 0x0);
			u32 vbl   = T1ReadLong(MMU.GBA_EWRAM, 0x4);
			u32 tmr   = T1ReadLong(MMU.GBA_EWRAM, 0x8);
			u32 loop  = T1ReadLong(MMU.GBA_EWRAM, 0xC);
			u32 bad   = T1ReadLong(MMU.GBA_EWRAM, 0x10);
			harness_profile_emitf(
				"irqsoak frame=%lu total=%lu vbl=%lu tmr=%lu loop=%lu bad=%lu pc=0x%08lx\n",
				(unsigned long)soakFrame, (unsigned long)total, (unsigned long)vbl,
				(unsigned long)tmr, (unsigned long)loop, (unsigned long)bad,
				(unsigned long)NDS_ARM7.instruct_adr);
		}
	}
#endif

#ifdef DIIS_GBA_SAVESTATE_SOAK
	// GBA savestate determinism test. Rides on the same
	// irqsoak.gba ROM/counters as DIIS_GBA_IRQ_SOAK above (timers +
	// VBlank IRQ + a main-loop counter, all continuously active) instead of
	// a new synthetic ROM. `sframe` is a host-side counter, untouched by
	// savestate_load()'s internal NDS_Reset()/chunk restore, so it keeps
	// counting monotonically straight across the reload below -- that's
	// what lets a single run compare "N frames executed from the checkpoint
	// the first time" against "N frames executed from the checkpoint after
	// an explicit save+reload round-trip" without needing two separate
	// process runs:
	//   sframe==300: savestate_save() a checkpoint (mid-run: timers and
	//                VBlank IRQ already active for hundreds of dispatches).
	//   sframe==600: emit "sstest phase=truth ..." (the 5 EWRAM counters +
	//                live ARM7 PC) -- this is "what should happen" 300
	//                frames past the checkpoint, then immediately
	//                savestate_load() the checkpoint back.
	//   300 frames later (own counter, since sframe keeps climbing through
	//                the reload): emit "sstest phase=reload ..." with the
	//                same fields. A correct, deterministic
	//                save/restore makes this line byte-for-byte identical
	//                to phase=truth (same counters, same PC) since both are
	//                exactly 300 emulated frames past the identical
	//                checkpoint state.
	{
		static u32 sframe = 0;
		static bool saved = false, didTruth = false, reloaded = false, didReload = false;
		static u32 framesSinceReload = 0;
		if (gameInfo.isGBA) {
			sframe++;
			if (!saved && sframe == 300) {
				saved = savestate_save("sd:/gba_sstest.dst");
				harness_profile_emitf("sstest checkpoint saved=%d frame=%lu\n",
					(int)saved, (unsigned long)sframe);
			}
			if (saved && !didTruth && sframe == 600) {
				u32 total = T1ReadLong(MMU.GBA_EWRAM, 0x0);
				u32 vbl   = T1ReadLong(MMU.GBA_EWRAM, 0x4);
				u32 tmr   = T1ReadLong(MMU.GBA_EWRAM, 0x8);
				u32 loop  = T1ReadLong(MMU.GBA_EWRAM, 0xC);
				u32 bad   = T1ReadLong(MMU.GBA_EWRAM, 0x10);
				harness_profile_emitf(
					"sstest phase=truth frame=%lu total=%lu vbl=%lu tmr=%lu loop=%lu bad=%lu pc=0x%08lx\n",
					(unsigned long)sframe, (unsigned long)total, (unsigned long)vbl,
					(unsigned long)tmr, (unsigned long)loop, (unsigned long)bad,
					(unsigned long)NDS_ARM7.instruct_adr);
				didTruth = true;
				reloaded = savestate_load("sd:/gba_sstest.dst");
				harness_profile_emitf("sstest reload_ok=%d\n", (int)reloaded);
			}
			// sframe > 600 guards against double-counting: the reload above
			// happens *after* sframe==600's own NDS_exec already ran (on the
			// pre-reload state), so the first NDS_exec actually run against
			// the reloaded checkpoint is the one that bumps sframe to 601,
			// not 600 itself.
			if (reloaded && !didReload && sframe > 600) {
				framesSinceReload++;
				if (framesSinceReload == 300) {
					u32 total = T1ReadLong(MMU.GBA_EWRAM, 0x0);
					u32 vbl   = T1ReadLong(MMU.GBA_EWRAM, 0x4);
					u32 tmr   = T1ReadLong(MMU.GBA_EWRAM, 0x8);
					u32 loop  = T1ReadLong(MMU.GBA_EWRAM, 0xC);
					u32 bad   = T1ReadLong(MMU.GBA_EWRAM, 0x10);
					harness_profile_emitf(
						"sstest phase=reload frame=%lu total=%lu vbl=%lu tmr=%lu loop=%lu bad=%lu pc=0x%08lx\n",
						(unsigned long)sframe, (unsigned long)total, (unsigned long)vbl,
						(unsigned long)tmr, (unsigned long)loop, (unsigned long)bad,
						(unsigned long)NDS_ARM7.instruct_adr);
					didReload = true;
				}
			}
		}
	}
#endif

#ifdef DIIS_GBA_APU_SOAK
	// APU: DirectSound FIFO reference-check probe.
	// The companion synthetic ROM (tools/gba-refcheck/dsound.s) arms Timer0
	// (32768 Hz cadence) + DMA1 Special-timing FIFO-A refill with a known,
	// deterministic +-100 (0x64/0x9C) 8-bit PCM square wave and enables
	// DirectSound FIFO A at full volume, both channels. Calls the same
	// mixer gbaApuStep() uses, so this reads the mixed L/R sample of right
	// now (zero-order hold of the last DMA'd byte -- see gba_apu.h) --
	// emitted every frame for the first 32 frames only (one soak run's
	// worth of setup + a handful of Timer0 periods per frame at ~549
	// samples/frame @32768Hz/59.7fps is plenty to see the known waveform
	// land) so the harness's PKT_PROFILE stream stays small.
	{
		static u32 apuFrame = 0;
		apuFrame++;
		if (gameInfo.isGBA && apuFrame <= 32) {
			s16 buf[2];
			gbaApuMixAudio(buf, 1);
			harness_profile_emitf("apusoak frame=%lu left=%d right=%d\n",
				(unsigned long)apuFrame, (int)buf[0], (int)buf[1]);
		}
	}
#endif

#ifdef DIIS_GBA_WAITCNT_SOAK
	// WAITCNT-driven cartridge ROM wait-state cost
	// verification. The companion synthetic ROM (tools/gba-refcheck/
	// waitcnt.s) times a fixed number of non-sequential cartridge-ROM
	// reads against Timer0 under two WAITCNT configs in turn (0x0000
	// slow-default, then 0x0018 fastest-WS0) and lands both elapsed-tick
	// counts in EWRAM once both runs finish. Emitted once, the first
	// frame both are observed non-zero, so the harness's PKT_PROFILE
	// stream stays a single line instead of spamming every frame.
	{
		static bool emitted = false;
		if (!emitted && gameInfo.isGBA) {
			u32 slow = T1ReadLong(MMU.GBA_EWRAM, 0x0);
			u32 fast = T1ReadLong(MMU.GBA_EWRAM, 0x4);
			if (slow != 0 && fast != 0) {
				harness_profile_emitf("waitcntsoak slow=%lu fast=%lu\n",
					(unsigned long)slow, (unsigned long)fast);
				emitted = true;
			}
		}
	}
#endif

#ifdef DIIS_GBA_DMA_SOAK
	// DMA3 Video Capture Special-timing trigger
	// verification. The companion synthetic ROM (tools/gba-refcheck/
	// dmavcap.s) arms DMA3 with src fixed at REG_VCOUNT and dst incrementing
	// into EWRAM 0x02010000, Special timing, repeat=1 -- so each firing
	// records the VCOUNT value it fired at into the next buffer slot, then
	// disarms itself and sets a liveness marker at EWRAM 0x0200FF00 once it
	// observes VCOUNT==163 (just past frame 1's capture window). Once that
	// marker is set, dump the first 165 recorded halfwords (safely past the
	// expected 160) as one PKT_PROFILE line so the host side can check the
	// exact fired-scanline sequence is 2,3,...,161 with nothing else mixed
	// in (which would indicate a bug firing this channel from the plain
	// HBlank/VBlank trigger paths too, or firing outside the documented
	// VCOUNT range).
	{
		static bool emitted = false;
		if (!emitted && gameInfo.isGBA) {
			u32 live = T1ReadLong(MMU.GBA_EWRAM, 0x0FF00);
			if (live != 0) {
				// harness_profile_emitf's internal buffer is 512 bytes
				// (harness_profile.cpp), too small for all 165 entries in
				// one line -- split into 80-value chunks.
				for (int chunk = 0; chunk < 165; chunk += 80) {
					char line[600];
					int off = snprintf(line, sizeof(line), "dmasoak part=%d vals=", chunk / 80);
					int end = (chunk + 80 < 165) ? chunk + 80 : 165;
					for (int i = chunk; i < end && off < (int)sizeof(line) - 8; i++) {
						u16 v = T1ReadWord(MMU.GBA_EWRAM, 0x10000 + i * 2);
						off += snprintf(line + off, sizeof(line) - off, "%u,", (unsigned)v);
					}
					harness_profile_emitf("%s\n", line);
				}
				emitted = true;
			}
		}
	}
#endif

	FPSOverlay_Tick();

#ifdef DIIS_HARNESS
	{
		harness_poll_host();

		// One heartbeat/sec, tagged with the current playlist ROM so the desktop
		// watchdog (§3.4) knows which ROM a stall belongs to.
		static u32 _hb = 0;
		++_hb;
		if ((_hb % 60) == 0) {
			const char *_rname = harness_boot_rom_name();
			char _l[96];
			snprintf(_l, sizeof(_l), "heartbeat frame=%lu%s%s",
				(unsigned long)_hb,
				(_rname && *_rname) ? " rom=" : "",
				(_rname && *_rname) ? _rname : "");
			harness_send(HARNESS_PKT_CTRL, _l, strlen(_l));
		}

		// §3.4 on-demand video readout (off unless frame_every set or requested).
		harness_frame_tick(_hb);
		// Savestate round-trip check (harness_sscheck.h), after the frame
		// readout so a capture at the same frame shows the pre-check state.
		harness_sscheck_tick(_hb);
	}
#endif

#ifdef DIIS_FBDUMP
	// Renderer correctness A/B (-DDIIS_FBDUMP): on a deterministic direct-boot
	// ROM, snapshot the composited framebuffer at a fixed frame and write it to
	// sd:/fb.dump. Two builds that render identically produce a byte-identical
	// dump. Pair with -DDIIS_BENCH so the run has a frame budget; pull
	// sd:/fb.dump after killing the emulator.
	//   make TESTDEFS="-DDIIS_FORCE_ROM -DDIIS_BENCH -DDIIS_FBDUMP [-DDIIS_FBDUMP_FRAME=N] -DDIIS_FORCE_CORE=1"
#ifndef DIIS_FBDUMP_FRAME
#define DIIS_FBDUMP_FRAME 600
#endif
	{
		// Snapshot GPU_screen at a fixed frame (the ROM's frame counter is
		// deterministic, so an A/B pair captures the identical emulated frame),
		// then keep re-writing that frozen snapshot every 60 frames so Dolphin's
		// periodic SD sync has flushed a complete copy before the harness kills it.
		static u32 _fbframe = 0;
		static u8  _fbsnap[sizeof(GPU_screen)];
		static bool _fbhave = false;
		++_fbframe;
		if (_fbframe == DIIS_FBDUMP_FRAME) {
			gxDsPresentResolveAll(); // Task directpresent
			memcpy(_fbsnap, GPU_screen, sizeof(_fbsnap));
			_fbhave = true;
		}
		if (_fbhave && (_fbframe % 60) == 0) {
			FILE *f = fopen("sd:/fb.dump", "w");
			if (f) { fwrite(_fbsnap, 1, sizeof(_fbsnap), f); fflush(f); fclose(f); }
		}
	}
#endif

#ifdef DIIS_ARMWRESTLER_PROBE
	armwrestler_probe_tick();
#endif
#ifdef DIIS_ARM7WRESTLER_PROBE
	arm7wrestler_probe_tick();
#endif
#ifdef DIIS_ROCKWRESTLER_PROBE
	rockwrestler_probe_tick();
#endif
#ifdef DIIS_GBA_BOOT_PROBE
	gba_boot_probe_tick();
#endif

	if(showfps) ShowFPS();

	skip3dFrameEnd(SkipFrame != 0);
#if !defined(DIIS_HARNESS) && !defined(DIIS_BENCH) && !defined(DIIS_AUTO_PLAYLIST)
	frameLimiterTick();
#endif
	skip3dFrameStart();
}

//---------------------------------------------------------------------------
// The menu during a game (docs/ARCHITECTURE.md "In-game menu"; its pages: gui/gui_ingame.cpp).
//---------------------------------------------------------------------------
// Both on the emulation thread, between two frames.
static void presentPark()
{
	s_presentPark = true;
	if (vidthread != LWP_THREAD_NULL)
		while (!s_presentAsleep || s_presentReadyFb >= 0)   // a finished frame is still shown
			VIDEO_WaitVSync();
	currfb = s_presentDispFb;
}
static void presentUnpark()
{
	s_presentDispFb = currfb;       // the GUI's last flip is on screen
	borderInvalidate();
	change_screen_layout = true;    // (also makes draw_thread show the game's picture at once)
	s_presentPark = false;
	LWP_ThreadBroadcast(s_presentQueue);
}

#ifdef DIIS_AUTO_PLAYLIST
static void autoTvMode(bool on)
{
	if (on == g_tv240) return;
	const bool drawing = vidthread != LWP_THREAD_NULL;
	if (drawing) presentPark();
	tvMode240(on);
	if (drawing) presentUnpark();
}

// How much of the picture the TV hides: at each edge a staircase of lines, every 4 rows or columns of the XFB, each with its
// distance from that edge. The smallest number whose line can be seen is what the TV cuts off there.
extern "C" const u8 console_font_8x16[];
static u8 *s_ruler;                // brightness, XFB_W wide
static void rulerBox(int x, int y, int w, int h)
{
	for (int j = y; j < y + h; j++) memset(s_ruler + j * XFB_W + x, 235, w);
}
static void rulerText(int x, int y, const char *s)
{
	for (; *s; s++, x += 8)
		for (int j = 0; j < 16; j++)
			for (int i = 0; i < 8; i++)
				if (console_font_8x16[(u8)*s * 16 + j] & (0x80 >> i)) s_ruler[(y + j) * XFB_W + x + i] = 235;
}
static void rulerShow()            // in both XFBs; draw_thread is parked
{
	for (int f = 0; f < 2; f++)
		for (int i = 0; i < XFB_W * (int)viMode.xfbHeight / 2; i++)
			((vu32 *)xfb[f])[i] = s_ruler[i * 2] << 24 | 128 << 16 | s_ruler[i * 2 + 1] << 8 | 128;
	free(s_ruler);
}
static void autoRuler(const AutoPlaylistEntry &e)
{
	const int H = viMode.xfbHeight, N = 16, X = (XFB_W - N * 34) / 2, SIDE = H < 480 ? (H - 176) / 18 : N, Y = (H - SIDE * 18) / 2;
	s_ruler = (u8 *)malloc(XFB_W * H);
	if (!s_ruler) { autoLogStatus("ERROR %s: no memory for the ruler", e.tag); return; }
	memset(s_ruler, 16, XFB_W * H);
	char n[8];
	for (int i = 0; i < N; i++) {      // top and bottom
		const int d = i * 4, x = X + i * 34;
		snprintf(n, sizeof(n), "%d", d);
		rulerBox(x, d, 30, 2);
		rulerText(x + 6, d + 4, n);
		rulerBox(x, H - 2 - d, 30, 2);
		rulerText(x + 6, H - 20 - d, n);
	}
	for (int i = 0; i < SIDE; i++) {   // left and right
		const int d = i * 4, y = Y + i * 18;
		snprintf(n, sizeof(n), "%d", d);
		rulerBox(d, y, 2, 16);
		rulerText(d + 6, y, n);
		rulerBox(XFB_W - 2 - d, y, 2, 16);
		rulerText(XFB_W - 6 - d - 8 * strlen(n), y, n);
	}
	static const char *const text[] = { "OVERSCAN RULER", "", "What does your TV cut off?", "At each of the four edges:", "which is the SMALLEST number", "whose line you can see?", "", "Please take a photo." };
	const int rows = H < 480 ? 1 : sizeof(text) / sizeof(text[0]);
	for (int i = 0; i < rows; i++) rulerText((XFB_W - 8 * strlen(text[i])) / 2, H / 2 - rows * 10 + i * 20, text[i]);

	presentPark();
	rulerShow();
	const u64 t0 = gettime();
	u32 held = 0;
	for (; held < e.frames && !quit_game; held++) VIDEO_WaitVSync();
	autoLogStatus("RULER %s columns=%d rows=%d step=4 fields=%u ms=%u", e.tag, XFB_W, H, (unsigned)held, (unsigned)ticks_to_millisecs(gettime() - t0));
	presentUnpark();
}

// The TV picture of the frame just drawn, without the FPS counter and the cursor. draw_thread runs on its own and may be a frame
// behind, so it draws this frame once more; the game waits meanwhile, and prPause() keeps all of it out of the frame times.
static void autoShot(const AutoPlaylistEntry &e, u32 frame)
{
	const u64 t0 = gettime();
	LWP_MutexLock(vidmutex);
	const bool fps = drawfps;
	const int cur = drawcursor;
	const bool borderCur = s_borderCursor;
	drawfps = false; drawcursor = 0; s_borderCursor = false;
	const bool flicker = g_flicker;   // the picture as made, not as filtered for the TV
	g_flicker = false;
	borderInvalidate();
	const u32 seq = s_presentSeq = s_presentSeq + 1;
	LWP_MutexUnlock(vidmutex);
	LWP_ThreadSignal(s_presentQueue);
	for (int i = 0; i < 120 && (s32)(s_shotSeq - seq) < 0; i++) VIDEO_WaitVSync();
	const bool drawn = (s32)(s_shotSeq - seq) >= 0;
	presentPark();   // that XFB is on the TV now, and nobody writes to it
	char path[300];
	snprintf(path, sizeof(path), "%s%s/shot_%05u_%ux%u.yuy2", DIIS_AUTO_OUTDIR, e.tag, (unsigned)frame, (unsigned)XFB_W, (unsigned)viMode.xfbHeight);
	const u32 size = XFB_W * 2 * viMode.xfbHeight, PART = 32768;
	const u8 *const from = (const u8 *)xfb[currfb];   // (uncached)
	char *const buf = (char *)memalign(32, PART);
	FILE *f = buf ? fopen(path, "wb") : NULL;
	bool ok = f != NULL;
	for (u32 at = 0; ok && at < size; at += PART) {
		const u32 n = size - at < PART ? size - at : PART;
		memcpy(buf, from + at, n);
		ok = fwrite(buf, 1, n, f) == n;
	}
	if (f && fclose(f)) ok = false;
	free(buf);
	drawfps = fps; drawcursor = cur; s_borderCursor = borderCur;
	g_flicker = flicker;
	borderInvalidate();
	presentUnpark();
	autoLogStatus("SHOT %s frame=%u ok=%d%s ms=%u", e.tag, (unsigned)frame, ok && drawn ? 1 : 0, drawn ? "" : " (not drawn)", (unsigned)ticks_to_millisecs(gettime() - t0));
#ifdef DIIS_PERFRUN
	prPause();
#endif
}

// After the last entry, until the program leaves by itself.
static void autoFinished()
{
	const int H = viMode.xfbHeight;
	static const char *const text = "Autotest finished. All results are on the SD card.";
	s_ruler = (u8 *)malloc(XFB_W * H);
	if (!s_ruler) return;
	memset(s_ruler, 16, XFB_W * H);
	rulerText((XFB_W - 8 * strlen(text)) / 2, H / 2 - 8, text);
	presentPark();
	rulerShow();
	for (int i = 0; i < 600 && !quit_game; i++) VIDEO_WaitVSync();
	presentUnpark();
}
#endif

// "a.b.c.d" and nothing else (no trailing text): the DS's DNS server as a host-order address
static bool parseDottedIPv4(const std::string &str, u32 &out)
{
	const char *p = str.c_str();
	u32 v = 0;
	for (int i = 0; i < 4; i++) {
		if (!isdigit((unsigned char)*p)) return false;
		unsigned x = 0; int digits = 0;
		while (isdigit((unsigned char)*p) && digits < 4) { x = x * 10 + (unsigned)(*p - '0'); p++; digits++; }
		if (x > 255 || isdigit((unsigned char)*p)) return false;
		v = (v << 8) | x;
		if (i < 3) { if (*p != '.') return false; p++; }
	}
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p) return false;
	out = v;
	return true;
}

// "DS language" and "DS nickname": before a game starts or is reset, which is when it reads them.
static void applyFirmwareUser()
{
	u16 name[LIB_NICKNAME_MAX];
	const int n = libNicknameUtf16(libConfig().nickname, name);
	NDS_SetFirmwareUser(libLanguageCode(s_launch.language), name, n);
}

// The render, timing, 3D-skip and 3D-resolution modes of s_launch: the core takes them over at its next frame.
static void applyLaunchModes()
{
	const LibLaunch &L = s_launch;
	const bool flicker = L.flicker == LIB_FLICKER_ON;
	if (flicker != g_flicker) {
		g_flicker = flicker;
		borderInvalidate();   // (the XFBs keep the border from frame to frame)
	}
	s_cursorStyle = L.curStyle == LIB_CURSTYLE_SMALL ? 1 : L.curStyle == LIB_CURSTYLE_DOT ? 2 : 0;
	ctrlsSetCursorGain(L.curSpeed == LIB_CURSPEED_SLOW ? 1.0f : L.curSpeed == LIB_CURSPEED_NORMAL ? 2.0f : 3.0f);
	gxSetRenderMode(L.render == LIB_RENDER_SOFTWARE ? RenderMode::Software :
	                L.render == LIB_RENDER_GXACCURATE ? RenderMode::GxAccurate : RenderMode::GxFast);
#ifdef DIIS_RELAXED_UNSET
	rtRequest(L.timing == LIB_TIMING_RELAXED ? RT_USER_SET : 0);
#endif
#ifdef DIIS_SKIP3D_UNSET
	skip3dRequest(L.skip3d == LIB_SKIP3D_AUTO ? SKIP3D_AUTO : SKIP3D_OFF);
#endif
#ifndef DIIS_AUTO_PLAYLIST   // (the playlist's)
	gxHiRequest(L.hires == LIB_HIRES_DOUBLE ? HIRES_DOUBLE : HIRES_OFF);
	borderRequest(L.border - LIB_BORDER_NONE);
#endif
}

#ifdef DIIS_USE_LIBRARY
// The cheats the player left on, once the ROM is loaded (which forgets the last game's).
static void launchCheats()
{
	if (s_launchOk) cheatsStart(s_launch.info, path.path.c_str(), s_launch.dir.c_str());
}
#endif

static bool menuApply(GameMenu &m)
{
	LibLaunch &L = s_launch;
	const LibConfig &c = libConfig();
	const LibCpu cpu = L.cpu;
	L.cpu = L.game.cpu != LIB_CPU_DEFAULT ? L.game.cpu : c.cpu;
	L.render = L.game.render != LIB_RENDER_DEFAULT ? L.game.render : c.render;
	L.tv240 = L.game.tv240 != LIB_TV240_DEFAULT ? L.game.tv240 : c.tv240;
	L.timing = L.game.timing != LIB_TIMING_DEFAULT ? L.game.timing : c.timing;
	L.skip3d = L.game.skip3d != LIB_SKIP3D_DEFAULT ? L.game.skip3d : c.skip3d;
	L.hires = L.game.hires != LIB_HIRES_DEFAULT ? L.game.hires : c.hires;
	L.border = L.game.border != LIB_BORDER_DEFAULT ? L.game.border : c.border;
	L.curSpeed = L.game.curSpeed != LIB_CURSPEED_DEFAULT ? L.game.curSpeed : c.curSpeed;
	L.curStyle = L.game.curStyle != LIB_CURSTYLE_DEFAULT ? L.game.curStyle : c.curStyle;
	L.flicker = L.game.flicker != LIB_FLICKER_DEFAULT ? L.game.flicker : c.flicker;
	L.language = L.game.language != LIB_LANGUAGE_DEFAULT ? L.game.language : c.language;   // (used at the next reset)
#ifdef DIIS_JIT
	if (L.cpu != cpu) jitRequestMode(L.cpu != LIB_CPU_INTERP);
#endif
	applyLaunchModes();
	if (SkipFrame != m.frameskip) { SkipFrame = m.frameskip; SkipFrameTracker = 0; }
	const int slot2 = addonsOffered(L.game.slot2.c_str());
	if (!m.gba && s_launchOk && slot2 != addon_index) {   // plugged in while the game runs
		addonsChangePak(addonTable[slot2].key);
		addonsReset();
	}
	drawfps = m.fps;
	drawcursor = m.cursor;
	if (screen_layout != layoutAt(m.layout)) { want_screen_layout = layoutAt(m.layout); do_screen_layout(); }
	return !s_launchOk || libSaveGameSettings(L.dir, L.info, path.path.c_str(), L.game);
}

static const char *menuLayoutName(int l)
{
	static const char *const n[SCREEN_MAX] = { "Stacked", "Stacked, gap", "Side by side", "Stacked, big", "Side, big",
		"Top only", "Bottom only", "Top, full", "Bottom, full", "Top + small", "Bottom + small", "Top, inset", "Bottom, inset" };
	static const char *const n240[] = { "Screen 1", "Screen 2", "1 next to 2", "1 + narrow 2", "2 + narrow 1", "1, inset 2", "2, inset 1" };
	return g_tv240 ? n240[l] : n[l];
}

static void menuTv240(GameMenu &m, bool on)
{
	tvMode240(on);
	want_screen_layout = s_otherLayout;
	s_otherLayout = screen_layout;
	do_screen_layout();
	m.layouts = layoutCount();
	m.layout = layoutIndex(screen_layout);
	applyLaunchModes();
}

static void menuLayoutRects(int i, GuiRect &top, GuiRect &bottom)
{
	const u32 l = layoutAt(i);
	ScreenPlace p[2];
	layoutPlaces(l, p);
	for (int k = 0; k < 2; k++)
		if (layoutSlots(l) >> k & 1) (k ? bottom : top) = GuiRect(p[k].x, p[k].y, (int)(width * p[k].sx), (int)(height * p[k].sy));
}

static void menuPicture()
{
	if (borderSelect(gameInfo.isGBA, screen_layout)) borderDrawAll();
	drawPicture(false);
}

// The state is packed in memory first: see that it fits (a GBA game of 32 MB leaves little), as a
// failed allocation ends the program.
static const char *menuSaveState(int slot)
{
	if (!savestate_room()) return saveNoMemory();
	guiRestoreGx();   // the renderers may still have to draw what the state holds
	return savestate_save(menuStatePath(slot).c_str()) ? NULL : saveNoWrite();
}

static GameMenuAction s_action = GM_RESUME;   // what the menu was left with, done between two frames
static int s_actionSlot;

static void gameMenu(GameMenuPage page)
{
	const u64 t0 = gettime();
	spuOutPause(true);
	motorPause(true);
	presentPark();
	log_console_enable_video(false);

	GameMenu m;
	m.gba = gameInfo.isGBA;
#ifdef DIIS_USE_LIBRARY
	m.canLibrary = true;
#else
	m.canLibrary = false;
#endif
	m.page = page;
	m.message = &s_message;
	m.title = s_launchOk ? s_launch.info.lines[0] : path.RomName;
	m.slot = -1;
	m.game = &s_launch.game;
	m.layout = layoutIndex(screen_layout);
	m.frameskip = SkipFrame;
	m.fps = drawfps;
	m.cursor = drawcursor != 0;
	m.layouts = layoutCount();
	m.tv240 = menuTv240;
	m.apply = menuApply;
	m.layoutName = menuLayoutName;
	m.layoutRects = menuLayoutRects;
	CheatsFor cheats;
	cheats.info = s_launch.info;
	cheats.rom = path.path;
	cheats.dir = s_launch.dir;
	cheats.running = true;
	m.cheats = s_launchOk && !m.gba ? &cheats : NULL;
	m.picture = menuPicture;
	m.edges = borderEdges;
	m.statePath = menuStatePath;
	m.saveState = menuSaveState;
	const GameMenuAction a = guiGameMenu(m);
	// (a box's reset or leave follows a load that failed: that game is not to run on)
	if (a == GM_QUIT || ((a == GM_RESET || a == GM_LIBRARY) && page != GM_PAGE_MESSAGE)) { s_settle = 60; s_saving = true; }
	if (a == GM_QUIT) quit_game = true;
	else { s_action = a; s_actionSlot = m.slot; }

	log_console_enable_video(show_console);
	presentUnpark();
	ctrlsSetMap(libButtons(s_launch.game));   // (the Controls page)
	ctrls_block_held();
	borderCancel();
	// Whatever measures real time does not see the pause.
	const u64 dt = gettime() - t0;
	skip3dPaused(dt);
	FPSOverlay_Paused(dt);
#if !defined(DIIS_HARNESS) && !defined(DIIS_BENCH)
	if (s_limiterDue) s_limiterDue += dt;
#endif
	motorPause(false);
	spuOutPause(false);
}

#ifdef DIIS_USE_LIBRARY
static const char *loadError(int r)
{
	return r == NDS_LOAD_NOMEM ? "There isn't enough memory for this game.\nQuit DiiS, start it again and open this game first."
	                           : "This game couldn't be loaded. The file may be\ndamaged, or the card can't be read.";
}

static void resetGame();

// The library again, note (or NULL) over it: the next game and its settings. False: the user quits.
static bool pickGame(std::string &rom, int &slot, const char *note)
{
	tvMode240(libTv240On(LIB_TV240_DEFAULT));   // the library's; ApplyLibrary() sets the next game's
	if (guiLibraryRun(rom, slot, note) == GUI_EXIT) { tvMode240(false); return false; }
	ApplyLibrary(rom.c_str());
	sdLogSetRom(rom.c_str());
	return true;
}

// "Load state" on the Game screen, before the game's first frame. False: the player goes back to the library.
static bool startSlot(int slot)
{
	const StateLoad r = savestate_try(menuStatePath(slot).c_str());
	if (r == STATE_LOADED) return true;
	const bool broke = r == STATE_BROKE;
	const std::string text = stateMessage(r, slot, false);
	const int c = broke ? guiMessage(text.c_str(), "Restart game", "Quit to library") : guiMessage(text.c_str(), "Library", "Start from the beginning");
	if (c == GUI_EXIT) { quit_game = true; return true; }
	if (!broke) return c == 1;
	if (c == 1) return false;
	resetGame();
	return true;
}

// A card that cannot be read during a game (g_cardLost, NDSSystem.h). The box waits for the same card: it is told by
// its first sector, so that what is still to be written never goes to another one. The volume stays mounted (open
// files and libfat's cache stay good); only the drive is started again.
static u8 s_cardId[512] ATTRIBUTE_ALIGN(32);
static bool s_cardKnown;
static const DISC_INTERFACE *cardDrive() { return path.path.compare(0, 4, "usb:") ? &__io_wiisd : &__io_usbstorage; }

static void cardIdentify()
{
	s_cardKnown = cardDrive()->readSectors(0, 1, s_cardId);
}

static bool cardBack()
{
	static u8 now[512] ATTRIBUTE_ALIGN(32);
	const DISC_INTERFACE *const io = cardDrive();
	for (int i = 0; i < 2; i++) {
		if (io->readSectors(0, 1, now)) return !s_cardKnown || !memcmp(now, s_cardId, sizeof(now));
		io->shutdown();
		io->startup();
	}
	return false;
}

// On the emulation thread, in the middle of a frame: the box is the pause menu's, over the game's last picture.
static bool __attribute__((cold, noinline)) cardLost(const char *file)
{
	if (LWP_GetSelf() != s_emuThread) return false;
	g_cardLost = NULL;   // (no box inside the box)
	const bool inFrame = g_hangFrame & 1;
	if (inFrame) hangFrameEnd();   // the wait is the player's, not a hang
	const GameMessage pending = s_message;
	const GameMenuAction action = s_action;
	const std::string text = std::string("The ") + driveName(file) + " can't be read.\nPut it back in and try again.";
	printf("%s\n", text.c_str());
	bool quit;
	do {
		const GameMessage m = { text, "Try again", "Quit DiiS", GM_RESUME, GM_QUIT };
		s_message = m;
		s_action = GM_RESUME;
		gameMenu(GM_PAGE_MESSAGE);
		quit = quit_game;
	} while (!quit && !cardBack());
	if (quit) sys_exit();
	s_message = pending;
	s_action = action;
	if (inFrame) hangFrameBegin();
	g_cardLost = cardLost;
	return true;
}

// Ends the game, runs the library, starts the game picked there. The core stays up, as between the entries of an autotest.
static void __attribute__((cold, noinline)) changeGame()
{
	spuOutPause(true);
	motorPause(true);
	presentPark();
	g_cardLost = NULL;   // (loading: a card error there is NDS_LoadROM()'s)
	NDS_CloseROM();
	for (int r = 0;;) {
		std::string rom;
		int slot = -1;
		if (!pickGame(rom, slot, r < 0 ? loadError(r) : NULL)) { quit_game = true; break; }
		r = NDS_LoadROM(rom.c_str(), NULL);
		if (r < 0) continue;
		launchCheats();
		if (slot >= 0 && !startSlot(slot)) { NDS_CloseROM(); r = 0; continue; }
		break;
	}
	if (!quit_game) cardIdentify();
	g_cardLost = cardLost;
	s_noGame = quit_game;
	presentUnpark();
	ctrls_block_held();
	s_limiterDue = 0;
	spuOutReset();
	spuOutPause(false);
}
#endif

static void resetGame()
{
#ifdef DIIS_USE_LIBRARY
	applyFirmwareUser();
#endif
	NDS_Reset();
#ifdef DIIS_JIT
	jitFlushAllCaches();   // (it clears main RAM without the MMU's hooks)
#endif
}

// Every frame, before it runs, and when the menu closes. What throws the running game away waits until it has written its save (as
// quitting does, Execute(); 10 s at most).
static void gameActionDo() __attribute__((cold, noinline));
static inline bool gameActionDue() { return s_action != GM_RESUME; }
static inline void gameActionTick() { if (gameActionDue()) gameActionDo(); }
static void gameActionDo()
{
	static u32 held;
	if (s_saving && ++held <= 600) return;
	const GameMenuAction a = s_action;
	s_action = GM_RESUME;
	held = 0;
	switch (a) {
	case GM_LOAD:
		loadSlot(s_actionSlot);
		break;
	case GM_RESET:
		resetGame();
		break;
#ifdef DIIS_USE_LIBRARY
	case GM_LIBRARY:
		changeGame();
		break;
#endif
	default:
		break;
	}
}

#ifdef DIIS_MENU_TEST
//---------------------------------------------------------------------------
// -DDIIS_MENU_TEST: the menu opened and operated by a script. Harness commands:
//   "menutest at <frame> <keys>"      up to 16 of them, by the count of DSExec() calls
//   "menutest rand <every n> <seed>"  at random frames, going through the pages, always back to the game
//   "menutest mic <from> <to>"        the microphone button held in these frames
// Keys: U D L R move, A, B, H = Home, . = wait 10 frames, S = a long wait (screenshots).
//---------------------------------------------------------------------------
static struct { u32 frame; char keys[64]; } s_mtAt[16];
static int s_mtN;
static u32 s_mtEvery, s_mtRng, s_mtFrame, s_mtOpened, s_mtMic0, s_mtMic1;
static const char *s_mtKeys;
static int s_mtTick;

static u32 menuTestInput()
{
	const char k = *s_mtKeys;
	if (!k) return s_mtTick++ % 4 < 2 ? GUI_BTN_HOME : 0;   // the script is over: leave
	const int len = k == '.' ? 10 : k == 'S' ? 120 : 4;
	const int t = s_mtTick++;
	if (s_mtTick >= len) { s_mtTick = 0; s_mtKeys++; }
	if (t >= 2) return 0;
	switch (k) {
	case 'U': return GUI_BTN_UP;
	case 'D': return GUI_BTN_DOWN;
	case 'L': return GUI_BTN_LEFT;
	case 'R': return GUI_BTN_RIGHT;
	case 'A': return GUI_BTN_A;
	case 'B': return GUI_BTN_B;
	case 'H': return GUI_BTN_HOME;
	}
	return 0;
}

static bool menuTestDue()
{
	++s_mtFrame;
	s_micTest = s_mtFrame >= s_mtMic0 && s_mtFrame < s_mtMic1;
	g_guiTestInput = menuTestInput;
	s_mtTick = 0;
	for (int i = 0; i < s_mtN; i++)
		if (s_mtAt[i].frame == s_mtFrame) { s_mtKeys = s_mtAt[i].keys; return true; }
	if (!s_mtEvery) return false;
	s_mtRng = s_mtRng * 1103515245 + 12345;
	if ((s_mtRng >> 16) % s_mtEvery) return false;
	// (DS root page: Resume, Save, Load, Layout, Settings, Controls, Reset, Quit; the library's build has Cheats before Controls)
	static const char *const k[] = { "B", "H", "A", ".B", "UUDDB", "DDDDADDUBB", "DDDDDARLBB", "DAB.B", "DDDARDBB", "UUABB", "DDDDDDAB.H", "" };
	s_mtRng = s_mtRng * 1103515245 + 12345;
	s_mtKeys = k[(s_mtRng >> 16) % (sizeof(k) / sizeof(k[0]))];
	if ((++s_mtOpened % 25) == 0) harness_profile_emitf("menutest opened=%u frame=%u", (unsigned)s_mtOpened, (unsigned)s_mtFrame);
	return true;
}

static void menuTestCmd(const char *a)
{
	unsigned x = 0, y = 0;
	char keys[64] = "";
	if (sscanf(a, " rand %u %u", &x, &y) == 2) { s_mtEvery = x; s_mtRng = y; }
	else if (sscanf(a, " mic %u %u", &x, &y) == 2) { s_mtMic0 = x; s_mtMic1 = y; }
	else if (sscanf(a, " at %u %63s", &x, keys) >= 1 && s_mtN < 16) {
		s_mtAt[s_mtN].frame = x;
		strcpy(s_mtAt[s_mtN++].keys, keys);
	}
}
#endif

#ifdef DIIS_USE_LIBRARY
// After a ROM is picked: find/create its game folder, move its old saves in,
// point saves/states/logs at the folder and apply the CPU, render,
// timing and 3D-skip mode (the game's own override, else the global default from config.ini).
// Pre-boot (NDS_Init() hasn't run), so they apply at once.
static void ApplyLibrary(const char *rom)
{
	LibLaunch &L = s_launch;
	const bool ok = s_launchOk = libPrepareLaunch(rom, L);   // L.cpu / L.render: global defaults even when !ok
	std::string warn;
	int kept = 0, stuck = 0;   // old files (libMigrate()): one line says how many, the log which
	for (size_t i = 0; i < L.messages.size(); i++) {
		const std::string &m = L.messages[i];
		printf("%s\n", m.c_str());
		if (!m.compare(0, 5, "Kept ")) kept++;
		else if (!m.compare(0, 15, "Could not move ")) stuck++;
		else if (m.compare(0, 6, "Moved ")) warn += (warn.empty() ? "" : "\n") + m;
	}
	char b[128];
	if (stuck) {
		snprintf(b, sizeof(b), "Old files that couldn't be moved: %d.\nThey are still where they were.", stuck);
		warn += (warn.empty() ? "" : "\n") + std::string(b);
	}
	if (kept) {
		snprintf(b, sizeof(b), "Old files left where they are: %d.\nThe game's folder has its own.", kept);
		warn += (warn.empty() ? "" : "\n") + std::string(b);
	}
#ifdef DIIS_JIT
	jitSetEnabled(L.cpu != LIB_CPU_INTERP);
#endif
	applyLaunchModes();
	applyFirmwareUser();
	{   // config.ini "wifi = online": the DS gets an access point that goes out through the Wii's network (melonwifi/, net/hostnet.h)
		const LibConfig &c = libConfig();
		CommonSettings.wifi.mode = c.wifiOnline && !L.info.isGba ? 1 : 0;
		u32 dns = 0;
		if (!c.wifiDns.empty() && !parseDottedIPv4(c.wifiDns, dns)) {
			printf("wifi: wifi_dns \"%s\" is not a dotted IPv4 address; using 8.8.8.8\n", c.wifiDns.c_str());
			dns = 0;
		}
		CommonSettings.wifi.dns = dns;
		// the firmware's first WFC profile depends on the mode, and it was built at startup, before this game chose it
		create_dummy_firmware();
	}
	tvMode240(L.tv240 == LIB_TV240_ON);
	want_screen_layout = layoutAt(g_tv240 ? L.game.layout240 : L.game.layout);
	s_otherLayout = layoutAt(g_tv240 ? L.game.layout : L.game.layout240, !g_tv240);
	change_screen_layout = true;
	SkipFrame = L.game.frameskip;
	SkipFrameTracker = 0;
	drawfps = L.game.fps;
	drawcursor = L.game.cursor;
	ctrlsSetMap(libButtons(L.game));
	addonsChangePak(addonTable[ok && !L.info.isGba ? addonsOffered(L.game.slot2.c_str()) : ADDON_DEFAULT].key);
	if (ok) {
		path.setGameDir(L.dir.c_str());
		sdLogSetDir(L.dir.c_str());
		printf("Game folder: %s\n", L.dir.c_str());
	} else {
		path.setGameDir("");   // not the last game's folder: this one would write over its save
		printf("ROM library: couldn't set up a game folder; using sd:/DS/SAVES\n");
	}
	if (!warn.empty()) guiNote(warn.c_str());
}
#else

// Console device / CPU / render picker of the non-library builds (harness,
// benchmark and test builds that don't force the core); the normal build
// has the GUI (gui/gui_library.cpp) instead. They boot DS/ROMS/test.nds on
// the picked device (or the harness manifest's ROMs).
bool PickDevice(){
	bool device = false;
	current3Dcore = 1; //Soft Raster (only 3D core; see core3DList)

#ifdef DIIS_FORCE_CORE
	// Hardcoded selection for automated testing (see Makefile TESTDEFS).
	// DIIS_FORCE_CORE: 1 = software raster (only option; see core3DList)
	// DIIS_FORCE_USB:  0 = SD, 1 = USB
	// The CPU and render-mode lines below are skipped too, so the runtime CPU
	// mode keeps its default (JIT, g_jitOn in jit_exec.cpp) and the render
	// mode keeps its default (GxAccurate, gx_rendermode.cpp); a test that
	// wants otherwise sends the harness command "cpumode interp" / the
	// rendermode= boot-manifest key (applied after PickDevice() either way).
	current3Dcore = DIIS_FORCE_CORE;
#ifdef DIIS_FORCE_USB
	return DIIS_FORCE_USB;
#else
	return false;
#endif
#endif

	// F1 runtime CPU mode: Interpreter (both cores interpreted) or JIT (both
	// cores JITted, the default). Same toggle idiom the old renderer line
	// used: Left/Right flips the device, Up/Down flips the CPU. A NOJIT=1
	// build has only the interpreter, so it shows that and ignores Up/Down.
#ifdef DIIS_JIT
	bool useJit = true;
#else
	const bool useJit = false;
#endif

	// Render mode (gx_rendermode.h): Software / GxAccurate (default) / GxFast,
	// cycled with 1/X/X (Wiimote/GC/Classic). Same idiom as the CPU line
	// above; a harness build with rendermode= in its boot manifest overrides
	// whatever's picked here (applied after PickDevice() returns).
	static const RenderMode kRenderModes[] = { RenderMode::Software, RenderMode::GxAccurate, RenderMode::GxFast };
	static const char *const kRenderModeNames[] = { "Software", "GxAccurate", "GxFast" };
	int renderModeIdx = 1; // GxAccurate

	while(true){
		PAD_ScanPads();
		WPAD_ScanPads();
		GECKO_Update();   // USB Gecko / EXI debug-serial input (gekko_utils/geckoinput.h);
		                  // every other input loop in this file calls it, this one hadn't.
		if (sys_exit_requested()) sys_exit();   // console Reset / Power

		printf("\x1b[2J");
		printf("\x1b[2;0H");
		printf("Welcome to DiiS!!!\n\n");
		printf("Select Device: << ");
		printf("%s", device ? "USB >>" : "SD >>");
		printf("\nSelect CPU \\/ ");
		printf("%s", useJit ? "JIT /\\" : "Interpreter /\\");
		printf("\nSelect Render (1): %s", kRenderModeNames[renderModeIdx]);

		if(GetInput(LEFT, LEFT, LEFT) || GetInput(RIGHT, RIGHT, RIGHT)) {
			device = !device;
		}

#ifdef DIIS_JIT
		if(GetInput(UP, UP, UP) || GetInput(DOWN, DOWN, DOWN)) {
			useJit = !useJit;
		}
#endif

		if(GetInput(1, X, X)) {
			renderModeIdx = (renderModeIdx + 1) % 3;
		}

		if(GetInput(A, A, A)){
#ifdef DIIS_JIT
			// Pre-boot (NDS_Init() hasn't run), so apply at once rather than
			// via jitRequestMode(): nothing is running, and the wrestler
			// probes' per-core overrides further down main() still win.
			jitSetEnabled(useJit);
#endif
			// Pre-boot, same as above: gxSetRenderMode() is a plain global
			// write (gx_rendermode.cpp), safe to apply directly here.
			gxSetRenderMode(kRenderModes[renderModeIdx]);
			break;
		}

		VIDEO_WaitVSync();
	}

	return device;
}

#endif // !DIIS_USE_LIBRARY

//needed for some games
void create_dummy_firmware(){
	// Create the dummy firmware. CommonSettings holds the defaults, or the library's "DS language" and
	// "DS nickname" (applyFirmwareUser()).
	NDS_CreateDummyFirmware(&CommonSettings.InternalFirmConf);
}

/*
	As we don't have a menu right now this function is used to see if the user
	has external bios files.  If they do we mark them to be used
*/
bool CheckBios(bool device){
	char path[256] = {0};

	if (!device) strcat(path,"sd:/DS/BIOS/");
	else strcat(path,"usb:/DS/BIOS/");

	FILE* biosfile = 0;

	// Check arm7 bios
	sprintf(CommonSettings.ARM7BIOS,"%sbiosnds7.rom",path);

	biosfile = fopen(CommonSettings.ARM7BIOS,"rb");
	if (!biosfile){
		printf("No ARM7 BIOS\n");
		memset(CommonSettings.ARM7BIOS,0,256);
		return false;		
	}

	fclose(biosfile);
	biosfile = 0;

	// Check arm9 bios
	sprintf(CommonSettings.ARM9BIOS,"%sbiosnds9.rom",path);

	biosfile = fopen(CommonSettings.ARM9BIOS,"rb");
	if (!biosfile){
		printf("No ARM9 BIOS\n");
		memset(CommonSettings.ARM9BIOS,0,256);
		return false;		
	}

	fclose(biosfile);
	biosfile = NULL;

	CommonSettings.UseExtBIOS = true;

	return true;
}
