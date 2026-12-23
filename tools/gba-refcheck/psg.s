@ The four PSG channels: a table of register writes, one group every 32 frames, for a listening /
@ waveform comparison with mGBA (tools/benchmark/results/gba-ruby/psgcmp.py). For the conformance
@ suite, SOUNDCNT_X (channel status bits) is read 8 times per group, 4 frames apart, into mode-3
@ VRAM; reference: mGBA, golden/psg.txt. Noise comes before the wave channel because mGBA 0.10.5 keeps
@ adding the wave channel's last level after it stops, which clips what plays next.

    .arm
    .section .text
    .global _start
_start:
    ldr sp, =0x03007F00
    ldr r12, =0x06000000
    ldr r10, =0x04000000
    ldr r1, =0x0403
    strh r1, [r10]
    ldr r9, =table
group:
    bl vsync
1:  ldrh r0, [r9], #2        @ register offset; 0xFFFF ends the group, 0 the table
    ldrh r1, [r9], #2
    cmp r0, #0
    beq done
    ldr r2, =0xFFFF
    cmp r0, r2
    strneh r1, [r10, r0]
    bne 1b
    mov r8, #8
2:  bl vsync
    bl vsync
    bl vsync
    ldrh r0, [r10, #0x84]
    strh r0, [r12], #2
    bl vsync
    subs r8, r8, #1
    bne 2b
    b group
done:
    ldrh r0, [r10, #0x80]
    strh r0, [r12], #2
spin:
    b spin

vsync:                       @ 1 frame: line 160
3:  ldrh r0, [r10, #6]
    cmp r0, #159
    bne 3b
4:  ldrh r0, [r10, #6]
    cmp r0, #160
    bne 4b
    bx lr

    .macro W reg, val
    .hword \reg, \val
    .endm
    .macro END
    .hword 0xFFFF, 0
    .endm
    .align 2
table:
    W 0x84, 0x80
    W 0x80, 0xFF77
    W 0x82, 0x0002
    W 0x62, 0xF080           @ 0: square 1, 50 %, 440 Hz
    W 0x64, 0x86D6
    END
    W 0x60, 0x0024           @ 1: sweep up until it overflows
    W 0x62, 0xF040
    W 0x64, 0x8400
    END
    W 0x60, 0x002C           @ 2: sweep down
    W 0x64, 0x8780
    END
    W 0x62, 0x0000           @ 3: square 2, envelope down, 75 %
    W 0x68, 0xF3C0
    W 0x6C, 0x86D6
    END
    W 0x68, 0x0B00           @ 4: envelope up, 12.5 %
    W 0x6C, 0x8600
    END
    W 0x68, 0xF0A0           @ 5: length counter, 32 / 256 s
    W 0x6C, 0xC6D6
    END
    W 0x68, 0x0000           @ 6: noise, 15 bit
    W 0x78, 0xF000
    W 0x7C, 0x8031
    END
    W 0x7C, 0x8039           @ 7: noise, 7 bit
    END
    W 0x78, 0xF200           @ 8: fast noise with a decay and a length
    W 0x7C, 0xC002
    END
    W 0x70, 0x0000           @ 9: wave bank 1 (saw), bank 0 (square-ish), play bank 1
    W 0x90, 0x1100
    W 0x92, 0x3322
    W 0x94, 0x5544
    W 0x96, 0x7766
    W 0x98, 0x9988
    W 0x9A, 0xBBAA
    W 0x9C, 0xDDCC
    W 0x9E, 0xFFEE
    W 0x70, 0x0040
    W 0x90, 0xFFFF
    W 0x92, 0xFFFF
    W 0x94, 0xCCCC
    W 0x96, 0xCCCC
    W 0x98, 0x0000
    W 0x9A, 0x0000
    W 0x9C, 0x3333
    W 0x9E, 0x3333
    W 0x70, 0x00C0
    W 0x72, 0x2000
    W 0x74, 0x8600
    END
    W 0x70, 0x0080           @ 10: bank 0, 50 %
    W 0x72, 0x4000
    W 0x74, 0x8600
    END
    W 0x70, 0x00A0           @ 11: both banks, 75 %
    W 0x72, 0x8000
    W 0x74, 0x8600
    END
    W 0x72, 0x20C0           @ 12: length 64 / 256 s
    W 0x74, 0xC600
    END
    W 0x82, 0x0001           @ 13: everything, panned, 50 %
    W 0x80, 0xA553
    W 0x60, 0x0000
    W 0x62, 0xA080
    W 0x64, 0x8600
    W 0x68, 0xA080
    W 0x6C, 0x8700
    W 0x70, 0x0080
    W 0x72, 0x2000
    W 0x74, 0x8500
    W 0x78, 0x8000
    W 0x7C, 0x8042
    END
    W 0x84, 0x0000           @ 14: master off, then on: registers cleared, silent
    W 0x80, 0x7777
    W 0x84, 0x0080
    END
    .hword 0, 0
