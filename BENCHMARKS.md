# DiiS performance: before and after

How much faster DiiS runs than the DeSmuMEWii code it started from, measured on the
same in-game savestates where the table shows both.

## Speed per game (fixed test set)

One gameplay scene per game, always the same scene with the same button presses, on a real Wii with
default settings and without the frame limiter. A real DS runs at 59.8 fps and a GBA at 59.7, so 100 %
or more is full speed on average; the slowest frames can still cause brief dips.

| Game | Scene | fps *(uncapped)* | ms/frame | Slowest 5 % of frames | Of full speed | Build |
|---|---|--:|--:|--:|--:|---|
| Super Mario 64 DS | Castle garden, running and swimming | 128.9 | 7.8 | 10.9 ms | 216 % | 8e7702d |
| Mario Kart DS | Desert Hills, race start with the whole field | 59.1 | 16.9 | 18.7 ms | 99 % | 8e7702d |
| New Super Mario Bros. | World 1-1, jumping | 131.7 | 7.6 | 8.5 ms | 220 % | 8e7702d |
| Kirby: Canvas Curse (demo) | Plant Plain, drawing lines | 183.8 | 5.4 | 12.1 ms | 307 % | 8e7702d |
| LEGO Indiana Jones | Jungle level, walking | 116.8 | 8.6 | 13.6 ms | 195 % | 8e7702d |
| Zelda: Spirit Tracks | Aboda Village, on foot | 97.1 | 10.3 | 16.4 ms | 162 % | 8e7702d |
| Zelda: Phantom Hourglass | Mercay Island, running | 90.6 | 11.0 | 15.5 ms | 151 % | 8e7702d |
| Pokémon HeartGold | New Bark Town, running | 79.8 | 12.5 | 14.8 ms | 133 % | 8e7702d |
| The Sims 2 | Strangetown street, walking | 59.3 | 16.9 | 24.7 ms | 99 % | 8e7702d |
| How to Train Your Dragon | Map of Berk, walking | 79.5 | 12.6 | 19.4 ms | 133 % | 8e7702d |
| Volumetric shadow demo | Figure with a shadow volume, turning | 74.9 | 13.3 | 13.7 ms | 125 % | 8e7702d |
| Zelda: The Minish Cap (GBA) | Hyrule Town, walking | 241.9 | 4.1 | 5.9 ms | 405 % | 8e7702d |
| Pokémon Black 2 | Aspertia City, walking | 88.0 | 11.4 | 12.0 ms | 147 % | 8e7702d |
| Pokémon Ruby (GBA) | Littleroot Town, walking | 329.2 | 3.0 | 5.5 ms | 551 % | 8e7702d |
| GTA: Chinatown Wars | Streets of BOABO, on foot among cars and people | 62.7 | 15.9 | 26.8 ms | 105 % | 8e7702d |
| Sonic Rush | Leaf Storm, running and boosting, collecting rings | 84.1 | 11.9 | 15.7 ms | 141 % | 8e7702d |
| Mario & Luigi: Bowser's Inside Story | Castle garden, walking and jumping by the fountain | 74.9 | 13.4 | 14.2 ms | 125 % | 8e7702d |
| Zelda: Phantom Hourglass with sticks (mod) | Mercay Island, running with the stick of the Controller Pak | 94.1 | 10.6 | 14.3 ms | 157 % | 8e7702d |
| Diddy Kong Racing DS | Ancient Lake, race start with the whole field, driving | 84.5 | 11.8 | 16.0 ms | 141 % | 8e7702d |
| C.O.P. The Recruit | City street, driving in traffic | 50.1 | 20.0 | 24.5 ms | 84 % | 8e7702d |
| Fantasy Aquarium | Full 90 cm tank (10 fish, 10 decorations), view turned, then feeding | 81.0 | 12.3 | 17.1 ms | 135 % | 8e7702d |

Averages from frame 200 to the end of each scene (1194 frames; Mario Kart DS 914, New Super Mario
Bros. 494). Build 8e7702d is v0.1.11 without the pull requests merged just before its release. The scenes are listed in `tools/benchmark/perfset/perfset.txt`.

## Before and after

Older measurements, partly in other scenes than the table above.

| Game | Before: fps | Before: ms/frame | DiiS: fps *(uncapped)* | DiiS: ms/frame | Speed-up |
|---|--:|--:|--:|--:|--:|
| Super Mario 64 DS | 19.3 | 52.0 | 107.2 | 9.3 | **5.6×** (full speed) |
| Kirby: Canvas Curse (demo) | — | — | 174.3 | 5.7 | full speed |
| LEGO Indiana Jones | 10.3 | 96.7 | 79.8 † | 12.5 | **7.7×** (full speed) |
| New Super Mario Bros., level | 12.4 | 80.5 | 131.5 | 7.6 | **10.6×** (full speed) |
| New Super Mario Bros., world map | — | — | 67.5 | 14.8 | full speed on average |
| Pokémon HeartGold | — | — | 124.7 | 8.0 | full speed |
| Pokémon Black 2 (intro) | — | — | 107.5 † | 9.3 | full speed |
| Zelda: Phantom Hourglass (intro) | — | — | 62.6 † | 16.0 | full speed |
| Zelda: Spirit Tracks | 10.9 | 91.6 | 94.8 | 10.5 | **8.7×** (full speed) |
| Zelda: Spirit Tracks (intro) | — | — | 42.2 | 23.7 | **below full speed** |
| Mario Kart DS, crowded race | 7.8 | 128.0 | 59.6 | 16.8 | **7.6×** (just about full speed on average) |
| Zelda: The Minish Cap (GBA) | — | — | 213.3 | 4.7 | full speed |

† Measured with an older, slower build. The current one should be faster.

All of these use the default settings. In the crowded part of Mario Kart DS and on the New Super Mario
Bros. world map, single frames still take longer than a DS frame, which can cause brief dips. With both
optional speed settings on ("DS timing: Relaxed" and "3D at 30 fps: When slow") the average in the
crowded race drops from 16.8 to 15.7 ms.

A real DS runs at 59.8 fps, so anything at that rate is full speed. The DiiS numbers are
measured without the frame limiter to show the headroom; in normal play DiiS stops at full speed.

- **Before:** the original renderer design: GX for the screens, both CPUs interpreted (no JIT).
  This is the closest stand-in for the original DeSmuMEWii.
- **DiiS:** ARM9 + ARM7 JIT, GX Fast render mode, measured on a real Wii.

**The two columns come from different machines.** The DiiS numbers are from a real Wii. The
"before" numbers are from Dolphin. Dolphin underestimates CPU cost by roughly half, which flatters
the old interpreter-only build most, so the real speed-ups are likely larger than shown.

### With double 3D resolution

The optional **3D resolution: Double**, on a real Wii with one screen shown at 512x384:

| Game | Normal: fps | Double: fps | Graphics chip per 3D picture |
|---|--:|--:|--:|
| Mario Kart DS, race start | 67.3 | 66.7 | 4.3 → 9.6 ms |
| Zelda: Spirit Tracks | 98.3 | 70.8 | 10.3 → 30.4 ms |
| Super Mario 64 DS | 108.7 | 106.5 | 4.0 → 10.3 ms |
| Zelda: Phantom Hourglass | 94.0 | 93.7 | 5.1 → 12.1 ms |

Measured with commit 3d0e3c3, frames 200 to 1000.

Games that draw a new 3D picture only every second frame, such as Super Mario 64 DS and Spirit Tracks,
have twice as long for each one.

## What still holds games back

The processor, not the graphics chip, unless the 3D resolution is doubled. In a crowded Mario Kart DS race about 38% of each frame goes
to preparing 3D and about a third to the game's own code. Sound takes under 5%.

## Known rendering issues

- **Before:** LEGO Indiana Jones draws its top-screen 3D black, and Spirit Tracks draws its
  bottom screen black. Their timings still count, but those frames weren't drawn correctly.
- **DiiS:** some fog and shadow details can still differ slightly from a real DS.

## How this was measured

- Every run starts from the same gameplay savestate per game.
- **DiiS:** a real Wii, with the build's frame-time log. Averages over 1200 frames (Mario Kart DS:
  500 frames of the crowded part; the New Super Mario Bros. level, The Minish Cap, HeartGold, Kirby and the Spirit
  Tracks intro: 800 frames). Super Mario
  64 DS uses a heavier scene than the "before" run. Rows marked † are the median 60-frame block of an
  older build whose measuring code slows it down. Black 2, Phantom Hourglass and the Spirit
  Tracks intro start from power-on, not from a savestate. Kirby, the Spirit Tracks intro and the double 3D table
  were measured with the graphics chip timer on, which costs well under 1%.
- **Before:** Dolphin 2606a on an Intel i5-1145G7, through the project's benchmark harness
  (`tools/benchmark/run.sh`), averaged over frames 150 to 1050.

| | Before | DiiS |
|---|---|---|
| Build | commit 285f69b | commit 8744c42 (shortly before v0.1.4), commit 3ae5941 for rows marked † |
| Platform | Dolphin | Wii |
| CPUs | interpreter (no JIT) | ARM9 + ARM7 JIT |
| Renderer | original GX path | GX Fast |
