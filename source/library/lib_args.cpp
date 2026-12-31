/****************************************************************************
 * DiiS - lib_args.cpp
 *
 * See lib_args.h.
 ***************************************************************************/
#include "lib_args.h"
#include "lib_rom.h"

#include <ctype.h>
#include <string.h>
#include <strings.h>

// The length of "sd:" and the like, 0 when `p` names no device.
static size_t device_len(const std::string &p)
{
	const size_t c = p.find(':');
	if (c == std::string::npos || c < 2) return 0;
	for (size_t i = 0; i < c; i++)
		if (!isalnum((unsigned char)p[i])) return 0;
	return c + 1;
}

std::string libArgPath(const char *p)
{
	std::string s;
	for (; p && *p; p++) {
		const char c = *p == '\\' ? '/' : *p;
		if (c == '/' && !s.empty() && s[s.size() - 1] == '/') continue;
		s += c;
	}
	const size_t n = device_len(s);
	if (!n) return s;
	std::string dev = s.substr(0, n - 1), rest = s.substr(n);
	for (size_t i = 0; i < dev.size(); i++) dev[i] = (char)tolower((unsigned char)dev[i]);
	if (dev.size() == 4 && !dev.compare(0, 3, "usb") && isdigit((unsigned char)dev[3])) dev = "usb";
	if (rest.empty() || rest[0] != '/') rest = "/" + rest;
	return dev + ":" + rest;
}

static bool names_game(const std::string &p)
{
	if (libIsRomName(p.c_str())) return true;
	const size_t dot = p.rfind('.');
	return dot != std::string::npos && (!strcasecmp(p.c_str() + dot, ".zip") || !strcasecmp(p.c_str() + dot, ".7z"));
}

std::string libArgGame(int argc, const char *const *argv)
{
	std::string before;
	for (int i = 1; argv && i < argc; i++) {
		const std::string a = libArgPath(argv[i]);
		if (names_game(a)) {
			if (device_len(a) || !device_len(before)) return a;
			return before + (before[before.size() - 1] == '/' ? "" : "/") + (a[0] == '/' ? a.substr(1) : a);
		}
		before = a;
	}
	return std::string();
}
