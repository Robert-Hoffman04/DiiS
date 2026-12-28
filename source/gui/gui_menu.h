/****************************************************************************
 * DiiS - gui_menu.h
 *
 * Shared between the menu's screens: gui_library.cpp (Library, game panel) and
 * gui_settings.cpp (Settings, folder picker, About).
 ***************************************************************************/
#ifndef DIIS_GUI_MENU_H
#define DIIS_GUI_MENU_H

#include <functional>
#include "gui.h"
#include "../library/library.h"

static inline void menuBackground()
{
	guiDsBackground();
}

// The top bar: "DiiS" and the screen's title, light on the bar.
static inline void menuHeader(const char *title)
{
	const GuiRect bar(8, GUI_SAFE_Y, GUI_W - 16, GUI_TOPBAR_H - GUI_SAFE_Y - 1);
	guiTopBar();
	const int w = guiTextWidth(GUI_FONT_BODY, "DiiS");
	guiTextBox(GUI_FONT_BODY, bar, "DiiS", GUI_COL_TEXT_LIGHT);
	if (title)
		guiTextBox(GUI_FONT_BODY, GuiRect(bar.x + w + 8, bar.y, bar.w - w - 8, bar.h), title, guiRgba(210, 222, 230));
}

// The scroll bar right of a focus group whose rows do not all fit (gui_ingame.cpp). dy: the page is drawn that much lower.
void menuScrollBar(const GuiFocus &f, int group, GuiColor track = guiRgba(90, 90, 90), int dy = 0);

// gui_cheats.cpp: a DS game's cheats.
struct CheatsFor {
	LibRomInfo info;
	std::string rom, dir;    // dir: its folder ("" if it has none yet: made when the first cheat is switched on)
	bool running;            // it is the paused game: a change takes effect at once
};
GuiScreen *newCheatsPage(const CheatsFor &g);
std::string cheatsLabel(const CheatsFor &g);   // "3 on", or ""

// gui_ingame.cpp: 240p was switched on. Goes to that mode with set(true) and asks "Can you see this?"; anything but
// a yes within 10 seconds is set(false) again. stay: the mode stays after a yes, else back first. global: for DiiS itself,
// so it also says how to get out when a later start shows nothing.
GuiScreen *newTv240Question(bool stay, std::function<void(bool)> set, std::function<void()> yes, bool global = false);

// gui_library.cpp: the way out. 480 lines, and the global setting off.
void menuTv240Off();

// gui_ingame.cpp: what the buttons do, and changing it. For all games; opened from the in-game menu also for that game only.
GuiScreen *newControlsPage();

// gui_settings.cpp.
GuiScreen *newSettingsScreen();
// The CPU choices (JIT if built in, Interpreter), for a GuiChoice.
void menuAddCpuValues(GuiChoice &c);

#endif // DIIS_GUI_MENU_H
