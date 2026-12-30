// Analog sticks -> directions, without libogc's headers (also built on a PC). x right, y up, 1 = full deflection.
#ifndef STICK_H
#define STICK_H
#include <math.h>

enum { STICK_LEFT = 1, STICK_RIGHT = 2, STICK_UP = 4, STICK_DOWN = 8 };

// One axis of a Nunchuk, from its position and calibration bytes. libogc widens lo and hi to what it has seen, but takes over any
// centre and never narrows a range that is too wide (0 or 255 for an end): neither may keep the stick from getting there.
static inline float stickAxis(int pos, int lo, int mid, int hi)
{
	if (mid < 96 || mid > 160) mid = 128;
	int reach = pos < mid ? mid - lo : hi - mid;      // of a real one: about 100
	if (reach < 50) reach = 50;
	if (reach > 105) reach = 105;
	return (float)(pos - mid) / reach;
}

// libogc's angle (0 = up, clockwise) is -180..180 in some versions and 0..360 in others: only its sine and cosine are used.
static inline void stickPolar(float ang, float mag, float &x, float &y)
{
	const float a = ang * (float)M_PI / 180.0f, m = mag > 1.0f ? 1.0f : mag;
	x = sinf(a) * m;
	y = cosf(a) * m;
}

// From half way on. Both of a diagonal while the smaller part is at least 'diag' of the larger one. (NaN: none)
static inline unsigned stickDirs(float x, float y, float diag)
{
	if (!(x * x + y * y >= 0.25f)) return 0;
	const float ax = fabsf(x), ay = fabsf(y);
	unsigned d = 0;
	if (ax >= ay * diag) d |= x < 0 ? STICK_LEFT : STICK_RIGHT;
	if (ay >= ax * diag) d |= y < 0 ? STICK_DOWN : STICK_UP;
	return d;
}

#endif
