// The library's search: what a typed query matches. No dependencies, so tools/search-test builds it on the host.
#ifndef DIIS_LIB_SEARCH_H
#define DIIS_LIB_SEARCH_H

#include <string.h>
#include <string>

// UTF-8 as a search compares it, so that what the keyboard types finds what the menu shows: the accented letters
// of Latin-1 become their plain ones ("pokemon" finds "Pok\xC3\xA9mon") and full-width ASCII becomes ASCII.
static inline std::string libSearchFold(const char *s)
{
	// U+00C0..U+00FF; '*': no plain letter
	static const char plain[] = "aaaaaa*ceeeeiiii*nooooo*ouuuuy**aaaaaa*ceeeeiiii*nooooo*ouuuuy*y";
	std::string out;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (p[0] == 0xC3 && p[1] >= 0x80 && p[1] <= 0xBF && plain[p[1] - 0x80] != '*')
			out += plain[*++p - 0x80];
		else if (p[0] == 0xEF && p[1] == 0xBC && p[2] >= 0x81 && p[2] <= 0xBF) {   // U+FF01..U+FF3F
			out += (char)(p[2] - 0x60);
			p += 2;
		} else if (p[0] == 0xEF && p[1] == 0xBD && p[2] >= 0x80 && p[2] <= 0x9E) {   // U+FF40..U+FF5E
			out += (char)(p[2] - 0x20);
			p += 2;
		} else
			out += (char)*p;
	}
	return out;
}

// true when every word of `query` (split at spaces) occurs in `text`. ASCII letters match in either case;
// other bytes (UTF-8) must match exactly. An empty query, or one of only spaces, matches everything.
static inline bool libSearchMatch(const char *text, const char *query)
{
	for (const char *w = query; *w;) {
		while (*w == ' ') w++;
		if (!*w) break;
		size_t n = 0;
		while (w[n] && w[n] != ' ') n++;
		bool found = false;
		for (const char *t = text; !found && *t; t++) {
			size_t i = 0;
			for (; i < n && t[i]; i++) {
				char a = t[i], b = w[i];
				if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
				if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
				if (a != b) break;
			}
			found = i == n;
		}
		if (!found) return false;
		w += n;
	}
	return true;
}

#endif
