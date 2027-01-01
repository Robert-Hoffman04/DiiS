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
// What it opens with: the menu, only the question and the message of slot 0 (the screen border's buttons), or only a box.
enum GameMenuPage { GM_PAGE_MENU, GM_PAGE_QUICKSAVE, GM_PAGE_QUICKLOAD, GM_PAGE_MESSAGE };

// The box of GM_PAGE_MESSAGE (newMessageBox(), gui.h), and what its buttons leave the menu with.
struct GameMessage {
	std::string text;
	const char *safe, *other;        // other: NULL, only one button
	GameMenuAction safeAction, otherAction;
};

struct GameMenu {
	GameMenuPage page;
	const GameMessage *message;      // of GM_PAGE_MESSAGE
	bool gba;
	bool canLibrary;                 // "Quit to library" exists
	std::string title;
	int slot;                        // result of GM_LOAD

	// Settings in force. The menu changes them here and in `game` (what game.ini holds) and calls apply().
	LibGameSettings *game;
	int layout, frameskip;           // layout: of the TV mode in use
	bool fps, cursor;
	int layouts;                     // how many there are in it
	void (*tv240)(GameMenu &m, bool on);   // the TV mode, with its layouts; `game` keeps its setting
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
