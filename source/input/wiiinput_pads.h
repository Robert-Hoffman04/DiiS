// The GameCube controller as DiiS reads it: the one in the console's first port, and with the "pads" part of libwiiinput built
// in (mk/wiiinput-pads.mk) also the ones on a GameCube controller adapter for Wii U and USB game controllers, which count as
// the same controller: what they press is pressed on it, and the stick that is pushed furthest moves.
#ifndef WIIINPUT_PADS_H
#define WIIINPUT_PADS_H

#include <gccore.h>

#ifdef DIIS_WIIINPUT_PADS

// As of the last wiiinput_scan(), like PAD_ButtonsHeld(0) and the rest.
u32 pad0Held();
u32 pad0Down();
s32 pad0StickX();
s32 pad0StickY();
s32 pad0SubStickX();
s32 pad0SubStickY();
u8 pad0TriggerL();
u8 pad0TriggerR();
// The motor of every one of them that has one.
void pad0Motor(bool on);

#else

static inline u32 pad0Held() { return PAD_ButtonsHeld(0); }
static inline u32 pad0Down() { return PAD_ButtonsDown(0); }
static inline s32 pad0StickX() { return PAD_StickX(0); }
static inline s32 pad0StickY() { return PAD_StickY(0); }
static inline s32 pad0SubStickX() { return PAD_SubStickX(0); }
static inline s32 pad0SubStickY() { return PAD_SubStickY(0); }
static inline u8 pad0TriggerL() { return PAD_TriggerL(0); }
static inline u8 pad0TriggerR() { return PAD_TriggerR(0); }
static inline void pad0Motor(bool on) { PAD_ControlMotor(0, on ? PAD_MOTOR_RUMBLE : PAD_MOTOR_STOP); }

#endif
#endif
