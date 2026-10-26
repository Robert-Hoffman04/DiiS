@ objwin.s - Synthetic GBA ROM for the OBJ window (DISPCNT bit 15, OAM mode-2 sprites). The per-frame
@ output hash must equal the forced-CPU build (-DDSLZ_FRAMECRC) in GxFast and GxAccurate.
@
@ Mode 0: BG0 (prio 1) 8px red/green checker, BG1 (prio 0) blue/transparent stripes, OBJ tiles are
@ noise (colour indices 0-3, so window masks have scattered holes). Window sprites (OAM mode 2):
@   #0 64x64 4bpp regular, moving across every screen edge, hflip toggling;
@   #1 32x32 4bpp affine double-size, rotating, wrapping through the top edge;
@   #2 64x32 8bpp affine (scale + shear), OBJ mosaic bit;
@   #3 16x32 8bpp regular, vflip, OBJ mosaic bit.
@ #4 is a visible 32x32 sprite overlapping them (window sprites themselves must never draw).
@ WINOUT: outside = BG0+OBJ, OBJ window = BG0+BG1+effect. WININ: WIN0 = BG0+BG1+OBJ, WIN1 = BG0+effect.
@ MOSAIC changes per frame and again at line 80 (OBJ mosaic V snap across a band split).
@ Phases of 64 frames: 0 OBJ window only, 1D mapping, brighten BG0; 1 + static WIN0, 2D mapping,
@ alpha BG1 over BG0 (exact compose); 2 + WIN0/WIN1 with HBlank-DMA WIN0H/WIN1H, 1D, darken BG0;
@ 3 HBlank-DMA WINOUT (both bytes change every line), 2D, brighten BG0.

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
    HW16 0x05000206, 0x7FE0          @ OBJ idx3 cyan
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
    @ OBJ VRAM (32 KB): noise, every nibble/byte 0-3 (0 = transparent)
    ldr r0, =0x06010000
    ldr r2, =8192
    ldr r5, =0x12345678
    ldr r6, =1664525
    ldr r7, =1013904223
    ldr r4, =0x33333333
2:  mla r3, r5, r6, r7
    mov r5, r3
    and r1, r5, r5, ror #13
    and r1, r1, r4
    str r1, [r0], #4
    subs r2, r2, #1
    bne 2b
    @ every OAM entry disabled, then the visible #4
    ldr r0, =0x07000000
    ldr r1, =0x0200
    mov r2, #128
3:  strh r1, [r0], #8
    subs r2, r2, #1
    bne 3b
    HW16 0x07000020, 60              @ #4: y 60, regular, 4bpp, square
    HW16 0x07000022, 0x8050          @ x 80, 32x32
    HW16 0x07000024, 200             @ tile 200, prio 0, pal 0
    HW16 0x04000008, 0x1801          @ BG0CNT: prio1 char0 sb24
    HW16 0x0400000A, 0x1900          @ BG1CNT: prio0 char0 sb25
    HW16 0x04000046, 0x00A0          @ WIN1V 0..160
    HW16 0x04000048, 0x2113          @ WININ: WIN0 BG0+BG1+OBJ, WIN1 BG0+fx
    HW16 0x0400004A, 0x2311          @ WINOUT: outside BG0+OBJ, OBJ window BG0+BG1+fx
    HW16 0x04000052, 0x080C          @ BLDALPHA: EVA 12, EVB 8
    HW16 0x04000054, 0x0008          @ BLDY 8
    HW16 0x04000000, 0x9340          @ mode0, BG0+BG1+OBJ, OBJ window, 1D
    mov r8, #0                       @ frame counter
frame:
    WAITLINE 161
    ldr r0, =0x040000BA
    mov r1, #0
    strh r1, [r0]                    @ stop DMA0
    add r8, r8, #1
    mov r9, r8, lsr #6
    and r9, r9, #3                   @ phase
    ldr r10, =phtab
    add r10, r10, r9, lsl #3
    ldr r0, =0x04000000
    ldrh r1, [r10]
    strh r1, [r0]                    @ DISPCNT
    ldrh r1, [r10, #2]
    strh r1, [r0, #0x50]             @ BLDCNT
    ldrh r1, [r10, #4]
    strh r1, [r0, #0x40]             @ WIN0H
    ldrh r1, [r10, #6]
    strh r1, [r0, #0x44]             @ WIN0V
    ldr r1, =0x2311
    strh r1, [r0, #0x4A]             @ WINOUT
    @ MOSAIC: OBJ H = 1 + ((f >> 2) & 3), V = 1 + ((f >> 4) & 3)
    mov r1, r8, lsr #2
    and r1, r1, #3
    mov r2, r8, lsr #4
    and r2, r2, #3
    mov r1, r1, lsl #8
    orr r1, r1, r2, lsl #12
    strh r1, [r0, #0x4C]
    ldr r0, =0x07000000
    @ #0: 64x64 4bpp window sprite, y = 2f, x = 3f (both wrap), hflip when f & 32
    mov r1, r8, lsl #1
    and r1, r1, #0xFF
    orr r1, r1, #0x0800
    strh r1, [r0]
    add r1, r8, r8, lsl #1
    ldr r2, =0x1FF
    and r1, r1, r2
    orr r1, r1, #0xC000
    tst r8, #32
    orrne r1, r1, #0x1000
    strh r1, [r0, #2]
    mov r1, #0
    strh r1, [r0, #4]
    @ #1: 32x32 4bpp affine double-size window sprite, group 0, y = 40 + f, x = 100
    add r1, r8, #40
    and r1, r1, #0xFF
    orr r1, r1, #0x0B00
    strh r1, [r0, #8]
    ldr r1, =0x8064
    strh r1, [r0, #10]
    mov r1, #64
    strh r1, [r0, #12]
    @ #2: 64x32 8bpp affine mosaic window sprite, group 1, y 90, x = 150 - (f & 63)
    ldr r1, =0x795A
    strh r1, [r0, #16]
    and r1, r8, #63
    rsb r1, r1, #150
    orr r1, r1, #0xC200
    strh r1, [r0, #18]
    mov r1, #128
    strh r1, [r0, #20]
    @ #3: 16x32 8bpp regular vflip mosaic window sprite, y 120, x = 20 + (f & 31)
    ldr r1, =0xB878
    strh r1, [r0, #24]
    and r1, r8, #31
    add r1, r1, #20
    orr r1, r1, #0xA000
    strh r1, [r0, #26]
    ldr r1, =300
    strh r1, [r0, #28]
    @ group 0: rotation by (f & 31) / 32 turns
    and r2, r8, #31
    ldr r3, =costab
    add r3, r3, r2, lsl #1
    ldrsh r4, [r3]                   @ cos
    ldrsh r5, [r3, #64]              @ sin
    strh r4, [r0, #0x06]             @ pa
    strh r5, [r0, #0x0E]             @ pb
    rsb r6, r5, #0
    strh r6, [r0, #0x16]             @ pc
    strh r4, [r0, #0x1E]             @ pd
    @ group 1: pa = 128 + 4 (f & 63), pb = 40, pc = -30, pd = 200
    and r1, r8, #63
    mov r1, r1, lsl #2
    add r1, r1, #128
    strh r1, [r0, #0x26]
    mov r1, #40
    strh r1, [r0, #0x2E]
    mvn r1, #29
    strh r1, [r0, #0x36]
    mov r1, #200
    strh r1, [r0, #0x3E]
    @ HBlank DMA for this frame
    cmp r9, #2
    bne 4f
    and r2, r8, #63                  @ phase 2: WIN0H/WIN1H every line
    ldr r3, =wintab
    add r3, r3, r2, lsl #2
    ldr r1, [r3], #4
    ldr r0, =0x04000040
    str r1, [r0]
    ldr r0, =0x040000B0
    str r3, [r0]
    ldr r1, =0x04000040
    str r1, [r0, #4]
    mov r1, #1
    strh r1, [r0, #8]
    ldr r1, =0xA640                  @ enable, HBlank, 32-bit, repeat, dest fixed
    strh r1, [r0, #10]
    b 5f
4:  cmp r9, #3
    bne 5f
    and r2, r8, #63                  @ phase 3: WINOUT every line
    ldr r3, =wotab
    add r3, r3, r2, lsl #1
    ldrh r1, [r3], #2
    ldr r0, =0x0400004A
    strh r1, [r0]
    ldr r0, =0x040000B0
    str r3, [r0]
    ldr r1, =0x0400004A
    str r1, [r0, #4]
    mov r1, #1
    strh r1, [r0, #8]
    ldr r1, =0xA240                  @ enable, HBlank, 16-bit, repeat, dest fixed
    strh r1, [r0, #10]
5:
    WAITLINE 80
    HW16 0x0400004C, 0x3200          @ MOSAIC: OBJ H 3, V 4 from line 80
    b frame

    .ltorg
    .align 2
phtab:                               @ DISPCNT, BLDCNT, WIN0H, WIN0V per phase
    .hword 0x9340, 0x0081, 0x0000, 0x0000
    .hword 0xB300, 0x0142, 0x3CB4, 0x1E82
    .hword 0xF340, 0x00C1, 0x0000, 0x148C
    .hword 0x9300, 0x0081, 0x0000, 0x0000
costab:
    .hword 256, 251, 237, 213, 181, 142, 98, 50, 0, -50, -98, -142, -181, -213, -237, -251, -256, -251, -237, -213, -181, -142, -98, -50, 0, 50, 98, 142, 181, 213, 237, 251
sintab:
    .hword 0, 50, 98, 142, 181, 213, 237, 251, 256, 251, 237, 213, 181, 142, 98, 50, 0, -50, -98, -142, -181, -213, -237, -251, -256, -251, -237, -213, -181, -142, -98, -50
wintab:
    .set i, 0
    .rept 240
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
wotab:
    .set i, 0
    .rept 240
    .hword ((((i * 5) % 64) | 0x30) << 8) | ((i * 11) % 64) | 0xC000
    .set i, i + 1
    .endr
