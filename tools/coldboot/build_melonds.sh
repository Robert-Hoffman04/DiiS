#!/usr/bin/env bash
# build_melonds.sh: melonDS 1.1's core from its public source, without its window, and melonds_frames on top of it.
# Everything goes to $WORK (default tools/benchmark/results/coldboot); run.sh finds the program there.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"; WORK="${WORK:-$HERE/../benchmark/results/coldboot}"; mkdir -p "$WORK"; WORK="$(cd "$WORK" && pwd)"
[ -d "$WORK/melonDS-src" ] || git clone -q --depth 1 --branch 1.1 https://github.com/melonDS-emu/melonDS.git "$WORK/melonDS-src"
cmake -S "$WORK/melonDS-src" -B "$WORK/melonDS-build" -DCMAKE_BUILD_TYPE=Release -DBUILD_QT_SDL=OFF -DENABLE_OGLRENDERER=OFF \
	-DENABLE_GDBSTUB=OFF -DENABLE_LTO_RELEASE=OFF > "$WORK/melonDS-cmake.log"
cmake --build "$WORK/melonDS-build" -j"$(nproc)" > "$WORK/melonDS-build.log" 2>&1
A="$(find "$WORK/melonDS-build" -name libcore.a)"
g++ -std=c++17 -O2 -w -DJIT_ENABLED -I"$WORK/melonDS-src/src" -I"$WORK/melonDS-build/src" "$HERE/melonds_frames.cpp" "$A" \
	$(find "$WORK/melonDS-build" -name libteakra.a) -lpthread -o "$WORK/melonds_frames"
echo "built $WORK/melonds_frames"
