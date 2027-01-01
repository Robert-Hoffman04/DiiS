// A USB pen tablet or the uDraw GameTablet as the stylus: see wiiinput.h (wiiinputTabletPoll()).
#if defined(DIIS_WIIINPUT_UDRAW) || defined(DIIS_WIIINPUT_TABLET)

#include <gccore.h>
#include <ogc/ios.h>
extern "C" {   // (libwiiinput's input_tablet.h has no C++ guard)
#include <input_tablet.h>
}
#include "wiiinput.h"
#include "wiiinput_tablet_map.h"

#ifdef DIIS_WIIINPUT_TABLET
static bool s_up;
static bool s_wasConnected;   // a USB tablet has been open: IOS has a read queued for it

void wiiinputTabletInit()
{
	if (TB_Init() >= 0) s_up = true;   // (not finding a tablet is no error: one plugged in later is found)
}

void wiiinputTabletShutdown()
{
	if (!s_up) return;
	s_up = false;
	TB_Shutdown();
	// A read stays queued in IOS while the pen is away from the tablet, which would hold up the loader as it closes every
	// descriptor: IOS is reloaded (as libwiiinput's example/tablet does) when a tablet was in use.
	if (s_wasConnected) IOS_ReloadIOS(IOS_GetVersion());
}
#endif

bool wiiinputTabletPoll(WiiPointer &p)
{
	if (!TB_Connected()) return false;
	float aspect = 4.0f / 3.0f;   // a uDraw's area is about 4:3
#ifdef DIIS_WIIINPUT_TABLET
	tb_info info;
	if (TB_GetInfo(&info) && info.max_x > 0 && info.max_y > 0 && info.name[0] != 'u') {
		aspect = (float)info.max_x / (float)info.max_y;
		s_wasConnected = true;
	}
#endif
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
