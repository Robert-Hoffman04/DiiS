@ winhdma.s - Synthetic GBA ROM for per-line (HBlank-DMA) window shapes, the most common GBA game use
@ of WIN0/WIN1 (spotlights, circular wipes, menu frames). DMA0 runs in HBlank (repeat, 32-bit, fixed
@ destination 0x04000040) so every scanline gets its own WIN0H (low half) and WIN1H (high half) from a
@ ROM table; the table start moves by one entry per frame so the shape animates. The per-frame output
@ hash must equal the forced-CPU build (-DDSLZ_FRAMECRC).
@
@ Mode 0: BG0 (prio 1) 8px red/green checker, BG1 (prio 0) blue/backdrop stripes, 2 OBJs (16x16).
@ WIN0V = 0..160, WIN1V = 40..120. WININ: WIN0 = BG0+OBJ+effect, WIN1 = BG1+effect. WINOUT = BG1+OBJ.
@ Frames with (f / 8) even brighten BG0 (BLDY 6); odd ones alpha-blend BG1 over BG0 (EVA 12 / EVB 8:
@ the exact 4-pass compose path). Some table entries are garbage (X1 > X2, X2 > 240) to cover the clamp.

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
    HW16 0x05000002, 0x001F          @ idx1 red
    HW16 0x05000004, 0x03E0          @ idx2 green
    HW16 0x05000006, 0x7C00          @ idx3 blue
    HW16 0x05000202, 0x03FF          @ OBJ idx1 yellow
    HW16 0x05000204, 0x7C1F          @ OBJ idx2 magenta
    FILL 0x06000020, 0x11111111, 8   @ tile1 red
    FILL 0x06000040, 0x22222222, 8   @ tile2 green
    FILL 0x06000060, 0x30303030, 8   @ tile3 blue/transparent stripes
    @ BG0 map (sb24): checker of tile1/tile2; BG1 map (sb25): all tile3
    ldr r0, =0x0600C000
    ldr r3, =0x0600C800
    mov r2, #0
1:  mov r4, r2, lsr #5
    add r4, r4, r2
    and r4, r4, #1
    add r4, r4, #1
    strh r4, [r0], #2
    mov r4, #3
    strh r4, [r3], #2
    add r2, r2, #1
    cmp r2, #1024
    bne 1b
    FILL 0x06010000, 0x11111111, 32
    FILL 0x06010080, 0x22222222, 32
    HW16 0x07000000, 30
    HW16 0x07000002, 0x4030
    HW16 0x07000004, 0
    HW16 0x07000008, 100
    HW16 0x0700000A, 0x40A0
    HW16 0x0700000C, 4
    ldr r0, =0x07000010
    ldr r1, =0x0200
    mov r2, #126
2:  strh r1, [r0], #8
    subs r2, r2, #1
    bne 2b
    HW16 0x04000008, 0x1801          @ BG0CNT: prio1 char0 sb24
    HW16 0x0400000A, 0x1900          @ BG1CNT: prio0 char0 sb25
    HW16 0x04000044, 0x00A0          @ WIN0V 0..160
    HW16 0x04000046, 0x2878          @ WIN1V 40..120
    HW16 0x04000048, 0x2231          @ WININ: WIN0 BG0+OBJ+fx, WIN1 BG1+fx
    HW16 0x0400004A, 0x0012          @ WINOUT: BG1+OBJ
    HW16 0x04000052, 0x080C          @ BLDALPHA: EVA 12, EVB 8
    HW16 0x04000054, 0x0006          @ BLDY 6
    HW16 0x04000000, 0x7340          @ mode0, BG0+BG1+OBJ, WIN0+WIN1, 1D
    mov r8, #0                       @ frame counter
frame:
    WAITLINE 161
    @ re-arm the HBlank DMA for the next frame at this frame's table offset
    ldr r0, =0x040000BA
    mov r1, #0
    strh r1, [r0]
    and r2, r8, #63
    ldr r3, =wintab
    add r3, r3, r2, lsl #2
    ldr r1, [r3], #4
    ldr r0, =0x04000040
    str r1, [r0]                     @ WIN0H/WIN1H for the first line
    ldr r0, =0x040000B0
    str r3, [r0]                     @ DMA0SAD
    ldr r1, =0x04000040
    str r1, [r0, #4]                 @ DMA0DAD
    mov r1, #1
    strh r1, [r0, #8]                @ DMA0CNT_L: 1 word
    ldr r1, =0xA640                  @ enable, HBlank, 32-bit, repeat, dest fixed
    strh r1, [r0, #10]
    add r8, r8, #1
    @ BLDCNT for the next frame: brighten BG0 when (f / 8) even, else alpha BG1 over BG0
    ldr r0, =0x04000050
    tst r8, #8
    ldreq r1, =0x0081
    ldrne r1, =0x0142
    strh r1, [r0]
    WAITLINE 200
    b frame

    .ltorg
    .align 2
wintab:
    .set i, 0
    .rept 360
    .set w0, (i * 7) % 110
    .set w1, (i * 3) % 70
    .if (i % 37) == 5
    .hword (200 << 8) | 50           @ X1 > X2: clamps to X2 = 240
    .else
    .hword ((120 - w0) << 8) | (120 + w0 + (i % 3) * 30)
    .endif
    .hword ((20 + w1) << 8) | (100 + w1 * 2)
    .set i, i + 1
    .endr
