/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later.

    "wifi = ds": the emulated DS talks to real DSes over the Wii's own radio, through IOS's DS-wireless driver (net/wd.h, libWD), the
    way PictoChat-Wii hosts a room. The game hosts (the emulated DS is the parent); IOS sends its beacon and lets the real DSes in.
    The same calls the chip makes for a link to another DiiS (net/mplink.h) are answered here, so mwglue.cpp needs no other change.
    net/wdxlate.h has the frame translation, and says what is known and what is a guess.

    The Wii's radio can do one thing at a time: while this is open the Wii has no network, which is why "wifi = ds" and the online
    play of "wifi = online" exclude each other. Wii only. */

#ifndef WDLINK_H
#define WDLINK_H

#include <stdint.h>

#ifdef GEKKO

#include <deque>
#include <vector>
#include <gccore.h>
#include "wdxlate.h"

class WdLink
{
public:
	WdLink();
	~WdLink();

	// takes the wireless chip and starts WD in its DS mode. The beacon follows when the game sends its first.
	bool open();
	void close();
	bool isOpen() const { return m_open; }

	// the calls of the Wi-Fi chip, as in MpLink: type 0 = a frame, 1 = the host's command, 2 | (aid << 16) = a reply, 3 = the acknowledgement
	int sendPacket(uint32_t type, const uint8_t *data, int len, uint64_t timestamp);
	int recvPacket(uint8_t *data, uint64_t *timestamp);
	uint16_t recvReplies(uint8_t *data, uint64_t timestamp, uint16_t aidmask);

private:
	static void *recvMain(void *self);
	static void *notifyMain(void *self);
	void onBeacon(const uint8_t *frame, int len);
	void pushFrame(const uint8_t *frame, int len);

	struct Group { uint8_t data[0x1000]; int len; };

	bool m_open, m_linked, m_running;
	volatile int m_threads;
	s32 m_lockId;
	mutex_t m_mtx;
	lwp_t m_recvThread, m_notifyThread;
	WdPeers m_peers;
	std::deque<std::vector<uint8_t> > m_rx;   // management frames for the guest: a child came, a child left
	Group m_groups[4];
	volatile uint32_t m_groupCount;           // the groups WD has handed over, ever
	uint16_t m_polled;                        // the WD aids the last command went to
	uint32_t m_cmdGroups;                     // m_groupCount when it went
	uint8_t m_lastInfo[WD_INFO_MAX];
	int m_lastInfoLen;
	uint64_t m_lastBeaconTick;
};

#endif
#endif
