/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later.

    Wii <-> real DS: the translation between the frames the emulated DS's Wi-Fi chip makes (melonwifi/, a DS-style 12-byte header and an
    802.11 frame) and what the Wii's own DS-wireless driver (IOS's WD, net/wd.h) takes and gives. The DS here is the parent, as in
    PictoChat-Wii (ds_room.c / ds_awc.c): IOS does the radio, the beacon, and the authentication and association of the real DS that
    joins; it hands over the data exchanges only. So:

      beacon        the guest's beacon -> the channel, the period, the Nintendo information element  -> WD config / WD_ChangeBeacon
      MP command    the guest's CMD frame -> the data after its txop/bitmap words + a 16-byte config  -> WD_MpSendFrame
      replies       WD_ReceiveFrame: a 10-byte group header and one record per child                 -> a reply frame per child
      connect       WD's notification (aid, MAC)  -> an authentication request and an association request the guest can answer

    What is certain and what is not is in MANUAL.md ("Wii to a real DS"): the record layout and the WD_MpSendFrame config come from
    PictoChat-Wii, which runs on hardware; everything the guest's frames have to be turned into, and whether a game's own WM packets
    pass through unchanged, has not been tried on a console. Every guess is a named constant below, so that it is one line to change.

    Nothing here knows about the Wii: the same file builds natively for tools/wdxlate_test.cpp. */

#ifndef WDXLATE_H
#define WDXLATE_H

#include <stdint.h>

// the Nintendo vendor element of a DS beacon: OUI 00:09:BF, then a type byte, then the game's information. WD_ChangeBeacon is given
// what follows WD_IE_SKIP bytes (PictoChat-Wii gives it 32 bytes that start with 01 00 01 08 ...)
#define WD_IE_SKIP          4
#define WD_INFO_MAX         0x80
// WD takes the first halfword of an MP frame (the WM packet header) big-endian: PictoChat-Wii writes 0x10|port, then the length in
// halfwords, while the records coming back have the length first. 1 = swap the two bytes when sending
#define WD_SWAP_MP_HEADER   1
// the air time of a reply is its preamble plus 4 us a byte at 2 Mbit/s, and the frame is 24 + 4 bytes around the WM packet
#define WD_PREAMBLE_US      96
#define WD_FRAME_OVERHEAD   28
#define WD_MAX_REPLY        0x200
#define WD_MP_MAX           0x300

struct WdBeacon
{
	uint8_t channel;
	uint16_t period;          // in time units (1024 us), as in the beacon
	uint8_t bssid[6];
	uint8_t info[WD_INFO_MAX];
	int infoLen;
};

// The children of the Wii as the guest sees them. IOS counts the aids of the real DSes; the guest counts its own, and gives one in
// its association response: the two are joined by the MAC address.
struct WdPeers
{
	uint8_t bssid[6];
	uint8_t channel;
	struct Peer { bool used; uint8_t mac[6]; uint16_t wdAid; uint16_t guestAid; } p[16];   // by WD aid
};

// the 16-byte config of WD_MpSendFrame and the data that goes with it
struct WdMpSend
{
	uint8_t data[WD_MP_MAX];
	int len;
	uint8_t conf[0x10];
};

void wdPeersReset(WdPeers *w);
void wdPeersConnect(WdPeers *w, uint16_t wdAid, const uint8_t *mac);
void wdPeersDrop(WdPeers *w, uint16_t wdAid);
// a frame the guest sent: if it is an authentication or association response to one of the peers, what the guest wants next is
// returned (0 = nothing, 1 = the association request should follow, 2 = the guest dropped the peer) and the aid is taken note of
int wdPeersGuestFrame(WdPeers *w, const uint8_t *frame, int len);
uint16_t wdPeersWdMask(const WdPeers *w);                       // every connected child, in WD aids
uint16_t wdPeersGuestToWdMask(const WdPeers *w, uint16_t mask); // a guest's bitmask of aids -> WD's
int wdPeersGuestAid(const WdPeers *w, uint16_t wdAid);          // 0 if the guest has not associated it (yet)
const uint8_t *wdPeersMacOf(const WdPeers *w, uint16_t wdAid);

// frame = a chip frame (12-byte header + 802.11). False if it is not a beacon with what WD needs.
bool wdParseBeacon(const uint8_t *frame, int len, WdBeacon *out);

// a CMD frame (MP_SendCmd) -> what WD_MpSendFrame is given. False if there is nobody to send to.
bool wdCmdToMp(const uint8_t *frame, int len, const WdPeers *w, WdMpSend *out);

// what WD_ReceiveFrame returned -> the replies in the guest's form: the frame of guest aid n is at slots[(n - 1) * 1024]. Returns
// the bitmask (guest aids) of the children that answered the frame sent to `polled` (WD aids).
uint16_t wdRecvToReplies(const uint8_t *wd, int len, const WdPeers *w, uint16_t polled, uint8_t *slots);

// the frames the guest gets for a child that connected (chip frames, 12 + 802.11 + 4 check bytes). Return their length.
int wdMakeAuthRequest(const WdPeers *w, const uint8_t *mac, uint8_t *out);
int wdMakeAssocRequest(const WdPeers *w, const uint8_t *mac, uint8_t *out);
int wdMakeDeauth(const WdPeers *w, const uint8_t *mac, uint8_t *out);   // the child is gone

#endif
