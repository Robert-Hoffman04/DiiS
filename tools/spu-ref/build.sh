#!/usr/bin/env bash
# build.sh [out dir]: ref, melon, old, new and gen the synthetic logs (<out>/syn). MELONDS: a melonDS git checkout ("" = without it).
set -e
cd "$(dirname "$0")"; H=$PWD; O=${1:-$H/../benchmark/results/sound/bin}; MELONDS=${MELONDS-$H/../../../MelonDS-PowerPC}; OLD=ea58781
mkdir -p $O/src_old $O/src_new $O/src_melon/blip-buf; O=$(cd $O && pwd)
CC="g++ -O2 -Wall -Wno-unused -Wno-unused-result"
$CC -o $O/ref ref.cpp
cp ../../source/SPU.cpp ../../source/SPU.h ../../source/spu_out.cpp ../../source/spu_out.h $O/src_new/
$CC -Idiis-shim -I. -I$O/src_new -o $O/new new.cpp
for f in SPU.cpp SPU.h; do git show $OLD:source/$f > $O/src_old/$f; done
g++ -O2 -w -include cassert -Idiis-shim -I$O/src_old -I. -o $O/old old.cpp
if [ -n "$MELONDS" ] && [ -d "$MELONDS/.git" ]; then
	for f in SPU.cpp SPU.h blip-buf/blip_buf.c blip-buf/blip_buf.h; do git -C "$MELONDS" show HEAD:src/$f > $O/src_melon/$f; done
	g++ -std=c++20 -O2 -w -Imelon-shim -I$O/src_melon -o $O/melon melon.cpp $O/src_melon/SPU.cpp -x c++ $O/src_melon/blip-buf/blip_buf.c -lm
fi
python3 synth.py $O/syn
