#!/usr/bin/env bash
# all.sh [-b] <dol name> [game ..]: the cold-boot check: every game (or the named ones), one line each, exit code 1 on a problem.
# -b builds the working tree as that dol first. MODE, CPU, CMDS, DOLPHIN .. as in run.sh; TAG is put before the run folders' names.
HERE="$(cd "$(dirname "$0")" && pwd)"; build=""; [ "$1" = -b ] && { build=1; shift; }
dol=${1:?usage: all.sh [-b] <dol name> [game ..]}; shift
if [ -n "$build" ]; then
	( . "$HERE/../benchmark/lib.sh"; build_dol "$dol" "-DDIIS_FORCE_ROM -DDIIS_AUTOLOADSTATE -DDIIS_HARNESS -DHARNESS_TRANSPORT_NET -DDIIS_PERFZONES -DDIIS_FORCE_CORE=1 -DDIIS_DETERMINISTIC_RTC -DDIIS_RTDIAG -DDSLZ_FRAMECRC" "" \
		&& cp "$BENCH_ROOT/build/$BENCH_TARGET.elf.map" "$DOLDIR/$dol.map" ) || exit 2
fi
[ $# -gt 0 ] || set -- $(cd "$HERE/games" && ls *.txt | sed 's/\.txt//')
bad=0; for g in "$@"; do "$HERE/run.sh" "$dol" "$g" "${TAG:-$dol}-$g"; case $? in 0) ;; 2) echo "   (skipped)";; *) bad=1;; esac; done
[ $bad = 0 ] && echo "COLD BOOT OK" || echo "COLD BOOT: PROBLEMS"; exit $bad
