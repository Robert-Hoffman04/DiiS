/****************************************************************************
 * DiiS - gui_keyboard.cpp
 *
 * The menu's on-screen keyboard (gui_menu.h): the DS nickname (Settings) and
 * the Library's search. A types the focused key, B deletes (and leaves, with
 * nothing changed, when there is nothing to delete), + / Start is OK.
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include <stdio.h>
#include <string>
#include <vector>

#include "gui_menu.h"

#define KB_COLS 10
#define KB_ROWS 4
#define KB_FIRST 100   // Shift, or Clear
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

class KeyboardScreen : public GuiScreen {
public:
	KeyboardScreen(const KeyboardFor &f) : use(f), shift(false), page(0), why(0)
	{
		for (const char *p = use.text.c_str(); *p;)
			name.push_back(guiUtf8Next(p));
	}

	void enter()
	{
		focus.clear();
		const int g = focus.addGroup(GuiRect(0, 0, GUI_W, GUI_H));
		for (int i = 0; i < KB_COLS * KB_ROWS; i++)
			focus.add(g, i, GuiRect(22 + i % KB_COLS * (24 + GUI_GAP), 68 + i / KB_COLS * (19 + GUI_GAP), 24, 19));
		static const int kW[] = { 40, 40, 56, 44, 44, 32 };   // Shift .. OK: they fill the width of the keys
		for (int i = 0, x = 22; i <= KB_OK - KB_FIRST; x += kW[i++] + GUI_GAP)
			focus.add(g, KB_FIRST + i, GuiRect(x, 164, kW[i], 20));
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
		menuHeader(use.title);
		const GuiRect box(22, 36, 276, 22);
		guiPanel(box, 3, GUI_COL_PANEL, GUI_COL_PANEL_EDGE, 1);
		// What does not fit is cut at the front: the end, where the next letter goes, stays in sight.
		const GuiRect in(box.x + 8, box.y, box.w - 70, box.h);
		std::string s = text() + "_";
		for (size_t from = 1; guiTextWidth(GUI_FONT_BODY, s.c_str()) > in.w && from < name.size(); from++)
			s = "\xE2\x80\xA6" + text(from) + "_";
		guiTextBox(GUI_FONT_BODY, in, s.c_str(), GUI_COL_TEXT);
		char n[16];
		snprintf(n, sizeof(n), "%d of %d", (int)name.size(), use.max);
		guiTextBox(GUI_FONT_BODY, GuiRect(box.x, box.y, box.w - 8, box.h), n, GUI_COL_DIM, GUI_ALIGN_RIGHT);
		for (int i = 0; i < KB_COLS * KB_ROWS; i++) {
			const GuiRect r = focus.screenRect(i);
			guiButton(r, "", false);
			guiTextBox(GUI_FONT_BODY, r, kbUtf8(key(i)).c_str(), GUI_COL_TEXT, GUI_ALIGN_CENTER);
		}
		const char *const labels[] = { use.clear ? "Clear" : shift ? "abc" : "ABC", page ? "a-z" : "\u00e0\u00e9\u00f1", "Space", "Delete", "Cancel", "OK" };
		for (int i = KB_FIRST; i <= KB_OK; i++)
			guiButton(focus.screenRect(i), labels[i - KB_FIRST], i == KB_OK);
		guiText(GUI_FONT_BODY, 22, 195, why ? why : use.hint, why ? GUI_COL_ACCENT : GUI_COL_DIM, GUI_ALIGN_LEFT, 280);
		guiFocusFrame(focus.highlight());
	}

	void activate(int id)
	{
		why = 0;
		if (id < KB_COLS * KB_ROWS) type(key(id));
		else if (id == KB_FIRST) {
			if (use.clear) name.clear();
			else shift = !shift;
		}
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
	KeyboardFor use;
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
	std::string text(size_t from = 0) const
	{
		std::string s;
		for (size_t i = from; i < name.size(); i++)
			s += kbUtf8(name[i]);
		return s;
	}
	void type(u32 c)
	{
		if ((int)name.size() >= use.max) why = use.full;
		else name.push_back(c);
	}
	void erase()
	{
		if (!name.empty()) name.pop_back();
	}
	void ok()
	{
		why = use.ok(text());
		if (!why) guiPop();
	}
};

GuiScreen *newKeyboard(const KeyboardFor &f) { return new KeyboardScreen(f); }
