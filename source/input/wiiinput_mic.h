// A real microphone for the DS's (libwiiinput's USB microphones and Wii Speak), built in by mk/wiiinput-usbmic.mk and -wiispeak.mk. The blow button
// stays: it makes the sound of blowing whether or not there is a microphone.
#ifndef WIIINPUT_MIC_H
#define WIIINPUT_MIC_H

#include <gctypes.h>

#if defined(DIIS_WIIINPUT_WIISPEAK) || defined(DIIS_WIIINPUT_USBMIC)

// Looks for a microphone and starts it: a USB audio class microphone, else a Wii Speak when DiiS/pmic_firm.bin (Nintendo's firmware for it) is on the SD card. Does nothing while one is running, or if it looked less than a few seconds ago. Called when
// a game starts, so a microphone is plugged in before it.
void wiiinputMicOpen();
void wiiinputMicClose();
bool wiiinputMicLive();
// Its name, for the log: "" without one.
const char *wiiinputMicName();
// What the microphone says at the emulated time `now` (nds_timer): 12 bits, 0x800 = silence.
u16 wiiinputMicSample(u64 now);

#else

static inline void wiiinputMicOpen() {}
static inline void wiiinputMicClose() {}
static inline bool wiiinputMicLive() { return false; }
static inline const char *wiiinputMicName() { return ""; }
static inline u16 wiiinputMicSample(u64) { return 0x800; }

#endif
#endif
