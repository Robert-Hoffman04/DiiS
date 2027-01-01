#!/usr/bin/env bash
# build.sh <PC address>: probe.dol, connecting to wii_control.py there.
set -euo pipefail
H="$(cd "$(dirname "$0")" && pwd)"; S="$H/../../../source/harness"
P="${DEVKITPRO:-/opt/devkitpro}"; G="${DEVKITPPC:-$P/devkitPPC}/bin/powerpc-eabi-g++"
"$G" -DGEKKO -DHW_RVL -mrvl -mcpu=750 -meabi -mhard-float -O2 -DDIIS_HARNESS -DHARNESS_HOST="\"${1:?usage: build.sh <PC address>}\"" \
	-I"$P/libogc/include" -I"$S" "$H/probe.cpp" "$S/harness_net.cpp" -L"$P/libogc/lib/wii" -lfat -lwiiuse -lbte -logc -lm -o "$H/probe.elf"
"$P/tools/bin/elf2dol" "$H/probe.elf" "$H/probe.dol" >/dev/null
echo "$H/probe.dol"
