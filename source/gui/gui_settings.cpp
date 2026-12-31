/****************************************************************************
 * DiiS - gui_settings.cpp
 *
 * The menu's settings screens (menu rework phase 4):
 *   Settings       global CPU / render defaults, the ROM folder list (Add,
 *                  Remove, include-subfolders switch, Rescan), Controls
 *                  (gui_ingame.cpp), About.
 *   Folder picker  directory-only browser from sd:/ (and usb:/ when it
 *                  mounts) for Settings > Add folder.
 * Every change is saved at once (config.ini / game.ini); a folder change
 * rescans the library, and the Library screen reloads when it's back on
 * top (libGeneration()).
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <fat.h>
#include <ogc/usbstorage.h>
#include <algorithm>
#include <string>
#include <vector>

#include "gui_menu.h"
#include "../xfb.h"

#define LABEL_W 110   // label column of the choice rows

void menuAddCpuValues(GuiChoice &c)
{
#ifdef DIIS_JIT
	c.add(libCpuName(LIB_CPU_JIT));
#endif
	c.add(libCpuName(LIB_CPU_INTERP));
}

//---------------------------------------------------------------------------
// About
//---------------------------------------------------------------------------
class AboutScreen : public GuiScreen {
public:
	void enter()
	{
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(g, 0, GuiRect(20, 206, 60, 22));
	}
	void draw()
	{
		menuBackground();
		menuHeader("About");
		const GuiRect a(20, 36, 280, 166);
		guiPanel(a, 6, GUI_COL_PANEL, GUI_COL_PANEL_EDGE, 1);
		guiText(GUI_FONT_TITLE, a.x + 7, a.y + 4, "About DiiS", GUI_COL_TEXT);
		// Same wording as the homebrew channel's meta.xml.
		const int h = guiTextWrap(GUI_FONT_BODY, GuiRect(a.x + 7, a.y + 24, a.w - 14, a.h - 28),
		            "DiiS: Nintendo DS and GBA emulator for Wii.\n"
		            "Built by: Robert Hoffman\n"
		            "Based on the original DeSmuME Wii port by: Arikado, scanff, firnis, and baby.lueshi\n"
		            "Based on DeSmuME.", GUI_COL_TEXT);
		// The original port's credits (the old console menu's).
		guiTextWrap(GUI_FONT_BODY, GuiRect(a.x + 7, a.y + 30 + h, a.w - 14, a.h - 34 - h),
		            "Original port: http://code.google.com/p/desmumewii\n"
		            "Written by: Arikado (arikadosblog.blogspot.com), scanff, DCN, firnis, baby.lueshi. "
		            "With contributions from Cyan.", GUI_COL_DIM);
		guiButton(focus.screenRect(0), "Back", true);
		guiFocusFrame(focus.highlight());
	}
	void activate(int) { guiPop(); }
};

//---------------------------------------------------------------------------
// Folder picker
//---------------------------------------------------------------------------
class SettingsScreen;
static void settingsAddFolder(SettingsScreen *s, const std::string &path);

#define PICK_ROWS 6
#define PICK_ROW_H 18
#define PICK_USE 1000
#define PICK_UP 1001
#define PICK_CANCEL 1002

static bool dirExists(const char *p)
{
	DIR *d = opendir(p);
	if (!d)
		return false;
	closedir(d);
	return true;
}

static bool nameLess(const std::string &a, const std::string &b)
{
	return strcasecmp(a.c_str(), b.c_str()) < 0;
}

class FolderPicker : public GuiScreen {
public:
	FolderPicker(SettingsScreen *o) : owner(o), list(0), nds(0), gba(0), files(0), pendingFocus(-2)
	{
#ifndef DIIS_GUI_TEST
		// usb: is only mounted at boot when a ROM folder is on it; one try
		// here so a stick plugged in for a new folder shows up.
		static bool triedUsb;
		if (!triedUsb && !dirExists("usb:/")) {
			triedUsb = true;
			fatMountSimple("usb", &__io_usbstorage);
		}
#endif
		open("", "");
	}

	void enter()
	{
		focus.clear();
		list = focus.addGroup(GuiRect(20, 54, 280, guiRowsH(PICK_ROWS, PICK_ROW_H)), PICK_ROW_H + GUI_GAP);
		for (size_t i = 0; i < dirs.size(); i++)
			focus.add(list, (int)i, guiRow((int)i, 280, PICK_ROW_H));
		const int bar = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(bar, PICK_USE, GuiRect(20, 206, 100, 22), !cur.empty());
		focus.add(bar, PICK_UP, GuiRect(120 + GUI_GAP, 206, 60, 22), !cur.empty());
		focus.add(bar, PICK_CANCEL, GuiRect(240, 206, 60, 22));
		if (pendingFocus != -2) {
			focus.setFocus(pendingFocus, true);
			pendingFocus = -2;
		}
	}

	void draw()
	{
		menuBackground();
		menuHeader("Add a ROM folder");
		const GuiRect p(20, 32, 280, 18);
		guiPanel(p, 5, GUI_COL_PANEL, GUI_COL_PANEL_EDGE, 1);
		guiTextBox(GUI_FONT_BODY, GuiRect(p.x + 6, p.y, p.w - 12, p.h), cur.empty() ? "Choose a device" : cur.c_str(), GUI_COL_TEXT);

		const GuiRect view = focus.view(list);
		if (dirs.empty())
			guiTextBox(GUI_FONT_BODY, GuiRect(view.x, view.y, view.w, PICK_ROW_H), cur.empty() ? "No device found." : "No folders in here.", GUI_COL_DIM, GUI_ALIGN_CENTER);
		guiPushClip(view);
		for (size_t i = 0; i < dirs.size(); i++) {
			if (!focus.visible((int)i))
				continue;
			const GuiRect r = focus.screenRect((int)i);
			guiRowDraw(r, dirs[i].c_str());
		}
		guiPopClip();
		menuScrollBar(focus, list, guiRgba(200, 200, 200));

		// What's in the current folder, to tell the right one.
		if (!cur.empty()) {
			char buf[128];
			snprintf(buf, sizeof(buf), "Here: %d .nds, %d .gba, %d other file%s, %d folder%s", nds, gba,
			         files, files == 1 ? "" : "s", (int)dirs.size(), dirs.size() == 1 ? "" : "s");
			guiText(GUI_FONT_BODY, 20, 186, buf, nds + gba ? GUI_COL_TEXT : GUI_COL_DIM, GUI_ALIGN_LEFT, 280);
		}
		guiButton(focus.screenRect(PICK_USE), "Use this folder", !cur.empty());
		guiButton(focus.screenRect(PICK_UP), "Up", false);
		guiButton(focus.screenRect(PICK_CANCEL), "Cancel", false);
		if (focus.focused() >= PICK_USE || focus.visible(focus.focused()))
			guiFocusFrame(focus.highlight());
	}

	void activate(int id)
	{
		if (id == PICK_USE) {
			settingsAddFolder(owner, cur);
			guiPop();
		} else if (id == PICK_UP) {
			up();
		} else if (id == PICK_CANCEL) {
			guiPop();
		} else if (id >= 0 && id < (int)dirs.size()) {
			open(cur.empty() ? dirs[id] : join(cur, dirs[id]), "");
			enter();
		}
	}

	bool back()
	{
		if (cur.empty())
			return true;
		up();
		return false;
	}

private:
	SettingsScreen *owner;
	std::string cur;                 // "" = the device list; "sd:/", "sd:/ROMS", ...
	std::vector<std::string> dirs;   // subfolders (the device list: "sd:/", "usb:/")
	int list;
	int nds, gba, files;
	int pendingFocus;                // applied by the next enter(); -2 = none

	static std::string join(const std::string &d, const std::string &n)
	{
		return d[d.size() - 1] == '/' ? d + n : d + "/" + n;
	}

	void up()
	{
		std::string parent, child;
		const size_t slash = cur.find_last_of('/');
		if (slash != std::string::npos && slash + 1 < cur.size()) {
			child = cur.substr(slash + 1);
			parent = cur.substr(0, slash);
			if (parent.find('/') == std::string::npos)
				parent += "/";   // "sd:" -> "sd:/"
		} else {
			child = cur;         // a device root: back to the device list
		}
		open(parent, child);
		enter();
	}

	// List `path`, focusing subfolder `focusName` (the one just left) or the first.
	void open(const std::string &path, const std::string &focusName)
	{
		cur = path;
		dirs.clear();
		nds = gba = files = 0;
		if (cur.empty()) {
			if (dirExists("sd:/")) dirs.push_back("sd:/");
			if (dirExists("usb:/")) dirs.push_back("usb:/");
		} else if (DIR *d = opendir(cur.c_str())) {
			while (struct dirent *e = readdir(d)) {
				if (e->d_name[0] == '.')
					continue;
				struct stat st;
				if (stat(join(cur, e->d_name).c_str(), &st) != 0)
					continue;
				if (S_ISDIR(st.st_mode)) {
					dirs.push_back(e->d_name);
					continue;
				}
				const char *ext = strrchr(e->d_name, '.');
				if (ext && !strcasecmp(ext, ".nds")) nds++;
				else if (ext && !strcasecmp(ext, ".gba")) gba++;
				else files++;
			}
			closedir(d);
			std::sort(dirs.begin(), dirs.end(), nameLess);
		}
		int f = dirs.empty() ? (cur.empty() ? PICK_CANCEL : PICK_USE) : 0;
		for (size_t i = 0; i < dirs.size(); i++)
			if (!focusName.empty() && !strcasecmp(dirs[i].c_str(), focusName.c_str()))
				f = (int)i;
		pendingFocus = f;
	}
};

//---------------------------------------------------------------------------
// Settings
//---------------------------------------------------------------------------
#define SET_CPU 0
#define SET_RENDER 1
#define SET_ADD 2
#define SET_RESCAN 3
#define SET_ABOUT 4
#define SET_BACK 5
#define SET_TV240 6
#define SET_TIMING 7
#define SET_SKIP3D 8
#define SET_HIRES 9
#define SET_BORDER 10
#define SET_CONTROLS 11
#define SET_SHAPE 12
#define SET_CURSPEED 13
#define SET_CURSTYLE 14
#define SET_LANGUAGE 15
#define SET_NICKNAME 16
#define SET_FLICKER 17
#define SET_UPDATES 18
#define SET_SUB 100   // + folder: include-subfolders toggle
#define SET_DEL 200   // + folder: Remove

// One list: the choices, the line "ROM folders", a row for each folder.
#define SET_ROWS 8   // that fit
static const int kChoices[] = { SET_CPU, SET_RENDER, SET_SHAPE, SET_TV240, SET_TIMING, SET_SKIP3D, SET_HIRES, SET_BORDER, SET_FLICKER, SET_CURSTYLE, SET_CURSPEED, SET_LANGUAGE, SET_NICKNAME, SET_UPDATES };
#define NUM_CHOICES (int)(sizeof(kChoices) / sizeof(kChoices[0]))

// Same folder: case-insensitive (FAT), trailing '/' ignored except on a root.
static std::string folderKey(const std::string &p)
{
	std::string k = p;
	while (k.size() > 1 && k[k.size() - 1] == '/' && k[k.size() - 2] != ':')
		k.erase(k.size() - 1);
	for (size_t i = 0; i < k.size(); i++)
		k[i] = (char)tolower((unsigned char)k[i]);
	return k;
}

//---------------------------------------------------------------------------
// "DS nickname": a keyboard for the name in the DS's settings. A types the focused key, B deletes (and
// leaves when there is nothing to delete), + / Start is OK.
//---------------------------------------------------------------------------
#define KB_COLS 10
#define KB_ROWS 4
#define KB_SHIFT 100
#define KB_PAGE 101
#define KB_SPACE 102
#define KB_DEL 103
#define KB_CANCEL 104
#define KB_OK 105
// Two pages of KB_COLS x KB_ROWS keys: letters and digits, then the accented letters of French, German, Italian
// and Spanish and a few signs. In capitals with Shift (kbUpper()).
static const char *const kbKeys[2][KB_ROWS] = {
	{ "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm.'_" },
	{ "\u00e0\u00e1\u00e2\u00e4\u00e7\u00e8\u00e9\u00ea\u00eb\u00ec", "\u00ed\u00ee\u00ef\u00f1\u00f2\u00f3\u00f4\u00f6\u00f9\u00fa",
	  "\u00fb\u00fc\u00df\u00bf\u00a1\u00aa\u00ab\u20ac,:", "!?&+=()@#*" },
};
static u32 kbUpper(u32 c)
{
	if ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7)) return c - 0x20;
	return c;
}
static std::string kbUtf8(u32 c)
{
	char b[4] = { 0 };
	if (c < 0x80) b[0] = c;
	else if (c < 0x800) { b[0] = 0xC0 | c >> 6; b[1] = 0x80 | (c & 0x3F); }
	else { b[0] = 0xE0 | c >> 12; b[1] = 0x80 | (c >> 6 & 0x3F); b[2] = 0x80 | (c & 0x3F); }
	return b;
}

class NicknameScreen : public GuiScreen {
public:
	NicknameScreen(const std::string &now, std::function<void(const std::string &)> f) : done(f), shift(false), page(0), why(0)
	{
		for (const char *p = now.c_str(); *p;)
			name.push_back(guiUtf8Next(p));
	}

	void enter()
	{
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		for (int i = 0; i < KB_COLS * KB_ROWS; i++)
			focus.add(g, i, GuiRect(22 + i % KB_COLS * (24 + GUI_GAP), 68 + i / KB_COLS * (19 + GUI_GAP), 24, 19));
		static const int kW[] = { 40, 40, 56, 44, 44, 32 };   // Shift .. OK: they fill the width of the keys
		for (int i = 0, x = 22; i <= KB_OK - KB_SHIFT; x += kW[i++] + GUI_GAP)
			focus.add(g, KB_SHIFT + i, GuiRect(x, 164, kW[i], 20));
		if (!focus.has(focus.focused()))
			focus.setFocus(KB_COLS, true);   // q
	}

	void update(const GuiInput &in)
	{
		if (in.down & GUI_BTN_PLUS) ok();
	}

	void draw()
	{
		menuBackground();
		menuHeader("DS nickname");
		const GuiRect box(22, 36, 276, 22);
		guiPanel(box, 3, GUI_COL_PANEL, GUI_COL_PANEL_EDGE, 1);
		const std::string s = text();
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x + 8, box.y, box.w - 60, box.h), (s + "_").c_str(), GUI_COL_TEXT);
		char n[16];
		snprintf(n, sizeof(n), "%d of %d", (int)name.size(), LIB_NICKNAME_MAX);
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x, box.y, box.w - 8, box.h), n, GUI_COL_DIM, GUI_ALIGN_RIGHT);
		for (int i = 0; i < KB_COLS * KB_ROWS; i++) {
			const GuiRect r = focus.screenRect(i);
			guiButton(r, "", false);
			guiTextBox(GUI_FONT_BODY, r, kbUtf8(key(i)).c_str(), GUI_COL_TEXT, GUI_ALIGN_CENTER);
		}
		const char *const labels[] = { shift ? "abc" : "ABC", page ? "a-z" : "\u00e0\u00e9\u00f1", "Space", "Delete", "Cancel", "OK" };
		for (int i = KB_SHIFT; i <= KB_OK; i++)
			guiButton(focus.screenRect(i), labels[i - KB_SHIFT], i == KB_OK);
		guiText(GUI_FONT_BODY, 22, 195, why ? why : "B: delete.  + or Start: OK.", why ? GUI_COL_ACCENT : GUI_COL_DIM, GUI_ALIGN_LEFT, 280);
		guiFocusFrame(focus.highlight());
	}

	void activate(int id)
	{
		why = 0;
		if (id < KB_COLS * KB_ROWS) type(key(id));
		else if (id == KB_SHIFT) shift = !shift;
		else if (id == KB_PAGE) page ^= 1;
		else if (id == KB_SPACE) type(' ');
		else if (id == KB_DEL) erase();
		else if (id == KB_CANCEL) guiPop();
		else ok();
	}

	bool back()
	{
		why = 0;
		if (name.empty()) return true;
		erase();
		return false;
	}

private:
	std::function<void(const std::string &)> done;
	std::vector<u32> name;
	bool shift;
	int page;
	const char *why;   // why the last key or OK did nothing

	u32 key(int i) const
	{
		const char *p = kbKeys[page][i / KB_COLS];
		for (int n = i % KB_COLS; n; n--)
			guiUtf8Next(p);
		const u32 c = guiUtf8Next(p);
		return shift ? kbUpper(c) : c;
	}
	std::string text() const
	{
		std::string s;
		for (size_t i = 0; i < name.size(); i++)
			s += kbUtf8(name[i]);
		return s;
	}
	void type(u32 c)
	{
		if ((int)name.size() >= LIB_NICKNAME_MAX) why = "A DS nickname has 10 characters at most.";
		else name.push_back(c);
	}
	void erase()
	{
		if (!name.empty()) name.pop_back();
	}
	void ok()
	{
		const std::string s = libNickname(text());
		if (s.empty()) { why = "The DS needs a name: type at least one character."; return; }
		done(s);
		guiPop();
	}
};

class SettingsScreen : public GuiScreen {
public:
	SettingsScreen() : nfolders(0), list(0), scanPending(0), scanForce(false), scanDrawn(false)
	{
		const LibConfig &c = libConfig();
		menuAddCpuValues(cpu);
		cpu.sel = (int)cpu.values.size() > 1 && c.cpu == LIB_CPU_INTERP ? 1 : 0;
		for (int r = LIB_RENDER_SOFTWARE; r <= LIB_RENDER_GXFAST; r++)
			render.add(libRenderName((LibRender)r));
		render.sel = c.render - LIB_RENDER_SOFTWARE;
		for (int t = LIB_TV240_OFF; t <= LIB_TV240_ON; t++)
			tv240.add(libTv240Name((LibTv240)t));
		tv240.sel = c.tv240 - LIB_TV240_OFF;
		for (int s = TV_SHAPE_WII; s <= TV_SHAPE_169; s++)
			shape.add(libTvShapeName(s));
		shape.sel = c.tvShape;
		for (int t = LIB_TIMING_EXACT; t <= LIB_TIMING_RELAXED; t++)
			timing.add(libTimingName((LibTiming)t));
		timing.sel = c.timing - LIB_TIMING_EXACT;
		for (int s = LIB_SKIP3D_OFF; s <= LIB_SKIP3D_AUTO; s++)
			skip3d.add(libSkip3dName((LibSkip3d)s));
		skip3d.sel = c.skip3d - LIB_SKIP3D_OFF;
		for (int h = LIB_HIRES_NORMAL; h <= LIB_HIRES_DOUBLE; h++)
			hires.add(libHiresName((LibHires)h));
		hires.sel = c.hires - LIB_HIRES_NORMAL;
		for (int b = LIB_BORDER_NONE; b <= LIB_BORDER_PURPLE; b++)
			border.add(libBorderName((LibBorder)b));
		border.sel = c.border - LIB_BORDER_NONE;
		updates.add("Off");
		updates.add("On");
		updates.sel = c.checkUpdates ? 1 : 0;
		for (int v = LIB_FLICKER_OFF; v <= LIB_FLICKER_ON; v++)
			flicker.add(libFlickerName((LibFlicker)v));
		flicker.sel = c.flicker - LIB_FLICKER_OFF;
		for (int s = LIB_CURSTYLE_HAND; s <= LIB_CURSTYLE_DOT; s++)
			curStyle.add(libCursorStyleName((LibCursorStyle)s));
		curStyle.sel = c.curStyle - LIB_CURSTYLE_HAND;
		for (int s = LIB_CURSPEED_SLOW; s <= LIB_CURSPEED_FAST; s++)
			curSpeed.add(libCursorSpeedName((LibCursorSpeed)s));
		curSpeed.sel = c.curSpeed - LIB_CURSPEED_SLOW;
		for (int l = LIB_LANGUAGE_ENGLISH; l <= LIB_LANGUAGE_JAPANESE; l++)
			language.add(libLanguageName((LibLanguage)l));
		language.sel = c.language - LIB_LANGUAGE_ENGLISH;
		const size_t n = libGames().size();
		char buf[64];
		snprintf(buf, sizeof(buf), "%d game%s in the library", (int)n, n == 1 ? "" : "s");
		status = buf;
	}

	void enter()
	{
		focus.clear();
		list = focus.addGroup(GuiRect(20, 30, 280, guiRowsH(SET_ROWS)), GUI_ROW_H + GUI_GAP);
		for (int i = 0; i < NUM_CHOICES; i++)
			focus.add(list, kChoices[i], guiRow(i, 280));
		nfolders = (int)libConfig().folders.size();
		for (int i = 0; i < nfolders; i++) {
			const GuiRect r = guiRow(NUM_CHOICES + 1 + i, 280);
			focus.add(list, SET_SUB + i, GuiRect(230 - GUI_GAP - 99, r.y, 99, r.h));
			focus.add(list, SET_DEL + i, GuiRect(230, r.y, 50, r.h));
		}
		const int bar = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		static const struct { int id, w; } kBar[] = {   // (they fill the width of the list)
			{ SET_ADD, 66 }, { SET_RESCAN, 50 }, { SET_CONTROLS, 60 }, { SET_ABOUT, 44 }, { SET_BACK, 44 },
		};
		int x = 20;
		for (size_t i = 0; i < sizeof(kBar) / sizeof(kBar[0]); i++) {
			focus.add(bar, kBar[i].id, GuiRect(x, 206, kBar[i].w, 22));
			x += kBar[i].w + GUI_GAP;
		}
		if (!focus.has(focus.focused()))
			focus.setFocus(SET_CPU, true);
		focus.keepScroll(list);
	}

	void update(const GuiInput &)
	{
		// A scan blocks for a while: show "Scanning..." for a frame first.
		if (scanPending && scanDrawn) {
			const size_t n = libScan(scanForce).size();
			char buf[64];
			snprintf(buf, sizeof(buf), "%d game%s in the library", (int)n, n == 1 ? "" : "s");
			status = scanNote.empty() ? std::string(buf) : scanNote + ". " + buf;
			scanPending = 0;
			scanForce = false;
			scanDrawn = false;
		}
	}

	void draw()
	{
		menuBackground();
		menuHeader("Settings");
		const LibConfig &c = libConfig();
		const GuiRect view = focus.view(list);
		guiPushClip(view);
		guiChoiceDraw(focus.screenRect(SET_CPU), "CPU", cpu, focus.isFocused(SET_CPU), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_RENDER), "Render mode", render, focus.isFocused(SET_RENDER), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_SHAPE), "TV shape", shape, focus.isFocused(SET_SHAPE), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_TV240), "240p (CRT TV)", tv240, focus.isFocused(SET_TV240), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_TIMING), "DS timing", timing, focus.isFocused(SET_TIMING), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_SKIP3D), "3D at 30 fps", skip3d, focus.isFocused(SET_SKIP3D), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_HIRES), "3D resolution", hires, focus.isFocused(SET_HIRES), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_BORDER), "Screen border", border, focus.isFocused(SET_BORDER), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_UPDATES), "Check for updates", updates, focus.isFocused(SET_UPDATES), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_FLICKER), "Flicker filter", flicker, focus.isFocused(SET_FLICKER), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_CURSTYLE), "Cursor style", curStyle, focus.isFocused(SET_CURSTYLE), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_CURSPEED), "Cursor speed", curSpeed, focus.isFocused(SET_CURSPEED), false, LABEL_W);

		guiChoiceDraw(focus.screenRect(SET_LANGUAGE), "DS language", language, focus.isFocused(SET_LANGUAGE), false, LABEL_W);
		const GuiRect nick = focus.screenRect(SET_NICKNAME);
		guiRowDraw(nick, "DS nickname", c.nickname.c_str(), true, focus.isFocused(SET_NICKNAME));

		GuiRect head = guiRow(NUM_CHOICES, view.w);
		head.x += view.x;
		head.y += view.y - focus.scroll(list);
		guiTextBox(GUI_FONT_BODY, head, c.folders.empty() ? "No ROM folders yet: Add folder picks one." : "ROM folders", GUI_COL_TEXT);
		for (int i = 0; i < (int)c.folders.size() && i < nfolders; i++) {
			const GuiRect s = focus.screenRect(SET_SUB + i);
			const GuiRect pathR(view.x, s.y, s.x - view.x - GUI_GAP, s.h);
			if (s.y + s.h < view.y || s.y > view.y + view.h)
				continue;
			guiRowDraw(pathR, c.folders[i].path.c_str());
			guiToggleDraw(s, "Subfolders", c.folders[i].subfolders, focus.isFocused(SET_SUB + i));
			const GuiRect d = focus.screenRect(SET_DEL + i);
			guiButton(d, "", false);
			guiTextBox(GUI_FONT_BODY, d, "Remove", GUI_COL_TEXT, GUI_ALIGN_CENTER);
		}
		guiPopClip();
		menuScrollBar(focus, list, guiRgba(200, 200, 200));

		guiText(GUI_FONT_BODY, 20, 187, scanPending ? "Scanning..." :
		        focus.isFocused(SET_SHAPE) ? g_tv240 ? "Only when 240p is off." : "Games look too wide or too narrow? Change it." :
		        focus.isFocused(SET_TV240) ? "For CRT TVs. Many newer TVs cannot show it." :
		        focus.isFocused(SET_HIRES) ? g_tv240 ? "Only for games that are not in 240p." : "Double needs a screen layout with an enlarged screen." :
		        focus.isFocused(SET_BORDER) ? "There is none in the big, full, small and inset layouts." :
		        focus.isFocused(SET_UPDATES) ? "Asks GitHub for a newer DiiS when this menu opens." :
		        focus.isFocused(SET_FLICKER) ? "Steadier on interlaced TVs, but slightly softer." :
		        focus.isFocused(SET_CURSTYLE) ? "What marks the touch position in games." :
		        focus.isFocused(SET_CURSPEED) ? "For a stick pushed far. Small pushes stay slow." :
		        focus.isFocused(SET_LANGUAGE) ? "DS games start in it, if they have it." :
		        focus.isFocused(SET_NICKNAME) ? "Your name in the DS's settings, for DS games." : status.c_str(), GUI_COL_DIM, GUI_ALIGN_LEFT, 280);
		if (scanPending)
			scanDrawn = true;

		guiButton(focus.screenRect(SET_ADD), "Add folder", false);
		guiButton(focus.screenRect(SET_RESCAN), "Rescan", false);
		guiButton(focus.screenRect(SET_CONTROLS), "Controls", false);
		guiButton(focus.screenRect(SET_ABOUT), "About", false);
		guiButton(focus.screenRect(SET_BACK), "Back", true);
		if (focus.visible(focus.focused()))
			guiFocusFrame(focus.highlight());
	}

	bool step(int id, int dir)
	{
		if (id == SET_CPU || id == SET_RENDER || id == SET_TV240 || id == SET_SHAPE || id == SET_TIMING || id == SET_SKIP3D || id == SET_HIRES || id == SET_BORDER || id == SET_FLICKER || id == SET_CURSTYLE || id == SET_CURSPEED || id == SET_LANGUAGE || id == SET_UPDATES) {
			change(id, dir);
			return true;
		}
		return false;
	}

	void activate(int id)
	{
		if (id == SET_CPU)
			change(id, guiChoiceClick(focus.screenRect(id), LABEL_W));
		else if (id == SET_RENDER || id == SET_TV240 || id == SET_SHAPE || id == SET_TIMING || id == SET_SKIP3D || id == SET_HIRES || id == SET_BORDER || id == SET_FLICKER || id == SET_CURSTYLE || id == SET_CURSPEED || id == SET_LANGUAGE || id == SET_UPDATES)
			change(id, guiChoiceClick(focus.screenRect(id), LABEL_W));
		else if (id == SET_NICKNAME)
			guiPush(new NicknameScreen(libConfig().nickname, [this](const std::string &s) { libConfig().nickname = s; save(); }));
		else if (id >= SET_SUB && id < SET_SUB + nfolders)
			toggleSubfolders(id - SET_SUB);
		else if (id >= SET_DEL && id < SET_DEL + nfolders)
			removeFolder(id - SET_DEL);
		else if (id == SET_ADD)
			guiPush(new FolderPicker(this));
		else if (id == SET_RESCAN)
			scan(true, "Rescanned every ROM");
		else if (id == SET_CONTROLS)
			guiPush(newControlsPage(ControlsFor()));
		else if (id == SET_ABOUT)
			guiPush(new AboutScreen);
		else if (id == SET_BACK)
			guiPop();
	}

	void addFolder(const std::string &path)
	{
		LibConfig &c = libConfig();
		const std::string k = folderKey(path);
		for (size_t i = 0; i < c.folders.size(); i++)
			if (folderKey(c.folders[i].path) == k) {
				status = c.folders[i].path + " is already in the list";
				focus.setFocus(SET_SUB + (int)i, true);
				return;
			}
		LibFolder f;
		f.path = path;
		f.subfolders = false;
		c.folders.push_back(f);
		save();
		enter();
		focus.setFocus(SET_SUB + (int)c.folders.size() - 1, true);
		scan(false, "Added " + path);
	}

private:
	GuiChoice cpu, render, shape, tv240, timing, skip3d, hires, border, updates, flicker, curStyle, curSpeed, language;
	int nfolders;                 // rows built by the last enter()
	std::string status, scanNote;   // scanNote: what led to the pending scan
	int list;
	int scanPending;
	bool scanForce, scanDrawn;

	void save()
	{
		if (!libSaveConfig())
			status = "Could not write " + libRoot() + "/config.ini";
	}

	void scan(bool force, const std::string &note)
	{
		scanPending = 1;
		scanForce |= force;
		scanDrawn = false;
		scanNote = note;
	}

	void change(int id, int dir)
	{
		LibConfig &c = libConfig();
		if (id == SET_CPU) {
			if (!cpu.step(dir))
				return;
			c.cpu = cpu.sel == (int)cpu.values.size() - 1 ? LIB_CPU_INTERP : LIB_CPU_JIT;
			save();
		} else if (id == SET_RENDER) {
			render.step(dir);
			c.render = (LibRender)(LIB_RENDER_SOFTWARE + render.sel);
			save();
		} else if (id == SET_TV240) {   // the library follows at once; on only after the question
			if (c.tv240 != LIB_TV240_ON) guiPush(newTv240Question(true, tvMode240, [this]() { setTv240(LIB_TV240_ON); }, true));
			else { tvMode240(false); setTv240(LIB_TV240_OFF); }
		} else if (id == SET_SHAPE) {   // at once
			shape.step(dir);
			tvSetShape(c.tvShape = shape.sel);
			save();
		} else if (id == SET_TIMING) {
			timing.step(dir);
			c.timing = (LibTiming)(LIB_TIMING_EXACT + timing.sel);
			save();
		} else if (id == SET_SKIP3D) {
			skip3d.step(dir);
			c.skip3d = (LibSkip3d)(LIB_SKIP3D_OFF + skip3d.sel);
			save();
		} else if (id == SET_HIRES) {
			hires.step(dir);
			c.hires = (LibHires)(LIB_HIRES_NORMAL + hires.sel);
			save();
		} else if (id == SET_BORDER) {
			border.step(dir);
			c.border = (LibBorder)(LIB_BORDER_NONE + border.sel);
			save();
		} else if (id == SET_UPDATES) {
			updates.step(dir);
			c.checkUpdates = updates.sel == 1;
			save();
		} else if (id == SET_FLICKER) {
			flicker.step(dir);
			c.flicker = (LibFlicker)(LIB_FLICKER_OFF + flicker.sel);
			save();
		} else if (id == SET_CURSTYLE) {
			curStyle.step(dir);
			c.curStyle = (LibCursorStyle)(LIB_CURSTYLE_HAND + curStyle.sel);
			save();
		} else if (id == SET_CURSPEED) {
			curSpeed.step(dir);
			c.curSpeed = (LibCursorSpeed)(LIB_CURSPEED_SLOW + curSpeed.sel);
			save();
		} else if (id == SET_LANGUAGE) {
			language.step(dir);
			c.language = (LibLanguage)(LIB_LANGUAGE_ENGLISH + language.sel);
			save();
		}
	}

	void setTv240(LibTv240 v)
	{
		libConfig().tv240 = v;
		tv240.sel = v - LIB_TV240_OFF;
		save();
	}

	void toggleSubfolders(int i)
	{
		LibFolder &f = libConfig().folders[i];
		f.subfolders = !f.subfolders;
		save();
		scan(false, std::string(f.subfolders ? "Subfolders on: " : "Subfolders off: ") + f.path);
	}

	void removeFolder(int i)
	{
		LibConfig &c = libConfig();
		const std::string note = "Removed " + c.folders[i].path;
		c.folders.erase(c.folders.begin() + i);
		save();
		enter();
		const int n = (int)c.folders.size();
		focus.setFocus(n ? SET_DEL + (i < n ? i : n - 1) : SET_ADD, true);
		scan(false, note);
	}
};

static void settingsAddFolder(SettingsScreen *s, const std::string &path) { s->addFolder(path); }

GuiScreen *newSettingsScreen() { return new SettingsScreen; }
