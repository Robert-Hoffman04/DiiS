// How the pads of the adapter and the USB are merged into the first pad (source/input/wiiinput_pads_merge.h).
#include "check.h"
#include "wiiinput_pads_merge.h"

TEST(pads_buttons_or_triggers_max)
{
	PadMerge m;
	m.clear();
	m.add(0x0100, 0, 0, 0, 0, 10, 200);
	m.add(0x1000, 0, 0, 0, 0, 90, 20);
	CHECK(m.held == 0x1100);
	CHECK(m.tl == 90 && m.tr == 200);
	m.clear();
	CHECK(m.held == 0 && m.tl == 0 && m.tr == 0 && m.x == 0);
}

TEST(pads_strongest_stick_wins)
{
	PadMerge m;
	m.clear();
	m.add(0, 3, -2, 0, 0, 0, 0);       // a pad lying on the table
	m.add(0, -60, 50, 10, 10, 0, 0);   // one in use
	m.add(0, 5, 5, -40, 0, 0, 0);      // another at rest, with its C-stick pushed
	CHECK(m.x == -60 && m.y == 50);    // the two axes of a stick come from the same pad
	CHECK(m.cx == -40 && m.cy == 0);
	// A tie stays with the first.
	m.clear();
	m.add(0, 30, 0, 0, 0, 0, 0);
	m.add(0, 0, 30, 0, 0, 0, 0);
	CHECK(m.x == 30 && m.y == 0);
}

TEST(pads_console_pad_wins_ties)
{
	int x, y;
	padWithConsole(40, 0, 0, 40, x, y);     // as far as the other: the console's
	CHECK(x == 40 && y == 0);
	padWithConsole(10, 5, -70, 20, x, y);   // the other is pushed further
	CHECK(x == -70 && y == 20);
	padWithConsole(-80, 0, 0, 0, x, y);     // no other pad
	CHECK(x == -80 && y == 0);
}
