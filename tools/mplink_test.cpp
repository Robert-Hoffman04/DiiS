// A test of source/net/mplink.cpp: two ends of the link in one process, over the loopback.
//   c++ -std=c++11 -Isource/net tools/mplink_test.cpp source/net/mplink.cpp -o /tmp/mplink_test && /tmp/mplink_test
#include "mplink.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void settle() { usleep(20000); }   // loopback delivery is not guaranteed to be instant

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); g_fail++; } } while (0)

static long ms()
{
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main()
{
	const uint32_t lo = 0x7F000001;
	MpLink a, b;
	CHECK(a.open(23401, lo, 23402, 0));
	CHECK(b.open(23402, lo, 23401, 1));

	// who is on
	CHECK(a.connectedMask() == 0);
	a.begin();
	CHECK(a.connectedMask() == 1);       // only A
	b.begin();
	settle();
	CHECK(a.connectedMask() == 3);
	CHECK(b.connectedMask() == 3);
	printf("hello / bitmask ok\n");

	// the host (A) sends a command, a client (B) gets it
	static uint8_t cmd[0x948], got[2048], replies[15 * 1024];
	for (int i = 0; i < (int)sizeof(cmd); i++) cmd[i] = (uint8_t)(i * 7 + 3);
	CHECK(a.sendPacket(1, cmd, sizeof(cmd), 0x1122334455667788ull) == (int)sizeof(cmd));
	uint64_t ts = 0;
	int n = b.recvHostPacket(got, &ts);
	CHECK(n == (int)sizeof(cmd));
	CHECK(memcmp(got, cmd, sizeof(cmd)) == 0);
	CHECK(ts == 0x1122334455667788ull);
	printf("command ok (%d bytes, timestamp kept)\n", n);

	// the client replies as aid 1, the host collects it
	uint8_t rep[100]; for (int i = 0; i < 100; i++) rep[i] = (uint8_t)(0xA0 + i);
	const uint64_t T = 1000000;
	b.sendPacket(2 | (1 << 16), rep, sizeof(rep), T + 10);
	memset(replies, 0, sizeof(replies));
	uint16_t r = a.recvReplies(replies, T, 1 << 1);
	CHECK(r == (1 << 1));
	CHECK(memcmp(replies, rep, sizeof(rep)) == 0);
	printf("reply ok (mask %04X)\n", r);

	// a reply to an older command is dropped, and the wait ends by itself
	b.sendPacket(2 | (1 << 16), rep, sizeof(rep), T - 500);
	long t0 = ms();
	r = a.recvReplies(replies, T, 1 << 1);
	long dt = ms() - t0;
	CHECK(r == 0);
	CHECK(dt < 400);
	printf("stale reply dropped, gave up after %ld ms\n", dt);

	// the acknowledgement and a plain frame reach the client as they are
	a.sendPacket(3, cmd, 64, 77);
	CHECK(b.recvPacket(got, &ts, true) == 64 && ts == 77);
	a.sendPacket(0, cmd, 10, 78);
	settle();
	CHECK(b.recvPacket(got, &ts, false) == 10 && ts == 78);

	// nothing arrives: a blocking receive waits its 25 ms and returns
	t0 = ms();
	CHECK(b.recvPacket(got, &ts, true) == 0);
	dt = ms() - t0;
	CHECK(dt >= 15 && dt < 200);
	printf("empty receive waited %ld ms\n", dt);

	// the host leaves: the client's wait for the host's command says so
	a.sendPacket(1, cmd, 16, 5);
	CHECK(b.recvHostPacket(got, &ts) == 16);
	a.end();
	settle();
	CHECK(b.connectedMask() == 2);
	CHECK(b.recvHostPacket(got, &ts) == -1);
	printf("leaving ok\n");

	// alone: replies are not waited for
	t0 = ms();
	CHECK(b.recvReplies(replies, T, 1 << 1) == 0);
	CHECK(ms() - t0 < 10);

	a.close(); b.close();
	printf(g_fail ? "FAILED (%d)\n" : "ALL PASSED\n", g_fail);
	return g_fail ? 1 : 0;
}
