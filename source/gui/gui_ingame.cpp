/****************************************************************************
 * DiiS - gui_ingame.cpp   (see gui_ingame.h)
 *
 * The pages of the in-game menu. Most are a MenuPage: a title and a list of rows, each a
 * button or a "< value >" choice with what it does. A new page is a MenuPage with a
 * build() that adds its rows, and a row in RootPage::build() that pushes it; a new
 * setting is one choice() in SettingsPage::build().
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <functional>
#include <ogc/lwp_watchdog.h>

#include "gui_ingame.h"
#include "../addons.h"
#include "gui_menu.h"
#include "../safe_file.h"
#include "../ctrlssdl.h"
#include "../xfb.h"
#include "../screen_layouts.h"
#include "../gx/gx_hires.h"
#include "../gx/gx_rendermode.h"

#define NUM_SLOTS 10

static GameMenu *s_m;                    // for the time of guiGameMenu()
static std::string *s_note;              // the message under the first page's title

static const GuiColor kDim = guiRgba(190, 190, 190);

static void finish(GameMenuAction a) { guiQuit(a); }

static bool stateDate(int slot, char *out, size_t n)
{
	struct stat st;
	if (!sfStat(s_m->statePath(slot).c_str(), &st))
		return false;
	const time_t t = st.st_mtime;
	struct tm *tm = localtime(&t);
	if (!tm || !strftime(out, n, "%Y-%m-%d  %H:%M", tm))
		out[0] = 0;
	return true;
}

void menuScrollBar(const GuiFocus &f, int group, GuiColor track, int dy)
{
	GuiRect t, thumb;
	if (!f.scrollBar(group, t, thumb))
		return;
	t.y += dy;
	thumb.y += dy;
	guiRect(t, track);
	guiRect(thumb, f.barLit(group) ? guiRgba(255, 180, 110) : GUI_COL_ACCENT);   // (lighter under the pointer)
}

//---------------------------------------------------------------------------
// A list of rows in a dialog box, centred; it scrolls past MAX_ROWS. In the library (bar set) the title is in the top bar.
//---------------------------------------------------------------------------
class MenuPage : public GuiScreen {
public:
	MenuPage(const std::string &t, int width) : title(t), headH(HEAD), w(width), list(0) {}
	virtual void build() = 0;                    // adds the rows

	void enter()
	{
		rows.clear();
		build();
		const int n = (int)rows.size(), most = bar.empty() ? MAX_ROWS : MAX_ROWS - 1, shown = n < most ? n : most;
		headH = bar.empty() ? HEAD : HEAD - 12;
		const int h = headH + guiRowsH(shown, ROW_H) + FOOT, y0 = bar.empty() ? 0 : GUI_TOPBAR_H, y1 = bar.empty() ? GUI_H : GUI_H - GUI_SAFE_Y;
		box = GuiRect((GUI_W - w) / 2, (y0 + y1 - h) / 2 & ~1, w, h);
		focus.clear();
		list = focus.addGroup(GuiRect(box.x + 12, box.y + headH, w - 24, guiRowsH(shown, ROW_H)), ROW_H + GUI_GAP);
		for (int i = 0; i < n; i++)
			focus.add(list, i, guiRow(i, w - 24, ROW_H), rows[i].enabled);
		if (!focus.has(focus.focused()) || !rows[focus.focused()].enabled)
			for (int i = 0; i < n; i++)
				if (rows[i].enabled) { focus.setFocus(i, true); break; }
		focus.keepScroll(list);
	}
	void resume() { enter(); }                   // (what a page above it did may show here)

	void draw()
	{
		if (!bar.empty()) {
			menuBackground();
			menuHeader(bar.c_str());
		}
		guiDialogBox(box);
		if (bar.empty()) guiTextBox(GUI_FONT_BODY, GuiRect(box.x + 14, box.y + 8, box.w - 28, 12), title.c_str(), GUI_COL_TEXT_LIGHT);
		guiText(GUI_FONT_BODY, box.x + 14, box.y + headH - 14, sub().c_str(), kDim, GUI_ALIGN_LEFT, box.w - 28);
		const GuiRect v = focus.view(list);
		guiPushClip(v);
		for (size_t i = 0; i < rows.size(); i++) {
			if (!focus.visible((int)i))
				continue;
			const Row &r = rows[i];
			const GuiRect q = focus.screenRect((int)i);
			if (r.isChoice) {
				guiChoiceDraw(q, r.label.c_str(), r.choice, focus.isFocused((int)i), r.marked, w * 2 / 5, r.enabled);
				continue;
			}
			guiRowDraw(q, r.label.c_str(), r.value.c_str(), r.enabled);
		}
		guiPopClip();
		menuScrollBar(focus, list);
		if (focus.focused() >= 0)
			guiFocusFrame(focus.highlight());
	}

	bool step(int id, int dir)
	{
		if (id < 0 || id >= (int)rows.size() || !rows[id].isChoice)
			return false;
		if (rows[id].choice.step(dir)) {
			// a copy: what it does may rebuild the rows
			const std::function<void(int)> f = rows[id].change;
			f(rows[id].choice.sel);
		}
		return true;
	}
	void activate(int id)
	{
		if (id < 0 || id >= (int)rows.size() || !rows[id].enabled)
			return;
		if (rows[id].isChoice) {
			step(id, guiChoiceClick(focus.screenRect(id), w * 2 / 5));
			return;
		}
		const std::function<void()> f = rows[id].press;
		if (f) f();
	}

protected:
	enum { MAX_ROWS = 10, ROW_H = 14, HEAD = 34, FOOT = 10 };   // (14: ten of them fill the picture)
	struct Row {
		std::string label, value;                // value: right-hand text of a button
		bool enabled, isChoice, marked;
		GuiChoice choice;
		std::function<void()> press;
		std::function<void(int)> change;         // the new choice.sel
	};
	std::vector<Row> rows;
	std::string title, bar;                      // bar: what the library's top bar says; "": over a paused game
	GuiRect box;
	int headH;

	virtual std::string sub() { return ""; }     // the line under the title

	void button(const char *label, std::function<void()> press, bool enabled = true, const char *value = "")
	{
		Row r;
		r.label = label; r.value = value; r.enabled = enabled; r.isChoice = r.marked = false; r.press = press;
		rows.push_back(r);
	}
	// marked: the value is this game's own (drawn in the accent colour).
	void choice(const char *label, const GuiChoice &c, std::function<void(int)> change, bool marked = false, bool enabled = true)
	{
		Row r;
		r.label = label; r.enabled = enabled; r.isChoice = true; r.marked = marked; r.choice = c; r.change = change;
		rows.push_back(r);
	}

private:
	int w, list;
};

//---------------------------------------------------------------------------
// The standard message box, and the menu's yes / no questions, over the page that asks. It is as high as its text needs.
// `no` is the safe button: it has the focus, and B is it without its action. With a second action the right button does
// that, and B is the no. Without a yes: a message, and `no` is its only button. Two that do not fit side by side are stacked.
// lib: over the library's backdrop, as the screen itself (guiMessage()).
//---------------------------------------------------------------------------
class ConfirmBox : public GuiScreen {
public:
	ConfirmBox(const std::string &t, const char *y, std::function<void()> f, const char *n = "Cancel", std::function<void()> f2 = 0) :
		lib(false), text(t), yes(y), no(n), act(f), act2(f2) {}
	bool lib;
	bool opaque() const { return lib; }
	void enter()
	{
		const int in = BOX_W - 2 * PAD;
		const int wy = yes.empty() ? 0 : buttonW(yes), wn = buttonW(no);
		const bool stack = !yes.empty() && wy + GUI_GAP + wn > in;
		const int textH = guiTextHeight(GUI_FONT_BODY, in, text.c_str());
		int h = 12 + textH + 12 + (stack ? 2 * BUTTON_H + GUI_GAP : BUTTON_H) + 14;
		h = h < 80 ? 80 : h > GUI_H - 8 ? GUI_H - 8 : (h + 1) & ~1;
		box = GuiRect((GUI_W - BOX_W) / 2, (GUI_H - h) / 2 & ~1, BOX_W, h);
		const int y = box.y + box.h - 14 - BUTTON_H, x = box.x + PAD;
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		if (!yes.empty()) focus.add(g, 1, GuiRect(x, stack ? y - BUTTON_H - GUI_GAP : y, stack ? in : wy, BUTTON_H));
		focus.add(g, 0, stack ? GuiRect(x, y, in, BUTTON_H) : GuiRect(yes.empty() ? box.x + (BOX_W - wn) / 2 : x + in - wn, y, wn, BUTTON_H));
		focus.setFocus(0, true);
	}
	void draw()
	{
		if (lib) {
			menuBackground();
			menuHeader("Library");
		}
		guiDialogBox(box);
		guiTextWrap(GUI_FONT_BODY, GuiRect(box.x + PAD, box.y + 12, box.w - 2 * PAD, box.h - 12 - 14 - BUTTON_H), text.c_str(), GUI_COL_TEXT_LIGHT);
		if (!yes.empty()) guiButton(focus.screenRect(1), yes.c_str(), true);
		guiButton(focus.screenRect(0), no.c_str(), false);
		guiFocusFrame(focus.highlight());
	}
	void activate(int id)
	{
		guiPop();
		if (id == 1) act();
		else if (act2) act2();
	}
private:
	enum { BOX_W = 260, PAD = 16, BUTTON_H = 20 };
	static int buttonW(const std::string &s) { const int w = guiTextWidth(GUI_FONT_BODY, s.c_str()) + 24; return w < 96 ? 96 : w; }
	GuiRect box;
	std::string text, yes, no;
	std::function<void()> act, act2;
};
GuiScreen *newMessageBox(const char *text, const char *safe, const char *other, std::function<void()> onOther)
{
	return new ConfirmBox(text, other ? other : "", onOther, safe);
}
int guiMessage(const char *text, const char *safe, const char *other)
{
	ConfirmBox *const b = new ConfirmBox(text, other ? other : "", []() { guiQuit(1); }, safe);
	b->lib = true;
	return guiRun(b, true);
}
void guiWriteFailed(const char *file)
{
	std::string t = !strcmp(file, "cheats_on.txt") ? "Your cheat choice couldn't be saved.\n" : "Your setting couldn't be saved.\n";
	t += !strcmp(file, "config.ini") ? "It may be lost when you close DiiS.\n" : "It may be lost when you leave the game.\n";
	t += libRoot().compare(0, 4, "usb:") ? "Check the SD card." : "Check the USB drive.";
	guiPush(newMessageBox(t.c_str()));
}

//---------------------------------------------------------------------------
// 240p was switched on (gui_menu.h).
//---------------------------------------------------------------------------
class Tv240Question : public GuiScreen {
public:
	Tv240Question(bool s, std::function<void(bool)> f, std::function<void()> y, bool g) : stay(s), global(g), done(false), t0(0), set(f), yes(y) {}
	~Tv240Question() { if (!done) set(false); }   // (HOME, Reset, Power)
	bool opaque() const { return false; }
	void enter()
	{
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		const int y = global ? 146 : 134;
		focus.add(g, 1, GuiRect(58, y, 96, 20));
		focus.add(g, 0, GuiRect(166, y, 96, 20));
		focus.setFocus(0, true);
		set(true);
		t0 = gettime();
	}
	void update(const GuiInput &) { if (left() <= 0) answer(false); }
	void draw()
	{
		const GuiRect b(42, 72, 236, global ? 108 : 96);
		char buf[64];
		guiDialogBox(b);
		guiTextBox(GUI_FONT_TITLE, GuiRect(b.x + 16, b.y + 10, b.w - 32, 20), "Can you see this?", GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		const int s = left();
		snprintf(buf, sizeof(buf), "240p goes off by itself in %d second%s.", s, s == 1 ? "" : "s");
		guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 10, b.y + 36, b.w - 20, 14), buf, kDim, GUI_ALIGN_CENTER);
		if (global) guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 10, b.y + 50, b.w - 20, 14), "No picture later? Hold B while DiiS starts.", kDim, GUI_ALIGN_CENTER);
		guiButton(focus.screenRect(1), "Yes, keep 240p", false);
		guiButton(focus.screenRect(0), "No", false);
		guiFocusFrame(focus.highlight());
	}
	void activate(int id) { answer(id == 1); }
	bool back() { answer(false); return false; }
private:
	bool stay, global, done;
	u64 t0;
	std::function<void(bool)> set;
	std::function<void()> yes;
	int left() const { const int s = 10 - (int)ticks_to_secs(gettime() - t0); return s > 0 ? s : 0; }
	void answer(bool y)
	{
		if (done) return;
		done = true;
		if (!y || !stay) set(false);
		if (y) yes();
		guiPop();
	}
};
GuiScreen *newTv240Question(bool stay, std::function<void(bool)> set, std::function<void()> yes, bool global) { return new Tv240Question(stay, set, yes, global); }

//---------------------------------------------------------------------------
// Save state / Load state
//---------------------------------------------------------------------------
static void askReplace(int slot, std::function<void()> yes)
{
	char buf[96];
	snprintf(buf, sizeof(buf), "Replace the state in slot %d?", slot);
	guiPush(new ConfirmBox(buf, "Replace", yes));
}

static void askLoad(int slot)
{
	char buf[96];
	snprintf(buf, sizeof(buf), "Load slot %d? What happened since your last save is lost.", slot);
	guiPush(new ConfirmBox(buf, "Load", [slot]() { s_m->slot = slot; finish(GM_LOAD); }));
}

class SlotPage : public MenuPage {
public:
	SlotPage(bool s) : MenuPage(s ? "Save state" : "Load state", 236), save(s), pending(-1), drawn(false) {}

	void build()
	{
		for (int i = 0; i < NUM_SLOTS; i++) {
			char date[40], label[16];
			const bool used = stateDate(i, date, sizeof(date));
			snprintf(label, sizeof(label), "Slot %d", i);
			button(label, [this, i, used]() { pick(i, used); }, save || used, used ? date : "Empty");
		}
	}
	std::string sub() { return pending >= 0 ? "Saving..." : save ? "The whole game as it is now." : "Goes back to that moment."; }
	void update(const GuiInput &)
	{
		if (pending < 0 || !drawn)               // writing takes a while: "Saving..." is on screen first
			return;
		const char *error = s_m->saveState(pending);
		char buf[32];
		snprintf(buf, sizeof(buf), "Saved in slot %d.", pending);
		if (error) guiPush(newMessageBox(error));
		else *s_note = buf;
		pending = -1;
		guiPop();
	}
	void draw()
	{
		MenuPage::draw();
		drawn = pending >= 0;
	}
	bool back() { return pending < 0; }

private:
	bool save;
	int pending;
	bool drawn;

	void pick(int slot, bool used)
	{
		if (pending >= 0)
			return;
		if (!save) askLoad(slot);
		else if (used) askReplace(slot, [this, slot]() { pending = slot; });
		else pending = slot;
	}
};

//---------------------------------------------------------------------------
// The same for slot 0 only, without the menu (GM_PAGE_QUICKSAVE / QUICKLOAD): the question, then "Saved", which goes away by itself.
//---------------------------------------------------------------------------
class QuickSlot : public GuiScreen {
public:
	QuickSlot(bool s) : save(s), pending(false), drawn(false), left(0) {}
	void enter()
	{
		char date[40];
		const bool used = stateDate(0, date, sizeof(date));
		if (!save) askLoad(0);   // (guiGameMenu() tells of an empty slot itself)
		else if (used) askReplace(0, [this]() { pending = true; });
		else pending = true;
	}
	void resume() { if (!pending) guiPop(); }    // (the question was answered with Cancel, or with Load)
	void update(const GuiInput &)
	{
		if (pending && drawn) {
			const char *error = s_m->saveState(0);
			pending = false;
			if (error) { guiPush(newMessageBox(error)); guiPop(); }
			else message("Saved in slot 0.", 75);
		} else if (left && !--left)
			guiPop();
	}
	void draw()
	{
		if (!pending && text.empty())
			return;
		const GuiRect b(70, 96, 180, 48);
		guiDialogBox(b);
		guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 10, b.y + 16, b.w - 20, 16), pending ? "Saving..." : text.c_str(), GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		drawn = pending;
	}
	bool back() { return !pending; }
private:
	bool save, pending, drawn;
	int left;                                    // frames "Saved" stays
	std::string text;
	void message(const char *t, int frames)
	{
		text = t;
		left = frames;
	}
};

//---------------------------------------------------------------------------
// Screen layout: a small picture of each, scrolling past ROWS rows; A applies it at once, behind the menu. The check marks: which
// ones the "next layout" button goes through (screen_layouts.h).
//---------------------------------------------------------------------------
class LayoutPage : public GuiScreen {
public:
	void enter()
	{
		focus.clear();
		const int all = (s_m->layouts + COLS - 1) / COLS, rows = all < ROWS ? all : ROWS;
		box = GuiRect(20, (GUI_H - (44 + rows * CELL_H)) / 2 & ~1, 280, 44 + rows * CELL_H);
		list = focus.addGroup(GuiRect(box.x + 14, box.y + 23, COLS * CELL_W - GUI_GAP, rows * CELL_H - GUI_GAP), CELL_H);
		for (int i = 0; i < s_m->layouts; i++)
			focus.add(list, i, GuiRect((i % COLS) * CELL_W, (i / COLS) * CELL_H, CELL_W - GUI_GAP, CELL_H - GUI_GAP));
		focus.setFocus(s_m->layout, true);
		note = "";
	}
	void draw()
	{
		guiDialogBox(box);
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x + 14, box.y + 8, 200, 12), g_tv240 ? "Screen layout in 240p" : "Screen layout", GUI_COL_TEXT_LIGHT);
		guiPushClip(focus.view(list));
		for (int i = 0; i < s_m->layouts; i++) {
			if (!focus.visible(i))
				continue;
			const GuiRect r = focus.screenRect(i);
			guiButton(r, "", false);
			if (i == s_m->layout)
				guiRect(r.inset(1), GUI_COL_ROW_FOCUS);
			// the TV, 1/16 of its size
			const int tw = tvWide() ? 53 : 40;
			const GuiRect tv(r.x + (r.w - tw) / 2, r.y + 4, tw, 30);
			guiRect(tv.inset(-1), guiRgba(120, 120, 120));
			guiRect(tv, guiRgba(0, 0, 0));
			GuiRect s[2];
			s_m->layoutRects(i, s[0], s[1]);
			const int first = s[0].w < s[1].w;   // (the small one may lie over the large one)
			for (int n = 0; n < 2; n++) {
				const int k = n ^ first;
				if (!s[k].empty())
					guiPanel(GuiRect(tv.x + s[k].x * tw / 640, tv.y + s[k].y / 16, (s[k].w * tw + 320) / 640, (s[k].h + 8) / 16).intersect(tv), 0,
					         k ? GUI_COL_ACCENT : guiRgba(138, 162, 178), guiRgba(248, 248, 248), 1);
			}
			guiTextBox(GUI_FONT_BODY, GuiRect(r.x + 1, r.y + 37, r.w - 2, 12), s_m->layoutName(i), GUI_COL_TEXT, GUI_ALIGN_CENTER);
			checkMark(checkBox(r), in(i));
		}
		guiPopClip();
		menuScrollBar(focus, list);
		const BtnKind hand = ctrlsInHand();
		const std::string hint = !note.empty() ? note : std::string("A: use it    ") + (hand == BK_WIIMOTE || hand == BK_NUNCHUK ? "1" : "X") +
			(in(focus.focused()) ? ": layout button skips it" : ": layout button shows it");
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x + 14, box.y + box.h - 20, box.w - 28, 12), hint.c_str(), GUI_COL_TEXT_LIGHT);
		guiFocusFrame(focus.highlight());
	}
	void focusChanged(int) { note = ""; }
	void update(const GuiInput &in)
	{
		// With the pointer shown, what it points at, as for A.
		const int id = in.pointerOn ? focus.hitTest(in.px, in.py) : focus.focused();
		if ((in.down & GUI_BTN_X) && id >= 0) toggle(id);
	}
	void activate(int id)
	{
		const GuiInput &p = guiInput();
		if (p.pointerOn && checkBox(focus.screenRect(id)).inset(-2).contains(p.px, p.py)) { toggle(id); return; }
		note = "";
		s_m->layout = (g_tv240 ? s_m->game->layout240 : s_m->game->layout) = id;
		if (!s_m->apply(*s_m)) guiWriteFailed("game.ini");
	}
private:
	enum { COLS = 3, ROWS = 3, CELL_W = 81 + GUI_GAP, CELL_H = 53 + GUI_GAP };
	GuiRect box;
	int list;
	std::string note;                // the last line, until the focus moves

	static bool in(int i) { return layoutIn(s_m->game->layoutsOff, i, s_m->layouts, g_tv240); }
	void toggle(int id)
	{
		focus.setFocus(id, false, false);
		const bool toggled = layoutToggle(s_m->game->layoutsOff, id, s_m->layouts, g_tv240);
		note = toggled ? "" : "The layout button needs at least one.";
		if (toggled && !s_m->apply(*s_m)) guiWriteFailed("game.ini");
	}
	// Beside the small TV, under the focus corner.
	static GuiRect checkBox(const GuiRect &r) { return GuiRect(r.x + r.w - 12, r.y + 14, 9, 9); }
	static void checkMark(const GuiRect &b, bool on)
	{
		guiPanel(b, 0, GUI_COL_PANEL, on ? GUI_COL_TEXT : guiRgba(160, 160, 160), 1);
		if (!on) return;
		static const u8 y[] = { 4, 5, 6, 5, 4, 3, 2 };   // of a stroke 2 high
		for (int i = 0; i < 7; i++)
			guiRect(GuiRect(b.x + 1 + i, b.y + y[i] - 1, 1, 2), GUI_COL_ACCENT);
	}
};

//---------------------------------------------------------------------------
// "Slot-2 accessory" (gui_menu.h)
//---------------------------------------------------------------------------
GuiChoice menuSlot2Choice(const LibGameSettings &g)
{
	GuiChoice c;
	const int now = addonsOffered(g.slot2.c_str());
	for (int i = 0; i < addonCount; i++) {
		if (!addonTable[i].label) continue;
		if (i == now) c.sel = (int)c.values.size();
		c.add(addonTable[i].label);
	}
	return c;
}
void menuSlot2Set(LibGameSettings &g, int sel)
{
	for (int i = 0; i < addonCount; i++)
		if (addonTable[i].label && sel-- == 0) g.slot2 = i == ADDON_DEFAULT ? "" : addonTable[i].key;
}
const char *menuSlot2Hint(const LibGameSettings &g) { return addonTable[addonsOffered(g.slot2.c_str())].hint; }

//---------------------------------------------------------------------------
// Settings: everything here takes effect when the game goes on.
//---------------------------------------------------------------------------
class SettingsPage : public MenuPage {
public:
	SettingsPage() : MenuPage("Settings for this game", 292), hiresRow(-1), borderRow(-1), flickerRow(-1), tvRow(-1), speedRow(-1), langRow(-1), slot2Row(-1) {}

	void build()
	{
		LibGameSettings &g = *s_m->game;
		const LibConfig &c = libConfig();
		if (!s_m->gba) {
			override("DS timing", g.timing, libTimingName(c.timing), LIB_TIMING_RELAXED, libTimingName);
			override("3D at 30 fps", g.skip3d, libSkip3dName(c.skip3d), LIB_SKIP3D_AUTO, libSkip3dName);
			hiresRow = (int)rows.size();
			override("3D resolution", g.hires, libHiresName(c.hires), LIB_HIRES_DOUBLE, libHiresName, !g_tv240);
		}
		borderRow = (int)rows.size();
		override("Screen border", g.border, libBorderName(c.border), LIB_BORDER_PURPLE, libBorderName);
		flickerRow = (int)rows.size();
		override("Flicker filter", g.flicker, libFlickerName(c.flicker), LIB_FLICKER_ON, libFlickerName);
		tvRow = (int)rows.size();
		GuiChoice tv;
		tv.add(std::string("Default (") + libTv240Name(c.tv240) + ")");
		for (int t = LIB_TV240_OFF; t <= LIB_TV240_ON; t++)
			tv.add(libTv240Name((LibTv240)t));
		tv.sel = g.tv240;
		choice("240p (CRT TV)", tv, [this](int v) { changeTv240((LibTv240)v); }, g.tv240 != LIB_TV240_DEFAULT);
		override("Render mode", g.render, libRenderName(c.render), LIB_RENDER_GXFAST, libRenderName);
#ifdef DIIS_JIT
		override("CPU", g.cpu, libCpuName(c.cpu), LIB_CPU_INTERP, libCpuName);
#endif
		GuiChoice skip;
		skip.add("Off");
		for (int i = 1; i <= 9; i++) {
			char b[16];
			snprintf(b, sizeof(b), "%d of %d", i, i + 1);
			skip.add(b);
		}
		skip.sel = s_m->frameskip > 9 ? 9 : s_m->frameskip;
		choice("Frame skip", skip, [this](int v) { s_m->frameskip = s_m->game->frameskip = v; apply(); }, g.frameskip != 0);
		onOff("FPS display", s_m->fps, g.fps);
		if (!s_m->gba) {
			onOff("Touch cursor", s_m->cursor, g.cursor);
			override("Cursor style", g.curStyle, libCursorStyleName(c.curStyle), LIB_CURSTYLE_DOT, libCursorStyleName);
			speedRow = (int)rows.size();
			override("Cursor speed", g.curSpeed, libCursorSpeedName(c.curSpeed), LIB_CURSPEED_FAST, libCursorSpeedName);
			langRow = (int)rows.size();
			override("DS language", g.language, libLanguageName(c.language), LIB_LANGUAGE_JAPANESE, libLanguageName);
			const GuiChoice c = menuSlot2Choice(g);
			slot2Row = (int)rows.size();
			choice("Slot-2 accessory", c, [this](int v) { menuSlot2Set(*s_m->game, v); apply(); }, c.sel != 0);
		}
	}
	std::string sub()
	{
		if (focus.isFocused(tvRow)) return "For CRT TVs. Many newer TVs cannot show it.";
		if (focus.isFocused(flickerRow)) return "Steadier on interlaced TVs, but slightly softer.";
		if (speedRow >= 0 && focus.isFocused(speedRow)) return "For a stick pushed far. Small pushes stay slow.";
		if (langRow >= 0 && focus.isFocused(langRow)) return "After Reset game, or at the next start.";
		if (slot2Row >= 0 && focus.isFocused(slot2Row)) return "Some games look for it only when they start.";
		if (hiresRow >= 0 && focus.isFocused(hiresRow)) return hiresNote();
		if (!s_m->gba && focus.isFocused(borderRow))
			return !g_tv240 ? "Not in the big, full, small and inset layouts." :
			       s_m->layout >= 2 ? "None now: with both screens there is no room." : "Only in the layouts Screen 1 and Screen 2.";
		return "Changes work at once and are kept for this game.";
	}

private:
	int hiresRow, borderRow, flickerRow, tvRow, speedRow, langRow, slot2Row;
	// Why Double does nothing now, if it does not.
	static std::string hiresNote()
	{
		if (!g_gxHiMode) return "Double needs a layout with an enlarged screen.";
		if (gxRenderMode() != RenderMode::GxFast) return "Off now: Double needs render mode GxFast.";
		if (!gxHiEnlarged()) return "Off now: this layout enlarges no screen.";
		if (gxHiRefused()) return "Off now: not enough free memory.";
		if (const char *why = gxHiWhyNow()) {   // (the last second or two before the menu opened)
			if (!strcmp(why, "dual")) return "Not in this scene: 3D on both screens.";
			if (!strcmp(why, "dualmem") || !strcmp(why, "memory")) return "Not in this scene: not enough free memory.";
			if (!strcmp(why, "split")) return "Not in this scene: the screens swap mid-picture.";
			if (!strcmp(why, "cpu3d")) return "Not in this scene: the CPU draws its 3D.";
			return std::string("Not in this scene: drawn by the CPU (") + why + ").";
		}
		return "Double is on.";
	}
	static void setTv240(bool on) { s_m->tv240(*s_m, on); }
	void changeTv240(LibTv240 v)
	{
		if (libTv240On(v) && !g_tv240) {   // (game.ini gets it with the yes)
			guiPush(newTv240Question(true, setTv240, [v]() {
				s_m->game->tv240 = v;
				if (!s_m->apply(*s_m)) guiWriteFailed("game.ini");
			}));
			return;
		}
		s_m->game->tv240 = v;
		if (libTv240On(v) != g_tv240) setTv240(false);
		apply();
	}
	void apply() { if (!s_m->apply(*s_m)) guiWriteFailed("game.ini"); enter(); }

	// A setting the library has too: "Default (<global>)", then 1..last.
	template<class T> void override(const char *label, T &v, const char *global, T last, const char *(*name)(T), bool enabled = true)
	{
		GuiChoice c;
		c.add(std::string("Default (") + global + ")");
		for (int i = 1; i <= last; i++)
			c.add(name((T)i));
		c.sel = v;
		choice(label, c, [this, &v](int sel) { v = (T)sel; apply(); }, v != 0, enabled);
	}
	void onOff(const char *label, bool &live, bool &kept)
	{
		GuiChoice c;
		c.add("Off");
		c.add("On");
		c.sel = live;
		choice(label, c, [this, &live, &kept](int v) { live = kept = v != 0; apply(); }, !kept);
	}
};

//---------------------------------------------------------------------------
// "Press the button for ...": takes the next button of that controller. HOME, or 5 seconds without one: no change.
//---------------------------------------------------------------------------
class PressBox : public GuiScreen {
public:
	PressBox(BtnKind k, const char *w, std::function<void(u32)> f) : kind(k), what(w), set(f), t0(gettime()) {}
	bool opaque() const { return false; }
	bool raw() const { return true; }
	void update(const GuiInput &in)
	{
		const u32 b = ctrlsPressed(kind);
		if (b) set(b);
		if (b || (in.down & GUI_BTN_HOME) || left() <= 0) guiPop();
	}
	void draw()
	{
		const GuiRect b(42, 84, 236, 72);
		char buf[96];
		guiDialogBox(b);
		snprintf(buf, sizeof(buf), "Press the button for \"%s\"", what.c_str());
		guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 12, b.y + 12, b.w - 24, 14), buf, GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 12, b.y + 27, b.w - 24, 14), btnKindName(kind), GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		snprintf(buf, sizeof(buf), "Or wait to cancel: %d", left());
		guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 12, b.y + 47, b.w - 24, 14), buf, kDim, GUI_ALIGN_CENTER);
	}
private:
	BtnKind kind;
	std::string what;
	std::function<void(u32)> set;
	u64 t0;
	int left() const { const int s = 5 - (int)ticks_to_secs(gettime() - t0); return s > 0 ? s : 0; }
};

//---------------------------------------------------------------------------
// Controls: what the buttons do, per controller (lib_buttons.h), and changing it. Over a paused game, from the library's Settings
// (g.game is NULL: for all games) and from a game's page there, where a change is always for that game.
//---------------------------------------------------------------------------
static const u32 kWiiDpad = WPAD_BUTTON_UP | WPAD_BUTTON_DOWN | WPAD_BUTTON_LEFT | WPAD_BUTTON_RIGHT;
struct ControlRow { int act; const char *what; bool dsOnly; };
static const ControlRow kControls[] = {
	{ ACT_A, "A", false }, { ACT_B, "B", false }, { ACT_X, "X", true }, { ACT_Y, "Y", true }, { ACT_L, "L", false }, { ACT_R, "R", false },
	{ ACT_START, "Start", false }, { ACT_SELECT, "Select", false },
	{ ACT_UP, "Control Pad Up", false }, { ACT_DOWN, "Control Pad Down", false }, { ACT_LEFT, "Control Pad Left", false }, { ACT_RIGHT, "Control Pad Right", false },
	{ ACT_TOUCH, "Touch", false }, { ACT_MIC, "Blow (microphone)", true }, { ACT_LAYOUT, "Next screen layout", true }, { ACT_CURSOR, "Touch cursor on / off", true },
	{ ACT_SKIP_MORE, "More frame skip", false }, { ACT_SKIP_LESS, "Less frame skip", false }, { ACT_CONSOLE, "Debug console", false },
	{ ACT_HOLD, "Hold for the hotkeys", false },
};

class ControlsPage : public MenuPage {
public:
	ControlsPage(const ControlsFor &f) : MenuPage("Controls", 292), g(f), hand(ctrlsInHand()), kind(hand)
	{
		for (int k = 0; k < BK_N; k++) hadOwn[k] = false;
		if (!g.running) bar = g.game ? "Controls - " + g.title : "Controls";
	}

	void build()
	{
		GuiChoice c;
		for (int k = 0; k < BK_N; k++) c.add(btnKindName((BtnKind)k));
		c.sel = kind;
		choice("Controller", c, [this](int v) { kind = (BtnKind)v; note = ""; enter(); });
		if (g.game) {
			GuiChoice o;
			o.add("All games");
			o.add("This game only");
			o.sel = own();
			choice("Buttons for", o, [this](int v) { setOwn(v != 0); }, own());
		}
		const u32 *m = map().b[kind];
		// The sticks may belong to the slot-2 accessory (ctrlssdl.cpp). The D-pad is the Control Pad then, and its jobs need the hold button.
		const bool taken = g.game && !g.gba && addonTable[addonsOffered(g.game->slot2.c_str())].dev->sticks;
		const u32 dpad = taken ? btnDpad(map(), kind) : 0;
		for (const ControlRow &r : kControls) {
			if (g.gba && r.dsOnly) continue;
			const int a = r.act;
			const u32 pad = dpad && a >= ACT_RIGHT && a <= ACT_DOWN ? dpad & btnDpadBit(kind, a) : 0;
			std::string v = btnNames(kind, (m[a] & ~dpad) | pad, " or ");
			if ((m[a] & dpad) && m[ACT_HOLD]) {
				const std::string c = btnNames(kind, m[ACT_HOLD], "/") + " and " + btnNames(kind, m[a] & dpad, "/");
				v = v == "-" ? c : v + " or " + c;
			}
			if (a >= ACT_RIGHT && a <= ACT_DOWN && kind != BK_WIIMOTE && !taken) {
				const char *stick = kind == BK_GC ? "Control Stick" : kind == BK_CLASSIC ? "Left stick" : "Nunchuk stick";
				v = m[a] ? std::string(stick) + " or " + v : stick;
			}
			acts.resize(rows.size(), -1);
			acts.push_back(a);
			button(r.what, [this, a]() { guiPush(new PressBox(kind, name(a), [this, a](u32 b) { pick(a, b); })); }, true, v.c_str());
			if (a == ACT_TOUCH)
				button("Move the cursor", 0, false, kind == BK_GC ? taken ? "Hold and C-Stick" : "C-Stick" : kind == BK_CLASSIC ? taken ? "Hold and right stick" : "Right stick" : (~(btnUsed(map(), kind) | dpad) & kWiiDpad) ? "Pointer or D-pad" : "Pointer");
		}
		// The hotkeys, and the one way to the menu that is always there (btnDown()).
		const std::string h = btnNames(kind, m[ACT_HOLD], "/"), l = btnNames(kind, m[ACT_L], "/"), r = btnNames(kind, m[ACT_R], "/");
		const bool lr = m[ACT_HOLD] && m[ACT_L] && m[ACT_R], menu = m[ACT_HOLD] && m[ACT_START];
		std::string open = menu ? h + " and " + btnNames(kind, m[ACT_START], "/") : kind == BK_GC ? "Z and Start" : kind == BK_CLASSIC ? "ZL/ZR and Plus" : "";
		if (kind != BK_GC) open = open.empty() ? "HOME" : "HOME, or " + open;
		button("Menu during a game", 0, false, open.c_str());
		button("Save / load slot 0", 0, false, lr ? (h + " and " + l + " / " + r).c_str() : "-");
		button("Quit at once", 0, false, lr ? (h + ", " + l + " and " + r).c_str() : "-");
		button("Back to default", [this]() {
			guiPush(new ConfirmBox(std::string("Back to the default buttons for this controller? (") + btnKindName(kind) + ")", "Yes", [this]() {
				forThisGame();
				map().setDefault(kind);
				note = "These are the default buttons.";
				save();
			}));
		}, !map().isDefault(kind));
		acts.resize(rows.size(), -1);
	}
	std::string sub()
	{
		if (!note.empty()) return note;
		const int f = focus.focused();
		if (g.game && f == 1) return own() ? "This game has its own buttons." : g.running ? "A change here is for all games." : "If you change one, it is for this game only.";
		if (f >= 0 && f < (int)acts.size() && acts[f] >= 0)
			return hand == BK_WIIMOTE || hand == BK_NUNCHUK ? "A: another button    1: no button" : "A: another button    X: no button";
		return "What the buttons do in a game.";
	}
	void focusChanged(int) { note = ""; }
	void update(const GuiInput &in)
	{
		const int f = focus.focused();
		if (!(in.down & GUI_BTN_X) || f < 0 || f >= (int)acts.size() || acts[f] < 0) return;
		note = "";
		forThisGame();
		map().b[kind][acts[f]] = 0;
		save();
	}

private:
	ControlsFor g;
	const BtnKind hand;
	BtnKind kind;
	std::string note;                            // the second line, until the focus moves
	std::vector<int> acts;                       // row -> action, -1
	bool hadOwn[BK_N];                           // the game's own buttons are still in g.game->buttons, though not in use

	bool own() const { return g.game && g.game->ownButtons[kind]; }
	BtnMap &map() { return own() ? g.game->buttons : libConfig().buttons; }
	static const char *name(int a)
	{
		for (const ControlRow &r : kControls) if (r.act == a) return r.what;
		return "";
	}
	static std::string quoted(int a) { return std::string("\"") + name(a) + "\""; }
	// Button b for action a. If another action is on a's button too (Touch and the hold button on Z) and b is taken, that is asked about first.
	void pick(int a, u32 b)
	{
		const int with = btnPartner(map(), kind, a, b);
		if (with < 0) { assign(a, b, false); return; }
		const std::string to = btnNames(kind, b, "/");
		BtnMap m = map();
		const int lost = btnAssign(m, kind, a, b, true);
		std::string t = quoted(with) + " is on " + btnNames(kind, map().b[kind][with], "/") + " as well. Move both to " + to + "?";
		if (!m.b[kind][lost]) t += "\nWith only this one, " + quoted(lost) + " has no button.";
		guiPush(new ConfirmBox(t, "Move both", [this, a, b]() { assign(a, b, false); }, "Only this one", [this, a, b]() { assign(a, b, true); }));
	}
	void assign(int a, u32 b, bool alone)
	{
		note = "";
		forThisGame();
		const int lost = btnAssign(map(), kind, a, b, alone);
		const u32 now = lost >= 0 ? map().b[kind][lost] : 0;
		if (lost >= 0) note = quoted(lost) + (now ? " is now on: " + btnNames(kind, now, " or ") : " has no button now.");
		save();
	}
	// On a game's page in the library: what is shown is the game's own from its first change on.
	void forThisGame()
	{
		if (!g.game || g.running || own()) return;
		g.game->buttons.copy(kind, libConfig().buttons);
		g.game->ownButtons[kind] = hadOwn[kind] = true;
		note = "This game has its own buttons now.";
	}
	void setOwn(bool on)
	{
		if (on && !hadOwn[kind]) g.game->buttons.copy(kind, libConfig().buttons);
		hadOwn[kind] = true;
		g.game->ownButtons[kind] = on;
		note = "";
		if (!g.save()) guiWriteFailed("game.ini");
		enter();
	}
	void save()
	{
		if (own() ? !g.save() : !libRoot().empty() && !libSaveConfig()) guiWriteFailed(own() ? "game.ini" : "config.ini");
		enter();
	}
};
GuiScreen *newControlsPage(const ControlsFor &g) { return new ControlsPage(g); }

//---------------------------------------------------------------------------
// The first page
//---------------------------------------------------------------------------
class RootPage : public MenuPage {
public:
	RootPage() : MenuPage(s_m->title, 200) {}
	void build()
	{
		bool any = false;
		char date[40];
		for (int i = 0; i < NUM_SLOTS && !any; i++)
			any = stateDate(i, date, sizeof(date));
		button("Resume", []() { finish(GM_RESUME); });
		button("Save state", []() { guiPush(new SlotPage(true)); });
		button("Load state", []() { guiPush(new SlotPage(false)); }, any);
		if (!s_m->gba)
			button("Screen layout", []() { guiPush(new LayoutPage); });
		button("Settings", []() { guiPush(new SettingsPage); });
		if (s_m->cheats)
			button("Cheats", []() { guiPush(newCheatsPage(*s_m->cheats)); }, true, cheatsLabel(*s_m->cheats).c_str());
		button("Controls", []() {
			ControlsFor c;
			c.game = s_m->game;
			c.gba = s_m->gba;
			c.running = true;
			c.save = []() { return s_m->apply(*s_m); };
			guiPush(newControlsPage(c));
		});
		button("Reset game", []() { ask("Reset the game?", "Reset", GM_RESET); });
		if (s_m->canLibrary)
			button("Quit to library", []() { ask("Leave the game?", "Leave", GM_LIBRARY); });
		button("Quit DiiS", []() { ask("Quit DiiS?", "Quit", GM_QUIT); });
	}
	std::string sub() { return s_note->empty() ? "Paused" : *s_note; }
private:
	static void ask(const char *q, const char *yes, GameMenuAction a)
	{
		guiPush(new ConfirmBox(std::string(q) + " What happened since your last save is lost.", yes, [a]() { finish(a); }));
	}
};

GameMenuAction guiGameMenu(GameMenu &m)
{
	std::string note;
	s_m = &m;
	s_note = &note;
	const GameMessage *const msg = m.page == GM_PAGE_MESSAGE ? m.message : 0;
	char date[40];
	GuiScreen *root;
	if (msg) root = newMessageBox(msg->text.c_str(), msg->safe, msg->other, [msg]() { finish(msg->otherAction); });
	else if (m.page == GM_PAGE_MENU) root = new RootPage;
	else if (m.page == GM_PAGE_QUICKLOAD && !stateDate(0, date, sizeof(date))) root = newMessageBox("Slot 0 is empty.");
	else root = new QuickSlot(m.page == GM_PAGE_QUICKSAVE);
	const int r = guiRunOverlay(root, m.picture, m.edges);
	s_m = 0;
	s_note = 0;
	if (msg && (r == GM_RESUME || r == GUI_CLOSE)) return msg->safeAction;
	return r == GUI_EXIT ? GM_QUIT : r == GUI_CLOSE ? GM_RESUME : (GameMenuAction)r;
}
