/****************************************************************************
 * DiiS - gui_update.cpp
 *
 * The popup over the library when a newer release is out (update/diis_update.h):
 * "A: Update now  B: Later", the download's progress (B cancels), and "Updated" at
 * the end, after which DiiS leaves for the loader. The logic is libwiiupdate's
 * (WIIUPDATE_Popup()); this draws its box.
 ***************************************************************************/
#include <string.h>
#include <wiiuse/wpad.h>
#include <wiiupdate.h>
#include "gui_internal.h"
#include "gui_menu.h"

class UpdateScreen : public GuiScreen {
public:
	UpdateScreen() { memset(&pop, 0, sizeof pop); pop.title = ""; pop.detail = ""; pop.hint = ""; pop.progress = -1; }
	bool raw() const { return true; }          // while it is up it has the buttons (B cancels a download; Home does too)
	bool opaque() const { return false; }
	void update(const GuiInput &in)
	{
		u32 w = 0;
		if (in.down & GUI_BTN_A) w |= WPAD_BUTTON_A;
		if (in.down & (GUI_BTN_B | GUI_BTN_HOME)) w |= WPAD_BUTTON_B;
		const int st = WIIUPDATE_Popup(w, &pop);
		if (st == WIIUPDATE_POPUP_EXIT) guiQuit(GUI_EXIT);   // installed: the menu's caller leaves for the loader
		else if (st == WIIUPDATE_POPUP_CLOSED) guiPop();     // (this screen is gone)
	}
	void draw()
	{
		const GuiRect b(30, 76, 260, 88);
		guiDialogBox(b);   // (over the library, which is drawn below it)
		guiText(GUI_FONT_TITLE, b.x + 16, b.y + 10, pop.title, GUI_COL_TEXT_LIGHT);
		const int h = guiTextWrap(GUI_FONT_BODY, GuiRect(b.x + 16, b.y + 36, b.w - 32, 28), pop.text, GUI_COL_TEXT_LIGHT);
		if (pop.detail[0])
			guiTextWrap(GUI_FONT_BODY, GuiRect(b.x + 16, b.y + 38 + h, b.w - 32, 14), pop.detail, GUI_COL_DIM);
		if (pop.progress >= 0) {
			const GuiRect bar(b.x + 16, b.y + 56, b.w - 32, 8);
			guiRect(bar, guiRgba(60, 60, 60));
			guiRect(GuiRect(bar.x, bar.y, bar.w * (pop.progress > 100 ? 100 : pop.progress) / 100, bar.h), GUI_COL_ACCENT);
		}
		guiText(GUI_FONT_BODY, b.x + b.w / 2, b.y + 68, pop.hint, GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
	}
private:
	wiiupdate_popup pop;
};

GuiScreen *newUpdateScreen() { return new UpdateScreen; }
