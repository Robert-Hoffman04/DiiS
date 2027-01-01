/****************************************************************************
 * DiiS - library.h
 *
 * ROM library core (menu rework phase 1, no UI): global settings, ROM folder
 * scan + cache, one folder per game, per-game settings and the one-time move
 * of old saves into the game's folder. Plain stdio/dirent/stat, so it also
 * runs on the host (tools/library-test) against a scratch directory.
 *
 * On the app's device (sd: or usb:, whichever boot.dol was started from):
 *
 *   DiiS/config.ini               cpu=, render=, tv240=, tvshape=, timing=, skip3d=, res3d=, border=, flicker_filter=, cursor_style=, cursor_speed=, language=, nickname=, view=,
 *                                 folderN= / folderN_subfolders=,
 *                                 buttons_<controller>= when not the default (lib_buttons.h)
 *   DiiS/library.cache            path, size, mtime, id, titles, icon per ROM
 *   DiiS/games/<id> <title>/      one per game, found by its id prefix:
 *       game.ini                  id=, rom= (last seen), cpu= / render= / tv240= / timing= / skip3d= / res3d= / border= / flicker_filter= / cursor_style= / cursor_speed= / language= overrides only,
 *                                 layout= / layout240= / layouts_off= / frameskip= / fps= / cursor= / slot2= when not the default,
 *                                 buttons_<controller>= when the game has its own ("Default": which are the default ones),
 *                                 old_version= the id whose save or settings were copied here, or None (set at the first start)
 *       banner.ini, icon.png      GBA only, optional, user-written (line1=..line3=, 32x32)
 *       cheats.txt, cheats_on.txt DS only: the user's own cheats, and which ones are on (lib_cheats.h)
 *       save.dsv | save.sav       backup memory (GBA EEPROM games: save.eeprom.sav, gba_backup.cpp)
 *       save.type                 GBA: the save chip and clock the ROM names (gba_rom.cpp)
 *       state0.ds0 .. state9.ds9  savestates
 *       perfzones.log, gxstats.log
 *
 * Old saves (<legacy dir>/<rom name>.dsv / .sav / .ds0-.ds9) are moved into
 * the game folder the first time the game is launched (libPrepareLaunch).
 ***************************************************************************/
#ifndef DIIS_LIBRARY_H
#define DIIS_LIBRARY_H

#include <stdint.h>
#include <string>
#include <vector>
#include "lib_rom.h"
#include "lib_buttons.h"

enum LibCpu    { LIB_CPU_DEFAULT, LIB_CPU_JIT, LIB_CPU_INTERP };
enum LibRender { LIB_RENDER_DEFAULT, LIB_RENDER_SOFTWARE, LIB_RENDER_GXACCURATE, LIB_RENDER_GXFAST };
// "240p (CRT TV)" (docs/240p.md). Of LibConfig: the library's TV mode too.
enum LibTv240 { LIB_TV240_DEFAULT, LIB_TV240_OFF, LIB_TV240_ON };
// DS scheduler timing (relaxed_timing.h): EXACT = no RT_* flag, RELAXED = RT_USER_SET.
enum LibTiming { LIB_TIMING_DEFAULT, LIB_TIMING_EXACT, LIB_TIMING_RELAXED };
// "3D at 30 fps when slow" (skip3d.h): AUTO = SKIP3D_AUTO.
enum LibSkip3d { LIB_SKIP3D_DEFAULT, LIB_SKIP3D_OFF, LIB_SKIP3D_AUTO };
// "3D resolution" (gx/gx_hires.h): DOUBLE = HIRES_DOUBLE.
enum LibHires { LIB_HIRES_DEFAULT, LIB_HIRES_NORMAL, LIB_HIRES_DOUBLE };
// "Screen border" (screen_border.h): BORDER_* + 1.
enum LibBorder { LIB_BORDER_DEFAULT, LIB_BORDER_NONE, LIB_BORDER_SILVER, LIB_BORDER_GREY, LIB_BORDER_PURPLE };
// "Flicker filter": the vertical filter of the copy to the TV (main.cpp xfbCopyFilter()).
enum LibFlicker { LIB_FLICKER_DEFAULT, LIB_FLICKER_OFF, LIB_FLICKER_ON };
// "Cursor style": what marks the touch position (main.cpp kCursorArt).
enum LibCursorStyle { LIB_CURSTYLE_DEFAULT, LIB_CURSTYLE_HAND, LIB_CURSTYLE_SMALL, LIB_CURSTYLE_DOT };
// "Cursor speed": how fast a stick moves the touch cursor (ctrlssdl.cpp).
enum LibCursorSpeed { LIB_CURSPEED_DEFAULT, LIB_CURSPEED_SLOW, LIB_CURSPEED_NORMAL, LIB_CURSPEED_FAST };
// "DS language": the language in the DS's own settings, which games with several go by. libLanguageCode(): the DS's number.
enum LibLanguage { LIB_LANGUAGE_DEFAULT, LIB_LANGUAGE_ENGLISH, LIB_LANGUAGE_FRENCH, LIB_LANGUAGE_GERMAN, LIB_LANGUAGE_ITALIAN,
	LIB_LANGUAGE_SPANISH, LIB_LANGUAGE_JAPANESE };
// "DS nickname": the DS takes this many characters (UTF-16 units).
#define LIB_NICKNAME_MAX 10
#define LIB_NICKNAME_DEFAULT "DiiS"

struct LibFolder {
	std::string path;
	bool subfolders;
};

struct LibConfig {
	LibCpu cpu;         // never DEFAULT
	LibRender render;   // never DEFAULT
	LibTv240 tv240;     // never DEFAULT
	int tvShape;        // TV_SHAPE_* (xfb.h)
	LibTiming timing;   // never DEFAULT
	LibSkip3d skip3d;   // never DEFAULT
	LibHires hires;     // never DEFAULT
	LibBorder border;   // never DEFAULT
	bool wifiLocal;     // wifi=local: local wireless play (multi-card play, Download Play) with another console running DiiS (net/mplink.h)
	std::string wifiListen, wifiPeer;   // wifi_listen=: our port; wifi_peer=: the other console, "a.b.c.d" or "a.b.c.d:port"
	bool wifiDs;        // wifi=ds: the game hosts for real DSes over the Wii's own radio (net/wdlink.h); the Wii has no network meanwhile
	bool wifiOnline;    // wifi=online: the DS gets an access point that reaches the internet through the Wii's connection (net/hostnet.h); off by default
	std::string wifiDns;        // wifi_dns=: the DNS server the DS is told to use (a dotted address); empty = 8.8.8.8
	bool checkUpdates;  // look on GitHub for a newer release when the menu opens (update/diis_update.h)
	LibFlicker flicker;   // never DEFAULT
	LibCursorStyle curStyle;   // never DEFAULT
	LibCursorSpeed curSpeed;   // never DEFAULT
	LibLanguage language;      // never DEFAULT
	std::string nickname;      // UTF-8, as libNickname() leaves it, never empty; for all games only
	bool listView;             // view=: the library as a list of names, else icons; for all games only
	BtnMap buttons;     // the default when not in the file
	std::vector<LibFolder> folders;
};

struct LibGameSettings {
	LibCpu cpu;         // DEFAULT = follow LibConfig
	LibRender render;
	LibTv240 tv240;
	LibTiming timing;
	LibSkip3d skip3d;
	LibHires hires;
	LibBorder border;
	LibFlicker flicker;
	LibCursorStyle curStyle;
	LibCursorSpeed curSpeed;
	LibLanguage language;
	// No global value: 0 / on is the default, and not written. Set in the in-game menu only.
	int layout240;      // the layout in 240p (main.cpp kLayouts240), from 2 on: both screens, which leaves no room for a border
	int layout;         // screen layout (main.cpp SCREEN_*)
	uint32_t layoutsOff; // what the "next layout" button leaves out, a bit each (screen_layouts.h layoutBit()). Layouts added later are in
	int frameskip;      // frames left out after every drawn one
	bool fps;           // FPS counter
	bool cursor;        // touch cursor
	std::string slot2;  // DS: the slot-2 accessory by its name (addonTable, addons.h). Empty, or a name nobody knows: the default one
	BtnMap buttons;     // for the controllers in ownButtons; the others follow LibConfig
	bool ownButtons[BK_N];
	std::string oldVersion;   // not a setting: the first start looked for an older version of the game (libPrepareLaunch())
	LibGameSettings() : cpu(LIB_CPU_DEFAULT), render(LIB_RENDER_DEFAULT), tv240(LIB_TV240_DEFAULT),
		timing(LIB_TIMING_DEFAULT), skip3d(LIB_SKIP3D_DEFAULT), hires(LIB_HIRES_DEFAULT), border(LIB_BORDER_DEFAULT), flicker(LIB_FLICKER_DEFAULT), curStyle(LIB_CURSTYLE_DEFAULT), curSpeed(LIB_CURSPEED_DEFAULT), language(LIB_LANGUAGE_DEFAULT), layout240(0), layout(0), layoutsOff(0), frameskip(0), fps(true), cursor(true), ownButtons() {}
};

struct LibGame {
	std::string path;
	long long size;
	long long mtime;
	LibRomInfo info;
	std::string dir;                              // game folder ("<root>/games/<name>/"), "" until first launch
	bool hasIcon;                                 // false: draw the generic DS/GBA icon
	uint16_t icon[LIB_ICON_W * LIB_ICON_H];       // row-major RGB5A3
};

struct LibLaunch {
	LibRomInfo info;
	std::string dir;                              // game folder, with trailing '/'
	LibGameSettings game;                         // the game's own overrides (may be DEFAULT)
	LibCpu cpu;                                   // resolved: game override, else global
	LibRender render;
	LibTv240 tv240;
	LibTiming timing;
	LibSkip3d skip3d;
	LibHires hires;
	LibBorder border;
	LibFlicker flicker;
	LibCursorStyle curStyle;
	LibCursorSpeed curSpeed;
	LibLanguage language;
	std::vector<std::string> messages;            // notes for the screen: files moved, a save taken over
};

// root: "<device>/DiiS" (created if missing). legacySaves: the old flat save
// dir ("sd:/DS/SAVES"). Loads config.ini (writing the defaults if it's missing).
void libInit(const char *root, const char *legacySaves);
const std::string &libRoot();

LibConfig &libConfig();
bool libSaveConfig();

// Scan every configured folder; unchanged files (same path, size, mtime) come
// from library.cache. force=true re-reads every ROM. Sorted by first title line.
const std::vector<LibGame> &libScan(bool force);
// Bumped by every libScan() (which replaces the vector it returns): holders
// of LibGame pointers compare it to know theirs are stale.
unsigned libGeneration();
const std::vector<LibGame> &libGames();   // the last scan's result

// Existing game folder for `id` ("" if none), and create-on-demand.
std::string libFindGameDir(const std::string &id);
std::string libFindGameDir(const std::string &id, const std::string &games);   // in another DiiS/games
std::string libEnsureGameDir(const LibRomInfo &info);

bool libLoadGameSettings(const std::string &dir, LibGameSettings &out);
bool libSaveGameSettings(const std::string &dir, const LibRomInfo &info, const char *romPath, const LibGameSettings &s);
// A library game's overrides -> its game.ini, creating its folder (and
// setting its LibGame::dir) when it has none yet.
bool libSaveGameOverrides(const LibGame &g, const LibGameSettings &s);
// A library game that was never started or set up: if it is a new version of one that was (libPrepareLaunch()), it gets its
// folder now, with the settings and cheats of the old one, so that its page shows them. The save follows at the first start.
void libTakeOldSettings(const LibGame &g);

// The buttons of a game: its own, else those for all games.
BtnMap libButtons(const LibGameSettings &g);

// Move old saves for `romPath` into `dir`. Returns the number moved; notes
// (moves, and files left behind because the destination already exists or
// the copy failed) are appended to msgs.
int libMigrate(const LibRomInfo &info, const char *romPath, const std::string &dir, std::vector<std::string> &msgs);

// Everything a launch needs: probe the ROM, find/create its folder, record
// the ROM path in game.ini, migrate old saves, resolve settings.
// A new version of a modded ROM has another id, so another folder. At a folder's first start, if it has no save and no
// savestates, the save (and the settings, if it has no game.ini) are copied from the folder of the same game code whose
// ROM had the same path; of several, one with a save, then the one used last. The old folder is only read.
bool libPrepareLaunch(const char *romPath, LibLaunch &out);

const char *libCpuName(LibCpu c);
const char *libRenderName(LibRender r);
const char *libTv240Name(LibTv240 t);
const char *libTvShapeName(int shape);
bool libTv240On(LibTv240 t);   // a game's setting: DEFAULT is what LibConfig says
const char *libTimingName(LibTiming t);
const char *libSkip3dName(LibSkip3d s);     // for the menu; the ini files hold Off / Auto
const char *libHiresName(LibHires h);       // for the menu; the ini files hold Normal / Double
const char *libBorderName(LibBorder b);     // for the menu; the ini files hold None / Silver / Grey / Purple
const char *libFlickerName(LibFlicker f);
const char *libCursorStyleName(LibCursorStyle s);   // for the menu; the ini files hold Hand / Small / Dot
const char *libCursorSpeedName(LibCursorSpeed s);   // Slow / Normal / Fast, in the ini files too
const char *libLanguageName(LibLanguage l);         // English / French / ... / Japanese, in the ini files too
int libLanguageCode(LibLanguage l);                 // firmware user settings: 0 Japanese, 1 English ... 5 Spanish
// A nickname as typed or read from the file: at most LIB_NICKNAME_MAX characters, without control characters,
// characters above U+FFFF and spaces at the ends. "" if nothing is left.
std::string libNickname(const std::string &utf8);
int libNicknameUtf16(const std::string &utf8, unsigned short out[LIB_NICKNAME_MAX]);   // of libNickname(utf8); the length

#endif // DIIS_LIBRARY_H
