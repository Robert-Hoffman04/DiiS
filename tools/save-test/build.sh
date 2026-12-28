#!/bin/bash
# Host-only tests (no devkitPPC, no Dolphin): source/safe_file.cpp against power cuts (main.cpp), the DS save chip (chip.cpp),
# the GBA EEPROM file (eeprom.cpp).
#   tools/save-test/build.sh [full]
# libfat's source is fetched once, at the version of the installed libfat-ogc 2.1.0.
set -e -o pipefail
cd "$(dirname "$0")"
OUT=../benchmark/results/save-test   # gitignored
mkdir -p $OUT
DVM=$OUT/libdvm FF=$OUT/fatfs
[ -d $DVM ] || git clone -q --branch v2.1.0 https://github.com/devkitPro/libdvm $DVM
[ -d $FF ] || { git clone -q https://github.com/devkitPro/fatfs-mod $FF; git -C $FF checkout -q 6d3e8f8; }
INC="-Ishim -I. -I$DVM/include -I$DVM/source -I$FF/source"
for f in $FF/source/ff.c $FF/source/ffunicode.c $DVM/source/dvm_cache.c $DVM/source/fat_driver.c; do
	gcc -g -O2 -w -DLIBDVM_BUFFER_ALIGN=32 -Dtime=t_time $INC -include time.h -c $f -o $OUT/$(basename $f .c).o
done
g++ -std=gnu++17 -g -O2 -Wall -Wno-unknown-pragmas -DSAFE_FILE_TEST $INC main.cpp ../../source/safe_file.cpp \
	$OUT/{ff,ffunicode,dvm_cache,fat_driver}.o -lz -o $OUT/save_test
# A 32 GB card has FAT32 with 32 KB clusters, a 2 GB one FAT16 with 32 KB; small clusters test chains and directories.
mk() { rm -f $OUT/$1; truncate -s $2 $OUT/$1; /sbin/mkfs.fat -F $3 -s $4 $OUT/$1 >/dev/null
	mmd -i $OUT/$1 ::/DiiS ::/DiiS/games ::/DiiS/games/AMCE; }
export MTOOLS_SKIP_CHECK=1
mk fat32.img 3G 32 64
mk fat16.img 64M 16 4
rc=0
# mc.cpp's own headers would win over the stand-ins next to it: compile a copy.
mkdir -p $OUT/mc; cp ../../source/mc.cpp $OUT/mc/
g++ -std=gnu++17 -g -O1 -w -fsigned-char -fsanitize=address,undefined -fno-sanitize=alignment -Imcshim -I$OUT/mc -I../../source chip.cpp ../../source/safe_file.cpp ../../source/readwrite.cpp -lz -o $OUT/chip_test
$OUT/chip_test $OUT/mc | grep -v "^Save type\|^DeSmuME\|^Auto\|^Missing\|^Not a\|^Save file" || rc=1
mkdir -p $OUT/gba; cp ../../source/gba_backup.cpp $OUT/gba/
g++ -std=gnu++17 -g -O1 -w -fsanitize=address,undefined -fno-sanitize=alignment -Igbashim -I$OUT/gba -I../../source eeprom.cpp ../../source/safe_file.cpp ../../source/readwrite.cpp -lz -o $OUT/eeprom_test
$OUT/eeprom_test $OUT/gba $EEPROM_FILES | grep -v "^Save \|^Old save" || rc=1   # EEPROM_FILES="<old DiiS .sav> <mGBA .sav> <ROM>"
for i in fat32 fat16; do $OUT/save_test $OUT/$i.img "$@" || rc=1; done
exit $rc
