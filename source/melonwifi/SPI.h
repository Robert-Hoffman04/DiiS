// What Wifi.cpp asks of melonDS's firmware: the console type and the Wi-Fi channel tables, read from DiiS's firmware image.
#ifndef MW_SPI_H
#define MW_SPI_H

#include "../types.h"

namespace melonDS
{
class Firmware
{
public:
    enum FirmwareConsoleType : u8 { DS = 0xFF, DSLite = 0x20, DSi = 0x57, iQueDS = 0x43, iQueDSLite = 0x63 };

    struct Header
    {
        u8 ConsoleType;
        u8 RFChipType;
        struct { u8 InitialRF56Values[84]; } Type2Config;
        struct { u8 RFIndex1; u8 RFData1[14]; u8 RFIndex2; u8 RFData2[14]; } Type3Config;
    };

    const Header& GetHeader() const { return H; }
    void Load(const u8* image);      // from the firmware flash image (MMU.fw.data)

    Header H;
};
}
#endif
