# slot2-test

DS programs that use what is in the GBA slot, to see DiiS's slot-2 accessories work without a game.

## memory.c

The ARM9 looks for a Memory Expansion Pak, locks and opens it, fills it and reads it back, again and again.

```
./mk.sh memory MEMX        # devkitARM and ndstool: builds out/memory.nds
```

Put `memory.nds` in a ROM folder and choose **Memory Pak** as the game's **Slot-2 accessory** (or set `slot2 = MemoryExpansion` in its
`game.ini`). The ROM draws nothing. In a debugger or a scripted Dolphin look at the DS's 0x02380000: word 0 is 0xD07F when it is done,
word 1 the tests that failed (0: none), word 2 counts the times the whole RAM was right since.
