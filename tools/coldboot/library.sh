#!/usr/bin/env bash
# library.sh <release dol in tools/benchmark/dols> [tag] [script]: a release build (no test defines) as a user meets it, at real speed:
# library, Mario Kart DS, menu, back to the library, New Super Mario Bros., quit (library.txt). Pictures in run/<tag>/. See README.md.
# Script lines: "w <s>" wait, "t <button> [s]" tap, "p" / "r <button>" press / release, "c <button> <button>" chord, "stick <X Y>", "cstick <X Y>" (the cursor),
# "rep <n> <s> <button>" tap n times every s seconds, "s <name>" screenshot, "exit <s>" must have ended by itself by then
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$(cd "$HERE/../.." && pwd)"
WORK="${WORK:-$ROOT/tools/benchmark/results/coldboot}"; mkdir -p "$WORK/run"; WORK="$(cd "$WORK" && pwd)"
OUT="$WORK/run/${2:-library}"; SCRIPT="${3:-$HERE/library.txt}"; UD="$WORK/user"; LIB="$WORK/library.raw"
export MTOOLS_SKIP_CHECK=1 DOLPHIN=${DOLPHIN:-picture} QT_QPA_PLATFORM=xcb GDK_BACKEND=x11 DISPLAY="${DISPLAY:-:0}"; . "$ROOT/tools/benchmark/dolphin_modes.sh"
exec 9> "$WORK/.lock"; flock 9; SD=""; . "$HERE/setup.sh"
printf "[Wiimote%s]\nSource = 0\n" 1 2 3 4 > "$UD/Config/WiimoteNew.ini"   # (an emulated Wiimote would point at the screen)
grep -q 'Pipe/0/coldboot' "$UD/Config/GCPadNew.ini" 2> /dev/null || {
	printf '[GCPad1]\nDevice = Pipe/0/coldboot\n' > "$UD/Config/GCPadNew.ini"
	for b in A B X Y Z START; do n=$b; [ $b = START ] && n=Start; echo "Buttons/$n = \`Button $b\`"; done >> "$UD/Config/GCPadNew.ini"
	for d in Up:Y:+ Down:Y:- Left:X:- Right:X:+; do IFS=: read -r n a s <<< "$d"; echo "Main Stick/$n = \`Axis MAIN $a $s\`"; echo "C-Stick/$n = \`Axis C $a $s\`"; echo "D-Pad/$n = \`Button D_${n^^}\`"; done >> "$UD/Config/GCPadNew.ini"
	printf 'Triggers/L = `Button L`\nTriggers/R = `Button R`\nOptions/Always Connected = True\nOptions/Background Input = True\n' >> "$UD/Config/GCPadNew.ini"
}
mkdir -p "$UD/Pipes"; [ -p "$UD/Pipes/coldboot" ] || mkfifo "$UD/Pipes/coldboot"
if [ ! -f "$LIB" ]; then
	truncate -s 600M "$LIB"; mkfs.vfat -F 32 "$LIB" > /dev/null; mmd -i "$LIB" ::/ROMS ::/ROMS/DS
	for g in ${GAMES:-mkds nsmb}; do mcopy -i "$LIB" "$(findrom $g)" ::/ROMS/DS/$g.nds || { rm -f "$LIB"; exit 4; }; done
fi
[ -n "$KEEP" ] || mdeltree -i "$LIB" ::/DiiS 2> /dev/null   # settings and saves of the last run
pgrep -x dolphin-emu > /dev/null && { echo "a Dolphin is already running"; exit 3; }
rm -rf "$OUT"; mkdir -p "$OUT"
mine() { local p; for p in $(pgrep -x dolphin-emu); do tr '\0' ' ' < /proc/$p/cmdline | grep -qF -- "$UD" && { echo $p; break; }; done; }
PID=""; stop() { [ -n "$PID" ] || PID=$(mine); [ -n "$PID" ] && kill -9 $PID 2> /dev/null; PID=""; sleep 1; [ -n "$(mine)" ] && echo "DOLPHIN LEFT RUNNING"; }
trap stop EXIT; trap 'exit 9' TERM INT
# Fastmem off: quitting ends in the loader's stub, which Dolphin has not (docs/ARCHITECTURE.md "Working notes")
setsid timeout ${TMO:-900} flatpak run org.DolphinEmu.dolphin-emu -u "$UD" -b -e "$ROOT/tools/benchmark/dols/$1.dol" "${DOLPHIN_MODE[@]}" -C Dolphin.Core.EmulationSpeed=1 \
	-C Dolphin.Core.WiiSDCard=True -C "Dolphin.General.WiiSDCardPath=$LIB" -C Dolphin.Core.Fastmem=False -C Dolphin.Input.BackgroundInput=True $DOLARGS > "$OUT/dolphin.log" 2>&1 9>&- &
sleep 2; for i in $(seq 1 20); do PID=$(mine); [ -n "$PID" ] && break; sleep 0.5; done
exec 7<> "$UD/Pipes/coldboot"; printf "SET MAIN 0.5 0.5\nSET C 0.5 0.5\n" >&7; rc=0
say() { echo "$1" >&7; }; alive() { kill -0 $PID 2> /dev/null; }; tap() { say "PRESS $1"; sleep ${2:-0.12}; say "RELEASE $1"; sleep 0.25; }
while read -r op a b c; do
	[ -z "$op" ] || [ "${op:0:1}" = '#' ] && continue
	alive || { echo "PROBLEM: Dolphin ended before: $op $a $b"; PID=""; rc=1; break; }
	case $op in
	w) sleep $a;; p) say "PRESS $a";; r) say "RELEASE $a";; t) tap $a $b;; stick) say "SET MAIN $a $b";; cstick) say "SET C $a $b";;
	rep) for i in $(seq 1 $a); do tap $c; sleep $b; done;;
	c) say "PRESS $a"; sleep 0.05; say "PRESS $b"; sleep 0.2; say "RELEASE $b"; say "RELEASE $a"; sleep 0.4;;
	s) W=$(timeout 5 xdotool search --onlyvisible --name 'OpenGL|Vulkan' 2> /dev/null | tail -1); timeout 10 import -window $W "$OUT/$a.png"; echo "picture $a";;
	exit) for i in $(seq 1 $((a * 2))); do alive || { echo "ended by itself after $i half seconds"; PID=""; break; }; sleep 0.5; done; [ -n "$PID" ] && { echo "PROBLEM: did not end"; rc=1; };;
	esac
done < "$SCRIPT"
exec 7>&-; stop; trap - EXIT; mdir -/ -i "$LIB" ::/DiiS > "$OUT/files.txt" 2> /dev/null; exit $rc
