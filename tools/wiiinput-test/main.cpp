// Host-side unit tests for source/input/: the parts of the libwiiinput glue that are plain logic, with no Wii dependency.
// Build + run: ./build.sh
#include "check.h"

TestCase *&testList() { static TestCase *l; return l; }
int g_checks, g_failed;

int main()
{
	int tests = 0;
	for (TestCase *t = testList(); t; t = t->next) { t->fn(); tests++; }
	printf("%d tests, %d checks, %d failed\n", tests, g_checks, g_failed);
	return g_failed || !tests ? 1 : 0;
}
