// A test is  TEST(name) { CHECK(...); }  in a test_*.cpp of its own; main.cpp runs them all.
#ifndef WIIINPUT_TEST_CHECK_H
#define WIIINPUT_TEST_CHECK_H

#include <cstdio>

struct TestCase {
	const char *name;
	void (*fn)();
	TestCase *next;
};
TestCase *&testList();
struct TestReg {
	TestReg(TestCase &t) { t.next = testList(); testList() = &t; }
};
extern int g_checks, g_failed;

#define TEST(n)                                          \
	static void test_##n();                              \
	static TestCase tc_##n = { #n, test_##n, nullptr };  \
	static TestReg reg_##n(tc_##n);                      \
	static void test_##n()
#define CHECK(c)                                                                          \
	do {                                                                                  \
		g_checks++;                                                                       \
		if (!(c)) { g_failed++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); }     \
	} while (0)

#endif
