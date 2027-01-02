/*  Copyright (C) 2026 DiiS contributors

    This file is part of DiiS.

    DiiS is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.
*/

// A small user-mode network for the DS's Wi-Fi: the DS thinks it is on an access point's LAN (192.168.76.0/24, the DS is .20, the
// "router" is .1), and this turns its Ethernet frames into ordinary host sockets, the way a home router's NAT would. There is no
// packet capture and no raw socket, so it runs on the Wii's own IOS sockets.
//   ARP       answered for every address but the DS's own
//   DHCP      hands the DS its address, the router and a DNS server
//   ICMP      echo requests are answered (nothing is sent out)
//   UDP       one host socket per DS port, shared by all its destinations; replies keep the sender's real address
//   TCP       every connection is proxied: the DS's handshake is answered once the host's connect() succeeded, data is relayed,
//             lost segments are sent again. No options are used but the MSS.
// The caller feeds frames in with hostnetFromGuest(), takes frames out with hostnetToGuest() and calls hostnetPoll() about every
// 5 to 20 ms.
#ifndef DIIS_HOSTNET_H
#define DIIS_HOSTNET_H

#include <stdint.h>

enum { HOSTNET_MAX_FRAME = 1536 };

// dns: the DNS server the DS is told to use, as a host-order IPv4 address; 0 is 8.8.8.8
bool hostnetInit(uint32_t dns);
void hostnetShutdown();
void hostnetReset();                                  // drops every connection (the DS was reset)

void hostnetFromGuest(const uint8_t *frame, uint32_t len);      // an Ethernet frame the DS sent
bool hostnetToGuest(uint8_t *frame, uint32_t *len);             // the next frame for the DS, if any; len is in/out (buffer size, frame size)
void hostnetPoll(uint32_t nowMs);                          // moves data between the host sockets and the frame queue

uint32_t hostnetGuestIp();
uint32_t hostnetGatewayIp();
const uint8_t *hostnetGatewayMac();

// counters for tests and the log
struct HostnetStats { uint32_t tcpOpened, tcpClosed, udpSent, udpRecv, dhcpAcks, arpReplies, dropped; };
const HostnetStats &hostnetStats();

#endif
