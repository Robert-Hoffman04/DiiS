/****************************************************************************
 * DiiS - gui_library.cpp
 *
 * The menu's home (menu rework phase 3): the Library screen (the scanned
 * games as an icon grid or a list of names, All / DS / GBA filter,
 * Settings) and the game panel
 * (its dialog box grown up over the grid: Play, the game's CPU / render
 * overrides, Load state). Laid out in the look of the DS system menu, 1:1:
 * the games page's 4-wide grid of placeholder boxes over a dialog box with
 * the focused game's title, which grows like the DS menu's options box.
 * Settings is gui_settings.cpp. guiLibraryRun() returns the picked ROM and
 * savestate slot; main() boots it.
 *
 * -DDIIS_GUI_TEST (Dolphin screenshot builds) scans sd:/DiiStest when it
 * exists instead of the configured folders.
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <string>
#include <algorithm>

#include "gui_menu.h"
#include "../ctrlssdl.h"
#include "../safe_file.h"
#include "../xfb.h"
#include "../update/diis_update.h"
#include "../library/lib_search.h"

#define NUM_SLOTS 10

// What the user picked (guiLibraryRun's result).
static std::string s_pickRom;
static int s_pickSlot;
static const char *s_note;   // guiLibraryRun's message, until it is shown

struct LibEntry {
	const LibGame *game;
	GuiImage icon;   // empty: generic
	std::string hay;   // what a search looks in: the title lines, the game id and the file name (libSearchFold()ed)
	std::string name, row;   // the list view's: the whole name (its order), and cut to fit a line
};

static const GuiImage &entryIcon(const LibEntry &e)
{
	return e.icon.data ? e.icon : guiGenericIcon(e.game->info.isGba);
}

//---------------------------------------------------------------------------
// Library screen (home)
//---------------------------------------------------------------------------
// The DS menu's games page: 64x64 placeholder boxes (art at 7..57) 64
// apart across, 60 down, 4 x 2 on screen.
#define GRID_COLS 4
#define GRID_ROWS 2
#define CELL_W 64
#define CELL_H 60
#define BOX_ART 7     // the box art's inset in its 64x64 sprite
#define BOX_SIZE 50   // and its size; the focus rect
#define GRID_X ((GUI_W - GRID_COLS * CELL_W) / 2)
#define GRID_Y 52
#define SETTINGS_ICON 21   // icon_settings art: 21x21
#define TAB_BASE 1000
#define TAB_SETTINGS (TAB_BASE + 3)
#define TAB_SEARCH (TAB_BASE + 4)   // beside the filters; Y (Wiimote: 2) opens it from anywhere on the screen
#define SEARCH_MAX_CHARS 40
static const char *const kTabs[4] = { "All", "DS", "GBA", "Settings" };

// The list view (config.ini view=List): a line per game between the tabs and
// the dialog box, wider than the grid for long names.
#define LIST_X 20
#define LIST_W (GUI_W - 2 * LIST_X)
#define LIST_Y 51
#define LIST_ROWS 7
#define LIST_ROW_H (GUI_ROW_H - 1)   // (seven fit so)
#define LIST_STEP (LIST_ROW_H + GUI_GAP)

// The games page's dialog box, anchored to the bottom safe edge: closed
// under the grid; the game panel grows it up over the top bar to the safe edge.
#define DLG_BOTTOM (GUI_H - GUI_SAFE_Y)
#define DLG_CLOSED_H (DLG_BOTTOM - (GRID_Y + GRID_ROWS * CELL_H + 4))
#define DLG_OPEN_H (DLG_BOTTOM - GUI_SAFE_Y)   // over the top bar
// Opening / closing eases out: each frame covers this share of what's
// left (at least DLG_MIN_STEP px), about 18 frames end to end. Steps are
// even: guiDialogBox() draws even heights (stripes in phase), so an odd
// height would move the bottom edge by a pixel.
#define DLG_EASE 0.2f
#define DLG_MIN_STEP 2
#define DLG_HEADER_H 40
static const GuiColor kDlgDim = guiRgba(190, 190, 190);

static GuiRect dialogRect(int h)
{
	return GuiRect(6, DLG_BOTTOM - h, GUI_W - 12, h);
}

// A game's icon and title lines (the font's own height apart, as the DS
// menu's title box, the block centred on the icon) and its id, in the
// header strip at the top of the dialog box.
static void drawGameHeader(const LibEntry &e, const GuiRect &box)
{
	const GuiRect in(box.x + 12, box.y + 8, box.w - 24, DLG_HEADER_H);
	const LibRomInfo &ri = e.game->info;
	const GuiImage &icon = entryIcon(e);
	guiImage(icon, in.x, in.y + (in.h - icon.h) / 2);
	const int tx = in.x + icon.w + 8, tw = in.x + in.w - tx;
	const int idW = guiTextWidth(GUI_FONT_BODY, ri.id.c_str()), lh = guiFontHeight(GUI_FONT_BODY);
	const int ty = in.y + (in.h - LIB_TITLE_LINES * lh) / 2;
	for (int l = 0; l < LIB_TITLE_LINES; l++)
		guiText(GUI_FONT_BODY, tx, ty + l * lh, ri.lines[l].c_str(), l ? kDlgDim : GUI_COL_TEXT_LIGHT,
		        GUI_ALIGN_LEFT, tw - idW - 8);
	guiText(GUI_FONT_BODY, in.x + in.w, in.y, ri.id.c_str(), kDlgDim, GUI_ALIGN_RIGHT);
}

// A game's name for the list: the DS banner's title lines without the publisher
// (the last of them), a GBA game's file name (the header has 12 capitals) or
// the first line of its banner.ini.
static std::string listName(const LibGame &g)
{
	const LibRomInfo &ri = g.info;
	const std::string file = libBaseName(g.path.c_str());
	if (ri.lines[0].empty() || (ri.isGba && ri.lines[1] == file))
		return file;
	return !ri.isGba && ri.nlines == 3 && !ri.lines[1].empty() ? ri.lines[0] + " " + ri.lines[1] : ri.lines[0];
}

// s cut to maxW with an ellipsis, once: guiText() would do it every frame.
static std::string fitName(const std::string &s, int maxW)
{
	if (guiTextWidth(GUI_FONT_BODY, s.c_str()) <= maxW)
		return s;
	std::string cut = "\xE2\x80\xA6";
	for (const char *p = s.c_str(); *p;) {
		guiUtf8Next(p);
		std::string t(s.c_str(), p - s.c_str());
		t.erase(t.find_last_not_of(' ') + 1);
		t += "\xE2\x80\xA6";
		if (guiTextWidth(GUI_FONT_BODY, t.c_str()) > maxW)
			break;
		cut = t;
	}
	return cut;
}

//---------------------------------------------------------------------------
// Game panel: the Library's dialog box grown up over the grid (the DS
// menu's per-game options box): Play, the game's CPU / render overrides,
// its savestates. A dialog over the Library; B shrinks it back.
//---------------------------------------------------------------------------
#define GP_PLAY 0
#define GP_CPU 1
#define GP_RENDER 2
#define GP_TV240 3
#define GP_TIMING 4
#define GP_SKIP3D 5
#define GP_CHEATS 6
#define GP_HIRES 7
#define GP_BORDER 8
#define GP_CONTROLS 9
#define GP_SLOT2 10
#define GP_CURSPEED 11
#define GP_CURSTYLE 12
#define GP_LANGUAGE 13
#define GP_FLICKER 14
#define GP_SLOT 100   // + slot
#define GP_LABEL_W 100
#define GP_PLAY_H 18
#define GP_TOP_W 92   // Play, Cheats, Controls: they fill the width of the list
// The settings (they scroll) and one row of slots (it scrolls) fill the box; without slots the settings get the room.
#define GP_ROWS 5
#define GP_ROWS_NOSLOTS 7
#define GP_SLOTS_X 4   // slots in a row
#define GP_SLOT_H 26
#define GP_SLOT_W 68

class GamePanel : public GuiScreen {
public:
	GamePanel(const LibEntry &e) : entry(e), h(DLG_CLOSED_H), closing(false), nslots(0), list(0), slots(0)
	{
		libTakeOldSettings(*e.game);   // (may give it its folder)
		// Slots that exist in the game's folder (none until it has one).
		const std::string &dir = e.game->dir;
		for (int s = 0; !dir.empty() && s < NUM_SLOTS; s++) {
			char p[512];
			snprintf(p, sizeof(p), "%sstate%d.ds%d", dir.c_str(), s, s);
			struct stat st;
			if (!sfStat(p, &st))
				continue;
			slot[nslots] = s;
			const time_t t = st.st_mtime;
			struct tm *tm = localtime(&t);
			if (tm)
				strftime(date[nslots], sizeof(date[0]), "%m-%d %H:%M", tm);
			else
				date[nslots][0] = 0;
			nslots++;
		}

		if (!dir.empty())
			libLoadGameSettings(dir, ov);
		const LibConfig &c = libConfig();
#ifdef DIIS_JIT
		cpu.add(std::string("Default (") + libCpuName(c.cpu) + ")");
		menuAddCpuValues(cpu);
		cpu.sel = ov.cpu;   // DEFAULT, JIT, INTERP
#else
		menuAddCpuValues(cpu);   // Interpreter only: nothing to override
		ov.cpu = LIB_CPU_DEFAULT;
#endif
		render.add(std::string("Default (") + libRenderName(c.render) + ")");
		for (int r = LIB_RENDER_SOFTWARE; r <= LIB_RENDER_GXFAST; r++)
			render.add(libRenderName((LibRender)r));
		render.sel = ov.render;   // DEFAULT, SOFTWARE, GXACCURATE, GXFAST
		tv240.add(std::string("Default (") + libTv240Name(c.tv240) + ")");
		for (int t = LIB_TV240_OFF; t <= LIB_TV240_ON; t++)
			tv240.add(libTv240Name((LibTv240)t));
		tv240.sel = ov.tv240;   // DEFAULT, OFF, ON
		timing.add(std::string("Default (") + libTimingName(c.timing) + ")");
		for (int t = LIB_TIMING_EXACT; t <= LIB_TIMING_RELAXED; t++)
			timing.add(libTimingName((LibTiming)t));
		timing.sel = ov.timing;   // DEFAULT, EXACT, RELAXED
		skip3d.add(std::string("Default (") + libSkip3dName(c.skip3d) + ")");
		for (int s = LIB_SKIP3D_OFF; s <= LIB_SKIP3D_AUTO; s++)
			skip3d.add(libSkip3dName((LibSkip3d)s));
		skip3d.sel = ov.skip3d;   // DEFAULT, OFF, AUTO
		hires.add(std::string("Default (") + libHiresName(c.hires) + ")");
		for (int h = LIB_HIRES_NORMAL; h <= LIB_HIRES_DOUBLE; h++)
			hires.add(libHiresName((LibHires)h));
		hires.sel = ov.hires;   // DEFAULT, NORMAL, DOUBLE
		border.add(std::string("Default (") + libBorderName(c.border) + ")");
		for (int b = LIB_BORDER_NONE; b <= LIB_BORDER_PURPLE; b++)
			border.add(libBorderName((LibBorder)b));
		border.sel = ov.border;   // DEFAULT, NONE, SILVER, GREY, PURPLE
		flicker.add(std::string("Default (") + libFlickerName(c.flicker) + ")");
		for (int v = LIB_FLICKER_OFF; v <= LIB_FLICKER_ON; v++)
			flicker.add(libFlickerName((LibFlicker)v));
		flicker.sel = ov.flicker;   // DEFAULT, OFF, ON
		curStyle.add(std::string("Default (") + libCursorStyleName(c.curStyle) + ")");
		for (int s = LIB_CURSTYLE_HAND; s <= LIB_CURSTYLE_DOT; s++)
			curStyle.add(libCursorStyleName((LibCursorStyle)s));
		curStyle.sel = ov.curStyle;   // DEFAULT, HAND, SMALL, DOT
		curSpeed.add(std::string("Default (") + libCursorSpeedName(c.curSpeed) + ")");
		for (int s = LIB_CURSPEED_SLOW; s <= LIB_CURSPEED_FAST; s++)
			curSpeed.add(libCursorSpeedName((LibCursorSpeed)s));
		curSpeed.sel = ov.curSpeed;   // DEFAULT, SLOW, NORMAL, FAST
		language.add(std::string("Default (") + libLanguageName(c.language) + ")");
		for (int l = LIB_LANGUAGE_ENGLISH; l <= LIB_LANGUAGE_JAPANESE; l++)
			language.add(libLanguageName((LibLanguage)l));
		language.sel = ov.language;   // DEFAULT, ENGLISH, ...
		slot2 = menuSlot2Choice(ov);
	}

	bool opaque() const { return false; }

	void enter()
	{
		// Laid out in the open box.
		const GuiRect b = dialogRect(DLG_OPEN_H);
		const int x = b.x + 12, w = b.w - 24, y = b.y + 8 + DLG_HEADER_H;
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(g, GP_PLAY, GuiRect(x, y + GUI_FOCUS_OUT, GP_TOP_W, GP_PLAY_H));
		const bool gba = entry.game->info.isGba;
		focus.add(g, GP_CONTROLS, GuiRect(x + (gba ? 1 : 2) * (GP_TOP_W + GUI_GAP), y + GUI_FOCUS_OUT, GP_TOP_W, GP_PLAY_H));
		if (!gba) {
			focus.add(g, GP_CHEATS, GuiRect(x + GP_TOP_W + GUI_GAP, y + GUI_FOCUS_OUT, GP_TOP_W, GP_PLAY_H));
			const CheatsFor c = cheatsFor();
			const std::string on = cheatsLabel(c);
			cheats = on.empty() ? "Cheats" : "Cheats (" + on + ")";
		}
		list = focus.addGroup(GuiRect(x, y + GUI_FOCUS_OUT + GP_PLAY_H + GUI_GAP, w, guiRowsH(nslots ? GP_ROWS : GP_ROWS_NOSLOTS)), GUI_ROW_H + GUI_GAP);
		static const int kRows[] = { GP_CPU, GP_RENDER, GP_TV240, GP_TIMING, GP_SKIP3D, GP_HIRES, GP_BORDER, GP_FLICKER };   // (240p among the first GP_ROWS)
		for (int i = 0; i < (int)(sizeof(kRows) / sizeof(kRows[0])); i++)
			focus.add(list, kRows[i], guiRow(i, w), !libTv240On(ov.tv240) || kRows[i] != GP_HIRES);
		if (!gba) {
			const int n = (int)(sizeof(kRows) / sizeof(kRows[0]));
			focus.add(list, GP_CURSTYLE, guiRow(n, w));
			focus.add(list, GP_CURSPEED, guiRow(n + 1, w));
			focus.add(list, GP_LANGUAGE, guiRow(n + 2, w));
			focus.add(list, GP_SLOT2, guiRow(n + 3, w));
		}
		slots = focus.addGroup(GuiRect(x, y + 140, w, GP_SLOT_H), GP_SLOT_H + GUI_GAP);
		for (int i = 0; i < nslots; i++)
			focus.add(slots, GP_SLOT + slot[i], GuiRect((i % GP_SLOTS_X) * (GP_SLOT_W + GUI_GAP), guiRow(i / GP_SLOTS_X, 0, GP_SLOT_H).y, GP_SLOT_W, GP_SLOT_H));
		if (!focus.has(focus.focused()))
			focus.setFocus(GP_PLAY, true);
		focus.keepScroll(list);
		focus.keepScroll(slots);
	}

	void resume() { enter(); }   // (the Cheats page may have changed how many are on)

	void update(const GuiInput &)
	{
		const int target = closing ? DLG_CLOSED_H : DLG_OPEN_H;
		const int left = target - h, d = (int)(left * DLG_EASE) & ~1;
		if (left > 0)
			h += d > DLG_MIN_STEP ? d : DLG_MIN_STEP < left ? DLG_MIN_STEP : left;
		else if (left < 0)
			h += d < -DLG_MIN_STEP ? d : -DLG_MIN_STEP > left ? -DLG_MIN_STEP : left;
		if (closing && h == DLG_CLOSED_H)
			guiPop();
	}

	void draw()
	{
		const GuiRect b = dialogRect(h);
		guiDialogBox(b);
		drawGameHeader(entry, b);

		// The items are laid out in the open box; they ride its top edge
		// (sliding up into view as it grows, down as it shrinks), clipped
		// to its inside.
		const int dy = b.y - dialogRect(DLG_OPEN_H).y;
		const int clipH = b.h - 16 - DLG_HEADER_H;
		if (clipH <= 0)
			return;
		guiPushClip(GuiRect(b.x, b.y + 8 + DLG_HEADER_H, b.w, clipH));
		guiButton(at(GP_PLAY), "Play", true);
		if (focus.has(GP_CHEATS)) guiButton(at(GP_CHEATS), cheats.c_str(), false);
		guiButton(at(GP_CONTROLS), "Controls", false);
		GuiRect rowsV = focus.view(list);
		rowsV.y += dy;
		guiPushClip(rowsV);
		guiChoiceDraw(at(GP_CPU), "CPU", cpu, focus.isFocused(GP_CPU), ov.cpu != LIB_CPU_DEFAULT, GP_LABEL_W);
		guiChoiceDraw(at(GP_RENDER), "Render mode", render, focus.isFocused(GP_RENDER),
		              ov.render != LIB_RENDER_DEFAULT, GP_LABEL_W);
		guiChoiceDraw(at(GP_TV240), "240p (CRT TV)", tv240, focus.isFocused(GP_TV240),
		              ov.tv240 != LIB_TV240_DEFAULT, GP_LABEL_W);
		guiChoiceDraw(at(GP_TIMING), "DS timing", timing, focus.isFocused(GP_TIMING),
		              ov.timing != LIB_TIMING_DEFAULT, GP_LABEL_W);
		guiChoiceDraw(at(GP_SKIP3D), "3D at 30 fps", skip3d, focus.isFocused(GP_SKIP3D),
		              ov.skip3d != LIB_SKIP3D_DEFAULT, GP_LABEL_W);
		guiChoiceDraw(at(GP_HIRES), "3D resolution", hires, focus.isFocused(GP_HIRES),
		              ov.hires != LIB_HIRES_DEFAULT, GP_LABEL_W, !libTv240On(ov.tv240));
		guiChoiceDraw(at(GP_BORDER), "Screen border", border, focus.isFocused(GP_BORDER),
		              ov.border != LIB_BORDER_DEFAULT, GP_LABEL_W);
		guiChoiceDraw(at(GP_FLICKER), "Flicker filter", flicker, focus.isFocused(GP_FLICKER),
		              ov.flicker != LIB_FLICKER_DEFAULT, GP_LABEL_W);
		if (focus.has(GP_CURSTYLE))
			guiChoiceDraw(at(GP_CURSTYLE), "Cursor style", curStyle, focus.isFocused(GP_CURSTYLE),
			              ov.curStyle != LIB_CURSTYLE_DEFAULT, GP_LABEL_W);
		if (focus.has(GP_CURSPEED))
			guiChoiceDraw(at(GP_CURSPEED), "Cursor speed", curSpeed, focus.isFocused(GP_CURSPEED),
			              ov.curSpeed != LIB_CURSPEED_DEFAULT, GP_LABEL_W);
		if (focus.has(GP_LANGUAGE))
			guiChoiceDraw(at(GP_LANGUAGE), "DS language", language, focus.isFocused(GP_LANGUAGE),
			              ov.language != LIB_LANGUAGE_DEFAULT, GP_LABEL_W);
		if (focus.has(GP_SLOT2))
			guiChoiceDraw(at(GP_SLOT2), "Slot-2 accessory", slot2, focus.isFocused(GP_SLOT2), slot2.sel != 0, GP_LABEL_W);
		guiPopClip();
		menuScrollBar(focus, list, guiRgba(90, 90, 90), dy);

		const int ty = rowsV.y + rowsV.h + (nslots ? 5 : 3);
		guiText(GUI_FONT_BODY, rowsV.x, ty, "Load state", GUI_COL_TEXT_LIGHT);
		if (focus.isFocused(GP_BORDER) && libTv240On(ov.tv240) && ov.layout240 >= 2 && !entry.game->info.isGba)
			guiText(GUI_FONT_BODY, rowsV.x + rowsV.w, ty, "None with both screens", kDlgDim, GUI_ALIGN_RIGHT);
		else if (focus.isFocused(GP_HIRES) && !entry.game->info.isGba && (ov.hires ? ov.hires : libConfig().hires) == LIB_HIRES_DOUBLE)
			guiText(GUI_FONT_BODY, rowsV.x + rowsV.w, ty, "Needs an enlarged screen", kDlgDim, GUI_ALIGN_RIGHT);
		else if (focus.isFocused(GP_FLICKER))
			guiText(GUI_FONT_BODY, rowsV.x + rowsV.w, ty, "Steadier, slightly softer", kDlgDim, GUI_ALIGN_RIGHT);
		else if (focus.isFocused(GP_CURSPEED))
			guiText(GUI_FONT_BODY, rowsV.x + rowsV.w, ty, "For a stick pushed far", kDlgDim, GUI_ALIGN_RIGHT);
		else if (focus.isFocused(GP_LANGUAGE))
			guiText(GUI_FONT_BODY, rowsV.x + rowsV.w, ty, "If the game has it", kDlgDim, GUI_ALIGN_RIGHT);
		else if (focus.isFocused(GP_SLOT2))
			guiText(GUI_FONT_BODY, rowsV.x + rowsV.w, ty, menuSlot2Hint(ov), kDlgDim, GUI_ALIGN_RIGHT);
		if (!nslots)
			guiText(GUI_FONT_BODY, rowsV.x + 60, ty, "none saved yet", kDlgDim);
		GuiRect view = focus.view(slots);
		view.y += dy;
		guiPushClip(view);
		for (int i = 0; i < nslots; i++) {
			const GuiRect r = at(GP_SLOT + slot[i]);
			char label[16];
			snprintf(label, sizeof(label), "Slot %d", slot[i]);
			guiButton(r, "", false);
			guiTextBox(GUI_FONT_BODY, GuiRect(r.x, r.y + 2, r.w, 11), label, GUI_COL_TEXT, GUI_ALIGN_CENTER);
			guiTextBox(GUI_FONT_BODY, GuiRect(r.x, r.y + 13, r.w, 11), date[i], GUI_COL_DIM, GUI_ALIGN_CENTER);
		}
		guiPopClip();
		menuScrollBar(focus, slots, guiRgba(90, 90, 90), dy);
		const GuiRect hl = focus.highlight();
		guiFocusFrame(GuiRect(hl.x, hl.y + dy, hl.w, hl.h));
		guiPopClip();
	}

	bool step(int id, int dir)
	{
		if (!isOpen() || (id != GP_CPU && id != GP_RENDER && id != GP_TIMING && id != GP_SKIP3D && id != GP_HIRES && id != GP_BORDER && id != GP_FLICKER && id != GP_TV240 && id != GP_CURSTYLE && id != GP_CURSPEED && id != GP_LANGUAGE && id != GP_SLOT2))
			return !isOpen();   // no navigation while it moves
		change(id, dir);
		return true;
	}

	void activate(int id)
	{
		if (!isOpen())
			return;
		if (id == GP_CPU || id == GP_RENDER || id == GP_TIMING || id == GP_SKIP3D || id == GP_HIRES || id == GP_BORDER || id == GP_FLICKER || id == GP_TV240 || id == GP_CURSTYLE || id == GP_CURSPEED || id == GP_LANGUAGE || id == GP_SLOT2) {
			change(id, guiChoiceClick(focus.screenRect(id), GP_LABEL_W));
			return;
		}
		if (id == GP_CHEATS) {
			guiPush(newCheatsPage(cheatsFor()));
			return;
		}
		if (id == GP_CONTROLS) {
			ControlsFor c;
			c.game = &ov;
			c.gba = entry.game->info.isGba;
			c.title = entry.game->info.lines[0];
			c.save = [this]() { return libSaveGameOverrides(*entry.game, ov); };
			guiPush(newControlsPage(c));
			return;
		}
		s_pickRom = entry.game->path;
		s_pickSlot = id >= GP_SLOT ? id - GP_SLOT : -1;
		guiQuit(0);
	}

	bool back()
	{
		closing = true;   // update() shrinks it, then pops
		return false;
	}

private:
	LibEntry entry;
	int h;          // the box's current height
	bool closing;
	int nslots;
	int list, slots;   // focus groups: the settings, the slots
	int slot[NUM_SLOTS];
	char date[NUM_SLOTS][20];
	LibGameSettings ov;
	GuiChoice cpu, render, tv240, timing, skip3d, hires, border, flicker, curStyle, curSpeed, language, slot2;
	std::string cheats;

	CheatsFor cheatsFor() const
	{
		CheatsFor c;
		c.info = entry.game->info;
		c.rom = entry.game->path;
		c.dir = entry.game->dir.empty() ? libFindGameDir(c.info.id) : entry.game->dir;
		c.running = false;
		return c;
	}

	bool isOpen() const { return !closing && h == DLG_OPEN_H; }

	// An item's rect where it is drawn: moved with the box's top edge.
	GuiRect at(int id) const
	{
		GuiRect r = focus.screenRect(id);
		r.y += dialogRect(h).y - dialogRect(DLG_OPEN_H).y;
		return r;
	}

	void change(int id, int dir)
	{
		if (id == GP_CPU) {
			if (!cpu.step(dir))
				return;
			ov.cpu = (LibCpu)cpu.sel;
		} else if (id == GP_RENDER) {
			render.step(dir);
			ov.render = (LibRender)render.sel;
		} else if (id == GP_SKIP3D) {
			skip3d.step(dir);
			ov.skip3d = (LibSkip3d)skip3d.sel;
		} else if (id == GP_HIRES) {
			hires.step(dir);
			ov.hires = (LibHires)hires.sel;
		} else if (id == GP_BORDER) {
			border.step(dir);
			ov.border = (LibBorder)border.sel;
		} else if (id == GP_FLICKER) {
			flicker.step(dir);
			ov.flicker = (LibFlicker)flicker.sel;
		} else if (id == GP_CURSTYLE) {
			curStyle.step(dir);
			ov.curStyle = (LibCursorStyle)curStyle.sel;
		} else if (id == GP_CURSPEED) {
			curSpeed.step(dir);
			ov.curSpeed = (LibCursorSpeed)curSpeed.sel;
		} else if (id == GP_LANGUAGE) {
			language.step(dir);
			ov.language = (LibLanguage)language.sel;
		} else if (id == GP_SLOT2) {
			slot2.step(dir);
			menuSlot2Set(ov, slot2.sel);
		} else if (id == GP_TV240) {
			tv240.step(dir);
			const LibTv240 v = (LibTv240)tv240.sel;
			if (libTv240On(v) && !g_tv240) {   // on only after the question, which is asked in 240p (the library is not in it)
				tv240.sel = ov.tv240;
				guiPush(newTv240Question(false, tvMode240, [this, v]() { setTv240(v); }));
				return;
			}
			setTv240(v);
			enter();
			return;
		} else {
			timing.step(dir);
			ov.timing = (LibTiming)timing.sel;
		}
		save();
	}

	void save() { if (!libSaveGameOverrides(*entry.game, ov)) guiWriteFailed("game.ini"); }
	void setTv240(LibTv240 v)   // (3D resolution is grey with it)
	{
		tv240.sel = ov.tv240 = v;
		save();
	}
};

class LibraryScreen : public GuiScreen {
public:
	LibraryScreen() : filter(0), grid(0), lastGame(-1)
	{
		load(libScan(false));   // sorted by first title line
	}
	~LibraryScreen() { unload(); }

	void resume()
	{
		// Settings changed the ROM folders or rescanned: the entries point
		// into the old scan.
		if (generation != libGeneration()) {
			unload();
			load(libScan(false));
			lastGame = -1;   // (the numbers are the old scan's)
			enter();
		}
	}

	void enter()
	{
		focus.clear();
		const int bar = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		// Filters sized to their labels from the left; Settings is the DS
		// menu's spanner icon at the right.
		int x = GRID_X;
		for (int t = 0; t < 3; t++) {
			const int w = guiTextWidth(GUI_FONT_BODY, kTabs[t]) + 16;
			focus.add(bar, TAB_BASE + t, GuiRect(x, 29, w, 18));
			x += w + 6;
		}
		focus.add(bar, TAB_SETTINGS, GuiRect(GRID_X + GRID_COLS * CELL_W - SETTINGS_ICON, 27, SETTINGS_ICON, SETTINGS_ICON));
		// The search box takes what is left between the filters and Settings.
		focus.add(bar, TAB_SEARCH, GuiRect(x, 29, GRID_X + GRID_COLS * CELL_W - SETTINGS_ICON - 6 - x, 18));
		const bool list = libConfig().listView;
		grid = list ? focus.addGroup(GuiRect(LIST_X, LIST_Y, LIST_W, guiRowsH(LIST_ROWS, LIST_ROW_H)), LIST_STEP) :
		       focus.addGroup(GuiRect(GRID_X, GRID_Y, GRID_COLS * CELL_W, GRID_ROWS * CELL_H), CELL_H);
		shown.clear();
		for (size_t i = 0; i < all.size(); i++) {
			const bool gba = all[i].game->info.isGba;
			if ((filter == 0 || (filter == 1 && !gba) || (filter == 2 && gba)) && libSearchMatch(all[i].hay.c_str(), words.c_str()))
				shown.push_back((int)i);
		}
		if (list)   // by the name it shows
			std::stable_sort(shown.begin(), shown.end(), [this](int a, int b) { return strcasecmp(all[a].name.c_str(), all[b].name.c_str()) < 0; });
		for (size_t n = 0; n < shown.size(); n++)
			focus.add(grid, shown[n], list ? guiRow(n, LIST_W, LIST_ROW_H) :
			          GuiRect((n % GRID_COLS) * CELL_W + BOX_ART, (n / GRID_COLS) * CELL_H + BOX_ART, BOX_SIZE, BOX_SIZE));
		if (!focus.has(focus.focused()))
			focus.setFocus(shown.empty() ? TAB_BASE + filter : shown[0], true);
		if (s_note) guiPush(newMessageBox(s_note));
		s_note = NULL;
	}

	void update(const GuiInput &in)
	{
		if (diisUpdateNotice()) {   // a newer release is out: the popup, which has the buttons
			guiPush(newUpdateScreen());
			return;
		}
		if (focus.focused() >= 0 && focus.focused() < TAB_BASE) lastGame = focus.focused();
		// B held at the start turns 240p off for who sees nothing (main()). A Wiimote may connect only now: a second of it, in the first ten.
		static int frames, held;
		if (g_tv240 && frames < 600) {
			frames++;
			held = in.held & GUI_BTN_B ? held + 1 : 0;
			if (held == 60) menuTv240Off();
		}
		if (in.down & GUI_BTN_Y) openSearch();   // (B ends it: back())
		if (in.down & GUI_BTN_X) {   // icons / list; the chosen game stays
			libConfig().listView = !libConfig().listView;
			if (!libSaveConfig()) guiWriteFailed("config.ini");
			enter();
			focus.setFocus(focus.focused(), true);
		}
		if (libConfig().listView) {
			if (in.down & (GUI_BTN_PLUS | GUI_BTN_R)) page(1);
			if (in.down & (GUI_BTN_MINUS | GUI_BTN_L)) page(-1);
		} else {
			if (in.down & GUI_BTN_PLUS) focus.scrollBy(grid, 1);
			if (in.down & GUI_BTN_MINUS) focus.scrollBy(grid, -1);
		}
	}

	// Left / Right on a line of the list: a page.
	bool step(int id, int dir)
	{
		if (!libConfig().listView || id >= TAB_BASE)
			return false;
		page(dir);
		return true;
	}

	void activate(int id)
	{
		if (id == TAB_SETTINGS) {
			guiPush(newSettingsScreen());
		} else if (id == TAB_SEARCH) {
			openSearch();
		} else if (id >= TAB_BASE) {
			filter = id - TAB_BASE;
			enter();
		} else {
			guiPush(new GamePanel(all[id]));
		}
	}

	// The root screen: Home leaves, B only ends a search.
	bool back()
	{
		if (!search.empty()) setSearch("");
		return false;
	}

	void draw()
	{
		menuBackground();
		const BtnKind hand = ctrlsInHand();
		const bool wiimote = hand == BK_WIIMOTE || hand == BK_NUNCHUK;
		char keys[48];
		snprintf(keys, sizeof(keys), "%s: %s   %s", wiimote ? "1" : "X", libConfig().listView ? "Icons" : "List",
		         !search.empty() ? "B: Clear search" : wiimote ? "2: Search" : "Y: Search");
		menuHeader("Library", keys);
		for (int t = 0; t < 3; t++)
			guiButton(focus.screenRect(TAB_BASE + t), kTabs[t], t == filter);
		// The words searched for, in the accent colour; what does not fit is cut, clear of the focus corners.
		const GuiRect sb = focus.screenRect(TAB_SEARCH);
		guiButton(sb, "", !search.empty());
		guiTextBox(GUI_FONT_BODY, GuiRect(sb.x + 8, sb.y, sb.w - 16, sb.h), search.empty() ? "Search" : search.c_str(),
		           search.empty() ? GUI_COL_TEXT : GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		const GuiRect sr = focus.screenRect(TAB_SETTINGS);
		guiImage(guiGfx(GUI_GFX_ICON_SETTINGS, focus.isFocused(TAB_SETTINGS) ? 1 : 0), sr.x, sr.y, GUI_DS_SCALE);

		// Grid, clipped to its view; a scroll bar when it scrolls.
		const GuiRect view = focus.view(grid);
		if (shown.empty() && guiTop() == this) {
			const std::string none = std::string(filter == 1 ? "No DS game" : filter == 2 ? "No GBA game" : "No game") +
			                         " matches \"" + search + "\".\n\nB clears the search.";
			const char *msg = all.empty() ? "No games found.\n\nAdd the folders that hold your .nds and .gba files in Settings > ROM folders." :
			                  !search.empty() ? none.c_str() : filter == 1 ? "No DS games in the library." : "No GBA games in the library.";
			guiDialogBox(view);
			guiTextWrap(GUI_FONT_BODY, GuiRect(view.x + 20, view.y + 35, view.w - 40, view.h - 45), msg, GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		}
		guiPushClip(GuiRect(0, view.y, GUI_W, view.h));
		if (libConfig().listView) {
			// Only the lines in the view.
			const int s = focus.scroll(grid), f = focus.focused();
			for (size_t n = s / LIST_STEP; n < shown.size() && (int)n * LIST_STEP - s < view.h; n++) {
				const LibEntry &e = all[shown[n]];
				guiRowDraw(GuiRect(view.x, view.y + (int)n * LIST_STEP - s, view.w, LIST_ROW_H), e.row.c_str(),
				           e.game->info.isGba ? "GBA" : "DS", true, shown[n] == f);
			}
		} else for (size_t n = 0; n < shown.size(); n++) {
			const int id = shown[n];
			if (!focus.visible(id))
				continue;
			const GuiRect r = focus.screenRect(id);
			guiImage(guiGfx(GUI_GFX_BOXART_PLACEHOLDER), r.x - BOX_ART, r.y - BOX_ART, GUI_DS_SCALE);
			guiImage(entryIcon(all[id]), r.x + (r.w - 32 * GUI_DS_SCALE) / 2, r.y + (r.h - 32 * GUI_DS_SCALE) / 2, GUI_DS_SCALE);
		}
		guiPopClip();
		menuScrollBar(focus, grid, guiRgba(200, 200, 200));
		if (focus.visible(focus.focused()))
			guiFocusFrame(focus.highlight());

		// The games page's dialog box: the focused game's title lines as
		// stored, and its id. Hidden while a modal dialog is on top.
		if (guiTop() == this) {
			const GuiRect info = dialogRect(DLG_CLOSED_H);
			guiDialogBox(info);
			const GuiRect in = GuiRect(info.x + 12, info.y + 8, info.w - 24, info.h - 16);
			const int f = focus.focused();
			if (f >= 0 && f < TAB_BASE) {
				drawGameHeader(all[f], info);
			} else if (f == TAB_SETTINGS) {
				guiTextBox(GUI_FONT_BODY, in, "Settings, controls, ROM folders, About", GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
			} else if (f == TAB_SEARCH) {
				guiTextBox(GUI_FONT_BODY, in, "Search by title, file name or game id", GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
			} else if (f >= TAB_BASE && !shown.empty()) {
				char buf[64];
				snprintf(buf, sizeof(buf), "%d game%s %s", (int)shown.size(), shown.size() == 1 ? "" : "s", search.empty() ? "shown" : "found");
				guiTextBox(GUI_FONT_BODY, in, buf, GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
			}
		}
	}

private:
	std::vector<LibEntry> all;
	std::vector<int> shown;
	int filter;   // 0 all, 1 DS, 2 GBA
	int grid;
	unsigned generation;
	std::string search;   // shows the games whose title, id or file name has all its words; "": all
	std::string words;    // it as it is compared
	int lastGame;         // the game that had the focus last, -1 none

	// The keyboard's Clear and OK with nothing typed end the search, as B here does.
	void openSearch()
	{
		KeyboardFor k;
		k.title = "Search games";
		k.text = search;
		k.max = SEARCH_MAX_CHARS;
		k.clear = true;
		k.full = "That is as long as a search can be.";
		k.hint = "Title, file name or game id.  B: delete.  + or Start: OK.";
		k.ok = [this](const std::string &typed) -> const char * { setSearch(typed); return 0; };
		guiPush(newKeyboard(k));
	}

	// The chosen game stays if it is still shown, else the first one is chosen (none: the search box).
	void setSearch(const std::string &typed)
	{
		const int f = focus.focused(), keep = f >= 0 && f < TAB_BASE ? f : lastGame;
		search = typed.find_first_not_of(' ') == std::string::npos ? "" : typed;
		words = libSearchFold(search.c_str());
		enter();
		const bool kept = std::find(shown.begin(), shown.end(), keep) != shown.end();
		focus.setFocus(kept ? keep : shown.empty() ? TAB_SEARCH : shown[0], true);
	}

	// A screenful of the list up or down, from the chosen line; from the tabs the list scrolls.
	void page(int dir)
	{
		const std::vector<int>::iterator it = std::find(shown.begin(), shown.end(), focus.focused());
		if (it == shown.end()) {
			focus.scrollBy(grid, dir * LIST_ROWS);
			return;
		}
		const int n = (int)(it - shown.begin()) + dir * LIST_ROWS, last = (int)shown.size() - 1;
		focus.setFocus(shown[n < 0 ? 0 : n > last ? last : n]);
	}

	void load(const std::vector<LibGame> &games)
	{
		generation = libGeneration();
		// (a line's room: its margins, and the DS / GBA mark at the right)
		const int room = LIST_W - 2 * GUI_ROW_PAD - 8 - guiTextWidth(GUI_FONT_BODY, "GBA");
		for (size_t i = 0; i < games.size(); i++) {
			LibEntry e;
			e.game = &games[i];
			// (without ".nds" / ".gba": "ds" would find every DS game)
			std::string hay = libBaseName(games[i].path.c_str());
			hay.erase(std::min(hay.size(), hay.rfind('.')));
			for (int l = 0; l < games[i].info.nlines; l++)
				hay += " " + games[i].info.lines[l];
			e.hay = libSearchFold((hay + " " + games[i].info.id).c_str());
			e.name = listName(games[i]);
			e.row = fitName(e.name, room);
			if (games[i].hasIcon)
				guiImageCreate(e.icon, games[i].icon, LIB_ICON_W, LIB_ICON_H);
			all.push_back(e);
		}
	}
	void unload()
	{
		for (size_t i = 0; i < all.size(); i++)
			guiImageFree(all[i].icon);
		all.clear();
	}
};

void menuTv240Off()
{
	tvMode240(false);
	libConfig().tv240 = LIB_TV240_OFF;
	libSaveConfig();
}

void guiNote(const char *text) { guiMessage(text); }

int guiLibraryRun(std::string &rom, int &stateSlot, const char *note)
{
#ifdef DIIS_GUI_TEST
	// The Dolphin screenshot setup's own folder, if it's there.
	DIR *d = opendir("sd:/DiiStest");
	if (d) {
		closedir(d);
		libConfig().folders.clear();
		LibFolder f = { "sd:/DiiStest", false };
		libConfig().folders.push_back(f);
	}
#endif
	s_pickRom.clear();
	s_pickSlot = -1;
	s_note = note;
	const int r = guiRun(new LibraryScreen, note != 0);   // (held from the game it follows: not a press of the box)
	if (r == GUI_EXIT || s_pickRom.empty())
		return GUI_EXIT;
	rom = s_pickRom;
	stateSlot = s_pickSlot;
	return 0;
}
