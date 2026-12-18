@ smcdma.gba: GBA JIT SMC test. A function in IWRAM/EWRAM is compiled (called 64x), then overwritten via
@ DMA3, CpuSet, CpuFastSet, LZ77UnCompWram, DMA3 into EWRAM, and CPU stores; each case's return value picks
@ the colour of one 10-row band (mode 3). Expected bands: 1,2,3,4,5(EWRAM: 6),7 = red,green,blue,yellow,cyan,magenta,white.
@ Mirror / RegisterRamReset cases (bands 7-11): expected 2,3,4,1,5 = green,blue,yellow,red,cyan; stale 7,2,6,3,2.
@ Whole-frame fcrc f7bd22c5 (= mGBA). Only meaningful with the JIT on (gbaconf.conf row smcdma).
    .arm
    .section .text
    .global _start
_start:
    ldr r0, =0x04000000
    ldr r1, =0x0403
    strh r1, [r0]
    @ case 0: CPU-copy fnA to IWRAM, compile it
    ldr r0, =fnA
    ldr r4, =0x03000000
    bl cpucopy
    mov r6, #64
1:  bl callf
    subs r6, r6, #1
    bne 1b
    mov r7, #0
    bl band
    @ case 1: DMA3 fnB -> IWRAM
    ldr r0, =0x040000D4
    ldr r1, =fnB
    str r1, [r0]
    str r4, [r0, #4]
    ldr r1, =0x84000002
    str r1, [r0, #8]
    nop
    nop
    bl callf
    mov r7, #1
    bl band
    @ case 2: CpuSet fnC -> IWRAM (32-bit, 2 words)
    ldr r0, =fnC
    mov r1, r4
    ldr r2, =0x04000002
    swi 0x0B0000
    bl callf
    mov r7, #2
    bl band
    @ case 3: CpuFastSet fnD -> IWRAM (8 words)
    ldr r0, =fnD
    mov r1, r4
    mov r2, #8
    swi 0x0C0000
    bl callf
    mov r7, #3
    bl band
    @ case 4: LZ77UnCompWram lzE -> IWRAM
    ldr r0, =lzE
    mov r1, r4
    swi 0x110000
    bl callf
    mov r7, #4
    bl band
    @ case 5: EWRAM: CPU-copy fnA, compile, DMA3 fnF over it
    ldr r4, =0x02000000
    ldr r0, =fnA
    bl cpucopy
    mov r6, #64
2:  bl callf
    subs r6, r6, #1
    bne 2b
    ldr r0, =0x040000D4
    ldr r1, =fnF
    str r1, [r0]
    str r4, [r0, #4]
    ldr r1, =0x84000002
    str r1, [r0, #8]
    nop
    nop
    bl callf
    mov r7, #5
    bl band
    @ case 6: CPU stores fnG -> IWRAM (control: the existing CPU-store SMC path)
    ldr r4, =0x03000000
    ldr r0, =fnG
    bl cpucopy
    bl callf
    mov r7, #6
    bl band
    @ case 7: IWRAM code at 0x03000000 (fnG), CPU stores fnB through the 0x03008000 alias
    ldr r4, =0x03000000
    bl compile
    ldr r0, =fnB
    ldr r8, =0x03008000
    bl cpucopy8
    bl callf
    mov r7, #7
    bl band
    @ case 8: same code, DMA3 fnC through the last alias 0x03FF8000
    bl compile
    ldr r0, =0x040000D4
    ldr r1, =fnC
    str r1, [r0]
    ldr r1, =0x03FF8000
    str r1, [r0, #4]
    ldr r1, =0x84000002
    str r1, [r0, #8]
    nop
    nop
    bl callf
    mov r7, #8
    bl band
    @ case 9: EWRAM code at 0x02000000 (fnF), CPU stores fnD through the 0x02040000 alias
    ldr r4, =0x02000000
    bl compile
    ldr r0, =fnD
    ldr r8, =0x02040000
    bl cpucopy8
    bl callf
    mov r7, #9
    bl band
    @ case 10: code compiled at the alias 0x03008000 (fnC), CPU stores fnA at 0x03000000
    ldr r4, =0x03008000
    bl compile
    ldr r0, =fnA
    ldr r8, =0x03000000
    bl cpucopy8
    bl callf
    mov r7, #10
    bl band
    @ case 11: RegisterRamReset(IWRAM) under compiled fnB at 0x03007D00. The reset leaves a zero
    @ (andeq r0,r0,r0) sled up to the spared top 0x200 bytes, where fnE5 returns 5.
    ldr r0, =fnE5
    ldr r8, =0x03007E00
    bl cpucopy8
    ldr r0, =fnB
    ldr r8, =0x03007D00
    bl cpucopy8
    mov r4, r8
    bl compile
    mov r0, #2
    swi 0x010000
    mov r6, r0
    ldr r0, =0x04000000         @ the BIOS call forces blank (DISPCNT = 0x0080): restore mode 3
    ldr r1, =0x0403
    strh r1, [r0]
    mov r0, r6
    bl callf
    mov r7, #11
    bl band
spin: b spin

compile:            @ call f at r4 64x
    mov r9, lr
    mov r6, #64
4:  bl callf
    subs r6, r6, #1
    bne 4b
    bx r9

cpucopy8:           @ r0 = src, r8 = dst (2 words)
    ldr r2, [r0]
    str r2, [r8]
    ldr r2, [r0, #4]
    str r2, [r8, #4]
    bx lr

cpucopy:            @ r0 = src, r4 = dst (2 words)
    ldr r2, [r0]
    str r2, [r4]
    ldr r2, [r0, #4]
    str r2, [r4, #4]
    bx lr

callf:              @ r0 = f() at r4
    mov r5, lr
    mov lr, pc
    bx r4
    bx r5

band:               @ r0 = value, r7 = band index
    ldr r1, =colors
    and r0, r0, #7
    mov r0, r0, lsl #1
    ldrh r2, [r1, r0]
    orr r2, r2, r2, lsl #16
    ldr r1, =4800
    mul r3, r7, r1
    add r3, r3, #0x06000000
    ldr r1, =1200
3:  str r2, [r3], #4
    subs r1, r1, #1
    bne 3b
    bx lr

    .ltorg
    .align 5
fnA: mov r0, #1
    bx lr
fnB: mov r0, #2
    bx lr
fnC: mov r0, #3
    bx lr
    .align 5
fnD: mov r0, #4
    bx lr
    .word 0, 0, 0, 0, 0, 0
fnF: mov r0, #6
    bx lr
fnG: mov r0, #7
    bx lr
fnE5: mov r0, #5
    bx lr
    .align 2
lzE: .word 0x00000810
    .byte 0x00, 0x05, 0x00, 0xA0, 0xE3, 0x1E, 0xFF, 0x2F, 0xE1
    .align 2
colors: .hword 0x0000, 0x001F, 0x03E0, 0x7C00, 0x03FF, 0x7FE0, 0x7C1F, 0x7FFF
