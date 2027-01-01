# DiiS manual

To install DiiS, see the [README](README.md#installation).

- [Starting a game](#starting-a-game)
- [Starting from WiiFlow or a forwarder](#starting-from-wiiflow-or-a-forwarder)
- [In-game controls](#in-game-controls)
- [Hotkeys](#hotkeys)
- [Changing the buttons](#changing-the-buttons)
- [The menu during a game](#the-menu-during-a-game)
- [Screen borders](#screen-borders)
- [240p for CRT TVs](#240p-for-crt-tvs)
- [Cheats](#cheats)
- [Controller Pak](#controller-pak)
- [Files on the SD card](#files-on-the-sd-card)
- [Notes](#notes)

## Starting a game
 
DiiS opens on the **Library**: an icon grid of every game in your ROM
folders, filtered by All / DS / GBA. Pick a game to see its details, then
**Play**, or **Load state** to jump straight into one of its save states.

- **Search:** press **Y** (Wiimote: **2**), or pick the box beside the filters, and type on the keyboard part of a title,
  the file name or the game id. **OK** (**+**, GC pad **Start**) shows only the games that have every word you typed, in any
  order; capitals and accents do not matter. The filters and both views work on what was found. The box shows the words;
  **B** ends the search (so does **Clear**, then **OK**, on the keyboard). On the keyboard **B** deletes, and leaves the
  search as it was when there is nothing to delete. A search lasts until you start a game or quit.
- **Icons or list:** press **X** (Wiimote, also with a Nunchuk: **1**) to see the games as a list of names instead, and again
  for the icons; the top right corner says so. DiiS remembers it. The list is in alphabetical order, each line marked DS or
  GBA. A GBA game is listed by its file name (or by the first line of its `banner.ini`). Left / Right, Plus / Minus (GameCube:
  Start / Z) or L / R turn a page.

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
- **Flicker filter** (Settings, per game and in the menu during a game): **Off** by default. **On** mixes a quarter of the
  line above and below into each line of the picture, so that thin lines and small text stop flickering on an interlaced
  (480i or 576i) TV. The picture gets slightly softer. It does the same in 480p and 240p, where nothing flickers to begin with.
- **TV shape** (Settings): **Wii setting** by default, so DiiS follows the screen setting in the Wii's own menu. If games still look too
  wide or too narrow, choose **16:9** or **4:3** here. The big and full layouts always fill the picture.
- **Check for updates** (Settings): **On** by default. While the Library is up DiiS asks GitHub (api.github.com, over
  HTTPS) for the latest release of DiiS; when it is newer than this one a box offers **A: Update now** or **B: Later**.
  Updating downloads the release (**B** cancels), replaces the files in the folder DiiS was started from
  (`apps/DiiS/` on the SD card or USB drive; your settings and saves are not in it), and returns to the loader.
  Start DiiS again afterwards. It checks once per start and stops when a game starts. **Off** means DiiS never
  goes on the network by itself.
- **240p (CRT TV)** (Settings and per game): **Off** by default. See [240p for CRT TVs](#240p-for-crt-tvs).
- **Slot-2 accessory** (per game, DS only): what is plugged into the GBA slot. **None** by default.
  **Controller Pak** gives games made for it both sticks and analog triggers. See [Controller Pak](#controller-pak).
- **DS language** (Settings and per game, DS only): the language set in the DS itself: **English** (the default), **French**,
  **German**, **Italian**, **Spanish** or **Japanese**. A game that has that language starts in it; others stay as they are (some
  only offer their own few, or ask in their own menu). Games read it when they start: a change in the in-game menu takes effect
  with **Reset game** or at the next start. A save state keeps the language the game had when it was saved.
- **DS nickname** (Settings, for all games): the name set in the DS itself, up to 10 characters, **DiiS** unless changed. Some games
  take it as the player's name, usually when they start without a save. Type it on the keyboard that opens: A types, B deletes,
  + or Start is OK. Like the language, games see it from their next start.
- **Game settings** on a game's page overrides these settings for
  just that game; "Default" follows Settings.

| Action | Control |
|---|---|
| Move selection | D-pad / stick, or point with the Wiimote |
| Scroll a list by pointing | Point at the orange bar on its right, hold A and move up or down |
| Select | A |
| Back | B |
| Quit to loader | HOME, or console Reset / Power |

## Starting from WiiFlow or a forwarder

DiiS can start straight into a game, without the Library. The game has the same saves, save states, cheats and settings as
when you pick it in the Library, and it does not have to be in one of your ROM folders. **Quit to library** still works.
**Quit DiiS** leaves as it always does, to the return point set up by whatever started it: after WiiFlow, where you land
depends on WiiFlow's own settings.

**WiiFlow Lite** (not yet tried with a real WiiFlow):

1. Have DiiS in `apps/DiiS/` as in the [installation](README.md#installation).
2. Copy [`diis_ds.ini`](res/wiiflow/diis_ds.ini) and [`diis_gba.ini`](res/wiiflow/diis_gba.ini) to `wiiflow/plugins/`. They are also
   in the release download, in `apps/DiiS/wiiflow/`.
3. They look for games in `ROMS/DS/`. For another folder, change the `romDir` line. For games on a USB drive, add the line
   `rompartition=1`.
4. In WiiFlow, turn on the two plugins, and use **Reload Cache** after adding games.

The drive must be FAT32: DiiS does not read NTFS.

**The Homebrew Channel and forwarders:** give DiiS the game in the `<arguments>` of a `meta.xml`, either as one full path or as
folder and file name:

```xml
<arguments>
  <arg>sd:/ROMS/DS</arg>
  <arg>My Game.nds</arg>
</arguments>
```

Put them inside `<app>`, in the `meta.xml` of a copy of the DiiS folder, such as `apps/mygame/` with its own `boot.dol`. A `&`
in a name is written `&amp;`. If the game is not found or does not load, DiiS says so and opens the Library.

## In-game controls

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

**Cursor style** (in the library's Settings, in a game's panel and in the in-game menu) sets what marks the touch position in a
game: **Hand** (the default), **Small hand**, or **Dot**, a small white dot with a black outline. The game is touched at the
hand's fingertip or at the dot's centre. The menus keep their hand.

**Cursor speed** (in the library's Settings, in a game's panel and in the in-game menu) sets how fast the C-Stick or right stick
moves the cursor when pushed far: **Slow** (as in DiiS v0.1.9 and older), **Normal** (twice that) or **Fast** (three times, the
default). A small push moves it about as slowly in all three, for aiming. The D-pad and the Wiimote's pointer do not change.
To draw on the screen, hold Z and move the stick. For the spin attack in Phantom Hourglass, turn the stick once round, quickly
(in about half a second), with the cursor just above Link; Slow is too slow for it.

There is no voice input: the microphone button only makes the sound of someone blowing.

## Hotkeys

These move with the buttons you choose: "Hold Z, tap L" is the button for "Hold for the hotkeys" with the one for L.

| Function | GameCube or Classic Controller | Wiimote |
|---|---|---|
| Quick-save state (slot 0) | Hold Z, tap L | - |
| Quick-load state (slot 0) | Hold Z, tap R | - |
| Next screen layout (of those checked in the menu, **Screen layout**) | D-pad Up | 2 |
| Show / hide the touch cursor | D-pad Right (also Select) | in the menu |
| More / less frame skip | in the menu | Plus / Minus |
| Debug console | D-pad Left | 1 |
| Quit at once | Z + L + R together | in the menu |

Quick-save/load happen when L/R is released, and are skipped if R/L is also
pressed first (completing the Z + L + R quit chord), so quitting never touches
slot 0. What the hotkeys change is not kept; what the menu changes is.

## Changing the buttons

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

## The menu during a game

| | GameCube controller | Classic Controller | Wiimote |
|---|---|---|---|
| Open or close the menu | Hold Z, press Start | HOME, or hold ZL or ZR and press Plus | HOME |

The game stops while the menu is open. It is operated like the library: D-pad, stick or
pointer, A selects, B goes back.

- **Resume**
- **Save state** / **Load state** - ten slots, with their dates
- **Screen layout** - DS games; the picture behind the menu changes at once.
  The check marks say which layouts the button for the next layout goes through. X (Wiimote: 1, or a click on the mark) changes one.
  Each game has its own, and 240p too. A shows any layout, checked or not. At least one stays checked.
  Top only and Bottom only show every DS pixel as 2x2 pixels, like GBA games.
  **Top + small** and **Bottom + small** show that screen large and the other one small beside it. **Top, inset** and **Bottom, inset**
  fill the picture with that screen and put the other one small over a corner. The pointer works on the bottom screen in all four, large or small.
  In Bottom, inset you can also touch what lies under the small picture
- **Settings** - DS timing, 3D at 30 fps, 3D resolution, screen border, 240p, render mode, CPU,
  frame skip, FPS display, touch cursor, cursor style, cursor speed, DS language and slot-2 accessory. They work at once, without a restart (except
  DS language, which needs Reset game), and are kept for this game
- **Cheats** - DS games; see [Cheats](#cheats)
- **Controls** - what every button does, and [changing it](#changing-the-buttons)
- **Reset game**, **Quit to library** and **Quit DiiS** - ask first. If the game is writing its
  save, DiiS lets it finish (up to 10 seconds)

## Screen borders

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

## 240p for CRT TVs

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

## Cheats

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

## Controller Pak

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

## Memory Pak

The Nintendo DS Browser only starts with its Memory Expansion Pak in the GBA slot. Set **Slot-2 accessory** to **Memory Pak** on
its page. No other game needs it. The browser cannot go online: DiiS has no DS Wi-Fi.

A save state made with it does not load in DiiS v0.1.10 and older.

## Rumble Pak

Some DS games rumble when a **Rumble Pak** is in the GBA slot. Set **Slot-2 accessory** to **Rumble Pak** on the game's page, or
in the menu during the game; the game then rumbles the controller you touched last: the GameCube controller's motor, or the Wiimote.
Some games look for the pak only when they start: restart the game after choosing it. The motor stops when the game stops asking, when you
open the menu's accessory choice to another device, and when the game ends.

## GBA games you tilt or turn

Some GBA cartridges have a sensor or a motor in them. DiiS knows them by their game code; there is nothing to set.

| Game | The cartridge has |
|---|---|
| Yoshi Topsy-Turvy (Yoshi's Universal Gravitation), Koro Koro Puzzle | a tilt sensor |
| WarioWare: Twisted! | a turning sensor and rumble |
| Drill Dozer | rumble |

| Controller | Tilt | Turn |
|---|---|---|
| Wiimote alone | hold it sideways, the D-pad on the left, and tilt it | hold it sideways with the buttons towards you and turn it like a steering wheel |
| Wiimote + Nunchuk | point the Wiimote at the TV and tilt it | roll the Wiimote |
| GameCube, Classic Controller | the right stick | the right stick, left and right |

If several are connected, the one you touched last counts. A Wiimote alone has no A and B for the game at first: choose them in **Controls**.
Turning a Wiimote that lies flat is not noticed, and MotionPlus is not used.

A save state of these games does not load in older versions of DiiS.

## Online play (Nintendo Wi-Fi Connection)

DiiS can give a DS game an internet connection through the Wii's own network (its Wi-Fi or an Ethernet adapter, set up in the Wii's
settings). The game sees a Wi-Fi access point named **DiiS** and connects to it the way it would to a router. Off by default, and
for DS games only: GBA games ignore it.

Turn it on in `DiiS/config.ini` on the SD card (DiiS writes `wifi = off` there; change it, and add the `wifi_dns` line) and restart the game:

```
wifi = online
wifi_dns = 178.62.43.212
```

- `wifi = online` turns the connection on. `wifi = off`, or no line, leaves the DS's Wi-Fi switched off, as before.
- `wifi_dns` is the name server the game gets. Without the line it is `8.8.8.8`. Nintendo's own servers are gone, so a game that
  played online needs the address of a community server that replaces them (the example is Wiimmfi's); the game then finds that
  server's address instead of Nintendo's. Use the address the service gives, and the games it supports.

**Connecting.** The first of the game's three connections is already set up for DiiS (name `DiiS`, no password, address
from DHCP): pick **Connection 1** in the game's Wi-Fi settings, or let the game use it when it asks. The game's **Test Connection**
should say "Connection successful". The other two connections are left empty.

**What is there, and what isn't.**
- Works: finding the access point, DHCP, DNS through `wifi_dns`, UDP and TCP (10 TCP connections and 4 UDP flows at a time).
- Not there: encryption (WEP, WPA): the access point is open. Local wireless between two DSs is not there either.
- Tested so far in the Dolphin emulator with Mario Kart DS (up to Test Connection). Not tried on a real Wii.

## Local wireless (two consoles running DiiS)

Two Wiis running DiiS can play a DS game's local wireless modes against each other (multi-card play, for instance the wireless
lobby of Mario Kart DS), over the Wiis' network. Both have to be on the same network. Off by default, for DS games only.

Each console needs the other one's address. In `DiiS/config.ini` on both SD cards (DiiS writes `wifi = off` there; change it) and
restart the game:

```
wifi = local
wifi_peer = 192.168.1.20:12345
wifi_listen = 12345
```

- `wifi = local` turns it on. It replaces `wifi = online`: the DS has either the internet connection or the other console, not both.
- `wifi_peer` is the other console: its address, and its port after a colon (12345 if left out).
- `wifi_listen` is the port this console listens on (12345 if left out). Use the same port on both consoles, or two different ones;
  the consoles tell themselves apart by port and, if those are equal, by address.
- On one computer (two emulators), use two different ports and `127.0.0.1` as the address.

Each console waits up to a tenth of a second for the other one's answer, so a game runs slower than usual while the other console is
slow, and stalls for short moments if the network drops frames. Two consoles only.

**Tested so far:** two copies of DiiS in the Dolphin emulator on one computer with Mario Kart DS: one creates a group, the other
finds it in its list and joins, and both lobbies show the two players. **Not tried:** starting a race, other games, Download Play,
two real Wiis, and a real DS talking to a Wii.

## Wii to a real DS (experimental)

The emulated DS can host for **real DSes** over the Wii's own radio, the way PictoChat-Wii hosts a room: the Wii's DS-wireless driver
(the same IOS driver the Wii's own DS-related channels use) sends the beacon and lets the DSes in, and DiiS passes the game's
frames to it and the DSes' answers back. It is off by default, for DS games only. In `DiiS/config.ini` (DiiS writes `wifi = off`
there; change it) and restart the game:

```
wifi = ds
```

- The game has to be the one that **hosts**: a multi-card play lobby you create, Download Play you start. The real DS joins it as
  it would join another DS. An emulated DS that joins a real DS's game is not there.
- The Wii's radio does one thing at a time: while this is on, the Wii has no network. `wifi = ds` replaces `wifi = online` and
  `wifi = local`.
- It needs a real Wii (the Dolphin emulator has no radio).

**Tested so far:** the translation of the frames (`tools/wdxlate_test.cpp`, which builds on a computer), a build for the Wii, and the
game reaching its wireless lobby in the Dolphin emulator with the setting on (where the driver cannot do anything). **Not tried at
all: anything with a real Wii and a real DS.** The layout of what the driver hands over, and the order of the calls, are taken from
PictoChat-Wii, which runs on real consoles; whether a game's own wireless packets pass through the driver unchanged (the byte order
of the first halfword, how long the DSes are given to answer, what goes into the beacon) is guessed, and each guess is one
constant at the top of `source/net/wdxlate.h`. If it does not work on your Wii, a log of what the DS and the game did is worth
more than anything else: please open an issue.

## Files on the SD card

DiiS keeps its own files in `DiiS/` on the device it starts from:

```
DiiS/config.ini                 - settings and the ROM folder list
DiiS/library.cache              - so the library doesn't re-read every ROM on each start
DiiS/games/<id> <title>/        - one folder per game: battery save, save states,
                                  per-game settings
DiiS/crash.txt                  - written if a game freezes; attach it when you report the freeze
```

Saves from older versions in `sd:/DS/SAVES/` are moved into the game's folder the first time you play it.

The `<id>` comes from the ROM itself, so a changed ROM, such as a new version of a mod, usually gets a new folder. If you replace
the ROM by the new version under the same name in the same folder, DiiS copies the save, settings and cheats of the old version to
the new folder at the first start, and says so. The old folder stays as it is. Save states are not copied: they work only with the old
version. If the new file has another name, nothing is copied: rename it to the old name before its first start, or
delete the files in the new folder that start with `save.` and copy the save (`save.dsv`) there yourself.

## Notes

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
