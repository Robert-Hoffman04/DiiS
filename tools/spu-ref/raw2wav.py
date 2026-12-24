#!/usr/bin/env python3
"""raw2wav.py <in.raw> <out.wav> [rate]: big-endian s16 stereo (the emulator's own dumps) to WAV. 32728: the DS's rate."""
import sys, numpy as np
from scipy.io import wavfile
x = np.fromfile(sys.argv[1], '>i2'); wavfile.write(sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 48000, x[:len(x) // 2 * 2].reshape(-1, 2).astype(np.int16))
