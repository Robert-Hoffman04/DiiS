#!/bin/bash
# run.sh <dol name in tools/benchmark/dols> [interp|jit ..]: the test on both CPUs in Dolphin, from a harness build. Exit code 1 if anything is wrong.
HERE="$(cd "$(dirname "$0")" && pwd)"; CB="$HERE/../coldboot"; dol=$1; shift
[ -n "$dol" ] || { sed -n 2p "$0"; exit 2; }
[ -f "$HERE/out/smc.nds" ] || "$HERE/mk.sh" || exit 1
export WORK="${WORK:-$HERE/../benchmark/results/smc-test}" ROMDIRS="$HERE/out" DOLPHIN=fast STEP=5000 TMO=80; mkdir -p "$WORK"; WORK="$(cd "$WORK" && pwd)"
bad=0
for c in ${*:-interp jit}; do
	python3 "$HERE/results.py" "$WORK/user" 100 > "$WORK/$c.txt" & P=$!
	CPU=$c "$CB/run.sh" "$dol" smc "$dol-$c"
	wait $P || bad=1
	sed "s/^/$c: /" "$WORK/$c.txt"
done
exit $bad
