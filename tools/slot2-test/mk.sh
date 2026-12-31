#!/bin/bash
# mk.sh <name> <game code>: builds out/<name>.nds from <name>.c (devkitARM, ndstool)
n=${1:-memory}; code=${2:-MEMX}
cd "$(dirname "$0")"; mkdir -p out; export PATH=/opt/devkitpro/devkitARM/bin:/opt/devkitpro/tools/bin:$PATH
F="-O2 -marm -ffreestanding -nostdlib -fno-tree-loop-distribute-patterns -Wl,--no-warn-rwx-segments"
arm-none-eabi-gcc -mcpu=arm946e-s $F -DARM9 -Wl,-Ttext=0x02004A00,--section-start=.init=0x02004000 crt9.S $n.c -o out/a9.elf && arm-none-eabi-gcc -mcpu=arm7tdmi $F -Wl,-Ttext=0x03800100,--section-start=.init=0x03800000 crt7.S $n.c -o out/a7.elf || exit 1
for i in 9 7; do arm-none-eabi-objcopy -O binary out/a$i.elf out/a$i.bin; done
ndstool -c out/$n.nds -g $code 01 SLOT2TEST -h 0x4000 -r9 0x2004000 -e9 0x2004800 -r7 0x3800000 -e7 0x3800000 -9 out/a9.bin -7 out/a7.bin > /dev/null && ls -l out/$n.nds
