/****************************************************************************
 * DiiS - gui_update.cpp
 *
 * The popup over the library when a newer release is out (update/diis_update.h),
 * styled to match DiiS's standard message box (ConfirmBox in gui_ingame.cpp):
 * auto-sized dialog box with focusable buttons ("Update now" / "Later",
 * "Cancel" during download, "OK" at the end).
 ***************************************************************************/
#include <string.h>
#include <string>
#include <wiiuse/wpad.h>
#include <wiiupdate.h>
#include "gui_internal.h"
#include "gui_menu.h"

class UpdateScreen : public GuiScreen {
public:
	UpdateScreen() : lastMode(-1), pending(0)
	{
		memset(&pop, 0, sizeof pop);
		pop.title = ""; pop.detail = ""; pop.hint = ""; pop.progress = -1;
	}
	bool opaque() const { return false; }
	bool back() { return false; }   // B is the popup's: update() closes it (a second pop would take the library with it)

	void enter() { syncLayout(true); }

	void update(const GuiInput &in)
	{
		u32 w = pending;
		pending = 0;
		// A message with only OK: WIIUPDATE_Popup() leaves "installed" on A alone, so B and HOME press OK too.
		if (in.down & (GUI_BTN_B | GUI_BTN_HOME)) w |= curMode() == 2 ? WPAD_BUTTON_A : WPAD_BUTTON_B;
		const int st = WIIUPDATE_Popup(w, &pop);
		if (st == WIIUPDATE_POPUP_EXIT) { guiQuit(GUI_EXIT); return; }
		if (st == WIIUPDATE_POPUP_CLOSED) { guiPop(); return; }
		syncLayout(false);
	}

	void activate(int id)
	{
		if (id == 1 || curMode() == 2) pending |= WPAD_BUTTON_A;   // Update now, or OK
		else         pending |= WPAD_BUTTON_B;
	}

	void draw()
	{
		guiDialogBox(box);
		const int in = BOX_W - 2 * PAD;
		const int textY = box.y + 12;
		const int textH = guiTextWrap(GUI_FONT_BODY, GuiRect(box.x + PAD, textY, in, box.h - 12 - 14 - BUTTON_H), body.c_str(), GUI_COL_TEXT_LIGHT);
		if (pop.progress >= 0) {
			const int p = pop.progress > 100 ? 100 : pop.progress;
			const GuiRect bar(box.x + PAD, textY + textH + 8, in, BAR_H);
			guiRect(bar, guiRgba(60, 60, 60));
			guiRect(GuiRect(bar.x, bar.y, bar.w * p / 100, bar.h), GUI_COL_ACCENT);
		}
		if (!yes.empty()) guiButton(focus.screenRect(1), yes.c_str(), true);
		guiButton(focus.screenRect(0), no.c_str(), false);
		guiFocusFrame(focus.highlight());
	}

private:
	enum { BOX_W = 260, PAD = 16, BUTTON_H = 20, BAR_H = 8 };
	static int buttonW(const std::string &s)
	{
		const int w = guiTextWidth(GUI_FONT_BODY, s.c_str()) + 24;
		return w < 96 ? 96 : w;
	}

	int curMode() const
	{
		if (pop.progress >= 0) return 1;                 // downloading: Cancel only
		if (pop.hint && strstr(pop.hint, "Later")) return 0;   // prompt: Update now / Later
		return 2;                                        // finished / error: OK
	}

	void syncLayout(bool force)
	{
		std::string b;
		if (pop.title && pop.title[0]) { b += pop.title; b += "\n"; }
		if (pop.text && pop.text[0])   { b += pop.text; }
		if (pop.detail && pop.detail[0]) { if (!b.empty()) b += "\n"; b += pop.detail; }
		const int mode = curMode();
		if (!force && mode == lastMode && b == body) return;
		body = b;
		lastMode = mode;

		if (mode == 0)      { yes = "Update now"; no = "Later"; }
		else if (mode == 1) { yes.clear();        no = "Cancel"; }
		else                { yes.clear();        no = "OK"; }

		const int in = BOX_W - 2 * PAD;
		const int wy = yes.empty() ? 0 : buttonW(yes), wn = buttonW(no);
		const bool stack = !yes.empty() && wy + GUI_GAP + wn > in;
		const int textH = guiTextHeight(GUI_FONT_BODY, in, body.c_str());
		const int barExtra = (mode == 1) ? (8 + BAR_H) : 0;
		int h = 12 + textH + barExtra + 12 + (stack ? 2 * BUTTON_H + GUI_GAP : BUTTON_H) + 14;
		h = h < 80 ? 80 : h > GUI_H - 8 ? GUI_H - 8 : (h + 1) & ~1;
		box = GuiRect((GUI_W - BOX_W) / 2, (GUI_H - h) / 2 & ~1, BOX_W, h);

		const int y = box.y + box.h - 14 - BUTTON_H, x = box.x + PAD;
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		if (!yes.empty()) focus.add(g, 1, GuiRect(x, stack ? y - BUTTON_H - GUI_GAP : y, stack ? in : wy, BUTTON_H));
		focus.add(g, 0, stack ? GuiRect(x, y, in, BUTTON_H) : GuiRect(yes.empty() ? box.x + (BOX_W - wn) / 2 : x + in - wn, y, wn, BUTTON_H));
		focus.setFocus(0, true);
	}

	wiiupdate_popup pop;
	GuiRect box;
	std::string body, yes, no;
	int lastMode;
	u32 pending;
};

GuiScreen *newUpdateScreen() { return new UpdateScreen; }
