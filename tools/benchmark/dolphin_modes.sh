# Source this in every script that starts Dolphin, and pass "${DOLPHIN_MODE[@]}" to it.
#   DOLPHIN=fast     (default) menus, crashes, saves, soaks, playlists. EFB copies stay on the GPU:
#                    whatever reads one from memory (frame captures, DS display capture) sees nothing,
#                    so never compare pictures in this mode. GBA games show black: use picture.
#   DOLPHIN=picture  frame captures and picture comparisons. Copies reach memory in batches; same
#                    pictures as exact with OpenGL (0 pixels different in Mario Kart DS, SM64 and Kirby).
#                    With Vulkan one Mario Kart DS frame differed: compare only runs of the same mode.
#   DOLPHIN=exact    frame times, and checks that must read a copy right after it is made. Slow.
# 700 frames of Mario Kart DS on this PC: fast 67 fps, picture 48, exact 16.
# Never build while a run is playing: the build takes every core.
DOLPHIN_MODE=(-C Dolphin.Interface.ConfirmStop=False -C Graphics.Settings.SafeTextureCacheColorSamples=0 -C Dolphin.Core.EmulationSpeed=0 -C Dolphin.DSP.Volume=0)
case "${DOLPHIN:-fast}" in
	fast)    DOLPHIN_MODE+=(-C Graphics.Hacks.EFBToTextureEnable=True -C Dolphin.Core.CPUThread=True) ;;
	picture) DOLPHIN_MODE+=(-C Graphics.Hacks.EFBToTextureEnable=False -C Graphics.Hacks.DeferEFBCopies=True -C Dolphin.Core.CPUThread=True) ;;
	exact)   DOLPHIN_MODE+=(-C Graphics.Hacks.EFBToTextureEnable=False -C Graphics.Hacks.DeferEFBCopies=False -C Dolphin.Core.CPUThread=False) ;;
	*) echo "DOLPHIN must be fast, picture or exact" >&2; exit 2 ;;
esac

# Dolphin can lock up this laptop's Intel graphics chip and take the whole machine down (2026-09-14, 2026-12-28, killed cleanly each time).
# So test runs never get the chip: no /dev/dri in the sandbox, OpenGL drawn by the CPU (llvmpipe), and a memory limit.
# Every script that starts Dolphin must source this file and call plain "flatpak run org.DolphinEmu.dolphin-emu ...".
DOLPHIN_SHIM="${XDG_RUNTIME_DIR:-/tmp}/diis-dolphin-shim"; mkdir -p "$DOLPHIN_SHIM"
cat > "$DOLPHIN_SHIM/flatpak" <<'SHIM'
#!/usr/bin/env bash
if [ "$1" = run ]; then shift
	exec systemd-run --user --scope -q -p MemoryMax=6G -p MemorySwapMax=0 nice -n 5 /usr/bin/flatpak run --nodevice=all \
		--env=LIBGL_ALWAYS_SOFTWARE=1 --env=GALLIUM_DRIVER=llvmpipe --env=LP_NUM_THREADS=4 "$@"
fi
exec /usr/bin/flatpak "$@"
SHIM
chmod +x "$DOLPHIN_SHIM/flatpak"; case ":$PATH:" in *":$DOLPHIN_SHIM:"*) ;; *) export PATH="$DOLPHIN_SHIM:$PATH" ;; esac
