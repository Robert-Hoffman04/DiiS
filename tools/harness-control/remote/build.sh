#!/usr/bin/env bash
# build.sh <out.dol> [PC address] [version it says it is]: the committed source with remote control of the menus.
set -euo pipefail
H="$(cd "$(dirname "$0")" && pwd)"; ROOT="$(cd "$H/../../.." && pwd)"; OUT="$(realpath -m "$1")"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}" DEVKITPPC="${DEVKITPPC:-/opt/devkitpro/devkitPPC}"
T="$H/.tree"; rm -rf "$T"; mkdir -p "$T"; cd "$ROOT"
git ls-files -z source data Makefile res | tar -c --null -T - | tar -x -C "$T"; cp -r libwiiupdate "$T/"
python3 "$H/patch.py" "$T"
(cd "$T" && make -j8 TARGET=diis ${3:+DIIS_VERSION=$3} TESTDEFS="-DHARNESS_HOST=\\\"${2:-192.168.0.181}\\\"" > "$H/build.log" 2>&1) || { grep -a -m8 'error' "$H/build.log"; exit 1; }
cp "$T/diis.dol" "$OUT"; rm -rf "$T"; echo "$OUT"
