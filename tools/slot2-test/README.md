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

## rumble.c

The ARM9 writes 1, and then 0, to `0x08000000` every 120 frames, which is how a Rumble Pak is switched on and off.

```
./mk.sh rumble RMBL        # devkitARM and ndstool: builds out/rumble.nds
```

Put `rumble.nds` in a ROM folder and choose **Rumble Pak** as the game's **Slot-2 accessory** (or set `slot2 = RumblePak` in its
`game.ini`). The ROM draws nothing: look at the controller. With **None** in the slot nothing happens.

Without a controller at hand (in the Dolphin build with Python scripting, `RiftWii/dolphin-felk-riftwii`, `--script`):
`nm diis.elf` gives the addresses of `addon_index`, `FeedbackON`, `old_val_rumble` (rumblepak.cpp) and `s_rumble` (ctrlssdl.cpp);
`memory.read_*` of them every few frames shows `addon_index` 3, `FeedbackON` set, and `old_val_rumble` and `s_rumble` switching
between 1 and 0 together. (With LTO the statics are called `_ZL8s_rumble.lto_priv.N`.)
