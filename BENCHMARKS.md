# DiiS performance: before and after

How much faster DiiS runs than the DeSmuMEWii code it started from, measured on the
same in-game savestates where the table shows both.

## Results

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
| Mario Kart DS, crowded race | 59.5 | 39.1 | 8.6 → 25.4 ms |
| Zelda: Spirit Tracks | 94.6 | 70.5 | 10.9 → 30.7 ms |
| Super Mario 64 DS | 107.0 | 104.7 | 5.4 → 14.6 ms |

Games that draw a new 3D picture only every second frame, such as Super Mario 64 DS and Spirit Tracks,
have twice as long for each one, so they cope much better than Mario Kart DS.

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
