@ mosaicbg.s - Synthetic GBA ROM for text-BG mosaic on GX (gx_gba_render.cpp gxBuildMosaicTex). The
@ per-frame output hash must equal the forced-CPU build (-DDSLZ_FRAMECRC).
@
@ Mode 0: BG0 4bpp (prio 1, mosaic bit) with a 2-palette diagonal tile pattern, BG1 8bpp (prio 0, mosaic
@ bit, transparent holes) and BG2 4bpp (prio 2, no mosaic bit), 2 OBJs (OBJ1 has the mosaic bit).
@ Every frame:
@   - MOSAIC BG sizes cycle with the frame (H = f%16+1, V = (f/3)%16+1; OBJ sizes 0);
@   - BG0 HOFS/VOFS scroll with the frame, and VOFS is rewritten at line 37 (a band boundary inside a
@     mosaic block), BG1 HOFS at line 90;
@   - MOSAIC is rewritten at line 80 to a different size (another band, mid-block).
@ (f / 16) % 4 selects the effect:
@   0  none
@   1  alpha BG0 (1st target, mosaic'd) over BG2 + backdrop, EVA 10 / EVB 9 (the exact compose path)
@   2  brighten BG2 (not mosaic'd: stays on GX)
@   3  brighten BG0 (a mosaic'd texel effect: bails), and the OBJ mosaic size is set (bails)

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
    @ 8bpp palette entries 1..15
    ldr r0, =0x05000002
    ldr r1, =0x0C63
    ldr r4, =0x0421
    mov r2, #15
3:  strh r1, [r0], #2
    add r1, r1, r4
    subs r2, r2, #1
    bne 3b
    HW16 0x05000002, 0x001F          @ restore bank0 idx1 red
    HW16 0x05000004, 0x03E0
    HW16 0x05000006, 0x7C00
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
    HW16 0x07000000, 30              @ OAM0: y 30 x 50 16x16, no mosaic
    HW16 0x07000002, 0x4032
    HW16 0x07000004, 0
    HW16 0x07000008, 0x1064          @ OAM1: y 100 x 140 16x16, mosaic bit
    HW16 0x0700000A, 0x408C
    HW16 0x0700000C, 4
    ldr r0, =0x07000010
    ldr r1, =0x0200
    mov r2, #126
7:  strh r1, [r0], #8
    subs r2, r2, #1
    bne 7b
    HW16 0x04000008, 0x1841          @ BG0CNT: prio1 char0 sb24 mosaic 4bpp
    HW16 0x0400000A, 0x19C4          @ BG1CNT: prio0 char1 sb25 mosaic 8bpp
    HW16 0x0400000C, 0x1A02          @ BG2CNT: prio2 char0 sb26
    HW16 0x04000052, 0x090A          @ BLDALPHA: EVA 10, EVB 9
    HW16 0x04000054, 0x0007          @ BLDY 7
    HW16 0x04000000, 0x1740          @ mode0, BG0+BG1+BG2+OBJ, 1D
    mov r8, #0                       @ frame counter
frame:
    WAITLINE 37
    ldr r0, =0x04000012              @ BG0VOFS
    add r1, r8, #5
    strh r1, [r0]
    WAITLINE 80
    ldr r0, =0x0400004C
    and r1, r8, #7
    add r1, r1, #3
    orr r1, r1, r1, lsl #4           @ H = V = f%8+4
    mov r9, r8, lsr #4
    and r9, r9, #3
    cmp r9, #3
    orreq r1, r1, #0x2200            @ effect block 3: OBJ mosaic 3x3 too
    strh r1, [r0]
    WAITLINE 90
    ldr r0, =0x04000014              @ BG1HOFS
    mov r1, r8, lsl #1
    strh r1, [r0]
    WAITLINE 165
    add r8, r8, #1
    @ next frame's frame-start state
    ldr r0, =0x04000010              @ BG0HOFS / BG0VOFS
    mov r1, r8
    strh r1, [r0]
    mov r1, r8, lsr #1
    strh r1, [r0, #2]
    ldr r0, =0x04000014              @ BG1HOFS
    mov r1, #0
    strh r1, [r0]
    @ MOSAIC: H = f%16+1, V = (f/3)%16+1
    and r1, r8, #15
    mov r2, #0
    mov r3, r8
8:  cmp r3, #3
    subge r3, r3, #3
    addge r2, r2, #1
    bge 8b
    and r2, r2, #15
    orr r1, r1, r2, lsl #4
    ldr r0, =0x0400004C
    strh r1, [r0]
    @ BLDCNT by effect block
    mov r9, r8, lsr #4
    and r9, r9, #3
    ldr r0, =0x04000050
    cmp r9, #0
    moveq r1, #0
    cmp r9, #1
    ldreq r1, =0x2441                @ alpha: BG0 1st, BG2 + backdrop 2nd
    cmp r9, #2
    ldreq r1, =0x0084                @ brighten BG2
    cmp r9, #3
    ldreq r1, =0x0081                @ brighten BG0 (mosaic'd)
    strh r1, [r0]
    b frame
