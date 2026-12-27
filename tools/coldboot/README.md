# Cold-boot check

Plays each DS game from power-on, without a save file, through its logos and menus into the game and on for a few
minutes of random play, in Dolphin. It finds what save-state tests cannot: freezes, crashes and wrong pictures on the
way. Games, melonDS and all output stay out of git (`tools/benchmark/results/coldboot`, or `WORK=`).

    ./all.sh -b mytest            # build the working tree, play every game that is there, one line per game
    ./all.sh mytest sm64 hg       # the same build, two games
    CMDS="relaxed 7" ./all.sh mytest st       # with a harness command; also "skip3d force", "gxold <mask>"
    MODE=software ./all.sh mytest; CPU=interp ./all.sh mytest       # the exact renderer; the interpreter (slow)
    DOLPHIN=fast ./all.sh mytest  # faster, for hangs only: Dolphin's pictures are blank then
    ./library.sh <release dol>    # a release build at real speed: library, game, library, second game, quit

`all.sh` ends with exit code 1 if a run crashed, hung (no frame for 60 s), stood still for longer than melonDS does,
lost memory or lost an interrupt (`check.py`). A picture that is wrong but moves is only seen by looking:

    ./build_melonds.sh            # once: melonDS 1.1's core from its public source, without a window (needs cmake, g++)
    ./reference.sh sm64 4         # the same script there, a picture every 4 frames (1.5 MB per 5 frames: delete them afterwards)
    ./pairs.py $WORK/run/mytest-sm64 $WORK/mds/sm64 -o out.png     # the pictures that differ most, side by side
    ./sheet.py out.png 9 $WORK/run/mytest-sm64 $WORK/mds/sm64 -r 0:9000:300     # overview by frame number

Loading times differ between the two, so `pairs.py` searches the best partner within `-w` frames. Once random play
starts, the two games drift apart; the scenes stay comparable, the pixels do not. With `-w 0` it compares two runs of
DiiS that keep the same timing (GxFast and Software).

- **Games:** found by the `# rom:` line of `games/<name>.txt` in the folders of `ROMDIRS` (default `testdata`); missing ones
  are skipped, and `phsave` (Phantom Hourglass from a save file of which nothing was played yet) without `SAV=`. `mkmovie.py` describes the script language; a script becomes a DMOV movie (`harness_input.cpp`).
- **Random play** is the same in every run (fixed seeds). It is not clever: it is there to keep the game busy.
- **Suspicious picture?** Repeat it with `DOLPHIN=exact` before looking for a bug: Dolphin's deferred EFB copies drew
  Spirit Tracks' shadows as boxes, which the exact mode did not. This is why `run.sh` turns them off.
- `GET=rtdiag.dst CMDS="rtdiag state 8700 999999 0"` keeps a savestate of that frame; `STATE=<file>` starts from it.
