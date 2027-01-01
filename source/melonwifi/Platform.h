// The platform functions Wifi.cpp and WifiAP.cpp call; mwglue.cpp has them.
#ifndef MW_PLATFORM_H
#define MW_PLATFORM_H

#include "../types.h"

namespace melonDS
{
namespace Platform
{
enum LogLevel { Debug, Info, Warn, Error };
void Log(LogLevel level, const char* fmt, ...);

// local multiplayer (DS to DS): not there yet, nothing is ever sent or received
void MP_Begin(void* userdata);
void MP_End(void* userdata);
int MP_SendPacket(u8* data, int len, u64 timestamp, void* userdata);
int MP_RecvPacket(u8* data, u64* timestamp, void* userdata);
int MP_SendCmd(u8* data, int len, u64 timestamp, void* userdata);
int MP_SendReply(u8* data, int len, u64 timestamp, u16 aid, void* userdata);
int MP_SendAck(u8* data, int len, u64 timestamp, void* userdata);
int MP_RecvHostPacket(u8* data, u64* timestamp, void* userdata);
u16 MP_RecvReplies(u8* data, u64 timestamp, u16 aidmask, void* userdata);

// the internet side: Ethernet frames, to and from net/hostnet.cpp
int Net_SendPacket(u8* data, int len, void* userdata);
int Net_RecvPacket(u8* data, void* userdata);
}
}
#endif
