@ planepatch.s - Synthetic GBA ROM for BG plane reuse across frames
@ (gx_gba_render.cpp gxInvalidateStaleCaches): every BG plane slot (text slot 0/1, affine
@ slot 0/1) drawn within the last few frames is patched in place on VRAM writes (gxPatchBgPlane /
@ gxPatchAffineBgPlane) whatever the frame-end BGxCNT, an older one is dropped, and a palette
@ change only marks plane TLUTs stale (entry 0 and, for 4bpp text, entries 16k never do).
@
@ Mode 1. BG0 text (prio 0) switches BGxCNT at line 80, BG2 affine (prio 1) at line 100:
@   A  = BG0 4bpp, char base 0, screen base 24, 32x32; map rows 16-31 tile 0 (transparent)
@   B  = BG0 8bpp, char base 1, screen base 25, 32x32; map rows 16-31 tile 0
@   P  = BG2 affine char base 1, screen base 26, 256 px, wrap
@   Q  = BG2 affine char base 1, screen base 28, 128 px, no wrap
@ Phases of 16 frames (f >> 4) & 7, configs (BG0 top/bottom, BG2 top/bottom):
@   0 A/A P/P   1 A/B P/Q   2 B/B Q/Q (A, P idle 16 frames: dropped)   3 B/A Q/P
@   4 BG0 + BG2 off (every plane idle)   5 A/B P/Q   6 even frames A/A P/P, odd B/B Q/Q (each
@   plane idle every other frame: patched while not drawn)   7 A/B Q/P
@ Every frame, in VBlank: one 4bpp tile (block 0) and one 8bpp tile (block 1, read by B, P, Q),
@ four A and four B map entries, two P and one Q map halfwords rewritten; palette entry 0 every
@ frame, a random entry 1-255 every 2nd frame, a random entry 16k every 4th frame. BG0 and BG2
@ scroll. Mutation: -DGBA_MUTATE_PLANEKEEP (written planes kept unpatched, palette changes ignored).
@ Pseudo-random: LCG r8 = r8 * 1103515245 + 12345, high bits used.

    .arm
    .section .text
    .global _start

    .macro RND
    mla r8, r9, r8, r10
    .endm

    .macro WAITLINE n
    ldr r0, =0x04000006
1:  ldrh r1, [r0]
    cmp r1, #\n
    bne 1b
    .endm

    @ fill \words random words at \addr (r0 advanced)
    .macro RFILL addr, words
    ldr r0, =\addr
    ldr r2, =\words
2:  RND
    str r8, [r0], #4
    subs r2, r2, #1
    bne 2b
    .endm

_start:
    ldr r9, =1103515245
    ldr r10, =12345
    ldr r8, =0x0BADF00D
    ldr r0, =0x04000000
    mov r1, #0x80
    strh r1, [r0]                   @ forced blank while loading

    @ --- 256 BG palette entries ---
    ldr r0, =0x05000000
    mov r2, #256
pal_fill:
    RND
    mov r1, r8, lsr #17
    strh r1, [r0], #2
    subs r2, r2, #1
    bne pal_fill

    @ --- block 0: 4bpp tiles 1-255 random; block 1: 8bpp tiles 1-255 random; tile 0 zero in both ---
    RFILL 0x06000020, (255 * 8)
    RFILL 0x06004040, (255 * 16)
    ldr r0, =0x06000000
    mov r1, #0
    mov r2, #8
z0: str r1, [r0], #4
    subs r2, r2, #1
    bne z0
    ldr r0, =0x06004000
    mov r2, #16
z1: str r1, [r0], #4
    subs r2, r2, #1
    bne z1

    @ --- map A (0x0600C000) and B (0x0600C800): 1024 entries, rows 16-31 tile 0 ---
    ldr r0, =0x0600C000
    ldr r4, =0xFCFF
    mov r3, #0
mA_fill:
    RND
    and r1, r4, r8, lsr #16
    tst r3, #0x200
    movne r1, #0
    strh r1, [r0], #2
    add r3, r3, #1
    cmp r3, #1024
    blt mA_fill
    ldr r0, =0x0600C800
    ldr r4, =0x0CFF
    mov r3, #0
mB_fill:
    RND
    and r1, r4, r8, lsr #16
    tst r3, #0x200
    movne r1, #0
    strh r1, [r0], #2
    add r3, r3, #1
    cmp r3, #1024
    blt mB_fill

    @ --- affine maps P (0x0600D000, 32x32 bytes) and Q (0x0600E000, 16x16 bytes) ---
    RFILL 0x0600D000, 256
    RFILL 0x0600E000, 64

    @ --- affine identity ---
    ldr r0, =0x04000020
    mov r1, #0x100
    strh r1, [r0]                   @ PA
    mov r1, #0
    strh r1, [r0, #2]               @ PB
    strh r1, [r0, #4]               @ PC
    mov r1, #0x100
    strh r1, [r0, #6]               @ PD

    mov r7, #0                      @ frame counter
mainloop:
    WAITLINE 159
    WAITLINE 160
    add r7, r7, #1

    @ --- config row: phase (f >> 4) & 7, phase 6 odd frames -> row 8 ---
    mov r11, r7, lsr #4
    and r11, r11, #7
    cmp r11, #6
    bne 1f
    tst r7, #1
    movne r11, #8
1:  ldr r12, =cfgtab
    add r12, r12, r11, lsl #3       @ 4 halfwords per row: dispcnt, BG0 top, BG0 bottom, BG2 top
    add r12, r12, r11, lsl #1       @ + 1: BG2 bottom (row = 10 bytes)

    @ --- scroll ---
    ldr r0, =0x04000010
    strh r7, [r0]                   @ BG0HOFS
    mov r1, r7, lsl #1
    strh r1, [r0, #2]               @ BG0VOFS
    add r1, r7, r7, lsl #1
    and r1, r1, #127
    mov r1, r1, lsl #8
    ldr r0, =0x04000028
    str r1, [r0]                    @ BG2X
    and r1, r7, #63
    mov r1, r1, lsl #8
    str r1, [r0, #4]                @ BG2Y

    @ --- one 4bpp tile (1-255) in block 0 ---
    RND
    mov r3, r8, lsr #24
    cmp r3, #0
    moveq r3, #1
    ldr r0, =0x06000000
    add r0, r0, r3, lsl #5
    mov r2, #8
t4: RND
    str r8, [r0], #4
    subs r2, r2, #1
    bne t4

    @ --- one 8bpp tile (1-255) in block 1 ---
    RND
    mov r3, r8, lsr #24
    cmp r3, #0
    moveq r3, #1
    ldr r0, =0x06004000
    add r0, r0, r3, lsl #6
    mov r2, #16
t8: RND
    str r8, [r0], #4
    subs r2, r2, #1
    bne t8

    @ --- four map A and four map B entries (rows 16-31 stay tile 0) ---
    mov r6, #4
mA_new:
    RND
    mov r3, r8, lsr #23             @ 0-511: rows 0-15
    RND
    ldr r4, =0xFCFF
    and r1, r4, r8, lsr #16
    ldr r0, =0x0600C000
    add r0, r0, r3, lsl #1
    strh r1, [r0]
    RND
    mov r3, r8, lsr #23
    RND
    ldr r4, =0x0CFF
    and r1, r4, r8, lsr #16
    ldr r0, =0x0600C800
    add r0, r0, r3, lsl #1
    strh r1, [r0]
    subs r6, r6, #1
    bne mA_new

    @ --- two P halfwords, one Q halfword ---
    mov r6, #2
mP_new:
    RND
    mov r3, r8, lsr #23             @ 0-511
    RND
    mov r1, r8, lsr #16
    ldr r0, =0x0600D000
    add r0, r0, r3, lsl #1
    strh r1, [r0]
    subs r6, r6, #1
    bne mP_new
    RND
    mov r3, r8, lsr #25             @ 0-127
    RND
    mov r1, r8, lsr #16
    ldr r0, =0x0600E000
    add r0, r0, r3, lsl #1
    strh r1, [r0]

    @ --- palette: entry 0 every frame, 1-255 every 2nd, 16k every 4th ---
    ldr r0, =0x05000000
    ldr r1, =0x0421
    mul r1, r7, r1
    mov r1, r1, lsl #17
    mov r1, r1, lsr #17
    strh r1, [r0]
    tst r7, #1
    bne 2f
    RND
    mov r3, r8, lsr #24
    cmp r3, #0
    moveq r3, #1
    RND
    mov r1, r8, lsr #17
    add r2, r0, r3, lsl #1
    strh r1, [r2]
2:  and r1, r7, #3
    cmp r1, #1
    bne 3f
    RND
    mov r3, r8, lsr #28
    cmp r3, #0
    moveq r3, #1
    RND
    mov r1, r8, lsr #17
    add r2, r0, r3, lsl #5
    strh r1, [r2]
3:
    @ --- top configs, then the mid-frame switches ---
    ldrh r1, [r12, #2]
    ldr r0, =0x04000008
    strh r1, [r0]                   @ BG0CNT top
    ldrh r1, [r12, #6]
    ldr r0, =0x0400000C
    strh r1, [r0]                   @ BG2CNT top
    ldrh r1, [r12]
    ldr r0, =0x04000000
    strh r1, [r0]                   @ DISPCNT
    WAITLINE 80
    ldrh r1, [r12, #4]
    ldr r0, =0x04000008
    strh r1, [r0]                   @ BG0CNT bottom
    WAITLINE 100
    ldrh r1, [r12, #8]
    ldr r0, =0x0400000C
    strh r1, [r0]                   @ BG2CNT bottom
    b mainloop

    .ltorg

    .equ CA, (24 << 8)
    .equ CB, (25 << 8) | (1 << 7) | (1 << 2)
    .equ CP, (26 << 8) | (1 << 14) | (1 << 13) | (1 << 2) | 1
    .equ CQ, (28 << 8) | (1 << 2) | 1
    .equ ON, 0x0501
    .equ OFF, 0x0001
    .align 2
cfgtab:
    .hword ON,  CA, CA, CP, CP
    .hword ON,  CA, CB, CP, CQ
    .hword ON,  CB, CB, CQ, CQ
    .hword ON,  CB, CA, CQ, CP
    .hword OFF, CA, CA, CP, CP
    .hword ON,  CA, CB, CP, CQ
    .hword ON,  CA, CA, CP, CP
    .hword ON,  CA, CB, CQ, CP
    .hword ON,  CB, CB, CQ, CQ
