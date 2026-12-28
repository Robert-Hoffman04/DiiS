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
		            "DiiS \xE2\x80\x94 Nintendo DS and GBA emulator for Wii.\n"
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
#define PICK_ROW_H 21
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
		list = focus.addGroup(GuiRect(20, 54, 280, PICK_ROWS * PICK_ROW_H), PICK_ROW_H);
		for (size_t i = 0; i < dirs.size(); i++)
			focus.add(list, (int)i, GuiRect(0, (int)i * PICK_ROW_H, 280, PICK_ROW_H - 2));
		const int bar = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(bar, PICK_USE, GuiRect(20, 206, 100, 22), !cur.empty());
		focus.add(bar, PICK_UP, GuiRect(128, 206, 60, 22), !cur.empty());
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
			guiButton(r, "", false);
			guiTextBox(GUI_FONT_BODY, GuiRect(r.x + 7, r.y, r.w - 14, r.h), dirs[i].c_str(), GUI_COL_TEXT);
		}
		guiPopClip();
		if (dirs.size() > PICK_ROWS) {
			const int rows = (int)dirs.size(), thumb = view.h * PICK_ROWS / rows;
			const int y = view.y + (view.h - thumb) * focus.scroll(list) / ((rows - PICK_ROWS) * PICK_ROW_H);
			guiRect(GuiRect(view.x + view.w + 4, view.y, 3, view.h), guiRgba(200, 200, 200));
			guiRect(GuiRect(view.x + view.w + 4, y, 3, thumb), GUI_COL_ACCENT);
		}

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
#define SET_A3D 6
#define SET_TIMING 7
#define SET_SKIP3D 8
#define SET_HIRES 9
#define SET_BORDER 10
#define SET_CONTROLS 11
#define SET_SUB 100   // + folder: include-subfolders toggle
#define SET_DEL 200   // + folder: Remove

#define FOLDER_ROWS 2
#define FOLDER_ROW_H 22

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
		for (int a = LIB_A3D_GPU; a <= LIB_A3D_CPU; a++)
			a3d.add(libAlpha3dName((LibAlpha3d)a));
		a3d.sel = c.alpha3d - LIB_A3D_GPU;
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
		const size_t n = libGames().size();
		char buf[64];
		snprintf(buf, sizeof(buf), "%d game%s in the library", (int)n, n == 1 ? "" : "s");
		status = buf;
	}

	void enter()
	{
		focus.clear();
		const int top = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(top, SET_CPU, GuiRect(20, 29, 280, 14));
		focus.add(top, SET_RENDER, GuiRect(20, 43, 280, 14));
		focus.add(top, SET_A3D, GuiRect(20, 57, 280, 14));
		focus.add(top, SET_TIMING, GuiRect(20, 71, 280, 14));
		focus.add(top, SET_SKIP3D, GuiRect(20, 85, 280, 14));
		focus.add(top, SET_HIRES, GuiRect(20, 99, 280, 14));
		focus.add(top, SET_BORDER, GuiRect(20, 113, 280, 14));
		list = focus.addGroup(GuiRect(20, 142, 280, FOLDER_ROWS * FOLDER_ROW_H), FOLDER_ROW_H);
		nfolders = (int)libConfig().folders.size();
		for (int i = 0; i < nfolders; i++) {
			const int y = i * FOLDER_ROW_H;
			focus.add(list, SET_SUB + i, GuiRect(130, y, 96, FOLDER_ROW_H - 2));
			focus.add(list, SET_DEL + i, GuiRect(230, y, 50, FOLDER_ROW_H - 2));
		}
		const int bar = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(bar, SET_ADD, GuiRect(20, 206, 64, 22));
		focus.add(bar, SET_RESCAN, GuiRect(88, 206, 48, 22));
		focus.add(bar, SET_CONTROLS, GuiRect(140, 206, 58, 22));
		focus.add(bar, SET_ABOUT, GuiRect(202, 206, 44, 22));
		focus.add(bar, SET_BACK, GuiRect(256, 206, 44, 22));
		if (!focus.has(focus.focused()))
			focus.setFocus(SET_CPU, true);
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
		guiChoiceDraw(focus.screenRect(SET_CPU), "CPU", cpu, focus.isFocused(SET_CPU), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_RENDER), "Render mode", render, focus.isFocused(SET_RENDER), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_A3D), "3D transparency", a3d, focus.isFocused(SET_A3D), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_TIMING), "DS timing", timing, focus.isFocused(SET_TIMING), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_SKIP3D), "3D at 30 fps", skip3d, focus.isFocused(SET_SKIP3D), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_HIRES), "3D resolution", hires, focus.isFocused(SET_HIRES), false, LABEL_W);
		guiChoiceDraw(focus.screenRect(SET_BORDER), "Screen border", border, focus.isFocused(SET_BORDER), false, LABEL_W);

		guiText(GUI_FONT_BODY, 20, 128, "ROM folders", GUI_COL_TEXT);
		const LibConfig &c = libConfig();
		const GuiRect view = focus.view(list);
		if (c.folders.empty())
			guiTextBox(GUI_FONT_BODY, GuiRect(view.x, view.y, view.w, FOLDER_ROW_H),
			           "No ROM folders yet: Add folder picks one.", GUI_COL_DIM, GUI_ALIGN_CENTER);
		guiPushClip(view);
		for (int i = 0; i < (int)c.folders.size() && i < nfolders; i++) {
			const GuiRect s = focus.screenRect(SET_SUB + i);
			const GuiRect pathR(view.x, s.y, s.x - view.x - 4, s.h);
			if (s.y + s.h < view.y || s.y > view.y + view.h)
				continue;
			guiButton(pathR, "", false);
			guiTextBox(GUI_FONT_BODY, GuiRect(pathR.x + 6, pathR.y, pathR.w - 12, pathR.h), c.folders[i].path.c_str(), GUI_COL_TEXT);
			guiToggleDraw(s, "Subfolders", c.folders[i].subfolders, focus.isFocused(SET_SUB + i));
			const GuiRect d = focus.screenRect(SET_DEL + i);
			guiButton(d, "", false);
			guiTextBox(GUI_FONT_BODY, d, "Remove", GUI_COL_TEXT, GUI_ALIGN_CENTER);
		}
		guiPopClip();
		if (nfolders > FOLDER_ROWS) {
			const int thumb = view.h * FOLDER_ROWS / nfolders;
			const int y = view.y + (view.h - thumb) * focus.scroll(list) / ((nfolders - FOLDER_ROWS) * FOLDER_ROW_H);
			guiRect(GuiRect(view.x + view.w + 4, view.y, 3, view.h), guiRgba(200, 200, 200));
			guiRect(GuiRect(view.x + view.w + 4, y, 3, thumb), GUI_COL_ACCENT);
		}

		guiText(GUI_FONT_BODY, 20, 187, scanPending ? "Scanning..." :
		        focus.isFocused(SET_HIRES) ? "Double needs a screen layout with an enlarged screen." :
		        focus.isFocused(SET_BORDER) ? "There is none in the big and full layouts." : status.c_str(), GUI_COL_DIM, GUI_ALIGN_LEFT, 280);
		if (scanPending)
			scanDrawn = true;

		guiButton(focus.screenRect(SET_ADD), "Add folder", false);
		guiButton(focus.screenRect(SET_RESCAN), "Rescan", false);
		guiButton(focus.screenRect(SET_CONTROLS), "Controls", false);
		guiButton(focus.screenRect(SET_ABOUT), "About", false);
		guiButton(focus.screenRect(SET_BACK), "Back", true);
		const int f = focus.focused();
		if (f < SET_SUB || focus.visible(f))
			guiFocusFrame(focus.highlight());
	}

	bool step(int id, int dir)
	{
		if (id == SET_CPU || id == SET_RENDER || id == SET_A3D || id == SET_TIMING || id == SET_SKIP3D || id == SET_HIRES || id == SET_BORDER) {
			change(id, dir);
			return true;
		}
		return false;
	}

	void activate(int id)
	{
		if (id == SET_CPU)
			change(id, guiChoiceClick(focus.screenRect(id), LABEL_W));
		else if (id == SET_RENDER || id == SET_A3D || id == SET_TIMING || id == SET_SKIP3D || id == SET_HIRES || id == SET_BORDER)
			change(id, guiChoiceClick(focus.screenRect(id), LABEL_W));
		else if (id >= SET_SUB && id < SET_SUB + nfolders)
			toggleSubfolders(id - SET_SUB);
		else if (id >= SET_DEL && id < SET_DEL + nfolders)
			removeFolder(id - SET_DEL);
		else if (id == SET_ADD)
			guiPush(new FolderPicker(this));
		else if (id == SET_RESCAN)
			scan(true, "Rescanned every ROM");
		else if (id == SET_CONTROLS)
			guiPush(newControlsPage());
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
	GuiChoice cpu, render, a3d, timing, skip3d, hires, border;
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
		} else if (id == SET_A3D) {
			a3d.step(dir);
			c.alpha3d = (LibAlpha3d)(LIB_A3D_GPU + a3d.sel);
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
		}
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
