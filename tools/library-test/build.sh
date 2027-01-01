#!/bin/sh
# Host-only build - no devkitPPC/Wii toolchain needed, see main.cpp header.
set -e
cd "$(dirname "$0")"
g++ -std=gnu++17 -Wall -DSAFE_FILE_TEST -I. -c ../../source/safe_file.cpp -o safe_file.o   # its writes can be cut (safe_file_test.h)
g++ -std=gnu++17 -Wall -I../../source main.cpp \
    ../../source/library/lib_rom.cpp ../../source/library/lib_args.cpp ../../source/library/lib_png.cpp \
    ../../source/library/lib_ini.cpp ../../source/library/library.cpp ../../source/library/lib_buttons.cpp safe_file.o \
    -lz -o library_test
rm -f safe_file.o
./library_test "$@"
