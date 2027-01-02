// Native test of source/net/hostnet.cpp: plays the DS's side of the conversation against real sockets.
//   c++ -std=c++11 -Isource/net tools/hostnet_test.cpp source/net/hostnet.cpp -o /tmp/hostnet_test -lpthread && /tmp/hostnet_test
#include "hostnet.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <vector>
#include <string>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static const u8 GMAC[6] = { 0x00, 0x09, 0xBF, 0x11, 0x22, 0x33 };
static const u32 GIP = (192u << 24) | (168u << 16) | (76u << 8) | 20;
static u32 now = 1000;

static void w16(u8 *p, u16 v) { p[0] = v >> 8; p[1] = v; }
static void w32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static u16 r16(const u8 *p) { return (p[0] << 8) | p[1]; }
static u32 r32(const u8 *p) { return ((u32)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static u32 sum(const u8 *p, u32 n, u32 a = 0) { while (n > 1) { a += r16(p); p += 2; n -= 2; } if (n) a += p[0] << 8; return a; }
static u16 fold(u32 a) { while (a >> 16) a = (a & 0xFFFF) + (a >> 16); return ~a; }

static std::vector<u8> eth(const u8 *dst, u16 type, const std::vector<u8> &pl)
{
	std::vector<u8> f(14 + pl.size());
	memcpy(&f[0], dst, 6); memcpy(&f[6], GMAC, 6); w16(&f[12], type);
	memcpy(&f[14], &pl[0], pl.size());
	return f;
}
static std::vector<u8> ipv4(u8 proto, u32 src, u32 dst, const std::vector<u8> &pl)
{
	std::vector<u8> ip(20 + pl.size());
	ip[0] = 0x45; w16(&ip[2], 20 + pl.size()); ip[8] = 64; ip[9] = proto; w32(&ip[12], src); w32(&ip[16], dst);
	w16(&ip[10], fold(sum(&ip[0], 20)));
	memcpy(&ip[20], &pl[0], pl.size());
	return ip;
}
static std::vector<u8> udp(u16 sp, u16 dp, const std::vector<u8> &d)
{
	std::vector<u8> u(8 + d.size()); w16(&u[0], sp); w16(&u[2], dp); w16(&u[4], 8 + d.size());
	if (!d.empty()) memcpy(&u[8], &d[0], d.size());
	return u;
}
static std::vector<u8> tcp(u16 sp, u16 dp, u32 seq, u32 ack, u8 flags, const std::vector<u8> &d, bool mss = false)
{
	u32 hl = mss ? 24 : 20;
	std::vector<u8> t(hl + d.size());
	w16(&t[0], sp); w16(&t[2], dp); w32(&t[4], seq); w32(&t[8], ack); t[12] = (hl / 4) << 4; t[13] = flags; w16(&t[14], 8192);
	if (mss) { t[20] = 2; t[21] = 4; w16(&t[22], 1360); }
	if (!d.empty()) memcpy(&t[hl], &d[0], d.size());
	return t;
}
static void sendFrame(const std::vector<u8> &f) { hostnetFromGuest(&f[0], f.size()); }

static std::vector<u8> readFrame()
{
	u8 b[HOSTNET_MAX_FRAME]; u32 n = sizeof(b);
	if (!hostnetToGuest(b, &n)) return std::vector<u8>();
	return std::vector<u8>(b, b + n);
}
static std::vector<std::vector<u8> > pump(int ms)
{
	std::vector<std::vector<u8> > out;
	for (int i = 0; i < ms; i++) { now++; hostnetPoll(now); usleep(1000); std::vector<u8> f; while (!(f = readFrame()).empty()) out.push_back(f); }
	return out;
}

// ---- local servers
static int listenOn(int type, u16 *port)
{
	int s = socket(AF_INET, type, 0);
	int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in a; memset(&a, 0, sizeof(a)); a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	bind(s, (sockaddr *)&a, sizeof(a)); socklen_t l = sizeof(a); getsockname(s, (sockaddr *)&a, &l); *port = ntohs(a.sin_port);
	if (type == SOCK_STREAM) listen(s, 4);
	return s;
}
static void *tcpEcho(void *arg)
{
	int ls = *(int *)arg;
	int c = accept(ls, NULL, NULL);
	char b[4096]; int n;
	while ((n = recv(c, b, sizeof(b), 0)) > 0) { for (int i = 0; i < n; i++) if (b[i] >= 'a' && b[i] <= 'z') b[i] -= 32; send(c, b, n, 0); }
	close(c); return NULL;
}
static void *udpEcho(void *arg)
{
	int s = *(int *)arg; char b[2048];
	for (;;) { sockaddr_in f; socklen_t l = sizeof(f); int n = recvfrom(s, b, sizeof(b), 0, (sockaddr *)&f, &l); if (n <= 0) break; sendto(s, b, n, 0, (sockaddr *)&f, l); }
	return NULL;
}

// a tiny TCP client on top of the guest side
struct GuestTcp
{
	u16 sp, dp; u32 dst, seq, ack; const u8 *mac; std::vector<u8> rx; bool fin, rst, synack;
	GuestTcp(u16 s, u16 d, u32 ip) : sp(s), dp(d), dst(ip), seq(5000), ack(0), mac(hostnetGatewayMac()), fin(false), rst(false), synack(false) {}
	void send(u8 flags, const std::vector<u8> &d = std::vector<u8>(), bool mss = false)
	{
		sendFrame(eth(mac, 0x0800, ipv4(6, GIP, dst, tcp(sp, dp, seq, ack, flags, d, mss))));
		seq += d.size() + ((flags & 3) ? 1 : 0);
	}
	void absorb(const std::vector<std::vector<u8> > &fr)
	{
		for (size_t i = 0; i < fr.size(); i++)
		{
			const std::vector<u8> &f = fr[i];
			if (f.size() < 54 || r16(&f[12]) != 0x0800 || f[23] != 6 || r32(&f[26]) != dst) continue;
			const u8 *t = &f[34]; u32 hl = (t[12] >> 4) * 4; u32 tot = r16(&f[16]); u32 dl = tot - 20 - hl;
			if (r16(t) != dp || r16(t + 2) != sp) continue;
			u8 fl = t[13];
			if (fl & 4) { rst = true; continue; }
			if ((fl & 2) && (fl & 0x10)) { synack = true; ack = r32(t + 4) + 1; continue; }
			if (r32(t + 4) != ack) continue;                       // (only in order is expected here)
			rx.insert(rx.end(), t + hl, t + hl + dl); ack += dl;
			if (fl & 1) { ack++; fin = true; }
			if (dl || (fl & 1)) send(0x10);
		}
	}
};

int main()
{
	CHECK(hostnetInit(0));
	// --- ARP for the router
	{
		std::vector<u8> a(28); w16(&a[0], 1); w16(&a[2], 0x0800); a[4] = 6; a[5] = 4; w16(&a[6], 1);
		memcpy(&a[8], GMAC, 6); w32(&a[14], 0); w32(&a[24], hostnetGatewayIp());
		u8 bc[6]; memset(bc, 0xFF, 6);
		sendFrame(eth(bc, 0x0806, a));
		std::vector<u8> r = readFrame();
		CHECK(r.size() == 42); CHECK(r.size() > 0 && r16(&r[20]) == 2 && memcmp(&r[22], hostnetGatewayMac(), 6) == 0 && r32(&r[28]) == hostnetGatewayIp());
	}
	// --- DHCP
	for (int step = 0; step < 2; step++)
	{
		std::vector<u8> d(300, 0); d[0] = 1; d[1] = 1; d[2] = 6; w32(&d[4], 0xCAFE0001); memcpy(&d[28], GMAC, 6); w32(&d[236], 0x63825363);
		u8 *o = &d[240]; *o++ = 53; *o++ = 1; *o++ = step ? 3 : 1; *o++ = 255;
		u8 bc[6]; memset(bc, 0xFF, 6);
		sendFrame(eth(bc, 0x0800, ipv4(17, 0, 0xFFFFFFFFu, udp(68, 67, d))));
		std::vector<u8> r = readFrame();
		CHECK(r.size() > 300);
		if (r.size() > 300)
		{
			const u8 *b = &r[14 + 20 + 8];
			CHECK(b[0] == 2); CHECK(r32(b + 16) == GIP); CHECK(r32(b + 4) == 0xCAFE0001);
			bool t = false, dns = false; for (const u8 *p = b + 240; *p != 255; p += 2 + p[1]) { if (*p == 53) t = p[2] == (step ? 5 : 2); if (*p == 6) dns = r32(p + 2) == 0x08080808; }
			CHECK(t); CHECK(dns);
		}
	}
	printf("ARP+DHCP done\n");
	// --- ping
	{
		std::vector<u8> ic(16, 0); ic[0] = 8; w16(&ic[4], 7); w16(&ic[6], 1); w16(&ic[2], fold(sum(&ic[0], 16)));
		sendFrame(eth(hostnetGatewayMac(), 0x0800, ipv4(1, GIP, 0x08080808, ic)));
		std::vector<u8> r = readFrame(); CHECK(r.size() == 14 + 20 + 16); CHECK(r.size() > 34 && r[34] == 0 && fold(sum(&r[34], 16)) == 0);
	}
	// --- UDP through a real socket
	{
		u16 port; int s = listenOn(SOCK_DGRAM, &port); pthread_t th; pthread_create(&th, NULL, udpEcho, &s);
		std::vector<u8> d; for (int i = 0; i < 100; i++) d.push_back(i);
		sendFrame(eth(hostnetGatewayMac(), 0x0800, ipv4(17, GIP, 0x7F000001, udp(4000, port, d))));
		std::vector<std::vector<u8> > fr = pump(100);
		CHECK(fr.size() == 1);
		if (fr.size() == 1) { CHECK(r32(&fr[0][26]) == 0x7F000001); CHECK(r16(&fr[0][34]) == port); CHECK(r16(&fr[0][36]) == 4000); CHECK(memcmp(&fr[0][42], &d[0], 100) == 0); }
		shutdown(s, SHUT_RDWR); close(s);
	}
	// --- one DS port, two destinations: they see the same NAT port, and a packet from the second one reaches the DS as from it
	{
		u16 pa, pb; int sa = listenOn(SOCK_DGRAM, &pa), sb = listenOn(SOCK_DGRAM, &pb);
		std::vector<u8> d(8, 0x5A);
		sendFrame(eth(hostnetGatewayMac(), 0x0800, ipv4(17, GIP, 0x7F000001, udp(4200, pa, d))));
		sendFrame(eth(hostnetGatewayMac(), 0x0800, ipv4(17, GIP, 0x7F000001, udp(4200, pb, d))));
		char buf[256]; sockaddr_in from; socklen_t fl = sizeof(from);
		int n = recvfrom(sa, buf, sizeof(buf), 0, (sockaddr *)&from, &fl); CHECK(n == 8);
		const u16 natA = ntohs(from.sin_port);
		fl = sizeof(from);
		n = recvfrom(sb, buf, sizeof(buf), 0, (sockaddr *)&from, &fl); CHECK(n == 8);
		const u16 natB = ntohs(from.sin_port);
		CHECK(natA == natB);
		// the second destination sends to the DS's port: the DS must get it from that destination, to its own port
		sockaddr_in to; memset(&to, 0, sizeof(to)); to.sin_family = AF_INET; to.sin_port = htons(natA); to.sin_addr.s_addr = htonl(0x7F000001);
		const char hi[] = "hello";
		sendto(sb, hi, sizeof(hi), 0, (sockaddr *)&to, sizeof(to));
		std::vector<std::vector<u8> > fr = pump(100);
		CHECK(fr.size() == 1);
		if (fr.size() == 1) { CHECK(r32(&fr[0][26]) == 0x7F000001); CHECK(r16(&fr[0][34]) == pb); CHECK(r16(&fr[0][36]) == 4200); }
		close(sa); close(sb);
	}
	printf("ICMP+UDP done\n");
	// --- TCP echo, with a close
	{
		u16 port; int ls = listenOn(SOCK_STREAM, &port); pthread_t th; pthread_create(&th, NULL, tcpEcho, &ls);
		GuestTcp g(4001, port, 0x7F000001);
		g.send(0x02, std::vector<u8>(), true);
		g.absorb(pump(200)); CHECK(g.synack);
		g.send(0x10);
		std::string msg = "hello from the ds, this is a tcp test";
		g.send(0x18, std::vector<u8>(msg.begin(), msg.end()));
		g.absorb(pump(300));
		std::string got(g.rx.begin(), g.rx.end());
		CHECK(got == "HELLO FROM THE DS, THIS IS A TCP TEST");
		// a big one: 50 KB both ways, in 1000 byte pieces
		std::string big; for (int i = 0; i < 50000; i++) big += (char)('a' + i % 26);
		g.rx.clear();
		for (size_t o = 0; o < big.size(); o += 1000) { g.send(0x18, std::vector<u8>(big.begin() + o, big.begin() + o + 1000)); g.absorb(pump(3)); }
		for (int i = 0; i < 100 && g.rx.size() < big.size(); i++) g.absorb(pump(20));
		std::string up = big; for (size_t i = 0; i < up.size(); i++) up[i] -= 32;
		CHECK(std::string(g.rx.begin(), g.rx.end()) == up);
		g.send(0x11);                                   // FIN
		g.absorb(pump(300));
		CHECK(g.fin);
		g.send(0x10); pump(50);
		pthread_join(th, NULL); close(ls);
	}
	printf("TCP echo done\n");
	// --- connection refused
	{
		u16 port; int ls = listenOn(SOCK_STREAM, &port); close(ls);
		GuestTcp g(4002, port, 0x7F000001);
		g.send(0x02, std::vector<u8>(), true);
		g.absorb(pump(300)); CHECK(g.rst); CHECK(!g.synack);
	}
	// --- a real web server
	{
		struct hostent *h = gethostbyname("example.com");
		if (!h) printf("(no DNS here, real-server test skipped)\n");
		else
		{
			u32 ip = ntohl(*(u32 *)h->h_addr_list[0]);
			GuestTcp g(4003, 80, ip);
			g.send(0x02, std::vector<u8>(), true); g.absorb(pump(2000)); CHECK(g.synack);
			g.send(0x10);
			std::string rq = "GET / HTTP/1.0\r\nHost: example.com\r\n\r\n";
			g.send(0x18, std::vector<u8>(rq.begin(), rq.end()));
			for (int i = 0; i < 200 && !g.fin; i++) g.absorb(pump(20));
			std::string got(g.rx.begin(), g.rx.end());
			CHECK(got.compare(0, 8, "HTTP/1.0") == 0 || got.compare(0, 8, "HTTP/1.1") == 0);
			CHECK(got.find("Example Domain") != std::string::npos);
			printf("example.com: %zu bytes, fin=%d\n", got.size(), g.fin);
		}
	}
	const HostnetStats &st = hostnetStats();
	printf("stats: tcp %u/%u udp %u/%u dhcp %u arp %u dropped %u\n", st.tcpOpened, st.tcpClosed, st.udpSent, st.udpRecv, st.dhcpAcks, st.arpReplies, st.dropped);
	hostnetShutdown();
	printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
	return fails != 0;
}
