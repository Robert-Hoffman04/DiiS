/****************************************************************************
 * DiiS - lib_buttons.h
 *
 * What every button does in a game: one table, controller x action -> button(s). ctrlssdl.cpp reads the controllers through
 * it, the Controls page (gui_ingame.cpp) shows and changes it, library.cpp keeps it. No libogc here (tools/library-test);
 * the button bits are libogc's PAD_* and WPAD_* (checked in ctrlssdl.cpp). Sticks, pointer and HOME are not in it.
 ***************************************************************************/
#ifndef DIIS_LIB_BUTTONS_H
#define DIIS_LIB_BUTTONS_H

#include <stdint.h>
#include <string>

// The _PAK kinds: the same controller while a device in slot 2 has the sticks (the Controller Pak), with its own table.
enum BtnKind { BK_GC, BK_CLASSIC, BK_WIIMOTE, BK_NUNCHUK, BK_GC_PAK, BK_CLASSIC_PAK, BK_N };
inline BtnKind btnBase(BtnKind k) { return k == BK_GC_PAK ? BK_GC : k == BK_CLASSIC_PAK ? BK_CLASSIC : k; }   // the controller itself

enum BtnAct {
	// the DS keys, in the order of ds_keys (ctrlssdl.h)
	ACT_A, ACT_B, ACT_SELECT, ACT_START, ACT_RIGHT, ACT_LEFT, ACT_UP, ACT_DOWN, ACT_R, ACT_L, ACT_X, ACT_Y,
	ACT_TOUCH, ACT_MIC, ACT_LAYOUT, ACT_CURSOR,
	ACT_SKIP_MORE, ACT_SKIP_LESS,   // frame skip
	ACT_HOLD,                       // + Start: menu, + L / R: quick save / load, + L + R: quit
	ACT_N,
	ACT_TOUCH_LATE,                 // (results only) the touch, by a button that is also ACT_HOLD
	ACT_MENU                        // (results only) Z + Start, where the table has no such chord
};
#define ACT_BIT(a) (1u << (a))
#define ACT_DS_KEYS 0xFFFu

struct BtnMap {
	uint32_t b[BK_N][ACT_N];        // button bits, any of them does it; 0: no button
	BtnMap();                       // the defaults
	bool isDefault(BtnKind k) const;
	void setDefault(BtnKind k);
	void copy(BtnKind k, const BtnMap &from);
};

// The actions (ACT_BIT) of what is held / newly pressed. pad: PAD_*; wpad: WPAD_*, a controller of `kind` (not BK_GC).
uint32_t btnHeld(const BtnMap &m, uint32_t pad, uint32_t wpad, BtnKind kind);
uint32_t btnDown(const BtnMap &m, uint32_t padHeld, uint32_t padDown, uint32_t wpadHeld, uint32_t wpadDown, BtnKind kind);
uint32_t btnUsed(const BtnMap &m, BtnKind k);      // the buttons that do something

// The table to play with: the _PAK ones in the places of theirs while a device in slot 2 has the sticks.
BtnMap btnEffective(const BtnMap &m, bool sticks);

// DS L, R and Start as the hotkeys take them (hold + L / R / Start). L and R are where they are without the pak (the pak moves
// DS R to the hold button and leaves the triggers to the game), and no hold button counts: one button that is both hold and R
// is not that chord.
uint32_t btnChordHeld(const BtnMap &m, const BtnMap &eff, uint32_t pad, uint32_t wpad, BtnKind kind);
uint32_t btnChordDown(const BtnMap &m, const BtnMap &eff, uint32_t padHeld, uint32_t padDown, uint32_t wpadHeld, uint32_t wpadDown, BtnKind kind);

// The D-pad while the sticks belong to the device in slot 2 (ADDONINTERFACE::sticks), so that nothing else is the Control Pad.
// It is that then; what the table has on it (DiiS's jobs, Select by default) needs the hold button. Not a direction the player gave
// a DS key, the touch or the hold button, nor one that does something on the Nunchuk's Wiimote. Not the Wiimote alone: it has no stick.
uint32_t btnDpad(const BtnMap &m, BtnKind k);      // the directions it is so for
// Those of them that do not do what the table says now. chord (kept by the caller, 0 at first): pressed while hold was held, until released.
uint32_t btnDpadOff(const BtnMap &m, BtnKind k, uint32_t held, uint32_t down, uint32_t &chord);
uint32_t btnDpadKeys(const BtnMap &m, BtnKind k, uint32_t held, uint32_t off);   // the Control Pad (ACT_BIT)
uint32_t btnDpadBit(BtnKind k, int a);             // the direction of ACT_RIGHT .. ACT_DOWN

uint32_t btnMappable(BtnKind k);                   // the buttons that can be used

// Gives action a the button b (one bit). Nothing else changes: a button may do any number of things.
// add: a keeps what it has as well.
void btnAssign(BtnMap &m, BtnKind k, int a, uint32_t b, bool add = false);

const char *btnKindName(BtnKind k);                // "GameCube controller"
std::string btnNames(BtnKind k, uint32_t buttons, const char *sep);   // "ZL or ZR", "-" for none

// One line of config.ini / game.ini per controller: "A:B B:A", what is not the default ("Default" if nothing).
const char *btnIniKey(BtnKind k);                  // "buttons_gamecube"
std::string btnToIni(const BtnMap &m, BtnKind k);
// A line that is broken anywhere is the default as a whole (false): half a swap would lose a button.
bool btnFromIni(BtnMap &m, BtnKind k, const std::string &s);

#endif // DIIS_LIB_BUTTONS_H
