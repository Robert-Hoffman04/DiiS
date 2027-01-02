/*  Copyright (C) 2026 DiiS contributors

    This file is part of DiiS.

    DiiS is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.
*/

// See hostnet.h. All addresses here are host byte order unless a name says "wire".

#include "hostnet.h"

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <deque>
#include <vector>

#ifdef GEKKO
#	include <network.h>
#	define H_SOCKET(d, t)        net_socket(AF_INET, t, 0)
#	define H_CLOSE(s)            net_close(s)
#	define H_CONNECT(s, a, l)    net_connect(s, (struct sockaddr *)(a), l)
#	define H_SEND(s, b, n)       net_send(s, b, n, 0)
#	define H_RECV(s, b, n)       net_recv(s, b, n, 0)
#	define H_SENDTO(s, b, n, a)  net_sendto(s, b, n, 0, (struct sockaddr *)(a), sizeof(struct sockaddr_in))
#	define SOCKADDR_LEN_SET(a)   ((a).sin_len = sizeof(a))
#	define H_RECVFROM(s, b, n, a, al) net_recvfrom(s, b, n, 0, (struct sockaddr *)(a), (al))
#	define H_SHUT_WR(s)          net_shutdown(s, 1)
#	define H_SELECT              net_select
// net_getsockopt may not be supported by the IOS underneath (Dolphin's, for one): then the select result has to do
#	define H_GETERR(s, e)        do { socklen_t l_ = sizeof(int); int v_ = 0; int r_ = net_getsockopt(s, SOL_SOCKET, SO_ERROR, &v_, &l_); (e) = r_ < 0 ? 0 : v_; } while (0)
// IOS sockets report -errno; these are the "try again later" ones
static inline int hErr(int r) { return r < 0 ? -r : 0; }
static void hNonBlock(int s) { net_fcntl(s, 4 /*F_SETFL*/, 4 /*IOS_O_NONBLOCK*/); }
#else
#	include <sys/types.h>
#	include <sys/socket.h>
#	include <sys/select.h>
#	include <sys/time.h>
#	include <netinet/in.h>
#	include <arpa/inet.h>
#	include <unistd.h>
#	include <fcntl.h>
#	define H_SOCKET(d, t)        socket(AF_INET, t, 0)
#	define H_CLOSE(s)            close(s)
#	define H_CONNECT(s, a, l)    connect(s, (struct sockaddr *)(a), l)
#	define H_SEND(s, b, n)       send(s, b, n, 0)
#	define H_RECV(s, b, n)       recv(s, b, n, 0)
#	define H_SENDTO(s, b, n, a)  sendto(s, b, n, 0, (struct sockaddr *)(a), sizeof(struct sockaddr_in))
#	ifdef __APPLE__
#		define SOCKADDR_LEN_SET(a)  ((a).sin_len = sizeof(a))
#	else
#		define SOCKADDR_LEN_SET(a)  ((void)0)
#	endif
#	define H_RECVFROM(s, b, n, a, al) recvfrom(s, b, n, 0, (struct sockaddr *)(a), (al))
#	define H_SHUT_WR(s)          shutdown(s, SHUT_WR)
#	define H_SELECT              select
#	define H_GETERR(s, e)        do { socklen_t l_ = sizeof(int); int v_ = 0; getsockopt(s, SOL_SOCKET, SO_ERROR, &v_, &l_); (e) = v_; } while (0)
static inline int hErr(int r) { return r < 0 ? errno : 0; }
static void hNonBlock(int s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

static bool wouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS || e == EALREADY || e == EINTR; }

namespace {

const u32 GUEST_IP   = (192u << 24) | (168u << 16) | (76u << 8) | 20;
const u32 GATEWAY_IP = (192u << 24) | (168u << 16) | (76u << 8) | 1;
const u32 NETMASK    = 0xFFFFFF00u;
const u8  GATEWAY_MAC[6] = { 0x02, 0x44, 0x69, 0x69, 0x53, 0x01 };
const u8  BCAST_MAC[6]   = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

enum { MSS = 1360, MAX_TCP = 10, MAX_UDP = 8, MAX_QUEUE = 512, TCP_BUF = 65536, RETRY_MS = 1200, IDLE_MS = 300000, UDP_IDLE_MS = 60000 };

struct Frame { std::vector<u8> d; };

std::deque<Frame> g_toGuest;
u32 g_dns;
u8  g_guestMac[6];
bool g_haveMac;
u32 g_now;
u16 g_ipId;
HostnetStats g_stats;
bool g_up;

inline u16 rd16(const u8 *p) { return (u16)((p[0] << 8) | p[1]); }
inline u32 rd32(const u8 *p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }
inline void wr16(u8 *p, u16 v) { p[0] = v >> 8; p[1] = v & 0xFF; }
inline void wr32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

u32 sum16(const u8 *p, u32 n, u32 acc = 0)
{
	while (n > 1) { acc += rd16(p); p += 2; n -= 2; }
	if (n) acc += (u32)p[0] << 8;
	return acc;
}
u16 fold(u32 acc) { while (acc >> 16) acc = (acc & 0xFFFF) + (acc >> 16); return (u16)~acc; }

void queueFrame(const u8 *f, u32 n)
{
	if (g_toGuest.size() >= MAX_QUEUE) { g_stats.dropped++; return; }
	Frame fr; fr.d.assign(f, f + n);
	g_toGuest.push_back(fr);
}

// Ethernet + IPv4 around a payload (the UDP/TCP/ICMP header is already in it, its checksum is filled in here by the caller)
void sendIp(u8 proto, u32 src, u32 dst, const u8 *payload, u32 plen, bool bcastEth = false)
{
	if (plen + 34 > HOSTNET_MAX_FRAME) return;
	u8 f[HOSTNET_MAX_FRAME];
	memcpy(f, bcastEth || !g_haveMac ? BCAST_MAC : g_guestMac, 6);
	memcpy(f + 6, GATEWAY_MAC, 6);
	wr16(f + 12, 0x0800);
	u8 *ip = f + 14;
	ip[0] = 0x45; ip[1] = 0;
	wr16(ip + 2, (u16)(20 + plen));
	wr16(ip + 4, ++g_ipId);
	wr16(ip + 6, 0);
	ip[8] = 64; ip[9] = proto;
	wr16(ip + 10, 0);
	wr32(ip + 12, src); wr32(ip + 16, dst);
	wr16(ip + 10, fold(sum16(ip, 20)));
	memcpy(ip + 20, payload, plen);
	queueFrame(f, 34 + plen);
}

void sendUdp(u32 src, u16 sport, u32 dst, u16 dport, const u8 *data, u32 n, bool bcastEth = false)
{
	if (n + 8 > 1500 - 20) return;
	u8 p[1500];
	wr16(p, sport); wr16(p + 2, dport); wr16(p + 4, (u16)(8 + n)); wr16(p + 6, 0);
	memcpy(p + 8, data, n);
	u8 ph[12]; wr32(ph, src); wr32(ph + 4, dst); ph[8] = 0; ph[9] = 17; wr16(ph + 10, (u16)(8 + n));
	u16 c = fold(sum16(p, 8 + n, sum16(ph, 12)));
	wr16(p + 6, c ? c : 0xFFFF);
	sendIp(17, src, dst, p, 8 + n, bcastEth);
}

// ---------------------------------------------------------------------------------------------------------------- ARP

void handleArp(const u8 *a, u32 len)
{
	if (len < 28 || rd16(a) != 1 || rd16(a + 2) != 0x0800 || a[4] != 6 || a[5] != 4) return;
	if (rd16(a + 6) != 1) return;                        // requests only
	const u32 target = rd32(a + 24);
	const u32 sender = rd32(a + 14);
	if (target == GUEST_IP || target == sender) return;  // (a probe for our own address, or a gratuitous one)
	u8 f[14 + 28];
	memcpy(f, a + 8, 6); memcpy(f + 6, GATEWAY_MAC, 6); wr16(f + 12, 0x0806);
	u8 *r = f + 14;
	wr16(r, 1); wr16(r + 2, 0x0800); r[4] = 6; r[5] = 4; wr16(r + 6, 2);
	memcpy(r + 8, GATEWAY_MAC, 6); wr32(r + 14, target);
	memcpy(r + 18, a + 8, 6); wr32(r + 24, sender);
	queueFrame(f, sizeof(f));
	g_stats.arpReplies++;
}

// ---------------------------------------------------------------------------------------------------------------- DHCP

void handleDhcp(const u8 *d, u32 len)
{
	if (len < 240 || d[0] != 1 || rd32(d + 236) != 0x63825363) return;
	int type = 0;
	for (u32 i = 240; i + 1 < len && d[i] != 255;)
	{
		if (d[i] == 0) { i++; continue; }
		const u32 ol = d[i + 1];
		if (i + 2 + ol > len) break;
		if (d[i] == 53 && ol >= 1) type = d[i + 2];
		i += 2 + ol;
	}
	if (type != 1 && type != 3) return;   // DISCOVER, REQUEST

	memcpy(g_guestMac, d + 28, 6); g_haveMac = true;
	u8 r[320]; memset(r, 0, sizeof(r));
	r[0] = 2; r[1] = 1; r[2] = 6; r[3] = 0;
	memcpy(r + 4, d + 4, 4);                       // xid
	memcpy(r + 10, d + 10, 2);                     // flags
	wr32(r + 16, GUEST_IP);                        // yiaddr
	wr32(r + 20, GATEWAY_IP);                      // siaddr
	memcpy(r + 28, d + 28, 16);                    // chaddr
	wr32(r + 236, 0x63825363);
	u8 *o = r + 240;
	*o++ = 53; *o++ = 1; *o++ = (type == 1) ? 2 : 5;
	*o++ = 54; *o++ = 4; wr32(o, GATEWAY_IP); o += 4;
	*o++ = 51; *o++ = 4; wr32(o, 86400); o += 4;
	*o++ = 58; *o++ = 4; wr32(o, 43200); o += 4;
	*o++ = 59; *o++ = 4; wr32(o, 75600); o += 4;
	*o++ = 1;  *o++ = 4; wr32(o, NETMASK); o += 4;
	*o++ = 3;  *o++ = 4; wr32(o, GATEWAY_IP); o += 4;
	*o++ = 6;  *o++ = 4; wr32(o, g_dns); o += 4;
	*o++ = 28; *o++ = 4; wr32(o, GUEST_IP | 0xFF); o += 4;
	*o++ = 255;
	sendUdp(GATEWAY_IP, 67, 0xFFFFFFFFu, 68, r, (u32)(o - r), true);
	if (type == 3) g_stats.dhcpAcks++;
}

// ---------------------------------------------------------------------------------------------------------------- UDP

// One host socket per DS source port, shared by every destination that port sends to, the way a NAT keeps one public port per
// private port. Replies go back with the address they really came from, so the DS sees the peer it is talking to.
struct UdpFlow { bool used; int fd; u16 gport; u32 last; };
UdpFlow g_udp[MAX_UDP];

void closeUdp(UdpFlow &u) { if (u.used) H_CLOSE(u.fd); u.used = false; }

void handleUdp(const u8 *p, u32 len, u32 dst)
{
	if (len < 8) return;
	const u16 sport = rd16(p), dport = rd16(p + 2);
	u32 ulen = rd16(p + 4);
	if (ulen < 8 || ulen > len) return;
	const u8 *data = p + 8; const u32 dl = ulen - 8;
	if (dport == 67) { handleDhcp(data, dl); return; }
	if (dst == 0xFFFFFFFFu || (dst >> 28) == 0xE || ((dst & 0xFF) == 0xFF && (dst & NETMASK) == (GUEST_IP & NETMASK))) return;   // broadcast, multicast

	UdpFlow *f = NULL, *freeSlot = NULL, *oldest = &g_udp[0];
	for (int i = 0; i < MAX_UDP; i++)
	{
		UdpFlow &u = g_udp[i];
		if (!u.used) { if (!freeSlot) freeSlot = &u; continue; }
		if (u.gport == sport) f = &u;
		if (!oldest->used || u.last < oldest->last) oldest = &u;
	}
	if (!f)
	{
		if (!freeSlot) { closeUdp(*oldest); freeSlot = oldest; }
		int fd = H_SOCKET(AF_INET, SOCK_DGRAM);
		if (fd < 0) { g_stats.dropped++; return; }
		hNonBlock(fd);
		f = freeSlot; f->used = true; f->fd = fd; f->gport = sport;
	}
	f->last = g_now;
	struct sockaddr_in a; memset(&a, 0, sizeof(a));
	SOCKADDR_LEN_SET(a);
	a.sin_family = AF_INET; a.sin_port = htons(dport); a.sin_addr.s_addr = htonl(dst);
	if (H_SENDTO(f->fd, data, dl, &a) >= 0) g_stats.udpSent++; else g_stats.dropped++;
}

void pollUdp()
{
	for (int i = 0; i < MAX_UDP; i++)
	{
		UdpFlow &u = g_udp[i];
		if (!u.used) continue;
		if (g_now - u.last > UDP_IDLE_MS) { closeUdp(u); continue; }
		for (int k = 0; k < 8; k++)
		{
			u8 buf[1500];
			struct sockaddr_in from; memset(&from, 0, sizeof(from));
			socklen_t fl = sizeof(from);
			int n = H_RECVFROM(u.fd, buf, sizeof(buf) - 40, &from, &fl);
			if (n < 0) break;
			u.last = g_now;
			g_stats.udpRecv++;
			sendUdp(ntohl(from.sin_addr.s_addr), ntohs(from.sin_port), GUEST_IP, u.gport, buf, (u32)n);
		}
	}
}

// ---------------------------------------------------------------------------------------------------------------- TCP

enum { T_FREE, T_CONNECTING, T_ESTAB };

struct Tcp
{
	int state;
	int fd;
	u32 rip; u16 rport, gport;
	u32 gnext;              // the next sequence number expected from the DS
	u32 una, nxt;           // ours: oldest unacknowledged, next to send
	u32 iss;
	u32 gwin;
	u32 lastSend, last;
	bool hostEof, finSent, finAcked, guestFin, shutDone, synAcked;
	std::vector<u8> out;    // from the host: [0, nxt-una) is on the wire, the rest not sent yet (FIN not included)
	std::vector<u8> in;     // from the DS, not yet written to the host
};
Tcp g_tcp[MAX_TCP];

void tcpSeg(Tcp &t, u8 flags, u32 seq, const u8 *data, u32 n, bool mssOpt = false)
{
	u8 p[1500];
	const u32 hl = mssOpt ? 24 : 20;
	wr16(p, t.rport); wr16(p + 2, t.gport);
	wr32(p + 4, seq); wr32(p + 8, (flags & 0x10) ? t.gnext : 0);
	p[12] = (u8)((hl / 4) << 4); p[13] = flags;
	const u32 room = TCP_BUF / 4 > t.in.size() ? (u32)(TCP_BUF / 4 - t.in.size()) : 0;
	wr16(p + 14, (u16)(room > 0xFFFF ? 0xFFFF : room));
	wr16(p + 16, 0); wr16(p + 18, 0);
	if (mssOpt) { p[20] = 2; p[21] = 4; wr16(p + 22, MSS); }
	if (n) memcpy(p + hl, data, n);
	u8 ph[12]; wr32(ph, t.rip); wr32(ph + 4, GUEST_IP); ph[8] = 0; ph[9] = 6; wr16(ph + 10, (u16)(hl + n));
	wr16(p + 16, fold(sum16(p, hl + n, sum16(ph, 12))));
	sendIp(6, t.rip, GUEST_IP, p, hl + n);
}

void tcpRst(u32 rip, u16 rport, u16 gport, u32 seq, u32 ack, bool hasAck)
{
	Tcp t; t.rip = rip; t.rport = rport; t.gport = gport; t.gnext = ack;
	tcpSeg(t, hasAck ? 0x14 : 0x04, seq, NULL, 0);
}

void tcpKill(Tcp &t, bool rst)
{
	if (t.state == T_FREE) return;
	if (rst) tcpSeg(t, 0x14, t.nxt, NULL, 0);
	H_CLOSE(t.fd);
	t.state = T_FREE;
	t.out.clear(); t.in.clear();
	g_stats.tcpClosed++;
}

Tcp *findTcp(u32 rip, u16 rport, u16 gport)
{
	for (int i = 0; i < MAX_TCP; i++)
		if (g_tcp[i].state != T_FREE && g_tcp[i].rip == rip && g_tcp[i].rport == rport && g_tcp[i].gport == gport) return &g_tcp[i];
	return NULL;
}

void tcpOpen(u32 dst, u16 sport, u16 dport, u32 seq)
{
	Tcp *t = NULL;
	for (int i = 0; i < MAX_TCP; i++) if (g_tcp[i].state == T_FREE) { t = &g_tcp[i]; break; }
	if (!t) { tcpRst(dst, dport, sport, 0, seq + 1, true); g_stats.dropped++; return; }
	int fd = H_SOCKET(AF_INET, SOCK_STREAM);
	if (fd < 0) { tcpRst(dst, dport, sport, 0, seq + 1, true); return; }
	hNonBlock(fd);
	struct sockaddr_in a; memset(&a, 0, sizeof(a));
#if defined(GEKKO) || defined(__APPLE__)
	a.sin_len = sizeof(a);
#endif
	a.sin_family = AF_INET; a.sin_port = htons(dport); a.sin_addr.s_addr = htonl(dst);
	int r = H_CONNECT(fd, &a, sizeof(a));
	if (r < 0 && !wouldBlock(hErr(r))) { H_CLOSE(fd); tcpRst(dst, dport, sport, 0, seq + 1, true); return; }
	t->state = T_CONNECTING; t->fd = fd; t->rip = dst; t->rport = dport; t->gport = sport;
	t->gnext = seq + 1; t->iss = 0x10000u + (g_now * 977u) + (u32)(t - g_tcp) * 0x1000u;
	t->una = t->nxt = t->iss; t->gwin = 1024; t->lastSend = t->last = g_now;
	t->hostEof = t->finSent = t->finAcked = t->guestFin = t->shutDone = t->synAcked = false;
	t->out.clear(); t->in.clear();
	g_stats.tcpOpened++;
}

void tcpSynAck(Tcp &t)
{
	tcpSeg(t, 0x12, t.iss, NULL, 0, true);
	t.una = t.nxt = t.iss + 1;
	t.state = T_ESTAB;
	t.lastSend = g_now;
}

void handleTcp(const u8 *p, u32 len, u32 dst)
{
	if (len < 20) return;
	const u16 sport = rd16(p), dport = rd16(p + 2);
	const u32 seq = rd32(p + 4), ack = rd32(p + 8);
	const u32 hl = (u32)(p[12] >> 4) * 4;
	if (hl < 20 || hl > len) return;
	const u8 flags = p[13];
	const u32 win = rd16(p + 14);
	const u8 *data = p + hl; u32 dl = len - hl;

	Tcp *t = findTcp(dst, dport, sport);
	if (flags & 0x02)                                   // SYN
	{
		if (flags & 0x10) return;
		if (t)
		{
			if (t->state == T_ESTAB && seq + 1 == t->gnext && t->nxt == t->iss + 1) tcpSynAck(*t);   // the DS asked again
			return;
		}
		tcpOpen(dst, sport, dport, seq);
		return;
	}
	if (!t)
	{
		if (!(flags & 0x04)) tcpRst(dst, dport, sport, (flags & 0x10) ? ack : 0, seq + dl + ((flags & 1) ? 1 : 0), !(flags & 0x10));
		return;
	}
	if (flags & 0x04) { tcpKill(*t, false); return; }
	if (t->state != T_ESTAB) return;
	t->last = g_now;
	t->gwin = win;

	if (flags & 0x10)
	{
		const u32 acked = ack - t->una;
		const u32 inflight = t->nxt - t->una;
		if (acked <= inflight && acked > 0)
		{
			const u32 dataAcked = acked > t->out.size() ? (u32)t->out.size() : acked;
			t->out.erase(t->out.begin(), t->out.begin() + dataAcked);
			if (t->finSent && acked > dataAcked) t->finAcked = true;
			t->una = ack;
		}
	}
	bool needAck = false;
	if (dl > 0 || (flags & 0x01))
	{
		const u32 off = t->gnext - seq;                   // how much of this segment we already have
		if (seq == t->gnext || (off > 0 && off < dl + ((flags & 1) ? 1 : 0)))
		{
			const u32 skip = seq == t->gnext ? 0 : off;
			if (dl > skip && t->in.size() < TCP_BUF)
			{
				t->in.insert(t->in.end(), data + skip, data + dl);
				t->gnext += dl - skip;
			}
			if ((flags & 0x01) && seq + dl == t->gnext) { t->gnext++; t->guestFin = true; }
		}
		needAck = true;
	}
	if (needAck) tcpSeg(*t, 0x10, t->nxt, NULL, 0);
}

void pollTcp()
{
	for (int i = 0; i < MAX_TCP; i++)
	{
		Tcp &t = g_tcp[i];
		if (t.state == T_FREE) continue;

		if (t.state == T_CONNECTING)
		{
			fd_set w, e; FD_ZERO(&w); FD_ZERO(&e); FD_SET(t.fd, &w); FD_SET(t.fd, &e);
			struct timeval tv = { 0, 0 };
			if (H_SELECT(t.fd + 1, NULL, &w, &e, &tv) > 0)
			{
				int err = 0; H_GETERR(t.fd, err);
				if (err == 0 && FD_ISSET(t.fd, &w) && !FD_ISSET(t.fd, &e)) tcpSynAck(t);
				else { tcpRst(t.rip, t.rport, t.gport, 0, t.gnext, true); H_CLOSE(t.fd); t.state = T_FREE; g_stats.tcpClosed++; }
			}
			else if (g_now - t.last > 30000) { tcpRst(t.rip, t.rport, t.gport, 0, t.gnext, true); H_CLOSE(t.fd); t.state = T_FREE; g_stats.tcpClosed++; }
			continue;
		}

		// the DS -> the host
		if (!t.in.empty())
		{
			int n = H_SEND(t.fd, &t.in[0], (int)(t.in.size() > 4096 ? 4096 : t.in.size()));
			if (n > 0) t.in.erase(t.in.begin(), t.in.begin() + n);
			else if (n < 0 && !wouldBlock(hErr(n))) { tcpKill(t, true); continue; }
		}
		if (t.guestFin && t.in.empty() && !t.shutDone) { H_SHUT_WR(t.fd); t.shutDone = true; }

		// the host -> the DS
		if (!t.hostEof && t.out.size() < TCP_BUF)
		{
			u8 buf[4096];
			int n = H_RECV(t.fd, buf, sizeof(buf));
			if (n > 0) { t.out.insert(t.out.end(), buf, buf + n); t.last = g_now; }
			else if (n == 0) t.hostEof = true;
			else if (!wouldBlock(hErr(n))) { tcpKill(t, true); continue; }
		}

		if (t.nxt != t.una && g_now - t.lastSend > RETRY_MS)          // nothing was acknowledged: send it all again
		{
			t.nxt = t.una; t.finSent = false; t.lastSend = g_now;
		}
		for (int k = 0; k < 6; k++)
		{
			const u32 sent = t.nxt - t.una - (t.finSent ? 1 : 0);
			const u32 unsent = (u32)t.out.size() > sent ? (u32)t.out.size() - sent : 0;
			const u32 inflight = t.nxt - t.una;
			const u32 room = t.gwin > inflight ? t.gwin - inflight : 0;
			if (unsent > 0 && room > 0)
			{
				u32 n = unsent < MSS ? unsent : MSS;
				if (n > room) n = room;
				tcpSeg(t, 0x18, t.nxt, &t.out[sent], n);
				t.nxt += n; t.lastSend = g_now;
			}
			else if (unsent == 0 && t.hostEof && !t.finSent)
			{
				tcpSeg(t, 0x11, t.nxt, NULL, 0);
				t.nxt++; t.finSent = true; t.lastSend = g_now;
				break;
			}
			else break;
		}

		if ((t.finAcked && t.guestFin && t.in.empty()) || g_now - t.last > IDLE_MS) tcpKill(t, g_now - t.last > IDLE_MS);
	}
}

// ---------------------------------------------------------------------------------------------------------------- ICMP

void handleIcmp(const u8 *p, u32 len, u32 src, u32 dst)
{
	if (len < 8 || p[0] != 8) return;
	u8 r[1500];
	if (len > sizeof(r)) return;
	memcpy(r, p, len); r[0] = 0; wr16(r + 2, 0);
	wr16(r + 2, fold(sum16(r, len)));
	sendIp(1, dst, src, r, len);
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------- interface

bool hostnetInit(uint32_t dns)
{
	memset(&g_stats, 0, sizeof(g_stats));
	g_dns = dns ? dns : ((8u << 24) | (8u << 16) | (8u << 8) | 8u);
	hostnetReset();
	g_up = true;
	return true;
}

void hostnetReset()
{
	for (int i = 0; i < MAX_UDP; i++) closeUdp(g_udp[i]);
	for (int i = 0; i < MAX_TCP; i++) if (g_tcp[i].state != T_FREE) { H_CLOSE(g_tcp[i].fd); g_tcp[i].state = T_FREE; g_tcp[i].out.clear(); g_tcp[i].in.clear(); }
	g_toGuest.clear();
	g_haveMac = false;
}

void hostnetShutdown() { hostnetReset(); g_up = false; }

void hostnetFromGuest(const uint8_t *f, uint32_t len)
{
	if (!g_up || len < 14) return;
	if (!g_haveMac || memcmp(g_guestMac, f + 6, 6) != 0) { memcpy(g_guestMac, f + 6, 6); g_haveMac = true; }
	const u16 et = rd16(f + 12);
	if (et == 0x0806) { handleArp(f + 14, len - 14); return; }
	if (et != 0x0800 || len < 14 + 20) return;
	const u8 *ip = f + 14;
	if ((ip[0] >> 4) != 4) return;
	const u32 ihl = (u32)(ip[0] & 15) * 4;
	u32 tot = rd16(ip + 2);
	if (ihl < 20 || tot < ihl || tot > len - 14) return;
	if (rd16(ip + 6) & 0x3FFF) { g_stats.dropped++; return; }       // fragments are not put back together
	const u32 src = rd32(ip + 12), dst = rd32(ip + 16);
	const u8 *pl = ip + ihl; const u32 pn = tot - ihl;
	switch (ip[9])
	{
	case 1:  handleIcmp(pl, pn, src, dst); break;
	case 6:  handleTcp(pl, pn, dst); break;
	case 17: handleUdp(pl, pn, dst); break;
	}
}

bool hostnetToGuest(uint8_t *frame, uint32_t *len)
{
	if (g_toGuest.empty()) return false;
	const Frame &f = g_toGuest.front();
	if (f.d.size() > *len) { g_toGuest.pop_front(); return false; }
	memcpy(frame, &f.d[0], f.d.size());
	*len = (u32)f.d.size();
	g_toGuest.pop_front();
	return true;
}

void hostnetPoll(uint32_t nowMs)
{
	if (!g_up) return;
	g_now = nowMs;
	pollUdp();
	pollTcp();
}

uint32_t hostnetGuestIp() { return GUEST_IP; }
uint32_t hostnetGatewayIp() { return GATEWAY_IP; }
const uint8_t *hostnetGatewayMac() { return GATEWAY_MAC; }
const HostnetStats &hostnetStats() { return g_stats; }
