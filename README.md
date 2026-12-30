<p align="center">
  <img src="res/logo.svg" alt="DiiS logo" width="480">
</p>

# DiiS
DiiS is a homebrew DS emulator for the Wii, based on the original port of [DeSmuMEWii](https://github.com/bd452/desmumewii) but 5 to 10 times faster. It also plays GBA games.

Most of the games tested so far reach full speed on a real Wii; very busy scenes, such as crowded Mario Kart DS races, can still dip ([see the benchmarks](BENCHMARKS.md)). DiiS is still a pre-release, so expect some games to have problems.

## Requirements
 
- A Wii with the Homebrew Channel installed, or Dolphin
  with a Wii SD card configured
- An SD card (or attached USB storage)
- Your own legally-dumped DS ROM(s)
- Your own DS BIOS and firmware dumps (optional, improves compatibility)

## Features
- Nintendo DS emulation with ARM7 and ARM9 JIT recompilers
- Hardware-accelerated 3D rendering on the Wii GPU
- GBA games, tested in depth with The Minish Cap and Pokémon Ruby
- Save states, and battery saves that survive a power cut
- Thirteen screen layouts: both screens, one at twice the size, or a large one with the other small beside it or over a corner
- Wiimote, Nunchuk, Classic Controller, and GameCube controller input
- A menu during the game: save states, screen layout, settings, reset, quit
- A button that blows into the DS microphone
- Cheat codes for DS games (Action Replay), from your own list or a flash cart database
- Optional double 3D resolution for DS games
- Optional screen borders: a DS or GBA around the picture, with buttons that save and load a state
- Optional 240p output for CRT TVs, for everything or per game

## Planned Features
- ~~Per-Game settings~~
- ~~Better UI~~
- ~~GBA compatibility~~
- Better overall performance
- ~~Enhanced 3D resolution options~~
- Prebuilt Channel WAD
- ~~[Controller Pak](#controller-pak)~~

## Installation
 
1. Download the zip from the [latest release](https://github.com/Robert-Hoffman04/DiiS/releases/latest) and
   extract it to the root of your SD card. It puts DiiS in `apps/DiiS/`, where the Homebrew Channel
   finds it. If you build DiiS yourself, copy the `.dol` to `sd:/apps/DiiS/boot.dol`. If you're
   running under Dolphin instead of real hardware, point Dolphin at the
   `.dol`/`.elf` directly (see `run.sh` for a scripted example using the
   Dolphin flatpak).
2. Put your ROMs (`.nds` and `.gba`) in a folder on the SD card or USB
   storage. DiiS looks in `sd:/ROMS/DS/` and `sd:/DS/ROMS/` out of the box;
   any other folder can be added in **Settings > ROM folders**.
3. If you have real DS BIOS dumps, name them exactly `biosnds7.rom` and
   `biosnds9.rom` and place them in `DS/BIOS/` on the device DiiS starts from
   (`sd:/DS/BIOS/` normally). Without them, DiiS falls back to internal HLE
   BIOS/firmware, which works for most games but not all.
4. DiiS keeps its own files in `DiiS/` on the device it starts from:
```
   DiiS/config.ini                 - settings and the ROM folder list
   DiiS/library.cache              - so the library doesn't re-read every ROM on each start
   DiiS/games/<id> <title>/        - one folder per game: battery save, save states,
                                     per-game settings
   DiiS/crash.txt                  - written if a game freezes; attach it when you report the freeze
```
   Saves from older versions in `sd:/DS/SAVES/` are moved into the game's
   folder the first time you play it.

## Usage
 
### Starting a game
 
DiiS opens on the **Library**: an icon grid of every game in your ROM
folders, filtered by All / DS / GBA. Pick a game to see its details, then
**Play**, or **Load state** to jump straight into one of its save states.

- **Settings** (top right) sets the defaults for every game: CPU emulation
  (**JIT**, the default and fastest, or **Interpreter**, slower, for
  troubleshooting a game the JIT gets wrong) and render mode (**GxFast**,
  **GxAccurate** or **Software**). It also manages the ROM folders (Add folder,
  Remove, include subfolders, Rescan) and has the About screen.
- **DS timing** (Settings and per game): **Exact** is the default. **Relaxed** is
  faster, but a timing-sensitive game could misbehave with it.
- **3D at 30 fps** (Settings and per game): **Off** by default. **When slow** draws
  every other 3D frame while the game runs below full speed. Game logic, sound and
  2D stay at full rate. It helps games with 60 fps 3D, such as Mario Kart DS.
- **3D resolution** (Settings and per game): **Normal** by default. **Double** draws the 3D
  picture of DS games with up to twice the pixels in each direction. It needs the GxFast render
  mode and a screen layout with an enlarged screen (Top only, Bottom only, Stacked big, Side big,
  Top full, Bottom full, and the large screen of the small and inset layouts); in the others nothing changes. 2D graphics stay as they are. It costs
  graphics chip time, so heavy scenes, such as crowded Mario Kart DS races, run slower with it.
- **Screen border** (Settings and per game): **Silver** (light grey) by default. It draws a console around the
  picture, a DS for DS games and a GBA for GBA games. **Dark grey** and **Purple** are other colours, **No outline** turns it
  off. See [Screen borders](#screen-borders).
- **240p (CRT TV)** (Settings and per game): **Off** by default. See [240p for CRT TVs](#240p-for-crt-tvs).
- **Slot-2 accessory** (per game, DS only): what is plugged into the GBA slot. **None** by default.
  **Controller Pak** gives games made for it both sticks and analog triggers. See [Controller Pak](#controller-pak).
- **Game settings** on a game's page overrides these settings for
  just that game; "Default" follows Settings.

| Action | Control |
|---|---|
| Move selection | D-pad / stick, or point with the Wiimote |
| Scroll a list by pointing | Point at the orange bar on its right, hold A and move up or down |
| Select | A |
| Back | B |
| Quit to loader | HOME, or console Reset / Power |

### In-game controls

These are the default buttons. To change them see [Changing the buttons](#changing-the-buttons).

| DS | GameCube controller | Classic Controller | Wiimote + Nunchuk |
|---|---|---|---|
| A / B | A / B | A / B | C / Z |
| X / Y | X / Y | X / Y | - |
| Control Pad | Control Stick | Left stick | Nunchuk stick |
| L / R | L / R | L / R (fully pressed) | - |
| Start / Select | Start / D-pad Right | Plus / D-pad Right or Minus | - |
| Touch screen | Z, at the cursor (C-Stick moves it) | ZL or ZR, at the cursor (right stick moves it) | A, at the pointer |
| Blow into the microphone | Hold D-pad Down | Hold D-pad Down | Hold B |

The Classic Controller (also the Pro) works exactly like a GameCube controller, with ZL and ZR both as Z.
Without one, the Wiimote's D-pad also moves the touch cursor. Games that need X, Y, L, R, Start or
Select need a Classic or GameCube controller. In the layouts that hide the bottom screen (Top only, Top full)
there is no touch.

There is no voice input: the microphone button only makes the sound of someone blowing.

### Changing the buttons

Open **Controls** in **Settings**, on a game's page in the library, or in the menu during a game. It shows what every button does.

1. Choose the controller: GameCube, Classic, Wiimote alone, or Wiimote + Nunchuk. The one in your hand is shown first.
2. Go to a line, press A, then press the new button. Without a press nothing changes after 5 seconds.
3. If that button was already used, the two swap. The second line says what moved.
4. **Touch** and **Hold for the hotkeys** are both on Z (ZL and ZR). If you give one of them a button that is in use, DiiS asks:
   **Move both**, or **Only this one**. With "Only this one" the other stays where it is, and what was on the new button has none until you
   give it one. On a Classic Controller you can also split them without losing a button: ZL for one, ZR for the other.

- X (Wiimote: 1) takes the button away from a line, so that it has none.
- **Buttons for**, during a game and on a game's page: **All games**, or **This game only**. A game's own buttons win over those for
  all games. What you change on a game's page in the library is always for that game only.
- **Back to default** is at the end of the list, and is for the controller shown.
- The sticks and the pointer cannot be changed. You can put the Control Pad on buttons as well.
- The menu stays reachable: HOME always opens it. With a GameCube or Classic Controller the hold button and Start do. If one
  of these two has no button, Z (ZL or ZR) and Start open it.
- With a Classic Controller plugged in, the buttons on the Wiimote itself follow **Wiimote alone**.
- The buttons in DiiS's own menus never change.

### The menu during a game

| | GameCube controller | Classic Controller | Wiimote |
|---|---|---|---|
| Open or close the menu | Hold Z, press Start | HOME, or hold ZL or ZR and press Plus | HOME |

The game stops while the menu is open. It is operated like the library: D-pad, stick or
pointer, A selects, B goes back.

- **Resume**
- **Save state** / **Load state** - ten slots, with their dates
- **Screen layout** - DS games; the picture behind the menu changes at once.
  Top only and Bottom only show every DS pixel as 2x2 pixels, like GBA games.
  **Top + small** and **Bottom + small** show that screen large and the other one small beside it. **Top, inset** and **Bottom, inset**
  fill the picture with that screen and put the other one small over a corner. The pointer works on the bottom screen in all four, large or small.
  In Bottom, inset you can also touch what lies under the small picture
- **Settings** - DS timing, 3D at 30 fps, 3D resolution, screen border, 240p, render mode, CPU,
  frame skip, FPS display, touch cursor and slot-2 accessory. They work at once, without a restart, and are kept for this game
- **Cheats** - DS games; see [Cheats](#cheats)
- **Controls** - what every button does, and [changing it](#changing-the-buttons)
- **Reset game**, **Quit to library** and **Quit DiiS** - ask first. If the game is writing its
  save, DiiS lets it finish (up to 10 seconds)

### 240p for CRT TVs

**240p (CRT TV)** sends 240 lines instead of 480, as old consoles did: real scanlines, no flicker, and every line of the game
is one line on the TV. The library and the menus are just as sharp in it.

- In **Settings** it is for everything: the library, all menus and all games.
- On a game's page, or in Settings of the menu during a game, it is for that game only: **Default** (what Settings says), **Off** or **On**.
- The TV blinks when it changes. That happens only where the library and a game are not set the same.

Many newer TVs and HDMI adapters show nothing in 240p. So DiiS asks "Can you see this?" when you turn it on, and turns it off
again after 10 seconds without a "Yes".

**No picture when you start DiiS** (another TV, for example)? Hold **B** on the controller while DiiS starts, and keep holding it until you see the
library. That turns 240p off in Settings. A game that is set to **On** itself stays On.

About the games:

- DS games have seven layouts there, and D-pad Up (Wiimote: 2) goes through them. GBA games have one. Your normal layout is kept for when 240p is off.
  - **Screen 1** (top) and **Screen 2** (bottom): one screen in its right shape.
  - **1 next to 2**: both, the same size, each narrower than its right shape.
  - **1 + narrow 2** and **2 + narrow 1**: one large screen, a little narrower than its right shape, and the other one beside it, squeezed
    sideways. Both have all their lines, so text stays readable.
  - **1, inset 2** and **2, inset 1**: one large screen in its right shape, and the other one small over its corner, half beside it. The small one
    has half its lines, each the mean of two; fine text on it is hard to read.
- [Screen borders](#screen-borders) work with Screen 1, Screen 2 and GBA games. The layouts with both screens leave no room for one.
- Double 3D resolution does nothing in 240p. Its setting is grey, and comes back when 240p is off.
- It is always 60 Hz, also on European Wiis.
- It has not been tested on a real CRT yet. If you have one, please report what you see.

### Screen borders

With **Screen border** set to a colour, the black area around the game shows a console. DS games have one in the layouts
Stacked, Stacked gap, Side by side, Top only and Bottom only, and in Screen 1 and Screen 2 of [240p](#240p-for-crt-tvs).
The big, full, small and inset layouts leave no room for one.
The game's own picture does not change. The FPS display is smaller, so that it stays off the picture.

Two buttons on the console work: **SAVE** and **LOAD**. They use slot 0, like the hotkeys. Loading always asks first, and
saving asks before it replaces a state.

| | GameCube or Classic Controller | Wiimote |
|---|---|---|
| Move the cursor onto the button | C-Stick / right stick | Point at it, or D-pad |
| Press it | Z | A |

- The button lights up under the cursor. It works when you let go; move off it first to change your mind.
- In GBA games, in Top only and in Screen 1 there is normally no cursor. It appears when you move it and hides again after 3 seconds.
- Nothing you press on the console reaches the game as a touch.

### Cheats

DS games can use **Action Replay DS** codes. **Cheats can damage your saves**: a code for another
version of a game, or one switched on at the wrong moment, may break the game or what it
saves. Copy `save.dsv` from the game's folder first.

DiiS comes without any cheats. It looks for two kinds of files:

- **A cheat database** for flash carts, `usrcheat.dat`. Put it at `DiiS/usrcheat.dat`; the places
  TWiLight Menu++ uses, `_nds/TWiLightMenu/extras/usrcheat.dat` and `_nds/usrcheat.dat`, work too.
  DiiS only reads the part for your game, so the file can be large. It must hold your exact version
  of the game. Names in Chinese or Japanese are shown as boxes or question marks.
- **Your own list**, `cheats.txt` in the game's folder, `DiiS/games/<id> <title>/`. Start the game once
  and the folder is there. It is a plain text file:

```
  # a comment
  Infinite coins
  Note: Shown below the list.
  0208B37C 00000063

  [Speed] one
  Fast
  12345678 00000002
  Slow
  12345678 00000001
  []
```

  A name, then its code lines. `[Name]` starts a folder and `[]` ends it; with `one` behind it, only one
  of its cheats can be on.

Both are looked for on the device DiiS starts from, then on the SD card, then on USB. If both exist, your
own list comes first.

Open **Cheats** in the menu during the game, or on the game's page in the library:

| Action | Control |
|---|---|
| Switch a cheat on or off, open a folder | A |
| One page back / forward | Left / Right |
| First / last entry | L / R, or Minus / Plus |

A change works at once and is kept for that game. A cheat that is switched off only stops writing: what it has
changed stays until the game changes it (or until a reset, for codes that patch the game itself).
DiiS stops a broken code that never ends, and says so below the list.

CodeBreaker codes and cheats for GBA games are not supported.

### Controller Pak

The Extended Controller Pak is an accessory for the GBA slot that never existed: homebrew and modded DS games can read
a modern controller through it. Set **Slot-2 accessory** to **Controller Pak** on the game's page, or in the menu during the game.
Games that do not know it gain nothing from it, so leave it at **None** for them.

| Controller | The game gets |
|---|---|
| GameCube | both sticks, analog triggers, rumble |
| Classic Controller (also Pro) | both sticks, triggers that are either off or full, rumble in the Wiimote |
| Wiimote + Nunchuk | the Nunchuk's stick, rumble |
| Wiimote alone | rumble |

If several are connected, the one you touched last counts. The buttons work as always, with your own choices from **Controls**.

While it is plugged in, the sticks belong to the game:

- The D-pad is the DS's Control Pad instead of the stick (GameCube and Classic Controller, Wiimote + Nunchuk). What the D-pad does
  otherwise (screen layout, blowing, debug console, touch cursor and Select) needs Z (ZL or ZR) held as well: hold Z, then press the direction.
  A DS button you put on the D-pad yourself (**Controls**) stays as it is.
- To move the touch cursor, hold Z (ZL or ZR on a Classic Controller) and use the right stick. Push the stick first, or at once, and
  it only moves; hold Z alone and it touches, and the stick then drags. The Wiimote's pointer works as always.
- The touch cursor shows only while you use it: Z held, or the Wiimote pointing at the screen.

A save state made with it does not load in DiiS v0.1.7 and older.

### Hotkeys

These move with the buttons you choose: "Hold Z, tap L" is the button for "Hold for the hotkeys" with the one for L.

| Function | GameCube or Classic Controller | Wiimote |
|---|---|---|
| Quick-save state (slot 0) | Hold Z, tap L | - |
| Quick-load state (slot 0) | Hold Z, tap R | - |
| Next screen layout | D-pad Up | 2 |
| Show / hide the touch cursor | D-pad Right (also Select) | in the menu |
| More / less frame skip | in the menu | Plus / Minus |
| Debug console | D-pad Left | 1 |
| Quit at once | Z + L + R together | in the menu |

Quick-save/load happen when L/R is released, and are skipped if R/L is also
pressed first (completing the Z + L + R quit chord), so quitting never touches
slot 0. What the hotkeys change is not kept; what the menu changes is.

### Notes

- The BIOS paths are fixed.
- If you quit while a game is saving, DiiS lets it finish first (up to 10 seconds).
- Save states and battery saves are written to the game's folder,
  `DiiS/games/<id> <title>/`.
- The game's save is `save.dsv` (DS) or `save.sav` (GBA; `save.eeprom.sav` for GBA games that save to an EEPROM chip, like
  The Minish Cap). A power cut while it is being written does not lose it: the
  version before it is kept in `save.dsv.bak` / `save.sav.bak` and comes back by itself at the next start
  (`save.dsv.chk` belongs to that). To start a game from scratch, delete every file that starts with `save.`
- GBA saves can be exchanged with mGBA and VBA: copy the other `.sav` into the game's folder as `save.sav`, or as
  `save.eeprom.sav` for an EEPROM game, and delete the `.bak` and `.chk` files next to it.
- Up to v0.1.5, DiiS stored EEPROM saves in a byte order of its own, as `save.sav`. The first start of such a game makes a
  `save.eeprom.sav` from it. The old `save.sav` stays as it was, as a backup; DiiS does not use it any more.


## License/Credations
 
DiiS is free software, licensed under the GNU General Public License v3 - see `LICENSE.txt`. It builds on DeSmuME and DeSmuMEWii, vendors a
JIT derived from Visual Boy Advance GX (see
`source/jit/upstream/PROVENANCE.md` for details and attribution), and its menu uses
graphics from TWiLight Menu++'s DS menu theme and the Wii Homebrew Cursors by drmr.
Every third-party component and its licence is listed in `licenses/THIRD_PARTY.md`.
