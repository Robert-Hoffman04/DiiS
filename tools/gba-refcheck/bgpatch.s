@ bgpatch.s - Synthetic GBA ROM for the in-place text BG plane patch
@ (gx_gba_render.cpp gxPatchBgPlane): a displayed plane whose config is unchanged
@ gets only the map entries whose entry bytes or tile bytes were written
@ re-decoded into its CI8 texture, and a palette write only rebuilds its TLUT.
@
@ Mode 0, two text BGs, both scrolling so every part of both maps comes on screen:
@   BG0 4bpp, char base 0 (tiles 0-255 random, tile 0 transparent), screen base 28,
@       64x32 tiles (two screen blocks). Map rows 0-9 random entries (tile 0-255,
@       h/v flip, palNum), rows 10-31 tile 0, so BG1 shows below y=80. HOFS += 1.
@   BG1 8bpp, char base 2 (tiles 0-127 random), screen base 30, 32x64 tiles (two
@       screen blocks), random entries everywhere. VOFS += 3.
@ Every frame, right after VBlank starts (so nothing is written while lines are drawn):
@   one 4bpp tile and one 8bpp tile rewritten with new random bytes, four BG0 and four
@   BG1 map entries rewritten at random positions, and every 8th frame one random BG
@   palette entry. A stale texel (missed tile / entry / palette write) diverges from the
@   CPU compositor's frame CRC. Mutation: -DGBA_MUTATE_BGPATCH (tile writes ignored).
@ Pseudo-random: LCG r8 = r8 * 1103515245 + 12345, high bits used.

    .arm
    .section .text
    .global _start

    .macro RND
    mla r8, r9, r8, r10
    .endm

_start:
    ldr r9, =1103515245
    ldr r10, =12345
    ldr r8, =0x00C0FFEE

    @ --- 256 BG palette entries ---
    ldr r0, =0x05000000
    mov r2, #256
pal_fill:
    RND
    mov r1, r8, lsr #17
    strh r1, [r0], #2
    subs r2, r2, #1
    bne pal_fill

    @ --- 4bpp tiles 0-255 at 0x06000000: tile 0 zero, the rest random ---
    ldr r0, =0x06000000
    mov r1, #0
    mov r2, #8
t4_zero:
    str r1, [r0], #4
    subs r2, r2, #1
    bne t4_zero
    ldr r2, =(255 * 8)
t4_fill:
    RND
    str r8, [r0], #4
    subs r2, r2, #1
    bne t4_fill

    @ --- 8bpp tiles 0-127 at 0x06008000, random ---
    ldr r0, =0x06008000
    ldr r2, =(128 * 16)
t8_fill:
    RND
    str r8, [r0], #4
    subs r2, r2, #1
    bne t8_fill

    @ --- BG0 map at 0x0600E000: 2048 entries, rows 0-9 of each block random ---
    ldr r0, =0x0600E000
    ldr r4, =0xFCFF
    mov r3, #0                      @ entry index
m0_fill:
    RND
    and r1, r4, r8, lsr #16
    and r5, r3, #0x3E0              @ row within block << 5
    cmp r5, #(10 << 5)
    movge r1, #0
    strh r1, [r0], #2
    add r3, r3, #1
    cmp r3, #2048
    blt m0_fill

    @ --- BG1 map at 0x0600F000: 2048 random entries (tile 0-127) ---
    ldr r0, =0x0600F000
    ldr r4, =0xFC7F
    mov r3, #0
m1_fill:
    RND
    and r1, r4, r8, lsr #16
    strh r1, [r0], #2
    add r3, r3, #1
    cmp r3, #2048
    blt m1_fill

    @ --- BGxCNT / DISPCNT ---
    ldr r0, =0x04000008             @ BG0CNT: screen base 28, char 0, 4bpp, 64x32, prio 0
    ldr r1, =(28 << 8) | (1 << 14)
    strh r1, [r0]
    ldr r0, =0x0400000A             @ BG1CNT: screen base 30, char 2, 8bpp, 32x64, prio 1
    ldr r1, =(30 << 8) | (2 << 14) | (2 << 2) | (1 << 7) | 1
    strh r1, [r0]
    ldr r0, =0x04000000             @ mode 0, BG0 + BG1
    ldr r1, =(1 << 8) | (1 << 9)
    strh r1, [r0]

    mov r7, #0                      @ frame counter
mainloop:
    ldr r0, =0x04000004
wait_vbl_clr:
    ldrh r1, [r0]
    tst r1, #1
    bne wait_vbl_clr
wait_vbl_set:
    ldrh r1, [r0]
    tst r1, #1
    beq wait_vbl_set

    add r7, r7, #1
    ldr r0, =0x04000010             @ BG0HOFS
    strh r7, [r0]
    add r1, r7, r7, lsl #1
    ldr r0, =0x04000016             @ BG1VOFS
    strh r1, [r0]

    @ one 4bpp tile (1-255)
    RND
    mov r3, r8, lsr #24
    cmp r3, #0
    moveq r3, #1
    ldr r0, =0x06000000
    add r0, r0, r3, lsl #5
    mov r2, #8
t4_new:
    RND
    str r8, [r0], #4
    subs r2, r2, #1
    bne t4_new

    @ one 8bpp tile (0-127)
    RND
    mov r3, r8, lsr #25
    ldr r0, =0x06008000
    add r0, r0, r3, lsl #6
    mov r2, #16
t8_new:
    RND
    str r8, [r0], #4
    subs r2, r2, #1
    bne t8_new

    @ four BG0 map entries (rows 10-31 stay tile 0)
    mov r6, #4
m0_new:
    RND
    mov r3, r8, lsr #21             @ entry index 0-2047
    RND
    ldr r4, =0xFCFF
    and r1, r4, r8, lsr #16
    and r5, r3, #0x3E0
    cmp r5, #(10 << 5)
    movge r1, #0
    ldr r0, =0x0600E000
    add r0, r0, r3, lsl #1
    strh r1, [r0]
    subs r6, r6, #1
    bne m0_new

    @ four BG1 map entries
    mov r6, #4
m1_new:
    RND
    mov r3, r8, lsr #21
    RND
    ldr r4, =0xFC7F
    and r1, r4, r8, lsr #16
    ldr r0, =0x0600F000
    add r0, r0, r3, lsl #1
    strh r1, [r0]
    subs r6, r6, #1
    bne m1_new

    @ every 8th frame one BG palette entry (1-255)
    tst r7, #7
    bne mainloop
    RND
    mov r3, r8, lsr #24
    cmp r3, #0
    moveq r3, #1
    RND
    mov r1, r8, lsr #17
    ldr r0, =0x05000000
    add r0, r0, r3, lsl #1
    strh r1, [r0]
    b mainloop
