# DiiS performance: before and after

How much faster DiiS runs than the DeSmuMEWii code it started from, measured on the
same in-game savestates where the table shows both.

## Results

| Game | Before: fps | Before: ms/frame | DiiS: fps *(uncapped)* | DiiS: ms/frame | Speed-up |
|---|--:|--:|--:|--:|--:|
| Super Mario 64 DS | 19.3 | 52.0 | 86.8 | 11.5 | **4.5×** (full speed) |
| Kirby: Canvas Curse (demo) | — | — | 137.7 | 7.3 | full speed |
| LEGO Indiana Jones | 10.3 | 96.7 | 79.8 | 12.5 | **7.7×** (full speed) |
| New Super Mario Bros. | 12.4 | 80.5 | 80.3 | 12.4 | **6.5×** (full speed) |
| Pokémon HeartGold | — | — | 77.3 | 12.9 | full speed |
| Pokémon Black 2 (intro) | — | — | 107.5 | 9.3 | full speed |
| Zelda: Phantom Hourglass (intro) | — | — | 62.6 | 16.0 | full speed |
| Zelda: Spirit Tracks | 10.9 | 91.6 | 67.1 | 14.9 | **6.1×** (full speed on average) |
| Mario Kart DS, crowded race | 7.8 | 128.0 | 35.7 | 28.0 | **4.6×** |

Mario Kart DS gets faster as the field spreads out: about 60 fps on a nearly empty track. The
optional "DS timing: Relaxed" and "3D at 30 fps: When slow" settings make it faster still.
Spirit Tracks takes 21 ms for a frame with a new 3D picture and 10 ms for the one in between.

A real DS runs at 59.8 fps, so anything at that rate is full speed. The DiiS numbers are
measured without the frame limiter to show the headroom; in normal play DiiS stops at full speed.

- **Before:** the original renderer design: GX for the screens, both CPUs interpreted (no JIT).
  This is the closest stand-in for the original DeSmuMEWii.
- **DiiS:** the current build: ARM9 + ARM7 JIT, GX Fast render mode, measured on a real Wii.

**The two columns come from different machines.** The DiiS numbers are from a real Wii. The
"before" numbers are from Dolphin. Dolphin underestimates CPU cost by roughly half, which flatters
the old interpreter-only build most, so the real speed-ups are likely larger than shown.

## What still holds games back

The processor, not the graphics chip. In Mario Kart DS almost half of each frame goes to preparing
3D, about a fifth to the game's own code and just under a fifth to mixing sound.

## Known rendering issues

- **Before:** LEGO Indiana Jones draws its top-screen 3D black, and Spirit Tracks draws its
  bottom screen black. Their timings still count, but those frames weren't drawn correctly.
- **DiiS:** outlines around 3D objects are not drawn, and some fog and shadow details differ
  slightly from a real DS.

## How this was measured

- Every run starts from the same gameplay savestate per game.
- **DiiS:** a real Wii, with the build's frame-time log. Mario Kart DS and Spirit Tracks are
  averages from the newest build (Mario Kart DS over 500 frames of the crowded part, Spirit Tracks
  over 1200 frames). The other games are the median 60-frame block of an earlier build whose
  measuring code slows it down, so those numbers are on the low side. Black 2 and Phantom Hourglass
  start from power-on, not from a savestate.
- **Before:** Dolphin 2606a on an Intel i5-1145G7, through the project's benchmark harness
  (`tools/benchmark/run.sh`), averaged over frames 150 to 1050.

| | Before | DiiS |
|---|---|---|
| Build | commit 285f69b | commit a92786c (Mario Kart DS, Spirit Tracks), commit 3ae5941 (the rest) |
| Platform | Dolphin | Wii |
| CPUs | interpreter (no JIT) | ARM9 + ARM7 JIT |
| Renderer | original GX path | GX Fast |
