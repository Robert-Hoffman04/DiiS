// Test tool, not part of DiiS: the Wii's end of wii.py. It is started through the Homebrew Channel (wiiload) with the PC's
// address and port as arguments, connects back and does what the PC says to the SD card, until "END". HOME or START ends it too.
//
// PC -> Wii, one line each; the Wii's answer ends with "OK ...", "ERR <why>" (FILE: also "HAVE"):
//   FILE <bytes> <crc32 hex> <path>   "HAVE" (same file there already), or "SEND" and then the bytes come
//   SAVES <code>                      the game's save folders, the installed DiiS and config.ini
//   GET <path>                        a file, or a folder with all in it
//   LS <path>                         "E d|f <bytes> <name>" per entry
//   RM <path>                         a file or an empty folder
//   MV <from><tab><to>    MKDIR <path>    DF
// A file for the PC is "KEEP <bytes> <name>" and the bytes.
// A DS ROM that replaces one with another header CRC takes the DiiS save folder along (sd:/DiiS/games/<code-crc name>);
// what it replaces has its saves sent to the PC first, as for SAVES.
#include <gccore.h>
#include <network.h>
#include <wiiuse/wpad.h>
#include <fat.h>
#include <ogc/lwp_watchdog.h>
#include <dirent.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <zlib.h>
#include <string>

#ifndef PC_HOST
#define PC_HOST "127.0.0.1"
#endif

// The network fills these while the card takes them, so neither waits for the other.
enum { SLOTS = 24, SLOT = 128 * 1024 };
static u8 *s_buf[SLOTS];
static u32 s_len[SLOTS];
static volatile u32 s_in, s_out;        // slots filled / written
static volatile bool s_fail, s_stop;
static FILE *s_file;
static sem_t s_full, s_free;

static void *writer(void *)
{
	for (;;) {
		LWP_SemWait(s_full);
		const u32 i = s_out % SLOTS;
		if (!s_len[i]) break;
		if (!s_fail && fwrite(s_buf[i], 1, s_len[i], s_file) != s_len[i]) s_fail = true;
		s_out = s_out + 1;
		LWP_SemPost(s_free);
	}
	return NULL;
}

static bool sendLine(s32 s, const std::string &l)
{
	const std::string t = l + "\n";
	return net_write(s, t.data(), t.size()) == (s32)t.size();
}
static bool readLine(s32 s, std::string &l)
{
	char c;
	l.clear();
	while (net_read(s, &c, 1) == 1) {
		if (c == '\n') return true;
		l += c;
	}
	return false;
}

static bool fileCrc(const char *path, u32 bytes, u32 &crc)
{
	struct stat st;
	if (stat(path, &st) || (u32)st.st_size != bytes) return false;
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	printf("  comparing with the file on the card...\n");
	crc = 0;
	for (size_t n; (n = fread(s_buf[0], 1, SLOT, f)) > 0; ) crc = crc32(crc, s_buf[0], n);
	fclose(f);
	return true;
}

// "CODE-CRCC" of a DS ROM, as the save folders are named; empty: not one.
static std::string dsId(const char *path)
{
	const char *ext = strrchr(path, '.');
	u8 h[0x160];
	FILE *f = ext && !strcasecmp(ext, ".nds") ? fopen(path, "rb") : NULL;
	if (!f) return "";
	const bool ok = fread(h, 1, sizeof(h), f) == sizeof(h);
	fclose(f);
	if (!ok) return "";
	char id[16];
	snprintf(id, sizeof(id), "%.4s-%04X", (const char *)h + 12, h[0x15E] | h[0x15F] << 8);
	return id;
}

static bool sendFile(s32 s, const std::string &path, const std::string &as)
{
	struct stat st;
	if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode)) return false;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return false;
	char head[32];
	snprintf(head, sizeof(head), "KEEP %u ", (unsigned)st.st_size);
	bool ok = sendLine(s, head + as);
	for (u32 left = st.st_size; ok && left; ) {
		const u32 n = left < 16384 ? left : 16384;
		if (fread(s_buf[0], 1, n, f) != n) memset(s_buf[0], 0, n), s_fail = true;   // (the count stays right)
		for (u32 at = 0; ok && at < n; ) {
			const s32 w = net_write(s, s_buf[0] + at, n - at);
			if (w <= 0) ok = false;
			else at += w;
		}
		left -= n;
	}
	fclose(f);
	return ok;
}

// The save folders of one game (its 4-letter code), and the DiiS that wrote them.
static void backUp(s32 s, const std::string &code)
{
	printf("  copying your saves to the PC...\n");
	DIR *d = opendir("sd:/DiiS/games");
	while (d) {
		dirent *e = readdir(d);
		if (!e) break;
		if (strncasecmp(e->d_name, code.c_str(), 4) || e->d_name[4] != '-') continue;
		const std::string name = e->d_name, dir = "sd:/DiiS/games/" + name;
		if (DIR *in = opendir(dir.c_str())) {
			while (dirent *g = readdir(in))
				if (g->d_name[0] != '.') sendFile(s, dir + "/" + g->d_name, name + "/" + g->d_name);
			closedir(in);
		}
	}
	if (d) closedir(d);
	sendFile(s, "sd:/apps/DiiS/boot.dol", "boot.dol");
	sendFile(s, "sd:/DiiS/config.ini", "config.ini");
}

static std::string moveSaves(const std::string &from, const std::string &to)
{
	if (from.empty() || to.empty() || from == to || from.substr(0, 4) != to.substr(0, 4)) return "";
	DIR *d = opendir("sd:/DiiS/games");
	if (!d) return "";
	std::string old, rest;
	bool taken = false;
	while (dirent *e = readdir(d)) {
		if (!strncasecmp(e->d_name, from.c_str(), from.size())) { old = e->d_name; rest = old.substr(from.size()); }
		if (!strncasecmp(e->d_name, to.c_str(), to.size())) taken = true;
	}
	closedir(d);
	if (old.empty()) return "";
	if (taken) return "saves NOT moved: a folder for " + to + " is there";
	if (rename(("sd:/DiiS/games/" + old).c_str(), ("sd:/DiiS/games/" + to + rest).c_str())) return "saves NOT moved: rename failed";
	return "saves moved from " + from + " to " + to;
}

static std::string receive(s32 s, const std::string &path, u32 bytes, u32 want)
{
	struct statvfs v;
	if (!statvfs("sd:/", &v) && (u64)v.f_bfree * v.f_frsize < (u64)bytes + (16u << 20)) { sendLine(s, "ERR no room on the card"); return ""; }
	for (size_t p = path.find('/', 4); p != std::string::npos; p = path.find('/', p + 1)) mkdir(path.substr(0, p).c_str(), 0777);
	const std::string part = path + ".part";
	s_file = fopen(part.c_str(), "wb");
	if (!s_file) { sendLine(s, "ERR cannot write " + part); return ""; }
	setvbuf(s_file, NULL, _IONBF, 0);
	s_in = 0;
	s_out = 0;
	s_fail = false;
	LWP_SemInit(&s_full, 0, SLOTS);
	LWP_SemInit(&s_free, SLOTS, SLOTS);
	lwp_t th;
	LWP_CreateThread(&th, writer, NULL, NULL, 32 * 1024, 70);
	sendLine(s, "SEND");
	u32 got = 0, crc = 0, shown = 0;
	const u64 t0 = gettime();
	bool lost = false;
	while (got < bytes && !lost && !s_fail && !s_stop) {
		LWP_SemWait(s_free);
		const u32 i = s_in % SLOTS;
		u32 n = 0;
		const u32 want_n = bytes - got < SLOT ? bytes - got : (u32)SLOT;
		while (n < want_n) {
			const s32 r = net_read(s, s_buf[i] + n, want_n - n < 32768 ? want_n - n : 32768);
			if (r <= 0) { lost = true; break; }
			n += r;
		}
		crc = crc32(crc, s_buf[i], n);
		got += n;
		s_len[i] = n;
		if (n) { s_in = s_in + 1; LWP_SemPost(s_full); }
		else LWP_SemPost(s_free);
		if (got - shown >= (1u << 20) || got == bytes) {
			const u32 ms = ticks_to_millisecs(gettime() - t0);
			printf("\r  %u / %u MB   %u KB/s   ", got >> 20, bytes >> 20, (unsigned)(ms ? (u64)got * 1000 / 1024 / ms : 0));
			shown = got;
		}
	}
	LWP_SemWait(s_free);
	s_len[s_in % SLOTS] = 0;              // the end
	LWP_SemPost(s_full);
	LWP_JoinThread(th, NULL);
	LWP_SemDestroy(s_full);
	LWP_SemDestroy(s_free);
	const u32 ms = ticks_to_millisecs(gettime() - t0);
	const bool closed = !fclose(s_file);
	printf("\n");
	const char *why = s_stop ? "stopped on the Wii" : lost ? "connection lost" : s_fail || !closed ? "card write failed" : crc != want ? "checksum differs" : NULL;
	if (why) {
		remove(part.c_str());
		sendLine(s, std::string("ERR ") + why);
		return "";
	}
	const std::string before = dsId(path.c_str());
	remove(path.c_str());
	if (rename(part.c_str(), path.c_str())) { sendLine(s, "ERR rename failed"); return ""; }
	const std::string moved = moveSaves(before, dsId(path.c_str()));
	char note[64];
	snprintf(note, sizeof(note), "%u KB/s", (unsigned)(ms ? (u64)bytes * 1000 / 1024 / ms : 0));
	sendLine(s, std::string("OK ") + note + (moved.empty() ? "" : ", " + moved));
	return moved;
}

// HOME or START: give the Wii back. The flag ends a copy cleanly; a program that still waits for the PC is left anyway.
static void *watch(void *)
{
	for (;;) {
		usleep(50 * 1000);
		PAD_ScanPads();
		WPAD_ScanPads();
		if ((PAD_ButtonsDown(0) & PAD_BUTTON_START) || (WPAD_ButtonsDown(0) & (WPAD_BUTTON_HOME | WPAD_CLASSIC_BUTTON_HOME))) break;
	}
	printf("\n  stopping...\n");
	s_stop = true;
	sleep(3);
	exit(0);
}

// A folder with all in it, or one file, under the name `as`.
static void sendTree(s32 s, const std::string &path, const std::string &as, int depth)
{
	DIR *d = depth < 8 ? opendir(path.c_str()) : NULL;
	if (!d) { sendFile(s, path, as); return; }
	while (dirent *e = readdir(d))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
			sendTree(s, path + (path[path.size() - 1] == '/' ? "" : "/") + e->d_name, as + "/" + e->d_name, depth + 1);
	closedir(d);
}

// One command; false: the last.
static bool command(s32 s, const std::string &l)
{
	const size_t sp = l.find(' ');
	const std::string op = l.substr(0, sp), arg = sp == std::string::npos ? "" : l.substr(sp + 1);
	struct stat st;
	if (op == "FILE") {
		unsigned bytes = 0, want = 0;
		int at = 0;
		if (sscanf(arg.c_str(), "%u %x %n", &bytes, &want, &at) < 2 || !at) return false;
		const std::string path = arg.substr(at);
		printf("  %s\n", path.c_str());
		u32 have;
		if (fileCrc(path.c_str(), bytes, have) && have == want) {
			printf("  already there\n\n");
			sendLine(s, "HAVE");
			return true;
		}
		const std::string old = dsId(path.c_str());
		if (!old.empty()) backUp(s, old.substr(0, 4));
		const std::string moved = receive(s, path, bytes, want);
		printf("  %s\n\n", moved.c_str());
		return true;
	}
	if (op == "END") return false;
	printf("  %s\n", l.c_str());
	if (op == "SAVES") {
		backUp(s, arg);
		sendLine(s, "OK");
	} else if (op == "GET") {
		if (stat(arg.c_str(), &st) && arg != "sd:/") { sendLine(s, "ERR not there"); return true; }
		const size_t end = arg.find_last_not_of('/'), at = arg.rfind('/', end);
		sendTree(s, arg, arg.substr(at + 1, end - at), 0);
		sendLine(s, "OK");
	} else if (op == "LS") {
		DIR *d = opendir(arg.c_str());
		if (!d) { sendLine(s, "ERR not a folder"); return true; }
		while (dirent *e = readdir(d)) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
			const std::string p = arg + (arg[arg.size() - 1] == '/' ? "" : "/") + e->d_name;
			if (stat(p.c_str(), &st)) continue;
			char head[32];
			snprintf(head, sizeof(head), "E %c %u ", S_ISDIR(st.st_mode) ? 'd' : 'f', (unsigned)st.st_size);
			sendLine(s, head + std::string(e->d_name));
		}
		closedir(d);
		sendLine(s, "OK");
	} else if (op == "RM") {
		sendLine(s, arg.size() > 4 && !remove(arg.c_str()) ? "OK" : "ERR cannot remove (a folder has to be empty)");
	} else if (op == "MV") {
		const size_t tab = arg.find('\t');
		const bool ok = tab != std::string::npos && stat(arg.substr(tab + 1).c_str(), &st) &&
		                !rename(arg.substr(0, tab).c_str(), arg.substr(tab + 1).c_str());
		sendLine(s, ok ? "OK" : "ERR cannot move (is the target there already?)");
	} else if (op == "MKDIR") {
		sendLine(s, !mkdir(arg.c_str(), 0777) ? "OK" : "ERR cannot make it");
	} else if (op == "DF") {
		struct statvfs v;
		if (statvfs("sd:/", &v)) { sendLine(s, "ERR"); return true; }
		char t[48];
		snprintf(t, sizeof(t), "OK %u MB free", (unsigned)(((u64)v.f_bfree * v.f_frsize) >> 20));
		sendLine(s, t);
	} else sendLine(s, "ERR unknown command (old agent.dol?)");
	return true;
}

int main(int argc, char **argv)
{
	VIDEO_Init();
	PAD_Init();
	WPAD_Init();
	GXRModeObj *vm = VIDEO_GetPreferredMode(NULL);
	void *fb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(vm));
	console_init(fb, 20, 20, vm->fbWidth, vm->xfbHeight, vm->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(vm);
	VIDEO_SetNextFramebuffer(fb);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	printf("\n\n  DiiS remote: the PC has the SD card.  HOME or START: stop\n\n");

	std::string end = "done";
	for (int i = 0; i < SLOTS; i++) if (!(s_buf[i] = (u8 *)memalign(32, SLOT))) end = "out of memory";
	// The PC: send.py's arguments, else the one it was built on.
	const char *host = argc >= 3 ? argv[1] : PC_HOST;
	const int port = argc >= 3 ? atoi(argv[2]) : 4310;
	sockaddr_in a;
	memset(&a, 0, sizeof(a));
	s32 s = -1, err = 0;
	const bool card = fatInitDefault();
	static lwp_t watcher;
	LWP_CreateThread(&watcher, watch, NULL, NULL, 16 * 1024, 60);
	printf("  connecting to %s:%d (%d arguments)...\n\n", host, port, argc);
	// (as source/harness/harness_net.cpp: DHCP takes some seconds, and a connect may need another try)
	bool up = false;
	for (int i = 0; i < 3 && !up; i++) {
		char ip[16] = "", mask[16] = "", gw[16] = "";
		up = net_gethostip() || (err = if_config(ip, mask, gw, true, 20)) >= 0;
	}
	if (!card) end = "no SD card";
	else if (!up) end = "no network";
	else {
		a.sin_family = AF_INET;
		a.sin_port = htons(port);
		a.sin_addr.s_addr = inet_addr(host);
		for (int i = 0; i < 12 && s < 0; i++) {
			s = net_socket(AF_INET, SOCK_STREAM, 0);
			if (s >= 0 && (err = net_connect(s, (sockaddr *)&a, sizeof(a))) < 0) { net_close(s); s = -1; }
			if (s < 0) usleep(500 * 1000);
		}
		if (s < 0) end = "cannot reach the PC";
		else {
			std::string l;
			while (!s_stop && readLine(s, l) && command(s, l)) {}
		}
	}
	if (s >= 0) net_close(s);
	if (end != "done" && card) {
		if (FILE *f = fopen("sd:/wiisend.txt", "a")) {
			fprintf(f, "%s: err=%d host=%s:%d argc=%d\n", end.c_str(), (int)err, host, port, argc);
			fclose(f);
		}
	}
	fatUnmount("sd:");
	printf("  %s - back to the Homebrew Channel\n", end.c_str());
	sleep(end == "done" ? 3 : 10);
#ifdef TEST_WAIT
	printf("  (test copy: waiting to be stopped)\n");
	for (;;) sleep(60);
#endif
	return 0;
}
