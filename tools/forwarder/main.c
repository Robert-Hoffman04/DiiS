/****************************************************************************
 * DiiS - per-game forwarder
 *
 * Starts sd:/apps/DiiS/boot.dol (else the one on usb:) with one game as its argument (source/library/lib_args.h).
 * The game's path is in fwd_cfg, which make_forwarder.py fills in: one build serves every game.
 ***************************************************************************/
#include <gccore.h>
#include <fat.h>
#include <sdcard/wiisd_io.h>
#include <ogc/usbstorage.h>
#include <ogc/machine/processor.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DIIS_PATH  "/apps/DiiS/boot.dol"
#define PATH_MAX_  512

// MEM2, clear of everything a DOL loads to (MEM1): the file, the booter and the argument strings.
#define DOL_ADDR    ((u8 *)0x92000000)
#define DOL_MAX     (15 * 1024 * 1024)
#define BOOTER_ADDR ((u8 *)0x93000000)
#define ARGS_ADDR   ((char *)0x93200000)

// "DIISFWD1", then the game's full path ("sd:/..." or "usb:/..."), NUL-terminated. "": DiiS opens its library.
volatile char fwd_cfg[8 + PATH_MAX_] __attribute__((used)) = "DIISFWD1";

extern u8 booter[], booter_end[];

typedef struct { u32 offset[18], address[18], size[18], bss, bssSize, entry; } DolHeader;

static void fail(const char *msg)
{
	GXRModeObj *rmode = VIDEO_GetPreferredMode(NULL);
	void *xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
	CON_Init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight, rmode->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(rmode);
	VIDEO_SetNextFramebuffer(xfb);
	VIDEO_SetBlack(FALSE);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	printf("\n\n\n    DiiS forwarder\n\n%s\n\n    Closing in 15 seconds.\n", msg);
	sleep(15);
	exit(0);
}

// Where in the file the word that is loaded to `address` is; NULL if no section holds it.
static u8 *in_image(const DolHeader *h, u32 address, u32 len)
{
	for (int i = 0; i < 18; i++)
		if (address >= h->address[i] && address + len <= h->address[i] + h->size[i])
			return DOL_ADDR + h->offset[i] + (address - h->address[i]);
	return NULL;
}

static bool load(const char *path, u32 *size)
{
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	*size = fread(DOL_ADDR, 1, DOL_MAX, f);
	const bool ok = !ferror(f) && feof(f);
	fclose(f);
	if (!ok) fail("    Could not read DiiS's boot.dol.");
	return true;
}

int main(void)
{
	VIDEO_Init();
	VIDEO_SetBlack(TRUE);
	VIDEO_Flush();
	VIDEO_WaitVSync();

	const char *dol = "sd:" DIIS_PATH;
	u32 size = 0;
	bool usb = false;
	if (!fatMountSimple("sd", &__io_wiisd) || !load(dol, &size)) {
		dol = "usb:" DIIS_PATH;
		for (int i = 0; i < 11 && !(usb = fatMountSimple("usb", &__io_usbstorage)); i++)
			sleep(1);
		if (!usb || !load(dol, &size))
			fail("    DiiS is not installed. This needs\n\n      sd:" DIIS_PATH "\n      (or usb:" DIIS_PATH ")");
	}

	const DolHeader *h = (const DolHeader *)DOL_ADDR;
	bool bad = size < 0x100;
	for (int i = 0; !bad && i < 18; i++)
		if (h->size[i])
			bad = h->offset[i] > size || h->size[i] > size - h->offset[i]
			      || h->address[i] < 0x80003400 || h->address[i] >= 0x81800000 || h->size[i] > 0x81800000 - h->address[i];
	// libogc's argument slot: "_arg" after the first instruction, then struct __argv.
	u8 *const magic = bad ? NULL : in_image(h, h->entry + 4, 4 + sizeof(struct __argv));
	if (!magic || *(u32 *)magic != ARGV_MAGIC)
		fail("    DiiS's boot.dol is damaged. Install DiiS again.");

	char game[PATH_MAX_];
	for (int i = 0; i < PATH_MAX_; i++) game[i] = fwd_cfg[8 + i];
	game[PATH_MAX_ - 1] = 0;

	// argv[0], then the game; strings end to end, and one more NUL.
	int len = strlen(dol) + 1;
	memcpy(ARGS_ADDR, dol, len);
	if (game[0]) {
		strcpy(ARGS_ADDR + len, game);
		len += strlen(game) + 1;
	}
	ARGS_ADDR[len++] = 0;
	DCFlushRange(ARGS_ADDR, len);

	struct __argv args;
	memset(&args, 0, sizeof args);
	args.argvMagic = ARGV_MAGIC;
	args.commandLine = ARGS_ADDR;
	args.length = len;
	memcpy(magic + 4, &args, sizeof args);

	DCFlushRange(DOL_ADDR, size);
	memcpy(BOOTER_ADDR, booter, booter_end - booter);
	DCFlushRange(BOOTER_ADDR, booter_end - booter);
	ICInvalidateRange(BOOTER_ADDR, booter_end - booter);

	fatUnmount("sd:");
	__io_wiisd.shutdown();
	if (usb) {
		fatUnmount("usb:");
		__io_usbstorage.shutdown();
	}
	SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
	IRQ_Disable();
	((void (*)(const u8 *))BOOTER_ADDR)(DOL_ADDR);
	return 0;
}
