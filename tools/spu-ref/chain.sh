#!/usr/bin/env bash
# chain.sh: what the audio thread plays (new) at full speed, off speed and at the pace of real Wii runs (results/sound/pace_*.txt)
cd "$(dirname "$0")"; O=../benchmark/results/sound; B=$O/bin
for x in "mkds 1" "st 1" "nsmb 1" "indy 1" "hg 1" "kirby 1" "mkds 0.997" "mkds 1.003" "mkds 0.6" "mkds $O/pace_mkds.txt" "st $O/pace_st.txt" "mkds 2.5"; do set -- $x; $B/new $O/log/$1.bin $B/out/chain.wav -1 $2; echo -n "$1 pace ${2##*/}: "; python3 compare.py $B/out/$1.ref.wav $B/out/chain.wav; done
