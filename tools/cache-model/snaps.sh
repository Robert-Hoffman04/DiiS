# snaps.sh <dolname> <prefix> <memopt> tags...
cd "$(dirname "$0")"; D=../../dols; d=$1; p=$2; m=$3; shift 3
A=sd:/autotest
for t in "$@"; do case $t in mk) l="mkds|$A/roms/mkds.nds|$A/states/mkds_gameplay.ds0|3000|0|0";; rs) l="mkds_rs|$A/roms/mkds.nds|$A/states/mkds_gameplay.ds0|3000|7|1";; sm) l="sm64s|$A/roms/sm64.nds|$A/states/sm64_stage_slow.ds0|3000|0|0";; st) l="st|$A/roms/st.nds|$A/states/spirittracks_gameplay.ds0|3000|0|0";; esac
 BOOTSEC=${BOOTSEC:-17} timeout 460 python3 snap.py $PWD/$D/$d.dol $PWD/$d.elf "$l|0|$m" $PWD/run/${p}_$t 300 | grep -E 'at frame|mem2|ERR|left'; done
