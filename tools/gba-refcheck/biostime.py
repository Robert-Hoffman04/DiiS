#!/usr/bin/env python3
"""biostime.py <picture A> <picture B>: cycles per call of biostime.gba's cases (loop included) in A and B, and the difference."""
import sys
import numpy as np
from PIL import Image
CASES = [(4096, 'Div 100/7'), (4096, 'Div max/1'), (4096, 'Div -1000/3'), (4096, 'Div 3/1000'), (4096, 'DivArm 100/7'),
 (1024, 'Sqrt 0'), (1024, 'Sqrt 2'), (1024, 'Sqrt 10000'), (1024, 'Sqrt max'), (4096, 'ArcTan 1234'), (4096, 'ArcTan 4000'),
 (4096, 'ArcTan2 y=0'), (4096, 'ArcTan2 x=0'), (4096, 'ArcTan2 x>y'), (4096, 'ArcTan2 x<y'), (4096, 'ArcTan2 neg'),
 (512, 'CpuSet 16h EW-EW'), (64, 'CpuSet 512h EW-EW'), (64, 'CpuSet 512h ROM-IW'), (64, 'CpuSet fill 512h VRAM'), (512, 'CpuSet 16w EW-IW'),
 (64, 'CpuSet 256w ROM-EW'), (64, 'CpuSet fill 256w IW'), (4096, 'CpuSet 0'), (512, 'Fast 16 EW-EW'), (64, 'Fast 256 ROM-VRAM'),
 (64, 'Fast fill 256 IW'), (4096, 'Fast 1'), (1024, 'BgAffine 1'), (1024, 'BgAffine 2'), (1024, 'ObjAffine 1'), (1024, 'ObjAffine 4'),
 (1024, 'ObjAffine 4 step 8'), (16, 'BitUnPack 1-4 EW'), (16, 'BitUnPack 2-8 EW'), (16, 'BitUnPack 4-8 VRAM'), (16, 'BitUnPack 4-8 IW'),
 (8, 'LZ literals EW'), (8, 'LZ literals VRAM'), (8, 'LZ literals IW'), (8, 'LZ 3s EW'), (8, 'LZ 3s VRAM'), (8, 'LZ 18s EW'), (8, 'LZ 18s VRAM'),
 (8, 'LZ 18s IW'), (8, 'LZ mixed EW'), (8, 'LZ mixed VRAM'), (8, 'Huff 8 EW'), (8, 'Huff 8 IW'), (8, 'Huff 4 EW'),
 (8, 'RL fill 64 EW'), (8, 'RL fill 64 VRAM'), (8, 'RL fill 4 EW'), (8, 'RL fill 4 VRAM'), (8, 'RL lit 64 EW'), (8, 'RL lit 64 VRAM'),
 (8, 'RL lit 2 IW'), (8, 'RL lit 2 VRAM'), (8, 'Diff8 EW'), (8, 'Diff8 IW'), (8, 'Diff8 VRAM'), (8, 'Diff16 EW'), (8, 'Diff16 VRAM'),
 (8, 'Checksum'), (1024, 'MidiKey 60'), (1024, 'MidiKey 100'), (64, 'RamReset 0'), (64, 'RamReset palette'), (8, 'RamReset VRAM'),
 (64, 'RamReset OAM'), (64, 'RamReset serial'), (64, 'RamReset sound'), (8, 'SoundBias')]
def read(p):
    x = np.asarray(Image.open(p).convert('RGB').crop((0, 0, 240, 160))).astype(int) >> 3
    v = (x[..., 0] | x[..., 1] << 5 | x[..., 2] << 10).reshape(-1)
    if v[-1] != 0x7FFF: sys.exit(p + ': not finished')
    return [(v[2 * i] | v[2 * i + 1] << 15) / CASES[i % len(CASES)][0] for i in range(2 * len(CASES))]
a, b = read(sys.argv[1]), read(sys.argv[2]); N = len(CASES)
for i, (n, name) in enumerate(CASES):
    print('%2d %-22s' % (i, name), ' '.join('%10.1f /%10.1f %+7.1f%% ' % (a[k], b[k], 100 * (a[k] / b[k] - 1)) for k in (i, i + N)))
bad = [abs(a[k] - b[k]) > max(3, 0.02 * b[k]) + 2012 / CASES[k % N][0] for k in range(2 * N)]
print('more than 2 % (and 3 cycles, and the grain of the timers) apart:', sum(bad), 'of', 2 * N)
