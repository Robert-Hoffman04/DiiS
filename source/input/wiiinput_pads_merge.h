// The GameCube controllers that are not in the console's ports, merged into the one DiiS reads as the first pad. Plain logic, no
// calls into the Wii, so that tools/wiiinput-test checks it on the host.
#ifndef WIIINPUT_PADS_MERGE_H
#define WIIINPUT_PADS_MERGE_H

#include <stdint.h>

// Further out wins, per stick: a pad lying on the table reads a little off the centre, and must not hold back one that is used.
// Ties stay with the first: (x, y) is what is held so far, (nx, ny) the next pad's.
static inline void padPickStick(int &x, int &y, int nx, int ny)
{
	if (nx * nx + ny * ny > x * x + y * y) { x = nx; y = ny; }
}

struct PadMerge {
	uint32_t held;
	int x, y, cx, cy;          // the Control Stick and the C-Stick, GameCube units (about -100..100), y up
	uint8_t tl, tr;            // the analogue triggers
	void clear() { held = 0; x = y = cx = cy = 0; tl = tr = 0; }
	void add(uint32_t buttons, int sx, int sy, int csx, int csy, uint8_t l, uint8_t r)
	{
		held |= buttons;
		padPickStick(x, y, sx, sy);
		padPickStick(cx, cy, csx, csy);
		if (l > tl) tl = l;
		if (r > tr) tr = r;
	}
};

// The console's pad and the merged others as one: the console's wins unless the other is pushed further.
static inline void padWithConsole(int consoleX, int consoleY, int otherX, int otherY, int &x, int &y)
{
	x = consoleX; y = consoleY;
	padPickStick(x, y, otherX, otherY);
}

#endif
