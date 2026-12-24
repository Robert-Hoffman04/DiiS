#!/usr/bin/env bash
# runall.sh <engine> [log dir]: every synthetic log and every game log: <engine> against ref.
cd "$(dirname "$0")"; B=${BIN:-../benchmark/results/sound/bin}; L=${2:-../benchmark/results/sound/log}; mkdir -p $B/out
for f in $B/syn/*.bin $L/*.bin; do n=$(basename $f .bin); [ $B/out/$n.ref.wav -nt $f ] && [ $B/out/$n.ref.wav -nt $B/ref ] || $B/ref $f $B/out/$n.ref.wav; $B/$1 $f $B/out/$n.$1.wav && python3 compare.py $B/out/$n.ref.wav $B/out/$n.$1.wav; done
