#!/bin/bash
# Build the two hand-written synthetic GBA test ROMs (gradient /
# checkerboard). Local-only test aids, same
# handling as before: sources are committed (tools/gba-refcheck/*.s), the
# assembled .gba outputs are not (see .gitignore).
set -euo pipefail
cd "$(dirname "$0")"

: "${DEVKITARM:=/opt/devkitpro/devkitARM}"
AS="$DEVKITARM/bin/arm-none-eabi-as"
LD="$DEVKITARM/bin/arm-none-eabi-ld"
OBJCOPY="$DEVKITARM/bin/arm-none-eabi-objcopy"

for f in "$AS" "$LD" "$OBJCOPY"; do
    [ -x "$f" ] || { echo "missing tool: $f" >&2; exit 1; }
done

build_one() {
    local name="$1" title="$2" code="$3"
    "$AS" -mcpu=arm7tdmi -o "${name}.o" "${name}.s"
    "$LD" -Ttext=0x080000C0 -e_start -o "${name}.elf" "${name}.o"
    "$OBJCOPY" -O binary "${name}.elf" "${name}.raw"
    python3 make_header.py "${name}.raw" "${name}.gba" "$title" "$code"
}

build_one gradient      "GRADIENT"   "AGRE"
build_one checkerboard  "CHECKER"    "ACHE"
build_one affinecheck   "AFFCHECK"   "AAFF"
build_one objcheck      "OBJCHECK"   "AOBJ"
build_one irqsoak       "IRQSOAK"    "AIRQ"
build_one dsound        "DSOUND"     "ADSN"
build_one waitcnt       "WAITCNT"    "AWAI"
build_one dmavcap       "DMAVCAP"    "ADVC"
build_one windowcheck   "WINCHECK"   "AWIN"
build_one winblend      "WINBLEND"   "AWBL"
build_one objcache      "OBJCACHE"   "AOCA"
build_one bgcache       "BGCACHE"    "ABGC"
build_one ci8check      "CI8CHECK"   "ACI8"
build_one bmp4check     "BMP4CHECK"  "ABM4"
build_one winlayeroff   "WINLAYOFF"  "AWLO"
build_one affinezoom    "AFFZOOM"    "AAZM"
build_one affinemag     "AFFMAG"     "AAMG"
build_one affineshrink  "AFFSHRINK"  "AASH"
build_one affinenowrap  "AFFNOWRAP"  "AANW"
build_one dirtygate     "DIRTYGATE"  "ADGT"
build_one dirtybmp      "DIRTYBMP"   "ADGB"
build_one lztrans       "LZTRANS"    "ALZT"
build_one bgpatch       "BGPATCH"    "ABGP"
build_one lzsplit       "LZSPLIT"    "ALZS"
build_one mosaicbg      "MOSAICBG"   "AMBG"
build_one winhdma       "WINHDMA"    "AWHD"
build_one scrollhdma    "SCROLLHDMA" "ASHD"
build_one objwin        "OBJWIN"     "AOWN"
build_one affhdma       "AFFHDMA"    "AAHD"
build_one effx          "EFFX"       "AEFX"
build_one fade          "FADE"       "AFAD"
build_one alphax        "ALPHAX"     "AALX"
build_one alpha2        "ALPHA2"     "AAL2"
build_one blendhdma     "BLENDHDMA"  "ABLH"
build_one bmpfx         "BMPFX"      "ABMF"
build_one bmpprio       "BMPPRIO"    "ABMP"
build_one bgenable      "BGENABLE"   "ABGE"
build_one semiobj       "SEMIOBJ"    "ASOB"
build_one objtile8      "OBJTILE8"   "AOT8"
build_one bytewrite     "BYTEWRITE"  "ABYW"
build_one objfade       "OBJFADE"    "AOBF"
build_one affmosaic     "AFFMOSAIC"  "AAMO"
build_one palfx         "PALFX"      "APFX"
build_one planepatch    "PLANEPATCH" "APLP"
build_one mosfx         "MOSFX"      "AMFX"

echo "built: $(pwd)/gradient.gba $(pwd)/checkerboard.gba $(pwd)/affinecheck.gba $(pwd)/irqsoak.gba $(pwd)/dsound.gba $(pwd)/waitcnt.gba $(pwd)/dmavcap.gba $(pwd)/windowcheck.gba $(pwd)/winblend.gba $(pwd)/objcache.gba $(pwd)/bgcache.gba $(pwd)/ci8check.gba $(pwd)/bmp4check.gba $(pwd)/winlayeroff.gba $(pwd)/affinezoom.gba $(pwd)/affinemag.gba $(pwd)/affineshrink.gba $(pwd)/affinenowrap.gba $(pwd)/dirtygate.gba $(pwd)/dirtybmp.gba $(pwd)/lztrans.gba $(pwd)/bgpatch.gba $(pwd)/lzsplit.gba $(pwd)/mosaicbg.gba $(pwd)/winhdma.gba $(pwd)/scrollhdma.gba $(pwd)/objwin.gba $(pwd)/affhdma.gba $(pwd)/effx.gba $(pwd)/fade.gba $(pwd)/alphax.gba $(pwd)/alpha2.gba $(pwd)/blendhdma.gba $(pwd)/bmpfx.gba $(pwd)/bmpprio.gba $(pwd)/bgenable.gba $(pwd)/semiobj.gba $(pwd)/objtile8.gba $(pwd)/bytewrite.gba $(pwd)/objfade.gba $(pwd)/affmosaic.gba $(pwd)/palfx.gba $(pwd)/planepatch.gba $(pwd)/mosfx.gba"
