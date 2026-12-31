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

// GBA cartridge save memory. New code written
// directly from GBATEK's "GBA Cart Backup" pages (ID-string detection,
// EEPROM bit-serial command framing, the 6-bit/14-bit address-size ->
// chip-size correspondence) -- not a port of any existing emulator's
// backup-memory core. Three device classes:
//
//   SRAM  (0x0E000000, 32 KB flat) -- trivial: no protocol, just a byte-
//   addressable buffer. Covers every "SRAM_Vnnn"-stamped commercial cart.
//
//   EEPROM (0x0D000000 bank, DMA-driven bit-serial) -- covers every
//   "EEPROM_Vnnn"-stamped cart, which is what drove this: The Legend of
//   Zelda: The Minish Cap (USA) is stamped EEPROM_V124 (confirmed via
//   `strings` against the real dump), and its save screen was the first
//   concrete "can't save" report against this port.
//
//   Flash (0x0E000000, 8-bit bus) -- "FLASH_Vnnn"/"FLASH512_Vnnn" 64 KB,
//   "FLASH1M_Vnnn" 128 KB in two 64 KB banks. Commands are byte writes
//   framed by the unlock pair [5555]=AA, [2AAA]=55 (flashWrite8()). Games
//   read the chip ID at boot and may refuse to start without one: Pokemon
//   Ruby drops its main callback and shows white for ever.
//
// EEPROM protocol framing -- why this is done per-DMA-transfer rather than
// per-16-bit-access:
//
// A command is clocked in one bit per 16-bit bus access (only bit 0 of
// each access is meaningful), always via DMA on real hardware. Three
// command shapes exist, and critically, *the total bit count alone*
// determines the address width, which real emulators (and this one) use
// for auto-detection instead of trusting the ID-string suffix:
//
//   read-request (a WRITE-direction DMA): "11" + N addr bits + "0" stop
//     N=6  -> 9 bits total  (512-byte / 4 Kbit chip)
//     N=14 -> 17 bits total (8 KB / 64 Kbit chip -- only the low 10 bits
//             of that 14-bit field address real storage; the chip has
//             1024 8-byte records, not 16384, so the extra high bits are
//             masked away below, matching real hardware)
//   full write (a WRITE-direction DMA): "10" + N addr bits + 64 data bits
//     + "0" stop -> 73 bits (N=6) or 81 bits (N=14)
//   read reply (a READ-direction DMA, always 68 units): 4 dummy bits + 64
//     data bits, for whichever address the preceding read-request set.
//
// Framing this per 16-bit MMU access (accumulate bits, guess when a
// command is "done") is genuinely ambiguous: a 14-bit-address chip's first
// 9 bits are indistinguishable from a complete 6-bit-address read-request.
// The DMA engine (gba_dma.cpp) already knows each transfer's exact word
// count before it starts copying a single word, so it hands this module
// the whole command at once instead -- unambiguous, and it's how the
// hardware protocol is actually framed (a command's length is fixed by
// which DMA the game configured to send it).
//
// Persistence: flat raw dump (no header), the same format real GBA backup
// devices and every mainstream emulator (mGBA, VBA, ...) write, so a save
// file is portable in either direction. Written next to where DS .dsv
// saves already go (path.BATTERY), as <romname>.sav instead of .dsv.
// EEPROM games: <romname>.eeprom.sav. Up to v0.1.5 DiiS wrote each 8-byte
// record back to front, as <romname>.sav. The name says which order a file
// has, so no copy of an old save is ever taken for a new one: see
// gbaBackupLoadFile().

#include "gba_backup.h"
#include "gba_motion.h"
#include "gba_rom.h"
#include "MMU.h"
#include "NDSSystem.h"
#include "readwrite.h"
#include "safe_file.h"
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

static GbaBackupType s_type = GBA_BACKUP_NONE;

// Sized for the larger of the two EEPROM chips (8 KB / 1024 records); the
// smaller 512-byte / 64-record chip just uses the first 512 bytes of it.
// Which one it is shows in the length of the game's first command (0 until
// then); the file has the chip's size. Older versions wrote 8 KB for both,
// which still loads.
static u8 s_eeprom[8192];            // each record in the order of the bus, as in the file
static u32 s_eepromSize = 0;
static u8 s_sram[0x8000];

// Flash: 64 or 128 KB, allocated only while such a cart is loaded.
static u8* s_flash = NULL;
static u32 s_flashSize = 0;
static u32 s_flashBank = 0;          // offset of the 64 KB bank in the window
static u8  s_flashStep = 0;          // unlock progress: 0 none, 1 after AA, 2 after AA 55
static u8  s_flashCmd = 0;           // command waiting for its second half: 80 erase, A0 program, B0 bank
static bool s_flashId = false;       // chip ID mapped at 0 / 1

// The file: a save is many writes over many frames, so it is written once nothing came for a moment, a step per
// frame; the old one becomes the backup when the first write arrives (safe_file.h).
static const int FLUSH_FRAMES = 12;
static int s_flushDelay = 0;         // frames until a change is written to the SD card
static u32 s_pending = 0;            // frames since the first change the file does not have
static u32 s_quiet = 0;              // frames until a save counts as over (gbaBackupSaving())
static SafeSave s_file;

static bool s_dirty = false;
static char s_savePath[512];
static bool s_haveSavePath = false;

static u32 s_eepromPendingAddr = 0;   // record index set by the last read-request
static bool s_eepromHavePending = false;
// The chip programs a record for about 7 ms and reads as 0 meanwhile: games poll it before the next one. The time is
// mGBA's (GBATEK: 108368, "typical"). Only the answer waits: the data is in s_eeprom at once, so nothing is lost
// whenever the player quits or saves a state.
static const u32 EEPROM_WRITE_CYCLES = 115000;
static u64 s_eepromReady = 0;         // nds_timer from which on it is done

// The library strings are word-aligned; the first of the list that is there counts.
static const struct { const char* id; GbaBackupType type; } s_ids[GBA_BACKUP_IDS] = {
	{ "EEPROM_V",    GBA_BACKUP_EEPROM },
	{ "SRAM_V",      GBA_BACKUP_SRAM   },
	{ "SRAM_F_V",    GBA_BACKUP_SRAM   },
	{ "FLASH1M_V",   GBA_BACKUP_FLASH  },
	{ "FLASH512_V",  GBA_BACKUP_FLASH  },
	{ "FLASH_V",     GBA_BACKUP_FLASH  },
};

int gbaBackupScan(const u8* p, u32 bytes, int found)
{
	for (u32 i = 0; i + 16 <= bytes && found > 0; i += 4)
	{
		if (p[i] != 'E' && p[i] != 'S' && p[i] != 'F') continue;
		for (int t = 0; t < found; t++)
			if (memcmp(p + i, s_ids[t].id, strlen(s_ids[t].id)) == 0) found = t;
	}
	return found;
}

void gbaBackupInit(int found)
{
	const u8* const rom = gbaRomHeader();
	s_type = GBA_BACKUP_NONE;
	s_eepromHavePending = false;
	delete[] s_flash;
	s_flash = NULL;
	s_flashSize = 0;
	s_eepromSize = 0;

	if (found < GBA_BACKUP_IDS)
	{
		s_type = s_ids[found].type;
		if (s_type == GBA_BACKUP_FLASH) s_flashSize = found == 3 ? 0x20000 : 0x10000;
	}
	// Homebrew (no game code in the header) rarely carries a string and mostly wants SRAM. A cartridge with a code
	// and no string has no save memory, and some games check that nothing sticks there.
	else if (!((rom[0xAC] >= 'A' && rom[0xAC] <= 'Z') || (rom[0xAC] >= '0' && rom[0xAC] <= '9')))
		s_type = GBA_BACKUP_SRAM;

	memset(s_eeprom, 0xFF, sizeof(s_eeprom));   // erased EEPROM reads as all-1 on real hardware
	memset(s_sram, 0xFF, sizeof(s_sram));       // erased SRAM/Flash conventionally reads as all-1 too
	if (s_flashSize)
	{
		s_flash = new u8[s_flashSize];
		memset(s_flash, 0xFF, s_flashSize);
	}
	gbaBackupReset();
	s_dirty = false;
}

void gbaBackupReset()
{
	s_flashBank = 0;
	s_flashStep = s_flashCmd = 0;
	s_flashId = false;
	s_eepromReady = 0;   // (nds_timer starts again)
}

static void changed()
{
	s_dirty = true;
	s_flushDelay = FLUSH_FRAMES;
	s_quiet = 30;
}

static SafePart contents()
{
	SafePart p = { s_eeprom, s_eepromSize ? s_eepromSize : (u32)sizeof(s_eeprom) };
	if (s_type == GBA_BACKUP_SRAM) { p.p = s_sram; p.len = sizeof(s_sram); }
	else if (s_type == GBA_BACKUP_FLASH) { p.p = s_flash; p.len = s_flashSize; }
	return p;
}

void gbaBackupClose()
{
	if (s_dirty && s_haveSavePath)
	{
		const SafePart p = contents();
		s_file.writeAll(&p, 1);
	}
	s_file.finish();
	s_file.end();
	s_dirty = false;
	s_flushDelay = 0;
	s_pending = 0;
	s_quiet = 0;
	s_type = GBA_BACKUP_NONE;
	s_haveSavePath = false;
	delete[] s_flash;
	s_flash = NULL;
	s_flashSize = 0;
}

GbaBackupType gbaBackupType() { return s_type; }

static void reverseRecords(u8* p, u32 len)
{
	for (; len >= 8; p += 8, len -= 8)
		for (int i = 0; i < 4; i++) { const u8 t = p[i]; p[i] = p[7 - i]; p[7 - i] = t; }
}

// <name>.sav of an EEPROM game that DiiS did not provably write: did another emulator? Games keep a signature in their
// save that is also in the ROM (Minish Cap: "AGBZELDA:THE MINISH CAP:ZELDA 5"), and the ROM has it in the order of the
// CPU's memory: another emulator's file has such a record back to front. Yes only if the ROM has at least one record of
// the file reversed and none as it is; records of fewer than 6 different bytes and plain counting say nothing.
static bool savIsForeign(const u8* sav, u32 len)
{
	static const u32 BITS = 1 << 15;
	u8* const seen = (u8*)calloc(BITS / 8, 1);
	if (!seen) return false;
	#define SEEN_HASH(p) ((((u32)(p)[0] << 24 | (p)[1] << 16 | (p)[2] << 8 | (p)[3]) * 2654435761u) >> 17)
	u8 key[2][8];
	u32 used = 0, hit[2] = { 0, 0 };
	u16 rec[1024];
	for (u32 r = 0; r + 8 <= len && used < 1024; r += 8)
	{
		int kinds = 0;
		bool up = true, down = true;
		for (int i = 0; i < 8; i++)
		{
			bool first = true;
			for (int k = 0; k < i; k++) if (sav[r + k] == sav[r + i]) first = false;
			kinds += first;
			if (i > 1 && (u8)(sav[r + i] - sav[r + i - 1]) != (u8)(sav[r + 1] - sav[r])) up = down = false;
		}
		if (kinds < 6 || up || down) continue;
		memcpy(key[0], sav + r, 8);
		memcpy(key[1], sav + r, 8);
		reverseRecords(key[1], 8);
		for (int o = 0; o < 2; o++) { const u32 h = SEEN_HASH(key[o]); seen[h >> 3] |= 1 << (h & 7); }
		rec[used++] = (u16)r;
	}
	enum { PIECE = 32768 };
	u8* const piece = used ? (u8*)memalign(32, PIECE + 32) : NULL;   // (32: the last records reach into the next piece)
	const u32 romSize = piece ? gbaRomSize() : 0;
	for (u32 a = 0; a + 8 <= romSize; a += 4)
	{
		const u32 in = a % PIECE;
		if (!in && !gbaRomRead(a, piece, romSize - a < PIECE + 32 ? romSize - a : PIECE + 32)) { hit[1] = 0; break; }   // (half a pass proves nothing)
		const u32 h = SEEN_HASH(piece + in);
		if (!(seen[h >> 3] & (1 << (h & 7)))) continue;
		for (u32 k = 0; k < used; k++)
		{
			const u8* const s = sav + rec[k];
			const u8* const m = piece + in;
			if (memcmp(s, m, 8) == 0) hit[0]++;
			int i = 0;
			while (i < 8 && s[i] == m[7 - i]) i++;
			hit[1] += i == 8;
		}
		if (hit[0]) break;
	}
	#undef SEEN_HASH
	free(piece);
	free(seen);
	return hit[1] && !hit[0];
}

// The first start with this version: <name>.sav, if there is one, becomes <name>.eeprom.sav. Only read, so it stays as
// the backup (and DiiS up to v0.1.5 still plays it). That happens until the new file is there, complete, and never again.
static void importOldEeprom(const char* old)
{
	SafeSave f;
	if (!f.begin(old)) return;   // (this repairs it if the power went while it was written)
	FILE* const in = fopen(old, "rb");
	u32 n = 0, size = 0;
	if (in)
	{
		fseek(in, 0, SEEK_END);
		size = ftell(in);
		if (size > sizeof(s_eeprom)) size = sizeof(s_eeprom);
		rewind(in);
		n = fread(s_eeprom, 1, size, in);
		fclose(in);
	}
	if (!n || n != size)   // the card fails: write nothing that would hide the save at the next start
	{
		s_haveSavePath = false;
		printf("Old save: cannot be read, saving is off\n");
		return;
	}
	if (n == 512) s_eepromSize = 512;
	const bool foreign = !f.wrote(s_eeprom, n) && savIsForeign(s_eeprom, n);
	if (!foreign) reverseRecords(s_eeprom, sizeof(s_eeprom));
	const SafePart p = contents();
	s_dirty = !s_file.writeAll(&p, 1);
	if (s_dirty) { s_flushDelay = 300; s_pending = 1; }   // refused by the card: once more a little later
	printf("Save %s: %s\n", foreign ? "of another emulator" : "of an older DiiS", s_dirty ? "could not be converted yet" : "converted");
}

void gbaBackupLoadFile(const char* path)
{
	s_haveSavePath = false;
	if (!path || s_type == GBA_BACKUP_NONE) return;

	const size_t stem = strlen(path) - 4;   // without ".sav"
	if (s_type == GBA_BACKUP_EEPROM) snprintf(s_savePath, sizeof(s_savePath), "%.*s.eeprom.sav", (int)stem, path);
	else snprintf(s_savePath, sizeof(s_savePath), "%s", path);
	s_haveSavePath = true;

	s_dirty = false;
	s_flushDelay = 0;
	s_pending = 0;
	if (!s_file.begin(s_savePath))   // no prior save -- not an error
	{
		if (s_type == GBA_BACKUP_EEPROM) importOldEeprom(path);
		return;
	}
	FILE* f = fopen(s_savePath, "rb");
	if (!f) return;

	const SafePart p = contents();
	const size_t n = fread((void*)p.p, 1, p.len, f);
	fclose(f);
	if (s_type == GBA_BACKUP_EEPROM && n == 512) s_eepromSize = 512;   // until the game's first command
}

// Called once per frame.
bool gbaBackupSaving()
{
	if (s_quiet) --s_quiet;
	return s_quiet || (s_haveSavePath && (s_dirty || s_file.busy()));
}

void gbaBackupFlushIfDirty()
{
	if (!s_haveSavePath) return;
	bool due = s_file.busy();
	if (s_dirty)
	{
		if (s_flushDelay > 0) s_flushDelay--;
		++s_pending;
		if (s_file.backup() && (s_flushDelay == 0 || s_pending > 300)) due = true;   // (5 s: a game that never stops writing)
	}
	if (!due) return;

	const SafePart p = contents();
	bool ok;
	if (!s_file.step(&p, 1, ok)) return;
	s_dirty = !ok;   // refused by the card: once more a little later
	s_flushDelay = ok ? 0 : 300;
	s_pending = ok ? 0 : 1;
}

// Flash chip IDs (manufacturer, device), one the game's library knows for each size:
// Sanyo LE26FV10N1TS (128 KB), Panasonic MN63F805MNP (64 KB).
static u8 flashRead8(u32 offset)
{
	if (s_flashId && offset < 2)
	{
		static const u8 id[2][2] = { { 0x32, 0x1B }, { 0x62, 0x13 } };
		return id[s_flashSize > 0x10000][offset];
	}
	return s_flash[s_flashBank + offset];
}

static void flashWrite8(u32 offset, u8 val)
{
	if (s_flashStep == 0 && s_flashCmd == 0xA0)
	{
		u8& b = s_flash[s_flashBank + offset];
		s_flashCmd = 0;
		if (b & ~val) { b &= val; changed(); }   // programming only clears bits; an erase sets them
		return;
	}
	if (s_flashStep == 0 && s_flashCmd == 0xB0)
	{
		s_flashCmd = 0;
		if (offset == 0) s_flashBank = ((u32)(val & 1) << 16) & (s_flashSize - 1);
		return;
	}
	if (s_flashStep == 2)
	{
		const bool erase = s_flashCmd == 0x80;
		s_flashStep = 0;
		s_flashCmd = 0;
		if (erase && val == 0x30)
		{
			memset(s_flash + s_flashBank + (offset & 0xF000), 0xFF, 0x1000);
			changed();
		}
		else if (offset == 0x5555)
		{
			if (erase && val == 0x10) { memset(s_flash, 0xFF, s_flashSize); changed(); }
			else if (val == 0x90) s_flashId = true;
			else if (val == 0xF0) s_flashId = false;
			else if (val == 0x80 || val == 0xA0 || (val == 0xB0 && s_flashSize > 0x10000)) s_flashCmd = val;
		}
		return;
	}
	if (s_flashStep == 1 && offset == 0x2AAA && val == 0x55) { s_flashStep = 2; return; }
	s_flashStep = (offset == 0x5555 && val == 0xAA) ? 1 : 0;
	if (val == 0xF0) { s_flashId = false; s_flashCmd = 0; }   // reset, without the unlock pair
}

u8 gbaSramRead8(u32 offset)
{
	if (s_type == GBA_BACKUP_FLASH) return flashRead8(offset & 0xFFFF);
	if (s_type != GBA_BACKUP_SRAM) return gbaTiltRead8(offset);   // (the games that tilt save to an EEPROM)
	return s_sram[offset & 0x7FFF];
}

void gbaSramWrite8(u32 offset, u8 val)
{
	if (s_type == GBA_BACKUP_FLASH) { flashWrite8(offset & 0xFFFF, val); return; }
	if (s_type != GBA_BACKUP_SRAM) { gbaTiltWrite8(offset, val); return; }
	offset &= 0x7FFF;
	if (s_sram[offset] == val) return;
	s_sram[offset] = val;
	changed();
}

bool gbaEepromAddrHit(u32 addr)
{
	if (s_type != GBA_BACKUP_EEPROM) return false;
	if ((addr >> 24) != 0x0D) return false;

	// GBATEK: carts >16 MB only expose EEPROM at the top 256 bytes of the
	// wait-state-2 bank (0x0DFFFF00-0x0DFFFFFF); <=16 MB carts expose it
	// across the whole bank (the cart's own address decode doesn't need
	// the extra bits to disambiguate ROM from EEPROM once it knows the
	// ROM itself never gets that large).
	if (gbaRomSize() > 0x01000000)
		return (addr & 0x00FFFFFF) >= 0x00FFFF00;
	return true;
}

// Extracts an N-bit field starting at bits[startBit], MSB-first (i.e.
// bits[startBit] is the most-significant bit of the result) -- matches how
// both the address and the 64-bit data field are clocked onto the bus.
static u32 extractBits(const u16* bits, u32 startBit, u32 n)
{
	u32 v = 0;
	for (u32 i = 0; i < n; i++)
		v = (v << 1) | (bits[startBit + i] & 1u);
	return v;
}

u16 gbaEepromStatus() { return nds_timer >= s_eepromReady; }

void gbaEepromCommandWrite(const u16* bits, u32 count)
{
	// Address width and command shape are both fully determined by the
	// transfer's exact length -- see file comment for why this framing
	// (rather than per-access bit accumulation) is required for
	// correctness, not just convenience.
	u32 addrBits;
	bool isReadRequest;
	if (count == 9)       { addrBits = 6;  isReadRequest = true;  }
	else if (count == 17) { addrBits = 14; isReadRequest = true;  }
	else if (count == 73) { addrBits = 6;  isReadRequest = false; }
	else if (count == 81) { addrBits = 14; isReadRequest = false; }
	else return;   // not a recognized command shape -- ignore rather than misparse

	s_eepromSize = addrBits == 6 ? 512 : 8192;

	u32 rawAddr = extractBits(bits, 2, addrBits);
	// The 8 KB / 14-bit-address chip only has 1024 real 8-byte records
	// (1024*8 = 8192); the extra high address bits real games still send
	// (bus width is a fixed chip property, not sized to this cart's
	// actual usage) are masked away here exactly as the real chip's
	// address decode would ignore them.
	u32 recordCount = (addrBits == 6) ? 64 : 1024;
	u32 record = rawAddr & (recordCount - 1);

	if (isReadRequest)
	{
		s_eepromPendingAddr = record;
		s_eepromHavePending = true;
		return;
	}

	// Kept in the order of the bus, like mGBA and VBA. The
	// games' library sends a record's last byte first, so text in a save reads
	// back to front in the file ("ADLEZBGA" in Minish Cap's).
	u8 data[8];
	for (int b = 0; b < 8; b++)
		data[b] = (u8)extractBits(bits, 2 + addrBits + (u32)b * 8, 8);

	s_eepromHavePending = false;
	s_eepromReady = nds_timer + 2 * EEPROM_WRITE_CYCLES;   // (nds_timer stands still during a DMA)
	u8* dst = &s_eeprom[record * 8];
	if (memcmp(dst, data, 8) != 0)
	{
		memcpy(dst, data, 8);
		changed();
	}
}

void gbaEepromCommandRead(u16* outBits, u32 count)
{
	if (!s_eepromHavePending)   // nothing asked for: the chip says whether it is ready
	{
		for (u32 i = 0; i < count; i++) outBits[i] = gbaEepromStatus();
		return;
	}
	const u8* src = &s_eeprom[s_eepromPendingAddr * 8];

	for (u32 i = 0; i < count; i++)
	{
		if (i < 4) { outBits[i] = 0; continue; }   // dummy bits
		u32 dataBit = i - 4;                        // 0..63, MSB-first
		u8 byte = src[dataBit >> 3];
		outBits[i] = (byte >> (7 - (dataBit & 7))) & 1;
	}
	if (count >= 68) s_eepromHavePending = false;
}

// GBA savestate support. See gba_backup.h's comment
// for why s_sram/s_eeprom's contents are deliberately excluded.
void gbaBackupSaveState(EMUFILE* os)
{
	write32le(3, os); // version (2: Flash command state, 3: EEPROM write time)
	write32le((u32)s_type, os);
	write32le(s_eepromPendingAddr, os);
	write8le(s_eepromHavePending ? 1 : 0, os);
	write8le(s_dirty ? 1 : 0, os);
	write8le((u8)(s_flashBank >> 16), os);
	write8le(s_flashStep, os);
	write8le(s_flashCmd, os);
	write8le(s_flashId ? 1 : 0, os);
	write32le(nds_timer < s_eepromReady ? (u32)(s_eepromReady - nds_timer) : 0, os);
}

bool gbaBackupLoadState(EMUFILE* is, int size)
{
	u32 version;
	if (!read32le(&version, is)) return false;
	if (version < 1 || version > 3) return false;

	u32 v; u8 b;
	if (!read32le(&v, is)) return false;   // the type: the loaded ROM's own stands (states from before Flash support say NONE)
	if (!read32le(&s_eepromPendingAddr, is)) return false;
	if (!read8le(&b, is)) return false; s_eepromHavePending = b != 0;
	if (!read8le(&b, is)) return false; if (b) s_dirty = true;   // (a save made since then still has to reach the card)
	gbaBackupReset();
	if (version >= 2)
	{
		if (!read8le(&b, is)) return false; s_flashBank = ((u32)(b & 1) << 16) & (s_flashSize ? s_flashSize - 1 : 0);
		if (!read8le(&s_flashStep, is)) return false;
		if (!read8le(&s_flashCmd, is)) return false;
		if (!read8le(&b, is)) return false; s_flashId = b != 0;
	}
	if (version >= 3)
	{
		if (!read32le(&v, is)) return false;
		s_eepromReady = nds_timer + v;   // (chunk with nds_timer: before this one)
	}
	return true;
}
