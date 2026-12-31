// The library's search: what a typed query matches. No dependencies, so tools/search-test builds it on the host.
#ifndef DIIS_LIB_SEARCH_H
#define DIIS_LIB_SEARCH_H

#include <string.h>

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
