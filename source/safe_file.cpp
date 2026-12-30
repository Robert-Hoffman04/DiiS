/****************************************************************************
 * DiiS - safe_file.cpp   (see safe_file.h; tested by tools/save-test)
 ***************************************************************************/
#pragma GCC optimize ("Os")
#include "safe_file.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#ifdef SAFE_FILE_TEST
#include "safe_file_test.h"   // the calls go to libfat on a disk image
#elif defined(GEKKO)
#include <fat.h>
#endif

// Everything written so far goes to the card, except the directory entry of a file that is still open.
static bool flushCard(const char *path)
{
#if defined(GEKKO) || defined(SAFE_FILE_TEST)
	return FAT_setAttr(path, ATTR_ARCHIVE) == 0;
#else
	return true;
#endif
}

static unsigned fileSize(const char *path, struct stat *out = 0)
{
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
	if (out) *out = st;
	return st.st_size;
}

static unsigned total(const SafePart *part, int n)
{
	unsigned len = 0;
	for (int i = 0; i < n; i++) len += part[i].len;
	return len;
}

// Writes a piece (fd >= 0) or adds it to a checksum.
static bool part1(const SafePart &s, int fd, unsigned *crc)
{
	unsigned char ff[512];
	const unsigned max = s.p ? s.len : sizeof(ff);
	if (!s.p) memset(ff, 0xFF, sizeof(ff));
	for (unsigned left = s.len; left; ) {
		const unsigned k = left < max ? left : max;
		const unsigned char *p = s.p ? (const unsigned char *)s.p : ff;
		if (fd < 0) *crc = crc32(*crc, p, k);
		else if (write(fd, p, k) != (ssize_t)k) return false;
		left -= k;
	}
	return true;
}
static bool writePart(int fd, const SafePart &s) { return part1(s, fd, 0); }

// Opens `path` for a new content of `len` bytes. In place if it may be and the size stays: a cut can then leave a
// mixture. Else the file is emptied, on the card too: after open() the directory's sector is the one touched last and
// libfat flushes it before the FAT's, so the entry never points at freed clusters. (fsync(): flushCard() looks up the
// path, which pushes the FAT out of the cache first.)
static int openPut(const char *path, unsigned len, bool &inPlace)
{
	const unsigned old = fileSize(path);
	inPlace = inPlace && old && old == len;
	const int fd = open(path, inPlace ? O_WRONLY : O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0 && old && !inPlace) fsync(fd);
	return fd;
}

static bool closePut(const char *path, int fd, bool inPlace, bool ok)
{
	if (!inPlace) {
		ok = ok && flushCard(path);
		if (!ok && ftruncate(fd, 0) != 0) {}   // stays empty: a part must not look like a file
	}
	return close(fd) == 0 && ok;
}

static bool put(const char *path, const SafePart *part, int n, bool inPlace)
{
	const int fd = openPut(path, total(part, n), inPlace);
	if (fd < 0) return false;
	bool ok = true;
	for (int i = 0; ok && i < n; i++) ok = writePart(fd, part[i]);
	return closePut(path, fd, inPlace, ok);
}

// Copying in pieces: `from` over `to` (NULL: only the checksum).
static bool copyStart(SafeCopy &c, const char *from, const char *to, bool inPlace)
{
	c.size = c.left = fileSize(from);
	c.crc = crc32(0, 0, 0);
	c.inPlace = inPlace;
	c.out = -1;
	c.in = c.size ? open(from, O_RDONLY) : -1;
	if (c.in < 0) return false;
	if (to) c.out = openPut(to, c.size, c.inPlace);
	if (!to || c.out >= 0) return true;
	close(c.in);
	c.in = -1;
	return false;
}

// Up to `max` more bytes. True: ended, ok says how.
#define COPY_BUF (32 * 1024)
static bool copyStep(SafeCopy &c, const char *to, unsigned max, bool &ok)
{
	unsigned char *buf = (unsigned char *)malloc(COPY_BUF);
	ok = buf != 0;
	while (ok && c.left && max) {
		unsigned k = c.left < COPY_BUF ? c.left : COPY_BUF;
		if (k > max) k = max;
		ok = read(c.in, buf, k) == (ssize_t)k;
		if (!ok) break;
		c.crc = crc32(c.crc, buf, k);
		if (c.out >= 0) ok = write(c.out, buf, k) == (ssize_t)k;
		c.left -= k;
		max -= k;
	}
	free(buf);
	if (ok && c.left) return false;
	if (c.out >= 0) ok = closePut(to, c.out, c.inPlace, ok);
	close(c.in);
	c.in = c.out = -1;
	return true;
}

static bool copy(const char *from, const char *to, bool inPlace, unsigned &size, unsigned &crc)
{
	SafeCopy c;
	bool ok = copyStart(c, from, to, inPlace);
	if (ok) copyStep(c, to, ~0u, ok);
	size = c.size;
	crc = c.crc;
	return ok;
}

bool sfCopy(const char *from, const char *to)
{
	unsigned size, crc;
	return copy(from, to, false, size, crc);
}

bool sfRemove(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0) return true;
	bool inPlace = false;
	const int fd = st.st_size ? openPut(path, 0, inPlace) : -1;   // emptied first: unlink() frees the clusters before the name is gone
	if (fd >= 0) close(fd);
	return unlink(path) == 0;
}

bool sfStat(const char *path, struct stat *st)
{
	if (stat(path, st) == 0 && (st->st_size || !S_ISREG(st->st_mode))) return S_ISREG(st->st_mode);
	const std::string tmp = std::string(path) + ".tmp";
	if (!sfCopy(tmp.c_str(), path)) return false;
	sfRemove(tmp.c_str());
	return fileSize(path, st) != 0;
}

bool sfReplace(const char *path, const void *data, unsigned len)
{
	const SafePart part = { data, len };
	const std::string tmp = std::string(path) + ".tmp";
	struct stat st;
	// Never in place: that a file is empty or complete is what sfStat() goes by.
	if (sfStat(path, &st) && !put(tmp.c_str(), &part, 1, false)) { sfRemove(tmp.c_str()); return false; }
	if (!put(path, &part, 1, false)) { sfStat(path, &st); return false; }
	sfRemove(tmp.c_str());
	return true;
}

//---------------------------------------------------------------------------
// SafeSave
//---------------------------------------------------------------------------
#define JOURNAL_MAGIC 0x44695331   // "DiS1"

static unsigned checkOf(const void *p, size_t n) { return crc32(0, (const unsigned char *)p, n); }

bool SafeSave::journal(bool writing)
{
	j.magic = JOURNAL_MAGIC;
	j.writing = writing;
	j.check = checkOf(&j, offsetof(Journal, check));
	const SafePart part = { &j, sizeof(j) };
	return put(chk.c_str(), &part, 1, true);
}

// (as after a cut: only the backup is incomplete)
void SafeSave::dropBackup()
{
	if (cp.in >= 0) close(cp.in);
	if (cp.out >= 0) close(cp.out);
	cp.in = cp.out = -1;
}

void SafeSave::end()
{
	dropBackup();
	std::string().swap(path);
	std::string().swap(bak);
	std::string().swap(chk);
	phase = 0;
	good = backed = noBackup = false;
}

// Where the last complete version is: 1 the save itself, 2 its backup (of this size and checksum), 0 nowhere. Only reads.
int SafeSave::look(bool &known, unsigned &size, unsigned &crc)
{
	const int fd = open(chk.c_str(), O_RDONLY);
	known = false;
	if (fd >= 0) {
		known = read(fd, &j, sizeof(j)) == (ssize_t)sizeof(j) && j.magic == JOURNAL_MAGIC && j.check == checkOf(&j, offsetof(Journal, check));
		close(fd);
	}
	if (!known) memset(&j, 0, sizeof(j));

	struct stat st;
	size = fileSize(path.c_str(), &st);
	bool ok = size && !j.writing;
	if (size && j.writing) {
		ok = copy(path.c_str(), 0, false, size, crc) && size == j.size && crc == j.crc;
		// Neither the old nor our time of writing: the user put another save there since.
		const unsigned t = st.st_mtime;
		if (!ok && t != j.oldTime && (t + 2 < j.startTime || t > j.startTime + 60)) ok = true;
	}
	if (ok) return 1;
	// (no .chk: the power went between the first backup and it)
	return copy(bak.c_str(), 0, false, size, crc) && (!known || (size == j.bakSize && crc == j.bakCrc)) ? 2 : 0;
}

bool SafeSave::begin(const char *name)
{
	setNames(name);
	phase = 0;
	backed = noBackup = false;
	dropBackup();
	bool known;
	unsigned size, crc;
	const int where = look(known, size, crc);
	good = where == 1;
	if (good) {
		if (j.writing) journal(false);
		return true;
	}
	if (!where) return false;

	printf("Save file incomplete, taking the backup\n");
	backed = true;
	if (known) {   // this writes it too
		struct stat st;
		j.size = size;
		j.crc = crc;
		j.oldTime = fileSize(path.c_str(), &st) ? st.st_mtime : 0;
		j.startTime = time(NULL);
		journal(true);
	}
	good = copy(bak.c_str(), path.c_str(), known, size, crc);
	if (good && known) journal(false);
	return good;
}

bool SafeSave::copyTo(const char *from, const char *to)
{
	SafeSave s;
	bool known;
	unsigned size, crc;
	s.setNames(from);
	const int where = s.look(known, size, crc);
	if (!where) return false;
	const std::string src = where == 1 ? s.path : s.bak;
	s.setNames(to);
	// The .chk goes first: the save is what says that it is all there. (It tells an old GBA EEPROM save of DiiS from another emulator's.)
	if (!known || where == 2) sfRemove(s.chk.c_str());
	else if (!s.journal(false)) return false;
	return sfCopy(src.c_str(), to);
}

bool SafeSave::wrote(const void *data, unsigned len) const
{
	return j.magic == JOURNAL_MAGIC && len && j.size == len && j.crc == checkOf(data, len);
}

bool SafeSave::backup()
{
	if (!good || backed || noBackup || phase) return true;
	bool ok = cp.in >= 0 || copyStart(cp, path.c_str(), bak.c_str(), true);
	if (ok && !copyStep(cp, bak.c_str(), 64 * 1024, ok)) return false;
	if (ok) {
		j.bakSize = cp.size;
		j.bakCrc = cp.crc;
		ok = journal(false);
	}
	backed = ok;
	noBackup = !ok;
	return true;
}

bool SafeSave::step(const SafePart *part, int n, bool &ok)
{
	ok = true;
	if (phase == 2) {   // complete: the backup is the version before it now
		journal(false);
		phase = 0;
		return false;
	}
	if (!backup()) return false;
	unsigned crc = crc32(0, 0, 0);
	for (int i = 0; i < n; i++) part1(part[i], -1, &crc);
	const unsigned size = total(part, n), now = time(NULL);
	// Without a backup (the first save: the file appears complete; or no room for one) there is nothing to go back to.
	if (backed && (phase == 0 || j.size != size || j.crc != crc || now - j.startTime > 10)) {
		struct stat st;
		j.size = size;
		j.crc = crc;
		j.oldTime = fileSize(path.c_str(), &st) ? st.st_mtime : 0;
		j.startTime = now;
		if (!journal(true)) { phase = 0; ok = false; return true; }
		if (phase == 0) { phase = 1; return false; }
	}
	good = false;
	ok = good = put(path.c_str(), part, n, backed);
	phase = good && backed ? 2 : 0;
	if (good) backed = noBackup = false;
	return true;
}

bool SafeSave::writeAll(const SafePart *part, int n)
{
	bool ok, dummy;
	while (!step(part, n, ok)) ;
	if (phase) step(part, n, dummy);
	return ok;
}
