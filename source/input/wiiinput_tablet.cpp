// The uDraw GameTablet as the stylus: see wiiinput.h (wiiinputTabletPoll()).
#ifdef DIIS_WIIINPUT_UDRAW

#include <gccore.h>
extern "C" {   // (libwiiinput's input_tablet.h has no C++ guard)
#include <input_tablet.h>
}
#include "wiiinput.h"
#include "wiiinput_tablet_map.h"

bool wiiinputTabletPoll(WiiPointer &p)
{
	if (!TB_Connected()) return false;
	const float aspect = 4.0f / 3.0f;   // a uDraw's area is about 4:3
	static PenFrame f;
	f.begin();
	tb_sample s;
	bool any = false;
	while (TB_Pop(&s)) {
		float ax, ay;
		penToScreen(s.nx, s.ny, aspect, ax, ay);
		f.report(s.in_range, (s.buttons & TB_BUTTON_TIP) != 0, ax, ay);
		any = true;
	}
	if (!any) {
		// No report since the last frame: the pen is where it was (held still, or away).
		TB_GetState(&s);
		float ax, ay;
		penToScreen(s.nx, s.ny, aspect, ax, ay);
		f.report(s.in_range, (s.buttons & TB_BUTTON_TIP) != 0, ax, ay);
	}
	float ax, ay;
	bool touch;
	if (!f.result(ax, ay, touch)) return false;
	p.abs = true;
	p.ax = ax;
	p.ay = ay;
	p.touch = touch;
	return true;
}

#endif
