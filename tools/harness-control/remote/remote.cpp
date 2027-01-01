// Remote control of DiiS's menus, for a TEST COPY of the source (patch.py): button presses in, screen pictures out.
#define DIIS_HARNESS
#include <gccore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "harness/harness_net.h"

static u32 s_press;
static int s_frames;
static char s_shot[48];

extern "C" void remoteInit()   // (declared inside main(), which has C linkage)
{
	if (harness_net_init()) harness_net_log("remote: up");
}

static void sum(const char *path)
{
	static u8 buf[32768];
	FILE *f = fopen(path, "rb");
	u32 n = 0, crc = crc32(0, NULL, 0);
	for (size_t r; f && (r = fread(buf, 1, sizeof(buf), f)) > 0; n += r) crc = crc32(crc, buf, r);
	if (f) fclose(f);
	char line[300];
	snprintf(line, sizeof(line), "sum %s bytes=%u crc=%08x", path, (unsigned)n, (unsigned)crc);
	harness_net_log(line);
}

// Each frame of a menu: takes the PC's commands and returns the buttons held (GuiBtn bits) with the remote ones.
u32 remoteButtons(u32 held)
{
	u8 type;
	char b[256];
	const u32 n = harness_net_recv(&type, b, sizeof(b) - 1);
	if (n && type == HARNESS_PKT_CTRL) {
		b[n < sizeof(b) - 1 ? n : sizeof(b) - 1] = 0;
		if (!strncmp(b, "press ", 6)) { s_press = strtoul(b + 6, NULL, 0); s_frames = 6; harness_net_log(b); }
		else if (!strncmp(b, "shot ", 5)) snprintf(s_shot, sizeof(s_shot), "%s", b + 5);
		else if (!strncmp(b, "sum ", 4)) sum(b + 4);
	}
	if (s_frames > 0) { s_frames--; held |= s_press; }
	return held;
}

// Each frame shown: the picture, when one was asked for.
void remoteShown(const void *xfb, int w, int h)
{
	if (!s_shot[0]) return;
	const u32 bytes = w * h * 2;
	char line[96];
	snprintf(line, sizeof(line), "shot %s %d %d", s_shot, w, h);
	s_shot[0] = 0;
	harness_net_send(HARNESS_PKT_CTRL, line, strlen(line));
	const u8 *p = (const u8 *)xfb;
	for (u32 at = 0; at < bytes; at += 4000) harness_net_send(8, p + at, bytes - at < 4000 ? bytes - at : 4000);
}
