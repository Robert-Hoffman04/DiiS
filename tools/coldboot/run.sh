#!/usr/bin/env bash
# run.sh <dol name in tools/benchmark/dols> <game> [tag]: one game from a cold boot in Dolphin, without a save, with its
# script games/<game>.txt; then check.py. See README.md. Environment:
#   MODE fast|accurate|software   CPU jit|interp   STEP pictures every n frames (100)   UNTIL last frame (the script's length)
#   CMDS more harness commands, ';' between them ("relaxed 7", "skip3d force")   DOLPHIN picture|fast|exact   TMO seconds (900)
#   STATE savestate to load at frame 90 (no movie then: MOVIE=1 keeps it)   GET files to fetch from the card afterwards
#   AUDIO=1 records the sound (audio.wav); check.py looks for silence
#   SAV save file to start with   ROMDIRS folders with the games, ':' between them   WORK folder for everything it writes
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$(cd "$HERE/../.." && pwd)"
WORK="${WORK:-$ROOT/tools/benchmark/results/coldboot}"; mkdir -p "$WORK/run"; WORK="$(cd "$WORK" && pwd)"
dol=$1; game=$2; tag=${3:-$dol-$game}; OUT="$WORK/run/$tag"; SD="$WORK/sd.raw"; UD="$WORK/user"; STEP=${STEP:-100}
export MTOOLS_SKIP_CHECK=1 DOLPHIN=${DOLPHIN:-picture}; . "$ROOT/tools/benchmark/dolphin_modes.sh"
exec 9> "$WORK/.lock"; flock 9
. "$HERE/setup.sh"   # rom, SD image and Dolphin folder
ROM="$(findrom "$game")"; [ -f "$ROM" ] || { echo "$tag: no game for games/$game.txt in $ROMDIRS"; exit 2; }
[ -z "$SAV" ] && grep -q "^# needs SAV" "$HERE/games/$game.txt" && { echo "$tag: games/$game.txt needs a save file (SAV)"; exit 2; }
for i in 1 2 3 4 5 6 7 8 9 10; do pgrep -x dolphin-emu > /dev/null || break; sleep 0.5; done
pgrep -x dolphin-emu > /dev/null && { echo "$tag: a Dolphin is already running"; exit 3; }
rm -rf "$OUT"; mkdir -p "$OUT"
len=$(python3 "$HERE/mkmovie.py" "$HERE/games/$game.txt" "$OUT/m.dmv") || exit 2
NODEFER=(); [ "$DOLPHIN" = picture ] && NODEFER=(-C Graphics.Hacks.DeferEFBCopies=False)   # (they broke partial copies: README.md)
AU=(); [ -n "$AUDIO" ] && { AU=(-C Dolphin.DSP.DumpAudio=True -C Dolphin.DSP.DumpAudioSilent=True); rm -f "$UD"/Dump/Audio/*; }
PID=""; HOST=""
mine() { local p; for p in $(pgrep -x dolphin-emu); do tr '\0' ' ' < /proc/$p/cmdline | grep -qF -- "$UD" && { echo $p; break; }; done; }
stop() { [ -n "$HOST" ] && kill $HOST 2> /dev/null; [ -n "$PID" ] || PID=$(mine); [ -n "$PID" ] && kill -9 $PID 2> /dev/null; PID=""; sleep 1; [ -n "$(mine)" ] && echo "$tag: DOLPHIN LEFT RUNNING"; }
trap stop EXIT; trap 'exit 9' TERM INT
putrom "$ROM" /DS/ROMS/test.nds
mdel -i "$SD" "::/DS/SAVES/*" 2> /dev/null; for f in rtdiag.log jit.log m.dmv $GET; do mdel -i "$SD" ::/$f 2> /dev/null; done
[ -n "$SAV" ] && mcopy -o -i "$SD" "$SAV" ::/DS/SAVES/test.sav
[ -n "$STATE" ] && mcopy -o -i "$SD" "$STATE" ::/DS/SAVES/test.ds0
mcopy -o -i "$SD" "$OUT/m.dmv" ::/m.dmv || exit 4
IFS=';' read -ra C <<< "$CMDS"; M=("movie play sd:/m.dmv"); [ -n "$STATE" ] && [ -z "$MOVIE" ] && M=()
python3 "$HERE/host.py" "$OUT" $STEP ${UNTIL:-$len} ${TMO:-900} "$ROOT/tools/benchmark/dols/$dol.map" "rendermode ${MODE:-fast}" "cpumode ${CPU:-jit}" \
	"rtdiag shot $STEP" "${M[@]}" "${C[@]}" > "$OUT/host.log" 2>&1 9>&- & HOST=$!
sleep 1
setsid timeout $((${TMO:-900} + 120)) flatpak run org.DolphinEmu.dolphin-emu -u "$UD" -b -e "$ROOT/tools/benchmark/dols/$dol.dol" \
	"${DOLPHIN_MODE[@]}" "${NODEFER[@]}" "${AU[@]}" -C Dolphin.Core.WiiSDCard=True -C "Dolphin.General.WiiSDCardPath=$SD" $DOLARGS > "$OUT/dolphin.log" 2>&1 9>&- &
sleep 2; for i in $(seq 1 20); do PID=$(mine); [ -n "$PID" ] && break; sleep 0.5; done
while kill -0 $HOST 2> /dev/null; do sleep 0.5; kill -0 "$PID" 2> /dev/null || { sleep 2; break; }; done
[ "$(cat "$OUT/summary.json" 2> /dev/null)" ] || echo '{"end": "Dolphin ended", "frame": 0, "crashes": 0, "asserts": 0}' > "$OUT/summary.json"
stop; trap - EXIT
for f in rtdiag.log jit.log $GET; do mcopy -o -i "$SD" ::/$f "$OUT/$f" 2> /dev/null; done
[ -n "$AUDIO" ] && { w="$(ls -S "$UD"/Dump/Audio/*dspdump*.wav 2> /dev/null | head -1)"; [ -n "$w" ] && mv "$w" "$OUT/audio.wav"; }
python3 "$HERE/check.py" "$OUT" $([ -f "$WORK/mds/$game/fcrc.txt" ] && echo -r "$WORK/mds/$game")
