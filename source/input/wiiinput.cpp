// libwiiinput in DiiS: see wiiinput.h.
#include <stdlib.h>
#include <string.h>
#include <gccore.h>
#include <wiiuse/wpad.h>
#include "wiiinput.h"

#ifdef DIIS_WIIINPUT_CORE
#include <input_wii.h>
static bool s_up;
#endif
static bool s_inited;

void wiiinput_init(void (*onWiimotePower)(s32))
{
	if (s_inited) return;
	s_inited = true;
	atexit(wiiinput_shutdown);
#ifdef DIIS_WIIINPUT_CORE
	// What DiiS does not use is left alone. The keyboard is not read; the USB game controllers and the GameCube adapter, and
	// the mouse, are what the parts built in turn on.
	u32 flags = INPUT_INIT_NO_KEYBOARD;
#ifndef DIIS_WIIINPUT_PADS
	flags |= INPUT_INIT_NO_GCADAPTER | INPUT_INIT_NO_HIDPADS;
#endif
#ifndef DIIS_WIIINPUT_MOUSE
	flags |= INPUT_INIT_NO_MOUSE;
#endif
	if (INPUT_InitEx(flags) >= 0) {
		s_up = true;
		// The library took the Wii Remotes' power button; DiiS shuts down on it itself.
		WPAD_SetPowerButtonCallback(onWiimotePower);
	}
#else
	(void)onWiimotePower;
#endif
	if (wiiinputTabletInit) wiiinputTabletInit();
}

void wiiinput_shutdown()
{
	if (!s_inited) return;
	s_inited = false;
#ifdef DIIS_WIIINPUT_CORE
	if (s_up) {
		s_up = false;
		INPUT_Shutdown();
	}
#endif
	if (wiiinputTabletShutdown) wiiinputTabletShutdown();   // last: it may reload IOS
}

static WiiPointer s_ptr;

void wiiinput_scan()
{
#ifdef DIIS_WIIINPUT_CORE
	if (s_up) {
		INPUT_Update();   // scans the console's controllers too
	} else
#endif
	{
		PAD_ScanPads();
		WPAD_ScanPads();
	}
	if (wiiinputPadsPoll) wiiinputPadsPoll();
	memset(&s_ptr, 0, sizeof s_ptr);
	// A tablet before a mouse: with the pen near, the mouse is left alone.
	WiiPointer p;
	memset(&p, 0, sizeof p);
	if (wiiinputTabletPoll && wiiinputTabletPoll(p)) { s_ptr = p; s_ptr.used = true; return; }
	memset(&p, 0, sizeof p);
	if (wiiinputMousePoll && wiiinputMousePoll(p)) { s_ptr = p; s_ptr.used = true; }
}

const WiiPointer &wiiinput_pointer() { return s_ptr; }
