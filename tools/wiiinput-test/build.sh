#!/bin/sh
# Host-only build - no devkitPPC/Wii toolchain needed. Every test_*.cpp here is one part's tests (main.cpp runs them all).
set -e
cd "$(dirname "$0")"
${CXX:-g++} -std=gnu++17 -Wall -Wextra -I../../source/input main.cpp test_*.cpp -o wiiinput_test
./wiiinput_test "$@"
rm -f wiiinput_test
