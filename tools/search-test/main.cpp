// Host test of the library search (source/library/lib_search.h): tools/search-test/build.sh
#include <stdio.h>
#include "../../source/library/lib_search.h"

static int checks, failed;
#define CHECK(cond) do { checks++; if (!(cond)) { failed++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)

int main()
{
	const char *mario = "Super Mario 64 DS Nintendo ASMP Super Mario 64 DS (USA)";
	CHECK(libSearchMatch(mario, ""));            // nothing typed shows everything
	CHECK(libSearchMatch(mario, "   "));         // so do spaces
	CHECK(libSearchMatch(mario, "mario"));
	CHECK(libSearchMatch(mario, "MARIO"));       // case never matters
	CHECK(libSearchMatch(mario, "ario 64"));     // parts of words
	CHECK(libSearchMatch(mario, "64 mario"));    // in any order
	CHECK(libSearchMatch(mario, "  ds   super "));
	CHECK(libSearchMatch(mario, "asmp"));        // the game id
	CHECK(!libSearchMatch(mario, "zelda"));
	CHECK(!libSearchMatch(mario, "mario zelda")); // every word has to be there
	CHECK(!libSearchMatch(mario, "marioo"));     // one letter too many at the end of the text
	CHECK(!libSearchMatch("", "a"));
	CHECK(libSearchMatch("", ""));
	CHECK(libSearchMatch("abc", "c"));           // the last character
	CHECK(libSearchMatch("abc", "abc"));
	CHECK(!libSearchMatch("abc", "abcd"));
	// UTF-8 is compared byte by byte: the same text matches, a different one does not
	CHECK(libSearchMatch("\xE3\x83\x9D\xE3\x82\xB1\xE3\x83\xA2\xE3\x83\xB3 Pokemon", "\xE3\x83\x9D\xE3\x82\xB1"));
	CHECK(!libSearchMatch("\xE3\x83\x9D\xE3\x82\xB1", "\xE3\x83\x9D\xE3\x82\xB2"));
	CHECK(libSearchMatch("Pok\xC3\xA9mon", "pok\xC3\xA9"));   // 'é' is not folded: it matches as typed
	CHECK(!libSearchMatch("Pok\xC3\xA9mon", "pokemon"));
	printf("%d checks, %d failed\n", checks, failed);
	return failed != 0;
}
