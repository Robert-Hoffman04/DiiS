@ BIOS ArcTan (09h), ArcTan2 (0Ah), BgAffineSet (0Eh) and ObjAffineSet (0Fh): every result
@ goes to mode-3 VRAM as three pixels (bits 0-14, 15-29, 30-31), so the settled screen's CRC
@ covers them all. Buffers are in IWRAM: EWRAM addresses make mGBA take the ROM for a multiboot
@ image. Reference: mGBA running the real GBA BIOS (golden/biosmath.txt).
@ r12 = VRAM cursor, r11 = random state.

    .arm
    .section .text
    .global _start
_start:
    ldr sp, =0x03007F00
    ldr r12, =0x06000000
    ldr r11, =0x1234567

    @ ArcTan: tangents -2.0 .. 2.0 (1.14), past the documented range on both sides
    ldr r4, =-0x8000
1:  mov r0, r4
    swi 0x090000
    bl emit
    add r4, r4, #0x86
    cmp r4, #0x8000
    blt 1b

    @ ArcTan2: a grid through every octant, both axes and the origin, then small values
    mov r8, #1
grid:
    mvn r4, #14              @ x = r4 * scale, -15..15
2:  mvn r5, #14
3:  ldr r6, =813
    ldr r7, =517
    cmp r8, #0
    moveq r6, #1
    moveq r7, #3
    mul r0, r4, r6
    mul r1, r5, r7
    swi 0x0A0000
    bl emit
    add r5, r5, #1
    cmp r5, #16
    blt 3b
    add r4, r4, #1
    cmp r4, #16
    blt 2b
    subs r8, r8, #1
    beq grid

    @ 48 random BgAffineSet entries of 20 bytes, then the same bytes as 120 ObjAffineSet
    @ entries of 8 with result strides 2 and 8
    ldr r4, =0x03000000
    mov r5, #240
4:  ldr r0, =1103515245
    mul r1, r11, r0
    ldr r0, =12345
    add r11, r1, r0
    eor r0, r11, r11, lsr #15
    str r0, [r4], #4
    subs r5, r5, #1
    bne 4b

    ldr r0, =0x03000000
    ldr r1, =0x03001000
    mov r2, #48
    swi 0x0E0000
    mov r5, #(48 * 4)
    bl dump
    ldr r0, =0x03000000
    ldr r1, =0x03001000
    mov r2, #120
    mov r3, #2
    swi 0x0F0000
    mov r5, #(120 * 2)
    bl dump
    ldr r0, =0x03000000
    ldr r1, =0x03001000
    mov r2, #120
    mov r3, #8
    swi 0x0F0000
    mov r5, #(120 * 8)
    bl dump
    @ in place, as games do
    ldr r0, =0x03000000
    ldr r1, =0x03000000
    mov r2, #40
    mov r3, #2
    swi 0x0F0000
    mov r5, #(40 * 2)
    ldr r6, =0x03000000
    bl dump2

    ldr r0, =0x04000000
    ldr r1, =0x0403
    strh r1, [r0]
spin:
    b spin

@ r5 words from 03001000
dump:
    ldr r6, =0x03001000
dump2:
    mov r7, lr
5:  ldr r0, [r6], #4
    bl emit
    subs r5, r5, #1
    bne 5b
    bx r7

emit:
    ldr r1, =0x7FFF
    and r2, r0, r1
    strh r2, [r12], #2
    and r2, r1, r0, lsr #15
    strh r2, [r12], #2
    mov r2, r0, lsr #30
    strh r2, [r12], #2
    bx lr
