@ Halt / IntrWait wake-up rules, one 8-pixel row group per case in mode-3 VRAM (pixel = value;
@ reference: mGBA with the real BIOS, golden/haltwait.txt). Cases:
@  0 Halt, IME = 0: wakes on IE & IF, no handler call        1 Halt with IE & IF already set: no wait
@  2 Halt, IME = 1 but CPSR.I set: wakes, no handler call    3 IntrWait(0): old flag returns at once
@  4 IntrWait(1): old flag dropped, waits for the next one    5 IntrWait(1) VBlank with a timer IRQ also firing
@  6 IntrWait entered with IME = 0: forced on                 7 VBlankIntrWait: r0 / r1 are ignored
@ Each records: VCOUNT after the wait, VBlank handler calls, IF & IE left, IME.

    .arm
    .section .text
    .global _start
_start:
    msr cpsr_c, #0xD2        @ IRQ mode, IRQs off
    ldr sp, =0x03007FA0
    msr cpsr_c, #0xDF
    ldr sp, =0x03007F00
    ldr r12, =0x06000000
    ldr r10, =0x04000000
    ldr r9, =0x03000000      @ [r9] VBlank handler calls
    ldr r0, =0x03007FFC
    ldr r1, =isr
    str r1, [r0]
    mov r0, #0x08            @ DISPSTAT VBlank IRQ
    strh r0, [r10, #4]
    msr cpsr_c, #0x5F        @ IRQs on

    @ case 0
    mov r0, #0
    bl setup
    swi 0x020000
    bl record
    @ case 1
    mov r0, #0
    bl setup
6:  ldrh r0, [r10, #0x4]     @ let the flag arrive, stay in VBlank
    tst r0, #1
    beq 6b
    swi 0x020000
    bl record
    @ case 2
    msr cpsr_c, #0xDF
    mov r0, #1
    bl setup
    swi 0x020000
    bl record
    mov r0, #0
    ldr r1, =0x04000200
    str r0, [r1, #8]
    mvn r0, #0
    strh r0, [r1, #2]
    msr cpsr_c, #0x5F
    @ case 3
    mov r0, #1
    bl setup
    bl oldflag
    mov r0, #0
    mov r1, #1
    swi 0x040000
    bl record
    @ case 4
    mov r0, #1
    bl setup
    bl oldflag
    mov r0, #1
    mov r1, #1
    swi 0x040000
    bl record
    @ case 5
    mov r0, #1
    bl setup
    ldr r1, =0x04000200
    mov r0, #0x09
    strh r0, [r1]
    ldr r1, =0x04000100
    ldr r0, =0x00C0F000      @ timer 0, 4096 cycles, IRQ
    str r0, [r1]
    mov r0, #1
    mov r1, #1
    swi 0x040000
    ldr r1, =0x04000100
    mov r0, #0
    str r0, [r1]
    bl record
    @ case 6
    mov r0, #0
    bl setup
    mov r0, #1
    mov r1, #1
    swi 0x040000
    bl record
    @ case 7
    mov r0, #1
    bl setup
    mov r0, #0
    mov r1, #0x10
    swi 0x050000
    bl record

    ldr r1, =0x0403
    strh r1, [r10]
spin:
    b spin

@ line 40 of the next frame, handler count 0, IF clear, IE = VBlank, IME = r0
setup:
7:  ldrh r1, [r10, #6]
    cmp r1, #40
    bne 7b
    ldr r1, =0x04000200
    mov r2, #0
    str r2, [r9]
    str r2, [r1, #8]
    mvn r3, #0
    strh r3, [r1, #2]
    mov r3, #1
    strh r3, [r1]
    str r0, [r1, #8]
    ldr r1, =0x03007FF8
    strh r2, [r1]
    bx lr

oldflag:
    ldr r1, =0x03007FF8
    mov r0, #1
    strh r0, [r1]
    bx lr

record:
    ldr r1, =0x04000200
    ldrh r0, [r10, #6]
    strh r0, [r12], #2
    ldr r0, [r9]
    strh r0, [r12], #2
    ldrh r0, [r1]
    ldrh r2, [r1, #2]
    and r0, r0, r2
    strh r0, [r12], #2
    ldr r0, [r1, #8]
    strh r0, [r12], #2
    ldr r0, =0x7C1F
    strh r0, [r12], #2
    bx lr

isr:
    ldr r0, =0x04000200
    ldrh r1, [r0]
    ldrh r2, [r0, #2]
    and r1, r1, r2
    strh r1, [r0, #2]
    ldr r2, =0x03007FF8
    ldrh r3, [r2]
    orr r3, r3, r1
    strh r3, [r2]
    tst r1, #1
    ldrne r2, =0x03000000
    ldrne r3, [r2]
    addne r3, r3, #1
    strne r3, [r2]
    bx lr
