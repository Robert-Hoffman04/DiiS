@ fade.s - Synthetic GBA ROM for the backdrop as a brighten/darken 1st target (BLDCNT bit 5, effect 2/3),
@ the usual GBA fade to black/white: the backdrop shows through the BG holes (few layers on) and must fade
@ like a BG wherever the window effect bit is set. The per-frame output hash must equal the forced-CPU
@ build (-DDSLZ_FRAMECRC). Built on effx.s (same tiles, maps, scroll, WIN0H HBlank DMA "win").
@ Backdrop colour (palette 0) changes every frame. (f / 32) % 8 selects the phase:
@   0  mode 0, BG1 only, brighten BG1 + backdrop, BLDY = f & 31 (ramp, 16..31 clamp)
@   1  mode 0, BG1+BG3, darken backdrop only, BLDY ramp; line 40 BLDY 4, 80 BLDY 12, 120 BLDY 16
@   2  mode 0 + win (WIN0 effect on, outside off), brighten backdrop + BG2 BLDY 10; line 80 darken
@      backdrop, BLDY 6
@   3  mode 0 + win, WIN0 effect off, outside on: brighten backdrop + BG0 BLDY 12; line 60 darken
@      backdrop BLDY 8; line 100 BLDY 16
@   4  mode 0 + win, BG1+BG2, alpha BG1 over the backdrop (2nd target) EVA 10 / EVB 6 (+ backdrop 1st target);
@      line 80 alpha BG1 over BG2, backdrop not a 2nd target, EVA 9 / EVB 9 (compose); line 120
@      brighten backdrop BLDY 5
@   5  mode 2 + win, BG3 only (128 no wrap), brighten backdrop + BG3 BLDY ramp; line 90 darken backdrop BLDY 9
@   6  mode 5 + win (160x128 bitmap, backdrop around it), brighten backdrop, BLDY ramp
@   7  mode 0, no layers: darken backdrop BLDY ramp; line 30 brighten BLDY 3; line 60 BLDY 0;
@      line 90 darken BLDY 16; line 130 no backdrop target

    .arm
    .section .text
    .global _start
    .equ WT,  0x02000000             @ WIN0H per line, 164 halfwords

    .macro FILL addr, val, words
    ldr r0, =\addr
    ldr r1, =\val
    ldr r2, =\words
1:  str r1, [r0], #4
    subs r2, r2, #1
    bne 1b
    .endm

    .macro COPY dst, src, words
    ldr r0, =\dst
    ldr r1, =\src
    ldr r2, =\words
1:  ldr r3, [r1], #4
    str r3, [r0], #4
    subs r2, r2, #1
    bne 1b
    .endm

    .macro HW16 addr, val
    ldr r0, =\addr
    ldr r1, =\val
    strh r1, [r0]
    .endm

    .macro W32 addr, val
    ldr r0, =\addr
    ldr r1, =\val
    str r1, [r0]
    .endm

    .macro WAITLINE n
    ldr r0, =0x04000006
1:  ldrh r1, [r0]
    cmp r1, #\n
    bne 1b
    .endm

    @ text map: \n entries at \addr, tile (x + y (s + 1) + sb + s) & 3, palette ((x >> 2) ^ (y >> 1)) & 1
    .macro TMAP addr, n, s
    ldr r0, =\addr
    mov r2, #0
1:  and r3, r2, #31                  @ x
    mov r4, r2, lsr #5
    and r4, r4, #31                  @ y
    mov r5, #(\s + 1)
    mul r6, r4, r5
    add r6, r6, r3
    add r6, r6, r2, lsr #10
    add r6, r6, #\s
    and r6, r6, #3
    eor r5, r4, r3, lsr #1
    mov r5, r5, lsr #1
    and r5, r5, #1
    orr r6, r6, r5, lsl #12
    strh r6, [r0], #2
    add r2, r2, #1
    cmp r2, #\n
    bne 1b
    .endm

_start:
    COPY 0x05000000, paltab, 16      @ BG palette banks 0 and 1
    COPY 0x06000000, tiles4, 32      @ 4bpp tiles 0-3, char block 0
    COPY 0x06004000, tiles8, 64      @ 8bpp tiles 0-3, char block 1
    TMAP 0x06008000, 4096, 0         @ BG0 sb16-19 (64x64)
    TMAP 0x0600A000, 1024, 1         @ BG1 sb20
    TMAP 0x0600A800, 1024, 2         @ BG2 sb21
    TMAP 0x0600B000, 1024, 3         @ BG3 sb22
    @ affine maps: BG2 sb24 (32x32 bytes) (x + 3y) & 3; BG3 sb25 (16x16) (x + y) & 3, 0 -> 2
    ldr r0, =0x0600C000
    mov r2, #0
5:  and r3, r2, #31
    mov r4, r2, lsr #5
    add r4, r4, r4, lsl #1
    add r3, r3, r4
    and r6, r3, #3
    add r3, r3, #1
    and r3, r3, #3
    orr r6, r6, r3, lsl #8
    strh r6, [r0], #2
    add r2, r2, #2
    cmp r2, #1024
    bne 5b
    ldr r0, =0x0600C800
    mov r2, #0
6:  and r3, r2, #15
    add r3, r3, r2, lsr #4
    and r6, r3, #3
    cmp r6, #0
    moveq r6, #2
    add r3, r3, #1
    and r3, r3, #3
    cmp r3, #0
    moveq r3, #2
    orr r6, r6, r3, lsl #8
    strh r6, [r0], #2
    add r2, r2, #2
    cmp r2, #256
    bne 6b
    @ WIN0H table: x1 = 20 + (5l & 63), x2 = x1 + 100 + (l & 31)
    ldr r0, =WT
    mov r2, #0
7:  add r3, r2, r2, lsl #2
    and r3, r3, #63
    add r3, r3, #20
    and r4, r2, #31
    add r4, r4, r3
    add r4, r4, #100
    orr r4, r4, r3, lsl #8
    strh r4, [r0], #2
    add r2, r2, #1
    cmp r2, #164
    bne 7b
    HW16 0x04000044, 0x00A0          @ WIN0V 0..160
    mov r11, #0                      @ frame counter
    b vbl

frame:
    ldr r10, [r8, #24]               @ this phase's mid-frame writes: (line, IO offset, value), line 0xFFFF ends
ev: ldrh r1, [r10]
    ldr r2, =0xFFFF
    cmp r1, r2
    beq 8f
    ldr r0, =0x04000006
1:  ldrh r2, [r0]
    cmp r2, r1
    bne 1b
    ldrh r2, [r10, #2]
    ldrh r3, [r10, #4]
    ldr r0, =0x04000000
    strh r3, [r0, r2]
    add r10, r10, #6
    b ev
8:  WAITLINE 161
    ldr r0, =0x040000BA
    mov r1, #0
    strh r1, [r0]                    @ DMA0CNT_H: stop the WIN0H writer
    add r11, r11, #1

vbl:
    mov r9, r11, lsr #5
    and r9, r9, #7
    ldr r8, =phasetab
    add r8, r8, r9, lsl #5           @ 32 bytes per phase
    ldr r0, =0x04000000
    ldrh r1, [r8]
    strh r1, [r0]                    @ DISPCNT
    ldrh r1, [r8, #2]
    strh r1, [r0, #0x08]             @ BG0CNT
    ldrh r1, [r8, #4]
    strh r1, [r0, #0x0A]
    ldrh r1, [r8, #6]
    strh r1, [r0, #0x0C]
    ldrh r1, [r8, #8]
    strh r1, [r0, #0x0E]
    ldrh r1, [r8, #10]
    strh r1, [r0, #0x50]             @ BLDCNT
    ldrh r1, [r8, #12]
    strh r1, [r0, #0x52]             @ BLDALPHA
    ldrh r1, [r8, #14]
    ldrh r7, [r8, #16]               @ flags: 1 WIN0H DMA, 2 BLDY = f & 31
    ldrh r2, [r8, #18]
    strh r2, [r0, #0x48]             @ WININ
    ldrh r2, [r8, #20]
    strh r2, [r0, #0x4A]             @ WINOUT
    and r2, r11, #7                  @ backdrop: 0x2108 + (f & 7) * 0x0421
    ldr r3, =0x0421
    mul r4, r2, r3
    ldr r3, =0x2108
    add r4, r4, r3
    ldr r3, =0x05000000
    strh r4, [r3]
    tst r7, #2
    andne r1, r11, #31
    strh r1, [r0, #0x54]             @ BLDY
    @ scroll: BG0 (f, f/2), BG1 (3f, 0), BG2 (0, f), BG3 (f/4, f/4)
    strh r11, [r0, #0x10]
    mov r1, r11, lsr #1
    strh r1, [r0, #0x12]
    add r1, r11, r11, lsl #1
    strh r1, [r0, #0x14]
    mov r1, #0
    strh r1, [r0, #0x16]
    strh r1, [r0, #0x18]
    strh r11, [r0, #0x1A]
    mov r1, r11, lsr #2
    strh r1, [r0, #0x1C]
    strh r1, [r0, #0x1E]
    @ affine: BG2 small rotation, X moving; BG3 rotation, X moving
    W32 0x04000020, 0x002000F0
    W32 0x04000024, 0x00F0FFE0
    ldr r0, =0x04000028
    mov r1, r11, lsl #8
    str r1, [r0]
    ldr r1, =0x800
    str r1, [r0, #4]
    W32 0x04000030, 0x003000E0
    W32 0x04000034, 0x00E0FFD0
    ldr r0, =0x04000038
    ldr r1, =0x1000
    add r1, r1, r11, lsl #6
    str r1, [r0]
    ldr r1, =0xFFFFF800
    str r1, [r0, #4]
    ldr r0, =WT
    ldrh r1, [r0]
    ldr r0, =0x04000040
    strh r1, [r0]                    @ WIN0H for line 0
    WAITLINE 227
    tst r7, #1
    beq frame
    ldr r0, =0x040000B0
    ldr r1, =WT
    str r1, [r0]
    ldr r1, =0x04000040
    str r1, [r0, #4]
    mov r1, #1
    strh r1, [r0, #8]
    ldr r1, =0xA240                  @ enable, HBlank, 16-bit, repeat, dest fixed
    strh r1, [r0, #10]
    b frame

    .ltorg
    .align 2
@ per phase: DISPCNT, BG0CNT..BG3CNT, BLDCNT, BLDALPHA, BLDY, flags, WININ, WINOUT, pad, mid-frame write list, pad
    .equ T0, 0xD003                  @ text BG0: prio 3, cb0, sb16, 512x512
    .equ T1, 0x1402
    .equ T2, 0x1501
    .equ T3, 0x1600
    .equ A2, 0x7805                  @ affine BG2: prio 1, cb1, sb24, 256x256, wrap
    .equ A3, 0x1906                  @ affine BG3: prio 2, cb1, sb25, 128x128, no wrap
phasetab:
    .hword 0x0200, T0, T1, T2, T3, 0x00A2, 0x0000, 0,  2, 0x003F, 0x001F, 0
    .word  ev0, 0
    .hword 0x0A00, T0, T1, T2, T3, 0x00E0, 0x0000, 0,  2, 0x003F, 0x001F, 0
    .word  ev1, 0
    .hword 0x2400, T0, T1, T2, T3, 0x00A4, 0x0000, 10, 1, 0x003F, 0x001F, 0
    .word  ev2, 0
    .hword 0x2100, T0, T1, T2, T3, 0x00A1, 0x0000, 12, 1, 0x001F, 0x003F, 0
    .word  ev3, 0
    .hword 0x2600, T0, T1, T2, T3, 0x2262, 0x060A, 0,  1, 0x003F, 0x001F, 0
    .word  ev4, 0
    .hword 0x2802, T0, T1, A2, A3, 0x00A8, 0x0000, 0,  3, 0x003F, 0x001F, 0
    .word  ev5, 0
    .hword 0x2405, T0, T1, T2, T3, 0x00A0, 0x0000, 0,  3, 0x003F, 0x001F, 0
    .word  ev6, 0
    .hword 0x0000, T0, T1, T2, T3, 0x00E0, 0x0000, 0,  2, 0x003F, 0x001F, 0
    .word  ev7, 0
ev0:
    .hword 0xFFFF
ev1:
    .hword 40, 0x54, 4,  80, 0x54, 12,  120, 0x54, 16,  0xFFFF
ev2:
    .hword 80, 0x50, 0x00E0,  80, 0x54, 6,  0xFFFF
ev3:
    .hword 60, 0x50, 0x00E0,  60, 0x54, 8,  100, 0x54, 16,  0xFFFF
ev4:
    .hword 80, 0x50, 0x0442,  80, 0x52, 0x0909,  120, 0x50, 0x00A0,  120, 0x54, 5,  0xFFFF
ev5:
    .hword 90, 0x50, 0x00E0,  90, 0x54, 9,  0xFFFF
ev6:
    .hword 0xFFFF
ev7:
    .hword 30, 0x50, 0x00A0,  30, 0x54, 3,  60, 0x54, 0,  90, 0x50, 0x00E0,  90, 0x54, 16,  130, 0x50, 0x00C0,  0xFFFF
    .align 2
paltab:
    .hword 0x2108, 0x001F, 0x03E0, 0x7C00, 0x03FF, 0x7FE0, 0x7C1F, 0x4210
    .hword 0x7FFF, 0x0210, 0x4010, 0x0118, 0x5EF7, 0x1CE7, 0x6318, 0x3DEF
    .hword 0x0000, 0x0C63, 0x1E3C, 0x3D8F, 0x5294, 0x1057, 0x6A0B, 0x02D6
    .hword 0x7BDE, 0x4A52, 0x2D6B, 0x56B5, 0x3333, 0x0F0F, 0x7111, 0x1ABC
    .align 2
tiles4:
    .word 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000
    .word 0x87604320, 0x01870543, 0x40218065, 0x65032107, 0x87604320, 0x01870543, 0x40218065, 0x65032107
    .word 0x0BA90BA9, 0x0C9A0C9A, 0x09CB09CB, 0x0ABC0ABC, 0x0BA90BA9, 0x0C9A0C9A, 0x09CB09CB, 0x0ABC0ABC
    .word 0xDDEEDDEE, 0xDDEEDDEE, 0xEEDDEEDD, 0xEEDDEEDD, 0xDDEEDDEE, 0xDDEEDDEE, 0xEEDDEEDD, 0xEEDDEEDD
tiles8:
    .word 0x00000000, 0x00000000
    .word 0x00000000, 0x00000000
    .word 0x00000000, 0x00000000
    .word 0x00000000, 0x00000000
    .word 0x00000000, 0x00000000
    .word 0x00000000, 0x00000000
    .word 0x00000000, 0x00000000
    .word 0x00000000, 0x00000000
    .word 0x04030201, 0x08070605
    .word 0x06050403, 0x02010807
    .word 0x08070605, 0x04030201
    .word 0x02010807, 0x06050403
    .word 0x04030201, 0x08070605
    .word 0x06050403, 0x02010807
    .word 0x08070605, 0x04030201
    .word 0x02010807, 0x06050403
    .word 0x000B0A09, 0x000B0A09
    .word 0x000C090A, 0x000C090A
    .word 0x00090C0B, 0x00090C0B
    .word 0x000A0B0C, 0x000A0B0C
    .word 0x000B0A09, 0x000B0A09
    .word 0x000C090A, 0x000C090A
    .word 0x00090C0B, 0x00090C0B
    .word 0x000A0B0C, 0x000A0B0C
    .word 0x0D0D0D0D, 0x0D0D0D0D
    .word 0x0D0D0D0D, 0x0D0D0D0D
    .word 0x0D0D0D0D, 0x0D0D0D0D
    .word 0x0D0D0D0D, 0x0D0D0D0D
    .word 0x0D0D0D0D, 0x0D0D0D0D
    .word 0x0D0D0D0D, 0x0D0D0D0D
    .word 0x0D0D0D0D, 0x0D0D0D0D
    .word 0x0D0D0D0D, 0x0D0D0D0D
