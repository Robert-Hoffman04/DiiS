/*
    harness_net.cpp - see harness_net.h. Compiles to nothing without
    -DDIIS_HARNESS (verify: `nm build/harness_net.o | grep harness_` empty).
*/
#include "harness_net.h"

#ifdef DIIS_HARNESS

#include "harness_config.h"
#include "harness_wire.h"

#include <network.h>
#include <sys/filio.h>   // FIONBIO
#include <ogc/lwp_watchdog.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

enum { NET_PIECE = 4096 };
static s32  s_sock = INVALID_SOCKET;
static bool s_ok   = false;

// Framed-read accumulator: TCP is a byte stream, so a packet can arrive split
// across reads or several at once. harness_net_recv() tops this up non-blocking
// and hands back one whole packet at a time.
static u8  s_rx[4096];
static u32 s_rxlen = 0;

static void net_set_nonblocking(s32 s)
{
	u32 on = 1;
	net_ioctl(s, FIONBIO, &on);
}

// On a Wii the stack has no address until DHCP is done, some seconds after net_init()
// would return: wait for one, as the updater does (libwiiupdate net_up). The result
// of the last try is kept for the note on the SD card.
static s32 s_netErr;
static bool net_stack_up(void)
{
	for (int i = 0; i < 3; i++) {
		if (net_gethostip()) return true;
		char ip[16] = "", mask[16] = "", gw[16] = "";
		s_netErr = if_config(ip, mask, gw, true, 20);
		if (s_netErr >= 0) return true;
	}
	return false;
}

// Why there is no connection, for a Wii with nothing else to tell it with.
static void net_note(const char *what, s32 err)
{
	FILE *f = fopen("sd:/harness_net.txt", "a");
	if (!f) return;
	const u32 ip = net_gethostip();
	fprintf(f, "%s err=%d ip=%u.%u.%u.%u host=%s:%d\n", what, (int)err, (unsigned)(ip >> 24), (unsigned)(ip >> 16) & 255,
		(unsigned)(ip >> 8) & 255, (unsigned)ip & 255, HARNESS_HOST, HARNESS_PORT);
	fclose(f);
}

static bool resolve_host(struct sockaddr_in *sa)
{
	memset(sa, 0, sizeof(*sa));
	sa->sin_family = AF_INET;
	sa->sin_port   = htons(HARNESS_PORT);

	if (inet_aton(HARNESS_HOST, &sa->sin_addr) != 0)
		return true;

	struct hostent *he = net_gethostbyname(HARNESS_HOST);
	if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
		printf("harness: cannot resolve '%s'\n", HARNESS_HOST);
		return false;
	}
	memcpy(&sa->sin_addr, he->h_addr_list[0], sizeof(sa->sin_addr));
	return true;
}

bool harness_net_init(void)
{
	if (s_ok) return true;

	if (!net_stack_up()) {
		printf("harness: net_init() failed; harness disabled\n");
		net_note("no network", s_netErr);
		return false;
	}

	struct sockaddr_in sa;
	if (!resolve_host(&sa))
		return false;

	s32 err = 0;
	for (int attempt = 0; attempt < HARNESS_CONNECT_RETRIES; attempt++) {
		s32 sock = net_socket(AF_INET, SOCK_STREAM, 0);
		if (sock < 0) { usleep(250 * 1000); continue; }

		if ((err = net_connect(sock, (struct sockaddr *)&sa, sizeof(sa))) >= 0) {
			net_set_nonblocking(sock);
			s_sock = sock;
			s_rxlen = 0;
			s_ok   = true;
			printf("harness: connected %s:%d\n", HARNESS_HOST, HARNESS_PORT);
			harness_net_log("harness: device up");
			return true;
		}
		net_close(sock);
		usleep(250 * 1000);
	}

	printf("harness: connect to %s:%d failed; harness disabled\n",
	       HARNESS_HOST, HARNESS_PORT);
	net_note("connect failed", err);
	return false;
}

// The socket does not block: a full send buffer (EAGAIN) or a short IOS heap is a
// wait, not the end. Dropped only after 10 s without a byte taken. In pieces, for
// libogc copies each write into its small network heap.
static bool write_all(const void *data, s32 len)
{
	const u8 *p = (const u8 *)data;
	u64 since = gettime();
	while (len > 0) {
		s32 n = net_write(s_sock, p, len < NET_PIECE ? len : NET_PIECE);
		if (n > 0) {
			p   += n;
			len -= n;
			since = gettime();
		} else if (diff_sec(since, gettime()) < 10) {
			usleep(1000);
		} else {
			// peer gone / fatal - drop the transport, keep the app alive
			harness_net_close();
			return false;
		}
	}
	return true;
}

void harness_net_send(u8 packet_type, const void *payload, u32 len)
{
	if (!s_ok) return;

	// A small packet goes in one write: header and payload apart would wait for an ACK in between.
	static u8 one[NET_PIECE];
	u8 hdr[HARNESS_WIRE_HEADER_LEN];
	hdr[0] = HARNESS_WIRE_MAGIC0;
	hdr[1] = HARNESS_WIRE_MAGIC1;
	hdr[2] = HARNESS_WIRE_MAGIC2;
	hdr[3] = HARNESS_WIRE_MAGIC3;
	hdr[4] = HARNESS_WIRE_VERSION;
	hdr[5] = packet_type;
	hdr[6] = (u8)(len >> 24);
	hdr[7] = (u8)(len >> 16);
	hdr[8] = (u8)(len >> 8);
	hdr[9] = (u8)(len);

	if (!payload) len = 0;
	if (len <= sizeof(one) - sizeof(hdr)) {
		memcpy(one, hdr, sizeof(hdr));
		if (len) memcpy(one + sizeof(hdr), payload, len);
		write_all(one, (s32)(sizeof(hdr) + len));
		return;
	}
	if (!write_all(hdr, sizeof(hdr))) return;
	write_all(payload, (s32)len);
}

void harness_net_log(const char *line)
{
	if (!line) return;
	harness_net_send(HARNESS_PKT_LOG, line, (u32)strlen(line));
}

u32 harness_net_recv(u8 *out_type, void *buf, u32 bufsize)
{
	if (!s_ok) return 0;

	// Top up the accumulator (non-blocking: net_recv returns <0 on would-block).
	if (s_rxlen < sizeof(s_rx)) {
		s32 n = net_recv(s_sock, s_rx + s_rxlen, sizeof(s_rx) - s_rxlen, 0);
		if (n == 0) { harness_net_close(); return 0; }  // peer closed
		if (n > 0)  s_rxlen += (u32)n;
	}

	if (s_rxlen < HARNESS_WIRE_HEADER_LEN)
		return 0;

	// Resync on a bad magic by dropping one byte at a time.
	if (s_rx[0] != HARNESS_WIRE_MAGIC0 || s_rx[1] != HARNESS_WIRE_MAGIC1 ||
	    s_rx[2] != HARNESS_WIRE_MAGIC2 || s_rx[3] != HARNESS_WIRE_MAGIC3) {
		memmove(s_rx, s_rx + 1, --s_rxlen);
		return 0;
	}

	u32 plen = ((u32)s_rx[6] << 24) | ((u32)s_rx[7] << 16) |
	           ((u32)s_rx[8] << 8)  |  (u32)s_rx[9];
	if (plen > sizeof(s_rx) - HARNESS_WIRE_HEADER_LEN) {
		// Larger than we can ever buffer - the stream is corrupt; reset.
		s_rxlen = 0;
		return 0;
	}

	u32 total = HARNESS_WIRE_HEADER_LEN + plen;
	if (s_rxlen < total)
		return 0;  // rest of the payload not here yet

	if (out_type) *out_type = s_rx[5];
	u32 copy = plen < bufsize ? plen : bufsize;
	if (copy && buf) memcpy(buf, s_rx + HARNESS_WIRE_HEADER_LEN, copy);

	s_rxlen -= total;
	memmove(s_rx, s_rx + total, s_rxlen);
	return plen;
}

void harness_net_close(void)
{
	if (s_sock != INVALID_SOCKET) net_close(s_sock);
	s_sock = INVALID_SOCKET;
	s_ok   = false;
}

bool harness_net_ok(void) { return s_ok; }

#endif // DIIS_HARNESS
