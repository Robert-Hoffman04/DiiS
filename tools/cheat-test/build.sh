#!/bin/sh
# Host-only tests of the cheat code (no devkitPPC, no Dolphin): build.sh [random programs]
set -e
cd "$(dirname "$0")"
OUT=../benchmark/results/cheat-test   # gitignored
mkdir -p $OUT
g++ -std=gnu++17 -g -Wall -Wno-unknown-pragmas -fsanitize=address,undefined -I../../source host.cpp ../../source/cheat_ar.cpp \
    ../../source/library/lib_cheats.cpp ../../source/library/library.cpp ../../source/library/lib_rom.cpp \
    ../../source/library/lib_ini.cpp ../../source/library/lib_png.cpp ../../source/safe_file.cpp -lz -o $OUT/host
python3 test.py $OUT "$@"
