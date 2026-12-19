#!/usr/bin/env python3
# Usage: python3 tools/gen_savedb.py <melonDS>/src/ROMList.cpp source/mc_savedb.h
# Generate source/mc_savedb.h from melonDS src/ROMList.cpp.
import re,sys
src,out=sys.argv[1],sys.argv[2]
ents=[(int(a,16),int(c,16)) for a,b,c in re.findall(r'\{0x([0-9A-F]+), 0x([0-9A-F]+), 0x([0-9A-F]+)\}',open(src).read())]
ents=sorted((c,t) for c,t in ents if 1<=t<=7)
codes=[c for c,t in ents]; assert len(set(codes))==len(codes)
L=[]
L.append('//Generated from melonDS src/ROMList.cpp (melonDS 906e9ebb), entries with a SPI backup chip only.')
L.append('//Key: the 4-char ROM game code (header 0x0C) read little-endian. Type: melonDS SaveMemType,')
L.append('//1 EEPROM 512 B, 2 EEPROM 8 KB, 3 EEPROM 64 KB, 4 EEPROM/FRAM 128 KB, 5 FLASH 256 KB, 6 FLASH 512 KB, 7 FLASH 1 MB.')
L.append('//No-save (0) and NAND (8-10) titles are left out and fall back to the autodetect.')
L.append('#ifndef MC_SAVEDB_H')
L.append('#define MC_SAVEDB_H')
L.append('')
L.append('static const u32 kSaveDbCount = %d;' % len(ents))
L.append('static const u32 kSaveDbCodes[%d] = {' % len(ents))
for i in range(0,len(codes),8):
    L.append('\t'+''.join('0x%08X,' % c for c in codes[i:i+8]))
L.append('};')
L.append('static const u8 kSaveDbTypes[%d] = {' % len(ents))
ts=[t for c,t in ents]
for i in range(0,len(ts),32):
    L.append('\t'+''.join('%d,' % t for t in ts[i:i+32]))
L.append('};')
L.append('')
L.append('#endif')
open(out,'w').write('\n'.join(L)+'\n')
print(len(ents))
