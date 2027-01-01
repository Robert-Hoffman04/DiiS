/****************************************************************************
 * DiiS - library.cpp   (see library.h)
 ***************************************************************************/
#pragma GCC optimize ("Os")   // menu code: small, or the static data takes MEM1 from the 3D lane (docs/ARCHITECTURE.md "Memory over a session")
#include "library.h"
#include "lib_ini.h"
#include "lib_png.h"
#include "../safe_file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <ctype.h>
#include <sys/stat.h>
#include <algorithm>
#include <map>

#define LIB_CACHE_MAGIC "# DiiS library cache v1"
#define LIB_MAX_FOLDERS 16
#define LIB_MAX_DEPTH   8   // include-subfolders recursion limit

static std::string s_root;          // "<device>/DiiS"
static std::string s_legacy;        // old flat save dir
static LibConfig s_cfg;
static std::vector<LibGame> s_games;
static unsigned s_generation;

//---------------------------------------------------------------------------
// Small helpers
//---------------------------------------------------------------------------
static std::string join(const std::string &dir, const std::string &name)
{
	if (dir.empty()) return name;
	return dir[dir.size() - 1] == '/' ? dir + name : dir + "/" + name;
}

static bool is_dir(const std::string &p)
{
	struct stat st;
	return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static bool file_stat(const std::string &p, long long &size, long long &mtime)
{
	struct stat st;
	if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
	size = (long long)st.st_size;
	mtime = (long long)st.st_mtime;
	return true;
}

static std::string games_dir() { return join(s_root, "games"); }

const char *libCpuName(LibCpu c)
{
	switch (c) {
	case LIB_CPU_JIT:    return "JIT";
	case LIB_CPU_INTERP: return "Interpreter";
	default:             return "Default";
	}
}

const char *libRenderName(LibRender r)
{
	switch (r) {
	case LIB_RENDER_SOFTWARE:   return "Software";
	case LIB_RENDER_GXACCURATE: return "GxAccurate";
	case LIB_RENDER_GXFAST:     return "GxFast";
	default:                    return "Default";
	}
}

const char *libTv240Name(LibTv240 t)
{
	switch (t) {
	case LIB_TV240_OFF: return "Off";
	case LIB_TV240_ON:  return "On";
	default:            return "Default";
	}
}
static const char *const kTvShape[] = { "Wii setting", "4:3", "16:9" };   // TV_SHAPE_*, in config.ini too
const char *libTvShapeName(int shape) { return kTvShape[shape]; }

bool libTv240On(LibTv240 t) { return (t != LIB_TV240_DEFAULT ? t : s_cfg.tv240) == LIB_TV240_ON; }

const char *libTimingName(LibTiming t)
{
	switch (t) {
	case LIB_TIMING_EXACT:   return "Exact";
	case LIB_TIMING_RELAXED: return "Relaxed";
	default:                 return "Default";
	}
}

const char *libSkip3dName(LibSkip3d s)
{
	switch (s) {
	case LIB_SKIP3D_OFF:  return "Off";
	case LIB_SKIP3D_AUTO: return "When slow";
	default:              return "Default";
	}
}
static const char *skip3d_key(LibSkip3d s) { return s == LIB_SKIP3D_AUTO ? "Auto" : "Off"; }

const char *libHiresName(LibHires h)
{
	switch (h) {
	case LIB_HIRES_NORMAL: return "Normal";
	case LIB_HIRES_DOUBLE: return "Double";
	default:               return "Default";
	}
}
static const char *hires_key(LibHires h) { return h == LIB_HIRES_DOUBLE ? "Double" : "Normal"; }

const char *libBorderName(LibBorder b)
{
	switch (b) {
	case LIB_BORDER_NONE:   return "No outline";
	case LIB_BORDER_SILVER: return "Silver";
	case LIB_BORDER_GREY:   return "Dark grey";
	case LIB_BORDER_PURPLE: return "Purple";
	default:                return "Default";
	}
}
static const char *const kBorderKeys[] = { "", "None", "Silver", "Grey", "Purple" };   // by LibBorder

const char *libFlickerName(LibFlicker f)
{
	switch (f) {
	case LIB_FLICKER_OFF: return "Off";
	case LIB_FLICKER_ON:  return "On";
	default:              return "Default";
	}
}

const char *libCursorStyleName(LibCursorStyle s)
{
	switch (s) {
	case LIB_CURSTYLE_HAND:  return "Hand";
	case LIB_CURSTYLE_SMALL: return "Small hand";
	case LIB_CURSTYLE_DOT:   return "Dot";
	default:                 return "Default";
	}
}
static const char *const kCurStyleKeys[] = { "", "Hand", "Small", "Dot" };   // by LibCursorStyle

const char *libCursorSpeedName(LibCursorSpeed s)
{
	switch (s) {
	case LIB_CURSPEED_SLOW:   return "Slow";
	case LIB_CURSPEED_NORMAL: return "Normal";
	case LIB_CURSPEED_FAST:   return "Fast";
	default:                  return "Default";
	}
}

const char *libLanguageName(LibLanguage l)
{
	switch (l) {
	case LIB_LANGUAGE_ENGLISH:  return "English";
	case LIB_LANGUAGE_FRENCH:   return "French";
	case LIB_LANGUAGE_GERMAN:   return "German";
	case LIB_LANGUAGE_ITALIAN:  return "Italian";
	case LIB_LANGUAGE_SPANISH:  return "Spanish";
	case LIB_LANGUAGE_JAPANESE: return "Japanese";
	default:                    return "Default";
	}
}

int libLanguageCode(LibLanguage l)
{
	return l == LIB_LANGUAGE_JAPANESE ? 0 : l == LIB_LANGUAGE_DEFAULT ? 1 : (int)l;   // (English to Spanish are 1 to 5 here too)
}

// The next character of a UTF-8 string (p advances); 0xFFFD for a bad sequence.
static unsigned utf8_next(const char *&p)
{
	const unsigned char c = (unsigned char)*p++;
	int n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
	if (n < 0) return 0xFFFD;
	unsigned cp = n == 0 ? c : c & (0x3F >> n);
	for (; n; n--, p++) {
		if (((unsigned char)*p & 0xC0) != 0x80) return 0xFFFD;
		cp = (cp << 6) | (*p & 0x3F);
	}
	return cp;
}

std::string libNickname(const std::string &utf8)
{
	std::string out;
	int chars = 0;
	size_t end = 0;   // behind the last that is not a space
	for (const char *p = utf8.c_str(); *p && chars < LIB_NICKNAME_MAX;) {
		const char *from = p;
		const unsigned c = utf8_next(p);
		if (c < 0x20 || (c >= 0x7F && c < 0xA0) || (c >= 0xD800 && c < 0xE000) || c >= 0xFFFD) continue;
		if (c == ' ' && !chars) continue;
		out.append(from, p - from);
		chars++;
		if (c != ' ') end = out.size();
	}
	out.resize(end);
	return out;
}

int libNicknameUtf16(const std::string &utf8, unsigned short out[LIB_NICKNAME_MAX])
{
	const std::string s = libNickname(utf8);
	int n = 0;
	for (const char *p = s.c_str(); *p && n < LIB_NICKNAME_MAX;)
		out[n++] = (unsigned short)utf8_next(p);
	return n;
}

static LibCpu parse_cpu(const std::string &s)
{
	if (!strcasecmp(s.c_str(), "JIT")) return LIB_CPU_JIT;
	if (!strcasecmp(s.c_str(), "Interpreter")) return LIB_CPU_INTERP;
	return LIB_CPU_DEFAULT;
}

static LibRender parse_render(const std::string &s)
{
	if (!strcasecmp(s.c_str(), "Software")) return LIB_RENDER_SOFTWARE;
	if (!strcasecmp(s.c_str(), "GxAccurate")) return LIB_RENDER_GXACCURATE;
	if (!strcasecmp(s.c_str(), "GxFast")) return LIB_RENDER_GXFAST;
	return LIB_RENDER_DEFAULT;
}

static LibTv240 parse_tv240(const std::string &s)
{
	if (!strcasecmp(s.c_str(), "Off")) return LIB_TV240_OFF;
	if (!strcasecmp(s.c_str(), "On")) return LIB_TV240_ON;
	return LIB_TV240_DEFAULT;
}

static LibTiming parse_timing(const std::string &s)
{
	if (!strcasecmp(s.c_str(), "Exact")) return LIB_TIMING_EXACT;
	if (!strcasecmp(s.c_str(), "Relaxed")) return LIB_TIMING_RELAXED;
	return LIB_TIMING_DEFAULT;
}

static LibSkip3d parse_skip3d(const std::string &s)
{
	if (!strcasecmp(s.c_str(), "Off")) return LIB_SKIP3D_OFF;
	if (!strcasecmp(s.c_str(), "Auto")) return LIB_SKIP3D_AUTO;
	return LIB_SKIP3D_DEFAULT;
}

static LibHires parse_hires(const std::string &s)
{
	if (!strcasecmp(s.c_str(), "Normal")) return LIB_HIRES_NORMAL;
	if (!strcasecmp(s.c_str(), "Double")) return LIB_HIRES_DOUBLE;
	return LIB_HIRES_DEFAULT;
}

static LibBorder parse_border(const std::string &s)
{
	for (int i = LIB_BORDER_NONE; i <= LIB_BORDER_PURPLE; i++)
		if (!strcasecmp(s.c_str(), kBorderKeys[i])) return (LibBorder)i;
	return LIB_BORDER_DEFAULT;
}

static LibFlicker parse_flicker(const std::string &s)
{
	for (int i = LIB_FLICKER_OFF; i <= LIB_FLICKER_ON; i++)
		if (!strcasecmp(s.c_str(), libFlickerName((LibFlicker)i))) return (LibFlicker)i;
	return LIB_FLICKER_DEFAULT;
}

static LibCursorStyle parse_curstyle(const std::string &s)
{
	for (int i = LIB_CURSTYLE_HAND; i <= LIB_CURSTYLE_DOT; i++)
		if (!strcasecmp(s.c_str(), kCurStyleKeys[i])) return (LibCursorStyle)i;
	return LIB_CURSTYLE_DEFAULT;
}

static LibCursorSpeed parse_curspeed(const std::string &s)
{
	for (int i = LIB_CURSPEED_SLOW; i <= LIB_CURSPEED_FAST; i++)
		if (!strcasecmp(s.c_str(), libCursorSpeedName((LibCursorSpeed)i))) return (LibCursorSpeed)i;
	return LIB_CURSPEED_DEFAULT;
}

static LibLanguage parse_language(const std::string &s)
{
	for (int i = LIB_LANGUAGE_ENGLISH; i <= LIB_LANGUAGE_JAPANESE; i++)
		if (!strcasecmp(s.c_str(), libLanguageName((LibLanguage)i))) return (LibLanguage)i;
	return LIB_LANGUAGE_DEFAULT;
}

//---------------------------------------------------------------------------
// config.ini
//---------------------------------------------------------------------------
static void default_config(LibConfig &c)
{
	c.cpu = LIB_CPU_JIT;
	c.render = LIB_RENDER_GXFAST;
	c.tv240 = LIB_TV240_OFF;
	c.tvShape = 0;
	c.timing = LIB_TIMING_EXACT;
	c.skip3d = LIB_SKIP3D_OFF;
	c.hires = LIB_HIRES_NORMAL;
	c.border = LIB_BORDER_SILVER;
	c.checkUpdates = true;
	c.wifiOnline = false;
	c.wifiLocal = false;
	c.wifiDs = false;
	c.wifiListen.clear();
	c.wifiPeer.clear();
	c.wifiDns.clear();
	c.flicker = LIB_FLICKER_OFF;
	c.curStyle = LIB_CURSTYLE_HAND;
	c.curSpeed = LIB_CURSPEED_FAST;
	c.language = LIB_LANGUAGE_ENGLISH;
	c.nickname = LIB_NICKNAME_DEFAULT;
	c.listView = false;
	c.buttons = BtnMap();
	c.folders.clear();
	LibFolder f;
	f.subfolders = false;
	f.path = "sd:/ROMS/DS"; c.folders.push_back(f);
	f.path = "sd:/DS/ROMS"; c.folders.push_back(f);
}

static std::string config_path() { return join(s_root, "config.ini"); }

void libInit(const char *root, const char *legacySaves)
{
	s_root = root;
	s_legacy = legacySaves;
	s_games.clear();
	mkdir(s_root.c_str(), 0777);        // fails harmlessly when it already exists
	mkdir(games_dir().c_str(), 0777);

	default_config(s_cfg);
	LibIni ini;
	if (!ini.load(config_path().c_str())) {
		libSaveConfig();
		return;
	}
	const LibCpu cpu = parse_cpu(ini.get("cpu"));
	const LibRender render = parse_render(ini.get("render"));
	const LibTv240 tv240 = parse_tv240(ini.get("tv240"));
	const LibTiming timing = parse_timing(ini.get("timing"));
	const LibSkip3d skip3d = parse_skip3d(ini.get("skip3d"));
	const LibHires hires = parse_hires(ini.get("res3d"));
	const LibBorder border = parse_border(ini.get("border"));
	const LibFlicker flicker = parse_flicker(ini.get("flicker_filter"));
	const LibCursorStyle curStyle = parse_curstyle(ini.get("cursor_style"));
	const LibCursorSpeed curSpeed = parse_curspeed(ini.get("cursor_speed"));
	const LibLanguage language = parse_language(ini.get("language"));
	const std::string nickname = libNickname(ini.get("nickname"));
	if (cpu != LIB_CPU_DEFAULT) s_cfg.cpu = cpu;
	if (render != LIB_RENDER_DEFAULT) s_cfg.render = render;
	if (tv240 != LIB_TV240_DEFAULT) s_cfg.tv240 = tv240;
	for (int i = 0; i < 3; i++) if (!strcasecmp(ini.get("tvshape").c_str(), kTvShape[i])) s_cfg.tvShape = i;
	if (timing != LIB_TIMING_DEFAULT) s_cfg.timing = timing;
	if (skip3d != LIB_SKIP3D_DEFAULT) s_cfg.skip3d = skip3d;
	if (hires != LIB_HIRES_DEFAULT) s_cfg.hires = hires;
	if (border != LIB_BORDER_DEFAULT) s_cfg.border = border;
	if (!strcasecmp(ini.get("checkupdates").c_str(), "off")) s_cfg.checkUpdates = false;
	s_cfg.wifiOnline = !strcasecmp(ini.get("wifi").c_str(), "online");
	s_cfg.wifiLocal = !strcasecmp(ini.get("wifi").c_str(), "local");
	s_cfg.wifiDs = !strcasecmp(ini.get("wifi").c_str(), "ds");
	s_cfg.wifiListen = ini.get("wifi_listen");
	s_cfg.wifiPeer = ini.get("wifi_peer");
	s_cfg.wifiDns = ini.get("wifi_dns");
	if (flicker != LIB_FLICKER_DEFAULT) s_cfg.flicker = flicker;
	if (curStyle != LIB_CURSTYLE_DEFAULT) s_cfg.curStyle = curStyle;
	if (curSpeed != LIB_CURSPEED_DEFAULT) s_cfg.curSpeed = curSpeed;
	if (language != LIB_LANGUAGE_DEFAULT) s_cfg.language = language;
	if (!nickname.empty()) s_cfg.nickname = nickname;
	s_cfg.listView = !strcasecmp(ini.get("view").c_str(), "List");
	for (int k = 0; k < BK_N; k++) btnFromIni(s_cfg.buttons, (BtnKind)k, ini.get(btnIniKey((BtnKind)k)));
	std::vector<LibFolder> folders;
	bool anyFolderKey = false;
	for (int i = 1; i <= LIB_MAX_FOLDERS; i++) {
		char k[32];
		snprintf(k, sizeof(k), "folder%d", i);
		const std::string *p = ini.find(k);
		if (!p) continue;
		anyFolderKey = true;
		if (p->empty()) continue;
		LibFolder f;
		f.path = *p;
		snprintf(k, sizeof(k), "folder%d_subfolders", i);
		f.subfolders = atoi(ini.get(k, "0").c_str()) != 0;
		folders.push_back(f);
	}
	if (anyFolderKey) s_cfg.folders = folders;
}

const std::string &libRoot() { return s_root; }
LibConfig &libConfig() { return s_cfg; }

bool libSaveConfig()
{
	LibIni ini;
	ini.set("cpu", libCpuName(s_cfg.cpu));
	ini.set("render", libRenderName(s_cfg.render));
	ini.set("tv240", libTv240Name(s_cfg.tv240));
	ini.set("tvshape", kTvShape[s_cfg.tvShape]);
	ini.set("timing", libTimingName(s_cfg.timing));
	ini.set("skip3d", skip3d_key(s_cfg.skip3d));
	ini.set("res3d", hires_key(s_cfg.hires));
	ini.set("wifi", s_cfg.wifiOnline ? "online" : s_cfg.wifiLocal ? "local" : s_cfg.wifiDs ? "ds" : "off");
	if (!s_cfg.wifiListen.empty()) ini.set("wifi_listen", s_cfg.wifiListen);
	if (!s_cfg.wifiPeer.empty()) ini.set("wifi_peer", s_cfg.wifiPeer);
	if (!s_cfg.wifiDns.empty()) ini.set("wifi_dns", s_cfg.wifiDns);
	ini.set("border", kBorderKeys[s_cfg.border]);
	ini.set("checkupdates", s_cfg.checkUpdates ? "On" : "Off");
	ini.set("flicker_filter", libFlickerName(s_cfg.flicker));
	ini.set("cursor_style", kCurStyleKeys[s_cfg.curStyle]);
	ini.set("cursor_speed", libCursorSpeedName(s_cfg.curSpeed));
	ini.set("language", libLanguageName(s_cfg.language));
	ini.set("nickname", s_cfg.nickname);
	ini.set("view", s_cfg.listView ? "List" : "Icons");
	for (int k = 0; k < BK_N; k++)
		if (!s_cfg.buttons.isDefault((BtnKind)k)) ini.set(btnIniKey((BtnKind)k), btnToIni(s_cfg.buttons, (BtnKind)k));
	for (size_t i = 0; i < s_cfg.folders.size() && i < LIB_MAX_FOLDERS; i++) {
		char k[32];
		snprintf(k, sizeof(k), "folder%d", (int)i + 1);
		ini.set(k, s_cfg.folders[i].path);
		snprintf(k, sizeof(k), "folder%d_subfolders", (int)i + 1);
		ini.set(k, s_cfg.folders[i].subfolders ? "1" : "0");
	}
	return ini.save(config_path().c_str(), "DiiS settings (cpu: JIT|Interpreter, render: Software|GxAccurate|GxFast, tv240: Off|On, tvshape: Wii setting|4:3|16:9, timing: Exact|Relaxed, skip3d: Off|Auto, res3d: Normal|Double, border: None|Silver|Grey|Purple, flicker_filter: Off|On, cursor_style: Hand|Small|Dot, cursor_speed: Slow|Normal|Fast, language: English|French|German|Italian|Spanish|Japanese, nickname: up to 10 characters, view: Icons|List)");
}

//---------------------------------------------------------------------------
// Game folders
//---------------------------------------------------------------------------
static bool id_matches(const char *name, const std::string &id)
{
	const size_t n = id.size();
	return !strncmp(name, id.c_str(), n) && (name[n] == 0 || name[n] == ' ');
}

// id -> folder name for everything under games/.
static void list_game_dirs(std::map<std::string, std::string> &out)
{
	out.clear();
	DIR *d = opendir(games_dir().c_str());
	if (!d) return;
	while (struct dirent *e = readdir(d)) {
		if (e->d_name[0] == '.') continue;
		const char *sp = strchr(e->d_name, ' ');
		const std::string id = sp ? std::string(e->d_name, sp - e->d_name) : std::string(e->d_name);
		if (!out.count(id)) out[id] = e->d_name;
	}
	closedir(d);
}

std::string libFindGameDir(const std::string &id) { return libFindGameDir(id, games_dir()); }

std::string libFindGameDir(const std::string &id, const std::string &games)
{
	DIR *d = opendir(games.c_str());
	if (!d) return std::string();
	std::string found;
	while (struct dirent *e = readdir(d)) {
		if (id_matches(e->d_name, id)) { found = join(games, e->d_name) + "/"; break; }
	}
	closedir(d);
	return found;
}

std::string libEnsureGameDir(const LibRomInfo &info)
{
	std::string dir = libFindGameDir(info.id);
	if (!dir.empty()) return dir;
	mkdir(s_root.c_str(), 0777);
	mkdir(games_dir().c_str(), 0777);
	const std::string p = join(games_dir(), libFolderName(info));
	if (mkdir(p.c_str(), 0777) != 0 && !is_dir(p)) return std::string();
	return p + "/";
}

// A number of 32 bits, digits only; anything else: 0.
static uint32_t parse_bits(const std::string &v)
{
	if (v.empty() || v.size() > 10 || v.find_first_not_of("0123456789") != std::string::npos) return 0;
	const unsigned long long n = strtoull(v.c_str(), 0, 10);
	return n > 0xFFFFFFFFull ? 0 : (uint32_t)n;
}

static bool load_settings(const std::string &dir, LibGameSettings &out, bool repair)
{
	out = LibGameSettings();
	LibIni ini;
	if (!ini.load(join(dir, "game.ini").c_str(), repair)) return false;
	out.cpu = parse_cpu(ini.get("cpu"));
	out.render = parse_render(ini.get("render"));
	out.tv240 = parse_tv240(ini.get("tv240"));
	out.timing = parse_timing(ini.get("timing"));
	out.skip3d = parse_skip3d(ini.get("skip3d"));
	out.hires = parse_hires(ini.get("res3d"));
	out.border = parse_border(ini.get("border"));
	out.flicker = parse_flicker(ini.get("flicker_filter"));
	out.curStyle = parse_curstyle(ini.get("cursor_style"));
	out.curSpeed = parse_curspeed(ini.get("cursor_speed"));
	out.language = parse_language(ini.get("language"));
	out.layout240 = atoi(ini.get("layout240", "0").c_str());
	out.layout = atoi(ini.get("layout", "0").c_str());
	out.layoutsOff = parse_bits(ini.get("layouts_off"));
	out.frameskip = atoi(ini.get("frameskip", "0").c_str());
	out.fps = strcasecmp(ini.get("fps").c_str(), "Off") != 0;
	out.cursor = strcasecmp(ini.get("cursor").c_str(), "Off") != 0;
	out.slot2 = ini.get("slot2");
	out.oldVersion = ini.get("old_version");
	for (int k = 0; k < BK_N; k++)
		if (const std::string *v = ini.find(btnIniKey((BtnKind)k)))
			out.ownButtons[k] = btnFromIni(out.buttons, (BtnKind)k, *v) && !v->empty();   // (broken: as if it was not there)
	if (out.layout < 0) out.layout = 0;
	if (out.layout240 < 0) out.layout240 = 0;
	if (out.frameskip < 0) out.frameskip = 0;
	return true;
}
bool libLoadGameSettings(const std::string &dir, LibGameSettings &out) { return load_settings(dir, out, true); }

bool libSaveGameSettings(const std::string &dir, const LibRomInfo &info, const char *romPath, const LibGameSettings &s)
{
	LibIni ini;
	ini.set("id", info.id);
	ini.set("rom", romPath ? romPath : "");
	if (s.cpu != LIB_CPU_DEFAULT) ini.set("cpu", libCpuName(s.cpu));
	if (s.render != LIB_RENDER_DEFAULT) ini.set("render", libRenderName(s.render));
	if (s.tv240 != LIB_TV240_DEFAULT) ini.set("tv240", libTv240Name(s.tv240));
	if (s.timing != LIB_TIMING_DEFAULT) ini.set("timing", libTimingName(s.timing));
	if (s.skip3d != LIB_SKIP3D_DEFAULT) ini.set("skip3d", skip3d_key(s.skip3d));
	if (s.hires != LIB_HIRES_DEFAULT) ini.set("res3d", hires_key(s.hires));
	if (s.border != LIB_BORDER_DEFAULT) ini.set("border", kBorderKeys[s.border]);
	if (s.flicker != LIB_FLICKER_DEFAULT) ini.set("flicker_filter", libFlickerName(s.flicker));
	if (s.curStyle != LIB_CURSTYLE_DEFAULT) ini.set("cursor_style", kCurStyleKeys[s.curStyle]);
	if (s.curSpeed != LIB_CURSPEED_DEFAULT) ini.set("cursor_speed", libCursorSpeedName(s.curSpeed));
	if (s.language != LIB_LANGUAGE_DEFAULT) ini.set("language", libLanguageName(s.language));
	char num[16];
	if (s.layout240) { snprintf(num, sizeof(num), "%d", s.layout240); ini.set("layout240", num); }
	if (s.layout) { snprintf(num, sizeof(num), "%d", s.layout); ini.set("layout", num); }
	if (s.layoutsOff) { snprintf(num, sizeof(num), "%lu", (unsigned long)s.layoutsOff); ini.set("layouts_off", num); }
	if (s.frameskip) { snprintf(num, sizeof(num), "%d", s.frameskip); ini.set("frameskip", num); }
	if (!s.fps) ini.set("fps", "Off");
	if (!s.cursor) ini.set("cursor", "Off");
	if (!s.slot2.empty()) ini.set("slot2", s.slot2);
	if (!s.oldVersion.empty()) ini.set("old_version", s.oldVersion);
	for (int k = 0; k < BK_N; k++)
		if (s.ownButtons[k]) ini.set(btnIniKey((BtnKind)k), btnToIni(s.buttons, (BtnKind)k));
	return ini.save(join(dir, "game.ini").c_str(), "DiiS per-game settings (cpu/render/tv240/timing/skip3d/res3d/border/flicker_filter/cursor_style/cursor_speed/language only when not the global default)");
}

static void set_dir(const std::string &id, const std::string &dir)
{
	for (size_t i = 0; i < s_games.size(); i++)
		if (s_games[i].info.id == id) s_games[i].dir = dir;
}

bool libSaveGameOverrides(const LibGame &g, const LibGameSettings &s)
{
	std::string dir = g.dir;
	if (dir.empty()) {
		dir = libEnsureGameDir(g.info);
		if (dir.empty()) return false;
		set_dir(g.info.id, dir);
	}
	return libSaveGameSettings(dir, g.info, g.path.c_str(), s);
}

BtnMap libButtons(const LibGameSettings &g)
{
	BtnMap m = s_cfg.buttons;
	for (int k = 0; k < BK_N; k++)
		if (g.ownButtons[k]) m.copy((BtnKind)k, g.buttons);
	return m;
}

// GBA user overrides from the game folder: banner.ini lines, 32x32 icon.png.
static void apply_user_files(LibGame &g)
{
	if (g.dir.empty() || !g.info.isGba) return;
	LibIni ini;
	if (ini.load(join(g.dir, "banner.ini").c_str())) {
		int n = 0;
		std::string l[LIB_TITLE_LINES];
		for (int i = 0; i < LIB_TITLE_LINES; i++) {
			char k[8];
			snprintf(k, sizeof(k), "line%d", i + 1);
			if (const std::string *v = ini.find(k)) { l[i] = *v; n = i + 1; }
		}
		if (n) {
			for (int i = 0; i < LIB_TITLE_LINES; i++) g.info.lines[i] = l[i];
			g.info.nlines = n;
		}
	}
	std::vector<uint8_t> rgba;
	int w, h;
	if (libPngLoad(join(g.dir, "icon.png").c_str(), rgba, w, h) && w == LIB_ICON_W && h == LIB_ICON_H) {
		libRgbaToRgb5a3(rgba.data(), w, h, g.icon);
		g.hasIcon = true;
	}
}

//---------------------------------------------------------------------------
// Scan + library.cache
//
// One line per ROM, tab-separated:
//   path size mtime D|G id nlines line1 line2 line3 icon
// lines escape \ tab CR LF as \\ \t \r \n; icon is the 544-byte DS banner
// icon+palette in hex, or "-".
//---------------------------------------------------------------------------
static std::string cache_path() { return join(s_root, "library.cache"); }

static std::string esc(const std::string &s)
{
	std::string o;
	for (size_t i = 0; i < s.size(); i++) {
		switch (s[i]) {
		case '\\': o += "\\\\"; break;
		case '\t': o += "\\t"; break;
		case '\r': o += "\\r"; break;
		case '\n': o += "\\n"; break;
		default:   o += s[i];
		}
	}
	return o;
}

static std::string unesc(const std::string &s)
{
	std::string o;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] != '\\' || i + 1 == s.size()) { o += s[i]; continue; }
		const char c = s[++i];
		o += c == 't' ? '\t' : c == 'r' ? '\r' : c == 'n' ? '\n' : c;
	}
	return o;
}

static void split_tabs(const std::string &l, std::vector<std::string> &f)
{
	f.clear();
	size_t a = 0;
	for (;;) {
		const size_t b = l.find('\t', a);
		f.push_back(l.substr(a, b == std::string::npos ? std::string::npos : b - a));
		if (b == std::string::npos) break;
		a = b + 1;
	}
}

static void load_cache(std::map<std::string, LibGame> &out)
{
	out.clear();
	FILE *f = fopen(cache_path().c_str(), "rb");
	if (!f) return;
	std::string line;
	std::vector<std::string> fld;
	bool first = true;
	char buf[2048];
	while (fgets(buf, sizeof(buf), f)) {
		line += buf;
		if (line.empty() || line[line.size() - 1] != '\n') continue;   // long line: keep reading
		line.erase(line.size() - 1);
		if (!line.empty() && line[line.size() - 1] == '\r') line.erase(line.size() - 1);
		if (first) { first = false; if (line != LIB_CACHE_MAGIC) break; line.clear(); continue; }
		split_tabs(line, fld);
		line.clear();
		if (fld.size() != 10) continue;
		LibGame g;
		g.path = unesc(fld[0]);
		g.size = atoll(fld[1].c_str());
		g.mtime = atoll(fld[2].c_str());
		g.info.isGba = fld[3] == "G";
		g.info.id = fld[4];
		g.info.nlines = atoi(fld[5].c_str());
		if (g.info.nlines < 0 || g.info.nlines > LIB_TITLE_LINES) continue;
		for (int i = 0; i < LIB_TITLE_LINES; i++) g.info.lines[i] = unesc(fld[6 + i]);
		g.info.hasIcon = fld[9].size() == LIB_ICON_RAW_SIZE * 2;
		memset(g.info.iconRaw, 0, sizeof(g.info.iconRaw));
		if (g.info.hasIcon)
			for (int i = 0; i < LIB_ICON_RAW_SIZE; i++)
				g.info.iconRaw[i] = (uint8_t)strtoul(fld[9].substr(i * 2, 2).c_str(), 0, 16);
		out[g.path] = g;
	}
	fclose(f);
}

static bool save_cache(const std::vector<LibGame> &games)
{
	const std::string tmp = cache_path() + ".tmp";
	FILE *f = fopen(tmp.c_str(), "wb");
	if (!f) return false;
	fprintf(f, "%s\n", LIB_CACHE_MAGIC);
	for (size_t i = 0; i < games.size(); i++) {
		const LibGame &g = games[i];
		fprintf(f, "%s\t%lld\t%lld\t%c\t%s\t%d", esc(g.path).c_str(), g.size, g.mtime,
		        g.info.isGba ? 'G' : 'D', g.info.id.c_str(), g.info.nlines);
		for (int l = 0; l < LIB_TITLE_LINES; l++) fprintf(f, "\t%s", esc(g.info.lines[l]).c_str());
		fputc('\t', f);
		if (g.info.hasIcon) for (int b = 0; b < LIB_ICON_RAW_SIZE; b++) fprintf(f, "%02X", g.info.iconRaw[b]);
		else fputc('-', f);
		fputc('\n', f);
	}
	if (fclose(f) != 0) { remove(tmp.c_str()); return false; }
	remove(cache_path().c_str());
	return rename(tmp.c_str(), cache_path().c_str()) == 0;
}

static void scan_dir(const std::string &dir, bool recurse, int depth, std::vector<std::string> &out)
{
	DIR *d = opendir(dir.c_str());
	if (!d) return;
	std::vector<std::string> subs;
	while (struct dirent *e = readdir(d)) {
		if (e->d_name[0] == '.') continue;
		const std::string p = join(dir, e->d_name);
		if (libIsRomName(e->d_name)) out.push_back(p);
		else if (recurse && depth < LIB_MAX_DEPTH && is_dir(p)) subs.push_back(p);
	}
	closedir(d);
	for (size_t i = 0; i < subs.size(); i++) scan_dir(subs[i], recurse, depth + 1, out);
}

static bool game_less(const LibGame &a, const LibGame &b)
{
	const int c = strcasecmp(a.info.lines[0].c_str(), b.info.lines[0].c_str());
	return c ? c < 0 : a.path < b.path;
}

const std::vector<LibGame> &libScan(bool force)
{
	std::map<std::string, LibGame> cache;
	if (!force) load_cache(cache);

	std::vector<std::string> files;
	for (size_t i = 0; i < s_cfg.folders.size(); i++)
		scan_dir(s_cfg.folders[i].path, s_cfg.folders[i].subfolders, 0, files);
	std::sort(files.begin(), files.end());
	files.erase(std::unique(files.begin(), files.end()), files.end());

	std::map<std::string, std::string> dirs;
	list_game_dirs(dirs);

	s_games.clear();
	std::vector<LibGame> raw;   // what the ROMs say, for the cache (no banner.ini/icon.png)
	bool dirty = force || cache.size() != files.size();
	for (size_t i = 0; i < files.size(); i++) {
		LibGame g;
		if (!file_stat(files[i], g.size, g.mtime)) continue;
		std::map<std::string, LibGame>::iterator c = cache.find(files[i]);
		if (c != cache.end() && c->second.size == g.size && c->second.mtime == g.mtime) {
			g.info = c->second.info;
		} else {
			if (!libProbeRom(files[i].c_str(), g.info)) continue;
			dirty = true;
		}
		g.path = files[i];
		std::map<std::string, std::string>::iterator dn = dirs.find(g.info.id);
		g.dir = dn != dirs.end() ? join(games_dir(), dn->second) + "/" : std::string();
		g.hasIcon = g.info.hasIcon;
		if (g.hasIcon) libDecodeDsIcon(g.info.iconRaw, g.icon);
		else memset(g.icon, 0, sizeof(g.icon));
		raw.push_back(g);
		apply_user_files(g);
		s_games.push_back(g);
	}
	if (dirty) save_cache(raw);
	std::sort(s_games.begin(), s_games.end(), game_less);
	s_generation++;
	return s_games;
}

unsigned libGeneration() { return s_generation; }
const std::vector<LibGame> &libGames() { return s_games; }

//---------------------------------------------------------------------------
// Migration of old saves
//---------------------------------------------------------------------------

// Copy src -> dst (empty or complete, whatever happens), check the size, then delete src.
static bool move_file(const std::string &src, const std::string &dst, long long srcSize)
{
	long long dsz, dmt;
	if (!sfCopy(src.c_str(), dst.c_str()) || !file_stat(dst, dsz, dmt) || dsz != srcSize) { sfRemove(dst.c_str()); return false; }
	return sfRemove(src.c_str());
}

int libMigrate(const LibRomInfo &info, const char *romPath, const std::string &dir, std::vector<std::string> &msgs)
{
	if (dir.empty() || s_legacy.empty()) return 0;
	const std::string stem = join(s_legacy, libBaseName(romPath));
	std::vector<std::pair<std::string, std::string> > pairs;
	pairs.push_back(std::make_pair(stem + (info.isGba ? ".sav" : ".dsv"), std::string(info.isGba ? "save.sav" : "save.dsv")));
	for (int i = 0; i < 10; i++) {
		char ext[8], name[16];
		snprintf(ext, sizeof(ext), ".ds%d", i);
		snprintf(name, sizeof(name), "state%d.ds%d", i, i);
		pairs.push_back(std::make_pair(stem + ext, std::string(name)));
	}
	int moved = 0;
	for (size_t i = 0; i < pairs.size(); i++) {
		const std::string &src = pairs[i].first;
		const std::string dst = join(dir, pairs[i].second);
		long long sz, mt;
		if (!file_stat(src, sz, mt)) continue;
		if ((file_stat(dst, sz, mt) && sz) || is_dir(dst)) {
			msgs.push_back("Kept " + src + ": " + pairs[i].second + " already exists in the game folder");
			continue;
		}
		file_stat(src, sz, mt);
		if (move_file(src, dst, sz)) {
			msgs.push_back("Moved " + src + " -> " + pairs[i].second);
			moved++;
		} else {
			msgs.push_back("Could not move " + src + " (left in place)");
		}
	}
	return moved;
}

//---------------------------------------------------------------------------
// A new version of a game (libPrepareLaunch() in library.h). The old folder is only read, and every file copied is
// empty or complete after a power cut. game.ini comes after the cheats and says that the settings are all there;
// old_version= in it comes after the save and says that the first start is over.
//---------------------------------------------------------------------------
struct OldVersion {
	std::string dir, id;
	bool save, states;
	long long used;      // its newest file
};

static bool has_data(const std::string &p)
{
	long long sz, mt;
	return file_stat(p, sz, mt) && sz;
}

// A game reads the first that is there (gba_backup.cpp).
static const char *const kSavesDs[] = { "save.dsv", 0 }, *const kSavesGba[] = { "save.eeprom.sav", "save.sav", 0 };

// What a game's folder holds: a save, savestates, and when it was used last.
static void look_into(const std::string &dir, bool gba, OldVersion &o)
{
	o.dir = dir;
	o.save = o.states = false;
	o.used = 0;
	DIR *d = opendir(dir.c_str());
	if (!d) return;
	while (struct dirent *e = readdir(d)) {
		long long sz, mt;
		if (e->d_name[0] == '.' || !file_stat(join(dir, e->d_name), sz, mt)) continue;
		o.used = std::max(o.used, mt);
		if (sz && !strncasecmp(e->d_name, "state", 5) && strstr(e->d_name, ".ds")) o.states = true;
	}
	closedir(d);
	for (const char *const *n = gba ? kSavesGba : kSavesDs; *n; n++)
		if (has_data(join(dir, *n)) || has_data(join(dir, *n) + ".bak")) o.save = true;
}

static bool find_old_version(const LibRomInfo &info, const char *romPath, OldVersion &out)
{
	const std::string &id = info.id;
	for (int i = 0; i < 4; i++)   // homebrew has no game code of its own ("####"): nothing says that it is the same program
		if (i >= (int)id.size() || !isalnum((unsigned char)id[i])) return false;
	DIR *d = opendir(games_dir().c_str());
	if (!d) return false;
	bool found = false;
	while (struct dirent *e = readdir(d)) {
		const std::string name = e->d_name, old = name.substr(0, name.find(' '));
		// (a GBA id is shorter than a DS one)
		if (old == id || old.size() != id.size() || old.compare(0, 5, id, 0, 5)) continue;
		const std::string dir = join(games_dir(), name) + "/";
		LibIni ini;
		if (!ini.load((dir + "game.ini").c_str(), false) || strcasecmp(ini.get("rom").c_str(), romPath)) continue;
		OldVersion o;
		look_into(dir, info.isGba, o);
		o.id = old;
		if (found && (o.save != out.save ? !o.save : o.used <= out.used)) continue;
		out = o;
		found = true;
	}
	closedir(d);
	return found;
}

// For a folder without a game.ini.
static bool take_settings(const OldVersion &old, const LibRomInfo &info, const char *romPath, const std::string &dir)
{
	static const char *const kFiles[] = { "cheats.txt", "cheats_on.txt", "banner.ini", "icon.png" };
	for (size_t i = 0; i < sizeof(kFiles) / sizeof(kFiles[0]); i++) {
		const std::string from = join(old.dir, kFiles[i]), to = join(dir, kFiles[i]);
		if (has_data(to)) continue;
		if (has_data(from)) sfCopy(from.c_str(), to.c_str());
		else if (has_data(from + ".tmp")) sfCopy((from + ".tmp").c_str(), to.c_str());
	}
	LibGameSettings s;
	load_settings(old.dir, s, false);
	s.oldVersion.clear();
	return libSaveGameSettings(dir, info, romPath, s);
}

static bool take_save(const OldVersion &old, bool gba, const std::string &dir)
{
	for (const char *const *n = gba ? kSavesGba : kSavesDs; *n; n++)
		if (has_data(join(old.dir, *n)) || has_data(join(old.dir, *n) + ".bak"))
			return SafeSave::copyTo(join(old.dir, *n).c_str(), join(dir, *n).c_str());
	return false;
}

static std::string s_took;   // the game whose page did that: the message at its start says so

void libTakeOldSettings(const LibGame &g)
{
	const std::string have = g.dir.empty() ? libFindGameDir(g.info.id) : g.dir;
	OldVersion old;
	if (!have.empty() && (has_data(have + "game.ini") || has_data(have + "game.ini.tmp"))) return;
	if (!find_old_version(g.info, g.path.c_str(), old)) return;
	const std::string dir = libEnsureGameDir(g.info);
	if (dir.empty()) return;
	if (take_settings(old, g.info, g.path.c_str(), dir)) s_took = g.info.id;
	set_dir(g.info.id, dir);
}

//---------------------------------------------------------------------------
// Launch
//---------------------------------------------------------------------------
bool libPrepareLaunch(const char *romPath, LibLaunch &out)
{
	out.dir.clear();
	out.messages.clear();
	out.game = LibGameSettings();
	out.cpu = s_cfg.cpu;
	out.render = s_cfg.render;
	out.tv240 = s_cfg.tv240;
	out.timing = s_cfg.timing;
	out.skip3d = s_cfg.skip3d;
	out.hires = s_cfg.hires;
	out.border = s_cfg.border;
	out.flicker = s_cfg.flicker;
	out.curStyle = s_cfg.curStyle;
	out.curSpeed = s_cfg.curSpeed;
	out.language = s_cfg.language;
	if (!libProbeRom(romPath, out.info)) return false;
	out.dir = libEnsureGameDir(out.info);
	if (out.dir.empty()) {
		out.messages.push_back("DiiS couldn't make a folder for this game.\nSettings and saves may not be kept.\nCheck the card.");
		return false;
	}
	LibIni ini;
	bool had = ini.load(join(out.dir, "game.ini").c_str());
	const bool first = ini.get("old_version").empty();
	OldVersion old;
	const bool newer = first && find_old_version(out.info, romPath, old);
	const bool settings = newer && (had ? s_took == out.info.id : take_settings(old, out.info, romPath, out.dir));
	s_took.clear();
	if (settings) had = ini.load(join(out.dir, "game.ini").c_str());
	libLoadGameSettings(out.dir, out.game);
	if (!had || ini.get("rom") != romPath || ini.get("id") != out.info.id)
		libSaveGameSettings(out.dir, out.info, romPath, out.game);
	libMigrate(out.info, romPath, out.dir, out.messages);
	if (first) {
		OldVersion now;
		look_into(out.dir, out.info.isGba, now);
		const bool want = newer && old.save && !now.save && !now.states;
		const bool save = want && take_save(old, out.info.isGba, out.dir);
		if (want && !save)
			out.messages.push_back("This new version of the game starts without\nyour save: it couldn't be copied.\nThe old one is unchanged (" + old.id + ").");
		else if (save || settings)
			out.messages.push_back(std::string("New version of this game: ") + (!save ? "settings" : settings ? "save and settings" : "save") +
			                       " copied from the old one." + (old.states ? " Save states stay with the old version." : ""));
		if (!want || save) {
			out.game.oldVersion = save || settings ? old.id : "None";
			libSaveGameSettings(out.dir, out.info, romPath, out.game);
		}
	}
	if (out.game.cpu != LIB_CPU_DEFAULT) out.cpu = out.game.cpu;
	if (out.game.render != LIB_RENDER_DEFAULT) out.render = out.game.render;
	if (out.game.tv240 != LIB_TV240_DEFAULT) out.tv240 = out.game.tv240;
	if (out.game.timing != LIB_TIMING_DEFAULT) out.timing = out.game.timing;
	if (out.game.skip3d != LIB_SKIP3D_DEFAULT) out.skip3d = out.game.skip3d;
	if (out.game.hires != LIB_HIRES_DEFAULT) out.hires = out.game.hires;
	if (out.game.border != LIB_BORDER_DEFAULT) out.border = out.game.border;
	if (out.game.flicker != LIB_FLICKER_DEFAULT) out.flicker = out.game.flicker;
	if (out.game.curStyle != LIB_CURSTYLE_DEFAULT) out.curStyle = out.game.curStyle;
	if (out.game.curSpeed != LIB_CURSPEED_DEFAULT) out.curSpeed = out.game.curSpeed;
	if (out.game.language != LIB_LANGUAGE_DEFAULT) out.language = out.game.language;
	return true;
}
