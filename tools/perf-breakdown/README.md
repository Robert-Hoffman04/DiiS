# perf-breakdown

One report from the measuring passes of an autotest run (`-DDIIS_PERFRUN`, `source/perf_run.h`):
whole frame, subsystem, function, game function, causes, waits, GPU.

    tools/perf-breakdown/perf_breakdown.py RUN_DIR --elf boot.elf --playlist playlist.txt -o report.md

- `RUN_DIR`: the run folder copied from the card. Entries named `<game>_<pass>` belong together
  (`truth`, `truth2`, `sample`, `why1`.., `zones`, `gpu`, `gpum`); all others only appear in "All entries".
- `--elf` must be the `.elf` of the dol that ran. A hash in the logs is checked.
- Needs Python 3 and devkitPPC's `nm` / `addr2line` (`$DEVKITPPC`).

How to read it:

- **Milliseconds** in the sampler tables are samples x period, scaled to the truth pass, per display frame.
  They must add up to the truth pass within `--tolerance` (1%); the rest is the "unexplained" row.
- **Library functions** (memcpy, GX_*, sin) count for their first caller with source.
- **Interrupts off**: such code shows up at the instruction that turns them on again.
- **Stall columns** come from the zones pass and stand for whole zones, not for single functions.
- **Game functions** are found through the BL instructions in the game's RAM.
- **New 3D picture / in between**: whether the GX 3D pass was drawn anew in that frame.

Events (750CL manual, tables 11-5 to 11-8): `imiss_cyc` / `ldmiss_cyc` cycles of L1 instruction / load misses,
`l2i_miss` / `l2d_miss` accesses that went to RAM, `disp_stall_cyc` dispatcher stopped by a second unresolved
branch, `bpu_dep_cyc` branch unit waiting for LR or CR, `loadstore`, `fpu`, `integer` completed instructions.

Dolphin reproduces the sampler, zones, time stamps and cycles. It has no instruction, cache or branch counts
and no GX counters except pixels (`PerfQueriesEnable`), so those tables only fill on a Wii.

The Wii does not clear its GX pixel counters: `gpum.bin` holds running totals, and the report shows each batch's
step from the batch before it. (Logs written before 2026-12-24 also hold memory-request counts; they were never
plausible and are not shown.)
