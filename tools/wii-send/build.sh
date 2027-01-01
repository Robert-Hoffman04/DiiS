#!/bin/sh
# Builds send.dol (send.py starts it on the Wii).
set -e
cd "$(dirname "$0")"
D=${DEVKITPRO:-/opt/devkitpro}
F="$TESTDEFS -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float"
"$D/devkitPPC/bin/powerpc-eabi-g++" $F -O2 -Wall -I"$D/libogc/include" -I"$D/portlibs/ppc/include" send.cpp -L"$D/libogc/lib/wii" -L"$D/portlibs/ppc/lib" -lfat -logc -lm -lz -o send.elf
"$D/tools/bin/elf2dol" send.elf send.dol
rm send.elf
