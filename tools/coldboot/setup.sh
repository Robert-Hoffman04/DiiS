# setup.sh: sourced by run.sh and reference.sh (HERE, ROOT, WORK, SD, UD set): where the games are, the SD card image and Dolphin's folder.
ROMDIRS="${ROMDIRS:-$ROOT/testdata:$ROOT/tools/benchmark/results/hgblend}"
findrom() {   # <game>: the first file that matches the "# rom:" line of its script
	local pat d f; pat="$(sed -n 's/^# rom: *//p' "$HERE/games/$1.txt")"; [ -n "$pat" ] || return
	IFS=: read -ra d <<< "$ROMDIRS"
	for f in "${d[@]}"; do find -L "$f" -maxdepth 1 -name "$pat" -print -quit 2> /dev/null; done | head -1
}
putrom() {    # <rom> <path on the card>: copied only when it is another one than last time
	local key; key="$(stat -c '%n %s %Y' "$1")"
	[ "$(cat "$WORK/.rom" 2> /dev/null)" = "$key" ] && return
	rm -f "$WORK/.rom"; mdel -i "$SD" "::$2" 2> /dev/null; mcopy -o -i "$SD" "$1" "::$2" && echo "$key" > "$WORK/.rom"
}
if [ -n "$SD" ] && [ ! -f "$SD" ]; then
	rm -f "$WORK/.rom"; truncate -s 900M "$SD"; mkfs.vfat -F 32 "$SD" > /dev/null || exit 4
	mmd -i "$SD" ::/DS ::/DS/ROMS ::/DS/SAVES ::/DS/BIOS
	for f in biosnds7.rom biosnds9.rom firmware.bin; do [ -f "$ROOT/testdata/$f" ] && mcopy -i "$SD" "$ROOT/testdata/$f" ::/DS/BIOS/; done
fi
if [ -n "$UD" ] && [ ! -f "$UD/Config/Dolphin.ini" ]; then
	mkdir -p "$UD/Config" "$UD/Pipes"
	printf '[Analytics]\nPermissionAsked = True\nEnabled = False\n[Core]\nSIDevice0 = 6\nWiiSDCardAllowWrites = True\nCPUCore = 1\n[Interface]\nUsePanicHandlers = False\nOnScreenDisplayMessages = False\n[DSP]\nVolume = 0\n[Display]\nRenderToMain = True\n[Input]\nBackgroundInput = True\n' > "$UD/Config/Dolphin.ini"
fi
