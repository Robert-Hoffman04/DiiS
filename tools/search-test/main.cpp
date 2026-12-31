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
	// folded, as the library compares (both sides)
	CHECK(libSearchFold("Pok\xC3\xA9mon \xC3\x89" "dition") == "Pokemon edition");
	CHECK(libSearchFold("\xC3\x9F \xC3\x97") == "\xC3\x9F \xC3\x97");   // no plain letter: kept
	CHECK(libSearchFold("\xEF\xBC\xAD\xEF\xBD\x81\xEF\xBC\x96") == "Ma6");   // full-width
	CHECK(libSearchFold("\xE3\x83\x9D \xE2\x80\xA6") == "\xE3\x83\x9D \xE2\x80\xA6");
	CHECK(libSearchFold("cut\xC3") == "cut\xC3");
	CHECK(libSearchFold("cut\xEF\xBC") == "cut\xEF\xBC");
	CHECK(libSearchMatch(libSearchFold("Pok\xC3\xA9mon").c_str(), libSearchFold("POKEMON").c_str()));
	CHECK(libSearchMatch(libSearchFold("Pokemon").c_str(), libSearchFold("pok\xC3\xA9").c_str()));
	printf("%d checks, %d failed\n", checks, failed);
	return failed != 0;
}
