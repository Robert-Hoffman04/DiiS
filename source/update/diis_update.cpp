// Looks for a newer DiiS release: see diis_update.h.
#include <string.h>
#include <wiiupdate.h>
#include "diis_update.h"
#include "../library/library.h"

#ifndef DIIS_VERSION
#define DIIS_VERSION "0"   // (a build outside the Makefile: no release is older than that, every one is "newer")
#endif

static bool s_started;

void diisUpdateStart(const char *argv0)
{
	if (s_started || !libConfig().checkUpdates) return;
	// Installs next to where DiiS was started from, when that is a path on the SD card or a USB drive (the Homebrew Channel
	// gives sd:/apps/DiiS/boot.dol); from any other loader, or a bare file name, the release's own apps/DiiS/ folder is used.
	const bool onDevice = argv0 && (!strncmp(argv0, "sd:/", 4) || !strncmp(argv0, "usb:/", 5));
	WIIUPDATE_SetAppPath(onDevice ? argv0 : NULL);
	if (WIIUPDATE_Start("Robert-Hoffman04", "DiiS", DIIS_VERSION) == 0) s_started = true;
}

// Not WIIUPDATE_TakeNotice(): WIIUPDATE_Popup() takes that itself when it opens, and finds nothing if this took it first.
bool diisUpdateNotice()
{
	static bool s_told;
	if (!s_started || s_told || WIIUPDATE_State() != WIIUPDATE_AVAILABLE) return false;
	s_told = true;
	return true;
}

void diisUpdateStop()
{
	if (s_started && WIIUPDATE_State() == WIIUPDATE_CHECKING) WIIUPDATE_Cancel();
}
