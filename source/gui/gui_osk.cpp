/*
 * The on-screen keyboard (libwiiosk, the Wii system keyboard's look and layouts) for typing in the menu.
 * guiTextEntry() opens it over the current screen; the keyboard is drawn by the GUI's overlay hook, on the
 * whole 640x480 screen after the canvas, and the pointer is drawn over it as everywhere in the menu.
 *
 * Controls (the menu's buttons, so every controller that is a menu controller types):
 *   A press the key under the focus or the pointer   B Backspace   D-pad / stick move the focus
 *   + (GC pad: Start) OK   - (Z) Shift   1 / X, 2 / Y move the text cursor   L More   R Space
 *   Home, or Z + Start on a GC pad: cancel
 * A USB keyboard types, with Enter, Esc, Backspace, Delete, the arrow keys, Home and End.
 */
#include <string.h>
#include <string>
#include <vector>
#include <wiiosk.h>

#include "gui.h"
#include "../xfb.h"

namespace {

osk_keyboard *s_osk;   // drawn by the overlay, owned by the screen on top

void drawOverlay()
{
	if (s_osk) OSK_Draw(s_osk);
}

void noSound(osk_keyboard *, osk_sound, void *) {}   // (no ASND: the menu has its own audio)

// The menu's buttons as the keyboard's.
u32 oskButtons(u32 b, bool held)
{
	// Home, or Z + Start (which has + and - in it too): cancel, and nothing else.
	if (b & (GUI_BTN_HOME | GUI_BTN_MENU)) return OSK_BTN_CANCEL;
	u32 o = 0;
	if (b & GUI_BTN_A) o |= OSK_BTN_SELECT;
	if (b & GUI_BTN_B) o |= OSK_BTN_BACKSPACE | OSK_BTN_REVERSE;
	if (b & GUI_BTN_PLUS) o |= OSK_BTN_CONFIRM;
	if (b & GUI_BTN_MINUS) o |= OSK_BTN_SHIFT;
	if (b & GUI_BTN_X) o |= OSK_BTN_CARET_LEFT;
	if (b & GUI_BTN_Y) o |= OSK_BTN_CARET_RIGHT;
	if (b & GUI_BTN_L) o |= OSK_BTN_ALT;
	if (b & GUI_BTN_R) o |= OSK_BTN_SPACE;
	// The menu repeats the directions in `down` itself; the keyboard repeats what it finds held.
	if (!held) {
		if (b & GUI_BTN_UP) o |= OSK_BTN_UP;
		if (b & GUI_BTN_DOWN) o |= OSK_BTN_DOWN;
		if (b & GUI_BTN_LEFT) o |= OSK_BTN_LEFT;
		if (b & GUI_BTN_RIGHT) o |= OSK_BTN_RIGHT;
	}
	return o;
}

class TextEntryScreen : public GuiScreen {
public:
	TextEntryScreen(const char *title, const char *initial, unsigned maxChars, GuiTextDone done, void *user)
	    : maxChars(maxChars ? maxChars : OSK_MAX_CHARS), done(done), user(user), usb(false)
	{
		osk_config cfg;
		memset(&cfg, 0, sizeof(cfg));   // no dictionary: none of their data is linked, and a game title is not a sentence
		cfg.title = title;
		cfg.initial = initial;
		cfg.max_chars = this->maxChars;
		cfg.layout = OSK_SystemLayout();
		// The menu's own pointer is drawn over the keyboard; 16:9 as the menu is.
		cfg.flags = OSK_FLAG_NO_POINTER | OSK_FLAG_NO_DICTIONARY | OSK_FLAG_FORCE_4_3 | (tvWide() ? OSK_FLAG_WIDESCREEN : 0);
		cfg.screen_width = 640;
		cfg.screen_height = 480;
		cfg.on_sound = noSound;
		osk = OSK_Create(&cfg);
		usb = OSK_InitUSBKeyboard();
		s_osk = osk;
		guiSetOverlay(drawOverlay);
	}
	~TextEntryScreen()
	{
		guiSetOverlay(NULL);
		s_osk = NULL;
		if (usb) OSK_ShutdownUSBKeyboard();
		if (osk) OSK_Destroy(osk);
	}

	bool raw() const { return true; }       // the keyboard reads the buttons itself
	bool opaque() const { return false; }   // the menu stays under it, dimmed by the keyboard

	void update(const GuiInput &in)
	{
		if (!osk) { finish(false); return; }
		osk_input oi;
		OSK_ReadInput(&oi, -1, -1);   // only the USB keyboard: the controllers come from the menu's buttons
		oi.down |= oskButtons(in.down, false);
		oi.held |= oskButtons(in.held, true);
		if (in.pointerOn) {
			// canvas -> the 640x480 screen (16:9: the canvas is the middle 480 of it, 1.5 per pixel)
			oi.pointer_valid = true;
			oi.pointer_x = tvWide() ? in.px * 1.5f + 80 : in.px * 640.0f / GUI_W;
			oi.pointer_y = in.py * 480.0f / GUI_H;
		}
		const osk_status st = OSK_Update(osk, &oi);
		if (st != OSK_STATUS_EDITING) finish(st == OSK_STATUS_DONE);
	}

	void draw() {}   // the overlay draws it

private:
	osk_keyboard *osk;
	unsigned maxChars;
	GuiTextDone done;
	void *user;
	bool usb;
	bool closed = false;

	void finish(bool ok)
	{
		if (closed) return;
		closed = true;
		std::vector<char> text(4 * (size_t)maxChars + 1, 0);   // (a code point is up to 4 bytes)
		if (ok && osk) OSK_CopyText(osk, &text[0], text.size());
		guiPop();
		if (done) done(&text[0], ok, user);
	}
};

}   // namespace

void guiTextEntry(const char *title, const char *initial, unsigned maxChars, GuiTextDone done, void *user)
{
	guiPush(new TextEntryScreen(title, initial, maxChars, done, user));
}
