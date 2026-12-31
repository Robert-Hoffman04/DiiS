#!/bin/sh
# Host-only build of the savestate check (source/state_check.cpp). Arguments: real savestates, which it must accept (read only).
set -e
cd "$(dirname "$0")"
g++ -std=gnu++17 -O2 -Wall -Wno-unknown-pragmas -fsanitize=address,undefined -I../../source main.cpp ../../source/state_check.cpp -lz -o state_test
./state_test "$@"
rm -f state_test
