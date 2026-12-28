/****************************************************************************
 * DiiS - gui_cheats.cpp
 *
 * The Cheats page, of the in-game menu and of a game's panel in the library:
 * the folders and cheats of library/lib_cheats.h, each with a switch. A
 * change is written at once, and applied at once to a paused game (cheats.h).
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include <stdio.h>

#include "gui_menu.h"
#include "../library/lib_cheats.h"
#include "../cheats.h"

static const GuiColor kDim = guiRgba(190, 190, 190);

struct CheatsState {
	CheatsFor game;
	LibCheats list;
	bool loaded, failed;     // failed: cheats_on.txt could not be written
	CheatsState(const CheatsFor &g) : game(g), loaded(false), failed(false) {}

	void changed()
	{
		if (game.dir.empty()) game.dir = libEnsureGameDir(game.info);
		failed = game.dir.empty() || !list.save(game.dir.c_str());
		if (game.running) cheatsApply(list);
	}
};

// The whole list (folder -1; owns the state) or one folder of it.
class CheatsPage : public GuiScreen {
public:
	CheatsPage(CheatsState *state, int f) : s(state), folder(f), group(0), drawn(false), lib(!state->game.running) {}
	~CheatsPage() { if (folder < 0) delete s; }

	void enter()
	{
		rows.clear();
		focus.clear();
		if (!s->loaded)
			return;
		const std::vector<LibCheat> &it = s->list.items;
		if (folder >= 0) {
			for (size_t i = folder + 1; i < it.size() && (it[i].flags & CHEAT_IN_FOLDER); i++) rows.push_back(i);
		} else if (!it.empty()) {
			rows.push_back(ALL_OFF);
			for (size_t i = 0; i < it.size(); i++)
				if (!(it[i].flags & CHEAT_IN_FOLDER)) rows.push_back(i);
		}
		const GuiRect b = box();
		group = focus.addGroup(GuiRect(b.x + 12, b.y + listY(), b.w - 24, guiRowsH(ROWS)), STEP);
		for (size_t i = 0; i < rows.size(); i++)
			focus.add(group, i, guiRow(i, b.w - 24));
		if (!focus.has(focus.focused()))
			focus.setFocus(folder < 0 && rows.size() > 1 ? 1 : 0, true);
	}

	void update(const GuiInput &in)
	{
		if (!s->loaded && drawn) {               // reading takes a moment: the page is on screen first
			cheatsLoad(s->list, s->game.info, s->game.rom.c_str(), s->game.dir.c_str());
			s->loaded = true;
			enter();
		}
		if (rows.empty()) return;
		if (in.down & (GUI_BTN_L | GUI_BTN_MINUS)) focus.setFocus(0);
		if (in.down & (GUI_BTN_R | GUI_BTN_PLUS)) focus.setFocus(rows.size() - 1);
	}

	bool step(int id, int dir)                   // Left / Right: a page
	{
		const int to = id + dir * ROWS, last = rows.size() - 1;
		focus.setFocus(to < 0 ? 0 : to > last ? last : to);
		return true;
	}

	void activate(int id)
	{
		if (id < 0 || id >= (int)rows.size()) return;
		const int i = rows[id];
		if (i == ALL_OFF) {
			s->list.allOff();
		} else if (s->list.items[i].flags & CHEAT_FOLDER) {
			guiPush(new CheatsPage(s, i));
			return;
		} else if (!s->list.set(i, !s->list.on(i))) {
			return;
		}
		s->changed();
	}

	void draw()
	{
		const int f = focus.focused();
		const std::string on = countText(s->list.countOn());
		char at[40] = "";
		if (!rows.empty()) snprintf(at, sizeof(at), "%s%s%d / %d", on.c_str(), on.empty() ? "" : "   ", f + 1, (int)rows.size());
		const char *title = folder < 0 ? "Cheats" : s->list.name(folder);
		if (lib) {
			menuBackground();
			menuHeader(title, at);
		}
		const GuiRect b = box();
		guiDialogBox(b);
		drawn = true;
		const GuiRect head(b.x + 14, b.y + 8, b.w - 28, 12);
		if (!lib) guiTextBox(GUI_FONT_BODY, GuiRect(head.x, head.y, head.w - 90, head.h), title, GUI_COL_TEXT_LIGHT);
		guiText(GUI_FONT_BODY, head.x, lib ? head.y : head.y + 12, s->failed ? "Could not write cheats_on.txt." :
		        "Cheats can damage your saves: keep a copy of them.",
		        s->failed ? GUI_COL_ACCENT : kDim, GUI_ALIGN_LEFT, head.w);
		if (!s->loaded || rows.empty()) {
			guiTextWrap(GUI_FONT_BODY, GuiRect(head.x, b.y + listY() + 8, head.w, 160), s->loaded ? emptyText().c_str() : "Looking for cheats...", GUI_COL_TEXT_LIGHT);
			return;
		}
		if (!lib) guiTextBox(GUI_FONT_BODY, head, at, kDim, GUI_ALIGN_RIGHT);

		guiPushClip(focus.view(group));
		const int top = focus.scroll(group) / STEP;
		for (int r = top; r <= top + ROWS && r < (int)rows.size(); r++)
			drawRow(r, focus.screenRect(r));
		guiPopClip();
		menuScrollBar(focus, group);
		if (f >= 0) {
			guiFocusFrame(focus.highlight());
			const int y = b.y + listY() + guiRowsH(ROWS) + GUI_GAP;
			guiTextWrap(GUI_FONT_BODY, GuiRect(head.x, y, head.w, b.y + b.h - 5 - y), info(rows[f]).c_str(), kDim);
		}
	}

private:
	enum { ALL_OFF = -1, ROWS = 7, STEP = GUI_ROW_H + GUI_GAP };
	CheatsState *s;
	int folder, group;
	bool drawn;
	const bool lib;                              // in the library: the title is in the top bar, the box below it
	std::vector<int> rows;                       // item, or ALL_OFF

	GuiRect box() const { return lib ? GuiRect(14, GUI_TOPBAR_H + 4, 292, 204) : GuiRect(14, 10, 292, 220); }
	int listY() const { return lib ? 22 : 34; }

	static std::string countText(int n)
	{
		char b[24];
		snprintf(b, sizeof(b), "%d on", n);
		return n ? b : "";
	}

	void drawRow(int r, const GuiRect &q)
	{
		const LibCheats &l = s->list;
		const int i = rows[r];
		const bool focused = focus.isFocused(r);
		if (i != ALL_OFF && !(l.items[i].flags & (CHEAT_FOLDER | CHEAT_BAD))) {
			guiToggleDraw(q, l.name(i), l.on(i), focused);
			return;
		}
		const bool dir = i != ALL_OFF && (l.items[i].flags & CHEAT_FOLDER);
		guiRowDraw(q, i == ALL_OFF ? "All cheats off" : l.name(i), dir ? (countText(l.countOn(i)) + "  >").c_str() : "",
		           true, focused, i == ALL_OFF || dir ? GUI_COL_TEXT : GUI_COL_DIM);
	}

	// Under the list: the whole name if it is cut off in its row, what there is to know, the note.
	std::string info(int i)
	{
		if (i == ALL_OFF) return "A cheat that is switched off stops writing. What it changed so far stays.";
		const LibCheat &c = s->list.items[i];
		std::string t;
		if (guiTextWidth(GUI_FONT_BODY, s->list.name(i)) > box().w - 24 - 80) t = std::string(s->list.name(i)) + "\n";
		if (c.flags & CHEAT_FOLDER) {
			if (c.flags & CHEAT_ONE) t += "Only one of these can be on.\n";
		} else if (c.badLine) {
			char b[64];
			snprintf(b, sizeof(b), "Line %d of cheats.txt is not a code.\n", c.badLine);
			t += b;
		} else if ((c.flags & CHEAT_BAD) && c.lines) {
			t += "DiiS cannot run this code.\n";
		} else if (s->game.running && s->list.on(i) && cheatsStopped(c.id)) {
			t += "Stopped by DiiS: this code never ends.\n";
		}
		return t + s->list.note(i);
	}

	std::string emptyText()
	{
		const LibCheats &l = s->list;
		if (folder >= 0) return "This folder is empty.";
		const std::string game = s->game.dir.empty() ? libRoot() + "/games/" + libFolderName(s->game.info) + "/" : s->game.dir;
		return (l.otherVersion ? "usrcheat.dat has only another version of this game (this one is " + l.gameId + ").\n\n" :
		        l.sawDat ? "usrcheat.dat has nothing for this game (" + l.gameId + ").\n\n" :
		                   std::string("No cheats found. DiiS brings none along.\n\n")) +
			"A cheat database for flash carts goes to\n" + libRoot() + "/usrcheat.dat\n\n"
			"Codes you type yourself (Action Replay) go to\n" + game + "cheats.txt\n\n"
			"The README shows how such a file looks.";
	}
};

GuiScreen *newCheatsPage(const CheatsFor &g) { return new CheatsPage(new CheatsState(g), -1); }

std::string cheatsLabel(const CheatsFor &g)
{
	const int n = LibCheats::countKept(g.dir.c_str());
	char b[24];
	snprintf(b, sizeof(b), "%d on", n);
	return n ? b : "";
}
