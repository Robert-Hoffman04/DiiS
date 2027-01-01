# Extended Controller Pak — Interface Reference

Slot-2 accessory, GBA cartridge bus. No ROM, no boot code — pure
memory-mapped I/O sitting in GBA cart space. This document describes the
register interface as a homebrew/romhack developer would use it, not how
it's implemented on the emulator side.

## 1. Address space and ownership

Slot-2 devices sit in the GBA ROM window: `0x08000000`–`0x09FFFFFF`.
On real DS hardware this window is arbitrated between the ARM7 and ARM9
via `REG_EXMEMCNT` (`0x04000204`), bit 7 (`ARM7_OWNS_ROM`/`ARM7_OWNS_GBA_SLOT`
in libnds terms). Whichever CPU you intend to poll the pak from must own
the slot, same as for any other slot-2 accessory (Rumble Pak, Guitar
Grip, etc). If your code runs on ARM9 and the slot defaults to ARM7 (or
vice versa), clear/set that bit before touching the register block:

```c
// give ARM9 ownership of slot-2 (do this once, e.g. at startup)
REG_EXMEMCNT &= ~ARM7_OWNS_ROM;
```

All registers below are 16-bit. Use `vu16*` (volatile) accesses — these
are live hardware reads, not memory you can cache.

## 2. Register map

Base address: `0x08000000`

| Offset | Width | R/W | Name | Contents |
|---|---|---|---|---|
| `0x00` | 16-bit | R | `ID` | Fixed value `0xFACE`. Read this first to detect the pak. |
| `0x02` | 16-bit | R | `CTRL_TYPE` | Identifies the physical controller behind the pak (see §4) |
| `0x04` | 16-bit | R | `DS_BUTTONS` | Native-pad buttons plus stick clicks (see §3) |
| `0x06` | 16-bit | R | `LSTICK_X` | Left stick X, signed |
| `0x08` | 16-bit | R | `LSTICK_Y` | Left stick Y, signed |
| `0x0A` | 16-bit | R | `RSTICK_X` | Right stick X, signed |
| `0x0C` | 16-bit | R | `RSTICK_Y` | Right stick Y, signed |
| `0x0E` | 16-bit | R | `LTRIG` | Left analog trigger, unsigned |
| `0x10` | 16-bit | R | `RTRIG` | Right analog trigger, unsigned |
| `0x12` | 16-bit | W | `RUMBLE` | Write nonzero to start rumble, `0x0000` to stop |

Any offset outside this table reads back as `0xFFFF` and ignores writes.

These offsets aren't guaranteed to stay put across future revisions of
this document while the pak is still homebrew-only and unreleased —
always compile against the current header/offsets rather than hardcoding
values from memory.

Every register from `CTRL_TYPE` onward is at a **fixed address
regardless of controller type**. If the connected controller doesn't
have a given input (e.g. a right stick on a bare Wiimote), that
register simply reads back `0x0000` — you don't need to relocate
anything based on `CTRL_TYPE`, only decide whether to trust/use a given
field.

## 3. `DS_BUTTONS` bit layout

This combines a straight mirror of the native NDS pad buttons
(`REG_KEYINPUT`/`REG_KEYXY` in libnds terms) with the two stick-click
buttons that have no native-pad equivalent — one register instead of
two, since there was no real reason to split them. The mirrored bits
carry no new information; the stick-click bits do.

| Bit | Meaning |
|---|---|
| 0 | A |
| 1 | B |
| 2 | X |
| 3 | Y |
| 4 | L |
| 5 | R |
| 6 | Start |
| 7 | Select |
| 8 | Up |
| 9 | Down |
| 10 | Left |
| 11 | Right |
| 12 | Left stick click (L3) |
| 13 | Right stick click (R3) |
| 14–15 | Reserved, read as 0 |

Bit set = pressed (note this is the opposite polarity from the real
`KEYINPUT` register, which is active-low — this field is active-high
throughout). This is a live snapshot, not an edge-triggered event —
you're responsible for your own press/release edge detection by
comparing against the previous frame's value, same as `keysDown()` /
`keysUp()` wrap `keysHeld()` for the native pad.

Bits 0–11 always exactly match what you'd read from the native pad at
the same instant — this register doesn't add any new capability there,
it's purely for convenience of having a single read path. If you're
already reading `keysHeld()` for those buttons, there's no reason to
also read them here; pick one. Bits 12–13 (stick clicks) are the only
part of this register with information the native pad can't give you.

Not every controller type has physical stick-click buttons — see §4.
Where they don't exist, bits 12–13 just read as 0, same as any other
unsupported field.

## 4. `CTRL_TYPE` values and per-type field support

`CTRL_TYPE` tells you which physical controller is behind the pak, so
you can decide which fields to trust and how to interpret them. This is
informational only — every register still lives at the fixed address
given in §2 no matter what `CTRL_TYPE` reports.

| Value | Controller |
|---|---|
| `0x0000` | Unknown / not reported |
| `0x0001` | Standard (Xbox-style dual-stick) |
| `0x0002` | GameCube controller |
| `0x0003` | Wiimote (no extension) |
| `0x0004` | Wiimote + Nunchuck |
| `0x0005` | Wii Classic Controller Pro |

Field support per type — anything listed "—" reads as `0x0000` and
should be ignored:

| Field | Standard | GameCube | Wiimote | Wiimote+Nunchuck | Classic Ctrl Pro |
|---|---|---|---|---|---|
| `DS_BUTTONS` bits 0–11 (native buttons) | ✓ | ✓ | ✓ | ✓ | ✓ |
| `DS_BUTTONS` bits 12–13 (stick clicks) | ✓ | — | — | — | — |
| `LSTICK_X/Y` | ✓ | ✓ (main stick) | — | ✓ (Nunchuck stick) | ✓ (left stick) |
| `RSTICK_X/Y` | ✓ | ✓ (C-stick) | — | — | ✓ (right stick) |
| `LTRIG` | ✓ analog | ✓ analog | — | — | pseudo-analog, see below |
| `RTRIG` | ✓ analog | ✓ analog | — | — | pseudo-analog, see below |

**Pseudo-analog triggers (Classic Controller Pro):** the Pro's shoulder
buttons are digital-only — there's no physical potentiometer like on a
GameCube pad or the original (non-Pro) Classic Controller. For
compatibility with games that read `LTRIG`/`RTRIG` as a simple analog
value and threshold it (e.g. "`> 16000` = pressed", as in the example in
§8), a Classic Controller Pro reports these as binary: `0x0000`
released, `0x7FFF` (max) pressed — never anything in between. Games
that only threshold the value work unmodified. Games that want true
pressure sensitivity should check for `CTRL_TYPE == 0x0005` first and
know not to expect real analog resolution from this controller.

## 5. Stick and trigger value ranges

- `LSTICK_X` / `LSTICK_Y` / `RSTICK_X` / `RSTICK_Y`: signed 16-bit,
  range `-32768`..`32767`. Center (rest position) is `0`. Positive X is
  right, positive Y is... whichever direction the underlying controller
  reports as positive — verify against your target controller if it
  matters, or normalize in your own code.
- `LTRIG` / `RTRIG`: unsigned, range `0` (released) to `32767` (fully
  pressed). These are not clamped to a smaller range — treat them as a
  full-resolution analog value if your game wants pressure sensitivity,
  or threshold them yourself (e.g. `> 16000` = "pressed") if you just
  want a digital trigger.

There is no built-in dead zone. If your stick idles at a small nonzero
value due to controller drift, handle that in your own input code the
same way you would for any analog stick.

## 6. Detection

Always check for presence before relying on any other register — the
pak may not be inserted, in which case slot-2 reads are undefined (or
return whatever else is in slot-2, if something else is plugged in).

```c
#define EXTCTRL_BASE ((vu16*)0x08000000)

bool extctrl_isPresent(void)
{
    return EXTCTRL_BASE[0] == 0xFACE;
}
```

Call this once at startup (or whenever you want to re-check, e.g. if
your UI lets players hot-swap accessories) and fall back to native
D-Pad/button controls if it returns false.

## 7. Reading inputs

```c
typedef struct {
    u16   ctrlType;
    u16   dsButtons;
    bool  lstickClick, rstickClick;
    s16   lstickX, lstickY;
    s16   rstickX, rstickY;
    u16   ltrig, rtrig;
} ExtCtrlState;

void extctrl_poll(ExtCtrlState* out)
{
    out->ctrlType  = EXTCTRL_BASE[1]; // offset 0x02
    out->dsButtons = EXTCTRL_BASE[2]; // offset 0x04

    out->lstickClick = out->dsButtons & (1 << 12);
    out->rstickClick = out->dsButtons & (1 << 13);

    out->lstickX = (s16)EXTCTRL_BASE[3];
    out->lstickY = (s16)EXTCTRL_BASE[4];
    out->rstickX = (s16)EXTCTRL_BASE[5];
    out->rstickY = (s16)EXTCTRL_BASE[6];

    out->ltrig = EXTCTRL_BASE[7];
    out->rtrig = EXTCTRL_BASE[8];
}
```

Note the array is indexed by 16-bit word, not by byte offset —
`EXTCTRL_BASE[3]` is byte offset `0x06`, `EXTCTRL_BASE[4]` is `0x08`,
and so on. Call `extctrl_poll()` once per frame, same place you'd call
`scanKeys()`.

## 8. Rumble

```c
void extctrl_setRumble(bool on)
{
    EXTCTRL_BASE[9] = on ? 0xFFFF : 0x0000; // offset 0x12
}
```

This is write-only and has no readback — don't try to read `RUMBLE`
back to check state; track it yourself in your own code if you need to
know whether it's currently active. Behaves identically to driving a
real Rumble Pak: nonzero starts it, zero stops it, and it stays in
whatever state you last set it to (it does not auto-timeout).

## 9. Typical per-frame usage

```c
ExtCtrlState pad;
bool hasExtCtrl = extctrl_isPresent();

while (1) {
    scanKeys(); // still poll native buttons normally

    if (hasExtCtrl) {
        extctrl_poll(&pad);

        // example: read everything from the pak alone, including the
        // buttons that also exist on the native pad -- handy if this
        // input path is meant to fully replace scanKeys() rather than
        // supplement it
        bool aPressed = pad.dsButtons & (1 << 0);

        // example: analog movement from the left stick
        moveDx = pad.lstickX / 4096; // scale to your own units
        moveDy = pad.lstickY / 4096;

        // example: camera/aim from the right stick
        aimDx = pad.rstickX / 4096;
        aimDy = pad.rstickY / 4096;

        // example: charge attack from a trigger -- works on every type,
        // since pseudo-analog triggers (Classic Controller Pro) still
        // cross this threshold when pressed, even without real pressure
        // sensitivity in between
        if (pad.rtrig > 16000) chargeAttack();

        // example: only treat the trigger as continuously variable
        // (e.g. driving throttle) if the controller actually supports it
        if (pad.ctrlType != 0x0005) // not Classic Controller Pro
            throttle = pad.rtrig / 32767.0f;

        extctrl_setRumble(pad.rtrig > 30000);
    } else {
        // fall back to native D-Pad / button scheme
    }

    swiWaitForVBlank();
}
```

## 10. Things this interface will never give you

- No haptic feedback intensity levels — rumble is on/off only, not
  variable strength, regardless of what the underlying host controller
  supports.
- No *precise* controller identification beyond the five types in
  `CTRL_TYPE` — you can't tell, say, a third-party Xbox-style pad from
  an official one, only which of the five general layouts applies.
- No save/config state stored on the accessory itself.
- No hotplug interrupt/event — if you want to support inserting the pak
  mid-session, you have to poll `ID` yourself on whatever cadence makes
  sense for your game (e.g. once per second, or once per scene load).

## 11. In DiiS

- The player turns it on per game: **Slot-2 accessory** > **Controller Pak**.
- Stick directions: positive X is right, positive Y is **down**.
- `CTRL_TYPE` is `2` (GameCube), `3` (Wiimote), `4` (Wiimote + Nunchuk) or `5` (Classic Controller).
- Stick clicks (`DS_BUTTONS` bits 12-13) are always 0: none of these controllers has them.
- `DS_BUTTONS` bits 0-11 are the DS buttons after the player's button assignments.
- Classic Controller triggers are off or full.
- Code: [`source/addons/extController.cpp`](../source/addons/extController.cpp).
