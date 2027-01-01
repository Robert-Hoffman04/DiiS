// A stand-in for melonDS's NDS class: only what Wifi.cpp calls. The scheduler and the interrupt go to DiiS (mwglue.cpp).
#ifndef MW_NDS_H
#define MW_NDS_H

#include <initializer_list>
#include "../types.h"
#include "SPI.h"

namespace melonDS
{
enum { Event_Wifi = 0 };
enum { IRQ_Wifi = 24 };

typedef void (*EventFunc)(void* self, u32 param);
#define MakeEventThunk(Class, Func) ([](void* s, u32 p) { ((Class*)s)->Func(p); })

class NDS
{
public:
    struct SPIHost
    {
        const Firmware& GetFirmware();
    } SPI;

    void* UserData = nullptr;
    int ConsoleType = 0;

    void RegisterEventFuncs(int id, void* self, std::initializer_list<EventFunc> funcs);
    void UnregisterEventFuncs(int id);
    void ScheduleEvent(int id, bool periodic, int delay, int funcid, u32 param);
    void CancelEvent(int id);
    void SetIRQ(int cpu, int irq);
};
}
#endif
