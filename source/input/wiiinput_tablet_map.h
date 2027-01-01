// A pen tablet's pen as the DS's stylus: where it is on the touch screen, and whether it touches. Plain logic, no calls into the
// Wii, so that tools/wiiinput-test checks it on the host.
#ifndef WIIINPUT_TABLET_MAP_H
#define WIIINPUT_TABLET_MAP_H

// A point of the tablet (0..1 across and down it) as a point of the 4:3 touch screen, keeping the tablet's proportions: the part
// of the tablet that is as wide as the screen is for the screen, centred; the rest, where the pen can be, is the screen's edge.
// aspect: the tablet's width over its height.
static inline void penToScreen(float nx, float ny, float aspect, float &ax, float &ay)
{
	const float kScreen = 4.0f / 3.0f;
	float uw = 1.0f, uh = 1.0f;                 // the part of the tablet that is used, as fractions of its width and height
	if (aspect > kScreen) uw = kScreen / aspect;
	else if (aspect > 0.0f) uh = aspect / kScreen;
	ax = (nx - (1.0f - uw) * 0.5f) / uw;
	ay = (ny - (1.0f - uh) * 0.5f) / uh;
	if (ax < 0.0f) ax = 0.0f;
	if (ax > 1.0f) ax = 1.0f;
	if (ay < 0.0f) ay = 0.0f;
	if (ay > 1.0f) ay = 1.0f;
}

// What the pen did in one frame, from every report of it since the last frame (a tablet reports 130 to 200 times a second): a
// touch that began and ended between two frames is a touch of one frame, where the pen touched, or the game would never see it.
struct PenFrame {
	bool inRange, tip, anyTip;       // the pen now; the pen touched at some time this frame
	float ax, ay;                    // where it is now, in range; where it touched, when it touched
	float tipAx, tipAy;

	void begin() { anyTip = false; }
	// One report, in the order they came.
	void report(bool range, bool touching, float x, float y)
	{
		inRange = range;
		tip = range && touching;
		if (range) { ax = x; ay = y; }
		if (tip) { anyTip = true; tipAx = x; tipAy = y; }
	}
	// The frame's answer: false while the pen is away (and did not touch since the last frame).
	bool result(float &outAx, float &outAy, bool &touch) const
	{
		touch = anyTip;
		if (inRange) { outAx = ax; outAy = ay; if (anyTip && !tip) { outAx = tipAx; outAy = tipAy; } return true; }
		if (anyTip) { outAx = tipAx; outAy = tipAy; return true; }
		return false;
	}
};

#endif
