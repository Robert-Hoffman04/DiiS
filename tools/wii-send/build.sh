#!/bin/sh
# Builds agent.dol (wii.py starts it on the Wii).
set -e
cd "$(dirname "$0")"
D=${DEVKITPRO:-/opt/devkitpro}
# (the PC it falls back to: this one)
H=${PC_HOST:-$(ip -4 route get 192.168.0.79 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')}
F="$TESTDEFS -DPC_HOST=\\\"${H:-127.0.0.1}\\\" -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float"
eval "\"$D/devkitPPC/bin/powerpc-eabi-g++\"" $F -O2 -Wall -I"$D/libogc/include" -I"$D/portlibs/ppc/include" agent.cpp -L"$D/libogc/lib/wii" -L"$D/portlibs/ppc/lib" -lfat -lwiiuse -lbte -logc -lm -lz -o agent.elf
"$D/tools/bin/elf2dol" agent.elf agent.dol
rm agent.elf
