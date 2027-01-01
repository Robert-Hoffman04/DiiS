/*  This file is part of DiiS (DeSmuMEWii), GPLv2 or later. See wdxlate.h. */

#include <string.h>
#include "wdxlate.h"

namespace
{
// byte by byte: the Wii is big-endian, the chip's frames are little-endian, and WD's own fields are big-endian
inline uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint16_t rd16be(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
inline void wr16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
inline void wr16be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

const uint8_t kReplyMac[6] = { 0x03, 0x09, 0xBF, 0x00, 0x00, 0x10 };   // the address a DS's MP reply is sent to (melonwifi: MPReplyMAC)

// a chip frame: 8 bytes unused, the rate, the channel, the length of what follows, then the 802.11 frame and its 4 check bytes
uint8_t *chipHeader(uint8_t *out, uint8_t channel, int framelen)
{
	memset(out, 0, 12);
	out[8] = 0x14;
	out[9] = channel;
	wr16le(out + 10, (uint16_t)framelen);
	return out + 12;
}

// the 24-byte header of a management or data frame
void mgmtHeader(uint8_t *h, uint16_t fc, const uint8_t *a1, const uint8_t *a2, const uint8_t *a3)
{
	wr16le(h + 0, fc);
	wr16le(h + 2, 0);
	memcpy(h + 4, a1, 6);
	memcpy(h + 10, a2, 6);
	memcpy(h + 16, a3, 6);
	wr16le(h + 22, 0);
}

int peerByMac(const WdPeers *w, const uint8_t *mac)
{
	for (int i = 1; i < 16; i++)
		if (w->p[i].used && !memcmp(w->p[i].mac, mac, 6)) return i;
	return 0;
}
}

// -------------------------------------------------------------------------------------------------------------- the peers

void wdPeersReset(WdPeers *w)
{
	memset(w, 0, sizeof *w);
}

void wdPeersConnect(WdPeers *w, uint16_t wdAid, const uint8_t *mac)
{
	if (wdAid == 0 || wdAid > 15) return;
	WdPeers::Peer &p = w->p[wdAid];
	p.used = true;
	memcpy(p.mac, mac, 6);
	p.wdAid = wdAid;
	p.guestAid = 0;
}

void wdPeersDrop(WdPeers *w, uint16_t wdAid)
{
	if (wdAid == 0 || wdAid > 15) return;
	memset(&w->p[wdAid], 0, sizeof w->p[wdAid]);
}

int wdPeersGuestFrame(WdPeers *w, const uint8_t *f, int len)
{
	if (len < 12 + 24) return 0;
	const uint16_t fc = rd16le(f + 12);
	const uint8_t *a1 = f + 12 + 4;
	const uint8_t *body = f + 12 + 24;
	const int blen = len - 12 - 24 - 4;   // without the check bytes
	const int i = peerByMac(w, a1);
	if (!i) return 0;
	switch (fc & 0x00FC)
	{
	case 0xB0:   // authentication: its second message is the guest's answer
		if (blen >= 6 && rd16le(body + 2) == 2 && rd16le(body + 4) == 0) return 1;
		return 0;
	case 0x10:   // association response: capabilities, status, then the aid with its two top bits set
		if (blen >= 6 && rd16le(body + 2) == 0) w->p[i].guestAid = rd16le(body + 4) & 0x3FFF;
		return 0;
	case 0xA0:   // disassociation
	case 0xC0:   // deauthentication
		w->p[i].guestAid = 0;
		return 2;
	}
	return 0;
}

uint16_t wdPeersWdMask(const WdPeers *w)
{
	uint16_t m = 0;
	for (int i = 1; i < 16; i++) if (w->p[i].used) m |= (uint16_t)(1u << i);
	return m;
}

uint16_t wdPeersGuestToWdMask(const WdPeers *w, uint16_t mask)
{
	uint16_t m = 0;
	for (int i = 1; i < 16; i++)
		if (w->p[i].used && w->p[i].guestAid && w->p[i].guestAid < 16 && (mask & (1u << w->p[i].guestAid))) m |= (uint16_t)(1u << i);
	return m;
}

int wdPeersGuestAid(const WdPeers *w, uint16_t wdAid)
{
	return wdAid > 0 && wdAid < 16 && w->p[wdAid].used ? w->p[wdAid].guestAid : 0;
}

const uint8_t *wdPeersMacOf(const WdPeers *w, uint16_t wdAid)
{
	return wdAid > 0 && wdAid < 16 && w->p[wdAid].used ? w->p[wdAid].mac : 0;
}

// -------------------------------------------------------------------------------------------------------------- the beacon

bool wdParseBeacon(const uint8_t *f, int len, WdBeacon *out)
{
	if (len < 12 + 24 + 12) return false;
	if (rd16le(f + 12) != 0x0080) return false;
	memset(out, 0, sizeof *out);
	memcpy(out->bssid, f + 12 + 16, 6);
	const uint8_t *body = f + 12 + 24;
	out->period = rd16le(body + 8);
	out->channel = f[9];
	bool found = false;
	int pos = 12, end = len - 12 - 24 - 4;   // the information elements, up to the check bytes
	while (pos + 2 <= end)
	{
		const uint8_t id = body[pos], n = body[pos + 1];
		if (pos + 2 + n > end) break;
		const uint8_t *d = body + pos + 2;
		if (id == 3 && n == 1) out->channel = d[0];
		else if (id == 0xDD && n >= WD_IE_SKIP && d[0] == 0x00 && d[1] == 0x09 && d[2] == 0xBF)
		{
			int il = n - WD_IE_SKIP;
			if (il > WD_INFO_MAX) il = WD_INFO_MAX;
			memcpy(out->info, d + WD_IE_SKIP, il);
			out->infoLen = il;
			found = true;
		}
		pos += 2 + n;
	}
	return found && out->channel != 0;
}

// -------------------------------------------------------------------------------------------------------------- the command

bool wdCmdToMp(const uint8_t *f, int len, const WdPeers *w, WdMpSend *out)
{
	if (len < 12 + 24 + 4 + 4) return false;
	const int framelen = rd16le(f + 10);
	if (framelen != len - 12) return false;
	if ((rd16le(f + 12) & 0x0C) != 0x08) return false;   // a data frame
	const uint16_t time = rd16le(f + 12 + 24);           // how long each child has to answer, in us
	const uint16_t mask = rd16le(f + 12 + 26);           // and which of them
	const uint16_t wdmask = wdPeersGuestToWdMask(w, mask);
	if (!wdmask) return false;

	int plen = framelen - 24 - 4 - 4;
	if (plen > WD_MP_MAX) plen = WD_MP_MAX;
	if (plen >= 2)
	{
		memcpy(out->data, f + 12 + 24 + 4, plen);
		out->len = plen;
#if WD_SWAP_MP_HEADER
		const uint8_t t = out->data[0]; out->data[0] = out->data[1]; out->data[1] = t;
#endif
	}
	else
	{
		// nothing to say: a few zeros that only poll the children, as PictoChat-Wii does
		memset(out->data, 0, 4);
		out->len = 4;
	}

	int reply = ((int)time - WD_PREAMBLE_US) / 4 - WD_FRAME_OVERHEAD;
	if (reply < 0x10) reply = 0x10;
	if (reply > WD_MAX_REPLY) reply = WD_MAX_REPLY;
	memset(out->conf, 0, sizeof out->conf);
	wr16be(out->conf + 6, (uint16_t)reply);
	wr16be(out->conf + 8, wdmask);
	return true;
}

// -------------------------------------------------------------------------------------------------------------- the replies

// one child's answer as the guest's chip wants it: what a DS sends in reply to an MP command (melonwifi: SendMPDefaultReply), and
// whatever the child said after the header
static int makeReply(const WdPeers *w, uint16_t wdAid, const uint8_t *body, int blen, uint8_t *out)
{
	if (blen > 1024 - 12 - 28) blen = 1024 - 12 - 28;
	const int framelen = 24 + blen + 4;
	uint8_t *h = chipHeader(out, w->channel, framelen);
	mgmtHeader(h, 0x0158, w->bssid, w->p[wdAid].mac, kReplyMac);
	wr16le(h + 2, 0x00F0);
	memcpy(h + 24, body, blen);
	memset(h + 24 + blen, 0, 4);
	return 12 + framelen;
}

uint16_t wdRecvToReplies(const uint8_t *wd, int len, const WdPeers *w, uint16_t polled, uint8_t *slots)
{
	if (len < 0xA) return 0;
	const uint16_t missing = rd16be(wd);        // the children that did not answer
	const uint16_t answered = polled & (uint16_t)~missing;
	uint16_t have = 0;                          // the children with a record that has something in it
	const uint8_t *rec[16] = { 0 };
	int recLen[16] = { 0 };

	const int count = rd16be(wd + 4), stride = rd16be(wd + 6);
	const int n = (count <= 1 || stride < 0xA) ? 1 : count;
	for (int k = 0; k < n && k < 16; k++)
	{
		const int off = (n == 1) ? 0 : k * stride;
		if (off + 0x14 > len) break;
		const uint8_t *r = wd + off;
		const int avail = len - off;
		const int aid = rd16be(r + 0xE);
		const int lenhw = r[0x12];
		if (!lenhw || aid < 1 || aid > 15) continue;
		int blen = 2 + lenhw * 2 + ((r[0x13] & 0xF) >= 8 ? 2 : 0);   // header, data, and the sequence number of the ports 8 to 15
		if (0x12 + blen > avail) blen = avail - 0x12;
		rec[aid] = r + 0x12;
		recLen[aid] = blen;
		have |= (uint16_t)(1u << aid);
	}

	uint16_t out = 0;
	for (int i = 1; i < 16; i++)
	{
		if (!(answered & (1u << i))) continue;
		const int g = wdPeersGuestAid(w, (uint16_t)i);
		if (g < 1 || g > 15) continue;
		if (have & (1u << i)) makeReply(w, (uint16_t)i, rec[i], recLen[i], slots + (g - 1) * 1024);
		else makeReply(w, (uint16_t)i, 0, 0, slots + (g - 1) * 1024);
		out |= (uint16_t)(1u << g);
	}
	return out;
}

// -------------------------------------------------------------------------------------------------------------- the connection

int wdMakeAuthRequest(const WdPeers *w, const uint8_t *mac, uint8_t *out)
{
	const int framelen = 24 + 6 + 4;
	uint8_t *h = chipHeader(out, w->channel, framelen);
	mgmtHeader(h, 0x00B0, w->bssid, mac, w->bssid);
	wr16le(h + 24, 0);   // open system
	wr16le(h + 26, 1);   // the first message
	wr16le(h + 28, 0);
	memset(h + 30, 0, 4);
	return 12 + framelen;
}

int wdMakeAssocRequest(const WdPeers *w, const uint8_t *mac, uint8_t *out)
{
	static const uint8_t ies[] = { 0x00, 0x00,                       // any network name
	                               0x01, 0x02, 0x82, 0x84 };         // 1 and 2 Mbit/s
	const int framelen = 24 + 4 + (int)sizeof ies + 4;
	uint8_t *h = chipHeader(out, w->channel, framelen);
	mgmtHeader(h, 0x0000, w->bssid, mac, w->bssid);
	wr16le(h + 24, 0x0021);
	wr16le(h + 26, 0x0001);
	memcpy(h + 28, ies, sizeof ies);
	memset(h + 28 + sizeof ies, 0, 4);
	return 12 + framelen;
}

int wdMakeDeauth(const WdPeers *w, const uint8_t *mac, uint8_t *out)
{
	const int framelen = 24 + 2 + 4;
	uint8_t *h = chipHeader(out, w->channel, framelen);
	mgmtHeader(h, 0x00C0, w->bssid, mac, w->bssid);
	wr16le(h + 24, 3);   // leaving the network
	memset(h + 26, 0, 4);
	return 12 + framelen;
}
