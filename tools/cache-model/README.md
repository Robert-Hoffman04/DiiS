# Cache model

Dolphin does not model the CPU caches. `snap.py` stops a dol in Dolphin through its GDB stub and saves
registers, MEM1 and MEM2; `bwsim.cpp` runs that snapshot through a model of Broadway's L1I, L1D and L2
and reports misses and stall time per perf zone. `val.sh` compares it with real Wii logs (run 14).

Whole-frame misses per 1000 instructions are within about 8% of the Wii. Absolute frame time is low
(27.7 against 32.3 ms in Mario Kart DS) and MEM2 latency was fitted, so trust differences between builds,
not totals.

Build with `g++ -O2 -o bwsim bwsim.cpp`. The scripts were written in `tools/benchmark/results/cpi`:
`snaps.sh` and `val.sh` expect that folder's layout (dols in `../../dols`, output in `run/`).
