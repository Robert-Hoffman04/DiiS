# Stale-code test for the JIT

A DS program without graphics: both CPUs overwrite code that has already run and check that the new code runs. Cases (`smc.c`):
blocks pushed out of the JIT's table while others still branch to them, blocks over the end of a 1 KB page, code changed again
and again, ARM and THUMB at the same address, and one CPU writing the other's code. 62 checks per CPU.

    ./mk.sh                   # out/smc.nds (devkitARM)
    ./run.sh <dol> [jit]      # in Dolphin, interpreter and JIT; <dol> is a harness build in tools/benchmark/dols (-DDIIS_FORCE_ROM
                              # -DDIIS_HARNESS -DHARNESS_TRANSPORT_NET); it is run by tools/coldboot/run.sh

Expected: 0 wrong everywhere. Builds before 2be38de had 32 (ARM9) and 29 (ARM7) wrong with the JIT, 0 with the interpreter.
