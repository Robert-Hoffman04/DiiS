/****************************************************************************
 * DiiS - lib_buttons.cpp   (see lib_buttons.h)
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include "lib_buttons.h"

#include <string.h>
#include <strings.h>

//---------------------------------------------------------------------------
// The buttons: libogc's bits, the name in the ini files, the name on screen (NULL: the same)
//---------------------------------------------------------------------------
struct Btn { uint32_t bit; const char *key, *name; };

static const Btn kGc[] = {
	{ 0x0100, "A", 0 }, { 0x0200, "B", 0 }, { 0x0400, "X", 0 }, { 0x0800, "Y", 0 },
	{ 0x0040, "L", 0 }, { 0x0020, "R", 0 }, { 0x0010, "Z", 0 }, { 0x1000, "Start", 0 },
	{ 0x0008, "Up", "D-pad Up" }, { 0x0004, "Down", "D-pad Down" }, { 0x0001, "Left", "D-pad Left" }, { 0x0002, "Right", "D-pad Right" }, { 0, 0, 0 }
};
static const Btn kClassic[] = {
	{ 0x0010u << 16, "A", 0 }, { 0x0040u << 16, "B", 0 }, { 0x0008u << 16, "X", 0 }, { 0x0020u << 16, "Y", 0 },
	{ 0x2000u << 16, "L", 0 }, { 0x0200u << 16, "R", 0 }, { 0x0080u << 16, "ZL", 0 }, { 0x0004u << 16, "ZR", 0 },
	{ 0x0400u << 16, "Plus", 0 }, { 0x1000u << 16, "Minus", 0 },
	{ 0x0001u << 16, "Up", "D-pad Up" }, { 0x4000u << 16, "Down", "D-pad Down" }, { 0x0002u << 16, "Left", "D-pad Left" }, { 0x8000u << 16, "Right", "D-pad Right" }, { 0, 0, 0 }
};
static const Btn kWiimote[] = {
	{ 0x0008, "A", 0 }, { 0x0004, "B", 0 }, { 0x0002, "1", 0 }, { 0x0001, "2", 0 }, { 0x1000, "Plus", 0 }, { 0x0010, "Minus", 0 },
	{ 0x0800, "Up", "D-pad Up" }, { 0x0400, "Down", "D-pad Down" }, { 0x0100, "Left", "D-pad Left" }, { 0x0200, "Right", "D-pad Right" },
	{ 0x0002u << 16, "C", 0 }, { 0x0001u << 16, "Z", 0 }, { 0, 0, 0 }   // (these two: the Nunchuk's)
};
#define WM_DPAD 0x0F00u
static const Btn *const kBtns[BK_N] = { kGc, kClassic, kWiimote, kWiimote, kGc, kClassic };
static const uint32_t kBits[BK_N] = { 0x1F7F, 0xF6FF0000u, 0x1F1F, 0x31F1F, 0x1F7F, 0xF6FF0000u };

static const char *const kActKeys[ACT_N] = {
	"A", "B", "Select", "Start", "Right", "Left", "Up", "Down", "R", "L", "X", "Y",
	"Touch", "Mic", "Layout", "Cursor", "SkipMore", "SkipLess", "Hold"
};

uint32_t btnMappable(BtnKind k) { return kBits[k]; }
const char *btnKindName(BtnKind k)
{
	static const char *const n[BK_N] = { "GameCube controller", "Classic Controller", "Wiimote alone", "Wiimote + Nunchuk", "GameCube + Pak", "Classic + Pak" };
	return n[k];
}
const char *btnIniKey(BtnKind k)
{
	static const char *const n[BK_N] = { "buttons_gamecube", "buttons_classic", "buttons_wiimote", "buttons_nunchuk", "buttons_gamecube_pak", "buttons_classic_pak" };
	return n[k];
}

// The buttons in `buttons` by name, with `sep` between them.
static std::string names(BtnKind k, uint32_t buttons, const char *sep, bool key)
{
	std::string s;
	for (const Btn *b = kBtns[k]; b->bit; b++)
		if (buttons & kBits[k] & b->bit) {
			if (!s.empty()) s += sep;
			s += key || !b->name ? b->key : b->name;
		}
	return s;
}
std::string btnNames(BtnKind k, uint32_t buttons, const char *sep)
{
	const std::string s = names(k, buttons, sep, false);
	return s.empty() ? "-" : s;
}

//---------------------------------------------------------------------------
// The table
//---------------------------------------------------------------------------
BtnMap::BtnMap() { for (int k = 0; k < BK_N; k++) setDefault((BtnKind)k); }

void BtnMap::setDefault(BtnKind k)
{
	static const char *const kDef[BK_N] = {
		"A:A B:B X:X Y:Y L:L R:R Start:Start Select:Right Touch:Z Mic:Down Layout:Up Cursor:Right Hold:Z",
		"A:A B:B X:X Y:Y L:L R:R Start:Plus Select:Right+Minus Touch:ZL+ZR Mic:Down Layout:Up Cursor:Right Hold:ZL+ZR",
		"Touch:A Mic:B Layout:2 SkipMore:Plus SkipLess:Minus",
		"A:C B:Z Touch:A Mic:B Layout:2 SkipMore:Plus SkipLess:Minus",
		// With the pak the triggers are the game's. A GameCube controller's only shoulder button is Z: DS R.
		"A:A B:B X:X Y:Y R:Z Start:Start Select:Right Mic:Down Layout:Up Cursor:Right Hold:Z",
		"A:A B:B X:X Y:Y L:ZL R:ZR Start:Plus Select:Right+Minus Mic:Down Layout:Up Cursor:Right Hold:ZL+ZR"
	};
	static uint32_t def[BK_N][ACT_N];
	static bool have[BK_N];
	if (!have[k]) {
		have[k] = true;
		memset(b[k], 0, sizeof(b[k]));   // (btnFromIni() changes what is there)
		btnFromIni(*this, k, kDef[k]);
		memcpy(def[k], b[k], sizeof(def[k]));
	}
	memcpy(b[k], def[k], sizeof(def[k]));
}
bool BtnMap::isDefault(BtnKind k) const { static const BtnMap d; return !memcmp(b[k], d.b[k], sizeof(b[k])); }
void BtnMap::copy(BtnKind k, const BtnMap &from) { memcpy(b[k], from.b[k], sizeof(b[k])); }

uint32_t btnUsed(const BtnMap &m, BtnKind k)
{
	uint32_t u = 0;
	for (int a = 0; a < ACT_N; a++) u |= m.b[k][a];
	return u;
}

void btnAssign(BtnMap &m, BtnKind k, int a, uint32_t b, bool add)
{
	if (!b || (b & ~kBits[k]) || (b & (b - 1))) return;
	m.b[k][a] = add ? m.b[k][a] | b : b;
}

//---------------------------------------------------------------------------
// Buttons -> actions
//---------------------------------------------------------------------------
static uint32_t heldOf(const uint32_t *m, uint32_t h)
{
	uint32_t r = 0;
	for (int a = 0; a < ACT_N; a++) if (h & m[a]) r |= ACT_BIT(a);
	if ((h & m[ACT_TOUCH]) && !(h & m[ACT_TOUCH] & ~m[ACT_HOLD])) r ^= ACT_BIT(ACT_TOUCH) | ACT_BIT(ACT_TOUCH_LATE);
	return r;
}

// (ZL and ZR as one: no second press while the other is held)
static uint32_t downOf(const uint32_t *m, uint32_t h, uint32_t d)
{
	uint32_t r = 0;
	for (int a = 0; a < ACT_N; a++) if ((d & m[a]) && !(h & ~d & m[a])) r |= ACT_BIT(a);
	return r;
}

// Z + Start as it is by default, when the table has no button for one of the two.
static uint32_t menuOf(const uint32_t *m, uint32_t h, uint32_t d, uint32_t z, uint32_t start)
{
	return !(m[ACT_HOLD] && (m[ACT_START] & ~m[ACT_HOLD])) && (h & z) && (d & start) ? ACT_BIT(ACT_MENU) : 0;
}

uint32_t btnHeld(const BtnMap &m, uint32_t pad, uint32_t wpad, BtnKind kind)
{
	uint32_t r = pad ? heldOf(m.b[BK_GC], pad) : 0;
	if (!wpad) return r;
	r |= heldOf(m.b[kind], wpad & kBits[kind]);
	// The Wiimote a Classic Controller hangs on works too. Not its D-pad: some adapters report the Classic's there.
	if (kind == BK_CLASSIC) r |= heldOf(m.b[BK_WIIMOTE], wpad & kBits[BK_WIIMOTE] & ~WM_DPAD);
	return r;
}

uint32_t btnDown(const BtnMap &m, uint32_t ph, uint32_t pd, uint32_t wh, uint32_t wd, BtnKind kind)
{
	uint32_t r = pd ? downOf(m.b[BK_GC], ph, pd) | menuOf(m.b[BK_GC], ph, pd, 0x0010, 0x1000) : 0;
	if (!wd) return r;
	r |= downOf(m.b[kind], wh & kBits[kind], wd & kBits[kind]);
	if (kind == BK_CLASSIC) {
		const uint32_t w = kBits[BK_WIIMOTE] & ~WM_DPAD;
		r |= downOf(m.b[BK_WIIMOTE], wh & w, wd & w) | menuOf(m.b[BK_CLASSIC], wh, wd, 0x0084u << 16, 0x0400u << 16);
	}
	return r;
}

BtnMap btnEffective(const BtnMap &m, bool sticks)
{
	BtnMap e = m;
	if (sticks) {
		memcpy(e.b[BK_GC], m.b[BK_GC_PAK], sizeof(e.b[BK_GC]));
		memcpy(e.b[BK_CLASSIC], m.b[BK_CLASSIC_PAK], sizeof(e.b[BK_CLASSIC]));
	}
	return e;
}

#define CHORD_LR (ACT_BIT(ACT_L) | ACT_BIT(ACT_R))
static uint32_t holdOf(const BtnMap &eff, BtnKind kind) { return eff.b[kind][ACT_HOLD] | (kind == BK_CLASSIC ? eff.b[BK_WIIMOTE][ACT_HOLD] : 0); }

uint32_t btnChordHeld(const BtnMap &m, const BtnMap &eff, uint32_t pad, uint32_t wpad, BtnKind kind)
{
	pad &= ~eff.b[BK_GC][ACT_HOLD];
	wpad &= ~holdOf(eff, kind);
	return (btnHeld(m, pad, wpad, kind) & CHORD_LR) | (btnHeld(eff, pad, wpad, kind) & ACT_BIT(ACT_START));
}

uint32_t btnChordDown(const BtnMap &m, const BtnMap &eff, uint32_t ph, uint32_t pd, uint32_t wh, uint32_t wd, BtnKind kind)
{
	const uint32_t hp = eff.b[BK_GC][ACT_HOLD], hw = holdOf(eff, kind);
	ph &= ~hp; pd &= ~hp; wh &= ~hw; wd &= ~hw;
	return (btnDown(m, ph, pd, wh, wd, kind) & CHORD_LR) | (btnDown(eff, ph, pd, wh, wd, kind) & ACT_BIT(ACT_START));
}

//---------------------------------------------------------------------------
// The D-pad as the Control Pad (a device in slot 2 has the sticks)
//---------------------------------------------------------------------------
uint32_t btnDpadBit(BtnKind k, int a)
{
	static const uint32_t kDir[BK_N][4] = {   // right, left, up, down
		{ 0x0002, 0x0001, 0x0008, 0x0004 }, { 0x8000u << 16, 0x0002u << 16, 0x0001u << 16, 0x4000u << 16 },
		{ 0x0200, 0x0100, 0x0800, 0x0400 }, { 0x0200, 0x0100, 0x0800, 0x0400 },
		{ 0x0002, 0x0001, 0x0008, 0x0004 }, { 0x8000u << 16, 0x0002u << 16, 0x0001u << 16, 0x4000u << 16 }
	};
	return kDir[k][a - ACT_RIGHT];
}

uint32_t btnDpad(const BtnMap &m, BtnKind k)
{
	static const BtnMap d;
	uint32_t r = 0;
	if (k == BK_WIIMOTE) return 0;
	for (int a = ACT_RIGHT; a <= ACT_DOWN; a++) r |= btnDpadBit(k, a);
	for (int a = 0; a < ACT_N; a++)
		if (a <= ACT_TOUCH || a == ACT_HOLD || k == BK_NUNCHUK) r &= ~(m.b[k][a] & ~d.b[k][a]);
	return r;
}

uint32_t btnDpadOff(const BtnMap &m, BtnKind k, uint32_t held, uint32_t down, uint32_t &chord)
{
	const uint32_t dirs = btnDpad(m, k);
	if (held & m.b[k][ACT_HOLD]) chord |= down;
	chord &= held & dirs;
	return dirs & ~chord;
}

uint32_t btnDpadKeys(const BtnMap &m, BtnKind k, uint32_t held, uint32_t off)
{
	uint32_t r = 0;
	if (held & m.b[k][ACT_HOLD]) return 0;
	for (int a = ACT_RIGHT; a <= ACT_DOWN; a++) if (held & off & btnDpadBit(k, a)) r |= ACT_BIT(a);
	return r;
}

//---------------------------------------------------------------------------
// The ini files
//---------------------------------------------------------------------------
std::string btnToIni(const BtnMap &m, BtnKind k)
{
	const BtnMap d;
	std::string s;
	for (int a = 0; a < ACT_N; a++) {
		if (m.b[k][a] == d.b[k][a]) continue;
		if (!s.empty()) s += ' ';
		s += std::string(kActKeys[a]) + ":" + (m.b[k][a] ? names(k, m.b[k][a], "+", true) : "None");
	}
	return s.empty() ? "Default" : s;
}

static bool parseButtons(BtnKind k, const std::string &s, uint32_t &out)
{
	out = 0;
	if (!strcasecmp(s.c_str(), "None")) return true;
	for (size_t p = 0; p <= s.size(); ) {
		size_t e = s.find('+', p);
		if (e == std::string::npos) e = s.size();
		const std::string n = s.substr(p, e - p);
		const Btn *b = kBtns[k];
		while (b->bit && !((b->bit & kBits[k]) && !strcasecmp(b->key, n.c_str()))) b++;
		if (!b->bit) return false;
		out |= b->bit;
		p = e + 1;
	}
	return true;
}

static bool parseLine(uint32_t *m, BtnKind k, const std::string &s)
{
	if (!strcasecmp(s.c_str(), "Default")) return true;
	for (size_t p = 0; p < s.size(); ) {
		size_t e = s.find(' ', p);
		if (e == std::string::npos) e = s.size();
		const std::string t = s.substr(p, e - p);
		p = e + 1;
		if (t.empty()) continue;
		const size_t c = t.find(':');
		if (c == std::string::npos) return false;
		if (!strcasecmp(t.substr(0, c).c_str(), "Console")) continue;   // (the debug console of older versions: gone)
		int a = 0;
		while (a < ACT_N && strcasecmp(kActKeys[a], t.substr(0, c).c_str())) a++;
		if (a == ACT_N || !parseButtons(k, t.substr(c + 1), m[a])) return false;
	}
	return true;
}

bool btnFromIni(BtnMap &m, BtnKind k, const std::string &s)
{
	uint32_t t[ACT_N];
	memcpy(t, m.b[k], sizeof(t));
	if (!parseLine(t, k, s)) return false;
	memcpy(m.b[k], t, sizeof(t));
	return true;
}
