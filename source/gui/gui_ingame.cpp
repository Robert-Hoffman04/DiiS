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
#include <time.h>
#include <sys/stat.h>
#include <functional>
#include <ogc/lwp_watchdog.h>

#include "gui_ingame.h"
#include "gui_menu.h"
#include "../safe_file.h"

#define NUM_SLOTS 10

static GameMenu *s_m;                    // for the time of guiGameMenu()
static std::string *s_note;              // the message under the first page's title

static const GuiColor kDim = guiRgba(190, 190, 190);
static const GuiColor kOff = guiRgba(150, 150, 150);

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

void menuScrollBar(const GuiFocus &f, int group, int contentH)
{
	const GuiRect v = f.view(group);
	if (contentH <= v.h)
		return;
	const int thumb = v.h * v.h / contentH;
	guiRect(GuiRect(v.x + v.w + 3, v.y, 3, v.h), guiRgba(90, 90, 90));
	guiRect(GuiRect(v.x + v.w + 3, v.y + (v.h - thumb) * f.scroll(group) / (contentH - v.h), 3, thumb), GUI_COL_ACCENT);
}

//---------------------------------------------------------------------------
// A list of rows in a dialog box, centred; it scrolls past MAX_ROWS.
//---------------------------------------------------------------------------
class MenuPage : public GuiScreen {
public:
	MenuPage(const std::string &t, int width) : title(t), w(width), list(0) {}
	virtual void build() = 0;                    // adds the rows

	void enter()
	{
		rows.clear();
		build();
		const int n = (int)rows.size(), shown = n < MAX_ROWS ? n : MAX_ROWS;
		const int h = HEAD + shown * ROW_H + FOOT;
		box = GuiRect((GUI_W - w) / 2, (GUI_H - h) / 2 & ~1, w, h);
		focus.clear();
		list = focus.addGroup(GuiRect(box.x + 12, box.y + HEAD, w - 24, shown * ROW_H), ROW_H);
		for (int i = 0; i < n; i++)
			focus.add(list, i, GuiRect(0, i * ROW_H, w - 24, ROW_H - 1), rows[i].enabled);
		if (!focus.has(focus.focused()) || !rows[focus.focused()].enabled)
			for (int i = 0; i < n; i++)
				if (rows[i].enabled) { focus.setFocus(i, true); break; }
	}
	void resume() { enter(); }                   // (what a page above it did may show here)

	void draw()
	{
		guiDialogBox(box);
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x + 14, box.y + 8, box.w - 28, 12), title.c_str(), GUI_COL_TEXT_LIGHT);
		guiText(GUI_FONT_BODY, box.x + 14, box.y + 20, sub().c_str(), kDim, GUI_ALIGN_LEFT, box.w - 28);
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
			guiButton(q, "", false);
			const GuiRect t(q.x + 7, q.y, q.w - 14, q.h);
			guiTextBox(GUI_FONT_BODY, t, r.label.c_str(), r.enabled ? GUI_COL_TEXT : kOff);
			guiTextBox(GUI_FONT_BODY, t, r.value.c_str(), r.enabled ? GUI_COL_DIM : kOff, GUI_ALIGN_RIGHT);
		}
		guiPopClip();
		menuScrollBar(focus, list, (int)rows.size() * ROW_H);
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
	enum { MAX_ROWS = 10, ROW_H = 18, HEAD = 34, FOOT = 10 };
	struct Row {
		std::string label, value;                // value: right-hand text of a button
		bool enabled, isChoice, marked;
		GuiChoice choice;
		std::function<void()> press;
		std::function<void(int)> change;         // the new choice.sel
	};
	std::vector<Row> rows;
	std::string title;
	GuiRect box;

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
// Yes / no, over the page that asks. No has the focus.
//---------------------------------------------------------------------------
class ConfirmBox : public GuiScreen {
public:
	ConfirmBox(const std::string &t, const char *y, std::function<void()> f) : text(t), yes(y), act(f) {}
	bool opaque() const { return false; }
	void enter()
	{
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(g, 1, GuiRect(kBox.x + 16, kBox.y + 62, 96, 20));
		focus.add(g, 0, GuiRect(kBox.x + kBox.w - 112, kBox.y + 62, 96, 20));
		focus.setFocus(0, true);
	}
	void draw()
	{
		guiDialogBox(kBox);
		guiTextWrap(GUI_FONT_BODY, GuiRect(kBox.x + 16, kBox.y + 12, kBox.w - 32, 48), text.c_str(), GUI_COL_TEXT_LIGHT);
		guiButton(focus.screenRect(1), yes.c_str(), true);
		guiButton(focus.screenRect(0), "Cancel", false);
		guiFocusFrame(focus.highlight());
	}
	void activate(int id)
	{
		guiPop();
		if (id == 1) act();
	}
private:
	static const GuiRect kBox;
	std::string text, yes;
	std::function<void()> act;
};
const GuiRect ConfirmBox::kBox(42, 72, 236, 96);

//---------------------------------------------------------------------------
// 240p was switched on (gui_menu.h).
//---------------------------------------------------------------------------
class Tv240Question : public GuiScreen {
public:
	Tv240Question(bool s, std::function<void(bool)> f, std::function<void()> y) : stay(s), done(false), t0(0), set(f), yes(y) {}
	~Tv240Question() { if (!done) set(false); }   // (HOME, Reset, Power)
	bool opaque() const { return false; }
	void enter()
	{
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(g, 1, GuiRect(58, 134, 96, 20));
		focus.add(g, 0, GuiRect(166, 134, 96, 20));
		focus.setFocus(0, true);
		set(true);
		t0 = gettime();
	}
	void update(const GuiInput &) { if (left() <= 0) answer(false); }
	void draw()
	{
		const GuiRect b(42, 72, 236, 96);
		char buf[64];
		guiDialogBox(b);
		guiTextBox(GUI_FONT_TITLE, GuiRect(b.x + 16, b.y + 10, b.w - 32, 20), "Can you see this?", GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		const int s = left();
		snprintf(buf, sizeof(buf), "240p goes off by itself in %d second%s.", s, s == 1 ? "" : "s");
		guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 10, b.y + 36, b.w - 20, 14), buf, kDim, GUI_ALIGN_CENTER);
		guiButton(focus.screenRect(1), "Yes, keep 240p", false);
		guiButton(focus.screenRect(0), "No", false);
		guiFocusFrame(focus.highlight());
	}
	void activate(int id) { answer(id == 1); }
	bool back() { answer(false); return false; }
private:
	bool stay, done;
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
GuiScreen *newTv240Question(bool stay, std::function<void(bool)> set, std::function<void()> yes) { return new Tv240Question(stay, set, yes); }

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
		*s_note = error ? error : buf;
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
// The same for slot 0 only, without the menu (GM_PAGE_QUICKSAVE / QUICKLOAD): the question, then a message. "Saved" goes away by itself.
//---------------------------------------------------------------------------
class QuickSlot : public GuiScreen {
public:
	QuickSlot(bool s) : save(s), pending(false), drawn(false), left(0) {}
	void enter()
	{
		char date[40];
		const bool used = stateDate(0, date, sizeof(date));
		if (!save && !used) message("There is no state in slot 0 yet.", 0);
		else if (!save) askLoad(0);
		else if (used) askReplace(0, [this]() { pending = true; });
		else pending = true;
	}
	void resume() { if (!pending) guiPop(); }    // (the question was answered with Cancel, or with Load)
	void update(const GuiInput &)
	{
		if (pending && drawn) {
			const char *error = s_m->saveState(0);
			pending = false;
			if (error) message(error, 0);
			else message("Saved in slot 0.", 75);
		} else if (left && !--left)
			guiPop();
	}
	void draw()
	{
		if (!pending && text.empty())
			return;
		const GuiRect b(70, 96, 180, text.empty() || left ? 48 : 72);
		guiDialogBox(b);
		guiTextBox(GUI_FONT_BODY, GuiRect(b.x + 10, b.y + 16, b.w - 20, 16), pending ? "Saving..." : text.c_str(), GUI_COL_TEXT_LIGHT, GUI_ALIGN_CENTER);
		drawn = pending;
		if (text.empty() || left)
			return;
		guiButton(focus.screenRect(0), "OK", false);
		guiFocusFrame(focus.highlight());
	}
	void activate(int) { guiPop(); }
	bool back() { return !pending; }
private:
	bool save, pending, drawn;
	int left;                                    // frames, 0: until a button is pressed
	std::string text;
	void message(const char *t, int frames)
	{
		text = t;
		left = frames;
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(g, 0, GuiRect(130, 138, 60, 20));
	}
};

//---------------------------------------------------------------------------
// Screen layout: a small picture of each; A applies it at once, behind the menu.
//---------------------------------------------------------------------------
class LayoutPage : public GuiScreen {
public:
	void enter()
	{
		focus.clear();
		const int rows = (s_m->layouts + COLS - 1) / COLS;
		box = GuiRect(20, (GUI_H - (32 + rows * CELL_H)) / 2 & ~1, 280, 32 + rows * CELL_H + 6);
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		for (int i = 0; i < s_m->layouts; i++)
			focus.add(g, i, GuiRect(box.x + 14 + (i % COLS) * CELL_W, box.y + 24 + (i / COLS) * CELL_H, CELL_W - 6, CELL_H - 4));
		focus.setFocus(s_m->layout, true);
	}
	void draw()
	{
		guiDialogBox(box);
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x + 14, box.y + 8, 200, 12), s_m->game->tv240 ? "Screen layout in 240p" : "Screen layout", GUI_COL_TEXT_LIGHT);
		for (int i = 0; i < s_m->layouts; i++) {
			const GuiRect r = focus.screenRect(i);
			guiButton(r, "", false);
			if (i == s_m->layout)
				guiRect(r.inset(1), GUI_COL_ROW_FOCUS);
			// the TV, 1/16 of its size
			const GuiRect tv(r.x + (r.w - 40) / 2, r.y + 4, 40, 30);
			guiRect(tv.inset(-1), guiRgba(120, 120, 120));
			guiRect(tv, guiRgba(0, 0, 0));
			GuiRect s[2];
			s_m->layoutRects(i, s[0], s[1]);
			for (int k = 0; k < 2; k++)
				if (!s[k].empty())
					guiPanel(GuiRect(tv.x + s[k].x / 16, tv.y + s[k].y / 16, (s[k].w + 8) / 16, (s[k].h + 8) / 16).intersect(tv), 0,
					         k ? GUI_COL_ACCENT : guiRgba(138, 162, 178), guiRgba(248, 248, 248), 1);
			guiTextBox(GUI_FONT_BODY, GuiRect(r.x + 1, r.y + 37, r.w - 2, 12), s_m->layoutName(i), GUI_COL_TEXT, GUI_ALIGN_CENTER);
		}
		guiFocusFrame(focus.highlight());
	}
	void activate(int id)
	{
		s_m->layout = (s_m->game->tv240 ? s_m->game->layout240 : s_m->game->layout) = id;
		s_m->apply(*s_m);
	}
private:
	enum { COLS = 3, CELL_W = 86, CELL_H = 57 };
	GuiRect box;
};

//---------------------------------------------------------------------------
// Settings: everything here takes effect when the game goes on.
//---------------------------------------------------------------------------
class SettingsPage : public MenuPage {
public:
	SettingsPage() : MenuPage("Settings for this game", 292), failed(false), hiresRow(-1), borderRow(-1), tvRow(-1) {}

	void build()
	{
		LibGameSettings &g = *s_m->game;
		const LibConfig &c = libConfig();
		if (!s_m->gba) {
			override("DS timing", g.timing, libTimingName(c.timing), LIB_TIMING_RELAXED, libTimingName);
			override("3D at 30 fps", g.skip3d, libSkip3dName(c.skip3d), LIB_SKIP3D_AUTO, libSkip3dName);
			hiresRow = (int)rows.size();
			override("3D resolution", g.hires, libHiresName(c.hires), LIB_HIRES_DOUBLE, libHiresName, !g.tv240);
		}
		borderRow = (int)rows.size();
		override("Screen border", g.border, libBorderName(c.border), LIB_BORDER_PURPLE, libBorderName, !g.tv240);
		tvRow = (int)rows.size();
		GuiChoice tv;
		tv.add("Off");
		tv.add("On");
		tv.sel = g.tv240;
		choice("240p (CRT TV)", tv, [this](int v) { if (v) askTv240(); else { setTv240(false); apply(); } }, g.tv240);
		override("Render mode", g.render, libRenderName(c.render), LIB_RENDER_GXFAST, libRenderName);
		if (!s_m->gba)
			override("3D transparency", g.alpha3d, libAlpha3dName(c.alpha3d), LIB_A3D_CPU, libAlpha3dName);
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
		if (!s_m->gba)
			onOff("Touch cursor", s_m->cursor, g.cursor);
	}
	std::string sub()
	{
		if (failed) return "Could not write game.ini.";
		if (focus.isFocused(tvRow)) return "For CRT TVs. Many newer TVs cannot show it.";
		if (hiresRow >= 0 && focus.isFocused(hiresRow)) return "Double needs a layout with an enlarged screen.";
		if (!s_m->gba && focus.isFocused(borderRow)) return "Not in the big and full layouts.";
		return "Changes work at once and are kept for this game.";
	}

private:
	bool failed;
	int hiresRow, borderRow, tvRow;
	static void setTv240(bool on) { s_m->tv240(*s_m, on); }
	static void askTv240()       // (game.ini gets it with the yes)
	{
		guiPush(newTv240Question(true, setTv240, []() { if (!s_m->apply(*s_m)) *s_note = "Could not write game.ini."; }));
	}
	void apply() { failed = !s_m->apply(*s_m); enter(); }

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
// Controls: what the buttons do, per controller (ctrlssdl.cpp, main.cpp DSExec()).
//---------------------------------------------------------------------------
struct ControlRow { const char *what, *pad[GP_KIND_N]; bool dsOnly; };
static const char *const kPads[GP_KIND_N] = { "GameCube controller", "Wiimote + Nunchuk", "Classic Controller" };
static const ControlRow kControls[] = {
	{ "A / B",              { "A / B",            "C / Z",                 "A / B" }, false },
	{ "X / Y",              { "X / Y",            "-",                     "X / Y" }, true },
	{ "Control Pad",        { "Control Stick",    "Nunchuk stick",         "Left stick" }, false },
	{ "L / R",              { "L / R",            "-",                     "L / R, fully pressed" }, false },
	{ "Start / Select",     { "Start / D-pad Right", "-",                  "+ / D-pad Right, or -" }, false },
	{ "Touch screen",       { "Z, C-Stick moves", "A at the pointer",      "ZL or ZR, right stick moves" }, true },
	{ "Blow (microphone)",  { "Hold D-pad Down",  "Hold B",                "Hold D-pad Down" }, true },
	{ "This menu",          { "Z + Start",        "HOME",                  "HOME, or ZL and +" }, false },
	{ "Save / load slot 0", { "Z + L / Z + R",    "-",                     "ZL + L / ZL + R" }, false },
	{ "Next screen layout", { "D-pad Up",         "2",                     "D-pad Up" }, true },
	{ "Frame skip",         { "-",                "+ / -",                 "Wiimote + / -" }, false },
	{ "Debug console",      { "D-pad Left",       "1",                     "D-pad Left" }, false },
	{ "Quit at once",       { "Z + L + R",        "-",                     "ZL + L + R" }, false },
};

class ControlsPage : public GuiScreen {
public:
	ControlsPage() { for (int i = 0; i < GP_KIND_N; i++) pad.add(kPads[i]); pad.sel = s_m->pad; }
	void enter()
	{
		focus.clear();
		int n = 0;
		for (size_t i = 0; i < sizeof(kControls) / sizeof(kControls[0]); i++)
			n += !(s_m->gba && kControls[i].dsOnly);
		const int h = 45 + n * 12 + 11;
		box = GuiRect(14, (GUI_H - h) / 2 & ~1, 292, h);
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		focus.add(g, 0, GuiRect(box.x + 12, box.y + 22, box.w - 24, 18));
	}
	void draw()
	{
		guiDialogBox(box);
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x + 14, box.y + 8, 200, 12), "Controls", GUI_COL_TEXT_LIGHT);
		guiChoiceDraw(focus.screenRect(0), "", pad, true, false, -1);
		int y = box.y + 45;
		for (size_t i = 0; i < sizeof(kControls) / sizeof(kControls[0]); i++) {
			const ControlRow &r = kControls[i];
			if (s_m->gba && r.dsOnly)
				continue;
			guiText(GUI_FONT_BODY, box.x + 16, y, r.what, kDim);
			guiText(GUI_FONT_BODY, box.x + 126, y, r.pad[pad.sel], GUI_COL_TEXT_LIGHT, GUI_ALIGN_LEFT, box.w - 138);
			y += 12;
		}
		guiFocusFrame(focus.highlight());
	}
	bool step(int, int dir) { pad.step(dir); return true; }
	void activate(int) { pad.step(guiChoiceClick(focus.screenRect(0), -1)); }
private:
	GuiRect box;
	GuiChoice pad;
};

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
		button("Controls", []() { guiPush(new ControlsPage); });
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
	std::string note = m.note;
	s_m = &m;
	s_note = &note;
	GuiScreen *root;
	if (m.page == GM_PAGE_MENU) root = new RootPage;
	else root = new QuickSlot(m.page == GM_PAGE_QUICKSAVE);
	const int r = guiRunOverlay(root, m.picture, m.edges);
	s_m = 0;
	s_note = 0;
	return r == GUI_EXIT ? GM_QUIT : r == GUI_CLOSE ? GM_RESUME : (GameMenuAction)r;
}
