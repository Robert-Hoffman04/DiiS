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
#include "harness/harness.h"
#include "saves.h"
#include "SPU.h"
#include "NDSSystem.h"
#include "mic.h"
#include "xfb.h"

cursor_status cursor;

// Bottom (touch) screen quad geometry, set by do_screen_layout() in main.cpp
// (FrontEnd.h). WPAD_SetVRes() reports the IR pointer in full Wii video-mode
// pixel space, not DS touch-screen space, so the IR override below has to
// invert the same transform draw_thread() uses to place the quad.
extern int bottomX, bottomY;
extern float scalex, scaley;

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
  ox = gba ? 0 : bottomX; oy = gba ? 0 : bottomY;
  sx = gba ? 2.0f : scalex; sy = gba ? 2.0f : scaley;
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
  long xmin = -ox, xmax = 255, ymin = -oy, ymax = 191;
  if (sx > 0.0f) xmax = (long)(640.0f / sx) - ox - 1;
  if (sy > 0.0f) ymax = (long)(480.0f / sy) - oy - 1;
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

/* Nunchuk specific: its stick as the DS's Control Pad, in KEYMASK_ bits */
static u16 nunchukKeys(const joystick_t &js)
{
	u16 k = 0;
	if (js.mag >= 0.9)
	{
		if (js.ang >= 270-45 && js.ang <= 270+45) k |= KEYMASK_(KEY_LEFT);
		if (js.ang >= 90-45 && js.ang <= 90+45)   k |= KEYMASK_(KEY_RIGHT);
		if (js.ang >= 360-45 || js.ang <= 45)     k |= KEYMASK_(KEY_UP);
		if (js.ang >= 180-45 && js.ang <= 180+45) k |= KEYMASK_(KEY_DOWN);
		if (js.ang >= 315-20 && js.ang <= 315+20) k |= KEYMASK_(KEY_LEFT) | KEYMASK_(KEY_UP);
		if (js.ang >= 45-20 && js.ang <= 45+20)   k |= KEYMASK_(KEY_RIGHT) | KEYMASK_(KEY_UP);
		if (js.ang >= 135-20 && js.ang <= 135+20) k |= KEYMASK_(KEY_RIGHT) | KEYMASK_(KEY_DOWN);
		if (js.ang >= 225-20 && js.ang <= 225+20) k |= KEYMASK_(KEY_LEFT) | KEYMASK_(KEY_DOWN);
	}
	return k;
}

// lib_buttons.h has libogc's bits and the order of ds_keys, without their headers.
static_assert(PAD_BUTTON_A == 0x100 && PAD_BUTTON_START == 0x1000 && PAD_TRIGGER_Z == 0x10 && PAD_TRIGGER_L == 0x40 && PAD_BUTTON_LEFT == 1 && PAD_BUTTON_UP == 8, "PAD_*");
static_assert(WPAD_BUTTON_A == 8 && WPAD_BUTTON_PLUS == 0x1000 && WPAD_BUTTON_HOME == 0x80 && WPAD_BUTTON_UP == 0x800 && WPAD_NUNCHUK_BUTTON_C == 0x20000, "WPAD_*");
static_assert(WPAD_CLASSIC_BUTTON_A == 0x100000 && WPAD_CLASSIC_BUTTON_ZL == 0x800000 && WPAD_CLASSIC_BUTTON_PLUS == 0x4000000 && WPAD_CLASSIC_BUTTON_RIGHT == 0x80000000u, "WPAD_CLASSIC_*");
static_assert((int)ACT_A == KEY_A && (int)ACT_SELECT == KEY_SELECT && (int)ACT_RIGHT == KEY_RIGHT && (int)ACT_DOWN == KEY_DOWN && (int)ACT_R == KEY_R && (int)ACT_Y == KEY_Y, "ds_keys");

static BtnMap s_map;
void ctrlsSetMap(const BtnMap &m) { s_map = m; }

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
		{ PAD_BUTTON_LEFT, ACT_BIT(ACT_LEFT) | ACT_BIT(ACT_CONSOLE) }, { PAD_BUTTON_RIGHT, ACT_BIT(ACT_RIGHT) | ACT_BIT(ACT_CURSOR) },
	};
	u32 r = 0;
	if (p)
		for (const auto &m : kMap) if (p & m.pad) r |= m.act;
	return r;
}

u32 ctrlsHeld() { return btnHeld(s_map, PAD_ButtonsHeld(0), WPAD_ButtonsHeld(0), wpadKind()) | ctrlsWire(GECKO_ButtonsHeld()); }
u32 ctrlsDown() { return btnDown(s_map, PAD_ButtonsHeld(0), PAD_ButtonsDown(0), WPAD_ButtonsHeld(0), WPAD_ButtonsDown(0), wpadKind()); }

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

static bool blockHeld;                    // set: the next poll fills the masks
static u32 blockW, blockP;                // WPAD / PAD buttons without effect until released
static bool blockStickW, blockStickP;     // Nunchuk / GameCube stick, until it is back in the middle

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
		zHeld = zTap = 0;
	}
	blockW &= wpad_h; wpad_h &= ~blockW;
	blockP &= pad_h | gecko_h; pad_h &= ~blockP; gecko_h &= ~blockP;
	blockStickW = blockStickW && nunchuk && wd_one->exp.nunchuk.js.mag >= 0.5f;
	blockStickP = blockStickP && (abs(pad_stickx) > 20 || abs(pad_sticky) > 20);
	if (blockStickP) pad_stickx = pad_sticky = 0;
	s32 pad_substickx = PAD_SubStickX(0);
	s32 pad_substicky = PAD_SubStickY(0);
	if (classic) classicStick(wd_one->exp.classic.rjs, pad_substickx, pad_substicky);

	// The buttons (lib_buttons.h), and the sticks as the Control Pad.
	const u32 acts = btnHeld(s_map, pad_h, wpad_h, kind) | ctrlsWire(gecko_h);
	u16 keys = acts & ACT_DS_KEYS;
	if (pad_stickx > 20)  keys |= KEYMASK_(KEY_RIGHT);
	if (pad_stickx < -20) keys |= KEYMASK_(KEY_LEFT);
	if (pad_sticky > 20)  keys |= KEYMASK_(KEY_UP);
	if (pad_sticky < -20) keys |= KEYMASK_(KEY_DOWN);
	if (nunchuk && !blockStickW) keys |= nunchukKeys(wd_one->exp.nunchuk.js);
	*keypad = (*keypad & ~ACT_DS_KEYS) | keys;

	Mic_Blow((acts & ACT_BIT(ACT_MIC)) != 0);

	const bool late = touchZ((acts & ACT_BIT(ACT_TOUCH_LATE)) != 0);
	if ((acts & ACT_BIT(ACT_TOUCH)) || late)
		cursor.down = true;
	else if (cursor.down) {
		cursor.click = true;
		cursor.down = false;
	}

	// Cursor movement: C-stick is analog (speed scales with deflection past the
	// dead zone, up to kCursorMaxSpeed DS px per 1/60 s); D-pad moves at full speed.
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
		// Not with a Classic Controller: some adapters report its D-pad as the Wiimote's too.
		// Nor with a button that is mapped to something.
		const u32 wd = classic ? 0 : wpad_h & ~btnUsed(s_map, kind);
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
		signed long ir_x = (signed long)((wd_one->ir.x - XFB_PAD) / sx) - ox;
		signed long ir_y = (signed long)(wd_one->ir.y / sy) - oy;
		// It trembles by a pixel or so: that is no movement.
		static float hx, hy;
		if (fabsf(wd_one->ir.x - hx) + fabsf(wd_one->ir.y - hy) >= 5.0f) {
			hx = wd_one->ir.x; hy = wd_one->ir.y;
			cursor.moved = true;
		}
		cursor.x = ir_x;   // anywhere on the TV; set_cursor_coord() bounds it
		cursor.y = ir_y;
	}

	set_cursor_coord( cursor.x, cursor.y );  

}

