/*  Copyright (C) 2026 DiiS team

    This file is part of DiiS

    DiiS is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DiiS is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DiiS; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#include "gba_rom.h"
#include "gba_backup.h"
#include "gba_gpio.h"
#include "NDSSystem.h"
#include "log_console.h"
#include "perf_run.h"
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

enum { PAGES = GBA_ROM_WINDOW >> GBA_ROM_SHIFT, NONE = 0xFFFF };
enum { BLOCK_SHIFT = 3, BLOCK = 1 << BLOCK_SHIFT };   // slots are allocated in pieces of 256 KB: no large one is needed
// Memory left to the rest: the GBA renderer's textures (9 MB, made with the first frames) and what the menu, savestates
// and the other threads take.
static const s32 KEEP = 17 * 1024 * 1024;
// Never fewer slots than this (2 MB): in the traces of Ruby and Minish Cap 1 MB reads pages again and again.
static const u32 MIN_SLOTS = 64;

u8* gbaRomPage[PAGES];
bool g_gbaRomPreload = false;

static int  s_fd = -1;
static char s_file[512];
static u32  s_skip, s_size, s_pages;
static bool s_mirrored;             // Classic NES Series: the 1 MB repeats
static u8*  s_block[PAGES >> BLOCK_SHIFT];
static u32  s_slots, s_used;        // slots there are / in use
static u16  s_slotOf[PAGES];        // by page
static u16  s_pageIn[PAGES];        // by slot
static u32  s_hand;                 // the clock's, see takeSlot()
static u32  s_next;                 // gbaRomFill(): the next page to look at
static bool s_fillOff;
static u32  s_readTicks;            // what one page takes, for gbaRomFill()

static struct { u32 misses, soft, evicted, filled, errors, ticks, frame, worst, worstMisses, frameMisses; } s_st;

static u8* slotMem(u32 s) { return s_block[s >> BLOCK_SHIFT] + ((s & (BLOCK - 1)) << GBA_ROM_SHIFT); }
static void map(u32 page, u32 slot) { gbaRomPage[page] = slotMem(slot) - (page << GBA_ROM_SHIFT); }

// Past the end of the cartridge the bus still holds the address: each halfword reads as its own number.
static void openBus(u8* dst, u32 offset, u32 bytes)
{
	for (u32 i = 0; i < bytes; i++, offset++) dst[i] = (u8)((offset >> 1) >> ((offset & 1) * 8));
}

static bool readFile(u32 offset, u8* dst, u32 bytes)
{
	if (s_fd < 0 || lseek(s_fd, s_skip + offset, SEEK_SET) < 0) return false;
	while (bytes)
	{
		const int n = read(s_fd, dst, bytes);
		if (n <= 0) return false;
		dst += n; bytes -= n;
	}
	return true;
}

static bool readPage(u32 page, u8* dst)
{
	const u32 at = page << GBA_ROM_SHIFT, n = s_size - at < GBA_ROM_PAGE ? s_size - at : (u32)GBA_ROM_PAGE;
	if (!readFile(at, dst, n)) { s_st.errors++; return false; }
	openBus(dst + n, at + n, GBA_ROM_PAGE - n);
	return true;
}

// A slot for a new page. All in use: the clock takes one. A page the hand passes is only unmapped, which costs its next
// access a call, no read; what is still unmapped when the hand comes again was not used in between, and goes. So hits
// need no bookkeeping.
static u32 takeSlot()
{
	if (s_used < s_slots) return s_used++;
	for (;;)
	{
		if (++s_hand >= s_slots) s_hand = 1;   // (slot 0: the header, gbaRomHeader())
		const u32 old = s_pageIn[s_hand];
		if (old == NONE) return s_hand;
		if (gbaRomPage[old]) { gbaRomPage[old] = NULL; continue; }
		s_slotOf[old] = s_pageIn[s_hand] = NONE;
		s_st.evicted++;
		return s_hand;
	}
}

static void install(u32 page, u32 slot) { s_slotOf[page] = slot; s_pageIn[slot] = page; }

// The game waits here in the middle of an instruction; its own time stands still.
static void demandPage(u32 page)
{
	PR_WAIT(PRW_SD);
	u64 t0 = gettime();
	const u32 slot = takeSlot();
	for (int tries = 0; !readPage(page, slotMem(slot)); tries++)
	{
		// As with a DS game's card: without its ROM the game cannot go on.
		if (tries == 15)
		{
			if (g_cardLost && g_cardLost(s_file))
			{
				tries = 0;
				t0 = gettime();   // (the wait for the player is no read)
			}
			else
			{
				log_console_enable_video(true);   // (off during a game)
				printf("\n\nThe game's file cannot be read any more: %s\nDiiS ends.\n", s_file);
				sleep(4);
				exit(0);
			}
		}
		usleep(50000);
		if (s_fd >= 0) close(s_fd);
		s_fd = open(s_file, O_RDONLY);
	}
	install(page, slot);
	const u32 dt = (u32)(gettime() - t0);
	s_st.misses++; s_st.frameMisses++;
	s_st.ticks += dt; s_st.frame += dt;
	s_readTicks = dt > s_readTicks ? dt : s_readTicks - s_readTicks / 8 + dt / 8;
}

u8* __attribute__((noinline)) gbaRomMiss(u32 offset)
{
	u32 o = offset;
	if (o >= s_size)
	{
		if (!s_mirrored)
		{
			static u8 word[4];
			openBus(word, o & ~3u, 4);
			return word - (o & ~3u);
		}
		o &= 0xFFFFF;
	}
	const u32 page = o >> GBA_ROM_SHIFT;
	if (!gbaRomPage[page])
	{
		if (s_slotOf[page] == NONE) demandPage(page); else s_st.soft++;
		map(page, s_slotOf[page]);
	}
	return gbaRomPage[page] + o - offset;
}

int gbaRomOpen(const char* file, u32 skip, u32 size)
{
	gbaRomClose();
	if (size > GBA_ROM_WINDOW) size = GBA_ROM_WINDOW;
	snprintf(s_file, sizeof(s_file), "%s", file);
	s_fd = open(s_file, O_RDONLY);
	if (s_fd < 0) return -1;
	s_skip = skip;
	s_pages = (size + GBA_ROM_PAGE - 1) >> GBA_ROM_SHIFT;

	const s32 room = (s32)(SYS_GetArena2Size() + mallinfo().fordblks) - KEEP;
	u32 want = room > 0 ? (u32)room >> GBA_ROM_SHIFT : 0;
	if (want < MIN_SLOTS) want = MIN_SLOTS;
#ifdef GBAROM_SLOTS   // test builds: a cache that is always too small
	want = GBAROM_SLOTS;
#endif
	if (want > s_pages) want = s_pages;
	for (u32 b = 0; s_slots < want; b++)
	{
		const u32 n = want - s_slots < BLOCK ? want - s_slots : (u32)BLOCK;
		if (!(s_block[b] = (u8*)memalign(32, n << GBA_ROM_SHIFT))) break;
		s_slots += n;
	}
	if (s_slots < want && s_slots < MIN_SLOTS) { gbaRomClose(); return NDS_LOAD_NOMEM; }

	memset(s_slotOf, 0xFF, sizeof(s_slotOf));
	memset(s_pageIn, 0xFF, sizeof(s_pageIn));
	s_size = size;
	const u64 t0 = gettime();
	if (!readPage(0, slotMem(0))) { gbaRomClose(); return -1; }
	s_readTicks = (u32)(gettime() - t0);
	s_used = s_next = 1;
	install(0, 0);
	map(0, 0);
	s_mirrored = size == 0x100000 && gbaRomHeader()[0xAC] == 'F';
	return 0;
}

void gbaRomClose()
{
	if (s_fd >= 0) close(s_fd);
	s_fd = -1;
	for (u32 b = 0; b < PAGES >> BLOCK_SHIFT; b++) { free(s_block[b]); s_block[b] = NULL; }
	memset(gbaRomPage, 0, sizeof(gbaRomPage));
	memset(&s_st, 0, sizeof(s_st));
	s_size = s_pages = s_slots = s_used = s_hand = s_next = 0;
	s_mirrored = s_fillOff = false;
}

bool gbaRomLoaded() { return s_size != 0; }
u32  gbaRomSize()   { return s_size; }
u8*  gbaRomHeader() { return slotMem(0); }

// Reads the next page that is not there into a free slot. False: nothing to do, or the card does not answer.
static bool fillOne()
{
	while (s_next < s_pages && s_slotOf[s_next] != NONE) s_next++;
	if (s_fillOff || s_next >= s_pages || s_used >= s_slots) return false;
	const u64 t0 = gettime();
	if (!readPage(s_next, slotMem(s_used))) { s_fillOff = true; return false; }   // (demandPage() tells when it matters)
	const u32 dt = (u32)(gettime() - t0);
	s_readTicks = dt > s_readTicks ? dt : s_readTicks - s_readTicks / 8 + dt / 8;
	install(s_next, s_used++);
	if (s_slots >= s_pages) map(s_next, s_slotOf[s_next]);   // else unmapped: the first to go if the game never wants it
	s_next++;
	s_st.filled++;
	return true;
}

void gbaRomFill(u64 until)
{
	while ((s64)(until - gettime()) > (s64)s_readTicks + s_readTicks / 2 && fillOne()) ;
}

void gbaRomDrop()
{
	memset(gbaRomPage + 1, 0, sizeof(gbaRomPage) - sizeof(gbaRomPage[0]));
	memset(s_slotOf + 1, 0xFF, sizeof(s_slotOf) - sizeof(s_slotOf[0]));
	memset(s_pageIn + 1, 0xFF, sizeof(s_pageIn) - sizeof(s_pageIn[0]));
	memset(&s_st, 0, sizeof(s_st));
	s_used = s_next = 1;
	s_hand = 0;
}

void gbaRomFillAll() { while (fillOne()) ; }

bool gbaRomRead(u32 offset, u8* dst, u32 bytes)
{
	while (bytes)
	{
		const u32 page = offset >> GBA_ROM_SHIFT, in = offset & (GBA_ROM_PAGE - 1);
		const u32 n = bytes < GBA_ROM_PAGE - in ? bytes : GBA_ROM_PAGE - in;
		if (page >= s_pages) return false;
		if (page == s_next) fillOne();
		if (s_slotOf[page] != NONE) memcpy(dst, slotMem(s_slotOf[page]) + in, n);
		else if (offset + n > s_size || !readFile(offset, dst, n)) return false;
		offset += n; dst += n; bytes -= n;
	}
	return true;
}

bool gbaRomIdentify(const char* cache, int* saveId, bool* rtc)
{
	struct stat st;
	const u32 when = fstat(s_fd, &st) == 0 ? (u32)st.st_mtime : 0;
	const u32 crc = crc32(0, gbaRomHeader(), GBA_ROM_PAGE);
	unsigned size = 0, time = 0, head = 0, clock = 0, end = 0;
	int id = 0;
	FILE* f = fopen(cache, "r");
	if (f)
	{
		const bool ok = fscanf(f, "rom size=%u time=%u crc=%x save=%d rtc=%u end=%x", &size, &time, &head, &id, &clock, &end) == 6
			&& size == s_size && time == when && head == crc && end == (crc ^ (u32)(id * 2 + clock)) && id >= 0 && id <= GBA_BACKUP_IDS;
		fclose(f);
		if (ok) { *saveId = id; *rtc = clock != 0; return true; }
	}

	// The strings are at most 16 bytes long: that many of the piece before stay in front of the next.
	enum { TAIL = 16 };
	u8* const buf = (u8*)memalign(32, 32 + GBA_ROM_PAGE);
	if (!buf) return false;
	u8* const p = buf + 32;
	id = GBA_BACKUP_IDS;
	*rtc = false;
	for (u32 at = 0; at < s_size; at += GBA_ROM_PAGE)
	{
		const u32 n = s_size - at < GBA_ROM_PAGE ? s_size - at : (u32)GBA_ROM_PAGE, tail = at ? TAIL : 0;
		if (!gbaRomRead(at, p, n)) { free(buf); return false; }
		id = gbaBackupScan(p - tail, n + tail, id);
		*rtc = *rtc || gbaGpioScan(p - tail, n + tail);
		memcpy(p - TAIL, p + GBA_ROM_PAGE - TAIL, TAIL);
	}
	free(buf);
	*saveId = id;
	if ((f = fopen(cache, "w")))   // (not written: the next start looks again)
	{
		clock = *rtc;
		fprintf(f, "rom size=%u time=%u crc=%x save=%d rtc=%u end=%x\n", (unsigned)s_size, (unsigned)when, (unsigned)crc, id, clock,
		        (unsigned)(crc ^ (u32)(id * 2 + clock)));
		fclose(f);
	}
	return true;
}

void gbaRomFrame()
{
	if (s_st.frame > s_st.worst) { s_st.worst = s_st.frame; s_st.worstMisses = s_st.frameMisses; }
	s_st.frame = s_st.frameMisses = 0;
}

void gbaRomStats(char* text, u32 n)
{
	snprintf(text, n, "rom_kb=%u cache_kb=%u held_kb=%u misses=%u waited_us=%u worst_frame_us=%u worst_frame_misses=%u filled=%u evicted=%u remapped=%u read_us=%u errors=%u",
	         (unsigned)(s_size >> 10), (unsigned)(s_slots << (GBA_ROM_SHIFT - 10)), (unsigned)(s_used << (GBA_ROM_SHIFT - 10)), (unsigned)s_st.misses,
	         (unsigned)ticks_to_microsecs((u64)s_st.ticks), (unsigned)ticks_to_microsecs((u64)s_st.worst), (unsigned)s_st.worstMisses, (unsigned)s_st.filled,
	         (unsigned)s_st.evicted, (unsigned)s_st.soft, (unsigned)ticks_to_microsecs((u64)s_readTicks), (unsigned)s_st.errors);
}
