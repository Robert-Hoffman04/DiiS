#!/usr/bin/env bash
#-----------------------------------------------------------------------------
# DiiS benchmark - sscheck.sh
#
# Savestate round-trip gate. For every scenes.conf scene with sscheck=N in
# its opts column: boot it (state staged as usual), send PKT_CTRL
# "sscheck N", run to frame N+5 and read the device's verdict line from
# profile.log:
#     sscheck ok frame=N bytes=<len> hash=<crc32>
#     sscheck FAIL frame=N bytes=<a>/<b> ndiff=<n> first=<chunk>[.<field>]+<off> @<abs>
# (source/harness/harness_sscheck.h). Exit 0 only if every scene says ok.
#
# Usage: tools/benchmark/sscheck.sh [--no-build] [--dol NAME] [--scenes "sm64 minishg"]
#                                   [--mode fast|accurate|software] [--cpumode jit|interp]
# Output: tools/benchmark/results/sscheck_<stamp>/<scene>/ (capture.py dir).
#-----------------------------------------------------------------------------
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$HERE/lib.sh"

DO_BUILD=1 DOL=sscheck SCENE_FILTER="" MODE=fast CPU=jit
while [ $# -gt 0 ]; do
	case "$1" in
		--no-build) DO_BUILD=0 ;;
		--dol)      DOL="$2"; shift ;;
		--scenes)   SCENE_FILTER="$2"; shift ;;
		--mode)     MODE="$2"; shift ;;
		--cpumode)  CPU="$2"; shift ;;
		-h|--help)  sed -n 3,16p "$0"; exit 0 ;;
		*)          echo "unknown option: $1" >&2; exit 2 ;;
	esac
	shift
done

bench_preflight
in_filter() { local list="$1" v="$2"; [ -z "$list" ] && return 0; case " $list " in *" $v "*) return 0 ;; *) return 1 ;; esac; }

# Same TESTDEFS as run.sh's perf dol: the check is a runtime command, not a build flag.
[ "$DO_BUILD" = 1 ] && build_dol "$DOL" \
	"-DDIIS_FORCE_ROM -DDIIS_AUTOLOADSTATE -DDIIS_HARNESS -DHARNESS_TRANSPORT_NET -DDIIS_PERFZONES -DDIIS_FORCE_CORE=1" ""
[ -f "$DOLDIR/$DOL.dol" ] || die "missing $DOLDIR/$DOL.dol"

RUNDIR="$HERE/results/sscheck_$(date -u +%Y%m%dT%H%M%SZ)"
mkdir -p "$RUNDIR"
bench_sd_snapshot "$RUNDIR"
trap bench_sd_restore EXIT

NOK=0 NFAIL=0
while IFS='|' read -r id rom window label timeout state opts; do
	id="$(trim "${id:-}")"
	[ -z "$id" ] && continue
	case "$id" in \#*) continue ;; esac
	in_filter "$SCENE_FILTER" "$id" || continue
	ssf="$(trim "${opts:-}" | tr ' ' '\n' | sed -n 's/^sscheck=\([0-9]*\)$/\1/p' | head -1)"
	[ -n "$ssf" ] || continue
	rom="$(trim "${rom:-}")"; state="$(trim "${state:-}")"
	timeout="$(trim "${timeout:-}" | sed 's/[^0-9]//g')"
	rom="${rom/#\~/$HOME}"; case "$rom" in /*) : ;; *) rom="$BENCH_ROOT/$rom" ;; esac
	[ -f "$rom" ] || { echo ">> skip $id: rom not found ($rom)"; continue; }
	if [ -n "$state" ]; then
		state="${state/#\~/$HOME}"; case "$state" in /*) : ;; *) state="$BENCH_ROOT/$state" ;; esac
		[ -f "$state" ] || { echo ">> skip $id: state not found ($state)"; continue; }
	fi

	out="$RUNDIR/$id"
	echo ">> sscheck $id @$ssf ($MODE/$CPU)"
	dolphin_kill; sleep 2
	stage_rom "$rom" "$state"
	capture_run "$DOL" "$out" --ctrl-cmd "rendermode $MODE" --ctrl-cmd "cpumode $CPU" \
		--ctrl-cmd "sscheck $ssf" --until-frame "$((ssf + 5))" --timeout "${timeout:-180}"
	v="$(grep -a '^sscheck \(ok\|FAIL\)' "$out/profile.log" 2>/dev/null | head -1)"
	grep -a '^sscheck diff' "$out/profile.log" 2>/dev/null | sed 's/^/     /'
	case "$v" in
		"sscheck ok"*) echo "   PASS $id: $v"; NOK=$((NOK + 1)) ;;
		"")            echo "   FAIL $id: no sscheck verdict (frame reached: $(grep -ao '"frame": *[0-9]*' "$out/summary.json" 2>/dev/null))"; NFAIL=$((NFAIL + 1)) ;;
		*)             echo "   FAIL $id: $v"; NFAIL=$((NFAIL + 1)) ;;
	esac
done < "$HERE/scenes.conf"

bench_sd_restore; trap - EXIT
pgrep -x dolphin-emu >/dev/null && { echo "!! dolphin still running, killing"; dolphin_kill; }
echo "sscheck: $NOK ok, $NFAIL fail   ($RUNDIR)"
[ "$NFAIL" = 0 ] && [ "$NOK" -gt 0 ]
