/****************************************************************************
 * DiiS - safe_file.h
 *
 * Files that survive a power cut: at every moment one complete version is on
 * the card. FAT has no journal, and libfat (libdvm + FatFs) writes its cached
 * sectors in an order of its own at every flush, so the order is made here:
 *
 * - A new or resized file is written with its directory entry still at 0 bytes
 *   and flushed; closing it then writes the one sector that gives it its size.
 *   After a cut it is empty or complete, and the FAT never disagrees with it.
 * - A file of unchanged size is written in place: the FAT is not touched.
 * - Nothing is renamed: libfat's rename does not replace a file, and it can
 *   remove the old name before the new one is on the card.
 *
 * sfReplace(): settings, savestates. The new version goes to <file>.tmp first.
 * SafeSave: a game's save. The version before it stays in <file>.bak, and
 * <file>.chk says while the save itself is being written.
 ***************************************************************************/
#ifndef SAFE_FILE_H
#define SAFE_FILE_H

#include <string>
#include <sys/stat.h>

// Pieces of a file, so that nobody has to put it together in memory. p = NULL: len bytes of 0xFF.
struct SafePart {
	const void *p;
	unsigned len;
};

bool sfReplace(const char *path, const void *data, unsigned len);
bool sfCopy(const char *from, const char *to);   // `to` is empty or complete, as in sfReplace()
bool sfRemove(const char *path);                 // false: still there
// stat() that counts an empty file as none, after a look for the version a cut in sfReplace() left behind.
bool sfStat(const char *path, struct stat *st);

struct SafeCopy {
	int in, out;
	bool inPlace;
	unsigned size, left, crc;
};

class SafeSave {
public:
	SafeSave() : phase(0), good(false), backed(false), noBackup(false) { cp.in = cp.out = -1; }
	// Before the save is read: puts the last complete version back if the power went while it was written.
	// False: there is none.
	bool begin(const char *path);
	// The game started to save: what is in the file now becomes the backup, 64 KB at a call. True: done, or there is
	// nothing to do. (step() does it if nobody else did.)
	bool backup();
	// One frame's share of writing it. True: this content is in the file (ok = false: the card refused it).
	// Goes on while busy().
	bool step(const SafePart *part, int n, bool &ok);
	bool writeAll(const SafePart *part, int n);   // all of it now
	bool wrote(const void *data, unsigned len) const;   // after begin(): .chk says this is what SafeSave last wrote there
	bool busy() const { return phase != 0; }
	void finish() { bool ok; if (phase == 2) step(0, 0, ok); }   // busy with nothing new to write: the last bit
	// The last complete version of the save `from`, which is only read, as the new file `to` (empty or complete). False: there is none.
	static bool copyTo(const char *from, const char *to);
	void end();   // the game is over (after finish()): closes a backup begun and keeps no memory

private:
	struct Journal {
		unsigned magic, writing;         // writing: the save's own file may be incomplete
		unsigned size, crc;              // what is being written
		unsigned bakSize, bakCrc;
		unsigned oldTime, startTime;     // of the save's file before; of the write
		unsigned fill[119], check;       // one sector
	};
	std::string path, bak, chk;
	Journal j;
	int phase;
	bool good;     // the file is a complete save
	bool backed;   // .bak holds what the file holds, or is the last complete one
	bool noBackup; // no room for one
	SafeCopy cp;   // the backup being made
	void setNames(const char *name) { path = name; bak = path + ".bak"; chk = path + ".chk"; }
	int look(bool &known, unsigned &size, unsigned &crc);
	bool journal(bool writing);
	void dropBackup();
};

#endif
