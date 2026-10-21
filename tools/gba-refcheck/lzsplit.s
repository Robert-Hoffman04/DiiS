@ lzsplit.s - Synthetic GBA ROM for split lazy frames: a VRAM / palette / OAM write that lands while
@ a frame is being drawn keeps the CPU-rendered lines above it and lets GX draw the rest (gba_ppu.cpp
@ gbaPpuLazyCpuRows). Every frame runs one of six schedules (f mod 6) writing data at fixed scanlines
@ (busy-polled VCOUNT); the per-frame output hash must equal the forced-CPU build (-DDSLZ_FRAMECRC).
@
@ Mode 0, BG0 (prio 1) + BG1 (prio 0) text 4bpp, tiles 1..3 visible on every row, 2 OBJs (16x16).
@ Frames with (f / 6) odd also alpha-blend BG1 over BG0 (EVA+EVB = 20: the exact 4-pass compose path).
@   f%6 == 0  quiet
@   f%6 == 1  tile word + palette entry at line 0 (a VBlank routine running past the frame start)
@   f%6 == 2  tile word at line 3, palette entry at line 40                 (the last write decides)
@   f%6 == 3  OAM0 X moved at line 20; OAM0 spans rows 10..25               (split inside a sprite)
@   f%6 == 4  palette entry at line 150                                     (thin GX strip: bails)
@   f%6 == 5  map entry at line 1 (Minish Cap's typical case), tile word at line 2
@ Every frame, in VBlank (line 170): a palette entry and a tile word are rewritten, and BLDCNT is
@ set for the next frame.

    .arm
    .section .text
    .global _start

    .macro FILL addr, val, words
    ldr r0, =\addr
    ldr r1, =\val
    ldr r2, =\words
1:  str r1, [r0], #4
    subs r2, r2, #1
    bne 1b
    .endm

    .macro HW16 addr, val
    ldr r0, =\addr
    ldr r1, =\val
    strh r1, [r0]
    .endm

    .macro WAITLINE n
    ldr r0, =0x04000006
1:  ldrh r1, [r0]
    cmp r1, #\n
    bne 1b
    .endm

_start:
    HW16 0x05000000, 0x2A52          @ backdrop
    HW16 0x05000002, 0x001F          @ BG idx1 red
    HW16 0x05000004, 0x03E0          @ idx2 green
    HW16 0x05000006, 0x7C00          @ idx3 blue
    HW16 0x05000202, 0x03FF          @ OBJ idx1 yellow
    HW16 0x05000204, 0x7C1F          @ OBJ idx2 magenta
    @ BG tiles: char0 (BG0): tile1 solid idx1, tile2 stripes idx1/idx2, tile3 idx2/idx3 ; char1 (BG1) offset 0x4000
    FILL 0x06000020, 0x11111111, 8
    FILL 0x06000040, 0x21212121, 8
    FILL 0x06000060, 0x32323232, 8
    FILL 0x06004020, 0x20202020, 8
    FILL 0x06004040, 0x13031303, 8
    FILL 0x06004060, 0x31313131, 8
    @ BG0 map (sb24 = 0x0600C000): entries (i & 3); BG1 map (sb25 = 0x0600C800): entries ((i+1) & 3)
    ldr r0, =0x0600C000
    ldr r3, =0x0600C800
    mov r2, #0
1:  and r4, r2, #3
    strh r4, [r0], #2
    add r4, r2, #1
    and r4, r4, #3
    strh r4, [r3], #2
    add r2, r2, #1
    cmp r2, #1024
    bne 1b
    @ OBJ tiles (1D, 4bpp): tiles 0..3 solid idx1, 4..7 idx2
    FILL 0x06010000, 0x11111111, 32
    FILL 0x06010080, 0x22222222, 32
    @ OAM0: y=10 x=20 16x16 tile0 ; OAM1: y=100 x=120 16x16 tile 4
    HW16 0x07000000, 10
    HW16 0x07000002, 0x4014
    HW16 0x07000004, 0
    HW16 0x07000008, 100
    HW16 0x0700000A, 0x4078
    HW16 0x0700000C, 4
    @ hide the other 126 OAM entries (attr0 bit9 = disable)
    ldr r0, =0x07000010
    ldr r1, =0x0200
    mov r2, #126
2:  strh r1, [r0], #8
    subs r2, r2, #1
    bne 2b
    HW16 0x04000008, 0x1801          @ BG0CNT: prio1 char0 sb24
    HW16 0x0400000A, 0x1904          @ BG1CNT: prio0 char1 sb25 (char base 1 = bit2)
    HW16 0x04000052, 0x080C          @ BLDALPHA: EVA 12, EVB 8
    HW16 0x04000000, 0x1340          @ mode0, BG0+BG1+OBJ, 1D
    mov r8, #0                       @ frame counter
frame:
    WAITLINE 0
    mov r7, r8
3:  cmp r7, #6
    subge r7, r7, #6
    bge 3b
    cmp r7, #1
    beq case1
    cmp r7, #2
    beq case2
    cmp r7, #3
    beq case3
    cmp r7, #4
    beq case4
    cmp r7, #5
    beq case5
    b vblank
case1:
    ldr r0, =0x06000044
    ldr r1, =0x12121212
    eor r1, r1, r8
    str r1, [r0]
    ldr r0, =0x05000002
    ldr r1, =0x001F
    eor r1, r1, r8, lsl #5
    strh r1, [r0]
    b vblank
case2:
    WAITLINE 3
    ldr r0, =0x06004044
    ldr r1, =0x31313131
    eor r1, r1, r8
    str r1, [r0]
    WAITLINE 40
    ldr r0, =0x05000004
    ldr r1, =0x03E0
    eor r1, r1, r8, lsl #3
    strh r1, [r0]
    b vblank
case3:
    WAITLINE 20
    ldr r0, =0x07000002
    and r1, r8, #63
    add r1, r1, #20
    orr r1, r1, #0x4000
    strh r1, [r0]
    b vblank
case4:
    WAITLINE 150
    ldr r0, =0x05000002
    ldr r1, =0x001F
    eor r1, r1, r8, lsl #6
    strh r1, [r0]
    b vblank
case5:
    WAITLINE 1
    ldr r0, =0x0600C004
    and r1, r8, #3
    strh r1, [r0]
    WAITLINE 2
    ldr r0, =0x06000064
    ldr r1, =0x23232323
    eor r1, r1, r8, lsl #4
    str r1, [r0]
vblank:
    WAITLINE 170
    ldr r0, =0x05000006
    ldr r1, =0x7C00
    add r1, r1, r8
    strh r1, [r0]
    ldr r0, =0x06000068
    ldr r1, =0x33333333
    eor r1, r1, r8
    str r1, [r0]
    add r8, r8, #1
    @ BLDCNT for the next frame: BG1 1st target, BG0 2nd target, alpha, when (f / 6) is odd
    mov r7, r8
    mov r6, #0
4:  cmp r7, #6
    subge r7, r7, #6
    addge r6, r6, #1
    bge 4b
    ldr r0, =0x04000050
    ldr r1, =0x0142
    tst r6, #1
    moveq r1, #0
    strh r1, [r0]
    b frame
