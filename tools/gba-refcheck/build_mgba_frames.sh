#!/usr/bin/env bash
# build_mgba_frames.sh [dir]: clone mGBA 0.10.5 into dir (default: tools/benchmark/results/mgba-ref) and build
# dir/mgba_frames, the per-frame reference of compare_frames.py. No Qt / SDL / ffmpeg.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
D="${1:-$HERE/../benchmark/results/mgba-ref}"; mkdir -p "$D"; D="$(cd "$D" && pwd)"
[ -d "$D/mgba-src" ] || git clone -q --depth 1 --branch 0.10.5 https://github.com/mgba-emu/mgba.git "$D/mgba-src"
OPTS="-DCMAKE_BUILD_TYPE=Release -DBUILD_QT=OFF -DBUILD_SDL=OFF -DUSE_FFMPEG=OFF -DUSE_ZLIB=OFF -DUSE_LIBZIP=OFF
  -DUSE_MINIZIP=OFF -DUSE_PNG=OFF -DUSE_SQLITE3=OFF -DUSE_ELF=OFF -DUSE_LUA=OFF -DUSE_EDITLINE=OFF -DUSE_EPOXY=OFF
  -DUSE_DISCORD_RPC=OFF -DBUILD_GL=OFF -DBUILD_GLES2=OFF -DBUILD_GLES3=OFF -DENABLE_SCRIPTING=OFF -DBUILD_SHARED=OFF
  -DBUILD_STATIC=ON -DUSE_DEBUGGERS=OFF -DM_CORE_GB=OFF"
if [ ! -f "$D/mgba-build16/libmgba.a" ]; then
	mkdir -p "$D/mgba-build16"
	(cd "$D/mgba-build16" && CFLAGS=-DCOLOR_16_BIT cmake ../mgba-src $OPTS > cmake.log && make -j8 mgba > make.log)
fi
gcc -O2 -o "$D/mgba_frames" "$HERE/mgba_frames.c" -I"$D/mgba-src/include" -I"$D/mgba-build16/include" \
	-DM_CORE_GBA -DBUILD_STATIC -DUSE_PTHREADS -DUSE_LZMA -D_GNU_SOURCE -DCOLOR_16_BIT "$D/mgba-build16/libmgba.a" -lm -lpthread
echo "$D/mgba_frames"
