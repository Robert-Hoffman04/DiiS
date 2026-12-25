/****************************************************************************
 * DiiS - lib_cheats.h
 *
 * The cheats there are for a DS game, and which of them are on. Two sources,
 * each looked for on the start device, then sd:, then usb: (the first file
 * that has something for the game is taken):
 *
 *   DiiS/games/<id> <title>/cheats.txt       written by the user:
 *       [Folder]            until the next [..]; "[Folder] one": only one of its cheats at a time; [] ends it
 *       Name of the cheat
 *       Note: what it does
 *       94000130 FCFF0000   Action Replay code lines
 *       # a comment
 *   DiiS/usrcheat.dat, _nds/TWiLightMenu/extras/usrcheat.dat, _nds/usrcheat.dat
 *       the flash carts' database ("R4 CheatCode"); by game code and CRC32 of the ROM's first 512 bytes.
 *       Only the index and this game's part are read.
 *
 * What is on: cheats_on.txt in the game's folder, one line per cheat (id, name). No file: nothing is on.
 * Plain stdio: tools/cheat-test runs it on the PC.
 ***************************************************************************/
#ifndef DIIS_LIB_CHEATS_H
#define DIIS_LIB_CHEATS_H

#include <stdint.h>
#include <string>
#include <vector>
#include "lib_rom.h"

enum {
	CHEAT_FOLDER = 1,
	CHEAT_IN_FOLDER = 2,             // of the last folder before it
	CHEAT_ONE = 4,                   // folder: only one of its cheats can be on
	CHEAT_ON = 8,
	CHEAT_BAD = 16                   // cannot be switched on: no code, a broken one, or one DiiS cannot run
};

struct LibCheat {
	uint32_t name, note;             // offsets into the text
	uint32_t code, lines;            // offset of the code (little-endian words, two per line)
	uint32_t id;                     // from the folder's and the cheat's name
	uint16_t badLine;                // cheats.txt: the line that is no code
	uint8_t flags;
};

class LibCheats {
public:
	std::vector<LibCheat> items;     // in the lists' order, a folder in front of its cheats
	std::string gameId;              // "ABCD 0123CDEF", what usrcheat.dat has to hold
	bool sawDat, otherVersion;       // a usrcheat.dat was found; it only has the game with another CRC32

	LibCheats();
	~LibCheats();
	// dir: the game's folder with trailing '/', or "" if it has none yet.
	void load(const LibRomInfo &info, const char *rom, const char *dir);
	bool loadText(const char *file);
	bool loadDat(const char *file, const uint8_t gameCode[4], uint32_t crc);

	const char *name(int i) const { return text(items[i].name); }
	const char *note(int i) const { return text(items[i].note); }
	void code(int i, std::vector<uint32_t> &words) const;

	bool on(int i) const { return items[i].flags & CHEAT_ON; }
	bool set(int i, bool on);        // false: it is a folder or CHEAT_BAD
	void allOff();
	int countOn() const;
	int countOn(int folder) const;
	bool save(const char *dir) const;       // cheats_on.txt
	static int countKept(const char *dir);  // how many it holds, without reading the lists

private:
	uint8_t *raw;                    // every text and code
	uint32_t rawLen;

	LibCheats(const LibCheats &);
	void operator=(const LibCheats &);
	const char *text(uint32_t o) const { return (const char *)raw + o; }
	uint8_t *grow(uint32_t n);
	void finish();
	void readKept(const char *dir);
};

#endif // DIIS_LIB_CHEATS_H
