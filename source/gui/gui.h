/****************************************************************************
 * DiiS - gui.h
 *
 * GX GUI framework (menu rework phase 2): drawing in a 320x240 canvas (one
 * unit = one canvas pixel) that guiEndFrame() scales 2x, nearest, to the
 * screen, so everything sits on one pixel grid as on the DS; bitmap text,
 * controller input, focus navigation and a screen stack.
 * The GUI owns GX and the XFBs while guiRun() runs (draw_thread isn't
 * running yet, or parked), and hands GX back in the present state draw_thread
 * expects when it returns.
 *
 * A screen (phase 3/4 build on this):
 *
 *   class MyScreen : public GuiScreen {
 *       void enter() {                       // pushed (and on guiRefresh())
 *           focus.clear();
 *           int g = focus.addGroup(GuiRect(20, 40, 280, 150), 38);   // scrolls by row
 *           for (i...) focus.add(g, i, GuiRect(col * 40, row * 38, 38, 38));
 *       }
 *       void draw() {
 *           guiRect(...); guiText(...);
 *           for each item: GuiRect r = focus.screenRect(i); ...   // scrolled
 *           guiFocusFrame(focus.highlight());                    // animated highlight
 *       }
 *       void activate(int id) { guiPush(new GameScreen(id)); }   // A / pointer click
 *       bool back() { return true; }                             // B: pop
 *   };
 *   if (guiRun(new MyScreen) == GUI_EXIT) sys_exit();            // Home/Reset/Power
 *
 * Navigation is geometric: D-pad/stick moves to the nearest item in that
 * direction inside the focused group (in content coordinates, so it reaches
 * rows scrolled out of view), else to the nearest visible item of another
 * group. The pointer (Wiimote IR, or GC C-stick / Classic right stick)
 * focuses the item under it; A then activates that item, B goes back. On a
 * scroll bar A holds the bar, which follows the pointer.
 ***************************************************************************/
#ifndef DIIS_GUI_H
#define DIIS_GUI_H

#include <gccore.h>
#include <functional>
#include <string>
#include <vector>

#define GUI_W 320   // canvas; shown at 2x (16:9: 1.5x2 in the middle, the backdrop goes on beside it)
#define GUI_H 240

struct GuiRect {
	int x, y, w, h;
	GuiRect() : x(0), y(0), w(0), h(0) {}
	GuiRect(int x_, int y_, int w_, int h_) : x(x_), y(y_), w(w_), h(h_) {}
	bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
	bool empty() const { return w <= 0 || h <= 0; }
	GuiRect inset(int d) const { return GuiRect(x + d, y + d, w - 2 * d, h - 2 * d); }
	GuiRect intersect(const GuiRect &o) const;
};

struct GuiColor {
	u8 r, g, b, a;
};
static inline GuiColor guiRgba(u8 r, u8 g, u8 b, u8 a = 255) { GuiColor c = { r, g, b, a }; return c; }
static inline GuiColor guiWithAlpha(GuiColor c, u8 a) { c.a = (u8)(c.a * a / 255); return c; }

//---------------------------------------------------------------------------
// Drawing (gui_draw.cpp). Integer coordinates are canvas pixels; textures
// are drawn one texel per pixel (or an integer multiple) with a nearest
// filter, so text and icons stay crisp.
//---------------------------------------------------------------------------
void guiBeginFrame(GuiColor clear);       // takes GX over (GUI vertex format, TEV, no Z)
void guiEndFrame();                       // copy to the XFB, flip, wait for vsync
void guiRestoreGx();                      // hand GX back to the emulator's present state
// draw: called inside guiEndFrame(), once the canvas has been scaled over the screen and before the pointer,
// with the whole EFB as viewport; it may leave GX in any state (the on-screen keyboard draws itself there). NULL: none.
void guiSetOverlay(void (*draw)());

void guiSetAlpha(u8 a);                   // global alpha multiplier for everything drawn (fades)
u8 guiAlpha();

void guiRect(const GuiRect &r, GuiColor c);
void guiRectGradient(const GuiRect &r, GuiColor top, GuiColor bottom);
void guiRoundRect(const GuiRect &r, int radius, GuiColor c);
// Rounded panel: fill, then a borderW-pixel border on top (borderW 0: none).
void guiPanel(const GuiRect &r, int radius, GuiColor fill, GuiColor border, int borderW);
// c (black by default) at alpha a over the whole canvas; the screen's edge
// columns follow it.
void guiFade(u8 a, GuiColor c = guiRgba(0, 0, 0));
void guiTriangle(int x0, int y0, int x1, int y1, int x2, int y2, GuiColor c);

// Clipping (scissor); nests by intersection.
void guiPushClip(const GuiRect &r);
void guiPopClip();

// RGB5A3 image (e.g. a library icon). The source is row-major (LibGame::icon);
// w and h must be multiples of 4.
struct GuiImage {
	GXTexObj tex;
	u16 *data;
	int w, h;
	GuiImage() : data(0), w(0), h(0) {}
};
bool guiImageCreate(GuiImage &img, const u16 *rgb5a3, int w, int h);
void guiImageFree(GuiImage &img);
void guiImage(const GuiImage &img, int x, int y, int scale = 1, GuiColor tint = guiRgba(255, 255, 255));
// The sw x sh texels at (sx, sy) of img, drawn at (x, y).
void guiImagePart(const GuiImage &img, int sx, int sy, int sw, int sh, int x, int y, int scale = 1,
                  GuiColor tint = guiRgba(255, 255, 255));

// Menu textures (gui_gfx.cpp, the PNGs in data/gui). Sheets are split into frames
// (stacked vertically); the count is in the comment. Decoded on first use and
// kept; an unknown id / frame gives an empty image (guiImage draws nothing).
enum GuiGfx {
	GUI_GFX_BOXART_PLACEHOLDER,   // 64x64
	GUI_GFX_CORNERICONS,          // 32x32 x4
	GUI_GFX_CURSOR,               // 32x32 x4: focus-frame corners
	GUI_GFX_DIALOGBOX,            // 64x64
	GUI_GFX_FOLDER_ICON,          // 64x64
	GUI_GFX_ICON_DSCARD,          // 32x32 x2
	GUI_GFX_ICON_EMPTY,           // 64x64
	GUI_GFX_ICON_GBA,             // 32x32
	GUI_GFX_ICONPHAT_GBA,         // 32x32
	GUI_GFX_ICON_GBAMODE,         // 32x32 x2
	GUI_GFX_ICON_SETTINGS,        // 32x32 x2
	GUI_GFX_ICON_SETTINGS_AWAY,   // 32x32
	GUI_GFX_ICON_UNK,             // 32x32
	GUI_GFX_ICONBOX,              // 256x64 x2
	GUI_GFX_ICONBOX_PRESSED,      // 256x64
	GUI_GFX_LAUNCH_DOT,           // 16x16 x8
	GUI_GFX_SCROLL_WINDOW,        // 32x32
	GUI_GFX_START_BORDER,         // 32x32 x8
	GUI_GFX_WIRELESSICONS,        // 32x32 x2
	GUI_GFX_COUNT
};
const GuiImage &guiGfx(GuiGfx id, int frame = 0);
int guiGfxFrames(GuiGfx id);

// Built-in images.
const GuiImage &guiGenericIcon(bool gba);  // 32x32 DS card / GBA icon for games without one
void guiPointer(int x, int y);            // Wii pointer + shadow, hotspot at (x, y)
void guiFocusFrame(const GuiRect &r);     // standard focus highlight: DS menu cursor corners around r

//---------------------------------------------------------------------------
// Text (gui_text.cpp): UTF-8, the DS system font at 1x / 2x (tools/gui/mkfont.py).
// Characters the font doesn't have draw as a box; full-width ASCII (U+FF01..)
// folds to ASCII. y is the top of the line box (baseline = y + ascent).
//---------------------------------------------------------------------------
enum GuiFont { GUI_FONT_BODY, GUI_FONT_TITLE };   // 11 px line (1x), 22 px line (2x)
enum GuiAlign { GUI_ALIGN_LEFT, GUI_ALIGN_CENTER, GUI_ALIGN_RIGHT };

int guiFontHeight(GuiFont f);             // line box: ascent + descent
int guiFontAscent(GuiFont f);
int guiFontCap(GuiFont f);                // cap height (for centring)
int guiTextWidth(GuiFont f, const char *utf8);
// One line. x is the left / centre / right edge per align. maxW > 0: cut to
// fit with an ellipsis. Returns the width drawn.
int guiText(GuiFont f, int x, int y, const char *utf8, GuiColor c, GuiAlign align = GUI_ALIGN_LEFT, int maxW = 0);
// One line inside r: aligned horizontally, cap height centred vertically,
// ellipsis if too wide.
void guiTextBox(GuiFont f, const GuiRect &r, const char *utf8, GuiColor c, GuiAlign align = GUI_ALIGN_LEFT);
// Word-wrapped (also at '\n') from the top of r; lines past the bottom are
// dropped, a word wider than r is broken (after a '/' if it can). Returns the height used.
int guiTextWrap(GuiFont f, const GuiRect &r, const char *utf8, GuiColor c, GuiAlign align = GUI_ALIGN_LEFT);
int guiTextHeight(GuiFont f, int w, const char *utf8);   // of all of it in that width
// Next code point of a UTF-8 string (advances p; invalid bytes -> U+FFFD, end -> 0).
u32 guiUtf8Next(const char *&p);

//---------------------------------------------------------------------------
// Input (gui_screen.cpp): Wiimote (+Nunchuk), Classic Controller, GameCube
// pad and USB Gecko taps, merged. Directions repeat while held.
//---------------------------------------------------------------------------
enum GuiButton {
	GUI_BTN_A = 1 << 0, GUI_BTN_B = 1 << 1, GUI_BTN_X = 1 << 2, GUI_BTN_Y = 1 << 3,
	GUI_BTN_L = 1 << 4, GUI_BTN_R = 1 << 5, GUI_BTN_PLUS = 1 << 6, GUI_BTN_MINUS = 1 << 7,
	GUI_BTN_HOME = 1 << 8,
	GUI_BTN_UP = 1 << 9, GUI_BTN_DOWN = 1 << 10, GUI_BTN_LEFT = 1 << 11, GUI_BTN_RIGHT = 1 << 12,
	GUI_BTN_MENU = 1 << 13,   // GC pad: Z held, Start pressed (opens and closes the in-game menu)
	GUI_BTN_QUIT = 1 << 14,   // GC pad: Z + L + R
};
struct GuiInput {
	u32 down;            // pressed this frame (directions include auto-repeat)
	u32 held;
	bool pointerOn;      // pointer shown: IR on screen, or C-stick moved it recently
	bool pointerMoved;   // moved this frame
	int px, py;          // pointer hotspot, canvas pixels
};
const GuiInput &guiInput();
void guiWarpPointer(int x, int y);  // show the pointer at (x, y) as if a stick moved it there

//---------------------------------------------------------------------------
// Focus model: items (id + rect) in groups. A group has a screen-space view;
// a scrolling group's items are laid out in content coordinates (0,0 = the
// view's top-left at scroll 0) and the view follows the focus, in steps of
// scrollStep pixels (a grid row).
//---------------------------------------------------------------------------
class GuiFocus {
public:
	GuiFocus();
	void clear();                                  // items and groups; keeps the focused id
	int addGroup(const GuiRect &view, int scrollStep = 0);   // scrollStep 0: doesn't scroll
	void add(int group, int id, const GuiRect &r, bool enabled = true);

	int focused() const;                           // id, -1 = none
	bool isFocused(int id) const { return focused() == id; }
	void setFocus(int id, bool snap = false, bool peek = true);   // snap: no highlight/scroll animation; peek: scrolls so that the next row shows too
	void keepScroll(int group);                    // after clear() and the same items again: scrolled as before
	bool move(int dx, int dy);                     // -1/0/+1; false if nothing that way
	int hitTest(int x, int y) const;               // id under a canvas point, -1 = none; the gap between two items belongs to
	                                               // the focused one of them, else to the nearer

	bool has(int id) const { return find(id) >= 0; }
	GuiRect screenRect(int id) const;              // after scrolling
	bool visible(int id) const;                    // any part inside its group's view
	const GuiRect &view(int group) const { return groups[group].view; }
	int scroll(int group) const { return (int)groups[group].scrollCur; }
	int contentH(int group) const { return groups[group].contentH; }
	void scrollBy(int group, int steps);           // e.g. Plus/Minus page; keeps the focus in view
	// The scroll bar right of a group whose rows do not all fit (false: they do), and whether the pointer is on it or holds it.
	bool scrollBar(int group, GuiRect &track, GuiRect &thumb) const;
	bool barLit(int group) const { return lit == group; }
	bool pointerScroll(const GuiInput &in);        // per frame: A held on a scroll bar; true: the pointer is on one, not on an item
	GuiRect highlight() const;                     // animated rect of the focused item
	void tick();                                   // per frame: animations

private:
	struct Item { int id, group; GuiRect r; bool enabled; };
	struct Group { GuiRect view; int step; int scroll; float scrollCur; int contentH; };
	std::vector<Item> items;
	std::vector<Group> groups;
	std::vector<int> kept;                         // the groups' scroll at clear()
	int focusId;
	int lit, drag;                                 // group whose scroll bar the pointer is on / holds, -1
	int dragOff, dragY;                            // where on the thumb it holds it; the pointer when it last moved it
	float hl[4];
	bool hlValid;

	int find(int id) const;
	GuiRect screenOf(const Item &it, bool target) const;
	void ensureVisible(const Item &it, bool peek = false);
	int clampScroll(const Group &g, int s) const;
};

//---------------------------------------------------------------------------
// Screens and the run loop.
//---------------------------------------------------------------------------
class GuiScreen {
public:
	GuiScreen() {}
	virtual ~GuiScreen() {}
	virtual void enter() {}                        // pushed: build the focus items
	virtual void resume() {}                       // the screen above it was popped
	virtual void update(const GuiInput &in) {}     // every frame, before navigation
	virtual void draw() = 0;
	virtual void activate(int id) {}               // A on the focused item / pointer click
	virtual void focusChanged(int id) {}
	virtual bool back() { return true; }           // B: true = pop this screen
	virtual bool step(int id, int dir) { return false; }   // Left/Right (-1/+1) on the focused item: true = used, no focus move
	virtual bool raw() const { return false; }     // true: the run loop does nothing with the buttons, not even HOME; update() reads them
	virtual bool opaque() const { return true; }   // false: the screen below is drawn first (dialogs)
	GuiFocus focus;
};

//---------------------------------------------------------------------------
// Widgets (gui_widgets.cpp): the menu's palette and standard controls, in
// the look of the DS (Lite) system menu, 1:1 on the canvas: a light lined grid,
// dark text, the slate-blue top bar, orange cursor and accents.
//---------------------------------------------------------------------------
static const GuiColor GUI_COL_TEXT = guiRgba(40, 40, 40), GUI_COL_DIM = guiRgba(120, 120, 120);
static const GuiColor GUI_COL_PANEL = guiRgba(248, 248, 248), GUI_COL_PANEL_EDGE = guiRgba(120, 120, 120);
static const GuiColor GUI_COL_ACCENT = guiRgba(251, 105, 0);   // the dialog box's orange (the cursor's too)
static const GuiColor GUI_COL_ROW_FOCUS = guiRgba(255, 228, 204);   // focused choice / toggle row
static const GuiColor GUI_COL_TEXT_LIGHT = guiRgba(248, 248, 248);   // on the top bar / dialog box

#define GUI_DS_SCALE 1       // DS pixels -> canvas pixels for the menu's art
// The space between neighbouring rows and buttons, on every page: the focus corners reach
// GUI_FOCUS_OUT past their item, and 2 px stay clear between them and the next one.
#define GUI_FOCUS_OUT (2 * GUI_DS_SCALE)
#define GUI_GAP (GUI_FOCUS_OUT + 2)
#define GUI_ROW_H 15   // a row of a list
// The focus corners cover 9 px of a row at each end: its text, arrows and switch stay this far inside.
#define GUI_ROW_PAD 11
// Row i of a list (content coordinates), and the height of n rows, for the group's view.
static inline GuiRect guiRow(int i, int w, int h = GUI_ROW_H) { return GuiRect(0, i * (h + GUI_GAP), w, h); }
static inline int guiRowsH(int n, int h = GUI_ROW_H) { return n > 0 ? n * (h + GUI_GAP) - GUI_GAP : 0; }
// Canvas rows kept clear of text and boxes at the top and bottom: TVs hide
// the picture's edges (overscan; a 480p component TV measured ~14 lines at
// the top, ~11 at the bottom of 480). Backgrounds still run to the edge.
#define GUI_SAFE_Y 8
#define GUI_TOPBAR_H (GUI_SAFE_Y + 16)   // the top bar: 16 DS rows below the safe margin

// Whole-canvas background: the DS menu's lined paper with its 48 px grid.
void guiDsBackground();
// The top bar across the canvas (y 0..GUI_TOPBAR_H; its art from GUI_SAFE_Y).
void guiTopBar();
// The backdrop (top bar over the paper) at canvas (x, y) outside the
// canvas's sides, where guiEndFrame() continues it to the screen's edges.
GuiColor guiDsEdgeColor(int x, int y);
// The DS menu's dark dialog box (orange edge), nine-sliced to r. Text on it
// is GUI_COL_TEXT_LIGHT.
void guiDialogBox(const GuiRect &r);

void guiButton(const GuiRect &r, const char *label, bool primary);

// A row of a list that is a button: the label on the left, the value on the right. If both do not fit, the longer one is cut.
void guiRowDraw(const GuiRect &r, const char *label, const char *value = "", bool enabled = true, bool focused = false, GuiColor labelCol = GUI_COL_TEXT);

// Choice (cycle) control: the label on the left, "<  value  >" on the right.
// A screen forwards Left/Right on the focused row from GuiScreen::step() and
// A / a click from activate() (guiChoiceClick: a click on the left arrow
// steps back). An on/off toggle is a choice with two values.
struct GuiChoice {
	std::vector<std::string> values;
	int sel;
	GuiChoice() : sel(0) {}
	void add(const std::string &v) { values.push_back(v); }
	bool step(int dir);                         // wraps; false with fewer than two values
	const char *value() const { return sel >= 0 && sel < (int)values.size() ? values[sel].c_str() : ""; }
};
// labelW: width of the label column (0: the value area takes the right half;
// -1: no label, the value fills the row).
// marked: draw the value in the accent colour (e.g. a per-game override).
void guiChoiceDraw(const GuiRect &r, const char *label, const GuiChoice &c, bool focused, bool marked = false, int labelW = 0, bool enabled = true);   // not enabled: grey
int guiChoiceClick(const GuiRect &r, int labelW = 0);   // A / click on r: -1 on the left arrow, else +1

// On/off switch row: the label on the left, a switch on the right. A / a
// click flips it (the screen's activate()); Left/Right stay navigation.
void guiToggleDraw(const GuiRect &r, const char *label, bool on, bool focused);

#define GUI_EXIT (-1)   // Home, console Reset/Power or Wiimote power: caller calls sys_exit()

// Runs until guiQuit() or the stack empties (returns 0), or GUI_EXIT. Takes
// ownership of root and of every pushed screen (deleted when popped).
// blockHeld: what is held at the start does nothing until released.
int guiRun(GuiScreen *root, bool blockHeld = false);
void guiPush(GuiScreen *s);      // takes effect after this frame
void guiPop();
const GuiScreen *guiTop();
void guiQuit(int code);         // fades the screen to black first; it stays black

// gui_osk.cpp: the on-screen keyboard over the current screen. When it closes done(text, ok, user) is
// called with the UTF-8 text, ok false after Cancel (text is then empty). The screen below gets resume().
typedef void (*GuiTextDone)(const char *text, bool ok, void *user);
void guiTextEntry(const char *title, const char *initial, unsigned maxChars, GuiTextDone done, void *user);

// The same over a paused game: `picture` draws the game's last picture (the present state is set up; it
// is called for the 640x480 screen and, for what shows through at the edges of a box, for the canvas).
// It is dimmed, and of the canvas only the dialog boxes are shown (guiDialogBox()). No fades. Buttons
// held at the start do nothing until released. Home or Z + Start: returns GUI_CLOSE; Z + L + R: GUI_EXIT.
#define GUI_CLOSE (-2)
// edges(fb, keep) fills XFB fb's outer columns (xfb.h), as bright as the dimmed picture: keep of 255.
int guiRunOverlay(GuiScreen *root, void (*picture)(), void (*edges)(int fb, int keep));
#ifdef DIIS_MENU_TEST
extern u32 (*g_guiTestInput)();  // scripted buttons (GUI_BTN_*), polled once per GUI frame
#endif

// gui_library.cpp: the menu (Library / Game screens). 0: the user picked
// `rom` to boot, then load savestate `stateSlot` (-1: none); GUI_EXIT: leave.
// note: a message over it at the start (why the last pick did not start).
int guiLibraryRun(std::string &rom, int &stateSlot, const char *note = 0);
// The standard message box (docs/ARCHITECTURE.md "Messages"; gui_ingame.cpp): the text, and one button (`safe`, "OK") or a
// choice of two. The focus is on `safe`; B, and HOME over a game, do what it does. other: the second button, onOther() its work.
GuiScreen *newMessageBox(const char *text, const char *safe = "OK", const char *other = 0, std::function<void()> onOther = 0);
// The same before or between games, over the library's backdrop. 0: `safe`, 1: `other`, GUI_EXIT.
int guiMessage(const char *text, const char *safe = "OK", const char *other = 0);
// A notice before the game starts: guiMessage() with OK.
void guiNote(const char *text);
// A setting's file could not be written: the box, over the page that changed it. file: game.ini, config.ini or cheats_on.txt.
void guiWriteFailed(const char *file);

#endif // DIIS_GUI_H
