<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="res/logo.svg">
    <img src="res/logo-light-theme.svg" alt="DiiS logo" width="480">
  </picture>
</p>

<p align="center">
  A Nintendo DS and Game Boy Advance emulator for the Wii.<br>
  <a href="https://github.com/Robert-Hoffman04/DiiS/releases/latest"><b>Download</b></a> ·
  <a href="MANUAL.md">Manual</a> ·
  <a href="BENCHMARKS.md">Benchmarks</a> ·
  <a href="https://github.com/Robert-Hoffman04/DiiS/issues">Report a problem</a>
</p>

<p align="center">
  <img src="res/screenshots/library.png" alt="The game library, with an icon for every DS and GBA game" width="400">
  <img src="res/screenshots/both-screens.png" alt="Mario Kart DS with both screens, inside a silver DS border" width="400">
</p>

DiiS is based on [DeSmuMEWii](https://github.com/bd452/desmumewii), and in the games measured with both it runs 5 to 10 times
faster. Most games tested so far average full speed on a real Wii. It is still a pre-release: very busy scenes can dip, and some
games have problems.

## Features

- **DS and GBA games** in one library, as icons or as a list
- **[Start a game directly](MANUAL.md#starting-from-wiiflow-or-a-forwarder)** from WiiFlow or a forwarder
- **Save states**, ten per game, and battery saves that survive a power cut
- **Thirteen screen layouts**: both screens, one screen at twice the size, or one large and one small
- **GameCube, Classic, Wiimote and Nunchuk controls**, with buttons you can change for all games or just one
- **A menu during the game** for save states, layout and settings
- **Settings per game**, for speed, picture and controls
- **Double 3D resolution** for DS games (optional)
- **Screen borders**: a DS or GBA around the picture, with buttons that save and load a state
- **Action Replay cheats** for DS games, from your own list or a flash cart database
- **240p output** for CRT TVs (optional)
- **[Controller Pak](MANUAL.md#controller-pak)**: both analog sticks, in DS mods and homebrew made for it

### Double 3D resolution

<p align="center">
  <img src="res/screenshots/3d-normal-double.png" alt="The same Mario Kart DS track with normal 3D on the left and double on the right" width="800">
</p>

It draws the 3D picture with up to twice the pixels in each direction, in layouts that enlarge a screen. Heavy scenes run slower with it.

<p align="center">
  <img src="res/screenshots/top-screen.png" alt="Mario Kart DS with only the top screen, enlarged, inside a silver border" width="500">
</p>

<p align="center"><sub>Screenshots taken in Dolphin.</sub></p>

## Speed

Average speed on a real Wii with default settings and no frame limit. 100 % is the speed of a real DS or GBA.

| Game | Of full speed |
|---|--:|
| New Super Mario Bros. | 220 % |
| Super Mario 64 DS | 216 % |
| Zelda: Spirit Tracks | 162 % |
| Zelda: Phantom Hourglass | 151 % |
| Sonic Rush | 141 % |
| Pokémon HeartGold | 133 % |
| GTA: Chinatown Wars | 105 % |
| Mario Kart DS, full field | 99 % |
| Zelda: The Minish Cap (GBA) | 405 % |

One scene per game, measured with a build from just before v0.1.11. All 21 games and the details are in the [benchmarks](BENCHMARKS.md).

## Installation

You need a Wii with the Homebrew Channel, an SD card, and your own legally dumped games.

1. Download the zip from the [latest release](https://github.com/Robert-Hoffman04/DiiS/releases/latest) and extract it to the
   root of your SD card. DiiS is then in `apps/DiiS/`, where the Homebrew Channel finds it.
2. Put your games (`.nds` and `.gba`) in `sd:/ROMS/DS/`. You can add other folders, also on USB storage, in
   **Settings > ROM folders**.
3. Start DiiS from the Homebrew Channel and pick a game.

**Optional:** your own DS BIOS dumps make some games work better. Name them `biosnds7.rom` and `biosnds9.rom` and put them in
`sd:/DS/BIOS/`.

**In Dolphin:** open the `.dol` directly, with a Wii SD card set up in Dolphin. Turn off **Graphics > Hacks > Store EFB Copies to Texture
Only**: with it, GBA games are black and some DS 3D scenes are one colour.

## Controls

| DS | GameCube controller | Classic Controller | Wiimote + Nunchuk |
|---|---|---|---|
| A / B | A / B | A / B | C / Z |
| X / Y | X / Y | X / Y | - |
| Control Pad | Control Stick | Left stick | Nunchuk stick |
| L / R | L / R | L / R | - |
| Start / Select | Start / D-pad Right | Plus / Minus | - |
| Touch screen | C-Stick moves the cursor, Z touches | Right stick moves it, ZL or ZR touches | Point, A touches |
| **Next screen layout** | D-pad Up | D-pad Up | 2 |
| **DiiS menu** | Hold Z, press Start | HOME | HOME |

Games that need X, Y, L, R, Start or Select need a GameCube or Classic Controller. You can
[change the buttons](MANUAL.md#changing-the-buttons), but not the sticks or the pointer.

## Manual

The [manual](MANUAL.md) covers everything else:

- [Settings](MANUAL.md#starting-a-game) and what they cost in speed
- [Hotkeys](MANUAL.md#hotkeys), such as quick save and quick load
- [Cheats](MANUAL.md#cheats), with an example of a `cheats.txt`
- [240p for CRT TVs](MANUAL.md#240p-for-crt-tvs), and what to do if the picture is gone
- [Your files on the SD card](MANUAL.md#files-on-the-sd-card), and how to move saves from other emulators

## Reporting a problem

[Open an issue](https://github.com/Robert-Hoffman04/DiiS/issues) with the game, the DiiS version, your controller and what you
did. A photo or video of the TV helps. If a game froze, attach `DiiS/crash.txt` from the SD card.

## Planned

- Better performance
- A Wii channel (WAD) to start DiiS from the Wii Menu

## License and credits

DiiS is free software under the GNU General Public License v3, see [LICENSE.txt](LICENSE.txt). It builds on DeSmuME and
DeSmuMEWii, and its JIT is derived from Visual Boy Advance GX ([details](source/jit/upstream/PROVENANCE.md)). The menu uses graphics from
TWiLight Menu++'s DS menu theme and the Wii Homebrew Cursors by drmr. Every third-party component and its licence is listed in
[licenses/THIRD_PARTY.md](licenses/THIRD_PARTY.md).
