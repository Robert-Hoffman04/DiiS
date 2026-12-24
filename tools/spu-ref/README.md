# spu-ref: is the DS sound right?

Everything runs on the PC, on logs of real games.

- `ref.cpp`: the reference, a plain integer mixer after GBATEK "DS Sound", sample by sample, with the
  channel and capture FIFOs. Stops before the 10-bit DAC.
- `melon.cpp`: melonDS's own SPU.cpp (taken unmodified from a local git checkout by `build.sh`, not copied
  into this repo). Equal to `ref` bit for bit on all logs. One exception: an IMA-ADPCM loop from word 0
  (LEGO Indiana Jones), where melonDS runs 3 bytes further off the data with every pass. `ref` takes it as
  "the header again"; what a real DS does there is not known.
- `new.cpp`: `source/SPU.cpp` and `source/spu_out.cpp` themselves, compiled for the PC.
- `old.cpp`: DiiS's SPU.cpp up to commit ea58781, with its audio thread's 8 ms blocks.

`build.sh` builds all four and the synthetic logs (`synth.py`: one per format, volume / timer steps, capture).

| tool | does |
|---|---|
| `runall.sh <engine>` | every log: `<engine>` against `ref` |
| `compare.py ref.wav x.wav` | offset, wander, SNR, largest error, extra clicks |
| `exact.py ref.wav x.wav` | sample for sample, where they differ |
| `notes.py <engine> log...` | note by note: start error, likeness, notes that are wrong |
| `chain.sh` | what the audio thread plays at full speed, off speed, at the frame times of a real Wii run |
| `clicks.py [--block N] x.wav` | clicks and gaps in any recording, and whether they sit on block borders |
| `overwrite.py in.wav out.wav` | what the old double buffer did to the sound on a real Wii (model) |
| `dma.py <entry dir>` | an autotest entry's record of the audio DMA: WAV, clicks, late blocks, lines overwritten before they were played |
| `survey.py log...` | which formats, rates and features a game uses |

## Logs

A log is a list of records: kind (1 byte), time (u64, `nds_timer`; 2048 per output sample), data, all little-endian.
`W` register write (u16 address, u8 size, u32 value), `M` sample memory (u32 address, u16 length, bytes), `F` frame
(u32 host microseconds), `R` savestate loaded (registers 0x400..0x51F, u16 POWCNT2), `S` a channel (0..15) or capture
unit (16, 17) running then (u8 number, u32 position, u32 fraction, s16 ADPCM value, s32 index, u16 noise register).

`log-old.py` / `log-new.py <tree>` patch the old (ea58781) / current source to write
`sd:/spulog.bin`; the second one also writes the samples the emulator made (`spuout.raw`), so that a run in Dolphin
can be compared with `ref` too (`exact.py`). Limit: what the game changes in memory is logged once
per scanline, so a sample that changes within two samples of being played may differ.
