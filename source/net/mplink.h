/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later.

    The link between two DiiS instances for the DS's local wireless play (multi-card play, Download Play): the frames the Wi-Fi chip
    sends to "everyone in the air" go to the other console as UDP datagrams, and the calls the chip makes to receive them are answered
    from what arrived. It follows melonDS's LAN mode (src/net/LAN.cpp): a DS-style frame, a command from the host, replies from the
    clients within the time the host waits, an acknowledgement, and a bitmask of who is on. Two consoles, one peer each.

    Nothing here knows about the Wii except the socket calls: the same file builds natively for tools/mplink_test.cpp. */

#ifndef MPLINK_H
#define MPLINK_H

#include <stdint.h>
#include <deque>
#include <vector>

class MpLink
{
public:
	MpLink();
	~MpLink();

	// listenPort: where this console listens. peerIp (host order) and peerPort: where the other one does. myId: 0 or 1, and
	// different on the two consoles (it is the bit each has in the bitmask).
	bool open(uint16_t listenPort, uint32_t peerIp, uint16_t peerPort, int myId);
	void close();
	bool isOpen() const { return m_fd >= 0; }

	// the Wi-Fi chip went on / off: the other console is told (and again every half second while it is on)
	void begin();
	void end();

	// type: 0 = a frame, 1 = the host's command, 2 | (aid << 16) = a client's reply, 3 = the host's acknowledgement
	int sendPacket(uint32_t type, const uint8_t *data, int len, uint64_t timestamp);
	// the next packet that arrived; when there is none and block is set, waits up to waitMs for one. Returns its length, 0 if none.
	int recvPacket(uint8_t *data, uint64_t *timestamp, bool block);
	// a client waits for the host's command: -1 if the host has gone
	int recvHostPacket(uint8_t *data, uint64_t *timestamp);
	// the host collects the replies to the command it sent at `timestamp`: returns the bitmask of the aids that answered; their
	// frames are at data[(aid - 1) * 1024]. Returns when everybody there answered, or when one receive times out.
	uint16_t recvReplies(uint8_t *data, uint64_t timestamp, uint16_t aidmask);

	uint16_t connectedMask();
	void setWaitMs(int ms) { m_waitMs = ms; }

private:
	struct Pkt { uint32_t sender, type, len; uint64_t ts; std::vector<uint8_t> data; };

	void pump(int waitMs);
	void sendCtl(uint32_t type);
	uint32_t nowMs() const;

	int m_fd;
	uint32_t m_peerIp;
	uint16_t m_peerPort;
	int m_id;
	bool m_begun, m_peerUp;
	uint32_t m_lastHello, m_lastSeen;
	int m_lastHostId;
	int m_waitMs;
	std::deque<Pkt> m_rx;
};

#endif
