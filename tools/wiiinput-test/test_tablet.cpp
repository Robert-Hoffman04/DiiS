// The pen tablet's mapping to the touch screen (source/input/wiiinput_tablet_map.h).
#include <cmath>
#include "check.h"
#include "wiiinput_tablet_map.h"

static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

TEST(tablet_map_keeps_proportions)
{
	float ax, ay;
	// A 16:10 tablet: the width is cut to what a 4:3 screen takes, centred.
	const float a = 16.0f / 10.0f, uw = (4.0f / 3.0f) / a;   // 0.8333
	penToScreen(0.5f, 0.5f, a, ax, ay);
	CHECK(near(ax, 0.5f) && near(ay, 0.5f));
	penToScreen((1 - uw) / 2, 0.0f, a, ax, ay);
	CHECK(near(ax, 0.0f) && near(ay, 0.0f));
	penToScreen(1 - (1 - uw) / 2, 1.0f, a, ax, ay);
	CHECK(near(ax, 1.0f) && near(ay, 1.0f));
	// Outside it: the screen's edge.
	penToScreen(0.0f, 0.5f, a, ax, ay);
	CHECK(near(ax, 0.0f));
	penToScreen(1.0f, 0.5f, a, ax, ay);
	CHECK(near(ax, 1.0f));
	// A square tablet: the height is cut.
	penToScreen(0.5f, 0.5f, 1.0f, ax, ay);
	CHECK(near(ax, 0.5f) && near(ay, 0.5f));
	penToScreen(0.0f, (1 - 0.75f) / 2, 1.0f, ax, ay);
	CHECK(near(ax, 0.0f) && near(ay, 0.0f));
	// One as the screen: everything.
	penToScreen(0.25f, 0.75f, 4.0f / 3.0f, ax, ay);
	CHECK(near(ax, 0.25f) && near(ay, 0.75f));
	// A circle stays one: the same length across and down the tablet is the same on the screen (4 units wide, 3 high).
	float x0, y0, x1, y1, x2, y2;
	penToScreen(0.5f, 0.5f, a, x0, y0);
	penToScreen(0.5f + 0.05f, 0.5f, a, x1, y1);                  // 0.05 of the width across
	penToScreen(0.5f, 0.5f + 0.05f * a, a, x2, y2);              // as far down: the tablet is 1/a as high as wide
	CHECK(near((x1 - x0) * 4.0f, (y2 - y0) * 3.0f));
	CHECK((x1 - x0) > 0.0f);
}

TEST(tablet_frame_hover_touch_and_tap)
{
	PenFrame f = {};
	float ax, ay;
	bool touch;
	// Away: nothing.
	f.begin();
	f.report(false, false, 0, 0);
	CHECK(!f.result(ax, ay, touch));
	// Hovering: the cursor, no touch.
	f.begin();
	f.report(true, false, 0.3f, 0.4f);
	CHECK(f.result(ax, ay, touch) && !touch && near(ax, 0.3f) && near(ay, 0.4f));
	// Down, dragging: touch at the latest position.
	f.begin();
	f.report(true, true, 0.3f, 0.4f);
	f.report(true, true, 0.35f, 0.45f);
	CHECK(f.result(ax, ay, touch) && touch && near(ax, 0.35f) && near(ay, 0.45f));
	// A tap that began and ended between two frames, the pen still hovering: one frame of touch, where it touched.
	f.begin();
	f.report(true, true, 0.6f, 0.7f);
	f.report(true, false, 0.61f, 0.71f);
	CHECK(f.result(ax, ay, touch) && touch && near(ax, 0.6f) && near(ay, 0.7f));
	// Then it is hovering again, no touch.
	f.begin();
	f.report(true, false, 0.61f, 0.71f);
	CHECK(f.result(ax, ay, touch) && !touch && near(ax, 0.61f));
	// A tap and the pen leaves the range: still seen once.
	f.begin();
	f.report(true, true, 0.2f, 0.2f);
	f.report(false, false, 0, 0);
	CHECK(f.result(ax, ay, touch) && touch && near(ax, 0.2f) && near(ay, 0.2f));
	f.begin();
	f.report(false, false, 0, 0);
	CHECK(!f.result(ax, ay, touch));
	// A report with the tip while out of range (a pen far away that a tablet calls touching) is not a touch.
	f.begin();
	f.report(false, true, 0.5f, 0.5f);
	CHECK(!f.result(ax, ay, touch));
}
