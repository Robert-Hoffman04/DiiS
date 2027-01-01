/* 
    Copyright (C) 2007 Pascal Giard
    Copyright (C) 2012 DeSmuMEWii team

    This file is part of DeSmuMEWii

    DeSmuMEWii is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DeSmuMEWii is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DeSmuMEWii; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#include <math.h>
#include <ogc/lwp_watchdog.h>
#include "ctrlssdl.h"
#include "stick.h"
#include "addons.h"
#include "gba_motion.h"
#include "harness/harness.h"
#include "saves.h"
#include "SPU.h"
#include "NDSSystem.h"
#include "mic.h"
#include "input/wiiinput.h"
#include "xfb.h"
#include "screen_layouts.h"

cursor_status cursor;

/* Keypad key names */
const char *key_names[NB_KEYS] =
{
  "A", "B", "Select", "Start",
  "Right", "Left", "Up", "Down",
  "R", "L", "X", "Y",
  "Debug", "Boost"
};

void cursorSpace(int &ox, int &oy, float &sx, float &sy)
{
  const bool gba = gameInfo.isGBA;
  const ScreenPlace &b = g_screenPlace[1];
  ox = gba ? 0 : b.x; oy = gba ? 0 : b.y;
  sx = gba ? tvWide() ? 1.5f : 2.0f : b.sx; sy = gba ? 2.0f : b.sy;
}

/* Set cursor coordinates */
static void set_cursor_coord(signed long x,signed long y)
{
  // The cursor may roam the whole 640x480 TV canvas (in DS touch-screen units), so
  // it can reach the other screen in every layout; touches only register on the
  // touch screen itself (see DSExec()).
  int ox, oy;
  float sx, sy;
  cursorSpace(ox, oy, sx, sy);
  long xmin = 0, xmax = 255, ymin = 0, ymax = 191;
  if (sx > 0.0f) { xmin = -(long)(ox / sx); xmax = (long)((640 - ox) / sx) - 1; }
  if (sy > 0.0f) { ymin = -(long)(oy / sy); ymax = (long)((480 - oy) / sy) - 1; }
  if (xmax < 255) xmax = 255;
  if (ymax < 191) ymax = 191;
  if (xmin > 0) xmin = 0;
  if (ymin > 0) ymin = 0;
  // A touch held down keeps the cursor on the touch screen (games use the stylus like
  // a joystick; a touch dragged off would stop their input). Only a touch that began
  // on the screen counts: one started off it never touched anything.
  static bool wasDown = false, heldOnScreen = false;
  if (cursor.down && !wasDown)
    heldOnScreen = !gameInfo.isGBA && cursor.x >= 0 && cursor.x <= 255 && cursor.y >= 0 && cursor.y <= 191;
  wasDown = cursor.down;
  if (cursor.down && heldOnScreen) { xmin = 0; xmax = 255; ymin = 0; ymax = 191; }
  if(x<xmin) x = xmin; else if(x>xmax) x = xmax;
  if(y<ymin) y = ymin; else if(y>ymax) y = ymax;
  cursor.x = x;
  cursor.y = y;
}

/* Update NDS keypad */
void update_keypad(u16 keys)
{
#ifdef WORDS_BIGENDIAN
  MMU.ARM9_REG[0x130] = ~keys & 0xFF;
  MMU.ARM9_REG[0x131] = (~keys >> 8) & 0x3;
  MMU.ARM7_REG[0x130] = ~keys & 0xFF;
  MMU.ARM7_REG[0x131] = (~keys >> 8) & 0x3;
#else
  ((u16 *)MMU.ARM9_REG)[0x130>>1] = ~keys & 0x3FF;
  ((u16 *)MMU.ARM7_REG)[0x130>>1] = ~keys & 0x3FF;
#endif
  /* Update X and Y buttons */
  MMU.ARM7_REG[0x136] = ( ~( keys >> 10) & 0x3 ) | (MMU.ARM7_REG[0x136] & ~0x3);

  // GBA mode: this Wii-frontend path (DSExec() -> update_keypad()) writes
  // straight into MMU.ARM9_REG/ARM7_REG, the DS-native KEYINPUT backing --
  // never into MMU.GBA_IOREG, which is what the isGBA memory-map guard
  // routes every ARM7 access to (and what gba_keypad.cpp's IRQ check reads).
  // NDS_applyFinalInput() (NDSSystem.cpp) already does this same mirror for
  // its own input path; this frontend bypasses that path entirely (calls
  // update_keypad() directly instead of NDS_setPad()+begin/endProcessingInput),
  // so without this a GBA game's KEYINPUT never moves and no button (Start
  // included) has any effect. Bit layout is identical between the two --
  // GBA KEYINPUT is bit-for-bit the same active-low A/B/Select/Start/Right/
  // Left/Up/Down/R/L encoding as the DS one `keys` already targets above.
  if (gameInfo.isGBA)
    T1WriteWord(MMU.GBA_IOREG, 0x130, (u16)((~keys & 0x3FF) | 0xFC00));
}

/* Retrieve current NDS keypad */
u16 get_keypad( void)
{
  u16 keypad;
  keypad = ~MMU.ARM7_REG[0x136];
  keypad = (keypad & 0x3) << 10;
#ifdef WORDS_BIGENDIAN
  keypad |= ~(MMU.ARM9_REG[0x130] | (MMU.ARM9_REG[0x131] << 8)) & 0x3FF;
#else
  keypad |= ~((u16 *)MMU.ARM9_REG)[0x130>>1] & 0x3FF;
#endif
  return keypad;
}

/* Nunchuk specific: its stick, x right, y up, 1 = full deflection */
void ctrlsNunchuk(float &x, float &y)
{
	const joystick_t &js = WPAD_Data(0)->exp.nunchuk.js;
	x = y = 0;
	if (!js.pos.x && !js.pos.y) return;    // nothing received yet
	x = stickAxis(js.pos.x, js.min.x, js.center.x, js.max.x);
	y = stickAxis(js.pos.y, js.min.y, js.center.y, js.max.y);
}
static bool nunchukOut(float m) { float x, y; ctrlsNunchuk(x, y); return x * x + y * y > m * m; }
/* and as the DS's Control Pad, in KEYMASK_ bits: a diagonal is 40 degrees wide */
static u16 nunchukKeys()
{
	float x, y;
	ctrlsNunchuk(x, y);
	const unsigned d = stickDirs(x, y, 0.4663f);
	return (d & STICK_LEFT ? KEYMASK_(KEY_LEFT) : 0) | (d & STICK_RIGHT ? KEYMASK_(KEY_RIGHT) : 0) |
	       (d & STICK_UP ? KEYMASK_(KEY_UP) : 0) | (d & STICK_DOWN ? KEYMASK_(KEY_DOWN) : 0);
}

// lib_buttons.h has libogc's bits and the order of ds_keys, without their headers.
static_assert(PAD_BUTTON_A == 0x100 && PAD_BUTTON_START == 0x1000 && PAD_TRIGGER_Z == 0x10 && PAD_TRIGGER_L == 0x40 && PAD_BUTTON_LEFT == 1 && PAD_BUTTON_UP == 8, "PAD_*");
static_assert(WPAD_BUTTON_A == 8 && WPAD_BUTTON_PLUS == 0x1000 && WPAD_BUTTON_HOME == 0x80 && WPAD_BUTTON_UP == 0x800 && WPAD_NUNCHUK_BUTTON_C == 0x20000, "WPAD_*");
static_assert(WPAD_CLASSIC_BUTTON_A == 0x100000 && WPAD_CLASSIC_BUTTON_ZL == 0x800000 && WPAD_CLASSIC_BUTTON_PLUS == 0x4000000 && WPAD_CLASSIC_BUTTON_RIGHT == 0x80000000u, "WPAD_CLASSIC_*");
static_assert((int)ACT_A == KEY_A && (int)ACT_SELECT == KEY_SELECT && (int)ACT_RIGHT == KEY_RIGHT && (int)ACT_DOWN == KEY_DOWN && (int)ACT_R == KEY_R && (int)ACT_Y == KEY_Y, "ds_keys");

static BtnMap s_map;
void ctrlsSetMap(const BtnMap &m) { s_map = m; }
// The table to play with now: a device in slot 2 that has the sticks has its own.
static const BtnMap &eff()
{
	static BtnMap e;
	e = btnEffective(s_map, addon.sticks);
	return e;
}
static float s_cursorGain = 3.0f;   // Fast, the default
void ctrlsSetCursorGain(float gain) { s_cursorGain = gain; }

static BtnKind wpadKind()
{
	const int t = WPAD_Data(0)->exp.type;
	return t == WPAD_EXP_CLASSIC ? BK_CLASSIC : t == WPAD_EXP_NUNCHUK ? BK_NUNCHUK : BK_WIIMOTE;
}

u32 ctrlsWire(u32 p)
{
	static const struct { u32 pad, act; } kMap[] = {
		{ PAD_BUTTON_A, ACT_BIT(ACT_A) }, { PAD_BUTTON_B, ACT_BIT(ACT_B) }, { PAD_BUTTON_X, ACT_BIT(ACT_X) }, { PAD_BUTTON_Y, ACT_BIT(ACT_Y) },
		{ PAD_TRIGGER_L, ACT_BIT(ACT_L) }, { PAD_TRIGGER_R, ACT_BIT(ACT_R) }, { PAD_BUTTON_START, ACT_BIT(ACT_START) },
		{ PAD_TRIGGER_Z, ACT_BIT(ACT_TOUCH_LATE) | ACT_BIT(ACT_HOLD) },
		// the D-pad is the DS's here, and has the controller's other jobs as well
		{ PAD_BUTTON_UP, ACT_BIT(ACT_UP) | ACT_BIT(ACT_LAYOUT) }, { PAD_BUTTON_DOWN, ACT_BIT(ACT_DOWN) },
		{ PAD_BUTTON_LEFT, ACT_BIT(ACT_LEFT) }, { PAD_BUTTON_RIGHT, ACT_BIT(ACT_RIGHT) | ACT_BIT(ACT_CURSOR) },
	};
	u32 r = 0;
	if (p)
		for (const auto &m : kMap) if (p & m.pad) r |= m.act;
	return r;
}

// The D-pad while a device in slot 2 has the sticks (btnDpad()): the directions whose jobs are off now, from the last scan.
static u32 s_chordP, s_chordW;
static void dpadOff(BtnKind kind, u32 &offP, u32 &offW)
{
	offP = offW = 0;
	if (!addon.sticks) { s_chordP = s_chordW = 0; return; }
	offP = btnDpadOff(eff(), BK_GC, PAD_ButtonsHeld(0), PAD_ButtonsDown(0), s_chordP);
	offW = btnDpadOff(eff(), kind, WPAD_ButtonsHeld(0), WPAD_ButtonsDown(0), s_chordW);
}

static u32 heldActs(u32 pad, u32 wpad, BtnKind kind)
{
	u32 offP, offW;
	dpadOff(kind, offP, offW);
	return btnHeld(eff(), pad & ~offP, wpad & ~offW, kind) | btnDpadKeys(eff(), BK_GC, pad, offP) | btnDpadKeys(eff(), kind, wpad, offW);
}

// L, R and Start for the hotkeys (btnChordHeld()).
u32 ctrlsChordHeld()
{
	const BtnKind kind = wpadKind();
	u32 offP, offW;
	dpadOff(kind, offP, offW);
	return btnChordHeld(s_map, eff(), PAD_ButtonsHeld(0) & ~offP, WPAD_ButtonsHeld(0) & ~offW, kind) |
	       (ctrlsWire(GECKO_ButtonsHeld()) & (ACT_BIT(ACT_L) | ACT_BIT(ACT_R) | ACT_BIT(ACT_START)));
}
u32 ctrlsChordDown()
{
	const BtnKind kind = wpadKind();
	u32 offP, offW;
	dpadOff(kind, offP, offW);
	return btnChordDown(s_map, eff(), PAD_ButtonsHeld(0) & ~offP, PAD_ButtonsDown(0) & ~offP, WPAD_ButtonsHeld(0) & ~offW, WPAD_ButtonsDown(0) & ~offW, kind) |
	       (ctrlsWire(GECKO_ButtonsDown()) & (ACT_BIT(ACT_L) | ACT_BIT(ACT_R) | ACT_BIT(ACT_START)));
}
u32 ctrlsHeld() { return heldActs(PAD_ButtonsHeld(0), WPAD_ButtonsHeld(0), wpadKind()) | ctrlsWire(GECKO_ButtonsHeld()); }
u32 ctrlsDown()
{
	const BtnKind kind = wpadKind();
	u32 offP, offW;
	dpadOff(kind, offP, offW);
	return btnDown(eff(), PAD_ButtonsHeld(0) & ~offP, PAD_ButtonsDown(0) & ~offP, WPAD_ButtonsHeld(0) & ~offW, WPAD_ButtonsDown(0) & ~offW, kind);
}
bool ctrlsDpadChord() { return ((s_chordP & PAD_ButtonsDown(0)) | (s_chordW & WPAD_ButtonsDown(0))) != 0; }

BtnKind ctrlsInHand()
{
	u32 type;
	return PAD_ButtonsHeld(0) || WPAD_Probe(0, &type) != WPAD_ERR_NONE ? BK_GC : wpadKind();
}

u32 ctrlsPressed(BtnKind k)
{
	if (k != BK_GC && k != wpadKind()) return 0;
	const u32 d = (k == BK_GC ? PAD_ButtonsDown(0) : WPAD_ButtonsDown(0)) & btnMappable(k);
	return d & -d;
}

// The Classic Controller (also Pro and Wii U Pro) as a GameCube controller: the same buttons, left stick = Control Stick,
// right stick = C-Stick, ZL or ZR = Z. In u32 PAD_* bits.
static bool classicOn() { return WPAD_Data(0)->exp.type == WPAD_EXP_CLASSIC; }
static u32 classicButtons(u32 w)
{
	static const struct { u32 cc, pad; } kMap[] = {
		{ WPAD_CLASSIC_BUTTON_A, PAD_BUTTON_A }, { WPAD_CLASSIC_BUTTON_B, PAD_BUTTON_B },
		{ WPAD_CLASSIC_BUTTON_X, PAD_BUTTON_X }, { WPAD_CLASSIC_BUTTON_Y, PAD_BUTTON_Y },
		{ WPAD_CLASSIC_BUTTON_FULL_L, PAD_TRIGGER_L }, { WPAD_CLASSIC_BUTTON_FULL_R, PAD_TRIGGER_R },
		{ WPAD_CLASSIC_BUTTON_ZL | WPAD_CLASSIC_BUTTON_ZR, PAD_TRIGGER_Z }, { WPAD_CLASSIC_BUTTON_PLUS, PAD_BUTTON_START },
		{ WPAD_CLASSIC_BUTTON_UP, PAD_BUTTON_UP }, { WPAD_CLASSIC_BUTTON_DOWN, PAD_BUTTON_DOWN },
		{ WPAD_CLASSIC_BUTTON_LEFT, PAD_BUTTON_LEFT }, { WPAD_CLASSIC_BUTTON_RIGHT, PAD_BUTTON_RIGHT },
	};
	u32 p = 0;
	if (classicOn())
		for (const auto &m : kMap) if (w & m.cc) p |= m.pad;
	return p;
}
u32 ctrlsPadHeld() { return PAD_ButtonsHeld(0) | classicButtons(WPAD_ButtonsHeld(0)); }
// A Classic stick on the GameCube's scale (full deflection about 80), up positive.
static void classicStick(const joystick_t &js, s32 &x, s32 &y)
{
	if (!(js.mag > 0.1f)) return;   // (NaN too)
	const float a = js.ang * (float)M_PI / 180.0f, m = (js.mag > 1.0f ? 1.0f : js.mag) * 80.0f;
	const s32 cx = (s32)(sinf(a) * m), cy = (s32)(cosf(a) * m);
	if (abs(cx) > abs(x)) x = cx;
	if (abs(cy) > abs(y)) y = cy;
}

//---------------------------------------------------------------------------
// The controller in use, as a device in slot 2 gets it (ExtPad)
//---------------------------------------------------------------------------
static ExtPad s_extPad;
static bool s_padInUse;                   // the GameCube controller, else the Wiimote with what is on it
static bool s_padLast;                    // it was touched last
static bool s_rumble, s_rumblePad;        // the motor runs, and whose

const ExtPad &ctrlsExtPad() { return s_extPad; }

static void motor(bool pad, bool on)
{
	if (pad) PAD_ControlMotor(0, on ? PAD_MOTOR_RUMBLE : PAD_MOTOR_STOP);
	else WPAD_Rumble(0, on);
}
void ctrlsRumble(bool on)
{
	if (s_rumble && (!on || s_rumblePad != s_padInUse)) motor(s_rumblePad, false);
	else if (s_rumble == on) return;
	s_rumble = on;
	s_rumblePad = s_padInUse;
	if (on) motor(s_rumblePad, true);
}

// The one touched last; the GameCube controller while there is no Wiimote (as ctrlsInHand()).
static void findInUse(u32 pad_h, u32 wpad_h, s32 x, s32 y, s32 cx, s32 cy)
{
	u32 type;
	if (pad_h || abs(x) > 20 || abs(y) > 20 || abs(cx) > 20 || abs(cy) > 20) s_padLast = true;
	else if (wpad_h || (wpadKind() == BK_NUNCHUK && nunchukOut(0.25f)) ||
	         (wpadKind() == BK_CLASSIC && (WPAD_Data(0)->exp.classic.ljs.mag > 0.25f || WPAD_Data(0)->exp.classic.rjs.mag > 0.25f))) s_padLast = false;
	s_padInUse = s_padLast || WPAD_Probe(0, &type) != WPAD_ERR_NONE;
	if (s_rumble) ctrlsRumble(true);       // (goes along)
}

//---------------------------------------------------------------------------
// A GBA cartridge with motion sensors (gba_motion.h): what the controller in use feels, else its right stick
//---------------------------------------------------------------------------

// A turn from the direction of gravity: how fast `angle` changed over the last polls, in rad/s. An accelerometer's noise is a few
// hundredths of a radian, so one poll's difference is too rough. `ok`: gravity has a direction there to go by.
static float turnRate(float angle, bool ok)
{
	enum { N = 4 };
	static float old[N];
	static int have, at;
	if (!ok) { have = 0; return 0; }
	float d = have == N ? angle - old[at] : 0;
	if (d > (float)M_PI) d -= 2 * (float)M_PI;
	else if (d < -(float)M_PI) d += 2 * (float)M_PI;
	old[at] = angle;
	at = (at + 1) % N;
	if (have < N) have++;
	const float r = d * (60.0f / N);
	return fabsf(r) < 0.15f ? 0 : r;
}

static void motionInput(BtnKind kind, u32 pad_h, u32 wpad_h, s32 cx, s32 cy)
{
	if (!gbaMotionHas()) return;
	findInUse(pad_h, wpad_h, PAD_StickX(0), PAD_StickY(0), PAD_SubStickX(0), PAD_SubStickY(0));
	if (s_padInUse || kind == BK_CLASSIC) {
		// all the way: 30 degrees, or half a turn in a second
		auto axis = [](s32 v) { const float a = std::min((float)abs(v), 80.0f); return a <= 12 ? 0.0f : (v < 0 ? 12 - a : a - 12) / 68.0f; };
		const float x = axis(cx), y = axis(cy);
		gbaMotionInput(x * 0.5f, y * 0.5f, x * (float)M_PI);
		turnRate(0, false);
		return;
	}
	// libogc: x is positive with the Wiimote's right side down, y with its front up, z lying on its back. With a Nunchuk it points
	// at the TV; alone it is held sideways, the D-pad on the left.
	// No MotionPlus: libogc 3.1 asks for its id while it still starts, and then waits for good, for a Nunchuk plugged in later too.
	const gforce_t &g = WPAD_Data(0)->gforce;
	if (kind == BK_NUNCHUK) {
		gbaMotionInput(g.x, -g.y, turnRate(atan2f(g.x, g.z), g.x * g.x + g.z * g.z > 0.25f));
		return;
	}
	// turned like a steering wheel, the buttons towards you
	gbaMotionInput(g.y, g.x, turnRate(atan2f(g.y, -g.x), g.x * g.x + g.y * g.y > 0.25f));
}

// x right, y up, 1 = as far as every controller gets. Further out the direction stays; the device's y is positive downwards.
static void extStick(float x, float y, s16 &ox, s16 &oy)
{
	const float kNoise = 0.06f;            // a stick at rest is a few units off
	const float m = std::max(fabsf(x), fabsf(y));
	ox = oy = 0;
	if (!(m > 0.0f && m < 8.0f) || x * x + y * y < kNoise * kNoise) return;   // (NaN: no calibration yet)
	const float k = m > 1.0f ? 32767.0f / m : 32767.0f;
	ox = (s16)(x * k);
	oy = (s16)(-y * k);
}
static const float kReach = 0.9f;             // of the calibrated range
static void extStick(const joystick_t &js, s16 &ox, s16 &oy)
{
	const float a = js.ang * (float)M_PI / 180.0f, m = js.mag / kReach;
	extStick(sinf(a) * m, cosf(a) * m, ox, oy);
}
// A trigger's click is at its end.
static u16 extTrigger(int v, bool click)
{
	const int kNoise = 10, kReach = 150;
	return click || v >= kReach ? 0x7FFF : v < kNoise ? 0 : v * 0x7FFF / kReach;
}

// left / right: false = that stick is not the game's now.
static void fillExtPad(u32 pad_h, u32 wpad_h, BtnKind kind, bool left, bool right)
{
	ExtPad &e = s_extPad;
	memset(&e, 0, sizeof(e));
	if (s_padInUse) {
		const float kStick = 80.0f, kSub = 70.0f;
		e.type = 2;
		if (left) extStick(PAD_StickX(0) / kStick, PAD_StickY(0) / kStick, e.lx, e.ly);
		if (right) extStick(PAD_SubStickX(0) / kSub, PAD_SubStickY(0) / kSub, e.rx, e.ry);
		e.lt = extTrigger(PAD_TriggerL(0), pad_h & PAD_TRIGGER_L);
		e.rt = extTrigger(PAD_TriggerR(0), pad_h & PAD_TRIGGER_R);
		return;
	}
	const expansion_t &x = WPAD_Data(0)->exp;
	e.type = kind == BK_CLASSIC ? 5 : kind == BK_NUNCHUK ? 4 : 3;
	if (kind == BK_NUNCHUK && left) {
		float nx, ny;
		ctrlsNunchuk(nx, ny);
		extStick(nx / kReach, ny / kReach, e.lx, e.ly);
	}
	if (kind != BK_CLASSIC) return;
	if (left) extStick(x.classic.ljs, e.lx, e.ly);
	if (right) extStick(x.classic.rjs, e.rx, e.ry);
	// Buttons on a Classic Controller Pro, so always off or full.
	e.lt = (wpad_h & WPAD_CLASSIC_BUTTON_FULL_L) || x.classic.l_shoulder > 0.5f ? 0x7FFF : 0;
	e.rt = (wpad_h & WPAD_CLASSIC_BUTTON_FULL_R) || x.classic.r_shoulder > 0.5f ? 0x7FFF : 0;
}

static bool blockHeld;                    // set: the next poll fills the masks
static u32 blockW, blockP;                // WPAD / PAD buttons without effect until released
static bool blockStickW, blockStickP;     // Nunchuk / GameCube stick, until it is back in the middle
static bool blockMouse;                   // the mouse button that clicked "Resume": no touch until released

void ctrls_block_held() { blockHeld = true; }

// Z is a touch and the first button of the chords (ACT_TOUCH_LATE). It touches ZDELAY frames late, so that a chord
// pressed together is no touch; a shorter tap comes after it is released, as long as it was.
enum { ZDELAY = 3 };
static int zHeld, zTap;
static bool zChord;

void ctrls_chord() { if (zHeld <= ZDELAY) zChord = true; }

static bool touchZ(bool z)
{
	if (z) { ++zHeld; zTap = 0; return !zChord && zHeld > ZDELAY; }
	if (zHeld && !zChord && zHeld <= ZDELAY) zTap = zHeld;
	zHeld = 0;
	zChord = false;
	return zTap && zTap--;
}

void process_ctrls_event( u16 *keypad, float nds_screen_size_ratio )
{
	u32 type;
    WPADData *wd_one;
    WPAD_Probe(WPAD_CHAN_ALL, &type);
    wd_one = WPAD_Data(0);

	// USB Gecko / EXI debug-serial input (see gekko_utils/geckoinput.h).
	GECKO_Update();
	// §3.5: advance the transport-agnostic remote-input core in lockstep and
	// fold its level mask in alongside the Gecko's. Self-stubs to 0 without
	// -DDIIS_HARNESS -DHARNESS_INPUT.
	harness_input_update();
	u32 gecko_h = GECKO_ButtonsHeld() | harness_input_held();

	u32 wpad_h = WPAD_ButtonsHeld(0);
	u32 pad_h = PAD_ButtonsHeld(0);
	s32 pad_stickx = PAD_StickX(0);
	s32 pad_sticky = PAD_StickY(0);
	const BtnKind kind = wpadKind();
	const bool classic = kind == BK_CLASSIC;
	if (classic) classicStick(wd_one->exp.classic.ljs, pad_stickx, pad_sticky);

	const bool nunchuk = kind == BK_NUNCHUK;
	if (blockHeld) {
		blockHeld = false;
		blockW = blockP = ~0u;
		blockStickW = blockStickP = true;
		blockMouse = true;
		zHeld = zTap = 0;
	}
	blockW &= wpad_h; wpad_h &= ~blockW;
	blockP &= pad_h | gecko_h; pad_h &= ~blockP; gecko_h &= ~blockP;
	blockStickW = blockStickW && nunchuk && nunchukOut(0.45f);
	blockStickP = blockStickP && (abs(pad_stickx) > 20 || abs(pad_sticky) > 20);
	if (blockStickP) pad_stickx = pad_sticky = 0;
	s32 pad_substickx = PAD_SubStickX(0);
	s32 pad_substicky = PAD_SubStickY(0);
	if (classic) classicStick(wd_one->exp.classic.rjs, pad_substickx, pad_substicky);

	// The buttons (lib_buttons.h), and the sticks as the Control Pad.
	const u32 acts = heldActs(pad_h, wpad_h, kind) | ctrlsWire(gecko_h);
	// (a hold button that is L or R as well, Z with the pak: the right stick stays the game's unless that button touches too)
	const bool stylus = (acts & (ACT_BIT(ACT_TOUCH) | ACT_BIT(ACT_TOUCH_LATE))) != 0 ||
	                    ((acts & ACT_BIT(ACT_HOLD)) && !(addon.sticks && (acts & (ACT_BIT(ACT_L) | ACT_BIT(ACT_R)))));
	u16 keys = acts & ACT_DS_KEYS;
	if (addon.sticks) {
		// They belong to the device in slot 2. Only while a hold or touch button is down the right one moves the stylus: pushed
		// first, the button is no touch, so that the stylus can go somewhere and touch there with the next press.
		findInUse(pad_h | gecko_h, wpad_h, PAD_StickX(0), PAD_StickY(0), PAD_SubStickX(0), PAD_SubStickY(0));
		fillExtPad(pad_h, wpad_h, kind, !(s_padInUse || classic ? blockStickP : blockStickW), !stylus);
		if (stylus && (abs(pad_substickx) > 20 || abs(pad_substicky) > 20)) ctrls_chord();
		if (!stylus) pad_substickx = pad_substicky = 0;
		pad_stickx = pad_sticky = 0;
	}
	motionInput(kind, pad_h | gecko_h, wpad_h, pad_substickx, pad_substicky);
	if (pad_stickx > 20)  keys |= KEYMASK_(KEY_RIGHT);
	if (pad_stickx < -20) keys |= KEYMASK_(KEY_LEFT);
	if (pad_sticky > 20)  keys |= KEYMASK_(KEY_UP);
	if (pad_sticky < -20) keys |= KEYMASK_(KEY_DOWN);
	if (nunchuk && !blockStickW && !addon.sticks) keys |= nunchukKeys();
	*keypad = (*keypad & ~ACT_DS_KEYS) | keys;

	Mic_Blow((acts & ACT_BIT(ACT_MIC)) != 0);

	const bool late = touchZ((acts & ACT_BIT(ACT_TOUCH_LATE)) != 0);
	const WiiPointer &wp = wiiinput_pointer();   // a USB mouse or pen tablet, if one is built in and in use
	blockMouse = blockMouse && wp.touch;
	if ((acts & ACT_BIT(ACT_TOUCH)) || late || (wp.touch && !blockMouse))
		cursor.down = true;
	else if (cursor.down) {
		cursor.click = true;
		cursor.down = false;
	}

	// Cursor movement: C-stick is analog (speed scales with deflection past the
	// dead zone, up to kCursorMaxSpeed DS px per 1/60 s, times up to s_cursorGain:
	// "Cursor speed"); D-pad moves at kCursorMaxSpeed.
	// Scaled by real elapsed time, so the speed doesn't depend on the emulated fps.
	// Sub-pixel motion accumulates so slow pushes still move smoothly.
	{
		static u64 lastTick = 0;
		const u64 now = gettime();
		float dt60 = lastTick ? diff_usec(lastTick, now) * (60.0f / 1000000.0f) : 1.0f;
		lastTick = now;
		if (dt60 > 6.0f) dt60 = 6.0f;   // cap a long stall (pause, load) at 0.1 s
		const float kCursorMaxSpeed = 3.0f, kDead = 20.0f, kFull = 80.0f;
		static float accX = 0.0f, accY = 0.0f;
		auto axis = [&](s32 v) -> float {
			const float a = (float)(v < 0 ? -v : v);
			if (a <= kDead) return 0.0f;
			const float t = a >= kFull ? 1.0f : (a - kDead) / (kFull - kDead);
			return (v < 0 ? -t : t) * kCursorMaxSpeed;
		};
		float dx = axis(pad_substickx), dy = -axis(pad_substicky);
		// The faster speeds grow with the square of how far out the stick is: a small push aims as finely as ever.
		// One factor for both axes, so the setting does not bend the direction.
		const float r = sqrtf((float)(pad_substickx * pad_substickx + pad_substicky * pad_substicky));
		const float t = r <= kDead ? 0.0f : r >= kFull ? 1.0f : (r - kDead) / (kFull - kDead);
		const float gain = 1.0f + (s_cursorGain - 1.0f) * t * t;
		dx *= gain; dy *= gain;
		// Not with a Classic Controller: some adapters report its D-pad as the Wiimote's too.
		// Nor with a button that is mapped to something, or is the Control Pad.
		const u32 wd = classic ? 0 : wpad_h & ~btnUsed(s_map, kind) & ~(addon.sticks ? btnDpad(s_map, kind) : 0);
		if (wd & WPAD_BUTTON_LEFT)  dx = -kCursorMaxSpeed;
		if (wd & WPAD_BUTTON_RIGHT) dx =  kCursorMaxSpeed;
		if (wd & WPAD_BUTTON_UP)    dy = -kCursorMaxSpeed;
		if (wd & WPAD_BUTTON_DOWN)  dy =  kCursorMaxSpeed;
		if (dx == 0.0f) accX = 0.0f;
		if (dy == 0.0f) accY = 0.0f;
		accX += dx * dt60; accY += dy * dt60;
		const long mx = (long)accX, my = (long)accY;   // truncates toward zero
		cursor.x += mx; cursor.y += my;
		cursor.moved = mx || my;
		accX -= mx; accY -= my;
	}

	// WiiMote cursor co-ords. ir.x/ir.y come back in Wii video-mode pixel
	// space (see WPAD_SetVRes() in main.cpp), while cursor.x/y are DS
	// touch-screen coordinates (0..255 x 0..191) -- invert the quad
	// placement transform from do_screen_layout()/draw_thread() to convert.
	// Previously this assigned ir.x/ir.y straight into cursor.x/y: on any
	// layout where the touch quad isn't pinned to the TV's top-left corner
	// (i.e. every normal layout) that clamps to a fixed corner regardless of
	// where the pointer actually is, and it did so unconditionally every
	// frame -- silently overwriting whatever the GC C-stick/D-pad path above
	// had just set, which is why neither input method appeared to move the
	// cursor at all.
	int ox, oy;
	float sx, sy;
	cursorSpace(ox, oy, sx, sy);
	if (wd_one->ir.valid && sx != 0.0f && sy != 0.0f){
		// The pointer spans the XFB_W-wide line, the canvas is its middle 640 (as in gui_screen.cpp).
		signed long ir_x = (signed long)floorf((wd_one->ir.x - XFB_PAD - ox) / sx);
		signed long ir_y = (signed long)floorf((wd_one->ir.y - oy) / sy);
		// It trembles by a pixel or so: that is no movement.
		static float hx, hy;
		if (fabsf(wd_one->ir.x - hx) + fabsf(wd_one->ir.y - hy) >= 5.0f) {
			hx = wd_one->ir.x; hy = wd_one->ir.y;
			cursor.moved = true;
		}
		cursor.x = ir_x;   // anywhere on the TV; set_cursor_coord() bounds it
		cursor.y = ir_y;
	}

	if (wp.used) {
		// It moves the cursor the way the stick does, and a tablet puts it where the pen is on the touch screen. The Wii
		// Remote's pointer above has set the cursor already, so it comes last: the device in the hand wins.
		if (wp.abs) {
			cursor.x = (long)(wp.ax * 256.0f);
			cursor.y = (long)(wp.ay * 192.0f);
			cursor.moved = true;
		} else if ((wp.dx || wp.dy) && sx != 0.0f && sy != 0.0f) {
			// TV pixels to DS touch-screen pixels, so that the cursor follows the hand on any layout.
			static float mx, my;
			mx += wp.dx / sx; my += wp.dy / sy;
			const long ix = (long)mx, iy = (long)my;
			cursor.x += ix; cursor.y += iy;
			mx -= ix; my -= iy;
			cursor.moved = true;
		}
	}
	cursor.used = stylus || cursor.moved || wd_one->ir.valid || wp.used;

	set_cursor_coord( cursor.x, cursor.y );  

}

