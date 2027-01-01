// libwiiinput (the libwiiinput/ submodule) in DiiS: what it reads besides the Wii's own controllers.
//
// Each part is built in by a file in mk/ (wiiinput-pads.mk, wiiinput-mouse.mk, ...) and compiled out without it, so that this
// file, with none of them, changes nothing: wiiinput_scan() is then PAD_ScanPads() + WPAD_ScanPads().
#ifndef WIIINPUT_H
#define WIIINPUT_H

#include <gctypes.h>

// A part that needs INPUT_Init() (the library's own polling of every controller, the USB mouse) is built in.
#if defined(DIIS_WIIINPUT_PADS) || defined(DIIS_WIIINPUT_MOUSE)
#define DIIS_WIIINPUT_CORE 1
#endif

// After WPAD_Init() and PAD_Init(), before the Wii Remotes' data format is set: libwiiinput sets its own on the way and takes
// the Wii Remote power button callback, which is given back to onWiimotePower here. Without a part built in, it does nothing.
void wiiinput_init(void (*onWiimotePower)(s32));
// The USB devices handed back to the Wii. Safe to call twice, and run at exit.
void wiiinput_shutdown();
// The poll of every controller, once each time the buttons are read (instead of PAD_ScanPads() and WPAD_ScanPads(): scanning
// twice between two reads would lose the buttons pressed in the first).
void wiiinput_scan();

// What the pointing devices that are not a Wii Remote (a USB mouse, a pen tablet, the uDraw) did this frame.
struct WiiPointer {
	bool used;       // one of them is in use (its cursor shows, and it is the one that moves it)
	bool touch;      // the touch screen is touched: the mouse's left button, the pen on the tablet
	bool abs;        // the pointer is at (ax, ay), a tablet's way ...
	float ax, ay;    //   ... as a fraction of the touch screen (in the menus, of the whole screen), 0..1 from its top left corner
	int dx, dy;      // else it moved by this much, a mouse's way: TV pixels of the 640x480 canvas
};

// The pointer of this frame (every part that points is asked once), after wiiinput_scan().
const WiiPointer &wiiinput_pointer();

// What the parts that point implement; one that is not built in is left out (a weak symbol). Each fills p and says whether its
// device did anything this frame (moved, or a button is down).
void wiiinputTabletInit() __attribute__((weak));       // at start, after the library is up (or when no part needs it)
void wiiinputTabletShutdown() __attribute__((weak));   // at exit, after the library has stopped
void wiiinputPadsPoll() __attribute__((weak));        // after every scan: the pads the part reads, as of now
bool wiiinputMousePoll(WiiPointer &p) __attribute__((weak));
bool wiiinputTabletPoll(WiiPointer &p) __attribute__((weak));

#endif
