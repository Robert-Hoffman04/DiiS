@ Cycles of 10 loops by where their code lies (cartridge WS0, EWRAM, IWRAM) and by WAITCNT (reset value, fast
@ without and with prefetch, slow with prefetch): 16384 rounds each, timed with Timer 0 + 1.
@ Every result is a pair of mode-3 pixels: bits 0-14, bits 15-29. One row per WAITCNT and place, loops 0..9 across.
@ DiiS and mGBA: read the pixels back with waitloops.py (DiiS's timers advance in steps of up to 1006 cycles).

    .arm
    .section .text
    .global _start
_start:
    ldr sp, =0x03007F00
    ldr r12, =0x04000000
    ldr r0, =0x0403
    strh r0, [r12]
    ldr r11, =0x06000000     @ where the results go
    mov r10, #0              @ WAITCNT index
cfg:
    adr r0, waits
    add r0, r0, r10, lsl #1
    ldrh r0, [r0]
    ldr r1, =0x04000204
    strh r0, [r1]
    mov r9, #0               @ place
place:
    ldr r7, =loops
    cmp r9, #0
    beq run
    ldr r6, =0x02000000      @ copy the code
    cmp r9, #2
    ldreq r6, =0x03000000
    ldr r1, =loops
    ldr r2, =loops_end
    mov r3, r6
1:  ldr r0, [r1], #4
    str r0, [r3], #4
    cmp r1, r2
    blo 1b
    mov r7, r6
run:
    mov r8, #0               @ loop
next:
    ldr r0, =offs
    ldr r0, [r0, r8, lsl #2]
    add r6, r7, r0
    ldr r0, =0x04000100      @ timers off, 0, then on: 1 counts the overflows of 0
    mov r1, #0
    str r1, [r0]
    str r1, [r0, #4]
    mov r1, #0x840000
    str r1, [r0, #4]
    mov r1, #0x800000
    str r1, [r0]
    mov r0, #0x4000
    ldr r1, =0x02001000      @ EWRAM
    ldr r2, =0x03001000      @ IWRAM
    ldr r3, =data            @ cartridge
    mov lr, pc
    bx r6
    ldr r0, =0x04000100
    ldrh r1, [r0]
    ldrh r2, [r0, #4]
    orr r1, r1, r2, lsl #16
    mov r2, #0
    str r2, [r0]
    ldr r0, =0x7FFF
    and r2, r1, r0
    strh r2, [r11], #2
    and r2, r0, r1, lsr #15
    strh r2, [r11], #2
    add r8, r8, #1
    cmp r8, #10
    blo next
    add r11, r11, #440       @ next row
    add r9, r9, #1
    cmp r9, #3
    blo place
    add r10, r10, #1
    cmp r10, #4
    blo cfg
    mvn r0, #0
    strh r0, [r11]           @ done
2:  b 2b
waits:
    .hword 0x0000, 0x0014, 0x4317, 0x4000
    .ltorg

    .align 2
data:
    .word 1, 2, 3, 4, 5, 6, 7, 8
offs:
    .word l0-loops, l1-loops, l2-loops, l3-loops+1, l4-loops+1, l5-loops+1, l6-loops, l7-loops+1, l8-loops+1, l9-loops

    .align 2
loops:
l0: subs r0, r0, #1          @ ARM: the bare loop
    bne l0
    bx lr
l1: add r4, r4, r0           @ ARM: data processing
    eor r5, r4, r0
    add r5, r5, r0, lsl r4
    addeq r5, r5, r4
    subs r0, r0, #1
    bne l1
    bx lr
l2: mul r4, r0, r0           @ ARM: multiplications
    mla r5, r4, r1, r4
    umull r4, r5, r0, r1
    subs r0, r0, #1
    bne l2
    bx lr
    .thumb
l3: sub r0, #1               @ THUMB: the bare loop
    bne l3
    bx lr
    .align 2
l4: ldrh r4, [r1]            @ THUMB: EWRAM and IWRAM
    strh r4, [r2]
    ldr r5, [r1, #4]
    str r5, [r2, #4]
    sub r0, #1
    bne l4
    bx lr
    .align 2
l5: ldr r4, [r3]             @ THUMB: cartridge and literal
    ldrb r5, [r3, #5]
    ldr r4, l5lit
    sub r0, #1
    bne l5
    bx lr
    .align 2
l5lit: .word 0x12345678
    .arm
l6: ldmia r3, {r4-r6, r12}        @ ARM: copy cartridge -> EWRAM -> IWRAM
    stmia r1, {r4-r6, r12}
    ldmia r1, {r4, r5}
    stmia r2, {r4, r5}
    subs r0, r0, #1
    bne l6
    bx lr
    .thumb
    .align 2
l7: push {r4, lr}            @ THUMB: calls
    bl 7f
    pop {r4, r5}
    mov lr, r5
    sub r0, #1
    bne l7
    bx lr
7:  bx lr
    .align 2
l8: mov r4, r0               @ THUMB: multiplication by a small and a large number
    mul r4, r0
    mov r5, #3
    mul r5, r4
    lsl r4, r0
    sub r0, #1
    bne l8
    bx lr
    .align 2
    .arm
l9: str r0, [r2]             @ ARM: a branch over code, conditional loads, a poll of IWRAM that ends at once
    tst r0, #1
    ldrne r4, [r2]
    streq r4, [r1]
    beq 9f
    add r4, r4, #1
9:  ldr r4, [r2]
    cmp r4, r0
    bne 9b
    subs r0, r0, #1
    bne l9
    bx lr
    .align 2
loops_end:
