@ scrollhdma.s - Synthetic GBA ROM for per-line BG scroll by HBlank DMA (wavy / parallax BGs), the other
@ very common GBA HDMA pattern next to window shapes (winhdma.s). The per-frame output hash must equal the
@ forced-CPU build (-DDSLZ_FRAMECRC).
@
@ Mode 0: BG0 4bpp (prio 1, two palette banks, diagonal tiles), BG1 8bpp (prio 0, transparent holes),
@ BG2 4bpp (prio 2, stripes), 2 OBJs. Every frame:
@   - DMA0 (HBlank, repeat, 32-bit, fixed dest 0x04000010) writes BG0HOFS+BG0VOFS every line from a wave
@     table whose start moves one entry per frame (some entries carry garbage high bits: 9-bit mask);
@   - DMA1 (HBlank, repeat, 16-bit, fixed dest 0x04000014) writes BG1HOFS every line (parallax steps
@     that change every 8 lines);
@   - BG2VOFS is rewritten by the CPU at line 60 and BG0CNT's priority at line 100 (a real band split
@     in the middle of the per-line scroll).
@ (f / 16) % 4 selects the extra:
@   0  none
@   1  alpha BG0 (1st target) over BG2 + backdrop, EVA 10 / EVB 9 (the exact compose path), and BG1
@      mosaic 4x3 (per-line scroll through the mosaic texture)
@   2  brighten BG0 (an effect texture under per-line scroll) inside WIN0 (x 40..200, y 20..140), WINOUT
@      = BG1+BG2+OBJ without the effect
@   3  DMA2 (HBlank, repeat, 16-bit) writes BLDY every line: more band boundaries than the band list
@      holds (the frame must bail, exactly), with brighten BG2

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
    HW16 0x05000002, 0x001F          @ bank0 idx1 red
    HW16 0x05000004, 0x03E0          @ bank0 idx2 green
    HW16 0x05000006, 0x7C00          @ bank0 idx3 blue
    HW16 0x05000022, 0x7FE0          @ bank1 idx1 cyan
    HW16 0x05000024, 0x7C1F          @ bank1 idx2 magenta
    HW16 0x05000026, 0x0210          @ bank1 idx3
    HW16 0x05000202, 0x03FF          @ OBJ idx1 yellow
    HW16 0x05000204, 0x4210          @ OBJ idx2 grey
    @ char block 0 (4bpp): tile1 = per-row index ramp, tile2 = vertical stripes, tile3 = diagonal
    FILL 0x06000020, 0x11223311, 8
    FILL 0x06000040, 0x12301230, 8
    ldr r0, =0x06000060
    ldr r1, =0x32100123
    mov r2, #8
1:  str r1, [r0], #4
    mov r1, r1, ror #4
    subs r2, r2, #1
    bne 1b
    @ char block 1 (8bpp, 0x4000): tile1 = index ramp with holes (0 = transparent)
    ldr r0, =0x06004040
    mov r2, #0
2:  and r1, r2, #7
    cmp r1, #3
    moveq r1, #0
    addne r1, r1, r2, lsr #3
    strb r1, [r0], #1
    add r2, r2, #1
    cmp r2, #64
    bne 2b
    @ BG0 map (sb24): entry ((x+y) % 3 + 1) | palette bank ((x / 3) & 1); BG1 map (sb25): tile1 every
    @ third entry; BG2 map (sb26): tile2
    ldr r0, =0x0600C000
    ldr r3, =0x0600C800
    ldr r5, =0x0600D000
    mov r2, #0
4:  and r6, r2, #31                 @ x
    mov r7, r2, lsr #5              @ y
    add r4, r6, r7
5:  cmp r4, #3
    subge r4, r4, #3
    bge 5b
    add r4, r4, #1
    mov r8, r6
6:  cmp r8, #6
    subge r8, r8, #6
    bge 6b
    cmp r8, #3
    orrge r4, r4, #0x1000
    strh r4, [r0], #2
    and r4, r2, #3
    cmp r4, #0
    moveq r4, #1
    movne r4, #0
    strh r4, [r3], #2
    mov r4, #2
    strh r4, [r5], #2
    add r2, r2, #1
    cmp r2, #1024
    bne 4b
    FILL 0x06010000, 0x12121212, 32
    FILL 0x06010080, 0x21212121, 32
    HW16 0x07000000, 30              @ OAM0: y 30 x 50 16x16
    HW16 0x07000002, 0x4032
    HW16 0x07000004, 0
    HW16 0x07000008, 100             @ OAM1: y 100 x 140 16x16
    HW16 0x0700000A, 0x408C
    HW16 0x0700000C, 4
    ldr r0, =0x07000010
    ldr r1, =0x0200
    mov r2, #126
7:  strh r1, [r0], #8
    subs r2, r2, #1
    bne 7b
    HW16 0x04000008, 0x1801          @ BG0CNT: prio1 char0 sb24 4bpp
    HW16 0x0400000A, 0x1984          @ BG1CNT: prio0 char1 sb25 8bpp
    HW16 0x0400000C, 0x1A02          @ BG2CNT: prio2 char0 sb26
    HW16 0x04000040, 0x28C8          @ WIN0H 40..200
    HW16 0x04000044, 0x148C          @ WIN0V 20..140
    HW16 0x04000048, 0x0021          @ WININ: WIN0 = BG0 + effect
    HW16 0x0400004A, 0x0016          @ WINOUT: BG1 + BG2 + OBJ
    HW16 0x04000052, 0x090A          @ BLDALPHA: EVA 10, EVB 9
    HW16 0x04000054, 0x0007          @ BLDY 7
    HW16 0x04000000, 0x1740          @ mode0, BG0+BG1+BG2+OBJ, 1D
    mov r8, #0                       @ frame counter
frame:
    WAITLINE 60
    ldr r0, =0x0400001A              @ BG2VOFS
    add r1, r8, #3
    strh r1, [r0]
    WAITLINE 100
    ldr r0, =0x04000008              @ BG0CNT: prio 1 -> 3 (under BG2)
    ldr r1, =0x1803
    strh r1, [r0]
    WAITLINE 161
    add r8, r8, #1
    mov r9, r8, lsr #4
    and r9, r9, #3                   @ effect block
    @ stop the HBlank DMAs before re-arming them
    ldr r0, =0x040000BA
    mov r1, #0
    strh r1, [r0]
    strh r1, [r0, #12]               @ DMA1CNT_H
    strh r1, [r0, #24]               @ DMA2CNT_H
    @ DMA0: BG0HOFS/VOFS wave, first line written directly
    and r2, r8, #63
    ldr r3, =wavetab
    add r3, r3, r2, lsl #2
    ldr r1, [r3], #4
    ldr r0, =0x04000010
    str r1, [r0]
    ldr r0, =0x040000B0
    str r3, [r0]
    ldr r1, =0x04000010
    str r1, [r0, #4]
    mov r1, #1
    strh r1, [r0, #8]
    ldr r1, =0xA640                  @ enable, HBlank, 32-bit, repeat, dest fixed
    strh r1, [r0, #10]
    @ DMA1: BG1HOFS parallax steps
    and r2, r8, #31
    ldr r3, =stepstab
    add r3, r3, r2, lsl #1
    ldrh r1, [r3], #2
    ldr r0, =0x04000014
    strh r1, [r0]
    ldr r0, =0x040000BC
    str r3, [r0]
    ldr r1, =0x04000014
    str r1, [r0, #4]
    mov r1, #1
    strh r1, [r0, #8]
    ldr r1, =0xA240                  @ enable, HBlank, 16-bit, repeat, dest fixed
    strh r1, [r0, #10]
    @ DMA2 (block 3): BLDY every line
    cmp r9, #3
    bne 9f
    ldr r3, =bldytab
    ldrh r1, [r3], #2
    ldr r0, =0x04000054
    strh r1, [r0]
    ldr r0, =0x040000C8
    str r3, [r0]
    ldr r1, =0x04000054
    str r1, [r0, #4]
    mov r1, #1
    strh r1, [r0, #8]
    ldr r1, =0xA240
    strh r1, [r0, #10]
9:
    @ next frame's frame-start state
    ldr r0, =0x04000008              @ BG0CNT back to prio 1
    ldr r1, =0x1801
    strh r1, [r0]
    ldr r0, =0x0400001A              @ BG2VOFS
    mov r1, #0
    strh r1, [r0]
    ldr r0, =0x04000054              @ BLDY
    mov r1, #7
    cmp r9, #3
    beq 10f
    strh r1, [r0]
10:
    ldr r0, =0x0400000A              @ BG1CNT: mosaic bit in block 1
    ldr r1, =0x1984
    cmp r9, #1
    orreq r1, r1, #0x40
    strh r1, [r0]
    ldr r0, =0x0400004C              @ MOSAIC BG 4x3
    ldr r1, =0x0023
    strh r1, [r0]
    ldr r0, =0x04000000              @ DISPCNT: WIN0 in block 2
    ldr r1, =0x1740
    cmp r9, #2
    orreq r1, r1, #0x2000
    strh r1, [r0]
    ldr r0, =0x04000050              @ BLDCNT by effect block
    mov r1, #0
    cmp r9, #1
    ldreq r1, =0x2441                @ alpha: BG0 1st, BG2 + backdrop 2nd
    cmp r9, #2
    ldreq r1, =0x0081                @ brighten BG0
    cmp r9, #3
    ldreq r1, =0x0084                @ brighten BG2
    strh r1, [r0]
    WAITLINE 200
    b frame

    .ltorg
    .align 2
wavetab:
    .set i, 0
    .rept 240
    .set t, (i * 5) % 64
    .if t >= 32
    .set t, 63 - t
    .endif
    .if (i % 29) == 7
    .hword 0xFE00 | (t * 2)          @ garbage high bits: HOFS is 9 bits
    .else
    .hword (t * 2) - 16
    .endif
    .hword (i / 3) & 0x1FF
    .set i, i + 1
    .endr
    .align 2
stepstab:
    .set i, 0
    .rept 200
    .hword ((i / 8) * 13) & 0x1FF
    .set i, i + 1
    .endr
    .align 2
bldytab:
    .set i, 0
    .rept 170
    .hword i % 17
    .set i, i + 1
    .endr
