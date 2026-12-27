/****************************************************************************
 * DiiS - gui_ingame.h
 *
 * The menu during a game (docs/ARCHITECTURE.md "In-game menu"). main.cpp's
 * gameMenu() pauses the game, fills a GameMenu and calls guiGameMenu(), which
 * runs the pages of gui_ingame.cpp over the game's dimmed picture. Nothing here
 * touches the emulation: settings and saving go through the functions below, and
 * what ends the menu is its result, for main.cpp to do at a frame boundary.
 ***************************************************************************/
#ifndef DIIS_GUI_INGAME_H
#define DIIS_GUI_INGAME_H

#include <string>
#include "gui.h"
#include "../library/library.h"
#include "gui_menu.h"

enum GameMenuAction { GM_RESUME, GM_LOAD, GM_RESET, GM_LIBRARY, GM_QUIT };
// What it opens with: the menu, or only the question and the message of slot 0 (the screen border's buttons).
enum GameMenuPage { GM_PAGE_MENU, GM_PAGE_QUICKSAVE, GM_PAGE_QUICKLOAD };
enum GamePadKind { GP_KIND_GC, GP_KIND_NUNCHUK, GP_KIND_CLASSIC, GP_KIND_N };

struct GameMenu {
	GameMenuPage page;
	bool gba;
	bool canLibrary;                 // "Quit to library" exists
	std::string title;
	std::string note;                // shown on the first page (why the last action failed)
	GamePadKind pad;                 // whose controls the Controls page shows first
	int slot;                        // result of GM_LOAD

	// Settings in force. The menu changes them here and in `game` (what game.ini holds) and calls apply().
	LibGameSettings *game;
	int layout, frameskip;           // layout: of the TV mode in use
	bool fps, cursor;
	int layouts;                     // how many there are in it
	void (*tv240)(GameMenu &m, bool on);   // to 240p or back, with the layouts of that mode
	bool (*apply)(GameMenu &m);      // takes over all settings and writes game.ini; false: not written
	const char *(*layoutName)(int layout);
	// Where the two screens are on the 640x480 picture (empty: not shown).
	void (*layoutRects)(int layout, GuiRect &top, GuiRect &bottom);

	const CheatsFor *cheats;         // NULL: no Cheats page (GBA, or the game has no folder)

	void (*picture)();               // draws the game's last picture (guiRunOverlay())
	void (*edges)(int fb, int keep);
	std::string (*statePath)(int slot);
	const char *(*saveState)(int slot);   // NULL: done, else what went wrong
};

GameMenuAction guiGameMenu(GameMenu &m);

#endif // DIIS_GUI_INGAME_H
