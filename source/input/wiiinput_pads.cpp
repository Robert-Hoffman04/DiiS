// Pads that are not in the console's ports: see wiiinput_pads.h.
#ifdef DIIS_WIIINPUT_PADS

#include <input_wii.h>
#include "wiiinput.h"
#include "wiiinput_pads_merge.h"
#include "wiiinput_pads.h"

enum { PORTS = 4 };

// What the adapter's and the USB pads were, merged (wiiinputPadsPoll()).
static PadMerge s_pads;
static u32 s_down;

static void take(const input_gc_pad &p)
{
	s_pads.add(p.buttons, p.stick_x, p.stick_y, p.substick_x, p.substick_y, p.trigger_l, p.trigger_r);
}

void wiiinputPadsPoll()
{
	const u32 before = s_pads.held;
	s_pads.clear();
	input_gc_pad p;
	for (int i = 0; i < PORTS; i++) if (INPUT_GCAdapterPad(i, &p)) take(p);
	for (int i = 0; i < PORTS; i++) if (INPUT_HIDPadPad(i, &p)) take(p);
	s_down = s_pads.held & ~before;
}

u32 pad0Held() { return PAD_ButtonsHeld(0) | s_pads.held; }
u32 pad0Down() { return PAD_ButtonsDown(0) | s_down; }

// The console's own pad when it is pushed at least as far, else the other.
s32 pad0StickX() { int x, y; padWithConsole(PAD_StickX(0), PAD_StickY(0), s_pads.x, s_pads.y, x, y); return x; }
s32 pad0StickY() { int x, y; padWithConsole(PAD_StickX(0), PAD_StickY(0), s_pads.x, s_pads.y, x, y); return y; }
s32 pad0SubStickX() { int x, y; padWithConsole(PAD_SubStickX(0), PAD_SubStickY(0), s_pads.cx, s_pads.cy, x, y); return x; }
s32 pad0SubStickY() { int x, y; padWithConsole(PAD_SubStickX(0), PAD_SubStickY(0), s_pads.cx, s_pads.cy, x, y); return y; }
u8 pad0TriggerL() { return PAD_TriggerL(0) > s_pads.tl ? PAD_TriggerL(0) : s_pads.tl; }
u8 pad0TriggerR() { return PAD_TriggerR(0) > s_pads.tr ? PAD_TriggerR(0) : s_pads.tr; }

void pad0Motor(bool on)
{
	PAD_ControlMotor(0, on ? PAD_MOTOR_RUMBLE : PAD_MOTOR_STOP);
	for (int i = 0; i < PORTS; i++) {
		INPUT_GCAdapterRumble(i, on);
		INPUT_HIDPadRumble(i, on);
	}
}

#endif
