@ affhdma.s - Synthetic GBA ROM for per-line affine BG parameters (Mode-7 floors: BG2/BG3 PA-PD and the
@ reference point X/Y rewritten every line by HBlank DMA or an IRQ). The per-frame output hash must equal the
@ forced-CPU build (-DDSLZ_FRAMECRC).
@
@ Mode 2: BG2 (prio 1, 256x256, 8bpp tiles with holes) and BG3 (prio 2, 128x128, opaque). Every VBlank the
@ CPU builds a perspective table (scale 6144/(line+12), a rotation that turns one step per frame, a camera that
@ moves) of PA,PB,PC,PD,X,Y per line in EWRAM. (f / 32) % 8 selects the phase:
@   0  DMA0 (HBlank, repeat, 32-bit, 4 words, dest inc+reload) writes BG2 PA..Y every line, BG2 wrap on
@   1  the same, BG2 wrap off
@   2  IRQ-driven: Timer0 overflows once per line (1232 cycles); its handler writes BG2 PA..Y for the
@      line it runs in (VCOUNT, +1 in HBlank)
@   3  the floor, plus DMA1 writes BG3 PA..PD only (every line different, PB/PD too) so BG3's reference
@      point advances by the per-line PB/PD; the CPU reloads BG3X (32-bit) at line 80 and BG3Y_L
@      (16-bit, the high half stays) at line 120; BG3 wrap off
@   4  the floor with alpha: BG2 1st target, BG3 + backdrop 2nd, EVA 9 / EVB 9 (the exact compose path)
@   5  the floor with brighten BG2, BLDY 6
@   6  the floor with BG2 mosaic 3x4 (affine BG mosaic: GX bails, exactly)
@   7  no per-line writes: static matrices, the CPU reloads BG2X (32-bit) at line 50 and BG2Y_L (16-bit)
@      at line 110, BG2 wrap off
@ BG3 has a static rotation otherwise (its X moves per frame).

    .arm
    .section .text
    .global _start
    .equ EW,  0x02000000             @ BG2 table: 164 lines x 16 bytes (PA|PB, PC|PD, X, Y)
    .equ EW3, 0x02000C00             @ BG3 table (phase 3): 164 lines x 8 bytes (PA|PB, PC|PD)
    .equ PH,  0x03000000             @ phase of the frame being drawn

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

_start:
    mrs r0, cpsr
    bic r0, r0, #0x80
    msr cpsr_c, r0
    W32 0x03007FFC, isr
    HW16 0x04000200, 0x0008          @ IE: Timer0
    HW16 0x04000208, 1               @ IME
    @ BG palette 0..15
    ldr r0, =0x05000000
    ldr r1, =paltab
    mov r2, #16
1:  ldrh r3, [r1], #2
    strh r3, [r0], #2
    subs r2, r2, #1
    bne 1b
    @ 8bpp tiles (halfword stores): 0 transparent, 1 = 1 + ((x + 2y) & 7), 2 = 9 + ((x ^ y) & 3) with a
    @ hole column (x & 3 == 3), 3 solid 13
    FILL 0x06000000, 0, 16
    ldr r0, =0x06000040
    mov r2, #0
2:  and r3, r2, #7
    mov r4, r2, lsr #3
    add r3, r3, r4, lsl #1
    and r3, r3, #7
    add r6, r3, #1
    add r5, r2, #1
    and r3, r5, #7
    add r3, r3, r4, lsl #1
    and r3, r3, #7
    add r3, r3, #1
    orr r6, r6, r3, lsl #8
    strh r6, [r0], #2
    add r2, r2, #2
    cmp r2, #64
    bne 2b
    ldr r0, =0x06000080
    mov r2, #0
3:  mov r7, #0
    mov r6, #0
4:  add r5, r2, r7
    and r3, r5, #7
    mov r4, r5, lsr #3
    eor r4, r4, r3
    and r4, r4, #3
    and r3, r3, #3
    cmp r3, #3
    moveq r3, #0
    addne r3, r4, #9
    orr r6, r6, r3, lsl r7
    add r7, r7, #8
    cmp r7, #16
    bne 4b
    strh r6, [r0], #2
    add r2, r2, #2
    cmp r2, #64
    bne 3b
    FILL 0x060000C0, 0x0D0D0D0D, 16
    @ BG2 map (sb2, 32x32): (x + 3y) & 3; BG3 map (sb3, 16x16): (x + y) & 3, 0 -> 2
    ldr r0, =0x06001000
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
    ldr r0, =0x06001800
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
    HW16 0x04000052, 0x0909          @ BLDALPHA: EVA 9, EVB 9
    HW16 0x04000054, 0x0006          @ BLDY 6
    HW16 0x0400004C, 0x0032          @ MOSAIC: BG 3x4
    HW16 0x04000000, 0x0C02          @ mode 2, BG2 + BG3
    mov r11, #0                      @ frame counter
    b vbl

frame:
    ldr r0, =PH
    ldr r9, [r0]
    cmp r9, #3
    bne 7f
    WAITLINE 80
    W32 0x04000038, 0x00002345       @ BG3X reload
    WAITLINE 120
    HW16 0x0400003C, 0x1000          @ BG3Y_L only: Y = 0x00001000
7:  cmp r9, #7
    bne 8f
    WAITLINE 50
    W32 0x04000028, 0x00004000       @ BG2X reload
    WAITLINE 110
    HW16 0x0400002C, 0x1234          @ BG2Y_L
8:  WAITLINE 161
    @ stop the per-line writers
    ldr r0, =0x040000BA
    mov r1, #0
    strh r1, [r0]                    @ DMA0CNT_H
    strh r1, [r0, #12]               @ DMA1CNT_H
    ldr r0, =0x04000102
    strh r1, [r0]                    @ TM0CNT_H
    add r11, r11, #1

vbl:
    mov r9, r11, lsr #5
    and r9, r9, #7
    ldr r0, =PH
    str r9, [r0]
    ldr r8, =phasetab
    add r8, r8, r9, lsl #3
    ldrh r1, [r8]
    ldr r0, =0x0400000C
    strh r1, [r0]                    @ BG2CNT
    ldrh r1, [r8, #2]
    strh r1, [r0, #2]                @ BG3CNT
    ldrh r1, [r8, #4]
    ldr r0, =0x04000050
    strh r1, [r0]                    @ BLDCNT
    @ BG3 static rotation, X moving
    W32 0x04000030, 0x003000E0
    W32 0x04000034, 0x00E0FFD0
    ldr r0, =0x04000038
    ldr r1, =0x1000
    add r1, r1, r11, lsl #6
    str r1, [r0]
    ldr r1, =0xFFFFF800
    tst r9, #2                       @ phases 2, 3, 6, 7: Y = +8 px instead of -8
    ldrne r1, =0x00000800
    str r1, [r0, #4]
    @ BG2 per-line table: s = scaletab[l], (cos, sin) = trigtab[f & 31]
    and r1, r11, #31
    ldr r0, =trigtab
    add r0, r0, r1, lsl #2
    ldrsh r4, [r0]
    ldrsh r5, [r0, #2]
    ldr r10, =0x2000
    mov r1, #0x140
    mla r10, r11, r1, r10            @ camX
    ldr lr, =0x800
    mov r1, #0x60
    mla lr, r11, r1, lr              @ camY
    ldr r0, =EW
    ldr r1, =scaletab
    mov r9, #0
9:  ldrh r2, [r1], #2
    mul r3, r2, r4                   @ s * cos
    mul r12, r2, r5                  @ s * sin
    mov r6, r3, asr #8               @ pa = pd
    mov r7, r12, asr #8              @ pc
    rsb r8, r7, #0                   @ pb
    mov r2, r6, lsl #16
    mov r2, r2, lsr #16
    orr r2, r2, r8, lsl #16
    str r2, [r0], #4
    mov r2, r7, lsl #16
    mov r2, r2, lsr #16
    orr r2, r2, r6, lsl #16
    str r2, [r0], #4
    mov r2, #120
    mul r2, r6, r2
    sub r2, r10, r2
    sub r2, r2, r12, asr #2
    str r2, [r0], #4                 @ X = camX - 120 pa - s sin / 4
    mov r2, #120
    mul r2, r7, r2
    sub r2, lr, r2
    add r2, r2, r3, asr #2
    str r2, [r0], #4                 @ Y = camY - 120 pc + s cos / 4
    add r9, r9, #1
    cmp r9, #164
    bne 9b
    @ BG3 per-line PA..PD (phase 3)
    ldr r0, =EW3
    mov r9, #0
10: rsb r2, r9, r9, lsl #3
    add r2, r2, r11
    add r2, r2, r11, lsl #1
    and r2, r2, #63
    add r2, r2, #0xE0                @ pa = 0xE0 + ((7l + 3f) & 63)
    and r3, r9, #15
    mov r3, r3, lsl #2
    sub r3, r3, #30                  @ pb = 4 (l & 15) - 30
    orr r2, r2, r3, lsl #16
    str r2, [r0], #4
    add r3, r9, r9, lsl #1
    and r3, r3, #31
    sub r3, r3, #16                  @ pc = (3l & 31) - 16
    mov r3, r3, lsl #16
    mov r3, r3, lsr #16
    add r2, r9, r11
    and r2, r2, #63
    add r2, r2, #0xC0                @ pd = 0xC0 + ((l + f) & 63)
    orr r3, r3, r2, lsl #16
    str r3, [r0], #4
    add r9, r9, #1
    cmp r9, #164
    bne 10b
    @ BG2 frame-start state: table entry 0, or the static matrix (phase 7)
    ldr r0, =PH
    ldr r9, [r0]
    cmp r9, #7
    beq 11f
    ldr r0, =EW
    ldmia r0, {r1, r2, r3, r4}
    ldr r0, =0x04000020
    stmia r0, {r1, r2, r3, r4}
    b 12f
11: W32 0x04000020, 0x00200100
    W32 0x04000024, 0x01000010
    ldr r0, =0x04000028
    mov r1, r11, lsl #8
    str r1, [r0]
    mov r1, #0
    str r1, [r0, #4]
12: ldr r8, =phasetab
    add r8, r8, r9, lsl #3
    ldrh r7, [r8, #6]                @ writers: 1 DMA0, 2 Timer0 IRQ, 4 DMA1
    WAITLINE 227
    tst r7, #1
    beq 13f
    ldr r0, =0x040000B0
    ldr r1, =EW
    str r1, [r0]
    ldr r1, =0x04000020
    str r1, [r0, #4]
    mov r1, #4
    strh r1, [r0, #8]
    ldr r1, =0xA660                  @ enable, HBlank, 32-bit, repeat, dest inc+reload
    strh r1, [r0, #10]
13: tst r7, #4
    beq 14f
    ldr r0, =0x040000BC
    ldr r1, =EW3
    str r1, [r0]
    ldr r1, =0x04000030
    str r1, [r0, #4]
    mov r1, #2
    strh r1, [r0, #8]
    ldr r1, =0xA660
    strh r1, [r0, #10]
14: tst r7, #2
    beq frame
    ldr r0, =0x04000100
    ldr r1, =0xFB30                  @ 65536 - 1232: one overflow per line
    strh r1, [r0]
    mov r1, #0xC0                    @ start, IRQ, prescaler 1
    strh r1, [r0, #2]
    b frame

    .ltorg
    .align 2
@ Timer0 handler (BIOS convention: r0-r3, r12 saved): BG2 PA..Y for the line it runs in.
isr:
    ldr r0, =0x04000202
    ldrh r1, [r0]
    strh r1, [r0]                    @ ack IF
    ldr r0, =0x04000004
    ldrh r1, [r0]                    @ DISPSTAT
    ldrh r2, [r0, #2]                @ VCOUNT
    and r2, r2, #0xFF
    tst r1, #2
    addne r2, r2, #1
    cmp r2, #160
    bxge lr
    ldr r0, =EW
    add r0, r0, r2, lsl #4
    ldmia r0, {r1, r2, r3, r12}
    ldr r0, =0x04000020
    stmia r0, {r1, r2, r3, r12}
    bx lr

    .ltorg
    .align 2
@ per phase: BG2CNT, BG3CNT, BLDCNT, writers (1 DMA0 BG2, 2 Timer0 IRQ BG2, 4 DMA1 BG3)
phasetab:
    .hword 0x6201, 0x2302, 0x0000, 1
    .hword 0x4201, 0x2302, 0x0000, 1
    .hword 0x6201, 0x2302, 0x0000, 2
    .hword 0x6201, 0x0302, 0x0000, 5
    .hword 0x4201, 0x2302, 0x2844, 1
    .hword 0x6201, 0x2302, 0x0084, 1
    .hword 0x6241, 0x2302, 0x0000, 1
    .hword 0x4201, 0x2302, 0x0000, 0
paltab:
    .hword 0x2108, 0x001F, 0x03E0, 0x7C00, 0x03FF, 0x7FE0, 0x7C1F, 0x4210
    .hword 0x7FFF, 0x0210, 0x4010, 0x0118, 0x5EF7, 0x1CE7, 0x6318, 0x3DEF
scaletab:
    .set i, 0
    .rept 164
    .hword 6144 / (i + 12)
    .set i, i + 1
    .endr
    .align 2
trigtab:
    .hword 0x0100, 0x0000
    .hword 0x00FB, 0x0032
    .hword 0x00ED, 0x0062
    .hword 0x00D5, 0x008E
    .hword 0x00B5, 0x00B5
    .hword 0x008E, 0x00D5
    .hword 0x0062, 0x00ED
    .hword 0x0032, 0x00FB
    .hword 0x0000, 0x0100
    .hword 0xFFCE, 0x00FB
    .hword 0xFF9E, 0x00ED
    .hword 0xFF72, 0x00D5
    .hword 0xFF4B, 0x00B5
    .hword 0xFF2B, 0x008E
    .hword 0xFF13, 0x0062
    .hword 0xFF05, 0x0032
    .hword 0xFF00, 0x0000
    .hword 0xFF05, 0xFFCE
    .hword 0xFF13, 0xFF9E
    .hword 0xFF2B, 0xFF72
    .hword 0xFF4B, 0xFF4B
    .hword 0xFF72, 0xFF2B
    .hword 0xFF9E, 0xFF13
    .hword 0xFFCE, 0xFF05
    .hword 0x0000, 0xFF00
    .hword 0x0032, 0xFF05
    .hword 0x0062, 0xFF13
    .hword 0x008E, 0xFF2B
    .hword 0x00B5, 0xFF4B
    .hword 0x00D5, 0xFF72
    .hword 0x00ED, 0xFF9E
    .hword 0x00FB, 0xFFCE
