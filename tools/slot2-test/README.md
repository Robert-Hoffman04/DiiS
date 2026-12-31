# slot2-test

DS programs that use what is in the GBA slot, to see DiiS's slot-2 accessories work without a game.

## rumble.c

The ARM9 writes 1, and then 0, to `0x08000000` every 120 frames, which is how a Rumble Pak is switched on and off.

```
./mk.sh        # devkitARM and ndstool: builds out/rumble.nds (game code RMBL)
```

Put `rumble.nds` in a ROM folder and choose **Rumble Pak** as the game's **Slot-2 accessory** (or set `slot2 = RumblePak` in its
`game.ini`). The ROM draws nothing: look at the controller. With **None** in the slot nothing happens.

Without a controller at hand (in the Dolphin build with Python scripting, `RiftWii/dolphin-felk-riftwii`, `--script`):
`nm diis.elf` gives the addresses of `addon_index`, `FeedbackON`, `old_val_rumble` (rumblepak.cpp) and `s_rumble` (ctrlssdl.cpp);
`memory.read_*` of them every few frames shows `addon_index` 2, `FeedbackON` set, and `old_val_rumble` and `s_rumble` switching
between 1 and 0 together. (With LTO the statics are called `_ZL8s_rumble.lto_priv.N`.)
