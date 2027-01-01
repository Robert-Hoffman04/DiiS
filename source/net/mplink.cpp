/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later. See mplink.h. */

#include "mplink.h"

#include <string.h>
#include <errno.h>

#ifdef GEKKO
#	include <network.h>
#	include <ogcsys.h>
#	include <ogc/lwp_watchdog.h>
#	define L_SOCKET()            net_socket(AF_INET, SOCK_DGRAM, 0)
#	define L_CLOSE(s)            net_close(s)
#	define L_BIND(s, a)          net_bind(s, (struct sockaddr *)(a), sizeof(struct sockaddr_in))
#	define L_SENDTO(s, b, n, a)  net_sendto(s, (void *)(b), n, 0, (struct sockaddr *)(a), sizeof(struct sockaddr_in))
#	define L_RECV(s, b, n)       net_recv(s, b, n, 0)
#	define L_SELECT              net_select
static void lNonBlock(int s) { net_fcntl(s, 4 /*F_SETFL*/, 4 /*IOS_O_NONBLOCK*/); }
static uint32_t msNow() { return (uint32_t)ticks_to_millisecs(gettime()); }
#else
#	include <sys/types.h>
#	include <sys/socket.h>
#	include <sys/select.h>
#	include <sys/time.h>
#	include <netinet/in.h>
#	include <arpa/inet.h>
#	include <unistd.h>
#	include <fcntl.h>
#	include <time.h>
#	define L_SOCKET()            socket(AF_INET, SOCK_DGRAM, 0)
#	define L_CLOSE(s)            ::close(s)
#	define L_BIND(s, a)          bind(s, (struct sockaddr *)(a), sizeof(struct sockaddr_in))
#	define L_SENDTO(s, b, n, a)  sendto(s, b, n, 0, (struct sockaddr *)(a), sizeof(struct sockaddr_in))
#	define L_RECV(s, b, n)       recv(s, b, n, 0)
#	define L_SELECT              select
static void lNonBlock(int s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
static uint32_t msNow() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000u + t.tv_nsec / 1000000u); }
#endif

namespace
{
const uint32_t MAGIC = 0x4946494E;     // the same as melonDS's MP packets
const uint32_t CTL_HELLO = 0x10, CTL_BYE = 0x11;
const int HDR = 24;
const int MAX_FRAME = 0x950;          // melonDS's biggest frame is 0x948
const uint32_t HELLO_EVERY_MS = 500, PEER_GONE_MS = 3000;
const size_t MAX_QUEUE = 256;

void w32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
uint32_t r32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

void fillAddr(struct sockaddr_in &a, uint32_t ip, uint16_t port)
{
	memset(&a, 0, sizeof(a));
#if defined(GEKKO) || defined(__APPLE__)
	a.sin_len = sizeof(a);
#endif
	a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(ip);
}
}

MpLink::MpLink() : m_fd(-1), m_peerIp(0), m_peerPort(0), m_id(0), m_begun(false), m_peerUp(false), m_lastHello(0), m_lastSeen(0),
	m_lastHostId(-1), m_waitMs(100) {}

MpLink::~MpLink() { close(); }

uint32_t MpLink::nowMs() const { return msNow(); }

bool MpLink::open(uint16_t listenPort, uint32_t peerIp, uint16_t peerPort, int myId)
{
	close();
	int fd = L_SOCKET();
	if (fd < 0) return false;
	struct sockaddr_in a; fillAddr(a, 0, listenPort);
	if (L_BIND(fd, &a) < 0) { L_CLOSE(fd); return false; }
	lNonBlock(fd);
	m_fd = fd; m_peerIp = peerIp; m_peerPort = peerPort; m_id = myId & 1;
	m_begun = m_peerUp = false; m_lastHostId = -1; m_rx.clear();
	return true;
}

void MpLink::close()
{
	if (m_fd < 0) return;
	if (m_begun) end();
	L_CLOSE(m_fd);
	m_fd = -1; m_begun = m_peerUp = false; m_rx.clear();
}

void MpLink::sendCtl(uint32_t type)
{
	uint8_t h[HDR];
	w32(h, MAGIC); w32(h + 4, (uint32_t)m_id); w32(h + 8, type); w32(h + 12, 0); w32(h + 16, 0); w32(h + 20, 0);
	struct sockaddr_in a; fillAddr(a, m_peerIp, m_peerPort);
	L_SENDTO(m_fd, h, HDR, &a);
	m_lastHello = msNow();
}

void MpLink::begin()
{
	if (m_fd < 0) return;
	m_begun = true; m_lastHostId = -1;
	sendCtl(CTL_HELLO);
}

void MpLink::end()
{
	if (m_fd < 0) return;
	if (m_begun) sendCtl(CTL_BYE);
	m_begun = false;
}

int MpLink::sendPacket(uint32_t type, const uint8_t *data, int len, uint64_t timestamp)
{
	if (m_fd < 0 || len < 0 || len > MAX_FRAME) return 0;
	uint8_t buf[HDR + MAX_FRAME];
	w32(buf, MAGIC); w32(buf + 4, (uint32_t)m_id); w32(buf + 8, type); w32(buf + 12, (uint32_t)len);
	w32(buf + 16, (uint32_t)timestamp); w32(buf + 20, (uint32_t)(timestamp >> 32));
	if (len) memcpy(buf + HDR, data, len);
	struct sockaddr_in a; fillAddr(a, m_peerIp, m_peerPort);
	L_SENDTO(m_fd, buf, HDR + len, &a);
	return len;
}

// reads what has arrived (waiting up to waitMs for the first datagram if nothing is queued), sorts out the hellos
void MpLink::pump(int waitMs)
{
	if (m_fd < 0) return;

	const uint32_t now = msNow();
	if (m_begun && now - m_lastHello >= HELLO_EVERY_MS) sendCtl(CTL_HELLO);
	if (m_peerUp && now - m_lastSeen > PEER_GONE_MS) m_peerUp = false;

	bool first = true;
	for (;;)
	{
		if (first && waitMs > 0 && m_rx.empty())
		{
			fd_set r; FD_ZERO(&r); FD_SET(m_fd, &r);
			struct timeval tv; tv.tv_sec = waitMs / 1000; tv.tv_usec = (waitMs % 1000) * 1000;
			if (L_SELECT(m_fd + 1, &r, NULL, NULL, &tv) <= 0) return;
		}
		first = false;

		uint8_t buf[HDR + MAX_FRAME];
		int n = L_RECV(m_fd, buf, sizeof(buf));
		if (n < HDR) return;              // nothing more (or a runt)
		if (r32(buf) != MAGIC) continue;

		const uint32_t sender = r32(buf + 4), type = r32(buf + 8), len = r32(buf + 12);
		if ((int)sender == m_id || len > (uint32_t)MAX_FRAME || (int)len > n - HDR) continue;

		m_lastSeen = msNow();
		if (type == CTL_BYE) { m_peerUp = false; continue; }
		m_peerUp = true;
		if (type == CTL_HELLO) continue;

		if (m_rx.size() >= MAX_QUEUE) m_rx.pop_front();
		Pkt p; p.sender = sender; p.type = type; p.len = len;
		p.ts = r32(buf + 16) | ((uint64_t)r32(buf + 20) << 32);
		p.data.assign(buf + HDR, buf + HDR + len);
		m_rx.push_back(p);
	}
}

uint16_t MpLink::connectedMask()
{
	pump(0);
	return (uint16_t)((m_begun ? (1u << m_id) : 0u) | (m_peerUp ? (1u << (m_id ^ 1)) : 0u));
}

int MpLink::recvPacket(uint8_t *data, uint64_t *timestamp, bool block)
{
	if (m_fd < 0) return 0;
	pump(block ? m_waitMs : 0);
	if (m_rx.empty()) return 0;

	Pkt p = m_rx.front(); m_rx.pop_front();
	if (p.len)
	{
		memcpy(data, &p.data[0], p.len);
		if (p.type == 1) m_lastHostId = (int)p.sender;
	}
	if (timestamp) *timestamp = p.ts;
	return (int)p.len;
}

int MpLink::recvHostPacket(uint8_t *data, uint64_t *timestamp)
{
	if (m_lastHostId != -1 && !(connectedMask() & (1u << m_lastHostId))) return -1;
	return recvPacket(data, timestamp, true);
}

uint16_t MpLink::recvReplies(uint8_t *data, uint64_t timestamp, uint16_t aidmask)
{
	if (m_fd < 0) return 0;

	uint16_t ret = 0;
	uint16_t mine = (uint16_t)(1u << m_id);
	const uint16_t connected = connectedMask();
	if ((mine & connected) == connected) return 0;      // nobody else is there

	for (;;)
	{
		pump(m_waitMs);
		if (m_rx.empty()) return ret;                    // no more replies come

		Pkt p = m_rx.front(); m_rx.pop_front();
		if ((p.type & 0xFFFF) != 2) continue;
		if (p.ts + 32 < timestamp) continue;             // an old one

		if (p.len)
		{
			const uint32_t aid = p.type >> 16;
			if (aid < 1 || aid > 15) continue;
			memcpy(&data[(aid - 1) * 1024], &p.data[0], p.len > 1024 ? 1024 : p.len);
			ret |= (uint16_t)(1u << aid);
		}

		mine |= (uint16_t)(1u << p.sender);
		if (((mine & connected) == connected) || ((ret & aidmask) == aidmask)) return ret;
	}
}
