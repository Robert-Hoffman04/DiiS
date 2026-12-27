#!/usr/bin/env bash
# reference.sh <game> [step]: the same script in melonDS (build_melonds.sh first): $WORK/mds/<game>/fcrc.txt and f<frame>.ppm.
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$(cd "$HERE/../.." && pwd)"; WORK="${WORK:-$ROOT/tools/benchmark/results/coldboot}"
SD=""; UD=""; . "$HERE/setup.sh"
o="$WORK/mds/$1"; rm -rf "$o"; mkdir -p "$o"; len=$(python3 "$HERE/mkmovie.py" "$HERE/games/$1.txt" "$o/m.dmv") || exit 2
ROM="$(findrom "$1")"; [ -f "$ROM" ] || { echo "no game for games/$1.txt in $ROMDIRS"; exit 2; }
"$WORK/melonds_frames" "$ROM" "$o/m.dmv" $len "$o" ${2:-20} 2> "$o/log.txt" && echo "$1: $len frames in $o"
