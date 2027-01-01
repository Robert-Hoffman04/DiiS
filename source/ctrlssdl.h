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

#ifndef CTRLSSDL_H
#define CTRLSSDL_H

#include <stdio.h>
#include <stdlib.h>
//#include <pthread.h>
#include <wiiuse/wpad.h>
#include "MMU.h"

#include "types.h"
#include "library/lib_buttons.h"
#include "gekko_utils/geckoinput.h"

#define ADD_KEY(keypad,key) ( (keypad) |= (key) )
#define RM_KEY(keypad,key) ( (keypad) &= ~(key) )
#define KEYMASK_(k)	(1 << (k))
#define JOY_AXIS_(k)    (((k)+1) << 8)

enum ds_keys {
	KEY_A = 0,
	FIRST_KEY = KEY_A,
	KEY_B,
	KEY_SELECT,
	KEY_START,
	KEY_RIGHT,
	KEY_LEFT,
	KEY_UP,
	KEY_DOWN,
	KEY_R,
	KEY_L,
	KEY_X,
	KEY_Y,
	LAST_KEY = KEY_Y,
	KEY_DEBUG,
	KEY_BOOST,
	NB_KEYS
};

#ifdef HW_RVL

#define GetInput( Wiimote, GC, Classic ) \
	Input(WPAD_BUTTON_##Wiimote, PAD_BUTTON_##GC, WPAD_CLASSIC_BUTTON_##Classic)

#define Input( Wiimote, GC, Classic ) \
	((WPAD_ButtonsDown(0) & Wiimote) || (PAD_ButtonsDown(0) & GC) || (WPAD_ButtonsDown(0) & Classic) || (GECKO_ButtonsDown() & (GC)))

#define GetHeld( Wiimote, GC, Classic ) \
	Held(WPAD_BUTTON_##Wiimote, PAD_BUTTON_##GC, WPAD_CLASSIC_BUTTON_##Classic)

#define Held( Wiimote, GC, Classic ) \
	((WPAD_ButtonsHeld(0) & Wiimote) || (PAD_ButtonsHeld(0) & GC) || (WPAD_ButtonsHeld(0) & Classic) || (GECKO_ButtonsHeld() & (GC)))

#else	//!HW_RVL

#define GetInput(Wiimote, GC, Classic) \
		Input(PAD_BUTTON_##GC)

#define Input(GC) \
	(PAD_ButtonsDown(0) & GC)

#define GetHeld(Wiimote, GC, Classic) \
		Held(PAD_BUTTON_##GC)

#define Held(GC) \
	(PAD_ButtonsHeld(0) & GC)

#endif	//HW_RVL

/* Keypad key names */
extern const char *key_names[NB_KEYS];
/* Number of detected joypads */
extern u16 nbr_joy;

#ifndef GTK_UI
struct cursor_status{
  signed long x;
  signed long y;
  bool click;
  bool down;
  bool moved;   // by the stick, the D-pad or the pointer, this frame
  bool used;    // a hold or touch button is down, a Wiimote points at the TV, or it moved
};

extern cursor_status cursor;

// The cursor's pixels (DS touch-screen pixels from its top left corner) on the 640x480 canvas:
// canvas = origin + cursor * scale. GBA games have no touch screen: 2x2 canvas pixels (16:9: 1.5x2) from the canvas's corner.
void cursorSpace(int &ox, int &oy, float &sx, float &sy);

#endif // !GTK_UI

BOOL init_joy( void);
void uninit_joy( void);
void set_joy_keys(const u16 joyCfg[]);
void set_kb_keys(const u16 kbCfg[]);
u16 get_set_joy_key(int index);
void get_set_joy_axis(int index, int index_opp);
void update_keypad(u16 keys);
u16 get_keypad( void);
u16 lookup_key (u16 keyval);
u16 lookup_joy_key (u16 keyval);
void process_ctrls_event( u16 *keypad, float nds_screen_size_ratio);
// The controller in use, for a device in slot 2 (addons.h): sticks and triggers as of the last process_ctrls_event().
struct ExtPad;
const ExtPad &ctrlsExtPad();
// The motor of the controller in use. Returns at once; stays as it is until the next call.
void ctrlsRumble(bool on);
// What is held now does not reach the game until it is let go (the in-game menu closed with it).
void ctrls_block_held();
// The hold button (Z) began a chord (+ Start / L / R): it is not a touch, if none has begun yet.
void ctrls_chord();
// While a device in slot 2 has the sticks: a D-pad direction was just pressed with the hold button held (btnDpad()).
bool ctrlsDpadChord();
// The buttons in use (libButtons()).
void ctrlsSetMap(const BtnMap &m);
// "Cursor speed": what a stick pushed all the way moves the cursor by, times the slow speed (small pushes stay slow).
void ctrlsSetCursorGain(float gain);
// The actions (ACT_BIT, lib_buttons.h) of the buttons held / newly pressed, all controllers.
u32 ctrlsHeld();
// DS L, R and Start as the hotkeys take them, held / newly pressed (lib_buttons.h btnChordHeld()).
u32 ctrlsChordHeld();
u32 ctrlsChordDown();
u32 ctrlsDown();
// The same for PAD_* bits that come over a wire (USB Gecko, harness): always the default ones, so that scripts work with any mapping.
u32 ctrlsWire(u32 pad);
// The GameCube controller's buttons held (PAD_*), a Classic Controller's among them. For DiiS's menus, whose buttons are fixed.
u32 ctrlsPadHeld();
// The Nunchuk's stick: x right, y up, 1 = full deflection (stick.h). Only while a Nunchuk is plugged in.
void ctrlsNunchuk(float &x, float &y);
// For the Controls page: the controller a button is held on, and the button just pressed on one of a kind (0: none).
BtnKind ctrlsInHand();
u32 ctrlsPressed(BtnKind k);
void process_joystick_events( u16 *keypad);

#endif /* CTRLSSDL_H */
