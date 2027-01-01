/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later. See wdlink.h.

    The sequence of WD calls (kd off, the wireless lock, WD_Init in DS mode, WD_SetConfig for a parent, WD_ChangeBeacon, the link
    state, WD_MpSendFrame, and threads for WD_ReceiveFrame and WD_RecvNotification) is the one of PictoChat-Wii's ds_room.c, which is
    known to work on a Wii. */

#ifdef GEKKO

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ogc/lwp_watchdog.h>
#include "wdlink.h"
extern "C" {
#include "wd.h"
}

#define STACKSIZE 0x8000
#define REPLY_WAIT_MS 40          // how long the chip's wait for the children's answers is allowed to take
#define BEACON_EVERY_MS 200       // WD is given the beacon again this often (PictoChat-Wii does the same)

namespace
{
uint8_t g_recvBuf[0x2000] __attribute__((aligned(32)));
uint8_t g_sendBuf[0x310] __attribute__((aligned(32)));
uint8_t g_sendConf[0x10] __attribute__((aligned(32)));
uint8_t g_info[WD_INFO_MAX] __attribute__((aligned(32)));
uint8_t g_recvStack[STACKSIZE] __attribute__((aligned(8))), g_notifyStack[STACKSIZE] __attribute__((aligned(8)));

inline uint16_t vtsf() { return (uint16_t)(ticks_to_microsecs(gettick()) / 64); }
}

WdLink::WdLink()
	: m_open(false), m_linked(false), m_running(false), m_threads(0), m_lockId(-1), m_mtx(LWP_MUTEX_NULL),
	  m_groupCount(0), m_polled(0), m_cmdGroups(0), m_lastInfoLen(0), m_lastBeaconTick(0)
{
	wdPeersReset(&m_peers);
	memset(m_groups, 0, sizeof m_groups);
}

WdLink::~WdLink() { close(); }

bool WdLink::open()
{
	if (m_open) return true;
	if (m_threads) { printf("wifi: the last DS link is still closing\n"); return false; }
	if (m_mtx == LWP_MUTEX_NULL) LWP_MutexInit(&m_mtx, false);

	// KD would keep the chip busy with WiiConnect24
	u32 out = 0;
	s32 kd = IOS_Open("/dev/net/kd/request", 0);
	if (kd >= 0) { IOS_Ioctl(kd, 1, NULL, 0, &out, 4); IOS_Close(kd); }

	m_lockId = NCD_LockWirelessDriver();
	for (int i = 0; i < 50 && m_lockId < 0; i++) { usleep(100 * 1000); m_lockId = NCD_LockWirelessDriver(); }
	if (m_lockId < 0) { printf("wifi: the Wii's wireless chip is busy (%d)\n", (int)m_lockId); return false; }
	s32 r = WD_Init(DSCommunications);
	if (r < 0)
	{
		NCD_UnlockWirelessDriver(m_lockId);
		m_lockId = -1;
		printf("wifi: the DS wireless mode did not start (%d)\n", (int)r);
		return false;
	}
	WDInfo info __attribute__((aligned(32)));
	memset(&info, 0, sizeof info);
	WD_GetInfo(&info);

	wdPeersReset(&m_peers);
	m_rx.clear();
	m_groupCount = 0;
	m_polled = 0;
	m_linked = false;
	m_lastInfoLen = 0;
	m_running = true;
	m_threads = 2;
	LWP_CreateThread(&m_notifyThread, notifyMain, this, g_notifyStack, STACKSIZE, 0x50);
	LWP_CreateThread(&m_recvThread, recvMain, this, g_recvStack, STACKSIZE, 0x50);
	m_open = true;
	printf("wifi: DS link ready, waiting for the game to host\n");
	return true;
}

void WdLink::close()
{
	if (!m_open) return;
	m_open = false;
	m_running = false;
	if (m_linked)
	{
		WD_SetLinkState(0);
		for (int i = 0; i < 500 && WD_GetLinkState() == 1; i++) usleep(1000);
		m_linked = false;
	}
	usleep(100 * 1000);
	// the two threads sit in an ioctl: closing WD lets them go
	WD_Deinit();
	NCD_UnlockWirelessDriver(m_lockId);
	m_lockId = -1;
	for (int i = 0; i < 200 && m_threads; i++) usleep(5000);
}

void *WdLink::recvMain(void *arg)
{
	WdLink *self = (WdLink *)arg;
	while (self->m_running)
	{
		s32 len = WD_ReceiveFrame(g_recvBuf, sizeof g_recvBuf);
		if (!self->m_running) break;
		if (len < 0xA) { usleep(1000); continue; }   // an error, or nothing: a group is at least its 10-byte header
		if (len > (s32)sizeof(Group::data)) len = sizeof(Group::data);
		LWP_MutexLock(self->m_mtx);
		Group &g = self->m_groups[self->m_groupCount % 4];
		memcpy(g.data, g_recvBuf, len);
		g.len = len;
		self->m_groupCount = self->m_groupCount + 1;
		LWP_MutexUnlock(self->m_mtx);
	}
	self->m_threads = self->m_threads - 1;
	return arg;
}

void *WdLink::notifyMain(void *arg)
{
	WdLink *self = (WdLink *)arg;
	u8 note[0x94] __attribute__((aligned(32)));
	while (self->m_running)
	{
		memset(note, 0, sizeof note);
		s32 ret = WD_RecvNotification(note, sizeof note);
		if (!self->m_running) break;
		if (ret != 0) { usleep(1000); continue; }
		s32 type;
		memcpy(&type, note, 4);
		const uint16_t aid = (uint16_t)(note[0xE] << 8 | note[0xF]);
		if (!aid || aid > 15) continue;
		uint8_t frame[64];
		LWP_MutexLock(self->m_mtx);
		if (type == 0)   // a DS came in: the game is to see it ask to come in
		{
			wdPeersConnect(&self->m_peers, aid, note + 8);
			int n = wdMakeAuthRequest(&self->m_peers, note + 8, frame);
			self->pushFrame(frame, n);
			printf("wifi: DS %02X:%02X:%02X:%02X:%02X:%02X joined (aid %u)\n", note[8], note[9], note[10], note[11], note[12], note[13], aid);
		}
		else if (type == 1 && wdPeersMacOf(&self->m_peers, aid))   // and one went
		{
			int n = wdMakeDeauth(&self->m_peers, wdPeersMacOf(&self->m_peers, aid), frame);
			self->pushFrame(frame, n);
			wdPeersDrop(&self->m_peers, aid);
		}
		LWP_MutexUnlock(self->m_mtx);
	}
	self->m_threads = self->m_threads - 1;
	return arg;
}

// m_mtx is held
void WdLink::pushFrame(const uint8_t *frame, int len)
{
	if (m_rx.size() < 32) m_rx.push_back(std::vector<uint8_t>(frame, frame + len));
}

void WdLink::onBeacon(const uint8_t *frame, int len)
{
	WdBeacon b;
	if (!wdParseBeacon(frame, len, &b)) return;
	const uint64_t now = gettime();
	if (m_linked)
	{
		// the game changes what it says of itself (how many are in, say): WD is told, and reminded now and then
		const bool same = b.infoLen == m_lastInfoLen && !memcmp(b.info, m_lastInfo, b.infoLen);
		if (same && ticks_to_millisecs(now - m_lastBeaconTick) < BEACON_EVERY_MS) return;
	}
	else
	{
		WD_Config conf __attribute__((aligned(32)));
		memset(&conf, 0, sizeof conf);
		conf.mpParent.connectionTimeout = 4;
		conf.mpParent.beaconPeriod = b.period < 10 ? 10 : b.period > 1000 ? 1000 : b.period;   // WD accepts 10 to 1000
		conf.mpParent.maxNodes = 0xF;
		conf.mpParent.channel = b.channel;
		u64 mask __attribute__((aligned(32))) = 0x0003007F00000000ULL;
		s32 r = WD_SetConfig(&conf, mask);
		if (r < 0) { printf("wifi: WD refused the game's channel %u (%d)\n", b.channel, (int)r); return; }
		LWP_MutexLock(m_mtx);
		memcpy(m_peers.bssid, b.bssid, 6);
		m_peers.channel = b.channel;
		LWP_MutexUnlock(m_mtx);
	}
	memcpy(g_info, b.info, b.infoLen);
	WD_ChangeBeacon(vtsf(), g_info, b.infoLen & ~1);
	memcpy(m_lastInfo, b.info, b.infoLen);
	m_lastInfoLen = b.infoLen;
	m_lastBeaconTick = now;
	if (!m_linked)
	{
		WD_SetLinkState(1);
		for (int i = 0; i < 500 && WD_GetLinkState() == 0; i++) usleep(1000);
		m_linked = true;
		printf("wifi: hosting on channel %u\n", b.channel);
	}
}

int WdLink::sendPacket(uint32_t type, const uint8_t *data, int len, uint64_t)
{
	if (!m_open) return 0;
	if (type == 0)
	{
		if (len >= 12 + 2 && (data[12] | data[13] << 8) == 0x0080) { onBeacon(data, len); return len; }
		LWP_MutexLock(m_mtx);
		const int want = wdPeersGuestFrame(&m_peers, data, len);
		if (want == 1)   // the game accepted the authentication: the association request follows
		{
			uint8_t frame[96];
			const uint8_t *mac = data + 12 + 4;
			int n = wdMakeAssocRequest(&m_peers, mac, frame);
			pushFrame(frame, n);
		}
		LWP_MutexUnlock(m_mtx);
		return len;
	}
	if (type != 1 || !m_linked) return len;

	static WdMpSend s;
	LWP_MutexLock(m_mtx);
	const bool ok = wdCmdToMp(data, len, &m_peers, &s);
	m_polled = ok ? (uint16_t)(s.conf[8] << 8 | s.conf[9]) : 0;
	m_cmdGroups = m_groupCount;
	LWP_MutexUnlock(m_mtx);
	if (!ok) return len;
	memcpy(g_sendBuf, s.data, s.len);
	memcpy(g_sendConf, s.conf, sizeof g_sendConf);
	WD_ChangeVTSF(vtsf());
	WD_MpSendFrame(g_sendBuf, s.len, g_sendConf, sizeof g_sendConf);
	return len;
}

int WdLink::recvPacket(uint8_t *data, uint64_t *timestamp)
{
	if (!m_open) return 0;
	LWP_MutexLock(m_mtx);
	int n = 0;
	if (!m_rx.empty())
	{
		n = (int)m_rx.front().size();
		memcpy(data, &m_rx.front()[0], n);
		m_rx.pop_front();
	}
	LWP_MutexUnlock(m_mtx);
	*timestamp = 0;
	return n;
}

uint16_t WdLink::recvReplies(uint8_t *data, uint64_t, uint16_t aidmask)
{
	if (!m_open || !m_polled) return 0;
	for (int i = 0; i < REPLY_WAIT_MS * 2 && m_groupCount == m_cmdGroups; i++) usleep(500);
	if (m_groupCount == m_cmdGroups) return 0;
	LWP_MutexLock(m_mtx);
	const Group &g = m_groups[(m_groupCount - 1) % 4];
	const uint16_t m = wdRecvToReplies(g.data, g.len, &m_peers, m_polled, data);
	LWP_MutexUnlock(m_mtx);
	return m & aidmask;
}

#endif
