/*  This file is part of DiiS (DeSmuMEWii), GPLv3, like the files beside it (they are melonDS's Wifi.cpp and WifiAP.cpp, GPLv3). */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "mw.h"
#include "NDS.h"
#include "mw_chip.h"
#include "Platform.h"
#include "Savestate.h"
#include "../armcpu.h"
#include "../registers.h"
#include "../MMU.h"
#include "../net/hostnet.h"
#include "../net/mplink.h"
#include "../net/wdlink.h"
#include "../NDSSystem.h"
#ifdef GEKKO
#   include <network.h>
#endif

// NDSSystem.cpp: the sequencer item that calls mwEvent()
void NDS_WifiSchedule(bool on, u64 timestamp);
u64 NDS_WifiTimer();

using namespace melonDS;

namespace
{
NDS g_nds;
Wifi *g_wifi;
Firmware g_fw;
bool g_netUp;
MpLink g_mp;          // "wifi = local": the other console
bool g_mpUp;
#ifdef GEKKO
WdLink g_wd;          // "wifi = ds": real DSes, through the Wii's own radio
#endif
bool g_wdUp;

struct Ev { EventFunc fn; void *self; u64 time; bool active; } g_ev;

u32 nowMs() { return (u32)(NDS_WifiTimer() / 67028); }
}

// -------------------------------------------------------------------------------------------------------------- the NDS stand-in

void Firmware::Load(const u8* img)
{
    memset(&H, 0, sizeof(H));
    H.ConsoleType = img[0x1D];
    H.RFChipType = img[0x40];
    memcpy(H.Type2Config.InitialRF56Values, img + 0xF2, 84);
    // Type 3 (the DS Lite): RF index 1, data 1 (14), index 2, data 2 (14) from 0x116
    H.Type3Config.RFIndex1 = img[0x116];
    memcpy(H.Type3Config.RFData1, img + 0x117, 14);
    H.Type3Config.RFIndex2 = img[0x125];
    memcpy(H.Type3Config.RFData2, img + 0x126, 14);
}

const Firmware& NDS::SPIHost::GetFirmware()
{
    if (MMU.fw.data) g_fw.Load(MMU.fw.data);
    return g_fw;
}

void NDS::RegisterEventFuncs(int, void* self, std::initializer_list<EventFunc> funcs)
{
    g_ev.self = self; g_ev.fn = *funcs.begin(); g_ev.active = false;
}
void NDS::UnregisterEventFuncs(int) { g_ev.active = false; NDS_WifiSchedule(false, 0); }

// delay is in ARM7 cycles (33.5 MHz); DiiS's timer runs at twice that. periodic: from when the last one was due, not from now
void NDS::ScheduleEvent(int, bool periodic, int delay, int, u32)
{
    g_ev.time = (periodic ? g_ev.time : NDS_WifiTimer()) + (u64)delay * 2;
    g_ev.active = true;
    NDS_WifiSchedule(true, g_ev.time);
}
void NDS::CancelEvent(int) { g_ev.active = false; NDS_WifiSchedule(false, 0); }
void NDS::SetIRQ(int, int irq) { NDS_makeIrq(ARMCPU_ARM7, irq); }

void mwEvent()
{
    NDS_WifiSchedule(false, 0);
    if (!g_wifi || !g_ev.active) return;
    g_ev.fn(g_ev.self, 0);
}

// -------------------------------------------------------------------------------------------------------------- the platform

namespace melonDS { namespace Platform {

void Log(LogLevel, const char*, ...) {}

// local wireless: the frames to and from the other console (net/mplink.cpp)
void MP_Begin(void*) { if (g_mpUp) g_mp.begin(); }
void MP_End(void*) { if (g_mpUp) g_mp.end(); }
// "wifi = ds" answers the same calls from net/wdlink.h; the game only hosts there, so there is no host's command to wait for
#ifdef GEKKO
#   define WD_OR(call, other) (g_wdUp ? g_wd.call : (other))
#else
#   define WD_OR(call, other) (other)
#endif
int MP_SendPacket(u8* data, int len, u64 ts, void*) { return g_mpUp ? g_mp.sendPacket(0, data, len, ts) : WD_OR(sendPacket(0, data, len, ts), 0); }
int MP_RecvPacket(u8* data, u64* ts, void*) { return g_mpUp ? g_mp.recvPacket(data, ts, false) : WD_OR(recvPacket(data, ts), 0); }
int MP_SendCmd(u8* data, int len, u64 ts, void*) { return g_mpUp ? g_mp.sendPacket(1, data, len, ts) : WD_OR(sendPacket(1, data, len, ts), 0); }
int MP_SendReply(u8* data, int len, u64 ts, u16 aid, void*) { return g_mpUp ? g_mp.sendPacket(2 | ((u32)aid << 16), data, len, ts) : 0; }
int MP_SendAck(u8* data, int len, u64 ts, void*) { return g_mpUp ? g_mp.sendPacket(3, data, len, ts) : 0; }
int MP_RecvHostPacket(u8* data, u64* ts, void*) { return g_mpUp ? g_mp.recvHostPacket(data, ts) : 0; }
u16 MP_RecvReplies(u8* data, u64 ts, u16 aidmask, void*) { return g_mpUp ? g_mp.recvReplies(data, ts, aidmask) : WD_OR(recvReplies(data, ts, aidmask), 0); }

int Net_SendPacket(u8* data, int len, void*)
{
    if (!g_netUp || len < 14) return 0;
    hostnetFromGuest(data, (u32)len);
    return len;
}

int Net_RecvPacket(u8* data, void*)
{
    if (!g_netUp) return 0;
    static u32 lastPoll;
    const u32 now = nowMs();
    if (now != lastPoll) { lastPoll = now; hostnetPoll(now); }
    u32 n = 2048;
    return hostnetToGuest(data, &n) ? (int)n : 0;
}

}}

// -------------------------------------------------------------------------------------------------------------- DiiS's side

bool mwActive() { return g_wifi != NULL; }

bool mwInit()
{
    if (g_wifi) return true;
#ifdef GEKKO
    // the radio is either the network's or the DS link's (wifi = ds)
    if (CommonSettings.wifi.mode != 3)
    {
        static bool tried = false, ok = false;
        if (!tried) { tried = true; ok = net_init() >= 0; }
        if (!ok) { printf("wifi: the Wii's network did not start\n"); return false; }
    }
#endif
    if (CommonSettings.wifi.mode == 3)
    {
#ifdef GEKKO
        g_wdUp = g_wd.open();
#endif
        if (!g_wdUp) { printf("wifi: the DS link did not start\n"); return false; }
    }
    else if (CommonSettings.wifi.mode == 2)
    {
        // which of the two consoles is 0 and which is 1 has to come out the same on both: the lower port, and with equal ports
        // the lower address
        const u32 lp = CommonSettings.wifi.listenPort, pp = CommonSettings.wifi.peerPort;
        u32 myIp = 0;
#ifdef GEKKO
        myIp = ntohl(net_gethostip());
#endif
        const int id = lp != pp ? (lp < pp ? 0 : 1) : (myIp < CommonSettings.wifi.peerIp ? 0 : 1);
        g_mpUp = CommonSettings.wifi.peerIp != 0 && g_mp.open((u16)lp, CommonSettings.wifi.peerIp, (u16)pp, id);
        if (!g_mpUp) printf("wifi: local wireless did not start (peer address, or port %u busy)\n", lp);
    }
    else
        g_netUp = hostnetInit(CommonSettings.wifi.dns);
    g_wifi = new Wifi(g_nds);
    g_wifi->Reset();
    return true;
}

void mwShutdown()
{
    if (g_wifi) { delete g_wifi; g_wifi = NULL; }
    if (g_netUp) hostnetShutdown();
    g_netUp = false;
    if (g_mpUp) g_mp.close();
    g_mpUp = false;
#ifdef GEKKO
    if (g_wdUp) g_wd.close();
#endif
    g_wdUp = false;
}

void mwReset()
{
    if (!g_wifi) return;
    if (g_netUp) hostnetReset();
    g_wifi->Reset();
}

// POWCNT2 bit 1 switches the chip on; nothing watches that register, so it is read where the chip is touched and at each clock tick
static void powerCheck()
{
    g_wifi->SetPowerCnt(T1ReadLong(MMU.ARM7_REG, 0x304));
}

u16 mwRead16(u32 adr)
{
    powerCheck();
    if (!(T1ReadLong(MMU.ARM7_REG, 0x304) & 2)) return 0;
    return g_wifi->Read(adr);
}

void mwWrite16(u32 adr, u16 val)
{
    powerCheck();
    if (!(T1ReadLong(MMU.ARM7_REG, 0x304) & 2)) return;
    g_wifi->Write(adr, val);
}

void mwSavestate(EMUFILE *os)
{
    if (!g_wifi) return;
    Savestate file(os, true);
    g_wifi->DoSavestate(&file);
    const u8 on = g_ev.active ? 1 : 0;
    os->fwrite(&on, 1);
    write64le(g_ev.time, os);
}

bool mwLoadstate(EMUFILE *is, int size)
{
    const s32 start = is->ftell();
    if (g_wifi)
    {
        Savestate file(is, false);
        g_wifi->DoSavestate(&file);
        u8 on = 0; is->fread(&on, 1);
        u64 t = 0; read64le(&t, is);
        if (file.Error || is->fail()) return false;
        g_ev.time = t; g_ev.active = on != 0;
        NDS_WifiSchedule(g_ev.active, g_ev.time);
    }
    while (is->ftell() - start < size) is->fgetc();
    return !is->fail();
}
