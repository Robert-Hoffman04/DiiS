// A USB mouse as the touch cursor: see wiiinput.h (wiiinputMousePoll()).
#ifdef DIIS_WIIINPUT_MOUSE

#include <input_wii.h>
#include "wiiinput.h"

// A mouse's cursor stays on the screen this long (frames) after the last thing it did, like the stick's.
enum { SHOWN_FRAMES = 180 };

static int s_shown;

bool wiiinputMousePoll(WiiPointer &p)
{
	if (!INPUT_MouseConnected()) {
		s_shown = 0;
		return false;
	}
	int dx = 0, dy = 0, wheel = 0;
	INPUT_MouseDelta(&dx, &dy, &wheel);   // since the last INPUT_Update(): the scan before this
	const u8 held = INPUT_MouseButtonsHeld();
	p.dx = dx;
	p.dy = dy;
	p.touch = (held & INPUT_MOUSE_LEFT) != 0;
	if (dx || dy || held) s_shown = SHOWN_FRAMES;
	else if (s_shown > 0) s_shown--;
	return s_shown > 0;
}

#endif
