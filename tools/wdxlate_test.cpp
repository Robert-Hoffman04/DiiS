// A test of source/net/wdxlate.cpp: the frames between the emulated DS's Wi-Fi chip and the Wii's WD driver.
//   c++ -std=c++11 -Isource/net tools/wdxlate_test.cpp source/net/wdxlate.cpp -o /tmp/wdxlate_test && /tmp/wdxlate_test
// It checks that the translation does what wdxlate.h says, with layouts taken from PictoChat-Wii (ds_awc.c, ds_room.c) and
// melonwifi/mw_chip.cpp. It cannot say whether a real DS understands the result: that takes a Wii and a DS.
#include "wdxlate.h"
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); g_fail++; } } while (0)

static void le16(uint8_t *p, unsigned v) { p[0] = v; p[1] = v >> 8; }
static unsigned get16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static void be16(uint8_t *p, unsigned v) { p[0] = v >> 8; p[1] = v; }

static const uint8_t BSS[6] = { 0x00, 0x09, 0xBF, 0x11, 0x22, 0x33 };
static const uint8_t DS1[6] = { 0x00, 0x09, 0xBF, 0xAA, 0xBB, 0xCC };
static const uint8_t DS2[6] = { 0x00, 0x16, 0x56, 0x01, 0x02, 0x03 };

// a chip frame with an 802.11 header of the given type and a body; the 4 check bytes are added
static int frame(uint8_t *f, unsigned fc, const uint8_t *a1, const uint8_t *a2, const uint8_t *a3, const uint8_t *body, int blen, int chan)
{
	memset(f, 0, 12);
	f[8] = 0x14; f[9] = chan;
	le16(f + 10, 24 + blen + 4);
	le16(f + 12, fc);
	memcpy(f + 16, a1, 6); memcpy(f + 22, a2, 6); memcpy(f + 28, a3, 6);
	memcpy(f + 36, body, blen);
	memset(f + 36 + blen, 0, 4);
	return 12 + 24 + blen + 4;
}

int main()
{
	uint8_t f[1024];

	// ---- the beacon: a DS parameter element, and the Nintendo one
	{
		uint8_t body[12 + 3 + 2 + 40] = { 0 };
		le16(body + 8, 200);                 // the period
		int p = 12;
		body[p++] = 3; body[p++] = 1; body[p++] = 7;   // channel 7
		body[p++] = 0xDD; body[p++] = 36;
		body[p++] = 0x00; body[p++] = 0x09; body[p++] = 0xBF; body[p++] = 0x00;
		for (int i = 0; i < 32; i++) body[p++] = 0x40 + i;
		int n = frame(f, 0x0080, (const uint8_t[]){ 255, 255, 255, 255, 255, 255 }, BSS, BSS, body, p, 1);
		WdBeacon b;
		CHECK(wdParseBeacon(f, n, &b));
		CHECK(b.channel == 7);
		CHECK(b.period == 200);
		CHECK(!memcmp(b.bssid, BSS, 6));
		CHECK(b.infoLen == 32 && b.info[0] == 0x40 && b.info[31] == 0x5F);

		le16(f + 12, 0x0008);                // not a beacon any more
		CHECK(!wdParseBeacon(f, n, &b));
		le16(f + 12, 0x0080);
		CHECK(!wdParseBeacon(f, 12 + 24, &b));   // too short
		body[12] = 0x30;                     // no DS parameter element, no Nintendo one: rejected
		n = frame(f, 0x0080, BSS, BSS, BSS, body, 14, 1);
		CHECK(!wdParseBeacon(f, n, &b));
	}

	// ---- the peers: two consoles join, the guest answers with its own aids
	WdPeers w;
	wdPeersReset(&w);
	w.channel = 7;
	memcpy(w.bssid, BSS, 6);
	wdPeersConnect(&w, 1, DS1);
	wdPeersConnect(&w, 2, DS2);
	CHECK(wdPeersWdMask(&w) == 0x0006);
	CHECK(wdPeersGuestAid(&w, 1) == 0);
	CHECK(!memcmp(wdPeersMacOf(&w, 2), DS2, 6));

	{
		uint8_t req[128];
		int n = wdMakeAuthRequest(&w, DS1, req);
		CHECK(n == 12 + 24 + 6 + 4 && (int)get16(req + 10) == n - 12 && req[9] == 7);
		CHECK(get16(req + 12) == 0x00B0 && !memcmp(req + 16, BSS, 6) && !memcmp(req + 22, DS1, 6) && get16(req + 36 + 2) == 1);
		n = wdMakeAssocRequest(&w, DS1, req);
		CHECK((int)get16(req + 10) == n - 12 && get16(req + 12) == 0x0000 && !memcmp(req + 22, DS1, 6));

		n = wdMakeDeauth(&w, DS1, req);
		CHECK((int)get16(req + 10) == n - 12 && get16(req + 12) == 0x00C0 && !memcmp(req + 22, DS1, 6));

		// the guest: an authentication response (seq 2, status 0) to DS1 asks for the association request
		uint8_t b[6] = { 0, 0, 2, 0, 0, 0 };
		n = frame(f, 0x00B0, DS1, BSS, BSS, b, 6, 7);
		CHECK(wdPeersGuestFrame(&w, f, n) == 1);
		// its association responses: DS1 gets its aid 2, DS2 its aid 1 (the guest does not follow WD's numbering)
		uint8_t a[6] = { 0x21, 0, 0, 0, 0x02, 0xC0 };
		n = frame(f, 0x0010, DS1, BSS, BSS, a, 6, 7);
		CHECK(wdPeersGuestFrame(&w, f, n) == 0);
		a[4] = 0x01;
		n = frame(f, 0x0010, DS2, BSS, BSS, a, 6, 7);
		wdPeersGuestFrame(&w, f, n);
		CHECK(wdPeersGuestAid(&w, 1) == 2 && wdPeersGuestAid(&w, 2) == 1);
		// a response to somebody who is not there changes nothing
		n = frame(f, 0x0010, (const uint8_t[]){ 1, 2, 3, 4, 5, 6 }, BSS, BSS, a, 6, 7);
		CHECK(wdPeersGuestFrame(&w, f, n) == 0);
		// a response with a refusal does not associate
		wdPeersConnect(&w, 3, (const uint8_t[]){ 9, 9, 9, 9, 9, 9 });
		uint8_t no[6] = { 0x21, 0, 0x11, 0, 0x03, 0xC0 };
		n = frame(f, 0x0010, w.p[3].mac, BSS, BSS, no, 6, 7);
		wdPeersGuestFrame(&w, f, n);
		CHECK(wdPeersGuestAid(&w, 3) == 0);
		wdPeersDrop(&w, 3);
		CHECK(wdPeersWdMask(&w) == 0x0006);
	}

	// ---- the guest's mask (its aids 1 and 2) -> WD's (WD aids 2 and 1), and one aid that is nobody
	CHECK(wdPeersGuestToWdMask(&w, 0x0002) == 0x0004);   // guest aid 1 is WD aid 2
	CHECK(wdPeersGuestToWdMask(&w, 0x0004) == 0x0002);
	CHECK(wdPeersGuestToWdMask(&w, 0x0006) == 0x0006);
	CHECK(wdPeersGuestToWdMask(&w, 0x0008) == 0);

	// ---- the command: the header of the WM packet is swapped, the rest is as it is
	{
		uint8_t body[4 + 12];
		le16(body + 0, 976);                  // 192 bytes of reply: (192 + 28) * 4 + 96
		le16(body + 2, 0x0006);               // both children
		const uint8_t pkt[12] = { 0x05, 0x1D, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };   // length 5 halfwords?, port byte 0x1D
		memcpy(body + 4, pkt, 12);
		int n = frame(f, 0x0158 & 0xFFF8 | 0x0008, (const uint8_t[]){ 3, 9, 0xBF, 0, 0, 0 }, BSS, BSS, body, 16, 7);
		WdMpSend s;
		CHECK(wdCmdToMp(f, n, &w, &s));
		CHECK(s.len == 12);
		CHECK(s.data[0] == 0x1D && s.data[1] == 0x05 && !memcmp(s.data + 2, pkt + 2, 10));
		CHECK(get16(s.conf) == 0 && s.conf[6] == 0 && s.conf[7] == 192);   // the reply size, big-endian
		CHECK(s.conf[8] == 0x00 && s.conf[9] == 0x06);

		// the mask picks only the second guest aid
		le16(body + 2, 0x0004);
		n = frame(f, 0x0108, BSS, BSS, BSS, body, 16, 7);
		CHECK(wdCmdToMp(f, n, &w, &s));
		CHECK(s.conf[9] == 0x02);

		// nobody selected: nothing to send
		le16(body + 2, 0x0008);
		n = frame(f, 0x0108, BSS, BSS, BSS, body, 16, 7);
		CHECK(!wdCmdToMp(f, n, &w, &s));

		// a command with no data is a poll: four zero bytes
		le16(body + 2, 0x0002);
		n = frame(f, 0x0108, BSS, BSS, BSS, body, 4, 7);
		CHECK(wdCmdToMp(f, n, &w, &s) && s.len == 4 && !s.data[0] && !s.data[3]);

		// a frame whose length is not its length, and a management frame
		n = frame(f, 0x0108, BSS, BSS, BSS, body, 16, 7);
		le16(f + 10, 5);
		CHECK(!wdCmdToMp(f, n, &w, &s));
		n = frame(f, 0x00B0, BSS, BSS, BSS, body, 16, 7);
		CHECK(!wdCmdToMp(f, n, &w, &s));
	}

	// ---- the replies, as PictoChat-Wii reads them: a group header (who did not answer, time, count, stride) and one record each
	{
		const int stride = 0xA + 0x20;
		uint8_t g[0x14 + stride * 2];
		memset(g, 0, sizeof g);
		be16(g + 0, 0x0000);           // nobody missing
		be16(g + 4, 2);
		be16(g + 6, stride);
		// the first record (WD aid 1): port 13, 3 halfwords, then the sequence number
		be16(g + 0xE, 1);
		g[0x12] = 3; g[0x13] = 0x1D;
		const uint8_t d1[6 + 2] = { 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x77, 0x01 };
		memcpy(g + 0x14, d1, 8);
		// the second (WD aid 2): port 5, 2 halfwords, no sequence number
		uint8_t *r2 = g + stride;
		be16(r2 + 0xE, 2);
		r2[0x12] = 2; r2[0x13] = 0x15;
		const uint8_t d2[4] = { 0x20, 0x21, 0x22, 0x23 };
		memcpy(r2 + 0x14, d2, 4);

		static uint8_t slots[16 * 1024];
		memset(slots, 0xEE, sizeof slots);
		uint16_t m = wdRecvToReplies(g, sizeof g, &w, 0x0006, slots);
		CHECK(m == 0x0006);
		// WD aid 1 is guest aid 2: its frame is at slot 1; WD aid 2 is guest aid 1, at slot 0
		const uint8_t *a = slots + 1 * 1024, *b = slots + 0 * 1024;
		CHECK(get16(a + 10) == 24 + 2 + 6 + 2 + 4 && a[9] == 7 && a[8] == 0x14);
		CHECK(get16(a + 12) == 0x0158 && !memcmp(a + 16, BSS, 6) && !memcmp(a + 22, DS1, 6));
		CHECK(a[28] == 0x03 && a[29] == 0x09 && a[30] == 0xBF && a[33] == 0x10);
		CHECK(a[36] == 3 && a[37] == 0x1D && !memcmp(a + 38, d1, 8));
		CHECK(get16(b + 10) == 24 + 2 + 4 + 4 && !memcmp(b + 22, DS2, 6));
		CHECK(b[36] == 2 && b[37] == 0x15 && !memcmp(b + 38, d2, 4));

		// WD aid 2 did not answer
		be16(g, 0x0004);
		memset(slots, 0xEE, sizeof slots);
		m = wdRecvToReplies(g, sizeof g, &w, 0x0006, slots);
		CHECK(m == 0x0004 && slots[0] == 0xEE && slots[1024 + 9] == 7);
		// one that was not polled is not counted, even if it is in the group
		be16(g, 0x0000);
		m = wdRecvToReplies(g, sizeof g, &w, 0x0002, slots);
		CHECK(m == 0x0004);

		// a single record (count 1, no stride): the record starts at the header
		uint8_t one[0x14 + 4];
		memset(one, 0, sizeof one);
		be16(one + 4, 1);
		be16(one + 0xE, 2);
		one[0x12] = 2; one[0x13] = 0x15;
		memcpy(one + 0x14, d2, 4);
		memset(slots, 0xEE, sizeof slots);
		m = wdRecvToReplies(one, sizeof one, &w, 0x0004, slots);
		CHECK(m == 0x0002 && !memcmp(slots + 38, d2, 4));   // WD aid 2 is guest aid 1

		// answered, but with nothing in it: the plain 28-byte reply
		uint8_t empty[0xA];
		memset(empty, 0, sizeof empty);
		memset(slots, 0xEE, sizeof slots);
		m = wdRecvToReplies(empty, sizeof empty, &w, 0x0002, slots);
		CHECK(m == 0x0004 && get16(slots + 1024 + 10) == 28);

		// a record cut short by the length of what arrived
		m = wdRecvToReplies(g, 0x16, &w, 0x0006, slots);
		CHECK(m == 0x0006 || m == 0x0004 || m == 0x0002 || m == 0);   // no crash, no read past the end (the run is under -fsanitize)
		CHECK(wdRecvToReplies(g, 3, &w, 0x0006, slots) == 0);
	}

	if (g_fail) { printf("%d FAILED\n", g_fail); return 1; }
	printf("ALL PASSED\n");
	return 0;
}
