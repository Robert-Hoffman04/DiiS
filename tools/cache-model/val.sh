cd "$(dirname "$0")"; R=../../../../hw-runs/run14_autotest
for p in "r14_mk mkds" "r14_sm sm64s" "r14_st st" "r14_rs mkds_rs"; do set -- $p; (timeout 110 ./sim.sh run/$1 $R/boot.elf 3 ${N:-60} > run/$1.out 2>&1; python3 cmp.py run/$1.out $2 > run/$1.cmp 2>&1) & done; wait; for i in mk sm st rs; do echo "== $i"; cat run/r14_$i.cmp;  grep -h 'DIE\|instr/frame' run/r14_$i.out; done
