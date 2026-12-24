#!/usr/bin/env bash
# sim.sh <snapdir> <elf> [warm frames] [frames]   (env: L2FM PCS C3 LAT_* ...)
cd "$(dirname "$0")"; S=$1; E=$2; SY=$S/elf.sym; [ $SY -nt $E ] || /opt/devkitpro/devkitPPC/bin/powerpc-eabi-nm -C -n $E > $SY
a(){ grep -m1 -E " $1\$" $SY | cut -d' ' -f1; }
w(){ python3 -c "import sys;f=open('$S/mem1.bin','rb');f.seek(0x$1-0x80000000+$2);print(f.read(4).hex())"; }
A9=$(a jitCacheArm9); A7=$(a jitCacheArm7)
export ZONEADDR=$(a '_ZL5s_cur.lto_priv.0'); [ -z "$ZONEADDR" ] && ZONEADDR=$(a 's_cur')
export A9LO=$(w $A9 0) A7LO=$(w $A7 0); export A9HI=$(printf %x $((0x$A9LO+0x$(w $A9 4)))) A7HI=$(printf %x $((0x$A7LO+0x$(w $A7 4))))
ZN=$(python3 - <<P
import re;s=open('../../source/perf_zones.cpp').read();i=s.index('k_name[PZ_COUNT]');print(','.join(re.findall(r'"(\w+)"',s[i:s.index('};',i)])))
P
)
[ -n "$VERB" ] && echo "zone $ZONEADDR arm9 $A9LO-$A9HI arm7 $A7LO-$A7HI words $(w $A9 0) $(w $A9 4) $(w $A9 8)"
./${SIM:-bwsim} $S $SY $ZN ${3:-3} ${4:-12}
