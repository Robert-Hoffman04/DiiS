/*
    probe - the smallest thing that proves the link to wii_control.py: sends a hello,
    answers "ping", and leaves (to the Homebrew Channel) on "quit", HOME or after 60 s.
*/
#include <gccore.h>
#include <wiiuse/wpad.h>
#include <fat.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include "harness_net.h"
#include "harness_wire.h"

int main()
{
	VIDEO_Init(); WPAD_Init();
	GXRModeObj *m = VIDEO_GetPreferredMode(NULL);
	void *fb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(m));
	console_init(fb, 20, 20, m->fbWidth, m->xfbHeight, m->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(m); VIDEO_SetNextFramebuffer(fb); VIDEO_SetBlack(FALSE); VIDEO_Flush(); VIDEO_WaitVSync();
	printf("\n\nDiiS link probe\n");
	fatInitDefault();
	const bool ok = harness_net_init();
	if (ok) harness_net_log("probe: hello");
	else printf("no link: see sd:/harness_net.txt\n");
	for (int frame = 0; frame < 60 * 60; ++frame) {
		u8 type; char buf[64];
		const u32 n = harness_net_recv(&type, buf, sizeof(buf) - 1);
		if (n && type == HARNESS_PKT_CTRL) {
			buf[n < sizeof(buf) - 1 ? n : sizeof(buf) - 1] = 0;
			if (!strncmp(buf, "ping", 4)) harness_net_log("probe: pong");
			if (!strncmp(buf, "quit", 4)) { harness_net_log("probe: leaving"); break; }
		}
		WPAD_ScanPads();
		if (WPAD_ButtonsDown(0) & WPAD_BUTTON_HOME) break;
		VIDEO_WaitVSync();
	}
	harness_net_close();
	exit(0);
}
